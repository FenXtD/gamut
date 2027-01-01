// SPDX-License-Identifier: Apache-2.0
// Microphone voice activity detection (ADR-0393): synthetic rooms and voices through the detector,
// and the engine's microphone refusing to open in a run without devices.
#include "doctest.h"
#include "gamut/audio/audio.hpp"
#include "gamut/audio/microphone.hpp"

#include <atomic>
#include <cmath>
#include <ostream>
#include <thread>
#include <numbers>
#include <random>
#include <vector>

using gamut::audio::VoiceDetector;
using gamut::audio::VoiceDetectorSettings;

namespace {

constexpr std::uint32_t kRate = 16000;

// Steady room noise: white noise at `rms` (linear).
std::vector<float> noise(float seconds, float rms, std::uint32_t seed = 7) {
    std::mt19937 g(seed);
    std::normal_distribution<float> n(0.0f, rms);
    std::vector<float> x(static_cast<std::size_t>(seconds * kRate));
    for (auto& v : x) v = n(g);
    return x;
}

// A crude voice over the room: a 140 Hz buzz with harmonics, syllables at 4 Hz with short dips
// between them (as real speech has), added to `room`.
std::vector<float> voice(float seconds, float amp, float room_rms, std::uint32_t seed = 11) {
    auto x = noise(seconds, room_rms, seed);
    const float tau = 2.0f * std::numbers::pi_v<float>;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float syl = std::max(0.0f, std::sin(tau * 4.0f * t));
        float buzz = 0;
        for (int h = 1; h <= 6; ++h) buzz += std::sin(tau * 140.0f * h * t) / static_cast<float>(h);
        x[i] += amp * std::sqrt(syl) * buzz * 0.5f;
    }
    return x;
}

struct Trace {
    float on{-1}, off{-1};
};

// Feeds `x` in 256-sample blocks starting at `t0` seconds, noting when speaking turns on and off.
Trace run(VoiceDetector& d, const std::vector<float>& x, float t0) {
    Trace tr;
    bool was = d.activity().speaking;
    for (std::size_t i = 0; i < x.size(); i += 256) {
        const std::size_t n = std::min<std::size_t>(256, x.size() - i);
        d.feed(x.data() + i, n, kRate);
        const bool now = d.activity().speaking;
        const float t = t0 + static_cast<float>(i + n) / kRate;
        if (now && !was && tr.on < 0) tr.on = t;
        if (!now && was && tr.off < 0) tr.off = t;
        was = now;
    }
    return tr;
}

} // namespace

TEST_CASE("microphone: silence and steady room noise are never speech") {
    VoiceDetector d;
    std::vector<float> zero(kRate, 0.0f);
    run(d, zero, 0);
    CHECK_FALSE(d.activity().speaking);
    CHECK(d.activity().level_db == doctest::Approx(-100.0f));
    CHECK(d.activity().seconds == doctest::Approx(1.0).epsilon(0.01));
    VoiceDetector room;
    const auto tr = run(room, noise(4.0f, 0.01f), 0);
    CHECK(tr.on < 0);
    CHECK(room.activity().utterances == 0);
    CHECK(room.activity().floor_db < room.activity().level_db);
}

TEST_CASE("microphone: a voice over room noise turns on quickly and off after the hangover") {
    VoiceDetector d;
    run(d, noise(2.0f, 0.01f), 0);  // about -40 dBFS
    CHECK(d.activity().floor_db == doctest::Approx(-45.0f).epsilon(0.15));
    const auto talk = run(d, voice(1.2f, 0.2f, 0.01f), 2.0f);
    REQUIRE(talk.on > 0);
    CHECK(talk.on - 2.0f < 0.12f);         // onset (60 ms) plus one block and the first rising syllable
    CHECK(talk.off < 0);                     // gaps between syllables stay inside the hangover
    CHECK(d.activity().speaking);
    CHECK(d.activity().speech_seconds > 1.0f);
    const auto after = run(d, noise(1.0f, 0.01f, 3), 3.2f);
    REQUIRE(after.off > 0);
    CHECK(after.off - 3.2f < 0.40f);         // 300 ms hangover, starting from the last syllable
    CHECK(d.activity().utterances == 1);
    CHECK(d.activity().last_utterance_seconds == doctest::Approx(1.15f).epsilon(0.15));
    // The floor did not learn the voice.
    CHECK(d.activity().floor_db < -40.0f);
}

TEST_CASE("microphone: clicks are too short and a quiet whisper is below the threshold") {
    VoiceDetector d;
    run(d, noise(1.0f, 0.001f), 0);
    std::vector<float> click(320, 0.0f);  // 20 ms
    for (std::size_t i = 0; i < click.size(); ++i) click[i] = (i % 2 ? 0.5f : -0.5f);
    const auto c = run(d, click, 1.0f);
    CHECK(c.on < 0);
    run(d, noise(0.5f, 0.001f), 1.02f);
    // About -68 dBFS: well above this very quiet room, but under min_db (-50).
    const auto w = run(d, voice(1.0f, 0.0004f, 0.001f), 1.52f);
    CHECK(w.on < 0);
    // A lower threshold hears it.
    VoiceDetectorSettings s;
    s.min_db = -80.0f;
    VoiceDetector keen(s);
    run(keen, noise(1.0f, 0.0001f), 0);
    CHECK(run(keen, voice(1.0f, 0.004f, 0.0001f), 1.0f).on > 0);
}

