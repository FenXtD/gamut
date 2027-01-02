// SPDX-License-Identifier: Apache-2.0
// GNM nose on MIMIC's template (ADR-2635): registers MIMIC's nose onto the nose of Google's GNM
// v4.0 mean head (a scan-derived model with real nostril cavities, a shaped columella and alae)
// and moves the template's nose onto it, once at load.
//
// MHR's LOD 1 nose has 3 mm edges and 3-4 mm nostril dimples. ADR-1511..1923 refined it and carved
// vestibules and an alar groove into it by formula; seen close up that nose kept a square
// columella, pinched nostrils and an alar rim that read as a flap. GNM's mean nose is measured, not
// modelled, so it is taken instead, scaled to MIMIC's face:
//
//  1. Landmarks: each head's nose tip (the most forward midline point 15-70 mm below the eyes)
//     and its eye spacing give the start: a uniform scale (MIMIC's eye spacing over GNM's) and a
//     translation that puts the tips together.
//  2. Similarity ICP (Umeyama 1991) over MIMIC's outer nose (within 20 mm of the tip, not the
//     vestibules), against the closest GNM skin points whose normals agree: the GNM nose sits
//     where MIMIC's was, at its size.
//  3. Non-rigid ICP: displacements u over the nose zone (28 mm round the tip) minimise
//         sum_i c_i |x0_i + u_i - t_i|^2 + alpha * sum_i |L u|_i^2
//     (t_i the closest GNM skin point with agreeing normals, c_i its confidence faded from 1
//     inside 17 mm to 0 at 24 mm, L the uniform graph Laplacian, u = 0 outside the zone), solved
//     by conjugate gradients, with alpha stepped 40 -> 8 -> 2 and the correspondences refreshed
//     three times per step. The carved vestibules start inside GNM's nostrils, so their walls
//     bind to GNM's walls rather than to the rim.
//
// Every MHR identity, proportion and FACS shape is a delta on the template, so each body, face
// and expression carries the grafted nose; GNM identity (ADR-1361) is then transferred onto a nose
// that already has GNM's shape.
#include "gnm_transfer_internal.hpp"

#include "gamut/anatomy/gnm_head.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace gamut::anatomy::detail {
namespace {

using math::Vec3;

float smooth01(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5).
Vec3 closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return a;
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const float den = 1.0f / (va + vb + vc);
    return a + ab * (vb * den) + ac * (vc * den);
}

// The nose tip: the most forward point within 4 mm of the midline, 15-70 mm below the eyes.
bool nose_tip(std::span<const Vec3> P, Vec3 eye_l, Vec3 eye_r, float mm, Vec3& tip) {
    const float cx = 0.5f * (eye_l.x + eye_r.x), ey = 0.5f * (eye_l.y + eye_r.y);
    tip = {0, 0, -std::numeric_limits<float>::infinity()};
    for (const Vec3& q : P)
        if (std::abs(q.x - cx) < 4.0f * mm && q.y < ey - 15.0f * mm && q.y > ey - 70.0f * mm && q.z > tip.z) tip = q;
    return std::isfinite(tip.z);
}

// GNM's skin triangles near its nose, in MIMIC's frame once `place` has run, with a uniform grid.
struct Target {
    std::vector<Vec3> g;                          // GNM positions (GNM frame)
    std::vector<std::array<std::uint32_t, 3>> t;  // skin triangles within reach of the tip
    std::vector<Vec3> v, tn;                      // placed positions and triangle normals
    Vec3 lo{};
    float cell{0.002f};
    int nx{0}, ny{0}, nz{0};
    std::vector<std::uint32_t> start, items;

