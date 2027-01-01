// SPDX-License-Identifier: Apache-2.0
// Live face capture (ADR-1162): Live Link Face v6 packets, recording and the UDP receiver.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/live_face.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using namespace gamut::anatomy::capture;

namespace {

std::size_t expr(std::string_view name) {
    const auto names = expression_names();
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return i;
    return names.size();
}

LiveFaceFrame sample(std::int32_t frame, float phase) {
    LiveFaceFrame f;
    f.device_id = "0A1B2C3D-0000-4000-8000-00000000CAFE";
    f.subject = "iPhone";
    f.frame = frame;
    f.rate_numerator = 60;
    f.tracked = true;
    for (std::size_t i = 0; i < f.weights.size(); ++i) f.weights[i] = 0.5f + 0.5f * std::sin(phase + float(i));
    f.weights[expr("jawOpen")] = 0.75f;
    for (std::size_t i = 0; i < f.rotations.size(); ++i) f.rotations[i] = 0.1f * float(i) - 0.4f;
    return f;
}

} // namespace

TEST_CASE("Live face: v6 packets round-trip and land in expression_names() order") {
    const LiveFaceFrame f = sample(1234567, 0.3f);
    const std::vector<std::uint8_t> bytes = encode_live_face(f);
    // 1 + (4 + 36) + (4 + 6) + 16 + 1 + 61 * 4
    CHECK(bytes.size() == 1 + 40 + 10 + 16 + 1 + 61 * 4);
    CHECK(bytes[0] == 6);
    const LiveFaceParse p = parse_live_face(bytes);
    REQUIRE(p.frame);
    CHECK(p.frame->tracked);
    CHECK(p.frame->device_id == f.device_id);
    CHECK(p.frame->subject == "iPhone");
    CHECK(p.frame->frame == 1234567);
    CHECK(p.frame->seconds() == doctest::Approx(1234567.0 / 60.0));
    for (std::size_t i = 0; i < f.weights.size(); ++i) CHECK(p.frame->weights[i] == f.weights[i]);
    for (std::size_t i = 0; i < f.rotations.size(); ++i) CHECK(p.frame->rotations[i] == f.rotations[i]);

    // Wire order puts EyeBlinkLeft first and JawOpen at 17 (big-endian floats).
    const auto names = live_face_channel_names();
    REQUIRE(names.size() == 61);
    CHECK(names[0] == "EyeBlinkLeft");
    CHECK(names[17] == "JawOpen");
    CHECK(names[52] == "HeadYaw");
    const std::size_t at = bytes.size() - 61 * 4 + 17 * 4;
    const std::uint32_t u = (std::uint32_t(bytes[at]) << 24) | (std::uint32_t(bytes[at + 1]) << 16) |
                            (std::uint32_t(bytes[at + 2]) << 8) | std::uint32_t(bytes[at + 3]);
    CHECK(u == 0x3F400000u); // 0.75f
}

TEST_CASE("Live face: untracked, foreign and malformed packets") {
    LiveFaceFrame idle = sample(10, 0);
    idle.tracked = false;
    const auto idle_bytes = encode_live_face(idle);
    const LiveFaceParse p = parse_live_face(idle_bytes);
    REQUIRE(p.frame);
    CHECK_FALSE(p.frame->tracked);
    CHECK(p.frame->subject == "iPhone");

    auto bytes = encode_live_face(sample(10, 0));
    auto v5 = bytes;
    v5[0] = 5;
    CHECK_FALSE(parse_live_face(v5).frame);
    CHECK(parse_live_face(v5).error.find("version 5") != std::string::npos);
    CHECK_FALSE(parse_live_face({}).frame);
    // Every truncation fails cleanly, never reading past the end.
    std::size_t failures = 0;
    for (std::size_t n = 1; n < bytes.size(); ++n) {
        const LiveFaceParse t = parse_live_face(std::span<const std::uint8_t>(bytes.data(), n));
        if (!t.frame || !t.frame->tracked) ++failures;
    }
    CHECK(failures == bytes.size() - 1);
    // A string length far beyond the packet.
    auto huge = bytes;
    huge[1] = 0x7F;
    CHECK_FALSE(parse_live_face(huge).frame);
    // A 52-channel packet (no rotations) is accepted.
    auto short52 = bytes;
    const std::size_t count_at = bytes.size() - 61 * 4 - 1;
    short52[count_at] = 52;
    short52.resize(bytes.size() - 9 * 4);
    const LiveFaceParse s = parse_live_face(short52);
    REQUIRE(s.frame);
    CHECK(s.frame->tracked);
    CHECK(s.frame->rotations[0] == 0.0f);
    // Out-of-range and non-finite weights are clamped to [0, 1].
    auto wild = bytes;
    const std::size_t w0 = count_at + 1;
    wild[w0] = 0x7F; // first wire channel (EyeBlinkLeft) -> NaN
    wild[w0 + 1] = 0xC0;
    wild[w0 + 2] = 0;
    wild[w0 + 3] = 0;
    const LiveFaceParse w = parse_live_face(wild);
    REQUIRE(w.frame);
    CHECK(w.frame->weights[expr("eyeBlinkLeft")] == 0.0f);
    // A NaN or out-of-range sub-frame is a bad frame time, not a frame (ADR-1400).
    for (const std::uint8_t hi : {std::uint8_t(0x7F), std::uint8_t(0x50), std::uint8_t(0xBF)}) { // NaN, 2.6e10, -1.5
        auto t = bytes;
        const std::size_t sub_at = count_at - 12;
        t[sub_at] = hi;
        t[sub_at + 1] = 0xC0;
        t[sub_at + 2] = 0;
        t[sub_at + 3] = 0;
        CHECK_FALSE(parse_live_face(t).frame);
    }
}

