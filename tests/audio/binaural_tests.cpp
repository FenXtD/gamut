// SPDX-License-Identifier: Apache-2.0
// Binaural voice (ADR-0391): the spherical-head model driven directly (time difference, head
// shadow, near-field level difference, smooth movement), then the mixer path for entity sources
// and one-shots: a source at the right ear is louder and earlier on the right.
#include "doctest.h"
#include "../../engine/audio/src/binaural.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <ostream>
#include <vector>

using gamut::audio::detail::Binaural;
using gamut::audio::detail::BinauralParams;
namespace sfs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;

std::vector<float> stereo_sine(float hz, float amp, std::size_t frames) {
    std::vector<float> x(frames * 2);
    for (std::size_t i = 0; i < frames; ++i)
        x[2 * i] = x[2 * i + 1] = amp * std::sin(2.0f * std::numbers::pi_v<float> * hz * static_cast<float>(i) / kRate);
    return x;
}

double rms(const std::vector<float>& x, int ch, std::size_t from = 0) {
    double e = 0;
    std::size_t n = 0;
    for (std::size_t i = from; 2 * i + 1 < x.size(); ++i, ++n) e += static_cast<double>(x[2 * i + ch]) * x[2 * i + ch];
    return std::sqrt(e / static_cast<double>(std::max<std::size_t>(1, n)));
}

// Index of the first sample above `level` in a channel.
std::size_t onset(const std::vector<float>& x, int ch, float level) {
    for (std::size_t i = 0; 2 * i + 1 < x.size(); ++i)
        if (std::abs(x[2 * i + ch]) > level) return i;
    return x.size();
}

} // namespace

TEST_CASE("binaural: Woodworth time difference and head-shadow angles") {
    using namespace gamut::audio::detail;
    CHECK(woodworth_itd(0.0) == 0.0);
    const double side = woodworth_itd(std::numbers::pi / 2);
    MESSAGE("ITD at 90 degrees: " << side * 1e6 << " us");
    CHECK(side == doctest::Approx(656e-6).epsilon(0.02));
    CHECK(woodworth_itd(std::numbers::pi) == doctest::Approx(side)); // behind is clamped to the side
    // Straight ahead: both ears alike, no delay.
    const auto l0 = ear_state({0, 0, 2, 1}, 0, kRate), r0 = ear_state({0, 0, 2, 1}, 1, kRate);
    CHECK(l0.delay_samples == 0.0);
    CHECK(r0.delay_samples == 0.0);
    CHECK(l0.alpha == doctest::Approx(r0.alpha));
    CHECK(l0.gain == doctest::Approx(r0.gain));
    // Hard right: the left ear is late by ~31 samples and shadowed; the right ear is bright.
    const auto l = ear_state({2, 0, 0, 1}, 0, kRate), r = ear_state({2, 0, 0, 1}, 1, kRate);
    CHECK(r.delay_samples == 0.0);
    CHECK(l.delay_samples == doctest::Approx(side * kRate).epsilon(0.01));
    CHECK(r.alpha == doctest::Approx(2.0));
    CHECK(l.alpha < 0.25);
    // Far away the near-field ratio is ~1; at 15 cm it is large on the near side.
    CHECK(r.gain / l.gain == doctest::Approx(1.0).epsilon(0.1));
    const auto ln = ear_state({0.15f, 0, 0, 1}, 0, kRate), rn = ear_state({0.15f, 0, 0, 1}, 1, kRate);
    MESSAGE("15 cm at the right ear: near/far level " << 20 * std::log10(rn.gain / ln.gain) << " dB");
    CHECK(20 * std::log10(rn.gain / ln.gain) > 10.0);
    // Inside the head and NaN stay finite.
    for (const BinauralParams p : {BinauralParams{0, 0, 0, 1}, BinauralParams{NAN, NAN, NAN, NAN}, BinauralParams{1e-3f, 0, 0, 1}}) {
        for (int ear = 0; ear < 2; ++ear) {
            const auto s = ear_state(p, ear, kRate);
            REQUIRE(std::isfinite(s.gain));
            REQUIRE(std::isfinite(s.delay_samples));
            REQUIRE(std::isfinite(s.alpha));
            CHECK(s.gain <= 4.0);
        }
    }
}

TEST_CASE("binaural: a source on the right is earlier, louder and brighter on the right") {
    Binaural b;
    b.init(kRate);
    b.set({1.0f, 0, 0, 1.0f});
    // A click: the onset on each ear gives the time difference.
    std::vector<float> click(2 * 512, 0.0f);
    click[2 * 100] = click[2 * 100 + 1] = 1.0f;
    b.process(click.data(), 2, click.data(), 2, 512);
    const auto on_l = onset(click, 0, 0.01f), on_r = onset(click, 1, 0.01f);
    MESSAGE("click onsets: left " << on_l << ", right " << on_r);
    CHECK(on_r == 100);
    CHECK(on_l >= 128);
    CHECK(on_l <= 134);
    // High frequencies are shadowed far more than low ones at the far ear.
    auto level = [](float hz) {
        Binaural h;
        h.init(kRate);
        h.set({1.0f, 0, 0, 1.0f});
        auto x = stereo_sine(hz, 0.25f, kRate / 4);
        h.process(x.data(), 2, x.data(), 2, kRate / 4);
        return std::pair{rms(x, 0, 4800), rms(x, 1, 4800)};
    };
    const auto [l200, r200] = level(200.0f);
    const auto [l6k, r6k] = level(6000.0f);
    const double ild_low = 20 * std::log10(r200 / l200), ild_high = 20 * std::log10(r6k / l6k);
    MESSAGE("level difference at 1 m to the right: 200 Hz " << ild_low << " dB, 6 kHz " << ild_high << " dB");
    CHECK(ild_low < 4.0);
    CHECK(ild_high > 12.0);
}

