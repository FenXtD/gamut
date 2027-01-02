// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair structures (ADR-1116): braids, gathered tails, buns and locs as curves.
#include "gamut/groom/structure.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace gamut::groom {
namespace {
// ceil(x) as a sample count in [0, cap]: NaN and infinite inputs no longer reach an undefined
// float-to-int cast, and the count cannot outgrow the curve resampler (ADR-1412).
std::uint32_t sample_count(float x, std::uint32_t cap = 4096) {
    const float c = std::ceil(x);
    return c > 0.0f ? static_cast<std::uint32_t>(std::min(c, static_cast<float>(cap))) : 0u;
}

using math::Vec3;
constexpr float kTau = 2.0f * std::numbers::pi_v<float>;
constexpr float kGolden = 2.39996323f; // golden angle (radians): Vogel disc sampling

Vec3 unit(Vec3 v, Vec3 fallback = {0, 1, 0}) noexcept {
    const float l = math::length(v);
    return l > 1e-12f ? v / l : fallback;
}

// Any unit vector perpendicular to `t`, preferring the direction of `hint`.
Vec3 perpendicular(Vec3 t, Vec3 hint) noexcept {
    Vec3 p = hint - t * math::dot(hint, t);
    if (math::length(p) < 1e-6f) p = std::abs(t.y) < 0.9f ? math::cross(t, Vec3{0, 1, 0}) : math::cross(t, Vec3{1, 0, 0});
    return unit(p);
}

std::uint32_t mix(std::uint32_t x) noexcept {
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
float hash01(std::uint32_t seed, std::uint32_t i) noexcept {
    return static_cast<float>(mix(seed * 0x9e3779b9u ^ mix(i + 0x632be5abu)) >> 8) * (1.0f / 16777216.0f);
}
float smooth(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

float arc_length(std::span<const Vec3> c) noexcept {
    float s = 0;
    for (std::size_t i = 1; i < c.size(); ++i) s += math::length(c[i] - c[i - 1]);
    return s;
}

// Parallel-transport frames along a polyline: tangent, and a normal that starts along `hint` and
// turns as little as possible (Bishop frame), so a braid's weave does not spin about its spine.
struct Frames {
    std::vector<Vec3> t, n, b;
    std::vector<float> s; // arc length at each point
};
Frames transport(std::span<const Vec3> c, Vec3 hint) {
    Frames f;
    const std::size_t n = c.size();
    f.t.resize(n), f.n.resize(n), f.b.resize(n), f.s.assign(n, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 d = i + 1 < n ? c[i + 1] - c[i] : c[i] - c[i - 1];
        const Vec3 dp = i > 0 ? c[i] - c[i - 1] : d;
        f.t[i] = unit(d + dp, unit(d, Vec3{0, -1, 0}));
        if (i > 0) f.s[i] = f.s[i - 1] + math::length(c[i] - c[i - 1]);
    }
    f.n[0] = perpendicular(f.t[0], hint);
    for (std::size_t i = 1; i < n; ++i) {
        // Rotate the previous normal by the turn from t[i-1] to t[i] (double reflection, Wang et al. 2008).
        const Vec3 v1 = c[i] - c[i - 1];
        const float c1 = math::dot(v1, v1);
        Vec3 nl = f.n[i - 1], tl = f.t[i - 1];
        if (c1 > 1e-20f) {
            nl = nl - v1 * (2.0f / c1 * math::dot(v1, nl));
            tl = tl - v1 * (2.0f / c1 * math::dot(v1, tl));
        }
        const Vec3 v2 = f.t[i] - tl;
        const float c2 = math::dot(v2, v2);
        if (c2 > 1e-20f) nl = nl - v2 * (2.0f / c2 * math::dot(v2, nl));
        f.n[i] = perpendicular(f.t[i], nl);
    }
    for (std::size_t i = 0; i < n; ++i) f.b[i] = math::cross(f.t[i], f.n[i]);
    return f;
}

// Keeps `p` at least `r` from the head centre.
Vec3 outside(Vec3 p, const HeadFrame& h, float extra = 0) {
    if (h.skin) {
        // The real skin: march out along the field's gradient. A root easing never takes a curve
        // below the skin itself.
        const float want = h.clearance + std::max(extra, -h.clearance);
        for (int it = 0; it < 6; ++it) {
            const float d = h.skin(p);
            if (!(d < want)) break;
            const float e = 0.002f;
            Vec3 gdir{h.skin(p + Vec3{e, 0, 0}) - h.skin(p - Vec3{e, 0, 0}), h.skin(p + Vec3{0, e, 0}) - h.skin(p - Vec3{0, e, 0}),
                      h.skin(p + Vec3{0, 0, e}) - h.skin(p - Vec3{0, 0, e})};
            gdir = math::length(gdir) > 1e-9f ? math::normalize(gdir) : unit(p - h.head.centre, h.up);
            p = p + gdir * (want - d + 1e-4f);
        }
        return p;
    }
    const Vec3 d = p - h.head.centre;
    const float l = math::length(d), r = h.head.radius + h.clearance + extra;
    return l < r ? h.head.centre + unit(d, h.up) * r : p;
}

// `p` moved onto the head at `offset` off it (along the skin field's gradient when there is one,
// radially onto the sphere otherwise; ADR-1118).
Vec3 onto(Vec3 p, const HeadFrame& h, float offset) {
    if (!h.skin) return h.head.centre + unit(p - h.head.centre, h.up) * (h.head.radius + offset);
    for (int it = 0; it < 8; ++it) {
        const float d = h.skin(p) - offset;
        if (std::abs(d) < 5e-5f) break;
        const float e = 0.002f;
        Vec3 g{h.skin(p + Vec3{e, 0, 0}) - h.skin(p - Vec3{e, 0, 0}), h.skin(p + Vec3{0, e, 0}) - h.skin(p - Vec3{0, e, 0}),
               h.skin(p + Vec3{0, 0, e}) - h.skin(p - Vec3{0, 0, e})};
        g = math::length(g) > 1e-9f ? math::normalize(g) : unit(p - h.head.centre, h.up);
        p = p - g * d;
    }
    return p;
}

// Direction on the unit sphere a fraction t of the way from a to b (great circle).
Vec3 slerp_dir(Vec3 a, Vec3 b, float t, Vec3 fallback_axis) noexcept {
    const float c = std::clamp(math::dot(a, b), -1.0f, 1.0f);
    if (c > 0.9995f) return unit(math::lerp(a, b, t));
    Vec3 axis = math::cross(a, b);
    if (math::length(axis) < 1e-5f) axis = perpendicular(a, fallback_axis);
    axis = unit(axis);
    const float ang = std::acos(c) * t;
    const Vec3 perp = math::cross(axis, a);
    return unit(a * std::cos(ang) + perp * std::sin(ang));
}

// A hanging centreline: leaves `start` along `dir`, turns toward gravity (-up) by `hang` over its
// length, and stays outside the head.
// `deficit` (<= 0) is how far the start lies inside the head sphere (a root on a real scalp,
// which is not a sphere): the curve may stay that far in near its start and eases out of it.
std::vector<Vec3> hanging(Vec3 start, Vec3 dir, float length, float hang, const HeadFrame& head, std::uint32_t samples,
                          float keep_out, float deficit = 0) {
    std::vector<Vec3> c(std::max<std::uint32_t>(samples, 2));
    c[0] = start;
    const Vec3 down = unit(head.up) * -1.0f;
    // Hair standing straight up (the crown) has no way to fall: it falls back, as combed hair does.
    if (math::dot(unit(dir, down), down) < -0.9f) dir = unit(unit(dir, down) - unit(head.forward, {0, 0, 1}) * 0.35f, down);
    const float ds = length / static_cast<float>(c.size() - 1);
    Vec3 p = start;
    for (std::size_t i = 1; i < c.size(); ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(c.size() - 1);
        const Vec3 d = unit(math::lerp(dir, down, std::clamp(hang, 0.0f, 1.0f) * smooth(t * 2.5f)), down);
        p = outside(p + d * ds, head, keep_out * smooth(t / 0.15f) + std::min(deficit, 0.0f) * (1.0f - smooth(t / 0.25f)));
        c[i] = p;
    }
    return c;
}

// Plait strand centrelines in the spine's frame: lateral (x) and depth (y) offsets, in units of
// the half-width, for strand k at weave angle th.
struct Weft {
    float x, y;
};
Weft weft(Weave w, float th, std::uint32_t k, float depth) noexcept {
    if (w == Weave::Twist) {
        const float a = th + std::numbers::pi_v<float> * static_cast<float>(k);
        return {std::cos(a), std::sin(a)};
    }
    // Three strands a third of a cycle apart: x = sin(a), y = sin(2a) / 2 crosses each outer strand
    // over the middle in turn and never meets another strand (the closest pass is sqrt(3)/2 in y).
    const float a = th + kTau * static_cast<float>(k) / 3.0f;
    return {std::sin(a), depth * std::sin(2.0f * a)};
}

// The plait's cross-section is a figure of eight, x = sin a, y = d sin 2a, with the strands a
// third of a turn apart on it. Their closest pass, in units of the half-width, grows with the
// depth ratio d (measured numerically): 0.866 at d = 0.5, saturating near 1.19. Returns the d that
// keeps strands `gap` apart at half-width w, widening w when even the deepest weave cannot.
float plait_depth(float gap, float& w) noexcept {
    static constexpr float kD[] = {0.5f, 0.7f, 0.9f, 1.0f, 1.2f, 1.5f};
    static constexpr float kF[] = {0.866f, 1.057f, 1.1263f, 1.1456f, 1.1704f, 1.1902f};
    const float q = gap / w;
    if (q <= kF[0]) return kD[0];
    for (int i = 1; i < 6; ++i)
        if (q <= kF[i]) return kD[i - 1] + (kD[i] - kD[i - 1]) * (q - kF[i - 1]) / (kF[i] - kF[i - 1]);
    w = gap / kF[5];
    return kD[5];
}

struct BraidGeometry {
    std::vector<Vec3> spine;
    Frames frames;
    std::vector<std::vector<Vec3>> strands;     // centrelines
    std::vector<Frames> strand_frames;
    std::vector<float> radius;                  // bundle radius per sample
    float length{0};
    std::uint32_t count{0};
};

BraidGeometry build_braid(const BraidSpec& spec, std::uint32_t samples) {
    BraidGeometry g;
    if (spec.spine.size() < 2) return g;
    g.length = arc_length(spec.spine);
    if (!(g.length > 1e-4f)) return g;
    g.spine = resample_curve(spec.spine, std::clamp<std::uint32_t>(samples, 4, 4096));
    g.frames = transport(g.spine, spec.out);
    g.count = spec.weave == Weave::Twist ? 2u : 3u;
    const float tight = std::clamp(spec.tightness, 0.2f, 1.0f);
    const float pitch = std::max(spec.pitch, 0.002f);
    g.strands.assign(g.count, std::vector<Vec3>(g.spine.size()));
    g.radius.resize(g.spine.size());
    const float side = spec.dutch ? -1.0f : 1.0f;
    for (std::size_t i = 0; i < g.spine.size(); ++i) {
        const float u = g.frames.s[i] / g.length;
        const float taper = 1.0f + (std::clamp(spec.end_width, 0.05f, 2.0f) - 1.0f) * u;
        const float r = std::max(spec.strand_radius, 1e-4f) * taper;
        g.radius[i] = r;
        // Keep the strands apart: the closest pass of a plait is sqrt(3)/2 of the depth amplitude,
        // of a twist twice its radius; tightness 1 lets the bundles touch.
        float w = std::max(spec.width, 1e-4f) * taper;
        float depth = 0.5f;
        if (spec.weave == Weave::Twist) {
            w = std::max(w, r / tight);
        } else {
            depth = plait_depth(2.0f * r / tight, w);
        }
        const float th = kTau * g.frames.s[i] / pitch;
        const Vec3 lat = g.frames.b[i], up = g.frames.n[i] * side;
        for (std::uint32_t k = 0; k < g.count; ++k) {
            const Weft o = weft(spec.weave, th, k, depth);
            g.strands[k][i] = g.spine[i] + lat * (o.x * w) + up * (o.y * w);
        }
    }
    for (std::uint32_t k = 0; k < g.count; ++k) g.strand_frames.push_back(transport(g.strands[k], spec.out));
    return g;
}

} // namespace

std::uint32_t CurveBuffer::add(std::span<const Vec3> curve, Vec3 normal, float width, float tie, std::uint32_t leader) {
    if (first.empty()) first.push_back(0);
    points.insert(points.end(), curve.begin(), curve.end());
    first.push_back(static_cast<std::uint32_t>(points.size()));
    normals.push_back(normal);
    widths.push_back(width);
    ties.push_back(std::clamp(tie, 0.0f, 1.0f));
    leaders.push_back(leader);
    return static_cast<std::uint32_t>(count() - 1);
}

void CurveBuffer::append(const CurveBuffer& other) {
    const auto base = static_cast<std::uint32_t>(count());
    for (std::size_t c = 0; c < other.count(); ++c) {
        const std::uint32_t l = c < other.leaders.size() ? other.leaders[c] : kNoLeader;
        add(other.curve(c), c < other.normals.size() ? other.normals[c] : Vec3{}, c < other.widths.size() ? other.widths[c] : 0.0f,
            c < other.ties.size() ? other.ties[c] : 0.0f, l == kNoLeader ? kNoLeader : l + base);
    }
}

std::vector<std::vector<Vec3>> braid_strands(const BraidSpec& spec, std::uint32_t samples) {
    return build_braid(spec, samples).strands;
}

std::vector<Vec3> head_path(const HeadFrame& head, Vec3 from, Vec3 to, float offset, std::uint32_t samples) {
    std::vector<Vec3> out;
    const std::uint32_t n = std::clamp<std::uint32_t>(samples, 2, 4096);
    const Vec3 a = unit(from, head.up), b = unit(to, head.forward);
    out.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(n - 1);
        out.push_back(onto(head.head.centre + slerp_dir(a, b, t, head.forward) * (head.head.radius + offset), head, offset));
    }
    return out;
}

CurveBuffer braid(const BraidSpec& spec) {
    CurveBuffer out;
    if (spec.spine.size() < 2) return out;
    const float length = arc_length(spec.spine);
    if (!(length > 1e-4f)) return out;
    const float pitch = std::max(spec.pitch, 0.002f);
    const std::uint32_t per_cycle = std::clamp<std::uint32_t>(spec.samples_per_cycle, 4, 64);
    const auto samples = sample_count(length / pitch * static_cast<float>(per_cycle)) + 1;
    const BraidGeometry g = build_braid(spec, samples);
    if (g.count == 0) return out;
    const std::uint32_t fibres = std::clamp<std::uint32_t>(spec.fibres, 1, 4096);
    const float feed = std::clamp(spec.feed, 0.0f, 0.9f);
    const HeadFrame& head = spec.head;
    const std::size_t n = g.spine.size();
    // Where the braid leaves the head: the part before it lies on the scalp and is held there.
    std::size_t on_head = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float off = head.skin ? head.skin(g.spine[i]) : math::length(g.spine[i] - head.head.centre) - head.head.radius;
        if (off > head.clearance + 3.5f * g.radius[i]) break;
        on_head = i;
    }
    const float tail = std::max(spec.tail, 0.0f);
    const auto tail_samples = sample_count(tail / pitch * static_cast<float>(per_cycle) * 0.5f) + 1;
    const float lock_width = 2.0f * std::max(spec.strand_radius, 1e-4f) / std::sqrt(static_cast<float>(fibres));
    std::uint32_t lead = kNoLeader;
    if (spec.bundle) {
        // The core: the spine and on through the middle of the tail, held as far as the braid lies on the head.
        std::vector<Vec3> core = g.spine;
        if (tail > 0 && tail_samples > 1) {
            const std::vector<Vec3> axis = hanging(g.spine.back(), g.frames.t.back(), tail, 0.5f, head, tail_samples, 0.0f);
            core.insert(core.end(), axis.begin() + 1, axis.end());
        }
        const float total = arc_length(core);
        const float held = g.frames.s[on_head];
        lead = out.add(core, unit(g.spine[0] - head.head.centre, head.up), 0.0f, total > 0 ? held / total : 0.0f);
    }
    std::vector<Vec3> fibre;
    for (std::uint32_t k = 0; k < g.count; ++k) {
        const Frames& sf = g.strand_frames[k];
        const std::vector<Vec3>& c = g.strands[k];
        for (std::uint32_t f = 0; f < fibres; ++f) {
            const std::uint32_t id = k * 7919u + f;
            // French braid: the join order is the radius order, so hair fed in later lies on the
            // outside of its bundle, as when a braider lays a new section over the strand.
            const float rho = std::sqrt((static_cast<float>(f) + 0.5f) / static_cast<float>(fibres));
            const float phi = static_cast<float>(f) * kGolden + hash01(spec.seed, id) * 0.6f;
            const float join_u = feed > 0 ? feed * std::max(0.0f, (static_cast<float>(f) + hash01(spec.seed, id + 17)) /
                                                                      static_cast<float>(fibres) - 0.15f) / 0.85f
                                          : 0.0f;
            std::size_t join = 0;
            while (join + 1 < n && g.frames.s[join] < join_u * g.length) ++join;
            fibre.clear();
            const auto fibre_at = [&](std::size_t i) {
                const float tw = kTau * spec.twist * g.frames.s[i] / pitch;
                const float a = phi + tw;
                const float wob = spec.frizz > 0 ? spec.frizz * (hash01(spec.seed, id * 131 + static_cast<std::uint32_t>(i)) - 0.5f) : 0.0f;
                const float rr = g.radius[i] * (rho * 0.92f + wob);
                return outside(c[i] + sf.n[i] * (std::cos(a) * rr) + sf.b[i] * (std::sin(a) * rr), head);
            };
            Vec3 normal = unit(g.spine[0] - head.head.centre, head.up);
            if (join > 0) {
                // Root beside the spine on the side of this bundle, a little ahead of the pick-up,
                // then over the scalp to the bundle.
                const Vec3 at = fibre_at(join);
                float lat = math::dot(at - g.spine[join], g.frames.b[join]);
                if (std::abs(lat) < 1e-5f) lat = hash01(spec.seed, id + 5) < 0.5f ? -1e-5f : 1e-5f;
                const float reach = spec.catchment * (0.25f + 0.75f * hash01(spec.seed, id + 9));
                Vec3 root = g.spine[join] + g.frames.b[join] * (std::copysign(reach, lat) + lat) -
                            g.frames.t[join] * (reach * 0.35f * hash01(spec.seed, id + 13));
                const Vec3 rn = unit(root - head.head.centre, head.up);
                root = onto(root, head, 0.0f);
                normal = rn;
                const Vec3 jn = unit(at - head.head.centre, head.up);
                const float jr = math::length(at - head.head.centre);
                const auto feed_pts = static_cast<std::uint32_t>(std::clamp(math::length(at - root) / (pitch / static_cast<float>(per_cycle)), 3.0f, 24.0f));
                for (std::uint32_t m = 0; m < feed_pts; ++m) {
                    const float t = static_cast<float>(m) / static_cast<float>(feed_pts);
                    const float r = head.head.radius + (jr - head.head.radius) * smooth(t) + head.clearance * std::min(t * 4.0f, 1.0f);
                    Vec3 q = head.head.centre + slerp_dir(rn, jn, t, head.up) * r;
                    // On a real head: the same path laid over the skin, rising into the bundle.
                    if (head.skin && m > 0)
                        q = outside(math::lerp(onto(q, head, head.clearance * std::min(t * 4.0f, 1.0f)), q, smooth(t)), head);
                    fibre.push_back(m == 0 ? root : q);
                }
            }
            for (std::size_t i = join; i < n; ++i) fibre.push_back(fibre_at(i));
            const float body = arc_length(fibre);
            // Held to the head: the scalp part (French feed included) is woven tight.
            float held = 0;
            if (on_head > join) {
                std::size_t upto = fibre.size() - (n - on_head);
                held = arc_length(std::span<const Vec3>(fibre).subspan(0, std::min(upto + 1, fibre.size())));
            } else if (join > 0) {
                held = body - arc_length(std::span<const Vec3>(fibre).subspan(fibre.size() - (n - join)));
            }
            if (tail > 0 && tail_samples > 1) {
                // Past the band the bundles open: each fibre leaves along the spine end, fanning out
                // from the band centre and hanging.
                const Vec3 band = g.spine.back();
                const Vec3 last = fibre.back();
                const Vec3 dir = g.frames.t.back();
                const Vec3 off = last - band;
                const float my_tail = tail * (0.8f + 0.2f * hash01(spec.seed, id + 29));
                const std::vector<Vec3> axis = hanging(band, dir, my_tail, 0.5f, head, tail_samples, 0.0f);
                for (std::size_t m = 1; m < axis.size(); ++m) {
                    const float t = static_cast<float>(m) / static_cast<float>(axis.size() - 1);
                    const float spread = 0.55f + (std::max(spec.tail_spread, 0.0f) - 0.55f) * std::pow(t, 0.7f);
                    fibre.push_back(outside(axis[m] + off * spread, head));
                }
            }
            const float total = arc_length(fibre);
            out.add(fibre, normal, lock_width, total > 0 ? held / total : 0.0f, lead);
        }
    }
    return out;
}