    void place(float s, const math::Quat& R, Vec3 off) {
        v.resize(g.size());
        for (std::size_t i = 0; i < g.size(); ++i) v[i] = R.rotate(g[i]) * s + off;
        tn.resize(t.size());
        Vec3 hi{-1e9f, -1e9f, -1e9f};
        lo = {1e9f, 1e9f, 1e9f};
        for (std::size_t k = 0; k < t.size(); ++k) {
            const Vec3 a = v[t[k][0]], b = v[t[k][1]], c = v[t[k][2]];
            const Vec3 n = math::cross(b - a, c - a);
            const float l = math::length(n);
            tn[k] = l > 0 ? n * (1.0f / l) : Vec3{0, 0, 1};
            for (const Vec3& q : {a, b, c}) {
                lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
                hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
            }
        }
        nx = int((hi.x - lo.x) / cell) + 1, ny = int((hi.y - lo.y) / cell) + 1, nz = int((hi.z - lo.z) / cell) + 1;
        std::vector<std::vector<std::uint32_t>> bins(std::size_t(nx) * std::size_t(ny) * std::size_t(nz));
        for (std::size_t k = 0; k < t.size(); ++k) {
            Vec3 a = v[t[k][0]], b = v[t[k][1]], c = v[t[k][2]];
            const Vec3 mn{std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::min({a.z, b.z, c.z})};
            const Vec3 mx{std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), std::max({a.z, b.z, c.z})};
            for (int z = cz(mn.z); z <= cz(mx.z); ++z)
                for (int y = cy(mn.y); y <= cy(mx.y); ++y)
                    for (int x = cxi(mn.x); x <= cxi(mx.x); ++x) bins[bin(x, y, z)].push_back(std::uint32_t(k));
        }
        start.assign(bins.size() + 1, 0);
        items.clear();
        for (std::size_t b = 0; b < bins.size(); ++b) {
            start[b] = std::uint32_t(items.size());
            items.insert(items.end(), bins[b].begin(), bins[b].end());
        }
        start[bins.size()] = std::uint32_t(items.size());
    }
    int cxi(float x) const { return std::clamp(int((x - lo.x) / cell), 0, nx - 1); }
    int cy(float y) const { return std::clamp(int((y - lo.y) / cell), 0, ny - 1); }
    int cz(float z) const { return std::clamp(int((z - lo.z) / cell), 0, nz - 1); }
    std::size_t bin(int x, int y, int z) const { return (std::size_t(z) * std::size_t(ny) + std::size_t(y)) * std::size_t(nx) + std::size_t(x); }

    // The closest skin point within `reach` whose triangle normal is within acos(min_dot) of n.
    bool closest(Vec3 p, Vec3 n, float reach, float min_dot, Vec3& out, float& dist) const {
        const int r = int(std::ceil(reach / cell));
        const int x0 = cxi(p.x), y0 = cy(p.y), z0 = cz(p.z);
        float best = reach * reach;
        bool found = false;
        for (int z = std::max(z0 - r, 0); z <= std::min(z0 + r, nz - 1); ++z)
            for (int y = std::max(y0 - r, 0); y <= std::min(y0 + r, ny - 1); ++y)
                for (int x = std::max(x0 - r, 0); x <= std::min(x0 + r, nx - 1); ++x) {
                    const std::size_t b = bin(x, y, z);
                    for (std::uint32_t i = start[b]; i < start[b + 1]; ++i) {
                        const std::uint32_t k = items[i];
                        if (math::dot(tn[k], n) < min_dot) continue;
                        const Vec3 q = closest_on_triangle(p, v[t[k][0]], v[t[k][1]], v[t[k][2]]);
                        const Vec3 d = q - p;
                        const float d2 = math::dot(d, d);
                        if (d2 < best) best = d2, out = q, found = true;
                    }
                }
        dist = std::sqrt(best);
        return found;
    }
};

