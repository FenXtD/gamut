// SPDX-License-Identifier: Apache-2.0
// GNM head identity on MIMIC (ADR-1361): registers GNM's mean head to MIMIC's mean head, maps
// every MIMIC head position onto GNM's skin and carries GNM identity offsets across.
#include "gnm_transfer_internal.hpp"

#include "gamut/anatomy/gnm_head.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <unordered_map>

namespace gamut::anatomy::detail {
namespace {

using math::Vec3;

static_assert(mimic::kGnmIdentityCount == gnm::kIdentityCount, "MIMIC's GNM count must match the GNM asset");

float smoothstep(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

Vec3 rot_x(Vec3 v, float c, float s) { return {v.x, c * v.y - s * v.z, s * v.y + c * v.z}; }

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5), as
// barycentric weights.
std::array<float, 3> closest_bary(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return {1, 0, 0};
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return {0, 1, 0};
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        const float v = d1 / (d1 - d3);
        return {1 - v, v, 0};
    }
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return {0, 0, 1};
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        const float w = d2 / (d2 - d6);
        return {1 - w, 0, w};
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {0, 1 - w, w};
    }
    const float den = 1.0f / (va + vb + vc);
    const float v = vb * den, w = vc * den;
    return {1 - v - w, v, w};
}

// GNM's mean skin in its own frame with a uniform grid over its triangles.
struct GnmSkin {
    std::vector<Vec3> v, n;                    // source vertices and area-weighted normals
    std::vector<std::array<std::uint32_t, 3>> t; // skin triangles (source indices)
    std::vector<Vec3> tn;                      // triangle normals
    Vec3 lo;
    float cell{0.008f};
    int nx{0}, ny{0}, nz{0};
    std::vector<std::uint32_t> start, items;
    std::array<Vec3, gnm::kJointCount> joints{};
    int eye_l{-1}, eye_r{-1};
    // Per source vertex, how far jaw_drop, eyes_closed_l and eyes_closed_r move it, each over its
    // largest skin motion (0 .. 1): the motion signature matched against MIMIC's (ADR-1362).
    std::vector<std::array<float, kMotionFeatures>> f;

    struct Hit {
        std::uint32_t tri{~0u};
        std::array<float, 3> bary{};
        float dist{std::numeric_limits<float>::infinity()};
    };
    // The skin point within `rings` cells of p minimising distance^2 + (w * |motion difference|)^2,
    // so a lower-lip point binds to GNM's lower lip where the closed lips touch (ADR-1362).
    Hit nearest_moving(Vec3 p, int rings, const std::array<float, kMotionFeatures>& mf, float w) const {
        Hit best;
        float best_cost = std::numeric_limits<float>::infinity();
        const int cx = int(std::floor((p.x - lo.x) / cell)), cy = int(std::floor((p.y - lo.y) / cell)),
                  cz = int(std::floor((p.z - lo.z) / cell));
        for (int r = 0; r <= rings; ++r) {
            if (best.tri != ~0u && float(r - 1) * cell > std::sqrt(best_cost)) break;
            for (int z = cz - r; z <= cz + r; ++z)
                for (int y = cy - r; y <= cy + r; ++y)
                    for (int x = cx - r; x <= cx + r; ++x) {
                        if (std::max({std::abs(x - cx), std::abs(y - cy), std::abs(z - cz)}) != r) continue;
                        if (x < 0 || y < 0 || z < 0 || x >= nx || y >= ny || z >= nz) continue;
                        const std::size_t c = (std::size_t(z) * std::size_t(ny) + std::size_t(y)) * std::size_t(nx) + std::size_t(x);
                        for (std::uint32_t k = start[c]; k < start[c + 1]; ++k) {
                            const std::uint32_t ti = items[k];
                            const auto& T = t[ti];
                            const auto b = closest_bary(p, v[T[0]], v[T[1]], v[T[2]]);
                            const Vec3 q = v[T[0]] * b[0] + v[T[1]] * b[1] + v[T[2]] * b[2];
                            const float d = math::length(q - p);
                            float m2 = 0;
                            for (std::size_t j = 0; j < kMotionFeatures; ++j) {
                                const float g = f[T[0]][j] * b[0] + f[T[1]][j] * b[1] + f[T[2]][j] * b[2];
                                m2 += (g - mf[j]) * (g - mf[j]);
                            }
                            const float cost = d * d + w * w * m2;
                            if (cost < best_cost) best_cost = cost, best = {ti, b, d};
                        }
                    }
        }
        return best;
    }
    // Nearest skin point within `rings` cells of p.
    Hit nearest(Vec3 p, int rings) const {
        Hit best;
        const int cx = int(std::floor((p.x - lo.x) / cell)), cy = int(std::floor((p.y - lo.y) / cell)),
                  cz = int(std::floor((p.z - lo.z) / cell));
        for (int r = 0; r <= rings; ++r) {
            // Every triangle in ring r is at least (r - 1) cells away.
            if (best.tri != ~0u && best.dist < float(r - 1) * cell) break;
            for (int z = cz - r; z <= cz + r; ++z)
                for (int y = cy - r; y <= cy + r; ++y)
                    for (int x = cx - r; x <= cx + r; ++x) {
                        if (std::max({std::abs(x - cx), std::abs(y - cy), std::abs(z - cz)}) != r) continue;
                        if (x < 0 || y < 0 || z < 0 || x >= nx || y >= ny || z >= nz) continue;
                        const std::size_t c = (std::size_t(z) * std::size_t(ny) + std::size_t(y)) * std::size_t(nx) + std::size_t(x);
                        for (std::uint32_t k = start[c]; k < start[c + 1]; ++k) {
                            const std::uint32_t ti = items[k];
                            const auto& T = t[ti];
                            const auto b = closest_bary(p, v[T[0]], v[T[1]], v[T[2]]);
                            const Vec3 q = v[T[0]] * b[0] + v[T[1]] * b[1] + v[T[2]] * b[2];
                            const float d = math::length(q - p);
                            if (d < best.dist) best = {ti, b, d};
                        }
                    }
        }
        return best;
    }
};

