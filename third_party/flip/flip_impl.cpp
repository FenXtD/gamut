// SPDX-License-Identifier: BSD-3-Clause AND Apache-2.0
// Single translation unit hosting NVIDIA's FLIP.h (BSD-3-Clause, third_party/flip/LICENSE),
// vendored from https://github.com/NVlabs/flip at d3ab02a4425eb167d8a4021b382a2bafc6e6c838.
// Compiled without Gamut warning flags; gamut/render/image_compare.cpp calls these wrappers.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "FLIP.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>

namespace gamut_flip {

// LDR-FLIP of two linear-RGB images in [0, 1] (3 floats per pixel), at the given pixels per degree.
std::vector<float> ldr_error_map(const float* reference, const float* test, int width, int height, float ppd) {
    FLIP::Parameters parameters;
    parameters.PPD = ppd;
    FLIP::image<FLIP::color3> ref, tst;
    ref.setPixels(reference, width, height);
    tst.setPixels(test, width, height);
    FLIP::image<float> map(width, height, 0.0f);
    FLIP::evaluate(ref, tst, false, parameters, map);
    std::vector<float> out(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) out[static_cast<std::size_t>(y) * width + x] = map.get(x, y);
    return out;
}

// Exposure range HDR-FLIP sweeps for a reference image (FLIP's rule, ACES tone mapper): from the
// exposure that maps the brightest pixel to 0.85 to the one that maps the median there. Returns
// false when the image has no positive luminance (FLIP itself would abort the process).
bool hdr_exposure_range(const float* reference, int width, int height, float& start, float& stop) {
    FLIP::image<FLIP::color3> ref;
    ref.setPixels(reference, width, height);
    const float* tc = FLIP::ToneMappingCoefficients[1];
    const float t = 0.85f;
    float x_min = 0.0f, x_max = 0.0f;
    FLIP::solveSecondDegree(x_min, x_max, tc[0] - t * tc[3], tc[1] - t * tc[4], tc[2] - t * tc[5]);
    std::vector<float> lum(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    float y_max = 0.0f;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const float l = FLIP::color3::linearRGBToLuminance(ref.get(x, y));
            lum[static_cast<std::size_t>(y) * width + x] = l;
            y_max = std::max(y_max, l);
        }
    if (!(y_max > 0.0f) || !std::isfinite(y_max)) return false;
    const std::size_t mid = lum.size() / 2;
    std::nth_element(lum.begin(), lum.begin() + static_cast<std::ptrdiff_t>(mid), lum.end());
    const float y_median = std::max(lum[mid], std::numeric_limits<float>::epsilon());
    start = std::log2(x_max / y_max);
    stop = std::log2(x_max / y_median);
    return std::isfinite(start) && std::isfinite(stop) && start <= stop;
}

// HDR-FLIP (Andersson et al. 2021) of two linear-RGB images (3 floats per pixel, finite and
// non-negative): the per-pixel maximum of LDR-FLIP over `exposures` ACES-tone-mapped exposures
// evenly spaced from `start` to `stop` (exposures >= 2). Exposures are independent, so they run on
// up to `threads` threads, each keeping a running maximum; the merged result does not depend on
// the thread count. `worst_exposure` receives, per pixel, the index of the exposure that gave the
// maximum (the lowest index on ties).
std::vector<float> hdr_error_map(const float* reference, const float* test, int width, int height, float ppd, float start,
                                 float stop, int exposures, unsigned threads, std::vector<int>* worst_exposure) {
    const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    exposures = std::max(2, exposures);
    FLIP::image<FLIP::color3> ref_in, test_in;
    ref_in.setPixels(reference, width, height);
    test_in.setPixels(test, width, height);
    const float step = (stop - start) / float(exposures - 1);
    struct Running {
        std::vector<float> error;
        std::vector<int> index;
    };
    const unsigned workers = std::max(1u, std::min<unsigned>(threads, static_cast<unsigned>(exposures)));
    std::vector<Running> running(workers);
    const auto run = [&](unsigned worker, int i) {
        FLIP::image<FLIP::color3> r(width, height), t(width, height);
        r.copy(ref_in);
        t.copy(test_in);
        const float exposure = start + float(i) * step;
        r.expose(exposure);
        t.expose(exposure);
        r.toneMap("aces");
        t.toneMap("aces");
        r.clamp();
        t.clamp();
        FLIP::image<float> map(width, height, 0.0f);
        map.LDR_FLIP(r, t, ppd);
        auto& acc = running[worker];
        if (acc.error.empty()) {
            acc.error.assign(n, -1.0f);
            acc.index.assign(n, 0);
        }
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const std::size_t p = static_cast<std::size_t>(y) * width + x;
                const float e = map.get(x, y);
                if (e > acc.error[p] || (e == acc.error[p] && i < acc.index[p])) {
                    acc.error[p] = e;
                    acc.index[p] = i;
                }
            }
    };
    if (workers == 1) {
        for (int i = 0; i < exposures; ++i) run(0, i);
    } else {
        std::atomic<int> next{0};
        std::vector<std::thread> pool;
        pool.reserve(workers);
        for (unsigned k = 0; k < workers; ++k)
            pool.emplace_back([&, k] {
                for (int i = next.fetch_add(1); i < exposures; i = next.fetch_add(1)) run(k, i);
            });
        for (auto& th : pool) th.join();
    }
    std::vector<float> out(n, 0.0f);
    std::vector<int> index(n, 0);
    bool first = true;
    for (const auto& acc : running) {
        if (acc.error.empty()) continue;
        for (std::size_t p = 0; p < n; ++p)
            if (first || acc.error[p] > out[p] || (acc.error[p] == out[p] && acc.index[p] < index[p])) {
                out[p] = acc.error[p];
                index[p] = acc.index[p];
            }
        first = false;
    }
    for (float& e : out) e = std::max(e, 0.0f);
    if (worst_exposure) *worst_exposure = std::move(index);
    return out;
}

float pixels_per_degree(float distance_m, float resolution_x, float width_m) {
    return FLIP::calculatePPD(distance_m, resolution_x, width_m);
}

// FLIP's magma colour map (sRGB in [0, 1]) for an error value in [0, 1].
void magma(float value, float rgb[3]) {
    const int i = value <= 0.0f ? 0 : value >= 1.0f ? 255 : static_cast<int>(value * 255.0f + 0.5f);
    const FLIP::color3 c = FLIP::MapMagma[i];
    rgb[0] = c.x;
    rgb[1] = c.y;
    rgb[2] = c.z;
}

} // namespace gamut_flip