// Rotation (as a quaternion) from a 3x3 matrix given as rows.
math::Quat quat_from_rows(const float m[3][3]) {
    math::Quat q;
    const float tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25f * s};
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
        q = {0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s};
    } else if (m[1][1] > m[2][2]) {
        const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
        q = {(m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s};
    } else {
        const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
        q = {(m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s, (m[1][0] - m[0][1]) / s};
    }
    return math::normalize(q);
}

// Umeyama's similarity from src to dst (weighted): dst ~ s * R * src + t. The SVD of the 3x3
// cross-covariance is done by polar decomposition (Higham's iteration), which is exact for the
// rotation part when the covariance has full rank, and the scale from the traces.
bool similarity(std::span<const Vec3> src, std::span<const Vec3> dst, std::span<const float> w, float& s, math::Quat& R, Vec3& t) {
    double W = 0;
    Vec3 ms{}, md{};
    for (std::size_t i = 0; i < src.size(); ++i) W += w[i], ms = ms + src[i] * w[i], md = md + dst[i] * w[i];
    if (W <= 0) return false;
    ms = ms * float(1.0 / W), md = md * float(1.0 / W);
    double C[3][3] = {}, var = 0;
    for (std::size_t i = 0; i < src.size(); ++i) {
        const Vec3 a = src[i] - ms, b = dst[i] - md;
        const float aa[3] = {a.x, a.y, a.z}, bb[3] = {b.x, b.y, b.z};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) C[r][c] += double(w[i]) * bb[r] * aa[c];
        var += double(w[i]) * math::dot(a, a);
    }
    // Polar factor of C: U <- (U + U^-T) / 2.
    double U[3][3];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) U[r][c] = C[r][c];
    for (int it = 0; it < 60; ++it) {
        const double det = U[0][0] * (U[1][1] * U[2][2] - U[1][2] * U[2][1]) - U[0][1] * (U[1][0] * U[2][2] - U[1][2] * U[2][0]) +
                           U[0][2] * (U[1][0] * U[2][1] - U[1][1] * U[2][0]);
        if (std::abs(det) < 1e-30) return false;
        double IT[3][3]; // inverse transpose = cofactor / det
        IT[0][0] = (U[1][1] * U[2][2] - U[1][2] * U[2][1]) / det;
        IT[0][1] = -(U[1][0] * U[2][2] - U[1][2] * U[2][0]) / det;
        IT[0][2] = (U[1][0] * U[2][1] - U[1][1] * U[2][0]) / det;
        IT[1][0] = -(U[0][1] * U[2][2] - U[0][2] * U[2][1]) / det;
        IT[1][1] = (U[0][0] * U[2][2] - U[0][2] * U[2][0]) / det;
        IT[1][2] = -(U[0][0] * U[2][1] - U[0][1] * U[2][0]) / det;
        IT[2][0] = (U[0][1] * U[1][2] - U[0][2] * U[1][1]) / det;
        IT[2][1] = -(U[0][0] * U[1][2] - U[0][2] * U[1][0]) / det;
        IT[2][2] = (U[0][0] * U[1][1] - U[0][1] * U[1][0]) / det;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) U[r][c] = 0.5 * (U[r][c] + IT[r][c]);
    }
    // A reflection would mean a degenerate fit; reject it.
    const double det = U[0][0] * (U[1][1] * U[2][2] - U[1][2] * U[2][1]) - U[0][1] * (U[1][0] * U[2][2] - U[1][2] * U[2][0]) +
                       U[0][2] * (U[1][0] * U[2][1] - U[1][1] * U[2][0]);
    if (det <= 0 || var <= 0) return false;
    double tr = 0; // trace(R^T C) = the sum of C's singular values
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) tr += U[r][c] * C[r][c];
    float m[3][3];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) m[r][c] = float(U[r][c]);
    R = quat_from_rows(m);
    s = float(tr / var);
    t = md - R.rotate(ms) * s;
    return true;
}

} // namespace

