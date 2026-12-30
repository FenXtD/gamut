// SPDX-License-Identifier: Apache-2.0
// MIMIC tear line and caruncle (ADR-0615). The tear line is a thin wet strip around each lid
// margin: it starts just inside the margin and is laid onto the eye a millimetre into the
// opening, hiding the dark seam where lid meets eye and catching the specular line real eyes show
// there (MetaHuman ships an equivalent "tearline" mesh; this one is generated from the rim). It is
// regrown from the moved rim in every expression, like the lashes. The caruncle is a small pink
// mound on the eye surface in the inner corner, bound to the head (it does not follow the gaze).
// Both are open sheets (double-sided) and are kept outside the eye for every sampled gaze.
#include "lashes_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace gamut::anatomy::detail {
namespace {

using math::Vec3;

constexpr int kAcross = 3;                  // tear-line vertices across the strip
constexpr int kRings = 4, kSectors = 12;    // caruncle dome
constexpr int kCaruncleVerts = 1 + kRings * kSectors;

Vec3 unit_or(Vec3 v, Vec3 fallback) {
    const float l = math::length(v);
    return l > 1e-9f ? v * (1.0f / l) : fallback;
}

std::vector<Vec3> rim_positions(const Body& body, const std::vector<std::uint32_t>& rim) {
    std::vector<Vec3> v(rim.size());
    for (std::size_t i = 0; i < rim.size(); ++i) v[i] = body.positions[rim[i]];
    return v;
}

// Lays `p` onto the eye: pulls it just inside the sclera sphere, then lets the gaze-aware clear
// push it back out to the surface + gap.
Vec3 onto_eye(const LashRig& rig, int side, Vec3 p, float gap) {
    const Vec3 c = rig.centre[std::size_t(side)];
    Vec3 q = c + unit_or(p - c, Vec3{0, 0, 1}) * (rig.radius[std::size_t(side)] * 0.97f);
    if (rig.clear[std::size_t(side)]) rig.clear[std::size_t(side)](q, gap);
    return q;
}

// Tear-line strip for one eye from rim positions `rp`: kAcross vertices per rim vertex, in rim order.
void tear_strip(const LashRig& rig, int side, const std::vector<Vec3>& rp, std::vector<Vec3>& pos, std::vector<Vec3>& nrm) {
    const std::size_t n = rp.size();
    const Vec3 c = rig.centre[std::size_t(side)];
    const float s = rig.radius[std::size_t(side)] / 0.012f;
    Vec3 mid{0, 0, 0};
    for (const Vec3& p : rp) mid = mid + p;
    mid = mid * (1.0f / float(std::max<std::size_t>(1, n)));
    pos.assign(n * kAcross, Vec3{});
    nrm.assign(n * kAcross, Vec3{});
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 p = rp[i];
        const Vec3 rad = unit_or(p - c, Vec3{0, 0, 1});
        Vec3 o = mid - p;
        o = unit_or(o - rad * math::dot(o, rad), Vec3{0, 1, 0});
        pos[i * kAcross + 0] = p + o * (0.10f * 0.001f * s) - rad * (0.05f * 0.001f * s);
        pos[i * kAcross + 1] = onto_eye(rig, side, p + o * (0.55f * 0.001f * s), 0.00008f * s);
        pos[i * kAcross + 2] = onto_eye(rig, side, p + o * (1.05f * 0.001f * s), 0.00004f * s);
    }
    for (std::size_t i = 0; i < n; ++i)
        for (int k = 0; k < kAcross; ++k) {
            const Vec3 along = pos[((i + 1) % n) * kAcross + std::size_t(k)] - pos[((i + n - 1) % n) * kAcross + std::size_t(k)];
            const Vec3 across = pos[i * kAcross + std::size_t(std::min(k + 1, kAcross - 1))] - pos[i * kAcross + std::size_t(std::max(k - 1, 0))];
            const Vec3 rad = unit_or(pos[i * kAcross + std::size_t(k)] - c, Vec3{0, 0, 1});
            Vec3 nn = unit_or(math::cross(along, across), rad);
            if (math::dot(nn, rad) < 0) nn = nn * -1.0f;
            nrm[i * kAcross + std::size_t(k)] = nn;
        }
}

