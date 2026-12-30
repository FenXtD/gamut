// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/image_compare.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <format>
#include <future>
#include <limits>
#include <optional>
#include <thread>

namespace gamut_flip {
std::vector<float> ldr_error_map(const float* reference, const float* test, int width, int height, float ppd, unsigned threads);
float pixels_per_degree(float distance_m, float resolution_x, float width_m);
void magma(float value, float rgb[3]);
bool hdr_exposure_range(const float* reference, int width, int height, float& start, float& stop);
std::vector<float> hdr_error_map(const float* reference, const float* test, int width, int height, float ppd, float start,
                                 float stop, int exposures, unsigned threads, std::vector<int>* worst_exposure);
} // namespace gamut_flip

namespace gamut::render {

namespace {

constexpr int kSsimRadius = 5; // 11-tap Gaussian, sigma 1.5 (Wang et al. 2004)

const std::array<float, 256>& srgb_to_linear_table() {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const float c = static_cast<float>(i) / 255.0f;
            t[static_cast<std::size_t>(i)] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return table;
}

std::vector<float> linear_rgb(const Image& img) {
    const auto& lut = srgb_to_linear_table();
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    std::vector<float> out(n * 3);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t c = 0; c < 3; ++c) out[i * 3 + c] = lut[img.pixels[i * 4 + c]];
    return out;
}

std::vector<float> encoded_luma(const Image& img) {
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    std::vector<float> out(n);
    for (std::size_t i = 0; i < n; ++i)
        out[i] = 0.2126f * img.pixels[i * 4] + 0.7152f * img.pixels[i * 4 + 1] + 0.0722f * img.pixels[i * 4 + 2];
    return out;
}

std::vector<float> linear_luma(const Image& img) {
    const auto& lut = srgb_to_linear_table();
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    std::vector<float> out(n);
    for (std::size_t i = 0; i < n; ++i)
        out[i] = 0.2126f * lut[img.pixels[i * 4]] + 0.7152f * lut[img.pixels[i * 4 + 1]] + 0.0722f * lut[img.pixels[i * 4 + 2]];
    return out;
}

// Separable Gaussian blur with clamped edges (only the interior is used for SSIM).
std::vector<float> gaussian(const std::vector<float>& src, int w, int h) {
    constexpr std::size_t taps = 2 * kSsimRadius + 1;
    std::array<float, taps> k{};
    float sum = 0;
    for (std::size_t j = 0; j < taps; ++j) {
        const auto d = static_cast<float>(static_cast<int>(j) - kSsimRadius);
        k[j] = std::exp(-d * d / (2.0f * 1.5f * 1.5f));
        sum += k[j];
    }
    for (float& v : k) v /= sum;
    const auto at = [w](int x, int y) { return static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x); };
    std::vector<float> tmp(src.size()), out(src.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float acc = 0;
            for (std::size_t j = 0; j < taps; ++j) acc += k[j] * src[at(std::clamp(x + static_cast<int>(j) - kSsimRadius, 0, w - 1), y)];
            tmp[at(x, y)] = acc;
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float acc = 0;
            for (std::size_t j = 0; j < taps; ++j) acc += k[j] * tmp[at(x, std::clamp(y + static_cast<int>(j) - kSsimRadius, 0, h - 1))];
            out[at(x, y)] = acc;
        }
    return out;
}

std::vector<float> ssim_map(const Image& a, const Image& b) {
    const int w = static_cast<int>(a.width), h = static_cast<int>(a.height);
    const auto x = encoded_luma(a), y = encoded_luma(b);
    std::vector<float> xx(x.size()), yy(x.size()), xy(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        xx[i] = x[i] * x[i];
        yy[i] = y[i] * y[i];
        xy[i] = x[i] * y[i];
    }
    const auto mx = gaussian(x, w, h), my = gaussian(y, w, h), sxx = gaussian(xx, w, h), syy = gaussian(yy, w, h),
               sxy = gaussian(xy, w, h);
    constexpr float c1 = (0.01f * 255.0f) * (0.01f * 255.0f), c2 = (0.03f * 255.0f) * (0.03f * 255.0f);
    std::vector<float> s(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        const float vx = std::max(sxx[i] - mx[i] * mx[i], 0.0f), vy = std::max(syy[i] - my[i] * my[i], 0.0f);
        const float cov = sxy[i] - mx[i] * my[i];
        s[i] = ((2 * mx[i] * my[i] + c1) * (2 * cov + c2)) / ((mx[i] * mx[i] + my[i] * my[i] + c1) * (vx + vy + c2));
    }
    return s;
}

