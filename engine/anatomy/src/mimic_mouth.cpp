// SPDX-License-Identifier: Apache-2.0
// MIMIC mouth interior (ADR-0612): the oral cavity that closes the skin's mouth opening, both
// dental arches (14 teeth each, standard crown dimensions), the gums and the tongue. All of it is
// generated procedurally from tables of human dental anatomy; nothing is taken from scanned or
// third-party meshes. The arch layout follows the approach of azakhary/humanoit's dentition
// module (MIT): crowns placed along a facial arch curve by mesiodistal width.
#include "skin_internal.hpp"
#include "mouth_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <queue>
#include <unordered_map>
#include <string>

namespace gamut::anatomy::detail {
namespace {

using math::Quat;
using math::Vec3;

constexpr float kPi = 3.14159265f;

float len(Vec3 v) { return std::sqrt(math::dot(v, v)); }
Vec3 unit(Vec3 v) {
    const float l = len(v);
    return l > 1e-12f ? v * (1.0f / l) : Vec3{0, 0, 1};
}
float spow(float c, float e) { return std::copysign(std::pow(std::fabs(c), e), c); }
float smooth(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

int joint(const Body& body, std::string_view name) {
    for (std::size_t i = 0; i < body.joints.size(); ++i)
        if (body.joints[i].name == name) return int(i);
    return 0;
}

// Crown dimensions in mm (mesiodistal width, crown + cervical height, faciolingual depth), the
// tooth type (0 incisor, 1 canine, 2 premolar, 3 molar) and the axial tilt (radians, crown
// facial). Values: typical permanent dentition (Wheeler's tables), second molars last.
struct ToothSpec {
    float w, h, d;
    int type;
    float tilt;
};
constexpr std::array<ToothSpec, 7> kUpper{{{8.5f, 10.5f, 7.0f, 0, 0.28f},
                                           {6.5f, 9.0f, 6.0f, 0, 0.26f},
                                           {7.5f, 10.0f, 8.0f, 1, 0.16f},
                                           {7.0f, 8.5f, 9.0f, 2, 0.06f},
                                           {6.5f, 7.5f, 9.0f, 2, 0.04f},
                                           {10.0f, 7.5f, 11.0f, 3, 0.0f},
                                           {9.0f, 7.0f, 11.0f, 3, 0.0f}}};
constexpr std::array<ToothSpec, 7> kLower{{{5.0f, 9.0f, 6.0f, 0, 0.20f},
                                           {5.5f, 9.5f, 6.0f, 0, 0.18f},
                                           {7.0f, 11.0f, 7.5f, 1, 0.10f},
                                           {7.0f, 8.5f, 7.5f, 2, 0.04f},
                                           {7.0f, 8.0f, 8.0f, 2, 0.02f},
                                           {11.0f, 7.5f, 10.5f, 3, 0.0f},
                                           {10.5f, 7.0f, 10.0f, 3, 0.0f}}};
// Incisal/occlusal edge height (mm) above the occlusal plane per tooth: the upper incisors overlap
// the lower ones by ~2 mm (overbite).
constexpr std::array<float, 7> kUpperEdge{-1.2f, -0.9f, -0.6f, 0, 0, 0, 0};
constexpr std::array<float, 7> kLowerEdge{1.0f, 0.9f, 0.6f, 0, 0, 0, 0};

// Facial arch curves at the occlusal level (mm: x lateral, z forward; 0 = upper central facial).
// The lower arch sits ~2.5 mm behind (overjet) and is narrower.
constexpr std::array<std::array<float, 2>, 10> kUpperArch{{{0, 0}, {8, -2}, {14, -5.5f}, {18, -10}, {21, -16}, {23, -22}, {25.5f, -30}, {27, -40}, {28, -48}, {28.5f, -56}}};
constexpr std::array<std::array<float, 2>, 10> kLowerArch{{{0, -2.5f}, {6, -3.8f}, {11, -6.5f}, {15, -10}, {18.5f, -15.5f}, {21, -22}, {23.5f, -30}, {25, -40}, {26, -49}, {26.5f, -57}}};

// A smooth (Catmull-Rom) arch, parameterised by arc length.
struct Arch {
    std::vector<std::array<float, 2>> p;
    std::vector<float> s;
    explicit Arch(const std::array<std::array<float, 2>, 10>& c) {
        const auto at = [&](int i) { return c[std::size_t(std::clamp(i, 0, int(c.size()) - 1))]; };
        for (int i = 0; i + 1 < int(c.size()); ++i)
            for (int k = 0; k < 24; ++k) {
                const float t = float(k) / 24.0f, t2 = t * t, t3 = t2 * t;
                std::array<float, 2> q{};
                for (int d = 0; d < 2; ++d) {
                    const float p0 = i == 0 ? 2 * at(0)[std::size_t(d)] - at(1)[std::size_t(d)] : at(i - 1)[std::size_t(d)];
                    const float p1 = at(i)[std::size_t(d)], p2 = at(i + 1)[std::size_t(d)], p3 = at(i + 2)[std::size_t(d)];
                    q[std::size_t(d)] = 0.5f * (2 * p1 + (-p0 + p2) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t2 + (-p0 + 3 * p1 - 3 * p2 + p3) * t3);
                }
                p.push_back(q);
            }
        p.push_back(c.back());
        p[0][0] = 0; // the midline
        s.assign(p.size(), 0.0f);
        for (std::size_t i = 1; i < p.size(); ++i) s[i] = s[i - 1] + std::hypot(p[i][0] - p[i - 1][0], p[i][1] - p[i - 1][1]);
        for (std::size_t i = 1; i < p.size(); i += kChunk) {
            std::array<float, 4> b{p[i - 1][0], p[i - 1][0], p[i - 1][1], p[i - 1][1]};
            for (std::size_t k = i; k < std::min(i + kChunk, p.size()); ++k)
                b = {std::min(b[0], p[k][0]), std::max(b[1], p[k][0]), std::min(b[2], p[k][1]), std::max(b[3], p[k][1])};
            box.push_back(b);
        }
    }
    // Segments i (from p[i - 1] to p[i]) in runs of kChunk, each run's bounds (x lo, x hi, z lo,
    // z hi), so keep_out can skip runs that cannot hold the nearest segment.
    static constexpr std::size_t kChunk = 8;
    std::vector<std::array<float, 4>> box;
    // Point (x, z) and unit tangent at arc length a (extrapolated linearly past the end).
    void at(float a, float& x, float& z, float& tx, float& tz) const {
        std::size_t i = std::size_t(std::upper_bound(s.begin(), s.end(), a) - s.begin());
        i = std::clamp<std::size_t>(i, 1, s.size() - 1);
        const float seg = s[i] - s[i - 1], t = (a - s[i - 1]) / std::max(seg, 1e-6f);
        tx = (p[i][0] - p[i - 1][0]) / std::max(seg, 1e-6f);
        tz = (p[i][1] - p[i - 1][1]) / std::max(seg, 1e-6f);
        x = p[i - 1][0] + (p[i][0] - p[i - 1][0]) * t;
        z = p[i - 1][1] + (p[i][1] - p[i - 1][1]) * t;
    }
};

// Mesh under construction, in head-local millimetres (x lateral, y up from the occlusal plane, z
// forward from the upper central facial surface); mapped to the body when appended.
struct Mesh {
    std::vector<Vec3> p;
    std::vector<std::uint32_t> tri;
    std::uint32_t add(Vec3 v) {
        p.push_back(v);
        return std::uint32_t(p.size() - 1);
    }
};

// Closes `rings` rings of n vertices starting at `first` into a tube with fan caps (cap0 joins
// the first ring, cap1 the last), then fixes the winding so the shell's volume is positive.
void tube(Mesh& m, std::uint32_t first, int rings, int n, std::uint32_t cap0, std::uint32_t cap1) {
    const std::size_t t0 = m.tri.size();
    const auto V = [&](int r, int i) { return first + std::uint32_t(r * n + (i % n)); };
    for (int r = 0; r + 1 < rings; ++r)
        for (int i = 0; i < n; ++i) {
            m.tri.insert(m.tri.end(), {V(r, i), V(r, i + 1), V(r + 1, i + 1)});
            m.tri.insert(m.tri.end(), {V(r, i), V(r + 1, i + 1), V(r + 1, i)});
        }
    for (int i = 0; i < n; ++i) {
        m.tri.insert(m.tri.end(), {cap0, V(0, i + 1), V(0, i)});
        m.tri.insert(m.tri.end(), {cap1, V(rings - 1, i), V(rings - 1, i + 1)});
    }
    double vol = 0;
    for (std::size_t k = t0; k < m.tri.size(); k += 3)
        vol += double(math::dot(m.p[m.tri[k]], math::cross(m.p[m.tri[k + 1]], m.p[m.tri[k + 2]])));
    if (vol < 0)
        for (std::size_t k = t0; k < m.tri.size(); k += 3) std::swap(m.tri[k + 1], m.tri[k + 2]);
}

constexpr int kToothSeg = 16;
constexpr std::array<float, 9> kToothT{0, 0.08f, 0.2f, 0.4f, 0.6f, 0.8f, 1.0f, 1.15f, 1.3f};

// Per-tooth placement (mm, head-local) of one arch side; mirrored for the character's right.
struct Placed {
    float a0, a1;     // arc range
    float x, z;       // facial point at the crown centre
    float nx, nz;     // facial (outward) normal
    float half_d, edge, neck_y, neck_back;
    ToothSpec spec;
};

std::vector<Placed> place(const Arch& arch, const std::array<ToothSpec, 7>& specs, const std::array<float, 7>& edge, float up) {
    std::vector<Placed> out;
    float a = 0.05f;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const ToothSpec& t = specs[i];
        Placed q{};
        q.spec = t;
        q.a0 = a;
        q.a1 = a + t.w;
        float tx = 0, tz = 0;
        arch.at(a + 0.5f * t.w, q.x, q.z, tx, tz);
        q.nx = -tz;
        q.nz = tx;
        q.half_d = 0.5f * t.d;
        // Curve of Spee: the occlusal plane rises toward the back.
        const float spee = 1.2f * (a / 55.0f) * (a / 55.0f);
        q.edge = edge[i] + spee;
        q.neck_y = q.edge + up * t.h * std::cos(t.tilt);
        q.neck_back = t.h * std::sin(t.tilt);
        out.push_back(q);
        a += t.w + 0.08f;
    }
    return out;
}

// One crown + root stub: superellipse rings stacked from the incisal/occlusal edge to the neck.
void tooth(Mesh& m, const Placed& q, float side, float up) {
    const ToothSpec& t = q.spec;
    const Vec3 N = unit(Vec3{q.nx * side, 0, q.nz});
    const Vec3 T = unit(math::cross(Vec3{0, 1, 0}, N)) * side; // mesiodistal, away from the midline
    const Vec3 E0{q.x * side - N.x * q.half_d, q.edge, q.z - N.z * q.half_d};
    const Vec3 axis = unit(Vec3{0, up, 0} - N * std::tan(t.tilt));
    const float H = t.h / std::max(0.2f, math::dot(axis, Vec3{0, up, 0}));
    const auto profile = [&](float tt, float& hw, float& hd) {
        // Widest just above the neck for the crown; incisors thin toward the edge.
        float fw = 1.0f, fd = 1.0f;
        if (t.type == 0) fw = 0.92f + 0.08f * smooth(0, 0.5f, tt), fd = 0.35f + 0.65f * smooth(0, 0.75f, tt);
        else if (t.type == 1) fw = 0.55f + 0.45f * smooth(0, 0.4f, tt), fd = 0.6f + 0.4f * smooth(0, 0.6f, tt);
        else fw = 0.85f + 0.15f * smooth(0, 0.3f, tt), fd = 0.85f + 0.15f * smooth(0, 0.3f, tt);
        if (tt > 0.6f) { // cervical constriction and the root stub
            const float c = smooth(0.6f, 1.0f, tt);
            fw *= 1.0f - 0.22f * c - 0.25f * smooth(1.0f, 1.3f, tt);
            fd *= 1.0f - 0.12f * c - 0.25f * smooth(1.0f, 1.3f, tt);
        }
        hw = 0.5f * t.w * fw;
        hd = 0.5f * t.d * fd;
    };
    const auto ring = [&](float tt, float scale, float depress) {
        float hw = 0, hd = 0;
        profile(tt, hw, hd);
        hw *= scale;
        hd *= scale;
        const Vec3 c = E0 + axis * (tt * H);
        for (int i = 0; i < kToothSeg; ++i) {
            const float th = 2 * kPi * float(i) / float(kToothSeg);
            const float ct = std::cos(th), st = std::sin(th);
            float off = depress;
            if (tt == 0) {
                if (t.type == 1) off += 0.22f * t.w * std::pow(std::fabs(ct), 1.2f);
                else if (t.type == 2) off += 0.9f * ct * ct;
                else if (t.type == 3) off += 0.8f * (0.5f + 0.5f * std::cos(4 * th));
            }
            m.add(c + T * (hw * spow(ct, 0.77f)) + N * (hd * spow(st, 0.77f)) + axis * off);
        }
    };
    const bool occlusal = t.type >= 2;
    const std::uint32_t first = std::uint32_t(m.p.size());
    ring(0, 0.45f, occlusal ? 1.0f : 0.0f); // occlusal table inner ring (the fossa rim)
    for (const float tt : kToothT) ring(tt, 1.0f, 0.0f);
    const std::uint32_t cap0 = m.add(E0 + axis * (occlusal ? 1.4f : 0.0f));
    const std::uint32_t cap1 = m.add(E0 + axis * (1.36f * H));
    tube(m, first, int(kToothT.size()) + 1, kToothSeg, cap0, cap1);
}

// Gum: a scalloped sweep along the arch from the character's right end to the left end.
void gum(Mesh& m, const std::vector<Placed>& teeth, const Arch& arch, float up) {
    const float end = teeth.back().a1 + 1.5f;
    std::vector<float> as;
    for (float a = 0; a < end; a += 1.25f) as.push_back(a);
    as.push_back(end);
    const auto lerp_tooth = [&](float a, auto get) {
        if (a <= 0.5f * (teeth[0].a0 + teeth[0].a1)) return get(teeth[0]);
        for (std::size_t i = 1; i < teeth.size(); ++i) {
            const float c0 = 0.5f * (teeth[i - 1].a0 + teeth[i - 1].a1), c1 = 0.5f * (teeth[i].a0 + teeth[i].a1);
            if (a <= c1) return get(teeth[i - 1]) + (get(teeth[i]) - get(teeth[i - 1])) * ((a - c0) / (c1 - c0));
        }
        return get(teeth.back());
    };
    constexpr int kProf = 14;
    const std::uint32_t first = std::uint32_t(m.p.size());
    int rings = 0;
    for (int sgn : {-1, 1})
        for (std::size_t j = 0; j < as.size(); ++j) {
            const std::size_t jj = sgn < 0 ? as.size() - 1 - j : j;
            if (sgn > 0 && jj == 0) continue; // the midline ring is shared
            const float a = as[jj], side = sgn < 0 && jj > 0 ? -1.0f : 1.0f;
            float x = 0, z = 0, tx = 0, tz = 0;
            arch.at(a, x, z, tx, tz);
            const Vec3 N = unit(Vec3{-tz * side, 0, tx});
            const float hd = lerp_tooth(a, [](const Placed& q) { return q.half_d; });
            const float neck_y = lerp_tooth(a, [](const Placed& q) { return q.neck_y; });
            const float back = lerp_tooth(a, [](const Placed& q) { return q.neck_back; });
            // Scallop: the margin dips toward the crown at the papillae between teeth.
            float u = 0.5f;
            int type = 3;
            for (const Placed& q : teeth)
                if (a >= q.a0 - 0.04f && a <= q.a1 + 0.04f) u = std::clamp((a - q.a0) / (q.a1 - q.a0), 0.0f, 1.0f), type = q.spec.type;
            const float pap = type <= 1 ? 2.6f : 1.4f;
            const float mrg = -(0.9f + pap * (1.0f - std::sin(kPi * u)));
            const float D = hd + 1.2f, H = 11.0f;
            const std::array<std::array<float, 2>, kProf> prof{{{0.80f * D, mrg},
                                                               {1.00f * D, mrg + 1.6f},
                                                               {1.08f * D, mrg + 5.0f},
                                                               {1.05f * D, H - 2.5f},
                                                               {0.75f * D, H - 0.3f},
                                                               {0.25f * D, H + 0.4f},
                                                               {-0.25f * D, H + 0.4f},
                                                               {-0.75f * D, H - 0.3f},
                                                               {-1.05f * D, H - 2.5f},
                                                               {-1.08f * D, mrg + 5.0f},
                                                               {-1.00f * D, mrg + 1.6f},
                                                               {-0.80f * D, mrg},
                                                               {-0.30f * D, mrg + 0.9f},
                                                               {0.30f * D, mrg + 0.9f}}};
            const Vec3 c{x * side - N.x * (hd + back), neck_y, z - N.z * (hd + back)};
            for (const auto& [n, v] : prof) m.add(c + N * n + Vec3{0, up * v, 0});
            ++rings;
        }
    const auto centre = [&](int r) {
        Vec3 c{0, 0, 0};
        for (int i = 0; i < kProf; ++i) c = c + m.p[first + std::uint32_t(r * kProf + i)];
        return c * (1.0f / kProf);
    };
    const Vec3 c0 = centre(0), c1 = centre(rings - 1);
    const std::uint32_t cap0 = m.add(c0), cap1 = m.add(c1);
    tube(m, first, rings, kProf, cap0, cap1);
}

// Tongue: a superellipsoid resting on the floor of the mouth, tip behind the lower incisors.
void tongue(Mesh& m) {
    constexpr int kRings = 18, kAround = 16;
    const float L = 44.0f, tip = -12.0f;
    const std::uint32_t first = std::uint32_t(m.p.size());
    for (int j = 0; j < kRings; ++j) {
        const float u = 0.02f + 0.98f * float(j) / float(kRings - 1);
        const float z = tip - L * u;
        // Rounded tip in plan view (a 14 mm radius blending into the 30 mm wide body).
        const float d = L * u, r = std::min(d / 14.0f, 1.0f);
        const float hw = 15.0f * std::sqrt(std::max(r * (2.0f - r), 0.0f)) * (0.92f + 0.08f * smooth(0.3f, 0.6f, u));
        const float hh = 2.5f + 5.5f * smooth(0, 0.5f, u);
        const float top = -2.0f + 3.0f * u, yc = top - hh;
        for (int i = 0; i < kAround; ++i) {
            const float th = 2 * kPi * float(i) / float(kAround);
            const float st = std::sin(th);
            float y = yc + hh * spow(st, 0.6f);
            if (st > 0 && u > 0.15f) y -= 0.6f * std::pow(st, 8.0f); // median groove
            m.add(Vec3{hw * spow(std::cos(th), 0.6f), y, z});
        }
    }
    const std::uint32_t cap0 = m.add(Vec3{0, -4.0f, tip + 0.6f});
    const std::uint32_t cap1 = m.add(Vec3{0, -4.0f, tip - L - 2.0f});
    tube(m, first, kRings, kAround, cap0, cap1);
}

struct Frame {
    Vec3 origin; // world position of head-local (0, 0, 0)
    float s;     // metres per head-local millimetre
    Vec3 world(Vec3 p) const { return origin + p * s; }
};

void normals_of(const std::vector<Vec3>& p, const std::vector<std::uint32_t>& tri, std::uint32_t base, std::vector<Vec3>& n) {
    for (std::size_t k = 0; k < tri.size(); k += 3) {
        const std::uint32_t a = tri[k] - base, b = tri[k + 1] - base, c = tri[k + 2] - base;
        const Vec3 f = math::cross(p[b] - p[a], p[c] - p[a]);
        n[a] = n[a] + f, n[b] = n[b] + f, n[c] = n[c] + f;
    }
    for (Vec3& v : n) v = unit(v);
}

SkinWeights merge_weights(const Body& body, std::uint32_t v, int j_to, float t, SkinJoints& joints_out) {
    InfluenceSum acc;
    acc.add(body.skin_joints[v], body.skin_weights[v], 1 - t);
    acc.add(j_to, t);
    SkinWeights w{};
    acc.write(joints_out, w);
    return w;
}

float jaw_weight(const Body& body, std::uint32_t v, int jaw) {
    float w = 0;
    for (int i = 0; i < kSkinInfluences; ++i)
        if (body.skin_joints[v][std::size_t(i)] == jaw) w += body.skin_weights[v][std::size_t(i)];
    return w;
}

constexpr std::array<const char*, 6> kPartNames{"mouth_bag", "teeth_upper", "teeth_lower", "gum_upper", "gum_lower", "tongue"};
// Cavity rings behind the rim, then a pole: the lip interior, four vestibule rings (conformed onto
// the teeth: the cheeks hug the arches), the vestibule floor/roof on the arch envelope, the wall
// behind the last molars and four rings closing toward the pharynx.
constexpr int kVest = 4;
constexpr int kBagRings = 7 + kVest;
constexpr std::array<float, kBagRings> kBagFollow{0.25f, 0.4f, 0.5f, 0.6f, 0.65f, 0.7f, 1, 1, 1, 1, 1}; // jaw (vs rim) share per ring

const BodyPart* find_part(const Body& body, std::string_view name) {
    for (const BodyPart& p : body.parts)
        if (p.name == name) return &p;
    return nullptr;
}

// Vertex range [lo, hi] covered by a part's indices.
void part_range(const Body& body, const BodyPart& p, std::uint32_t& lo, std::uint32_t& hi) {
    lo = ~0u, hi = 0;
    for (std::uint32_t k = p.first_index; k < p.first_index + p.index_count; ++k) lo = std::min(lo, body.indices[k]), hi = std::max(hi, body.indices[k]);
}

// The dental geometry in head-local mm: identical for every body (only the frame differs).
struct Dental {
    Arch ua{kUpperArch}, la{kLowerArch};
    std::vector<Placed> up_t, lo_t;
    std::array<Mesh, 5> mesh; // teeth_upper, teeth_lower, gum_upper, gum_lower, tongue
    float ua_end{0}, la_end{0};
    float uy0{1e9f}, uy1{-1e9f}, ly0{1e9f}, ly1{-1e9f}; // vertical spans of each arch (teeth + gum)
};

const Dental& dental() {
    static const Dental d = [] {
        Dental D;
        D.up_t = place(D.ua, kUpper, kUpperEdge, 1.0f);
        D.lo_t = place(D.la, kLower, kLowerEdge, -1.0f);
        for (const float side : {1.0f, -1.0f}) {
            for (const Placed& q : D.up_t) tooth(D.mesh[0], q, side, 1.0f);
            for (const Placed& q : D.lo_t) tooth(D.mesh[1], q, side, -1.0f);
        }
        gum(D.mesh[2], D.up_t, D.ua, 1.0f);
        gum(D.mesh[3], D.lo_t, D.la, -1.0f);
        tongue(D.mesh[4]);
        D.ua_end = D.up_t.back().a1 + 1.5f;
        D.la_end = D.lo_t.back().a1 + 1.5f;
        for (int m : {0, 2})
            for (const Vec3& p : D.mesh[std::size_t(m)].p) D.uy0 = std::min(D.uy0, p.y), D.uy1 = std::max(D.uy1, p.y);
        for (int m : {1, 3})
            for (const Vec3& p : D.mesh[std::size_t(m)].p) D.ly0 = std::min(D.ly0, p.y), D.ly1 = std::max(D.ly1, p.y);
        return D;
    }();
    return d;
}

constexpr float kClear = 2.4f; // soft tissue clearance in front of the facial arch line (mm, head-local)

// Pushes the head-local point p out of one arch's keep-out: the band in front of (and lingual of,
// down to the crowns' depth) the facial arch line, over the arch's vertical span. Returns whether
// it moved.
bool keep_out(const Arch& arch, float a_end, float y0, float y1, Vec3& p) {
    if (p.y < y0 - 2.5f || p.y > y1 + 2.5f) return false;
    const float sx = p.x < 0 ? -1.0f : 1.0f, x = std::fabs(p.x);
    float best = 1e9f, sd = 0, nx = 0, nz = 0;
    for (std::size_t i = 1; i < arch.p.size() && arch.s[i - 1] < a_end; ++i) {
        if ((i - 1) % Arch::kChunk == 0) {
            // A run whose bounds are farther than the nearest segment so far holds no nearer one
            // (the margin covers the rounding of d2 below, so the chosen segment is unchanged).
            const std::array<float, 4>& b = arch.box[(i - 1) / Arch::kChunk];
            const float ox = std::max({0.0f, b[0] - x, x - b[1]}), oz = std::max({0.0f, b[2] - p.z, p.z - b[3]});
            if ((ox * ox + oz * oz) * 0.999f > best) {
                i += Arch::kChunk - 1;
                continue;
            }
        }
        const float ax = arch.p[i - 1][0], az = arch.p[i - 1][1], dx = arch.p[i][0] - ax, dz = arch.p[i][1] - az;
        const float l2 = dx * dx + dz * dz;
        if (l2 <= 0) continue;
        const float t = ((x - ax) * dx + (p.z - az) * dz) / l2;
        if (t > 1.0f && arch.s[i] >= a_end) continue; // beyond the distal end
        const float tc = std::clamp(t, 0.0f, 1.0f);
        // Squared distances: hypot per segment was most of keep_out's cost, and only the
        // nearest segment is wanted.
        const float cx = ax + dx * tc, cz = az + dz * tc, d2 = (x - cx) * (x - cx) + (p.z - cz) * (p.z - cz);
        if (d2 < best) {
            const float l = std::sqrt(l2);
            best = d2, nx = -dz / l, nz = dx / l;
            sd = (x - cx) * nx + (p.z - cz) * nz;
        }
    }
    if (best > 1e8f || sd >= kClear || sd < -13.0f) return false;
    p.x += sx * nx * (kClear - sd);
    p.z += nz * (kClear - sd);
    return true;
}

// The body's mouth frame, recovered from two teeth_upper vertices (their local positions are known).
bool body_frame(const Body& body, Frame& F) {
    const BodyPart* t = find_part(body, "teeth_upper");
    if (!t) return false;
    std::uint32_t lo = 0, hi = 0;
    part_range(body, *t, lo, hi);
    const Mesh& m = dental().mesh[0];
    const std::uint32_t far = std::uint32_t(m.p.size() / 2 - 1); // the last left tooth
    const float l = len(m.p[far] - m.p[0]);
    F.s = len(body.positions[lo + far] - body.positions[lo]) / l;
    F.origin = body.positions[lo] - m.p[0] * F.s;
    return true;
}

// Moves the world point p out of both arches. The lower arch is tested in its rest pose: the jaw's
// rigid motion (q, ca -> cb) is undone first and reapplied after.
bool conform_teeth(const Frame& F, Vec3& p, bool rigid, Quat q, Vec3 ca, Vec3 cb) {
    const Dental& D = dental();
    Vec3 u = (p - F.origin) * (1.0f / F.s);
    bool moved = keep_out(D.ua, D.ua_end, D.uy0, D.uy1, u);
    if (moved) p = F.origin + u * F.s;
    Vec3 r = rigid ? q.conjugate().rotate(p - cb) + ca : p;
    Vec3 v = (r - F.origin) * (1.0f / F.s);
    if (keep_out(D.la, D.la_end, D.ly0, D.ly1, v)) {
        r = F.origin + v * F.s;
        p = rigid ? q.rotate(r - ca) + cb : r;
        moved = true;
    }
    return moved;
}

// Skin vertices near the mouth that may need conforming (head-local box around the arches).
std::vector<std::uint32_t> mouth_skin(const Body& body, const Frame& F) {
    std::vector<std::uint32_t> out;
    const BodyPart& skin = body.parts[0];
    std::vector<char> seen(body.positions.size(), 0);
    for (std::uint32_t k = skin.first_index; k < skin.first_index + skin.index_count; ++k) {
        const std::uint32_t v = body.indices[k];
        if (seen[v]) continue;
        seen[v] = 1;
        const Vec3 u = (body.positions[v] - F.origin) * (1.0f / F.s);
        if (std::fabs(u.x) < 45.0f && u.y > -40.0f && u.y < 35.0f && u.z > -75.0f && u.z < 25.0f) out.push_back(v);
    }
    return out;
}

// Triangle-triangle intersection (Möller 1997; coplanar contact does not count).
bool tri_tri(const std::array<Vec3, 3>& a, const std::array<Vec3, 3>& b) {
    const auto plane_side = [](const std::array<Vec3, 3>& p, const std::array<Vec3, 3>& q, std::array<float, 3>& d) {
        const Vec3 n = math::cross(p[1] - p[0], p[2] - p[0]);
        const float off = -math::dot(n, p[0]), eps = len(n) * 1e-7f;
        for (int i = 0; i < 3; ++i) {
            d[std::size_t(i)] = math::dot(n, q[std::size_t(i)]) + off;
            if (std::fabs(d[std::size_t(i)]) < eps) d[std::size_t(i)] = 0;
        }
        return n;
    };
    const auto one_side = [](const std::array<float, 3>& d) { return (d[0] > 0 && d[1] > 0 && d[2] > 0) || (d[0] < 0 && d[1] < 0 && d[2] < 0); };
    std::array<float, 3> db{}, da{};
    const Vec3 na = plane_side(a, b, db);
    if (one_side(db)) return false;
    const Vec3 nb = plane_side(b, a, da);
    if (one_side(da) || (da[0] == 0 && da[1] == 0 && da[2] == 0)) return false;
    const Vec3 D = math::cross(na, nb);
    const auto interval = [&](const std::array<Vec3, 3>& t, const std::array<float, 3>& d, float& lo, float& hi) {
        std::array<float, 3> p{};
        for (int i = 0; i < 3; ++i) p[std::size_t(i)] = math::dot(D, t[std::size_t(i)]);
        int k = 0;
        if ((d[0] > 0) == (d[1] > 0) && d[0] != 0 && d[1] != 0) k = 2;
        else if ((d[0] > 0) == (d[2] > 0) && d[0] != 0 && d[2] != 0) k = 1;
        else if ((d[1] > 0) == (d[2] > 0) && d[1] != 0 && d[2] != 0) k = 0;
        else k = d[0] != 0 ? 0 : (d[1] != 0 ? 1 : 2);
        const auto K = std::size_t(k), I = std::size_t((k + 1) % 3), J = std::size_t((k + 2) % 3);
        const float ti = d[K] != d[I] ? p[K] + (p[I] - p[K]) * d[K] / (d[K] - d[I]) : p[K];
        const float tj = d[K] != d[J] ? p[K] + (p[J] - p[K]) * d[K] / (d[K] - d[J]) : p[K];
        lo = std::min(ti, tj), hi = std::max(ti, tj);
    };
    float a0 = 0, a1 = 0, b0 = 0, b1 = 0;
    interval(a, da, a0, a1);
    interval(b, db, b0, b1);
    return a1 > b0 && b1 > a0;
}

// The scan's closed lips cross along the seam: the upper lip's vermilion dips up to ~0.3 mm through
// the lower lip's in front of the opening (108 intersecting triangle pairs at rest, found by
// tools/anatomy/review/mimic_inspect). Lips at rest press flat against each other, so each lip
// vertex near the seam is kept on its own side of the seam height ys(x) (the mid-line of the
// two rim margins), 0.1 mm clear, up to the corners. Each vertex's lip is that of the
// rim margin nearest along the skin (ADR-0641).
void seal_lips(Body& body, const MouthRim& R, const std::vector<std::uint32_t>& zone) {
    const std::size_t n = R.rim.size();
    std::vector<std::array<float, 2>> up, lo;
    float half = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 p = body.positions[R.rim[i]];
        (R.lower[i] < 0.5f ? up : lo).push_back({p.x, p.y});
        half = std::max(half, std::fabs(p.x));
    }
    if (up.size() < 3 || lo.size() < 3) return;
    std::ranges::sort(up), std::ranges::sort(lo);
    const auto at = [](const std::vector<std::array<float, 2>>& c, float x) {
        if (x <= c.front()[0]) return c.front()[1];
        for (std::size_t i = 1; i < c.size(); ++i)
            if (x <= c[i][0]) {
                const float t = (x - c[i - 1][0]) / std::max(c[i][0] - c[i - 1][0], 1e-9f);
                return c[i - 1][1] + (c[i][1] - c[i - 1][1]) * t;
            }
        return c.back()[1];
    };
    const auto seam = [&](float x) { return 0.5f * (at(up, x) + at(lo, x)); };
    // Weld the zone by position (UV seams duplicate vertices) and label it from the rim outward.
    std::unordered_map<std::uint64_t, std::uint32_t> id;
    const auto key = [&](Vec3 p) {
        return (std::uint64_t(std::llround(p.x * 1e5) + (1 << 20)) << 42) ^ (std::uint64_t(std::llround(p.y * 1e5) + (1 << 20)) << 21) ^ std::uint64_t(std::llround(p.z * 1e5) + (1 << 20));
    };
    std::vector<std::uint32_t> wid(body.positions.size(), ~0u);
    std::uint32_t count = 0;
    for (const std::uint32_t v : zone) wid[v] = id.try_emplace(key(body.positions[v]), count).first->second, count += wid[v] == count;
    for (const std::uint32_t v : R.rim)
        if (wid[v] == ~0u) wid[v] = id.try_emplace(key(body.positions[v]), count).first->second, count += wid[v] == count;
    std::vector<std::vector<std::pair<std::uint32_t, float>>> adj(count);
    const BodyPart& skin = body.parts[0];
    for (std::uint32_t t = skin.first_index; t + 2 < skin.first_index + skin.index_count; t += 3)
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t a = body.indices[t + std::uint32_t(k)], b = body.indices[t + std::uint32_t((k + 1) % 3)];
            if (wid[a] == ~0u || wid[b] == ~0u) continue;
            const float l = len(body.positions[a] - body.positions[b]);
            adj[wid[a]].push_back({wid[b], l}), adj[wid[b]].push_back({wid[a], l});
        }
    std::vector<float> dist(count, 1e9f);
    std::vector<char> lower(count, 0);
    using Item = std::pair<float, std::uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t w = wid[R.rim[i]];
        dist[w] = 0, lower[w] = R.lower[i] >= 0.5f, q.push({0.0f, w});
    }
    while (!q.empty()) {
        const auto [d, a] = q.top();
        q.pop();
        if (d > dist[a]) continue;
        for (const auto& [b, l] : adj[a])
            if (d + l < dist[b]) dist[b] = d + l, lower[b] = lower[a], q.push({d + l, b});
    }
    constexpr float kGap = 0.0001f, kReach = 0.006f;
    for (const std::uint32_t v : zone) {
        Vec3& p = body.positions[v];
        const std::uint32_t w = wid[v];
        if (dist[w] > kReach) continue;
        if (std::fabs(p.x) > half) continue; // past the corners (untangled below)
        const float ys = seam(p.x);
        p.y = lower[w] ? std::min(p.y, ys - kGap) : std::max(p.y, ys + kGap);
    }
    // What is left (the lips folding under themselves at the corners) is untangled locally:
    // the vertices of intersecting skin triangles within 8 mm of the opening (and their rings) are
    // smoothed, a step at a time, until none intersect (at most 60 steps).
    std::vector<Vec3> wp(count);
    for (const std::uint32_t v : zone) wp[wid[v]] = body.positions[v];
    for (const std::uint32_t v : R.rim) wp[wid[v]] = body.positions[v];
    std::vector<std::array<std::uint32_t, 3>> tris;
    for (std::uint32_t t = skin.first_index; t + 2 < skin.first_index + skin.index_count; t += 3) {
        const std::uint32_t a = wid[body.indices[t]], b = wid[body.indices[t + 1]], c = wid[body.indices[t + 2]];
        if (a == ~0u || b == ~0u || c == ~0u) continue;
        if (dist[a] > 0.008f || dist[b] > 0.008f || dist[c] > 0.008f) continue;
        tris.push_back({a, b, c});
    }
    // Candidate pairs (boxes within 0.5 mm, no shared vertex), refreshed every fourth step.
    std::vector<std::array<std::uint32_t, 2>> cand;
    const auto tri_at = [&](std::uint32_t i) { return std::array<Vec3, 3>{wp[tris[i][0]], wp[tris[i][1]], wp[tris[i][2]]}; };
    const auto refresh = [&] {
        cand.clear();
        std::vector<std::array<Vec3, 2>> bx(tris.size());
        for (std::size_t i = 0; i < tris.size(); ++i) {
            const auto t = tri_at(std::uint32_t(i));
            bx[i] = {math::min(t[0], math::min(t[1], t[2])) - Vec3{5e-4f, 5e-4f, 5e-4f}, math::max(t[0], math::max(t[1], t[2])) + Vec3{5e-4f, 5e-4f, 5e-4f}};
        }
        // Sweep along x over the boxes sorted by their low x (the same pairs as testing all of them;
        // only the set matters below, not its order).
        std::vector<std::uint32_t> order(tris.size());
        for (std::uint32_t i = 0; i < std::uint32_t(tris.size()); ++i) order[i] = i;
        std::ranges::sort(order, [&](std::uint32_t a, std::uint32_t b) { return bx[a][0].x < bx[b][0].x || (bx[a][0].x == bx[b][0].x && a < b); });
        for (std::size_t oi = 0; oi < order.size(); ++oi) {
            const std::uint32_t i = order[oi];
            const auto& A0 = bx[i];
            for (std::size_t oj = oi + 1; oj < order.size(); ++oj) {
                const std::uint32_t j = order[oj];
                const auto& B0 = bx[j];
                if (B0[0].x > A0[1].x) break;
                if (A0[1].y < B0[0].y || B0[1].y < A0[0].y || A0[1].z < B0[0].z || B0[1].z < A0[0].z) continue;
                bool share = false;
                for (const std::uint32_t u : tris[i])
                    share |= u == tris[j][0] || u == tris[j][1] || u == tris[j][2];
                if (!share) cand.push_back({std::min(i, j), std::max(i, j)});
            }
        }
    };
    // A pair's test result only changes when one of its six vertices moved: between refreshes
    // only those pairs are retested (the same answers as retesting all of them).
    std::vector<char> hit, dirty(count, 1);
    const auto touched = [&](std::uint32_t i) { return dirty[tris[i][0]] || dirty[tris[i][1]] || dirty[tris[i][2]]; };
    for (int it = 0; it < 60; ++it) {
        if (it % 4 == 0) refresh(), hit.assign(cand.size(), 2);
        std::vector<char> bad(count, 0);
        bool any = false;
        for (std::size_t c = 0; c < cand.size(); ++c) {
            const auto [i, j] = cand[c];
            if (hit[c] == 2 || touched(i) || touched(j)) hit[c] = tri_tri(tri_at(i), tri_at(j)) ? 1 : 0;
            if (!hit[c]) continue;
            any = true;
            for (const std::uint32_t u : tris[i]) bad[u] = 1;
            for (const std::uint32_t u : tris[j]) bad[u] = 1;
        }
        if (!any) break;
        // Crumples unfold under umbrella smoothing of the offending vertices and their ring.
        std::vector<char> move = bad;
        for (std::uint32_t w = 0; w < count; ++w)
            if (bad[w])
                for (const auto& [b2, l] : adj[w]) move[b2] = 1;
        std::vector<Vec3> next = wp;
        for (std::uint32_t w = 0; w < count; ++w) {
            if (!move[w] || adj[w].empty()) continue;
            Vec3 c{0, 0, 0};
            for (const auto& [b2, l] : adj[w]) c = c + wp[b2];
            next[w] = wp[w] * 0.5f + c * (0.5f / float(adj[w].size()));
        }
        wp = std::move(next);
        dirty = std::move(move);
    }
    for (const std::uint32_t v : zone) body.positions[v] = wp[wid[v]];
    for (const std::uint32_t v : R.rim) body.positions[v] = wp[wid[v]];
}

} // namespace

