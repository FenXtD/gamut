// SPDX-License-Identifier: Apache-2.0
// MIMIC scalp hair (ADR-0622): hair cards grown on the body's own scalp.
//
//  1. Scalp mask: per skin vertex, from the vertex's direction about a head centre placed from the
//     eyes. The hairline elevation is a function of azimuth through measured landmarks of this
//     body (forehead height on the midline, ear top), high at the forehead, with temples, narrow
//     sideburns in front of the ears, over the ears and low at the nape; ears are excluded. Edges
//     are soft (density fades over a few degrees), so the hairline thins out like real hair.
//  2. Distance field: a 5 mm signed-distance grid of the skin around the head, neck and
//     shoulders (exact point-triangle distances in a 2 cm band, the inside found by flood fill).
//  3. Growth: roots are Poisson-disc samples of the masked scalp in three layers (inner, middle,
//     outer). Each strand leaves the skin along the style's comb direction with some lift, bends
//     under gravity, is pushed out to its layer's shell (and, for short styles, held on it) by
//     the distance field, and is cut where the style's cut line says (bob at the chin, long hair
//     below the shoulders). Strands are resampled to equal segments.
//  4. Cards: each strand is a ribbon lying in the hair surface (its width axis is the strand
//     direction crossed with the distance-field normal), tapered toward the tip, textured with a
//     procedural strand atlas (8 card variants: anti-aliased wavy strands with ragged tips, darker
//     roots; alpha is coverage, RGB a brightness variation the part's colour multiplies).
// Cards are skinned rigidly to Head near the scalp and blend to Neck and Chest where long hair
// rests on the back and shoulders.
#include "gamut/anatomy/mimic.hpp"
#include "hair_internal.hpp"
#include "mimic_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <limits>
#include <memory>
#include <tuple>
#include <unordered_map>

namespace gamut::anatomy::mimic {
namespace {

using math::Vec3;

constexpr float kPi = 3.14159265f;

float frand(std::uint32_t& s) {
    s = s * 1664525u + 1013904223u;
    return float(s >> 8) / float(1u << 24);
}
float smooth(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
Vec3 unit_or(Vec3 v, Vec3 fb) {
    const float l = math::length(v);
    return l > 1e-9f ? v * (1.0f / l) : fb;
}
float closest_dist(Vec3 p, Vec3 a, Vec3 b, Vec3 c, Vec3& q) {
    // Ericson, Real-Time Collision Detection 5.1.5.
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return q = a, math::length(p - a);
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return q = b, math::length(p - b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return q = a + ab * (d1 / (d1 - d3)), math::length(p - q);
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return q = c, math::length(p - c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return q = a + ac * (d2 / (d2 - d6)), math::length(p - q);
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return q = b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))), math::length(p - q);
    const float den = 1.0f / (va + vb + vc);
    q = a + ab * (vb * den) + ac * (vc * den);
    return math::length(p - q);
}

// Head frame of a MIMIC body: eye midpoint, scale (interocular / 63 mm).
struct Frame {
    Vec3 eyes{};
    float mm{0.001f};
    bool ok{false};
};
Frame frame_of(const Body& body) {
    Frame F;
    Vec3 e[2]{};
    int found = 0;
    for (const Joint& j : body.joints) {
        if (j.name == "Eye.L") e[0] = j.world_position, ++found;
        if (j.name == "Eye.R") e[1] = j.world_position, ++found;
    }
    if (found != 2) return F;
    F.eyes = (e[0] + e[1]) * 0.5f;
    F.mm = std::abs(e[0].x - e[1].x) / 63.0f;
    F.ok = F.mm > 1e-5f;
    return F;
}
int joint_index(const Body& body, std::string_view n) {
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].name == n) return int(j);
    return -1;
}

// ---- Scalp mask ----------------------------------------------------------------------------

struct ScalpModel {
    Vec3 centre;       // spherical centre (world)
    float forehead{0}; // hairline elevation on the midline (degrees)
    float ear_top{0};  // elevation of the top of the ear (degrees)
    float ear_x{0};    // |x| beyond which a vertex near the ear band is ear (metres from the centre)
    float ear_top_mm{0}; // top of the ear above the eye line (head mm)
    float ear_cy{0}, ear_cz{0}, ear_maxx{0}; // ear centre (head mm) and lateral extreme
    float ear_ry{31.0f};                      // ear half-height (head mm)
};

ScalpModel scalp_model(const Body& body, const Frame& F) {
    ScalpModel S;
    const float mm = F.mm;
    S.centre = F.eyes + Vec3{0, 22.0f * mm, -78.0f * mm};
    const std::uint32_t nr = info().vertices;
    const auto elev = [&](Vec3 p) {
        const Vec3 d = p - S.centre;
        return std::atan2(d.y, std::hypot(d.x, d.z)) * 180.0f / kPi;
    };
    // Forehead hairline: 66 mm above the eye line on the midline (an average adult hairline).
    float best = 1e9f;
    S.forehead = 30.0f;
    for (std::uint32_t v = 0; v < nr; ++v) {
        const Vec3 q = (body.positions[v] - F.eyes) / mm;
        if (std::abs(q.x) > 4.0f || q.z < 0.0f) continue;
        const float err = std::abs(q.y - 66.0f);
        if (err < best) best = err, S.forehead = elev(body.positions[v]);
    }
    // Ears: the most lateral skin in the ear band; the ear top is the highest vertex within 12 mm
    // of that extreme.
    float maxx = 0;
    for (std::uint32_t v = 0; v < nr; ++v) {
        const Vec3 q = (body.positions[v] - F.eyes) / mm;
        if (q.y < -45.0f || q.y > 30.0f || q.z < -75.0f || q.z > 5.0f) continue;
        maxx = std::max(maxx, std::abs(q.x));
    }
    float top = -1e9f;
    for (std::uint32_t v = 0; v < nr; ++v) {
        const Vec3 q = (body.positions[v] - F.eyes) / mm;
        if (q.y < -45.0f || q.y > 30.0f || q.z < -75.0f || q.z > 5.0f || std::abs(q.x) < maxx - 12.0f) continue;
        top = std::max(top, q.y);
    }
    S.ear_top = elev(F.eyes + Vec3{maxx * mm, top * mm, -40.0f * mm});
    S.ear_x = (maxx - 9.0f) * mm;
    S.ear_top_mm = top;
    S.ear_maxx = maxx;
    // ADR-1540: the ear is the dense mesh at the side of the head (vertices a few mm apart; the
    // skull around it is ~15 mm per vertex). The lateral extreme alone also took the temples,
    // which are as wide as the ear on broad heads, and put the ear top 25 mm too high.
    std::vector<Vec3> side;
    for (std::uint32_t v = 0; v < nr; ++v) {
        const Vec3 q = (body.positions[v] - F.eyes) / mm;
        if (q.y < -60.0f || q.y > 40.0f || q.z < -110.0f || q.z > 5.0f || std::abs(q.x) < maxx - 14.0f) continue;
        side.push_back(Vec3{std::abs(q.x), q.y, q.z});
    }
    double sy = 0, sz = 0;
    int cnt = 0;
    float etop = -1e9f;
    for (const Vec3& a : side) {
        int near = 0;
        for (const Vec3& c : side) near += math::length(c - a) < 4.0f;
        if (near < 6) continue; // itself and at least five neighbours within 4 mm
        sy += a.y, sz += a.z, ++cnt, etop = std::max(etop, a.y);
    }
    if (cnt > 20) {
        S.ear_cy = float(sy / cnt), S.ear_cz = float(sz / cnt);
        S.ear_top_mm = etop;
        S.ear_ry = std::max(31.0f, etop - S.ear_cy + 3.0f);
    } else {
        for (std::uint32_t v = 0; v < nr; ++v) {
            const Vec3 q = (body.positions[v] - F.eyes) / mm;
            if (q.y < -45.0f || q.y > 30.0f || q.z < -75.0f || q.z > 5.0f || std::abs(q.x) < maxx - 6.0f) continue;
            sy += q.y, sz += q.z, ++cnt;
        }
        if (cnt) S.ear_cy = float(sy / cnt), S.ear_cz = float(sz / cnt);
        S.ear_top_mm = std::min(top, S.ear_cy + 30.0f);
    }
    S.ear_top = elev(F.eyes + Vec3{maxx * mm, S.ear_top_mm * mm, S.ear_cz * mm});
    return S;
}

// Hairline elevation (degrees) at azimuth a (degrees, 0 = front, 90 = side, 180 = back), raised or
// lowered by the groom's hairline and pulled back at the temples by its recession (ADR-0638).
float hairline(const ScalpModel& S, float a, const HairShape& g) {
    // ADR-1569: a real frontal hairline is never a smooth arc. It wanders a few millimetres over
    // 2-4 cm (macro-irregularity) and zig-zags about a millimetre every 4-6 mm (micro-irregularity,
    // the follicular units at the edge), and the two sides differ (hair-restoration surgeons
    // reproduce both because a regular line reads as artificial). Sums of incommensurate sines
    // of the signed azimuth (about 1.7 mm of scalp per degree at the forehead), so the left and
    // right differ and the line is the same on every platform.
    const float sa = a;
    const float irregular = 1.2f * std::sin(sa * 0.21f + 1.3f) + 0.8f * std::sin(sa * 0.47f + 0.4f) +
                            0.55f * std::sin(sa * 0.93f + 2.1f) + 0.45f * std::sin(sa * 1.9f + 0.7f) +
                            0.3f * std::sin(sa * 3.7f + 1.9f);
    a = std::abs(a);
    struct K {
        float a, e;
    };
    // Frontal hairline runs level to the outer eye corner (~30 deg), recedes slightly at the temples,
    // turns down in front of the ear into the sideburn, wraps over the ear and descends to the nape.
    const K k[] = {{0, S.forehead},       {24, S.forehead - 1},  {38, S.forehead - 5},  {50, S.forehead - 14},
                   {58, S.ear_top + 6},    {66, S.ear_top - 22},  {74, S.ear_top - 32},  {82, S.ear_top - 28},
                   {88, S.ear_top - 2},    {100, S.ear_top - 10}, {112, S.ear_top - 24}, {128, S.ear_top - 38},
                   {150, S.ear_top - 50},  {180, S.ear_top - 56}};
    float e = k[std::size(k) - 1].e;
    for (std::size_t i = 1; i < std::size(k); ++i)
        if (a <= k[i].a) {
            const float t = (a - k[i - 1].a) / (k[i].a - k[i - 1].a);
            e = k[i - 1].e + (k[i].e - k[i - 1].e) * smooth(0, 1, t);
            break;
        }
    // About 1.7 mm of scalp per degree at the forehead: +-7 deg is about +-12 mm.
    const float front = 1.0f - smooth(40.0f, 70.0f, a);
    e += 7.0f * g.hairline * front;
    // Strongest across the front and temples, fading over the ears and down the nape.
    e += irregular * (1.0f - 0.6f * smooth(50.0f, 90.0f, a));
    // Recession: an M-shaped hairline, the temples (~35 deg either side) going back first, then the
    // whole front as it deepens. 1 takes the temples back about 22 deg.
    const float r = std::clamp(g.recession, 0.0f, 1.0f);
    e += r * (22.0f * std::exp(-std::pow((a - 36.0f) / 15.0f, 2.0f)) + 6.0f * r * front);
    return e;
}

// The crown's thinning: 0 outside, up to 1 at the vertex-back of the head (whorl), its radius
// growing with the groom's crown value (ADR-0638).
float crown_loss(const ScalpModel& S, Vec3 p, float crown) {
    if (crown <= 0) return 0;
    const Vec3 d = unit_or(p - S.centre, Vec3{0, 1, 0});
    const Vec3 c = unit_or(Vec3{0, 1.0f, -0.55f}, Vec3{0, 1, 0});
    const float ang = std::acos(std::clamp(math::dot(d, c), -1.0f, 1.0f)) * 180.0f / kPi;
    const float r0 = 8.0f + 34.0f * crown, r1 = r0 + 10.0f + 8.0f * crown;
    return std::min(1.0f, crown * 1.6f) * smooth(r1, r0, ang);
}

float mask_at(const ScalpModel& S, const Frame& F, Vec3 p, const HairShape& g) {
    const Vec3 d = p - S.centre;
    const float az = std::atan2(d.x, d.z) * 180.0f / kPi, el = std::atan2(d.y, std::hypot(d.x, d.z)) * 180.0f / kPi;
    const float h = hairline(S, az, g);
    float m = smooth(h - 1.0f, h + 5.0f, el);
    // Ears and the face in front of the sideburns never grow scalp hair.
    const Vec3 q = (p - F.eyes) / F.mm;
    if (std::abs(q.x) > S.ear_maxx - 12.0f) { // the ear: an ellipse around its measured centre
        // ADR-1540: the ear's own size (about 60 x 35 mm); the wider ellipse it replaced also
        // shaved the skull above and behind the ear, 35 mm up the side of the head.
        const float ey = (q.y - S.ear_cy) / S.ear_ry, ez = (q.z - S.ear_cz) / 18.0f;
        m *= smooth(0.92f, 1.06f, std::sqrt(ey * ey + ez * ez));
    }
    if (q.z > 10.0f && q.y < 40.0f) m = 0;
    return m * (1.0f - crown_loss(S, p, g.crown));
}

// ---- Distance field ------------------------------------------------------------------------

struct Sdf {
    Vec3 origin;
    float cell{0.005f};
    int nx{0}, ny{0}, nz{0};
    std::vector<float> d;
    float band{0.02f};
    [[nodiscard]] float at(int x, int y, int z) const {
        x = std::clamp(x, 0, nx - 1), y = std::clamp(y, 0, ny - 1), z = std::clamp(z, 0, nz - 1);
        return d[(std::size_t(z) * std::size_t(ny) + std::size_t(y)) * std::size_t(nx) + std::size_t(x)];
    }
    [[nodiscard]] float sample(Vec3 p) const {
        const Vec3 g = (p - origin) / cell;
        const int x = int(std::floor(g.x)), y = int(std::floor(g.y)), z = int(std::floor(g.z));
        const float fx = g.x - float(x), fy = g.y - float(y), fz = g.z - float(z);
        float r = 0;
        for (int k = 0; k < 8; ++k) {
            const int dx = k & 1, dy = (k >> 1) & 1, dz = (k >> 2) & 1;
            r += at(x + dx, y + dy, z + dz) * (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy) * (dz ? fz : 1 - fz);
        }
        return r;
    }
    [[nodiscard]] Vec3 grad(Vec3 p) const {
        const float h = cell * 0.75f;
        return unit_or(Vec3{sample(p + Vec3{h, 0, 0}) - sample(p - Vec3{h, 0, 0}), sample(p + Vec3{0, h, 0}) - sample(p - Vec3{0, h, 0}),
                            sample(p + Vec3{0, 0, h}) - sample(p - Vec3{0, 0, h})},
                       Vec3{0, 1, 0});
    }
};

Sdf build_sdf(const Body& body, const Frame& F, float reach = 0) {
    Sdf S;
    const float s = F.mm; // metres per head millimetre
    S.cell = 5.0f * s;
    S.band = 4.0f * S.cell;
    const Vec3 lo = F.eyes + Vec3{-240.0f, -560.0f, -280.0f} * s, hi = F.eyes + Vec3{240.0f, 235.0f, 200.0f} * s;
    S.origin = lo;
    S.nx = int((hi.x - lo.x) / S.cell) + 1;
    S.ny = int((hi.y - lo.y) / S.cell) + 1;
    S.nz = int((hi.z - lo.z) / S.cell) + 1;
    const std::size_t n = std::size_t(S.nx) * std::size_t(S.ny) * std::size_t(S.nz);
    std::vector<float> ud(n, std::numeric_limits<float>::infinity());
    std::vector<float> sgn(n, 0.0f);
    const BodyPart& skin = body.parts[0];
    for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
        const Vec3 a = body.positions[body.indices[skin.first_index + t]], b = body.positions[body.indices[skin.first_index + t + 1]],
                   c = body.positions[body.indices[skin.first_index + t + 2]];
        const Vec3 tl = math::min(math::min(a, b), c) - Vec3{S.band, S.band, S.band}, th = math::max(math::max(a, b), c) + Vec3{S.band, S.band, S.band};
        if (th.x < lo.x || th.y < lo.y || th.z < lo.z || tl.x > hi.x || tl.y > hi.y || tl.z > hi.z) continue;
        const Vec3 fn = math::cross(b - a, c - a);
        const int x0 = std::max(0, int(std::ceil((tl.x - lo.x) / S.cell))), x1 = std::min(S.nx - 1, int(std::floor((th.x - lo.x) / S.cell)));
        const int y0 = std::max(0, int(std::ceil((tl.y - lo.y) / S.cell))), y1 = std::min(S.ny - 1, int(std::floor((th.y - lo.y) / S.cell)));
        const int z0 = std::max(0, int(std::ceil((tl.z - lo.z) / S.cell))), z1 = std::min(S.nz - 1, int(std::floor((th.z - lo.z) / S.cell)));
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const Vec3 p = lo + Vec3{float(x), float(y), float(z)} * S.cell;
                    Vec3 q;
                    const float dist = closest_dist(p, a, b, c, q);
                    const std::size_t i = (std::size_t(z) * std::size_t(S.ny) + std::size_t(y)) * std::size_t(S.nx) + std::size_t(x);
                    if (dist < ud[i]) {
                        ud[i] = dist;
                        sgn[i] = math::dot(p - q, fn) >= 0 ? 1.0f : -1.0f;
                    }
                }
    }
    // Far cells: flood fill from the boundary through cells that are not known to be inside.
    S.d.assign(n, -S.band);
    std::vector<char> outside(n, 0);
    std::deque<std::size_t> queue;
    const auto idx = [&](int x, int y, int z) { return (std::size_t(z) * std::size_t(S.ny) + std::size_t(y)) * std::size_t(S.nx) + std::size_t(x); };
    const auto push = [&](int x, int y, int z) {
        if (x < 0 || y < 0 || z < 0 || x >= S.nx || y >= S.ny || z >= S.nz) return;
        const std::size_t i = idx(x, y, z);
        if (outside[i] || (std::isfinite(ud[i]) && sgn[i] < 0)) return;
        outside[i] = 1;
        queue.push_back(i);
    };
    for (int z = 0; z < S.nz; ++z)
        for (int y = 0; y < S.ny; ++y)
            for (int x = 0; x < S.nx; ++x)
                if (x == 0 || y == 0 || z == 0 || x == S.nx - 1 || y == S.ny - 1 || z == S.nz - 1) push(x, y, z);
    while (!queue.empty()) {
        const std::size_t i = queue.front();
        queue.pop_front();
        if (std::isfinite(ud[i])) continue; // band cells are walls; they keep their own sign
        const int x = int(i % std::size_t(S.nx)), y = int(i / std::size_t(S.nx) % std::size_t(S.ny)), z = int(i / (std::size_t(S.nx) * std::size_t(S.ny)));
        push(x + 1, y, z), push(x - 1, y, z), push(x, y + 1, z), push(x, y - 1, z), push(x, y, z + 1), push(x, y, z - 1);
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (std::isfinite(ud[i])) S.d[i] = std::min(ud[i], S.band) * sgn[i];
        else S.d[i] = outside[i] ? S.band : -S.band;
    }
    if (reach > S.band) {
        // ADR-0638: voluminous styles (afro, big curls) need distances beyond the exact band. Outside
        // cells at the band's clamp take a chamfer distance (26-neighbour, two sweeps) from the band,
        // which is within a few percent of Euclidean and smooth enough for the hug and push.
        const float far = std::numeric_limits<float>::infinity();
        for (std::size_t i = 0; i < n; ++i)
            if (S.d[i] >= S.band * 0.999f && !std::isfinite(ud[i])) S.d[i] = far;
        const float w[4] = {0, S.cell, S.cell * 1.41421f, S.cell * 1.73205f};
        for (int pass = 0; pass < 2; ++pass) {
            const int st = pass == 0 ? 1 : -1;
            for (int z = pass == 0 ? 0 : S.nz - 1; z >= 0 && z < S.nz; z += st)
                for (int y = pass == 0 ? 0 : S.ny - 1; y >= 0 && y < S.ny; y += st)
                    for (int x = pass == 0 ? 0 : S.nx - 1; x >= 0 && x < S.nx; x += st) {
                        const std::size_t i = idx(x, y, z);
                        if (S.d[i] <= 0) continue;
                        float best = S.d[i];
                        for (int dz = -1; dz <= 1; ++dz)
                            for (int dy = -1; dy <= 1; ++dy)
                                for (int dx = -1; dx <= 1; ++dx) {
                                    // Only the half-neighbourhood already visited in this sweep.
                                    const int o = (dz * 3 + dy) * 3 + dx;
                                    if ((pass == 0 && o >= 0) || (pass == 1 && o <= 0)) continue;
                                    const int X = x + dx, Y = y + dy, Z = z + dz;
                                    if (X < 0 || Y < 0 || Z < 0 || X >= S.nx || Y >= S.ny || Z >= S.nz) continue;
                                    const float dn = S.d[idx(X, Y, Z)];
                                    if (dn <= 0 || !std::isfinite(dn)) continue;
                                    best = std::min(best, dn + w[std::abs(dx) + std::abs(dy) + std::abs(dz)]);
                                }
                        S.d[i] = best;
                    }
        }
        for (float& v : S.d)
            if (!std::isfinite(v)) v = reach;
        S.band = reach;
    }
    return S;
}

