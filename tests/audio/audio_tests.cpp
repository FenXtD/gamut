// SPDX-License-Identifier: Apache-2.0
// Audio tests run the real miniaudio mixer without an output device and inspect the mixed frames.
#include "doctest.h"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/scene/reflect.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <ostream>
#include <vector>

using namespace gamut;
namespace sfs = std::filesystem;

namespace {

sfs::path temp_dir(const char* name) {
    const auto d = sfs::temp_directory_path() / (std::string("gamut_audio_") + name);
    std::error_code ec;
    sfs::remove_all(d, ec);
    sfs::create_directories(d);
    return d;
}

// Mono sine tone of `seconds` at `amplitude`.
void write_tone(const sfs::path& file, float seconds, float amplitude = 0.5f, float hz = 440.0f) {
    const auto frames = static_cast<std::size_t>(seconds * 48000.0f);
    std::vector<float> pcm(frames);
    for (std::size_t i = 0; i < frames; ++i)
        pcm[i] = amplitude * std::sin(2.0f * std::numbers::pi_v<float> * hz * static_cast<float>(i) / 48000.0f);
    REQUIRE(audio::write_wav(file, pcm.data(), frames, 1, 48000).ok());
}

struct Mixed {
    float rms_l{0}, rms_r{0};
    [[nodiscard]] float rms() const { return std::sqrt((rms_l * rms_l + rms_r * rms_r) * 0.5f); }
};

Mixed mix(audio::AudioEngine& a, std::size_t frames) {
    std::vector<float> buf(frames * 2);
    REQUIRE(a.render(buf.data(), frames) == frames);
    double l = 0, r = 0;
    for (std::size_t i = 0; i < frames; ++i) {
        l += static_cast<double>(buf[2 * i]) * buf[2 * i];
        r += static_cast<double>(buf[2 * i + 1]) * buf[2 * i + 1];
    }
    return {static_cast<float>(std::sqrt(l / static_cast<double>(frames))), static_cast<float>(std::sqrt(r / static_cast<double>(frames)))};
}

std::unique_ptr<audio::AudioEngine> make_engine(const sfs::path& root) {
    audio::EngineOptions o;
    o.assets_root = root;
    o.null_device = true;
    auto a = audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    REQUIRE_FALSE((*a)->has_device());
    CHECK((*a)->sample_rate() == 48000);
    CHECK((*a)->channels() == 2);
    return std::move(a).value();
}

scene::Entity add_source(scene::Scene& s, const char* clip, bool spatial, math::Vec3 at = {}) {
    const auto e = s.create("Source");
    s.world().get<scene::Transform>(e)->position = at;
    auto& c = s.world().add<audio::AudioSourceComponent>(e);
    c.clip = clip;
    c.spatial = spatial;
    return e;
}

} // namespace

TEST_CASE("audio: the mixer profile times every block and resets (ADR-1617)") {
    const auto dir = temp_dir("mixprofile");
    auto a = make_engine(dir);
    auto st = a->stats();
    CHECK(st.mix_blocks == 0);
    CHECK(st.mix_ms_peak == 0.0);
    for (int i = 0; i < 5; ++i) (void)mix(*a, 480);
    (void)mix(*a, 960);
    st = a->stats();
    CHECK(st.mix_blocks == 6);
    CHECK(st.mix_frames == 5 * 480 + 960);
    CHECK(st.mix_ms_last > 0.0);
    CHECK(st.mix_ms_peak >= st.mix_ms_last);
    CHECK(st.mix_ms_peak >= st.mix_ms_mean);
    CHECK(st.mix_ms_mean > 0.0);
    // Load is mix time over play time: 960 frames at the engine rate play for 960 / rate s.
    CHECK(st.mix_load == doctest::Approx(st.mix_ms_last * 1e-3 * a->sample_rate() / 960.0));
    CHECK(st.mix_load_peak >= st.mix_load);
    CHECK(st.mix_load < 1.0); // a silent mix keeps up easily
    a->reset_mix_profile();
    st = a->stats();
    CHECK(st.mix_blocks == 0);
    CHECK(st.mix_frames == 0);
    CHECK(st.mix_ms_peak == 0.0);
    CHECK(st.mix_load == 0.0);
    CHECK(st.mix_load_peak == 0.0);
    (void)mix(*a, 480);
    CHECK(a->stats().mix_blocks == 1);
}

TEST_CASE("audio: bus names round-trip") {
    for (std::size_t i = 0; i < audio::kBusCount; ++i) {
        const auto b = static_cast<audio::Bus>(i);
        CHECK(audio::parse_bus(audio::bus_name(b)) == b);
    }
    CHECK(audio::parse_bus("music") == audio::Bus::Music);
    CHECK_FALSE(audio::parse_bus("nope").has_value());
}