// Area-weighted skin normals for `verts` after the mouth pass moved them, welded across UV seams
// (coincident positions share one normal). Without this the lip margin keeps its pre-seal normal
// and the commissure shades inside out (ADR-0641).
void refresh_skin_normals(Body& body, const std::vector<std::uint32_t>& verts) {
    const BodyPart* skin = find_part(body, "skin");
    const std::size_t first = skin ? skin->first_index : 0, count = skin ? skin->index_count : body.indices.size();
    std::vector<char> want(body.positions.size(), 0);
    for (const std::uint32_t v : verts) want[v] = 1;
    const auto key = [](Vec3 p) {
        const auto q = [](float x) { return std::uint64_t(std::int64_t(std::lround(x * 1e5f)) & 0x1fffff); };
        return q(p.x) | q(p.y) << 21 | q(p.z) << 42;
    };
    std::unordered_map<std::uint64_t, Vec3> acc;
    for (const std::uint32_t v : verts) acc.emplace(key(body.positions[v]), Vec3{0, 0, 0});
    for (std::size_t t = first; t + 2 < first + count; t += 3) {
        const std::uint32_t a = body.indices[t], b = body.indices[t + 1], c = body.indices[t + 2];
        if (!want[a] && !want[b] && !want[c]) continue;
        const Vec3 f = math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]);
        for (const std::uint32_t u : {a, b, c})
            if (const auto it = acc.find(key(body.positions[u])); it != acc.end()) it->second = it->second + f;
    }
    // A vertex only partly inside the zone also collects its outside faces through the weld: the
    // faces touching any wanted vertex cover every face of a wanted vertex's ring.
    for (const std::uint32_t v : verts)
        if (const Vec3 n = acc[key(body.positions[v])]; math::length(n) > 1e-12f) body.normals[v] = unit(n);
}