TEST_CASE("Live face: recorder builds a face track and a CSV that parse_face reads back") {
    LiveFaceRecorder rec;
    for (int i = 0; i < 90; ++i) rec.add(sample(5000000 + i, 0.1f * float(i)));
    // UDP reorders: an older frame and a duplicate are dropped; so is an untracked one and
    // another subject.
    CHECK_FALSE(rec.add(sample(5000000 + 40, 0)));
    CHECK_FALSE(rec.add(sample(5000000 + 89, 0)));
    LiveFaceFrame idle = sample(5000000 + 95, 0);
    idle.tracked = false;
    CHECK_FALSE(rec.add(idle));
    LiveFaceFrame other = sample(5000000 + 96, 0);
    other.subject = "iPad";
    CHECK_FALSE(rec.add(other));
    CHECK(rec.frames() == 90);
    CHECK(rec.dropped() == 4);
    CHECK(rec.subject() == "iPhone");

    const FaceTrack t = rec.track();
    const std::size_t E = expression_names().size();
    CHECK(t.format == "live_link_udp");
    CHECK(t.matched == 52);
    REQUIRE(t.times.size() == 90);
    CHECK(t.times.front() == 0.0f);
    CHECK(t.times.back() == doctest::Approx(89.0 / 60.0));
    REQUIRE(t.weights.size() == 90 * E);
    CHECK(t.weights[30 * E + expr("jawOpen")] == 0.75f);
    CHECK(rec.rotations().size() == 90 * 9);

    const std::string csv = rec.csv();
    CHECK(csv.rfind("Timecode,BlendShapeCount,EyeBlinkLeft,", 0) == 0);
    const FaceResult back = parse_face(csv);
    REQUIRE(back.track);
    CHECK(back.track->format == "live_link_csv");
    CHECK(back.track->matched == 52);
    REQUIRE(back.track->times.size() == 90);
    float worst_t = 0, worst_w = 0;
    for (std::size_t i = 0; i < 90; ++i) {
        worst_t = std::max(worst_t, std::abs(back.track->times[i] - t.times[i]));
        for (std::size_t e = 0; e < E; ++e)
            worst_w = std::max(worst_w, std::abs(back.track->weights[i * E + e] - t.weights[i * E + e]));
    }
    MESSAGE("CSV round trip: time error " << worst_t << " s, weight error " << worst_w);
    CHECK(worst_t < 1e-3f);
    CHECK(worst_w < 1e-5f);

    // The recorded track plays on a clip like any captured face.
    Clip clip;
    for (int i = 0; i < 45; ++i) clip.times.push_back(float(i) / 30.0f);
    add_face(clip, t);
    REQUIRE(clip.face_weights.size() == clip.times.size() * E);
    CHECK(clip.face_weights[15 * E + expr("jawOpen")] == doctest::Approx(0.75f));

    rec.clear();
    CHECK(rec.frames() == 0);
    rec.subject_filter = "iPad";
    CHECK(rec.add(other));
    CHECK_FALSE(rec.add(sample(5000000 + 97, 0)));
}