// Eye occlusion (ADR-0618) for one eye: kOccAcross vertices per rim vertex, from just under the
// lid margin onto the eye, wider under the upper lid (the lid and lashes shade it most).
constexpr int kOccAcross = 4;
void occlusion_strip(const LashRig& rig, int side, const std::vector<Vec3>& rp, std::vector<Vec3>& pos, std::vector<Vec3>& nrm) {
    const std::size_t n = rp.size();
    const Vec3 c = rig.centre[std::size_t(side)];
    const float s = rig.radius[std::size_t(side)] / 0.012f;
    Vec3 mid{0, 0, 0};
    float ylo = 1e9f, yhi = -1e9f, xlo = 1e9f, xhi = -1e9f;
    for (const Vec3& p : rp)
        mid = mid + p, ylo = std::min(ylo, p.y), yhi = std::max(yhi, p.y), xlo = std::min(xlo, p.x), xhi = std::max(xhi, p.x);
    mid = mid * (1.0f / float(std::max<std::size_t>(1, n)));
    const float half = std::max(0.5f * (yhi - ylo), 0.0005f * s), half_x = std::max(0.5f * (xhi - xlo), 0.0005f * s);
    const float mid_x = 0.5f * (xlo + xhi);
    // ADR-1532: a wider band (4.6 mm under the upper lid) so the lid, its thickness and the lashes
    // visibly shade the top of the eye, and wider again in the canthi, where the eye sits deepest.
    constexpr float kAt[kOccAcross] = {0.0f, 1.2f, 2.8f, 4.6f}; // mm from the margin (upper lid)
    pos.assign(n * kOccAcross, Vec3{});
    nrm.assign(n * kOccAcross, Vec3{});
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 p = rp[i];
        const Vec3 rad = unit_or(p - c, Vec3{0, 0, 1});
        Vec3 o = mid - p;
        o = unit_or(o - rad * math::dot(o, rad), Vec3{0, 1, 0});
        const float t = std::clamp(0.5f + 0.5f * (p.y - mid.y) / half, 0.0f, 1.0f);
        const float cx = std::clamp((std::abs(p.x - mid_x) / half_x - 0.6f) / 0.4f, 0.0f, 1.0f);
        const float wide = (0.5f + 0.5f * t * t * (3 - 2 * t)) * (1.0f + 0.45f * cx * cx * (3 - 2 * cx)); // lower lid half as wide
        pos[i * kOccAcross] = p + o * (0.05f * 0.001f * s) - rad * (0.10f * 0.001f * s);
        for (int k = 1; k < kOccAcross; ++k)
            // 0.12 mm clear of the eye (ADR-1532): the strip's chords cut under the corneal bulge
            // at 0.02 mm, so the cornea hid the shade wherever it lay over the iris.
            pos[i * kOccAcross + std::size_t(k)] = onto_eye(rig, side, p + o * (kAt[k] * wide * 0.001f * s), 0.00012f * s);
    }
    for (std::size_t i = 0; i < n; ++i)
        for (int k = 0; k < kOccAcross; ++k) {
            const Vec3 rad = unit_or(pos[i * kOccAcross + std::size_t(k)] - c, Vec3{0, 0, 1});
            nrm[i * kOccAcross + std::size_t(k)] = rad; // shading-neutral: faces out of the eye
        }
}

std::size_t medial_index(const std::vector<Vec3>& rp, int side) {
    std::size_t lo = 0, hi = 0;
    for (std::size_t i = 1; i < rp.size(); ++i) {
        if (rp[i].x < rp[lo].x) lo = i;
        if (rp[i].x > rp[hi].x) hi = i;
    }
    return side == 0 ? lo : hi; // side 0 is the +x eye: its medial canthus is the smaller x
}

