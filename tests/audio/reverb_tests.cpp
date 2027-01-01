// SPDX-License-Identifier: Apache-2.0
// The shared reverb's DSP (ADR-0273), driven directly: impulse responses are measured for echo
// density (Abel and Huang's normalized echo density), decay, damping, stereo decorrelation and the
// arrival of early reflections, and compared with the four plain feedback combs it replaced.
#include "doctest.h"
#include "../../engine/audio/src/reverb.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <ostream>
#include <vector>

using gamut::audio::detail::Reverb;

namespace {

constexpr std::uint32_t kRate = 48000;

// Stereo impulse response of `seconds`.
std::vector<float> impulse_response(Reverb& r, float seconds) {
    const auto frames = static_cast<std::uint32_t>(seconds * kRate);
    std::vector<float> in(static_cast<std::size_t>(frames) * 2, 0.0f), out(in.size());
    in[0] = in[1] = 1.0f;
    r.process(in.data(), out.data(), frames, 2);
    return out;
}

std::vector<float> channel(const std::vector<float>& stereo, std::size_t c) {
    std::vector<float> m(stereo.size() / 2);
    for (std::size_t i = 0; i < m.size(); ++i) m[i] = stereo[2 * i + c];
    return m;
}

double energy(const std::vector<float>& x, std::size_t from, std::size_t to) {
    double e = 0;
    for (std::size_t i = from; i < std::min(to, x.size()); ++i) e += static_cast<double>(x[i]) * x[i];
    return e;
}

// Normalized echo density (Abel and Huang 2006) over a 20 ms window centred at `at`: the fraction
// of samples outside one standard deviation, divided by the Gaussian expectation (0.3173).
// Sparse, distinct echoes give values near 0; a fully diffuse, noise-like tail gives about 1.
double echo_density(const std::vector<float>& x, std::size_t at) {
    const std::size_t half = kRate / 100;
    const std::size_t a = at - half, b = std::min(x.size(), at + half);
    double e = 0;
    for (std::size_t i = a; i < b; ++i) e += static_cast<double>(x[i]) * x[i];
    const double sd = std::sqrt(e / static_cast<double>(b - a));
    std::size_t outside = 0;
    for (std::size_t i = a; i < b; ++i) outside += std::abs(x[i]) > sd ? 1u : 0u;
    return static_cast<double>(outside) / static_cast<double>(b - a) / 0.3173;
}

// The reverb Gamut had before ADR-0273: four parallel feedback delays (miniaudio's ma_delay,
// output = delayed sample) at Freeverb comb lengths, averaged. Kept here as the comparison point.
std::vector<float> four_comb_response(float decay, float seconds) {
    constexpr double tuning[4] = {1557, 1617, 1491, 1422};
    const auto frames = static_cast<std::size_t>(seconds * kRate);
    std::vector<float> out(frames, 0.0f);
    for (double t : tuning) {
        std::vector<float> buf(static_cast<std::size_t>(t * kRate / 44100.0), 0.0f);
        std::size_t pos = 0;
        for (std::size_t i = 0; i < frames; ++i) {
            const float x = i == 0 ? 1.0f : 0.0f;
            const float y = buf[pos];
            buf[pos] = y * decay + x;
            pos = (pos + 1) % buf.size();
            out[i] += 0.25f * y;
        }
    }
    return out;
}

// Rough spectral tilt: energy of the first difference (high frequencies) over plain energy.
double brightness(const std::vector<float>& x, std::size_t from, std::size_t to) {
    double hi = 0, all = 0;
    for (std::size_t i = from + 1; i < to; ++i) {
        const double d = static_cast<double>(x[i]) - x[i - 1];
        hi += d * d;
        all += static_cast<double>(x[i]) * x[i];
    }
    return hi / std::max(all, 1e-30);
}

} // namespace