TEST_CASE("Live face: the UDP receiver reads packets sent to it") {
    std::string error;
    auto rx = LiveFaceReceiver::open({.port = 0}, &error);
    if (!rx) {
        MESSAGE("no UDP sockets here, skipped: " << error);
        return;
    }
    REQUIRE(rx->port() != 0);
    std::vector<LiveFaceFrame> got;
    CHECK(rx->poll(got) == 0); // non-blocking with nothing waiting
    for (int i = 0; i < 5; ++i) CHECK(send_live_face("127.0.0.1", rx->port(), encode_live_face(sample(100 + i, 0))));
    const std::vector<std::uint8_t> junk{1, 2, 3};
    CHECK(send_live_face("127.0.0.1", rx->port(), junk));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (got.size() < 5 && std::chrono::steady_clock::now() < until) {
        rx->poll(got);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (int i = 0; i < 50 && rx->rejected() == 0; ++i) {
        rx->poll(got);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(got.size() == 5);
    CHECK(got[4].frame == 104);
    CHECK(rx->received() == 6);
    CHECK(rx->rejected() == 1);
    CHECK(rx->last_error().find("version") != std::string::npos);
}

namespace {

// A 60 Hz eyeBlink-like channel: 0.3 at rest with sensor jitter, one blink at 1 s (up in 50 ms,
// held 100 ms, down in 80 ms), rest again.
struct Signal {
    std::vector<double> t;
    std::vector<float> clean, noisy;
};
Signal blink_signal() {
    Signal s;
    std::uint32_t state = 12345;
    const auto uniform = [&] {
        state = state * 1664525u + 1013904223u;
        return (double(state >> 8) + 0.5) / double(1u << 24);
    };
    for (int i = 0; i < 150; ++i) {
        const double t = double(i) / 60.0;
        double c = 0.3;
        if (t >= 1.0 && t < 1.05) c = 0.3 + 0.7 * (t - 1.0) / 0.05;
        else if (t >= 1.05 && t < 1.15) c = 1.0;
        else if (t >= 1.15 && t < 1.23) c = 1.0 - 0.7 * (t - 1.15) / 0.08;
        const double g = std::sqrt(-2.0 * std::log(uniform())) * std::cos(6.283185307179586 * uniform());
        s.t.push_back(t);
        s.clean.push_back(float(c));
        s.noisy.push_back(float(std::clamp(c + 0.02 * g, 0.0, 1.0)));
    }
    return s;
}
float rest_jitter(const std::vector<float>& v) { // spread over 0.3 .. 0.95 s (after settling)
    double sum = 0, sq = 0;
    int n = 0;
    for (int i = 18; i < 57; ++i) {
        sum += v[std::size_t(i)];
        sq += double(v[std::size_t(i)]) * v[std::size_t(i)];
        ++n;
    }
    const double m = sum / n;
    return float(std::sqrt(std::max(0.0, sq / n - m * m)));
}
double rise_time(const Signal& s, const std::vector<float>& v) { // first crossing of 0.65 after 1 s
    for (std::size_t i = 60; i < v.size(); ++i)
        if (v[i] >= 0.65f) return s.t[i];
    return 99;
}

} // namespace

TEST_CASE("Live face: the One Euro filter calms a still face and keeps blinks") {
    const Signal s = blink_signal();
    const auto run = [&](const OneEuroOptions& o) {
        OneEuroFilter f(o);
        std::vector<float> out;
        for (std::size_t i = 0; i < s.t.size(); ++i) out.push_back(f(s.noisy[i], i == 0 ? 0.0 : s.t[i] - s.t[i - 1]));
        return out;
    };
    const std::vector<float> euro = run({});
    const std::vector<float> lowpass = run({.min_cutoff = 1.5f, .beta = 0.0f}); // same rest cutoff, no speed term
    const float in_j = rest_jitter(s.noisy), euro_j = rest_jitter(euro);
    const double in_rise = rise_time(s, s.clean), euro_rise = rise_time(s, euro), lp_rise = rise_time(s, lowpass);
    const float euro_peak = *std::max_element(euro.begin() + 60, euro.end());
    const float lp_peak = *std::max_element(lowpass.begin() + 60, lowpass.end());
    MESSAGE("rest jitter " << in_j << " -> " << euro_j << "; blink peak " << euro_peak << " (plain low-pass "
                           << lp_peak << "); half-rise lag " << (euro_rise - in_rise) * 1000 << " ms (low-pass "
                           << (lp_rise - in_rise) * 1000 << " ms)");
    CHECK(euro_j < 0.35f * in_j);
    CHECK(euro_peak > 0.9f);
    CHECK(lp_peak < euro_peak);
    CHECK(euro_rise - in_rise < 0.035);
    CHECK(lp_rise - in_rise > euro_rise - in_rise);

    // A constant input is a fixed point; dt <= 0 repeats the output.
    OneEuroFilter still;
    CHECK(still(0.4f, 0) == 0.4f);
    for (int i = 0; i < 10; ++i) CHECK(still(0.4f, 1.0 / 60) == doctest::Approx(0.4f));
    CHECK(still(0.9f, 0) == doctest::Approx(0.4f));
}

TEST_CASE("Live face: smoothing a stream and a recorded track agree") {
    const Signal s = blink_signal();
    const std::size_t jaw = expr("jawOpen");
    LiveFaceSmoother live;
    LiveFaceRecorder raw;
    std::vector<float> live_out;
    for (std::size_t i = 0; i < s.t.size(); ++i) {
        LiveFaceFrame f = sample(6000000 + std::int32_t(i), 0);
        f.weights.fill(0.0f);
        f.weights[jaw] = s.noisy[i];
        raw.add(f);
        live.apply(f);
        live_out.push_back(f.weights[jaw]);
        // Replaying the same frame is ignored (already filtered).
        LiveFaceFrame again = f;
        live.apply(again);
        CHECK(again.weights[jaw] == f.weights[jaw]);
    }
    FaceTrack track = raw.track();
    smooth_face(track);
    const std::size_t E = expression_names().size();
    float worst = 0;
    for (std::size_t i = 0; i < s.t.size(); ++i) worst = std::max(worst, std::abs(track.weights[i * E + jaw] - live_out[i]));
    CHECK(worst < 1e-5f);
    CHECK(rest_jitter(live_out) < 0.35f * rest_jitter(s.noisy));
    for (const float w : track.weights) {
        CHECK(w >= 0.0f);
        CHECK(w <= 1.0f);
    }
}
