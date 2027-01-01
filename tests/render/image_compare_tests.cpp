// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/render/image_compare.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::render;

namespace {
// Smooth gradient with some structure (a soft ring), so blur and noise change it measurably.
Image scene(std::uint32_t w, std::uint32_t h, float phase = 0) {
    Image img{w, h, std::vector<std::uint8_t>(std::size_t(w) * h * 4)};
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const float fx = float(x) / float(w), fy = float(y) / float(h);
            const float ring = 0.5f + 0.5f * std::sin(40.0f * std::hypot(fx - 0.5f, fy - 0.5f) + phase);
            const std::size_t i = (std::size_t(y) * w + x) * 4;
            img.pixels[i] = static_cast<std::uint8_t>(40 + 160 * fx);
            img.pixels[i + 1] = static_cast<std::uint8_t>(30 + 180 * ring);
            img.pixels[i + 2] = static_cast<std::uint8_t>(60 + 120 * fy);
            img.pixels[i + 3] = 255;
        }
    return img;
}

Image noisy(const Image& src, int amplitude, std::uint32_t seed = 1) {
    Image out = src;
    std::uint32_t s = seed;
    for (std::size_t i = 0; i < out.pixels.size(); ++i) {
        if (i % 4 == 3) continue;
        s = s * 1664525u + 1013904223u;
        const int n = int((s >> 16) % std::uint32_t(2 * amplitude + 1)) - amplitude;
        out.pixels[i] = static_cast<std::uint8_t>(std::clamp(int(out.pixels[i]) + n, 0, 255));
    }
    return out;
}

Image box_blur(const Image& src) {
    Image out = src;
    const int w = int(src.width), h = int(src.height);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) {
                int sum = 0, n = 0;
                for (int dy = -2; dy <= 2; ++dy)
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int xx = std::clamp(x + dx, 0, w - 1), yy = std::clamp(y + dy, 0, h - 1);
                        sum += src.pixels[(std::size_t(yy) * w + xx) * 4 + c];
                        ++n;
                    }
                out.pixels[(std::size_t(y) * w + x) * 4 + c] = static_cast<std::uint8_t>(sum / n);
            }
    return out;
}
} // namespace

TEST_CASE("identical images compare as identical") {
    const Image a = scene(96, 64);
    auto r = compare_images(a, a, {.keep_maps = true});
    REQUIRE(r.ok());
    CHECK(r->flip_mean == doctest::Approx(0.0));
    CHECK(r->flip_max == doctest::Approx(0.0));
    CHECK(r->ssim == doctest::Approx(1.0));
    CHECK(r->ssim_worst_tile == doctest::Approx(1.0));
    CHECK(std::isinf(r->psnr));
    CHECK(r->visible_fraction == 0.0);
    const Image heat = flip_heatmap(*r);
    CHECK(heat.width == 96);
    CHECK(heat.height == 64);
    CHECK(heat.pixels.size() == std::size_t(96) * 64 * 4);
}

TEST_CASE("noise and blur lower SSIM and raise FLIP, more distortion scores worse") {
    const Image a = scene(128, 96);
    auto light = compare_images(a, noisy(a, 4));
    auto heavy = compare_images(a, noisy(a, 40));
    auto blur = compare_images(a, box_blur(a));
    REQUIRE(light.ok());
    REQUIRE(heavy.ok());
    REQUIRE(blur.ok());
    CHECK(light->ssim < 1.0);
    CHECK(heavy->ssim < light->ssim);
    CHECK(heavy->flip_mean > light->flip_mean);
    CHECK(heavy->psnr < light->psnr);
    CHECK(blur->ssim < 0.99);
    CHECK(blur->flip_mean > 0.0);
}

