// SPDX-License-Identifier: Apache-2.0
// Pre-tone-map readback (ADR-1646): SceneRenderer::read_hdr_color() returns the linear scene
// colour the tonemap pass reads, so highlights above 1.0 survive for HDR-FLIP.
#include "gpu_fixture.hpp"
#include "gamut/render/scene_renderer.hpp"

#include <algorithm>
#include <cmath>

using namespace gamut;
using namespace gamut::render;
using gamut::test::gpu;

TEST_CASE("gpu hdr readback: the pre-tone-map colour keeps highlights the LDR frame clips (ADR-1646)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto ground = ctx.create_mesh(make_plane({20, 20}), "hdrrb_ground").value();
    auto sphere = ctx.create_mesh(make_uv_sphere(0.8f, 32, 16), "hdrrb_sphere").value();
    constexpr std::uint32_t W = 160, H = 96;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings s = RenderSettings::preset(QualityTier::Medium);
    s.render_scale = 1.0f;
    s.auto_exposure = false;
    r.set_settings(s);
    auto target = test::make_target(W, H);
    const auto frame = [&](float glow_strength) {
        DirectionalLight sun;
        sun.direction = {0.4f, -0.7f, -0.3f};
        r.begin(Camera3D::look_at({0, 1.5f, 4}, {0, 0.8f, 0}), sun, {});
        Material g;
        g.base_color = {0.2f, 0.2f, 0.2f, 1};
        r.submit(ground, g, math::Mat4::identity());
        Material glow;
        glow.base_color = {0.1f, 0.1f, 0.1f, 1};
        glow.emissive = {1.0f, 0.8f, 0.6f, 1};
        glow.emissive_strength = glow_strength;
        r.submit(sphere, glow, math::Mat4::translation({0.0f, 0.8f, 0.0f}));
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
    };
    const auto peak = [](const ImageF& img) {
        float m = 0.0f;
        bool finite = true;
        for (std::size_t i = 0; i < img.pixels.size(); ++i) {
            if (i % 4 == 3) continue;
            finite = finite && std::isfinite(img.pixels[i]);
            m = std::max(m, img.pixels[i]);
        }
        CHECK(finite);
        return m;
    };

    // Off by default: nothing to read.
    frame(16.0f);
    auto none = r.read_hdr_color();
    REQUIRE(none.ok());
    CHECK(none->empty());

    r.set_hdr_readback(true);
    frame(16.0f);
    auto bright = r.read_hdr_color();
    REQUIRE(bright.ok());
    REQUIRE(!bright->empty());
    CHECK(bright->width == W);
    CHECK(bright->height == H);
    const float bright_peak = peak(*bright);
    const auto ldr = dev.read_texture(target).value();
    const std::uint8_t ldr_peak = *std::max_element(ldr.begin(), ldr.end());
    MESSAGE("HDR peak " << bright_peak << ", LDR peak " << int(ldr_peak));
    CHECK(bright_peak > 4.0f); // well above what an 8-bit frame can hold

    // Twice the emission doubles the highlight in HDR (to within FP16 and lighting spill).
    frame(32.0f);
    auto brighter = r.read_hdr_color();
    REQUIRE(brighter.ok());
    const float brighter_peak = peak(*brighter);
    MESSAGE("HDR peak at twice the emission " << brighter_peak);
    CHECK(brighter_peak > 1.8f * bright_peak);
    CHECK(brighter_peak < 2.2f * bright_peak);

    // A frame with readback off leaves the last copy alone.
    r.set_hdr_readback(false);
    frame(1.0f);
    auto kept = r.read_hdr_color();
    REQUIRE(kept.ok());
    CHECK(kept->pixels == brighter->pixels);

    // Debug views have no lit scene colour to copy.
    r.set_hdr_readback(true);
    s.debug_view = DebugView::Overdraw;
    r.set_settings(s);
    frame(16.0f);
    auto debug = r.read_hdr_color();
    REQUIRE(debug.ok());
    CHECK(debug->empty());

    // The copy is at the size the tonemap pass works at: the render size without TAA, the output
    // size with it (TAA resolves to the output size before tone mapping). temporal_upscale off
    // also stops the renderer from turning TAA on by itself at low render scales.
    s.debug_view = DebugView::None;
    s.render_scale = 0.5f;
    for (const bool taa : {false, true}) {
        s.taa = taa;
        s.temporal_upscale = taa;
        r.set_settings(s);
        frame(16.0f);
        auto scaled = r.read_hdr_color();
        REQUIRE(scaled.ok());
        MESSAGE("render scale 0.5, TAA " << taa << ": " << scaled->width << "x" << scaled->height);
        CHECK((scaled->width < W) == !taa);
        CHECK((scaled->height < H) == !taa);
    }
    dev.destroy(target);
}