// Tile edges: about `tile` pixels each, the remainder spread evenly, so no tile is a thin strip.
std::vector<std::uint32_t> tile_edges(std::uint32_t size, std::uint32_t tile) {
    const std::uint32_t t = std::clamp<std::uint32_t>(tile, 8, std::max<std::uint32_t>(size, 8));
    const std::uint32_t n = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(double(size) / t)));
    std::vector<std::uint32_t> e(n + 1);
    for (std::uint32_t i = 0; i <= n; ++i) e[i] = static_cast<std::uint32_t>(std::uint64_t(size) * i / n);
    return e;
}

} // namespace

float pixels_per_degree(float distance_m, float resolution_x, float monitor_width_m) noexcept {
    return gamut_flip::pixels_per_degree(distance_m, resolution_x, monitor_width_m);
}

namespace {

// Threads FLIP may use for one image: row bands for LDR, exposures (then bands) for HDR. SSIM runs
// beside it on one more thread unless the caller asked for a single thread; it is far cheaper
// than FLIP, so FLIP is not given one thread fewer for it.
unsigned flip_threads(const CompareOptions& options) {
    return options.threads == 0 ? std::max(1u, std::thread::hardware_concurrency()) : options.threads;
}

float default_ppd(const CompareOptions& options) {
    return options.pixels_per_degree > 0 ? options.pixels_per_degree : gamut_flip::pixels_per_degree(0.7f, 3840.0f, 0.7f);
}

// Pools a FLIP map and the SSIM/PSNR of two RGBA8 images (the inputs, or tone-mapped proxies of
// HDR inputs) into an ImageComparison.
ImageComparison pool_metrics(const Image& reference, const Image& test, std::vector<float> flip, const std::vector<float>& ssim,
                             const CompareOptions& options) {
    ImageComparison r;
    r.width = reference.width;
    r.height = reference.height;
    const int w = static_cast<int>(r.width), h = static_cast<int>(r.height);
    const std::size_t n = static_cast<std::size_t>(reference.width) * reference.height;
    double flip_sum = 0, sq = 0;
    std::size_t visible = 0;
    for (std::size_t i = 0; i < n; ++i) {
        flip_sum += flip[i];
        r.flip_max = std::max<double>(r.flip_max, flip[i]);
        if (flip[i] > options.visible_flip) ++visible;
        for (std::size_t c = 0; c < 3; ++c) {
            const double d = double(reference.pixels[i * 4 + c]) - double(test.pixels[i * 4 + c]);
            sq += d * d;
        }
    }
    r.flip_mean = flip_sum / double(n);
    r.visible_fraction = double(visible) / double(n);
    r.psnr = sq == 0 ? std::numeric_limits<double>::infinity() : 10.0 * std::log10(255.0 * 255.0 / (sq / double(n * 3)));
    {
        std::vector<float> sorted = flip;
        const auto k = static_cast<std::ptrdiff_t>(std::min(n - 1, static_cast<std::size_t>(std::ceil(0.95 * double(n))) - 1));
        std::nth_element(sorted.begin(), sorted.begin() + k, sorted.end());
        r.flip_p95 = sorted[static_cast<std::size_t>(k)];
    }
    // SSIM: interior pixels only (the window must fit), as in Wang et al. and scikit-image.
    double ssim_sum = 0;
    std::size_t ssim_n = 0;
    for (int y = kSsimRadius; y < h - kSsimRadius; ++y)
        for (int x = kSsimRadius; x < w - kSsimRadius; ++x) {
            ssim_sum += ssim[static_cast<std::size_t>(y) * w + x];
            ++ssim_n;
        }
    r.ssim = ssim_n ? ssim_sum / double(ssim_n) : 1.0;

    const auto ex = tile_edges(r.width, options.tile), ey = tile_edges(r.height, options.tile);
    r.flip_worst_tile = -1;
    r.ssim_worst_tile = 2;
    for (std::size_t ty = 0; ty + 1 < ey.size(); ++ty)
        for (std::size_t tx = 0; tx + 1 < ex.size(); ++tx) {
            double fs = 0, ss = 0;
            std::size_t fn = 0, sn = 0;
            for (std::uint32_t y = ey[ty]; y < ey[ty + 1]; ++y)
                for (std::uint32_t x = ex[tx]; x < ex[tx + 1]; ++x) {
                    const std::size_t i = std::size_t(y) * r.width + x;
                    fs += flip[i];
                    ++fn;
                    if (int(x) >= kSsimRadius && int(x) < w - kSsimRadius && int(y) >= kSsimRadius && int(y) < h - kSsimRadius) {
                        ss += ssim[i];
                        ++sn;
                    }
                }
            const double fm = fn ? fs / double(fn) : 0;
            if (fm > r.flip_worst_tile) {
                r.flip_worst_tile = fm;
                r.worst_tile_x = ex[tx];
                r.worst_tile_y = ey[ty];
                r.worst_tile_w = ex[tx + 1] - ex[tx];
                r.worst_tile_h = ey[ty + 1] - ey[ty];
            }
            if (sn) r.ssim_worst_tile = std::min(r.ssim_worst_tile, ss / double(sn));
        }
    if (r.ssim_worst_tile > 1.5) r.ssim_worst_tile = r.ssim;
    if (options.keep_maps) r.flip_map = std::move(flip);
    return r;
}

// Identical inputs must score exactly zero. Optimised builds may evaluate the reference and test
// filter chains with different floating-point contraction, leaving ~1e-7 residue that would fail
// a zero-tolerance determinism check, so identical images and sub-epsilon residue snap to zero.
void snap_residue(std::vector<float>& flip, bool identical) {
    if (identical) std::fill(flip.begin(), flip.end(), 0.0f);
    for (float& e : flip)
        if (e < 1e-6f) e = 0.0f;
}

constexpr float kHalfMax = 65504.0f;

// Linear RGB (3 floats per pixel) of an HDR image, with NaN and negatives as 0 and infinities and
// huge values clamped to the largest half float.
std::vector<float> sanitized_rgb(const ImageF& img) {
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    std::vector<float> out(n * 3);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t c = 0; c < 3; ++c) {
            const float v = img.pixels[i * 4 + c];
            out[i * 3 + c] = std::isnan(v) || v < 0.0f ? 0.0f : std::min(v, kHalfMax);
        }
    return out;
}

