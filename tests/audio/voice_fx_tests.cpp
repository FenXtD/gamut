// SPDX-License-Identifier: Apache-2.0
// Per-source filters (ADR-0390): the DSP driven directly (frequency response, stability, the
// drive's harmonics and loudness compensation, thread-safe parameter changes), then the engine
// path for entity sources and one-shots through the real miniaudio mixer without a device.
#include "doctest.h"
#include "../../engine/audio/src/voice_fx.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <ostream>
#include <vector>

using gamut::audio::detail::VoiceFx;
using gamut::audio::detail::VoiceFxParams;
namespace sfs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;

std::vector<float> sine(float hz, float amp, std::size_t frames, std::uint32_t channels = 1) {
    std::vector<float> x(frames * channels);
    for (std::size_t i = 0; i < frames; ++i)
        for (std::uint32_t c = 0; c < channels; ++c)
            x[i * channels + c] = amp * std::sin(2.0f * std::numbers::pi_v<float> * hz * static_cast<float>(i) / kRate);
    return x;
}

// RMS of the second half (past the filters' settling).
double rms_tail(const std::vector<float>& x) {
    double e = 0;
    const std::size_t from = x.size() / 2;
    for (std::size_t i = from; i < x.size(); ++i) e += static_cast<double>(x[i]) * x[i];
    return std::sqrt(e / static_cast<double>(x.size() - from));
}

double gain_at(const VoiceFxParams& p, float hz) {
    VoiceFx fx;
    fx.init(kRate);
    fx.set(p);
    auto x = sine(hz, 0.1f, kRate / 2);
    const double in = rms_tail(x);
    fx.process(x.data(), x.data(), static_cast<std::uint32_t>(x.size()), 1);
    return rms_tail(x) / in;
}

// Energy at `hz` by correlation (one bin of a DFT), normalised to an amplitude.
double amplitude_at(const std::vector<float>& x, float hz) {
    double re = 0, im = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double w = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / kRate;
        re += x[i] * std::cos(w);
        im += x[i] * std::sin(w);
    }
    return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(x.size());
}

} // namespace

TEST_CASE("voice fx: all off is the identity, exactly") {
    VoiceFx fx;
    fx.init(kRate);
    auto x = sine(440.0f, 0.5f, 4800, 2);
    const auto ref = x;
    fx.process(x.data(), x.data(), 4800, 2);
    CHECK(x == ref);
    CHECK_FALSE(gamut::audio::detail::active({}, kRate));
    CHECK_FALSE(gamut::audio::detail::active({5.0f, 30000.0f, 0.0f}, kRate)); // below 10 Hz, above 20 kHz: off
    CHECK(gamut::audio::detail::active({300.0f, 0.0f, 0.0f}, kRate));
}

TEST_CASE("voice fx: high-pass and low-pass make a telephone band") {
    const VoiceFxParams phone{300.0f, 3400.0f, 0.0f};
    const double g100 = gain_at(phone, 100.0f), g1k = gain_at(phone, 1000.0f), g8k = gain_at(phone, 8000.0f);
    MESSAGE("300-3400 Hz band: 100 Hz x" << g100 << ", 1 kHz x" << g1k << ", 8 kHz x" << g8k);
    CHECK(g1k == doctest::Approx(1.0).epsilon(0.08));
    CHECK(g100 < 0.15);  // second order: about -18 dB an octave and a half below the corner
    CHECK(g8k < 0.25);
    // The corners are -3 dB points (Butterworth).
    CHECK(gain_at({0, 2000.0f, 0}, 2000.0f) == doctest::Approx(std::sqrt(0.5)).epsilon(0.05));
    CHECK(gain_at({500.0f, 0, 0}, 500.0f) == doctest::Approx(std::sqrt(0.5)).epsilon(0.05));
}

