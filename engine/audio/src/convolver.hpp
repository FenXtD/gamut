// SPDX-License-Identifier: Apache-2.0
// Convolution reverb (ADR-1297): plays a recorded or generated impulse response through a
// zero-latency, non-uniformly partitioned convolution.
//
// - Taps [0, 64) run as a direct-form FIR, so the wet output starts on the same sample as the
//   input (no added latency).
// - The rest runs as uniformly partitioned overlap-save FFT convolution (frequency-domain delay
//   line) in three tiers of block size 64, 512 and 4096. Each tier covers [B, 8B) of the impulse
//   (the last tier runs to the end): a tier's result arrives exactly B samples after its input
//   block, so starting its partitions at offset B makes the tiers line up with no gap and no extra
//   delay (Gardner, "Efficient Convolution without Input-Output Delay", JAES 1995).
// - The input is summed to mono, as with the algorithmic reverb. Left and right impulses share
//   one complex FFT per block: the time-domain kernel is h_left + i * h_right, so the inverse
//   transform's real part is the left output and its imaginary part the right output.
//
// Thread safety: `prepare` builds everything and may run on any thread; `process` and `clear`
// run on the audio thread only. A prepared Convolver is swapped in whole (see ReverbNode).
#pragma once
#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace gamut::audio::detail {

class Fft {
public:
    explicit Fft(std::size_t n); // n is a power of two >= 2
    [[nodiscard]] std::size_t size() const noexcept { return n_; }
    // In place; `inverse` uses e^{+i} and does not scale (callers divide by size()).
    void run(std::complex<float>* data, bool inverse) const noexcept;

private:
    std::size_t n_;
    std::vector<std::complex<float>> twiddle_; // e^{-2 pi i k / n}, k < n / 2
    std::vector<std::uint32_t> reverse_;
};

class Convolver {
public:
    static constexpr std::size_t kHead = 64;                       // direct-form taps
    static constexpr std::size_t kTierBlocks[3] = {64, 512, 4096}; // FFT tier block sizes
    // Longest accepted impulse: 10 s at 96 kHz.
    static constexpr std::size_t kMaxLength = 960000;

    // Builds the partitions for `left` and `right` (equal lengths; `right` empty = same as left).
    // False when the impulse is empty, longer than kMaxLength or not finite.
    bool prepare(std::span<const float> left, std::span<const float> right);
    [[nodiscard]] std::size_t length() const noexcept { return length_; }

    // Wet-only output, like Reverb::process: `in` (null = silence) is summed to mono; left and
    // right go to even and odd channels (mono output averages them). `out` may alias `in`.
    void process(const float* in, float* out, std::uint32_t frames, std::uint32_t channels) noexcept;
    void clear() noexcept;

private:
    struct Tier {
        std::size_t block{0};
        std::unique_ptr<Fft> fft;
        std::vector<std::complex<float>> kernels; // partitions x 2B spectra of h_l + i h_r
        std::vector<std::complex<float>> fdl;     // partitions x 2B input spectra (ring)
        std::size_t partitions{0}, fdl_pos{0};
        std::vector<float> input;                 // 2B: previous block, current block
        std::vector<std::complex<float>> output;  // B: left in real, right in imaginary
        std::vector<std::complex<float>> work;    // 2B scratch
        std::size_t fill{0};
        void compute() noexcept;
    };
    std::vector<float> head_l_, head_r_;
    std::vector<float> history_; // last kHead inputs, ring
    std::size_t history_pos_{0};
    std::vector<Tier> tiers_;
    std::size_t length_{0};
};

} // namespace gamut::audio::detail