TEST_CASE("reverb: an impulse becomes a dense, decaying stereo tail") {
    Reverb r;
    REQUIRE(r.init(kRate));
    r.set_decay(0.84f);
    const auto ir = impulse_response(r, 1.5f);
    const auto left = channel(ir, 0), right = channel(ir, 1);
    for (float v : ir) REQUIRE(std::isfinite(v));

    // Echo density at 150 ms: the all-pass diffusers turn the comb echoes into a noise-like
    // tail, where the old four combs were a train of distinct echoes.
    const std::size_t at = kRate * 15 / 100;
    const double dense = echo_density(left, at);
    const double old = echo_density(four_comb_response(0.84f, 1.5f), at);
    MESSAGE("normalized echo density at 150 ms: " << dense << " (four plain combs: " << old << ")");
    CHECK(dense > 0.7);
    CHECK(old < 0.35);

    // The tail decays: each 250 ms window has less energy than the one before.
    double prev = std::numeric_limits<double>::max();
    for (std::size_t w = 1; w < 6; ++w) {
        const double e = energy(left, w * kRate / 4, (w + 1) * kRate / 4) + energy(right, w * kRate / 4, (w + 1) * kRate / 4);
        CHECK(e < prev);
        prev = e;
    }

    // Left and right differ (stereo spread): normalized correlation of the late tail is low.
    double lr = 0, ll = 0, rr = 0;
    for (std::size_t i = kRate / 10; i < kRate; ++i) {
        lr += static_cast<double>(left[i]) * right[i];
        ll += static_cast<double>(left[i]) * left[i];
        rr += static_cast<double>(right[i]) * right[i];
    }
    const double corr = lr / std::sqrt(ll * rr);
    MESSAGE("left/right correlation of the tail: " << corr);
    CHECK(std::abs(corr) < 0.3);
}

TEST_CASE("reverb: early reflections arrive first, before the late tail") {
    Reverb r;
    REQUIRE(r.init(kRate));
    const auto left = channel(impulse_response(r, 0.1f), 0);
    const auto first = static_cast<std::size_t>(std::find_if(left.begin(), left.end(), [](float v) { return std::abs(v) > 1e-6f; }) - left.begin());
    MESSAGE("first reflection at " << 1000.0 * static_cast<double>(first) / kRate << " ms");
    CHECK(first == static_cast<std::size_t>(std::lround(0.0071 * kRate)));
    // The combs' shortest line is about 25 ms: before that only the early taps sound.
    CHECK(energy(left, 0, kRate * 24 / 1000) > 0.0);

    Reverb no_early;
    REQUIRE(no_early.init(kRate));
    no_early.set_early(0.0f);
    const auto late_only = channel(impulse_response(no_early, 0.1f), 0);
    CHECK(energy(late_only, 0, kRate * 24 / 1000) == 0.0);
}

TEST_CASE("reverb: decay sets the tail length and damping darkens it") {
    auto tail = [](float decay, float damping) {
        Reverb r;
        REQUIRE(r.init(kRate));
        r.set_decay(decay);
        r.set_damping(damping);
        return channel(impulse_response(r, 2.0f), 0);
    };
    const auto long_tail = tail(0.9f, 0.25f), short_tail = tail(0.3f, 0.25f);
    const double e_long = energy(long_tail, kRate / 2, kRate), e_short = energy(short_tail, kRate / 2, kRate);
    MESSAGE("energy 0.5-1 s after the impulse: " << e_long << " at decay 0.9, " << e_short << " at 0.3");
    CHECK(e_short < e_long * 1e-3);

    const auto bright = tail(0.85f, 0.0f), dark = tail(0.85f, 1.0f);
    const double b = brightness(bright, kRate / 4, kRate), d = brightness(dark, kRate / 4, kRate);
    MESSAGE("tail brightness: " << b << " undamped, " << d << " fully damped");
    CHECK(d < b * 0.5);
}

TEST_CASE("reverb: width 0 is mono, silence stays silent, and parameters are clamped") {
    Reverb r;
    REQUIRE(r.init(kRate));
    r.set_width(0.0f);
    const auto ir = impulse_response(r, 0.5f);
    const auto left = channel(ir, 0), right = channel(ir, 1);
    // Early taps are panned; the late tails of both sides are summed equally at width 0.
    double diff = 0;
    for (std::size_t i = kRate / 10; i < left.size(); ++i) diff += std::abs(static_cast<double>(left[i]) - right[i]);
    CHECK(diff < 1e-3);

    r.clear();
    std::vector<float> out(960 * 2, 1.0f);
    r.process(nullptr, out.data(), 960, 2); // null input is silence
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.0f; }));

    r.set_decay(7.0f);
    CHECK(r.decay() == doctest::Approx(Reverb::kMaxDecay));
    r.set_decay(std::numeric_limits<float>::quiet_NaN());
    CHECK(r.decay() == 0.0f);
    r.set_damping(-1.0f);
    CHECK(r.damping() == 0.0f);
    r.set_width(2.0f);
    CHECK(r.width() == 1.0f);
    r.set_early(std::numeric_limits<float>::infinity());
    CHECK(r.early() == 0.0f);

    Reverb none;
    CHECK_FALSE(none.init(0));
    std::vector<float> o(16, 1.0f);
    none.process(nullptr, o.data(), 8, 2); // never initialised: writes silence, no crash
    CHECK(std::all_of(o.begin(), o.end(), [](float v) { return v == 0.0f; }));
}

