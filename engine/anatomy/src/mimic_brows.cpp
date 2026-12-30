// SPDX-License-Identifier: Apache-2.0
// MIMIC eyebrows as hair strands (ADR-0616). Each brow is a fixed pseudo-random layout of hairs
// over the same arc the skin painter uses for its brow under-tone (medial head 17 mm inside the
// eye centre to a tail 24 mm outside, thick medially). Each hair is planted on the skin found by a
// ray from the front, leaves the skin at a shallow angle and lies along the classic growth
// pattern: the medial head points up, the body sweeps laterally with upper-edge hairs angled down
// and lower-edge hairs angled up (they meet along the brow's spine), and the tail points
// laterally down. Hairs are tapered three-segment ribbons (double-sided). In expressions every
// hair moves with its root's skin triangle (barycentric blend of the skin deltas).
#include "lashes_internal.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gamut::anatomy::detail {
namespace {

using math::Vec3;

constexpr int kPerBrow = 650;
constexpr int kSeg = 3;
constexpr int kHairVerts = 2 * (kSeg + 1);

float frand(std::uint32_t& s) {
    s = s * 1664525u + 1013904223u;
    return float(s >> 8) / float(1u << 24);
}
Vec3 unit_or(Vec3 v, Vec3 fb) {
    const float l = math::length(v);
    return l > 1e-9f ? v * (1.0f / l) : fb;
}

struct Hair {
    float xl, yl;   // root in eye-local mm (lateral, up)
    float angle;    // growth direction in the skin plane, radians from lateral toward up
    float length;   // mm
    float lift;     // off-skin angle (rad)
    float curl;     // turn back toward the skin over the length (rad)
    float width;    // root width, mm
};

// One brow's hairs for a groom. The stream is fixed per side, so a lower density keeps a prefix
// of the same hairs. ADR-1513: the two sides draw different streams (mirror-identical brows read
// as copied), the density along the brow wanders a little (thinner patches, a fuller stretch),
// about 3 % of hairs are short strays up to 1.5 mm outside the band, mostly below it, and about 6 % grow off the local
// direction by up to 15 degrees, as real brows do.
std::vector<Hair> layout(const BrowShape& shape, int side) {
    const BrowShape b = shape.clamped();
    const int count = std::max(1, int(std::lround(float(kPerBrow) * b.density)));
    std::vector<Hair> v;
    std::uint32_t s = side == 0 ? 0xB40Au : 0x6E1Fu;
    // Two slow waves of density along the brow, phased per side.
    std::uint32_t ps = s ^ 0xD3A9u;
    const float p1 = 6.2831853f * frand(ps), p2 = 6.2831853f * frand(ps);
    const auto spine = [&](float t) { return brow_spine(t, b); };
    const auto half_thick = [&](float t) { return brow_half_thickness(t, b); };
    const float head = brow_head_mm(b), tail = brow_tail_mm(b);
    while (int(v.size()) < count) {
        // Denser in the body, sparse at the head and tail; thinner edges.
        const float t = frand(s);
        const float across = 2.0f * frand(s) - 1.0f; // -1 lower edge .. +1 upper edge
        const float patchy = 1.0f + 0.16f * std::sin(6.2831853f * 2.3f * t + p1) + 0.10f * std::sin(6.2831853f * 5.1f * t + p2);
        const float keep = (0.55f + 0.45f * std::sin(3.14159f * std::pow(t, 0.7f))) * (1.0f - 0.55f * across * across) * patchy;
        if (frand(s) > keep) continue;
        Hair h{};
        h.xl = head + (tail - head) * t + 0.6f * (frand(s) - 0.5f);
        // Strays root up to 1.5 mm outside the band, mostly below it toward the lid.
        const bool stray = frand(s) < 0.03f;
        const float out = stray ? (1.0f + (0.3f + 1.2f * frand(s)) / std::max(half_thick(t), 0.5f)) * (frand(s) < 0.8f ? -1.0f : 1.0f) : across;
        h.yl = spine(t) + out * half_thick(t) * 0.95f;
        const float deg = 3.14159f / 180.0f;
        float a;
        if (t < 0.12f)
            a = (75.0f - 220.0f * t - 10.0f * across) * deg; // head: up, fanning
        else if (t < 0.75f)
            a = (20.0f - 8.0f * (t - 0.12f) / 0.63f - 22.0f * across) * deg; // body: herringbone
        else
            a = (-8.0f - 30.0f * (t - 0.75f) - 10.0f * across) * deg; // tail: lateral, down
        h.angle = a + 0.18f * (frand(s) - 0.5f);
        if (frand(s) < 0.06f) h.angle += 0.52f * (frand(s) - 0.5f); // a hair growing its own way
        const float base_len = t < 0.12f ? 4.2f : (t < 0.75f ? 7.5f : 6.0f);
        h.length = base_len * b.length * (0.75f + 0.5f * frand(s)) * (1.0f - 0.25f * std::abs(across)) * (stray ? 0.45f : 1.0f);
        h.lift = (t < 0.12f ? 7.0f + 6.0f * frand(s) : 9.0f + 8.0f * frand(s)) * deg;
        h.curl = 0.30f + 0.15f * frand(s);
        h.width = 0.13f; // ADR-1586: coarse brow hair (0.09 left sub-pixel speckle at portrait distance)
        v.push_back(h);
    }
    return v;
}

struct Root {
    std::uint32_t tri;       // skin triangle (index into body.indices / 3)
    float b0, b1, b2;        // barycentrics
};

struct Brows {
    Vec3 eye[2];
    float mm{0.001f};
    std::array<std::vector<Root>, 2> roots;
    bool ok{false};
};

// Ray (origin o, direction -z) against triangle; returns t or <0.
float ray_down_z(Vec3 o, Vec3 a, Vec3 b, Vec3 c, float& u, float& v) {
    const Vec3 d{0, 0, -1};
    const Vec3 e1 = b - a, e2 = c - a;
    const Vec3 pv = math::cross(d, e2);
    const float det = math::dot(e1, pv);
    if (std::fabs(det) < 1e-14f) return -1;
    const float inv = 1.0f / det;
    const Vec3 tv = o - a;
    u = math::dot(tv, pv) * inv;
    if (u < 0 || u > 1) return -1;
    const Vec3 qv = math::cross(tv, e1);
    v = math::dot(d, qv) * inv;
    if (v < 0 || u + v > 1) return -1;
    return math::dot(e2, qv) * inv;
}

using SideHairs = std::array<std::vector<Hair>, 2>;
// Each brow's hairs (ADR-1365: the two sides can differ by body.brow_side).
SideHairs layouts(const Body& body) {
    return {layout(brow_for_side(body.brows, body.brow_side, 0), 0), layout(brow_for_side(body.brows, body.brow_side, 1), 1)};
}

Brows place(const Body& body, const SideHairs& side_hairs) {
    Brows B;
    const BodyPart* sclera = nullptr;
    for (const BodyPart& p : body.parts)
        if (p.name == "eye_sclera") sclera = &p;
    if (!sclera || body.parts.empty()) return B;
    Vec3 sum[2]{};
    int n[2]{};
    for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
        const Vec3 p = body.positions[body.indices[sclera->first_index + i]];
        const int k = p.x >= 0 ? 0 : 1;
        sum[k] = sum[k] + p, ++n[k];
    }
    if (!n[0] || !n[1]) return B;
    B.eye[0] = sum[0] / float(n[0]);
    B.eye[1] = sum[1] / float(n[1]);
    B.mm = std::abs(B.eye[0].x - B.eye[1].x) / 63.0f;
    const float mm = B.mm;
    const BodyPart& skin = body.parts[0];
    // Candidate skin triangles in each brow box, binned on a 2 mm grid in (x, y).
    constexpr int G = 32;
    const float cell = 2.0f * mm;
    for (int side = 0; side < 2; ++side) {
        const float sg = side == 0 ? 1.0f : -1.0f;
        const Vec3 e = B.eye[std::size_t(side)];
        const std::vector<Hair>& hairs = side_hairs[std::size_t(side)];
        const float x0 = std::min(e.x + sg * -24.0f * mm, e.x + sg * 32.0f * mm), y0 = e.y + 4.0f * mm;
        std::vector<std::vector<std::uint32_t>> grid(std::size_t(G * G));
        for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
            const Vec3 a = body.positions[body.indices[skin.first_index + t]], b = body.positions[body.indices[skin.first_index + t + 1]],
                       c = body.positions[body.indices[skin.first_index + t + 2]];
            if (math::cross(b - a, c - a).z <= 0) continue; // front-facing only
            const float lx = std::min({a.x, b.x, c.x}), hx = std::max({a.x, b.x, c.x}), ly = std::min({a.y, b.y, c.y}), hy = std::max({a.y, b.y, c.y});
            const int i0 = int(std::floor((lx - x0) / cell)), i1 = int(std::floor((hx - x0) / cell));
            const int j0 = int(std::floor((ly - y0) / cell)), j1 = int(std::floor((hy - y0) / cell));
            if (i1 < 0 || j1 < 0 || i0 >= G || j0 >= G) continue;
            if (std::min({a.z, b.z, c.z}) < e.z - 30.0f * mm) continue; // not the back of the head
            for (int j = std::max(0, j0); j <= std::min(G - 1, j1); ++j)
                for (int i = std::max(0, i0); i <= std::min(G - 1, i1); ++i) grid[std::size_t(j * G + i)].push_back((skin.first_index + t) / 3);
        }
        for (const Hair& h : hairs) {
            const Vec3 o{e.x + sg * h.xl * mm, e.y + h.yl * mm, e.z + 80.0f * mm};
            const int i = int(std::floor((o.x - x0) / cell)), j = int(std::floor((o.y - y0) / cell));
            Root best{~0u, 0, 0, 0};
            float best_t = std::numeric_limits<float>::max();
            if (i >= 0 && j >= 0 && i < G && j < G)
                for (const std::uint32_t tri : grid[std::size_t(j * G + i)]) {
                    float u = 0, v = 0;
                    const float tt = ray_down_z(o, body.positions[body.indices[3 * tri]], body.positions[body.indices[3 * tri + 1]],
                                                body.positions[body.indices[3 * tri + 2]], u, v);
                    if (tt > 0 && tt < best_t) best_t = tt, best = {tri, 1 - u - v, u, v};
                }
            if (best.tri == ~0u) return B; // the brow box is not on this mesh
            B.roots[std::size_t(side)].push_back(best);
        }
    }
    B.ok = true;
    return B;
}