// ---- Styles --------------------------------------------------------------------------------

enum class Flow : std::uint8_t { Crop, SidePart, Fall, Back, Out, Tie };

struct StyleSpec {
    float length;      // head millimetres
    int segments;
    float lift;        // radians off the scalp at the root
    float gravity;     // bend per segment toward -Y
    float hug;         // 1 = held on the shell over the head, 0 = free
    float cut;         // cut height in head mm relative to the eye line (very low = none)
    float card_width;  // head mm at the root
    float spacing;     // root spacing per layer (head mm)
    float part_x;      // parting (head mm, + = character's left)
    Flow flow{Flow::Crop};
    // ADR-0638 defaults the groom adds to.
    float curl{0};        // amplitude 0..1
    float curl_r{5.0f};   // curl radius at curl 1 (head mm)
    float curl_wave{24};  // wavelength (head mm)
    float curl_flat{1};   // 1 = round helix, 0 = flat wave in the hair surface
    float volume{0};      // extra stand-off of the hair mass (head mm)
    float fringe{1}, sides{1}, back{1}; // regional length multipliers (top = 1)
    float sweep{0};
    float frame{0}; // ADR-0640: side hair forward round the face (+) or behind the ears (-)
};

StyleSpec spec(HairStyle s) {
    switch (s) {
    case HairStyle::Crop: return {48, 6, 0.40f, 0.02f, 1.0f, -1e9f, 11, 8.0f, 0, Flow::Crop};
    case HairStyle::SidePart: return {115, 10, 0.28f, 0.10f, 0.85f, -1e9f, 13, 8.5f, 28, Flow::SidePart};
    case HairStyle::Bob: {
        StyleSpec r{240, 14, 0.22f, 0.20f, 0.70f, -112, 14, 8.5f, 0, Flow::Fall};
        r.frame = 0.6f; // a bob frames the cheeks
        return r;
    }
    case HairStyle::Long: return {430, 18, 0.22f, 0.22f, 0.65f, -380, 14, 8.5f, -8, Flow::Fall};
    case HairStyle::Buzz: {
        StyleSpec r{9, 3, 0.08f, 0.0f, 1.0f, -1e9f, 3.5f, 3.4f, 0, Flow::Crop};
        return r;
    }
    case HairStyle::SlickBack: {
        StyleSpec r{150, 12, 0.14f, 0.04f, 0.95f, -1e9f, 13, 8.0f, 0, Flow::Back};
        r.sides = 0.6f, r.back = 0.8f;
        return r;
    }
    case HairStyle::Curly: {
        StyleSpec r{120, 16, 0.55f, 0.03f, 0.55f, -1e9f, 11, 7.5f, 0, Flow::Crop};
        r.curl = 0.8f, r.curl_r = 6.0f, r.curl_wave = 22, r.volume = 10, r.sides = 0.85f, r.back = 0.9f;
        return r;
    }
    case HairStyle::Afro: {
        StyleSpec r{120, 16, 1.0f, 0.0f, 0.85f, -1e9f, 12, 7.0f, 0, Flow::Out};
        r.curl = 1.0f, r.curl_r = 4.0f, r.curl_wave = 12, r.volume = 38;
        return r;
    }
    case HairStyle::Wavy: {
        StyleSpec r{330, 20, 0.24f, 0.2f, 0.65f, -300, 14, 8.5f, -10, Flow::Fall};
        r.curl = 0.6f, r.curl_r = 9.0f, r.curl_wave = 70, r.curl_flat = 0.35f, r.volume = 3;
        return r;
    }
    case HairStyle::Ponytail: {
        StyleSpec r{360, 20, 0.10f, 0.25f, 0.95f, -1e9f, 12, 8.0f, 0, Flow::Tie};
        return r;
    }
    case HairStyle::Pixie: {
        StyleSpec r{75, 8, 0.32f, 0.05f, 0.9f, -1e9f, 12, 8.0f, 24, Flow::SidePart};
        r.sides = 0.55f, r.back = 0.55f, r.fringe = 1.25f;
        return r;
    }
    case HairStyle::None: break;
    }
    return {};
}

// Comb direction at a root (head-local q in head mm, normal n), before projection onto the scalp.
// `tie` is the ponytail's gathering point (head mm).
Vec3 comb(Flow f, const StyleSpec& st, Vec3 q, Vec3 n, Vec3 tie) {
    const float top = std::clamp(n.y * 1.4f, 0.0f, 1.0f);
    const float back = smooth(-40.0f, -100.0f, q.z);
    switch (f) {
    case Flow::Crop: return unit_or(Vec3{0, 0.25f, -1} * top + Vec3{0.15f * std::clamp(q.x / 40.0f, -1.0f, 1.0f), -1, -0.45f} * (1 - top), Vec3{0, 0, -1});
    case Flow::SidePart: {
        const float side = q.x > st.part_x ? 1.0f : -1.0f;
        const Vec3 over = side > 0 ? Vec3{1, -0.2f, -0.25f} : Vec3{-1, 0.05f, -0.12f};
        const Vec3 fringe = Vec3{-1, -0.05f, 0.35f};
        const float front = smooth(10.0f, 45.0f, q.z) * (side < 0 ? 1.0f : 0.0f);
        const float soft = std::clamp((q.x - st.part_x) / 45.0f, -1.0f, 1.0f);
        const Vec3 v = (over * (1 - front) + fringe * front) * (1 - back) + Vec3{0.1f * soft, -1, -0.3f} * back;
        return unit_or(v * (0.4f + 0.6f * top) + Vec3{0.2f * side, -1, -0.2f} * (0.6f - 0.6f * top), Vec3{side, 0, 0});
    }
    case Flow::Fall: {
        // The parting ends at the crown; behind it the hair falls without a split.
        const float soft = std::clamp(q.x / 45.0f, -1.0f, 1.0f);
        const float crown = smooth(-20.0f, -75.0f, q.z);
        const float side = (q.x > st.part_x ? 1.0f : -1.0f) * (1 - crown) + soft * crown;
        const Vec3 v = Vec3{side, -0.15f, -0.1f} * (1 - back) + Vec3{0.08f * soft, -1, -0.25f} * back;
        return unit_or(v * (0.5f + 0.5f * top) + Vec3{0.25f * side, -1, -0.1f} * (0.5f - 0.5f * top), Vec3{0, -1, 0});
    }
    case Flow::Back: {
        // Slicked back: everything runs over the top toward the nape; the sides go back and down.
        const float side = std::clamp(q.x / 60.0f, -1.0f, 1.0f);
        return unit_or(Vec3{0.12f * side, 0.12f, -1} * top + Vec3{0.25f * side, -0.55f, -1} * (1 - top), Vec3{0, 0, -1});
    }
    case Flow::Out: {
        // Coily volume: the hair leaves along the normal and settles round the head on its shell.
        const float side = std::clamp(q.x / 60.0f, -1.0f, 1.0f);
        return unit_or(Vec3{0.3f * side, -0.3f, -0.6f}, Vec3{0, -1, 0});
    }
    case Flow::Tie: {
        // Ponytail: combed over the scalp toward the tie, pulled tight.
        return unit_or(tie - q, Vec3{0, 0, -1});
    }
    }
    return {0, -1, 0};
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

// Exact skin clearance: the distance field's 5 mm cells cannot resolve thin ears, so card points
// are finally pushed out along the nearest skin triangle's outward normal (bucketed triangles).
struct SkinTris {
    const Body& b;
    const BodyPart& skin;
    float cell;
    std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid;
    static std::int64_t key(int x, int y, int z) { return (std::int64_t(x) * 73856093) ^ (std::int64_t(y) * 19349663) ^ (std::int64_t(z) * 83492791); }
    SkinTris(const Body& body, Vec3 lo, Vec3 hi, float c) : b(body), skin(body.parts[0]), cell(c) {
        for (std::uint32_t t = 0; t < skin.index_count; t += 3) {
            const std::uint32_t* ix = &b.indices[skin.first_index + t];
            Vec3 mn = b.positions[ix[0]], mx = mn;
            for (int k = 1; k < 3; ++k) mn = math::min(mn, b.positions[ix[k]]), mx = math::max(mx, b.positions[ix[k]]);
            if (mx.x < lo.x || mx.y < lo.y || mx.z < lo.z || mn.x > hi.x || mn.y > hi.y || mn.z > hi.z) continue;
            for (int x = int(std::floor(mn.x / cell)); x <= int(std::floor(mx.x / cell)); ++x)
                for (int y = int(std::floor(mn.y / cell)); y <= int(std::floor(mx.y / cell)); ++y)
                    for (int z = int(std::floor(mn.z / cell)); z <= int(std::floor(mx.z / cell)); ++z) grid[key(x, y, z)].push_back(t);
        }
    }
    // Pushes p out to at least `clear` metres above the nearest triangle within one cell.
    Vec3 push_out(Vec3 p, float clear) const {
        const int cx = int(std::floor(p.x / cell)), cy = int(std::floor(p.y / cell)), cz = int(std::floor(p.z / cell));
        float bd = 1e9f;
        Vec3 bq{}, bn{};
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid.find(key(cx + dx, cy + dy, cz + dz));
                    if (it == grid.end()) continue;
                    for (const std::uint32_t t : it->second) {
                        const std::uint32_t* ix = &b.indices[skin.first_index + t];
                        const Vec3 q = closest_on_triangle(p, b.positions[ix[0]], b.positions[ix[1]], b.positions[ix[2]]);
                        const float d = math::length(p - q);
                        if (d >= bd) continue;
                        Vec3 fn = math::cross(b.positions[ix[1]] - b.positions[ix[0]], b.positions[ix[2]] - b.positions[ix[0]]);
                        if (math::dot(fn, b.normals[ix[0]] + b.normals[ix[1]] + b.normals[ix[2]]) < 0) fn = fn * -1.0f;
                        bd = d, bq = q, bn = unit_or(fn, Vec3{0, 1, 0});
                    }
                }
        if (bd > cell) return p;
        const float side = math::dot(p - bq, bn);
        return side < clear ? p + bn * (clear - side) : p;
    }
};

// ---- Strand atlas --------------------------------------------------------------------------

constexpr int kVariants = 8;

struct AtlasLook {
    Vec3 color{0.09f, 0.06f, 0.045f}; // linear
    float grey{0}, roots{0}, tips{0}, wave{0}, frizz{0};
    // Ombre (ADR-1800): the colour the strands blend to from root (v 0) to tip (v 1).
    Vec3 ombre_color{0, 0, 0};
    float ombre{0}, ombre_shift{0.5f}, ombre_contrast{0.5f};
};

// The ombre's share of the colour at v along the strand (0 root .. 1 tip), ADR-1800: a smoothstep
// centred on the shift, as wide as the whole strand at contrast 0 and a 4 % dip-dye line at 1.
float ombre_weight(float amount, float shift, float contrast, float v) {
    if (amount <= 0) return 0.0f;
    const float hw = 0.02f + 0.48f * (1.0f - std::clamp(contrast, 0.0f, 1.0f));
    return std::clamp(amount, 0.0f, 1.0f) * smooth(shift - hw, shift + hw, v);
}

// Ombre length buckets (ADR-1800). A card's atlas v is its distance from the root as a share of
// the style's length (ov at its end) until 80 % of the card, then runs on to the atlas's staggered
// tips. So where the strand is along its length, and therefore its dye, depends on the card's
// length over the last fifth: an ombre atlas holds kOmbreBuckets copies of its strands, each
// dyed for one card length, and a card samples the copy nearest its own length.
constexpr int kOmbreBuckets = 4;
float ombre_bucket_length(int bucket) { return float(bucket + 1) / float(kOmbreBuckets); }
// The distance from the root (share of the style's length) of atlas row v on a card of length ov.
float ombre_distance(float v, float ov) {
    if (ov <= 0 || v < 0.8f * ov) return v;
    return ov * (0.8f + 0.2f * (v - 0.8f * ov) / std::max(1.0f - 0.8f * ov, 1e-4f));
}