bool mimic_has_mouth(const Body& body) { return find_part(body, "mouth_bag") != nullptr; }

void mimic_add_mouth(Body& body, const MouthRim& R) {
    if (!R.ok || R.rim.size() < 8) return;
    const std::size_t n = R.rim.size();
    const int head = joint(body, "Head"), jaw = joint(body, "Jaw");
    // Frame: scale with the eye spacing and the mouth width; origin at the upper central incisor's
    // facial surface on the occlusal plane, 5 mm behind the lip midline.
    float xmin = 1e9f, xmax = -1e9f, ymid = 0, zmid = -1e9f;
    for (const std::uint32_t v : R.rim) {
        const Vec3 p = body.positions[v];
        xmin = std::min(xmin, p.x), xmax = std::max(xmax, p.x);
    }
    int nmid = 0;
    for (const std::uint32_t v : R.rim) {
        const Vec3 p = body.positions[v];
        if (std::fabs(p.x) < 0.15f * (xmax - xmin)) zmid = std::max(zmid, p.z), ymid += p.y, ++nmid;
    }
    ymid /= float(std::max(nmid, 1));
    const float ipd = len(body.joints[std::size_t(joint(body, "Eye.L"))].world_position - body.joints[std::size_t(joint(body, "Eye.R"))].world_position);
    const float k = std::clamp(0.5f * ipd / 0.0642f + 0.5f * (xmax - xmin) / 0.0406f, 0.8f, 1.25f);
    const Frame F{Vec3{0, ymid - 0.0005f * k, zmid - 0.005f * k}, 0.001f * k};

    const Dental& D = dental();
    const std::array<Mesh, 5>& mesh = D.mesh;
    // The lips and cheeks rest clear of the teeth and gums.
    const std::vector<std::uint32_t> zone = mouth_skin(body, F);
    for (const std::uint32_t v : zone) conform_teeth(F, body.positions[v], false, Quat{0, 0, 0, 1}, Vec3{}, Vec3{});
    seal_lips(body, R, zone);
    {
        std::vector<std::uint32_t> moved = zone;
        moved.insert(moved.end(), R.rim.begin(), R.rim.end());
        refresh_skin_normals(body, moved);
    }
    // Bounds of the dental geometry (head-local) for the cavity.
    float W = 0, yhi = -1e9f, ylo = 1e9f, zback = 1e9f;
    constexpr int kBins = 161; // 0.5 mm bins over +-40 mm (head-local)
    std::array<float, kBins> env{};
    env.fill(-1e9f);
    for (const Mesh& m : mesh)
        for (const Vec3& p : m.p) {
            W = std::max(W, std::fabs(p.x));
            yhi = std::max(yhi, p.y), ylo = std::min(ylo, p.y), zback = std::min(zback, p.z);
            for (int b = 0; b < kBins; ++b) {
                const float bx = -40.0f + 0.5f * float(b);
                if (std::fabs(bx - p.x) <= 2.0f) env[std::size_t(b)] = std::max(env[std::size_t(b)], p.z);
            }
        }
    constexpr float kMargin = 2.5f, kFront = 1.5f;
    W += kMargin, yhi += kMargin, ylo -= kMargin;
    const float zb = zback - 1.5f;
    // Conservative front envelope: non-decreasing toward the midline from either side.
    for (int b = 0; b < kBins; ++b) env[std::size_t(b)] = std::max(env[std::size_t(b)], zb);
    for (int b = 1; b <= kBins / 2; ++b) env[std::size_t(b)] = std::max(env[std::size_t(b)], env[std::size_t(b - 1)]);
    for (int b = kBins - 2; b >= kBins / 2; --b) env[std::size_t(b)] = std::max(env[std::size_t(b)], env[std::size_t(b + 1)]);
    const auto envelope = [&](float x) {
        const float f = std::clamp((x + 40.0f) / 0.5f, 0.0f, float(kBins - 1));
        const int b = std::min(int(f), kBins - 2);
        return env[std::size_t(b)] + (env[std::size_t(b + 1)] - env[std::size_t(b)]) * (f - float(b)) + kFront;
    };

    // Cavity rings (head-local), ring 0 = the rim.
    std::vector<Vec3> rim_local(n);
    float wr = 0;
    for (std::size_t i = 0; i < n; ++i) rim_local[i] = (body.positions[R.rim[i]] - F.origin) * (1.0f / F.s), wr = std::max(wr, std::fabs(rim_local[i].x));
    std::vector<std::vector<Vec3>> rings(kBagRings, std::vector<Vec3>(n));
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 p = rim_local[i];
        const bool lower = R.lower[i] > 0.5f;
        const float phi = (lower ? -1.0f : 1.0f) * std::acos(std::clamp(p.x / wr, -1.0f, 1.0f));
        const float cx = std::cos(phi), sy = std::sin(phi);
        const float x2 = W * spow(cx, 0.25f);
        const float y2 = sy >= 0 ? yhi * spow(sy, 0.25f) : -ylo * spow(sy, 0.25f);
        const float ty = sy >= 0 ? yhi : ylo;
        // Ring 1: inside the lips, in front of the teeth.
        const float e1 = envelope(p.x);
        rings[0][i] = Vec3{p.x * 0.97f, p.y + (ty * std::fabs(sy) - p.y) * 0.3f, std::max(e1 + 0.5f, p.z - 0.6f * std::max(0.0f, p.z - e1)) };
        rings[0][i].z = std::min(rings[0][i].z, p.z - 0.8f);
        const Vec3 r2{x2, y2, envelope(x2)};
        for (int r = 1; r <= kVest; ++r) {
            const float t = float(r) / float(kVest + 1);
            rings[std::size_t(r)][i] = rings[0][i] + (r2 - rings[0][i]) * t;
        }
        rings[1 + kVest][i] = r2;
        rings[2 + kVest][i] = Vec3{x2, y2, zb - 1.5f};
        constexpr std::array<float, 4> shrink{0.92f, 0.78f, 0.6f, 0.38f};
        for (int r = 0; r < 4; ++r) {
            const float sh = shrink[std::size_t(r)];
            rings[std::size_t(3 + kVest + r)][i] = Vec3{x2 * sh, y2 * sh - 3.0f * (1 - sh), zb - 1.5f - 2.0f * float(r + 1)};
        }
    }
    const Vec3 pole_local{0, -2.0f, zb - 1.5f - 8.0f - 1.5f};

    // Append: bag first (its vertices come before the dental parts), then the dental parts.
    const auto add = [&](Vec3 p, Vec3 nrm, SkinJoints j, SkinWeights w) {
        body.positions.push_back(p);
        body.normals.push_back(nrm);
        const Vec3 l = (p - F.origin) * (1.0f / F.s);
        body.uvs.push_back({0.5f + l.x / 80.0f, 0.5f - l.y / 80.0f});
        body.skin_joints.push_back(j);
        body.skin_weights.push_back(w);
        return std::uint32_t(body.positions.size() - 1);
    };
    std::vector<std::uint32_t> bag_idx;
    const std::uint32_t b0 = std::uint32_t(body.positions.size());
    for (int r = 0; r < kBagRings; ++r)
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t m = R.rim[i];
            const float lw = smooth(0.2f, 0.8f, R.lower[i]);
            // Skin: blend from the rim's weights to Head / Jaw by depth and side.
            SkinJoints j{};
            SkinWeights w = merge_weights(body, m, lw > 0.5f ? jaw : head, kBagFollow[std::size_t(r)], j);
            add(F.world(rings[std::size_t(r)][i]), Vec3{0, 0, 1}, j, w);
        }
    SkinJoints hj{std::uint16_t(head), 0, 0, 0}, jj{std::uint16_t(jaw), 0, 0, 0};
    const SkinWeights one{1, 0, 0, 0};
    const std::uint32_t pole = add(F.world(pole_local), Vec3{0, 0, 1}, hj, one);
    // The cavity's UVs run around the rim (u) and inward by ring (v = 0 at the lips, 1 at the
    // pole), so its material can darken with depth (ADR-0613).
    for (int r = 0; r < kBagRings; ++r)
        for (std::size_t i = 0; i < n; ++i)
            body.uvs[b0 + std::uint32_t(r) * std::uint32_t(n) + std::uint32_t(i)] = {float(i) / float(n), float(r + 1) / float(kBagRings + 1)};
    body.uvs[pole] = {0.5f, 1.0f};
    const auto ring = [&](int r, std::size_t i) { return r < 0 ? R.rim[i % n] : b0 + std::uint32_t(r) * std::uint32_t(n) + std::uint32_t(i % n); };
    for (int r = -1; r + 1 < kBagRings; ++r)
        for (std::size_t i = 0; i < n; ++i) {
            bag_idx.insert(bag_idx.end(), {ring(r, i), ring(r, i + 1), ring(r + 1, i + 1)});
            bag_idx.insert(bag_idx.end(), {ring(r, i), ring(r + 1, i + 1), ring(r + 1, i)});
        }
    for (std::size_t i = 0; i < n; ++i) bag_idx.insert(bag_idx.end(), {ring(kBagRings - 1, i), ring(kBagRings - 1, i + 1), pole});
    for (std::uint32_t v = b0; v <= pole; ++v) conform_teeth(F, body.positions[v], false, Quat{0, 0, 0, 1}, Vec3{}, Vec3{});
    // The vestibule stays behind the face: where a face shape (a retruded chin, thin lips) leaves
    // less soft tissue than the pocket's depth, the pocket is pulled back to 2.5 mm under the skin
    // instead of showing through it. Front surface: per 1 mm head-local bin, the most forward skin
    // vertex; a bag vertex is held behind the shallowest of its 7x7 bins, so the pocket's coarse
    // triangles also clear the concave labiomental fold between its vertices.
    {
        constexpr int kX = 90, kY = 80; // x -45 .. 45, y -45 .. 35 (mm)
        std::vector<float> front(std::size_t(kX * kY), -1e9f);
        const auto bin = [&](float x, float y, int& bx, int& by) {
            bx = int(std::floor(x + 45.0f)), by = int(std::floor(y + 45.0f));
            return bx >= 0 && bx < kX && by >= 0 && by < kY;
        };
        for (const std::uint32_t v : mouth_skin(body, F)) {
            const Vec3 u = (body.positions[v] - F.origin) * (1.0f / F.s);
            int bx = 0, by = 0;
            if (bin(u.x, u.y, bx, by))
                front[std::size_t(by * kX + bx)] = std::max(front[std::size_t(by * kX + bx)], u.z);
        }
        for (std::uint32_t v = b0; v <= pole; ++v) {
            Vec3 u = (body.positions[v] - F.origin) * (1.0f / F.s);
            int bx = 0, by = 0;
            if (!bin(u.x, u.y, bx, by)) continue;
            float lim = 1e9f;
            for (int dy = -3; dy <= 3; ++dy)
                for (int dx = -3; dx <= 3; ++dx) {
                    const int x = bx + dx, y = by + dy;
                    if (x < 0 || x >= kX || y < 0 || y >= kY) continue;
                    if (const float f = front[std::size_t(y * kX + x)]; f > -1e8f) lim = std::min(lim, f);
                }
            if (lim < 1e8f && u.z > lim - 2.5f) {
                u.z = lim - 2.5f;
                body.positions[v] = F.world(u);
            }
        }
    }
    // Bag normals from its own triangles (the rim keeps the skin's).
    {
        std::vector<Vec3> nn(body.positions.size() - b0, Vec3{0, 0, 0});
        for (std::size_t t = 0; t < bag_idx.size(); t += 3) {
            const std::uint32_t a = bag_idx[t], b = bag_idx[t + 1], c = bag_idx[t + 2];
            const Vec3 f = math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]);
            for (const std::uint32_t v : {a, b, c})
                if (v >= b0) nn[v - b0] = nn[v - b0] + f;
        }
        for (std::size_t i = 0; i < nn.size(); ++i) body.normals[b0 + i] = unit(nn[i]);
    }

    std::array<std::vector<std::uint32_t>, 5> idx;
    for (std::size_t m = 0; m < mesh.size(); ++m) {
        const bool lower = m == 1 || m == 3 || m == 4;
        const std::uint32_t base = std::uint32_t(body.positions.size());
        std::vector<Vec3> nn(mesh[m].p.size(), Vec3{0, 0, 0});
        normals_of(mesh[m].p, mesh[m].tri, 0, nn);
        for (std::size_t v = 0; v < mesh[m].p.size(); ++v) add(F.world(mesh[m].p[v]), nn[v], lower ? jj : hj, one);
        for (const std::uint32_t t : mesh[m].tri) idx[m].push_back(base + t);
    }

    const auto part = [&](const char* name, const std::vector<std::uint32_t>& ix, std::array<float, 4> color, float rough) {
        BodyPart p;
        p.name = name;
        p.first_index = std::uint32_t(body.indices.size());
        p.index_count = std::uint32_t(ix.size());
        p.base_color = color;
        p.roughness = rough;
        body.indices.insert(body.indices.end(), ix.begin(), ix.end());
        body.parts.push_back(std::move(p));
    };
    part(kPartNames[0], bag_idx, {0.45f, 0.12f, 0.12f, 1}, 0.35f);
    part(kPartNames[1], idx[0], {0.88f, 0.85f, 0.76f, 1}, 0.25f);
    part(kPartNames[2], idx[1], {0.88f, 0.85f, 0.76f, 1}, 0.25f);
    part(kPartNames[3], idx[2], {0.75f, 0.35f, 0.36f, 1}, 0.35f);
    part(kPartNames[4], idx[3], {0.75f, 0.35f, 0.36f, 1}, 0.35f);
    part(kPartNames[5], idx[4], {0.70f, 0.32f, 0.33f, 1}, 0.45f);
}