const GnmSkin& gnm_skin() {
    static const GnmSkin S = [] {
        GnmSkin s;
        const gnm::Head h = gnm::generate({});
        s.v = gnm::evaluate({});
        {
            constexpr std::array<std::string_view, kMotionFeatures> kNames = {"jaw_drop", "eyes_closed_l", "eyes_closed_r"};
            s.f.assign(s.v.size(), {});
            for (std::size_t j = 0; j < kMotionFeatures; ++j) {
                const int e = gnm::expression_index(kNames[j]);
                if (e < 0) continue;
                gnm::Params gp;
                gp.expression.assign(gnm::kExpressionCount, 0.0f);
                gp.expression[std::size_t(e)] = 1.0f;
                const std::vector<Vec3> V = gnm::evaluate(gp);
                for (std::size_t i = 0; i < V.size(); ++i) s.f[i][j] = math::length(V[i] - s.v[i]);
            }
        }
        const auto r2s = gnm::render_to_source();
        for (const gnm::Component& c : h.components) {
            if (c.name != "skin") continue;
            for (std::uint32_t i = c.first_index; i + 2 < c.first_index + c.index_count; i += 3)
                s.t.push_back({r2s[h.indices[i]], r2s[h.indices[i + 1]], r2s[h.indices[i + 2]]});
        }
        s.n.assign(s.v.size(), Vec3{});
        s.tn.resize(s.t.size());
        Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
        for (std::size_t i = 0; i < s.t.size(); ++i) {
            const auto& T = s.t[i];
            const Vec3 fn = math::cross(s.v[T[1]] - s.v[T[0]], s.v[T[2]] - s.v[T[0]]);
            s.tn[i] = math::normalize(fn);
            for (std::uint32_t k : T) {
                s.n[k] += fn;
                lo = math::min(lo, s.v[k]);
                hi = math::max(hi, s.v[k]);
            }
        }
        for (Vec3& n : s.n) n = math::normalize(n);
        // Motion signatures over each shape's largest skin motion.
        std::array<float, kMotionFeatures> most{};
        for (const auto& T : s.t)
            for (std::uint32_t k : T)
                for (std::size_t j = 0; j < kMotionFeatures; ++j) most[j] = std::max(most[j], s.f[k][j]);
        for (auto& fv : s.f)
            for (std::size_t j = 0; j < kMotionFeatures; ++j) fv[j] = most[j] > 1e-6f ? std::min(1.0f, fv[j] / most[j]) : 0.0f;
        s.lo = lo - Vec3{s.cell, s.cell, s.cell};
        const Vec3 ext = hi - s.lo + Vec3{s.cell, s.cell, s.cell};
        s.nx = int(ext.x / s.cell) + 1, s.ny = int(ext.y / s.cell) + 1, s.nz = int(ext.z / s.cell) + 1;
        const std::size_t ncell = std::size_t(s.nx) * std::size_t(s.ny) * std::size_t(s.nz);
        std::vector<std::vector<std::uint32_t>> bins(ncell);
        for (std::size_t i = 0; i < s.t.size(); ++i) {
            const auto& T = s.t[i];
            const Vec3 a = math::min(math::min(s.v[T[0]], s.v[T[1]]), s.v[T[2]]);
            const Vec3 b = math::max(math::max(s.v[T[0]], s.v[T[1]]), s.v[T[2]]);
            const int x0 = int((a.x - s.lo.x) / s.cell), x1 = int((b.x - s.lo.x) / s.cell);
            const int y0 = int((a.y - s.lo.y) / s.cell), y1 = int((b.y - s.lo.y) / s.cell);
            const int z0 = int((a.z - s.lo.z) / s.cell), z1 = int((b.z - s.lo.z) / s.cell);
            for (int z = z0; z <= z1; ++z)
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x)
                        bins[(std::size_t(z) * std::size_t(s.ny) + std::size_t(y)) * std::size_t(s.nx) + std::size_t(x)].push_back(
                            std::uint32_t(i));
        }
        s.start.assign(ncell + 1, 0);
        for (std::size_t c = 0; c < ncell; ++c) s.start[c + 1] = s.start[c] + std::uint32_t(bins[c].size());
        s.items.reserve(s.start[ncell]);
        for (const auto& b : bins) s.items.insert(s.items.end(), b.begin(), b.end());
        s.joints = h.joints;
        const auto jn = gnm::joint_names();
        for (std::size_t j = 0; j < jn.size(); ++j) {
            if (jn[j] == "Eye.L") s.eye_l = int(j);
            if (jn[j] == "Eye.R") s.eye_r = int(j);
        }
        return s;
    }();
    return S;
}

} // namespace

