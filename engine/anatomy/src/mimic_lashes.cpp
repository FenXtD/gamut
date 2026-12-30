// SPDX-License-Identifier: Apache-2.0
// MIMIC eyelashes (ADR-0614). Each lash is a tapered ribbon of four segments grown from the
// anterior lid margin: the root sits just outside the lid-opening rim, the lash leaves along a
// mix of the eyeball's outward radial and the lid's "away from the opening" direction, curls
// away from the opening, fans out toward the lateral canthus and gathers into small clumps.
// Lengths follow the usual adult profile (upper about 3-9 mm, shortest at the inner corner and longest just past mid-lid, ADR-1571, ADR-1602; lower 1-3 mm).
// The layout is a fixed pseudo-random pattern, so topology and UVs are the same on every body.
// Everything is expressed in the frame (tangent along the rim, eyeball radial, lid direction)
// and regrown from the moved rim in expressions, so a blink turns the lashes with the lid.
#include "gamut/anatomy/mimic.hpp"
#include "lashes_internal.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gamut::anatomy::detail {
namespace {

using math::Vec3;

constexpr int kSegments = 4;                     // per lash
constexpr int kLashVerts = 2 * (kSegments + 1);  // per lash
constexpr int kUpperFront = 75, kUpperBack = 45, kLower = 40;
constexpr int kPerEye = kUpperFront + kUpperBack + kLower;

float frand(std::uint32_t& s) {
    s = s * 1664525u + 1013904223u;
    return float(s >> 8) / float(1u << 24);
}

Vec3 rotate_toward(Vec3 a, Vec3 b, float angle) { // rotate unit a toward unit b (b not parallel)
    const Vec3 bp = math::normalize(b - a * math::dot(a, b));
    return a * std::cos(angle) + bp * std::sin(angle);
}

// The rim split into the upper and lower lid arcs, each ordered medial -> lateral, as rim-list
// indices with their arc-length parameter (from the rest rim).
struct Arcs {
    std::array<std::vector<std::size_t>, 2> idx; // 0 upper, 1 lower
    std::array<std::vector<float>, 2> t;
    bool ok{false};
};

Arcs split(const std::vector<Vec3>& rp, int side) {
    Arcs a;
    const std::size_t n = rp.size();
    if (n < 8) return a;
    std::size_t lo = 0, hi = 0;
    for (std::size_t i = 1; i < n; ++i) {
        if (rp[i].x < rp[lo].x) lo = i;
        if (rp[i].x > rp[hi].x) hi = i;
    }
    // Side 0 is the +x eye: its medial canthus is the smaller x.
    const std::size_t medial = side == 0 ? lo : hi, lateral = side == 0 ? hi : lo;
    std::array<std::vector<std::size_t>, 2> path;
    for (int dir = 0; dir < 2; ++dir) {
        std::size_t i = medial;
        path[std::size_t(dir)].push_back(i);
        while (i != lateral) {
            i = dir == 0 ? (i + 1) % n : (i + n - 1) % n;
            path[std::size_t(dir)].push_back(i);
        }
    }
    const auto mean_y = [&](const std::vector<std::size_t>& p) {
        float s = 0;
        for (const std::size_t i : p) s += rp[i].y;
        return s / float(p.size());
    };
    const bool first_upper = mean_y(path[0]) > mean_y(path[1]);
    a.idx[0] = path[first_upper ? 0 : 1];
    a.idx[1] = path[first_upper ? 1 : 0];
    for (int k = 0; k < 2; ++k) {
        std::vector<float>& t = a.t[std::size_t(k)];
        t.assign(a.idx[std::size_t(k)].size(), 0.0f);
        for (std::size_t j = 1; j < t.size(); ++j)
            t[j] = t[j - 1] + math::length(rp[a.idx[std::size_t(k)][j]] - rp[a.idx[std::size_t(k)][j - 1]]);
        if (t.back() <= 0) return a;
        for (float& x : t) x /= t.back();
    }
    a.ok = true;
    return a;
}

struct Lash {
    int arc;      // 0 upper, 1 lower
    float at;     // arc parameter (0 medial .. 1 lateral)
    float length; // m, at unit eye scale (12 mm radius)
    float lift;   // initial angle from the radial toward the lid direction (rad)
    float curl;   // extra turn toward the lid direction over the length (rad)
    float lean;   // lateral lean (fraction of the tangent)
    float row;    // root offset along the lid direction (m, unit scale)
    float width;  // root width (m, unit scale)
    int leader;   // layout index of the lash this one clumps onto (itself for leaders and strays)
    float pull;   // how far the tip is drawn onto the leader (0 .. 1)
};

const std::array<std::vector<Lash>, 2>& layout() {
    static const std::array<std::vector<Lash>, 2> L = [] {
        std::array<std::vector<Lash>, 2> out;
        for (int side = 0; side < 2; ++side) {
            std::uint32_t s = 0x1A5Fu + 977u * std::uint32_t(side);
            std::vector<Lash>& v = out[std::size_t(side)];
            // ADR-1532: lashes stick together in clumps of 3-7 whose tips converge onto the
            // clump's middle lash (the spiky clusters that make a real lash line read dark),
            // and about one in sixteen is a stray that crosses its neighbours.
            const auto add_row = [&](int arc, int count, float a0, float a1, float row, float len_scale, bool join_front) {
                const std::size_t first = v.size();
                float clump_lift = 0, clump_lean = 0;
                int left = 0, leader = 0;
                for (int i = 0; i < count; ++i) {
                    if (left == 0) {
                        left = 3 + int(frand(s) * 5.0f);
                        leader = int(first) + std::min(i + left / 2, count - 1);
                        clump_lift = (frand(s) - 0.5f) * 0.30f, clump_lean = (frand(s) - 0.5f) * 0.16f;
                    }
                    --left;
                    Lash l{};
                    l.arc = arc;
                    l.at = std::clamp(a0 + (a1 - a0) * (float(i) + 0.5f + 0.6f * (frand(s) - 0.5f)) / float(count), 0.0f, 1.0f);
                    const float a = l.at;
                    float len;
                    if (arc == 0) {
                        // ADR-1571: about 5 mm at the inner corner, 8.5 mm just past mid-lid and 4 mm at the
                        // outer corner (was 7, 8.8 and 5.3 mm: the inner lashes reached across to the nose).
                        len = 0.0030f + 0.0045f * std::sin(3.14159f * std::pow(a, 0.9f)); // ADR-1602: 3-7.5 mm (was 3.5-8.8)
                        // Forward out of the lid, then a strong upward curl over the outer half
                        // (the radial at the upper margin already tilts up ~30 degrees).
                        // ADR-1602: out toward the viewer first (0.1 rad below the radial), then a gentle
                        // upward curl, so from the front the fringe is short and dense (lift 0 + curl 0.6 fanned
                        // the tips ~64 degrees up: a doll-like ring of separate spikes).
                        l.lift = -0.10f + clump_lift + 0.10f * (frand(s) - 0.5f);
                        l.curl = 0.45f + 0.20f * (frand(s) - 0.5f);
                    } else {
                        len = 0.0013f + 0.0013f * std::sin(3.14159f * a); // ADR-1602: 1.3-2.6 mm (was 1.8-3.4: whiskers)
                        l.lift = 0.10f + clump_lift + 0.1f * (frand(s) - 0.5f);
                        l.curl = 0.25f + 0.15f * (frand(s) - 0.5f);
                    }
                    l.length = len * len_scale * (0.82f + 0.36f * frand(s));
                    l.lean = (a - 0.3f) * 0.3f + clump_lean; // ADR-1571: a narrower fan, inner lashes upright (was (a - 0.45) * 0.55)
                    l.row = row;
                    l.width = arc == 0 ? 0.00017f : 0.00007f; // ADR-1580: upper root 0.17 mm (was 0.13) so the fringe reads dark
                    l.leader = leader;
                    l.pull = (arc == 0 ? 0.70f : 0.35f) + 0.20f * frand(s); // ADR-1571: upper clumps tighter (was 0.55)
                    if (frand(s) < 0.0625f) l.lean += (frand(s) - 0.5f) * 0.6f, l.pull = 0;
                    v.push_back(l);
                }
                if (join_front) // the back row clumps onto the nearest front-row leader
                    for (std::size_t i = first; i < v.size(); ++i) {
                        if (v[i].pull == 0) continue;
                        std::size_t best = 0;
                        float bd = 1e9f;
                        for (std::size_t j = 0; j < first; ++j)
                            if (v[j].arc == v[i].arc && v[j].leader == int(j) && std::abs(v[j].at - v[i].at) < bd)
                                bd = std::abs(v[j].at - v[i].at), best = j;
                        v[i].leader = int(best);
                    }
                for (std::size_t i = first; i < v.size(); ++i)
                    if (v[i].leader == int(i)) v[i].pull = 0;
            };
            // ADR-1571: the lash rows start at the lacrimal punctum, about a sixth of the way along the
            // lid (was a tenth: lashes grew on the caruncle side of it).
            add_row(0, kUpperFront, 0.15f, 0.97f, 0.0006f, 1.0f, false);
            add_row(0, kUpperBack, 0.19f, 0.94f, 0.0009f, 0.85f, true);
            add_row(1, kLower, 0.22f, 0.94f, 0.0002f, 1.0f, false); // ADR-1602: roots at the margin (was 0.6 mm out)
        }
        return out;
    }();
    return L;
}

// Rim point and tangent at arc parameter `at`, from rim positions `rp`.
void on_arc(const Arcs& A, int arc, const std::vector<Vec3>& rp, float at, Vec3& p, Vec3& t, std::size_t& nearest) {
    const std::vector<std::size_t>& idx = A.idx[std::size_t(arc)];
    const std::vector<float>& ts = A.t[std::size_t(arc)];
    std::size_t j = std::size_t(std::upper_bound(ts.begin(), ts.end(), at) - ts.begin());
    j = std::clamp<std::size_t>(j, 1, ts.size() - 1);
    const float f = std::clamp((at - ts[j - 1]) / std::max(1e-6f, ts[j] - ts[j - 1]), 0.0f, 1.0f);
    const Vec3 a = rp[idx[j - 1]], b = rp[idx[j]];
    p = a + (b - a) * f;
    t = math::normalize(b - a);
    nearest = f < 0.5f ? idx[j - 1] : idx[j];
}

// Grows one eye's lashes from rim positions `rp`; `rest` gives the arc split and the sign of the
// lid direction (so the frame keeps its orientation when the lid turns).
void grow(int side, const std::vector<Vec3>& rest, const std::vector<Vec3>& rp, Vec3 c, float r, std::vector<Vec3>& pos,
          std::vector<Vec3>& nrm, std::vector<std::size_t>* root_rim) {
    const Arcs A = split(rest, side);
    const float s = r / 0.012f;
    pos.clear(), nrm.clear();
    if (root_rim) root_rim->clear();
    const std::vector<Lash>& L = layout()[std::size_t(side)];
    // Centre lines first, so each lash can be drawn onto its clump leader's.
    std::vector<std::array<Vec3, kSegments + 1>> line(L.size());
    std::vector<Vec3> rads(L.size());
    std::vector<std::size_t> nears(L.size());
    if (!A.ok) return;
    for (std::size_t i = 0; i < L.size(); ++i) {
        const Lash& l = L[i];
        Vec3 p, t, p0, t0;
        std::size_t near0 = 0;
        on_arc(A, l.arc, rp, l.at, p, t, nears[i]);
        on_arc(A, l.arc, rest, l.at, p0, t0, near0);
        // Lid direction: perpendicular to the radial and the rim, pointing away from the opening
        // (up on the upper lid, down on the lower) in the rest pose.
        const Vec3 rad0 = math::normalize(p0 - c), rad = math::normalize(p - c);
        const Vec3 u0 = math::normalize(math::cross(rad0, t0));
        const float sign = (l.arc == 0) == (u0.y > 0) ? 1.0f : -1.0f;
        const Vec3 u = math::normalize(math::cross(rad, t)) * sign;
        const Vec3 lateral = t; // arcs run medial -> lateral
        const Vec3 root = p + u * (0.00015f * s) + rad * ((l.row + 0.0002f) * s);
        Vec3 dir = rotate_toward(rad, u, l.lift);
        dir = math::normalize(dir + lateral * l.lean);
        const float seg = l.length * s / float(kSegments);
        rads[i] = rad;
        Vec3 q = root;
        for (int k = 0; k <= kSegments; ++k) {
            const float sk = float(k) / float(kSegments);
            line[i][std::size_t(k)] = q;
            if (k < kSegments) q = q + math::normalize(rotate_toward(dir, u, l.curl * (sk + 0.5f / float(kSegments)))) * seg;
        }
    }
    for (std::size_t i = 0; i < L.size(); ++i) {
        const Lash& l = L[i];
        std::array<Vec3, kSegments + 1> q = line[i];
        if (l.pull > 0) {
            const std::array<Vec3, kSegments + 1>& m = line[std::size_t(l.leader)];
            for (int k = 1; k <= kSegments; ++k) {
                const float sk = float(k) / float(kSegments);
                const float f = l.pull * std::pow(sk, 1.6f);
                // Converge onto the leader at the same fraction of this lash's own length.
                q[std::size_t(k)] = q[std::size_t(k)] + (m[std::size_t(k)] - q[std::size_t(k)]) * f;
            }
        }
        const Vec3 rad = rads[i];
        for (int k = 0; k <= kSegments; ++k) {
            const float sk = float(k) / float(kSegments);
            const std::size_t kk = std::size_t(k);
            const Vec3 d = math::normalize(k < kSegments ? q[kk + 1] - q[kk] : q[kk] - q[kk - 1]);
            const Vec3 side_v = math::normalize(math::cross(d, rad)); // across the lash, along the lid
            const float w = l.width * s * (1.0f - 0.85f * sk) * 0.5f;
            Vec3 n = math::normalize(math::cross(side_v, d));
            if (math::dot(n, rad) < 0) n = n * -1.0f;
            pos.push_back(q[kk] - side_v * w);
            pos.push_back(q[kk] + side_v * w);
            nrm.push_back(n);
            nrm.push_back(n);
            if (root_rim) root_rim->push_back(nears[i]), root_rim->push_back(nears[i]);
        }
    }
}

std::vector<Vec3> rim_positions(const Body& body, const std::vector<std::uint32_t>& rim) {
    std::vector<Vec3> v(rim.size());
    for (std::size_t i = 0; i < rim.size(); ++i) v[i] = body.positions[rim[i]];
    return v;
}

const BodyPart* find_part(const Body& body, const char* name) {
    for (const BodyPart& p : body.parts)
        if (p.name == name) return &p;
    return nullptr;
}

} // namespace