NoseGraft graft_gnm_nose(std::span<const Vec3> P, std::span<const std::uint32_t> tri, Vec3 eye_l, Vec3 eye_r,
                         std::span<const float> vestibule) {
    NoseGraft out;
    const std::size_t n = P.size();
    const float mm = std::max(std::abs(eye_l.x - eye_r.x), 0.03f) / 63.0f;
    Vec3 tip_m;
    if (!nose_tip(P, eye_l, eye_r, mm, tip_m)) return out;

    // GNM's mean head: skin triangles within 40 mm of its tip.
    const gnm::Head H = gnm::generate();
    const gnm::Component* skin = nullptr;
    for (const gnm::Component& c : H.components)
        if (c.name == "skin") skin = &c;
    if (!skin) return out;
    const auto& jn = gnm::joint_names();
    int gl = -1, gr = -1;
    for (std::size_t j = 0; j < jn.size(); ++j) {
        if (jn[j] == "Eye.L") gl = int(j);
        if (jn[j] == "Eye.R") gr = int(j);
    }
    if (gl < 0 || gr < 0) return out;
    const Vec3 ge_l = H.joints[std::size_t(gl)], ge_r = H.joints[std::size_t(gr)];
    const float mm_g = std::max(std::abs(ge_l.x - ge_r.x), 0.03f) / 63.0f;
    Vec3 tip_g;
    if (!nose_tip(H.positions, ge_l, ge_r, mm_g, tip_g)) return out;
    Target T;
    // Render vertices are split at UV seams; weld by position so closest points see one surface.
    std::unordered_map<std::uint64_t, std::uint32_t> weld;
    std::vector<std::uint32_t> remap(H.positions.size());
    const auto key = [](Vec3 q) {
        const auto k = [](float f) { return std::uint64_t(std::int64_t(std::llround(double(f) * 1e6)) & 0x1fffff); };
        return (k(q.x) << 42) | (k(q.y) << 21) | k(q.z);
    };
    for (std::size_t i = 0; i < H.positions.size(); ++i) {
        const auto [it, inserted] = weld.try_emplace(key(H.positions[i]), std::uint32_t(T.g.size()));
        if (inserted) T.g.push_back(H.positions[i]);
        remap[i] = it->second;
    }
    for (std::uint32_t k = skin->first_index; k + 2 < skin->first_index + skin->index_count; k += 3) {
        const std::array<std::uint32_t, 3> t{remap[H.indices[k]], remap[H.indices[k + 1]], remap[H.indices[k + 2]]};
        const Vec3 c = (T.g[t[0]] + T.g[t[1]] + T.g[t[2]]) * (1.0f / 3.0f);
        if (math::length(c - tip_g) < 40.0f * mm_g) T.t.push_back(t);
    }

    // MIMIC's one-ring, vertex normals and the zone.
    std::vector<Vec3> vn(n, Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < tri.size(); t += 3) {
        const Vec3 nrm = math::cross(P[tri[t + 1]] - P[tri[t]], P[tri[t + 2]] - P[tri[t]]);
        for (int e = 0; e < 3; ++e) vn[tri[t + std::size_t(e)]] = vn[tri[t + std::size_t(e)]] + nrm;
    }
    const float zone = 28.0f * mm, fit_in = 17.0f * mm, fit_out = 24.0f * mm;
    std::vector<int> local(n, -1);
    std::vector<std::uint32_t> ids;
    for (std::uint32_t p = 0; p < n; ++p)
        if (math::length(P[p] - tip_m) < zone && math::dot(vn[p], vn[p]) > 0) local[p] = int(ids.size()), ids.push_back(p);
    const std::size_t m = ids.size();
    if (m < 50) return out;
    std::vector<std::vector<std::uint32_t>> ring(m); // neighbours as global indices
    for (std::size_t t = 0; t + 2 < tri.size(); t += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t i = tri[t + std::size_t(e)], j = tri[t + std::size_t((e + 1) % 3)];
            if (local[i] >= 0) ring[std::size_t(local[i])].push_back(j);
            if (local[j] >= 0) ring[std::size_t(local[j])].push_back(i);
        }
    for (auto& r : ring) {
        std::sort(r.begin(), r.end());
        r.erase(std::unique(r.begin(), r.end()), r.end());
    }
    // Free: in the zone and not on its edge (a vertex with a neighbour outside the zone is fixed).
    std::vector<char> free_v(m, 1);
    for (std::size_t i = 0; i < m; ++i)
        for (const std::uint32_t j : ring[i])
            if (local[j] < 0) free_v[i] = 0;

    // 1-2: landmark start, then similarity ICP over the outer nose.
    float s = mm / mm_g;
    math::Quat R{};
    Vec3 off = tip_m - tip_g * s;
    T.place(s, R, off);
    std::vector<Vec3> src, dst;
    std::vector<float> w;
    for (int it = 0; it < 12; ++it) {
        src.clear(), dst.clear(), w.clear();
        for (std::size_t i = 0; i < m; ++i) {
            const std::uint32_t p = ids[i];
            if (math::length(P[p] - tip_m) > 20.0f * mm) continue;
            if (!vestibule.empty() && vestibule[p] > 0.05f) continue;
            Vec3 q;
            float d;
            if (!T.closest(P[p], math::normalize(vn[p]), 8.0f * mm, 0.5f, q, d)) continue;
            // Map back to GNM's frame: q_g = R^-1 (q - off) / s.
            src.push_back(R.conjugate().rotate(q - off) * (1.0f / s));
            dst.push_back(P[p]);
            w.push_back(1.0f);
        }
        float s2;
        math::Quat R2;
        Vec3 t2;
        if (src.size() < 50 || !similarity(src, dst, w, s2, R2, t2)) return out;
        s = s2, R = R2, off = t2;
        T.place(s, R, off);
    }
    out.scale = s / (mm / mm_g);

    // 3: non-rigid ICP, displacement u over the zone.
    std::vector<Vec3> u(m, Vec3{0, 0, 0}), target(m), x0(m);
    std::vector<float> c(m, 0.0f), fade(m);
    for (std::size_t i = 0; i < m; ++i) {
        x0[i] = P[ids[i]];
        // Radially round the tip, and not the lip: the fit fades out between 9 and 14 mm below the
        // tip (the nasal sill and columella base lie within 9 mm; the upper lip's vermilion is
        // MIMIC's own and is left to the smoothing to join).
        fade[i] = smooth01((fit_out - math::length(x0[i] - tip_m)) / (fit_out - fit_in)) *
                  smooth01((x0[i].y - (tip_m.y - 14.0f * mm)) / (5.0f * mm));
    }
    const auto laplacian = [&](const std::vector<Vec3>& x, std::vector<Vec3>& y) {
        // Uniform Laplacian over the zone; neighbours outside it have u = 0.
        for (std::size_t i = 0; i < m; ++i) {
            Vec3 acc{0, 0, 0};
            for (const std::uint32_t j : ring[i])
                if (local[j] >= 0) acc = acc + x[std::size_t(local[j])];
            y[i] = x[i] - acc * (ring[i].empty() ? 0.0f : 1.0f / float(ring[i].size()));
        }
    };
    const auto laplacian_t = [&](const std::vector<Vec3>& y, std::vector<Vec3>& x) {
        for (std::size_t i = 0; i < m; ++i) x[i] = y[i];
        for (std::size_t i = 0; i < m; ++i) {
            if (ring[i].empty()) continue;
            const float k = 1.0f / float(ring[i].size());
            for (const std::uint32_t j : ring[i])
                if (local[j] >= 0) x[std::size_t(local[j])] = x[std::size_t(local[j])] - y[i] * k;
        }
    };
    std::vector<Vec3> tmp(m), tmp2(m);
    const auto apply = [&](float alpha, const std::vector<Vec3>& x, std::vector<Vec3>& y) {
        laplacian(x, tmp);
        laplacian_t(tmp, tmp2);
        for (std::size_t i = 0; i < m; ++i) y[i] = free_v[i] ? x[i] * c[i] + tmp2[i] * alpha : Vec3{0, 0, 0};
    };
    const float alphas[3] = {40.0f, 8.0f, 2.0f};
    for (const float alpha : alphas)
        for (int rep = 0; rep < 3; ++rep) {
            // Correspondences on the current surface (normals of the deformed mesh).
            std::vector<Vec3> cur(n);
            for (std::uint32_t p = 0; p < n; ++p) cur[p] = P[p];
            for (std::size_t i = 0; i < m; ++i) cur[ids[i]] = x0[i] + u[i];
            std::vector<Vec3> cn(m, Vec3{0, 0, 0});
            for (std::size_t t = 0; t + 2 < tri.size(); t += 3) {
                const Vec3 nrm = math::cross(cur[tri[t + 1]] - cur[tri[t]], cur[tri[t + 2]] - cur[tri[t]]);
                for (int e = 0; e < 3; ++e)
                    if (const int l = local[tri[t + std::size_t(e)]]; l >= 0) cn[std::size_t(l)] = cn[std::size_t(l)] + nrm;
            }
            for (std::size_t i = 0; i < m; ++i) {
                c[i] = 0, target[i] = cur[ids[i]];
                if (!free_v[i] || fade[i] <= 0 || math::dot(cn[i], cn[i]) <= 0) continue;
                Vec3 q;
                float d;
                if (T.closest(cur[ids[i]], math::normalize(cn[i]), 5.0f * mm, 0.3f, q, d)) {
                    target[i] = q;
                    c[i] = fade[i] * (1.0f - smooth01((d - 2.0f * mm) / (3.0f * mm)));
                }
            }
            // Solve (C + alpha L^T L) u = C (t - x0) by conjugate gradients, warm-started.
            std::vector<Vec3> b(m), r(m), pdir(m), Ap(m);
            for (std::size_t i = 0; i < m; ++i) b[i] = free_v[i] ? (target[i] - x0[i]) * c[i] : Vec3{0, 0, 0};
            apply(alpha, u, Ap);
            double rr = 0;
            for (std::size_t i = 0; i < m; ++i) r[i] = b[i] - Ap[i], pdir[i] = r[i], rr += math::dot(r[i], r[i]);
            const double rr0 = rr;
            for (int k = 0; k < 400 && rr > 1e-14 * std::max(rr0, 1e-30); ++k) {
                apply(alpha, pdir, Ap);
                double pAp = 0;
                for (std::size_t i = 0; i < m; ++i) pAp += math::dot(pdir[i], Ap[i]);
                if (pAp <= 0) break;
                const float a = float(rr / pAp);
                double rr2 = 0;
                for (std::size_t i = 0; i < m; ++i) u[i] = u[i] + pdir[i] * a, r[i] = r[i] - Ap[i] * a, rr2 += math::dot(r[i], r[i]);
                const float beta = float(rr2 / rr);
                rr = rr2;
                for (std::size_t i = 0; i < m; ++i) pdir[i] = r[i] + pdir[i] * beta;
            }
        }

    // Residual: how far the fitted skin is from GNM's where it was asked to fit.
    double sum = 0, wsum = 0;
    float worst = 0;
    for (std::size_t i = 0; i < m; ++i) {
        if (c[i] <= 0.5f) continue;
        const float d = math::length(x0[i] + u[i] - target[i]);
        sum += d, wsum += 1, worst = std::max(worst, d);
    }
    out.mean_residual_mm = wsum > 0 ? float(sum / wsum) / mm : 0.0f;
    out.max_residual_mm = worst / mm;
    out.moved.reserve(m);
    for (std::size_t i = 0; i < m; ++i)
        if (math::dot(u[i], u[i]) > 0) out.moved.push_back({ids[i], u[i]});
    out.zone_vertices = std::uint32_t(m);
    out.ok = true;
    return out;
}

} // namespace gamut::anatomy::detail
