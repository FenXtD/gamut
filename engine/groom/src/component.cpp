// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/component.hpp"
#include "gamut/groom/field.hpp"

#include "gamut/core/log.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace gamut::groom {

using namespace math;

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using G = GroomComponent;
        scene::Schema<G>("Groom", "Character")
            .field(&G::enabled, "enabled")
            .enumeration(&G::surface, "surface", {"head", "mesh"},
                         {.tooltip = "head: a procedural head at this entity; mesh: this entity's skinned mesh, following its skin"})
            .field(&G::regions, "regions",
                   {.tooltip = "Comma-separated: scalp, eyebrows, eyelashes, moustache, beard, sideburns, body"})
            .field(&G::seed, "seed", {.tooltip = "Changes the random growth"})
            .field(&G::head_radius, "head_radius", {.min = 0.02f, .max = 1, .speed = 0.001f, .tooltip = "Metres"})
            .field(&G::bind_joint, "bind_joint", {.tooltip = "Surface mesh: grow on triangles skinned to this joint and its children"})
            .field(&G::bind_weight, "bind_weight",
                   {.min = 0.05f, .max = 1, .speed = 0.01f, .tooltip = "Surface mesh: least skin weight on the joint"})
            .field(&G::face_forward, "face_forward", {.speed = 0.01f, .tooltip = "Surface mesh: the way the face looks, mesh space"})
            .field(&G::length_scale, "length_scale", {.min = 0.05f, .max = 10, .speed = 0.01f})
            .field(&G::density_scale, "density_scale", {.min = 0.01f, .max = 4, .speed = 0.01f})
            .field(&G::width_scale, "width_scale", {.min = 0.1f, .max = 10, .speed = 0.01f})
            .field(&G::root_color, "root_color", {.tooltip = "Linear colour; alpha 0 keeps the region presets"})
            .field(&G::tip_color, "tip_color", {.tooltip = "Linear colour; alpha 0 keeps the region presets"})
            .field(&G::curl, "curl", {.min = 0, .max = 50, .speed = 0.1f, .tooltip = "Curl radius, millimetres"})
            .field(&G::simulate, "simulate")
            .enumeration(&G::solver, "solver", {"guides", "rods"},
                         {.tooltip = "guides: fast follow-the-leader solver; rods: Cosserat rods in physical units (hair keratin, real "
                                     "thickness), slower, for close-ups"})
            .field(&G::stiffness, "stiffness", {.min = 0, .max = 4, .speed = 0.01f})
            .field(&G::wind, "wind", {.speed = 0.01f, .tooltip = "World-space wind, m/s"})
            .field(&G::scene_wind, "scene_wind",
                   {.min = 0, .max = 4, .speed = 0.01f, .tooltip = "How much the scene wind, its gusts and wind zones move this hair (0 = only Wind)"})
            .field(&G::wind_eddy, "wind_eddy",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Eddies carried by the wind, as a fraction of its speed (0 = uniform wind)"})
            .field(&G::volume, "volume",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How strongly hair pressed together pushes back to its rest volume (0 = off)"})
            .field(&G::gravity, "gravity", {.min = 0, .max = 4, .speed = 0.01f})
            .field(&G::quality, "quality",
                   {.min = 0.1f, .max = 4, .speed = 0.01f, .tooltip = "LOD bias: higher keeps full detail further away"})
            .field(&G::sim_pixels, "sim_pixels",
                   {.min = 0, .max = 400, .speed = 0.5f, .tooltip = "Hair stops simulating below this head height on screen (px); 0 = always"})
            .field(&G::roughness, "roughness", {.min = 0.05f, .max = 1, .speed = 0.01f})
            .field(&G::shift, "shift", {.min = -0.3f, .max = 0.3f, .speed = 0.005f, .tooltip = "Highlight tilt"})
            .field(&G::scatter, "scatter", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Light let through"})
            .commit();
    });
}

std::vector<Region> parse_regions(std::string_view list) {
    std::vector<Region> out;
    while (!list.empty()) {
        const auto comma = list.find(',');
        std::string_view item = list.substr(0, comma);
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
        if (item.empty()) continue;
        if (const auto r = parse_region(item)) {
            if (std::find(out.begin(), out.end(), *r) == out.end()) out.push_back(*r);
        } else {
            GAMUT_LOG_WARN("groom", "unknown groom region '{}'", item);
        }
    }
    return out;
}