void mimic_add_lashes(Body& body, const LashRig& rig) {
    std::vector<std::uint32_t> idx;
    std::vector<Vec3> pos, nrm;
    std::vector<std::size_t> roots;
    for (int side = 0; side < 2; ++side) {
        const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
        const std::vector<Vec3> rp = rim_positions(body, rim);
        grow(side, rp, rp, rig.centre[std::size_t(side)], rig.radius[std::size_t(side)], pos, nrm, &roots);
        if (pos.size() != std::size_t(kPerEye * kLashVerts)) return; // rim not usable: no lashes at all
        const std::uint32_t v0 = std::uint32_t(body.positions.size());
        for (std::size_t i = 0; i < pos.size(); ++i) {
            const std::uint32_t from = rim[roots[i]];
            body.positions.push_back(pos[i]);
            body.normals.push_back(nrm[i]);
            const int k = int(i % std::size_t(kLashVerts)) / 2;
            body.uvs.push_back({float(k) / float(kSegments), (i % 2) ? 1.0f : 0.0f});
            body.skin_joints.push_back(body.skin_joints[from]);
            body.skin_weights.push_back(body.skin_weights[from]);
        }
        for (int l = 0; l < kPerEye; ++l) {
            const std::uint32_t b = v0 + std::uint32_t(l * kLashVerts);
            for (int k = 0; k < kSegments; ++k) {
                const std::uint32_t a0 = b + std::uint32_t(2 * k), a1 = a0 + 1, b0 = a0 + 2, b1 = a0 + 3;
                // Wind to match the stored normal.
                const Vec3 g = math::cross(body.positions[a1] - body.positions[a0], body.positions[b0] - body.positions[a0]);
                if (math::dot(g, body.normals[a0]) >= 0) idx.insert(idx.end(), {a0, a1, b0, a1, b1, b0});
                else idx.insert(idx.end(), {a0, b0, a1, a1, b0, b1});
            }
        }
    }
    BodyPart part;
    part.name = "eye_lashes";
    part.first_index = std::uint32_t(body.indices.size());
    part.index_count = std::uint32_t(idx.size());
    part.base_color = {0.018f, 0.014f, 0.012f, 1};
    part.roughness = 0.45f;
    part.double_sided = true;
    body.indices.insert(body.indices.end(), idx.begin(), idx.end());
    body.parts.push_back(std::move(part));
}