GnmTransfer build_gnm_transfer(std::span<const Vec3> rest, std::span<const float> head_w, std::span<const std::uint32_t> tri,
                               Vec3 eye_l, Vec3 eye_r, std::span<const std::array<float, kMotionFeatures>> motion) {
    GnmTransfer T;
    const GnmSkin& G = gnm_skin();
    if (G.t.empty() || G.eye_l < 0 || G.eye_r < 0 || rest.size() != head_w.size()) return T;
    const std::size_t np = rest.size();
    // Position normals and the one-ring of the head positions.
    std::vector<Vec3> pn(np, Vec3{});
    for (std::size_t i = 0; i + 2 < tri.size(); i += 3) {
        const std::uint32_t a = tri[i], b = tri[i + 1], c = tri[i + 2];
        if (a >= np || b >= np || c >= np) continue;
        const Vec3 fn = math::cross(rest[b] - rest[a], rest[c] - rest[a]);
        pn[a] += fn, pn[b] += fn, pn[c] += fn;
    }
    for (Vec3& n : pn) n = math::normalize(n);
    std::vector<std::int32_t> local(np, -1);
    for (std::size_t p = 0; p < np; ++p)
        if (head_w[p] > 0.0f) {
            local[p] = std::int32_t(T.pos.size());
            T.pos.push_back(std::uint32_t(p));
            T.head.push_back(head_w[p]);
        }
    if (T.pos.empty()) return T;
    {
        std::vector<std::vector<std::uint32_t>> ring(T.pos.size());
        for (std::size_t i = 0; i + 2 < tri.size(); i += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = tri[i + std::size_t(e)], b = tri[i + std::size_t((e + 1) % 3)];
                if (a >= np || b >= np || local[a] < 0 || local[b] < 0) continue;
                ring[std::size_t(local[a])].push_back(std::uint32_t(local[b]));
                ring[std::size_t(local[b])].push_back(std::uint32_t(local[a]));
            }
        T.nb_start.assign(T.pos.size() + 1, 0);
        for (std::size_t i = 0; i < ring.size(); ++i) {
            auto& r = ring[i];
            std::sort(r.begin(), r.end());
            r.erase(std::unique(r.begin(), r.end()), r.end());
            T.nb_start[i + 1] = T.nb_start[i] + std::uint32_t(r.size());
            T.nb.insert(T.nb.end(), r.begin(), r.end());
        }
    }

    // Initial similarity from the eyes: both models are +Y up and face +Z, metres.
    const Vec3 gl = G.joints[std::size_t(G.eye_l)], gr = G.joints[std::size_t(G.eye_r)];
    T.eye_spacing = math::length(eye_l - eye_r);
    float s = T.eye_spacing / std::max(1e-4f, math::length(gl - gr));
    float pitch = 0.0f;
    Vec3 off = (eye_l + eye_r) * 0.5f - (gl + gr) * (0.5f * s);

    // Samples: the fully weighted head (the skull, face and ears, not the neck).
    std::vector<std::uint32_t> samples;
    for (std::size_t i = 0; i < T.pos.size(); ++i)
        if (T.head[i] >= 0.999f && (i % 3) == 0) samples.push_back(std::uint32_t(i));
    struct Pair {
        Vec3 m, g;
        float d;
    };
    std::vector<Pair> pairs;
    for (int iter = 0; iter < 10; ++iter) {
        const float c = std::cos(pitch), sn = std::sin(pitch);
        pairs.clear();
        for (const std::uint32_t i : samples) {
            const Vec3 m = rest[T.pos[i]];
            const Vec3 q = rot_x((m - off) / s, c, -sn); // into GNM's frame
            const auto hit = G.nearest(q, 3);
            if (hit.tri == ~0u) continue;
            const auto& Tr = G.t[hit.tri];
            const Vec3 g = G.v[Tr[0]] * hit.bary[0] + G.v[Tr[1]] * hit.bary[1] + G.v[Tr[2]] * hit.bary[2];
            if (math::dot(rot_x(G.tn[hit.tri], c, sn), pn[T.pos[i]]) < 0.5f) continue;
            pairs.push_back({m, g, hit.dist * s});
        }
        if (pairs.size() < 64) return T;
        // Trim the worst fifth (features the two heads do not share).
        std::vector<float> ds(pairs.size());
        for (std::size_t k = 0; k < pairs.size(); ++k) ds[k] = pairs[k].d;
        std::nth_element(ds.begin(), ds.begin() + std::ptrdiff_t(ds.size() * 4 / 5), ds.end());
        const float cut = std::min(ds[ds.size() * 4 / 5], 0.015f);
        std::erase_if(pairs, [&](const Pair& p) { return p.d > cut; });
        if (pairs.size() < 64) return T;
        Vec3 mc{}, gc{};
        for (const Pair& p : pairs) mc += p.m, gc += p.g;
        mc = mc / float(pairs.size()), gc = gc / float(pairs.size());
        // Pitch by search (yaw and roll are zero by the models' symmetry), scale and offset closed form.
        float best_e = std::numeric_limits<float>::infinity(), best_p = pitch, best_s = s;
        for (int k = -80; k <= 80; ++k) {
            const float a = pitch + float(k) * (0.25f * 3.14159265f / 180.0f) * (iter < 3 ? 1.0f : 0.25f);
            const float ca = std::cos(a), sa = std::sin(a);
            double num = 0, den = 0;
            for (const Pair& p : pairs) {
                const Vec3 rg = rot_x(p.g - gc, ca, sa);
                num += math::dot(p.m - mc, rg);
                den += math::dot(rg, rg);
            }
            const float sc = den > 0 ? float(num / den) : s;
            double e = 0;
            for (const Pair& p : pairs) {
                const Vec3 r = (p.m - mc) - rot_x(p.g - gc, ca, sa) * sc;
                e += math::dot(r, r);
            }
            if (float(e) < best_e) best_e = float(e), best_p = a, best_s = sc;
        }
        pitch = best_p, s = best_s;
        off = mc - rot_x(gc, std::cos(pitch), std::sin(pitch)) * s;
    }
    T.scale = s, T.pitch = pitch, T.offset = off;

    // Correspondences for every head position.
    const float c = std::cos(pitch), sn = std::sin(pitch);
    T.src.resize(T.pos.size());
    T.bary.resize(T.pos.size());
    T.conf.assign(T.pos.size(), 0.0f);
    double e2 = 0;
    std::uint32_t trusted = 0, full = 0;
    for (std::size_t i = 0; i < T.pos.size(); ++i) {
        const Vec3 m = rest[T.pos[i]];
        const Vec3 q = rot_x((m - off) / s, c, -sn);
        const auto hit = motion.size() == rest.size() ? G.nearest_moving(q, 2, motion[T.pos[i]], kMotionWeight) : G.nearest(q, 3);
        if (hit.tri == ~0u) {
            T.src[i] = {0, 0, 0};
            T.bary[i] = {1, 0, 0};
            continue;
        }
        T.src[i] = G.t[hit.tri];
        T.bary[i] = hit.bary;
        const float d_mm = hit.dist * s * 1000.0f;
        const float facing = math::dot(rot_x(G.tn[hit.tri], c, sn), pn[T.pos[i]]);
        T.conf[i] = (1.0f - smoothstep(3.0f, 12.0f, d_mm)) * smoothstep(0.2f, 0.6f, facing);
        if (T.head[i] >= 0.999f) {
            ++full;
            if (T.conf[i] >= 0.5f) {
                ++trusted;
                e2 += double(d_mm) * d_mm;
            }
        }
    }
    T.fit.positions = std::uint32_t(T.pos.size());
    T.fit.coverage = full ? float(trusted) / float(full) : 0.0f;
    T.fit.rms_mm = trusted ? float(std::sqrt(e2 / trusted)) : 0.0f;
    T.fit.scale = s;
    T.fit.pitch_deg = pitch * 180.0f / 3.14159265f;
    T.ok = true;
    return T;
}