namespace {

// Rigid fit (Horn's quaternion method) mapping points a onto b.
bool rigid_fit(const std::vector<Vec3>& a, const std::vector<Vec3>& b, Quat& q, Vec3& ca, Vec3& cb) {
    if (a.size() < 10) return false;
    ca = cb = Vec3{0, 0, 0};
    for (std::size_t i = 0; i < a.size(); ++i) ca = ca + a[i], cb = cb + b[i];
    ca = ca * (1.0f / float(a.size())), cb = cb * (1.0f / float(a.size()));
    double S[3][3] = {};
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Vec3 p = a[i] - ca, r = b[i] - cb;
        const double pv[3] = {p.x, p.y, p.z}, rv[3] = {r.x, r.y, r.z};
        for (int u = 0; u < 3; ++u)
            for (int v = 0; v < 3; ++v) S[u][v] += pv[u] * rv[v];
    }
    double N[4][4] = {{S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0]},
                      {S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2]},
                      {S[2][0] - S[0][2], S[0][1] + S[1][0], -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1]},
                      {S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], -S[0][0] - S[1][1] + S[2][2]}};
    double V[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    for (int sweep = 0; sweep < 50; ++sweep) { // cyclic Jacobi
        double off = 0;
        for (int p = 0; p < 4; ++p)
            for (int r = p + 1; r < 4; ++r) off += N[p][r] * N[p][r];
        if (off < 1e-30) break;
        for (int p = 0; p < 4; ++p)
            for (int r = p + 1; r < 4; ++r) {
                if (std::fabs(N[p][r]) < 1e-300) continue;
                const double th = 0.5 * (N[r][r] - N[p][p]) / N[p][r];
                const double t = (th >= 0 ? 1.0 : -1.0) / (std::fabs(th) + std::sqrt(th * th + 1));
                const double c = 1 / std::sqrt(t * t + 1), s = t * c;
                for (int k = 0; k < 4; ++k) {
                    const double kp = N[k][p], kr = N[k][r];
                    N[k][p] = c * kp - s * kr, N[k][r] = s * kp + c * kr;
                }
                for (int k = 0; k < 4; ++k) {
                    const double pk = N[p][k], rk = N[r][k];
                    N[p][k] = c * pk - s * rk, N[r][k] = s * pk + c * rk;
                }
                for (int k = 0; k < 4; ++k) {
                    const double kp = V[k][p], kr = V[k][r];
                    V[k][p] = c * kp - s * kr, V[k][r] = s * kp + c * kr;
                }
            }
    }
    int best = 0;
    for (int i = 1; i < 4; ++i)
        if (N[i][i] > N[best][best]) best = i;
    q = math::normalize(Quat{float(V[1][best]), float(V[2][best]), float(V[3][best]), float(V[0][best])});
    return true;
}

} // namespace

