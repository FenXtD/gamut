// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/render_path.hpp"

#include "gamut/render/scene_renderer.hpp"

#include <format>

namespace gamut::render {

std::string_view path_state_name(PathState s) noexcept {
    switch (s) {
    case PathState::Active: return "active";
    case PathState::Reduced: return "reduced";
    case PathState::Off: return "off";
    }
    return "off";
}

std::string_view path_reason_name(PathReason r) noexcept {
    switch (r) {
    case PathReason::None: return "none";
    case PathReason::QualityTier: return "quality_tier";
    case PathReason::Setting: return "setting";
    case PathReason::Scene: return "scene";
    case PathReason::NotNeeded: return "not_needed";
    case PathReason::Replaced: return "replaced";
    case PathReason::Requires: return "requires";
    case PathReason::CaptureMode: return "capture_mode";
    case PathReason::Unsupported: return "unsupported";
    case PathReason::Budget: return "budget";
    case PathReason::NoHistory: return "no_history";
    }
    return "none";
}

const PathFeature* RenderPathReport::find(std::string_view name) const noexcept {
    for (const auto& f : features)
        if (f.name == name) return &f;
    return nullptr;
}

json::Value RenderPathReport::to_json() const {
    auto root = json::Value::object();
    root.set("tier", tier);
    root.set("render_scale", static_cast<double>(render_scale));
    auto res = json::Value::array();
    for (const auto v : {render_width, render_height, output_width, output_height}) res.push(static_cast<double>(v));
    root.set("resolution", std::move(res)); // render w, h, output w, h
    auto list = json::Value::array();
    for (const auto& f : features) {
        auto o = json::Value::object();
        o.set("name", f.name);
        o.set("state", std::string(path_state_name(f.state)));
        o.set("reason", std::string(path_reason_name(f.reason)));
        o.set("detail", f.detail);
        list.push(std::move(o));
    }
    root.set("features", std::move(list));
    root.set("gpu_timing", gpu_timing);
    return root;
}

std::string RenderPathReport::to_text() const {
    std::string out = std::format("render path: {} tier, {}x{} of {}x{} (scale {:.2f})\n", tier, render_width, render_height, output_width,
                                  output_height, render_scale);
    for (const auto& f : features)
        out += std::format("  {:<18} {:<8} {:<13} {}\n", f.name, path_state_name(f.state),
                           f.reason == PathReason::None ? "" : path_reason_name(f.reason), f.detail);
    out += "  gpu timing: " + gpu_timing + "\n";
    return out;
}

std::string RenderPathReport::reduced_summary() const {
    std::string out;
    for (const auto& f : features) {
        const bool off_lowered = f.state == PathState::Off && (f.reason == PathReason::QualityTier || f.reason == PathReason::Setting ||
                                                               f.reason == PathReason::Budget || f.reason == PathReason::Unsupported);
        if (f.state != PathState::Reduced && !off_lowered) continue;
        if (!out.empty()) out += ", ";
        out += std::format("{}{} ({})", f.name, f.state == PathState::Off ? " off" : "", path_reason_name(f.reason));
    }
    return out;
}

namespace {
std::string count(std::uint32_t n, std::string_view one, std::string_view many) {
    return std::format("{} {}", n, n == 1 ? one : many);
}
} // namespace

RenderPathReport describe_render_path(const RenderSettings& settings, const RenderPathFacts& f) {
    const RenderSettings S = settings.sanitized();
    const RenderSettings tier = RenderSettings::preset(S.tier);
    // Ultra is the reference path: anything cheaper than it is reported as reduced.
    const RenderSettings ref = RenderSettings::preset(QualityTier::Ultra);
    RenderPathReport r;
    r.tier = std::string(quality_tier_name(S.tier));
    r.render_scale = S.render_scale;
    r.render_width = f.render_width;
    r.render_height = f.render_height;
    r.output_width = f.output_width;
    r.output_height = f.output_height;
    const auto add = [&](std::string name, PathState state, PathReason reason, std::string detail) {
        r.features.push_back({std::move(name), state, reason, std::move(detail)});
    };
    // Off or reduced by settings: the tier preset if the setting matches it, else a user override.
    const auto by = [](bool matches_tier) { return matches_tier ? PathReason::QualityTier : PathReason::Setting; };
    const bool scaled_down = f.render_width < f.output_width || f.render_height < f.output_height;

    // Resolution.
    if (scaled_down)
        add("render_scale", PathState::Reduced, by(S.render_scale == tier.render_scale),
            std::format("{}x{} rendered for {}x{} output", f.render_width, f.render_height, f.output_width, f.output_height));
    else
        add("render_scale", PathState::Active, PathReason::None, std::format("{}x{}", f.render_width, f.render_height));
    // Scene colour precision (ADR-0050, ADR-0126): packed HDR halves framebuffer bandwidth on tiled GPUs.
    if (f.compact_hdr) add("hdr_precision", PathState::Reduced, PathReason::Setting, "R11G11B10F scene colour, 4 bytes/pixel");
    else add("hdr_precision", PathState::Active, PathReason::None,
             f.compact_hdr_requested ? "RGBA16F scene colour (R11G11B10F unsupported here)" : "RGBA16F scene colour, 8 bytes/pixel");
    // Shading precision (ADR-0137): explicit FP16 BRDF maths in the PBR shader.
    if (f.half_precision) add("shading_precision", PathState::Reduced, PathReason::Setting, "FP16 BRDF maths (shaderFloat16)");
    else add("shading_precision", PathState::Active, PathReason::None,
             f.half_precision_requested ? "FP32 shading (shaderFloat16 unsupported here)" : "FP32 shading");
    // Depth precision (ADR-1652): a reversed float depth buffer resolves sub-millimetre at any distance.
    if (f.reversed_z) add("depth_precision", PathState::Active, PathReason::None, "reversed depth, 1 near .. 0 far");
    else if (f.reversed_z_requested)
        add("depth_precision", PathState::Reduced, PathReason::Unsupported, "standard depth (reversed depth needs D32F and [0, 1] clip depth)");
    else add("depth_precision", PathState::Active, PathReason::None, "standard depth, 0 near .. 1 far");

    // Anti-aliasing and reconstruction.
    if (f.capture_mode) add("taa", PathState::Off, PathReason::CaptureMode, "captures are not jittered");
    else if (!f.taa) add("taa", PathState::Off, by(S.taa == tier.taa), "no temporal anti-aliasing");
    else if (f.taa_by_scale && !f.taa_history)
        add("taa", PathState::Reduced, PathReason::NoHistory, "render scale below the TAA threshold; no history this frame");
    else if (f.taa_by_scale)
        add("taa", PathState::Active, PathReason::None, std::format("render scale below {:.2f}: replaces MSAA and FXAA", S.taa_below_scale));
    else if (!f.taa_history) add("taa", PathState::Reduced, PathReason::NoHistory, "no history this frame (first frame or reset)");
    else add("taa", PathState::Active, PathReason::None, std::format("current-frame weight {:.2f}", S.taa_blend));

    if (f.temporal_upscale) add("temporal_upscale", PathState::Active, PathReason::None, "TAA reconstructs at output resolution");
    else if (!scaled_down) add("temporal_upscale", PathState::Off, PathReason::NotNeeded, "rendering at output resolution");
    else if (!f.taa) add("temporal_upscale", PathState::Off, PathReason::Requires, "needs TAA");
    else add("temporal_upscale", PathState::Off, by(S.temporal_upscale == tier.temporal_upscale), "upscaled without temporal reconstruction");
    // ADR-0143: transparent effects without motion vectors steer the TAA resolve through a reactive mask.
    if (f.reactive_mask) add("reactive_mask", PathState::Active, PathReason::None, "particles, water, rain and responsive blended meshes trust the current frame");
    else if (!f.taa) add("reactive_mask", PathState::Off, PathReason::Requires, "needs TAA");
    else if (!S.reactive_mask || S.reactive_max <= 0.0f) add("reactive_mask", PathState::Off, PathReason::Setting, "effects resolve from history");
    else add("reactive_mask", PathState::Off, PathReason::NotNeeded, "no particles, water, rain or responsive blended meshes drawn");

    if (f.spatial_upscale) add("spatial_upscale", PathState::Active, PathReason::None, "Catmull-Rom + RCAS");
    else if (!scaled_down) add("spatial_upscale", PathState::Off, PathReason::NotNeeded, "rendering at output resolution");
    else if (f.temporal_upscale) add("spatial_upscale", PathState::Off, PathReason::Replaced, "temporal upscaling runs instead");
    else if (f.linear_output) add("spatial_upscale", PathState::Off, f.capture_mode ? PathReason::CaptureMode : PathReason::Scene, "linear output");
    else add("spatial_upscale", PathState::Off, by(S.spatial_upscale == tier.spatial_upscale), "bilinear upscale");

    // ADR-0152: multisampled opaque pass where TAA is off.
    if (f.msaa_samples > 1)
        add("msaa", PathState::Active, PathReason::None,
            std::format("{}x{}", f.msaa_samples, f.alpha_to_coverage ? ", alpha to coverage" : ""));
    else if (f.taa || S.taa) add("msaa", PathState::Off, PathReason::Replaced, "TAA resolves edges");
    else if (S.msaa_samples <= 1) add("msaa", PathState::Off, by(S.msaa_samples == tier.msaa_samples), "single-sample forward pass");
    else if (S.debug_view != DebugView::None) add("msaa", PathState::Off, PathReason::NotNeeded, "debug view");
    else add("msaa", PathState::Off, PathReason::Unsupported, "sample count unsupported for the scene formats");
    if (f.fxaa) add("fxaa", PathState::Active, PathReason::None, "");
    else if (f.taa) add("fxaa", PathState::Off, PathReason::Replaced, "TAA resolves edges");
    else if (f.linear_output) add("fxaa", PathState::Off, f.capture_mode ? PathReason::CaptureMode : PathReason::Scene, "linear output");
    else add("fxaa", PathState::Off, by(S.fxaa == tier.fxaa), "edges are not anti-aliased");

    // Shadows and lights.
    if (!f.sun_shadows_requested) add("sun_shadows", PathState::Off, PathReason::Scene, "no shadow-casting directional light");
    else {
        const std::string d = std::format("{}, {} px", count(f.cascades, "cascade", "cascades"), f.cascade_resolution);
        const bool reduced = S.shadow_cascades < ref.shadow_cascades || S.shadow_resolution < ref.shadow_resolution || !S.soft_shadows ||
                             S.fast_soft_shadows != ref.fast_soft_shadows;
        const bool matches = S.shadow_cascades == tier.shadow_cascades && S.shadow_resolution == tier.shadow_resolution &&
                             S.soft_shadows == tier.soft_shadows && S.fast_soft_shadows == tier.fast_soft_shadows;
        add("sun_shadows", reduced ? PathState::Reduced : PathState::Active, reduced ? by(matches) : PathReason::None, d);
    }
    if (f.local_lights_visible == 0) add("local_lights", PathState::Off, PathReason::NotNeeded, "no point or spot lights in view");
    else if (f.local_lights_kept < f.local_lights_visible)
        add("local_lights", PathState::Reduced, PathReason::Budget,
            std::format("{} of {} lights in view (max_point_lights {}); the farthest are dropped", f.local_lights_kept, f.local_lights_visible,
                        S.max_point_lights));
    else add("local_lights", PathState::Active, PathReason::None, count(f.local_lights_kept, "light", "lights"));
    if (!S.local_shadows) add("local_shadows", PathState::Off, by(S.local_shadows == tier.local_shadows), "point and spot lights cast no shadows");
    else if (f.local_shadow_candidates == 0) add("local_shadows", PathState::Off, PathReason::NotNeeded, "no shadow-casting local lights in view");
    else if (f.local_shadow_lights < f.local_shadow_candidates)
        add("local_shadows", PathState::Reduced, PathReason::Budget,
            std::format("{} of {} shadowed lights fit the atlas ({} tiles of {} px)", f.local_shadow_lights, f.local_shadow_candidates,
                        f.local_shadow_tiles, S.local_shadow_tile));
    else
        add("local_shadows", PathState::Active, PathReason::None,
            std::format("{}, {} of {} px", count(f.local_shadow_lights, "light", "lights"), count(f.local_shadow_tiles, "tile", "tiles"), S.local_shadow_tile));

    // Indirect light and screen-space effects.
    if (!f.irradiance_available) add("irradiance_volume", PathState::Off, PathReason::Scene, "no baked irradiance volume");
    else if (f.irradiance_baked ? !S.baked_probes : !S.irradiance_volumes)
        add("irradiance_volume", PathState::Off,
            f.irradiance_baked ? by(S.baked_probes == tier.baked_probes) : by(S.irradiance_volumes == tier.irradiance_volumes), "");
    else if (S.probe_sh_bands < ref.probe_sh_bands)
        add("irradiance_volume", PathState::Reduced, by(S.probe_sh_bands == tier.probe_sh_bands),
            std::format("{} {}probes, L1 only", f.irradiance_probes, f.irradiance_baked ? "baked " : ""));
    else add("irradiance_volume", PathState::Active, PathReason::None,
             std::format("{} {}probes", f.irradiance_probes, f.irradiance_baked ? "baked " : ""));

    if (!f.ao_requested) add("ssao", PathState::Off, PathReason::Scene, "environment AO intensity or radius is 0");
    else if (!S.ssao) add("ssao", PathState::Off, by(S.ssao == tier.ssao), "no ambient occlusion");
    else {
        const bool reduced = S.ssao_samples < ref.ssao_samples || (S.ssao_half_resolution && !ref.ssao_half_resolution);
        const bool matches = S.ssao_samples == tier.ssao_samples && S.ssao_half_resolution == tier.ssao_half_resolution;
        add("ssao", reduced ? PathState::Reduced : PathState::Active, reduced ? by(matches) : PathReason::None,
            std::format("{} samples, {} resolution", S.ssao_samples, S.ssao_half_resolution ? "half" : "full"));
    }
    if (!f.contact_shadows_requested)
        add("contact_shadows", PathState::Off, PathReason::Scene, "environment contact shadow length is 0");
    else if (!S.contact_shadows)
        add("contact_shadows", PathState::Off, by(S.contact_shadows == tier.contact_shadows), "no sun contact shadows");
    else if (!f.contact_shadows) add("contact_shadows", PathState::Off, PathReason::Scene, "no sunlight");
    else {
        const bool reduced = S.contact_shadow_steps < ref.contact_shadow_steps;
        add("contact_shadows", reduced ? PathState::Reduced : PathState::Active,
            reduced ? by(S.contact_shadow_steps == tier.contact_shadow_steps) : PathReason::None,
            std::format("{} steps", S.contact_shadow_steps));
    }
    if (!f.bloom_requested) add("bloom", PathState::Off, PathReason::Scene, "environment bloom intensity is 0");
    else if (!S.bloom) add("bloom", PathState::Off, by(S.bloom == tier.bloom), "");
    else {
        const bool reduced = S.bloom_levels < ref.bloom_levels;
        add("bloom", reduced ? PathState::Reduced : PathState::Active, reduced ? by(S.bloom_levels == tier.bloom_levels) : PathReason::None,
            std::format("{} levels", S.bloom_levels));
    }
    if (!S.auto_exposure) add("auto_exposure", PathState::Off, by(S.auto_exposure == tier.auto_exposure), "fixed exposure");
    else if (!f.auto_exposure_requested) add("auto_exposure", PathState::Off, PathReason::Scene, "the environment uses fixed exposure");
    else add("auto_exposure", PathState::Active, PathReason::None, "");

    if (!f.fog_requested) add("volumetric_fog", PathState::Off, PathReason::Scene, "no volumetric fog or fog volumes");
    else if (f.capture_mode) add("volumetric_fog", PathState::Off, PathReason::CaptureMode, "");
    else if (!f.compute) add("volumetric_fog", PathState::Off, PathReason::Unsupported, "needs compute shaders");
    else if (!S.volumetric_fog) add("volumetric_fog", PathState::Off, by(S.volumetric_fog == tier.volumetric_fog), "");
    else if (!f.fog) add("volumetric_fog", PathState::Off, PathReason::Unsupported, "fog pipelines unavailable");
    else {
        const bool reduced = S.volumetric_fog_tile > ref.volumetric_fog_tile || S.volumetric_fog_slices < ref.volumetric_fog_slices;
        const bool matches = S.volumetric_fog_tile == tier.volumetric_fog_tile && S.volumetric_fog_slices == tier.volumetric_fog_slices;
        add("volumetric_fog", reduced ? PathState::Reduced : PathState::Active, reduced ? by(matches) : PathReason::None,
            std::format("{}x{}x{} froxels{}{}", f.fog_x, f.fog_y, f.fog_slices, f.fog_noise ? ", noise" : "",
                        f.fog_self_shadow ? std::format(", self-shadow {} steps", S.volumetric_fog_shadow_steps) : std::string{}));
    }

    if (!f.clouds_requested) add("volumetric_clouds", PathState::Off, PathReason::Scene, "no cloud layer");
    else if (f.capture_mode) add("volumetric_clouds", PathState::Off, PathReason::CaptureMode, "");
    else if (!S.volumetric_clouds) add("volumetric_clouds", PathState::Off, by(S.volumetric_clouds == tier.volumetric_clouds), "");
    else if (!f.clouds) add("volumetric_clouds", PathState::Off, PathReason::Unsupported, "cloud pipelines unavailable");
    else {
        const bool reduced = S.cloud_downsample > ref.cloud_downsample || S.cloud_steps < ref.cloud_steps ||
                             S.cloud_light_steps < ref.cloud_light_steps;
        const bool matches = S.cloud_downsample == tier.cloud_downsample && S.cloud_steps == tier.cloud_steps &&
                             S.cloud_light_steps == tier.cloud_light_steps;
        add("volumetric_clouds", reduced ? PathState::Reduced : PathState::Active, reduced ? by(matches) : PathReason::None,
            std::format("{}x{}, {} steps", f.cloud_width, f.cloud_height, f.cloud_steps));
    }

    if (!f.precipitation_requested) add("precipitation", PathState::Off, PathReason::Scene, "no rain or snow");
    else if (f.capture_mode) add("precipitation", PathState::Off, PathReason::CaptureMode, "");
    else if (!S.precipitation || S.max_precipitation == 0)
        add("precipitation", PathState::Off, by(S.precipitation == tier.precipitation && S.max_precipitation == tier.max_precipitation), "");
    else if (f.precipitation_drops == 0) add("precipitation", PathState::Off, PathReason::Unsupported, "precipitation pipeline unavailable");
    else {
        const bool reduced = S.max_precipitation < ref.max_precipitation;
        add("precipitation", reduced ? PathState::Reduced : PathState::Active, reduced ? by(S.max_precipitation == tier.max_precipitation) : PathReason::None,
            std::format("{} (max_precipitation {})", count(f.precipitation_drops, "drop", "drops"), S.max_precipitation));
    }

    // Surface and effect passes. Their per-frame budgets come from the tier (ADR-0109): a cut is
    // attributed to the tier when the budget matches its preset, to a setting when it was lowered
    // by hand, and to the budget itself when even the Ultra reference cannot hold everything.
    const auto cut = [&](std::uint32_t value, std::uint32_t preset, std::uint32_t reference) {
        return value >= reference ? PathReason::Budget : by(value == preset);
    };
    if (f.decals_submitted == 0) add("decals", PathState::Off, PathReason::Scene, "no decals in the scene");
    else if (f.decals_in_view == 0) add("decals", PathState::Off, PathReason::NotNeeded, std::format("{} outside the view", count(f.decals_submitted, "decal", "decals")));
    else if (f.decals_drawn < f.decals_in_view)
        add("decals", PathState::Reduced, cut(S.max_decals, tier.max_decals, ref.max_decals),
            std::format("nearest {} of {} decals in view (max {})", f.decals_drawn, f.decals_in_view, f.decal_budget));
    else add("decals", PathState::Active, PathReason::None, std::format("{} of {} in view", f.decals_drawn, f.decals_submitted));

    if (f.water_submitted == 0) add("water", PathState::Off, PathReason::Scene, "no water surfaces in the scene");
    else if (f.water_in_view == 0) add("water", PathState::Off, PathReason::NotNeeded, std::format("{} outside the view", count(f.water_submitted, "surface", "surfaces")));
    else if (f.water_drawn < f.water_in_view)
        add("water", PathState::Reduced, cut(S.max_water_surfaces, tier.max_water_surfaces, ref.max_water_surfaces),
            std::format("nearest {} of {} surfaces in view (max {})", f.water_drawn, f.water_in_view, f.water_budget));
    else add("water", PathState::Active, PathReason::None, std::format("{}, refraction from the opaque scene{}", count(f.water_drawn, "surface", "surfaces"),
                                                                f.water_shadows ? ", sun shadows" : ""));
    if (f.water_drawn == 0) add("ssr", PathState::Off, PathReason::NotNeeded, "no water drawn");
    else if (!S.screen_space_reflections)
        add("ssr", PathState::Off, by(S.screen_space_reflections == tier.screen_space_reflections), "water reflects the environment only");
    else {
        const bool reduced = S.ssr_steps < ref.ssr_steps;
        add("ssr", reduced ? PathState::Reduced : PathState::Active, reduced ? by(S.ssr_steps == tier.ssr_steps) : PathReason::None,
            std::format("{} steps over {:g} m on water", S.ssr_steps, S.ssr_max_distance));
    }
    // ADR-0260: one planar reflection per frame, for the nearest surface the camera is above.
    if (f.water_drawn == 0 && f.mirrors_drawn == 0) add("planar_reflections", PathState::Off, PathReason::NotNeeded, "no water or mirror drawn");
    else if (f.capture_mode) add("planar_reflections", PathState::Off, PathReason::CaptureMode, "");
    else if (!S.planar_reflections)
        add("planar_reflections", PathState::Off, by(S.planar_reflections == tier.planar_reflections), "water uses screen-space reflections, mirrors their fallback");
    else if (!f.planar)
        add("planar_reflections", PathState::Off, PathReason::NotNeeded, "camera not in front of a surface that allows a planar reflection");
    else {
        const bool reduced = S.planar_reflection_scale < ref.planar_reflection_scale;
        add("planar_reflections", reduced ? PathState::Reduced : PathState::Active,
            reduced ? by(S.planar_reflection_scale == tier.planar_reflection_scale) : PathReason::None,
            f.planar_mirror ? std::format("{}x{}, {} mirrored in a mirror", f.planar_width, f.planar_height, count(f.planar_draws, "draw", "draws"))
                            : std::format("{}x{}, {} mirrored about y = {:g}", f.planar_width, f.planar_height,
                                          count(f.planar_draws, "draw", "draws"), f.planar_plane));
    }
    const bool opaque_ssr_set = S.screen_space_reflections && S.ssr_max_roughness > 0.0f;
    const bool opaque_ssr_tier = tier.screen_space_reflections && tier.ssr_max_roughness > 0.0f;
    switch (opaque_ssr_set ? f.opaque_ssr : RenderPathFacts::OpaqueSsr::Disabled) {
    case RenderPathFacts::OpaqueSsr::Active:
        add("ssr_opaque", PathState::Active, PathReason::None,
            std::format("{} steps over {:g} m, roughness below {:g}, from last frame{}",
                        f.ssr_history_capture ? S.ssr_steps : std::max(S.ssr_steps / 2u, 8u), S.ssr_max_distance,
                        S.ssr_max_roughness, f.ssr_history_capture ? " (history capture pass, no TAA)" : ""));
        break;
    case RenderPathFacts::OpaqueSsr::Disabled:
        add("ssr_opaque", PathState::Off, by(opaque_ssr_set == opaque_ssr_tier),
            "glossy surfaces reflect probes and the environment only");
        break;
    case RenderPathFacts::OpaqueSsr::NeedsTaa:
        add("ssr_opaque", PathState::Off, f.capture_mode ? PathReason::CaptureMode : PathReason::Requires,
            "needs last frame's colour and depth (off in capture mode and debug views)");
        break;
    case RenderPathFacts::OpaqueSsr::Backend:
        add("ssr_opaque", PathState::Off, PathReason::Unsupported, "no spare texture units on OpenGL ES");
        break;
    case RenderPathFacts::OpaqueSsr::Projection:
        add("ssr_opaque", PathState::Off, PathReason::NotNeeded, "orthographic camera");
        break;
    case RenderPathFacts::OpaqueSsr::NoHistory:
        add("ssr_opaque", PathState::Off, PathReason::NoHistory, "first frame: no history yet");
        break;
    }

    // ADR-0564: screen-space diffuse GI.
    const bool ssgi_set = S.screen_space_gi && S.ssgi_intensity > 0.0f;
    const bool ssgi_tier = tier.screen_space_gi && tier.ssgi_intensity > 0.0f;
    switch (ssgi_set ? f.ssgi : RenderPathFacts::OpaqueSsr::Disabled) {
    case RenderPathFacts::OpaqueSsr::Active:
        add("ssgi", S.ssgi_rays < ref.ssgi_rays ? PathState::Reduced : PathState::Active,
            S.ssgi_rays < ref.ssgi_rays ? by(S.ssgi_rays == tier.ssgi_rays) : PathReason::None,
            std::format("{} over {:g} m from last frame, intensity {:g}", count(S.ssgi_rays, "ray", "rays"), S.ssgi_distance,
                        S.ssgi_intensity));
        break;
    case RenderPathFacts::OpaqueSsr::Disabled:
        add("ssgi", PathState::Off, by(ssgi_set == ssgi_tier), "diffuse ambient from probes, lightmaps and the sky only");
        break;
    case RenderPathFacts::OpaqueSsr::NeedsTaa:
        add("ssgi", PathState::Off, f.capture_mode ? PathReason::CaptureMode : PathReason::Requires,
            "needs temporal anti-aliasing to average its noise (off in capture mode and debug views)");
        break;
    case RenderPathFacts::OpaqueSsr::Backend:
        add("ssgi", PathState::Off, PathReason::Unsupported, "no spare texture units on OpenGL ES");
        break;
    case RenderPathFacts::OpaqueSsr::Projection:
        add("ssgi", PathState::Off, PathReason::NotNeeded, "orthographic camera");
        break;
    case RenderPathFacts::OpaqueSsr::NoHistory:
        add("ssgi", PathState::Off, PathReason::NoHistory, "first frame: no history yet");
        break;
    }

    const std::uint32_t emitters = f.particle_batches_submitted + f.gpu_emitters_submitted;
    if (emitters == 0) add("particles", PathState::Off, PathReason::Scene, "no particle emitters in the scene");
    else if (f.particle_batches_drawn == 0 && f.gpu_emitters_submitted == 0)
        add("particles", PathState::Off, PathReason::NotNeeded, std::format("{} outside the view", count(f.particle_batches_submitted, "batch", "batches")));
    else {
        const std::uint32_t cpu_drawn = f.particles_drawn - std::min(f.particles_drawn, f.gpu_particles) + f.ribbon_vertices;
        const std::string d =
            std::format("{} in {}{}", count(f.particles_drawn, "particle", "particles"), count(f.particle_batches_drawn, "batch", "batches"),
                        f.ribbon_vertices > 0 ? std::format(", {} ribbon vertices", f.ribbon_vertices) : std::string{});
        if (cpu_drawn < f.particles_in_view)
            add("particles", PathState::Reduced, cut(S.max_particles, tier.max_particles, ref.max_particles),
                std::format("{}; nearest {} of {} CPU particles in view (max_particles {})", d, cpu_drawn, f.particles_in_view, f.particle_budget));
        else add("particles", PathState::Active, PathReason::None, d);
    }
    if (f.gpu_emitters_submitted == 0) add("gpu_particles", PathState::Off, PathReason::Scene, "no GPU emitters");
    else if (!f.compute) add("gpu_particles", PathState::Off, PathReason::Unsupported, "needs compute shaders; GPU emitters are not drawn");
    else if (f.gpu_emitters_simulated < f.gpu_emitters_submitted)
        add("gpu_particles", PathState::Reduced, PathReason::Unsupported,
            std::format("{} of {} emitters simulated (pipeline unavailable)", f.gpu_emitters_simulated, f.gpu_emitters_submitted));
    else {
        const std::string detail =
            std::format("{} alive in {}{}{}", f.gpu_particles, count(f.gpu_emitters_simulated, "emitter", "emitters"),
                        f.gpu_emitters_sorted > 0 ? std::format(", {} depth-sorted", f.gpu_emitters_sorted) : std::string(),
                        f.gpu_emitters_trailed > 0 ? std::format(", {} with trails", f.gpu_emitters_trailed) : std::string());
        if (f.gpu_trails_reduced > 0)
            add("gpu_particles", PathState::Reduced, PathReason::Budget,
                std::format("{}; {} with fewer trail points than asked (max {} segments per emitter)", detail, f.gpu_trails_reduced,
                            SceneRenderer::kMaxGpuTrailSegments));
        else add("gpu_particles", PathState::Active, PathReason::None, detail);
    }

    if (f.probes_requested == 0) add("reflection_probes", PathState::Off, PathReason::Scene, "no reflection probes; reflections use the environment map");
    else if (f.probes_used == 0) add("reflection_probes", PathState::Off, PathReason::Scene, std::format("{} not captured yet (bake the probes)", count(f.probes_unbaked, "probe", "probes")));
    else if (f.probes_over_budget > 0)
        add("reflection_probes", PathState::Reduced, PathReason::Budget,
            std::format("{} of {} probes used (max {})", f.probes_used, f.probes_used + f.probes_over_budget, f.probe_budget));
    else if (f.probes_unbaked > 0)
        add("reflection_probes", PathState::Reduced, PathReason::Scene,
            std::format("{} not captured; {} of {} draws inside a probe box", count(f.probes_unbaked, "probe", "probes"), f.probe_draws, f.visible_draws));
    else
        add("reflection_probes", PathState::Active, PathReason::None,
            std::format("{}, {} of {} draws inside a probe box", count(f.probes_used, "probe", "probes"), f.probe_draws, f.visible_draws));

    // Geometry cost reduction (invisible by design; reported so differences can be traced).
    if (!S.lods) add("lods", PathState::Off, by(S.lods == tier.lods), "full-detail meshes everywhere");
    else if (S.force_lod >= 0) add("lods", PathState::Reduced, PathReason::Setting, std::format("forced to LOD {}", S.force_lod));
    else {
        const bool reduced = S.lod_error_pixels > ref.lod_error_pixels;
        add("lods", reduced ? PathState::Reduced : PathState::Active, reduced ? by(S.lod_error_pixels == tier.lod_error_pixels) : PathReason::None,
            std::format("{} of {} draws coarser than LOD 0 at {:.2f} px error, {} held by hysteresis", f.lod_draws, f.visible_draws,
                        S.lod_error_pixels, f.lod_held));
    }
    if (f.occlusion) add("occlusion_culling", PathState::Active, PathReason::None, std::format("{} instances tested on the GPU", f.occlusion_tested));
    else if (!S.occlusion_culling) add("occlusion_culling", PathState::Off, by(S.occlusion_culling == tier.occlusion_culling), "");
    else if (!f.compute) add("occlusion_culling", PathState::Off, PathReason::Unsupported, "needs compute shaders");
    else if (!f.prepass) add("occlusion_culling", PathState::Off, PathReason::Requires, "needs the depth pre-pass (SSAO or depth_prepass)");
    else add("occlusion_culling", PathState::Off, PathReason::NotNeeded, f.nothing_drawn ? "nothing to draw" : "pipelines unavailable");
    if (!S.instancing) add("instancing", PathState::Off, by(S.instancing == tier.instancing), "one draw per object");
    else add("instancing", PathState::Active, PathReason::None, std::format("{} batches for {} draws", f.main_batches, f.instanced_draws));
    if (!f.taa) add("motion_vectors", PathState::Off, PathReason::Requires, "needs TAA");
    else if (!S.motion_vectors) add("motion_vectors", PathState::Off, by(S.motion_vectors == tier.motion_vectors), "camera motion only");
    else add("motion_vectors", PathState::Active, PathReason::None, std::format("{} moving draws", f.moving_draws));
    return r;
}

} // namespace gamut::render
