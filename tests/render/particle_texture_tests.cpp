// SPDX-License-Identifier: Apache-2.0
// Built-in smoke and flame flipbooks (ADR-0987).
#include "gamut/render/particle_textures.hpp"

#include "doctest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ostream>

using namespace gamut;
using render::BuiltinParticleTexture;

namespace {
constexpr std::uint32_t kF = render::kBuiltinFlipbookFrame, kG = render::kBuiltinFlipbookGrid;

std::uint8_t alpha(const render::Image& img, std::uint32_t frame, std::uint32_t x, std::uint32_t y) {
    const std::uint32_t px = (frame % kG) * kF + x, py = (frame / kG) * kF + y;
    return img.pixels[(static_cast<std::size_t>(py) * img.width + px) * 4 + 3];
}

struct FrameStats {
    double mean_alpha{0}, extent{0}, top{0}, bottom{0};
};

FrameStats stats(const render::Image& img, std::uint32_t frame) {
    FrameStats s;
    for (std::uint32_t y = 0; y < kF; ++y)
        for (std::uint32_t x = 0; x < kF; ++x) {
            const double a = alpha(img, frame, x, y) / 255.0;
            const double dx = (x + 0.5) / (kF * 0.5) - 1.0, dy = (y + 0.5) / (kF * 0.5) - 1.0;
            s.mean_alpha += a;
            if (a > 0.05) s.extent = std::max(s.extent, std::sqrt(dx * dx + dy * dy));
            (y < kF / 2 ? s.top : s.bottom) += a;
        }
    s.mean_alpha /= kF * kF;
    return s;
}

double frame_difference(const render::Image& img, std::uint32_t a, std::uint32_t b) {
    double d = 0;
    for (std::uint32_t y = 0; y < kF; ++y)
        for (std::uint32_t x = 0; x < kF; ++x) d += std::abs(alpha(img, a, x, y) - alpha(img, b, x, y));
    return d / (kF * kF * 255.0);
}
} // namespace

TEST_CASE("built-in particle textures: soft disc, smoke and flame flipbooks (ADR-0987)") {
    const render::Image disc = render::make_builtin_particle_texture(BuiltinParticleTexture::SoftDisc);
    CHECK(disc.width == 64);
    CHECK(disc.height == 64);
    CHECK(disc.pixels[(32 * 64 + 32) * 4 + 3] > 250);
    CHECK(disc.pixels[3] == 0);

    for (const auto kind : {BuiltinParticleTexture::Smoke, BuiltinParticleTexture::Flame}) {
        const render::Image img = render::make_builtin_particle_texture(kind);
        REQUIRE(img.width == kG * kF);
        REQUIRE(img.height == kG * kF);
        REQUIRE(img.pixels.size() == std::size_t{img.width} * img.height * 4);
        // Regenerating gives the same image.
        CHECK(render::make_builtin_particle_texture(kind).pixels == img.pixels);
        for (std::uint32_t f = 0; f < kG * kG; ++f) {
            CHECK(stats(img, f).mean_alpha > 0.02);
            // The outer ring of every frame is clear, so filtering never bleeds a neighbour in.
            std::uint32_t edge = 0;
            for (std::uint32_t i = 0; i < kF; ++i)
                edge += alpha(img, f, i, 0) + alpha(img, f, i, kF - 1) + alpha(img, f, 0, i) + alpha(img, f, kF - 1, i);
            CHECK(edge == 0);
        }
    }

    // Smoke starts as a dense, compact puff and ends as a wide, thin wisp.
    const render::Image smoke = render::make_builtin_particle_texture(BuiltinParticleTexture::Smoke);
    const FrameStats s0 = stats(smoke, 0), s15 = stats(smoke, 15);
    CHECK(s0.mean_alpha > s15.mean_alpha * 1.5);
    CHECK(s15.extent > s0.extent + 0.05); // reaches further out
    // Lit from above: the top half of the puff is brighter than the bottom.
    double top = 0, bottom = 0;
    for (std::uint32_t y = 4; y < kF - 4; ++y)
        for (std::uint32_t x = 4; x < kF - 4; ++x) (y < kF / 2 ? top : bottom) += smoke.pixels[(static_cast<std::size_t>(y) * smoke.width + x) * 4];
    CHECK(top > bottom);

    // Flame: a tongue widest at the base, and a loop with no jump from the last frame to the first.
    const render::Image flame = render::make_builtin_particle_texture(BuiltinParticleTexture::Flame);
    double largest_step = 0, moving = 0;
    for (std::uint32_t f = 0; f < kG * kG; ++f) {
        const FrameStats st = stats(flame, f);
        CHECK(st.bottom > st.top);
        const double d = frame_difference(flame, f, (f + 1) % (kG * kG));
        largest_step = std::max(largest_step, d);
        moving += d;
    }
    CHECK(moving > 0.05);                                            // it animates
    CHECK(frame_difference(flame, kG * kG - 1, 0) <= largest_step); // the wrap is one more ordinary step
}