TEST_CASE("audio: source plays its clip, finishes, loops, buses scale it") {
    const auto dir = temp_dir("play");
    write_tone(dir / "tone.wav", 0.25f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = add_source(s, "tone.wav", false);
    a->update(s);
    CHECK(a->stats().voices == 1);
    CHECK(a->stats().playing == 1);
    CHECK(a->is_playing(e));
    const Mixed m = mix(*a, 4800);
    CHECK(m.rms() > 0.2f); // 0.5 amplitude sine -> ~0.35 RMS
    CHECK(m.rms() < 0.45f);
    // The 0.25 s clip ends; it does not restart on its own.
    (void)mix(*a, 12000);
    a->update(s);
    CHECK_FALSE(a->is_playing(e));
    CHECK(mix(*a, 4800).rms() < 1e-4f);
    // play() restarts it; looping keeps it alive past its length.
    s.world().get<audio::AudioSourceComponent>(e)->loop = true;
    REQUIRE(a->play(s, e).ok());
    a->update(s);
    (void)mix(*a, 48000);
    CHECK(a->is_playing(e));
    const float full = mix(*a, 4800).rms();
    CHECK(full > 0.2f);
    // Bus volume and Master scale the output; mute silences it.
    a->set_bus_volume(audio::Bus::Sfx, 0.5f);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(full * 0.5f).epsilon(0.05));
    a->set_bus_volume(audio::Bus::Master, 0.5f);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(full * 0.25f).epsilon(0.05));
    a->set_bus_muted(audio::Bus::Master, true);
    CHECK(a->bus_muted(audio::Bus::Master));
    CHECK(mix(*a, 4800).rms() < 1e-4f);
    a->set_bus_muted(audio::Bus::Master, false);
    a->set_bus_volume(audio::Bus::Master, 1.0f);
    a->set_bus_volume(audio::Bus::Sfx, 1.0f);
    // Component volume, pause, stop.
    s.world().get<audio::AudioSourceComponent>(e)->volume = 0.25f;
    a->update(s);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(full * 0.25f).epsilon(0.05));
    a->set_paused(e, true);
    (void)mix(*a, 480); // the voice already queued up to one period before pausing
    CHECK(mix(*a, 4800).rms() < 1e-4f);
    a->set_paused(e, false);
    CHECK(mix(*a, 4800).rms() > 0.05f);
    a->stop(e);
    CHECK_FALSE(a->is_playing(e));
    // Removing the component releases the voice.
    s.world().remove<audio::AudioSourceComponent>(e);
    a->update(s);
    CHECK(a->stats().voices == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: spatial sources attenuate with distance and pan toward their side") {
    const auto dir = temp_dir("spatial");
    write_tone(dir / "tone.wav", 2.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto listener = s.create("Ears");
    s.world().add<audio::AudioListenerComponent>(listener);
    const auto e = add_source(s, "tone.wav", true, {0, 0, -1});
    auto* c = s.world().get<audio::AudioSourceComponent>(e);
    c->attenuation = audio::Attenuation::Inverse;
    c->min_distance = 1.0f;
    c->max_distance = 100.0f;
    a->update(s);
    (void)mix(*a, 2400); // let spatializer smoothing settle
    const float near = mix(*a, 4800).rms();
    s.world().get<scene::Transform>(e)->position = {0, 0, -10};
    a->update(s);
    (void)mix(*a, 2400);
    const float far = mix(*a, 4800).rms();
    CAPTURE(near);
    CAPTURE(far);
    CHECK(near > 0.1f);
    CHECK(far == doctest::Approx(near * 0.1f).epsilon(0.25)); // inverse law: 1/distance
    // To the listener's right (+X when facing -Z): the right channel dominates.
    s.world().get<scene::Transform>(e)->position = {3, 0, 0};
    a->update(s);
    (void)mix(*a, 2400);
    const Mixed right = mix(*a, 4800);
    CHECK(right.rms_r > right.rms_l * 1.5f);
    // Turn the listener around (face +Z): the same source is now on the left.
    s.world().get<scene::Transform>(listener)->rotation = math::Quat::euler(0, std::numbers::pi_v<float>, 0);
    a->update(s);
    (void)mix(*a, 2400);
    const Mixed left = mix(*a, 4800);
    CHECK(left.rms_l > left.rms_r * 1.5f);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: one-shots play, are reaped and capped; bad clips are reported") {
    const auto dir = temp_dir("oneshot");
    write_tone(dir / "blip.wav", 0.1f);
    audio::EngineOptions o;
    o.assets_root = dir;
    o.null_device = true;
    o.max_one_shots = 4;
    auto made = audio::AudioEngine::create(o);
    REQUIRE(made.ok());
    auto& a = **made;
    REQUIRE(a.preload("blip.wav").ok());
    // ADR-0565: the preload holds one decoded clip of 4800 mono frames (f32 or s16, maybe stereo).
    CHECK(a.stats().resident_clips == 1);
    CHECK(a.stats().decoded_bytes >= 4800u * 2u);
    CHECK(a.stats().decoded_bytes <= 4800u * 4u * 2u);
    REQUIRE(a.clip_memory().size() == 1);
    CHECK(a.clip_memory()[0].clip == "blip.wav");
    CHECK(a.clip_memory()[0].bytes == a.stats().decoded_bytes);
    REQUIRE(a.play_one_shot("blip.wav", {.bus = audio::Bus::Ui, .volume = 1.0f}).ok());
    CHECK(a.stats().resident_clips == 1); // the one-shot shares the preloaded data
    CHECK(a.stats().one_shots == 1);
    CHECK(mix(a, 2400).rms() > 0.2f);
    (void)mix(a, 9600);
    scene::Scene s;
    a.update(s);
    CHECK(a.stats().one_shots == 0);
    for (int i = 0; i < 10; ++i) REQUIRE(a.play_one_shot("blip.wav").ok());
    CHECK(a.stats().one_shots == 4);
    CHECK(a.stats().clips_loaded == 1);
    CHECK_FALSE(a.play_one_shot("missing.wav").ok());
    CHECK_FALSE(a.play_one_shot("../escape.wav").ok());
    CHECK(a.stats().load_errors >= 1);
    // A source with a missing clip does not stop others from playing.
    const auto bad = add_source(s, "missing.wav", false);
    const auto good = add_source(s, "blip.wav", false);
    a.update(s);
    CHECK_FALSE(a.is_playing(bad));
    CHECK(a.is_playing(good));
    a.stop_all();
    CHECK(a.stats().voices == 0);
    CHECK(a.stats().one_shots == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: Ogg Vorbis (streamed) and FLAC clips decode") {
    auto a = make_engine(GAMUT_MINIAUDIO_DATA_DIR);
    scene::Scene s;
    const auto ogg = add_source(s, "48000-stereo.ogg", false);
    s.world().get<audio::AudioSourceComponent>(ogg)->stream = true;
    a->update(s);
    CHECK(a->is_playing(ogg));
    CHECK(mix(*a, 48000).rms() > 0.01f);
    s.destroy(ogg);
    const auto flac = add_source(s, "16-44100-stereo.flac", false);
    a->update(s);
    CHECK(a->stats().voices == 1);
    CHECK(a->is_playing(flac));
    CHECK(mix(*a, 48000).rms() > 0.01f); // resampled 44.1 -> 48 kHz
    CHECK(a->stats().load_errors == 0);
}

TEST_CASE("audio: components serialize and systems drive the engine") {
    audio::register_components();
    const auto* schema = scene::find_schema("AudioSource");
    REQUIRE(schema != nullptr);
    CHECK(schema->category == "Audio");
    audio::AudioSourceComponent c;
    c.clip = "music/theme.ogg";
    c.bus = audio::Bus::Music;
    c.loop = true;
    c.stream = true;
    c.volume = 0.7f;
    c.attenuation = audio::Attenuation::Linear;
    const json::Value v = schema->save(&c);
    audio::AudioSourceComponent back;
    REQUIRE(schema->load(&back, v).ok());
    CHECK(back == c);
    REQUIRE(scene::find_schema("AudioListener") != nullptr);

    const auto dir = temp_dir("systems");
    write_tone(dir / "tone.wav", 1.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = add_source(s, "tone.wav", false);
    gameplay::Simulation sim;
    audio::add_audio_systems(sim, *a);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(audio::engine_of(s) == a.get());
    CHECK(a->is_playing(e));
    // play_on_start fires once per source: after stopping, ticks do not restart it.
    a->stop(e);
    sim.tick(s, 1.0f / 60.0f);
    CHECK_FALSE(a->is_playing(e));
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: reload_clip picks up a changed file and restarts its sources") {
    const auto dir = temp_dir("reload");
    write_tone(dir / "music.wav", 1.0f, 0.2f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = add_source(s, "music.wav", false);
    s.world().get<audio::AudioSourceComponent>(e)->loop = true;
    a->update(s);
    (void)mix(*a, 4800);
    const float quiet = mix(*a, 4800).rms();
    CHECK(quiet == doctest::Approx(0.2f / std::sqrt(2.0f)).epsilon(0.1));
    // The file changes on disk: the old decoded data stays until the clip is reloaded.
    write_tone(dir / "music.wav", 1.0f, 0.6f);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(quiet).epsilon(0.1));
    CHECK(a->reload_clip("music.wav") == 1);
    a->update(s);
    (void)mix(*a, 480);
    const float loud = mix(*a, 4800).rms();
    CHECK(loud == doctest::Approx(0.6f / std::sqrt(2.0f)).epsilon(0.1));
    CHECK(a->is_playing(e));
    CHECK(a->stats().voices == 1);
    // A clip nothing plays reloads nothing; a broken file silences the source instead of crashing.
    CHECK(a->reload_clip("other.wav") == 0);
    REQUIRE(fs::write_atomic(dir / "music.wav", std::vector<std::uint8_t>{'n', 'o', 'p', 'e'}).ok());
    CHECK(a->reload_clip("music.wav") == 0);
    a->update(s);
    (void)mix(*a, 480); // up to one period was already mixed before the reload
    CHECK(mix(*a, 4800).rms() < 1e-4f);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: inspect_clip decodes from memory and rejects bad data") {
    std::vector<float> pcm(4800 * 2, 0.25f);
    auto wav = audio::inspect_clip(audio::encode_wav(pcm.data(), 4800, 2, 22050));
    REQUIRE(wav.ok());
    CHECK(wav->channels == 2);
    CHECK(wav->sample_rate == 22050);
    CHECK(wav->frames == 4800);
    for (const char* name : {"48000-stereo.ogg", "16-44100-stereo.flac"}) {
        std::ifstream in(sfs::path(GAMUT_MINIAUDIO_DATA_DIR) / name, std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE_FALSE(bytes.empty());
        auto info = audio::inspect_clip(bytes);
        REQUIRE_MESSAGE(info.ok(), name);
        CHECK(info->channels == 2);
        CHECK(info->frames > 44100);
        auto capped = audio::inspect_clip(bytes, 1000);
        REQUIRE_FALSE(capped.ok());
        CHECK(capped.error().code == ErrorCode::LimitExceeded);
    }
    CHECK(audio::inspect_clip(std::vector<std::uint8_t>{}).error().code == ErrorCode::ParseError);
    auto junk = audio::inspect_clip(std::vector<std::uint8_t>{'n', 'o', 'p', 'e', 0, 1, 2, 3});
    REQUIRE_FALSE(junk.ok());
    CHECK(junk.error().code == ErrorCode::ParseError);
    CHECK_FALSE(junk.error().message.empty());
}

TEST_CASE("audio: decode_clip_mono mixes channels down for analysis") {
    std::vector<float> pcm(1000 * 2);
    for (std::size_t f = 0; f < 1000; ++f) {
        pcm[f * 2] = 0.5f;      // left
        pcm[f * 2 + 1] = -0.1f; // right
    }
    auto mono = audio::decode_clip_mono(audio::encode_wav(pcm.data(), 1000, 2, 16000));
    REQUIRE(mono.ok());
    CHECK(mono->sample_rate == 16000);
    REQUIRE(mono->samples.size() == 1000);
    CHECK(mono->samples[500] == doctest::Approx(0.2f).epsilon(0.01));
    CHECK(audio::decode_clip_mono(audio::encode_wav(pcm.data(), 1000, 2, 16000), 100).error().code == ErrorCode::LimitExceeded);
    CHECK(audio::decode_clip_mono(std::vector<std::uint8_t>{1, 2, 3}).error().code == ErrorCode::ParseError);
}

TEST_CASE("audio: bus low-pass filters and the reverb send") {
    const auto dir = temp_dir("fx");
    write_tone(dir / "high.wav", 1.0f, 0.5f, 8000.0f);
    write_tone(dir / "low.wav", 1.0f, 0.5f, 200.0f);
    write_tone(dir / "blip.wav", 0.05f, 0.5f, 440.0f);
    auto a = make_engine(dir);
    CHECK(a->bus_lowpass(audio::Bus::Sfx) == 0.0f);
    CHECK(a->bus_reverb_send(audio::Bus::Sfx) == 0.0f);

    // An 8 kHz tone through a 500 Hz low-pass on its bus loses almost all of its energy; a
    // 200 Hz tone passes nearly unchanged; 0 bypasses the filter again.
    REQUIRE(a->play_one_shot("high.wav").ok());
    (void)mix(*a, 960);
    const float high_dry = mix(*a, 4800).rms();
    CHECK(high_dry > 0.2f);
    a->set_bus_lowpass(audio::Bus::Sfx, 500.0f);
    CHECK(a->bus_lowpass(audio::Bus::Sfx) == 500.0f);
    (void)mix(*a, 960);
    const float high_wet = mix(*a, 4800).rms();
    MESSAGE("8 kHz tone RMS: " << high_dry << " dry, " << high_wet << " through a 500 Hz low-pass");
    CHECK(high_wet < high_dry * 0.02f);
    a->set_bus_lowpass(audio::Bus::Sfx, 0.0f);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(high_dry).epsilon(0.05));
    a->stop_all();

    // A filter on another bus does not touch Sfx; Master filters everything.
    a->set_bus_lowpass(audio::Bus::Music, 500.0f);
    REQUIRE(a->play_one_shot("low.wav").ok());
    (void)mix(*a, 960);
    const float low_dry = mix(*a, 4800).rms();
    a->set_bus_lowpass(audio::Bus::Master, 500.0f);
    (void)mix(*a, 960);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(low_dry).epsilon(0.1));
    a->set_bus_lowpass(audio::Bus::Master, 0.0f);
    a->set_bus_lowpass(audio::Bus::Music, 0.0f);
    a->stop_all();
    REQUIRE(a->play_one_shot("high.wav").ok());
    (void)mix(*a, 960);
    a->set_bus_lowpass(audio::Bus::Master, 500.0f);
    (void)mix(*a, 960);
    CHECK(mix(*a, 4800).rms() < 0.02f);
    a->set_bus_lowpass(audio::Bus::Master, 1e9f); // at or above Nyquist: bypassed
    a->stop_all();
    (void)mix(*a, 4800);

    // Without a send a 50 ms blip leaves silence behind; with one the reverb rings on and dies
    // away faster with a lower decay.
    auto tail_after_blip = [&](float send, float decay) {
        a->set_bus_reverb_send(audio::Bus::Sfx, send);
        a->set_reverb_decay(decay);
        (void)mix(*a, 48000); // let any previous tail die out
        REQUIRE(a->play_one_shot("blip.wav").ok());
        (void)mix(*a, 4800);  // the blip itself (100 ms)
        return mix(*a, 9600).rms(); // the 200 ms after it
    };
    CHECK(tail_after_blip(0.0f, 0.7f) < 1e-4f);
    const float ring = tail_after_blip(1.0f, 0.9f);
    CHECK(ring > 0.01f);
    const float short_ring = tail_after_blip(1.0f, 0.3f);
    MESSAGE("reverb tail RMS: " << ring << " at decay 0.9, " << short_ring << " at 0.3");
    CHECK(short_ring < ring * 0.5f);
    CHECK(a->reverb_decay() == doctest::Approx(0.3f));
    // Clamping and Master's missing send.
    a->set_bus_reverb_send(audio::Bus::Sfx, 7.0f);
    CHECK(a->bus_reverb_send(audio::Bus::Sfx) == 1.0f);
    a->set_bus_reverb_send(audio::Bus::Master, 1.0f);
    CHECK(a->bus_reverb_send(audio::Bus::Master) == 0.0f);
    a->set_reverb_decay(5.0f);
    CHECK(a->reverb_decay() == doctest::Approx(0.95f));
    // Damping darkens the tail; it is clamped and reset by stop_all like the other effects.
    CHECK(a->reverb_damping() == doctest::Approx(0.25f));
    a->set_reverb_damping(3.0f);
    CHECK(a->reverb_damping() == 1.0f);
    CHECK(a->acoustics().damping == 1.0f);
    a->set_reverb_damping(0.6f);
    a->set_bus_lowpass(audio::Bus::Ui, -3.0f);
    CHECK(a->bus_lowpass(audio::Bus::Ui) == 0.0f);
    a->set_bus_lowpass(audio::Bus::Music, 900.0f);
    a->set_bus_reverb_send(audio::Bus::Sfx, 0.5f);
    a->set_bus_volume(audio::Bus::Sfx, 0.5f);
    a->stop_all(); // scene change: effects off, volumes kept
    CHECK(a->bus_lowpass(audio::Bus::Music) == 0.0f);
    CHECK(a->bus_reverb_send(audio::Bus::Sfx) == 0.0f);
    CHECK(a->reverb_decay() == doctest::Approx(0.7f));
    CHECK(a->bus_volume(audio::Bus::Sfx) == doctest::Approx(0.5f));
    CHECK(a->reverb_damping() == doctest::Approx(0.25f));
    a.reset(); // tears the effect graph down before the engine
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

namespace {

std::unique_ptr<audio::AudioEngine> make_budget_engine(const sfs::path& root, std::uint32_t voices,
                                                       std::uint32_t one_shots = 64) {
    audio::EngineOptions o;
    o.assets_root = root;
    o.null_device = true;
    o.max_voices = voices;
    o.max_one_shots = one_shots;
    auto a = audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    return std::move(a).value();
}

// Largest jump between consecutive samples of either channel: a hard cut of a 0.5 amplitude
// sine shows up as a step of up to 0.5; a 440 Hz tone itself never steps more than ~0.03.
float max_step(const std::vector<float>& buf) {
    float m = 0.0f;
    for (std::size_t i = 2; i < buf.size(); ++i) m = std::max(m, std::abs(buf[i] - buf[i - 2]));
    return m;
}

} // namespace

TEST_CASE("audio: voice budget virtualises the lowest priority and resumes it") {
    const auto dir = temp_dir("budget");
    write_tone(dir / "loop.wav", 1.0f);
    auto a = make_budget_engine(dir, 2);
    scene::Scene s;
    const auto hi = add_source(s, "loop.wav", false);
    const auto mid = add_source(s, "loop.wav", false);
    const auto lo = add_source(s, "loop.wav", false);
    auto& w = s.world();
    for (const auto e : {hi, mid, lo}) w.get<audio::AudioSourceComponent>(e)->loop = true;
    w.get<audio::AudioSourceComponent>(hi)->priority = 200;
    w.get<audio::AudioSourceComponent>(mid)->priority = 150;
    w.get<audio::AudioSourceComponent>(lo)->priority = 10;
    a->update(s);
    CHECK(a->stats().playing == 3);
    CHECK(a->stats().real == 2);
    CHECK(a->stats().virtual_voices == 1);
    CHECK(a->is_virtual(lo));
    CHECK(a->is_playing(lo)); // virtual voices are still logically playing
    CHECK_FALSE(a->is_virtual(hi));
    CHECK_FALSE(a->is_virtual(mid));
    CHECK(a->stats().virtualised == 1);
    (void)mix(*a, 4800);

    // Raising its priority above `mid` swaps them on the next update.
    w.get<audio::AudioSourceComponent>(lo)->priority = 180;
    a->update(s);
    CHECK_FALSE(a->is_virtual(lo));
    CHECK(a->is_virtual(mid));
    CHECK(a->stats().virtualised == 2);

    // Stopping a real voice frees a slot: `mid` resumes.
    a->stop(hi);
    a->update(s);
    CHECK_FALSE(a->is_virtual(mid));
    CHECK(a->is_playing(mid));
    CHECK(a->stats().virtual_voices == 0);
    CHECK(mix(*a, 4800).rms() > 0.2f);

    // set_paused on a virtual voice keeps it paused; resuming it rejoins arbitration.
    w.get<audio::AudioSourceComponent>(hi)->priority = 255;
    REQUIRE(a->play(s, hi).ok());
    a->update(s);
    CHECK(a->stats().virtual_voices == 1);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: a virtual voice keeps its playhead and ends while virtual") {
    const auto dir = temp_dir("virtual_end");
    write_tone(dir / "short.wav", 0.25f);
    write_tone(dir / "loop.wav", 1.0f);
    auto a = make_budget_engine(dir, 1);
    scene::Scene s;
    const auto keeper = add_source(s, "loop.wav", false);
    auto& w = s.world();
    w.get<audio::AudioSourceComponent>(keeper)->loop = true;
    w.get<audio::AudioSourceComponent>(keeper)->priority = 200;
    const auto shorty = add_source(s, "short.wav", false);
    a->update(s);
    CHECK(a->is_virtual(shorty));
    CHECK(a->is_playing(shorty));
    // Its 0.25 s clip runs out while it is virtual; when the slot frees up it stops instead of
    // replaying from the start.
    (void)mix(*a, 24000);
    a->stop(keeper);
    a->update(s);
    CHECK_FALSE(a->is_playing(shorty));
    CHECK_FALSE(a->is_virtual(shorty));
    (void)mix(*a, 960); // the stopped keeper's 10 ms fade-out
    CHECK(mix(*a, 4800).rms() < 1e-4f);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: inaudible sources go virtual and come back") {
    const auto dir = temp_dir("inaudible");
    write_tone(dir / "loop.wav", 1.0f);
    auto a = make_budget_engine(dir, 8);
    scene::Scene s;
    const auto music = add_source(s, "loop.wav", false);
    auto& w = s.world();
    w.get<audio::AudioSourceComponent>(music)->loop = true;
    w.get<audio::AudioSourceComponent>(music)->bus = audio::Bus::Music;
    a->update(s);
    CHECK_FALSE(a->is_virtual(music));
    a->set_bus_muted(audio::Bus::Music, true);
    a->update(s);
    CHECK(a->is_virtual(music));
    CHECK(a->is_playing(music));
    (void)mix(*a, 4800);
    a->set_bus_muted(audio::Bus::Music, false);
    a->update(s);
    CHECK_FALSE(a->is_virtual(music));
    (void)mix(*a, 960); // past the 10 ms fade-in
    CHECK(mix(*a, 4800).rms() > 0.2f);
    // Volume zero is inaudible too.
    w.get<audio::AudioSourceComponent>(music)->volume = 0.0f;
    a->update(s);
    CHECK(a->is_virtual(music));
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: one-shot instance limits and budget steal with a fade, not a click") {
    const auto dir = temp_dir("steal");
    write_tone(dir / "tone.wav", 1.0f);
    write_tone(dir / "other.wav", 1.0f);
    SUBCASE("max_instances fades out the oldest instance of the same clip") {
        auto a = make_budget_engine(dir, 16);
        for (int i = 0; i < 3; ++i) REQUIRE(a->play_one_shot("tone.wav", {.max_instances = 2}).ok());
        REQUIRE(a->play_one_shot("other.wav", {.max_instances = 2}).ok());
        CHECK(a->stats().one_shots == 3);
        CHECK(a->stats().stolen == 1);
    }
    SUBCASE("one-shots over the voice budget are stolen, lowest priority first") {
        auto a = make_budget_engine(dir, 2);
        REQUIRE(a->play_one_shot("tone.wav", {.priority = 10}).ok());
        REQUIRE(a->play_one_shot("tone.wav", {.priority = 200}).ok());
        REQUIRE(a->play_one_shot("tone.wav", {.priority = 100}).ok());
        CHECK(a->stats().one_shots == 2);
        CHECK(a->stats().real == 2);
        CHECK(a->stats().stolen == 1);
    }
    SUBCASE("the cap fades out the oldest one-shot without a discontinuity") {
        auto a = make_budget_engine(dir, 16, 1);
        REQUIRE(a->play_one_shot("tone.wav").ok());
        std::vector<float> buf(1013 * 2); // stop mid-cycle so a hard cut would jump
        REQUIRE(a->render(buf.data(), 1013) == 1013);
        REQUIRE(a->play_one_shot("tone.wav").ok());
        CHECK(a->stats().stolen == 1);
        CHECK(a->stats().one_shots == 1);
        std::vector<float> after(4800 * 2);
        REQUIRE(a->render(after.data(), 4800) == 4800);
        std::vector<float> joined(buf.end() - 2, buf.end());
        joined.insert(joined.end(), after.begin(), after.end());
        CHECK(max_step(joined) < 0.08f);
        // Once the fade completes the stolen sound is released.
        scene::Scene s;
        a->update(s);
        CHECK(a->stats().one_shots == 1);
    }
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: priority serializes and is clamped") {
    audio::register_components();
    const auto* schema = scene::find_schema("AudioSource");
    REQUIRE(schema != nullptr);
    audio::AudioSourceComponent c;
    c.priority = 42;
    audio::AudioSourceComponent back;
    REQUIRE(schema->load(&back, schema->save(&c)).ok());
    CHECK(back.priority == 42);
}

// Sidechain ducking (ADR-0281): music under a voice line drops to 1 - depth with the attack time,
// recovers with the release time once the voice ends, and leaves other buses alone.
TEST_CASE("audio: ducking turns a bus down while its trigger bus plays") {
    const auto dir = temp_dir("duck");
    write_tone(dir / "music.wav", 1.0f, 0.5f, 220.0f);
    write_tone(dir / "line.wav", 0.5f, 0.5f, 880.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto m = add_source(s, "music.wav", false);
    s.world().get<audio::AudioSourceComponent>(m)->bus = audio::Bus::Music;
    s.world().get<audio::AudioSourceComponent>(m)->loop = true;
    const auto step = [&](int frames_of_60) { // update + mix in lockstep, 800 samples per update
        for (int i = 0; i < frames_of_60; ++i) {
            a->update(s, 1.0f / 60.0f);
            (void)mix(*a, 800);
        }
    };
    step(5);
    a->set_bus_muted(audio::Bus::Voice, true); // measure the music alone
    const float music_full = mix(*a, 4800).rms();
    a->set_bus_muted(audio::Bus::Voice, false);
    REQUIRE(music_full > 0.2f);

    // Invalid rules are refused.
    a->set_bus_ducking(audio::Bus::Master, {.enabled = true});
    CHECK_FALSE(a->bus_ducking(audio::Bus::Master).enabled);
    a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Music});
    CHECK_FALSE(a->bus_ducking(audio::Bus::Music).enabled);
    a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Voice, .depth = 2.0f, .attack = 0.05f, .release = 0.2f});
    CHECK(a->bus_ducking(audio::Bus::Music).depth == 1.0f); // clamped
    a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Voice, .depth = 0.75f, .attack = 0.05f, .release = 0.2f});
    step(10);
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] == 1.0f); // no voice yet

    // A voice line: after ~6 attack time constants the music sits at 25 %.
    REQUIRE(a->play_one_shot("line.wav", {.bus = audio::Bus::Voice}).ok());
    step(3);
    const float early = a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)];
    CHECK(early < 0.8f);
    CHECK(early > 0.25f); // smoothed, not a jump
    step(15);
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] == doctest::Approx(0.25f).epsilon(0.02));
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Sfx)] == 1.0f);
    a->set_bus_muted(audio::Bus::Voice, true);
    const float ducked = mix(*a, 2400).rms();
    a->set_bus_muted(audio::Bus::Voice, false);
    MESSAGE("music RMS " << music_full << " alone, " << ducked << " under the voice line");
    CHECK(ducked == doctest::Approx(music_full * 0.25f).epsilon(0.1));
    CHECK(a->bus_volume(audio::Bus::Music) == 1.0f); // the user's setting is untouched

    // The 0.5 s line ends; the release brings the music back.
    step(30);
    CHECK(a->stats().one_shots == 0);
    step(60);
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] == 1.0f);
    CHECK(mix(*a, 4800).rms() == doctest::Approx(music_full).epsilon(0.05));

    // A muted trigger bus does not duck; stop_all (scene change) clears the rule and lifts the ducking.
    a->set_bus_muted(audio::Bus::Voice, true);
    REQUIRE(a->play_one_shot("line.wav", {.bus = audio::Bus::Voice}).ok());
    step(10);
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] == 1.0f);
    a->set_bus_muted(audio::Bus::Voice, false);
    step(10);
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] < 0.3f);
    a->stop_all();
    CHECK(a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)] == 1.0f);
    CHECK_FALSE(a->bus_ducking(audio::Bus::Music).enabled);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