// Grows one hair (kHairVerts positions + normals) from its root on positions `P`.
void grow(const Body& body, const std::vector<Vec3>& P, const Brows& B, int side, const Hair& h, const Root& r, Vec3* pos, Vec3* nrm) {
    const std::uint32_t ia = body.indices[3 * r.tri], ib = body.indices[3 * r.tri + 1], ic = body.indices[3 * r.tri + 2];
    const Vec3 a = P[ia], b = P[ib], c = P[ic];
    const Vec3 n = unit_or(math::cross(b - a, c - a), Vec3{0, 0, 1});
    const float mm = B.mm, sg = side == 0 ? 1.0f : -1.0f;
    const Vec3 root = a * r.b0 + b * r.b1 + c * r.b2 - n * (0.05f * mm);
    // Growth direction in the skin plane from (lateral, up) at the hair's angle.
    const Vec3 lat{sg, 0, 0}, up{0, 1, 0};
    Vec3 g = lat * std::cos(h.angle) + up * std::sin(h.angle);
    g = unit_or(g - n * math::dot(g, n), up);
    const Vec3 across = unit_or(math::cross(n, g), lat);
    const float seg = h.length * mm / float(kSeg);
    Vec3 q = root;
    for (int k = 0; k <= kSeg; ++k) {
        const float sk = float(k) / float(kSeg);
        const float ang = h.lift - h.curl * sk; // leaves the skin, then lays back down
        const Vec3 d = g * std::cos(ang) + n * std::sin(ang);
        const float w = h.width * mm * (1.0f - 0.8f * sk) * 0.5f;
        Vec3 hn = unit_or(math::cross(across, d) * -1.0f, n);
        if (math::dot(hn, n) < 0) hn = hn * -1.0f;
        pos[2 * k] = q - across * w;
        pos[2 * k + 1] = q + across * w;
        nrm[2 * k] = nrm[2 * k + 1] = hn;
        if (k < kSeg) {
            const float am = h.lift - h.curl * (sk + 0.5f / float(kSeg));
            q = q + (g * std::cos(am) + n * std::sin(am)) * seg;
        }
    }
}

} // namespace

} // namespace gamut::anatomy::detail

