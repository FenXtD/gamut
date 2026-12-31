// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/simulation.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/rods.hpp"

#include "gamut/core/jobs.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace gamut::groom {
namespace {

using math::Quat;
using math::Vec3;

Vec3 place(const Attachment& at, Vec3 p) noexcept { return at.position + at.rotation.rotate(p * at.scale); }

float len(Vec3 v) noexcept { return std::sqrt(math::dot(v, v)); }

// Shortest rotation taking unit `a` to unit `b`.
Quat between(Vec3 a, Vec3 b) noexcept {
    const float d = math::dot(a, b);
    if (d > 0.999999f) return {};
    if (d < -0.999999f) {
        Vec3 axis = math::cross(Vec3{1, 0, 0}, a);
        if (math::dot(axis, axis) < 1e-6f) axis = math::cross(Vec3{0, 1, 0}, a);
        return Quat::axis_angle(axis, 3.14159265f);
    }
    const Vec3 c = math::cross(a, b);
    return math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

// between(a, b).rotate(v) without building the quaternion (Rodrigues, with k = a x b, |k| = sin):
// v cos + k x v + k (k . v) / (1 + cos).
Vec3 rotate_between(Vec3 a, Vec3 b, Vec3 v) noexcept {
    const float d = math::dot(a, b);
    if (d > 0.999999f) return v;
    if (d < -0.999999f) return between(a, b).rotate(v);
    const Vec3 k = math::cross(a, b);
    return v * d + math::cross(k, v) + k * (math::dot(k, v) / (1.0f + d));
}

Vec3 unit(Vec3 v) noexcept {
    const float l = len(v);
    return l > 1e-12f ? v * (1.0f / l) : Vec3{0, 1, 0};
}

Attachment blend(const Attachment& a, const Attachment& b, float t) noexcept {
    return {a.position + (b.position - a.position) * t, math::slerp(a.rotation, b.rotation, t), a.scale + (b.scale - a.scale) * t};
}

// Bound on how fast the trilinear interpolant of a distance field changes per unit moved: each
// partial derivative interpolates finite differences of at most 1, so |grad| <= sqrt(3).
constexpr float kFieldLipschitz = 1.7321f;

// A distance field placed in the world for one substep: world = position + rotation * (local * scale).
struct FieldRef {
    const DistanceField* field{nullptr};
    Vec3 position;
    math::Quat rotation, inverse;
    float scale{1}, inv_scale{1};
    // Box of the field in its own space, grown by the largest margin a caller uses (local units).
    Vec3 lo, hi;

    [[nodiscard]] Vec3 local(Vec3 p) const noexcept { return inverse.rotate(p - position) * inv_scale; }
    // Whether `p` (world) is inside the field's box grown by its margin: outside it cannot be
    // within the margin of the surface.
    [[nodiscard]] bool covers(Vec3 l) const noexcept {
        return l.x >= lo.x && l.y >= lo.y && l.z >= lo.z && l.x <= hi.x && l.y <= hi.y && l.z <= hi.z;
    }
};

FieldRef place_field(const DistanceField* f, const Attachment& at, float margin) noexcept {
    FieldRef r;
    if (!f || f->empty()) return r;
    r.field = f;
    r.position = at.position;
    r.rotation = math::normalize(at.rotation);
    r.inverse = r.rotation.conjugate();
    r.scale = at.scale > 1e-6f ? at.scale : 1.0f;
    r.inv_scale = 1.0f / r.scale;
    const Vec3 grow{margin * r.inv_scale + 1e-6f};
    r.lo = f->lo() - grow, r.hi = f->hi() + grow;
    return r;
}

// Pushes `p` out of the field to `margin` above its surface; returns the push.
Vec3 collide_field(Vec3& p, float margin, const FieldRef& f) noexcept {
    if (!f.field) return {};
    const Vec3 l = f.local(p);
    if (!f.covers(l)) return {};
    Vec3 g;
    const float d = f.field->sample(l, &g) * f.scale;
    if (d >= margin) return {};
    const float gl = math::length(g);
    if (!(gl > 1e-12f)) return {};
    const Vec3 push = f.rotation.rotate(g * (1.0f / gl)) * (margin - d);
    p = p + push;
    return push;
}

// Pushes `p` out of the colliders; returns the push (zero when free).
Vec3 collide(Vec3& p, float margin, std::span<const Sphere> spheres, std::span<const Capsule> capsules,
             const FieldRef& field = {}) noexcept {
    Vec3 push = collide_field(p, margin, field);
    for (const Sphere& s : spheres) {
        const Vec3 d = p - s.centre;
        const float r = s.radius + margin, l2 = math::dot(d, d);
        if (l2 < r * r) {
            const float l = std::sqrt(l2);
            const Vec3 n = l > 1e-9f ? d * (1.0f / l) : Vec3{0, 1, 0};
            const Vec3 q = s.centre + n * r;
            push = push + (q - p);
            p = q;
        }
    }
    for (const Capsule& c : capsules) {
        const Vec3 ab = c.b - c.a;
        const float ab2 = math::dot(ab, ab);
        const float t = ab2 > 0 ? std::clamp(math::dot(p - c.a, ab) / ab2, 0.0f, 1.0f) : 0.0f;
        const Vec3 k = c.a + ab * t, d = p - k;
        const float r = c.radius + margin, l2 = math::dot(d, d);
        if (l2 < r * r) {
            const float l = std::sqrt(l2);
            const Vec3 n = l > 1e-9f ? d * (1.0f / l) : Vec3{0, 1, 0};
            const Vec3 q = k + n * r;
            push = push + (q - p);
            p = q;
        }
    }
    return push;
}

// Row kernels of the batched substep: one point index j across kLanes guides, structure of arrays.
// Every pointer is one row (or a lane array) and rows never overlap, so they are restrict: without
// it the compiler must assume a store to the current row can change the parent row and does not
// vectorise. Blends by a 0/1 mask instead of selects keep the bodies branch-free; they are exact
// for finite values, so the results match the scalar one-guide loop bit for bit.
constexpr std::size_t kLanes = 8;
#define GAMUT_R __restrict

// Global pull toward the attached rest pose, then the rest segment turned by the rotation taking
// the parent's rest direction to its current one (between(), as Rodrigues). Lanes whose parent is
// folded back (d near -1) are flagged for the quaternion fallback.
void shape_row(float* GAMUT_R px, float* GAMUT_R py, float* GAMUT_R pz, const float* GAMUT_R ax, const float* GAMUT_R ay,
               const float* GAMUT_R az, const float* GAMUT_R sx, const float* GAMUT_R sy, const float* GAMUT_R sz,
               const float* GAMUT_R prx, const float* GAMUT_R pry, const float* GAMUT_R prz, const float* GAMUT_R pnx,
               const float* GAMUT_R pny, const float* GAMUT_R pnz, float gj, float* GAMUT_R rx, float* GAMUT_R ry,
               float* GAMUT_R rz, float* GAMUT_R cos_out) noexcept {
    for (std::size_t l = 0; l < kLanes; ++l) {
        px[l] = px[l] + (ax[l] - px[l]) * gj, py[l] = py[l] + (ay[l] - py[l]) * gj, pz[l] = pz[l] + (az[l] - pz[l]) * gj;
        // As between(): identity for nearly equal directions, applied by zeroing the axis and
        // setting d to 1 (the formula then returns v exactly). The 0/1 mask is a clamp rather than
        // a comparison, which would stop the loop vectorising; for finite d it equals d > 0.999999
        // (the smallest step above that is 6e-8, times 1e30 saturates).
        const float d0 = prx[l] * pnx[l] + pry[l] * pny[l] + prz[l] * pnz[l];
        const float same = std::min(std::max((d0 - 0.999999f) * 1e30f, 0.0f), 1.0f), turn = 1.0f - same;
        const float d = d0 * turn + same;
        const float kx = (pry[l] * pnz[l] - prz[l] * pny[l]) * turn, ky = (prz[l] * pnx[l] - prx[l] * pnz[l]) * turn,
                    kz = (prx[l] * pny[l] - pry[l] * pnx[l]) * turn;
        const float vx = sx[l], vy = sy[l], vz = sz[l];
        const float kv = (kx * vx + ky * vy + kz * vz) / std::max(1.0f + d, 1e-6f);
        rx[l] = vx * d + (ky * vz - kz * vy) + kx * kv;
        ry[l] = vy * d + (kz * vx - kx * vz) + ky * kv;
        rz[l] = vz * d + (kx * vy - ky * vx) + kz * kv;
        cos_out[l] = d0; // the caller redoes lanes folded back (d0 near -1) with the quaternion
    }
}

// Local pull toward parent + turned rest segment; then the next parent directions: rest (pr) and
// current (pn, unit() with its +y fallback for a zero segment).
void bend_row(float* GAMUT_R px, float* GAMUT_R py, float* GAMUT_R pz, const float* GAMUT_R qx, const float* GAMUT_R qy,
              const float* GAMUT_R qz, const float* GAMUT_R rx, const float* GAMUT_R ry, const float* GAMUT_R rz, float lj,
              const float* GAMUT_R dx, const float* GAMUT_R dy, const float* GAMUT_R dz, float* GAMUT_R prx, float* GAMUT_R pry,
              float* GAMUT_R prz, float* GAMUT_R pnx, float* GAMUT_R pny, float* GAMUT_R pnz) noexcept {
    for (std::size_t l = 0; l < kLanes; ++l) {
        px[l] += (qx[l] + rx[l] - px[l]) * lj;
        py[l] += (qy[l] + ry[l] - py[l]) * lj;
        pz[l] += (qz[l] + rz[l] - pz[l]) * lj;
        prx[l] = dx[l], pry[l] = dy[l], prz[l] = dz[l];
        const float ex = px[l] - qx[l], ey = py[l] - qy[l], ez = pz[l] - qz[l];
        const float el = std::sqrt(ex * ex + ey * ey + ez * ez);
        const float ei = 1.0f / std::max(el, 1e-12f);
        const float ok = static_cast<float>(el > 1e-12f);
        pnx[l] = ok * (ex * ei), pny[l] = ok * (ey * ei) + (1.0f - ok), pnz[l] = ok * (ez * ei);
    }
}

// Follow-the-leader: parent + unit(p - parent) * seg, rounded exactly as that expression. Keeps the
// point before the fix (b) and adds the fix to f, the substep's total for the DFTL correction.
void length_row(float* GAMUT_R px, float* GAMUT_R py, float* GAMUT_R pz, const float* GAMUT_R qx, const float* GAMUT_R qy,
                const float* GAMUT_R qz, const float* GAMUT_R seg, float* GAMUT_R bx, float* GAMUT_R by, float* GAMUT_R bz,
                float* GAMUT_R fx, float* GAMUT_R fy, float* GAMUT_R fz) noexcept {
    for (std::size_t l = 0; l < kLanes; ++l) {
        bx[l] = px[l], by[l] = py[l], bz[l] = pz[l];
        const float ex = bx[l] - qx[l], ey = by[l] - qy[l], ez = bz[l] - qz[l];
        const float el = std::sqrt(ex * ex + ey * ey + ez * ez);
        const float ei = 1.0f / std::max(el, 1e-12f);
        const float ok = static_cast<float>(el > 1e-12f);
        const float ux = ok * (ex * ei), uy = ok * (ey * ei) + (1.0f - ok), uz = ok * (ez * ei);
        const float x = qx[l] + ux * seg[l], y = qy[l] + uy * seg[l], z = qz[l] + uz * seg[l];
        px[l] = x, py[l] = y, pz[l] = z;
        fx[l] += x - bx[l], fy[l] += y - by[l], fz[l] += z - bz[l];
    }
}

// Lanes inside the sphere (radius r, squared r2).
void sphere_row(const float* GAMUT_R px, const float* GAMUT_R py, const float* GAMUT_R pz, Vec3 c, float r2,
                std::int32_t* GAMUT_R hit) noexcept {
    for (std::size_t l = 0; l < kLanes; ++l) {
        const float ex = px[l] - c.x, ey = py[l] - c.y, ez = pz[l] - c.z;
        hit[l] |= static_cast<std::int32_t>(ex * ex + ey * ey + ez * ez < r2);
    }
}

// Verlet with damping, wind drag (w = wind * h per lane) and the speed limit.
void integrate_row(float* GAMUT_R px, float* GAMUT_R py, float* GAMUT_R pz, float* GAMUT_R qx, float* GAMUT_R qy,
                   float* GAMUT_R qz, const float* GAMUT_R wx, const float* GAMUT_R wy, const float* GAMUT_R wz, float keep,
                   float drag, float vmax, Vec3 gh2) noexcept {
    for (std::size_t l = 0; l < kLanes; ++l) {
        float vx = (px[l] - qx[l]) * keep, vy = (py[l] - qy[l]) * keep, vz = (pz[l] - qz[l]) * keep;
        vx += (wx[l] - vx) * drag, vy += (wy[l] - vy) * drag, vz += (wz[l] - vz) * drag;
        const float sp = std::sqrt(vx * vx + vy * vy + vz * vz);
        const float lim = vmax / std::max(sp, vmax);
        vx *= lim, vy *= lim, vz *= lim;
        qx[l] = px[l], qy[l] = py[l], qz[l] = pz[l];
        px[l] = px[l] + vx + gh2.x, py[l] = py[l] + vy + gh2.y, pz[l] = pz[l] + vz + gh2.z;
    }
}

#undef GAMUT_R

// Eddy modes (ADR-1126): directions on a golden spiral, wavelengths falling by 1.7 per mode,
// amplitudes as the Kolmogorov velocity scaling (lambda^(1/3)), normalised to unit RMS.
constexpr int kEddyModes = 5; // smallest about an eighth of the scale: hair-sized detail, no noise
struct EddyMode {
    Vec3 n, v; // unit wave direction, unit velocity direction (perpendicular: divergence-free)
    float k, a, phase; // wavenumber per scale unit, amplitude, phase
};
struct EddyModes {
    EddyMode m[kEddyModes];
    EddyModes() {
        float norm = 0;
        for (int i = 0; i < kEddyModes; ++i) {
            const float z = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / kEddyModes;
            const float r = std::sqrt(std::max(0.0f, 1.0f - z * z)), ph = 2.39996323f * static_cast<float>(i);
            const Vec3 n{r * std::cos(ph), z, r * std::sin(ph)};
            const Vec3 a = std::abs(n.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
            const Vec3 e1 = math::normalize(math::cross(n, a)), e2 = math::cross(n, e1);
            const float tw = 1.3f + 2.1f * static_cast<float>(i);
            const float lambda = std::pow(1.0f / 1.7f, static_cast<float>(i));
            m[i] = {n, e1 * std::cos(tw) + e2 * std::sin(tw), 6.2831853f / lambda, std::cbrt(lambda), 0.7f + 1.9f * static_cast<float>(i)};
            norm += 0.5f * m[i].a * m[i].a;
        }
        const float inv = 1.0f / std::sqrt(norm);
        for (EddyMode& e : m) e.a *= inv;
    }
};
const EddyModes& eddy_modes() {
    static const EddyModes modes;
    return modes;
}

// Whether `p` is inside any collider (margin 0): collide() would push it.
bool near_collider(Vec3 p, std::span<const Sphere> spheres, std::span<const Capsule> capsules, const FieldRef& field) noexcept {
    if (field.field) {
        const Vec3 l = field.local(p);
        if (field.covers(l) && field.field->sample(l) < 0) return true;
    }
    for (const Sphere& s : spheres) {
        const Vec3 d = p - s.centre;
        if (math::dot(d, d) < s.radius * s.radius) return true;
    }
    for (const Capsule& c : capsules) {
        const Vec3 ab = c.b - c.a;
        const float ab2 = math::dot(ab, ab);
        const float t = ab2 > 0 ? std::clamp(math::dot(p - c.a, ab) / ab2, 0.0f, 1.0f) : 0.0f;
        const Vec3 d = p - (c.a + ab * t);
        if (math::dot(d, d) < c.radius * c.radius) return true;
    }
    return false;
}

} // namespace

namespace {
// `n` (perpendicular to unit a) turned by the smallest rotation taking a to unit b: the parallel
// transport of a frame along a polyline (ADR-1117).
Vec3 transport_normal(Vec3 a, Vec3 b, Vec3 n) noexcept {
    const float c = math::dot(a, b);
    Vec3 r = n;
    if (c > -0.9999f) {
        const Vec3 k = math::cross(a, b);
        r = n * c + math::cross(k, n) + k * (math::dot(k, n) / (1.0f + c));
    }
    r = r - b * math::dot(r, b);
    const float l = len(r);
    if (l > 1e-8f) return r / l;
    const Vec3 p = std::abs(b.y) < 0.9f ? math::cross(b, Vec3{0, 1, 0}) : math::cross(b, Vec3{1, 0, 0});
    return unit(p);
}
} // namespace

void GuideSim::ride(std::vector<Vec3>& pts) {
    if (followers_.empty() || pts.size() != rest_.size()) return;
    frame_t_.resize(per_ - 1), frame_n_.resize(per_ - 1);
    std::uint32_t framed = kNoLeader;
    for (const std::uint32_t g : followers_) {
        const std::uint32_t l = leader_[g];
        const Vec3* lp = pts.data() + std::size_t(l) * per_;
        const Attachment& at = to_of(l);
        if (framed != l) { // followers of one leader are usually consecutive: frame it once
            Vec3 n = at.rotation.rotate(lead_n0_[l]);
            for (std::uint32_t i = 0; i + 1 < per_; ++i) {
                const Vec3 t = unit(lp[i + 1] - lp[i]);
                n = i == 0 ? transport_normal(t, t, n) : transport_normal(frame_t_[i - 1], t, n);
                frame_t_[i] = t, frame_n_[i] = n;
            }
            framed = l;
        }
        const float sc = to_of(g).scale;
        for (std::uint32_t j = tie_[g] + 1; j < per_; ++j) {
            const Ride& r = ride_[std::size_t(g) * per_ + j];
            const Vec3 t = frame_t_[r.seg], n = frame_n_[r.seg], b = math::cross(t, n);
            pts[std::size_t(g) * per_ + j] = lp[r.seg] + (lp[r.seg + 1] - lp[r.seg]) * r.t + (n * r.off.x + b * r.off.y + t * r.off.z) * sc;
        }
    }
}

RodHolder::RodHolder() = default;
RodHolder::~RodHolder() = default;
RodHolder::RodHolder(RodHolder&&) noexcept = default;
RodHolder& RodHolder::operator=(RodHolder&&) noexcept = default;
RodHolder::RodHolder(const RodHolder& o) : p(o.p ? std::make_unique<RodSim>(*o.p) : nullptr) {}
RodHolder& RodHolder::operator=(const RodHolder& o) {
    if (this != &o) p = o.p ? std::make_unique<RodSim>(*o.p) : nullptr;
    return *this;
}

void GuideSim::reset(const Layer& layer, const Attachment& at) { reset(layer, std::span<const Attachment>(&at, 1)); }

void GuideSim::reset(const Layer& layer, std::span<const Attachment> roots) {
    guides_ = static_cast<std::uint32_t>(layer.guides.size());
    per_ = guides_ ? static_cast<std::uint32_t>(layer.guides[0].points.size()) : 0;
    rest_rho_.clear(); // volume: measured again on the new rest pose
    self_last_.clear();
    push_.clear(), want_.clear();
    rest_.clear();
    rest_.reserve(std::size_t(guides_) * per_);
    for (const Guide& g : layer.guides) {
        for (std::uint32_t j = 0; j < per_; ++j) rest_.push_back(j < g.points.size() ? g.points[j] : g.points.back());
    }
    rest_len_.assign(rest_.size(), 0.0f);
    phase_.assign(guides_, 0.0f);
    tie_.assign(guides_, 0u);
    max_tie_ = 0;
    for (std::uint32_t g = 0; g < guides_; ++g) {
        tie_[g] = per_ ? std::min(layer.guides[g].tie, per_ - 1) : 0u;
        max_tie_ = std::max(max_tie_, tie_[g]);
        phase_[g] = static_cast<float>((g * 2654435761u) >> 8) * (6.2831853f / 16777216.0f);
        for (std::uint32_t j = 1; j < per_; ++j)
            rest_len_[g * per_ + j] = len(rest_[g * per_ + j] - rest_[g * per_ + j - 1]);
    }
    sim_tie_ = tie_;
    normal_.assign(guides_, Vec3{0, 1, 0});
    for (std::uint32_t g = 0; g < guides_; ++g) normal_[g] = layer.guides[g].normal;
    rod_width_ = layer.style.root_width;
    rod_tip_ = layer.style.root_width > 0 ? std::clamp(layer.style.tip_width / layer.style.root_width, 0.05f, 1.0f) : 1.0f;
    rods_.p.reset();
    rod_clock_ = 0;
    rod_self_clock_ = 0;
    rods_live_ = false;
    leader_.assign(guides_, kNoLeader);
    followers_.clear();
    ride_.clear();
    lead_n0_.clear();
    if (per_ >= 2)
        for (std::uint32_t g = 0; g < guides_; ++g) {
            const std::uint32_t l = layer.guides[g].leader;
            if (l < guides_ && l != g && layer.guides[l].leader == kNoLeader) leader_[g] = l, followers_.push_back(g);
        }
    if (!followers_.empty()) {
        // Rest frames of every leader, and each follower point's segment, parameter and offset.
        ride_.assign(rest_.size(), Ride{});
        lead_n0_.assign(guides_, Vec3{});
        std::vector<Vec3> ft(per_ - 1), fn(per_ - 1);
        std::vector<std::uint8_t> framed(guides_, 0);
        for (const std::uint32_t g : followers_) {
            const std::uint32_t l = leader_[g];
            const Vec3* lp = rest_.data() + std::size_t(l) * per_;
            if (!framed[l]) {
                const Vec3 t0 = unit(lp[1] - lp[0]);
                Vec3 n0 = layer.guides[l].normal - t0 * math::dot(layer.guides[l].normal, t0);
                if (len(n0) < 1e-6f) n0 = std::abs(t0.y) < 0.9f ? math::cross(t0, Vec3{0, 1, 0}) : math::cross(t0, Vec3{1, 0, 0});
                lead_n0_[l] = unit(n0);
                framed[l] = 1;
            }
            Vec3 n = lead_n0_[l];
            for (std::uint32_t i = 0; i + 1 < per_; ++i) {
                const Vec3 t = unit(lp[i + 1] - lp[i]);
                if (i > 0) n = transport_normal(ft[i - 1], t, n);
                ft[i] = t, fn[i] = n;
            }
            for (std::uint32_t j = 0; j < per_; ++j) {
                const Vec3 p = rest_[std::size_t(g) * per_ + j];
                float best = 1e30f;
                Ride r;
                for (std::uint32_t i = 0; i + 1 < per_; ++i) {
                    const Vec3 ab = lp[i + 1] - lp[i];
                    const float tt = std::clamp(math::dot(p - lp[i], ab) / std::max(math::dot(ab, ab), 1e-20f), 0.0f, 1.0f);
                    const Vec3 d = p - (lp[i] + ab * tt);
                    const float d2 = math::dot(d, d);
                    if (d2 < best) {
                        best = d2;
                        const Vec3 b = math::cross(ft[i], fn[i]);
                        r = {i, tt, {math::dot(d, fn[i]), math::dot(d, b), math::dot(d, ft[i])}};
                    }
                }
                ride_[std::size_t(g) * per_ + j] = r;
            }
            sim_tie_[g] = per_ - 1;
        }
        max_tie_ = per_ - 1;
    }
    fix_.assign(rest_.size(), Vec3{});
    shape_ = rest_;
    clear_animation(); // the layout may have changed (ADR-1916)
    time_ = 0;
    substeps_run_ = 0;
    snap(roots);
}

void GuideSim::snap(const Attachment& at) { snap(std::span<const Attachment>(&at, 1)); }

void GuideSim::snap(std::span<const Attachment> roots) {
    at_.assign(roots.begin(), roots.end());
    if (at_.empty() || (at_.size() != 1 && at_.size() != guides_)) at_.assign(1, Attachment{});
    from_ = at_;
    pos_.resize(rest_.size());
    for (std::size_t g = 0; g < guides_; ++g)
        for (std::uint32_t j = 0; j < per_; ++j) pos_[g * per_ + j] = place(to_of(g), target_of(g * per_ + j));
    prev_ = pos_;
    has_at_ = true;
    rods_live_ = false;
    field_has_from_ = false;
    fcache_.assign(pos_.size(), FieldCache{});
    stats_ = {};
    stats_.guides = guides_;
    stats_.points = static_cast<std::uint32_t>(pos_.size());
    behind_ = 0;
    out_ = pos_;
}

void GuideSim::publish(float h, float length_damping) {
    // The guides as they are now, `behind_` after the last substep: each point moves on with its
    // substep velocity (without the DFTL bias kept in prev_), then every guide shifts so its root
    // sits exactly on the current attachment.
    out_.resize(pos_.size());
    const float f = h > 0 ? std::clamp(behind_ / h, 0.0f, 1.0f) : 0.0f;
    const float ld = length_damping;
    for (std::size_t g = 0; g < guides_; ++g) {
        const std::size_t b = g * per_;
        for (std::uint32_t j = 0; j < per_; ++j) {
            const std::size_t i = b + j;
            const Vec3 v = j + 1 < per_ && ld > 0 ? pos_[i] - prev_[i] + fix_[i + 1] * ld : pos_[i] - prev_[i];
            out_[i] = pos_[i] + v * f;
        }
        const Vec3 d = place(to_of(g), rest_[b]) - out_[b];
        for (std::uint32_t j = 0; j < per_; ++j) out_[b + j] = out_[b + j] + d;
    }
}

void GuideSim::step(float dt, const Attachment& at, const SimSettings& s, std::span<const Sphere> spheres,
                    std::span<const Capsule> capsules, jobs::JobSystem* jobs) {
    step(dt, std::span<const Attachment>(&at, 1), s, spheres, capsules, jobs);
}

void GuideSim::step(float dt, std::span<const Attachment> roots, const SimSettings& s, std::span<const Sphere> spheres,
                    std::span<const Capsule> capsules, jobs::JobSystem* jobs) {
    if (guides_ == 0) return;
    const bool valid = !roots.empty() && (roots.size() == 1 || roots.size() == guides_);
    // Teleport test on the largest root jump (a per-guide binding moves every root separately).
    float jump = 0;
    if (has_at_ && valid) {
        if (roots.size() == at_.size()) {
            for (std::size_t i = 0; i < roots.size(); ++i) jump = std::max(jump, len(roots[i].position - at_[i].position));
        } else {
            jump = s.teleport_distance * 2.0f; // the attachment layout changed: start again
        }
    }
    // Kinematic ease (ADR-0997): carry each point's offset from the rest pose under the old roots
    // to the new roots (in the root's frame), shrunk by exp(-dt / rest_blend). prev_ keeps the last positions, so the
    // simulation resumes with the motion it had.
    if (s.kinematic && valid && has_at_ && dt > 0 && jump <= s.teleport_distance && s.rest_blend > 0 &&
        roots.size() == at_.size() && pos_.size() == rest_.size()) {
        const float keep = std::exp(-std::min(dt, 1.0f / 15.0f) / s.rest_blend);
        prev_ = pos_;
        for (std::size_t g = 0; g < guides_; ++g) {
            const Attachment& was = to_of(g);
            const Attachment& to = roots[roots.size() == 1 ? 0 : g];
            for (std::uint32_t j = 0; j < per_; ++j) {
                const std::size_t i = g * per_ + j;
                // The offset rides in the root's frame, so a turning head carries it along.
                // With an animation (ADR-1916) the pose eased into is the animated one.
                const Vec3& from_pose = anim_from_.empty() ? rest_[i] : anim_from_[i];
                const Vec3 off = was.rotation.conjugate().rotate(pos_[i] - place(was, from_pose));
                pos_[i] = place(to, target_of(i)) + to.rotation.rotate(off) * (j == 0 ? 0.0f : keep);
            }
        }
        at_.assign(roots.begin(), roots.end());
        from_ = at_;
        rods_live_ = false;
        field_has_from_ = false;
        std::fill(fcache_.begin(), fcache_.end(), FieldCache{});
        stats_.reset = false;
        stats_.max_stretch = stats_.max_penetration = 0;
        behind_ = 0;
        out_ = pos_;
        return;
    }
    if (!valid || !has_at_ || s.kinematic || !(dt > 0) || jump > s.teleport_distance) {
        const bool teleport = has_at_ && valid && !s.kinematic && dt > 0 && jump > s.teleport_distance;
        if (valid) snap(roots);
        self_last_.clear(); // self-collision sides come from the new pose
        stats_.reset = teleport;
        return;
    }
    dt = std::min(dt, 1.0f / 15.0f); // a hitch is simulated as a slower frame, not a huge step
    if (s.solver == Solver::Rods && per_ >= 2) {
        step_rods(dt, roots, s, spheres, capsules, jobs);
        return;
    }
    // Fixed substeps (ADR-1000): position-based dynamics with follow-the-leader lengths moves
    // differently for every substep length, so the guides advance in whole substeps of
    // 1 / (60 x substeps) s whatever the frame rate, and the time left over carries into the next
    // frame; publish() extrapolates the guides over it. The default 2 runs 4 substeps at 30 fps
    // and 5 in every 6 frames at 144 fps, the same 120 a second.
    const float h = 1.0f / (60.0f * static_cast<float>(std::max(s.substeps, 1u)));
    const float behind = std::clamp(behind_, 0.0f, h); // the simulation trails the last frame by this
    const float total = behind + dt;
    const auto n = static_cast<std::uint32_t>(std::max(std::floor(total / h + 1e-3f), 0.0f));
    behind_ = std::max(total - static_cast<float>(n) * h, 0.0f);
    // The pulls are fractions per 1/120 s substep: compounded for the actual substep, so a groom
    // moves the same at any substep count (the half simulation LOD included).
    SimSettings rs = s;
    const auto compound = [](float k, float r) { return 1.0f - std::pow(1.0f - std::clamp(k, 0.0f, 1.0f), r); };
    rs.global_stiffness = compound(s.global_stiffness, h * kReferenceSubstepRate);
    rs.local_stiffness = compound(s.local_stiffness, h * kReferenceSubstepRate);
    const std::uint32_t tick = std::max(s.substeps, 1u); // substeps per 1/60 s
    from_ = at_;
    at_.assign(roots.begin(), roots.end());
    // Pin weights are rates per 1/120 s: compounded once for this substep length (ADR-1916).
    if (anim_pin_ && anim_w_.size() == rest_.size()) {
        if (anim_c_.size() != anim_w_.size() || anim_c_h_ != h || anim_c_dirty_) {
            anim_c_.resize(anim_w_.size());
            const float rate = h * kReferenceSubstepRate;
            for (std::size_t i = 0; i < anim_w_.size(); ++i) {
                const float w = anim_w_[i];
                anim_c_[i] = !(w > 0) ? 0.0f : w >= 1.0f ? 1.0f : 1.0f - std::pow(1.0f - w, rate);
            }
            anim_c_h_ = h, anim_c_dirty_ = false;
        }
    }
    if (!field_has_from_) field_from_ = field_to_;
    if (fcache_.size() != pos_.size() || fcache_field_ != field_) fcache_.assign(pos_.size(), FieldCache{}), fcache_field_ = field_;
    // Substep k ends (k + 1) h - behind after the last frame: that fraction of the frame places
    // the roots; one that starts before the last frame extrapolates its motion backwards.
    const auto alpha_at = [&](std::uint32_t k) { return std::clamp((static_cast<float>(k) * h - behind) / dt, -2.0f, 1.0f); };
    // Hair friction runs on a fixed 1/60 s cadence of simulated time, before every tick-th
    // substep, so it too sees the same states at any frame rate. The substeps between two of
    // those run as one parallel pass over the guides.
    std::uint32_t k0 = 0;
    while (k0 < n) {
        const std::uint64_t global = substeps_run_ + k0;
        if (global % tick == 0) interact(1.0f / 60.0f, rs, jobs);
        const std::uint32_t k1 = std::min<std::uint32_t>(n, k0 + static_cast<std::uint32_t>(tick - global % tick));
        auto run = [&](std::size_t g0, std::size_t g1) {
            for (std::uint32_t k = k0; k < k1; ++k)
                substep(h, alpha_at(k), alpha_at(k + 1), time_ + h * static_cast<float>(k + 1), rs, spheres, capsules, g0, g1);
        };
        if (jobs && guides_ >= 128)
            jobs->parallel_for(0, guides_, 64, run);
        else
            run(0, guides_);
        // Self-collision closes every 1/60 s of simulated time, so the substeps cannot leave the
        // wisps crossed in the pose that is published (ADR-1497).
        if ((substeps_run_ + k1) % tick == 0) collide_guides(rs, jobs);
        k0 = k1;
    }
    time_ += static_cast<float>(n) * h;
    substeps_run_ += n;
    publish(h, rs.length_damping);
    if (!followers_.empty()) ride(pos_), ride(prev_), ride(out_);
    field_from_ = field_to_, field_has_from_ = field_ != nullptr;

    stats_ = {};
    stats_.self_contacts = self_contacts_;
    stats_.self_list_builds = self_rebuilds_;
    stats_.self_overlap = self_overlap_;
    stats_.guides = guides_;
    stats_.points = static_cast<std::uint32_t>(pos_.size());
    const FieldRef field_end = place_field(field_, field_to_, 0.0f);
    for (std::uint32_t g = 0; g < guides_; ++g)
        for (std::uint32_t j = 1; j < per_; ++j) {
            const std::size_t i = std::size_t(g) * per_ + j;
            const float r = rest_len_[i] * to_of(g).scale;
            if (r > 0) stats_.max_stretch = std::max(stats_.max_stretch, std::abs(len(pos_[i] - pos_[i - 1]) / r - 1.0f));
            if (field_end.field) { // the cached bound as in the substep, at margin 0
                const FieldCache& fc = fcache_[i];
                const Vec3 fl = field_end.local(pos_[i]);
                if ((fc.d - kFieldLipschitz * len(fl - fc.at)) * field_end.scale > 0 &&
                    !near_collider(pos_[i], spheres, capsules, FieldRef{}))
                    continue;
            }
            if (!near_collider(pos_[i], spheres, capsules, field_end)) continue;
            Vec3 p = pos_[i];
            const Vec3 push = collide(p, 0.0f, spheres, capsules, field_end);
            stats_.max_penetration = std::max(stats_.max_penetration, len(push));
        }
}

RodSettings GuideSim::rod_settings(const SimSettings& s) const {
    RodSettings r = s.rods;
    r.gravity = s.gravity;
    r.wind = s.wind;
    r.wind_turbulence = s.wind_turbulence, r.wind_eddy = s.wind_eddy, r.wind_eddy_scale = s.wind_eddy_scale;
    r.drag = s.drag;
    r.damping = s.damping;
    r.collision_margin = s.collision_margin;
    r.friction = s.friction;
    r.max_speed = s.max_speed;
    r.teleport_distance = 1e30f; // GuideSim::step has already tested the jump
    if (!(r.thickness > 0)) r.thickness = rod_width_ > 0 ? rod_width_ : 0.08e-3f, r.tip_thickness = rod_tip_;
    return r;
}

void GuideSim::ensure_rods(const SimSettings& s) {
    (void)s;
    if (rods_.p) return;
    // The rods start from this sim's rest pose (groom space), ties included; followers are held
    // whole (sim_tie_) and placed by ride() after each step, as in the guide solver.
    Layer l;
    l.guides.resize(guides_);
    for (std::uint32_t g = 0; g < guides_; ++g) {
        Guide& gd = l.guides[g];
        gd.points.assign(rest_.begin() + std::ptrdiff_t(g) * per_, rest_.begin() + std::ptrdiff_t(g + 1) * per_);
        gd.root = gd.points.front();
        gd.normal = normal_[g];
        gd.tie = sim_tie_[g];
    }
    rods_.p = std::make_unique<RodSim>();
    if (at_.empty())
        rods_.p->reset(l, Attachment{});
    else
        rods_.p->reset(l, at_);
    rods_live_ = false;
}

void GuideSim::step_rods(float dt, std::span<const Attachment> roots, const SimSettings& s, std::span<const Sphere> spheres,
                         std::span<const Capsule> capsules, jobs::JobSystem* jobs) {
    ensure_rods(s);
    RodSim& r = *rods_.p;
    const RodSettings rs = rod_settings(s);
    // Art-directed animation (ADR-1917): the animated pose is the rods' rest shape this frame.
    const bool anim = anim_to_.size() == rest_.size() && anim_from_.size() == rest_.size();
    if (anim) {
        // The rods' own sag-free offsets ride in their Darboux vectors (RodSim::set_pose).
        (void)r.set_pose(anim_to_);
        rods_posed_ = true;
    } else if (rods_posed_) {
        (void)r.set_pose({});
        rods_posed_ = false;
    }
    if (!rods_live_) r.snap(at_), rods_live_ = true; // from the pose the guides were last put in, at rest
    // Hair-hair friction and volume (ADR-1913): the guide solver's grid pass on the rods' state,
    // once per 1/60 s of simulated time as there, handed back as positions and velocities. The
    // mirror holds prev = pos - v h, so pos - prev is the per-substep motion the pass expects.
    if (s.hair_friction > 0 || s.volume > 0) {
        rod_clock_ += dt;
        if (rod_clock_ >= 1.0f / 60.0f - 1e-5f) {
            rod_clock_ = std::fmod(rod_clock_, 1.0f / 60.0f);
            if (rod_clock_ > 1.0f / 60.0f - 1e-5f) rod_clock_ = 0;
            const float hh = 1.0f / (60.0f * float(std::max(rs.substeps, 1u)));
            interact(1.0f / 60.0f, s, jobs);
            thread_local std::vector<Vec3> vel;
            vel.resize(pos_.size());
            for (std::size_t i = 0; i < pos_.size(); ++i) vel[i] = (pos_[i] - prev_[i]) * (1.0f / hh);
            r.set_state(pos_, vel);
        }
    }
    from_ = at_;
    at_.assign(roots.begin(), roots.end());
    r.set_field(field_, field_to_);
    r.step(dt, roots, rs, spheres, capsules, jobs);
    const std::span<const Vec3> p = r.positions(), v = r.velocities();
    const float h = 1.0f / (60.0f * float(std::max(rs.substeps, 1u)));
    pos_.assign(p.begin(), p.end());
    prev_.resize(pos_.size());
    for (std::size_t i = 0; i < pos_.size(); ++i) prev_[i] = pos_[i] - (i < v.size() ? v[i] : Vec3{}) * h;
    // Pins (ADR-1917): once per frame, positions and velocities move toward the animation's by
    // the weight compounded over the frame, and the rods take the result (frames turned with it).
    if (anim && anim_pin_ && anim_w_.size() == pos_.size() && dt > 0) {
        const float rate = dt * kReferenceSubstepRate;
        for (std::uint32_t g = 0; g < guides_; ++g) {
            const Attachment& to = to_of(g);
            const Attachment& was = from_of(g);
            for (std::uint32_t j = std::max(sim_tie_[g] + 1, 1u); j < per_; ++j) {
                const std::size_t i = std::size_t(g) * per_ + j;
                const float w = anim_w_[i];
                if (!(w > 0)) continue;
                const float c = w >= 1.0f ? 1.0f : 1.0f - std::pow(1.0f - w, rate);
                const Vec3 a = place(to, anim_to_[i]), a0 = place(was, anim_from_[i]);
                const Vec3 va = (a - a0) * (1.0f / dt);
                const Vec3 vi = (pos_[i] - prev_[i]) * (1.0f / h);
                pos_[i] = pos_[i] + (a - pos_[i]) * c;
                const Vec3 vn = vi + (va - vi) * c;
                prev_[i] = pos_[i] - vn * h;
            }
        }
        thread_local std::vector<Vec3> vel;
        vel.resize(pos_.size());
        for (std::size_t i = 0; i < pos_.size(); ++i) vel[i] = (pos_[i] - prev_[i]) * (1.0f / h);
        r.set_state(pos_, vel, true);
    }
    // Self-collision (ADR-1915): the guide solver's wisp pass on the rods' mirrored state, once
    // per 1/60 s of simulated time after the substeps, so the published pose has no crossed
    // wisps. The corrected points and velocities go back to the rods, whose frames turn with
    // their pushed segments.
    bool collided = false;
    if (s.self_collision > 0 && s.self_radius > 0) {
        rod_self_clock_ += dt;
        if (rod_self_clock_ >= 1.0f / 60.0f - 1e-5f) {
            rod_self_clock_ = std::fmod(rod_self_clock_, 1.0f / 60.0f);
            if (rod_self_clock_ > 1.0f / 60.0f - 1e-5f) rod_self_clock_ = 0;
            collide_guides(s, jobs);
            thread_local std::vector<Vec3> vel;
            vel.resize(pos_.size());
            for (std::size_t i = 0; i < pos_.size(); ++i) vel[i] = (pos_[i] - prev_[i]) * (1.0f / h);
            r.set_state(pos_, vel, true);
            collided = true;
        }
    } else {
        self_contacts_ = 0, self_overlap_ = 0;
        self_last_.clear();
    }
    out_ = pos_;
    if (!followers_.empty()) ride(pos_), ride(prev_), ride(out_);
    field_from_ = field_to_, field_has_from_ = field_ != nullptr;
    behind_ = 0;
    time_ += dt;
    substeps_run_ += r.stats().substeps;
    stats_ = {};
    stats_.guides = guides_;
    stats_.points = static_cast<std::uint32_t>(pos_.size());
    stats_.max_stretch = r.stats().max_stretch;
    stats_.self_contacts = self_contacts_;
    stats_.self_overlap = self_overlap_;
    if (collided) // the pass may stretch a segment the rods have not yet relaxed
        for (std::uint32_t g = 0; g < guides_; ++g)
            for (std::uint32_t j = 1; j < per_; ++j) {
                const std::size_t i = std::size_t(g) * per_ + j;
                const float l0 = rest_len_[i] * to_of(g).scale;
                if (l0 > 0) stats_.max_stretch = std::max(stats_.max_stretch, std::abs(len(pos_[i] - pos_[i - 1]) - l0) / l0);
            }
    const FieldRef field_end = place_field(field_, field_to_, 0.0f);
    for (std::size_t i = 0; i < pos_.size(); ++i) {
        if (i % per_ == 0 || !near_collider(pos_[i], spheres, capsules, field_end)) continue;
        Vec3 q = pos_[i];
        stats_.max_penetration = std::max(stats_.max_penetration, len(collide(q, 0.0f, spheres, capsules, field_end)));
    }
}

Vec3 wind_at(const SimSettings& s, Vec3 x, float t) noexcept {
    const float speed = math::length(s.wind);
    if (!(s.wind_eddy > 0) || !(speed > 0) || !(s.wind_eddy_scale > 0)) return s.wind;
    // Frozen turbulence: the field drifts with the mean wind and decorrelates as each eddy turns
    // over (rate u_k / lambda_k: its own velocity across its own size), slower than it is carried past.
    const float inv = 1.0f / s.wind_eddy_scale;
    const Vec3 xs = (x - s.wind * t) * inv;
    const float tau = speed * t * inv;
    Vec3 v{};
    for (const EddyMode& e : eddy_modes().m)
        v = v + e.v * (e.a * std::cos(e.k * math::dot(e.n, xs) + e.phase + e.k * e.a * (s.wind_eddy * 0.15915494f) * tau));
    return s.wind + v * (s.wind_eddy * speed);
}

void GuideSim::substep(float h, float alpha0, float alpha, float t, const SimSettings& s, std::span<const Sphere> spheres,
                       std::span<const Capsule> capsules, std::size_t g0, std::size_t g1) {
    const float keep = std::exp(-std::max(s.damping, 0.0f) * h);
    const float drag = 1.0f - std::exp(-std::max(s.drag, 0.0f) * h);
    const float vmax = s.max_speed * h;
    const float gs = std::clamp(s.global_stiffness, 0.0f, 1.0f), ls = std::clamp(s.local_stiffness, 0.0f, 1.0f);
    // The root segment's 0.9 pull per 1/120 s, compounded like the others (ADR-1111).
    const float root_ls = 1.0f - std::pow(0.1f, h * kReferenceSubstepRate);
    const float margin = s.collision_margin;
    const float fric = std::clamp(s.friction, 0.0f, 1.0f);
    const bool windy = math::dot(s.wind, s.wind) > 0;
    const std::uint32_t iters = std::max(s.iterations, 1u);
    const float last = static_cast<float>(std::max(per_, 2u) - 1);
    const bool shared = at_.size() == 1;
    const Attachment shared_to = shared ? blend(from_of(0), to_of(0), alpha) : Attachment{};
    const Attachment shared_was = shared ? blend(from_of(0), to_of(0), alpha0) : Attachment{};
    const float follow = std::clamp(s.follow, 0.0f, 1.0f);
    const float ang_thr = s.follow_angular > 0 ? s.follow_angular : 1e30f;
    const float lin_thr = s.follow_linear > 0 ? s.follow_linear : 1e30f;
    const Vec3 gh2 = s.gravity * (h * h);
    const FieldRef field = place_field(field_, blend(field_from_, field_to_, alpha), margin);
    const bool collide_any = !spheres.empty() || !capsules.empty() || field.field != nullptr;
    // Guides are independent: blocks of kLanes guides are stepped together in structure-of-arrays
    // form (index j * kLanes + lane) so the per-point work vectorises across guides. Every lane runs
    // the same instructions whatever block it is in, and padding lanes are ignored, so serial and
    // parallel results stay bit-identical. Rare degenerate lanes (a zero-length segment, a segment
    // folded back on its parent) take the scalar path with its fallbacks.
    constexpr std::size_t kL = kLanes;
    const std::size_t per = per_;
    thread_local std::vector<float> scratch;
    constexpr std::size_t kArrays = 22;
    scratch.assign(kArrays * per * kL, 0.0f);
    float* const base = scratch.data();
    const auto arr = [&](std::size_t k) { return base + k * per * kL; };
    float *px = arr(0), *py = arr(1), *pz = arr(2), *qx = arr(3), *qy = arr(4), *qz = arr(5);
    float *ax = arr(6), *ay = arr(7), *az = arr(8);     // attached rest pose
    float *sx = arr(9), *sy = arr(10), *sz = arr(11);   // attached rest segment j-1 -> j
    float *dx = arr(12), *dy = arr(13), *dz = arr(14);  // its direction
    float *fx = arr(15), *fy = arr(16), *fz = arr(17);  // FTL fix (DFTL)
    float* seg = arr(18);                               // rest length, scaled
    float *ewx = arr(19), *ewy = arr(20), *ewz = arr(21); // per-point wind with eddies (ADR-1126), x h
    const bool eddies = windy && s.wind_eddy > 0 && s.wind_eddy_scale > 0;
    // Art-directed animation (ADR-1916): the shape targets are the animated pose at this substep
    // (plus the sag-free offsets settle_rest found), and pinned points close part of their gap.
    const bool anim = anim_to_.size() == rest_.size() && anim_from_.size() == rest_.size();
    const bool pin = anim && anim_pin_;
    thread_local std::vector<Vec3> anim_tgt;
    if (anim) anim_tgt.resize(per * kL);
    for (std::size_t b0 = g0; b0 < g1; b0 += kL) {
        const std::size_t lanes = std::min(kL, g1 - b0);
        float wx[kL]{}, wy[kL]{}, wz[kL]{};
        float m00[kL]{}, m10[kL]{}, m20[kL]{}, m01[kL]{}, m11[kL]{}, m21[kL]{}, m02[kL]{}, m12[kL]{}, m22[kL]{};
        float oxl[kL]{}, oyl[kL]{}, ozl[kL]{}, o2x[kL]{}, o2y[kL]{}, o2z[kL]{}, fol[kL]{};
        bool any_follow = false;
        // Tied points (ADR-1116): rows j <= tie[l] are held on the attached rest pose.
        std::uint32_t tie[kL]{};
        std::uint32_t block_tie = 0;
        Attachment lane_to[kL], lane_was[kL];
        for (std::size_t l = 0; l < kL; ++l) {
            // Padding lanes copy the block's first guide: finite data, results dropped.
            const std::size_t g = b0 + (l < lanes ? l : 0);
            tie[l] = max_tie_ ? sim_tie_[g] : 0u;
            block_tie = std::max(block_tie, tie[l]);
            const Attachment to = shared ? shared_to : blend(from_of(g), to_of(g), alpha);
            const Attachment was = shared ? shared_was : blend(from_of(g), to_of(g), alpha0);
            Vec3* p = pos_.data() + g * per_;
            Vec3* q = prev_.data() + g * per_;
            lane_to[l] = to, lane_was[l] = was;
            const Vec3* r = shape_.data() + g * per_;
            if (anim) {
                Vec3* tg = anim_tgt.data() + l * per;
                const std::size_t gb = g * per_;
                for (std::size_t j = 0; j < per; ++j) {
                    const Vec3 a = anim_from_[gb + j] + (anim_to_[gb + j] - anim_from_[gb + j]) * alpha;
                    tg[j] = a + (shape_[gb + j] - rest_[gb + j]);
                }
                r = tg;
            }
            const float* rl = rest_len_.data() + g * per_;
            // Velocity shock propagation parameters (applied below, vectorised): the root's rigid
            // motion over this substep as a rotation matrix about the old root, a scale and the
            // carried fraction (0 when the root did not move).
            if (l < lanes) {
                const Quat dq = math::normalize(to.rotation * was.rotation.conjugate());
                const float ang = 2.0f * std::acos(std::clamp(std::abs(dq.w), 0.0f, 1.0f));
                const float lin = len(to.position - was.position);
                const float ramp = std::max(std::clamp(ang / (h * ang_thr) - 1.0f, 0.0f, 1.0f),
                                            std::clamp(lin / (h * lin_thr) - 1.0f, 0.0f, 1.0f));
                const float f = follow + (1.0f - follow) * ramp;
                if (f > 0 && (ang > 1e-7f || lin > 1e-9f || to.scale != was.scale)) {
                    const float sc = was.scale > 0 ? to.scale / was.scale : 1.0f;
                    const Vec3 c0 = dq.rotate({sc, 0, 0}), c1 = dq.rotate({0, sc, 0}), c2 = dq.rotate({0, 0, sc});
                    m00[l] = c0.x, m10[l] = c0.y, m20[l] = c0.z;
                    m01[l] = c1.x, m11[l] = c1.y, m21[l] = c1.z;
                    m02[l] = c2.x, m12[l] = c2.y, m22[l] = c2.z;
                    const Vec3 o = place(was, r[0]), o2 = place(to, r[0]);
                    oxl[l] = o.x, oyl[l] = o.y, ozl[l] = o.z;
                    o2x[l] = o2.x, o2y[l] = o2.y, o2z[l] = o2.z;
                    fol[l] = f;
                    any_follow = true;
                }
            }
            // Wind with per-guide gusts (two incommensurate sines, cheap and smooth).
            Vec3 wind = s.wind;
            if (windy && s.wind_turbulence > 0) {
                const float ph = phase_[g];
                const float gust = 1.0f + s.wind_turbulence * (0.6f * std::sin(1.7f * t + ph) + 0.4f * std::sin(4.3f * t + 2.1f * ph));
                const Vec3 side = math::cross(unit(s.wind), Vec3{0, 1, 0});
                wind = s.wind * gust + side * (len(s.wind) * s.wind_turbulence * 0.3f * std::sin(2.9f * t + 1.3f * ph));
            }
            wx[l] = wind.x * h, wy[l] = wind.y * h, wz[l] = wind.z * h;
            // Gather; the root is pinned to the attachment.
            for (std::size_t j = 0; j < per; ++j) {
                const std::size_t k = j * kL + l;
                const Vec3 ra = place(to, r[j]);
                ax[k] = ra.x, ay[k] = ra.y, az[k] = ra.z;
                Vec3 pj = p[j], qj = q[j];
                if (j == 0) qj = pj, pj = ra;
                px[k] = pj.x, py[k] = pj.y, pz[k] = pj.z;
                qx[k] = qj.x, qy[k] = qj.y, qz[k] = qj.z;
                if (j > 0) {
                    const Vec3 sr = to.rotation.rotate(r[j] - r[j - 1]) * to.scale;
                    const Vec3 sd = unit(sr);
                    sx[k] = sr.x, sy[k] = sr.y, sz[k] = sr.z;
                    dx[k] = sd.x, dy[k] = sd.y, dz[k] = sd.z;
                    seg[k] = rl[j] * to.scale;
                } else {
                    const Vec3 sd = per > 1 ? unit(to.rotation.rotate(r[1] - r[0])) : Vec3{0, 1, 0};
                    dx[k] = sd.x, dy[k] = sd.y, dz[k] = sd.z; // the root's "parent" direction
                }
            }
        }
        if (any_follow)
            for (std::size_t j = 1; j < per; ++j) {
                const std::size_t o = j * kL;
                for (std::size_t l = 0; l < kL; ++l) {
                    const std::size_t k = o + l;
                    const float f = fol[l];
                    float ex = px[k] - oxl[l], ey = py[k] - oyl[l], ez = pz[k] - ozl[l];
                    px[k] += (o2x[l] + m00[l] * ex + m01[l] * ey + m02[l] * ez - px[k]) * f;
                    py[k] += (o2y[l] + m10[l] * ex + m11[l] * ey + m12[l] * ez - py[k]) * f;
                    pz[k] += (o2z[l] + m20[l] * ex + m21[l] * ey + m22[l] * ez - pz[k]) * f;
                    ex = qx[k] - oxl[l], ey = qy[k] - oyl[l], ez = qz[k] - ozl[l];
                    qx[k] += (o2x[l] + m00[l] * ex + m01[l] * ey + m02[l] * ez - qx[k]) * f;
                    qy[k] += (o2y[l] + m10[l] * ex + m11[l] * ey + m12[l] * ez - qy[k]) * f;
                    qz[k] += (o2z[l] + m20[l] * ex + m21[l] * ey + m22[l] * ez - qz[k]) * f;
                }
            }
        // Integrate (Verlet with damping, gravity, wind drag). Without wind the drag term is
        // skipped (drag 0 adds exactly nothing: (w - v) * 0 = 0).
        if (eddies) // the lane's gusting wind plus the eddies at each point
            for (std::size_t j = 1; j < per; ++j)
                for (std::size_t l = 0; l < kL; ++l) {
                    const std::size_t k = j * kL + l;
                    const Vec3 e = wind_at(s, {px[k], py[k], pz[k]}, t) - s.wind;
                    ewx[k] = wx[l] + e.x * h, ewy[k] = wy[l] + e.y * h, ewz[k] = wz[l] + e.z * h;
                }
        for (std::size_t j = 1; j < per; ++j) {
            const std::size_t o = j * kL;
            if (eddies)
                integrate_row(px + o, py + o, pz + o, qx + o, qy + o, qz + o, ewx + o, ewy + o, ewz + o, keep, drag, vmax, gh2);
            else
                integrate_row(px + o, py + o, pz + o, qx + o, qy + o, qz + o, wx, wy, wz, keep, windy ? drag : 0.0f, vmax, gh2);
        }
        // Held rows sit on the attached pose; their fix is zero, so they add no DFTL reaction.
        const auto hold = [&](std::size_t j) {
            if (j > block_tie) return;
            const std::size_t o = j * kL;
            for (std::size_t l = 0; l < kL; ++l)
                if (j <= tie[l]) {
                    const std::size_t k = o + l;
                    px[k] = ax[k], py[k] = ay[k], pz[k] = az[k];
                    fx[k] = fy[k] = fz[k] = 0.0f;
                }
        };
        const float ld = s.length_damping;
        // The DFTL correction needs the whole length fix of the substep, summed over the
        // iterations (ADR-1111): the last iteration's alone is nearly zero, and FTL without its
        // correction gains energy faster the shorter the substep.
        std::fill(fx, fx + per * kL, 0.0f), std::fill(fy, fy + per * kL, 0.0f), std::fill(fz, fz + per * kL, 0.0f);
        if (block_tie > 0)
            for (std::size_t j = 1; j <= std::min<std::size_t>(block_tie, per - 1); ++j) hold(j);
        for (std::uint32_t it = 0; it < iters; ++it) {
            // Shape: global pull to the attached rest pose (stronger at the root) and local pull of
            // each segment toward its rest bend relative to its parent segment.
            float prx[kL], pry[kL], prz[kL], pnx[kL], pny[kL], pnz[kL];
            for (std::size_t l = 0; l < kL; ++l) prx[l] = pnx[l] = dx[l], pry[l] = pny[l] = dy[l], prz[l] = pnz[l] = dz[l];
            for (std::size_t j = 1; j < per; ++j) {
                const std::size_t o = j * kL, op = o - kL;
                const float u = static_cast<float>(j) / last;
                const float gj = gs * (1.0f + (s.global_tip - 1.0f) * u);
                const float lj = ls > 0 ? (j == 1 ? std::max(ls, root_ls) : ls) : 0.0f;
                float rx[kL], ry[kL], rz[kL], bad[kL];
                shape_row(px + o, py + o, pz + o, ax + o, ay + o, az + o, sx + o, sy + o, sz + o, prx, pry, prz, pnx, pny, pnz, gj, rx,
                          ry, rz, bad);
                for (std::size_t l = 0; l < lanes; ++l)
                    if (bad[l] < -0.999999f) {
                        const std::size_t k = o + l;
                        const Vec3 rr = rotate_between({prx[l], pry[l], prz[l]}, {pnx[l], pny[l], pnz[l]}, {sx[k], sy[k], sz[k]});
                        rx[l] = rr.x, ry[l] = rr.y, rz[l] = rr.z;
                    }
                float b0x[kL], b0y[kL], b0z[kL];
                for (std::size_t l = 0; l < kL; ++l) b0x[l] = px[o + l], b0y[l] = py[o + l], b0z[l] = pz[o + l];
                bend_row(px + o, py + o, pz + o, px + op, py + op, pz + op, rx, ry, rz, lj, dx + o, dy + o, dz + o, prx, pry, prz, pnx,
                         pny, pnz);
                for (std::size_t l = 0; l < kL; ++l) fx[o + l] += px[o + l] - b0x[l], fy[o + l] += py[o + l] - b0y[l], fz[o + l] += pz[o + l] - b0z[l];
                if (block_tie > 0) hold(j);
            }
            // Inextensibility (follow-the-leader from the root) with collisions resolved point by
            // point, so a contact bends the strand instead of stretching the segments after it.
            for (std::size_t j = 1; j < per; ++j) {
                const std::size_t o = j * kL, op = o - kL;
                std::int32_t hit[kL]{};
                float bx[kL], by[kL], bz[kL]; // before the length fix
                length_row(px + o, py + o, pz + o, px + op, py + op, pz + op, seg + o, bx, by, bz, fx + o, fy + o, fz + o);
                if (block_tie > 0) hold(j);
                if (!collide_any) continue;
                // Broad test of every lane against every collider, then the exact scalar response
                // for the lanes inside one.
                for (const Sphere& c : spheres) {
                    const float r = c.radius + margin;
                    sphere_row(px + o, py + o, pz + o, c.centre, r * r, hit);
                }
                for (const Capsule& c : capsules) {
                    const Vec3 ab = c.b - c.a;
                    const float ab2 = math::dot(ab, ab), inv_ab2 = ab2 > 0 ? 1.0f / ab2 : 0.0f;
                    const float r = c.radius + margin, r2 = r * r;
                    for (std::size_t l = 0; l < kL; ++l) {
                        const std::size_t k = o + l;
                        const float ex = px[k] - c.a.x, ey = py[k] - c.a.y, ez = pz[k] - c.a.z;
                        const float tt = std::clamp((ex * ab.x + ey * ab.y + ez * ab.z) * inv_ab2, 0.0f, 1.0f);
                        const float cx = ex - ab.x * tt, cy = ey - ab.y * tt, cz = ez - ab.z * tt;
                        // Slightly generous: the exact test below decides.
                        hit[l] |= static_cast<std::int32_t>(cx * cx + cy * cy + cz * cz < r2 * 1.0001f + 1e-12f);
                    }
                }
                if (field.field)
                    for (std::size_t l = 0; l < lanes; ++l) {
                        if (hit[l] != 0) continue;
                        const std::size_t k = o + l;
                        const Vec3 fl = field.local({px[k], py[k], pz[k]});
                        if (!field.covers(fl)) continue;
                        // The trilinear field changes by at most sqrt(3) times the distance moved,
                        // so a point that stays clear of the margin since its last sample skips it.
                        FieldCache& fc = fcache_[(b0 + l) * per_ + j];
                        if ((fc.d - kFieldLipschitz * len(fl - fc.at)) * field.scale >= margin) continue;
                        fc.at = fl, fc.d = field.field->sample(fl);
                        hit[l] = static_cast<std::int32_t>(fc.d * field.scale < margin);
                    }
                for (std::size_t l = 0; l < lanes; ++l) {
                    if (hit[l] == 0) continue;
                    const std::size_t k = o + l;
                    Vec3 pj{px[k], py[k], pz[k]};
                    const Vec3 parent{px[op + l], py[op + l], pz[op + l]};
                    const Vec3 push = collide(pj, margin, spheres, capsules, field);
                    if (math::dot(push, push) > 0) {
                        // Alternate length and contact a few times so the point slides along the
                        // body to where both hold, then settle contact last: a draped strand may
                        // stretch a fraction of a millimetre rather than sink into the body.
                        for (int n = 0; n < 4; ++n) {
                            pj = parent + unit(pj - parent) * seg[k];
                            const Vec3 again = collide(pj, margin, spheres, capsules, field);
                            if (math::dot(again, again) <= 1e-14f) break;
                        }
                        if (fric > 0) {
                            const Vec3 nrm = unit(push), v = pj - Vec3{qx[k], qy[k], qz[k]};
                            const Vec3 dq = (v - nrm * math::dot(v, nrm)) * fric;
                            qx[k] += dq.x, qy[k] += dq.y, qz[k] += dq.z;
                        }
                    }
                    // The contact's move joins the length fix (fx already holds this iteration's).
                    fx[k] += pj.x - px[k], fy[k] += pj.y - py[k], fz[k] += pj.z - pz[k];
                    px[k] = pj.x, py[k] = pj.y, pz[k] = pj.z;
                }
                if (block_tie > 0) hold(j);
            }
        }
        // DFTL velocity correction: the FTL fix pushed into a point's child is removed from its velocity.
        if (ld > 0)
            for (std::size_t j = 1; j + 1 < per; ++j) {
                const std::size_t o = j * kL, on = o + kL;
                for (std::size_t l = 0; l < kL; ++l) qx[o + l] += fx[on + l] * ld, qy[o + l] += fy[on + l] * ld, qz[o + l] += fz[on + l] * ld;
            }
        // Pins (ADR-1916): position and velocity both move toward the animation's, so a weight of 1
        // reproduces it exactly and a falling weight hands the motion back to the simulation.
        if (pin)
            for (std::size_t l = 0; l < lanes; ++l) {
                const std::size_t gb = (b0 + l) * per_;
                for (std::size_t j = std::max<std::size_t>(tie[l] + 1, 1); j < per; ++j) {
                    const float c = anim_c_[gb + j];
                    if (!(c > 0)) continue;
                    const Vec3 ra = anim_from_[gb + j] + (anim_to_[gb + j] - anim_from_[gb + j]) * alpha;
                    const Vec3 ra0 = anim_from_[gb + j] + (anim_to_[gb + j] - anim_from_[gb + j]) * alpha0;
                    const Vec3 a = place(lane_to[l], ra), a0 = place(lane_was[l], ra0);
                    const std::size_t k = j * kL + l;
                    px[k] += (a.x - px[k]) * c, py[k] += (a.y - py[k]) * c, pz[k] += (a.z - pz[k]) * c;
                    qx[k] += (a0.x - qx[k]) * c, qy[k] += (a0.y - qy[k]) * c, qz[k] += (a0.z - qz[k]) * c;
                    fx[k] *= 1.0f - c, fy[k] *= 1.0f - c, fz[k] *= 1.0f - c;
                }
            }
        // Scatter the real lanes back.
        for (std::size_t l = 0; l < lanes; ++l) {
            const std::size_t g = b0 + l;
            Vec3* p = pos_.data() + g * per_;
            Vec3* q = prev_.data() + g * per_;
            Vec3* fxo = fix_.data() + g * per_;
            for (std::size_t j = 0; j < per; ++j) {
                const std::size_t k = j * kL + l;
                p[j] = {px[k], py[k], pz[k]};
                q[j] = {qx[k], qy[k], qz[k]};
                fxo[j] = j > 0 ? Vec3{fx[k], fy[k], fz[k]} : Vec3{};
            }
        }
    }
}

namespace {

// Closest points of segments p0-p1 and q0-q1 (Ericson, Real-Time Collision Detection 5.1.9):
// parameters s on p, t on q, both clamped to [0, 1].
void closest_segments(Vec3 p0, Vec3 p1, Vec3 q0, Vec3 q1, float& s, float& t) noexcept {
    const Vec3 d1 = p1 - p0, d2 = q1 - q0, r = p0 - q0;
    const float a = math::dot(d1, d1), e = math::dot(d2, d2), f = math::dot(d2, r);
    constexpr float kEps = 1e-14f;
    if (a <= kEps && e <= kEps) {
        s = t = 0;
        return;
    }
    if (a <= kEps) {
        s = 0, t = std::clamp(f / e, 0.0f, 1.0f);
        return;
    }
    const float c = math::dot(d1, r);
    if (e <= kEps) {
        t = 0, s = std::clamp(-c / a, 0.0f, 1.0f);
        return;
    }
    const float b = math::dot(d1, d2), den = a * e - b * b;
    s = den > kEps * a * e ? std::clamp((b * f - c * e) / den, 0.0f, 1.0f) : 0.0f;
    t = (b * s + f) / e;
    if (t < 0)
        t = 0, s = std::clamp(-c / a, 0.0f, 1.0f);
    else if (t > 1)
        t = 1, s = std::clamp((b - c) / a, 0.0f, 1.0f);
}

std::uint32_t cell_hash(int x, int y, int z) noexcept {
    return (static_cast<std::uint32_t>(x) * 73856093u) ^ (static_cast<std::uint32_t>(y) * 19349663u) ^
           (static_cast<std::uint32_t>(z) * 83492791u);
}

// Self-collision Verlet list margins (ADR-1499), from each segment's motion in the pass the list
// was built: wider lists more pairs to test each pass, narrower rebuilds the list more often.
// The motion it may reach: times its motion then, plus a floor in contact distances.
constexpr float kSelfAllow = 1.5f, kSelfAllowMin = 0.05f;
// How far its ends may stray: passes of its motion then, between a floor and a cap in contact distances.
constexpr float kSelfSkinFrames = 6.0f, kSelfSkinMin = 0.15f, kSelfSkinMax = 1.0f;
// The widest-margin one segment in this many searches its own wider neighbourhood.
constexpr std::size_t kSelfWideShare = 16;
// A list that served fewer passes than this was not worth its margins; a new one is tried every
// kSelfProbe passes, once all but the fastest 1/kSelfWideShare of segments move less than
// kSelfCalmMove contact distances per pass.
constexpr std::uint32_t kSelfCalm = 3, kSelfProbe = 8;
constexpr float kSelfCalmMove = 0.3f;

} // namespace

void GuideSim::collide_guides(const SimSettings& s, jobs::JobSystem* jobs) {
    self_contacts_ = 0, self_overlap_ = 0;
    const float k = std::clamp(s.self_collision, 0.0f, 1.0f);
    const float r = s.self_radius;
    if (k <= 0 || !(r > 0) || guides_ < 2 || per_ < 2) {
        self_last_.clear();
        return;
    }
    // Where every point was after the previous pass, when the wisps were apart: the side each
    // wisp of a pair was on then is the side it is kept on now, so a strand that moved further
    // than a wisp's width in 1/60 s is still caught instead of tunnelling through (a half-space
    // contact rather than a distance one).
    // Right after a reset or a snap there is no previous pass: the sides come from the styled pose.
    const bool have_last = self_last_.size() == pos_.size();
    const float reach = 2.0f * r;
    // Segments that can move: a segment whose two ends are both held (root, tie, a follower) is a
    // static obstacle for the others but needs no correction of its own.
    const auto movable = [&](std::size_t i) {
        const std::size_t g = i / per_, j = i % per_;
        return j > sim_tie_[g];
    };
    const std::size_t segs = std::size_t(guides_) * (per_ - 1);
    const auto seg_point = [&](std::size_t q) { return (q / (per_ - 1)) * per_ + q % (per_ - 1) + 1; };
    // How far each segment moved since the last pass widens its search.
    float longest = 0, fastest = 0;
    seg_.resize(segs);
    for (std::size_t q = 0; q < segs; ++q) {
        const std::size_t i = seg_point(q);
        longest = std::max(longest, len(pos_[i] - pos_[i - 1]));
        seg_[q].pt = static_cast<std::uint32_t>(i);
        seg_[q].g = static_cast<std::uint32_t>(i / per_);
        seg_[q].mov = movable(i) ? 1 : 0;
        seg_[q].mid = (pos_[i] + pos_[i - 1]) * 0.5f;
        seg_[q].half = 0.5f * len(pos_[i] - pos_[i - 1]);
        seg_[q].lo = {std::min(pos_[i].x, pos_[i - 1].x), std::min(pos_[i].y, pos_[i - 1].y),
                      std::min(pos_[i].z, pos_[i - 1].z)};
        seg_[q].hi = {std::max(pos_[i].x, pos_[i - 1].x), std::max(pos_[i].y, pos_[i - 1].y),
                      std::max(pos_[i].z, pos_[i - 1].z)};
        seg_[q].move = have_last ? std::max(len(pos_[i] - self_last_[i]), len(pos_[i - 1] - self_last_[i - 1])) : 0.0f;
        fastest = std::max(fastest, seg_[q].move);
    }
    // Separation of the closest points of segments ending at ia and ib in a point set.
    const auto separation = [&](const std::vector<Vec3>& p, std::size_t ia, std::size_t ib, float& u, float& v) {
        closest_segments(p[ia - 1], p[ia], p[ib - 1], p[ib], u, v);
        return (p[ia - 1] + (p[ia] - p[ia - 1]) * u) - (p[ib - 1] + (p[ib] - p[ib - 1]) * v);
    };
    fastest = std::min(fastest, reach);
    // Candidate pairs are a Verlet list (ADR-1499): every pair of segments of different guides
    // that were closer than their contact distance plus both skins when the list was built. The
    // contact distance is reach plus both segments' motions (2 reach at most); the list allows
    // each segment a motion and a skin sized from its motion then, so the few fast ones (tips in
    // wind) get room while the many slow ones keep the list short. The distance between two
    // segments changes by no more than the furthest any of their end points moved, so while no
    // segment moves faster than its allowance nor has an end point more than its skin from where
    // it was then, every pair the exact test below can accept is still on the list: the grid
    // search only reruns when the hair has really moved, and the passes between test the listed
    // pairs alone.
    bool rebuild =
        cand_ref_.size() != pos_.size() || cand_allow_.size() != segs || cand_per_ != per_ || cand_reach_ != reach;
    for (std::size_t q = 0; q < segs && !rebuild; ++q) {
        const std::size_t i = seg_[q].pt;
        const Vec3 d1 = pos_[i] - cand_ref_[i], d0 = pos_[i - 1] - cand_ref_[i - 1];
        const float sk = cand_skin_[q];
        rebuild = !(seg_[q].move <= cand_allow_[q] || cand_allow_[q] >= 2.0f * reach) ||
                  !(math::dot(d1, d1) <= sk * sk && math::dot(d0, d0) <= sk * sk); // NaN rebuilds too
    }
    // Whether segments qa < qb can be in contact (the cheap tests: something movable, within the
    // contact distance `near`, motion included, by the bounding spheres and the boxes, not a
    // follower and its leader), and with d their separation, the contact itself.
    const auto may_touch = [&](std::size_t qa, std::size_t qb, float& near) {
        const Seg& sa = seg_[qa];
        const Seg& sb = seg_[qb];
        if (!(sa.mov | sb.mov)) return false;
        near = reach + std::min(sa.move + sb.move, 2.0f * fastest);
        const Vec3 dm = sa.mid - sb.mid;
        const float bound = near + sa.half + sb.half;
        if (math::dot(dm, dm) >= bound * bound) return false;
        const float gx = std::max(0.0f, std::max(sa.lo.x - sb.hi.x, sb.lo.x - sa.hi.x));
        const float gy = std::max(0.0f, std::max(sa.lo.y - sb.hi.y, sb.lo.y - sa.hi.y));
        const float gz = std::max(0.0f, std::max(sa.lo.z - sb.hi.z, sb.lo.z - sa.hi.z));
        if (gx * gx + gy * gy + gz * gz >= near * near) return false;
        return leader_[sa.g] != sb.g && leader_[sb.g] != sa.g;
    };
    const auto touch = [&](std::size_t qa, std::size_t qb, float near, Vec3 d, std::vector<SegPair>& out) {
        if (math::dot(d, d) >= near * near) return;
        const std::size_t ga = seg_[qa].g, ia = seg_[qa].pt, ib = seg_[qb].pt;
        float u, v;
        // The side: from the last pass, or from the styled pose when they were crossing then too.
        Vec3 side = have_last ? separation(self_last_, ia, ib, u, v) : Vec3{};
        float sl = len(side);
        if (sl < 1e-6f) {
            side = to_of(ga).rotation.rotate(separation(rest_, ia, ib, u, v)), sl = len(side);
            if (sl < 1e-6f) side = d, sl = len(d);
            if (sl < 1e-6f) return;
        }
        const Vec3 n = side * (1.0f / sl);
        // Rest-aware target: never further apart than in the styled pose.
        // (Segments whose rest bounding spheres are two radii apart need no test.)
        const float sca = to_of(ga).scale;
        const Vec3 rm = (rest_[ia] + rest_[ia - 1] - rest_[ib] - rest_[ib - 1]) * 0.5f;
        const float rb = reach / std::max(sca, 1e-6f) + rest_len_[ia] * 0.5f + rest_len_[ib] * 0.5f;
        const float target =
            math::dot(rm, rm) >= rb * rb ? reach : std::min(reach, len(separation(rest_, ia, ib, u, v)) * sca);
        if (math::dot(d, n) < target - 1e-5f)
            out.push_back({static_cast<std::uint32_t>(ia), static_cast<std::uint32_t>(ib), target, n});
    };
    constexpr std::size_t kBlock = 256;
    ++cand_age_;
    if (rebuild) {
        // Each segment's margin: the motion it may reach and how far its ends may stray.
        cand_allow_.resize(segs), cand_skin_.resize(segs), seg_margin_.resize(segs);
        float widest = 0, widest_skin = 0;
        // While the hair is thrashing a list does not last whatever its margins, and they only
        // make the search slower: after a list that served fewer than kSelfCalm passes, the
        // search runs with no margins and keeps no list (a plain search, as before ADR-1499),
        // trying a list again every kSelfProbe passes to find out whether the hair has calmed.
        bool hurried = !s.self_list || (cand_age_ < kSelfCalm && (++cand_hurry_ % kSelfProbe) != 0);
        if (!hurried && cand_hurry_ != 0) {
            // A probe, only once most of the hair is slow: while the bulk of it moves a sizeable
            // part of a contact distance per pass, a list would not last either.
            margin_sort_.resize(segs);
            for (std::size_t q = 0; q < segs; ++q)
                margin_sort_[q] = seg_[q].move;
            const std::size_t nth = segs - 1 - segs / kSelfWideShare;
            std::nth_element(margin_sort_.begin(), margin_sort_.begin() + static_cast<std::ptrdiff_t>(nth),
                             margin_sort_.end());
            hurried = !(margin_sort_[nth] <= kSelfCalmMove * reach);
        }
        if (!hurried) cand_hurry_ = 0;
        cand_age_ = 0;
        for (std::size_t q = 0; q < segs; ++q) {
            const float m = seg_[q].move;
            // (A pair's motion term is capped at 2 reach, so no allowance needs more.)
            cand_allow_[q] = std::min(2.0f * reach, hurried ? m : kSelfAllow * m + kSelfAllowMin * reach);
            cand_skin_[q] =
                hurried ? 0.0f : std::clamp(kSelfSkinFrames * m, kSelfSkinMin * reach, kSelfSkinMax * reach);
            seg_margin_[q] = cand_allow_[q] + cand_skin_[q];
            widest = std::max(widest, seg_margin_[q]), widest_skin = std::max(widest_skin, cand_skin_[q]);
        }
        // A pair's motion term: both allowances, but no more than twice the cap on a segment's
        // motion (reach for a kept list; while hurried, the fastest this pass, as the exact test has).
        const float cap2 = 2.0f * (hurried ? fastest : reach);
        const auto motion = [&](std::size_t qa, std::size_t qb) {
            return std::min(cand_allow_[qa] + cand_allow_[qb], cap2);
        };
        // Spatial hash of segment midpoints. The cells fit the pair bound of two ordinary segments,
        // so a cell and its 26 neighbours find their pairs; the wide ones (the fastest
        // 1/kSelfWideShare, with the widest margins) search as many cells around them as their own
        // bound needs, so a few flung tips do not make every cell wide.
        const std::size_t nth = segs - 1 - segs / kSelfWideShare;
        if (!hurried) {
            margin_sort_.assign(seg_margin_.begin(), seg_margin_.end());
            std::nth_element(margin_sort_.begin(), margin_sort_.begin() + static_cast<std::ptrdiff_t>(nth),
                             margin_sort_.end());
        }
        // (Not while hurried: when everything is fast the wide searches cost more than they save.)
        const float thr = hurried ? widest : margin_sort_[nth];
        const float cell = reach + std::min(2.0f * thr, cap2 + 2.0f * widest_skin) + longest;
        if (!std::isfinite(cell) || !(cell > 0)) {
            cand_.clear(), cand_ref_.clear(), cand_allow_.clear(), cand_age_ = 0;
            self_last_ = pos_;
            return;
        }
        ++self_rebuilds_;
        const float inv = 1.0f / cell;
        std::uint32_t buckets = 1;
        while (buckets < 2 * segs)
            buckets <<= 1;
        const std::uint32_t mask = buckets - 1;
        seg_key_.resize(segs), seg_cell_.resize(3 * segs);
        bucket_.assign(std::size_t(buckets) + 1, 0u);
        for (std::size_t q = 0; q < segs; ++q) {
            const Vec3 m = seg_[q].mid;
            const int x = static_cast<int>(std::floor(m.x * inv)), y = static_cast<int>(std::floor(m.y * inv)),
                      z = static_cast<int>(std::floor(m.z * inv));
            seg_cell_[3 * q] = x, seg_cell_[3 * q + 1] = y, seg_cell_[3 * q + 2] = z;
            seg_key_[q] = cell_hash(x, y, z) & mask;
            ++bucket_[seg_key_[q] + 1];
        }
        for (std::uint32_t b = 0; b < buckets; ++b)
            bucket_[b + 1] += bucket_[b];
        seg_fill_.assign(bucket_.begin(), bucket_.end() - 1);
        slot_.resize(segs);
        for (std::size_t q = 0; q < segs; ++q)
            slot_[seg_fill_[seg_key_[q]]++] = {seg_cell_[3 * q],
                                               seg_cell_[3 * q + 1],
                                               seg_cell_[3 * q + 2],
                                               static_cast<std::uint32_t>(q),
                                               seg_[q].mid,
                                               seg_[q].half,
                                               seg_[q].g,
                                               cand_allow_[q],
                                               cand_skin_[q],
                                               static_cast<std::uint8_t>(seg_margin_[q] > thr ? 1 : 0)};
        // An ordinary pair is met once: from its own cell (the later segment) or from the 13 cells
        // "after" it. A wide segment meets every ordinary one around it, and the wide ones after it.
        // Entries are checked against their real cell, so hash collisions cannot pair anything twice.
        static constexpr int kForward[14][3] = {{0, 0, 0},   {1, 0, 0},  {-1, 1, 0}, {0, 1, 0},  {1, 1, 0},
                                                {-1, -1, 1}, {0, -1, 1}, {1, -1, 1}, {-1, 0, 1}, {0, 0, 1},
                                                {1, 0, 1},   {-1, 1, 1}, {0, 1, 1},  {1, 1, 1}};
        const std::size_t blocks = (segs + kBlock - 1) / kBlock;
        if (block_cand_.size() < blocks) block_cand_.resize(blocks);
        if (block_pairs_.size() < blocks) block_pairs_.resize(blocks);
        const auto search = [&](std::size_t blk0, std::size_t blk1) {
            for (std::size_t blk = blk0; blk < blk1; ++blk) {
                std::vector<CandPair>& out = block_cand_[blk];
                std::vector<SegPair>& found = block_pairs_[blk];
                out.clear(), found.clear();
                const std::size_t qend = std::min(segs, (blk + 1) * kBlock);
                for (std::size_t qa = blk * kBlock; qa < qend; ++qa) {
                    const std::uint32_t ga = seg_[qa].g;
                    const Vec3 mid_a = seg_[qa].mid;
                    const float half_a = seg_[qa].half, margin_a = seg_margin_[qa];
                    const float allow_a = cand_allow_[qa], skin_a = cand_skin_[qa];
                    const bool wide_a = margin_a > thr;
                    const int x = seg_cell_[3 * qa], y = seg_cell_[3 * qa + 1], z = seg_cell_[3 * qa + 2];
                    const auto visit = [&](int cx, int cy, int cz, bool own) {
                        const std::uint32_t key = cell_hash(cx, cy, cz) & mask;
                        for (std::uint32_t o = bucket_[key]; o < bucket_[key + 1]; ++o) {
                            const Slot& sb = slot_[o];
                            const Vec3 dm = mid_a - sb.mid;
                            const float bound =
                                reach + std::min(allow_a + sb.allow, cap2) + skin_a + sb.skin + half_a + sb.half;
                            // Ordinary segments pair with the ordinary; a wide one with the
                            // ordinary and the wide after it.
                            const bool later = sb.q > qa, ordinary = sb.wide == 0;
                            const bool order = wide_a ? (ordinary | later) : (ordinary & (!own | later));
                            const bool hit = (sb.x == cx) & (sb.y == cy) & (sb.z == cz) & order & (sb.g != ga) &
                                             (math::dot(dm, dm) < bound * bound);
                            if (!hit) continue;
                            const std::size_t lo = std::min<std::size_t>(qa, sb.q),
                                              hi = std::max<std::size_t>(qa, sb.q);
                            float u, v;
                            const Vec3 d = separation(pos_, seg_[lo].pt, seg_[hi].pt, u, v);
                            const float list = reach + motion(qa, sb.q) + skin_a + sb.skin;
                            if (math::dot(d, d) >= list * list) continue;
                            if (!hurried)
                                out.push_back({static_cast<std::uint32_t>(lo), static_cast<std::uint32_t>(hi)});
                            float near;
                            if (may_touch(lo, hi, near)) touch(lo, hi, near, d, found);
                        }
                    };
                    if (!wide_a) {
                        for (const auto& f : kForward)
                            visit(x + f[0], y + f[1], z + f[2], f[0] == 0 && f[1] == 0 && f[2] == 0);
                        continue;
                    }
                    // Every cell holding a midpoint within its widest pair bound of its own.
                    const int span = static_cast<int>(std::ceil(
                        (reach + std::min(margin_a + widest, cap2 + skin_a + widest_skin) + half_a + 0.5f * longest) *
                        inv));
                    for (int dz = -span; dz <= span; ++dz)
                        for (int dy = -span; dy <= span; ++dy)
                            for (int dx = -span; dx <= span; ++dx)
                                visit(x + dx, y + dy, z + dz, dx == 0 && dy == 0 && dz == 0);
                }
            }
        };
        if (jobs && blocks > 1)
            jobs->parallel_for(0, blocks, 1, search);
        else
            search(0, blocks);
        cand_.clear();
        for (std::size_t blk = 0; blk < blocks; ++blk)
            cand_.insert(cand_.end(), block_cand_[blk].begin(), block_cand_[blk].end());
        // Segment order, so the contacts and their order do not depend on when the list was built
        // or on the hash layout.
        std::sort(cand_.begin(), cand_.end(),
                  [](const CandPair& x, const CandPair& y) { return x.a != y.a ? x.a < y.a : x.b < y.b; });
        pairs_.clear();
        for (std::size_t blk = 0; blk < blocks; ++blk)
            pairs_.insert(pairs_.end(), block_pairs_[blk].begin(), block_pairs_[blk].end());
        std::sort(pairs_.begin(), pairs_.end(),
                  [](const SegPair& x, const SegPair& y) { return x.a != y.a ? x.a < y.a : x.b < y.b; });
        if (hurried)
            cand_ref_.clear(); // the next pass searches again
        else
            cand_ref_ = pos_;
        cand_per_ = per_, cand_reach_ = reach;
    }
    // The exact test on the listed pairs, in fixed blocks (in parallel when a job system is given),
    // each into its own list, joined in block order: the same pairs in the same order on any
    // thread count. A pass that rebuilt the list has already tested them.
    if (!rebuild) {
        pairs_.clear();
        constexpr std::size_t kCandBlock = 1024;
        const std::size_t blocks = (cand_.size() + kCandBlock - 1) / kCandBlock;
        if (block_pairs_.size() < blocks) block_pairs_.resize(blocks);
        const auto narrow = [&](std::size_t blk0, std::size_t blk1) {
            for (std::size_t blk = blk0; blk < blk1; ++blk) {
                std::vector<SegPair>& out = block_pairs_[blk];
                out.clear();
                const std::size_t cend = std::min(cand_.size(), (blk + 1) * kCandBlock);
                for (std::size_t ci = blk * kCandBlock; ci < cend; ++ci) {
                    const std::size_t qa = cand_[ci].a, qb = cand_[ci].b;
                    float near;
                    if (!may_touch(qa, qb, near)) continue;
                    float u, v;
                    const Vec3 d = separation(pos_, seg_[qa].pt, seg_[qb].pt, u, v);
                    touch(qa, qb, near, d, out);
                }
            }
        };
        if (jobs && blocks > 1)
            jobs->parallel_for(0, blocks, 1, narrow);
        else
            narrow(0, blocks);
        for (std::size_t blk = 0; blk < blocks; ++blk)
            pairs_.insert(pairs_.end(), block_pairs_[blk].begin(), block_pairs_[blk].end());
    }
    self_contacts_ = static_cast<std::uint32_t>(pairs_.size());
    if (pairs_.empty()) {
        self_last_ = pos_;
        return;
    }
    const auto weight = [&](std::size_t i) { return movable(i) ? 1.0f : 0.0f; };
    // Jacobi passes over the contacts: each point moves by the mean of the corrections it gets, so
    // the order of the pairs does not matter and a dense knot cannot overshoot.
    constexpr int kPasses = 4;
    self_hit_.assign(pos_.size(), 0);
    for (int pass = 0; pass < kPasses; ++pass) {
        self_fix_.assign(pos_.size(), Vec3{});
        self_n_.assign(pos_.size(), 0.0f);
        for (const SegPair& c : pairs_) {
            const std::size_t a1 = c.a, a0 = c.a - 1, b1 = c.b, b0 = c.b - 1;
            float u, v;
            const float dl = math::dot(separation(pos_, a1, b1, u, v), c.n);
            if (dl >= c.target) continue;
            const float wa0 = weight(a0) * (1 - u), wa1 = weight(a1) * u, wb0 = weight(b0) * (1 - v),
                        wb1 = weight(b1) * v;
            const float wsum = wa0 * (1 - u) + wa1 * u + wb0 * (1 - v) + wb1 * v;
            if (wsum <= 1e-12f) continue;
            const float lambda = (c.target - dl) / wsum;
            const auto add = [&](std::size_t i, float w, float sign) {
                if (w <= 0) return;
                self_fix_[i] = self_fix_[i] + c.n * (sign * lambda * w);
                self_n_[i] += 1.0f;
            };
            add(a0, wa0, 1), add(a1, wa1, 1), add(b0, wb0, -1), add(b1, wb1, -1);
        }
        for (std::size_t i = 0; i < pos_.size(); ++i) {
            if (self_n_[i] <= 0) continue;
            self_hit_[i] = 1;
            const Vec3 fix = self_fix_[i] * (k / self_n_[i]);
            // Positions and the previous positions move together, so the push adds no velocity.
            pos_[i] = pos_[i] + fix, prev_[i] = prev_[i] + fix;
        }
    }
    // Then the touching wisps stop closing in on each other, and lose `self_friction` of their
    // sliding past each other: relative velocities at the contact, shared by the four points like
    // the pushes (averaged over a point's contacts). Relative, not absolute, so hair that is blown
    // along as a whole is not braked; without it, wind or stiffness pressing the wisps together
    // each 1/60 s and the push undoing it would buzz.
    const float sf = std::clamp(s.self_friction, 0.0f, 1.0f);
    self_fix_.assign(pos_.size(), Vec3{});
    self_n_.assign(pos_.size(), 0.0f);
    const auto vel = [&](std::size_t i) { return pos_[i] - prev_[i]; };
    for (const SegPair& c : pairs_) {
        const std::size_t a1 = c.a, a0 = c.a - 1, b1 = c.b, b0 = c.b - 1;
        float u, v;
        const float dl = math::dot(separation(pos_, a1, b1, u, v), c.n);
        if (dl > c.target + 0.25f * reach) continue; // came apart
        const float wa0 = weight(a0) * (1 - u), wa1 = weight(a1) * u, wb0 = weight(b0) * (1 - v), wb1 = weight(b1) * v;
        const float wsum = wa0 * (1 - u) + wa1 * u + wb0 * (1 - v) + wb1 * v;
        if (wsum <= 1e-12f) continue;
        const Vec3 rel = (vel(a0) * (1 - u) + vel(a1) * u) - (vel(b0) * (1 - v) + vel(b1) * v);
        const float vn = math::dot(rel, c.n);
        Vec3 dv = (rel - c.n * vn) * (-sf);
        if (vn < 0) dv = dv - c.n * vn;
        dv = dv * (1.0f / wsum);
        const auto add = [&](std::size_t i, float w, float sign) {
            if (w <= 0) return;
            self_fix_[i] = self_fix_[i] + dv * (sign * w);
            self_n_[i] += 1.0f;
        };
        add(a0, wa0, 1), add(a1, wa1, 1), add(b0, wb0, -1), add(b1, wb1, -1);
    }
    for (std::size_t i = 0; i < pos_.size(); ++i)
        if (self_n_[i] > 0) prev_[i] = prev_[i] - self_fix_[i] * (1.0f / self_n_[i]);
    // The pushes bend the guides but must not stretch them: every guide that was pushed has its
    // segment lengths restored from the root out (follow-the-leader), with the previous positions
    // moved alongside so the restoration adds no velocity.
    for (std::uint32_t g = 0; g < guides_; ++g) {
        const std::size_t b = std::size_t(g) * per_;
        std::uint32_t first = per_;
        for (std::uint32_t j = 1; j < per_ && first == per_; ++j)
            if (self_hit_[b + j]) first = j;
        if (first == per_) continue;
        const float sc = to_of(g).scale;
        for (std::uint32_t j = std::max(first, sim_tie_[g] + 1); j < per_; ++j) {
            const std::size_t i = b + j;
            const Vec3 e = pos_[i] - pos_[i - 1];
            const float el = len(e);
            if (el < 1e-9f) continue;
            const Vec3 fixed = pos_[i - 1] + e * (rest_len_[i] * sc / el);
            prev_[i] = prev_[i] + (fixed - pos_[i]);
            pos_[i] = fixed;
        }
    }
    for (const SegPair& c : pairs_) {
        float u, v;
        self_overlap_ = std::max(self_overlap_, c.target - math::dot(separation(pos_, c.a, c.b, u, v), c.n));
    }
    self_last_ = pos_;
}

constexpr float kVolumeGain = 2.0f; // volume: push per unit of excess density (ADR-1129)

void GuideSim::interact(float dt, const SimSettings& s, jobs::JobSystem* jobs) {
    const float fr = std::clamp(s.hair_friction, 0.0f, 1.0f);
    const float vol = std::clamp(s.volume, 0.0f, 1.0f);
    if ((fr <= 0 && vol <= 0) || guides_ < 2 || per_ < 2 || !(dt > 0)) return;
    // The velocity the next substep carries, DFTL reactions included (ADR-1111). Smoothing it
    // without them left each guide's reaction unsmoothed, and with the bend reaction in the fix
    // that cancelled the friction almost entirely.
    const auto true_velocity = [&](std::size_t i) { return pos_[i] - prev_[i]; };
    Vec3 lo = pos_[0], hi = pos_[0];
    for (const Vec3 v : pos_) {
        lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
        hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
    }
    if (!std::isfinite(lo.x + lo.y + lo.z + hi.x + hi.y + hi.z)) return;
    constexpr int kMax = 46;
    const Vec3 ext = hi - lo;
    // A world-aligned lattice whose cell only changes in powers of two: a grid that moved with the
    // groom's bounds every frame would resample the velocity field differently each frame.
    float cell = std::max(s.grid_cell, 1e-3f);
    while (std::max({ext.x, ext.y, ext.z}) / cell > static_cast<float>(kMax)) cell *= 2.0f;
    const float inv = 1.0f / cell;
    const Vec3 origin{std::floor(lo.x * inv) * cell - cell, std::floor(lo.y * inv) * cell - cell, std::floor(lo.z * inv) * cell - cell};
    const int nx = static_cast<int>((hi.x - origin.x) * inv) + 3, ny = static_cast<int>((hi.y - origin.y) * inv) + 3,
              nz = static_cast<int>((hi.z - origin.z) * inv) + 3;
    constexpr int kC = 4; // weight, momentum xyz (roots are pinned and carry none)
    grid_.assign(std::size_t(nx) * ny * nz * kC, 0.0f);
    // Each point's cell (base node index) and its 8 trilinear weights, computed once and shared by
    // the splat and the gather (the positions do not change in between).
    const std::size_t sy = std::size_t(nx), sz = std::size_t(nx) * ny;
    const std::size_t corner[8] = {0, 1, sy, sy + 1, sz, sz + 1, sz + sy, sz + sy + 1};
    cell_.resize(pos_.size());
    wts_.resize(pos_.size() * 8);
    for (std::size_t i = 0; i < pos_.size(); ++i) {
        const Vec3 l = (pos_[i] - origin) * inv;
        const int x = std::clamp(static_cast<int>(l.x), 0, nx - 2), y = std::clamp(static_cast<int>(l.y), 0, ny - 2),
                  z = std::clamp(static_cast<int>(l.z), 0, nz - 2);
        const float fx = std::clamp(l.x - static_cast<float>(x), 0.0f, 1.0f);
        const float fy = std::clamp(l.y - static_cast<float>(y), 0.0f, 1.0f);
        const float fz = std::clamp(l.z - static_cast<float>(z), 0.0f, 1.0f);
        cell_[i] = static_cast<std::uint32_t>(std::size_t(z) * sz + std::size_t(y) * sy + std::size_t(x));
        float* w = wts_.data() + i * 8;
        const float gx = 1 - fx, gy = 1 - fy, gz = 1 - fz;
        // Corner c: bit 0 = x + 1, bit 1 = y + 1, bit 2 = z + 1 (the products in that order).
        w[0] = gx * gy * gz, w[1] = fx * gy * gz, w[2] = gx * fy * gz, w[3] = fx * fy * gz;
        w[4] = gx * gy * fz, w[5] = fx * gy * fz, w[6] = gx * fy * fz, w[7] = fx * fy * fz;
    }
    // Splat (serial, fixed order: deterministic, and the gather below is read-only).
    float* const grid = grid_.data();
    for (std::size_t i = 0; i < pos_.size(); ++i) {
        if (i % per_ == 0) continue;
        const Vec3 v = true_velocity(i);
        const float* w = wts_.data() + i * 8;
        float* const cb = grid + std::size_t(cell_[i]) * kC;
        for (int c = 0; c < 8; ++c) {
            float* cp = cb + corner[c] * kC;
            cp[0] += w[c];
            cp[1] += v.x * w[c];
            cp[2] += v.y * w[c];
            cp[3] += v.z * w[c];
        }
    }
    // Gather: pull each point's motion across its strand toward the local average (along the
    // strand the length constraint would undo the change).
    // Read-only on the grid and per point: guide ranges run in parallel, with the same result.
    const auto gather = [&](std::size_t g0, std::size_t g1) {
    for (std::size_t g = g0; g < g1; ++g)
        for (std::uint32_t j = 1; j < per_; ++j) {
            const std::size_t i = g * per_ + j;
            const float* w = wts_.data() + i * 8;
            const float* const cb = grid + std::size_t(cell_[i]) * kC;
            float mw = 0, mx = 0, my = 0, mz = 0;
            for (int c = 0; c < 8; ++c) {
                const float* cp = cb + corner[c] * kC;
                mw += cp[0] * w[c];
                mx += cp[1] * w[c];
                my += cp[2] * w[c];
                mz += cp[3] * w[c];
            }
            if (mw <= 1e-6f || fr <= 0) continue;
            Vec3 dv = (Vec3{mx, my, mz} * (1.0f / mw) - true_velocity(i)) * fr;
            const Vec3 tg = unit(pos_[i] - pos_[i - 1]);
            dv = dv - tg * math::dot(dv, tg);
            prev_[i] = prev_[i] - dv;
        }
    };
    if (fr > 0) {
        if (jobs && guides_ >= 128)
            jobs->parallel_for(0, guides_, 64, gather);
        else
            gather(0, guides_);
    }
    if (vol <= 0) return;

    // Volume (ADR-1129). The rest density of each point, on a lattice of the same cell size laid
    // over the rest pose (density does not change under the head's rigid motion).
    if (rest_rho_.size() != pos_.size() || rest_rho_cell_ != cell) {
        rest_rho_.assign(pos_.size(), 0.0f);
        rest_rho_cell_ = cell;
        Vec3 rlo = rest_[0], rhi = rest_[0];
        for (const Vec3 v : rest_) {
            rlo = {std::min(rlo.x, v.x), std::min(rlo.y, v.y), std::min(rlo.z, v.z)};
            rhi = {std::max(rhi.x, v.x), std::max(rhi.y, v.y), std::max(rhi.z, v.z)};
        }
        const Vec3 ro{std::floor(rlo.x * inv) * cell - cell, std::floor(rlo.y * inv) * cell - cell, std::floor(rlo.z * inv) * cell - cell};
        const int rx = static_cast<int>((rhi.x - ro.x) * inv) + 3, ry = static_cast<int>((rhi.y - ro.y) * inv) + 3,
                  rz = static_cast<int>((rhi.z - ro.z) * inv) + 3;
        if (std::size_t(rx) * ry * rz < (std::size_t(1) << 26)) {
            std::vector<float> rg(std::size_t(rx) * ry * rz, 0.0f);
            const std::size_t ty = std::size_t(rx), tz = std::size_t(rx) * ry;
            const auto at = [&](Vec3 p, std::size_t& base, float w[8]) {
                const Vec3 l = (p - ro) * inv;
                const int x = std::clamp(static_cast<int>(l.x), 0, rx - 2), y = std::clamp(static_cast<int>(l.y), 0, ry - 2),
                          z = std::clamp(static_cast<int>(l.z), 0, rz - 2);
                const float fx = std::clamp(l.x - float(x), 0.0f, 1.0f), fy = std::clamp(l.y - float(y), 0.0f, 1.0f),
                            fz = std::clamp(l.z - float(z), 0.0f, 1.0f);
                const float gx = 1 - fx, gy = 1 - fy, gz = 1 - fz;
                base = std::size_t(z) * tz + std::size_t(y) * ty + std::size_t(x);
                w[0] = gx * gy * gz, w[1] = fx * gy * gz, w[2] = gx * fy * gz, w[3] = fx * fy * gz;
                w[4] = gx * gy * fz, w[5] = fx * gy * fz, w[6] = gx * fy * fz, w[7] = fx * fy * fz;
            };
            const std::size_t rc[8] = {0, 1, ty, ty + 1, tz, tz + 1, tz + ty, tz + ty + 1};
            for (std::size_t i = 0; i < rest_.size(); ++i) {
                if (i % per_ == 0) continue;
                std::size_t b;
                float w[8];
                at(rest_[i], b, w);
                for (int c = 0; c < 8; ++c) rg[b + rc[c]] += w[c];
            }
            for (std::size_t i = 0; i < rest_.size(); ++i) {
                if (i % per_ == 0) continue;
                std::size_t b;
                float w[8];
                at(rest_[i], b, w);
                float r = 0;
                for (int c = 0; c < 8; ++c) r += rg[b + rc[c]] * w[c];
                rest_rho_[i] = r;
            }
        }
    }
    // Push each over-dense point down the density gradient (the trilinear field's exact gradient),
    // across its strand, by the excess as a fraction of a cell (at most a quarter cell).
    if (push_.size() != pos_.size()) push_.assign(pos_.size(), Vec3{});
    if (want_.size() != pos_.size()) want_.assign(pos_.size(), Vec3{});
    const float tol = std::max(s.volume_tolerance, 0.0f);
    const auto press = [&](std::size_t g0, std::size_t g1) {
        for (std::size_t g = g0; g < g1; ++g)
            for (std::uint32_t j = 1; j < per_; ++j) {
                const std::size_t i = g * per_ + j;
                const float* w = wts_.data() + i * 8;
                const float* const cb = grid + std::size_t(cell_[i]) * kC;
                float rho = 0;
                for (int c = 0; c < 8; ++c) rho += cb[corner[c] * kC] * w[c];
                const float limit = rest_rho_[i] * (1.0f + tol);
                want_[i] = Vec3{};
                if (!(rest_rho_[i] > 0) || rho <= limit) continue;
                const Vec3 l = (pos_[i] - origin) * inv;
                const float fx = std::clamp(l.x - std::floor(l.x), 0.0f, 1.0f), fy = std::clamp(l.y - std::floor(l.y), 0.0f, 1.0f),
                            fz = std::clamp(l.z - std::floor(l.z), 0.0f, 1.0f);
                Vec3 grad{};
                for (int c = 0; c < 8; ++c) {
                    const float G = cb[corner[c] * kC];
                    const float ax = (c & 1) ? fx : 1 - fx, ay = (c & 2) ? fy : 1 - fy, az = (c & 4) ? fz : 1 - fz;
                    grad.x += G * ((c & 1) ? 1.0f : -1.0f) * ay * az;
                    grad.y += G * ((c & 2) ? 1.0f : -1.0f) * ax * az;
                    grad.z += G * ((c & 4) ? 1.0f : -1.0f) * ax * ay;
                }
                const Vec3 tg = unit(pos_[i] - pos_[i - 1]);
                grad = grad - tg * math::dot(grad, tg);
                const float gl = len(grad);
                if (!(gl > 1e-6f)) continue;
                // Eased in over the first tolerance band, so a point at the threshold is not
                // pushed one frame and left alone the next.
                const float over = (rho - limit) / std::max(rest_rho_[i] * std::max(tol, 0.05f), 1e-6f);
                const float ease = std::min(over, 1.0f) * std::min(over, 1.0f);
                const float excess = (rho - limit) / rho;
                // Near a density peak the gradient turns over between cells: there the push has
                // no clear way out, so it fades instead of flipping a point back and forth.
                const float clear = std::min(gl * cell / (rho * 0.05f), 1.0f);
                want_[i] = grad * (-std::min(kVolumeGain * vol * excess * ease, 0.25f) * clear * cell / gl);
            }
    };
    if (jobs && guides_ >= 128)
        jobs->parallel_for(0, guides_, 64, press);
    else
        press(0, guides_);
    // Mostly a position projection: 30 % of the push becomes velocity, so packed hair springs
    // back out without the push pumping energy into the groom.
    // The push is low-passed over a few ticks: on its own it flips direction between
    // neighbouring tips frame to frame and keeps settled hair chattering.
    for (std::size_t i = 0; i < pos_.size(); ++i) {
        push_[i] = push_[i] + (want_[i] - push_[i]) * 0.15f;
        pos_[i] = pos_[i] + push_[i];
        prev_[i] = prev_[i] + push_[i] * 0.85f;
        // Hair-hair contact is inelastic: points being pressed lose part of their velocity, which
        // stops packed tips oscillating about the density they are pushed to.
        if (math::dot(want_[i], want_[i]) > 0) prev_[i] = prev_[i] + (pos_[i] - prev_[i]) * (0.3f * vol);
    }
}

float GuideSim::settle_rest(const SimSettings& settings, std::uint32_t rounds, jobs::JobSystem* jobs) {
    if (guides_ == 0 || per_ < 2) return 0;
    if (settings.solver == Solver::Rods) {
        // Rods settle in closed form (ADR-1911): the groomed pose becomes the exact equilibrium.
        ensure_rods(settings);
        if (per_ >= 3) rods_.p->settle_rest(rod_settings(settings));
        rods_live_ = false;
        return 0;
    }
    const std::vector<Attachment> keep = at_;
    // The equilibrium is the authored rest pose's: any animation waits until it is solved.
    std::vector<Vec3> keep_from, keep_to;
    std::vector<float> keep_w;
    const bool keep_pin = anim_pin_;
    keep_from.swap(anim_from_), keep_to.swap(anim_to_), keep_w.swap(anim_w_);
    anim_pin_ = false;
    const Attachment id{};
    SimSettings s = settings;
    s.kinematic = false;
    s.wind = {};
    s.damping = std::max(s.damping, 20.0f); // static equilibrium: damping only speeds convergence
    s.teleport_distance = 1e30f;
    shape_ = rest_;
    float worst = 0;
    for (std::uint32_t round = 0; round <= rounds; ++round) {
        snap(id);
        for (int k = 0; k < 90; ++k) step(1.0f / 60.0f, std::span<const Attachment>(&id, 1), s, {}, {}, jobs);
        worst = 0;
        for (std::size_t i = 0; i < pos_.size(); ++i) {
            if (i % per_ == 0) continue;
            const Vec3 e = rest_[i] - pos_[i];
            worst = std::max(worst, len(e));
            if (round < rounds) shape_[i] = shape_[i] + e;
        }
    }
    anim_from_.swap(keep_from), anim_to_.swap(keep_to), anim_w_.swap(keep_w);
    anim_pin_ = keep_pin, anim_c_dirty_ = true;
    snap(keep);
    return worst;
}

bool GuideSim::set_animation(std::span<const Vec3> pose, std::span<const float> weights) {
    if (pose.empty()) {
        clear_animation();
        return true;
    }
    const std::size_t n = rest_.size();
    if (pose.size() != n || per_ == 0) return false;
    // A local copy: the writes through Vec3 references below could alias the member as far as
    // static analysis knows, which loses the non-zero check (clang-analyzer-core.DivideZero).
    const std::size_t per = per_;
    if (!weights.empty() && weights.size() != 1 && weights.size() != guides_ && weights.size() != n) return false;
    // The previous pose becomes the start of the next step's interpolation (buffers reused).
    if (anim_to_.size() == n)
        anim_from_.swap(anim_to_);
    else
        anim_from_.clear();
    std::vector<Vec3>& to = anim_to_;
    to.assign(pose.begin(), pose.end());
    // Roots belong to the skin: each animated guide is moved so its root is the rest root.
    for (std::size_t g = 0; g < guides_; ++g) {
        const std::size_t b = g * per;
        const Vec3 d = rest_[b] - to[b];
        for (std::size_t j = 0; j < per; ++j) {
            Vec3& p = to[b + j];
            p = p + d;
            if (!(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))) p = rest_[b + j];
        }
    }
    if (anim_from_.size() != n) anim_from_ = anim_to_;
    if (anim_w_.size() != n) anim_w_.assign(n, 0.0f);
    anim_pin_ = false;
    for (std::size_t i = 0; i < n; ++i) {
        float w = 0;
        if (weights.size() == 1)
            w = weights[0];
        else if (weights.size() == guides_ && weights.size() != n)
            w = weights[i / per];
        else if (weights.size() == n)
            w = weights[i];
        w = std::isfinite(w) ? std::clamp(w, 0.0f, 1.0f) : 0.0f;
        if (i % per == 0) w = 0; // the root is pinned to the skin already
        if (anim_w_[i] != w) anim_c_dirty_ = true;
        anim_w_[i] = w;
        anim_pin_ = anim_pin_ || w > 0;
    }
    return true;
}

} // namespace gamut::groom