void coat_lash(math::Vec3* lash, float amount) {
    using math::Vec3;
    const float widen = 1.0f + 1.2f * amount, lengthen = 1.0f + 0.35f * amount;
    const Vec3 root = (lash[0] + lash[1]) * 0.5f;
    for (int k = 0; k <= kSegments; ++k) {
        Vec3& a = lash[2 * k];
        Vec3& b = lash[2 * k + 1];
        const Vec3 m = (a + b) * 0.5f, half = (b - a) * 0.5f;
        // Mascara coats the base most: the ribbon widens there and tapers to the tip.
        const float w = 1.0f + (widen - 1.0f) * (1.0f - 0.5f * float(k) / float(kSegments));
        const Vec3 mn = root + (m - root) * lengthen;
        a = mn - half * w;
        b = mn + half * w;
    }
}

void mimic_lash_expressions(const Body& body, const LashRig& rig, std::vector<Expression>& out) {
    const BodyPart* lashes = find_part(body, "eye_lashes");
    if (!lashes || !lashes->index_count) return;
    std::uint32_t v0 = std::numeric_limits<std::uint32_t>::max();
    for (std::uint32_t i = 0; i < lashes->index_count; ++i) v0 = std::min(v0, body.indices[lashes->first_index + i]);
    std::vector<Vec3> pos, nrm;
    for (Expression& x : out) {
        for (int side = 0; side < 2; ++side) {
            const std::vector<std::uint32_t>& rim = rig.rim[std::size_t(side)];
            const std::vector<Vec3> rest = rim_positions(body, rim);
            std::vector<Vec3> moved = rest;
            bool any = false;
            for (std::size_t i = 0; i < rim.size(); ++i) {
                const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), rim[i]);
                if (it != x.indices.end() && *it == rim[i]) {
                    const Vec3 d = x.position_deltas[std::size_t(it - x.indices.begin())];
                    moved[i] = rest[i] + d;
                    any = any || math::length(d) > 1e-6f;
                }
            }
            if (!any) continue;
            grow(side, rest, moved, rig.centre[std::size_t(side)], rig.radius[std::size_t(side)], pos, nrm, nullptr);
            if (pos.size() != std::size_t(kPerEye * kLashVerts)) continue;
            if (body.mascara > 0) // the same coat as the rest lashes (ADR-1386)
                for (std::size_t l = 0; l < pos.size(); l += std::size_t(kLashVerts)) coat_lash(&pos[l], body.mascara);
            const std::uint32_t base = v0 + std::uint32_t(side * kPerEye * kLashVerts);
            for (std::size_t i = 0; i < pos.size(); ++i) {
                const std::uint32_t v = base + std::uint32_t(i);
                const Vec3 d = pos[i] - body.positions[v];
                if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-7f) continue;
                x.indices.push_back(v);
                x.position_deltas.push_back(d);
                if (!x.normal_deltas.empty()) x.normal_deltas.push_back(nrm[i] - body.normals[v]);
            }
        }
    }
}

} // namespace gamut::anatomy::detail

