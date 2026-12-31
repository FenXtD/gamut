// SPDX-License-Identifier: Apache-2.0
// ADR-1911: XPBD Cosserat rods in physical units (see rods.hpp).
#include "gamut/groom/rods.hpp"

#include "gamut/core/jobs.hpp"
#include "gamut/groom/field.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace gamut::groom {
namespace {
using math::Quat;
using math::Vec3;

float len(Vec3 v) noexcept { return std::sqrt(math::dot(v, v)); }
Vec3 unit(Vec3 v, Vec3 fallback = {0, 1, 0}) noexcept {
    const float l = len(v);
    return l > 1e-12f ? v * (1.0f / l) : fallback;
}
Vec3 place(const Attachment& at, Vec3 p) noexcept { return at.position + at.rotation.rotate(p * at.scale); }
Attachment blend(const Attachment& a, const Attachment& b, float t) noexcept {
    if (t >= 1.0f) return b;
    if (t <= 0.0f) return a;
    return {a.position + (b.position - a.position) * t, math::slerp(a.rotation, b.rotation, t), a.scale + (b.scale - a.scale) * t};
}
Quat add(Quat a, Quat d, float s = 1.0f) noexcept { return {a.x + d.x * s, a.y + d.y * s, a.z + d.z * s, a.w + d.w * s}; }
Quat pure(Vec3 v) noexcept { return {v.x, v.y, v.z, 0.0f}; }
Vec3 im(Quat q) noexcept { return {q.x, q.y, q.z}; }
float dot4(Quat a, Quat b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

// The shortest rotation taking unit `a` to unit `b`.
Quat from_to(Vec3 a, Vec3 b) noexcept {
    const float d = math::dot(a, b);
    if (d < -0.999999f) {
        const Vec3 axis = unit(std::abs(a.x) < 0.9f ? math::cross(a, Vec3{1, 0, 0}) : math::cross(a, Vec3{0, 1, 0}));
        return {axis.x, axis.y, axis.z, 0.0f};
    }
    const Vec3 c = math::cross(a, b);
    return math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

// The rotation whose columns are the orthonormal right-handed frame (x, y, z).
Quat from_frame(Vec3 x, Vec3 y, Vec3 z) noexcept {
    const float tr = x.x + y.y + z.z;
    Quat q;
    if (tr > 0) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    } else if (x.x > y.y && x.x > z.z) {
        const float s = std::sqrt(1.0f + x.x - y.y - z.z) * 2.0f;
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (y.y > z.z) {
        const float s = std::sqrt(1.0f + y.y - x.x - z.z) * 2.0f;
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        const float s = std::sqrt(1.0f + z.z - x.x - y.y) * 2.0f;
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    return math::normalize(q);
}

// Pushes `p` out of a sphere of radius r about c; returns the push normal (zero if outside).
bool push_out(Vec3& p, Vec3 c, float r, Vec3& n) noexcept {
    const Vec3 d = p - c;
    const float l2 = math::dot(d, d);
    if (l2 >= r * r) return false;
    const float l = std::sqrt(l2);
    n = l > 1e-9f ? d * (1.0f / l) : Vec3{0, 1, 0};
    p = c + n * r;
    return true;
}

// ---- Direct solve (ADR-1911) --------------------------------------------------------------
// Small dense helpers in double: hair is stiff (GPa, sub-millimetre) and the constraint matrix
// spans 12 orders of magnitude between root wisps and the clamp, which float cannot factor.
struct M3 {
    double m[3][3]{};
};
// The frame from the quaternion in double, orthonormal to double precision: the closed-form blocks
// rely on R^T R = I, and float frames break it by 1e-7, which fine hair's 1e15 inverse inertias
// turn into a different (and drifting) equilibrium (ADR-1914).
M3 rot_of_d(Quat qf) noexcept {
    double w = qf.w, x = qf.x, y = qf.y, z = qf.z;
    const double n = 1.0 / std::sqrt(w * w + x * x + y * y + z * z);
    w *= n, x *= n, y *= n, z *= n;
    M3 r;
    r.m[0][0] = 1 - 2 * (y * y + z * z), r.m[0][1] = 2 * (x * y - w * z), r.m[0][2] = 2 * (x * z + w * y);
    r.m[1][0] = 2 * (x * y + w * z), r.m[1][1] = 1 - 2 * (x * x + z * z), r.m[1][2] = 2 * (y * z - w * x);
    r.m[2][0] = 2 * (x * z - w * y), r.m[2][1] = 2 * (y * z + w * x), r.m[2][2] = 1 - 2 * (x * x + y * y);
    return r;
}
M3 mul(const M3& a, const M3& b) noexcept {
    M3 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    return r;
}
M3 tr(const M3& a) noexcept {
    M3 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[j][i];
    return r;
}
M3 cross_mat_d(const std::array<double, 3>& v) noexcept { // [v]x
    M3 r;
    r.m[0][1] = -v[2], r.m[0][2] = v[1], r.m[1][0] = v[2], r.m[1][2] = -v[0], r.m[2][0] = -v[1], r.m[2][1] = v[0];
    return r;
}
using M6 = std::array<std::array<double, 6>, 6>;
// Cholesky factor of a symmetric positive definite 6x6 in place (lower triangle holds L).
void chol6(M6& a) noexcept {
    for (int j = 0; j < 6; ++j) {
        double d = a[j][j];
        for (int k = 0; k < j; ++k) d -= a[j][k] * a[j][k];
        d = std::sqrt(std::max(d, 1e-300));
        a[j][j] = d;
        const double id = 1.0 / d;
        for (int i = j + 1; i < 6; ++i) {
            double v = a[i][j];
            for (int k = 0; k < j; ++k) v -= a[i][k] * a[j][k];
            a[i][j] = v * id;
        }
    }
}
// Solves L y = b (forward) and L^T y = b (backward) in place.
void lsolve(const M6& L, double* b) noexcept {
    for (int i = 0; i < 6; ++i) {
        double v = b[i];
        for (int k = 0; k < i; ++k) v -= L[i][k] * b[k];
        b[i] = v / L[i][i];
    }
}
void ltsolve(const M6& L, double* b) noexcept {
    for (int i = 5; i >= 0; --i) {
        double v = b[i];
        for (int k = i + 1; k < 6; ++k) v -= L[k][i] * b[k];
        b[i] = v / L[i][i];
    }
}
using V6 = std::array<double, 6>;
V6 mtv(const M6& a, const V6& v) noexcept {
    V6 r{};
    for (int i = 0; i < 6; ++i)
        for (int j = 0; j < 6; ++j) r[j] += a[i][j] * v[i];
    return r;
}
} // namespace

double rod_bending_stiffness(const RodSettings& s) noexcept {
    const double r = 0.5 * double(s.thickness) * double(s.thickness_scale);
    return double(s.young_modulus) * std::numbers::pi * r * r * r * r / 4.0;
}

double rod_cantilever_sag(const RodSettings& s, double length) noexcept {
    const double r = 0.5 * double(s.thickness) * double(s.thickness_scale);
    const double w = double(s.density) * std::numbers::pi * r * r * std::sqrt(math::dot(s.gravity, s.gravity));
    const double ei = rod_bending_stiffness(s);
    return ei > 0 ? w * length * length * length * length / (8.0 * ei) : 0.0;
}

void RodSim::reset(const Layer& layer, const Attachment& at) { reset(layer, std::span<const Attachment>(&at, 1)); }

void RodSim::reset(const Layer& layer, std::span<const Attachment> roots) {
    guides_ = static_cast<std::uint32_t>(layer.guides.size());
    per_ = guides_ ? static_cast<std::uint32_t>(layer.guides[0].points.size()) : 0;
    if (per_ < 2) guides_ = 0, per_ = 0;
    const std::size_t segs = per_ ? per_ - 1 : 0;
    rest_.clear(), rest_q_.clear(), darboux_.clear(), rest_len_.clear(), tie_.clear();
    time_ = 0;
    phase_.assign(guides_, 0.0f);
    for (std::uint32_t g = 0; g < guides_; ++g) phase_[g] = static_cast<float>((g * 2654435761u) >> 8) * (6.2831853f / 16777216.0f);
    rest_.reserve(std::size_t(guides_) * per_);
    for (std::uint32_t g = 0; g < guides_; ++g) {
        const Guide& gd = layer.guides[g];
        for (std::uint32_t j = 0; j < per_; ++j) rest_.push_back(j < gd.points.size() ? gd.points[j] : gd.points.back());
        tie_.push_back(std::min(gd.tie, per_ - 1));
    }
    rest_len_.assign(std::size_t(guides_) * segs, 0.0f);
    normal_.assign(guides_, Vec3{0, 1, 0});
    for (std::uint32_t g = 0; g < guides_; ++g) {
        normal_[g] = layer.guides[g].normal;
        const Vec3* p = rest_.data() + std::size_t(g) * per_;
        // Coincident points (a padded guide) keep the previous direction and a tiny length.
        for (std::size_t i = 0; i < segs; ++i) rest_len_[std::size_t(g) * segs + i] = std::max(len(p[i + 1] - p[i]), 1e-6f);
    }
    frames_of(rest_, rest_q_, darboux_);
    groomed_darboux_ = darboux_;
    posed_ = false;
    groomed_rest_.clear(), groomed_rest_q_.clear(), settled_darboux_.clear();
    material_key_ = -1.0f;
    snap(roots);
}

// Material frames and rest Darboux vectors of guide-major points: the first segment's frame from
// the root normal, the rest parallel-transported.
void RodSim::frames_of(std::span<const Vec3> pts, std::vector<Quat>& q, std::vector<Quat>& d) const {
    const std::size_t segs = per_ ? per_ - 1 : 0;
    q.assign(std::size_t(guides_) * segs, Quat{});
    d.assign(std::size_t(guides_) * segs, Quat{});
    for (std::uint32_t g = 0; g < guides_; ++g) {
        const Vec3* p = pts.data() + std::size_t(g) * per_;
        const std::size_t sb = std::size_t(g) * segs;
        const Vec3 nrm = normal_[g];
        Vec3 prev_t{};
        for (std::size_t i = 0; i < segs; ++i) {
            const Vec3 t = unit(p[i + 1] - p[i], i ? prev_t : unit(nrm));
            if (i == 0) {
                Vec3 n = nrm - t * math::dot(nrm, t);
                if (len(n) < 1e-6f) n = std::abs(t.y) < 0.9f ? math::cross(t, Vec3{0, 1, 0}) : math::cross(t, Vec3{1, 0, 0});
                n = unit(n);
                q[sb] = from_frame(n, math::cross(t, n), t);
            } else {
                q[sb + i] = math::normalize(from_to(prev_t, t) * q[sb + i - 1]);
                d[sb + i] = q[sb + i - 1].conjugate() * q[sb + i];
            }
            prev_t = t;
        }
    }
}

bool RodSim::set_pose(std::span<const Vec3> pose) {
    if (pose.empty()) {
        if (posed_) {
            rest_ = groomed_rest_, rest_q_ = groomed_rest_q_, darboux_ = settled_darboux_;
            posed_ = false;
        }
        return true;
    }
    if (pose.size() != std::size_t(guides_) * per_ || per_ < 2) return false;
    if (!posed_) groomed_rest_ = rest_, groomed_rest_q_ = rest_q_, settled_darboux_ = darboux_, posed_ = true;
    rest_.assign(pose.begin(), pose.end());
    std::vector<Quat> d;
    frames_of(rest_, rest_q_, d);
    // Keep settle_rest's sag offsets (in the Darboux vectors' imaginary parts).
    for (std::size_t i = 0; i < d.size(); ++i) {
        const Quat a = d[i], sd = settled_darboux_[i], gd = groomed_darboux_[i];
        // Compare like with like: a Darboux quaternion and its negation are the same rotation.
        const float sa = a.w < 0 ? -1.0f : 1.0f, ss = sd.w < 0 ? -1.0f : 1.0f, sg = gd.w < 0 ? -1.0f : 1.0f;
        Vec3 im{a.x * sa + sd.x * ss - gd.x * sg, a.y * sa + sd.y * ss - gd.y * sg, a.z * sa + sd.z * ss - gd.z * sg};
        const float n2 = math::dot(im, im);
        if (n2 >= 0.99f) im = im * std::sqrt(0.99f / n2);
        const float w = std::sqrt(std::max(0.0f, 1.0f - math::dot(im, im)));
        darboux_[i] = a.w < 0 ? Quat{-im.x, -im.y, -im.z, -w} : Quat{im.x, im.y, im.z, w};
    }
    return true;
}

void RodSim::snap(const Attachment& at) { snap(std::span<const Attachment>(&at, 1)); }

void RodSim::snap(std::span<const Attachment> roots) {
    at_.assign(roots.begin(), roots.end());
    if (at_.empty() || (at_.size() != 1 && at_.size() != guides_)) at_.assign(1, Attachment{});
    from_ = at_;
    const std::size_t segs = per_ ? per_ - 1 : 0;
    pos_.resize(rest_.size());
    q_.resize(rest_q_.size());
    for (std::size_t g = 0; g < guides_; ++g) {
        const Attachment& a = to_of(g);
        for (std::uint32_t j = 0; j < per_; ++j) pos_[g * per_ + j] = place(a, rest_[g * per_ + j]);
        for (std::size_t i = 0; i < segs; ++i) q_[g * segs + i] = math::normalize(a.rotation * rest_q_[g * segs + i]);
    }
    prev_ = pos_;
    qprev_ = q_;
    vel_.assign(pos_.size(), Vec3{});
    omega_.assign(q_.size(), Vec3{});
    lambda_s_.assign(q_.size() * 3, 0.0f);
    lambda_b_.assign(q_.size() * 3, 0.0f);
    has_at_ = true;
    stats_ = {};
    stats_.guides = guides_;
    stats_.points = static_cast<std::uint32_t>(pos_.size());
}

void RodSim::build_material(const RodSettings& s) {
    const float key = s.young_modulus * 1e-9f + s.shear_modulus * 1.7e-9f + s.density * 1e-3f + s.thickness * 1e4f +
                      s.tip_thickness * 3.1f + s.thickness_scale * 7.3f;
    if (key == material_key_) return;
    material_key_ = key;
    const std::size_t segs = per_ - 1;
    w_.assign(pos_.size(), 0.0f);
    wq_.assign(q_.size(), 0.0f), wqa_.assign(q_.size(), 0.0f);
    alpha_stretch_.assign(q_.size(), 0.0f), alpha_shear_.assign(q_.size(), 0.0f);
    alpha_bend_.assign(q_.size(), 0.0f), alpha_twist_.assign(q_.size(), 0.0f);
    std::vector<float> mass(per_), inertia(segs);
    const double E = std::max(double(s.young_modulus), 1.0), G = std::max(double(s.shear_modulus), 1.0);
    const double rho = std::max(double(s.density), 1e-3);
    for (std::size_t g = 0; g < guides_; ++g) {
        std::fill(mass.begin(), mass.end(), 0.0f);
        const std::size_t sb = g * segs;
        for (std::size_t i = 0; i < segs; ++i) {
            const double u = (double(i) + 0.5) / double(segs);
            const double d = double(s.thickness) * double(s.thickness_scale) * (1.0 + (double(s.tip_thickness) - 1.0) * u);
            const double r = std::max(0.5 * d, 1e-7);
            const double A = std::numbers::pi * r * r, I = std::numbers::pi * r * r * r * r / 4.0;
            const double l = rest_len_[sb + i];
            const double m = rho * A * l;
            mass[i] += float(0.5 * m), mass[i + 1] += float(0.5 * m);
            const double irot = m * (l * l / 12.0 + r * r / 4.0);
            wq_[sb + i] = float(1.0 / (irot));
            wqa_[sb + i] = float(1.0 / (m * r * r / 2.0));
            alpha_stretch_[sb + i] = float(1.0 / (E * A * l));
            alpha_shear_[sb + i] = float(1.0 / (G * A * l));
            // The joint between segment i - 1 and i, with their mean length and section.
            if (i > 0) {
                const double lb = 0.5 * (l + rest_len_[sb + i - 1]);
                const double up = (double(i) - 0.5) / double(segs);
                const double dp = double(s.thickness) * double(s.thickness_scale) * (1.0 + (double(s.tip_thickness) - 1.0) * up);
                const double rp = std::max(0.5 * dp, 1e-7);
                const double Ip = std::numbers::pi * rp * rp * rp * rp / 4.0;
                const double Im = 0.5 * (I + Ip);
                alpha_bend_[sb + i] = float(1.0 / (E * Im * lb));
                alpha_twist_[sb + i] = float(1.0 / (G * 2.0 * Im * lb));
            }
        }
        for (std::uint32_t j = 0; j < per_; ++j) w_[g * per_ + j] = mass[j] > 0 ? 1.0f / mass[j] : 0.0f;
    }
}

void RodSim::step(float dt, const Attachment& at, const RodSettings& s, std::span<const Sphere> spheres, std::span<const Capsule> capsules,
                  jobs::JobSystem* jobs) {
    step(dt, std::span<const Attachment>(&at, 1), s, spheres, capsules, jobs);
}

void RodSim::step(float dt, std::span<const Attachment> roots, const RodSettings& s, std::span<const Sphere> spheres,
                  std::span<const Capsule> capsules, jobs::JobSystem* jobs) {
    if (guides_ == 0 || !(dt > 0)) return;
    if (!has_at_) snap(roots);
    // A root jump larger than the teleport distance resets to rest instead of whipping the hair.
    bool teleport = false;
    for (std::size_t g = 0; g < (roots.size() == 1 ? 1 : std::min<std::size_t>(roots.size(), guides_)); ++g)
        if (len(roots[g].position - to_of(g).position) > s.teleport_distance) teleport = true;
    if (teleport || (roots.size() != at_.size())) {
        snap(roots);
        stats_.reset = teleport;
        return;
    }
    from_ = at_;
    at_.assign(roots.begin(), roots.end());
    build_material(s);
    const std::uint32_t per60 = std::max(s.substeps, 1u);
    const std::uint32_t n = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::ceil(dt * 60.0f * float(per60) - 1e-3f)));
    const float h = dt / float(n);
    for (std::uint32_t k = 0; k < n; ++k) {
        const float a0 = float(k) / float(n), a1 = float(k + 1) / float(n);
        const float t = time_ + h * float(k + 1);
        auto run = [&](std::size_t g0, std::size_t g1) { substep(h, t, s, a0, a1, spheres, capsules, g0, g1); };
        if (jobs && guides_ >= 64)
            jobs->parallel_for(0, guides_, 32, run);
        else
            run(0, guides_);
    }
    time_ += dt;
    // Stats.
    const std::size_t segs = per_ - 1;
    stats_.substeps = n;
    stats_.reset = false;
    float stretch = 0, pen = 0, bend = 0;
    for (std::size_t g = 0; g < guides_; ++g)
        for (std::size_t i = 0; i < segs; ++i) {
            const std::size_t si = g * segs + i;
            stretch = std::max(stretch, std::abs(len(pos_[g * per_ + i + 1] - pos_[g * per_ + i]) / rest_len_[si] - 1.0f));
            if (i > 0) {
                const Quat om = q_[si - 1].conjugate() * q_[si];
                const Quat r = darboux_[si];
                const float dm = (om.x - r.x) * (om.x - r.x) + (om.y - r.y) * (om.y - r.y) + (om.z - r.z) * (om.z - r.z) + (om.w - r.w) * (om.w - r.w);
                const float dp = (om.x + r.x) * (om.x + r.x) + (om.y + r.y) * (om.y + r.y) + (om.z + r.z) * (om.z + r.z) + (om.w + r.w) * (om.w + r.w);
                bend = std::max(bend, 2.0f * std::sqrt(std::min(dm, dp)));
            }
        }
    for (std::size_t i = 0; i < pos_.size(); ++i) {
        for (const Sphere& c : spheres) pen = std::max(pen, c.radius - len(pos_[i] - c.centre));
        for (const Capsule& c : capsules) {
            const Vec3 ab = c.b - c.a;
            const float t = std::clamp(math::dot(pos_[i] - c.a, ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
            pen = std::max(pen, c.radius - len(pos_[i] - (c.a + ab * t)));
        }
    }
    stats_.max_stretch = stretch;
    stats_.max_penetration = std::max(pen, 0.0f);
    stats_.max_bend_error = bend;
}

void RodSim::substep(float h, float now, const RodSettings& s, float a0, float a1, std::span<const Sphere> spheres, std::span<const Capsule> capsules,
                     std::size_t g0, std::size_t g1) {
    (void)a0;
    const std::size_t segs = per_ - 1;
    const float keep = std::exp(-std::max(s.damping, 0.0f) * h);
    const float drag = 1.0f - std::exp(-std::max(s.drag, 0.0f) * h);
    const float vmax = s.max_speed;
    const float bend_keep = std::pow(1.0f - std::clamp(s.bend_damping, 0.0f, 0.999f), h * 60.0f);
    const float margin = s.collision_margin;
    const float fric = std::clamp(s.friction, 0.0f, 1.0f);
    const float ih2 = 1.0f / (h * h);
    const std::uint32_t iters = std::max(s.iterations, 1u);
    // Wind: per-guide gusts and the eddy field, as GuideSim (ADR-1913).
    const bool windy = math::dot(s.wind, s.wind) > 0;
    const bool gusty = windy && s.wind_turbulence > 0 && phase_.size() == guides_;
    const bool eddies = windy && s.wind_eddy > 0 && s.wind_eddy_scale > 0;
    SimSettings air;
    air.wind = s.wind, air.wind_eddy = s.wind_eddy, air.wind_eddy_scale = s.wind_eddy_scale;
    const Vec3 side = windy ? math::cross(unit(s.wind), Vec3{0, 1, 0}) : Vec3{};
    for (std::size_t g = g0; g < g1; ++g) {
        const Attachment to = blend(from_of(g), to_of(g), a1);
        const std::size_t pb = g * per_, sb = g * segs;
        const std::uint32_t tie = tie_[g];
        Vec3* x = pos_.data() + pb;
        Vec3* xp = prev_.data() + pb;
        Vec3* v = vel_.data() + pb;
        Quat* q = q_.data() + sb;
        Quat* qp = qprev_.data() + sb;
        Vec3* om = omega_.data() + sb;
        const float* w = w_.data() + pb;
        const float* wq = wq_.data() + sb;
        // Pinned points 0..tie and the clamped root segments (both ends pinned, and always the
        // first: a follicle holds the hair's direction).
        for (std::uint32_t j = 0; j <= tie; ++j) x[j] = xp[j] = place(to, rest_[pb + j]), v[j] = {};
        const std::size_t clamp_segs = std::max<std::size_t>(1, tie);
        for (std::size_t i = 0; i < clamp_segs && i < segs; ++i) q[i] = qp[i] = math::normalize(to.rotation * rest_q_[sb + i]), om[i] = {};
        Vec3 gust = s.wind;
        if (gusty) {
            const float ph = phase_[g];
            const float gm = 1.0f + s.wind_turbulence * (0.6f * std::sin(1.7f * now + ph) + 0.4f * std::sin(4.3f * now + 2.1f * ph));
            gust = s.wind * gm + side * (len(s.wind) * s.wind_turbulence * 0.3f * std::sin(2.9f * now + 1.3f * ph));
        }
        // Predict.
        for (std::uint32_t j = tie + 1; j < per_; ++j) {
            // Damping and drag act on the motion carried in, then gravity is added: damping the
            // gravity increment too would carry only part of the weight at rest (statics off by
            // the per-substep damping, 8% at the defaults).
            Vec3 vj = v[j] * keep;
            const Vec3 wj = eddies ? gust + (wind_at(air, x[j], now) - s.wind) : gust;
            vj = vj + (wj - vj) * drag;
            vj = vj + s.gravity * h;
            const float sp = len(vj);
            if (sp > vmax) vj = vj * (vmax / sp);
            xp[j] = x[j];
            x[j] = x[j] + vj * h;
        }
        for (std::size_t i = clamp_segs; i < segs; ++i) {
            om[i] = om[i] * keep;
            qp[i] = q[i];
            q[i] = math::normalize(add(q[i], pure(om[i]) * q[i], 0.5f * h));
        }
        float* ls = lambda_s_.data() + sb * 3;
        float* lb_ = lambda_b_.data() + sb * 3;
        std::fill(ls, ls + segs * 3, 0.0f), std::fill(lb_, lb_ + segs * 3, 0.0f);
        // Each iteration is one Newton step of the XPBD system for the whole strand, solved
        // directly: a chain couples segment k only to k - 1 and k + 1, so with one 6-row block per
        // segment (its stretch-shear and the bend-twist of the joint after it) J W J^T + alpha~ is
        // block tridiagonal and block-Thomas solves it exactly in O(segments) (Deul, Kugelstadt and
        // Bender 2018 solve the same chain directly for stiff rods). Gauss-Seidel XPBD needs
        // thousands of sweeps to converge GPa hair; this converges in one or two.
        // The blocks are assembled in closed form. With u = R^T (x1 - x0) / l (the tangent in the
        // segment's frame), W = R diag(g) R^T (g = the frame's inverse inertia) and the identity
        // R^T [t]x = [u]x R^T, every product of Jacobians reduces to diag(g), [u]x and one relative
        // rotation Q_k = R_k+1^T R_k per joint (ADR-1914): no general 3x3 products but Q.
        thread_local std::vector<M3> R, Q;
        thread_local std::vector<std::array<double, 3>> U, G;
        thread_local std::vector<M6> D, B;
        thread_local std::vector<V6> rr;
        R.resize(segs), Q.resize(segs), U.resize(segs), G.resize(segs);
        D.resize(segs), B.resize(segs), rr.resize(segs);
        const float* wqa = wqa_.data() + sb;
        auto wpt = [&](std::size_t j) { return j <= tie ? 0.0 : double(w[j]); };
        auto lb_of = [&](std::size_t k) { return 0.5 * (double(rest_len_[sb + k]) + double(rest_len_[sb + k + 1])); };
        for (std::uint32_t it = 0; it < iters; ++it) {
            for (std::size_t k = 0; k < segs; ++k) {
                const double l = rest_len_[sb + k];
                R[k] = rot_of_d(q[k]);
                G[k] = k < clamp_segs ? std::array<double, 3>{0, 0, 0} : std::array<double, 3>{double(wq[k]), double(wq[k]), double(wqa[k])};
                const Vec3 tv = (x[k + 1] - x[k]) * float(1.0 / l);
                const M3& Rk = R[k];
                std::array<double, 3>& u = U[k];
                for (int i = 0; i < 3; ++i) u[i] = Rk.m[0][i] * tv.x + Rk.m[1][i] * tv.y + Rk.m[2][i] * tv.z;
                const float* lam = ls + k * 3;
                const double as = alpha_shear_[sb + k] * double(ih2), ast = alpha_stretch_[sb + k] * double(ih2);
                // Stretch-shear residual in the material frame: R^T (x1 - x0) / l - e3.
                V6& r = rr[k];
                r[0] = -(u[0] + as * lam[0]), r[1] = -(u[1] + as * lam[1]), r[2] = -((u[2] - 1.0) + ast * lam[2]);
                if (k + 1 < segs) {
                    const double lb = lb_of(k);
                    // Bend-twist residual: the Darboux vector (2 / lb) Im(conj(q_k) q_k+1) minus rest,
                    // taking the quaternion sign nearest the rest value.
                    const Quat omg = q[k].conjugate() * q[k + 1];
                    const Quat rd = darboux_[sb + k + 1];
                    const float sg = dot4(omg, rd) >= 0 ? 1.0f : -1.0f;
                    const double kk = 2.0 / lb;
                    const double cb[3] = {kk * (sg * omg.x - rd.x), kk * (sg * omg.y - rd.y), kk * (sg * omg.z - rd.z)};
                    const float* lj = lb_ + (k + 1) * 3;
                    const double ab = alpha_bend_[sb + k + 1] * double(ih2), atw = alpha_twist_[sb + k + 1] * double(ih2);
                    r[3] = -(cb[0] + ab * lj[0]), r[4] = -(cb[1] + ab * lj[1]), r[5] = -(cb[2] + atw * lj[2]);
                } else {
                    r[3] = r[4] = r[5] = 0.0;
                }
            }
            for (std::size_t k = 0; k + 1 < segs; ++k) Q[k] = mul(tr(R[k + 1]), R[k]);
            for (std::size_t k = 0; k < segs; ++k) {
                const double l = rest_len_[sb + k];
                const std::array<double, 3>& gk = G[k];
                const M3 ux = cross_mat_d(U[k]);
                M6& d = D[k];
                d = M6{};
                const double wp = (wpt(k) + wpt(k + 1)) / (l * l);
                const double as = alpha_shear_[sb + k] * double(ih2), ast = alpha_stretch_[sb + k] * double(ih2);
                // Stretch-shear: (w0 + w1) / l^2 I + [u]x diag(g) [u]x^T + alpha.
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j)
                        d[i][j] = ux.m[i][0] * gk[0] * ux.m[j][0] + ux.m[i][1] * gk[1] * ux.m[j][1] + ux.m[i][2] * gk[2] * ux.m[j][2];
                d[0][0] += wp + as, d[1][1] += wp + as, d[2][2] += wp + ast;
                if (k + 1 < segs) {
                    const double lb = lb_of(k), ilb = 1.0 / lb;
                    // Stretch-shear with the next bend: -[u]x diag(g) / lb.
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j) d[i][3 + j] = d[3 + j][i] = -ux.m[i][j] * gk[j] * ilb;
                    // Bend-twist: (diag(g_k) + Q^T diag(g_k+1) Q) / lb^2 + alpha.
                    const M3& Qk = Q[k];
                    const std::array<double, 3>& gn = G[k + 1];
                    const double il2 = ilb * ilb;
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j)
                            d[3 + i][3 + j] = (Qk.m[0][i] * gn[0] * Qk.m[0][j] + Qk.m[1][i] * gn[1] * Qk.m[1][j] + Qk.m[2][i] * gn[2] * Qk.m[2][j]) * il2;
                    const double ab = alpha_bend_[sb + k + 1] * double(ih2), atw = alpha_twist_[sb + k + 1] * double(ih2);
                    d[3][3] += gk[0] * il2 + ab, d[4][4] += gk[1] * il2 + ab, d[5][5] += gk[2] * il2 + atw;
                    // Coupling of block k + 1 (rows) with block k (columns).
                    M6& o = B[k];
                    o = M6{};
                    const double l1 = rest_len_[sb + k + 1];
                    const double cx = -wpt(k + 1) / (l1 * l);
                    const M3 ux1 = cross_mat_d(U[k + 1]);
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j) {
                            o[i][j] = cx * Qk.m[i][j]; // Jxa_k+1 W Jxb_k^T = -w / (l_k+1 l_k) Q
                            // Jw_k+1 W_k+1 Jbb_k^T = [u_k+1]x diag(g_k+1) Q / lb
                            o[i][3 + j] = (ux1.m[i][0] * gn[0] * Qk.m[0][j] + ux1.m[i][1] * gn[1] * Qk.m[1][j] + ux1.m[i][2] * gn[2] * Qk.m[2][j]) * ilb;
                        }
                    if (k + 2 < segs) { // Jba_k+1 W_k+1 Jbb_k^T = -diag(g_k+1) Q / (lb_k+1 lb_k)
                        const double cb = -ilb / lb_of(k + 1);
                        for (int i = 0; i < 3; ++i)
                            for (int j = 0; j < 3; ++j) o[3 + i][3 + j] = cb * gn[i] * Qk.m[i][j];
                    }
                } else {
                    d[3][3] = d[4][4] = d[5][5] = 1.0;
                }
            }
            // Block-Thomas with Cholesky blocks: D_k -= (B L^-T)(B L^-T)^T, r_k -= (B L^-T)(L^-1 r),
            // then back substitution; D[k] becomes its factor L_k and rr[k] its forward-solved rhs.
            for (std::size_t k = 0; k < segs; ++k) {
                if (k > 0) {
                    // X = B_{k-1} L^-T: row i of X solves L x = (row i of B).
                    M6 X = B[k - 1];
                    for (auto& row : X) lsolve(D[k - 1], row.data());
                    for (int i = 0; i < 6; ++i) {
                        double t = 0;
                        for (int m = 0; m < 6; ++m) t += X[i][m] * rr[k - 1][m];
                        rr[k][i] -= t;
                        for (int j = 0; j <= i; ++j) {
                            double acc = 0;
                            for (int m = 0; m < 6; ++m) acc += X[i][m] * X[j][m];
                            D[k][i][j] -= acc;
                            if (j != i) D[k][j][i] = D[k][i][j];
                        }
                    }
                }
                chol6(D[k]);
                lsolve(D[k], rr[k].data());
            }
            // rr[k] now holds L_k^-1 r'_k; back substitution: y_k = L^-T (L^-1 r'_k) - D^-1 B_k^T y_k+1.
            for (std::size_t k = segs; k-- > 0;) {
                if (k + 1 < segs) {
                    V6 u = mtv(B[k], rr[k + 1]);
                    lsolve(D[k], u.data());
                    for (int i = 0; i < 6; ++i) rr[k][i] -= u[i];
                }
                ltsolve(D[k], rr[k].data());
            }
            // Apply: dx = W J^T dlambda.
            thread_local std::vector<std::array<double, 3>> dx, dw;
            dx.assign(per_, {0, 0, 0}), dw.assign(segs, {0, 0, 0});
            for (std::size_t k = 0; k < segs; ++k) {
                const double* y = rr[k].data();
                const M3& Rk = R[k];
                const std::array<double, 3>& u = U[k];
                const double l = rest_len_[sb + k];
                // dx = W J^T y: Jxa^T y = -R y / l, Jxb^T y = R y / l; Jw^T y = R (y x u);
                // Jba^T y' = -R y' / lb, Jbb^T y' = R y' / lb (both in segment k's frame).
                const double il = 1.0 / l;
                const double ry[3] = {y[0] * il, y[1] * il, y[2] * il};
                double rw[3] = {y[1] * u[2] - y[2] * u[1], y[2] * u[0] - y[0] * u[2], y[0] * u[1] - y[1] * u[0]};
                double rb[3] = {0, 0, 0};
                if (k + 1 < segs) {
                    const double ilb = 1.0 / lb_of(k);
                    rb[0] = y[3] * ilb, rb[1] = y[4] * ilb, rb[2] = y[5] * ilb;
                    rw[0] -= rb[0], rw[1] -= rb[1], rw[2] -= rb[2];
                }
                for (int i = 0; i < 3; ++i) {
                    const double px = Rk.m[i][0] * ry[0] + Rk.m[i][1] * ry[1] + Rk.m[i][2] * ry[2];
                    dx[k][i] -= px, dx[k + 1][i] += px;
                    dw[k][i] += Rk.m[i][0] * rw[0] + Rk.m[i][1] * rw[1] + Rk.m[i][2] * rw[2];
                    if (k + 1 < segs) dw[k + 1][i] += Rk.m[i][0] * rb[0] + Rk.m[i][1] * rb[1] + Rk.m[i][2] * rb[2];
                }
                float* lam = ls + k * 3;
                lam[0] += float(y[0]), lam[1] += float(y[1]), lam[2] += float(y[2]);
                if (k + 1 < segs) {
                    float* lj = lb_ + (k + 1) * 3;
                    lj[0] += float(y[3]), lj[1] += float(y[4]), lj[2] += float(y[5]);
                }
            }
            for (std::size_t j = tie + 1; j < per_; ++j) {
                const double wj = w[j];
                x[j] = x[j] + Vec3{float(wj * dx[j][0]), float(wj * dx[j][1]), float(wj * dx[j][2])};
            }
            for (std::size_t k = clamp_segs; k < segs; ++k) {
                // W dw = R diag(g) R^T dw.
                const M3& Rk = R[k];
                const std::array<double, 3>& gk = G[k];
                const double* dk = dw[k].data();
                double m3[3];
                for (int i = 0; i < 3; ++i) m3[i] = gk[i] * (Rk.m[0][i] * dk[0] + Rk.m[1][i] * dk[1] + Rk.m[2][i] * dk[2]);
                const Vec3 dom{float(Rk.m[0][0] * m3[0] + Rk.m[0][1] * m3[1] + Rk.m[0][2] * m3[2]),
                               float(Rk.m[1][0] * m3[0] + Rk.m[1][1] * m3[1] + Rk.m[1][2] * m3[2]),
                               float(Rk.m[2][0] * m3[0] + Rk.m[2][1] * m3[1] + Rk.m[2][2] * m3[2])};
                q[k] = math::normalize(add(q[k], pure(dom) * q[k], 0.5f));
            }
        }
        // Collisions, then velocities from the positions (friction removes tangential motion).
        // A contact alternates with the segment length (as the guide solver does), and once one
        // point has been pushed every point after it keeps its segment length to its parent, so a
        // strand that starts in a collider bends around it instead of stretching to escape it.
        bool fix_len = false;
        for (std::uint32_t j = tie + 1; j < per_; ++j) {
            Vec3 nrm{};
            bool hit = false;
            const float lj = rest_len_[sb + j - 1];
            if (fix_len) x[j] = x[j - 1] + unit(x[j] - x[j - 1]) * lj;
            // Contact last: a draped strand may stretch a fraction of a millimetre rather than sink.
            for (int pass = 0; pass < 4; ++pass) {
                bool push = false;
                for (const Sphere& c : spheres) {
                    Vec3 nn;
                    if (push_out(x[j], c.centre, c.radius + margin, nn)) push = true, nrm = nn;
                }
                for (const Capsule& c : capsules) {
                    const Vec3 ab = c.b - c.a;
                    const float t = std::clamp(math::dot(x[j] - c.a, ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
                    Vec3 nn;
                    if (push_out(x[j], c.a + ab * t, c.radius + margin, nn)) push = true, nrm = nn;
                }
                if (field_) {
                    const Attachment& fa = field_at_;
                    const float sc = fa.scale > 1e-6f ? fa.scale : 1.0f;
                    const Vec3 l = fa.rotation.conjugate().rotate(x[j] - fa.position) * (1.0f / sc);
                    const Vec3 lo = field_->lo(), hi = field_->hi();
                    const float grow = margin / sc;
                    if (l.x >= lo.x - grow && l.y >= lo.y - grow && l.z >= lo.z - grow && l.x <= hi.x + grow && l.y <= hi.y + grow &&
                        l.z <= hi.z + grow) {
                        Vec3 gr;
                        const float d = field_->sample(l, &gr) * sc;
                        const float gl = len(gr);
                        if (d < margin && gl > 1e-12f) {
                            const Vec3 nn = fa.rotation.rotate(gr * (1.0f / gl));
                            x[j] = x[j] + nn * (margin - d);
                            push = true, nrm = nn;
                        }
                    }
                }
                if (!push) break;
                hit = true, fix_len = true;
                if (pass == 3) break;
                const Vec3 before = x[j];
                x[j] = x[j - 1] + unit(x[j] - x[j - 1]) * lj;
                if (math::dot(x[j] - before, x[j] - before) <= 1e-14f) break;
            }
            Vec3 vj = (x[j] - xp[j]) * (1.0f / h);
            if (hit) {
                const Vec3 vn = nrm * math::dot(vj, nrm);
                vj = vn + (vj - vn) * (1.0f - fric);
                if (math::dot(vj, nrm) < 0) vj = vj - nrm * math::dot(vj, nrm);
            }
            v[j] = vj;
        }
        for (std::size_t i = clamp_segs; i < segs; ++i) {
            Quat d = q[i] * qp[i].conjugate();
            if (d.w < 0) d = {-d.x, -d.y, -d.z, -d.w};
            om[i] = im(d) * (2.0f / h);
        }
        // Bend damping: neighbouring frames lose part of their relative spin.
        if (bend_keep < 1.0f)
            for (std::size_t i = clamp_segs + 1; i < segs; ++i) {
                const Vec3 mean = (om[i] + om[i - 1]) * 0.5f;
                om[i] = mean + (om[i] - mean) * bend_keep;
                om[i - 1] = mean + (om[i - 1] - mean) * bend_keep;
            }
    }
}

void RodSim::set_state(std::span<const Vec3> positions, std::span<const Vec3> velocities, bool turn_frames) noexcept {
    if (positions.size() != pos_.size() || velocities.size() != vel_.size()) return;
    const std::size_t segs = per_ > 0 ? per_ - 1 : 0;
    for (std::size_t g = 0; g < guides_; ++g) {
        const std::size_t tie = tie_[g];
        for (std::size_t j = tie + 1; j < per_; ++j) {
            const std::size_t i = g * per_ + j;
            pos_[i] = positions[i], vel_[i] = velocities[i];
        }
        // A free segment whose edge moved turns its frame with it (ADR-1915): with d3 left on the
        // old edge, the stiff stretch-shear constraint would pull the points straight back.
        for (std::size_t k = std::max<std::size_t>(1, tie); turn_frames && k < segs; ++k) {
            const std::size_t i = g * per_ + k;
            const Vec3 e = pos_[i + 1] - pos_[i];
            const float el = len(e);
            if (!(el > 0)) continue;
            Quat& qk = q_[g * segs + k];
            const Vec3 d3 = qk.rotate({0, 0, 1}), t = e * (1.0f / el);
            if (math::dot(d3, t) > 1.0f - 1e-7f) continue;
            qk = math::normalize(from_to(d3, t) * qk);
        }
    }
}

float RodSim::settle_rest(const RodSettings& s) {
    if (guides_ == 0 || per_ < 3) return 0.0f;
    (void)set_pose({}); // the groomed shape is the one that is settled (ADR-1917)
    material_key_ = -1.0f;
    build_material(s);
    darboux_ = groomed_darboux_;
    const std::size_t segs = per_ - 1;
    float worst = 0;
    for (std::size_t g = 0; g < guides_; ++g) {
        const Vec3* x = rest_.data() + g * per_;
        const std::size_t sb = g * segs;
        const std::uint32_t tie = tie_[g];
        const std::size_t clamp_segs = std::max<std::size_t>(1, tie);
        // Gravity torque of everything beyond point k about it, from the tip in: tau_k =
        // tau_k+1 + (x_k+1 - x_k) x F_k+1, with F the weight beyond and at k + 1.
        Vec3 force{}, tau{};
        for (std::size_t k = segs; k >= 1; --k) {
            if (k < segs) {
                force = force + s.gravity * (w_[g * per_ + k + 1] > 0 ? 1.0f / w_[g * per_ + k + 1] : 0.0f);
                tau = tau + math::cross(x[k + 1] - x[k], force);
            }
            if (k < clamp_segs || k >= segs) continue;
            // Joint k sits at x_k between segments k-1 and k; its moment in the frame of k-1.
            const Quat qa = rest_q_[sb + k - 1];
            const Vec3 ml = qa.conjugate().rotate(tau);
            const double lb = 0.5 * (double(rest_len_[sb + k - 1]) + double(rest_len_[sb + k]));
            const double ab = alpha_bend_[sb + k], at = alpha_twist_[sb + k];
            // C = (2 / lb)(Im(om) - Im(r)) with moment K C, K = 1 / (alpha lb): the rest value moves
            // so that the elastic moment at the groomed pose carries the weight beyond the joint.
            const double kb = 0.5 * lb * lb;
            const Quat r = darboux_[sb + k];
            Vec3 im_r{r.x, r.y, r.z};
            const Vec3 d{float(kb * ab * ml.x), float(kb * ab * ml.y), float(kb * at * ml.z)};
            im_r = im_r - d; // the elastic moment opposes the load
            const float n2 = math::dot(im_r, im_r);
            if (n2 >= 0.99f) im_r = im_r * std::sqrt(0.99f / n2);
            const float wv = std::sqrt(std::max(0.0f, 1.0f - math::dot(im_r, im_r))) * (r.w < 0 ? -1.0f : 1.0f);
            darboux_[sb + k] = Quat{im_r.x, im_r.y, im_r.z, wv};
            worst = std::max(worst, float(2.0 / lb) * len(d));
        }
    }
    return worst;
}

double RodSim::kinetic_energy() const noexcept {
    if (w_.size() != vel_.size()) return 0.0;
    double e = 0;
    for (std::size_t i = 0; i < vel_.size(); ++i)
        if (w_[i] > 0) e += 0.5 / double(w_[i]) * double(math::dot(vel_[i], vel_[i]));
    return e;
}

} // namespace gamut::groom