TEST_CASE("a small local defect shows in the worst tile while the mean stays low") {
    const Image a = scene(256, 256);
    Image b = a;
    // A 16x16 magenta patch at (200, 40): one broken "face" in an otherwise correct frame.
    for (std::uint32_t y = 40; y < 56; ++y)
        for (std::uint32_t x = 200; x < 216; ++x) {
            const std::size_t i = (std::size_t(y) * 256 + x) * 4;
            b.pixels[i] = 255;
            b.pixels[i + 1] = 0;
            b.pixels[i + 2] = 255;
        }
    auto r = compare_images(a, b, {.tile = 64});
    REQUIRE(r.ok());
    CHECK(r->flip_mean < 0.01);           // the average hides it...
    CHECK(r->flip_worst_tile > 0.03);     // ...the worst tile does not
    CHECK(r->flip_worst_tile > 5 * r->flip_mean);
    CHECK(r->ssim_worst_tile < r->ssim);
    CHECK(r->worst_tile_x <= 200);
    CHECK(r->worst_tile_x + r->worst_tile_w >= 216);
    CHECK(r->worst_tile_y <= 40);
    CHECK(r->worst_tile_y + r->worst_tile_h >= 56);
    CHECK(r->visible_fraction > 0.0);
    CHECK(r->visible_fraction < 0.02);

    CompareLimits limits;
    limits.max_flip_mean = 0.05;
    SequenceComparison seq;
    seq.frames.push_back(*r);
    seq.flip_worst_frame = r->flip_mean;
    seq.flip_worst_tile = r->flip_worst_tile;
    seq.ssim_worst_tile = r->ssim_worst_tile;
    CHECK(check_limits(seq, limits).empty());
    limits.max_flip_tile = 0.02;
    CHECK(check_limits(seq, limits).size() == 1);
}

TEST_CASE("sequence comparison catches flicker that per-frame means miss") {
    std::vector<Image> ref, steady, flicker;
    for (int f = 0; f < 6; ++f) {
        ref.push_back(scene(64, 48, 0.2f * float(f)));
        steady.push_back(ref.back());
        // Alternate small brightness offsets: each frame alone is only slightly off.
        Image b = ref.back();
        const int d = (f % 2) ? 6 : -6;
        for (std::size_t i = 0; i < b.pixels.size(); ++i)
            if (i % 4 != 3) b.pixels[i] = static_cast<std::uint8_t>(std::clamp(int(b.pixels[i]) + d, 0, 255));
        flicker.push_back(std::move(b));
    }
    auto same = compare_sequences(ref, steady);
    auto bad = compare_sequences(ref, flicker);
    REQUIRE(same.ok());
    REQUIRE(bad.ok());
    CHECK(same->temporal_error == doctest::Approx(0.0));
    CHECK(same->flip_mean == doctest::Approx(0.0));
    CHECK(bad->temporal_error > 0.005);
    CHECK(bad->temporal_worst_frame >= 1);
    CHECK(bad->frames.size() == 6);
    CompareLimits limits;
    limits.max_temporal = 0.002;
    CHECK(check_limits(*same, limits).empty());
    CHECK_FALSE(check_limits(*bad, limits).empty());
}

TEST_CASE("comparison rejects mismatched inputs") {
    CHECK_FALSE(compare_images(scene(32, 32), scene(33, 32)).ok());
    CHECK_FALSE(compare_images(scene(8, 8), scene(8, 8)).ok());
    std::vector<Image> one{scene(32, 32)}, two{scene(32, 32), scene(32, 32)};
    CHECK_FALSE(compare_sequences(one, two).ok());
    CHECK(pixels_per_degree(0.7f, 3840.0f, 0.7f) == doctest::Approx(67.02).epsilon(0.01));
}