TEST_CASE("microphone: a fan switching on becomes the floor within the window") {
    VoiceDetector d;
    run(d, noise(2.0f, 0.001f), 0);  // quiet room, about -60 dBFS
    const auto fan = run(d, noise(6.0f, 0.03f, 5), 2.0f);  // about -30 dBFS from now on
    // It may look like speech for a moment, but not for longer than the 3 s window and hangover.
    if (fan.on > 0) {
        REQUIRE(fan.off > 0);
        CHECK(fan.off - 2.0f < 3.6f);
    }
    CHECK_FALSE(d.activity().speaking);
    CHECK(d.activity().floor_db > -40.0f);
    // Someone speaking over the fan is still heard.
    CHECK(run(d, voice(1.0f, 0.5f, 0.03f), 8.0f).on > 0);
}

TEST_CASE("microphone: sample rate, blocks and bad samples") {
    // The same voice at 48 kHz, fed one sample at a time, is detected like at 16 kHz.
    VoiceDetector d;
    std::vector<float> x(48000 / 2, 0.0f);
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = 0.2f * std::sin(2.0f * std::numbers::pi_v<float> * 300.0f * i / 48000.0f);
    std::vector<float> room(48000, 0.0f);
    d.feed(room.data(), room.size(), 48000);
    for (float v : x) d.feed(&v, 1, 48000);
    CHECK(d.activity().speaking);
    CHECK(d.activity().level_db == doctest::Approx(-17.5f).epsilon(0.05));  // 0.2 peak sine: -17 dB RMS, -0.5 dB from the 100 Hz high-pass
    // NaN and infinity count as silence instead of poisoning the levels.
    std::vector<float> bad(1600, std::nanf(""));
    bad[5] = INFINITY;
    d.feed(bad.data(), bad.size(), 48000);
    CHECK(std::isfinite(d.activity().level_db));
    CHECK(std::isfinite(d.activity().floor_db));
    d.reset();
    CHECK(d.activity().seconds == 0.0);
    CHECK_FALSE(d.activity().speaking);
}

TEST_CASE("microphone: the engine never opens one without devices, but accepts fed samples") {
    gamut::audio::EngineOptions o;
    o.null_device = true;
    auto a = gamut::audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    auto& mic = (*a)->microphone();
    CHECK_FALSE(mic.active());
    const auto st = mic.start();
    REQUIRE_FALSE(st.ok());
    CHECK(st.error().message.find("microphone") != std::string::npos);
    CHECK_FALSE(mic.active());
    const auto v = voice(0.5f, 0.3f, 0.001f);
    mic.feed(v.data(), v.size(), kRate);
    CHECK(mic.active());
    CHECK(mic.state().voice.speaking);
    mic.stop();
    CHECK_FALSE(mic.active());
    CHECK_FALSE(mic.state().voice.speaking);
}

TEST_CASE("microphone: the real-time feed never blocks and analyses every sample in order (ADR-1300)") {
    // Reference: the same signal through the blocking feed().
    const auto v = voice(2.0f, 0.3f, 0.001f, 23);
    gamut::audio::Microphone reference;
    for (std::size_t i = 0; i < v.size(); i += 160) reference.feed(v.data() + i, std::min<std::size_t>(160, v.size() - i), kRate);
    const auto want = reference.state().voice;
    REQUIRE(want.utterances + (want.speaking ? 1u : 0u) > 0);

    // The real-time path, with another thread reading state() (and so holding the detector) as
    // fast as it can: every call either analyses or queues, results are identical, nothing drops.
    gamut::audio::Microphone mic;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)mic.state();
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    // Feed only once the reader runs: on a loaded machine it might otherwise not be scheduled until
    // all two seconds of audio (a few milliseconds of work) have gone through (ADR-1326).
    while (reads.load(std::memory_order_relaxed) == 0) std::this_thread::yield();
    for (std::size_t i = 0; i < v.size(); i += 160) mic.feed_realtime(v.data() + i, std::min<std::size_t>(160, v.size() - i), kRate);
    stop = true;
    reader.join();
    mic.feed_realtime(v.data(), 0, kRate); // empty calls are ignored...
    const float tail = 0.0f;
    mic.feed_realtime(&tail, 1, kRate);    // ...a real one flushes any backlog
    const auto got = mic.state().voice;
    CHECK(reads.load() > 0);
    CHECK(mic.realtime_dropped() == 0);
    CHECK(got.utterances == want.utterances);
    CHECK(got.speaking == want.speaking);
    CHECK(std::abs(got.seconds - want.seconds) < 0.011); // the extra sample can complete a frame at most
    CHECK(std::abs(got.floor_db - want.floor_db) < 0.5f);
}
