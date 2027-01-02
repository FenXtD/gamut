// SPDX-License-Identifier: Apache-2.0
// Procedural hairstyles (ADR-2663): see hairstyle.hpp.
#include "gamut/groom/hairstyle.hpp"

#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/behaviour.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/curves.hpp"
#include "gamut/groom/fibre_bsdf.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/groom.hpp"
#include "hairstyle_ropes.hpp"
#include "mimic_scalp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::groom {

using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;

float smooth(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
Vec3 unit(Vec3 v, Vec3 fallback) {
    const float l = math::length(v);
    return l > 1e-8f ? v * (1.0f / l) : fallback;
}
Vec3 tangent(Vec3 v, Vec3 n) { return v - n * math::dot(v, n); }

std::uint32_t mix(std::uint32_t h) {
    h ^= h >> 16, h *= 0x7FEB352Du, h ^= h >> 15, h *= 0x846CA68Bu, h ^= h >> 16;
    return h;
}
float hash01(std::uint32_t a, std::uint32_t b) { return float(mix(a * 0x9E3779B1u ^ mix(b + 0x632BE5ABu)) >> 8) / 16777216.0f; }

// Tight coils shrink a fibre to a fraction of its length, but a lock of them springs out
// instead of hanging, so a lock's path is never shorter than a third of its fibre length.
constexpr float kMaxLockShrink = 3.0f;

enum Group : std::uint32_t { kMain = 0, kLeft = 1, kRight = 2, kShort = 3, kLoose = 4, kDown = 5, kFaceLeft = 6, kFaceRight = 7 };

struct Frame {
    Vec3 c, up, fwd, left;
    float r{0.09f};
    // Head-local coordinates in head radii.
    [[nodiscard]] Vec3 local(Vec3 p) const {
        const Vec3 q = (p - c) * (1.0f / r);
        return {math::dot(q, left), math::dot(q, up), math::dot(q, fwd)};
    }
};

// The collision field: the head's precise field near the skull, the upper body's elsewhere.
struct Collider {
    const anatomy::mimic::HairScalp* scalp{nullptr};
    DistanceField body;
    Frame f;
    Vec3 eyes{}; // head-local
    float sample(Vec3 p, Vec3& n) const {
        Vec3 g{};
        float d = body.empty() ? 1.0f : body.sample(p, &g);
        if (scalp && scalp->distance && math::length(p - f.c) < f.r * 1.45f) {
            const float e = 0.0015f;
            const float h = scalp->distance(p);
            if (h < d) {
                d = h;
                g = {scalp->distance(p + Vec3{e, 0, 0}) - scalp->distance(p - Vec3{e, 0, 0}),
                     scalp->distance(p + Vec3{0, e, 0}) - scalp->distance(p - Vec3{0, e, 0}),
                     scalp->distance(p + Vec3{0, 0, e}) - scalp->distance(p - Vec3{0, 0, e})};
            }
        }
        n = unit(g, unit(p - f.c, f.up));
        return d;
    }
};

struct Tie {
    Vec3 at, axis; // band centre and the tail's leaving direction
};

// The point where the ray from the head centre along `dir` leaves the skin.
Vec3 surface_along(const Collider& col, Vec3 dir) {
    float t = col.f.r * 0.5f;
    Vec3 n;
    for (int i = 0; i < 200; ++i, t += col.f.r * 0.01f)
        if (col.sample(col.f.c + dir * t, n) >= 0) break;
    return col.f.c + dir * t;
}

struct Traced {
    std::vector<Vec3> points;
    float tie{0};          // fraction of the arc held to the head
    std::uint32_t group{kMain};
};

struct Tracer {
    const Hairstyle& hs;
    const Collider& col;
    float step;
    std::vector<Tie> ties;

    [[nodiscard]] float lerp(float a, float b, float t) const { return a + (b - a) * t; }

    // The length field at a root.
    [[nodiscard]] float root_length(Vec3 q, float rnd) const {
        const float front = smooth(0.35f, 0.8f, q.z) * smooth(-0.15f, 0.25f, q.y);
        const float side = smooth(0.5f, 0.8f, std::abs(q.x)) * (1.0f - smooth(0.1f, 0.5f, q.y)) * (1.0f - front);
        const float nape = smooth(0.0f, 0.5f, -q.z) * (1.0f - smooth(-0.6f, 0.15f, q.y));
        float L = hs.length;
        if (hs.side_length >= 0) L = lerp(L, hs.side_length, side);
        if (hs.nape_length >= 0) L = lerp(L, hs.nape_length, nape);
        if (hs.fringe_length >= 0) L = lerp(L, hs.fringe_length, front);
        // Layering: higher roots are cut shorter, so the layers step down over each other.
        L *= 1.0f - 0.55f * std::clamp(hs.layering, 0.0f, 1.0f) * smooth(-0.5f, 1.0f, q.y);
        L *= 1.0f - std::clamp(hs.length_variation, 0.0f, 0.9f) * rnd;
        // A mohawk crest tapers toward the back of the head (ADR-2668).
        if (hs.strip > 0) L *= 0.45f + 0.55f * smooth(-0.25f, 0.45f, q.y + 0.3f * q.z);
        return std::max(L, 0.002f);
    }

    // The comb direction at `p` (normal `n`) for a root at head-local `q0`.
    [[nodiscard]] Vec3 flow(Vec3 p, Vec3 n, Vec3 q0, std::uint32_t group) const {
        const Frame& f = col.f;
        const Vec3 ph = unit(p - f.c, f.up);
        const Vec3 whorl = unit(f.up * 0.85f - f.fwd * 0.5f + f.left * 0.08f, f.up);
        // Natural fall: away from the whorl, turning round it, with gravity.
        // Away from the face unless it is a fringe: hair in front of the crown combs back and, on
        // the forehead, up over the hairline (where "back" is along the skin's normal).
        const float front = smooth(0.2f, 0.75f, q0.z) * smooth(-0.2f, 0.3f, q0.y);
        const Vec3 qp = f.local(p);
        const float brow = smooth(0.2f, 0.6f, qp.z) * smooth(0.75f, 0.2f, qp.y);
        Vec3 d = unit(ph - whorl, f.fwd * -1.0f) + math::cross(whorl, ph) * hs.swirl + f.up * (-0.6f * (1.0f - front));
        d = d + f.fwd * (-1.2f * front) + f.up * (1.6f * front * brow);
        // The parting: on each side hair combs away from the part line.
        if (group == kLeft || group == kRight) {
            const float s = group == kLeft ? 1.0f : -1.0f;
            const float near = std::exp(-std::abs(q0.x - hs.part_x) * 1.5f);
            // Over the forehead the two sides sweep back toward the temples as they part, as a
            // comb leaves them, instead of sliding down across the forehead (ADR-2667).
            d = d * (1.0f - near) + (f.left * (1.6f * s) + f.up * (-0.4f + 0.7f * front * brow) + f.fwd * (-0.15f - 1.1f * front)) * near;
        }
        // Hair in front of the whorl falls forward as well as down; a comb sends it to the sides
        // and back, so it reaches the temples behind the face rather than in front of it. A fringe
        // below brings the forward comb back for its roots (ADR-2667).
        if (const float fw = math::dot(d, f.fwd); fw > 0) d = d - f.fwd * (fw * 0.85f);
        // Slicked back.
        const float sb = std::clamp(hs.sweep_back, 0.0f, 1.0f) * smooth(-0.4f, 0.2f, q0.z);
        d = d * (1.0f - sb) + (f.fwd * -1.5f + f.up * -0.3f) * sb;
        // Fringe: roots near the front hairline comb forward over the forehead.
        const float fr = std::clamp(hs.fringe, 0.0f, 1.0f) * smooth(0.3f, 0.75f, q0.z) * smooth(-0.1f, 0.35f, q0.y);
        d = d * (1.0f - fr) + (f.fwd * 1.2f + f.left * (1.2f * hs.fringe_side) + f.up * -0.7f) * fr;
        // Tucked behind the ears.
        const float tk = std::clamp(hs.tuck, 0.0f, 1.0f) * smooth(0.45f, 0.75f, std::abs(q0.x)) * (1.0f - smooth(0.1f, 0.5f, q0.y));
        d = d + f.fwd * (-1.6f * tk);
        return unit(tangent(d, n), unit(tangent(f.up * -1.0f, n), f.fwd * -1.0f));
    }

    [[nodiscard]] Traced trace(Vec3 root, Vec3 n0, std::uint32_t id, std::uint32_t group, int tie, float length) const {
        const Frame& f = col.f;
        const Vec3 q0 = f.local(root);
        Traced out;
        out.group = group;
        out.points.push_back(root);
        const bool gathered = tie >= 0;
        const float lift = gathered ? 0.05f : std::clamp(hs.lift, 0.0f, 1.0f);
        const float stiff = std::clamp(hs.stiffness, 0.0f, 1.0f);
        Vec3 dir = unit(flow(root, n0, q0, group) * (1.0f - lift) + n0 * (lift + 0.05f), n0);
        // Mohawk: the strip stands out radially in the head's midplane, a fan crest from the
        // forehead to the nape rather than one spike (ADR-2668).
        const bool crest = hs.strip > 0 && group != kShort;
        Vec3 crest_dir{};
        if (crest) {
            Vec3 rad = unit(root - f.c, f.up);
            rad = rad - f.left * math::dot(rad, f.left);
            crest_dir = unit(rad * 2.0f + f.up * 0.35f, f.up);
            dir = crest_dir;
        }
        Vec3 p = root;
        float s = 0;
        // Shell height: hair lies over the hair beneath it, more the further it has come.
        const float shell_rate = (gathered ? 0.025f : 0.11f) * std::max(hs.volume, 0.0f) * (0.6f + 0.8f * hash01(id, 11));
        const float clearance = 0.0012f;
        const float bend = 0.015f + 0.22f * stiff * stiff;
        const float grav = std::max(hs.gravity, 0.0f) * (1.0f - 0.85f * stiff);
        const bool cut = hs.cut_height > -8.0f && !gathered;
        const Vec3 cut_n = unit(f.up + f.fwd * hs.cut_angle, f.up);
        std::size_t steps = 0;
        // ---- On the head (and, for gathered hair, to the band)
        bool banded = false;
        const bool fringe_hair = !gathered && hs.fringe * smooth(0.3f, 0.75f, q0.z) * smooth(-0.1f, 0.35f, q0.y) > 0.35f;
        Vec3 band_off{};
        while (s < length && steps++ < 4000) {
            Vec3 n;
            const float d = col.sample(p, n);
            const float shell = clearance + shell_rate * std::min(s, 0.25f);
            const float onhead = 1.0f - smooth(shell + 0.004f, shell + 0.03f, d);
            Vec3 want;
            float k_flow = 2.2f * onhead, k_grav = grav;
            if (gathered) {
                const Tie& t = ties[std::size_t(tie)];
                const Vec3 to = t.at - p;
                if (math::length(to) < hs.band_radius + 0.01f) {
                    banded = true;
                    break;
                }
                want = unit(tangent(to, n) * 2.0f + to * (1.0f / std::max(math::length(to), 1e-4f)) * 0.4f, to);
                k_flow = 4.0f, k_grav = 0.0f; // pulled taut toward the band
            } else if (crest) {
                want = crest_dir;
            } else {
                want = flow(p, n, q0, group);
            }
            dir = unit(dir + (want * k_flow + f.up * (-k_grav)) * (step / bend), dir);
            Vec3 np = p + dir * step;
            Vec3 n2;
            const float d2 = col.sample(np, n2);
            const float shell2 = clearance + shell_rate * std::min(s + step, 0.25f);
            if (d2 < shell2) {
                np = np + n2 * (shell2 - d2);
                if (math::dot(dir, n2) < 0) dir = unit(dir - n2 * math::dot(dir, n2), dir);
            } else if (onhead > 0.5f && (gathered || math::dot(f.local(np), Vec3{0, 1, 0}) > -0.25f)) {
                // Lying on the head: gravity and the comb hold hair against the skull above the occiput.
                const float hug = gathered ? 0.9f : 0.35f * (1.0f - lift) * (1.0f - stiff);
                np = np - n2 * ((d2 - shell2) * hug);
            }
            // The face: hair does not fall over it. A fringe ends at the brows; every other strand
            // is pushed out to the side of the face, so long hair frames it (ADR-2663).
            {
                const Vec3 q = f.local(np), e = col.eyes;
                // Above the brows (the forehead) only hair coming down from its root is turned aside.
                const bool zone = q.y < e.y + 0.45f || (q.y < e.y + 0.9f && q.y < q0.y - 0.06f && s > 0.01f);
                // Under the chin the shield narrows to the neck and reaches back to its sides, so
                // hair hangs beside the throat instead of sliding round over it.
                const float below = smooth(e.y - 0.9f, e.y - 1.5f, q.y);
                const float zmin = lerp(e.z - 0.45f, -0.2f, below);
                if (q.z > zmin && zone && q.y > e.y - 2.4f) {
                    if (fringe_hair) {
                        if (q.y < e.y + 0.24f && s > 0.01f) break;
                    } else {
                        const float half = lerp(0.7f + 0.2f * smooth(e.y + 0.45f, e.y - 0.3f, q.y) - 0.04f * smooth(e.y + 0.45f, e.y + 0.9f, q.y),
                                                0.86f, below);
                        if (std::abs(q.x) < half) {
                            const float side = q.x != 0 ? (q.x > 0 ? 1.0f : -1.0f) : (q0.x >= 0 ? 1.0f : -1.0f);
                            np = np + f.left * ((side * half - q.x) * f.r);
                            if (out.group == kMain || out.group == kDown || out.group == kLoose)
                                out.group = side > 0 ? kFaceLeft : kFaceRight; // never blended across the face
                            const float in = math::dot(dir, f.left) * side;
                            if (in < 0) dir = unit(dir - f.left * (in * side), dir);
                        }
                    }
                }
            }
            if (cut && s > 0.01f && math::dot(np - f.c, cut_n) / f.r < -hs.cut_height) break;
            s += math::length(np - p);
            p = np;
            out.points.push_back(p);
        }
        if (!gathered || !banded) return out;
        // ---- Through the band
        const Tie& t = ties[std::size_t(tie)];
        const Vec3 a = t.axis;
        band_off = tangent(p - t.at, a);
        const Vec3 od = unit(band_off, unit(tangent(f.up, a), f.left));
        const float br = hs.band_radius * std::sqrt(0.15f + 0.85f * hash01(id, 3));
        const Vec3 b0 = t.at + od * br;
        out.points.push_back(b0);
        s += math::length(b0 - p);
        const Vec3 b1 = b0 + a * 0.012f;
        out.points.push_back(b1);
        s += 0.012f;
        out.tie = 0; // set below from arc lengths
        const float held = s;
        float tail = std::max(length - s, 0.03f);
        p = b1;
        if (hs.gather == Gather::Bun) {
            // Wound round a torus about the tie: major radius R, minor r, the strand advancing
            // round the ring while it turns round the tube.
            const float R = hs.bun_radius * 0.55f, r = hs.bun_radius * 0.45f;
            const Vec3 e1 = od, e2 = unit(math::cross(a, od), f.left);
            float phi = 0, psi = kPi * (0.5f + hash01(id, 5));
            const float turn = 2.2f + 1.5f * hash01(id, 9); // tube turns per ring
            float used = 0;
            Vec3 prev = p;
            for (int i = 0; i < 4000 && used < tail; ++i) {
                phi += 0.03f, psi += 0.03f * turn;
                const float rr = R + r * std::cos(psi);
                const Vec3 q = t.at + a * (r * 0.9f + r * std::sin(psi)) + (e1 * std::cos(phi) + e2 * std::sin(phi)) * rr;
                used += math::length(q - prev);
                prev = q;
                if (i % 3 == 0) out.points.push_back(q);
            }
            out.tie = 1.0f; // the whole bun is pinned
            return out;
        }
        if (hs.tail_spread >= 0 && length - held > 0) tail = length - held;
        // ---- The tail: leaves the band, fans out, arcs and falls.
        dir = unit(a + od * (0.35f * hs.tail_spread), a);
        const float tail_bend = 0.05f + 0.05f * stiff;
        float ts = 0;
        steps = 0;
        while (ts < tail && steps++ < 4000) {
            const float fan = std::clamp(hs.tail_spread, 0.0f, 1.0f) * (1.0f - smooth(0.0f, 0.12f, ts));
            dir = unit(dir + (f.up * -grav + od * fan) * (step / tail_bend), dir);
            Vec3 np = p + dir * step;
            Vec3 n2;
            const float d2 = col.sample(np, n2);
            const float shell = 0.004f + 0.02f * hash01(id, 13);
            if (d2 < shell) {
                np = np + n2 * (shell - d2);
                if (math::dot(dir, n2) < 0) dir = unit(dir - n2 * math::dot(dir, n2), dir);
            }
            ts += math::length(np - p);
            p = np;
            out.points.push_back(p);
        }
        out.tie = held / std::max(held + ts, 1e-4f);
        return out;
    }
};


// Lock curls (ADR-2663): the guide spirals round its traced path as a helix of the curl type's
// radius and pitch (the measures of ADR-1124), flattened to an S-wave for wavy types, starting
// `from` of the way along. Guides rooted close together share a phase, so the strands that follow
// them curl as one ringlet instead of averaging their neighbours' curls away.
void curl_guide(std::vector<Vec3>& pts, Vec3 n0, float radius, float pitch, float flat, float phase, std::size_t from,
                const Collider& col) {
    if (pts.size() < 3 || radius <= 0 || pitch <= 0) return;
    // The traced path jitters where the shell pushes it off the skin; a helix framed on that
    // jitter flips side from point to point. Resample the path evenly and smooth it past the
    // held part first, so the frame turns only with the path.
    float from_s = 0;
    for (std::size_t i = 1; i < std::min(from + 1, pts.size()); ++i) from_s += math::length(pts[i] - pts[i - 1]);
    const float spacing = std::clamp(pitch / 10.0f, 0.001f, 0.004f);
    std::vector<Vec3> axis{pts[0]};
    {
        float carry = 0;
        for (std::size_t i = 1; i < pts.size(); ++i) {
            const Vec3 a = pts[i - 1], b = pts[i];
            const float seg = math::length(b - a);
            // Samples at spacing - carry, 2 spacing - carry, ... along this segment.
            const float first_t = spacing - carry;
            const auto n = first_t <= seg ? static_cast<std::size_t>((seg - first_t) / spacing) + 1 : 0;
            for (std::size_t k = 0; k < n; ++k) {
                const float t = first_t + spacing * static_cast<float>(k);
                axis.push_back(a + (b - a) * (t / std::max(seg, 1e-9f)));
            }
            carry = n > 0 ? seg - (first_t + spacing * static_cast<float>(n - 1)) : carry + seg;
        }
        if (math::length(pts.back() - axis.back()) > spacing * 0.25f) axis.push_back(pts.back());
    }
    if (axis.size() < 3) return;
    from = static_cast<std::size_t>(from_s / spacing);
    for (int pass = 0; pass < 6; ++pass) {
        const std::vector<Vec3> src = axis;
        for (std::size_t i = std::max<std::size_t>(from, 1); i + 1 < axis.size(); ++i)
            axis[i] = src[i - 1] * 0.25f + src[i] * 0.5f + src[i + 1] * 0.25f;
    }
    pts = axis;
    Vec3 t = unit(axis[1] - axis[0], n0);
    Vec3 b1 = unit(math::cross(t, n0), unit(math::cross(t, col.f.up), col.f.left));
    float s = 0;
    const float ramp = 0.012f;
    for (std::size_t i = 1; i < axis.size(); ++i) {
        const Vec3 nt = unit(axis[i] - axis[i - 1], t);
        // Parallel transport of the frame.
        b1 = unit(b1 - nt * math::dot(b1, nt), b1);
        t = nt;
        const Vec3 b2 = math::cross(t, b1);
        s += math::length(axis[i] - axis[i - 1]);
        if (i < from) continue;
        const float a = phase + 2.0f * kPi * s / pitch;
        const float r = radius * smooth(0.0f, ramp, s);
        Vec3 p = axis[i] + b1 * (r * std::cos(a)) + b2 * (r * (1.0f - flat) * std::sin(a));
        Vec3 n;
        const float d = col.sample(p, n);
        if (d < 0.0015f) p = p + n * (0.0015f - d);
        pts[i] = p;
    }
}

// The scalp layer's style before the curl settings: segments, widths, density, clumps and colour.
Style scalp_style(const Hairstyle& hs, const HairstyleOptions& o, double cm2) {
    Style st = region_style(Region::Scalp);
    st.segments = std::clamp(o.segments, 4u, kMaxGuideSegments);
    st.root_width = std::max(o.strands.root_width_mm, 0.005f) * 1e-3f;
    st.tip_width = st.root_width * 0.3f;
    st.max_strands = static_cast<std::uint32_t>(std::clamp(double(o.strands.strands_per_cm2) * cm2, 1.0, double(std::max(o.strands.max_strands, 1u))));
    st.density = static_cast<float>(st.max_strands / std::max(cm2, 1e-3)) * 4.0f;
    st.clump = std::clamp(hs.clump, 0.0f, 1.0f);
    st.clump_shape = 1.6f;
    st.sub_clump = std::clamp(hs.sub_clump, 0.0f, 1.0f);
    st.sub_clump_shape = 0.8f;
    st.sub_clump_size = 0.0035f;
    st.frizz = std::clamp(hs.frizz, 0.0f, 0.5f);
    st.root_color = hs.root_color, st.tip_color = hs.tip_color;
    if (hs.eumelanin >= 0) {
        // The look development shading's azimuthal roughness (LookdevSettings::beta_n).
        const auto color = [](float eu, float ph) {
            const fibre::Rgb c = fibre::color_from_absorption(fibre::absorption_from_melanin(eu, ph), 0.38f);
            return Vec3{c.r, c.g, c.b};
        };
        const float ph = std::max(hs.pheomelanin, 0.0f);
        st.root_color = color(hs.eumelanin, ph);
        st.tip_color = color(hs.eumelanin * (1.0f - std::clamp(hs.tip_lighten, 0.0f, 0.9f)), ph);
    }
    st.color_variation = 0.12f;
    st.edge_length = std::max(hs.edge_length, 0.0f);
    return st;
}

// ---- Sectioned styles (ADR-2674)

// Locs, box braids and cornrows: the scalp roots are parted into sections, one rope is laid per
// section with the structure generators (ADR-1116, ADR-1118), and the ropes grow as one layer of
// lock strands bound to the scalp; the scalp between the sections stays bare, as it is parted.
Result<MimicGroom> grow_sectioned(const anatomy::Body& body, const Hairstyle& hs, const HairstyleOptions& o,
                                  const anatomy::mimic::HairScalp& scalp, const Tracer& tr) {
    const auto fail = [](std::string m) { return make_error(ErrorCode::InvalidArgument, "grow_hairstyle: " + m); };
    const Frame& f = tr.col.f;
    const float size = std::clamp(hs.section_size, 0.006f, 0.08f);
    const float rope = std::clamp(hs.rope_radius, 0.0015f, 0.02f);
    const float pitch = std::clamp(hs.braid_pitch, 0.004f, 0.1f);

    // The usable roots (clipped sides take no section: a sectioned style has no stubble layer).
    std::vector<std::size_t> cand;
    float lowest = 1e9f;
    for (std::size_t i = 0; i < scalp.roots.size(); ++i) {
        if (scalp.mask[i] < 0.08f) continue;
        const Vec3 q = f.local(scalp.roots[i]);
        if ((hs.undercut > -8.0f && q.y < hs.undercut) || (hs.strip > 0 && (std::abs(q.x) > hs.strip || q.y < -0.25f))) continue;
        cand.push_back(i);
        lowest = std::min(lowest, scalp.roots[i].y);
    }
    if (cand.empty()) return fail("no usable root");
    // Pushes a traced path out to `off` off the skin (a rope's own bulk), easing in over the first points.
    const auto stand_off = [&](std::vector<Vec3>& pts, float off, std::size_t ease) {
        for (std::size_t k = 1; k < pts.size(); ++k) {
            Vec3 n;
            const float d = tr.col.sample(pts[k], n);
            const float want = off * std::min(1.0f, float(k) / float(std::max<std::size_t>(ease, 1)));
            if (d < want) pts[k] = pts[k] + n * (want - d);
        }
    };

    std::vector<detail::Rope> ropes;
    detail::RopeKind kind = detail::RopeKind::Locs;
    if (hs.sections == Sections::Locs || hs.sections == Sections::Braids) {
        kind = hs.sections == Sections::Locs ? detail::RopeKind::Locs : detail::RopeKind::Braids;
        // Section centres: roots at least `size` apart, taken in a hashed order so the parting
        // pattern is irregular like a braider's, but the same for the same head.
        std::vector<std::size_t> order = cand;
        std::sort(order.begin(), order.end(), [](std::size_t a, std::size_t b) {
            return mix(static_cast<std::uint32_t>(a) * 0x9E3779B1u) < mix(static_cast<std::uint32_t>(b) * 0x9E3779B1u);
        });
        std::vector<std::size_t> centres;
        for (const std::size_t i : order) {
            bool near = false;
            for (const std::size_t c : centres)
                if (math::length(scalp.roots[c] - scalp.roots[i]) < size) {
                    near = true;
                    break;
                }
            if (!near) centres.push_back(i);
        }
        // Each rope follows the comb: its core is the traced path of the section's centre root.
        for (const std::size_t i : centres) {
            const auto id = static_cast<std::uint32_t>(i);
            const Vec3 root = scalp.roots[i];
            Traced t = tr.trace(root, scalp.normals[i], id, kMain, -1, tr.root_length(f.local(root), hash01(id, 1)));
            if (t.points.size() < 3) continue;
            stand_off(t.points, rope, 4);
            detail::Rope r;
            r.path = std::move(t.points);
            r.normal = scalp.normals[i];
            r.catchment = size * 0.4f; // the section's hair is gathered into the braid at its root
            r.seed = o.strands.seed * 7919u + id;
            ropes.push_back(std::move(r));
        }
        if (ropes.empty()) return fail("no section could be traced");
    } else {
        // Cornrows: rows front to back, a row every `size` across the head, each laid on the scalp
        // from the row's front hairline root to its lowest root behind, then hanging on for the
        // rest of the style's length.
        kind = detail::RopeKind::Cornrows;
        float x0 = 1e9f, x1 = -1e9f;
        for (const std::size_t i : cand) {
            const float x = f.local(scalp.roots[i]).x;
            x0 = std::min(x0, x), x1 = std::max(x1, x);
        }
        const int rows = std::clamp(static_cast<int>(std::lround((x1 - x0) * f.r / size)), 2, 40);
        const float band = (x1 - x0) / static_cast<float>(rows);
        for (int r = 0; r < rows; ++r) {
            const float lo = x0 + band * static_cast<float>(r), hi = lo + band + (r + 1 == rows ? 1e-3f : 0.0f);
            std::size_t front = cand.size(), back = cand.size();
            float best_f = -1e9f, best_b = 1e9f;
            for (std::size_t k = 0; k < cand.size(); ++k) {
                const Vec3 q = f.local(scalp.roots[cand[k]]);
                if (q.x < lo || q.x >= hi) continue;
                if (const float v = q.z + 0.3f * q.y; v > best_f) best_f = v, front = k;
                if (q.z < 0.2f)
                    if (const float v = q.y + 0.4f * q.z; v < best_b) best_b = v, back = k;
            }
            if (front == cand.size() || back == cand.size() || front == back) continue;
            detail::Rope rp;
            rp.from = scalp.roots[cand[front]], rp.to = scalp.roots[cand[back]];
            if (math::length(rp.from - rp.to) < size) continue;
            const auto id = static_cast<std::uint32_t>(cand[back]);
            const float L = tr.root_length(f.local(rp.to), hash01(id, 1));
            // The row's length over the head, roughly: the arc between its ends on the head sphere.
            const Vec3 a = unit(rp.from - f.c, f.up), b = unit(rp.to - f.c, f.up);
            const float over = std::acos(std::clamp(math::dot(a, b), -1.0f, 1.0f)) * f.r;
            if (L > over + 0.02f) {
                // On past the nape, combed straight back and behind the ears so it hangs down the
                // back rather than forward over a shoulder.
                Hairstyle back_comb = hs;
                back_comb.sweep_back = 1.0f, back_comb.tuck = 1.0f, back_comb.lift = 0.0f;
                const Tracer behind{back_comb, tr.col, tr.step, {}};
                Traced t = behind.trace(rp.to, scalp.normals[cand[back]], id, kMain, -1, L - over);
                stand_off(t.points, rope * 0.7f, 1);
                rp.path = std::move(t.points);
            }
            rp.normal = scalp.normals[cand[front]];
            rp.catchment = band * f.r * 0.5f;
            rp.seed = o.strands.seed * 7919u + static_cast<std::uint32_t>(r);
            ropes.push_back(std::move(rp));
        }
        if (ropes.empty()) return fail("no cornrow row could be laid");
    }
    detail::RopeHead head;
    head.centre = f.c, head.up = f.up, head.forward = f.fwd, head.radius = f.r;
    // The scalp field is only valid near the head (it saturates and its gradient vanishes further
    // out), as in the Collider: further out the head sphere's distance stands in. Ropes keep off
    // the head skin with it; the traced cores already keep off the shoulders.
    head.skin = [field = scalp.distance, c = f.c, r = f.r](Vec3 p) {
        const float l = math::length(p - c);
        return l < r * 1.45f ? field(p) : l - r;
    };
    const detail::RopeCurves curves = detail::build_ropes(kind, head, ropes, rope, pitch, std::clamp(hs.frizz, 0.0f, 0.5f), o.strands.seed);
    if (curves.first.size() < 2) return fail("no rope was built");

    auto surf = detail::mimic_scalp_surface(body, lowest, o.strands.hairline_mm);
    if (!surf) return surf.error();
    auto& ms = surf.value();
    Style st = scalp_style(hs, o, ms.cm2);
    // A plait needs about six points per crossing cycle to keep its weave.
    st.segments = std::clamp(std::max(st.segments, static_cast<std::uint32_t>(std::ceil(curves.longest / pitch * 6.0f))), 4u, kMaxGuideSegments);
    // A structure's fibres are already where they should be (as structure_layer).
    st.clump = 0, st.sub_clump = 0, st.frizz = 0, st.edge_length = 0, st.curl_radius = 0, st.curl_frequency = 0;
    ms.sel.surface.mask = ms.mask;
    auto layer = layer_from_curves(ms.sel.surface, curves.view(), st, o.strands.seed, "scalp");
    ms.sel.surface.mask.clear();
    if (!layer) return layer.error();
    layer.value().region = Region::Scalp;
    MimicGroom out;
    out.groom.name = hs.name;
    out.groom.layers.push_back(std::move(layer).value());
    out.scalp = std::move(ms.sel);
    out.locks = ropes.size();
    out.scalp_area_cm2 = static_cast<float>(ms.cm2);
    return out;
}

// ---- Presets

Hairstyle preset(std::string_view n) {
    Hairstyle h;
    h.name = std::string(n);
    if (n == "long_straight") {
        h.length = 0.42f, h.fringe_length = 0.36f, h.volume = 0.45f, h.tuck = 0.2f, h.sweep_back = 0.55f, h.clump = 0.3f, h.frizz = 0.012f;
    } else if (n == "center_part") {
        h.length = 0.38f, h.parting = Parting::Center, h.part_depth = 0.8f, h.volume = 0.5f, h.frizz = 0.015f;
    } else if (n == "side_part") {
        h.length = 0.11f, h.fringe_length = 0.12f, h.side_length = 0.05f, h.nape_length = 0.035f, h.parting = Parting::Side,
        h.part_x = 0.42f, h.part_depth = 0.65f, h.volume = 0.6f, h.lift = 0.3f, h.stiffness = 0.45f, h.tuck = 0.5f, h.clump = 0.4f;
    } else if (n == "bob") {
        h.length = 0.25f, h.cut_height = 1.2f, h.parting = Parting::Side, h.part_x = 0.35f, h.volume = 0.6f, h.clump = 0.25f,
        h.frizz = 0.01f, h.length_variation = 0.03f;
    } else if (n == "a_line_bob") {
        h.length = 0.3f, h.cut_height = 1.15f, h.cut_angle = 0.55f, h.parting = Parting::Center, h.volume = 0.55f,
        h.length_variation = 0.03f, h.clump = 0.25f;
    } else if (n == "pixie") {
        h.eumelanin = 0.6f, h.pheomelanin = 0.15f;
        h.length = 0.07f, h.fringe_length = 0.09f, h.side_length = 0.03f, h.nape_length = 0.02f, h.fringe = 0.6f, h.fringe_side = 0.7f,
        h.volume = 0.7f, h.lift = 0.35f, h.stiffness = 0.5f, h.tuck = 0.6f, h.clump = 0.55f;
    } else if (n == "buzz") {
        h.length = 0.006f, h.lift = 0.15f, h.stiffness = 0.8f, h.volume = 0.2f, h.clump = 0.05f, h.sub_clump = 0, h.frizz = 0.03f;
    } else if (n == "crew_cut") {
        h.length = 0.03f, h.side_length = 0.01f, h.nape_length = 0.008f, h.fringe_length = 0.035f, h.sweep_back = 0.3f,
        h.lift = 0.45f, h.stiffness = 0.75f, h.volume = 0.5f, h.clump = 0.35f;
    } else if (n == "undercut") {
        // The top is cut short enough and swept back firmly enough to stay above the clipped
        // sides, as a barber leaves it (ADR-2668).
        h.length = 0.09f, h.fringe_length = 0.11f, h.side_length = 0.05f, h.undercut = 0.05f, h.undercut_length = 0.004f,
        h.sweep_back = 1.0f, h.parting = Parting::Side, h.part_x = 0.5f, h.part_depth = 0.55f, h.volume = 0.5f, h.lift = 0.25f,
        h.stiffness = 0.5f, h.clump = 0.45f, h.frizz = 0.01f;
    } else if (n == "slick_back") {
        h.length = 0.14f, h.side_length = 0.07f, h.nape_length = 0.05f, h.sweep_back = 1.0f, h.volume = 0.35f, h.lift = 0.15f,
        h.stiffness = 0.4f, h.clump = 0.6f, h.sub_clump = 0.5f, h.frizz = 0.006f, h.tuck = 0.8f;
    } else if (n == "bangs") {
        h.length = 0.36f, h.fringe_length = 0.085f, h.fringe = 1.0f, h.cut_height = 1.9f, h.volume = 0.5f, h.frizz = 0.012f,
        h.length_variation = 0.05f;
    } else if (n == "curtain_bangs") {
        h.length = 0.34f, h.fringe_length = 0.13f, h.parting = Parting::Center, h.part_depth = 0.7f, h.layering = 0.35f,
        h.volume = 0.6f, h.lift = 0.3f;
    } else if (n == "shag") {
        h.length = 0.26f, h.fringe_length = 0.1f, h.fringe = 0.55f, h.layering = 0.8f, h.volume = 0.85f, h.lift = 0.35f,
        h.curly = true, h.curl = CurlType::II, h.clump = 0.55f, h.sub_clump = 0.5f, h.frizz = 0.03f;
    } else if (n == "wavy") {
        h.length = 0.36f, h.parting = Parting::Side, h.part_x = 0.3f, h.volume = 0.7f, h.curly = true, h.curl = CurlType::III,
        h.clump = 0.5f, h.sub_clump = 0.45f, h.frizz = 0.025f;
    } else if (n == "curly") {
        h.length = 0.28f, h.volume = 1.1f, h.lift = 0.4f, h.stiffness = 0.3f, h.curly = true, h.curl = CurlType::IV, h.clump = 0.7f,
        h.sub_clump = 0.6f, h.frizz = 0.04f, h.gravity = 0.7f;
    } else if (n == "coily") {
        h.eumelanin = 4.0f, h.pheomelanin = 0.05f;
        h.length = 0.24f, h.volume = 1.5f, h.lift = 0.6f, h.stiffness = 0.55f, h.curly = true, h.curl = CurlType::VII, h.curl_scale = 2.5f,
        h.clump = 0.75f, h.sub_clump = 0.6f, h.frizz = 0.025f, h.gravity = 0.45f;
    } else if (n == "afro") {
        h.eumelanin = 3.5f, h.pheomelanin = 0.05f;
        h.length = 0.3f, h.volume = 2.0f, h.lift = 0.85f, h.stiffness = 0.85f, h.curly = true, h.curl = CurlType::VIII,
        h.clump = 0.35f, h.sub_clump = 0.4f, h.frizz = 0.03f, h.gravity = 0.15f, h.swirl = 0, h.curl_scale = 3.0f;
    } else if (n == "ponytail") {
        h.length = 0.45f, h.gather = Gather::Ponytail, h.tie_height = 0.4f, h.tail_lift = 0.3f, h.volume = 0.4f, h.clump = 0.4f,
        h.frizz = 0.012f, h.loose = 0.0f;
    } else if (n == "high_ponytail") {
        h.eumelanin = 2.2f, h.pheomelanin = 0.1f;
        h.length = 0.5f, h.gather = Gather::Ponytail, h.tie_height = 0.8f, h.tail_lift = 0.45f, h.tail_spread = 0.6f, h.volume = 0.4f,
        h.clump = 0.4f, h.frizz = 0.012f, h.loose = 0.6f, h.fringe_length = 0.2f;
    } else if (n == "pigtails") {
        h.eumelanin = 0.35f, h.pheomelanin = 0.08f;
        h.length = 0.38f, h.gather = Gather::Pigtails, h.tie_height = 0.35f, h.tie_side = 0.75f, h.parting = Parting::Center,
        h.part_depth = 1.0f, h.tail_lift = 0.35f, h.volume = 0.35f, h.clump = 0.4f;
    } else if (n == "bun") {
        h.length = 0.4f, h.gather = Gather::Bun, h.tie_height = 0.75f, h.bun_radius = 0.04f, h.volume = 0.35f, h.clump = 0.35f,
        h.loose = 0.35f, h.fringe_length = 0.16f;
    } else if (n == "half_up") {
        h.length = 0.4f, h.gather = Gather::HalfUp, h.tie_height = 0.55f, h.half_up = 0.35f, h.tail_lift = 0.2f, h.volume = 0.5f,
        h.band_radius = 0.008f;
    } else if (n == "mohawk") {
        h.length = 0.12f, h.strip = 0.22f, h.undercut_length = 0.003f, h.stiffness = 0.95f, h.lift = 0.9f, h.gravity = 0.3f,
        h.clump = 0.7f, h.sub_clump = 0.5f, h.volume = 0.3f;
    } else if (n == "locs") {
        // Shoulder-length locs about 2 cm apart, 1 cm across (ADR-2674).
        h.eumelanin = 4.5f, h.pheomelanin = 0.05f;
        h.sections = Sections::Locs, h.length = 0.3f, h.fringe_length = 0.22f, h.side_length = 0.26f, h.section_size = 0.022f,
        h.rope_radius = 0.005f, h.braid_pitch = 0.012f, h.length_variation = 0.15f, h.volume = 0.4f, h.lift = 0.25f,
        h.stiffness = 0.35f, h.tuck = 0.3f, h.frizz = 0.03f;
    } else if (n == "box_braids") {
        h.eumelanin = 5.0f, h.pheomelanin = 0.05f;
        h.sections = Sections::Braids, h.length = 0.45f, h.fringe_length = 0.35f, h.section_size = 0.018f, h.rope_radius = 0.0035f,
        h.braid_pitch = 0.014f, h.length_variation = 0.04f, h.volume = 0.35f, h.lift = 0.15f, h.stiffness = 0.3f, h.tuck = 0.4f,
        h.sweep_back = 0.3f, h.frizz = 0.01f;
    } else if (n == "cornrows") {
        h.eumelanin = 5.0f, h.pheomelanin = 0.05f;
        h.sections = Sections::Cornrows, h.length = 0.34f, h.section_size = 0.018f, h.rope_radius = 0.004f, h.braid_pitch = 0.016f,
        h.length_variation = 0.0f, h.volume = 0.3f, h.frizz = 0.01f;
    } else if (n == "mullet") {
        h.eumelanin = 0.9f, h.pheomelanin = 0.6f;
        h.length = 0.07f, h.fringe_length = 0.06f, h.side_length = 0.03f, h.nape_length = 0.26f, h.volume = 0.6f, h.lift = 0.3f,
        h.stiffness = 0.35f, h.curly = true, h.curl = CurlType::II, h.clump = 0.45f;
    }
    return h;
}

constexpr std::array<std::string_view, 27> kNames{"long_straight", "center_part", "side_part", "bob", "a_line_bob", "pixie",
                                                  "buzz", "crew_cut", "undercut", "slick_back", "bangs", "curtain_bangs",
                                                  "shag", "wavy", "curly", "coily", "afro", "ponytail",
                                                  "high_ponytail", "pigtails", "bun", "half_up", "mohawk", "mullet",
                                                  "locs", "box_braids", "cornrows"};

} // namespace

