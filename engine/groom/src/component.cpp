// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/component.hpp"
#include "gamut/groom/fit.hpp"
#include "gamut/groom/curves.hpp"
#include "gamut/groom/field.hpp"

#include "gamut/core/json.hpp"
#include "gamut/core/log.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <format>
#include <cmath>
#include <limits>
#include <mutex>

namespace gamut::groom {

using namespace math;

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using G = GroomComponent;
        // ADR-2628: labels, ranges, tooltips and sections are the Hair panel's, so the Inspector
        // and the panel show one control per setting with the same name, limits and help; the
        // panel reads them from here (hair_field()).
        scene::Schema<G>("Groom", "Character")
            .field(&G::enabled, "enabled", {.label = "Show hair"})
            .enumeration(&G::surface, "surface", {"head", "mesh"},
                         {.label = "Grows on",
                          .tooltip = "Procedural head: a head at this entity. Character mesh: this entity's skinned mesh around the "
                                     "bind joint, following its skin",
                          .section = "Surface"})
            .field(&G::regions, "regions",
                   {.label = "Regions", .tooltip = "Comma-separated: scalp, eyebrows, eyelashes, moustache, beard, sideburns, body",
                    .section = "Surface"})
            .field(&G::asset, "asset",
                   {.label = "Groom file",
                    .tooltip = "Authored groom (.vgroom) drawn instead of the regions, bound to this surface by its roots; "
                               "empty grows the regions",
                    .hint = "groom", .section = "Surface"})
            .field(&G::source_head, "source_head",
                   {.label = "Authored on",
                    .tooltip = "Character mesh: the model the groom file was authored on; the groom is fitted from its head "
                               "onto this one. Empty binds by the roots alone",
                    .hint = "model", .advanced = true, .section = "Surface"})
            .field(&G::source_head_mesh, "source_head_mesh",
                   {.min = 0, .max = 1024, .label = "Authored mesh", .tooltip = "Mesh index in the authored-on model", .advanced = true,
                    .section = "Surface"})
            .field(&G::landmarks, "landmarks",
                   {.label = "Landmarks",
                    .tooltip = "Landmark pairs (JSON in assets/: {\"source\": [[x,y,z]...], \"target\": [...]}) for an authored-on "
                               "head of another topology",
                    .advanced = true, .section = "Surface"})
            .field(&G::head_radius, "head_radius",
                   {.min = 0.02f, .max = 1, .speed = 0.001f, .label = "Head size", .tooltip = "Procedural head radius, metres",
                    .section = "Surface"})
            .field(&G::bind_joint, "bind_joint",
                   {.label = "Bind joint", .tooltip = "Character mesh: hair grows on triangles skinned to this joint and its children",
                    .section = "Surface"})
            .field(&G::bind_weight, "bind_weight",
                   {.min = 0.05f, .max = 1, .speed = 0.01f, .label = "Bind weight",
                    .tooltip = "Character mesh: least skin weight on the bind joint", .advanced = true, .section = "Surface"})
            .field(&G::face_forward, "face_forward",
                   {.speed = 0.01f, .label = "Face forward", .tooltip = "Character mesh: the way the face looks, mesh space",
                    .advanced = true, .section = "Surface"})
            .field(&G::seed, "seed", {.label = "Variation", .tooltip = "Changes the random growth", .section = "Shape"})
            .field(&G::length_scale, "length_scale",
                   {.min = 0.05f, .max = 10, .speed = 0.01f, .label = "Length", .tooltip = "Multiplies every region's natural length",
                    .section = "Shape"})
            .field(&G::density_scale, "density_scale",
                   {.min = 0.01f, .max = 4, .speed = 0.01f, .label = "Density",
                    .tooltip = "Multiplies the strands per square centimetre; the biggest cost", .section = "Shape"})
            .field(&G::width_scale, "width_scale",
                   {.min = 0.1f, .max = 10, .speed = 0.01f, .label = "Thickness", .tooltip = "Multiplies the strand widths",
                    .section = "Shape"})
            .field(&G::curl, "curl",
                   {.min = 0, .max = 50, .speed = 0.1f, .label = "Curl", .tooltip = "Curl radius, millimetres. Brows and lashes stay straight",
                    .section = "Shape"})
            .field(&G::root_color, "root_color",
                   {.label = "Roots", .tooltip = "Linear colour at the roots; alpha 0 keeps each region's natural colour", .section = "Colour"})
            .field(&G::tip_color, "tip_color",
                   {.label = "Tips", .tooltip = "Linear colour at the tips; alpha 0 keeps each region's natural colour", .section = "Colour"})
            .field(&G::simulate, "simulate", {.label = "Simulate", .tooltip = "Moves with the head, gravity and wind", .section = "Motion"})
            .enumeration(&G::solver, "solver", {"guides", "rods"},
                         {.label = "Solver",
                          .tooltip = "Guides: fast follow-the-leader solver. Rods: Cosserat rods in physical units (hair keratin, real "
                                     "thickness), slower, for close-ups",
                          .advanced = true, .section = "Motion"})
            .field(&G::stiffness, "stiffness", {.min = 0, .max = 4, .speed = 0.01f, .label = "Stiffness", .section = "Motion"})
            .field(&G::gravity, "gravity", {.min = 0, .max = 4, .speed = 0.01f, .label = "Gravity", .section = "Motion"})
            .field(&G::wind, "wind", {.speed = 0.01f, .label = "Wind", .tooltip = "World-space wind, metres per second", .section = "Motion"})
            .field(&G::scene_wind, "scene_wind",
                   {.min = 0, .max = 4, .speed = 0.01f, .label = "Scene wind",
                    .tooltip = "How much the scene wind, its gusts and wind zones move this hair (0 = only Wind)", .section = "Motion"})
            .field(&G::wind_eddy, "wind_eddy",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Eddies",
                    .tooltip = "Swirls carried along by the wind, so gusts ripple through the hair (0 = uniform wind)", .section = "Motion"})
            .field(&G::volume, "volume",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Volume",
                    .tooltip = "Hair pressed together pushes back out, so it keeps its body against the head and in wind (0 = off)",
                    .section = "Motion"})
            .field(&G::sim_pixels, "sim_pixels",
                   {.min = 0, .max = 400, .speed = 0.5f, .label = "Still below",
                    .tooltip = "Hair stops moving when the head is shorter than this on screen (0 = always moves); below 100 px it "
                               "simulates at half the substeps",
                    .advanced = true, .section = "Motion"})
            .enumeration(&G::rig, "rig", {"none", "auto", "skeleton", "file"},
                         {.label = "Hair rig",
                          .tooltip = "None. Automatic chains: joint chains through the hair, swayed and bent here or from scripts. "
                                     "Character skeleton: the mesh's hair joints, keyed in your animation tool, drive the scalp. From the "
                                     "groom file: the joints and keyed clips saved in the groom file play",
                          .section = "Animation"})
            .field(&G::rig_clip, "rig_clip",
                   {.label = "Clip", .tooltip = "From the groom file: the keyed clip to play; empty plays the first", .section = "Animation"})
            .field(&G::rig_chains, "rig_chains",
                   {.min = 1, .max = 64, .label = "Chains", .tooltip = "Automatic chains: joint chains", .advanced = true, .section = "Animation"})
            .field(&G::rig_joints, "rig_joints",
                   {.min = 2, .max = 16, .label = "Joints per chain", .tooltip = "Automatic chains: joints per chain", .advanced = true,
                    .section = "Animation"})
            .field(&G::rig_bones, "rig_bones",
                   {.label = "Hair joints", .tooltip = "Character skeleton: skin joints whose names start with this drive the hair",
                    .section = "Animation"})
            .field(&G::animation_root, "animation_root",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Roots follow",
                    .tooltip = "How exactly the roots follow the animation (1 = exactly)", .section = "Animation"})
            .field(&G::animation_tip, "animation_tip",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Tips follow",
                    .tooltip = "How exactly the tips follow the animation (0 = the simulation swings them freely)", .section = "Animation"})
            .field(&G::rig_sway, "rig_sway",
                   {.min = -3, .max = 3, .speed = 0.01f, .label = "Sway",
                    .tooltip = "Automatic chains: how far the tips swing, radians; neighbouring chains swing out of step",
                    .section = "Animation"})
            .field(&G::rig_sway_rate, "rig_sway_rate",
                   {.min = 0, .max = 10, .speed = 0.01f, .label = "Sway rate", .tooltip = "Automatic chains: swings per second",
                    .section = "Animation"})
            .field(&G::rig_bend, "rig_bend",
                   {.speed = 0.01f, .label = "Bend",
                    .tooltip = "Automatic chains: bend every chain about this axis (groom space); its length is the angle at the tips, "
                               "radians",
                    .section = "Animation"})
            .field(&G::play_cache, "play_cache",
                   {.label = "Play guide cache", .tooltip = "Play the groom file's baked guide animation (an animated Alembic groom)",
                    .section = "Guide cache"})
            .field(&G::cache_speed, "cache_speed",
                   {.min = -4, .max = 4, .speed = 0.01f, .label = "Cache speed", .tooltip = "Guide cache playback rate (1 = as baked)",
                    .section = "Guide cache"})
            .field(&G::cache_pin, "cache_pin",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Cache pin",
                    .tooltip = "How closely hair follows the guide cache (1 = exactly, lower adds simulation)", .section = "Guide cache"})
            .field(&G::roughness, "roughness",
                   {.min = 0.05f, .max = 1, .speed = 0.01f, .label = "Roughness", .tooltip = "Width of the highlights", .section = "Shading"})
            .field(&G::shift, "shift",
                   {.min = -0.3f, .max = 0.3f, .speed = 0.005f, .label = "Highlight shift",
                    .tooltip = "Cuticle tilt: moves the highlights toward the roots or the tips", .section = "Shading"})
            .field(&G::scatter, "scatter",
                   {.min = 0, .max = 1, .speed = 0.01f, .label = "Light through",
                    .tooltip = "How much light passes through the hair (backlit glow)", .section = "Shading"})
            .field(&G::quality, "quality",
                   {.min = 0.1f, .max = 4, .speed = 0.01f, .label = "Detail distance",
                    .tooltip = "Full detail is kept while the head is 600 pixels tall times this; strands thin out below that",
                    .section = "Shading"})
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
        if (r == Region::Scalp && !cranium) st.drape = 1.0f; // ADR-2626: the procedural head's sphere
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

Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored, const Surface& surface) {
    const auto finite_pos = [](float v, float fallback) { return std::isfinite(v) && v > 0 ? v : fallback; };
    Groom g;
    g.name = authored.name.empty() ? std::string("groom") : authored.name;
    std::string why;
    for (const Layer& src : authored.layers) {
        std::vector<Vec3> points, normals;
        std::vector<std::uint32_t> first{0}, leaders;
        std::vector<float> ties;
        bool has_leaders = false;
        for (const Guide& gd : src.guides) {
            points.insert(points.end(), gd.points.begin(), gd.points.end());
            first.push_back(static_cast<std::uint32_t>(points.size()));
            normals.push_back(gd.normal);
            const auto last = gd.points.size() > 1 ? static_cast<float>(gd.points.size() - 1) : 1.0f;
            ties.push_back(std::clamp(static_cast<float>(gd.tie) / last, 0.0f, 1.0f));
            leaders.push_back(gd.leader);
            has_leaders = has_leaders || gd.leader != kNoLeader;
        }
        Style st = src.style;
        st.density *= finite_pos(c.density_scale, 1.0f);
        st.root_width *= finite_pos(c.width_scale, 1.0f);
        st.tip_width *= finite_pos(c.width_scale, 1.0f);
        if (c.root_color.a > 0) st.root_color = {c.root_color.r, c.root_color.g, c.root_color.b};
        if (c.tip_color.a > 0) st.tip_color = {c.tip_color.r, c.tip_color.g, c.tip_color.b};
        CurveSet curves;
        curves.points = points;
        curves.first = first;
        curves.normals = normals;
        curves.ties = ties;
        if (has_leaders) curves.leaders = leaders;
        // Hair grows only where the authored guides are: full within a guide spacing of a root,
        // fading out by twice that, so a fringe does not spread over the whole head.
        Surface masked = surface;
        masked.mask.assign(masked.positions.size(), 0.0f);
        const float spacing = std::max(std::isfinite(st.guide_spacing) ? st.guide_spacing : 0.0f, 1e-3f);
        for (std::size_t v = 0; v < masked.positions.size(); ++v) {
            float best = std::numeric_limits<float>::max();
            for (const Guide& gd : src.guides)
                if (!gd.points.empty()) {
                    const Vec3 d = gd.points[0] - masked.positions[v];
                    best = std::min(best, math::dot(d, d));
                }
            masked.mask[v] = std::clamp(2.0f - std::sqrt(best) / spacing, 0.0f, 1.0f);
        }
        // The authored strand count, spread evenly over the masked area (files before ADR-1929:
        // the style's density over it).
        const float density = st.density;
        const std::uint32_t cap = st.max_strands;
        const bool has_authored = !src.authored.empty();
        if (has_authored) {
            st.max_strands = 1; // ADR-2304: the strands are the authored ones, carried below
            st.density = 1e9f;
        } else if (src.authored_strands) {
            const double want = static_cast<double>(src.authored_strands) * finite_pos(c.density_scale, 1.0f);
            st.max_strands = static_cast<std::uint32_t>(std::clamp(std::round(want), 1.0, 4000000.0));
            st.density = 1e9f;
        }
        auto layer = layer_from_curves(masked, curves, st, src.seed, src.name);
        if (layer) layer->style.density = density, layer->style.max_strands = cap;
        if (!layer) {
            why = layer.error().message;
            GAMUT_LOG_WARN("groom", "authored groom layer '{}': {}", src.name, why);
            continue;
        }
        layer->region = src.region;
        if (has_authored) {
            // ADR-2304: carry the authored strands from the file's guides to the fitted ones.
            const auto from = guide_points(src);
            const auto to = guide_points(*layer);
            Result<void> moved = make_error(ErrorCode::InvalidArgument, "the fitted guides differ from the authored ones");
            if (layer->guides.size() == src.guides.size() && to.size() == from.size()) {
                Layer carried = *layer;
                carried.guides = src.guides;
                carried.authored = src.authored;
                carried.strands = src.strands;
                carried.style.render_segments = src.style.render_segments;
                moved = transfer_authored_strands(carried, from, to);
                if (moved) {
                    carried.guides = layer->guides;
                    if (moved = rebind_authored_strands(carried); moved) *layer = std::move(carried);
                }
            }
            if (!moved) {
                GAMUT_LOG_WARN("groom", "authored groom layer '{}': strands regrow from the guides ({})", src.name, moved.error().message);
                Style regrow = layer->style;
                regrow.max_strands = static_cast<std::uint32_t>(std::max<std::size_t>(src.strands.size(), 1));
                regrow.density = 1e9f;
                std::swap(layer->style, regrow);
                if (auto r = build_strands(*layer, masked); !r) GAMUT_LOG_WARN("groom", "authored groom layer '{}': {}", src.name, r.error().message);
                std::swap(layer->style, regrow);
            }
        }
        // ADR-1931: the authored rig moves with the roots. Each chain root joint takes the shift of
        // the guide root nearest to it; its descendants move with it, so a bigger head carries the
        // chains out with the scalp and the bind stays as authored.
        layer->rig = src.rig;
        if (!src.rig.joints.empty() && layer->guides.size() == src.guides.size()) {
            std::vector<Vec3> shift(src.rig.joints.size());
            for (std::size_t j = 0; j < src.rig.joints.size(); ++j) {
                const HairJoint& hj = src.rig.joints[j];
                if (hj.parent != kNoJoint) {
                    shift[j] = shift[hj.parent];
                } else {
                    float best = std::numeric_limits<float>::max();
                    for (std::size_t k = 0; k < src.guides.size(); ++k) {
                        const Vec3 d = src.guides[k].root - hj.position;
                        if (const float d2 = math::dot(d, d); d2 < best) best = d2, shift[j] = layer->guides[k].root - src.guides[k].root;
                    }
                }
                layer->rig.joints[j].position = hj.position + shift[j];
            }
        }
        // ADR-2312: the guide cache holds offsets from the rest guides, so it carries over to the
        // bound guides unchanged when they keep their count and points.
        if (!src.cache.empty()) {
            if (layer->guides.size() == src.guides.size() && layer->style.segments == src.style.segments)
                layer->cache = src.cache;
            else
                GAMUT_LOG_WARN("groom", "authored groom layer '{}': the guide cache does not fit the bound guides and is dropped", src.name);
        }
        g.layers.push_back(std::move(*layer));
    }
    if (g.layers.empty())
        return make_error(ErrorCode::InvalidArgument, authored.layers.empty() ? std::string("the groom has no layers")
                                                                              : std::format("no layer binds: {}", why));
    return g;
}

Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored, const Surface& surface,
                                  const Surface& source, FitReport* report, const LandmarkPairs* landmarks) {
    const bool same = source.positions.size() == surface.positions.size() && source.indices == surface.indices;
    if (!same && landmarks && !landmarks->source.empty()) {
        FitOptions o;
        o.source_landmarks = landmarks->source;
        o.target_landmarks = landmarks->target;
        auto fitted = fit_groom(authored, source, surface, o, report);
        if (!fitted) return fitted.error();
        return bind_authored_groom(c, *fitted, surface);
    }
    if (!same) {
        GAMUT_LOG_WARN("groom", "groom '{}': the source head has another topology ({} vs {} vertices); binding by the roots",
                       authored.name, source.positions.size(), surface.positions.size());
        return bind_authored_groom(c, authored, surface);
    }
    auto fitted = fit_groom(authored, source, surface, {}, report);
    if (!fitted) return fitted.error();
    return bind_authored_groom(c, *fitted, surface);
}

Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored) {
    const float radius = std::clamp(std::isfinite(c.head_radius) ? c.head_radius : 0.11f, 0.02f, 1.0f);
    return bind_authored_groom(c, authored, make_head_surface(radius));
}

