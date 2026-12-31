// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/field.hpp"

#include "gamut/core/jobs.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace gamut::groom {
namespace {
using math::Vec3;

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5) and the feature
// it lies on: 0 face, 1..3 vertex a, b, c, 4..6 edge ab, bc, ca.
Vec3 closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c, int& feature) noexcept {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return feature = 1, a;
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return feature = 2, b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        feature = 4;
        return a + ab * (d1 / (d1 - d3));
    }
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return feature = 3, c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        feature = 6;
        return a + ac * (d2 / (d2 - d6));
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        feature = 5;
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float den = va + vb + vc;
    if (!(den > 0)) { // degenerate (zero-area) triangle: nearest of its vertices
        const float da = math::dot(p - a, p - a), db = math::dot(p - b, p - b), dc = math::dot(p - c, p - c);
        if (da <= db && da <= dc) return feature = 1, a;
        return db <= dc ? (feature = 2, b) : (feature = 3, c);
    }
    feature = 0;
    const float v = vb / den, w = vc / den;
    return a + ab * v + ac * w;
}

std::uint64_t edge_key(std::uint32_t a, std::uint32_t b) noexcept {
    if (a > b) std::swap(a, b);
    return (static_cast<std::uint64_t>(a) << 32) | b;
}

} // namespace

float DistanceField::sample(Vec3 p, Vec3* gradient) const noexcept {
    if (d.empty()) {
        if (gradient) *gradient = {0, 1, 0};
        return std::numeric_limits<float>::max();
    }
    const Vec3 lo_ = lo(), hi_ = hi();
    const Vec3 q = math::max(lo_, math::min(p, hi_));
    const Vec3 out = p - q;
    const float outside = math::length(out);
    const float inv = 1.0f / cell;
    const Vec3 l = (q - origin) * inv;
    const int x = math::floor_to_int(l.x, 0, nx - 2), y = math::floor_to_int(l.y, 0, ny - 2), z = math::floor_to_int(l.z, 0, nz - 2);
    const float fx = std::clamp(l.x - static_cast<float>(x), 0.0f, 1.0f);
    const float fy = std::clamp(l.y - static_cast<float>(y), 0.0f, 1.0f);
    const float fz = std::clamp(l.z - static_cast<float>(z), 0.0f, 1.0f);
    const std::size_t sy = static_cast<std::size_t>(nx), sz = sy * static_cast<std::size_t>(ny);
    const std::size_t b = static_cast<std::size_t>(z) * sz + static_cast<std::size_t>(y) * sy + static_cast<std::size_t>(x);
    const float c000 = d[b], c100 = d[b + 1], c010 = d[b + sy], c110 = d[b + sy + 1];
    const float c001 = d[b + sz], c101 = d[b + sz + 1], c011 = d[b + sz + sy], c111 = d[b + sz + sy + 1];
    const float c00 = c000 + (c100 - c000) * fx, c10 = c010 + (c110 - c010) * fx;
    const float c01 = c001 + (c101 - c001) * fx, c11 = c011 + (c111 - c011) * fx;
    const float c0 = c00 + (c10 - c00) * fy, c1 = c01 + (c11 - c01) * fy;
    const float v = c0 + (c1 - c0) * fz;
    if (gradient) {
        if (outside > 0) {
            *gradient = out / outside;
        } else {
            const float gx0 = (c100 - c000) + ((c110 - c010) - (c100 - c000)) * fy;
            const float gx1 = (c101 - c001) + ((c111 - c011) - (c101 - c001)) * fy;
            const float gy0 = c10 - c00, gy1 = c11 - c01;
            *gradient = Vec3{gx0 + (gx1 - gx0) * fz, gy0 + (gy1 - gy0) * fz, c1 - c0} * inv;
        }
    }
    return v + outside;
}