namespace gamut::anatomy {
BrowShape BrowShape::clamped() const noexcept {
    const auto c = [](float v, float lo, float hi, float def) {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : def;
    };
    return {c(density, 0.2f, 1.6f, 1.0f), c(thickness, 0.5f, 1.4f, 1.0f), c(arch, -1.0f, 1.0f, 0.0f),
            c(length, 0.6f, 1.5f, 1.0f), c(height, -1.0f, 1.0f, 0.0f), c(tail, -1.0f, 1.0f, 0.0f),
            c(inner, -1.0f, 1.0f, 0.0f),  c(outer, -1.0f, 1.0f, 0.0f)};
}
BrowSide BrowSide::clamped() const noexcept {
    const auto c = [](float v, float lim) { return std::isfinite(v) ? std::clamp(v, -lim, lim) : 0.0f; };
    return {c(thickness, 0.2f), c(arch, 0.5f), c(height, 0.5f), c(tail, 0.5f), c(inner, 0.5f), c(outer, 0.5f)};
}
BrowShape brow_for_side(const BrowShape& shape, const BrowSide& sides, int side) noexcept {
    const BrowSide d = sides.clamped();
    const float sg = side == 0 ? 1.0f : -1.0f;
    BrowShape b = shape.clamped();
    b.thickness += sg * d.thickness, b.arch += sg * d.arch, b.height += sg * d.height;
    b.tail += sg * d.tail, b.inner += sg * d.inner, b.outer += sg * d.outer;
    return b.clamped();
}
} // namespace gamut::anatomy