TEST_CASE("sequence results do not depend on the thread count") {
    std::vector<Image> ref, test;
    for (int f = 0; f < 7; ++f) {
        ref.push_back(scene(96, 64, 0.3f * float(f)));
        test.push_back(noisy(ref.back(), 3 + f, std::uint32_t(f + 1)));
    }
    CompareOptions one;
    one.threads = 1;
    one.keep_maps = true;
    CompareOptions many = one;
    many.threads = 4;
    auto a = compare_sequences(ref, test, one);
    auto b = compare_sequences(ref, test, many);
    REQUIRE(a.ok());
    REQUIRE(b.ok());
    CHECK(a->flip_mean == b->flip_mean);
    CHECK(a->worst_frame == b->worst_frame);
    CHECK(a->flip_worst_tile == b->flip_worst_tile);
    CHECK(a->ssim_worst_tile == b->ssim_worst_tile);
    CHECK(a->temporal_error == b->temporal_error);
    CHECK(a->temporal_worst_frame == b->temporal_worst_frame);
    REQUIRE(a->frames.size() == b->frames.size());
    for (std::size_t f = 0; f < a->frames.size(); ++f) {
        CHECK(a->frames[f].ssim == b->frames[f].ssim);
        CHECK(a->frames[f].flip_p95 == b->frames[f].flip_p95);
        CHECK(a->frames[f].flip_map == b->frames[f].flip_map);
    }

    // A frame of the wrong size is still reported by number with many threads.
    test[4] = scene(95, 64);
    auto bad = compare_sequences(ref, test, many);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("frame 4") != std::string::npos);
}

namespace {
// Linear HDR scene: a soft ring over a gradient, with a bright "sky" band in the top quarter whose
// radiance is `sky` (well above 1, so an LDR clamp flattens it).
ImageF hdr_scene(std::uint32_t w, std::uint32_t h, float sky = 6.0f, float phase = 0) {
    ImageF img{w, h, std::vector<float>(std::size_t(w) * h * 4)};
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const float fx = float(x) / float(w), fy = float(y) / float(h);
            const float ring = 0.5f + 0.5f * std::sin(40.0f * std::hypot(fx - 0.5f, fy - 0.5f) + phase);
            const std::size_t i = (std::size_t(y) * w + x) * 4;
            const bool top = y < h / 4;
            img.pixels[i] = top ? sky * (0.8f + 0.2f * fx) : 0.05f + 0.4f * fx;
            img.pixels[i + 1] = top ? sky * 0.9f : 0.03f + 0.5f * ring;
            img.pixels[i + 2] = top ? sky : 0.08f + 0.3f * fy;
            img.pixels[i + 3] = 1.0f;
        }
    return img;
}

// sRGB RGBA8 of an HDR image clamped to [0, 1]: what an LDR capture of it would hold.
Image clamped_ldr(const ImageF& src) {
    Image out{src.width, src.height, std::vector<std::uint8_t>(src.pixels.size())};
    for (std::size_t i = 0; i < src.pixels.size(); ++i) {
        const float v = std::clamp(src.pixels[i], 0.0f, 1.0f);
        const float s = i % 4 == 3 ? v : (v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
        out.pixels[i] = static_cast<std::uint8_t>(std::lround(s * 255.0f));
    }
    return out;
}
} // namespace

TEST_CASE("HDR-FLIP: identical HDR images score zero over an automatic exposure range (ADR-1644)") {
    const ImageF a = hdr_scene(96, 64);
    auto r = compare_images_hdr(a, a, {.keep_maps = true});
    REQUIRE(r.ok());
    CHECK(r->hdr);
    CHECK(r->flip_mean == 0.0);
    CHECK(r->flip_max == 0.0);
    CHECK(r->ssim == doctest::Approx(1.0));
    CHECK(std::isinf(r->psnr));
    CHECK(r->exposures >= 2);
    CHECK(r->exposure_start < r->exposure_stop);
    CHECK(r->flip_map.size() == std::size_t(96) * 64);
}

TEST_CASE("HDR-FLIP: a highlight change that an LDR clamp hides is visible (ADR-1644)") {
    const ImageF ref = hdr_scene(128, 96, 6.0f), test = hdr_scene(128, 96, 12.0f);
    // Clamped to LDR, both skies are pure white: LDR-FLIP sees nothing.
    auto ldr = compare_images(clamped_ldr(ref), clamped_ldr(test));
    REQUIRE(ldr.ok());
    CHECK(ldr->flip_mean == 0.0);
    auto hdr = compare_images_hdr(ref, test);
    REQUIRE(hdr.ok());
    CHECK(hdr->flip_mean > 0.01);
    // The error is in the sky band, at a low (dark) exposure where the sky is not saturated.
    CHECK(hdr->worst_tile_y < 96 / 4);
    CHECK(hdr->worst_exposure < 0.5f * (hdr->exposure_start + hdr->exposure_stop));
    // A small change scores lower than a large one.
    auto slight = compare_images_hdr(ref, hdr_scene(128, 96, 6.5f));
    REQUIRE(slight.ok());
    CHECK(slight->flip_mean > 0.0);
    CHECK(slight->flip_mean < hdr->flip_mean);
}