DistanceField build_distance_field(const Surface& surface, const FieldSettings& settings) {
    DistanceField f;
    const auto& pos = surface.positions;
    const auto& idx = surface.indices;
    const std::size_t tris = idx.size() / 3;
    if (pos.empty() || tris == 0) return f;
    Vec3 lo = pos[idx[0]], hi = lo;
    for (const std::uint32_t i : idx) {
        if (i >= pos.size()) return f;
        lo = math::min(lo, pos[i]), hi = math::max(hi, pos[i]);
    }
    const float pad = std::max(settings.padding, 0.0f);
    lo = lo - Vec3{pad}, hi = hi + Vec3{pad};
    const Vec3 ext = hi - lo;
    const int res = std::clamp(settings.resolution, 4, 256);
    const float cell = std::max({ext.x, ext.y, ext.z, 1e-6f}) / static_cast<float>(res - 1);
    const auto count = [&](float e) { return math::ceil_to_int(e / cell, 1, 2 * res - 1) + 1; };
    f.origin = lo, f.cell = cell, f.nx = count(ext.x), f.ny = count(ext.y), f.nz = count(ext.z);
    const std::size_t sy = static_cast<std::size_t>(f.nx), sz = sy * static_cast<std::size_t>(f.ny);
    const std::size_t n = sz * static_cast<std::size_t>(f.nz);
    const auto node = [&](int x, int y, int z) {
        return f.origin + Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)} * cell;
    };

    // Angle-weighted pseudo-normals: faces, vertices (incident angles) and edges (sum of the two
    // adjacent faces; a boundary edge has only its own).
    std::vector<Vec3> fn(tris), vn(pos.size());
    struct EdgeNormal {
        Vec3 n;
        int faces{0};
    };
    std::unordered_map<std::uint64_t, EdgeNormal> en;
    en.reserve(tris * 2);
    std::vector<std::uint8_t> rim(pos.size(), 0); // vertex on an open boundary edge
    for (std::size_t t = 0; t < tris; ++t) {
        const std::uint32_t i[3] = {idx[t * 3], idx[t * 3 + 1], idx[t * 3 + 2]};
        Vec3 nrm = math::normalize(math::cross(pos[i[1]] - pos[i[0]], pos[i[2]] - pos[i[0]]));
        // The winding decides inside and outside unless the surface carries vertex normals, which
        // then orient each face (a mesh wound the other way, or inconsistently, still works).
        if (surface.normals.size() == pos.size() &&
            math::dot(nrm, surface.normals[i[0]] + surface.normals[i[1]] + surface.normals[i[2]]) < 0)
            nrm = -nrm;
        fn[t] = nrm;
        for (int k = 0; k < 3; ++k) {
            const Vec3 e1 = math::normalize(pos[i[(k + 1) % 3]] - pos[i[k]]);
            const Vec3 e2 = math::normalize(pos[i[(k + 2) % 3]] - pos[i[k]]);
            const float ang = std::acos(std::clamp(math::dot(e1, e2), -1.0f, 1.0f));
            vn[i[k]] += nrm * ang;
            EdgeNormal& e = en[edge_key(i[k], i[(k + 1) % 3])];
            e.n += nrm, ++e.faces;
        }
    }

    for (const auto& [key, e] : en)
        if (e.faces == 1) rim[key >> 32] = rim[key & 0xffffffffu] = 1;

    std::vector<float> dist(n, std::numeric_limits<float>::max());
    std::vector<std::int32_t> near(n, -1);
    // Bounding sphere per triangle: (|p - c| - r)^2 bounds the distance from below, so most
    // candidates that cannot beat a node's current best skip the closest-point test.
    // Corners packed per triangle: the sweep's closest-point tests read one cache line instead of
    // an index and three scattered vertices.
    std::vector<Vec3> corners(tris * 3);
    for (std::size_t i = 0; i < tris * 3; ++i) corners[i] = pos[idx[i]];
    std::vector<Vec3> bc(tris);
    std::vector<float> br(tris);
    for (std::size_t t = 0; t < tris; ++t) {
        const Vec3 a = pos[idx[t * 3]], b = pos[idx[t * 3 + 1]], c = pos[idx[t * 3 + 2]];
        bc[t] = (a + b + c) * (1.0f / 3.0f);
        br[t] = std::sqrt(std::max({math::dot(a - bc[t], a - bc[t]), math::dot(b - bc[t], b - bc[t]), math::dot(c - bc[t], c - bc[t])}));
    }
    const auto beaten = [&](Vec3 p, std::size_t t, float best2) {
        const float lb = math::length(p - bc[t]) - br[t];
        return lb > 0 && lb * lb >= best2;
    };
    const auto tri_dist2 = [&](Vec3 p, std::size_t t) {
        int feature = 0;
        const Vec3* v = &corners[t * 3];
        const Vec3 q = closest_on_triangle(p, v[0], v[1], v[2], feature);
        return math::dot(p - q, p - q);
    };
    // Exact distances within two cells of each triangle.
    const float inv = 1.0f / cell;
    for (std::size_t t = 0; t < tris; ++t) {
        const Vec3 a = pos[idx[t * 3]], b = pos[idx[t * 3 + 1]], c = pos[idx[t * 3 + 2]];
        const Vec3 tl = (math::min(a, math::min(b, c)) - f.origin) * inv, th = (math::max(a, math::max(b, c)) - f.origin) * inv;
        // Saturated so a NaN or huge vertex cannot overflow the conversion; the bounds keep the loop
        // empty for a triangle wholly outside the field, as before (ADR-1332).
        const int x0 = math::floor_to_int(tl.x, 1, f.nx + 1) - 1, x1 = math::ceil_to_int(th.x, -2, f.nx - 2) + 1;
        const int y0 = math::floor_to_int(tl.y, 1, f.ny + 1) - 1, y1 = math::ceil_to_int(th.y, -2, f.ny - 2) + 1;
        const int z0 = math::floor_to_int(tl.z, 1, f.nz + 1) - 1, z1 = math::ceil_to_int(th.z, -2, f.nz - 2) + 1;
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const std::size_t k = static_cast<std::size_t>(z) * sz + static_cast<std::size_t>(y) * sy + static_cast<std::size_t>(x);
                    const Vec3 p = node(x, y, z);
                    if (beaten(p, t, dist[k])) continue;
                    const float d2 = tri_dist2(p, t);
                    if (d2 < dist[k]) dist[k] = d2, near[k] = static_cast<std::int32_t>(t);
                }
    }
    // Fast sweeping: each node tries its already-visited axis neighbours' nearest triangles, in the
    // 8 diagonal orders. One round: later rounds only refine nodes far from the surface by
    // fractions of a millimetre (checked against the analytic sphere), at a third of the cost each.
    // `lost` remembers the last triangle a node tested and rejected: the 8 sweeps offer the same
    // neighbour triangles again and again, and a repeat cannot win (a fifth of the tests).
    std::vector<std::int32_t> lost(n, -1);
    constexpr int kRounds = 1;
    for (int round = 0; round < kRounds; ++round) {
        bool changed = false;
        for (int dir = 0; dir < 8; ++dir) {
            const int dx = (dir & 1) ? -1 : 1, dy = (dir & 2) ? -1 : 1, dz = (dir & 4) ? -1 : 1;
            for (int zi = 0; zi < f.nz; ++zi) {
                const int z = dz > 0 ? zi : f.nz - 1 - zi;
                for (int yi = 0; yi < f.ny; ++yi) {
                    const int y = dy > 0 ? yi : f.ny - 1 - yi;
                    for (int xi = 0; xi < f.nx; ++xi) {
                        const int x = dx > 0 ? xi : f.nx - 1 - xi;
                        const std::size_t k = static_cast<std::size_t>(z) * sz + static_cast<std::size_t>(y) * sy + static_cast<std::size_t>(x);
                        const Vec3 p = node(x, y, z);
                        const auto offer = [&](int ax, int ay, int az, std::ptrdiff_t step) {
                            if (ax < 0 || ay < 0 || az < 0 || ax >= f.nx || ay >= f.ny || az >= f.nz) return;
                            const std::int32_t t = near[static_cast<std::size_t>(static_cast<std::ptrdiff_t>(k) - step)];
                            if (t < 0 || t == near[k] || t == lost[k] || beaten(p, static_cast<std::size_t>(t), dist[k])) return;
                            const float d2 = tri_dist2(p, static_cast<std::size_t>(t));
                            if (d2 < dist[k])
                                dist[k] = d2, near[k] = t, changed = true;
                            else
                                lost[k] = t;
                        };
                        offer(x - dx, y, z, dx);
                        offer(x, y - dy, z, dy * static_cast<std::ptrdiff_t>(sy));
                        offer(x, y, z - dz, dz * static_cast<std::ptrdiff_t>(sz));
                    }
                }
            }
        }
        if (!changed) break;
    }
    // Sign from the nearest feature's pseudo-normal.
    f.d.resize(n);
    for (int z = 0; z < f.nz; ++z)
        for (int y = 0; y < f.ny; ++y)
            for (int x = 0; x < f.nx; ++x) {
                const std::size_t k = static_cast<std::size_t>(z) * sz + static_cast<std::size_t>(y) * sy + static_cast<std::size_t>(x);
                if (near[k] < 0) { // not reached (cannot happen on a connected grid)
                    f.d[k] = std::numeric_limits<float>::max();
                    continue;
                }
                const std::size_t t = static_cast<std::size_t>(near[k]);
                const Vec3 p = node(x, y, z);
                const std::uint32_t i0 = idx[t * 3], i1 = idx[t * 3 + 1], i2 = idx[t * 3 + 2];
                int feature = 0;
                const Vec3 q = closest_on_triangle(p, pos[i0], pos[i1], pos[i2], feature);
                Vec3 nrm = fn[t];
                bool open = false; // nearest feature on the selection's open boundary
                const auto edge = [&](std::uint32_t a, std::uint32_t b) {
                    const EdgeNormal& e = en[edge_key(a, b)];
                    open = e.faces == 1;
                    return e.n;
                };
                switch (feature) {
                case 1: nrm = vn[i0], open = rim[i0] != 0; break;
                case 2: nrm = vn[i1], open = rim[i1] != 0; break;
                case 3: nrm = vn[i2], open = rim[i2] != 0; break;
                case 4: nrm = edge(i0, i1); break;
                case 5: nrm = edge(i1, i2); break;
                case 6: nrm = edge(i2, i0); break;
                default: break;
                }
                const float dd = std::sqrt(dist[k]);
                const Vec3 dir = p - q;
                // Beyond an open boundary (below a head cut at the neck) the side is ambiguous:
                // only points clearly behind the surface there count as inside, so hair hanging
                // past the cut is not pushed.
                const bool inside = open ? math::dot(dir, math::normalize(nrm)) < -0.7f * math::length(dir)
                                         : math::dot(dir, nrm) < 0;
                f.d[k] = inside ? -dd : dd;
            }
    return f;
}

namespace {
struct UnitHead {
    std::once_flag once;
    std::atomic<bool> ready{false};
    DistanceField field;
};
UnitHead& unit_head() {
    static UnitHead u;
    return u;
}
} // namespace

const DistanceField* unit_head_field(jobs::JobSystem* jobs) {
    UnitHead& u = unit_head();
    if (u.ready.load(std::memory_order_acquire)) return &u.field;
    std::call_once(u.once, [jobs, &u] {
        auto build = [&u] {
            // The component's head is make_head_surface(radius) with the default rings; padding
            // as a 0.11 m head's 3 cm.
            u.field = build_distance_field(make_head_surface(1.0f), FieldSettings{48, 0.03f / 0.11f});
            u.ready.store(true, std::memory_order_release);
        };
        if (jobs)
            jobs->submit(build, nullptr, jobs::Priority::Background);
        else
            build();
    });
    return u.ready.load(std::memory_order_acquire) ? &u.field : nullptr;
}

} // namespace gamut::groom