// ACES (Narkowicz fit with FLIP's 0.6 pre-exposure) of linear RGB at `exposure` stops, encoded to
// sRGB RGBA8: the LDR proxy that SSIM, PSNR and the temporal term of an HDR comparison read.
Image aces_proxy(const std::vector<float>& rgb, std::uint32_t w, std::uint32_t h, float exposure) {
    const float m = std::exp2(exposure);
    constexpr float a = 0.6f * 0.6f * 2.51f, b = 0.6f * 0.03f, c = 0.6f * 0.6f * 2.43f, d = 0.6f * 0.59f, e = 0.14f;
    Image out{w, h, std::vector<std::uint8_t>(std::size_t(w) * h * 4)};
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
        for (std::size_t k = 0; k < 3; ++k) {
            const float x = rgb[i * 3 + k] * m;
            const float t = std::clamp((x * x * a + x * b) / (x * x * c + x * d + e), 0.0f, 1.0f);
            const float s = t <= 0.0031308f ? 12.92f * t : 1.055f * std::pow(t, 1.0f / 2.4f) - 0.055f;
            out.pixels[i * 4 + k] = static_cast<std::uint8_t>(std::lround(std::clamp(s, 0.0f, 1.0f) * 255.0f));
        }
        out.pixels[i * 4 + 3] = 255;
    }
    return out;
}