namespace {

Groom grow_regions(const GroomComponent& c, Surface& surface, const Sphere& sphere, Vec3 forward, float size,
                   const Sphere* cranium = nullptr, const DistanceField* field = nullptr, const Eyes* eyes = nullptr) {
    Groom g;
    g.name = "groom";
    const auto finite_pos = [](float v, float fallback) { return std::isfinite(v) && v > 0 ? v : fallback; };
    std::uint32_t index = 0;
    for (const Region r : parse_regions(c.regions)) {
        Style st = region_style(r);
        if (r == Region::Scalp && cranium) {
            // ADR-1504: a character's scalp is swept back off the face, lies closer and grows
            // denser so the skin does not show through; the procedural head keeps its preset.
            st.sweep = 0.8f, st.lift = 0.25f, st.density = 100, st.tip_width = 0.00006f;
        }
        // Presets are authored for an adult head (~0.11 m); keep proportions on other sizes.
        st.length *= finite_pos(c.length_scale, 1.0f) * size;
        st.guide_spacing *= size;
        st.density *= finite_pos(c.density_scale, 1.0f);
        st.root_width *= finite_pos(c.width_scale, 1.0f);
        st.tip_width *= finite_pos(c.width_scale, 1.0f);
        if (c.root_color.a > 0) st.root_color = {c.root_color.r, c.root_color.g, c.root_color.b};
        if (c.tip_color.a > 0) st.tip_color = {c.tip_color.r, c.tip_color.g, c.tip_color.b};
        if (c.curl > 0 && std::isfinite(c.curl) && r != Region::Eyelashes && r != Region::Eyebrows) {
            st.curl_radius = c.curl * 0.001f;
            if (st.curl_frequency <= 0) st.curl_frequency = 1.0f / std::max(8.0f * st.curl_radius, 0.004f);
        }
        // ADR-1504: the scalp's hairline is read from the cranium, not from a sphere that the
        // face, jaw and neck of a mesh head drag down and forward.
        surface.mask = eyes ? eye_region_mask(surface, r, *eyes, forward) : std::vector<float>{};
        if (surface.mask.empty())
            surface.mask = region_mask(surface, r, r == Region::Scalp && cranium ? *cranium : sphere, forward);
        auto layer = grow_layer(surface, r, st, c.seed * 977u + index++, std::string(region_name(r)), field);
        if (!layer) {
            GAMUT_LOG_WARN("groom", "groom region {}: {}", region_name(r), layer.error().message);
            continue;
        }
        if (layer->strands.empty()) continue;
        g.layers.push_back(std::move(*layer));
    }
    surface.mask.clear();
    return g;
}

} // namespace

Groom build_component_groom(const GroomComponent& c) {
    const float radius = std::clamp(std::isfinite(c.head_radius) ? c.head_radius : 0.11f, 0.02f, 1.0f);
    Surface head = make_head_surface(radius);
    const Sphere sphere{{0, 0, 0}, radius};
    return grow_regions(c, head, sphere, {0, 0, 1}, radius / 0.11f);
}

Groom build_surface_groom(const GroomComponent& c, const Surface& surface, Vec3 forward, Sphere* head,
                          const Eyes* eyes) {
    Surface s = surface;
    const Sphere sphere = fit_sphere(s.positions);
    if (head) *head = sphere;
    if (!(sphere.radius > 0) || !std::isfinite(sphere.radius)) return {};
    const float fl = length(forward);
    const Vec3 fwd = fl > 1e-6f && std::isfinite(fl) ? forward * (1.0f / fl) : Vec3{0, 0, 1};
    const Sphere cranium = fit_head_sphere(s);
    // ADR-1505: guides grow against the head's own shape, not the fitted sphere.
    const DistanceField field = build_distance_field(s, {40, 0.03f});
    return grow_regions(c, s, sphere, fwd, std::clamp(sphere.radius / 0.11f, 0.25f, 4.0f), &cranium, &field, eyes);
}

Lod select_lod(float pixels, float quality, std::uint32_t full_segments) {
    Lod lod;
    const float q = std::isfinite(quality) && quality > 0 ? quality : 1.0f;
    const float px = std::max(std::isfinite(pixels) ? pixels : 0.0f, 0.0f) * q;
    const float f = px / 600.0f; // a head 600 px tall keeps every strand
    lod.strands = std::clamp(f * f, 0.02f, 1.0f);
    const auto segs = static_cast<std::uint32_t>(std::ceil(px / 40.0f));
    lod.max_segments = std::clamp<std::uint32_t>(segs, std::min<std::uint32_t>(3, full_segments), std::max(full_segments, 1u));
    return lod;
}

Lod select_lod(float pixels, float quality, const Style& style) {
    const std::uint32_t full = strand_segments(style);
    Lod lod = select_lod(pixels, quality, full);
    if (style.curl_radius > 0 && style.curl_frequency > 0 && std::isfinite(pixels) && pixels > 0) {
        const float q = std::isfinite(quality) && quality > 0 ? quality : 1.0f;
        const float curl_px = 2.0f * style.curl_radius / 0.23f * pixels * q;
        const float need = std::ceil(6.0f * style.curl_frequency * style.length * std::clamp(curl_px - 0.5f, 0.0f, 1.0f));
        if (need > static_cast<float>(lod.max_segments))
            lod.max_segments = std::min(full, static_cast<std::uint32_t>(std::min(need, 1e6f)));
    }
    return lod;
}

SimLod select_sim_lod(float pixels, float quality, float rest_pixels, SimLod previous) {
    const float q = std::isfinite(quality) && quality > 0 ? quality : 1.0f;
    const float px = (std::isfinite(pixels) ? std::max(pixels, 0.0f) : 0.0f) * q;
    const float rest = std::isfinite(rest_pixels) ? std::max(rest_pixels, 0.0f) : 0.0f;
    constexpr float kHysteresis = 1.25f;
    // A tier is kept while the head stays within 25 % past its threshold.
    const float rest_at = previous == SimLod::Rest ? rest * kHysteresis : rest;
    const float half_at = previous != SimLod::Full ? kSimHalfPixels * kHysteresis : kSimHalfPixels;
    if (px < rest_at) return SimLod::Rest;
    if (px < half_at) return SimLod::Half;
    return SimLod::Full;
}

SimSettings sim_lod_settings(SimSettings s, SimLod lod) {
    if (lod == SimLod::Rest) {
        s.kinematic = true;
    } else if (lod == SimLod::Half && s.substeps > 1) {
        // n substeps become ceil(n / 2); GuideSim::step compounds each pull for the longer
        // substep (ADR-1000), so a frame pulls as far.
        s.substeps = (s.substeps + 1) / 2;
    }
    return s;
}

} // namespace gamut::groom