// RGBA strand atlas (ADR-0638: colour is baked per strand, so grey strands, dark roots and light
// tips are in the texture and the part's base colour is white). v runs root (0) to tip (1).
// `columns` strand variants side by side, each size / kVariants texels wide; under an ombre,
// `column_length` gives each column's card length (ADR-1800, ombre_distance).
std::vector<std::uint8_t> bake_atlas(std::uint32_t size, std::uint32_t seed, const AtlasLook& L, int columns = kVariants,
                                     std::span<const float> column_length = {}) {
    const int H = int(size), cw = int(size) / kVariants, W = cw * columns;
    const auto ombre_at = [&](int var, float vv) {
        const float ov = std::size_t(var) < column_length.size() ? column_length[std::size_t(var)] : 0.0f;
        return ombre_weight(L.ombre, L.ombre_shift, L.ombre_contrast, ombre_distance(vv, ov));
    };
    // Premultiplied colour and coverage, composited back to front (ADR-1512).
    std::vector<float> a(std::size_t(W * H), 0.0f);
    std::vector<Vec3> col(std::size_t(W * H), Vec3{0, 0, 0});
    std::uint32_t s = 0x6A1Bu ^ (seed * 2654435761u);
    const auto lin = [](Vec3 c) { return Vec3{std::max(c.x, 0.0f), std::max(c.y, 0.0f), std::max(c.z, 0.0f)}; };
    // Gaussian by Box-Muller, for the log-normal strand widths.
    const auto gauss = [&] {
        const float u1 = std::max(frand(s), 1e-6f), u2 = frand(s);
        return std::sqrt(-2.0f * std::log(u1)) * std::cos(6.2831853f * u2);
    };
    struct Strand {
        float x0, amp, freq, ph, drift, v0, v1, w0, depth, pull, cx, camp, cph;
        Vec3 base, obase;
    };
    for (int var = 0; var < columns; ++var) {
        const int strands = int(float(cw) * 1.1f); // dense enough that the alpha test leaves no pinholes (ADR-0676)
        // Clumps (ADR-1512): real hair gathers into strands of many fibres that part from each
        // other toward the ends, so each variant has a dozen or so clump centres that its fibres
        // converge on from the root out, leaving darker gaps between them. Each clump meanders a
        // little on its own.
        const int nclump = 8 + int(6.0f * frand(s));
        std::array<float, 16> cxs{}, camps{}, cphs{};
        for (std::size_t q = 0; q < std::size_t(nclump); ++q) {
            cxs[q] = (0.08f + 0.84f * (float(q) + 0.3f + 0.4f * frand(s)) / float(nclump)) * float(cw);
            camps[q] = (0.5f + 1.5f * frand(s)) * float(cw) / 128.0f;
            cphs[q] = 6.28f * frand(s);
        }
        std::vector<Strand> v;
        v.reserve(std::size_t(strands));
        for (int k = 0; k < strands; ++k) {
            Strand h{};
            h.x0 = (0.06f + 0.88f * frand(s)) * float(cw);
            h.amp = (0.5f + 2.5f * frand(s) + 6.0f * L.wave) * float(cw) / 128.0f, h.freq = 1.0f + 3.0f * frand(s) + 4.0f * L.wave, h.ph = 6.28f * frand(s);
            h.drift = (frand(s) - 0.5f) * (0.12f + 0.3f * L.frizz) * float(cw);
            // Staggered ends hide card edges; a third of the strands also start further along, so
            // the card's root is a thinning fringe of hairs rather than a hard full-coverage line.
            const float late = frand(s) < 0.25f ? 0.25f * frand(s) : 0.0f;
            h.v0 = 0.12f * frand(s) * frand(s) + late;
            // ADR-1546: most fibres run the lock's full length and only thin out over its last
            // fifth (with 45-100 % lengths, tips were scattered along the whole card, which read
            // as loose particles); one in eight is a shorter broken or growing hair.
            h.v1 = frand(s) < 0.125f ? 0.5f + 0.3f * frand(s) : 0.80f + 0.20f * std::sqrt(frand(s));
            // Widths spread log-normally (sigma 0.25) about the old mean.
            h.w0 = 1.1f * std::exp(0.25f * gauss()) * float(cw) / 128.0f;
            const float bright = 0.8f + 0.3f * frand(s);
            h.base = L.color * bright;
            h.obase = L.ombre_color * bright; // dye takes on grey strands too
            // Grey and white strands: unpigmented keratin, slightly warm. White reads far stronger
            // than its share, so the fraction follows grey^2.2 ("salt and pepper" at 0.5).
            if (frand(s) < std::pow(L.grey, 2.2f)) {
                const float g = 0.16f + 0.32f * frand(s);
                h.base = Vec3{g, g * 0.97f, g * 0.92f};
            }
            // Depth through the card: strands lower in the stack are shadowed by the ones above
            // (strand-to-strand occlusion), so the gaps between front strands read darker.
            h.depth = frand(s);
            int q = 0;
            float best = 1e9f;
            for (int c = 0; c < nclump; ++c)
                if (const float d = std::abs(cxs[std::size_t(c)] - h.x0); d < best) best = d, q = c;
            h.cx = cxs[std::size_t(q)], h.camp = camps[std::size_t(q)], h.cph = cphs[std::size_t(q)];
            h.pull = (0.25f + 0.5f * frand(s)) * (1.0f - 0.5f * L.frizz) * (frand(s) < 0.1f ? 0.2f : 1.0f); // a few loose strands
            v.push_back(h);
        }
        std::sort(v.begin(), v.end(), [](const Strand& p, const Strand& q) { return p.depth < q.depth; });
        for (const Strand& h : v) {
            const float occl = 0.62f + 0.38f * h.depth;
            for (int y = int(h.v0 * float(H)); y < int(h.v1 * float(H)); ++y) {
                const float vv = float(y) / float(H), t = (vv - h.v0) / (h.v1 - h.v0);
                const float own = h.x0 + h.amp * std::sin(6.2832f * h.freq * vv + h.ph) + h.drift * vv;
                const float clump = h.cx + h.camp * std::sin(6.2832f * 1.5f * vv + h.cph) + h.drift * vv;
                const float xc = float(var * cw) + own + (clump - own) * (h.pull * smooth(0.08f, 0.8f, vv));
                const float w = h.w0 * (1.0f - 0.65f * t * t), half = 0.5f * w;
                float shade = (0.85f + 0.15f * smooth(0.0f, 0.1f, vv)) * (1.0f - (0.6f * L.roots) * (1.0f - smooth(0.05f, 0.3f, vv)));
                const float ow = ombre_at(var, vv);
                const Vec3 hb = h.base + (h.obase - h.base) * ow;
                Vec3 c = hb * shade;
                const float tip = smooth(0.45f, 1.0f, vv);
                if (L.tips > 0) c = c + (hb * 1.8f + Vec3{0.10f, 0.08f, 0.05f} - c) * (L.tips * tip * 0.8f);
                else if (L.tips < 0) c = c * (1.0f + 0.6f * L.tips * tip);
                c = lin(c) * occl;
                for (int x = int(xc - half - 1); x <= int(xc + half + 1); ++x) {
                    if (x < var * cw || x >= (var + 1) * cw) continue;
                    const float cov = std::clamp(half + 0.5f - std::abs(float(x) + 0.5f - xc), 0.0f, 1.0f) * (1.0f - 0.35f * smooth(0.8f, 1.0f, t));
                    if (cov <= 0) continue;
                    const std::size_t i = std::size_t(y) * std::size_t(W) + std::size_t(x);
                    a[i] = a[i] * (1.0f - cov) + cov;
                    col[i] = col[i] * (1.0f - cov) + c * cov;
                }
            }
        }
    }
    // ADR-1546: a solid core under the strands. With coverage only where a 1 px fibre falls, the
    // cards were half transparent and the alpha test turned them into scattered threads (the
    // "particle" look); production cards are opaque through the lock and break up only at its
    // edges and tips. The core follows the strands' own local coverage (a 12 px box blur across
    // the card), and fills the gaps between fibres with the hair colour as seen in the lock's own
    // shadow, so the gaps read as depth rather than as holes.
    {
        const int R = std::max(2, cw / 10);
        std::vector<float> row(static_cast<std::size_t>(W), 0.0f);
        for (int y = 0; y < H; ++y) {
            const float vv = float(y) / float(H);
            const float len = 1.0f - smooth(0.72f, 0.97f, vv); // tips stay strand by strand
            if (len <= 0) continue;
            for (int var = 0; var < columns; ++var) {
                const Vec3 lc = L.color + (L.ombre_color - L.color) * ombre_at(var, vv);
                const int x0 = var * cw, x1 = x0 + cw;
                float acc = 0;
                int n = 0;
                for (int x = x0; x < std::min(x1, x0 + R); ++x) acc += a[std::size_t(y) * std::size_t(W) + std::size_t(x)], ++n;
                for (int x = x0; x < x1; ++x) {
                    if (const int xa = x + R; xa < x1) acc += a[std::size_t(y) * std::size_t(W) + std::size_t(xa)], ++n;
                    if (const int xr = x - R - 1; xr >= x0) acc -= a[std::size_t(y) * std::size_t(W) + std::size_t(xr)], --n;
                    row[std::size_t(x)] = acc / float(std::max(n, 1));
                }
                for (int x = x0; x < x1; ++x) {
                    const std::size_t i = std::size_t(y) * std::size_t(W) + std::size_t(x);
                    const float edge = smooth(0.0f, 0.08f, float(x - x0) / float(cw)) * smooth(1.0f, 0.92f, float(x - x0) / float(cw));
                    const float core = smooth(0.30f, 0.55f, row[std::size_t(x)]) * len * edge;
                    if (core <= a[i]) continue;
                    const float add = core - a[i];
                    col[i] = col[i] + lc * (0.45f * add);
                    a[i] = core;
                }
            }
        }
    }
    std::vector<std::uint8_t> rgba(std::size_t(W * H) * 4);
    const auto enc = [](float l) {
        l = std::clamp(l, 0.0f, 1.0f);
        const float srgb = l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
        return std::uint8_t(std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f));
    };
    for (std::size_t i = 0; i < a.size(); ++i) {
        // Empty texels keep the mean hair colour so filtering at strand edges does not darken.
        const float vv = float(i / std::size_t(W)) / float(H);
        const int var = int(i % std::size_t(W)) / cw;
        const Vec3 c = a[i] > 1e-4f ? col[i] / a[i] : (L.color + (L.ombre_color - L.color) * ombre_at(var, vv)) * 0.8f;
        rgba[4 * i] = enc(c.x), rgba[4 * i + 1] = enc(c.y), rgba[4 * i + 2] = enc(c.z);
        rgba[4 * i + 3] = std::uint8_t(std::lround(std::clamp(a[i], 0.0f, 1.0f) * 255.0f));
    }
    return rgba;
}

} // namespace

std::span<const std::string_view> hair_style_names() noexcept {
    static constexpr std::string_view kNames[] = {"none",  "crop",       "side_part", "bob",  "long",     "buzz",
                                                  "slick_back", "curly", "afro",      "wavy", "ponytail", "pixie"};
    static_assert(std::size(kNames) == kHairStyleCount);
    return kNames;
}
std::span<const std::string_view> hair_style_labels() noexcept {
    static constexpr std::string_view kLabels[] = {"None",        "Crop",  "Side part", "Bob",  "Long",     "Buzz cut",
                                                   "Slicked back", "Curly", "Afro",      "Wavy", "Ponytail", "Pixie"};
    static_assert(std::size(kLabels) == kHairStyleCount);
    return kLabels;
}

std::span<const HairControlInfo> hair_controls() noexcept {
    static constexpr HairControlInfo k[] = {
        {"top", "Top length", "Length", 0.2f, 2.5f, 1.0f, &HairShape::top},
        {"fringe", "Fringe length", "Length", 0.2f, 2.5f, 1.0f, &HairShape::fringe},
        {"sides", "Side length", "Length", 0.2f, 2.5f, 1.0f, &HairShape::sides},
        {"back", "Back length", "Length", 0.2f, 2.5f, 1.0f, &HairShape::back},
        {"fade", "Fade", "Length", 0.0f, 1.0f, 0.0f, &HairShape::fade},
        {"layers", "Layers", "Length", 0.0f, 1.0f, 0.0f, &HairShape::layers},
        {"part", "Parting", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::part},
        {"sweep", "Sweep (forward / back)", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::sweep},
        {"volume", "Volume", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::volume},
        {"gravity", "Weight", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::gravity},
        {"frame", "Frame the face", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::frame},
        {"bang_side", "Bangs side (right / left)", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::bang_side},
        {"tuck", "Tuck behind ear (right / left)", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::tuck},
        {"curl", "Curl", "Texture", 0.0f, 1.0f, 0.0f, &HairShape::curl},
        {"curl_size", "Curl size", "Texture", 0.3f, 3.0f, 1.0f, &HairShape::curl_size},
        {"frizz", "Frizz", "Texture", 0.0f, 1.0f, 0.0f, &HairShape::frizz},
        {"width", "Clump width", "Texture", 0.5f, 2.0f, 1.0f, &HairShape::width},
        {"clump", "Clumping (pieces)", "Texture", 0.0f, 1.0f, 0.0f, &HairShape::clump},
        {"wisp", "Wispy ends", "Texture", 0.0f, 1.0f, 0.0f, &HairShape::wisp},
        {"hairline", "Hairline height", "Hairline", -1.0f, 1.0f, 0.0f, &HairShape::hairline},
        {"recession", "Temple recession", "Hairline", 0.0f, 1.0f, 0.0f, &HairShape::recession},
        {"crown", "Crown thinning", "Hairline", 0.0f, 1.0f, 0.0f, &HairShape::crown},
        {"grey", "Grey", "Colour", 0.0f, 1.0f, 0.0f, &HairShape::grey},
        {"roots", "Dark roots", "Colour", 0.0f, 1.0f, 0.0f, &HairShape::roots},
        {"tips", "Tips (darker / lighter)", "Colour", -1.0f, 1.0f, 0.0f, &HairShape::tips},
        {"shine", "Shine (matte / glossy)", "Colour", -1.0f, 1.0f, 0.0f, &HairShape::shine}, // ADR-0777
        {"strands", "Strand bundles", "Texture", 0.0f, 1.0f, 0.0f, &HairShape::strands},      // ADR-0780
        // ADR-2650: tied hair.
        {"tie_height", "Tie height (nape / crown)", "Combing", -1.0f, 1.0f, 0.0f, &HairShape::tie_height},
        {"tie_part", "Parting in tied hair", "Combing", 0.0f, 1.0f, 0.0f, &HairShape::tie_part},
        {"loose", "Loose face-framing locks", "Combing", 0.0f, 1.0f, 0.0f, &HairShape::loose},
        // ADR-1800: dye overrides.
        {"ombre", "Ombre", "Dye", 0.0f, 1.0f, 0.0f, &HairShape::ombre},
        {"ombre_shift", "Ombre position (roots / ends)", "Dye", 0.0f, 1.0f, 0.5f, &HairShape::ombre_shift},
        {"ombre_contrast", "Ombre sharpness", "Dye", 0.0f, 1.0f, 0.5f, &HairShape::ombre_contrast},
        {"ombre_r", "Ombre red", "Dye", 0.0f, 1.0f, 0.55f, &HairShape::ombre_r},
        {"ombre_g", "Ombre green", "Dye", 0.0f, 1.0f, 0.40f, &HairShape::ombre_g},
        {"ombre_b", "Ombre blue", "Dye", 0.0f, 1.0f, 0.22f, &HairShape::ombre_b},
        {"highlights", "Highlights", "Dye", 0.0f, 1.0f, 0.0f, &HairShape::highlights},
        {"face_frame", "Face-frame highlights", "Dye", 0.0f, 1.0f, 0.0f, &HairShape::face_frame},
        {"highlight_r", "Highlight red", "Dye", 0.0f, 1.0f, 0.42f, &HairShape::highlight_r},
        {"highlight_g", "Highlight green", "Dye", 0.0f, 1.0f, 0.29f, &HairShape::highlight_g},
        {"highlight_b", "Highlight blue", "Dye", 0.0f, 1.0f, 0.15f, &HairShape::highlight_b},
    };
    return k;
}
int hair_control_index(std::string_view name) noexcept {
    const auto c = hair_controls();
    for (std::size_t i = 0; i < c.size(); ++i)
        if (c[i].name == name) return int(i);
    return -1;
}

namespace {
std::vector<float> scalp_mask_for(const Body& body, const HairShape& groom);
}
std::vector<float> scalp_mask(const Body& body) { return scalp_mask_for(body, body.hair); }
namespace {
// 1 per skin render vertex weighted mostly to Head and its descendants (jaw, eyes, face joints).
std::vector<float> head_weighted(const Body& body) {
    std::vector<float> w(body.positions.size(), 0.0f);
    const int head = joint_index(body, "Head");
    const Frame F = frame_of(body);
    if (head < 0 || !F.ok) return w;
    for (std::uint32_t v = 0; v < info().vertices && v < body.positions.size(); ++v) {
        float hw = 0;
        for (int k = 0; k < kSkinInfluences; ++k) {
            int j = int(body.skin_joints[v][std::size_t(k)]);
            while (j >= 0 && j != head) j = body.joints[std::size_t(j)].parent;
            if (j == head) hw += body.skin_weights[v][std::size_t(k)];
        }
        // ADR-1540: the nape's hair grows on skin skinned to the neck, below the occiput.
        const Vec3 q = (body.positions[v] - F.eyes) / F.mm;
        const bool nape = q.z < -55.0f && q.y > -95.0f && std::abs(q.x) < 70.0f;
        w[v] = hw > 0.5f || nape ? 1.0f : 0.0f;
    }
    return w;
}

std::vector<float> scalp_mask_for(const Body& body, const HairShape& groom) {
    std::vector<float> m(body.positions.size(), 0.0f);
    const Frame F = frame_of(body);
    if (body.model != Model::Mimic || !F.ok || body.parts.empty() || body.positions.size() < info().vertices) return m;
    const ScalpModel S = scalp_model(body, F);
    const HairShape g = groom.clamped();
    const std::vector<float> hw = head_weighted(body);
    for (std::uint32_t v = 0; v < info().vertices; ++v) m[v] = hw[v] > 0 ? mask_at(S, F, body.positions[v], g) : 0.0f;
    return m;
}

// The exact sampler (ADR-1540) for a groom.
detail::ScalpSampler sampler_for(const Body& body, const HairShape& groom) {
    detail::ScalpSampler out;
    const Frame F = frame_of(body);
    if (body.model != Model::Mimic || !F.ok || body.parts.empty() || body.positions.size() < info().vertices) return out;
    const ScalpModel S = scalp_model(body, F);
    const HairShape g = groom.clamped();
    out.head = head_weighted(body);
    out.at = [S, F, g](Vec3 p) { return mask_at(S, F, p, g); };
    return out;
}

// A skin triangle's largest mask: at its corners, edge midpoints and centre, so a 15 mm triangle
// the hairline crosses between its corners still counts.
float tri_mask_max(const detail::ScalpSampler& X, const std::vector<float>& mask, Vec3 a, Vec3 b, Vec3 c, std::uint32_t ia,
                   std::uint32_t ib, std::uint32_t ic) {
    float hi = std::max({mask[ia], mask[ib], mask[ic]});
    if (!X.ok() || X.head[ia] + X.head[ib] + X.head[ic] <= 0) return hi;
    for (const Vec3 p : {(a + b) * 0.5f, (b + c) * 0.5f, (c + a) * 0.5f, (a + b + c) * (1.0f / 3.0f)}) hi = std::max(hi, X.at(p));
    return hi;
}
} // namespace