TEST_CASE("voice fx: a very low high-pass stays stable and DC is removed") {
    VoiceFx fx;
    fx.init(kRate);
    fx.set({20.0f, 0, 0});
    std::vector<float> dc(kRate * 2, 0.5f);
    fx.process(dc.data(), dc.data(), static_cast<std::uint32_t>(dc.size()), 1);
    CHECK(std::abs(dc.back()) < 1e-3f);
    for (float v : dc) REQUIRE(std::isfinite(v));
}

TEST_CASE("voice fx: drive adds harmonics without getting louder") {
    VoiceFx fx;
    fx.init(kRate);
    fx.set({0, 0, 0.6f});
    auto x = sine(500.0f, 0.25f, kRate / 4);
    const double in_rms = rms_tail(x);
    CHECK(amplitude_at(x, 1500.0f) < 1e-3);
    fx.process(x.data(), x.data(), static_cast<std::uint32_t>(x.size()), 1);
    const double third = amplitude_at(x, 1500.0f);
    MESSAGE("drive 0.6 on a -12 dBFS 500 Hz sine: 3rd harmonic " << third << ", RMS " << rms_tail(x) << " (in " << in_rms << ")");
    CHECK(third > 0.01);                                  // odd harmonics from the soft clip
    float out_peak = 0;
    for (std::size_t i = x.size() / 2; i < x.size(); ++i) out_peak = std::max(out_peak, std::abs(x[i]));
    CHECK(out_peak == doctest::Approx(0.25f).epsilon(0.02)); // a -12 dBFS peak keeps its level
    CHECK(rms_tail(x) < in_rms * 1.5);                      // squarer, not much louder
    // A full-scale input is squashed, never above 1.
    VoiceFx hot;
    hot.init(kRate);
    hot.set({0, 0, 1.0f});
    auto y = sine(500.0f, 1.0f, 4800);
    hot.process(y.data(), y.data(), 4800, 1);
    float peak = 0;
    for (float v : y) peak = std::max(peak, std::abs(v));
    CHECK(peak <= 1.0f);
}

TEST_CASE("voice fx: bad parameters are made safe") {
    const auto p = gamut::audio::detail::sanitize({NAN, -5.0f, 7.0f}, kRate);
    CHECK(p.highpass == 0.0f);
    CHECK(p.lowpass == 0.0f);
    CHECK(p.distortion == 1.0f);
    VoiceFx fx;
    fx.init(kRate);
    fx.set({INFINITY, NAN, NAN});
    auto x = sine(440.0f, 0.5f, 480);
    fx.process(x.data(), x.data(), 480, 1);
    for (float v : x) REQUIRE(std::isfinite(v));
}

TEST_CASE("voice fx: parameters change between blocks, channels stay independent") {
    VoiceFx fx;
    fx.init(kRate);
    fx.set({0, 1000.0f, 0});
    auto x = sine(8000.0f, 0.3f, 4800, 2);
    fx.process(x.data(), x.data(), 4800, 2);
    CHECK(rms_tail(x) < 0.03);
    fx.set({});
    auto y = sine(8000.0f, 0.3f, 4800, 2);
    const auto ref = y;
    fx.process(y.data(), y.data(), 4800, 2);
    CHECK(y == ref); // switched off: pass-through from the next block
    // Silence in one channel stays silence (no crosstalk through shared state).
    VoiceFx st;
    st.init(kRate);
    st.set({300.0f, 3400.0f, 0.5f});
    std::vector<float> lr(4800 * 2, 0.0f);
    const auto tone = sine(1000.0f, 0.3f, 4800);
    for (std::size_t i = 0; i < 4800; ++i) lr[2 * i] = tone[i];
    st.process(lr.data(), lr.data(), 4800, 2);
    for (std::size_t i = 0; i < 4800; ++i) REQUIRE(lr[2 * i + 1] == 0.0f);
}