namespace gamut::anatomy::detail {

// The ADR-0616 arc (medial head 17 mm inside the eye centre to a tail 24 mm outside): the arch
// scales the rise (4 mm by default, 1 .. 7 mm), the thickness scales the half-height. ADR-0690:
// height moves the whole arc (+-5 mm) and tail tilts it about the head (+-3 mm at the tail).
float brow_spine(float t, const BrowShape& shape) {
    const BrowShape b = shape.clamped();
    const float rise = 4.0f * (1.0f + 0.75f * b.arch);
    return 15.0f + 5.0f * b.height + rise * std::sin(3.14159f * std::pow(t, 0.8f)) - (2.0f + 3.0f * b.tail) * t;
}
float brow_half_thickness(float t, const BrowShape& shape) {
    return (4.5f + (1.6f - 4.5f) * t) * shape.clamped().thickness;
}
// ADR-1365: the head sits at -17 mm (inner moves it 4 mm toward the nose at +1), the tail at
// +24 mm (outer lengthens it by 6 mm at +1).
float brow_head_mm(const BrowShape& shape) { return -17.0f - 4.0f * shape.clamped().inner; }
float brow_tail_mm(const BrowShape& shape) { return 24.0f + 6.0f * shape.clamped().outer; }

void mimic_add_brows(Body& body) {
    const SideHairs hairs = layouts(body);
    const Brows B = place(body, hairs);
    if (!B.ok) return;
    std::vector<std::uint32_t> idx;
    const std::vector<Vec3> P = body.positions;
    Vec3 pos[kHairVerts], nrm[kHairVerts];
    for (int side = 0; side < 2; ++side)
        for (std::size_t i = 0; i < hairs[std::size_t(side)].size(); ++i) {
            const Root& r = B.roots[std::size_t(side)][i];
            grow(body, P, B, side, hairs[std::size_t(side)][i], r, pos, nrm);
            // Skin binding: the root triangle's vertex with the largest barycentric.
            const std::uint32_t from = body.indices[3 * r.tri + (r.b0 >= r.b1 && r.b0 >= r.b2 ? 0u : (r.b1 >= r.b2 ? 1u : 2u))];
            const std::uint32_t v0 = std::uint32_t(body.positions.size());
            for (int k = 0; k < kHairVerts; ++k) {
                body.positions.push_back(pos[k]);
                body.normals.push_back(nrm[k]);
                body.uvs.push_back({float(k / 2) / float(kSeg), float(k % 2)});
                body.skin_joints.push_back(body.skin_joints[from]);
                body.skin_weights.push_back(body.skin_weights[from]);
            }
            for (std::uint32_t k = 0; k < std::uint32_t(kSeg); ++k) {
                const std::uint32_t a0 = v0 + 2 * k, a1 = a0 + 1, b0 = a0 + 2, b1 = a0 + 3;
                const Vec3 g = math::cross(body.positions[a1] - body.positions[a0], body.positions[b0] - body.positions[a0]);
                if (math::dot(g, body.normals[a0]) >= 0) idx.insert(idx.end(), {a0, a1, b0, a1, b1, b0});
                else idx.insert(idx.end(), {a0, b0, a1, a1, b0, b1});
            }
        }
    BodyPart part;
    part.name = "eye_brows";
    part.first_index = std::uint32_t(body.indices.size());
    part.index_count = std::uint32_t(idx.size());
    part.base_color = {0.09f, 0.06f, 0.045f, 1};
    part.roughness = 0.68f; // ADR-1586: brow hair is fine and matte (0.5 caught a blue-grey sky sheen)
    part.double_sided = true;
    body.indices.insert(body.indices.end(), idx.begin(), idx.end());
    body.parts.push_back(std::move(part));
}

void mimic_brow_expressions(const Body& body, std::vector<Expression>& out) {
    const BodyPart* part = nullptr;
    for (const BodyPart& p : body.parts)
        if (p.name == "eye_brows") part = &p;
    if (!part || !part->index_count) return;
    std::uint32_t v0 = std::numeric_limits<std::uint32_t>::max();
    for (std::uint32_t i = 0; i < part->index_count; ++i) v0 = std::min(v0, body.indices[part->first_index + i]);
    const SideHairs hairs = layouts(body);
    const Brows B = place(body, hairs);
    if (!B.ok) return;
    // The skin vertices any root triangle uses.
    std::vector<std::uint32_t> used;
    for (int side = 0; side < 2; ++side)
        for (const Root& r : B.roots[std::size_t(side)])
            for (int k = 0; k < 3; ++k) used.push_back(body.indices[3 * r.tri + std::uint32_t(k)]);
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    std::vector<Vec3> P = body.positions;
    Vec3 pos[kHairVerts], nrm[kHairVerts];
    for (Expression& x : out) {
        bool any = false;
        for (const std::uint32_t v : used) {
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            if (it != x.indices.end() && *it == v) {
                P[v] = body.positions[v] + x.position_deltas[std::size_t(it - x.indices.begin())];
                any = true;
            }
        }
        if (any) {
            std::uint32_t v = v0;
            for (int side = 0; side < 2; ++side)
                for (std::size_t i = 0; i < hairs[std::size_t(side)].size(); ++i) {
                    grow(body, P, B, side, hairs[std::size_t(side)][i], B.roots[std::size_t(side)][i], pos, nrm);
                    for (int k = 0; k < kHairVerts; ++k, ++v) {
                        const Vec3 d = pos[k] - body.positions[v];
                        if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-7f) continue;
                        x.indices.push_back(v);
                        x.position_deltas.push_back(d);
                        if (!x.normal_deltas.empty()) x.normal_deltas.push_back(nrm[k] - body.normals[v]);
                    }
                }
        }
        for (const std::uint32_t u : used) P[u] = body.positions[u];
    }
}

} // namespace gamut::anatomy::detail