namespace {
// One grown strand of the scalp groom: the spine of a card, or the guide of a fibre lock.
struct Card {
    std::vector<Vec3> p;
    std::vector<Vec3> side;
    float width{0};
    int variant{0};
    float vmax{1};
    float length_mm{0}; // strand length in head mm
    bool cut{false};    // ended at a cut line (fringe or the style's cut)
    bool bang{false};   // ended at the fringe line
    int layer{0};
    float shell{0};     // the layer's stand-off (m)
    Vec3 dir{0, -1, 0};
    int tone{0};        // 0 the hair colour, 1 the highlight colour (ADR-1800)
};
// Everything add_hair and grow_hair_fibres share: the grown, clumped and collided strands, and
// the frame, field and joints they were grown with.
struct Grown {
    std::vector<Card> cards;
    HairShape g;
    float clump{0}, curl{0};
    Frame F;
    Sdf sdf;
    int head{-1}, neck{-1}, chest{-1};
    bool parted{false}; // a side parting or a fall: fibres must not cross part_x (ADR-1114)
    float part_x{0};    // the parting (head mm)
    float length_mm{0}; // the style's length with length_scale (head mm)
};

// The scalp groom's growth (ADR-0622, ADR-0638): deterministic for a body's skin and options, and
// independent of any parts appended after the skin, so a body that already wears its hair grows
// the same strands again.
bool grow_cards(const Body& body, const HairOptions& options, Grown& grown_out) {
    const Frame F = frame_of(body);
    if (body.model != Model::Mimic || !F.ok || body.parts.empty() || options.style == HairStyle::None) return false;
    const int head = joint_index(body, "Head"), neck = joint_index(body, "Neck"), chest = joint_index(body, "Chest");
    if (head < 0 || neck < 0 || chest < 0) return false;
    const HairShape g = options.shape.clamped();
    StyleSpec st = spec(options.style);
    st.part_x += 45.0f * g.part;
    const float mm = F.mm;
    const float length = st.length * std::clamp(options.length_scale, 0.3f, 2.0f);
    const float curl = std::clamp(st.curl + g.curl, 0.0f, 1.0f);
    const float curl_r = st.curl_r * g.curl_size, curl_wave = st.curl_wave * g.curl_size;
    // Stand-off of the hair mass: the style's plus up to 14 mm (or a flatter mass at -1).
    const float volume = std::max(0.0f, st.volume * (1.0f + 0.6f * g.volume) + 14.0f * std::max(g.volume, 0.0f));
    const float gravity = st.gravity * (1.0f + g.gravity) + 0.04f * std::max(g.gravity, 0.0f);
    const float hug = std::clamp(st.hug * (1.0f - 0.35f * std::max(g.volume, 0.0f)) + 0.15f * std::max(-g.volume, 0.0f), 0.0f, 1.0f);
    const float sweep = std::clamp(st.sweep + g.sweep, -1.0f, 1.0f);
    const float frame = std::clamp(st.frame + g.frame, -1.0f, 1.0f);
    const float tie_part = st.flow == Flow::Tie ? std::clamp(g.tie_part, 0.0f, 1.0f) : 0.0f;
    const float loose = st.flow == Flow::Tie ? std::clamp(g.loose, 0.0f, 1.0f) : 0.0f;
    // Gravity (ADR-0684): straight down unless the body grows its hair for a pose.
    const Vec3 down = unit_or(Vec3{options.down[0], options.down[1], options.down[2]}, Vec3{0, -1, 0});
    const std::vector<float> mask = scalp_mask_for(body, g); // the hairline follows the groom
    const detail::ScalpSampler exact = sampler_for(body, g); // ADR-1540: roots test the exact mask
    const Sdf sdf = build_sdf(body, F, (volume + 30.0f) * mm);
    // ADR-1540: cards root at least ~12 mm clear of the ear (its folds, finer than the 5 mm
    // field, would fling them out sideways); the baked scalp tone and painted hairline hairs
    // cover the band between.
    const ScalpModel SM = scalp_model(body, F);
    const auto ear_clear = [&](Vec3 p) {
        const Vec3 q = (p - F.eyes) / mm;
        const float ey = (q.y - SM.ear_cy) / (SM.ear_ry + 12.0f), ez = (q.z - SM.ear_cz) / 30.0f;
        return std::abs(q.x) < SM.ear_maxx - 24.0f ? 1.0f : smooth(1.0f, 1.25f, std::sqrt(ey * ey + ez * ez));
    };
    // Tuck (ADR-0672): the ear on the tucked side, in head mm from the eyes.
    const float tuck_s = g.tuck >= 0 ? 1.0f : -1.0f;
    float tuck_w = std::abs(g.tuck);
    Vec3 ear_q{};
    if (tuck_w > 0) {
        detail::FacePoints fp;
        if (detail::mimic_face_points(body, fp))
            ear_q = Vec3{fp.ear_x / mm, -12.0f, (fp.ear_z - F.eyes.z) / mm};
        else tuck_w = 0;
    }
    std::uint32_t rs = 0x9E37u + options.seed * 7919u;
    const Vec3 centre = F.eyes + Vec3{0, 22.0f * mm, -78.0f * mm};

    // Ponytail tie: on the back of the skull above the occiput, a few mm off the scalp.
    Vec3 tie_q{0, 0, -1e9f};
    if (st.flow == Flow::Tie) {
        // ADR-2650: tie_height raises the tie toward the crown (+1, about 57 degrees above level
        // from the head centre) or lowers it to the nape (-1).
        const float th = std::clamp(g.tie_height, -1.0f, 1.0f);
        const Vec3 dir = unit_or(Vec3{0, 0.45f + (th > 0 ? 1.1f : 0.55f) * th, -1}, Vec3{0, 0, -1});
        // March in from outside (the field is only signed near the skin, so never start inside).
        Vec3 p = centre + dir * (200.0f * mm);
        for (int i = 0; i < 800 && sdf.sample(p) > 2.0f * mm; ++i) p = p - dir * (0.5f * mm);
        tie_q = (p + dir * (volume + 8.0f) * mm - F.eyes) / mm;
    }

    // Scalp triangles with their masked areas.
    const BodyPart& skin = body.parts[0];
    std::vector<std::uint32_t> tri;
    std::vector<double> cdf;
    double total = 0;
    for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
        const std::uint32_t a = body.indices[skin.first_index + t], b = body.indices[skin.first_index + t + 1], c = body.indices[skin.first_index + t + 2];
        const float m = tri_mask_max(exact, mask, body.positions[a], body.positions[b], body.positions[c], a, b, c);
        if (m <= 0.02f) continue;
        total += double(math::length(math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a])) * 0.5f);
        tri.push_back(t);
        cdf.push_back(total);
    }
    if (tri.empty()) return false;

    // Where a root sits (head-centre azimuth / elevation): regional length multiplier and fade.
    const auto region_length = [&](Vec3 root) {
        const Vec3 d = root - centre;
        const float az = std::abs(std::atan2(d.x, d.z)) * 180.0f / kPi, el = std::atan2(d.y, std::hypot(d.x, d.z)) * 180.0f / kPi;
        const float wf = smooth(60.0f, 30.0f, az) * smooth(72.0f, 48.0f, el);
        const float wb = smooth(105.0f, 140.0f, az) * smooth(60.0f, 35.0f, el);
        const float ws = smooth(40.0f, 70.0f, az) * smooth(150.0f, 115.0f, az) * smooth(55.0f, 25.0f, el);
        const float wt = std::max(0.0f, 1.0f - wf - wb - ws);
        const float sum = wf + wb + ws + wt;
        float m = (wf * st.fringe * g.fringe + wb * st.back * g.back + ws * st.sides * g.sides + wt * g.top) / sum;
        // Clipper fade: short over the ears and the nape, blending into the top's length.
        const float low = smooth(42.0f, 8.0f, el) * (1.0f - 0.8f * wf);
        m *= 1.0f - (1.0f - 0.08f) * g.fade * low;
        return m;
    };

    std::vector<Card> cards;
    // Shell per layer (head mm). Hair past the jaw gets a fourth, outer layer: a real bob or long
    // cut is a mass 10 to 20 mm thick, and three thin layers left the sides see-through.
    const float offsets[4] = {1.2f, 3.5f, 6.0f, 9.0f};
    const float vol_frac[4] = {0.55f, 0.85f, 1.0f, 1.1f};
    const int layers = length * std::max({st.sides, st.back, 1.0f}) > 150.0f ? 4 : 3;
    const float density = std::clamp(options.density, 0.25f, 2.0f);
    for (int layer = 0; layer < layers; ++layer) {
        const float spacing = st.spacing * (layer == 2 ? 1.1f : 1.0f) / std::sqrt(density) * mm;
        const auto target = std::size_t(total / double(spacing * spacing) * 0.9);
        std::unordered_map<std::int64_t, std::vector<Vec3>> grid;
        const auto key = [&](Vec3 p) {
            const auto cx = std::int64_t(std::floor(p.x / spacing)), cy = std::int64_t(std::floor(p.y / spacing)), cz = std::int64_t(std::floor(p.z / spacing));
            return (cx * 73856093) ^ (cy * 19349663) ^ (cz * 83492791);
        };
        const float shell = (offsets[layer] + volume * vol_frac[layer]) * mm;
        std::size_t made = 0, tries = 0;
        while (made < target && tries < target * 30) {
            ++tries;
            const double r = double(frand(rs)) * total;
            const std::size_t k = std::size_t(std::lower_bound(cdf.begin(), cdf.end(), r) - cdf.begin());
            const std::uint32_t t = tri[std::min(k, tri.size() - 1)];
            const std::uint32_t ia = body.indices[skin.first_index + t], ib = body.indices[skin.first_index + t + 1], ic = body.indices[skin.first_index + t + 2];
            float u = frand(rs), v = frand(rs);
            if (u + v > 1) u = 1 - u, v = 1 - v;
            const float w = 1 - u - v;
            Vec3 root = body.positions[ia] * w + body.positions[ib] * u + body.positions[ic] * v;
            const float m = (exact.ok() ? exact.at(root) * (exact.head[ia] * w + exact.head[ib] * u + exact.head[ic] * v)
                                        : mask[ia] * w + mask[ib] * u + mask[ic] * v) *
                            ear_clear(root);
            if (frand(rs) > m) continue;
            Vec3 nrm = unit_or(body.normals[ia] * w + body.normals[ib] * u + body.normals[ic] * v, Vec3{0, 1, 0});
            bool close = false;
            for (int dx = -1; dx <= 1 && !close; ++dx)
                for (int dy = -1; dy <= 1 && !close; ++dy)
                    for (int dz = -1; dz <= 1 && !close; ++dz) {
                        const auto it = grid.find(key(root + Vec3{float(dx), float(dy), float(dz)} * spacing));
                        if (it == grid.end()) continue;
                        for (const Vec3& o : it->second)
                            if (math::length(o - root) < spacing) close = true;
                    }
            if (close) continue;
            grid[key(root)].push_back(root);
            ++made;

            // The comb field with the groom's sweep: forward brings the top over the forehead
            // (bangs), back slicks it toward the crown.
            const auto flow_at = [&](Vec3 q, Vec3 n) {
                Vec3 c = comb(st.flow, st, q, n, tie_q);
                if (st.flow == Flow::Tie && tie_part > 0) {
                    // ADR-2650: a parting in tied hair. In front of the crown the top first sweeps
                    // out from the parting toward the temples, then turns back to the tie, so the
                    // hair lies in two soft wings instead of being dragged straight back.
                    const float dp = q.x - st.part_x;
                    const float front = smooth(-55.0f, 5.0f, q.z) * smooth(0.15f, 0.5f, n.y);
                    const float near = 1.0f - smooth(8.0f, 55.0f, std::abs(dp));
                    const float pw = tie_part * front * (0.35f + 0.65f * near);
                    if (pw > 0) c = unit_or(c + Vec3{dp >= 0 ? 1.0f : -1.0f, -0.25f, 0.1f} * (1.6f * pw), c);
                }
                if (sweep != 0 && st.flow != Flow::Tie) {
                    const float topw = smooth(0.1f, 0.6f, n.y);
                    // Forward: the whole front of the scalp, forehead-facing roots included
                    // (their normals are nearly level), or the parting splits the bangs.
                    const float wgt = sweep < 0 ? smooth(-0.35f, 0.15f, n.y) * smooth(-70.0f, -10.0f, q.z) : topw * smooth(-90.0f, -30.0f, q.z) + 0.5f * (1 - topw);
                    // bang_side (ADR-0672) turns the whole fringe one way, so it no longer splits
                    // at the midline.
                    const float bx = 0.05f * std::clamp(q.x / 40.0f, -1.0f, 1.0f) * (1.0f - std::abs(g.bang_side)) + 0.85f * g.bang_side;
                    const Vec3 to = sweep < 0 ? Vec3{bx, -0.35f, 1} : Vec3{0.1f * std::clamp(q.x / 50.0f, -1.0f, 1.0f), 0.1f, -1};
                    const float f = std::abs(sweep) * std::clamp(wgt, 0.0f, 1.0f);
                    // Forward bangs override the parting entirely (no V where it would split them).
                    c = unit_or(c * (1 - f) + unit_or(to, Vec3{0, 0, 1}) * ((sweep < 0 ? 4.0f : 1.6f) * f), c);
                }
                if (tuck_w > 0) {
                    // Tuck (ADR-0672): the side above and in front of the ear combs back over it.
                    const float lat = smooth(ear_q.x - 40.0f, ear_q.x - 20.0f, tuck_s * q.x);
                    const float tall = smooth(ear_q.y + 60.0f, ear_q.y + 35.0f, q.y);
                    const float front = smooth(ear_q.z - 20.0f, ear_q.z + 5.0f, q.z);
                    const float tw = tuck_w * lat * tall * front;
                    if (tw > 0) c = unit_or(c * (1 - tw) + Vec3{0.15f * tuck_s, -0.45f, -1} * (3.0f * tw), c);
                }
                return c;
            };
            // Grow.
            Vec3 q = (root - F.eyes) / mm;
            Vec3 c = flow_at(q, nrm);
            c = unit_or(c - nrm * math::dot(c, nrm), Vec3{0, -1, 0});
            float lift = st.lift * (0.7f + 0.6f * frand(rs)) * (1.0f + 0.7f * g.volume);
            const bool flyaway = frand(rs) < 0.12f * g.frizz;
            if (flyaway) lift += 0.5f;
            if (st.flow == Flow::SidePart || st.flow == Flow::Fall) {
                // A parting is a line, not a strip: roots within a spacing of it move back against
                // the comb to start 0.8 mm from the line and leave the scalp flatter there, as real
                // parted hair does (ADR-0637). It fades out toward the crown with the split.
                const float dp = q.x - st.part_x, reach = 1.3f * st.spacing;
                const float on = (1.0f - smooth(-30.0f, -80.0f, q.z)) * smooth(0.25f, 0.55f, nrm.y) * (1.0f - std::max(-sweep, 0.0f));
                if (on > 0 && std::abs(dp) < reach && c.x * dp > 0) {
                    const float back = std::min((std::abs(dp) - 0.8f) / std::max(std::abs(c.x), 0.35f), 12.0f) * on;
                    if (back > 0) {
                        Vec3 at = root - c * (back * mm);
                        at = at - sdf.grad(at) * sdf.sample(at);
                        root = at;
                        nrm = sdf.grad(at);
                        q = (root - F.eyes) / mm;
                    }
                    lift *= 1.0f - 0.5f * on * (1.0f - std::abs(dp) / reach);
                }
            }
            // ADR-2650: loose locks. Tied hair leaves some temple and sideburn locks out of the tie:
            // picked by where they root (no random draws, so other grooms keep their strands), they
            // fall free in front of the ears instead, shorter and finer than the gathered hair.
            bool free_lock = false;
            float free_len = 1.0f;
            if (loose > 0) {
                const Vec3 lq = (root - F.eyes) / mm;
                const float beside = smooth(30.0f, 46.0f, std::abs(lq.x)), front = smooth(-45.0f, -22.0f, lq.z),
                            low = smooth(70.0f, 40.0f, lq.y);
                const auto hx = [](std::uint32_t x) {
                    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
                    return float(x >> 8) / float(1u << 24);
                };
                const auto cell = [](float c4) { return std::uint32_t(std::int32_t(std::floor(c4 / 4.0f)) + 4096); };
                const std::uint32_t key0 = cell(lq.x) * 73856093u ^ cell(lq.y) * 19349663u ^ cell(lq.z) * 83492791u ^
                                           std::uint32_t(layer) * 2246822519u ^ options.seed * 2654435761u;
                free_lock = layer > 0 && hx(key0) < loose * beside * front * low * 0.5f; // outer layers: the inner one keeps the coverage
                free_len = 0.3f + 0.28f * hx(key0 ^ 0x5bd1e995u);
            }
            const float region = region_length(root);
            const float rnd_len = (1.0f - 0.18f * frand(rs)) * (1.0f - 0.45f * g.layers * frand(rs));
            const float len = length * region * (layer == 0 ? 0.88f : 1.0f) * rnd_len * (0.55f + 0.45f * m) * (free_lock ? free_len : 1.0f) * mm;
            const float cut_scale = std::clamp(options.length_scale, 0.3f, 2.0f) * region * (1.0f - 0.35f * g.layers * frand(rs));
            const int S = std::max(st.segments * 2, curl > 0 ? int(std::ceil(len / mm / std::max(curl_wave, 4.0f) * 10.0f)) : 0);
            const float ds = len / float(std::min(S, 160));
            const int steps = std::min(S, 160);
            if (free_lock) {
                const Vec3 fall{0.12f * (root.x > F.eyes.x ? 1.0f : -1.0f), -1.0f, 0.3f};
                c = unit_or(fall - nrm * math::dot(fall, nrm), c);
            }
            Vec3 dir = unit_or(c * std::cos(lift) + nrm * std::sin(lift), c);
            std::vector<Vec3> pts{root - nrm * (0.8f * mm)};
            Vec3 p = root;
            pts.push_back(p);
            const float cut_y = F.eyes.y + st.cut * cut_scale * mm;
            // Bangs (forward sweep): strands that fall in front of the face are cut at a fringe
            // line, by default just over the brows; `fringe` lowers it (1.5 eye level), and
            // layers make the edge wispy. Without this a forward comb drapes over the nose.
            const bool bangs = sweep < -0.2f;
            // Swept bangs (ADR-0672) are longer on the side they fall to: up to 12 mm at the far side.
            const float toward = g.bang_side == 0 ? 0.0f : std::clamp((g.bang_side > 0 ? q.x : -q.x) / 40.0f, -1.0f, 1.0f);
            const auto wisp_drop = [&](std::uint32_t& seed_state) { // two draws in a fixed order (platform-identical)
                if (g.wisp <= 0) return 0.0f;
                const float a = frand(seed_state), b = frand(seed_state);
                return g.wisp * (18.0f * a * a - 5.0f * b) * mm;
            };
            const float wd = wisp_drop(rs);
            const float bang_y = F.eyes.y + (std::clamp(30.0f - 26.0f * g.fringe, -18.0f, 28.0f) -
                                             (4.0f + 8.0f * g.layers) * frand(rs) - 12.0f * std::abs(g.bang_side) * (0.5f + 0.5f * toward)) * mm -
                               // Wispy (ADR-0678): a few locks hang well past the line, others stop short.
                               wd;
            bool cut = false, tied = false;
            bool bang_cut = false;
            Vec3 tail_spread{};
            const Vec3 tie_w = F.eyes + tie_q * mm;
            for (int i = 0; i < steps && !cut; ++i) {
                const Vec3 gr = sdf.grad(p);
                // Comb flow fades out and gravity takes over along the strand.
                const float along = float(i) / float(steps);
                float flow_w = 0.35f * (1 - along);
                float grav = gravity * (0.4f + along);
                float hold = hug;
                if (st.flow == Flow::Tie && !tied && !free_lock) flow_w = 0.9f, grav = 0.0f;
                if (free_lock) grav = 0.22f * (0.4f + along), hold = 0.5f; // falls like a long cut
                if (tied) flow_w = 0.0f, grav = 0.3f, hold = 0.0f;
                Vec3 flow = free_lock ? Vec3{0.12f * (p.x > F.eyes.x ? 1.0f : -1.0f), -1.0f, 0.3f} : flow_at((p - F.eyes) / mm, gr);
                flow = unit_or(flow - gr * math::dot(flow, gr), flow);
                // Face framing (ADR-0640): beside the face and below the brows, side hair is steered
                // forward and slightly in, so it falls round the cheeks (or back behind the ears).
                Vec3 frame_v{0, 0, 0};
                const float frame_k = free_lock ? std::max(frame, 0.25f) : frame;
                if (frame_k != 0 && !tied) {
                    const Vec3 fq = (p - F.eyes) / mm;
                    const float wf = smooth(15.0f, -10.0f, fq.y) * smooth(30.0f, 50.0f, std::abs(fq.x)) * smooth(-95.0f, -55.0f, fq.z);
                    frame_v = (frame_k > 0 ? Vec3{-0.35f * (fq.x > 0 ? 1.0f : -1.0f), 0, 1} : Vec3{0, 0, -1}) * (0.35f * std::abs(frame_k) * wf);
                    // A tucked side (ADR-0672) is not framed forward.
                    if (tuck_w > 0 && frame > 0 && tuck_s * fq.x > 0) frame_v = frame_v * (1.0f - tuck_w);
                }
                dir = unit_or(dir + flow * flow_w + down * grav + tail_spread * (1.0f - along) + frame_v, dir);
                Vec3 n = p + dir * ds;
                if (tuck_w > 0 && !tied) {
                    // Tucked (ADR-0672): on the tucked side, hair in front of the ear is led behind it.
                    const Vec3 nq = (n - F.eyes) / mm;
                    const float lat = smooth(ear_q.x - 34.0f, ear_q.x - 16.0f, tuck_s * nq.x);
                    const float tall = smooth(ear_q.y + 34.0f, ear_q.y + 18.0f, nq.y) * smooth(ear_q.y - 40.0f, ear_q.y - 22.0f, nq.y);
                    const float behind = ear_q.z - 16.0f;
                    const float tw = tuck_w * lat * tall * smooth(behind - 4.0f, behind + 6.0f, nq.z);
                    if (tw > 0) n.z += ((behind - nq.z) * mm) * std::min(1.0f, 0.9f * tw);
                }
                const float d = sdf.sample(n);
                // ADR-2650: a gathered tail is springy and stands off the back of the head (about
                // 20 mm, more with volume) instead of draping down the skull.
                // It grows in over the first 40 mm past the band, so the tail leaves the tie along
                // its own direction rather than being shoved off the scalp there.
                const float stand = tied ? smooth(0.0f, 40.0f * mm, math::length(n - tie_w)) : 0.0f;
                const float shell_n = shell + (20.0f + 15.0f * std::max(g.volume, 0.0f)) * mm * stand;
                if (d < shell_n) n = n + sdf.grad(n) * (shell_n - d);
                else if (hold > 0 && d < shell + 14.0f * mm) {
                    // Hair hugs the skull but hangs free below the occiput (it does not follow the nape).
                    const float skull = smooth(-75.0f, -35.0f, (n.y - F.eyes.y) / mm);
                    n = n - sdf.grad(n) * ((d - shell) * hold * 0.6f * skull);
                }
                n = p + unit_or(n - p, dir) * ds;
                // Gathered once it reaches the band, or once it passes it (it never orbits the tie).
                const bool at_tie = math::length(n - tie_w) < 16.0f * mm ||
                                    (math::length(n - tie_w) < 45.0f * mm && math::dot(tie_w - n, dir) < 0.0f);
                bool jumped = false;
                if (st.flow == Flow::Tie && !tied && !free_lock && at_tie) {
                    // Gathered: through the band, then the tail hangs back and down.
                    // A round bunch (disk across the tail axis), each strand fanning slightly outward.
                    const float ang = 6.2832f * frand(rs), rr = std::sqrt(frand(rs));
                    const Vec3 radial{std::cos(ang), std::sin(ang) * 0.94f, std::sin(ang) * 0.34f};
                    // ADR-2650: volume makes a fuller tail that springs back off the head before
                    // it falls (a 9 mm bunch at 0, up to 20 mm at +1).
                    const float tv = std::max(g.volume, 0.0f);
                    n = tie_w + radial * (rr * (9.0f + 11.0f * tv) * mm);
                    dir = unit_or(Vec3{0, -0.35f + 0.3f * tv, -1} + radial * ((0.35f + 0.25f * tv) * rr), dir);
                    tail_spread = radial * ((0.05f + 0.05f * tv) * rr);
                    tied = true;
                    jumped = true;
                }
                if (bangs && !tied) {
                    const Vec3 nq = (n - F.eyes) / mm;
                    const float face = smooth(-30.0f, -10.0f, nq.z) * (1.0f - smooth(50.0f, 62.0f, std::abs(nq.x)));
                    if (face > 0.5f && n.y < bang_y) {
                        const float f = (p.y - bang_y) / std::max(p.y - n.y, 1e-6f);
                        n = p + (n - p) * std::clamp(f, 0.0f, 1.0f);
                        cut = true;
                        bang_cut = true;
                    }
                }
                if (!cut && n.y < cut_y) {
                    const float f = (p.y - cut_y) / std::max(p.y - n.y, 1e-6f);
                    n = p + (n - p) * std::clamp(f, 0.0f, 1.0f);
                    cut = true;
                }
                if (!jumped) dir = unit_or(n - p, dir);
                p = n;
                pts.push_back(p);
            }
            // Resample to equal segments (plus the buried root point); curls need more rows.
            std::vector<float> acc{0};
            for (std::size_t i = 1; i < pts.size(); ++i) acc.push_back(acc.back() + math::length(pts[i] - pts[i - 1]));
            const float L = acc.back();
            if (L < 3.0f * mm) continue;
            Card card;
            const int seg = curl > 0 ? std::clamp(int(std::ceil(L / mm / std::max(curl_wave, 4.0f) * 6.0f)), st.segments, 48) : st.segments;
            for (int i = 0; i <= seg; ++i) {
                const float target_len = L * float(i) / float(seg);
                std::size_t j = 1;
                while (j + 1 < acc.size() && acc[j] < target_len) ++j;
                const float f = (target_len - acc[j - 1]) / std::max(acc[j] - acc[j - 1], 1e-9f);
                card.p.push_back(pts[j - 1] + (pts[j] - pts[j - 1]) * std::clamp(f, 0.0f, 1.0f));
            }
            // Curl and frizz (ADR-0638): a helix (or a flat wave) round the combed path, growing in
            // over the first 12 mm so the roots leave the scalp cleanly, then kept outside the head.
            if (curl > 0 || g.frizz > 0) {
                const float r0 = curl * curl_r * (0.75f + 0.5f * frand(rs)) * mm, ph0 = 6.2832f * frand(rs);
                const float flat = st.curl_flat;
                const std::vector<Vec3> base = card.p;
                for (int i = 1; i <= seg; ++i) {
                    const float sl = L * float(i) / float(seg);
                    const Vec3 tng = unit_or(base[std::size_t(std::min(i + 1, seg))] - base[std::size_t(i - 1)], Vec3{0, -1, 0});
                    const Vec3 out = sdf.grad(base[std::size_t(i)]);
                    const Vec3 sd = unit_or(math::cross(tng, out), Vec3{1, 0, 0});
                    const Vec3 up = unit_or(math::cross(sd, tng), out);
                    const float ramp = smooth(0.0f, 12.0f * mm, sl);
                    Vec3 o{0, 0, 0};
                    if (curl > 0) {
                        const float ph = ph0 + 6.2832f * sl / (curl_wave * mm);
                        o = (sd * std::cos(ph) + up * (flat * std::sin(ph))) * (r0 * ramp);
                    }
                    if (g.frizz > 0) {
                        const float fz = g.frizz * 1.6f * mm * (sl / std::max(L, 1e-6f)) * (flyaway ? 3.0f : 1.0f);
                        o = o + Vec3{frand(rs) - 0.5f, frand(rs) - 0.5f, frand(rs) - 0.5f} * (2.0f * fz);
                    }
                    Vec3 np = base[std::size_t(i)] + o;
                    const float d = sdf.sample(np), keep = std::max(0.5f * shell, 1.0f * mm);
                    if (d < keep) np = np + sdf.grad(np) * (keep - d);
                    card.p[std::size_t(i)] = np;
                }
            }
            // Wispy bangs (ADR-0678) thin out in the outer layers, so the forehead shows between pieces.
            if (g.wisp > 0 && bang_cut && layer >= 1 && frand(rs) < 0.3f * g.wisp) continue; // no draw at 0: other grooms keep their seeds
            card.cut = cut, card.bang = bang_cut;
            card.layer = layer, card.shell = shell, card.dir = dir;
            card.width = st.card_width * g.width * (curl > 0.5f ? 0.8f : 1.0f) * (layer == 2 ? 0.85f : 1.0f) * (0.8f + 0.4f * frand(rs)) * mm * (0.6f + 0.4f * m);
            if (flyaway) card.width *= 0.35f;
            if (free_lock) card.width *= 0.35f; // ADR-2650: loose locks are finer pieces
            card.variant = int(frand(rs) * kVariants) % kVariants;
            card.vmax = std::clamp(L / (120.0f * mm), 0.35f, 1.0f);
            card.length_mm = L / mm; // short cards use the root end of the atlas
            cards.push_back(std::move(card));
        }
    }
    if (cards.empty()) return false;
    // Clumping (ADR-0676). Real hair parts into locks: strands that grow near each other are
    // pulled together toward their ends, which is what makes a cut read as pieces with pointed
    // tips instead of a smeared sheet. Groomers (XGen, Ornatrix, Houdini, Unreal's groom) do it
    // with clump guides; here the cards of all layers are split into clumps by a greedy Poisson
    // pick of leaders over the roots (a lock is a bundle through the whole mass), and each follower is drawn toward its leader at the same arc
    // length, by `clump` times a profile that is zero at the root and full at the tip.
    const float clump = g.clump;
    if (clump > 0) {
        const float radius = 24.0f * g.width * mm;
        std::vector<int> leader(cards.size(), -1);
        std::vector<std::size_t> order(cards.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::uint32_t cs = 0xC1u + options.seed * 31u;
        for (std::size_t i = order.size(); i > 1; --i) std::swap(order[i - 1], order[std::size_t(frand(cs) * float(i)) % i]);
        std::vector<std::size_t> leaders;
        for (const std::size_t i : order) {
            float best = radius;
            int lb = -1;
            for (const std::size_t l : leaders) {
                const float d = math::length(cards[l].p[1] - cards[i].p[1]);
                if (d < best) best = d, lb = int(l);
            }
            if (lb < 0) leaders.push_back(i);
            else leader[i] = lb;
        }
        // Arc lengths of the leaders, to sample them at a follower's distance from the root.
        const auto at_length = [&](const Card& c, float sl) {
            float acc = 0;
            for (std::size_t i = 1; i < c.p.size(); ++i) {
                const float l = math::length(c.p[i] - c.p[i - 1]);
                if (acc + l >= sl) return c.p[i - 1] + (c.p[i] - c.p[i - 1]) * ((sl - acc) / std::max(l, 1e-9f));
                acc += l;
            }
            return c.p.back();
        };
        const std::vector<Card> before = cards;
        for (std::size_t i = 0; i < cards.size(); ++i) {
            if (leader[i] < 0) continue;
            const Card& L = before[std::size_t(leader[i])];
            Card& c = cards[i];
            // Each strand keeps a little of its own offset at the tip (pieces are not needles).
            const float own = 0.12f + 0.18f * frand(cs);
            float sl = 0;
            for (std::size_t k = 1; k < c.p.size(); ++k) {
                sl += math::length(before[i].p[k] - before[i].p[k - 1]);
                const float t = float(k) / float(c.p.size() - 1);
                const float prof = smooth(0.05f, 0.75f, t);
                const Vec3 target = at_length(L, sl);
                Vec3 np = c.p[k] + (target - c.p[k]) * (clump * (1.0f - own) * prof);
                const float d = sdf.sample(np), keep = std::max(0.5f * c.shell, 1.0f * mm);
                if (d < keep) np = np + sdf.grad(np) * (keep - d);
                c.p[k] = np;
            }
            c.width *= 1.0f - 0.25f * clump;
        }
    }
    for (Card& c : cards) {
        const int seg = int(c.p.size()) - 1;
        c.side.clear();
        for (int i = 0; i <= seg; ++i) {
            const Vec3 tng = unit_or(c.p[std::size_t(std::min(i + 1, seg))] - c.p[std::size_t(std::max(i - 1, 0))], c.dir);
            Vec3 out = sdf.grad(c.p[std::size_t(i)]);
            if (std::abs(math::dot(out, tng)) > 0.95f) out = unit_or(c.p[std::size_t(i)] - (F.eyes + Vec3{0, 20.0f * mm, -70.0f * mm}), Vec3{0, 1, 0});
            c.side.push_back(unit_or(math::cross(tng, out), Vec3{1, 0, 0}));
        }
    }
    {
        Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
        for (const Card& c : cards)
            for (const Vec3& p : c.p) lo = math::min(lo, p), hi = math::max(hi, p);
        const SkinTris tris(body, lo - Vec3{0.02f, 0.02f, 0.02f}, hi + Vec3{0.02f, 0.02f, 0.02f}, 8.0f * mm);
        for (Card& c : cards)
            for (std::size_t i = 1; i < c.p.size(); ++i) c.p[i] = tris.push_out(c.p[i], 0.8f * mm);
    }
    // Highlights and the face frame (ADR-1800). A highlight is a section of hair dyed through all
    // its layers, so locks are picked by where they root: 7 x 7 x 7 head-mm cells of the scalp,
    // each taken whole with probability `highlights` (cards rooted in one cell share the
    // colour, as a foil does). The face frame takes the locks rooted within about 25 mm of the
    // front hairline, from temple to temple. No random draws: other grooms keep their strands.
    if (g.highlights > 0 || g.face_frame > 0) {
        const auto hash01 = [](std::uint32_t x) {
            x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
            return float(x >> 8) / float(1u << 24);
        };
        for (Card& c : cards) {
            const Vec3 r = c.p.size() > 1 ? c.p[1] : c.p[0];
            const Vec3 q = (r - F.eyes) / mm;
            const auto cx = std::uint32_t(std::int32_t(std::floor(q.x / 7.0f)) + 4096),
                       cy = std::uint32_t(std::int32_t(std::floor(q.y / 7.0f)) + 4096),
                       cz = std::uint32_t(std::int32_t(std::floor(q.z / 7.0f)) + 4096);
            const float hv = hash01(cx * 73856093u ^ cy * 19349663u ^ cz * 83492791u ^ (options.seed * 2654435761u));
            if (hv < g.highlights) c.tone = 1;
            if (g.face_frame > 0) {
                const Vec3 d = r - SM.centre;
                const float az = std::atan2(d.x, d.z) * 180.0f / kPi, el = std::atan2(d.y, std::hypot(d.x, d.z)) * 180.0f / kPi;
                const float band = smooth(75.0f, 55.0f, std::abs(az)) * smooth(hairline(SM, az, g) + 18.0f, hairline(SM, az, g) + 12.0f, el);
                // The frame thins out from the face back: the closer to the hairline, the surer.
                if (band > 0 && hash01(cx * 2246822519u ^ cy * 3266489917u ^ cz * 668265263u) < g.face_frame * band * 1.2f) c.tone = 1;
            }
        }
    }
    grown_out.cards = std::move(cards);
    grown_out.g = g;
    grown_out.clump = clump;
    grown_out.curl = curl;
    grown_out.F = F;
    grown_out.sdf = sdf;
    grown_out.head = head, grown_out.neck = neck, grown_out.chest = chest;
    grown_out.parted = st.flow == Flow::SidePart || st.flow == Flow::Fall;
    grown_out.part_x = st.part_x;
    grown_out.length_mm = length;
    return true;
}
} // namespace