TEST_CASE("HDR-FLIP: black, NaN and infinite pixels are handled without aborting (ADR-1644)") {
    const ImageF black{32, 32, std::vector<float>(32 * 32 * 4, 0.0f)};
    auto both_black = compare_images_hdr(black, black);
    REQUIRE(both_black.ok());
    CHECK(both_black->flip_mean == 0.0);
    // A black reference takes the exposure range from the test instead.
    auto black_ref = compare_images_hdr(black, hdr_scene(32, 32));
    REQUIRE(black_ref.ok());
    CHECK(black_ref->flip_mean > 0.1);

    const ImageF ref = hdr_scene(48, 48);
    ImageF broken = ref;
    broken.pixels[(20 * 48 + 20) * 4] = std::numeric_limits<float>::quiet_NaN();
    broken.pixels[(30 * 48 + 30) * 4 + 1] = std::numeric_limits<float>::infinity();
    broken.pixels[(30 * 48 + 10) * 4 + 2] = -5.0f;
    auto r = compare_images_hdr(ref, broken, {.keep_maps = true});
    REQUIRE(r.ok());
    CHECK(std::isfinite(r->flip_mean));
    CHECK(r->flip_mean > 0.0);
    CHECK(r->flip_map[30 * 48 + 30] > 0.1f);
}

TEST_CASE("HDR-FLIP: explicit exposure ranges are used and bad ones rejected (ADR-1644)") {
    const ImageF ref = hdr_scene(64, 48), test = hdr_scene(64, 48, 9.0f);
    CompareOptions o;
    o.hdr_start_exposure = -3.0f;
    o.hdr_stop_exposure = 1.0f;
    o.hdr_exposures = 5;
    auto r = compare_images_hdr(ref, test, o);
    REQUIRE(r.ok());
    CHECK(r->exposure_start == -3.0f);
    CHECK(r->exposure_stop == 1.0f);
    CHECK(r->exposures == 5);
    // The worst exposure is one of the five evaluated (one stop apart).
    CHECK(r->worst_exposure == std::round(r->worst_exposure));
    CHECK(r->worst_exposure >= -3.0f);
    CHECK(r->worst_exposure <= 1.0f);

    // One end given: the other comes from the reference.
    CompareOptions half;
    half.hdr_stop_exposure = 2.0f;
    auto h = compare_images_hdr(ref, test, half);
    REQUIRE(h.ok());
    CHECK(h->exposure_stop == 2.0f);

    CompareOptions reversed = o;
    reversed.hdr_start_exposure = 2.0f;
    CHECK_FALSE(compare_images_hdr(ref, test, reversed).ok());
    CompareOptions too_many = o;
    too_many.hdr_exposures = kMaxHdrExposures + 1;
    CHECK_FALSE(compare_images_hdr(ref, test, too_many).ok());
    CompareOptions too_wide;
    too_wide.hdr_start_exposure = -40.0f;
    too_wide.hdr_stop_exposure = 40.0f;
    CHECK_FALSE(compare_images_hdr(ref, test, too_wide).ok());
    CHECK_FALSE(compare_images_hdr(hdr_scene(8, 8), hdr_scene(8, 8)).ok());
    CHECK_FALSE(compare_images_hdr(hdr_scene(32, 32), hdr_scene(33, 32)).ok());
}