const BodyPart* find_part(const Body& body, const char* name) {
    for (const BodyPart& p : body.parts)
        if (p.name == name) return &p;
    return nullptr;
}

std::uint32_t first_vertex(const Body& body, const BodyPart& part) {
    std::uint32_t v0 = std::numeric_limits<std::uint32_t>::max();
    for (std::uint32_t i = 0; i < part.index_count; ++i) v0 = std::min(v0, body.indices[part.first_index + i]);
    return v0;
}

void push_vertex(Body& body, Vec3 p, Vec3 n, std::array<float, 2> uv, std::uint32_t from) {
    body.positions.push_back(p);
    body.normals.push_back(n);
    body.uvs.push_back(uv);
    body.skin_joints.push_back(body.skin_joints[from]);
    body.skin_weights.push_back(body.skin_weights[from]);
}

// Appends triangle (a, b, c) wound so its face normal agrees with the stored normal at a.
void push_tri(const Body& body, std::vector<std::uint32_t>& idx, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    const Vec3 g = math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]);
    if (math::dot(g, body.normals[a]) >= 0) idx.insert(idx.end(), {a, b, c});
    else idx.insert(idx.end(), {a, c, b});
}

} // namespace

void mimic_add_eye_adnexa(Body& body, const LashRig& rig) {
    for (int side = 0; side < 2; ++side)
        if (rig.rim[std::size_t(side)].size() < 8 || !rig.clear[std::size_t(side)]) return;
    // Tear line.
    std::vector<std::uint32_t> idx;
    std::vector<Vec3> pos, nrm;
    for (int side = 0; side < 2; ++side) {
        const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
        const std::size_t n = rim.size();
        tear_strip(rig, side, rim_positions(body, rim), pos, nrm);
        const std::uint32_t v0 = std::uint32_t(body.positions.size());
        for (std::size_t i = 0; i < n; ++i)
            for (int k = 0; k < kAcross; ++k)
                push_vertex(body, pos[i * kAcross + std::size_t(k)], nrm[i * kAcross + std::size_t(k)],
                            {float(i) / float(n), float(k) / float(kAcross - 1)}, rim[i]);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t a = v0 + std::uint32_t(i * kAcross), b = v0 + std::uint32_t(((i + 1) % n) * kAcross);
            for (std::uint32_t k = 0; k + 1 < kAcross; ++k) {
                push_tri(body, idx, a + k, b + k, a + k + 1);
                push_tri(body, idx, b + k, b + k + 1, a + k + 1);
            }
        }
    }
    BodyPart tear;
    tear.name = "eye_tearline";
    tear.first_index = std::uint32_t(body.indices.size());
    tear.index_count = std::uint32_t(idx.size());
    tear.base_color = {0.80f, 0.62f, 0.60f, 0.07f};
    tear.roughness = 0.04f;
    tear.double_sided = true;
    body.indices.insert(body.indices.end(), idx.begin(), idx.end());
    body.parts.push_back(std::move(tear));

    // Caruncle: an elliptical dome on the eye just inside the inner corner.
    idx.clear();
    for (int side = 0; side < 2; ++side) {
        const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
        const std::vector<Vec3> rp = rim_positions(body, rim);
        const Vec3 c = rig.centre[std::size_t(side)];
        const float s = rig.radius[std::size_t(side)] / 0.012f;
        const std::size_t mi = medial_index(rp, side);
        Vec3 mid{0, 0, 0};
        for (const Vec3& p : rp) mid = mid + p;
        mid = mid * (1.0f / float(rp.size()));
        const Vec3 m = rp[mi];
        const Vec3 nrad = unit_or(m - c, Vec3{0, 0, 1});
        Vec3 a = mid - m;
        a = unit_or(a - nrad * math::dot(a, nrad), Vec3{1, 0, 0});
        const Vec3 b = unit_or(math::cross(nrad, a), Vec3{0, 1, 0});
        // Tucked into the canthus (ADR-1630): partly under the lids and low, so it reads as moist
        // tissue filling the corner rather than a bead sitting on the eye.
        const Vec3 centre = m + a * (0.95f * 0.001f * s);
        const float ra = 1.35f * 0.001f * s, rb = 0.85f * 0.001f * s, h = 0.32f * 0.001f * s;
        const std::uint32_t v0 = std::uint32_t(body.positions.size());
        std::vector<Vec3> cp;
        cp.reserve(kCaruncleVerts);
        const auto dome = [&](float rho, float th) {
            const Vec3 base = onto_eye(rig, side, centre + a * (rho * std::cos(th) * ra) + b * (rho * std::sin(th) * rb), 0.00004f * s);
            const Vec3 up = unit_or(base - c, nrad);
            // Lumpy rim (the caruncle is finely lobulated), fixed per sector.
            const float lump = 1.0f + 0.08f * std::sin(5.0f * th + 1.3f) * rho;
            return base + up * (h * std::pow(std::max(0.0f, 1.0f - rho * rho), 0.7f) * lump);
        };
        cp.push_back(dome(0, 0));
        for (int r = 1; r <= kRings; ++r)
            for (int k = 0; k < kSectors; ++k) cp.push_back(dome(float(r) / float(kRings), 6.2831853f * float(k) / float(kSectors)));
        for (std::size_t i = 0; i < cp.size(); ++i) {
            // Normal from the neighbours on the dome (radial + angular differences).
            Vec3 nn;
            if (i == 0) nn = nrad;
            else {
                const int r = int((i - 1) / kSectors) + 1, k = int((i - 1) % kSectors);
                const auto at = [&](int rr, int kk) {
                    if (rr <= 0) return cp[0];
                    return cp[std::size_t(1 + (std::min(rr, kRings) - 1) * kSectors + ((kk + kSectors) % kSectors))];
                };
                const Vec3 dr = at(r + 1, k) - at(r - 1, k), dk = at(r, k + 1) - at(r, k - 1);
                nn = unit_or(math::cross(dr, dk), nrad);
                if (math::dot(nn, unit_or(cp[i] - c, nrad)) < 0) nn = nn * -1.0f;
            }
            const float u = i == 0 ? 0.5f : 0.5f + 0.5f * std::cos(6.2831853f * float((i - 1) % kSectors) / float(kSectors));
            const float v = i == 0 ? 0.5f : 0.5f + 0.5f * std::sin(6.2831853f * float((i - 1) % kSectors) / float(kSectors));
            push_vertex(body, cp[i], nn, {u, v}, rim[mi]);
        }
        for (int k = 0; k < kSectors; ++k) {
            const std::uint32_t k1 = std::uint32_t((k + 1) % kSectors);
            push_tri(body, idx, v0, v0 + 1 + std::uint32_t(k), v0 + 1 + k1);
            for (int r = 1; r < kRings; ++r) {
                const std::uint32_t a0 = v0 + 1 + std::uint32_t((r - 1) * kSectors), a1 = a0 + kSectors;
                push_tri(body, idx, a0 + std::uint32_t(k), a1 + std::uint32_t(k), a0 + k1);
                push_tri(body, idx, a1 + std::uint32_t(k), a1 + k1, a0 + k1);
            }
        }
    }
    BodyPart car;
    car.name = "eye_caruncle";
    car.first_index = std::uint32_t(body.indices.size());
    car.index_count = std::uint32_t(idx.size());
    car.base_color = {0.58f, 0.27f, 0.26f, 1};
    car.roughness = 0.30f;
    car.double_sided = true;
    body.indices.insert(body.indices.end(), idx.begin(), idx.end());
    body.parts.push_back(std::move(car));

    // Eye occlusion (ADR-0618): three stacked translucent bands over one strip per eye, so the
    // shade fades from the lid margin onto the eye (the mesh has no vertex alpha).
    std::array<std::vector<std::uint32_t>, kOccAcross - 1> band;
    for (int side = 0; side < 2; ++side) {
        const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
        const std::size_t n = rim.size();
        occlusion_strip(rig, side, rim_positions(body, rim), pos, nrm);
        const std::uint32_t v0 = std::uint32_t(body.positions.size());
        for (std::size_t i = 0; i < n; ++i)
            for (int k = 0; k < kOccAcross; ++k)
                push_vertex(body, pos[i * kOccAcross + std::size_t(k)], nrm[i * kOccAcross + std::size_t(k)],
                            {float(i) / float(n), float(k) / float(kOccAcross - 1)}, rim[i]);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t a = v0 + std::uint32_t(i * kOccAcross), b = v0 + std::uint32_t(((i + 1) % n) * kOccAcross);
            for (std::uint32_t k = 0; k + 1 < kOccAcross; ++k) {
                push_tri(body, band[k], a + k, b + k, a + k + 1);
                push_tri(body, band[k], b + k, b + k + 1, a + k + 1);
            }
        }
    }
    constexpr float kAlpha[kOccAcross - 1] = {0.66f, 0.40f, 0.17f};
    for (int k = 0; k + 1 < kOccAcross; ++k) {
        BodyPart occ;
        occ.name = k == 0 ? "eye_occlusion" : (k == 1 ? "eye_occlusion_mid" : "eye_occlusion_outer");
        occ.first_index = std::uint32_t(body.indices.size());
        occ.index_count = std::uint32_t(band[std::size_t(k)].size());
        occ.base_color = {0.075f, 0.045f, 0.038f, kAlpha[k]};
        occ.roughness = 1.0f;
        occ.double_sided = true;
        body.indices.insert(body.indices.end(), band[std::size_t(k)].begin(), band[std::size_t(k)].end());
        body.parts.push_back(std::move(occ));
    }
}