bool add_hair(Body& body, const HairOptions& options) {
    if (body.model != Model::Mimic || body.parts.empty() || options.style == HairStyle::None) return false;
    for (const BodyPart& p : body.parts)
        if (p.name == "hair_scalp") return false;
    Grown grown;
    if (!grow_cards(body, options, grown)) return false;
    body.hair = grown.g; // the scalp mask (and the skin painter's scalp tone) follow the groom's hairline
    const std::vector<Card>& cards = grown.cards;
    const HairShape& g = grown.g;
    const float clump = grown.clump, curl = grown.curl;
    const Frame& F = grown.F;
    const Sdf& sdf = grown.sdf;
    const float mm = F.mm;
    const int head = grown.head, neck = grown.neck, chest = grown.chest;

    // Append the part. The atlas carries the colour (ADR-0638), so the factor is white.
    BodyPart part;
    part.name = "hair_scalp";
    part.first_index = std::uint32_t(body.indices.size());
    part.base_color = {1.0f, 1.0f, 1.0f, 1.0f};
    // With the anisotropic highlight (glb.cpp). 0.6 by default (glossier reads as wet plastic on
    // light hair); `shine` moves it 0.85 .. 0.3, since black hair reads through its highlights (ADR-0777).
    {
        const float sh = std::clamp(g.shine, -1.0f, 1.0f);
        part.roughness = sh >= 0 ? 0.6f - 0.3f * sh : 0.6f - 0.25f * sh;
    }
    part.double_sided = true;
    part.alpha_cutoff = 0.35f;
    const float neck_y = body.joints[std::size_t(neck)].world_position.y, chest_y = body.joints[std::size_t(chest)].world_position.y;
    const float head_y = body.joints[std::size_t(head)].world_position.y;
    const float strand_amt = std::clamp(g.strands, 0.0f, 1.0f);
    const auto weights_at = [&](Vec3 P, SkinJoints& j, SkinWeights& wt) {
        j = {std::uint16_t(head), std::uint16_t(neck), std::uint16_t(chest), 0};
        const float below = smooth(neck_y + 0.25f * (head_y - neck_y), neck_y - 0.02f, P.y);
        const float chest_w = smooth(neck_y - 0.02f, chest_y + 0.05f, P.y);
        wt = {1.0f - below, below * (1.0f - chest_w), below * chest_w, 0};
        for (int q = 0; q < 4; ++q)
            if (wt[std::size_t(q)] <= 0.0f) wt[std::size_t(q)] = 0.0f, j[std::size_t(q)] = 0;
        if (wt[0] <= 0.0f) std::swap(j[0], j[2]), std::swap(wt[0], wt[2]);
    };
    // ADR-1800: with highlights the atlas holds a second set of variants in the highlight colour
    // to the right of the first; a highlighted card samples its variant there. Under an ombre each
    // tone's set is kOmbreBuckets groups of strands dyed for one card length (ombre_distance), so
    // the dye lands at the same distance from the root on short layers as on long ones; the
    // variants per group shrink so that a dyed atlas is always two atlas squares wide.
    const bool toned = std::any_of(cards.begin(), cards.end(), [](const Card& c) { return c.tone != 0; });
    const bool ombre = g.ombre > 0;
    const int buckets = ombre ? kOmbreBuckets : 1;
    const int per_bucket = ombre ? (toned ? 2 : 4) : kVariants;
    const int tone_columns = buckets * per_bucket, columns = tone_columns * (toned ? 2 : 1);
    for (const Card& c : cards) {
        if (strand_amt > 0 && c.layer > 0) continue; // drawn as strand bundles below (ADR-0780)
        const auto first = std::uint32_t(body.positions.size());
        const int seg = int(c.p.size()) - 1;
        const float ov = std::clamp(c.length_mm / std::max(grown.length_mm, 1.0f), 0.05f, 1.0f);
        const int bucket = ombre ? std::clamp(int(std::lround(ov * float(kOmbreBuckets))) - 1, 0, kOmbreBuckets - 1) : 0;
        const int col = (c.tone != 0 ? tone_columns : 0) + bucket * per_bucket + c.variant % per_bucket;
        const float u0 = (float(col) + 0.04f) / float(columns), u1 = (float(col) + 0.96f) / float(columns);
        for (int i = 0; i <= seg; ++i) {
            const float t = float(i) / float(seg);
            // Clumps keep their width to near the end; the atlas's staggered strand tips do the
            // thinning (a linear taper left long hair sparse and see-through below the ears).
            // Clumped locks (ADR-0676) also narrow to a point, so their ends read as pieces.
            // Wispy cut ends (ADR-0678) narrow to a point over the last half, so a cut line reads as
            // separate tapered pieces instead of one square edge.
            const float wisp_t = c.cut ? 1.0f - 0.8f * g.wisp * smooth(0.45f, 1.0f, t) : 1.0f;
            const float w = c.width * (1.0f - 0.45f * t * t * t) * (1.0f - 0.6f * clump * t * t) * wisp_t * 0.5f;
            const Vec3 P = c.p[std::size_t(i)], B = c.side[std::size_t(i)];
            const Vec3 tng = unit_or(c.p[std::size_t(std::min(i + 1, seg))] - c.p[std::size_t(std::max(i - 1, 0))], Vec3{0, -1, 0});
            Vec3 n = unit_or(math::cross(B, tng), Vec3{0, 1, 0});
            if (math::dot(n, sdf.grad(P)) < 0) n = n * -1.0f;
            // Normals bent toward the head's shell normal: the cards shade as one mass of hair
            // instead of as separate shingles (ADR-0637).
            // Toward the ends the cards keep more of their own normal, so hanging hair breaks into
            // clumps instead of reading as one moulded shell.
            const float shell_w = 0.65f * (1.0f - 0.45f * smooth(0.3f, 1.0f, t) * smooth(60.0f, 160.0f, c.length_mm));
            n = unit_or(n * (1.0f - shell_w) + sdf.grad(P) * shell_w, n);
            // Head near the scalp; long hair resting below the neck blends to Neck and Chest.
            SkinJoints j{std::uint16_t(head), std::uint16_t(neck), std::uint16_t(chest), 0};
            const float below = smooth(neck_y + 0.25f * (head_y - neck_y), neck_y - 0.02f, P.y);
            const float chest_w = smooth(neck_y - 0.02f, chest_y + 0.05f, P.y);
            SkinWeights wt{1.0f - below, below * (1.0f - chest_w), below * chest_w, 0};
            // Unused influences point at joint 0 (glTF: no joint with zero weight).
            for (int q = 0; q < 4; ++q)
                if (wt[std::size_t(q)] <= 0.0f) wt[std::size_t(q)] = 0.0f, j[std::size_t(q)] = 0;
            if (wt[0] <= 0.0f) std::swap(j[0], j[2]), std::swap(wt[0], wt[2]); // keep slot 0 weighted
            for (int k = 0; k < 2; ++k) {
                body.positions.push_back(P + B * (k == 0 ? -w : w));
                body.normals.push_back(n);
                // Short cards use the root end of the atlas, but their last 40 % runs out to the
                // atlas tip so the strands end staggered there instead of cut square (ADR-0637).
                // ADR-1800: under an ombre the atlas's v is the distance from the root as a share
                // of the style's length (the same colour at the same distance along every strand,
                // however long it is), and only the last fifth runs on to the atlas's tips.
                const float v = g.ombre > 0 ? (t < 0.8f ? t * ov : 0.8f * ov + (1.0f - 0.8f * ov) * (t - 0.8f) / 0.2f)
                                            : t < 0.6f ? t * c.vmax : 0.6f * c.vmax + (1.0f - 0.6f * c.vmax) * (t - 0.6f) / 0.4f;
                body.uvs.push_back({k == 0 ? u0 : u1, v});
                body.skin_joints.push_back(j);
                body.skin_weights.push_back(wt);
            }
        }
        for (int i = 0; i < seg; ++i) {
            const std::uint32_t a = first + std::uint32_t(2 * i), b = a + 1, c2 = a + 2, d = a + 3;
            // Wound so the face normal is the outward vertex normal: double-sided shaders flip the
            // normal on back faces, and the reverse winding lit every card from inside the head.
            body.indices.insert(body.indices.end(), {a, b, c2, b, d, c2});
        }
    }
    part.index_count = std::uint32_t(body.indices.size()) - part.first_index;
    const std::uint32_t ts = std::clamp<std::uint32_t>(options.texture_size, 256, 4096);
    AtlasLook al;
    al.color = Vec3{options.color[0], options.color[1], options.color[2]};
    al.grey = g.grey, al.roots = g.roots, al.tips = g.tips, al.wave = 0.5f * curl, al.frizz = g.frizz;
    al.ombre = g.ombre, al.ombre_shift = g.ombre_shift, al.ombre_contrast = g.ombre_contrast;
    al.ombre_color = Vec3{g.ombre_r, g.ombre_g, g.ombre_b};
    std::vector<float> column_length;
    if (ombre)
        for (int k = 0; k < tone_columns; ++k) column_length.push_back(ombre_bucket_length(k / per_bucket));
    const std::uint32_t tone_w = ts / std::uint32_t(kVariants) * std::uint32_t(tone_columns);
    if (!toned) body.textures.push_back({"HairCards", tone_w, ts, bake_atlas(ts, options.seed, al, tone_columns, column_length)});
    else {
        // The same strands (same seed) in the highlight colour, side by side with the natural set.
        std::vector<std::uint8_t> nat = bake_atlas(ts, options.seed, al, tone_columns, column_length);
        AtlasLook hl = al;
        hl.color = Vec3{g.highlight_r, g.highlight_g, g.highlight_b};
        const std::vector<std::uint8_t> lit = bake_atlas(ts, options.seed, hl, tone_columns, column_length);
        std::vector<std::uint8_t> both(std::size_t(tone_w) * ts * 8);
        const std::size_t row = std::size_t(tone_w) * 4;
        for (std::uint32_t y = 0; y < ts; ++y) {
            std::copy_n(nat.begin() + std::ptrdiff_t(y * row), row, both.begin() + std::ptrdiff_t(2 * y * row));
            std::copy_n(lit.begin() + std::ptrdiff_t(y * row), row, both.begin() + std::ptrdiff_t((2 * y + 1) * row));
        }
        body.textures.push_back({"HairCards", 2 * tone_w, ts, std::move(both)});
    }
    part.base_color_texture = int(body.textures.size() - 1);
    const float part_rough = part.roughness;
    body.parts.push_back(std::move(part));
    if (strand_amt > 0) {
        // Strand bundles (ADR-0780). Each outer card becomes several thin ribbons spread across
        // its width and a little through its thickness, following the card's own (clumped,
        // collided) spine, so the styled shape is kept while the mass breaks into strands:
        // separate highlights, see-through cut ends and tips of staggered length. Ribbons are
        // 0.24 mm at the root tapering to 0.05 mm (a few fibres each; real hair is 0.05-0.1 mm)
        // and turned about the strand by a random angle so no view sees them all edge-on.
        BodyPart sp;
        sp.name = "hair_strands";
        sp.first_index = std::uint32_t(body.indices.size());
        sp.base_color = {1.0f, 1.0f, 1.0f, 1.0f};
        sp.roughness = part_rough;
        sp.double_sided = true;
        std::uint32_t ss = 0x57A9Du + options.seed * 977u;
        const auto at_t = [](const Card& c, float t) {
            const float f = std::clamp(t, 0.0f, 1.0f) * float(c.p.size() - 1);
            const std::size_t i = std::min(std::size_t(f), c.p.size() - 2);
            const float a = f - float(i);
            return std::pair{c.p[i] + (c.p[i + 1] - c.p[i]) * a, c.side[i] + (c.side[i + 1] - c.side[i]) * a};
        };
        for (const Card& c : cards) {
            if (c.layer == 0) continue;
            const int ns = std::clamp(int(std::lround(c.width / (0.5f * mm) * strand_amt)), 2, 40);
            const int seg = std::max(8, int(c.p.size()) - 1);
            for (int s = 0; s < ns; ++s) {
                const float lat = (float(s) + frand(ss)) / float(ns) - 0.5f; // -0.5 .. 0.5 across the card
                const float depth = (frand(ss) - 0.5f) * (1.0f + 1.5f * float(c.layer)) * mm;
                // Cut ends stagger strongly (wispy ends, ADR-0678); free ends a little.
                const float lf = c.cut ? 1.0f - (0.15f + 0.45f * g.wisp) * frand(ss) * frand(ss) : 1.0f - 0.12f * frand(ss);
                const float ang = 6.2832f * frand(ss);
                const float wav = (frand(ss) - 0.5f) * 0.8f * mm, wph = 6.2832f * frand(ss), wfr = 2.0f + 3.0f * frand(ss);
                const float u = toned ? (float(c.tone != 0) + frand(ss)) * 0.5f : frand(ss); // ADR-1800: right half highlights
                const auto first = std::uint32_t(body.positions.size());
                for (int i = 0; i <= seg; ++i) {
                    const float t = float(i) / float(seg) * lf;
                    const auto [P0, B0] = at_t(c, t);
                    const Vec3 B = unit_or(B0, Vec3{1, 0, 0});
                    const auto [Pn, Bn] = at_t(c, std::min(1.0f, t + 0.02f));
                    (void)Bn;
                    const Vec3 tng = unit_or(Pn - P0, c.dir);
                    Vec3 out = unit_or(math::cross(B, tng), Vec3{0, 1, 0});
                    if (math::dot(out, sdf.grad(P0)) < 0) out = out * -1.0f;
                    // The card's taper (clumped locks narrow to a point) carries over to the spread.
                    const float spread = c.width * (1.0f - 0.45f * t * t * t) * (1.0f - 0.6f * clump * t * t);
                    const float off = std::sin(t * wfr * 6.2832f + wph) * wav * t;
                    Vec3 P = P0 + B * (lat * spread + off) + out * (depth * (0.4f + 0.6f * t));
                    const float dd = sdf.sample(P);
                    if (dd < 0.6f * mm) P = P + sdf.grad(P) * (0.6f * mm - dd);
                    // Ribbon side: the card's side turned about the strand.
                    const Vec3 side = unit_or(B * std::cos(ang) + out * std::sin(ang), B);
                    const float hw = (0.12f - 0.095f * smooth(0.2f, 1.0f, t / std::max(lf, 1e-3f))) * mm;
                    Vec3 n = unit_or(math::cross(side, tng), out);
                    if (math::dot(n, sdf.grad(P)) < 0) n = n * -1.0f;
                    n = unit_or(n * 0.4f + sdf.grad(P) * 0.6f, n);
                    SkinJoints j{};
                    SkinWeights wt{};
                    weights_at(P, j, wt);
                    for (int k = 0; k < 2; ++k) {
                        body.positions.push_back(P + side * (k == 0 ? -hw : hw));
                        body.normals.push_back(n);
                        body.uvs.push_back({u, t});
                        body.skin_joints.push_back(j);
                        body.skin_weights.push_back(wt);
                    }
                }
                for (int i = 0; i < seg; ++i) {
                    const std::uint32_t a = first + std::uint32_t(2 * i), b = a + 1, c2 = a + 2, d = a + 3;
                    body.indices.insert(body.indices.end(), {a, b, c2, b, d, c2});
                }
            }
        }
        sp.index_count = std::uint32_t(body.indices.size()) - sp.first_index;
        // Strand colour: one column per strand (u), root (v 0) to tip (v 1); opaque.
        constexpr std::uint32_t kSW = 128, kSH = 64;
        std::vector<std::uint8_t> tex(std::size_t(kSW * kSH * 4));
        std::uint32_t cs2 = 0xC0105u + options.seed;
        const auto srgb = [](float l) {
            l = std::clamp(l, 0.0f, 1.0f);
            return std::uint8_t(std::lround(255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f)));
        };
        for (std::uint32_t x = 0; x < kSW; ++x) {
            const float bright = 0.75f + 0.5f * frand(cs2);
            const bool grey = frand(cs2) < std::pow(g.grey, 2.2f);
            const bool lit = toned && x >= kSW / 2;
            for (std::uint32_t y = 0; y < kSH; ++y) {
                const float v = (float(y) + 0.5f) / float(kSH);
                Vec3 col = (lit ? Vec3{g.highlight_r, g.highlight_g, g.highlight_b} : al.color) * bright;
                if (grey) col = Vec3{0.62f, 0.6f, 0.56f};
                col = col + (al.ombre_color * bright - col) * ombre_weight(al.ombre, al.ombre_shift, al.ombre_contrast, v);
                col = col * (1.0f - 0.5f * g.roots * smooth(0.25f, 0.0f, v));
                col = col * (1.0f + (g.tips > 0 ? 1.5f : 0.6f) * g.tips * smooth(0.5f, 1.0f, v));
                const std::size_t o = (std::size_t(y) * kSW + x) * 4;
                tex[o] = srgb(col.x), tex[o + 1] = srgb(col.y), tex[o + 2] = srgb(col.z), tex[o + 3] = 255;
            }
        }
        body.textures.push_back({"HairStrands", kSW, kSH, std::move(tex)});
        sp.base_color_texture = int(body.textures.size() - 1);
        body.parts.push_back(std::move(sp));
    }
    return true;
}