TEST_CASE("reverb: stays bounded on loud noise at the longest decay, in mono and 6 channels") {
    for (std::uint32_t ch : {1u, 2u, 6u}) {
        Reverb r;
        REQUIRE(r.init(44100));
        r.set_decay(Reverb::kMaxDecay);
        r.set_damping(0.0f);
        std::vector<float> buf(static_cast<std::size_t>(4410) * ch);
        std::uint32_t seed = 1;
        float peak = 0;
        std::vector<double> block_rms;
        for (int block = 0; block < 100; ++block) { // 10 s of full-scale noise
            for (float& v : buf) {
                seed = seed * 1664525u + 1013904223u;
                v = static_cast<float>(seed >> 8) / 8388608.0f - 1.0f;
            }
            r.process(buf.data(), buf.data(), 4410, ch); // in place
            double e = 0;
            for (float v : buf) {
                REQUIRE(std::isfinite(v));
                peak = std::max(peak, std::abs(v));
                e += static_cast<double>(v) * v;
            }
            block_rms.push_back(std::sqrt(e / static_cast<double>(buf.size())));
        }
        // Stable: once the tail has built up (after ~2 s) the level stops growing.
        const double mid = std::accumulate(block_rms.begin() + 40, block_rms.begin() + 60, 0.0) / 20.0;
        const double end = std::accumulate(block_rms.begin() + 80, block_rms.end(), 0.0) / 20.0;
        MESSAGE(ch << " channel(s): peak " << peak << ", RMS " << mid << " at 4-6 s, " << end << " at 8-10 s");
        CHECK(end < mid * 1.2);
        CHECK(end > mid * 0.8);
        CHECK(peak < 8.0f);
    }
}

TEST_CASE("reverb: the tail is as loud as the four-comb reverb it replaced at the same decay") {
    // A 50 ms, 0.5-amplitude 440 Hz blip; RMS of the 200 ms after the first 100 ms, as in the
    // engine's own reverb test, so mixes made before ADR-0273 keep their balance.
    for (float decay : {0.3f, 0.7f, 0.9f}) {
        const std::size_t n = kRate * 2;
        std::vector<float> x(n, 0.0f);
        for (std::size_t i = 0; i < kRate / 20; ++i)
            x[i] = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / kRate);
        // Old: convolve with the four-comb impulse response.
        const auto old_ir = four_comb_response(decay, 0.4f);
        std::vector<double> old(n, 0.0);
        for (std::size_t i = 0; i < kRate / 20; ++i)
            for (std::size_t k = 0; k < old_ir.size() && i + k < n; ++k)
                if (old_ir[k] != 0.0f) old[i + k] += static_cast<double>(x[i]) * old_ir[k];
        Reverb r;
        REQUIRE(r.init(kRate));
        r.set_decay(decay);
        std::vector<float> in(n * 2), out(n * 2);
        for (std::size_t i = 0; i < n; ++i) in[2 * i] = in[2 * i + 1] = x[i];
        r.process(in.data(), out.data(), static_cast<std::uint32_t>(n), 2);
        double e_old = 0, e_new = 0;
        for (std::size_t i = kRate / 10; i < kRate * 3 / 10; ++i) {
            e_old += old[i] * old[i];
            e_new += static_cast<double>(out[2 * i]) * out[2 * i];
        }
        const double ratio = std::sqrt(e_new / e_old);
        MESSAGE("decay " << decay << ": tail level new/old " << ratio);
        CHECK(ratio > 0.7);
        CHECK(ratio < 1.4);
    }
}
