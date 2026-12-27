// SPDX-License-Identifier: Apache-2.0
// Zero-latency partitioned convolution (ADR-1297); see convolver.hpp.
#include "convolver.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace gamut::audio::detail {

Fft::Fft(std::size_t n) : n_(n), twiddle_(n / 2), reverse_(n) {
    std::uint32_t bits = 0;
    while ((std::size_t{1} << bits) < n) ++bits;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t r = 0;
        for (std::uint32_t b = 0; b < bits; ++b) r |= ((static_cast<std::uint32_t>(i) >> b) & 1u) << (bits - 1 - b);
        reverse_[i] = r;
    }
    for (std::size_t k = 0; k < n / 2; ++k) {
        const double a = -2.0 * std::numbers::pi * static_cast<double>(k) / static_cast<double>(n);
        twiddle_[k] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
    }
}

void Fft::run(std::complex<float>* data, bool inverse) const noexcept {
    for (std::size_t i = 0; i < n_; ++i)
        if (const std::size_t r = reverse_[i]; r > i) std::swap(data[i], data[r]);
    for (std::size_t len = 2; len <= n_; len <<= 1) {
        const std::size_t half = len / 2, step = n_ / len;
        for (std::size_t base = 0; base < n_; base += len)
            for (std::size_t k = 0; k < half; ++k) {
                std::complex<float> w = twiddle_[k * step];
                if (inverse) w = std::conj(w);
                const std::complex<float> u = data[base + k];
                const std::complex<float> v = data[base + k + half] * w;
                data[base + k] = u + v;
                data[base + k + half] = u - v;
            }
    }
}

namespace {
// Complex multiply-accumulate without std::complex's NaN/inf recovery path (slow under -O2).
inline void mac(std::complex<float>& acc, std::complex<float> a, std::complex<float> b) noexcept {
    acc = {acc.real() + a.real() * b.real() - a.imag() * b.imag(), acc.imag() + a.real() * b.imag() + a.imag() * b.real()};
}
} // namespace

bool Convolver::prepare(std::span<const float> left, std::span<const float> right) {
    if (right.empty()) right = left;
    if (left.empty() || left.size() != right.size() || left.size() > kMaxLength) return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (!std::isfinite(left[i]) || !std::isfinite(right[i])) return false;
    const std::size_t n = left.size();
    length_ = n;
    head_l_.assign(kHead, 0.0f);
    head_r_.assign(kHead, 0.0f);
    // Stored reversed so the FIR walks the history window forwards.
    for (std::size_t k = 0; k < std::min(n, kHead); ++k) {
        head_l_[kHead - 1 - k] = left[k];
        head_r_[kHead - 1 - k] = right[k];
    }
    history_.assign(2 * kHead, 0.0f);
    history_pos_ = 0;
    tiers_.clear();
    for (std::size_t t = 0; t < std::size(kTierBlocks); ++t) {
        const std::size_t b = kTierBlocks[t];
        const std::size_t start = b; // the tier's own latency
        if (start >= n) break;
        const bool last = t + 1 == std::size(kTierBlocks);
        const std::size_t end = last ? n : std::min(n, kTierBlocks[t + 1]);
        Tier tier;
        tier.block = b;
        tier.fft = std::make_unique<Fft>(2 * b);
        tier.partitions = (end - start + b - 1) / b;
        tier.kernels.assign(tier.partitions * 2 * b, {});
        for (std::size_t p = 0; p < tier.partitions; ++p) {
            std::complex<float>* k = tier.kernels.data() + p * 2 * b;
            for (std::size_t j = 0; j < b; ++j) {
                const std::size_t i = start + p * b + j;
                if (i < end) k[j] = {left[i], right[i]};
            }
            tier.fft->run(k, false);
            const float scale = 1.0f / static_cast<float>(2 * b); // the inverse FFT's normalisation
            for (std::size_t j = 0; j < 2 * b; ++j) k[j] *= scale;
        }
        tier.fdl.assign(tier.partitions * 2 * b, {});
        tier.input.assign(2 * b, 0.0f);
        tier.output.assign(b, {});
        tier.work.assign(2 * b, {});
        tiers_.push_back(std::move(tier));
    }
    return true;
}

void Convolver::Tier::compute() noexcept {
    const std::size_t n = 2 * block;
    std::complex<float>* x = fdl.data() + fdl_pos * n;
    for (std::size_t j = 0; j < n; ++j) x[j] = {input[j], 0.0f};
    fft->run(x, false);
    std::fill(work.begin(), work.end(), std::complex<float>{});
    for (std::size_t p = 0; p < partitions; ++p) {
        const std::size_t slot = (fdl_pos + partitions - p) % partitions; // input block n - p
        const std::complex<float>* xs = fdl.data() + slot * n;
        const std::complex<float>* h = kernels.data() + p * n;
        for (std::size_t j = 0; j < n; ++j) mac(work[j], xs[j], h[j]);
    }
    fft->run(work.data(), true);
    // Overlap-save: the last B samples of the circular result are the linear convolution.
    std::copy(work.begin() + static_cast<std::ptrdiff_t>(block), work.end(), output.begin());
    std::copy(input.begin() + static_cast<std::ptrdiff_t>(block), input.end(), input.begin());
    fdl_pos = (fdl_pos + 1) % partitions;
}

void Convolver::process(const float* in, float* out, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (channels == 0) return;
    const float norm = 1.0f / static_cast<float>(channels);
    for (std::uint32_t f = 0; f < frames; ++f) {
        float x = 0.0f;
        if (in) {
            const float* s = in + static_cast<std::size_t>(f) * channels;
            for (std::uint32_t c = 0; c < channels; ++c) x += s[c];
            x *= norm;
        }
        float left = 0.0f, right = 0.0f;
        if (length_ > 0) {
            history_[history_pos_] = x;
            history_[history_pos_ + kHead] = x;
            const float* w = history_.data() + history_pos_ + 1;
            for (std::size_t j = 0; j < kHead; ++j) {
                left += head_l_[j] * w[j];
                right += head_r_[j] * w[j];
            }
            if (++history_pos_ == kHead) history_pos_ = 0;
            for (Tier& t : tiers_) {
                const std::complex<float> y = t.output[t.fill];
                left += y.real();
                right += y.imag();
                t.input[t.block + t.fill] = x;
                if (++t.fill == t.block) {
                    t.fill = 0;
                    t.compute();
                }
            }
        }
        float* o = out + static_cast<std::size_t>(f) * channels;
        if (channels == 1) {
            o[0] = 0.5f * (left + right);
        } else {
            for (std::uint32_t c = 0; c < channels; ++c) o[c] = (c & 1u) == 0 ? left : right;
        }
    }
}

void Convolver::clear() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0f);
    history_pos_ = 0;
    for (Tier& t : tiers_) {
        std::fill(t.fdl.begin(), t.fdl.end(), std::complex<float>{});
        std::fill(t.input.begin(), t.input.end(), 0.0f);
        std::fill(t.output.begin(), t.output.end(), std::complex<float>{});
        t.fill = 0;
        t.fdl_pos = 0;
    }
}

} // namespace gamut::audio::detail