namespace {

// ADR-0740: the protruded tongue parts the lips. Without it, tongueOut on a closed jaw (as captured
// ARKit tracks and the Expression layer send it) pushed the tongue tip through the lip seal. The
// moved tongue is rasterised into a head-local height field (0.5 mm cells over x and z holding its
// lowest and highest y). Every lip and cavity vertex that falls inside a column, dilated by a
// 1 mm margin, is pushed vertically out of it: upper-lip vertices (above the mouth line, the
// midpoint of the rim's upper and lower margins at that x) up over the tongue, lower-lip ones down
// under it. The pushes spread to the vertices around them on the same lip with a smooth 7 mm
// falloff (largest push wins), so the lips open in a soft curve instead of a notch, and the
// result is kept clear of the teeth. Only vertical motion is added; the rows add to tongueOut's own.
void part_lips(const Body& body, const MouthRim& R, const Frame& F, std::uint32_t lo, std::uint32_t hi, Expression& x) {
    if (!R.ok || R.rim.empty() || R.lower.size() != R.rim.size()) return;
    const auto delta = [&](std::uint32_t v) {
        const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
        return it != x.indices.end() && *it == v ? x.position_deltas[std::size_t(it - x.indices.begin())] : Vec3{0, 0, 0};
    };
    const auto local = [&](Vec3 w) { return (w - F.origin) * (1.0f / F.s); };
    // Height field of the moved tongue.
    constexpr float kCell = 0.5f, kX0 = -30.0f, kZ0 = -30.0f, kMargin = 1.0f, kReach = 2.5f, kFall = 7.0f;
    constexpr int kNx = 120, kNz = 140;
    std::vector<float> ylo(std::size_t(kNx * kNz), 1e9f), yhi(std::size_t(kNx * kNz), -1e9f);
    const BodyPart* t = find_part(body, "tongue");
    for (std::uint32_t k = t->first_index; k + 2 < t->first_index + t->index_count; k += 3) {
        std::array<Vec3, 3> c;
        for (int i = 0; i < 3; ++i) {
            const std::uint32_t v = body.indices[k + std::uint32_t(i)];
            c[std::size_t(i)] = local(body.positions[v] + delta(v));
        }
        const float e = std::max({len(c[1] - c[0]), len(c[2] - c[1]), len(c[0] - c[2])});
        const int n = std::clamp(int(std::ceil(e / (0.5f * kCell))), 1, 64);
        for (int a = 0; a <= n; ++a)
            for (int b = 0; a + b <= n; ++b) {
                const float wa = float(a) / float(n), wb = float(b) / float(n);
                const Vec3 q = c[0] + (c[1] - c[0]) * wa + (c[2] - c[0]) * wb;
                const int ix = int(std::floor((q.x - kX0) / kCell)), iz = int(std::floor((q.z - kZ0) / kCell));
                if (ix < 0 || iz < 0 || ix >= kNx || iz >= kNz) continue;
                const std::size_t cell = std::size_t(iz * kNx + ix);
                ylo[cell] = std::min(ylo[cell], q.y), yhi[cell] = std::max(yhi[cell], q.y);
            }
    }
    const int dil = int(std::ceil(kReach / kCell));
    const auto column = [&](Vec3 u, float& lo_y, float& hi_y) {
        lo_y = 1e9f, hi_y = -1e9f;
        const int cx = int(std::floor((u.x - kX0) / kCell)), cz = int(std::floor((u.z - kZ0) / kCell));
        for (int iz = cz - dil; iz <= cz + dil; ++iz)
            for (int ix = cx - dil; ix <= cx + dil; ++ix) {
                if (ix < 0 || iz < 0 || ix >= kNx || iz >= kNz) continue;
                const std::size_t cell = std::size_t(iz * kNx + ix);
                lo_y = std::min(lo_y, ylo[cell]), hi_y = std::max(hi_y, yhi[cell]);
            }
        return lo_y <= hi_y;
    };
    // Candidates: mouth skin and the cavity.
    std::vector<std::uint32_t> cand = mouth_skin(body, F);
    const BodyPart* bag = find_part(body, "mouth_bag");
    if (bag) {
        std::uint32_t b0 = 0, b1 = 0;
        part_range(body, *bag, b0, b1);
        const std::uint32_t rim_max = *std::max_element(R.rim.begin(), R.rim.end());
        for (std::uint32_t v = std::max(b0, rim_max + 1); v <= b1; ++v) cand.push_back(v);
    }
    std::sort(cand.begin(), cand.end());
    cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
    const auto slot = [&](std::uint32_t v) {
        const auto it = std::lower_bound(cand.begin(), cand.end(), v);
        return it != cand.end() && *it == v ? std::ptrdiff_t(it - cand.begin()) : std::ptrdiff_t(-1);
    };
    // Which lip each candidate belongs to: the margin (upper or lower rim) nearest over the surface.
    // On a closed mouth the two margins touch and even overlap in height, so height alone cannot
    // tell them apart; the lips meet over the surface only at the corners, far outside the tongue.
    std::vector<std::vector<std::pair<std::uint32_t, float>>> adj(cand.size());
    for (const BodyPart* part : {&body.parts[0], bag}) {
        if (!part) continue;
        for (std::uint32_t k = part->first_index; k + 2 < part->first_index + part->index_count; k += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = body.indices[k + std::uint32_t(e)], b = body.indices[k + std::uint32_t((e + 1) % 3)];
                const std::ptrdiff_t sa = slot(a), sb = slot(b);
                if (sa < 0 || sb < 0) continue;
                const float l = len(body.positions[a] - body.positions[b]);
                adj[std::size_t(sa)].push_back({std::uint32_t(sb), l});
                adj[std::size_t(sb)].push_back({std::uint32_t(sa), l});
            }
    }
    std::vector<float> geo(cand.size(), 1e9f);
    std::vector<char> upper(cand.size(), 0);
    using Item = std::pair<float, std::uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> heap;
    for (std::size_t i = 0; i < R.rim.size(); ++i) {
        const std::ptrdiff_t si = slot(R.rim[i]);
        if (si < 0) continue;
        geo[std::size_t(si)] = 0, upper[std::size_t(si)] = R.lower[i] < 0.5f;
        heap.push({0.0f, std::uint32_t(si)});
    }
    while (!heap.empty()) {
        const auto [d, i] = heap.top();
        heap.pop();
        if (d > geo[i]) continue;
        for (const auto& [j, l] : adj[i])
            if (d + l < geo[j]) geo[j] = d + l, upper[j] = upper[i], heap.push({d + l, j});
    }
    struct Req {
        Vec3 u;
        float dy;
    };
    std::vector<Vec3> cu(cand.size());
    std::vector<Req> req_up, req_lo;
    for (std::size_t i = 0; i < cand.size(); ++i) {
        const std::uint32_t v = cand[i];
        if (v >= lo && v <= hi) continue;
        cu[i] = local(body.positions[v] + delta(v));
        float a = 0, b = 0;
        if (!column(cu[i], a, b)) continue;
        if (upper[i] && cu[i].y < b + kMargin && cu[i].y > a - kMargin) req_up.push_back({cu[i], b + kMargin - cu[i].y});
        if (!upper[i] && cu[i].y > a - kMargin && cu[i].y < b + kMargin) req_lo.push_back({cu[i], a - kMargin - cu[i].y});
    }
    if (req_up.empty() && req_lo.empty()) return;
    struct Row {
        std::uint32_t v;
        Vec3 d;
    };
    std::vector<Row> rows;
    for (std::size_t i = 0; i < cand.size(); ++i) {
        const std::uint32_t v = cand[i];
        if (v >= lo && v <= hi) continue;
        float dy = 0;
        for (const Req& r : upper[i] ? req_up : req_lo) {
            const float w = 1.0f - smooth(0.0f, kFall, len(cu[i] - r.u));
            if (std::fabs(r.dy * w) > std::fabs(dy)) dy = r.dy * w;
        }
        if (std::fabs(dy) < 1e-4f) continue;
        Vec3 p = F.world(cu[i] + Vec3{0, dy, 0});
        conform_teeth(F, p, false, Quat{0, 0, 0, 1}, Vec3{}, Vec3{});
        rows.push_back({v, p - (body.positions[v] + delta(v))});
    }
    for (const Row& r : rows) {
        const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), r.v);
        if (it != x.indices.end() && *it == r.v) {
            x.position_deltas[std::size_t(it - x.indices.begin())] = x.position_deltas[std::size_t(it - x.indices.begin())] + r.d;
            continue;
        }
        const std::size_t at = std::size_t(it - x.indices.begin());
        x.indices.insert(it, r.v);
        x.position_deltas.insert(x.position_deltas.begin() + std::ptrdiff_t(at), r.d);
        if (!x.normal_deltas.empty()) x.normal_deltas.insert(x.normal_deltas.begin() + std::ptrdiff_t(at), Vec3{0, 0, 0});
    }
}

} // namespace

