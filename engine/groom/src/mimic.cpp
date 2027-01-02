// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/mimic.hpp"

#include "gamut/groom/behaviour.hpp"
#include "gamut/groom/curves.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/hairstyle.hpp"
#include "mimic_scalp.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <vector>

namespace gamut::groom {

using math::Vec3;

Style mimic_hair_style(const anatomy::mimic::HairOptions& hair, float mm) {
    const anatomy::mimic::HairTexture t = anatomy::mimic::hair_texture(hair);
    const anatomy::HairShape g = hair.shape.clamped();
    Style st = region_style(Region::Scalp);
    // The locks carry the style's lock-scale curl and its clumping into cards; the strands add
    // what happens inside a lock (ADR-1127).
    st.clump = std::clamp(0.15f + 0.6f * t.clump, 0.0f, 1.0f);
    st.clump_shape = 1.5f;
    // Strand groups inside each lock: ringlets in curly hair, pieces in clumped straight hair.
    st.sub_clump = std::clamp(0.5f * t.curl + 0.35f * t.clump + 0.1f, 0.0f, 1.0f);
    st.sub_clump_shape = 0.8f;
    st.sub_clump_size = std::max(1.5f, 0.25f * t.curl_radius_mm + 1.5f) * mm;
    st.frizz = 0.008f + 0.04f * t.frizz + 0.01f * t.curl;
    // Tightly coiled styles (afro-textured: lock curl wavelength under about 15 head mm) also coil
    // each fibre, as type VI hair does, inside the lock's larger spiral.
    if (t.curl >= 0.9f && t.wave_mm > 0 && t.wave_mm <= 15.0f) {
        st.length = std::max(t.length_mm * mm, 0.01f);
        apply_curl(st, CurlType::VI);
        st.curl_flatness = natural_flatness(CurlType::VI);
    } else {
        st.curl_radius = 0, st.curl_frequency = 0;
    }
    // Colour: the hair colour, darker roots and lighter or darker ends from the shape.
    const Vec3 c{hair.color[0], hair.color[1], hair.color[2]};
    st.root_color = c * (1.0f - 0.55f * std::clamp(g.roots, 0.0f, 1.0f));
    st.tip_color = c * (g.tips >= 0 ? 1.0f + 1.2f * g.tips : 1.0f + 0.6f * g.tips) * 1.15f;
    st.color_variation = 0.1f + 0.25f * std::clamp(g.grey, 0.0f, 1.0f);
    // Ombre (ADR-1800): strands blend linearly root to tip, so the ends take the ombre colour at
    // its strength and a low shift dyes the roots too (no shift or contrast curve on strands).
    if (g.ombre > 0) {
        const Vec3 o{g.ombre_r, g.ombre_g, g.ombre_b};
        const float root_w = g.ombre * std::clamp(0.5f - g.ombre_shift, 0.0f, 0.5f) * 2.0f;
        st.root_color = st.root_color + (o - st.root_color) * root_w;
        st.tip_color = st.tip_color + (o * 1.15f - st.tip_color) * g.ombre;
    }
    return st;
}

namespace detail {

Result<MimicScalpSurface> mimic_scalp_surface(const anatomy::Body& body, float lowest, float hairline_mm) {
    // The head's skin: every skin triangle above the lowest root (less 2 cm), so the nape and the
    // temples, where the scalp mask fades, still have triangles under their roots.
    std::size_t skin = 0;
    for (std::size_t p = 0; p < body.parts.size(); ++p)
        if (body.parts[p].name == "skin") {
            skin = p;
            break;
        }
    if (body.parts.empty()) return make_error(ErrorCode::InvalidArgument, "the body has no skin");
    const anatomy::BodyPart& part = body.parts[skin];
    const std::span<const std::uint32_t> idx(body.indices.data() + part.first_index, part.index_count);
    std::vector<float> weight(body.positions.size(), 0.0f);
    for (std::size_t v = 0; v < weight.size(); ++v) weight[v] = body.positions[v].y > lowest - 0.02f ? 1.0f : 0.0f;
    auto sel = select_surface(body.positions, body.normals, idx, weight, 0.5f);
    if (!sel) return sel.error();

    // Scalp area from the scalp mask, for the strand count.
    const std::vector<float> mask = anatomy::mimic::scalp_mask(body);
    double area = 0;
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        const std::uint32_t a = idx[i], b = idx[i + 1], c = idx[i + 2];
        if (a >= mask.size() || b >= mask.size() || c >= mask.size()) continue;
        const float m = (mask[a] + mask[b] + mask[c]) / 3.0f;
        if (m <= 0) continue;
        area += 0.5 * double(math::length(math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]))) * m;
    }
    MimicScalpSurface out;
    out.cm2 = area * 1e4;
    out.sel = std::move(sel).value();
    // ADR-2660: strands root over the scalp mask, graded past its edge.
    std::vector<float>& grow = out.mask;
    const Surface& surf = out.sel.surface;
    grow.assign(surf.positions.size(), 0.0f);
    for (std::size_t v = 0; v < grow.size() && v < out.sel.source_vertices.size(); ++v) {
        const std::uint32_t src = out.sel.source_vertices[v];
        grow[v] = src < mask.size() ? mask[src] : 0.0f;
    }
    // A graded hairline: below the mask's edge the fill density falls off as (1 - d / reach)^2.
    if (hairline_mm > 0) {
        const float reach = hairline_mm * 1e-3f;
        std::vector<Vec3> edge;
        for (std::size_t v = 0; v < grow.size(); ++v)
            if (grow[v] >= 0.5f) edge.push_back(surf.positions[v]);
        const std::vector<float> base = grow;
        for (std::size_t v = 0; v < base.size() && !edge.empty(); ++v) {
            if (base[v] >= 0.5f) continue;
            float d2 = reach * reach;
            for (const Vec3& e : edge) {
                const Vec3 dv = surf.positions[v] - e;
                d2 = std::min(d2, math::dot(dv, dv));
            }
            const float f = 1.0f - std::sqrt(d2) / reach;
            grow[v] = std::max(base[v], 0.5f * f * f);
        }
    }
    return out;
}

} // namespace detail

