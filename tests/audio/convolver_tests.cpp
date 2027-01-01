// SPDX-License-Identifier: Apache-2.0
// Convolution reverb DSP (ADR-1297), driven directly: the partitioned convolver is compared with
// a direct-form convolution sample by sample, at zero latency, across every tier boundary and for
// arbitrary block sizes, and its cost on a long impulse is measured.
#include "doctest.h"
#include "../../engine/audio/src/convolver.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <ostream>
#include <random>
#include <vector>

// Sanitizer builds run several times slower (the CI ThreadSanitizer job measured 21 s for the
// real-time case below), so its budget scales with them, as the navigation timing budgets do.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr double kConvolverTimeScale = 4.0;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr double kConvolverTimeScale = 4.0;
#else
constexpr double kConvolverTimeScale = 1.0;
#endif
#else
constexpr double kConvolverTimeScale = 1.0;
#endif

using gamut::audio::detail::Convolver;
using gamut::audio::detail::Fft;

namespace {

std::vector<float> noise(std::size_t n, std::uint32_t seed, float decay_per_sample = 0.0f) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> u(-1.0f, 1.0f);
    std::vector<float> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = u(rng) * std::exp(-decay_per_sample * static_cast<float>(i));
    return v;
}

std::vector<float> direct(const std::vector<float>& x, const std::vector<float>& h) {
    std::vector<float> y(x.size(), 0.0f);
    for (std::size_t n = 0; n < x.size(); ++n) {
        double acc = 0.0;
        const std::size_t kmax = std::min(n + 1, h.size());
        for (std::size_t k = 0; k < kmax; ++k) acc += static_cast<double>(h[k]) * x[n - k];
        y[n] = static_cast<float>(acc);
    }
    return y;
}

// Runs mono `x` through `c` as stereo frames in blocks of varying size.
void run(Convolver& c, const std::vector<float>& x, std::vector<float>& l, std::vector<float>& r, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<std::uint32_t> sizes(1, 700);
    l.assign(x.size(), 0.0f);
    r.assign(x.size(), 0.0f);
    std::vector<float> in, out;
    for (std::size_t pos = 0; pos < x.size();) {
        const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(sizes(rng), x.size() - pos));
        in.assign(static_cast<std::size_t>(frames) * 2, 0.0f);
        for (std::uint32_t f = 0; f < frames; ++f) in[2 * f] = in[2 * f + 1] = x[pos + f];
        out.resize(in.size());
        c.process(in.data(), out.data(), frames, 2);
        for (std::uint32_t f = 0; f < frames; ++f) {
            l[pos + f] = out[2 * f];
            r[pos + f] = out[2 * f + 1];
        }
        pos += frames;
    }
}

double max_error(const std::vector<float>& a, const std::vector<float>& b) {
    double e = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) e = std::max(e, std::abs(static_cast<double>(a[i]) - b[i]));
    return e;
}

double peak(const std::vector<float>& a) {
    double p = 0.0;
    for (const float v : a) p = std::max(p, std::abs(static_cast<double>(v)));
    return p;
}

} // namespace

TEST_CASE("convolver: the FFT matches the DFT and round-trips") {
    for (const std::size_t n : {2u, 8u, 128u, 1024u}) {
        Fft fft(n);
        const auto re = noise(n, 3), im = noise(n, 4);
        std::vector<std::complex<float>> data(n);
        for (std::size_t i = 0; i < n; ++i) data[i] = {re[i], im[i]};
        const auto orig = data;
        fft.run(data.data(), false);
        double err = 0.0;
        for (std::size_t k = 0; k < n; ++k) {
            std::complex<double> s{};
            for (std::size_t i = 0; i < n; ++i) {
                const double a = -2.0 * 3.14159265358979323846 * static_cast<double>(k * i % n) / static_cast<double>(n);
                s += std::complex<double>(orig[i]) * std::complex<double>(std::cos(a), std::sin(a));
            }
            err = std::max(err, std::abs(s - std::complex<double>(data[k])));
        }
        CHECK(err < 1e-4 * static_cast<double>(n));
        fft.run(data.data(), true);
        double back = 0.0;
        for (std::size_t i = 0; i < n; ++i) back = std::max(back, std::abs(std::complex<double>(data[i]) / static_cast<double>(n) - std::complex<double>(orig[i])));
        CHECK(back < 1e-5);
    }
}