namespace gamut::anatomy::mimic {

bool apply_mascara(Body& body, float amount) {
    using detail::kLashVerts;
    using detail::kSegments;
    using math::Vec3;
    amount = std::clamp(amount, 0.0f, 1.0f);
    BodyPart* part = nullptr;
    for (BodyPart& p : body.parts)
        if (p.name == "eye_lashes") part = &p;
    if (!part || amount <= 0 || part->index_count == 0) return false;
    // The lash vertices are one contiguous block of whole lashes (mimic_add_lashes).
    std::uint32_t v0 = std::numeric_limits<std::uint32_t>::max(), v1 = 0;
    for (std::uint32_t i = 0; i < part->index_count; ++i) {
        const std::uint32_t v = body.indices[part->first_index + i];
        v0 = std::min(v0, v), v1 = std::max(v1, v + 1);
    }
    if ((v1 - v0) % std::uint32_t(kLashVerts) != 0) return false;
    for (std::uint32_t l = v0; l < v1; l += std::uint32_t(kLashVerts)) detail::coat_lash(&body.positions[l], amount);
    body.mascara = std::clamp(body.mascara + amount, 0.0f, 1.0f);
    part->base_color = {part->base_color[0] * (1.0f - 0.7f * amount), part->base_color[1] * (1.0f - 0.7f * amount),
                        part->base_color[2] * (1.0f - 0.7f * amount), 1};
    part->roughness = 0.45f + 0.2f * amount;
    return true;
}

} // namespace gamut::anatomy::mimic