namespace {

sfs::path fx_dir() {
    const auto d = sfs::temp_directory_path() / "gamut_audio_voice_fx";
    std::error_code ec;
    sfs::remove_all(d, ec);
    sfs::create_directories(d);
    return d;
}

void write_tone(const sfs::path& file, float hz) {
    const auto pcm = sine(hz, 0.5f, kRate);
    REQUIRE(gamut::audio::write_wav(file, pcm.data(), pcm.size(), 1, kRate).ok());
}

float mix_rms(gamut::audio::AudioEngine& a, std::size_t frames) {
    std::vector<float> buf(frames * 2);
    REQUIRE(a.render(buf.data(), frames) == frames);
    double e = 0;
    for (float v : buf) e += static_cast<double>(v) * v;
    return static_cast<float>(std::sqrt(e / static_cast<double>(buf.size())));
}

std::unique_ptr<gamut::audio::AudioEngine> engine_at(const sfs::path& root) {
    gamut::audio::EngineOptions o;
    o.assets_root = root;
    o.null_device = true;
    auto a = gamut::audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    return std::move(a).value();
}

} // namespace

TEST_CASE("voice fx: one-shots and entity sources are filtered in the mixer") {
    using namespace gamut;
    const auto dir = fx_dir();
    write_tone(dir / "low.wav", 120.0f);
    write_tone(dir / "mid.wav", 1000.0f);
    auto a = engine_at(dir);

    // One-shot: a 120 Hz hum through a 300 Hz high-pass nearly vanishes; 1 kHz passes.
    REQUIRE(a->play_one_shot("low.wav").ok());
    (void)mix_rms(*a, 960);
    const float dry = mix_rms(*a, 4800);
    a->stop_all();
    audio::OneShot o;
    o.highpass = 300.0f;
    o.lowpass = 3400.0f;
    REQUIRE(a->play_one_shot("low.wav", o).ok());
    (void)mix_rms(*a, 960);
    const float wet = mix_rms(*a, 4800);
    MESSAGE("120 Hz one-shot RMS " << dry << " dry, " << wet << " through 300-3400 Hz");
    CHECK(dry > 0.1f);
    CHECK(wet < dry * 0.25f);
    a->stop_all();
    REQUIRE(a->play_one_shot("mid.wav", o).ok());
    (void)mix_rms(*a, 960);
    CHECK(mix_rms(*a, 4800) > dry * 0.8f);
    a->stop_all();

    // Entity source: the component's fields are read every frame, so a script can turn the
    // filter on and off while it plays.
    scene::Scene s;
    audio::register_components();
    const auto e = s.create("Monitor");
    auto& c = s.world().add<audio::AudioSourceComponent>(e);
    c.clip = "low.wav";
    c.spatial = false;
    c.loop = true;
    a->update(s);
    (void)mix_rms(*a, 960);
    const float src_dry = mix_rms(*a, 4800);
    s.world().get<audio::AudioSourceComponent>(e)->highpass = 400.0f;
    a->update(s);
    (void)mix_rms(*a, 2400);
    const float src_wet = mix_rms(*a, 4800);
    s.world().get<audio::AudioSourceComponent>(e)->highpass = 0.0f;
    a->update(s);
    (void)mix_rms(*a, 2400);
    const float src_back = mix_rms(*a, 4800);
    MESSAGE("120 Hz source RMS " << src_dry << " dry, " << src_wet << " high-passed at 400 Hz, " << src_back << " off again");
    CHECK(src_wet < src_dry * 0.2f);
    CHECK(src_back == doctest::Approx(src_dry).epsilon(0.05));

    // The fields serialize with the component.
    const auto* schema = scene::find_schema("AudioSource");
    REQUIRE(schema != nullptr);
    audio::AudioSourceComponent sc;
    sc.highpass = 300.0f;
    sc.lowpass = 3400.0f;
    sc.distortion = 0.3f;
    audio::AudioSourceComponent back;
    REQUIRE(schema->load(&back, schema->save(&sc)).ok());
    CHECK(back == sc);
    a->stop_all();
}