Result<MimicGroom> mimic_groom(const anatomy::Body& body, const anatomy::mimic::HairOptions& hair, const MimicGroomOptions& o) {
    const auto fail = [](std::string m) { return make_error(ErrorCode::InvalidArgument, "mimic_groom: " + m); };
    if (hair.style == anatomy::mimic::HairStyle::None) return fail("the hairstyle is None");
    anatomy::mimic::HairLocks locks;
    if (!anatomy::mimic::grow_hair_locks(body, hair, locks) || locks.locks() == 0) return fail("no MIMIC hair locks (not a MIMIC body?)");
    anatomy::mimic::HairScalp scalp;
    const bool have_scalp = anatomy::mimic::hair_scalp(body, hair, scalp, 12.0f);
    const float mm = have_scalp && scalp.mm > 0 ? scalp.mm : 0.001f;

    float lowest = 1e9f;
    for (std::size_t c = 0; c < locks.locks(); ++c) lowest = std::min(lowest, locks.points[locks.first[c]].y);
    auto scalp_surf = detail::mimic_scalp_surface(body, lowest, o.hairline_mm);
    if (!scalp_surf) return scalp_surf.error();
    auto& sel_v = scalp_surf.value();
    const double cm2 = sel_v.cm2;

    Style st = mimic_hair_style(hair, mm);
    // Guide resolution: enough points per lock curl turn to keep the locks' curl (up to 128).
    std::uint32_t need = std::max(o.min_segments, 1u);
    const anatomy::mimic::HairTexture tex = anatomy::mimic::hair_texture(hair);
    float longest = 0;
    for (std::size_t c = 0; c < locks.locks(); ++c) {
        float len = 0;
        for (std::uint32_t k = locks.first[c] + 1; k < locks.first[c + 1]; ++k) len += math::length(locks.points[k] - locks.points[k - 1]);
        longest = std::max(longest, len);
        need = std::max(need, locks.first[c + 1] - locks.first[c] - 1); // never coarser than the lock itself
    }
    if (tex.curl > 0 && tex.wave_mm > 0) {
        const float turns = longest / (tex.wave_mm * mm);
        need = std::max(need, static_cast<std::uint32_t>(std::ceil(turns * std::clamp(o.points_per_turn, 3.0f, 12.0f))));
    }
    st.segments = std::clamp(need, 1u, kMaxGuideSegments);
    st.root_width = std::max(o.root_width_mm, 0.005f) * 1e-3f;
    st.tip_width = st.root_width * 0.3f;
    st.max_strands = static_cast<std::uint32_t>(std::clamp(double(o.strands_per_cm2) * cm2, 1.0, double(std::max(o.max_strands, 1u))));
    st.density = static_cast<float>(st.max_strands / std::max(cm2, 1e-3)) * 4.0f; // the cap decides
    // A strand curl (afro textures) was sized for the style length; keep its points per turn.
    if (st.curl_radius > 0) {
        st.length = std::max(longest, 0.01f);
        apply_curl(st, CurlType::VI);
    }
    // ADR-2660: the lock spines were collided for cards, whose width stands them off the head; a
    // fifth of them dip a few millimetres under the skin between root and tie, and strands spread
    // on them disappear into the scalp (bare temples and sides). Lift every spine point but the root
    // to at least kClearance over the head skin, along the field's gradient.
    {
        FieldSettings fs;
        fs.resolution = 112; // about 2.5 mm cells over a head and its hair's reach
        const DistanceField field = build_distance_field(sel_v.sel.surface, fs);
        constexpr float kClearance = 0.0015f;
        if (!field.empty())
            for (std::size_t c = 0; c < locks.locks(); ++c)
                for (std::uint32_t k = locks.first[c] + 1; k < locks.first[c + 1]; ++k) {
                    Vec3& p = locks.points[k];
                    for (int it = 0; it < 3; ++it) {
                        Vec3 grad;
                        const float d = field.sample(p, &grad);
                        if (d >= kClearance || math::length(grad) < 1e-6f) break;
                        p = p + math::normalize(grad) * (kClearance - d);
                    }
                }
    }
    Surface& grow_on = sel_v.sel.surface;
    grow_on.mask = sel_v.mask;
    CurveSet curves{locks.points, locks.first, locks.normals, locks.width};
    curves.fill = true;
    auto layer = layer_from_curves(grow_on, curves, st, o.seed, "scalp");
    grow_on.mask.clear(); // the binding surface grows nothing itself
    if (!layer) return layer.error();
    MimicGroom out;
    out.groom.name = "mimic_hair";
    out.groom.layers.push_back(std::move(layer).value());
    out.scalp = std::move(sel_v.sel);
    out.locks = locks.locks();
    out.scalp_area_cm2 = static_cast<float>(cm2);
    return out;
}