struct ExposureRange {
    float start{0}, stop{0};
    std::uint32_t count{2};
};

bool finite_range(const CompareOptions& o) { return std::isfinite(o.hdr_start_exposure) && std::isfinite(o.hdr_stop_exposure); }

// The sweep for one HDR comparison: the caller's, FLIP's automatic range from the reference (or
// the test when the reference is black), or 0..0 when both are black.
Result<ExposureRange> exposure_range(const CompareOptions& options, std::span<const std::vector<float>* const> references,
                                     std::span<const std::vector<float>* const> tests, std::uint32_t w, std::uint32_t h) {
    ExposureRange r;
    bool have = false;
    if (finite_range(options)) {
        if (options.hdr_start_exposure > options.hdr_stop_exposure)
            return make_error(ErrorCode::InvalidArgument, std::format("start exposure {} is above stop exposure {}",
                                                                      options.hdr_start_exposure, options.hdr_stop_exposure));
        r.start = options.hdr_start_exposure;
        r.stop = options.hdr_stop_exposure;
        have = true;
    } else {
        for (const auto* set : {&references, &tests}) {
            for (const auto* rgb : *set) {
                float s = 0, e = 0;
                if (!gamut_flip::hdr_exposure_range(rgb->data(), int(w), int(h), s, e)) continue;
                r.start = have ? std::min(r.start, s) : s;
                r.stop = have ? std::max(r.stop, e) : e;
                have = true;
            }
            if (have) break;
        }
        if (std::isfinite(options.hdr_start_exposure)) r.start = options.hdr_start_exposure;
        if (std::isfinite(options.hdr_stop_exposure)) r.stop = options.hdr_stop_exposure;
        if (r.start > r.stop) std::swap(r.start, r.stop);
    }
    const double span = double(r.stop) - double(r.start);
    const std::uint32_t automatic = static_cast<std::uint32_t>(std::max(2.0, std::ceil(span)));
    r.count = options.hdr_exposures >= 2 ? options.hdr_exposures : automatic;
    if (r.count > kMaxHdrExposures)
        return make_error(ErrorCode::InvalidArgument,
                          std::format("{} exposures ({:.2f} to {:.2f} stops) is more than the {} an HDR comparison evaluates; "
                                      "narrow the range or set the exposure count",
                                      r.count, r.start, r.stop, kMaxHdrExposures));
    return r;
}

Status check_sizes(std::uint32_t rw, std::uint32_t rh, std::size_t rsize, std::uint32_t tw, std::uint32_t th, std::size_t tsize) {
    if (rw != tw || rh != th)
        return make_error(ErrorCode::InvalidArgument, std::format("image sizes differ: reference {}x{}, test {}x{}", rw, rh, tw, th));
    const std::size_t n = static_cast<std::size_t>(rw) * rh;
    if (rw < 11 || rh < 11 || rsize != n * 4 || tsize != n * 4)
        return make_error(ErrorCode::InvalidArgument, "images must be RGBA and at least 11x11 pixels");
    return {};
}