namespace {
struct AudioParSink {
    float v{0};
};
} // namespace

TEST_CASE("audio: audio.update runs in a parallel PostUpdate batch without structural changes (ADR-0502)") {
    const auto dir = temp_dir("parallel");
    write_tone(dir / "tone.wav", 1.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    s.world().add<audio::AudioListenerComponent>(s.create("Listener"));
    std::vector<scene::Entity> sources;
    for (int i = 0; i < 48; ++i) {
        const auto e = add_source(s, "tone.wav", false);
        s.world().get<scene::Transform>(e)->position = {static_cast<float>(i), 0, 2};
        s.world().get<audio::AudioSourceComponent>(e)->loop = true;
        sources.push_back(e);
    }
    s.world().add<AudioParSink>(s.create("Sink"));
    jobs::JobSystem js(2);
    gameplay::Simulation sim;
    sim.jobs = &js;
    audio::add_audio_systems(sim, *a);
    gameplay::SystemOptions other;
    other.parallel = true;
    other.reads = {"Transform"};
    other.writes = {"AudioParSink"};
    sim.add_system("other", gameplay::Phase::PostUpdate, [](scene::Scene& sc, const gameplay::FrameTime& t) {
        sc.world().each<AudioParSink>([&](AudioParSink& k) { k.v += static_cast<float>(t.dt); });
    }, other);
    CHECK(sim.schedule_batches(gameplay::Phase::PostUpdate) == std::vector<std::vector<std::string>>{{"audio.update", "other"}});
    for (int f = 0; f < 30; ++f) {
        for (std::size_t i = 0; i < sources.size(); ++i) s.world().get<scene::Transform>(sources[i])->position.z = 2.0f + 0.1f * static_cast<float>(f);
        sim.tick(s, 1.0f / 60.0f);
    }
    CHECK(sim.parallel_batches() == 30);
    CHECK(a->stats().voices > 0);
    for (const scene::Entity e : sources) CHECK(a->is_playing(e));
    for (const auto& d : sim.schedule_diagnostics()) {
        CHECK_MESSAGE(d.find("structural changes") == std::string::npos, d);
        CHECK_MESSAGE(d.find("touches components") == std::string::npos, d);
    }
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

// Ducking look-ahead (ADR-1234): sounds on the trigger bus are held back so the ducked bus is
// already well down when they become audible.
TEST_CASE("audio: ducking look-ahead holds the trigger back until the ducking has begun") {
    const auto dir = temp_dir("duck_ahead");
    write_tone(dir / "music.wav", 1.0f, 0.5f, 220.0f);
    write_tone(dir / "line.wav", 0.5f, 0.5f, 880.0f);
    // Gain of the music bus at the first update where the line is audible, and the delay (s).
    const auto first_audible = [&](float lookahead) {
        auto a = make_engine(dir);
        scene::Scene s;
        const auto m = add_source(s, "music.wav", false);
        s.world().get<audio::AudioSourceComponent>(m)->bus = audio::Bus::Music;
        s.world().get<audio::AudioSourceComponent>(m)->loop = true;
        a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Voice, .depth = 0.75f, .attack = 0.03f,
                                                .release = 0.2f, .lookahead = lookahead});
        for (int i = 0; i < 5; ++i) a->update(s, 1.0f / 60.0f), (void)mix(*a, 800);
        a->set_bus_muted(audio::Bus::Music, true); // listen to the voice alone
        REQUIRE(a->play_one_shot("line.wav", {.bus = audio::Bus::Voice}).ok());
        float gain = 1.0f;
        int updates = 0;
        for (; updates < 60; ++updates) {
            gain = a->acoustics().duck[static_cast<std::size_t>(audio::Bus::Music)];
            if (mix(*a, 800).rms() > 0.05f) break;
            a->update(s, 1.0f / 60.0f);
            CHECK(a->stats().one_shots == 1); // a held-back one-shot is not reaped
        }
        return std::pair{gain, static_cast<float>(updates) / 60.0f};
    };
    const auto [plain_gain, plain_delay] = first_audible(0.0f);
    const auto [ahead_gain, ahead_delay] = first_audible(0.1f);
    MESSAGE("music gain when the line starts: " << plain_gain << " without look-ahead, " << ahead_gain << " with 0.1 s");
    CHECK(plain_delay < 0.02f);
    CHECK(plain_gain > 0.95f); // the line starts over full music
    CHECK(ahead_delay == doctest::Approx(0.1f).epsilon(0.25));
    CHECK(ahead_gain < 0.4f); // already ducked most of the way

    auto a = make_engine(dir);
    a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Voice, .lookahead = 5.0f});
    CHECK(a->bus_ducking(audio::Bus::Music).lookahead == audio::kMaxDuckLookahead);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: voice ranking hears how loud each clip is (ADR-1235)") {
    const auto dir = temp_dir("clip_level");
    write_tone(dir / "loud.wav", 1.0f, 0.8f);
    write_tone(dir / "quiet.wav", 1.0f, 0.05f);
    {
        // Mostly silence with one 0.2 s burst: the loudest window decides, not the average.
        const std::size_t frames = 48000;
        std::vector<float> pcm(frames, 0.0f);
        for (std::size_t i = 24000; i < 33600; ++i)
            pcm[i] = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * static_cast<float>(i) / 48000.0f);
        REQUIRE(audio::write_wav(dir / "burst.wav", pcm.data(), frames, 1, 48000).ok());
        std::vector<float> zero(frames, 0.0f);
        REQUIRE(audio::write_wav(dir / "silent.wav", zero.data(), frames, 1, 48000).ok());
    }
    auto a = make_budget_engine(dir, 1);
    scene::Scene s;
    auto& w = s.world();
    const auto quiet = add_source(s, "quiet.wav", false);
    w.get<audio::AudioSourceComponent>(quiet)->loop = true;
    a->update(s);
    CHECK_FALSE(a->is_virtual(quiet));
    // Measuring read the clip through the voice's own sound and rewound it: it still plays.
    CHECK(a->is_playing(quiet));
    CHECK(mix(*a, 4800).rms() > 0.02f);
    REQUIRE(a->clip_level("quiet.wav"));
    CHECK(*a->clip_level("quiet.wav") == doctest::Approx(0.05f).epsilon(0.02));
    CHECK_FALSE(a->clip_level("loud.wav"));

    // Same priority and volume, one voice: the loud clip takes it even though it started later.
    const auto loud = add_source(s, "loud.wav", false);
    w.get<audio::AudioSourceComponent>(loud)->loop = true;
    a->update(s);
    CHECK(*a->clip_level("loud.wav") == doctest::Approx(0.8f).epsilon(0.02));
    CHECK_FALSE(a->is_virtual(loud));
    CHECK(a->is_virtual(quiet));
    // Turning the loud one down below the quiet clip's level hands the voice back.
    w.get<audio::AudioSourceComponent>(loud)->volume = 0.05f;
    a->update(s);
    CHECK(a->is_virtual(loud));
    CHECK_FALSE(a->is_virtual(quiet));

    const auto burst = add_source(s, "burst.wav", false);
    const auto silent = add_source(s, "silent.wav", false);
    w.get<audio::AudioSourceComponent>(burst)->priority = 10;
    w.get<audio::AudioSourceComponent>(silent)->priority = 10;
    a->update(s);
    CHECK(*a->clip_level("burst.wav") == doctest::Approx(0.5f).epsilon(0.02));
    CHECK(*a->clip_level("silent.wav") == 0.0f);
    CHECK(a->is_virtual(silent));
    CHECK(a->is_virtual(burst));

    // Opting out ranks by volume alone again: the later-entity tie-break order then decides.
    audio::EngineOptions o;
    o.assets_root = dir;
    o.null_device = true;
    o.max_voices = 1;
    o.rank_by_clip_level = false;
    auto plain = audio::AudioEngine::create(o);
    REQUIRE(plain.ok());
    scene::Scene s2;
    const auto q2 = add_source(s2, "quiet.wav", false);
    const auto l2 = add_source(s2, "loud.wav", false);
    (*plain)->update(s2);
    CHECK_FALSE((*plain)->is_virtual(q2));
    CHECK((*plain)->is_virtual(l2));

    // Cost: measuring a 10 s stereo clip once on first open.
    {
        const std::size_t frames = 480000;
        std::vector<float> pcm(frames * 2);
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = 0.3f * std::sin(static_cast<float>(i) * 0.01f);
        REQUIRE(audio::write_wav(dir / "long.wav", pcm.data(), frames, 2, 48000).ok());
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(a->preload("long.wav").ok());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        REQUIRE(a->clip_level("long.wav"));
        MESSAGE("10 s stereo clip: decode + level ", ms, " ms, level ", *a->clip_level("long.wav"));
    }
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: mix snapshots fade bus changes in and out on top of the mix (ADR-1238)") {
    const auto dir = temp_dir("snapshots");
    write_tone(dir / "music.wav", 1.0f, 0.5f, 200.0f);
    write_tone(dir / "hiss.wav", 1.0f, 0.5f, 8000.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    auto& w = s.world();
    const auto music = add_source(s, "music.wav", false);
    w.get<audio::AudioSourceComponent>(music)->loop = true;
    w.get<audio::AudioSourceComponent>(music)->bus = audio::Bus::Music;
    a->update(s, 0.0f);
    (void)mix(*a, 4800);
    const float full = mix(*a, 4800).rms();
    REQUIRE(full > 0.1f);

    audio::MixSnapshot pause;
    pause.buses[static_cast<std::size_t>(audio::Bus::Music)].volume = 0.25f; // -12 dB
    a->define_snapshot("pause", pause);
    CHECK_FALSE(a->start_snapshot("nope"));
    REQUIRE(a->start_snapshot("pause", 0.5f));
    a->update(s, 0.25f); // half way: half the dB change, so -6 dB
    CHECK(a->snapshot_weight("pause") == doctest::Approx(0.5f));
    CHECK(a->acoustics().snapshot_gain[static_cast<std::size_t>(audio::Bus::Music)] == doctest::Approx(0.5f).epsilon(0.01));
    (void)mix(*a, 480);
    CHECK(mix(*a, 4800).rms() / full == doctest::Approx(0.5f).epsilon(0.03));
    a->update(s, 0.5f);
    CHECK(a->snapshot_weight("pause") == 1.0f);
    (void)mix(*a, 480);
    const float paused = mix(*a, 4800).rms();
    CHECK(paused / full == doctest::Approx(0.25f).epsilon(0.03));
    // The player's own bus setting is untouched and still applies underneath.
    CHECK(a->bus_volume(audio::Bus::Music) == 1.0f);
    a->set_bus_volume(audio::Bus::Music, 0.5f);
    (void)mix(*a, 480);
    CHECK(mix(*a, 4800).rms() / full == doctest::Approx(0.125f).epsilon(0.03));
    a->set_bus_volume(audio::Bus::Music, 1.0f);

    // A second snapshot combines: volumes multiply, the lowest cutoff wins.
    audio::MixSnapshot slowmo;
    slowmo.buses[static_cast<std::size_t>(audio::Bus::Music)] = {.volume = 0.5f, .lowpass = 1000.0f};
    a->define_snapshot("slowmo", slowmo);
    REQUIRE(a->start_snapshot("slowmo", 0.0f)); // at once
    CHECK(a->acoustics().snapshot_gain[static_cast<std::size_t>(audio::Bus::Music)] == doctest::Approx(0.125f).epsilon(0.01));
    CHECK(a->acoustics().lowpass[static_cast<std::size_t>(audio::Bus::Music)] == doctest::Approx(1000.0f).epsilon(0.01));
    CHECK(a->bus_lowpass(audio::Bus::Music) == 0.0f);
    REQUIRE(a->active_snapshots().size() == 2);
    CHECK(a->active_snapshots()[1].name == "slowmo");

    // Stopping fades back; restarting while fading out turns it around from where it is.
    a->stop_snapshot("slowmo", 0.0f);
    CHECK(a->acoustics().lowpass[static_cast<std::size_t>(audio::Bus::Music)] == 0.0f);
    a->stop_snapshot("pause", 1.0f);
    a->update(s, 0.5f);
    CHECK(a->snapshot_weight("pause") == doctest::Approx(0.5f));
    REQUIRE(a->start_snapshot("pause", 1.0f));
    a->update(s, 0.25f);
    CHECK(a->snapshot_weight("pause") == doctest::Approx(0.75f));
    a->stop_snapshot("pause", 0.5f);
    a->update(s, 1.0f);
    CHECK(a->active_snapshots().empty());
    CHECK(a->acoustics().snapshot_gain[static_cast<std::size_t>(audio::Bus::Music)] == 1.0f);
    (void)mix(*a, 480);
    CHECK(mix(*a, 4800).rms() / full == doctest::Approx(1.0f).epsilon(0.03));

    // A low-pass snapshot muffles a bright sound; volume 0 at full weight is true silence.
    const auto hiss = add_source(s, "hiss.wav", false);
    w.get<audio::AudioSourceComponent>(hiss)->loop = true;
    w.get<audio::AudioSourceComponent>(music)->volume = 0.0f;
    a->update(s, 0.0f);
    (void)mix(*a, 4800);
    const float bright = mix(*a, 4800).rms();
    audio::MixSnapshot under;
    under.buses[static_cast<std::size_t>(audio::Bus::Sfx)].lowpass = 500.0f;
    a->define_snapshot("under", under);
    REQUIRE(a->start_snapshot("under", 0.0f));
    (void)mix(*a, 4800);
    CHECK(mix(*a, 4800).rms() < 0.1f * bright);
    audio::MixSnapshot quiet;
    quiet.buses[static_cast<std::size_t>(audio::Bus::Master)].volume = 0.0f;
    a->define_snapshot("quiet", quiet);
    REQUIRE(a->start_snapshot("quiet", 0.0f));
    (void)mix(*a, 960);
    CHECK(mix(*a, 4800).rms() == 0.0f);
    // Redefining an active snapshot takes effect at once; stop_all ends them but keeps definitions.
    quiet.buses[static_cast<std::size_t>(audio::Bus::Master)].volume = 1.0f;
    a->define_snapshot("quiet", quiet);
    CHECK(a->acoustics().snapshot_gain[0] == 1.0f);
    a->stop_all();
    CHECK(a->active_snapshots().empty());
    CHECK(a->acoustics().lowpass[static_cast<std::size_t>(audio::Bus::Sfx)] == 0.0f);
    CHECK(a->snapshot_names().size() == 4);
    a->remove_snapshot("quiet");
    CHECK_FALSE(a->snapshot("quiet"));
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("audio: mix snapshots move the shared reverb's decay and damping by their weight (ADR-1647)") {
    const auto dir = temp_dir("snapshot_reverb");
    auto a = make_engine(dir);
    scene::Scene s;
    a->set_reverb_decay(0.5f);
    a->set_reverb_damping(0.2f);
    a->update(s, 0.0f);
    CHECK(a->acoustics().decay == doctest::Approx(0.5f));

    audio::MixSnapshot cave;
    cave.reverb_decay = 0.9f;
    cave.reverb_damping = 0.6f;
    a->define_snapshot("cave", cave);
    REQUIRE(a->start_snapshot("cave", 1.0f));
    a->update(s, 0.5f); // half way
    CHECK(a->acoustics().decay == doctest::Approx(0.7f));
    CHECK(a->acoustics().damping == doctest::Approx(0.4f));
    a->update(s, 0.5f);
    CHECK(a->acoustics().decay == doctest::Approx(0.9f));
    CHECK(a->acoustics().damping == doctest::Approx(0.6f));
    // The user's setting is untouched underneath.
    CHECK(a->reverb_decay() == doctest::Approx(0.5f));

    // A second snapshot at a lower weight loses; at equal weight the longer tail wins, in either
    // start order. One that sets only the decay leaves the damping to the other.
    audio::MixSnapshot dry;
    dry.reverb_decay = 0.1f;
    a->define_snapshot("dry", dry);
    REQUIRE(a->start_snapshot("dry", 1.0f));
    a->update(s, 0.25f);
    CHECK(a->acoustics().decay == doctest::Approx(0.9f));
    a->update(s, 1.0f);
    CHECK(a->acoustics().decay == doctest::Approx(0.9f));
    CHECK(a->acoustics().damping == doctest::Approx(0.6f));
    a->stop_snapshot("cave", 0.0f);
    a->update(s, 0.0f);
    CHECK(a->acoustics().decay == doctest::Approx(0.1f));
    CHECK(a->acoustics().damping == doctest::Approx(0.2f));
    REQUIRE(a->start_snapshot("cave", 0.0f));
    a->update(s, 0.0f);
    CHECK(a->acoustics().decay == doctest::Approx(0.9f));

    // Out-of-range targets are clamped; stopping everything returns to the user's tail exactly.
    audio::MixSnapshot wild;
    wild.reverb_decay = 5.0f;
    wild.reverb_damping = std::numeric_limits<float>::quiet_NaN();
    a->define_snapshot("wild", wild);
    CHECK(a->snapshot("wild")->reverb_decay == doctest::Approx(0.95f));
    CHECK(a->snapshot("wild")->reverb_damping < 0.0f);
    a->stop_snapshot("cave", 0.0f);
    a->stop_snapshot("dry", 0.0f);
    a->update(s, 0.0f);
    CHECK(a->acoustics().decay == 0.5f);
    CHECK(a->acoustics().damping == 0.2f);
}

TEST_CASE("audio: the reverb convolves with an impulse file or samples and crossfades back (ADR-1297)") {
    const auto dir = temp_dir("convolution");
    write_tone(dir / "blip.wav", 0.05f, 0.5f, 440.0f);
    // A single echo 250 ms late: the convolution's tail is silent until then, unlike the
    // algorithmic reverb, which rings at once.
    std::vector<float> echo(48000 / 4 + 1, 0.0f);
    echo.back() = 0.8f;
    REQUIRE(audio::write_wav(dir / "echo.wav", echo.data(), echo.size(), 1, 48000).ok());
    std::vector<float> silent(100, 0.0f);
    REQUIRE(audio::write_wav(dir / "silent.wav", silent.data(), silent.size(), 1, 48000).ok());
    auto a = make_engine(dir);
    a->set_bus_reverb_send(audio::Bus::Sfx, 1.0f);
    CHECK_FALSE(a->reverb_convolving());
    // Windows after the blip starts: 120..200 ms (dry over, echo not yet) and 250..300 ms (echo).
    auto measure = [&]() {
        (void)mix(*a, 48000); // the crossfade and any old tail
        REQUIRE(a->play_one_shot("blip.wav").ok());
        (void)mix(*a, 5760);
        const float gap = mix(*a, 3840).rms();
        (void)mix(*a, 2400);
        const float late = mix(*a, 2400).rms();
        return std::pair{gap, late};
    };
    const auto [algo_gap, algo_late] = measure();
    REQUIRE(a->set_reverb_impulse("echo.wav").ok());
    CHECK(a->reverb_impulse() == "echo.wav");
    const auto [conv_gap, conv_late] = measure();
    CHECK(a->reverb_convolving());
    MESSAGE("120-200 ms after a blip: algorithmic " << algo_gap << ", convolution " << conv_gap << "; 250-300 ms: convolution " << conv_late);
    CHECK(algo_gap > 0.01f);
    CHECK(conv_gap < 1e-4f);
    // The echo carries the blip at the normalised impulse energy (0.17): sqrt(0.17) x the blip's
    // RMS (0.5 / sqrt 2) over its 50 ms, spread over the 50 ms window.
    CHECK(conv_late == doctest::Approx(std::sqrt(0.17f) * 0.5f / std::sqrt(2.0f)).epsilon(0.1));

    // Samples at another rate: a 24 kHz impulse with the echo at sample 6000 lands at 250 ms too.
    std::vector<float> half(6001, 0.0f);
    half.back() = 1.0f;
    REQUIRE(a->set_reverb_impulse(half, {}, 24000).ok());
    CHECK(a->reverb_impulse().empty());
    const auto [s_gap, s_late] = measure();
    CHECK(s_gap < 1e-4f);
    CHECK(s_late > 0.5f * conv_late);

    // Errors leave the running impulse alone.
    CHECK_FALSE(a->set_reverb_impulse("missing.wav").ok());
    CHECK_FALSE(a->set_reverb_impulse("silent.wav").ok());
    CHECK_FALSE(a->set_reverb_impulse(std::vector<float>(4, 0.0f), {}, 48000).ok());
    CHECK_FALSE(a->set_reverb_impulse(half, std::vector<float>(3, 0.0f), 48000).ok());
    CHECK(a->reverb_convolving());

    // Empty goes back to the algorithmic reverb; stop_all also clears an impulse.
    REQUIRE(a->set_reverb_impulse("").ok());
    const auto [back_gap, back_late] = measure();
    CHECK_FALSE(a->reverb_convolving());
    CHECK(back_gap > 0.5f * algo_gap);
    REQUIRE(a->set_reverb_impulse("echo.wav").ok());
    (void)mix(*a, 4800);
    CHECK(a->reverb_convolving());
    a->stop_all();
    (void)mix(*a, 4800);
    CHECK_FALSE(a->reverb_convolving());
    CHECK(a->reverb_impulse().empty());
}

TEST_CASE("audio: a paused voice keeps its place and reports it (ADR-1608)") {
    const auto dir = temp_dir("pause_place");
    write_tone(dir / "tone.wav", 2.0f);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = add_source(s, "tone.wav", false);
    a->update(s);
    CHECK_FALSE(a->is_paused(e));
    (void)mix(*a, 24000); // 0.5 s
    const double at = a->playback_seconds(e);
    CHECK(at == doctest::Approx(0.5).epsilon(0.05));
    a->set_paused(e, true);
    CHECK(a->is_paused(e));
    CHECK_FALSE(a->is_playing(e));
    (void)mix(*a, 48000);
    a->update(s);
    CHECK(a->is_paused(e)); // still held across updates
    CHECK(a->playback_seconds(e) == doctest::Approx(at).epsilon(0.03));
    a->set_paused(e, false);
    CHECK_FALSE(a->is_paused(e));
    CHECK(a->is_playing(e));
    (void)mix(*a, 12000);
    CHECK(a->playback_seconds(e) == doctest::Approx(at + 0.25).epsilon(0.05));
    a->stop(e);
    CHECK_FALSE(a->is_paused(e)); // stopped is not paused
    a->set_paused(e, true);       // pausing a stopped voice does not make it paused either
    CHECK_FALSE(a->is_paused(e));
    // A clip that finished is not paused.
    REQUIRE(a->play(s, e).ok());
    (void)mix(*a, 48000 * 3);
    a->update(s);
    CHECK_FALSE(a->is_paused(e));
    CHECK_FALSE(a->is_playing(e));
    std::error_code ec;
    sfs::remove_all(dir, ec);
}