void mimic_tongue_out(const Body& body, const MouthRim& R, std::vector<Expression>& out) {
    const BodyPart* t = find_part(body, "tongue");
    Frame F{};
    if (!t || !body_frame(body, F)) return;
    std::uint32_t lo = 0, hi = 0;
    part_range(body, *t, lo, hi);
    for (Expression& x : out) {
        if (x.name != "tongueOut") continue;
        for (std::uint32_t v = lo; v <= hi; ++v) {
            // Head-local mm: tip at z = -12, root at z = -56; u = 1 at the tip. The front slides
            // forward (stretching the middle), thins and narrows a little, rises over the lower
            // incisors (front face at z ~ -5) and then drapes down over the lower lip.
            const Vec3 l = (body.positions[v] - F.origin) * (1.0f / F.s);
            const float u = std::clamp((l.z + 58.0f) / 46.0f, 0.0f, 1.0f);
            const float reach = 22.0f * std::pow(u, 1.6f);
            const float z = l.z + reach;
            const float centre = -2.0f + 3.0f * u - (2.5f + 5.5f * smooth(0, 0.5f, u)); // rest mid-line height
            const float thin = 1.0f - 0.25f * u * u;
            const float lift = 10.0f * smooth(-30.0f, -12.0f, z);
            const float over = std::max(z - 0.0f, 0.0f);
            const float drape = 0.05f * over * over;
            Vec3 m{l.x * (1.0f - 0.08f * u * u), centre + (l.y - centre) * thin + lift - drape, z};
            const Vec3 d = F.world(m) - body.positions[v];
            if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-9f) continue;
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            if (it != x.indices.end() && *it == v) {
                x.position_deltas[std::size_t(it - x.indices.begin())] = x.position_deltas[std::size_t(it - x.indices.begin())] + d;
                continue;
            }
            const std::size_t at = std::size_t(it - x.indices.begin());
            x.indices.insert(it, v);
            x.position_deltas.insert(x.position_deltas.begin() + std::ptrdiff_t(at), d);
            if (!x.normal_deltas.empty()) x.normal_deltas.insert(x.normal_deltas.begin() + std::ptrdiff_t(at), Vec3{0, 0, 0});
        }
        part_lips(body, R, F, lo, hi, x);
    }
}

