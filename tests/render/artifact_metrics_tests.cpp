// SPDX-License-Identifier: Apache-2.0
// CPU tests of the rendering-artifact metrics (tests/render/artifact/artifact_metrics.hpp): the GPU
// suite's numbers are only as trustworthy as these functions, so each is checked on synthetic
// images whose correct answer is known.
#include "artifact/artifact_metrics.hpp"
#include "doctest.h"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut::artifact;

namespace {
Frame flat(std::uint32_t w, std::uint32_t h, std::uint8_t v) {
    return from_rgba8(std::vector<std::uint8_t>(std::size_t{w} * h * 4, v), w, h);
}
Frame stripes(std::uint32_t w, std::uint32_t h, int period, int phase) {
    std::vector<std::uint8_t> px(std::size_t{w} * h * 4, 0);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint8_t v = ((static_cast<int>(x) + phase) / period) % 2 ? 255 : 0;
            for (int c = 0; c < 3; ++c) px[(std::size_t{y} * w + x) * 4 + c] = v;
            px[(std::size_t{y} * w + x) * 4 + 3] = 255;
        }
    return from_rgba8(px, w, h);
}
} // namespace

TEST_CASE("artifact metrics: identical images score perfectly") {
    const Frame a = stripes(32, 16, 3, 0);
    CHECK(mae(a, a, full_mask(a)) == doctest::Approx(0.0));
    CHECK(ssim(a, a) == doctest::Approx(1.0));
    CHECK(max_abs(a, a, full_mask(a)) == doctest::Approx(0.0));
    CHECK(ghost_residue(a, a, full_mask(a), 1.0) == doctest::Approx(0.0));
}

TEST_CASE("artifact metrics: sRGB decode and MAE in display units") {
    CHECK(srgb_to_linear(1.0f) == doctest::Approx(1.0f));
    CHECK(srgb_to_linear(0.5f) == doctest::Approx(0.214f).epsilon(0.01));
    CHECK(linear_to_srgb(srgb_to_linear(0.3f)) == doctest::Approx(0.3f).epsilon(0.001));
    const Frame a = flat(8, 8, 100), b = flat(8, 8, 110);
    CHECK(mae(a, b, full_mask(a)) == doctest::Approx(10.0).epsilon(0.02));
    CHECK(psnr(a, b) < 40.0);
}

TEST_CASE("artifact metrics: supersampled reference is a linear-light box filter") {
    // A 2x2 block of one white and three black pixels must downsample to 25 % linear light, not
    // 25 % of the sRGB code value (the classic gamma-space averaging bug).
    std::vector<std::uint8_t> px(2 * 2 * 4, 0);
    for (int c = 0; c < 4; ++c) px[c] = 255;
    const Frame f = downsample_reference(px, 2, 2, 2);
    REQUIRE(f.size() == 1);
    CHECK(f.linear[0] == doctest::Approx(0.25f).epsilon(0.01));
}

TEST_CASE("artifact metrics: flicker separates a static from a shimmering sequence") {
    std::vector<Frame> still, shimmer;
    for (int i = 0; i < 6; ++i) {
        still.push_back(stripes(32, 8, 2, 0));
        shimmer.push_back(stripes(32, 8, 2, (i % 2) * 2)); // every pixel flips each frame
    }
    const Mask m = full_mask(still[0]);
    CHECK(flicker(still, m).mean == doctest::Approx(0.0));
    const Flicker f = flicker(shimmer, m);
    CHECK(f.mean == doctest::Approx(127.5).epsilon(0.01));
    CHECK(f.mean_step == doctest::Approx(255.0).epsilon(0.01));
    // Against a reference that moves the same way the error does not flicker at all.
    std::vector<Mask> masks(shimmer.size(), m);
    CHECK(error_flicker(shimmer, shimmer, masks).mean_step == doctest::Approx(0.0));
}

TEST_CASE("artifact metrics: Laplacian tracks fine detail, edge mask finds edges") {
    const Frame sharp = stripes(32, 8, 1, 0), blurred = flat(32, 8, 128);
    const Mask m = full_mask(sharp);
    CHECK(laplacian(sharp, m) > 100.0);
    CHECK(laplacian(blurred, m) == doctest::Approx(0.0));
    const Frame edge = stripes(32, 8, 16, 0); // one black/white boundary at x = 16
    const Mask e = edge_mask(edge);
    CHECK(count(e) > 0);
    CHECK(count(e) < edge.size() / 2);
    CHECK(e[8 * 4 + 1] == 0); // far from the edge
}

TEST_CASE("artifact metrics: ghost residue is normalised by the object's energy") {
    const Frame ref = flat(4, 4, 0), out = flat(4, 4, 255);
    const Mask m = full_mask(ref);
    CHECK(ghost_residue(out, ref, m, 16.0) == doctest::Approx(1.0));
    CHECK(energy(out, m) == doctest::Approx(16.0));
    CHECK(count(rect_mask(ref, 0, 0, 2, 2)) == 4);
    CHECK(count(mask_and(rect_mask(ref, 0, 0, 2, 2), rect_mask(ref, 1, 1, 4, 4))) == 1);
}