TEST_CASE("binaural: ahead is centred, movement is smooth, odd channel counts are safe") {
    Binaural b;
    b.init(kRate);
    b.set({0, 0, 1.0f, 1.0f});
    auto x = stereo_sine(1000.0f, 0.3f, 4800);
    b.process(x.data(), 2, x.data(), 2, 4800);
    CHECK(rms(x, 0, 2400) == doctest::Approx(rms(x, 1, 2400)).epsilon(1e-6));
    // Jumping from left to right between blocks ramps, it does not step: no sample-to-sample
    // jump much larger than the sine's own slope.
    Binaural m;
    m.init(kRate);
    m.set({-1.0f, 0, 0, 1.0f});
    std::vector<float> all;
    for (int blk = 0; blk < 8; ++blk) {
        if (blk == 4) m.set({1.0f, 0, 0, 1.0f});
        auto y = stereo_sine(200.0f, 0.3f, 480);
        m.process(y.data(), 2, y.data(), 2, 480);
        all.insert(all.end(), y.begin(), y.end());
    }
    float worst = 0;
    for (std::size_t i = 2; i < all.size(); ++i) worst = std::max(worst, std::abs(all[i] - all[i - 2]));
    const float slope = 2.0f * 0.3f * std::numbers::pi_v<float> * 200.0f / kRate * 2.1f; // x2.1 for near-ear gain
    MESSAGE("largest step " << worst << " vs sine slope bound " << slope);
    CHECK(worst < slope * 1.5f);
    // Mono out and null in.
    Binaural c;
    c.init(kRate);
    std::vector<float> mono(480, 0.5f);
    c.process(mono.data(), 1, mono.data(), 1, 480);
    for (float v : mono) REQUIRE(std::isfinite(v));
    Binaural fresh;
    fresh.init(kRate);
    std::vector<float> out(960, 9.0f);
    fresh.process(nullptr, 2, out.data(), 2, 480);
    for (float v : out) REQUIRE(v == 0.0f);
}

namespace {

std::unique_ptr<gamut::audio::AudioEngine> engine_at(const sfs::path& root) {
    gamut::audio::EngineOptions o;
    o.assets_root = root;
    o.null_device = true;
    auto a = gamut::audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    return std::move(a).value();
}

std::vector<float> render(gamut::audio::AudioEngine& a, std::size_t frames) {
    std::vector<float> buf(frames * 2);
    REQUIRE(a.render(buf.data(), frames) == frames);
    return buf;
}

} // namespace

TEST_CASE("binaural: entity sources and one-shots go through the head model in the mixer") {
    using namespace gamut;
    const auto dir = sfs::temp_directory_path() / "gamut_audio_binaural";
    std::error_code ec;
    sfs::remove_all(dir, ec);
    sfs::create_directories(dir);
    {
        std::vector<float> pcm(kRate);
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 4000.0f * i / kRate);
        REQUIRE(audio::write_wav(dir / "hiss.wav", pcm.data(), pcm.size(), 1, kRate).ok());
    }
    auto a = engine_at(dir);
    audio::register_components();
    scene::Scene s;
    // Listener at the origin looking down -Z (the default camera frame); source 20 cm to the right.
    const auto e = s.create("Whisper");
    s.world().get<scene::Transform>(e)->position = {0.2f, 0.0f, 0.0f};
    auto& c = s.world().add<audio::AudioSourceComponent>(e);
    c.clip = "hiss.wav";
    c.spatial = true;
    c.loop = true;
    c.min_distance = 0.3f;
    a->update(s);
    (void)render(*a, 2400);
    const auto panned = render(*a, 4800);
    const double pan_db = 20 * std::log10(rms(panned, 1) / std::max(1e-9, rms(panned, 0)));
    s.world().get<audio::AudioSourceComponent>(e)->binaural = true;
    a->update(s);
    (void)render(*a, 2400);
    const auto bin = render(*a, 4800);
    const double bin_db = 20 * std::log10(rms(bin, 1) / std::max(1e-9, rms(bin, 0)));
    MESSAGE("4 kHz at 20 cm right: panned R/L " << pan_db << " dB, binaural R/L " << bin_db << " dB");
    CHECK(bin_db > 15.0);
    CHECK(rms(bin, 1) > 0.05);
    // Turning around (source now on the left) flips it.
    s.world().get<scene::Transform>(e)->position = {-0.2f, 0.0f, 0.0f};
    a->update(s);
    (void)render(*a, 2400);
    const auto left = render(*a, 4800);
    CHECK(rms(left, 0) > rms(left, 1) * 4);
    // Serialized.
    const auto* schema = scene::find_schema("AudioSource");
    REQUIRE(schema != nullptr);
    audio::AudioSourceComponent sc;
    sc.binaural = true;
    audio::AudioSourceComponent back;
    REQUIRE(schema->load(&back, schema->save(&sc)).ok());
    CHECK(back.binaural);
    s.world().remove<audio::AudioSourceComponent>(e);
    a->update(s);
    a->stop_all();
    (void)render(*a, 4800);

    // One-shot at the left ear.
    audio::OneShot o;
    o.position = math::Vec3{-0.15f, 0.0f, 0.0f};
    o.binaural = true;
    o.bus = audio::Bus::Voice;
    REQUIRE(a->play_one_shot("hiss.wav", o).ok());
    (void)render(*a, 960);
    const auto shot = render(*a, 4800);
    CHECK(rms(shot, 0) > rms(shot, 1) * 4);
    a->stop_all();
}