namespace {

// GNM per-source-vertex offsets `delta` carried onto the transfer's MIMIC positions: rotated and
// scaled by `s` into MIMIC's frame, untrusted positions filled from their neighbours, not yet
// faded by the head weight.
std::vector<Vec3> carry(const GnmTransfer& T, std::span<const Vec3> delta, float s) {
    const float c = std::cos(T.pitch), sn = std::sin(T.pitch);
    const std::size_t n = T.pos.size();
    std::vector<Vec3> own(n), d(n), next(n);
    for (std::size_t i = 0; i < n; ++i) {
        Vec3 g{};
        for (int k = 0; k < 3; ++k) g += delta[T.src[i][std::size_t(k)]] * T.bary[i][std::size_t(k)];
        own[i] = rot_x(g, c, sn) * s;
        d[i] = own[i] * T.conf[i];
    }
    // Positions without a trusted correspondence (mouth cavity, socket, ear backs) take the
    // smoothed offsets of their neighbours; trusted ones keep their own.
    for (int pass = 0; pass < 48; ++pass) {
        for (std::size_t i = 0; i < n; ++i) {
            const float w = T.conf[i];
            Vec3 avg{};
            const std::uint32_t b = T.nb_start[i], e = T.nb_start[i + 1];
            if (e > b) {
                for (std::uint32_t k = b; k < e; ++k) avg += d[T.nb[k]];
                avg = avg / float(e - b);
            } else {
                avg = d[i];
            }
            next[i] = own[i] * w + avg * (1.0f - w);
        }
        d.swap(next);
    }
    return d;
}

} // namespace