TEST_CASE("HDR-FLIP: results do not depend on the thread count (ADR-1644)") {
    const ImageF ref = hdr_scene(80, 60), test = hdr_scene(80, 60, 8.0f, 0.4f);
    CompareOptions one;
    one.threads = 1;
    one.keep_maps = true;
    CompareOptions many = one;
    many.threads = 4;
    auto a = compare_images_hdr(ref, test, one);
    auto b = compare_images_hdr(ref, test, many);
    REQUIRE(a.ok());
    REQUIRE(b.ok());
    CHECK(a->flip_map == b->flip_map);
    CHECK(a->worst_exposure == b->worst_exposure);
    CHECK(a->ssim == b->ssim);
}

TEST_CASE("HDR-FLIP: sequences share one exposure range and a temporal term (ADR-1644)") {
    std::vector<ImageF> ref, same, flicker;
    for (int f = 0; f < 4; ++f) {
        ref.push_back(hdr_scene(64, 48, 4.0f + 2.0f * float(f), 0.3f * float(f)));
        same.push_back(ref.back());
        flicker.push_back(hdr_scene(64, 48, f % 2 ? 3.0f : 9.0f, 0.3f * float(f)));
    }
    auto s = compare_sequences_hdr(ref, same);
    REQUIRE(s.ok());
    CHECK(s->flip_mean == 0.0);
    CHECK(s->temporal_error == 0.0);
    REQUIRE(s->frames.size() == 4);
    for (const auto& f : s->frames) {
        CHECK(f.exposure_start == s->frames[0].exposure_start);
        CHECK(f.exposure_stop == s->frames[0].exposure_stop);
    }
    auto t = compare_sequences_hdr(ref, flicker);
    REQUIRE(t.ok());
    CHECK(t->flip_mean > 0.0);
    CHECK(t->temporal_error > 0.0);

    std::vector<ImageF> short_seq{ref[0]};
    CHECK_FALSE(compare_sequences_hdr(ref, short_seq).ok());
    std::vector<ImageF> resized = same;
    resized[2] = hdr_scene(63, 48);
    auto bad = compare_sequences_hdr(ref, resized);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("frame 2") != std::string::npos);
}

TEST_CASE("one frame's FLIP split into row bands matches a single pass bit for bit (ADR-1645)") {
    const Image ref = scene(120, 410, 0.7f);
    Image test = noisy(box_blur(ref), 6, 9);
    // A sharp defect straddling where the 2- and 3-band splits fall, so the halo matters.
    for (std::uint32_t y = 195; y < 215; ++y)
        for (std::uint32_t x = 30; x < 50; ++x) test.pixels[(std::size_t(y) * 120 + x) * 4] = 255;
    for (const float ppd : {0.0f, 20.0f, 140.0f}) {
        CompareOptions one;
        one.threads = 1;
        one.keep_maps = true;
        one.pixels_per_degree = ppd;
        auto base = compare_images(ref, test, one);
        REQUIRE(base.ok());
        for (const std::uint32_t threads : {2u, 3u, 7u, 64u}) {
            CompareOptions many = one;
            many.threads = threads;
            auto r = compare_images(ref, test, many);
            REQUIRE(r.ok());
            CHECK(r->flip_map == base->flip_map);
            CHECK(r->flip_mean == base->flip_mean);
            CHECK(r->ssim == base->ssim);
        }
    }
    // HDR exposures split into bands when there are more threads than exposures.
    const ImageF hdr_ref = hdr_scene(64, 300), hdr_test = hdr_scene(64, 300, 10.0f, 0.2f);
    CompareOptions two;
    two.threads = 1;
    two.keep_maps = true;
    two.hdr_start_exposure = -2.0f;
    two.hdr_stop_exposure = 0.0f;
    two.hdr_exposures = 2;
    auto hdr_base = compare_images_hdr(hdr_ref, hdr_test, two);
    REQUIRE(hdr_base.ok());
    two.threads = 6;
    auto hdr_banded = compare_images_hdr(hdr_ref, hdr_test, two);
    REQUIRE(hdr_banded.ok());
    CHECK(hdr_banded->flip_map == hdr_base->flip_map);
    CHECK(hdr_banded->worst_exposure == hdr_base->worst_exposure);
}