Result<Groom> parse_groom(std::string_view text) {
    json::ParseLimits limits;
    limits.max_bytes = 1024u * 1024u * 1024u;
    limits.max_values = 64u * 1024u * 1024u;
    auto doc = json::parse(text, limits);
    if (!doc) return doc.error();
    return from_json(*doc);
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
    // ADR-1926: thinned strands widen up to about a pixel at a 0.23 m head (callers that know the
    // pixel size at the head set it exactly).
    if (lod.strands < 1.0f && std::isfinite(pixels) && pixels > 0.0f) lod.max_width = 0.23f / pixels;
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


bool same_build(const GroomComponent& a, const GroomComponent& b) noexcept {
    // Copy the live fields of `b` onto `a` and compare the rest.
    GroomComponent x = a;
    x.wind = b.wind;
    x.scene_wind = b.scene_wind;
    x.wind_eddy = b.wind_eddy;
    x.volume = b.volume;
    x.quality = b.quality;
    x.sim_pixels = b.sim_pixels;
    x.roughness = b.roughness;
    x.shift = b.shift;
    x.scatter = b.scatter;
    x.animation_root = b.animation_root;
    x.animation_tip = b.animation_tip;
    x.rig_sway = b.rig_sway;
    x.rig_sway_rate = b.rig_sway_rate;
    x.rig_bend = b.rig_bend;
    x.rig_clip = b.rig_clip;
    x.play_cache = b.play_cache; // ADR-2312
    x.cache_speed = b.cache_speed;
    x.cache_pin = b.cache_pin;
    return x == b;
}

namespace {

bool kinematic(Region r) noexcept { return r == Region::Eyelashes || r == Region::Eyebrows; }

float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

} // namespace

bool rigs_layer(const GroomComponent& c, const Layer& layer) noexcept {
    if (c.rig == HairRigSource::None || !c.simulate || kinematic(layer.region) || layer.guides.empty()) return false;
    if (c.rig == HairRigSource::File) return !layer.rig.joints.empty(); // ADR-1931
    return c.rig != HairRigSource::Skeleton || layer.region == Region::Scalp;
}

Result<ComponentRig> build_component_rig(const GroomComponent& c, const Layer& layer, std::span<const HairJoint> bones) {
    ComponentRig out;
    if (c.rig == HairRigSource::Skeleton) {
        if (bones.empty()) return Error{ErrorCode::NotFound, std::format("no skin joints named '{}...' to drive the hair", c.rig_bones)};
        out.rig.joints.assign(bones.begin(), bones.end());
        if (auto r = bind_rig(out.rig, layer); !r) return r.error();
        out.skeleton = true;
    } else if (c.rig == HairRigSource::File) { // ADR-1931: the rig stored in the .vgroom
        if (layer.rig.joints.empty()) return Error{ErrorCode::NotFound, std::format("layer '{}' has no rig in its groom file", layer.name)};
        out.rig.joints = layer.rig.joints;
        RigSpec spec;
        spec.chains_per_guide = std::clamp<std::uint32_t>(layer.rig.chains_per_guide, 1, 2);
        spec.falloff = layer.rig.falloff;
        if (auto r = bind_rig(out.rig, layer, spec); !r) return r.error();
        out.file = true;
    } else {
        RigSpec spec;
        spec.chains = std::clamp<std::uint32_t>(c.rig_chains, 1, 64);
        spec.joints_per_chain = std::clamp<std::uint32_t>(c.rig_joints, 2, 16);
        auto r = auto_rig(layer, spec);
        if (!r) return r.error();
        out.rig = std::move(*r);
    }
    const std::size_t nj = out.rig.joints.size();
    out.axis.assign(nj, Vec3{1, 0, 0});
    out.phase.assign(nj, 0.0f);
    out.share.assign(nj, 0.0f);
    // Each chain (root-to-leaf path) sways about the horizontal axis across it: hair growing
    // up or out swings around the head, hanging hair (along -y) side to side. Chains are out of
    // phase by the golden angle, so neighbours never swing in step. Shares spread the bend over
    // the joints after the root (the root joint holds), adding up to 1 at the leaf.
    std::vector<char> done(nj, 0);
    for (std::size_t k = 0; k < out.rig.chains.size(); ++k) {
        const auto& path = out.rig.chains[k];
        if (path.empty()) continue;
        const Vec3 dir = out.rig.joints[path.back()].position - out.rig.joints[path.front()].position;
        Vec3 ax = cross(dir, Vec3{0, 1, 0});
        if (length(ax) < 0.3f * length(dir)) ax = cross(dir, Vec3{0, 0, 1});
        ax = length(ax) > 1e-9f ? ax * (1.0f / length(ax)) : Vec3{1, 0, 0};
        const float steps = static_cast<float>(std::max<std::size_t>(path.size() - 1, 1));
        for (std::size_t i = 0; i < path.size(); ++i) {
            const std::uint32_t j = path[i];
            if (done[j]) continue;
            done[j] = 1;
            out.axis[j] = ax;
            out.phase[j] = static_cast<float>(k) * 2.39996f;
            out.share[j] = i == 0 ? 0.0f : 1.0f / steps;
        }
    }
    out.pose.resize(out.rig.influences.size());
    return out;
}

bool animate_component_rig(ComponentRig& r, const GroomComponent& c, const Layer& layer, float time, GuideSim& sim,
                           std::span<const JointPose> bones) {
    const float root = std::clamp(finite_or(c.animation_root, 1.0f), 0.0f, 1.0f);
    const float tip = std::clamp(finite_or(c.animation_tip, 0.0f), 0.0f, 1.0f);
    if (r.weights_root != root || r.weights_tip != tip || r.weights.size() != r.pose.size()) {
        r.weights = ramp_weights(layer, root, tip);
        r.weights_root = root, r.weights_tip = tip;
    }
    bool posed = false;
    if (r.skeleton) {
        posed = bones.size() >= r.rig.joints.size() && pose_guides(r.rig, layer, bones, r.pose);
    } else if (r.file) { // ADR-1931: the keyed clip at `time`
        const RigClip* clip = find_rig_clip(layer.rig, c.rig_clip);
        posed = clip && sample_rig_clip(*clip, time, r.rig.joints.size(), r.local) &&
                pose_guides(r.rig, layer, forward_kinematics(r.rig, r.local), r.pose);
    } else {
        const float sway = finite_or(c.rig_sway, 0.0f);
        const float rate = finite_or(c.rig_sway_rate, 0.0f);
        const Vec3 bend{finite_or(c.rig_bend.x, 0.0f), finite_or(c.rig_bend.y, 0.0f), finite_or(c.rig_bend.z, 0.0f)};
        const float bend_angle = length(bend);
        if (sway != 0.0f || bend_angle > 1e-6f) {
            const std::size_t nj = r.rig.joints.size();
            r.local.resize(nj);
            const Vec3 bend_axis = bend_angle > 1e-6f ? bend * (1.0f / bend_angle) : Vec3{1, 0, 0};
            for (std::size_t j = 0; j < nj; ++j) {
                const float sh = r.share[j];
                if (!(sh > 0)) {
                    r.local[j] = Quat{};
                    continue;
                }
                const float a = sway * std::sin(6.2831853f * rate * time + r.phase[j]) * sh;
                // A groom-space turn by this joint's share of the bend and the sway, expressed in
                // the joint's bind frame (forward_kinematics composes it in the parent's pose).
                const Quat g = Quat::axis_angle(bend_axis, bend_angle * sh) *
                               Quat::axis_angle(r.axis[j], a);
                const Quat b = r.rig.joints[j].rotation;
                r.local[j] = normalize(b.conjugate() * g * b);
            }
            posed = pose_guides(r.rig, layer, forward_kinematics(r.rig, r.local), r.pose);
        }
    }
    if (!posed) {
        if (sim.animated()) sim.clear_animation();
        return false;
    }
    return sim.set_animation(r.pose, r.weights);
}

bool animate_guide_cache(const GroomComponent& c, const Layer& layer, float time, std::vector<Vec3>& pose, GuideSim& sim) {
    const float speed = finite_or(c.cache_speed, 1.0f);
    if (!c.play_cache || layer.cache.frames < 2 || !sample_guide_cache(layer, time * speed, pose)) {
        if (sim.animated()) sim.clear_animation();
        return false;
    }
    const float pin = std::clamp(finite_or(c.cache_pin, 1.0f), 0.0f, 1.0f);
    return sim.set_animation(pose, std::span(&pin, 1));
}

} // namespace gamut::groom