CurveBuffer gather(const GatherSpec& spec) {
    CurveBuffer out;
    const HeadFrame& head = spec.head;
    if (spec.roots.empty() || !(head.head.radius > 0)) return out;
    const Vec3 c = head.head.centre;
    const float rc = head.head.radius + head.clearance;
    const Vec3 tn = unit(spec.tie - c, head.up);
    const float tie_r = std::max(spec.tie_radius, 1e-4f);
    const Vec3 band = c + tn * (rc + tie_r);
    const Vec3 d0 = unit(spec.tail_direction, unit(head.up) * -1.0f);
    const Vec3 e1 = perpendicular(d0, head.up), e2 = math::cross(d0, e1);
    float far = 1e-4f;
    for (const Vec3 r : spec.roots) far = std::max(far, math::length(r - band));
    const std::uint32_t samples = std::clamp<std::uint32_t>(spec.samples, 8, 512);

    // Bun axis and frame: the coil lies on the head round the band.
    const Vec3 b1 = perpendicular(tn, head.forward), b2 = math::cross(tn, b1);
    // Braided tail: one plait whose bundles take the hair by sector.
    BraidGeometry plait;
    std::vector<Vec3> tail_axis;
    if (spec.tail != Gather::Bun) tail_axis = hanging(band, d0, std::max(spec.tail_length, 0.01f), spec.hang, head, samples, tie_r);
    if (spec.tail == Gather::Braid) {
        BraidSpec bs;
        bs.spine = tail_axis;
        bs.out = unit(band - c, head.up);
        bs.width = tie_r * 0.8f;
        bs.strand_radius = tie_r * 0.58f;
        bs.pitch = std::max(tie_r * 3.6f, 0.01f);
        bs.end_width = 0.55f;
        bs.head = head;
        const auto per = sample_count(arc_length(tail_axis) / bs.pitch * 10.0f) + 1;
        plait = build_braid(bs, per);
    }
    std::uint32_t lead = kNoLeader;
    if (spec.tail != Gather::Bun && (spec.bundle || spec.tail == Gather::Braid)) {
        // The core: from the scalp under the band, through the band and down the tail, held to the band.
        std::vector<Vec3> core{onto(c + tn * head.head.radius, head, 0.0f), c + tn * (rc + tie_r * 0.5f)};
        core.insert(core.end(), tail_axis.begin(), tail_axis.end());
        const float total = arc_length(core);
        lead = out.add(core, tn, 0.0f, total > 0 ? arc_length(std::span<const Vec3>(core).subspan(0, 3)) / total : 0.0f);
    }
    std::vector<Vec3> fibre;
    for (std::size_t i = 0; i < spec.roots.size(); ++i) {
        const auto id = static_cast<std::uint32_t>(i);
        const Vec3 root = spec.roots[i];
        const Vec3 rn = i < spec.normals.size() && math::length(spec.normals[i]) > 0 ? unit(spec.normals[i]) : unit(root - c, head.up);
        // Where the root's hair enters the band: its bearing from the band on the disc, nearer
        // roots toward the middle, so gathered hair does not cross itself.
        Vec3 v = root - band;
        v = v - d0 * math::dot(v, d0);
        const float bearing = std::atan2(math::dot(v, e2), math::dot(v, e1)) + (hash01(spec.seed, id) - 0.5f) * 0.25f;
        const float rho = std::sqrt(std::clamp(math::length(root - band) / far, 0.0f, 1.0f)) * (0.9f + 0.1f * hash01(spec.seed, id + 3));
        const Vec3 disc = e1 * std::cos(bearing) + e2 * std::sin(bearing);
        const Vec3 entry = band + disc * (tie_r * rho);
        fibre.clear();
        // Root to band: a blend of the straight pull and a path that hugs the head.
        const Vec3 en = unit(entry - c, head.up);
        const float er = math::length(entry - c);
        const float span = math::length(entry - root) + 1e-4f;
        const auto m = static_cast<std::uint32_t>(std::clamp(span / 0.006f, 4.0f, static_cast<float>(samples)));
        const Vec3 rdir = unit(root - c, head.up);
        const float deficit = std::min(math::length(root - c) - rc, 0.0f);
        for (std::uint32_t k = 0; k < m; ++k) {
            const float t = static_cast<float>(k) / static_cast<float>(m);
            const Vec3 straight = math::lerp(root, entry, t);
            const Vec3 hug = c + slerp_dir(rdir, en, t, head.up) * (math::length(root - c) + (er - math::length(root - c)) * t * t);
            Vec3 p = math::lerp(straight, hug, std::clamp(spec.sweep, 0.0f, 1.0f));
            p = k == 0 ? root : outside(p + rn * (head.clearance * std::min(t * 6.0f, 1.0f)), head, deficit * (1.0f - smooth(t / 0.35f)));
            fibre.push_back(p);
        }
        fibre.push_back(entry);
        const float held = arc_length(fibre);
        if (spec.tail == Gather::Bun) {
            // The tail twisted into a rope and coiled round the band, outward, then tucked under.
            const float rope = tie_r;
            const float turns = std::max(spec.bun_turns, 0.25f);
            const float outer = std::max(spec.bun_radius - rope, rope * 1.2f);
            const auto coil = static_cast<std::uint32_t>(std::clamp(turns * 24.0f, 12.0f, 256.0f));
            const float a0 = bearing;
            for (std::uint32_t k = 1; k <= coil; ++k) {
                const float t = static_cast<float>(k) / static_cast<float>(coil);
                const float psi = a0 + kTau * turns * t;
                const float tuck = smooth((t - 0.88f) / 0.12f);
                const float rad = rope * 0.6f + (outer - rope * 0.6f) * std::sqrt(t) * (1.0f - 0.45f * tuck);
                const Vec3 radial = b1 * std::cos(psi) + b2 * std::sin(psi);
                const Vec3 centre = c + tn * (rc + rope * (1.15f - 0.9f * tuck)) + radial * rad;
                // The fibre's place in the rope's cross-section, turning as the rope is twisted.
                const float alpha = bearing + kTau * turns * 1.5f * t;
                const Vec3 fp = centre + (radial * std::cos(alpha) + tn * std::sin(alpha)) * (rope * rho * 0.9f);
                fibre.push_back(outside(k * 6 < coil ? math::lerp(entry, fp, smooth(static_cast<float>(k * 6) / static_cast<float>(coil))) : fp, head));
            }
            out.add(fibre, rn, spec.tie_width, 1.0f);
            continue;
        }
        const float lenv = 0.82f + 0.18f * hash01(spec.seed, id + 7);
        const std::size_t keep = std::max<std::size_t>(2, static_cast<std::size_t>(std::ceil(static_cast<float>(tail_axis.size() - 1) * lenv)) + 1);
        const Frames tf = transport(tail_axis, e1);
        const float on_e1 = math::dot(disc, tf.n[0]), on_e2 = math::dot(disc, tf.b[0]);
        // Braided tail: this hair's bundle and place in it.
        const std::uint32_t bundle = plait.count ? std::min<std::uint32_t>(static_cast<std::uint32_t>(
                                                                                (bearing / kTau + 1.0f + 0.083f) * static_cast<float>(plait.count)) %
                                                                                plait.count,
                                                                            plait.count - 1)
                                                 : 0;
        for (std::size_t k = 1; k < std::min(keep, tail_axis.size()); ++k) {
            const float t = tf.s[k] / std::max(tf.s.back(), 1e-6f);
            const float spread = 1.0f + (std::max(spec.tail_spread, 0.0f) - 1.0f) * std::pow(t, 0.8f);
            float rr = tie_r * rho * spread;
            if (spec.wave > 0) rr *= 1.0f + spec.wave * std::sin(kTau * tf.s[k] / std::max(spec.wave_pitch, 0.005f) + bearing * 3.0f);
            Vec3 p = tail_axis[k] + (tf.n[k] * on_e1 + tf.b[k] * on_e2) * rr;
            if (plait.count && k < plait.spine.size()) {
                const Frames& sf = plait.strand_frames[bundle];
                const std::size_t pk = std::min(k, plait.spine.size() - 1);
                const float a = bearing * 3.0f + kTau * 0.5f * sf.s[pk] / std::max(tie_r * 3.6f, 0.01f);
                const Vec3 bp = plait.strands[bundle][pk] + (sf.n[pk] * std::cos(a) + sf.b[pk] * std::sin(a)) * (plait.radius[pk] * rho * 0.9f);
                p = math::lerp(p, bp, smooth(tf.s[k] / std::max(tie_r * 2.5f, 0.006f)));
            }
            fibre.push_back(outside(p, head));
        }
        const float total = arc_length(fibre);
        out.add(fibre, rn, spec.tie_width, total > 0 ? held / total : 0.0f, lead);
    }
    return out;
}