bool apply_gnm_identity(const GnmTransfer& T, std::span<const float> coeffs, std::vector<Vec3>& P, Vec3& eye_l, Vec3& eye_r) {
    if (!T.ok) return false;
    std::vector<float> id(gnm::kIdentityCount, 0.0f);
    bool any = false;
    for (std::size_t i = 0; i < id.size() && i < coeffs.size(); ++i) {
        const float v = coeffs[i];
        id[i] = std::isfinite(v) ? std::clamp(v, -mimic::kGnmLimit, mimic::kGnmLimit) : 0.0f;
        any |= id[i] != 0.0f;
    }
    if (!any) return false;
    const GnmSkin& G = gnm_skin();
    gnm::Params gp;
    gp.identity = id;
    std::vector<Vec3> V = gnm::evaluate(gp);
    for (std::size_t v = 0; v < V.size(); ++v) V[v] = V[v] - G.v[v];
    // Scaled to this face: the template's similarity times the eye spacing ratio.
    const float now = math::length(eye_l - eye_r);
    const float s = T.scale * (T.eye_spacing > 1e-4f && now > 1e-4f ? now / T.eye_spacing : 1.0f);
    const std::vector<Vec3> d = carry(T, V, s);
    for (std::size_t i = 0; i < d.size(); ++i) P[T.pos[i]] += d[i] * T.head[i];
    const float c = std::cos(T.pitch), sn = std::sin(T.pitch);
    const auto J = gnm::rest_joints(id);
    eye_l += rot_x(J[std::size_t(G.eye_l)] - G.joints[std::size_t(G.eye_l)], c, sn) * s;
    eye_r += rot_x(J[std::size_t(G.eye_r)] - G.joints[std::size_t(G.eye_r)], c, sn) * s;
    return true;
}

std::vector<std::vector<Vec3>> gnm_expression_offsets(const GnmTransfer& T) {
    std::vector<std::vector<Vec3>> out;
    if (!T.ok) return out;
    const GnmSkin& G = gnm_skin();
    out.resize(gnm::kExpressionCount);
    gnm::Params gp;
    gp.expression.assign(gnm::kExpressionCount, 0.0f);
    for (std::size_t e = 0; e < gnm::kExpressionCount; ++e) {
        gp.expression[e] = 1.0f;
        std::vector<Vec3> V = gnm::evaluate(gp);
        gp.expression[e] = 0.0f;
        for (std::size_t v = 0; v < V.size(); ++v) V[v] = V[v] - G.v[v];
        out[e] = carry(T, V, T.scale);
        for (std::size_t i = 0; i < out[e].size(); ++i) out[e][i] = out[e][i] * T.head[i];
    }
    return out;
}

} // namespace gamut::anatomy::detail