float hair_ombre_weight(float shift, float contrast, float s) noexcept { return ombre_weight(1.0f, shift, contrast, s); }

// ---- Fibre groom (ADR-0783) ---------------------------------------------------------------
// Each grown strand of the groom (a card spine) is the guide of one lock of fibres. A fibre keeps
// a fixed place in the lock's cross-section (an ellipse as wide as the card and about 2.4 mm deep,
// sampled uniformly by area), which the lock's taper and clump pinch toward its spine near the
// tip, so locks end in points; it wanders slowly about that place (two low-frequency waves that
// grow from the root), ends where its own staggered length says, and is pushed out of the skin.
// Roots are spread over the lock's width and held to the scalp over the first few millimetres,
// so fibres grow out of the skin rather than out of a card. A few fibres are flyaways that lift
// off the mass along a curved path. Widths taper over the last part of each fibre.
bool grow_hair_fibres(const Body& body, const HairOptions& options, HairFibres& out, const FibreOptions& fo) {
    out = {};
    Grown G;
    if (!grow_cards(body, options, G) || G.cards.empty()) return false;
    const float mm = G.F.mm;
    const HairShape& g = G.g;
    const float density = std::clamp(fo.density, 0.05f, 2.0f);
    const float seg_len = std::clamp(fo.segment_mm, 0.5f, 10.0f) * mm;
    const float r_root = std::clamp(fo.radius_mm, 0.005f, 0.2f) * 0.001f;
    const float taper = std::clamp(fo.tip_taper, 0.02f, 1.0f);
    const float wander = std::clamp(fo.wander, 0.0f, 3.0f);
    const float fly = std::clamp(fo.flyaways, 0.0f, 5.0f);
    const float cvar = std::clamp(fo.color_variation, 0.0f, 1.0f);
    // A real scalp has about 100 000 hairs; locks share them by width (the cards' coverage).
    double total_w = 0;
    for (const Card& c : G.cards) total_w += double(c.width);
    const double target = std::min(double(fo.max_fibres), 1.0e5 * double(density));
    const float neck_y = body.joints[std::size_t(G.neck)].world_position.y, chest_y = body.joints[std::size_t(G.chest)].world_position.y;
    const float head_y = body.joints[std::size_t(G.head)].world_position.y;
    const auto weights_at = [&](Vec3 P, SkinJoints& j, SkinWeights& wt) {
        j = {std::uint8_t(G.head), std::uint8_t(G.neck), std::uint8_t(G.chest), 0};
        const float below = smooth(neck_y + 0.25f * (head_y - neck_y), neck_y - 0.02f, P.y);
        const float chest_w = smooth(neck_y - 0.02f, chest_y + 0.05f, P.y);
        wt = {1.0f - below, below * (1.0f - chest_w), below * chest_w, 0};
        for (int q = 0; q < 4; ++q)
            if (wt[std::size_t(q)] <= 0.0f) wt[std::size_t(q)] = 0.0f, j[std::size_t(q)] = 0;
        if (wt[0] <= 0.0f) std::swap(j[0], j[2]), std::swap(wt[0], wt[2]);
    };
    const Vec3 base{options.color[0], options.color[1], options.color[2]};
    // Dye (ADR-1800): highlighted locks take the highlight colour; with an ombre every fibre also
    // carries the colour its ends blend to.
    const Vec3 hl_base{g.highlight_r, g.highlight_g, g.highlight_b}, ombre_base{g.ombre_r, g.ombre_g, g.ombre_b};
    const bool dyed = g.ombre > 0;
    out.ombre_shift = g.ombre_shift, out.ombre_contrast = g.ombre_contrast;
    std::uint32_t fs = 0xF1B4Eu + options.seed * 7349u;
    // Normal deviate (Box-Muller) for colour variation.
    const auto gauss = [&]() {
        const float u1 = std::max(frand(fs), 1e-7f), u2 = frand(fs);
        return std::sqrt(-2.0f * std::log(u1)) * std::cos(6.2831853f * u2);
    };
    out.first.push_back(0);
    double owed = 0;
    for (const Card& c : G.cards) {
        if (c.p.size() < 3) continue;
        // Arc lengths along the spine (p[0] is the buried root point, p[1] the root on the skin).
        std::vector<float> acc{0};
        for (std::size_t i = 2; i < c.p.size(); ++i) acc.push_back(acc.back() + math::length(c.p[i] - c.p[i - 1]));
        const float L = acc.back();
        if (L < 2.0f * mm) continue;
        const auto spine = [&](float sl, Vec3& P, Vec3& T, Vec3& B) {
            sl = std::clamp(sl, 0.0f, L);
            std::size_t k = std::size_t(std::upper_bound(acc.begin(), acc.end(), sl) - acc.begin());
            k = std::clamp<std::size_t>(k, 1, acc.size() - 1);
            const float f = (sl - acc[k - 1]) / std::max(acc[k] - acc[k - 1], 1e-9f);
            // Catmull-Rom through the spine points (index i + 1 in c.p), so locks bend smoothly.
            const std::size_t i1 = k, i2 = k + 1;
            const std::size_t i0 = std::max<std::size_t>(i1 - 1, 1), i3 = std::min(i2 + 1, c.p.size() - 1);
            const Vec3 p0 = c.p[i0], p1 = c.p[i1], p2 = c.p[i2], p3 = c.p[i3];
            const float t2 = f * f, t3 = t2 * f;
            P = (p1 * 2.0f + (p2 - p0) * f + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) * 0.5f;
            T = unit_or((p2 - p0) * 0.5f + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * f + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * (1.5f * t2), c.dir);
            B = unit_or(c.side[i1] * (1 - f) + c.side[i2] * f, Vec3{1, 0, 0});
            B = unit_or(B - T * math::dot(B, T), B);
        };
        owed += target * double(c.width) / std::max(total_w, 1e-12);
        const int n = int(std::floor(owed));
        owed -= double(n);
        // Sub-clumps (ADR-1512): a lock is not one smooth ribbon of fibres but a few strands of a
        // few hundred hairs each, which share a path and part from each other along the length
        // (sebum, combing and the cuticle's friction). Each lock gets one per 1.5 mm of width
        // (2-12), each with its own centre in the cross-section and its own slow sway; fibres are
        // drawn toward their strand's centre from the root out, so the mass breaks into strands
        // with gaps between them instead of an even sheet.
        struct Sub {
            float lat, dep, wa, wl, ph, wr;
        };
        std::array<Sub, 12> subs{};
        std::uint32_t ss = 0x5C1Du ^ (std::uint32_t(&c - G.cards.data()) * 2654435761u) ^ (options.seed * 7919u);
        const int nsub = std::clamp(int(std::round(c.width / (1.5f * mm))), 2, 12);
        for (int k = 0; k < nsub; ++k) {
            const float rr = std::sqrt(frand(ss)), aa = 6.2831853f * frand(ss);
            subs[std::size_t(k)] = {0.42f * rr * std::cos(aa), 0.8f * rr * std::sin(aa), (0.25f + 0.55f * frand(ss)) * mm * (0.5f + wander),
                                    (16.0f + 34.0f * frand(ss)) * mm, 6.2831853f * frand(ss), 6.2831853f * frand(ss)};
        }
        for (int s = 0; s < n && out.fibres() < fo.max_fibres; ++s) {
            // Place in the lock's cross-section (uniform over the ellipse).
            const float rr = std::sqrt(frand(fs)), aa = 6.2831853f * frand(fs);
            const float lat0 = 0.5f * rr * std::cos(aa), dep0 = rr * std::sin(aa);
            const Sub& sb = subs[std::min(std::size_t(frand(fs) * float(nsub)), std::size_t(nsub - 1))];
            // How hard this fibre keeps to its strand: most do, a few drift between strands.
            const float keep_sub = 0.45f + 0.4f * frand(fs);
            const float half_depth = std::max(1.2f * mm, 0.18f * c.width);
            // Own length: cut ends stagger strongly (wispy, ADR-0678), free ends a little.
            const float lr = frand(fs) * frand(fs);
            const float lf = c.cut ? 1.0f - (0.06f + 0.35f * g.wisp + 0.1f * g.layers) * lr : 1.0f - 0.12f * lr;
            float len = L * lf;
            // Wander: two slow waves in the lock frame.
            // ADR-1569: 1-3 mm and 0.5-1.5 mm at the default wander (was 0.1-0.4 mm and under
            // 0.3 mm): fibres in a real lock cross over each other by a few hair widths, and with
            // sub-millimetre wander every lock rendered as a combed, parallel ribbon.
            const float wa1 = (1.0f + 2.0f * frand(fs)) * mm * wander, wa2 = (0.5f + 1.0f * frand(fs)) * mm * wander;
            const float wl1 = (25.0f + 50.0f * frand(fs)) * mm, wl2 = (9.0f + 14.0f * frand(fs)) * mm;
            const float ph1 = 6.2831853f * frand(fs), ph2 = 6.2831853f * frand(fs), wr = 6.2831853f * frand(fs);
            const bool stray = frand(fs) < 0.015f * fly;
            // ADR-1569: a flyaway arcs 6-30 mm off the mass (was 2-10 mm, which stayed inside the
            // lock's own thickness, so the silhouette was a smooth helmet).
            // ADR-1922: but never more than a quarter of the lock's own length: on a 40 mm crop a
            // 30 mm arc stood the strays straight up off the crown like antennae, which short hair
            // cannot do (a stray bends out from where it leaves the mass, it does not grow longer).
            const float sa = std::min((6.0f + 24.0f * frand(fs) * frand(fs)) * mm, 0.25f * L), sdir = 6.2831853f * frand(fs);
            const float frz = g.frizz * 1.2f * mm;
            // Per-fibre colour: log-normal brightness, grey fibres, darker roots, lighter tips.
            const float bright = std::exp(cvar * gauss());
            const bool grey = frand(fs) < std::pow(g.grey, 2.2f);
            const Vec3 col = grey ? Vec3{0.62f, 0.6f, 0.56f} : (c.tone != 0 ? hl_base : base) * bright;
            // Fibre thickness (ADR-1512): scalp hair diameters spread log-normally about the mean
            // (sigma about 0.15), and about 8 % are finer intermediate hairs (about half the
            // terminal diameter) that also stop shorter.
            const bool fine = frand(fs) < 0.08f;
            const float rad0 = r_root * std::exp(0.15f * gauss()) * (fine ? 0.55f : 1.0f);
            if (fine) len *= 0.6f + 0.35f * frand(fs);
            const int pts = std::max(4, int(std::ceil(len / seg_len)) + 1);
            // Root footprint (ADR-1114): locks root about a width apart, so a fibre placed only
            // across its lock leaves bare rows between lock roots, hidden under the mass except at a
            // parting, where they read as a bald strip. A fibre roots anywhere in its lock's patch
            // of scalp, up to a width back against the comb, and runs flat on the skin into the lock.
            // At a parting it stops 0.4-0.9 mm short of the line, so the part stays a line.
            Vec3 O{0, 0, 0};
            float fade_len = 1.0f;
            {
                Vec3 P0, T0, B0;
                spine(0.0f, P0, T0, B0);
                const Vec3 n0 = G.sdf.grad(P0);
                const Vec3 U = unit_or((T0 - n0 * math::dot(T0, n0)) * -1.0f, Vec3{0, 0, 0});
                const Vec3 Q0 = P0 + B0 * (lat0 * c.width * 1.25f);
                float d0 = math::length(U) > 0.5f ? frand(fs) * 1.0f * c.width : 0.0f;
                if (G.parted && d0 > 0 && std::abs(U.x) > 0.05f) {
                    const Vec3 q0 = (Q0 - G.F.eyes) / mm;
                    const float dp = q0.x - G.part_x;
                    const float on = (1.0f - smooth(-30.0f, -80.0f, q0.z)) * smooth(0.25f, 0.55f, n0.y);
                    const float gap = (0.4f + 0.5f * frand(fs)) * (dp > 0 ? 1.0f : -1.0f);
                    // Locks beside the part reach all the way to it (the strip is up to two
                    // lock spacings wide where the comb runs mostly backward).
                    if (on > 0.3f && U.x * dp < 0 && std::abs(dp) < 2.5f * c.width / mm)
                        d0 = std::max(d0, frand(fs) * std::min((std::abs(dp) - std::abs(gap)) / std::abs(U.x) * mm, 30.0f * mm));
                    const float dpe = dp + U.x * d0 / mm;
                    if (on > 0.3f && U.x * dp < 0 && (dpe * dp <= 0 || std::abs(dpe) < std::abs(gap)))
                        d0 = std::max(0.0f, (gap - dp) / U.x * mm);
                }
                // The fibre is the lock's path displaced by O, which fades out along the lock, so
                // it rises with the mass beside it (a part slopes up; a flat fill read as a trench).
                if (d0 > 0.25f * mm) {
                    Vec3 R = Q0 + U * d0;
                    for (int it = 0; it < 2; ++it) R = R - G.sdf.grad(R) * G.sdf.sample(R);
                    O = R - Q0;
                    fade_len = std::max(3.0f * d0, 20.0f * mm);
                }
            }
            for (int i = 0; i < pts; ++i) {
                const float sl = len * float(i) / float(pts - 1), t = sl / L; // t: along the lock
                Vec3 P, T, B;
                spine(sl, P, T, B);
                Vec3 N = unit_or(math::cross(B, T), Vec3{0, 1, 0});
                if (math::dot(N, G.sdf.grad(P)) < 0) N = N * -1.0f;
                // Lock taper (as the cards), the clump pinch to a point at the tip, and roots
                // spread a little wider than the lock as they leave the scalp.
                const float spread = c.width * (1.0f - 0.45f * t * t * t) * (1.0f - 0.6f * G.clump * t * t) *
                                     (1.0f - 0.75f * G.clump * smooth(0.55f, 1.0f, t)) * (1.0f + 0.25f * smooth(0.08f, 0.0f, t));
                const float depth = half_depth * (0.5f + 0.5f * smooth(0.0f, 0.3f, t)) * (1.0f - 0.6f * G.clump * smooth(0.5f, 1.0f, t));
                const float grow = smooth(0.0f, 0.25f, t);
                const float w1 = std::sin(sl / wl1 * 6.2831853f + ph1) * wa1 * grow, w2 = std::sin(sl / wl2 * 6.2831853f + ph2) * wa2 * grow;
                // Toward the strand's centre from just off the root, and the strand's own sway.
                const float pull = keep_sub * smooth(0.03f, 0.45f, t);
                const float lat = lat0 + (sb.lat - lat0) * pull, dep = dep0 + (sb.dep - dep0) * pull;
                const float ws = std::sin(sl / sb.wl * 6.2831853f + sb.ph) * sb.wa * grow;
                Vec3 Q = P + B * (lat * spread + w1 * std::cos(wr) - w2 * std::sin(wr) + ws * std::cos(sb.wr)) +
                         N * (dep * depth + w1 * std::sin(wr) + w2 * std::cos(wr) + ws * std::sin(sb.wr));
                Q = Q + O * smooth(fade_len, 0.0f, sl);
                if (frz > 0) Q = Q + Vec3{frand(fs) - 0.5f, frand(fs) - 0.5f, frand(fs) - 0.5f} * (frz * t);
                if (stray) {
                    // Flyaway: leaves the mass outward and to one side, more toward its end.
                    const float k = smooth(0.15f, 1.0f, t);
                    Q = Q + (N * std::cos(sdir) * 0.5f + N * 0.7f + B * std::sin(sdir)) * (sa * k * k);
                }
                // Roots on the scalp: over the first 4 mm the fibre is held down to the skin.
                const float d = G.sdf.sample(Q);
                const float keep = 0.25f * mm;
                const float hold = smooth(4.0f * mm, 0.0f, sl);
                if (hold > 0 && d > keep) Q = Q - G.sdf.grad(Q) * ((d - keep) * hold);
                else if (d < keep) Q = Q + G.sdf.grad(Q) * (keep - d);
                const float tf = float(i) / float(pts - 1); // along the fibre
                const float rad = rad0 * (1.0f - 0.75f * smooth(1.0f - taper, 1.0f, tf));
                out.points.push_back(Q);
                out.radius.push_back(rad);
                SkinJoints j{};
                SkinWeights wt{};
                weights_at(Q, j, wt);
                out.skin_joints.push_back(j);
                out.skin_weights.push_back(wt);
            }
            Vec3 fc = col;
            out.color.push_back({fc.x, fc.y, fc.z});
            if (dyed) { // ADR-1800: the colour the fibre's ends take (the renderer blends by out.ombre_*)
                const Vec3 tc = fc + (ombre_base * bright - fc) * g.ombre;
                out.tip_color.push_back({tc.x, tc.y, tc.z});
            }
            out.layer.push_back(std::uint8_t(c.layer));
            out.first.push_back(std::uint32_t(out.points.size()));
        }
    }
    // Baby hairs (ADR-1115): a real hairline is not the edge of the lock mass but a band a few mm
    // wide of fine, short, lighter hairs that lie on the skin in the local growth direction and
    // curl a little. They root over the scalp mask's soft band, densest where it is half on, and
    // take their direction from the nearest lock root.
    const float baby = std::clamp(fo.baby_hairs, 0.0f, 4.0f);
    if (baby > 0 && !G.cards.empty()) {
        const std::vector<float> mask = scalp_mask_for(body, G.g);
        const BodyPart& skin = body.parts[0];
        std::vector<std::uint32_t> tri;
        std::vector<double> cdf;
        double tot = 0;
        for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
            const std::uint32_t a = body.indices[skin.first_index + t], b = body.indices[skin.first_index + t + 1], c = body.indices[skin.first_index + t + 2];
            const float lo = std::min({mask[a], mask[b], mask[c]}), hi = std::max({mask[a], mask[b], mask[c]});
            if (hi <= 0.02f || lo >= 0.97f) continue; // the band: neither bare skin nor full scalp
            tot += double(math::length(math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a])) * 0.5f);
            tri.push_back(t);
            cdf.push_back(tot);
        }
        // Lock roots and their growth directions on the skin.
        std::vector<Vec3> lr, ld;
        for (const Card& c : G.cards) {
            if (c.p.size() < 3) continue;
            const Vec3 n = G.sdf.grad(c.p[1]);
            const Vec3 d = c.p[2] - c.p[1];
            lr.push_back(c.p[1]);
            ld.push_back(unit_or(d - n * math::dot(d, n), Vec3{0, -1, 0}));
        }
        std::uint32_t bs = 0xBAB1u + options.seed * 104729u;
        const int want = int(std::round(3000.0f * baby * density));
        for (int tries = 0, made = 0; !tri.empty() && made < want && tries < want * 12 && out.fibres() < fo.max_fibres; ++tries) {
            const double pick = double(frand(bs)) * tot;
            const std::size_t k = std::min<std::size_t>(std::size_t(std::lower_bound(cdf.begin(), cdf.end(), pick) - cdf.begin()), tri.size() - 1);
            const std::uint32_t t = tri[k];
            const std::uint32_t ia = body.indices[skin.first_index + t], ib = body.indices[skin.first_index + t + 1], ic = body.indices[skin.first_index + t + 2];
            float u = frand(bs), v = frand(bs);
            if (u + v > 1) u = 1 - u, v = 1 - v;
            const float w = 1 - u - v;
            const float m = mask[ia] * w + mask[ib] * u + mask[ic] * v;
            if (m <= 0.02f || frand(bs) > 4.0f * m * (1.0f - m) + 0.1f * m) continue;
            Vec3 X = body.positions[ia] * w + body.positions[ib] * u + body.positions[ic] * v;
            X = X - G.sdf.grad(X) * G.sdf.sample(X);
            std::size_t best = 0;
            float bd = 1e30f;
            for (std::size_t i = 0; i < lr.size(); ++i) {
                const Vec3 e = lr[i] - X;
                const float d2 = math::dot(e, e);
                if (d2 < bd) bd = d2, best = i;
            }
            Vec3 n = G.sdf.grad(X);
            Vec3 d = unit_or(ld[best] - n * math::dot(ld[best], n), Vec3{0, -1, 0});
            // Fan a little about the flow, shorter toward the bare edge.
            const float fan = (frand(bs) - 0.5f) * 0.9f;
            d = unit_or(d * std::cos(fan) + math::cross(n, d) * std::sin(fan), d);
            const float len = (3.0f + 12.0f * m + 6.0f * frand(bs)) * mm;
            const float bend = (frand(bs) - 0.5f) * 2.0f / ((8.0f + 14.0f * frand(bs)) * mm); // signed curvature
            const float rise = 0.05f + 0.2f * frand(bs);
            const float rad0 = r_root * (0.4f + 0.2f * frand(bs));
            const float step = std::min(seg_len, 1.0f * mm);
            const int pts = std::max(4, int(std::ceil(len / step)) + 1);
            for (int i = 0; i < pts; ++i) {
                const float sl = len * float(i) / float(pts - 1), tf = float(i) / float(pts - 1);
                const Vec3 Q = X + n * (0.2f * mm + rise * sl);
                out.points.push_back(Q);
                out.radius.push_back(rad0 * (1.0f - 0.75f * tf));
                SkinJoints j{};
                SkinWeights wt{};
                weights_at(Q, j, wt);
                out.skin_joints.push_back(j);
                out.skin_weights.push_back(wt);
                // March along the skin, turning by the curvature.
                const float h = len / float(pts - 1);
                X = X + d * h;
                X = X - G.sdf.grad(X) * G.sdf.sample(X);
                n = G.sdf.grad(X);
                const Vec3 side = math::cross(n, d);
                d = unit_or(d + side * (bend * h), d);
                d = unit_or(d - n * math::dot(d, n), d);
            }
            const float bright = std::exp(cvar * gauss()) * 1.12f; // finer hair reads lighter
            const Vec3 col = base * bright;
            out.color.push_back({col.x, col.y, col.z});
            if (dyed) {
                const Vec3 tc = col + (ombre_base * bright - col) * g.ombre;
                out.tip_color.push_back({tc.x, tc.y, tc.z});
            }
            out.layer.push_back(0);
            out.first.push_back(std::uint32_t(out.points.size()));
            ++made;
        }
    }
    // Roots and tips (ADR-0638) are per point in the cards' atlas; per fibre here they are left to
    // the renderer through the root-to-tip parameter, so record nothing more.
    return out.fibres() > 0;
}