// HDR comparison of sanitised linear RGB with a fixed exposure range.
ImageComparison compare_hdr_rgb(const std::vector<float>& ref, const std::vector<float>& test, std::uint32_t w, std::uint32_t h,
                                const ExposureRange& range, const CompareOptions& options, unsigned threads, bool ssim_beside) {
    const float mid = 0.5f * (range.start + range.stop);
    const Image ref_proxy = aces_proxy(ref, w, h, mid), test_proxy = aces_proxy(test, w, h, mid);
    std::future<std::vector<float>> ssim_job;
    if (ssim_beside) ssim_job = std::async(std::launch::async, [&] { return ssim_map(ref_proxy, test_proxy); });
    std::vector<int> worst;
    std::vector<float> flip = gamut_flip::hdr_error_map(ref.data(), test.data(), int(w), int(h), default_ppd(options), range.start,
                                                        range.stop, int(range.count), threads, &worst);
    snap_residue(flip, ref == test);
    const auto ssim = ssim_job.valid() ? ssim_job.get() : ssim_map(ref_proxy, test_proxy);
    std::size_t worst_pixel = 0;
    for (std::size_t i = 1; i < flip.size(); ++i)
        if (flip[i] > flip[worst_pixel]) worst_pixel = i;
    ImageComparison r = pool_metrics(ref_proxy, test_proxy, std::move(flip), ssim, options);
    r.hdr = true;
    r.exposure_start = range.start;
    r.exposure_stop = range.stop;
    r.exposures = range.count;
    const float step = (range.stop - range.start) / float(range.count - 1);
    r.worst_exposure = r.flip_max > 0 ? range.start + step * float(worst[worst_pixel]) : mid;
    return r;
}

} // namespace

namespace {

Result<ImageComparison> compare_ldr(const Image& reference, const Image& test, const CompareOptions& options, unsigned threads,
                                    bool ssim_beside) {
    if (auto st = check_sizes(reference.width, reference.height, reference.pixels.size(), test.width, test.height, test.pixels.size()); !st)
        return st.error();
    const int w = static_cast<int>(reference.width), h = static_cast<int>(reference.height);
    // SSIM only reads the inputs, so it can run beside FLIP on another thread.
    std::future<std::vector<float>> ssim_job;
    if (ssim_beside) ssim_job = std::async(std::launch::async, [&] { return ssim_map(reference, test); });
    const auto ref_lin = linear_rgb(reference), test_lin = linear_rgb(test);
    std::vector<float> flip = gamut_flip::ldr_error_map(ref_lin.data(), test_lin.data(), w, h, default_ppd(options), threads);
    snap_residue(flip, reference.pixels == test.pixels);
    const auto ssim = ssim_job.valid() ? ssim_job.get() : ssim_map(reference, test);
    return pool_metrics(reference, test, std::move(flip), ssim, options);
}

} // namespace

Result<ImageComparison> compare_images(const Image& reference, const Image& test, const CompareOptions& options) {
    return compare_ldr(reference, test, options, flip_threads(options), options.threads != 1);
}

Result<ImageComparison> compare_images_hdr(const ImageF& reference, const ImageF& test, const CompareOptions& options) {
    if (auto st = check_sizes(reference.width, reference.height, reference.pixels.size(), test.width, test.height, test.pixels.size()); !st)
        return st.error();
    const auto ref = sanitized_rgb(reference), tst = sanitized_rgb(test);
    const std::vector<float>* refs[] = {&ref};
    const std::vector<float>* tests[] = {&tst};
    auto range = exposure_range(options, refs, tests, reference.width, reference.height);
    if (!range) return range.error();
    return compare_hdr_rgb(ref, tst, reference.width, reference.height, *range, options, flip_threads(options), options.threads != 1);
}

Image flip_heatmap(const ImageComparison& c) {
    Image out{c.width, c.height, {}};
    if (c.flip_map.size() != std::size_t(c.width) * c.height) return out;
    out.pixels.resize(c.flip_map.size() * 4);
    for (std::size_t i = 0; i < c.flip_map.size(); ++i) {
        float rgb[3];
        gamut_flip::magma(c.flip_map[i], rgb);
        for (std::size_t k = 0; k < 3; ++k)
            out.pixels[i * 4 + k] = static_cast<std::uint8_t>(std::lround(std::clamp(rgb[k], 0.0f, 1.0f) * 255.0f));
        out.pixels[i * 4 + 3] = 255;
    }
    return out;
}