namespace {

// ADR-0741: a lip shape's bag rows are conformed with the jaw closed, so adding jawOpen could push
// the cavity lining through the gums (most at the mouth corners). Each lip shape's bag vertex is
// re-conformed in the jawOpen + shape pose and the push is kept only as far as the shape alone
// still clears the closed teeth; two rounds settle the corners.
void mimic_bag_over_open_jaw(const Body& body, std::uint32_t b0, std::uint32_t count, const Frame& F, Quat jq, Vec3 jca,
                             Vec3 jcb, bool jaw_rigid, std::vector<Expression>& out) {
    const Expression* J = nullptr;
    for (const Expression& x : out)
        if (x.name == "jawOpen") J = &x;
    if (!J || !jaw_rigid) return;
    std::vector<Vec3> jd(count, Vec3{0, 0, 0});
    for (std::size_t k = 0; k < J->indices.size(); ++k)
        if (J->indices[k] >= b0 && J->indices[k] < b0 + count) jd[J->indices[k] - b0] = J->position_deltas[k];
    for (Expression& x : out) {
        if (&x == J || x.name.starts_with("jaw")) continue;
        for (std::size_t k = 0; k < x.indices.size(); ++k) {
            const std::uint32_t v = x.indices[k];
            if (v < b0 || v >= b0 + count) continue;
            Vec3& d = x.position_deltas[k];
            const Vec3 rest = body.positions[v], open = jd[v - b0];
            for (int round = 0; round < 2; ++round) {
                Vec3 p = rest + open + d;
                if (!conform_teeth(F, p, true, jq, jca, jcb)) break;
                Vec3 c = rest + (p - rest - open);
                conform_teeth(F, c, false, Quat{0, 0, 0, 1}, Vec3{}, Vec3{});
                d = c - rest;
            }
        }
    }
}

} // namespace