HairTexture hair_texture(const HairOptions& options) noexcept {
    HairTexture t;
    if (options.style == HairStyle::None) return t;
    const HairShape g = options.shape.clamped();
    const StyleSpec st = spec(options.style);
    t.curl = std::clamp(st.curl + g.curl, 0.0f, 1.0f);
    t.curl_radius_mm = st.curl_r * g.curl_size;
    t.wave_mm = st.curl_wave * g.curl_size;
    t.flatness = std::clamp(1.0f - st.curl_flat, 0.0f, 1.0f);
    t.clump = g.clump, t.frizz = g.frizz;
    t.length_mm = st.length * std::clamp(options.length_scale, 0.3f, 2.0f);
    return t;
}

bool grow_hair_locks(const Body& body, const HairOptions& options, HairLocks& out) {
    out = {};
    Grown G;
    if (!grow_cards(body, options, G) || G.cards.empty()) return false;
    out.first.push_back(0);
    for (const Card& c : G.cards) {
        // p[0] is the buried root point, p[1] the root on the skin.
        if (c.p.size() < 3) continue;
        out.points.insert(out.points.end(), c.p.begin() + 1, c.p.end());
        out.first.push_back(static_cast<std::uint32_t>(out.points.size()));
        out.normals.push_back(unit_or(c.p[1] - c.p[0], unit_or(c.p[2] - c.p[1], Vec3{0, 1, 0})));
        out.width.push_back(c.width);
        out.layer.push_back(static_cast<std::uint8_t>(std::clamp(c.layer, 0, 255)));
        out.shell.push_back(c.shell);
        out.bang.push_back(c.bang ? 1 : 0);
    }
    return out.locks() > 0;
}