namespace {

double temporal_term(const std::vector<float>& ref_y, const std::vector<float>& prev_ref, const std::vector<float>& test_y,
                     const std::vector<float>& prev_test) {
    double sum = 0;
    for (std::size_t i = 0; i < ref_y.size(); ++i) sum += std::abs((test_y[i] - prev_test[i]) - (ref_y[i] - prev_ref[i]));
    return sum / double(ref_y.size());
}

// Scores `count` frames on worker threads and folds them in order, so the result does not depend
// on the thread count. `compare(f, flip_threads, ssim_beside)` scores frame f; `temporal(f)` (f >= 1) returns the
// temporal term into frame f, or an error message.
template <class Compare, class Temporal>
Result<SequenceComparison> score_sequence(std::size_t count, const CompareOptions& options, Compare&& compare, Temporal&& temporal) {
    struct FrameResult {
        std::optional<Result<ImageComparison>> cmp;
        double temporal{0};
        std::string temporal_error;
    };
    std::vector<FrameResult> results(count);
    const unsigned total = flip_threads(options);
    const std::size_t workers = std::min<std::size_t>(count, total);
    // Frames run in parallel; threads the frame loop does not use split each frame's FLIP.
    const unsigned per_frame = std::max(1u, static_cast<unsigned>(total / std::max<std::size_t>(1, workers)));
    const bool ssim_beside = options.threads != 1;
    const auto score = [&](std::size_t f) {
        results[f].cmp = compare(f, per_frame, ssim_beside);
        if (f == 0) return;
        std::string why;
        results[f].temporal = temporal(f, why);
        results[f].temporal_error = std::move(why);
    };
    if (workers <= 1) {
        for (std::size_t f = 0; f < count; ++f) score(f);
    } else {
        std::atomic<std::size_t> next{0};
        std::vector<std::jthread> pool;
        pool.reserve(workers);
        for (std::size_t t = 0; t < workers; ++t)
            pool.emplace_back([&] {
                for (std::size_t f = next.fetch_add(1); f < count; f = next.fetch_add(1)) score(f);
            });
    }

    SequenceComparison s;
    s.ssim_worst_tile = 1;
    for (std::size_t f = 0; f < count; ++f) {
        auto& c = *results[f].cmp;
        if (!c) return make_error(c.error().code, std::format("frame {}: {}", f, c.error().message));
        if (!results[f].temporal_error.empty()) return make_error(ErrorCode::InvalidArgument, results[f].temporal_error);
        s.flip_mean += c->flip_mean;
        if (c->flip_mean > s.flip_worst_frame || f == 0) {
            s.flip_worst_frame = c->flip_mean;
            s.worst_frame = f;
        }
        s.flip_worst_tile = std::max(s.flip_worst_tile, c->flip_worst_tile);
        s.ssim_worst_tile = std::min(s.ssim_worst_tile, c->ssim_worst_tile);
        if (f > 0 && results[f].temporal > s.temporal_error) {
            s.temporal_error = results[f].temporal;
            s.temporal_worst_frame = f;
        }
        s.frames.push_back(std::move(*c));
    }
    s.flip_mean /= double(s.frames.size());
    return s;
}

Status check_frame_counts(std::size_t reference, std::size_t test) {
    if (reference == 0 || reference != test)
        return make_error(ErrorCode::InvalidArgument,
                          std::format("sequences need the same, nonzero number of frames (reference {}, test {})", reference, test));
    return {};
}

} // namespace

Result<SequenceComparison> compare_sequences(std::span<const Image> reference, std::span<const Image> test,
                                             const CompareOptions& options) {
    if (auto st = check_frame_counts(reference.size(), test.size()); !st) return st.error();
    return score_sequence(
        reference.size(), options, [&](std::size_t f, unsigned threads, bool ssim_beside) {
            return compare_ldr(reference[f], test[f], options, threads, ssim_beside);
        },
        [&](std::size_t f, std::string& why) {
            if (reference[f].pixels.size() != reference[f - 1].pixels.size() || test[f].pixels.size() != test[f - 1].pixels.size() ||
                reference[f].pixels.size() != test[f].pixels.size()) {
                why = std::format("frame {} has a different size from frame {}", f, f - 1);
                return 0.0;
            }
            return temporal_term(linear_luma(reference[f]), linear_luma(reference[f - 1]), linear_luma(test[f]), linear_luma(test[f - 1]));
        });
}