CurveBuffer locs(const LocSpec& spec) {
    CurveBuffer out;
    const HeadFrame& head = spec.head;
    if (spec.roots.empty()) return out;
    const std::uint32_t samples = std::clamp<std::uint32_t>(spec.samples, 8, 512);
    const std::uint32_t fibres = std::clamp<std::uint32_t>(spec.fibres, 1, 64);
    const float rope = std::max(spec.rope_radius, 1e-4f);
    const float lock_width = 2.0f * rope / std::sqrt(static_cast<float>(fibres));
    std::vector<Vec3> fibre;
    for (std::size_t i = 0; i < spec.roots.size(); ++i) {
        const auto id = static_cast<std::uint32_t>(i);
        const Vec3 root = spec.roots[i];
        const Vec3 rn = i < spec.normals.size() && math::length(spec.normals[i]) > 0 ? unit(spec.normals[i])
                                                                                      : unit(root - head.head.centre, head.up);
        const float len = std::max(spec.length * (1.0f - std::clamp(spec.length_variation, 0.0f, 0.9f) * hash01(spec.seed, id)), 0.005f);
        const Vec3 down = unit(head.up) * -1.0f;
        const Vec3 dir = unit(math::lerp(down, rn, std::clamp(spec.lift, 0.0f, 1.0f) * 0.7f + 0.3f), rn);
        const float deficit = std::min(math::length(root - head.head.centre) - head.head.radius - head.clearance, 0.0f);
        const bool given = i < spec.cores.size() && spec.cores[i].size() >= 2;
        std::vector<Vec3> core = given ? resample_curve(spec.cores[i], samples) : hanging(root, dir, len, spec.hang, head, samples, rope, deficit);
        if (given) core[0] = root;
        const Frames f = transport(core, head.forward);
        const std::uint32_t lead = spec.bundle ? out.add(core, rn, 0.0f, 0.0f) : kNoLeader;
        for (std::uint32_t k = 0; k < fibres; ++k) {
            const float rho = 0.45f + 0.55f * std::sqrt((static_cast<float>(k) + 0.5f) / static_cast<float>(fibres));
            const float phi = static_cast<float>(k) * kGolden + hash01(spec.seed, id * 31 + k) * kTau;
            fibre.clear();
            for (std::size_t j = 0; j < core.size(); ++j) {
                const float t = f.s[j] / std::max(f.s.back(), 1e-6f);
                // Thin where it leaves the scalp, full along the rope, rounded at the tip.
                const float shape = std::min({0.35f + 0.65f * smooth(t / 0.08f), 1.0f, 0.4f + 0.6f * smooth((1.0f - t) / 0.06f)});
                const float a = phi + kTau * f.s[j] / std::max(spec.coil_pitch, 0.002f);
                const float wob = 1.0f + spec.frizz * (hash01(spec.seed, id * 977 + k * 61 + static_cast<std::uint32_t>(j)) - 0.5f) * 2.0f;
                const float rr = rope * rho * shape * wob;
                fibre.push_back(j == 0 ? root
                                       : outside(core[j] + (f.n[j] * std::cos(a) + f.b[j] * std::sin(a)) * rr, head,
                                                 deficit * (1.0f - smooth(t / 0.25f))));
            }
            out.add(fibre, rn, lock_width, 0.0f, lead);
        }
    }
    return out;
}

Result<Layer> structure_layer(const Surface& surface, const CurveBuffer& curves, Style style, std::uint32_t seed, std::string name) {
    style.clump = 0;
    style.curl_radius = 0;
    style.curl_frequency = 0;
    style.frizz = 0;
    return layer_from_curves(surface, curves.view(), style, seed, std::move(name));
}

} // namespace gamut::groom