void mimic_mouth_expressions(const Body& body, const MouthRim& R, std::vector<Expression>& out) {
    if (!mimic_has_mouth(body) || !R.ok) return;
    const int jaw = joint(body, "Jaw");
    const std::size_t n = R.rim.size();
    const BodyPart* bag = find_part(body, "mouth_bag");
    // The bag's own vertices follow the rim (skin) vertices it shares.
    const std::uint32_t rim_max = *std::max_element(R.rim.begin(), R.rim.end());
    std::uint32_t b0 = ~0u;
    for (std::uint32_t k = bag->first_index; k < bag->first_index + bag->index_count; ++k)
        if (body.indices[k] > rim_max) b0 = std::min(b0, body.indices[k]);
    // Lower dental vertices (teeth_lower, gum_lower, tongue), ascending.
    std::vector<std::uint32_t> lower;
    for (const char* name : {"teeth_lower", "gum_lower", "tongue"}) {
        std::uint32_t a = 0, b = 0;
        part_range(body, *find_part(body, name), a, b);
        for (std::uint32_t v = a; v <= b; ++v) lower.push_back(v);
    }
    std::sort(lower.begin(), lower.end());
    Frame F{};
    if (!body_frame(body, F)) return;
    const std::vector<std::uint32_t> near = mouth_skin(body, F);
    // Jaw proxy: skin vertices bound (almost) only to the jaw, below the mouth.
    float rim_y = 0;
    for (const std::uint32_t v : R.rim) rim_y += body.positions[v].y;
    rim_y /= float(n);
    std::vector<std::uint32_t> proxy;
    for (const std::uint32_t v : mouth_skin(body, Frame{F.origin, F.s * 2.0f}))
        if (jaw_weight(body, v, jaw) > 0.95f && body.positions[v].y < rim_y - 0.03f * body.model_scale) proxy.push_back(v);
    // jawOpen's rigid jaw motion, for re-checking the other shapes' bag rows over an open jaw.
    Quat jq{0, 0, 0, 1};
    Vec3 jca{0, 0, 0}, jcb{0, 0, 0};
    bool jaw_rigid = false;
    for (Expression& x : out) {
        const auto delta = [&](std::uint32_t v) {
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            return it != x.indices.end() && *it == v ? x.position_deltas[std::size_t(it - x.indices.begin())] : Vec3{0, 0, 0};
        };
        Quat q{0, 0, 0, 1};
        Vec3 ca{0, 0, 0}, cb{0, 0, 0};
        bool rigid = false;
        if (x.name.starts_with("jaw")) {
            std::vector<Vec3> a, b;
            for (const std::uint32_t v : proxy) a.push_back(body.positions[v]), b.push_back(body.positions[v] + delta(v));
            rigid = rigid_fit(a, b, q, ca, cb);
            if (x.name == "jawOpen") jq = q, jca = ca, jcb = cb, jaw_rigid = rigid;
        }
        const auto jaw_delta = [&](Vec3 p) { return rigid ? q.rotate(p - ca) + cb - p : Vec3{0, 0, 0}; };
        // Lips and cheeks stay clear of the (moved) teeth.
        for (const std::uint32_t v : near) {
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            if (it == x.indices.end() || *it != v) continue;
            Vec3& d = x.position_deltas[std::size_t(it - x.indices.begin())];
            Vec3 p = body.positions[v] + d;
            if (conform_teeth(F, p, rigid, q, ca, cb)) d = p - body.positions[v];
        }
        struct Row {
            std::uint32_t v;
            Vec3 d, dn;
        };
        std::vector<Row> rows;
        std::vector<Vec3> rim_d(n);
        bool any_rim = false;
        for (std::size_t i = 0; i < n; ++i) rim_d[i] = delta(R.rim[i]), any_rim |= len(rim_d[i]) > 0;
        if (any_rim || rigid)
            for (int r = 0; r < kBagRings; ++r)
                for (std::size_t i = 0; i < n; ++i) {
                    const std::uint32_t v = b0 + std::uint32_t(r) * std::uint32_t(n) + std::uint32_t(i);
                    const float f = kBagFollow[std::size_t(r)];
                    Vec3 p = body.positions[v] + rim_d[i] * (1 - f) + jaw_delta(body.positions[v]) * (f * jaw_weight(body, v, jaw));
                    conform_teeth(F, p, rigid, q, ca, cb);
                    const Vec3 d = p - body.positions[v];
                    if (len(d) > 1e-7f) rows.push_back({v, d, Vec3{0, 0, 0}});
                }
        if (rigid)
            for (const std::uint32_t v : lower) {
                const Vec3 nn = body.normals[v];
                rows.push_back({v, jaw_delta(body.positions[v]), q.rotate(nn) - nn});
            }
        if (rows.empty()) continue;
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.v < b.v; });
        const bool normals = !x.normal_deltas.empty();
        for (const Row& r : rows) {
            x.indices.push_back(r.v);
            x.position_deltas.push_back(r.d);
            if (normals) x.normal_deltas.push_back(r.dn);
        }
    }
    mimic_bag_over_open_jaw(body, b0, std::uint32_t(kBagRings) * std::uint32_t(n), F, jq, jca, jcb, jaw_rigid, out);
}

} // namespace gamut::anatomy::detail