Result<SequenceComparison> compare_sequences_hdr(std::span<const ImageF> reference, std::span<const ImageF> test,
                                                 const CompareOptions& options) {
    if (auto st = check_frame_counts(reference.size(), test.size()); !st) return st.error();
    const std::size_t count = reference.size();
    for (std::size_t f = 0; f < count; ++f) {
        if (auto st = check_sizes(reference[f].width, reference[f].height, reference[f].pixels.size(), test[f].width, test[f].height,
                                  test[f].pixels.size());
            !st)
            return make_error(st.error().code, std::format("frame {}: {}", f, st.error().message));
        if (f > 0 && (reference[f].width != reference[0].width || reference[f].height != reference[0].height))
            return make_error(ErrorCode::InvalidArgument, std::format("frame {} has a different size from frame {}", f, f - 1));
    }
    std::vector<std::vector<float>> ref(count), tst(count);
    std::vector<const std::vector<float>*> ref_ptr(count), test_ptr(count);
    for (std::size_t f = 0; f < count; ++f) {
        ref[f] = sanitized_rgb(reference[f]);
        tst[f] = sanitized_rgb(test[f]);
        ref_ptr[f] = &ref[f];
        test_ptr[f] = &tst[f];
    }
    // One exposure range for the whole sequence, so every frame (and the temporal term between
    // frames) is judged at the same exposures.
    const std::uint32_t w = reference[0].width, h = reference[0].height;
    auto range = exposure_range(options, ref_ptr, test_ptr, w, h);
    if (!range) return range.error();
    const float mid = 0.5f * (range->start + range->stop);
    const auto proxy_luma = [&](const std::vector<float>& rgb) { return linear_luma(aces_proxy(rgb, w, h, mid)); };
    return score_sequence(
        count, options, [&](std::size_t f, unsigned threads, bool ssim_beside) -> Result<ImageComparison> {
            return compare_hdr_rgb(ref[f], tst[f], w, h, *range, options, threads, ssim_beside);
        },
        [&](std::size_t f, std::string&) {
            return temporal_term(proxy_luma(ref[f]), proxy_luma(ref[f - 1]), proxy_luma(tst[f]), proxy_luma(tst[f - 1]));
        });
}

std::vector<std::string> check_limits(const SequenceComparison& r, const CompareLimits& l) {
    std::vector<std::string> out;
    if (l.max_flip_mean >= 0 && r.flip_worst_frame > l.max_flip_mean)
        out.push_back(std::format("mean FLIP {:.4f} (frame {}) is above {:.4f}", r.flip_worst_frame, r.worst_frame, l.max_flip_mean));
    if (l.max_flip_tile >= 0 && r.flip_worst_tile > l.max_flip_tile)
        out.push_back(std::format("worst-tile FLIP {:.4f} is above {:.4f}", r.flip_worst_tile, l.max_flip_tile));
    double ssim_min = 1;
    for (const auto& f : r.frames) ssim_min = std::min(ssim_min, f.ssim);
    if (l.min_ssim >= 0 && ssim_min < l.min_ssim) out.push_back(std::format("SSIM {:.4f} is below {:.4f}", ssim_min, l.min_ssim));
    if (l.min_ssim_tile >= 0 && r.ssim_worst_tile < l.min_ssim_tile)
        out.push_back(std::format("worst-tile SSIM {:.4f} is below {:.4f}", r.ssim_worst_tile, l.min_ssim_tile));
    if (l.max_temporal >= 0 && r.temporal_error > l.max_temporal)
        out.push_back(std::format("temporal error {:.4f} (frame {}) is above {:.4f}", r.temporal_error, r.temporal_worst_frame, l.max_temporal));
    return out;
}

} // namespace gamut::render