bool hair_scalp(const Body& body, const HairOptions& options, HairScalp& out, float spacing_mm) {
    out = {};
    const Frame F = frame_of(body);
    if (body.model != Model::Mimic || !F.ok || body.parts.empty() || options.style == HairStyle::None) return false;
    const HairShape g = options.shape.clamped();
    const std::vector<float> mask = scalp_mask_for(body, g);
    // Sphere through the well-covered scalp: |p|^2 + D.p + E = 0 in least squares.
    double A[4][5]{};
    std::size_t used = 0;
    for (std::size_t v = 0; v < mask.size() && v < body.positions.size(); ++v) {
        if (mask[v] < 0.5f) continue;
        const Vec3 p = body.positions[v];
        const double r[4] = {p.x, p.y, p.z, 1.0}, b = -double(math::dot(p, p));
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) A[i][j] += r[i] * r[j];
            A[i][4] += r[i] * b;
        }
        ++used;
    }
    if (used < 16) return false;
    for (int c = 0; c < 4; ++c) {
        int piv = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::abs(A[r][c]) > std::abs(A[piv][c])) piv = r;
        for (int k = 0; k < 5; ++k) std::swap(A[c][k], A[piv][k]);
        if (std::abs(A[c][c]) < 1e-18) return false;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = A[r][c] / A[c][c];
            for (int k = c; k < 5; ++k) A[r][k] -= f * A[c][k];
        }
    }
    const double D[3] = {A[0][4] / A[0][0], A[1][4] / A[1][1], A[2][4] / A[2][2]}, E = A[3][4] / A[3][3];
    out.centre = Vec3{float(-D[0] / 2), float(-D[1] / 2), float(-D[2] / 2)};
    const double r2 = double(math::dot(out.centre, out.centre)) - E;
    if (!(r2 > 0)) return false;
    out.radius = float(std::sqrt(r2));
    out.eyes = F.eyes;
    out.mm = F.mm;
    // Roots: area-weighted over the masked scalp, thinned to the spacing on a hash grid.
    const BodyPart& skin = body.parts[0];
    std::vector<std::uint32_t> tri;
    std::vector<double> cdf;
    double total = 0;
    for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
        const std::uint32_t a = body.indices[skin.first_index + t], b = body.indices[skin.first_index + t + 1], c = body.indices[skin.first_index + t + 2];
        const float m = (mask[a] + mask[b] + mask[c]) / 3.0f;
        if (m <= 0.25f) continue;
        total += double(math::length(math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a])) * 0.5f) * m;
        tri.push_back(t);
        cdf.push_back(total);
    }
    if (tri.empty()) return false;
    const float spacing = std::clamp(spacing_mm, 1.0f, 60.0f) * F.mm;
    std::unordered_map<std::int64_t, std::vector<Vec3>> grid;
    const auto cell = [&](Vec3 p, int dx, int dy, int dz) {
        const auto cx = std::int64_t(std::floor(p.x / spacing)) + dx, cy = std::int64_t(std::floor(p.y / spacing)) + dy,
                   cz = std::int64_t(std::floor(p.z / spacing)) + dz;
        return (cx * 73856093) ^ (cy * 19349663) ^ (cz * 83492791);
    };
    std::uint32_t rs = 0x51A1u + options.seed * 2654435761u;
    const auto rnd = [&rs]() {
        rs ^= rs << 13, rs ^= rs >> 17, rs ^= rs << 5;
        return float(rs >> 8) / 16777216.0f;
    };
    const auto target = std::size_t(total / double(spacing * spacing) * 1.1) + 1;
    for (std::size_t attempt = 0; attempt < target * 30 && out.roots.size() < target; ++attempt) {
        const double u = double(rnd()) * total;
        const std::size_t k = std::size_t(std::lower_bound(cdf.begin(), cdf.end(), u) - cdf.begin());
        const std::uint32_t t = tri[std::min(k, tri.size() - 1)];
        const std::uint32_t ia = body.indices[skin.first_index + t], ib = body.indices[skin.first_index + t + 1], ic = body.indices[skin.first_index + t + 2];
        float b1 = rnd(), b2 = rnd();
        if (b1 + b2 > 1) b1 = 1 - b1, b2 = 1 - b2;
        const float b0 = 1 - b1 - b2;
        const Vec3 p = body.positions[ia] * b0 + body.positions[ib] * b1 + body.positions[ic] * b2;
        bool near = false;
        for (int dz = -1; dz <= 1 && !near; ++dz)
            for (int dy = -1; dy <= 1 && !near; ++dy)
                for (int dx = -1; dx <= 1 && !near; ++dx) {
                    const auto it = grid.find(cell(p, dx, dy, dz));
                    if (it == grid.end()) continue;
                    for (const Vec3& q : it->second)
                        if (math::length(q - p) < spacing) { near = true; break; }
                }
        if (near) continue;
        grid[cell(p, 0, 0, 0)].push_back(p);
        Vec3 n = math::cross(body.positions[ib] - body.positions[ia], body.positions[ic] - body.positions[ia]);
        if (ia < body.normals.size() && ib < body.normals.size() && ic < body.normals.size())
            n = body.normals[ia] * b0 + body.normals[ib] * b1 + body.normals[ic] * b2;
        n = unit_or(n, unit_or(p - out.centre, Vec3{0, 1, 0}));
        if (math::dot(n, p - out.centre) < 0) n = n * -1.0f;
        out.roots.push_back(p);
        out.normals.push_back(n);
        out.mask.push_back(mask[ia] * b0 + mask[ib] * b1 + mask[ic] * b2);
    }
    auto sdf = std::make_shared<const Sdf>(build_sdf(body, F, 40.0f * F.mm));
    // The field is signed only near the skin (eye and mouth openings let its far fill leak inside),
    // so deep in the skull the core sphere's distance takes over: negative, pointing out.
    const Vec3 c = out.centre;
    const float core = out.radius * 0.75f;
    out.distance = [sdf, c, core](Vec3 p) {
        const float d = sdf->sample(p), r = math::length(p - c);
        return r < core ? std::min(d, r - core) : d;
    };
    return !out.roots.empty();
}

bool carry_hair(const Body& from, Body& to) {
    if (from.model != Model::Mimic || to.model != Model::Mimic || from.subdivision || to.subdivision) return false;
    const auto is_hair = [](const BodyPart& p) { return p.name == "hair_scalp" || p.name == "hair_strands"; };
    const BodyPart* from_skin = nullptr;
    const BodyPart* to_skin = nullptr;
    bool any = false;
    for (const BodyPart& p : from.parts) {
        if (p.name == "skin") from_skin = &p;
        any |= is_hair(p) && p.index_count > 0;
    }
    for (const BodyPart& p : to.parts) {
        if (p.name == "skin") to_skin = &p;
        if (is_hair(p)) return false; // already has hair
    }
    if (!any || !from_skin || !to_skin || from_skin->index_count != to_skin->index_count ||
        !std::equal(from.indices.begin() + from_skin->first_index, from.indices.begin() + from_skin->first_index + from_skin->index_count,
                    to.indices.begin() + to_skin->first_index))
        return false; // not the same template
    // Skin vertices (the same indices in both bodies) in a hash grid of `from`.
    std::vector<char> skin(from.positions.size(), 0);
    for (std::uint32_t i = 0; i < from_skin->index_count; ++i) {
        const std::uint32_t v = from.indices[from_skin->first_index + i];
        if (v >= from.positions.size() || v >= to.positions.size()) return false;
        skin[v] = 1;
    }
    constexpr float kCell = 0.025f;
    const auto cell = [&](float x) { return std::int64_t(std::floor(x / kCell)); };
    const auto key = [](std::int64_t x, std::int64_t y, std::int64_t z) {
        return ((x + (1 << 20)) << 42) | ((y + (1 << 20)) << 21) | (z + (1 << 20));
    };
    std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid;
    for (std::size_t v = 0; v < skin.size(); ++v)
        if (skin[v]) {
            const Vec3 q = from.positions[v];
            grid[key(cell(q.x), cell(q.y), cell(q.z))].push_back(std::uint32_t(v));
        }
    const auto nearest = [&](Vec3 q) {
        const std::int64_t cx = cell(q.x), cy = cell(q.y), cz = cell(q.z);
        float best = std::numeric_limits<float>::max();
        std::uint32_t at = ~0u;
        // Rings of cells outward until the next ring cannot hold anything nearer (up to 1 m).
        for (int r = 0; r <= 40; ++r) {
            if (at != ~0u && float(r - 1) * kCell > std::sqrt(best)) break;
            for (int dx = -r; dx <= r; ++dx)
                for (int dy = -r; dy <= r; ++dy)
                    for (int dz = -r; dz <= r; ++dz) {
                        if (std::max({std::abs(dx), std::abs(dy), std::abs(dz)}) != r) continue;
                        const auto it = grid.find(key(cx + dx, cy + dy, cz + dz));
                        if (it == grid.end()) continue;
                        for (const std::uint32_t sv : it->second) {
                            const Vec3 d = from.positions[sv] - q;
                            const float d2 = math::dot(d, d);
                            if (d2 < best) best = d2, at = sv;
                        }
                    }
        }
        return at;
    };
    // Copy the hair parts' vertices (renumbered after `to`'s) moved by their nearest skin vertex.
    std::vector<std::uint32_t> remap(from.positions.size(), ~0u);
    std::vector<int> tex_remap(from.textures.size(), -1);
    const bool normals = !from.normals.empty() && to.normals.size() == to.positions.size();
    for (const BodyPart& p : from.parts) {
        if (!is_hair(p) || p.index_count == 0) continue;
        BodyPart q = p;
        q.first_index = std::uint32_t(to.indices.size());
        for (std::uint32_t i = 0; i < p.index_count; ++i) {
            const std::uint32_t v = from.indices[p.first_index + i];
            if (remap[v] == ~0u) {
                const std::uint32_t s = nearest(from.positions[v]);
                const Vec3 d = s == ~0u ? Vec3{0, 0, 0} : to.positions[s] - from.positions[s];
                remap[v] = std::uint32_t(to.positions.size());
                to.positions.push_back(from.positions[v] + d);
                if (normals) to.normals.push_back(from.normals[v]);
                if (to.uvs.size() + 1 == to.positions.size()) to.uvs.push_back(v < from.uvs.size() ? from.uvs[v] : std::array<float, 2>{0, 0});
                if (to.skin_joints.size() + 1 == to.positions.size()) to.skin_joints.push_back(from.skin_joints[v]);
                if (to.skin_weights.size() + 1 == to.positions.size()) to.skin_weights.push_back(from.skin_weights[v]);
            }
            to.indices.push_back(remap[v]);
        }
        const auto carry_tex = [&](int& t) {
            if (t < 0 || std::size_t(t) >= from.textures.size()) return void(t = -1);
            if (tex_remap[std::size_t(t)] < 0) {
                to.textures.push_back(from.textures[std::size_t(t)]);
                tex_remap[std::size_t(t)] = int(to.textures.size() - 1);
            }
            t = tex_remap[std::size_t(t)];
        };
        carry_tex(q.base_color_texture);
        carry_tex(q.normal_texture);
        carry_tex(q.orm_texture);
        to.parts.push_back(std::move(q));
    }
    to.hair = from.hair;
    return true;
}

} // namespace gamut::anatomy::mimic

namespace gamut::anatomy::detail {
std::vector<std::uint8_t> mimic_strand_atlas(std::uint32_t size, std::uint32_t seed, const StrandLook& look) {
    mimic::AtlasLook al;
    al.color = look.color, al.grey = look.grey, al.roots = look.roots, al.tips = look.tips, al.wave = look.wave, al.frizz = look.frizz;
    return mimic::bake_atlas(size, seed, al);
}

// Scalp hair rides the expressed skin (ADR-1384). Each card and strand-ribbon vertex takes the
// expression delta of its nearest rest skin vertex, at full strength within 5 mm of the skin and
// fading to none at 30 mm (smoothstep), so hair lying on the forehead, temples, cheeks and jaw
// moves with them (raised brows, smiles, an open jaw) while hair standing off the head stays on
// the skull. Since ADR-1498 the hair is carried rigidly by the skin patch around that vertex: the
// best-fit rotation of the skin within 12 mm (Mueller et al. 2016, "A Robust Method to Extract the
// Rotational Part of Deformations") turns the hair's offset from the skin and its normal, so hair
// on a jaw that opens or a brow that lifts keeps its angle to the skin instead of shearing.
void mimic_scalp_hair_expressions(const Body& body, std::vector<Expression>& out) {
    using math::Vec3;
    constexpr float kNear = 0.005f, kFar = 0.030f, kCell = kFar;
    if (std::none_of(body.parts.begin(), body.parts.end(), [](const BodyPart& p) {
            return p.index_count && (p.name == "hair_scalp" || p.name == "hair_strands");
        }))
        return;
    std::vector<char> is_skin(body.positions.size(), 0), is_hair(body.positions.size(), 0);
    bool any_hair = false;
    for (const BodyPart& p : body.parts) {
        const bool skin = p.name == "skin", hair = p.name == "hair_scalp" || p.name == "hair_strands";
        if (!skin && !hair) continue;
        for (std::uint32_t i = 0; i < p.index_count; ++i) {
            const std::uint32_t v = body.indices[p.first_index + i];
            if (v >= body.positions.size()) continue;
            (skin ? is_skin : is_hair)[v] = 1;
            any_hair |= hair;
        }
    }
    if (!any_hair) return;
    // Hash grid of skin vertices (30 mm cells): the nearest lies in the 27 cells around a point.
    const auto key = [&](Vec3 p) {
        const auto c = [&](float x) { return std::int64_t(std::floor(x / kCell)) + (1 << 20); };
        return (c(p.x) << 42) | (c(p.y) << 21) | c(p.z);
    };
    math::Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    for (std::size_t v = 0; v < body.positions.size(); ++v)
        if (is_hair[v]) {
            const Vec3 q = body.positions[v];
            lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
            hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
        }
    std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid;
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        const Vec3 q = body.positions[v];
        if (!is_skin[v] || q.x < lo.x - kFar || q.y < lo.y - kFar || q.z < lo.z - kFar || q.x > hi.x + kFar ||
            q.y > hi.y + kFar || q.z > hi.z + kFar)
            continue;
        grid[key(q)].push_back(std::uint32_t(v));
    }
    struct Bind {
        std::uint32_t hair, skin;
        float w;
    };
    std::vector<Bind> binds;
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        if (!is_hair[v]) continue;
        const Vec3 q = body.positions[v];
        float best = kFar * kFar;
        std::uint32_t at = ~0u;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid.find(key(q + Vec3{float(dx) * kCell, float(dy) * kCell, float(dz) * kCell}));
                    if (it == grid.end()) continue;
                    for (const std::uint32_t sv : it->second) {
                        const Vec3 d = body.positions[sv] - q;
                        const float d2 = math::dot(d, d);
                        if (d2 < best) best = d2, at = sv;
                    }
                }
        if (at == ~0u) continue;
        const float t = std::clamp((std::sqrt(best) - kNear) / (kFar - kNear), 0.0f, 1.0f);
        const float w = 1.0f - t * t * (3.0f - 2.0f * t);
        if (w > 1e-3f) binds.push_back({std::uint32_t(v), at, w});
    }
    if (binds.empty()) return;
    // Each anchor's skin patch: the skin vertices within kPatch of it (the anchor first).
    constexpr float kPatch = 0.012f;
    std::vector<std::uint32_t> anchor_of(body.positions.size(), ~0u), anchors;
    std::vector<std::uint32_t> patch_first, patch;
    for (const Bind& bd : binds) {
        if (anchor_of[bd.skin] != ~0u) continue;
        anchor_of[bd.skin] = std::uint32_t(anchors.size());
        anchors.push_back(bd.skin);
        patch_first.push_back(std::uint32_t(patch.size()));
        const Vec3 c = body.positions[bd.skin];
        patch.push_back(bd.skin);
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid.find(key(c + Vec3{float(dx) * kCell, float(dy) * kCell, float(dz) * kCell}));
                    if (it == grid.end()) continue;
                    for (const std::uint32_t sv : it->second) {
                        const Vec3 d = body.positions[sv] - c;
                        if (sv != bd.skin && math::dot(d, d) < kPatch * kPatch) patch.push_back(sv);
                    }
                }
    }
    patch_first.push_back(std::uint32_t(patch.size()));
    const bool has_normals = body.normals.size() == body.positions.size();
    std::vector<Vec3> delta(body.positions.size(), Vec3{0, 0, 0});
    std::vector<char> has(body.positions.size(), 0);
    std::vector<math::Quat> turn(anchors.size());
    std::vector<char> moved(anchors.size(), 0);
    for (Expression& x : out) {
        for (std::size_t k = 0; k < x.indices.size(); ++k)
            if (x.indices[k] < delta.size() && is_skin[x.indices[k]])
                delta[x.indices[k]] = x.position_deltas[k], has[x.indices[k]] = 1;
        // The rotation of each anchor's patch that moves in this row.
        for (std::size_t a = 0; a < anchors.size(); ++a) {
            const std::uint32_t f = patch_first[a], e = patch_first[a + 1];
            bool any = false;
            for (std::uint32_t i = f; i < e && !any; ++i)
                any = has[patch[i]] != 0;
            moved[a] = any;
            if (!any) continue;
            Vec3 c0{0, 0, 0}, c1{0, 0, 0};
            for (std::uint32_t i = f; i < e; ++i) {
                const Vec3 p = body.positions[patch[i]];
                c0 = c0 + p, c1 = c1 + p + (has[patch[i]] ? delta[patch[i]] : Vec3{0, 0, 0});
            }
            const float inv = 1.0f / float(e - f);
            c0 = c0 * inv, c1 = c1 * inv;
            Vec3 col[3]{{0, 0, 0}, {0, 0, 0}, {0, 0, 0}}; // columns of sum (p1 - c1)(p0 - c0)^T
            for (std::uint32_t i = f; i < e; ++i) {
                const Vec3 r0 = body.positions[patch[i]] - c0;
                const Vec3 r1 = body.positions[patch[i]] + (has[patch[i]] ? delta[patch[i]] : Vec3{0, 0, 0}) - c1;
                col[0] = col[0] + r1 * r0.x, col[1] = col[1] + r1 * r0.y, col[2] = col[2] + r1 * r0.z;
            }
            math::Quat q{};
            if (e - f >= 4)
                for (int it = 0; it < 24; ++it) {
                    const Vec3 rx = q.rotate({1, 0, 0}), ry = q.rotate({0, 1, 0}), rz = q.rotate({0, 0, 1});
                    const Vec3 w =
                        (math::cross(rx, col[0]) + math::cross(ry, col[1]) + math::cross(rz, col[2])) *
                        (1.0f /
                         (std::fabs(math::dot(rx, col[0]) + math::dot(ry, col[1]) + math::dot(rz, col[2])) + 1e-12f));
                    const float angle = math::length(w);
                    if (angle < 1e-7f) break;
                    q = math::normalize(math::Quat::axis_angle(w, angle) * q);
                }
            turn[a] = q;
        }
        std::vector<std::tuple<std::uint32_t, Vec3, Vec3>> add;
        for (const Bind& bd : binds) {
            const std::uint32_t a = anchor_of[bd.skin];
            if (!moved[a]) continue;
            const Vec3 q = body.positions[bd.hair], s0 = body.positions[bd.skin];
            const Vec3 carried = s0 + (has[bd.skin] ? delta[bd.skin] : Vec3{0, 0, 0}) + turn[a].rotate(q - s0);
            const Vec3 d = (carried - q) * bd.w;
            if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-6f) continue;
            Vec3 dn{0, 0, 0};
            if (has_normals) {
                const Vec3 n = body.normals[bd.hair];
                dn = math::normalize(n + (turn[a].rotate(n) - n) * bd.w) - n;
            }
            add.emplace_back(bd.hair, d, dn);
        }
        for (std::size_t k = 0; k < x.indices.size(); ++k)
            if (x.indices[k] < delta.size()) has[x.indices[k]] = 0;
        if (add.empty()) continue;
        // Merge, keeping the rows' ascending indices (hair may sit before later parts' vertices).
        const bool normals = !x.normal_deltas.empty();
        std::vector<std::uint32_t> idx;
        std::vector<Vec3> dp, dn;
        idx.reserve(x.indices.size() + add.size());
        std::size_t i = 0, j = 0;
        while (i < x.indices.size() || j < add.size()) {
            if (j == add.size() || (i < x.indices.size() && x.indices[i] < std::get<0>(add[j]))) {
                idx.push_back(x.indices[i]);
                dp.push_back(x.position_deltas[i]);
                if (normals) dn.push_back(x.normal_deltas[i]);
                ++i;
            } else if (i < x.indices.size() && x.indices[i] == std::get<0>(add[j])) { // already moved: keep its own row
                ++j;
            } else {
                idx.push_back(std::get<0>(add[j]));
                dp.push_back(std::get<1>(add[j]));
                if (normals) dn.push_back(std::get<2>(add[j]));
                ++j;
            }
        }
        x.indices = std::move(idx);
        x.position_deltas = std::move(dp);
        if (normals) x.normal_deltas = std::move(dn);
    }
}
} // namespace gamut::anatomy::detail

namespace gamut::anatomy {
HairShape HairShape::clamped() const noexcept {
    HairShape r = *this;
    for (const mimic::HairControlInfo& c : mimic::hair_controls()) {
        float& v = r.*c.field;
        v = std::isfinite(v) ? std::clamp(v, c.min, c.max) : c.neutral;
    }
    return r;
}
} // namespace gamut::anatomy

namespace gamut::anatomy::detail {
ScalpSampler mimic_scalp_sampler(const Body& body) { return mimic::sampler_for(body, body.hair); }
} // namespace gamut::anatomy::detail