std::span<const std::string_view> hairstyle_names() noexcept { return kNames; }

Result<Hairstyle> hairstyle_preset(std::string_view name) {
    if (std::find(kNames.begin(), kNames.end(), name) == kNames.end())
        return make_error(ErrorCode::InvalidArgument, std::string("unknown hairstyle \"") + std::string(name) + "\"");
    return preset(name);
}

Result<MimicGroom> grow_hairstyle(const anatomy::Body& body, const Hairstyle& hs, const anatomy::mimic::HairOptions& hair_in,
                                  const HairstyleOptions& o) {
    const auto fail = [](std::string m) { return make_error(ErrorCode::InvalidArgument, "grow_hairstyle: " + m); };
    anatomy::mimic::HairOptions hair = hair_in;
    if (hair.style == anatomy::mimic::HairStyle::None) hair.style = anatomy::mimic::HairStyle::Long;
    anatomy::mimic::HairScalp scalp;
    if (!anatomy::mimic::hair_scalp(body, hair, scalp, std::clamp(o.root_spacing_mm, 1.5f, 30.0f)) || scalp.roots.empty())
        return fail("no scalp roots (not a MIMIC body?)");
    Frame f;
    f.c = scalp.centre, f.r = scalp.radius, f.up = unit(scalp.up, {0, 1, 0});
    f.fwd = unit(tangent(scalp.forward, f.up), {0, 0, 1});
    f.left = unit(math::cross(f.up, f.fwd), {1, 0, 0});

    // Collision: the upper body's skin (head, neck, shoulders, chest, upper back).
    Collider col;
    col.scalp = &scalp;
    col.f = f;
    col.eyes = f.local(scalp.eyes);
    {
        const anatomy::BodyPart* skin = nullptr;
        for (const anatomy::BodyPart& p : body.parts)
            if (p.name == "skin") skin = &p;
        if (skin) {
            const float floor = f.c.y - f.r * 5.5f;
            std::vector<float> w(body.positions.size(), 0.0f);
            for (std::size_t v = 0; v < w.size(); ++v) w[v] = body.positions[v].y > floor ? 1.0f : 0.0f;
            const std::span<const std::uint32_t> idx(body.indices.data() + skin->first_index, skin->index_count);
            if (auto sel = select_surface(body.positions, body.normals, idx, w, 0.5f)) {
                FieldSettings fs;
                fs.resolution = 150;
                fs.padding = 0.05f;
                col.body = build_distance_field(sel.value().surface, fs);
            }
        }
    }

    // Ties.
    Tracer tr{hs, col, std::clamp(o.step_mm, 0.5f, 10.0f) * 1e-3f, {}};
    if (hs.sections != Sections::None) return grow_sectioned(body, hs, o, scalp, tr);
    const bool gather = hs.gather != Gather::None;
    if (gather) {
        const float th = tr.lerp(-0.45f, 1.35f, std::clamp(hs.tie_height, 0.0f, 1.0f));
        const Vec3 back = unit(f.fwd * -std::cos(th) + f.up * std::sin(th), f.fwd * -1.0f);
        const auto make = [&](Vec3 dir) {
            const Vec3 s = surface_along(col, dir);
            const float bulk = 0.008f + 0.004f * hs.volume;
            Tie t;
            t.at = s + dir * (bulk + hs.band_radius * 0.5f);
            const float lift = std::clamp(hs.tail_lift, 0.0f, 1.0f);
            t.axis = unit(dir * (0.4f + lift) + f.up * -(1.0f - lift) * 0.9f + f.fwd * -0.35f, dir);
            return t;
        };
        if (hs.gather == Gather::Pigtails) {
            const float a = std::clamp(hs.tie_side, 0.0f, 1.0f) * 1.2f;
            for (const float s : {1.0f, -1.0f}) {
                const Vec3 side = unit(back * std::cos(a) + f.left * (s * std::sin(a)), back);
                tr.ties.push_back(make(side));
            }
        } else {
            tr.ties.push_back(make(back));
        }
    }

    // Guides.
    std::vector<Vec3> points, normals;
    std::vector<std::uint32_t> first{0}, groups;
    std::vector<float> ties;
    // Lock curl: the helix of the curl type (R = CD (i^2 - 1) / 2 i^2, pitch 2 pi CD sqrt(i^2 - 1) / 2 i^2).
    float curl_r = 0, curl_pitch = 0, curl_index = 1, curl_flat = 0;
    if (hs.curly && hs.curl != CurlType::I) {
        const CurlMeasure m = curl_measure(hs.curl);
        const float i2 = m.curl_index * m.curl_index;
        const float cd = m.curve_diameter * std::clamp(hs.curl_scale, 0.2f, 4.0f);
        curl_r = cd * (i2 - 1) / (2 * i2);
        curl_pitch = 2 * kPi * cd * std::sqrt(i2 - 1) / (2 * i2);
        curl_index = m.curl_index;
        curl_flat = natural_flatness(hs.curl);
    }
    float max_turns = 0;
    const float zp_end = tr.lerp(0.95f, -0.45f, std::clamp(hs.part_depth, 0.0f, 1.0f));
    float lowest = 1e9f;
    for (std::size_t i = 0; i < scalp.roots.size(); ++i) {
        if (scalp.mask[i] < 0.08f) continue;
        const auto id = static_cast<std::uint32_t>(i);
        const Vec3 root = scalp.roots[i];
        const Vec3 q = f.local(root);
        float L = tr.root_length(q, hash01(id, 1));
        std::uint32_t group = kMain;
        if (hs.parting != Parting::None && q.z > zp_end && q.y > -0.1f) {
            float px = hs.parting == Parting::Center ? 0.0f : hs.part_x;
            if (hs.parting == Parting::Zigzag) px += 0.07f * (std::fmod(std::abs(q.z) * 14.0f, 2.0f) < 1.0f ? 1.0f : -1.0f);
            group = q.x > px ? kLeft : kRight;
        }
        int tie = -1;
        if (gather) {
            tie = 0;
            const bool framing = smooth(0.35f, 0.7f, q.z) > 0.5f && std::abs(q.x) > 0.3f && q.y < 0.45f;
            if (hs.gather == Gather::Pigtails) tie = q.x > 0 ? 0 : 1, group = q.x > 0 ? kLeft : kRight;
            if (hs.gather == Gather::HalfUp && q.y < hs.half_up) tie = -1, group = kDown;
            if (framing && hash01(id, 17) < hs.loose) {
                tie = -1, group = kLoose;
                if (hs.fringe_length >= 0) L = hs.fringe_length * (0.8f + 0.4f * hash01(id, 19));
            }
        }
        const bool clipped = (hs.undercut > -8.0f && q.y < hs.undercut) || (hs.strip > 0 && (std::abs(q.x) > hs.strip || q.y < -0.25f));
        if (clipped) L = hs.undercut_length * (0.8f + 0.4f * hash01(id, 23)), group = kShort, tie = -1;
        const Vec3 n0 = scalp.normals[i];
        Traced t = tr.trace(root, n0, id, group, tie, clipped ? L : L / std::min(curl_index, kMaxLockShrink));
        if (curl_r > 0 && !clipped && t.points.size() > 3) {
            // Guides within about a ringlet's width share their phase.
            const float cell = std::max(0.008f, curl_r * 3.0f);
            const auto cx = std::uint32_t(std::int32_t(std::floor(root.x / cell)) + 4096), cy = std::uint32_t(std::int32_t(std::floor(root.y / cell)) + 4096),
                       cz = std::uint32_t(std::int32_t(std::floor(root.z / cell)) + 4096);
            const float phase = 2 * kPi * hash01(mix(cx * 73856093u ^ cy * 19349663u ^ cz * 83492791u), 29) + 0.6f * (hash01(id, 31) - 0.5f);
            const auto from = static_cast<std::size_t>(std::floor(t.tie * float(t.points.size() - 1)));
            const float jitter = 0.85f + 0.3f * hash01(id, 37);
            curl_guide(t.points, n0, curl_r * jitter, curl_pitch * jitter, curl_flat, phase, from, col);
            float len = 0;
            for (std::size_t k = 1; k < t.points.size(); ++k) len += math::length(t.points[k] - t.points[k - 1]);
            max_turns = std::max(max_turns, len / curl_index / curl_pitch);
        }
        if (clipped && t.points.size() >= 2) {
            // Clipped hair is a short stubble along the scalp.
            const Vec3 d = unit(t.points[1] - root, n0);
            t.points = {root, root + unit(d + n0 * 0.5f, n0) * (L * 0.5f), root + unit(d + n0 * 0.3f, n0) * L};
        }
        if (t.points.size() < 2) continue;
        if (t.group == kMain || t.group == kDown) {
            // Hair that ends in front of the shoulders on one side never blends with the other
            // side's: at the crown the two fall apart, and their average would run down the face.
            const Vec3 tip = f.local(t.points.back());
            if (tip.y < col.eyes.y && tip.z > -0.2f && std::abs(tip.x) > 0.3f) t.group = tip.x > 0 ? kFaceLeft : kFaceRight;
        }
        points.insert(points.end(), t.points.begin(), t.points.end());
        first.push_back(static_cast<std::uint32_t>(points.size()));
        normals.push_back(n0);
        groups.push_back(t.group);
        ties.push_back(t.tie);
        lowest = std::min(lowest, root.y);
    }
    if (groups.empty()) return fail("no usable root");

    auto surf = detail::mimic_scalp_surface(body, lowest, o.strands.hairline_mm);
    if (!surf) return surf.error();
    auto& ms = surf.value();
    const double cm2 = ms.cm2;

    Style st = scalp_style(hs, o, cm2);
    st.curl_radius = 0, st.curl_frequency = 0;
    if (curl_r > 0) {
        // Locks spiral at the guide level; clump the strands to their lock early so it reads as a
        // ringlet, and give the tightest types a fibre coil of their own inside it.
        st.segments = std::clamp(std::max(st.segments, static_cast<std::uint32_t>(std::ceil(max_turns * 10.0f))), 4u, kMaxGuideSegments);
        st.clump = std::max(st.clump, 0.6f);
        st.clump_shape = 0.6f;
        // Frizz scales with the strand's arc, which the lock helix lengthens; keep it relative to
        // the lock's path instead.
        const float wind = 2 * kPi * curl_r / curl_pitch;
        st.frizz /= std::sqrt(1.0f + wind * wind);
        st.sub_clump_size = std::max(0.003f, curl_r);
        if (hs.curl >= CurlType::VI) {
            float longest = 0;
            for (std::size_t c = 0; c + 1 < first.size(); ++c) {
                float len = 0;
                for (std::uint32_t k = first[c] + 1; k < first[c + 1]; ++k) len += math::length(points[k] - points[k - 1]);
                longest = std::max(longest, len);
            }
            st.length = std::max(longest, 0.02f);
            CurlMeasure m = curl_measure(hs.curl);
            m.curve_diameter *= 0.5f;
            apply_curl(st, m, 6.0f);
        }
    }
    Surface& grow_on = ms.sel.surface;
    MimicGroom out;
    out.groom.name = hs.name;
    // Clipped hair (an undercut's or a mohawk's sides) grows as its own layer when the style also
    // has long hair, as engines split a groom into groups with their own settings: the long hair's
    // clumping would draw the stubble into a dot at every guide (ADR-2668). Each layer's mask is the
    // scalp where its own guides are the nearest.
    const std::size_t n_short = static_cast<std::size_t>(std::count(groups.begin(), groups.end(), std::uint32_t{kShort}));
    const bool split = n_short > 0 && n_short < groups.size();
    const auto grow_layer = [&](bool clipped_part, std::span<const float> mask, float share) -> Result<void> {
        std::vector<Vec3> pts, nrm;
        std::vector<std::uint32_t> fst{0}, grp;
        std::vector<float> tie;
        for (std::size_t c = 0; c + 1 < first.size(); ++c) {
            if (split && (groups[c] == kShort) != clipped_part) continue;
            pts.insert(pts.end(), points.begin() + first[c], points.begin() + first[c + 1]);
            fst.push_back(static_cast<std::uint32_t>(pts.size()));
            nrm.push_back(normals[c]), grp.push_back(groups[c]), tie.push_back(ties[c]);
        }
        Style ls = st;
        ls.max_strands = std::max(1u, static_cast<std::uint32_t>(float(st.max_strands) * share));
        if (clipped_part) {
            ls.clump = 0, ls.sub_clump = 0, ls.frizz = std::min(st.frizz, 0.01f), ls.edge_length = 0;
            ls.curl_radius = 0, ls.curl_frequency = 0, ls.curl_coherence = 0;
            ls.segments = std::min(ls.segments, 4u);
        }
        grow_on.mask.assign(mask.begin(), mask.end());
        CurveSet curves{pts, fst, nrm, {}};
        curves.ties = tie;
        curves.groups = grp;
        auto layer = layer_from_curves(grow_on, curves, ls, o.strands.seed + (clipped_part ? 7u : 0u), clipped_part ? "scalp_clipped" : "scalp");
        grow_on.mask.clear();
        if (!layer) return layer.error();
        layer.value().region = Region::Scalp;
        out.groom.layers.push_back(std::move(layer).value());
        return {};
    };
    if (!split) {
        if (auto r = grow_layer(false, ms.mask, 1.0f); !r) return r.error();
    } else {
        std::vector<float> long_mask = ms.mask, short_mask = ms.mask;
        double long_w = 0, short_w = 0;
        for (std::size_t v = 0; v < grow_on.positions.size() && v < ms.mask.size(); ++v) {
            if (ms.mask[v] <= 0) continue;
            float best = std::numeric_limits<float>::max();
            bool is_short = false;
            for (std::size_t c = 0; c + 1 < first.size(); ++c) {
                const Vec3 d = points[first[c]] - grow_on.positions[v];
                if (const float d2 = math::dot(d, d); d2 < best) best = d2, is_short = groups[c] == kShort;
            }
            (is_short ? long_mask : short_mask)[v] = 0;
            (is_short ? short_w : long_w) += ms.mask[v];
        }
        const double total = std::max(long_w + short_w, 1e-6);
        if (auto r = grow_layer(false, long_mask, float(long_w / total)); !r) return r.error();
        if (auto r = grow_layer(true, short_mask, float(short_w / total)); !r) return r.error();
    }
    out.scalp = std::move(ms.sel);
    out.locks = groups.size();
    out.scalp_area_cm2 = static_cast<float>(cm2);
    return out;
}

} // namespace gamut::groom