namespace {
using StripFn = void (*)(const LashRig&, int, const std::vector<Vec3>&, std::vector<Vec3>&, std::vector<Vec3>&);
void regrow(const Body& body, const LashRig& rig, std::uint32_t v0, int across, StripFn strip, std::vector<Expression>& out) {
    std::vector<Vec3> pos, nrm;
    for (Expression& x : out) {
        std::uint32_t base = v0;
        for (int side = 0; side < 2; ++side) {
            const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
            std::vector<Vec3> moved = rim_positions(body, rim);
            bool any = false;
            for (std::size_t i = 0; i < rim.size(); ++i) {
                const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), rim[i]);
                if (it != x.indices.end() && *it == rim[i]) {
                    const Vec3 d = x.position_deltas[std::size_t(it - x.indices.begin())];
                    moved[i] = moved[i] + d;
                    any = any || math::length(d) > 1e-6f;
                }
            }
            const std::uint32_t count = std::uint32_t(rim.size() * std::size_t(across));
            if (any) {
                strip(rig, side, moved, pos, nrm);
                for (std::uint32_t i = 0; i < count; ++i) {
                    const std::uint32_t v = base + i;
                    const Vec3 d = pos[i] - body.positions[v];
                    if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-7f) continue;
                    x.indices.push_back(v);
                    x.position_deltas.push_back(d);
                    if (!x.normal_deltas.empty()) x.normal_deltas.push_back(nrm[i] - body.normals[v]);
                }
            }
            base += count;
        }
    }
}

} // namespace

void mimic_adnexa_expressions(const Body& body, const LashRig& rig, std::vector<Expression>& out) {
    // Tear line first, then the occlusion strip: their vertices come in that order, so rows stay sorted.
    if (const BodyPart* tear = find_part(body, "eye_tearline"); tear && tear->index_count)
        regrow(body, rig, first_vertex(body, *tear), kAcross, tear_strip, out);
    std::uint32_t occ0 = std::numeric_limits<std::uint32_t>::max();
    for (const char* name : {"eye_occlusion", "eye_occlusion_mid", "eye_occlusion_outer"})
        if (const BodyPart* p = find_part(body, name); p && p->index_count) occ0 = std::min(occ0, first_vertex(body, *p));
    if (occ0 != std::numeric_limits<std::uint32_t>::max()) regrow(body, rig, occ0, kOccAcross, occlusion_strip, out);
}

} // namespace gamut::anatomy::detail
