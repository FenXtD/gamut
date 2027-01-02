// SPDX-License-Identifier: Apache-2.0
// Sectioned hairstyles (ADR-2674): see hairstyle_ropes.hpp.
#include "hairstyle_ropes.hpp"

#include "gamut/groom/structure.hpp"

#include <algorithm>
#include <cmath>
#include <span>

namespace gamut::groom::detail {

using math::Vec3;

namespace {

float arc(std::span<const Vec3> c) {
    float l = 0;
    for (std::size_t i = 1; i < c.size(); ++i) l += math::length(c[i] - c[i - 1]);
    return l;
}

Vec3 unit(Vec3 v, Vec3 fallback) {
    const float l = math::length(v);
    return l > 1e-8f ? v * (1.0f / l) : fallback;
}

} // namespace

RopeCurves build_ropes(RopeKind kind, const RopeHead& rh, const std::vector<Rope>& ropes, float rope, float pitch, float frizz,
                       std::uint32_t seed) {
    HeadFrame head;
    head.head = {rh.centre, rh.radius};
    head.up = rh.up, head.forward = rh.forward;
    head.clearance = 0.0015f;
    head.skin = rh.skin;
    CurveBuffer all;
    float longest = 0;
    if (kind == RopeKind::Locs) {
        std::vector<std::vector<Vec3>> cores;
        std::vector<Vec3> roots, normals;
        for (const Rope& r : ropes) {
            if (r.path.size() < 2) continue;
            cores.push_back(r.path);
            roots.push_back(r.path.front());
            normals.push_back(r.normal);
            longest = std::max(longest, arc(r.path));
        }
        LocSpec l;
        l.head = head;
        l.roots = roots;
        l.normals = normals;
        l.cores = cores;
        l.rope_radius = rope;
        l.coil_pitch = pitch;
        l.fibres = 8;
        l.frizz = frizz * 4.0f;
        l.samples = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(longest / 0.003f), 16, 160);
        l.seed = seed;
        all = locs(l);
    } else {
        const bool rows = kind == RopeKind::Cornrows;
        for (const Rope& r : ropes) {
            BraidSpec b;
            b.head = head;
            float on_head = 0;
            if (rows) {
                // Laid on the scalp a little over a bundle high, then on down past the nape.
                // Over the crown in the row's own side plane, not the short way down the face: via
                // the top of the head at the row's mean side offset.
                const Vec3 left = unit(math::cross(rh.up, rh.forward), {1, 0, 0});
                const float side = std::clamp(math::dot(unit(r.from - rh.centre, rh.up) + unit(r.to - rh.centre, rh.up), left) * 0.5f, -0.9f, 0.9f);
                const Vec3 top = unit(left * side + rh.up * std::sqrt(1.0f - side * side) - rh.forward * 0.1f, rh.up);
                b.spine = head_path(head, r.from - rh.centre, top, rope * 0.7f, 24);
                const std::vector<Vec3> down = head_path(head, top, r.to - rh.centre, rope * 0.7f, 24);
                b.spine.insert(b.spine.end(), down.begin() + 1, down.end());
                on_head = arc(b.spine);
                b.spine.insert(b.spine.end(), r.path.begin() + (r.path.empty() ? 0 : 1), r.path.end());
                b.out = unit(r.from - rh.centre, rh.up);
                b.dutch = true; // cornrows are underhand plaits: they stand proud of the scalp
                b.end_width = 0.7f;
                b.fibres = 20;
                b.catchment = r.catchment;
                b.tail = 0.02f;
                b.tail_spread = 1.4f;
            } else {
                if (r.path.size() < 2) continue;
                b.spine = r.path;
                b.out = r.normal;
                b.end_width = 0.8f;
                b.fibres = 6;
                // Sealed ends, and the section's hair gathered in over the first centimetre, each
                // fibre rooted on the scalp across the section (BraidSpec feed).
                b.tail = 0;
                b.catchment = r.catchment;
            }
            if (b.spine.size() < 2) continue;
            const float total = arc(b.spine);
            longest = std::max(longest, total);
            // Cornrows are fed along the part laid on the scalp, as a braider picks up each row's hair.
            b.feed = rows ? std::clamp(on_head / std::max(total, 1e-4f) * 0.9f, 0.0f, 0.9f) : std::clamp(0.012f / std::max(total, 1e-4f), 0.005f, 0.1f);
            // Sized so the plait's cross-section is about the rope radius: bundles of a third of it
            // crossing at a little over half of it, packed against each other.
            b.width = rope * 0.55f;
            b.strand_radius = rope * 0.32f;
            b.tightness = 1.0f;
            b.pitch = pitch;
            b.frizz = frizz * 2.0f;
            b.samples_per_cycle = 8;
            b.seed = r.seed;
            all.append(braid(b));
        }
    }
    // Hair grows from the scalp: a fibre that starts off the skin (a plait's bundle at the spine's
    // start) gets a root on the skin below it first. Otherwise the layer would snap its root onto
    // the skin and drag the fibre's first centimetres under it.
    const auto onto_skin = [&](Vec3 p) {
        for (int it = 0; it < 8 && rh.skin; ++it) {
            const float d = rh.skin(p);
            if (std::abs(d) < 5e-5f) break;
            const float e = 0.002f;
            const Vec3 g{rh.skin(p + Vec3{e, 0, 0}) - rh.skin(p - Vec3{e, 0, 0}), rh.skin(p + Vec3{0, e, 0}) - rh.skin(p - Vec3{0, e, 0}),
                         rh.skin(p + Vec3{0, 0, e}) - rh.skin(p - Vec3{0, 0, e})};
            p = p - unit(g, unit(p - rh.centre, rh.up)) * d;
        }
        return p;
    };
    RopeCurves out;
    out.first = {0};
    out.normals = std::move(all.normals);
    out.widths = std::move(all.widths);
    out.ties = std::move(all.ties);
    out.leaders = std::move(all.leaders);
    out.longest = longest;
    for (std::size_t c = 0; c + 1 < all.first.size(); ++c) {
        const std::span<const Vec3> curve = all.curve(c);
        if (!curve.empty() && rh.skin && rh.skin(curve[0]) > 0.0005f) {
            const Vec3 root = onto_skin(curve[0]);
            if (std::abs(rh.skin(root)) < 0.0005f) {
                // The held part keeps its length: the tie is an arc fraction.
                const float before = arc(curve), extra = math::length(curve[0] - root);
                if (c < out.ties.size() && before > 0) out.ties[c] = (out.ties[c] * before + extra) / (before + extra);
                out.points.push_back(root);
            }
        }
        out.points.insert(out.points.end(), curve.begin(), curve.end());
        out.first.push_back(static_cast<std::uint32_t>(out.points.size()));
    }
    return out;
}

} // namespace gamut::groom::detail
