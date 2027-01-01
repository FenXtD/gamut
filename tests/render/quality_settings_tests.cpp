// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/render/temporal.hpp"
#include <limits>
#include <ostream>
#include "gamut/render/scene_renderer.hpp"

#include <cmath>

using namespace gamut::render;

TEST_CASE("quality tiers: names round-trip and presets scale monotonically") {
    const QualityTier tiers[] = {QualityTier::Low, QualityTier::Medium, QualityTier::High, QualityTier::Ultra};
    RenderSettings prev = RenderSettings::preset(QualityTier::Low);
    for (QualityTier t : tiers) {
        CHECK(parse_quality_tier(quality_tier_name(t)) == t);
        const RenderSettings s = RenderSettings::preset(t);
        CHECK(s.tier == t);
        CHECK(s.render_scale >= prev.render_scale);
        CHECK(s.shadow_cascades >= prev.shadow_cascades);
        CHECK(s.shadow_resolution >= prev.shadow_resolution);
        CHECK(s.max_point_lights >= prev.max_point_lights);
        CHECK(s.bloom_levels >= prev.bloom_levels);
        CHECK(s.ssao_samples >= prev.ssao_samples);
        // Presets are already within the supported ranges.
        const RenderSettings z = s.sanitized();
        CHECK(z.render_scale == s.render_scale);
        CHECK(z.shadow_cascades == s.shadow_cascades);
        CHECK(z.max_point_lights == s.max_point_lights);
        prev = s;
    }
    CHECK_FALSE(RenderSettings::preset(QualityTier::Low).ssao);
    CHECK_FALSE(RenderSettings::preset(QualityTier::Low).bloom);
    CHECK(RenderSettings::preset(QualityTier::High).ssao);
    CHECK_FALSE(parse_quality_tier("epic").has_value());
}

TEST_CASE("quality tiers: sanitized clamps hostile values") {
    RenderSettings s;
    s.render_scale = NAN;
    s.shadow_cascades = 9;
    s.shadow_resolution = 1u << 20;
    s.cascade_split_lambda = -3.0f;
    s.ssao_samples = 1000;
    s.bloom_levels = 0;
    s.max_point_lights = 100000;
    const RenderSettings z = s.sanitized();
    CHECK(z.render_scale == 1.0f);
    CHECK(z.shadow_cascades == 4);
    CHECK(z.shadow_resolution == 4096);
    CHECK(z.cascade_split_lambda == 0.0f);
    CHECK(z.ssao_samples == 32);
    CHECK(z.bloom_levels == 1);
    CHECK(z.max_point_lights == SceneRenderer::kMaxLights);
    s.render_scale = 10.0f;
    CHECK(s.sanitized().render_scale == 2.0f);
    s.render_scale = 0.01f;
    CHECK(s.sanitized().render_scale == 0.25f);
}

TEST_CASE("dynamic resolution: a new frame-time target keeps the scale and restarts smoothing (ADR-1533)") {
    gamut::render::DynamicResolutionSettings s;
    s.target_frame_ms = 1000.0f / 60.0f;
    s.min_scale = 0.5f;
    s.max_scale = 1.0f;
    gamut::render::DynamicResolution dr(s, 1.0f);
    // 25 ms frames are too slow for 60 fps: the scale drops.
    for (int i = 0; i < 40; ++i) (void)dr.update(25.0f);
    const float lowered = dr.scale();
    CHECK(lowered < 1.0f);
    // Retarget to 30 fps (game.max_fps 30): the scale is kept, then 25 ms frames are fast enough
    // and it grows back.
    dr.set_target_frame_ms(1000.0f / 30.0f);
    CHECK(dr.settings().target_frame_ms == doctest::Approx(33.333f).epsilon(0.001));
    CHECK(dr.scale() == lowered);
    CHECK(dr.smoothed_frame_ms() == 0.0f);
    for (int i = 0; i < 400; ++i) (void)dr.update(25.0f);
    CHECK(dr.scale() > lowered);
    // Invalid targets are ignored.
    dr.set_target_frame_ms(0.0f);
    dr.set_target_frame_ms(-5.0f);
    dr.set_target_frame_ms(std::numeric_limits<float>::quiet_NaN());
    CHECK(dr.settings().target_frame_ms == doctest::Approx(33.333f).epsilon(0.001));
}

TEST_CASE("render: debug view ids round-trip for settings and the console (ADR-1538)") {
    for (int i = 0; i <= static_cast<int>(DebugView::TexelDensity); ++i) {
        const auto v = static_cast<DebugView>(i);
        const std::string_view id = debug_view_id(v);
        CHECK(id.find(' ') == std::string_view::npos);
        REQUIRE(parse_debug_view(id).has_value());
        CHECK(*parse_debug_view(id) == v);
    }
    CHECK(debug_view_id(DebugView::None) == "lit");
    CHECK(parse_debug_view("none") == DebugView::None);
    CHECK(parse_debug_view("Wireframe") == DebugView::Wireframe);
    CHECK(parse_debug_view("base_color") == DebugView::BaseColor);
    CHECK_FALSE(parse_debug_view("").has_value());
    CHECK_FALSE(parse_debug_view("x-ray").has_value());
}