TEST_CASE("convolver: partitioned convolution equals direct convolution at zero latency across every tier (ADR-1297)") {
    // 9000 taps: the 64-tap head plus all three FFT tiers (64..512, 512..4096, 4096..9000).
    for (const std::size_t taps : {1u, 40u, 64u, 65u, 511u, 513u, 4096u, 9000u}) {
        CAPTURE(taps);
        const auto hl = noise(taps, 11, 3.0f / static_cast<float>(taps));
        const auto hr = noise(taps, 12, 3.0f / static_cast<float>(taps));
        Convolver c;
        REQUIRE(c.prepare(hl, hr));
        CHECK(c.length() == taps);
        const auto x = noise(taps + 6000, 13);
        std::vector<float> l, r;
        run(c, x, l, r, 14);
        const auto el = direct(x, hl), er = direct(x, hr);
        const double tol = 2e-5 * std::max(peak(el), peak(er));
        CHECK(max_error(l, el) < tol);
        CHECK(max_error(r, er) < tol);
    }
}

TEST_CASE("convolver: an impulse returns the impulse response from the first sample; mono output, clear and bad input") {
    auto h = noise(5000, 21, 0.001f);
    Convolver c;
    REQUIRE(c.prepare(h, {}));
    std::vector<float> x(6000, 0.0f);
    x[0] = 1.0f;
    std::vector<float> l, r;
    run(c, x, l, r, 22);
    CHECK(std::abs(l[0] - h[0]) < 1e-6f); // no latency
    double e = 0.0;
    for (std::size_t i = 0; i < h.size(); ++i) e = std::max(e, std::abs(static_cast<double>(l[i]) - h[i]));
    CHECK(e < 1e-5);
    CHECK(max_error(l, r) < 1e-6); // empty right = same as left (up to FFT rounding)

    // Mono output averages both sides; null input is silence that still advances the tail.
    c.clear();
    std::vector<float> mono_in(3000, 0.0f), mono_out(3000);
    mono_in[0] = 1.0f;
    c.process(mono_in.data(), mono_out.data(), 3000, 1);
    CHECK(std::abs(mono_out[100] - h[100]) < 1e-5f);
    std::vector<float> rest(3000);
    c.process(nullptr, rest.data(), 3000, 1);
    CHECK(std::abs(rest[10] - h[3010]) < 1e-5f);
    c.clear();
    c.process(nullptr, rest.data(), 3000, 1);
    CHECK(peak(rest) == 0.0);

    Convolver bad;
    CHECK_FALSE(bad.prepare({}, {}));
    const std::vector<float> a(10, 0.5f), b(9, 0.5f);
    CHECK_FALSE(bad.prepare(a, b));
    std::vector<float> nan(10, 0.0f);
    nan[3] = std::nanf("");
    CHECK_FALSE(bad.prepare(nan, {}));
    CHECK_FALSE(bad.prepare(std::vector<float>(Convolver::kMaxLength + 1, 0.0f), {}));
}

TEST_CASE("convolver: a 3 s stereo impulse at 48 kHz runs far faster than real time") {
    constexpr std::size_t kRate = 48000;
    const auto hl = noise(3 * kRate, 31, 6.9f / (3.0f * kRate)), hr = noise(3 * kRate, 32, 6.9f / (3.0f * kRate));
    Convolver c;
    REQUIRE(c.prepare(hl, hr));
    const auto x = noise(10 * kRate, 33);
    std::vector<float> in(x.size() * 2), out(in.size());
    for (std::size_t i = 0; i < x.size(); ++i) in[2 * i] = in[2 * i + 1] = x[i];
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t pos = 0; pos < x.size(); pos += 480)
        c.process(in.data() + 2 * pos, out.data() + 2 * pos, 480, 2);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("10 s of audio through a 3 s stereo impulse: " << ms << " ms");
    CHECK(ms < 10000.0 * kConvolverTimeScale); // real time, even in an unoptimised build without sanitizers
    CHECK(peak(out) > 0.0);
}