Result<MimicLookGroom> mimic_look_groom(const anatomy::mimic::Design& design, const anatomy::mimic::Look& look, std::string_view name,
                                        const MimicGroomOptions& options, bool textures) {
    namespace mimic = anatomy::mimic;
    const bool haircut = !look.haircut.empty(); // ADR-2671: a procedural haircut instead of the card style's locks
    if (look.hair_style == mimic::HairStyle::None && !haircut)
        return make_error(ErrorCode::InvalidArgument, "the look has no hairstyle to grow as strands");
    std::optional<Hairstyle> cut;
    if (haircut) {
        auto preset = hairstyle_preset(look.haircut);
        if (!preset) return preset.error();
        cut = std::move(preset).value();
    }
    mimic::Look bald = look;
    bald.hair_style = mimic::HairStyle::None;
    MimicLookGroom out;
    out.body = mimic::generate(design, bald, false);
    const mimic::HairOptions hair = mimic::look_hair_options(out.body, look);
    MimicGroomOptions o = options;
    if (o.seed == MimicGroomOptions{}.seed) o.seed = look.hair_seed;
    auto grown = [&]() -> Result<MimicGroom> {
        if (!cut) return mimic_groom(out.body, hair, o);
        HairstyleOptions ho;
        ho.strands = o;
        auto g = grow_hairstyle(out.body, *cut, hair, ho);
        if (!g) return g;
        // The look's hair colour, graded and dyed as the card and lock hair are (hair.roots,
        // hair.tips, hair.grey, the ombre), so switching cards to a haircut keeps the colour.
        const Style shade = mimic_hair_style(hair, 1.0f);
        for (Layer& layer : g.value().groom.layers) {
            layer.style.root_color = shade.root_color, layer.style.tip_color = shade.tip_color;
            layer.style.color_variation = shade.color_variation;
        }
        return g;
    }();
    if (!grown) return grown.error();
    out.groom = std::move(grown.value().groom);
    out.groom.name = name.empty() ? std::string("hair") : std::string(name);
    out.locks = grown.value().locks;
    if (textures && look.texture_size > 0) {
        // The same design and template: the haired body's skin UVs are the bald one's, so its
        // baked maps (scalp tone included) move over part by part.
        const anatomy::Body haired = mimic::generate(design, look, true);
        out.body.textures.clear();
        std::vector<int> remap(haired.textures.size(), -1);
        const auto take = [&](int t) {
            if (t < 0 || std::size_t(t) >= haired.textures.size()) return -1;
            if (remap[std::size_t(t)] < 0) {
                remap[std::size_t(t)] = int(out.body.textures.size());
                out.body.textures.push_back(haired.textures[std::size_t(t)]);
            }
            return remap[std::size_t(t)];
        };
        for (anatomy::BodyPart& part : out.body.parts)
            for (const anatomy::BodyPart& from : haired.parts)
                if (from.name == part.name) {
                    part.base_color = from.base_color, part.roughness = from.roughness, part.metallic = from.metallic;
                    part.base_color_texture = take(from.base_color_texture);
                    part.normal_texture = take(from.normal_texture);
                    part.orm_texture = take(from.orm_texture);
                    part.alpha_cutoff = from.alpha_cutoff;
                    break;
                }
        out.body.wrinkles = {};
        if (haired.wrinkles.ok()) {
            for (int k = 0; k < 3; ++k) out.body.wrinkles.normal[k] = take(haired.wrinkles.normal[k]), out.body.wrinkles.color[k] = take(haired.wrinkles.color[k]);
            for (std::size_t k = 0; k < out.body.wrinkles.mask.size(); ++k) out.body.wrinkles.mask[k] = take(haired.wrinkles.mask[k]);
        }
    }
    return out;
}

} // namespace gamut::groom
