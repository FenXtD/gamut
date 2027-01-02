// SPDX-License-Identifier: Apache-2.0
// Embodiment controller (EXPERIMENTAL, ADR-1311). See embody.hpp for the layer overview.
#include "gamut/embody/embody.hpp"

#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/gameplay.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace gamut::embody {

namespace {

constexpr float kPi = 3.14159265358979f;

bool finite(math::Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

math::Vec3 flat(math::Vec3 v, math::Vec3 up) { return v - up * math::dot(v, up); }

math::Quat from_to(math::Vec3 a, math::Vec3 b) {
    a = math::normalize(a);
    b = math::normalize(b);
    const float d = math::dot(a, b);
    if (d > 0.999999f) return {};
    if (d < -0.999999f) {
        math::Vec3 axis = math::cross({1, 0, 0}, a);
        if (math::length(axis) < 1e-3f) axis = math::cross({0, 1, 0}, a);
        return math::Quat::axis_angle(axis, kPi);
    }
    const math::Vec3 c = math::cross(a, b);
    return math::normalize(math::Quat{c.x, c.y, c.z, 1.0f + d});
}

// Rotation vector (axis * angle) of q, shortest way round.
math::Vec3 rotation_vector(math::Quat q) {
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    const math::Vec3 v{q.x, q.y, q.z};
    const float s = math::length(v);
    if (s < 1e-7f) return v * 2.0f;
    return v * (2.0f * std::atan2(s, q.w) / s);
}

// Twist of q about `axis` (swing-twist decomposition).
math::Quat twist_about(math::Quat q, math::Vec3 axis) {
    const math::Vec3 v{q.x, q.y, q.z};
    const math::Vec3 p = axis * math::dot(v, axis);
    const math::Quat t{p.x, p.y, p.z, q.w};
    const float l = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z + t.w * t.w);
    return l < 1e-6f ? math::Quat{} : math::Quat{t.x / l, t.y / l, t.z / l, t.w / l};
}

struct P2 {
    float x, y;
};

float cross2(P2 o, P2 a, P2 b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); }

// Andrew's monotone chain; returns the hull counter-clockwise.
std::vector<P2> hull(std::vector<P2> p) {
    std::sort(p.begin(), p.end(), [](P2 a, P2 b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    if (p.size() < 3) return p;
    std::vector<P2> h(2 * p.size());
    std::size_t k = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        while (k >= 2 && cross2(h[k - 2], h[k - 1], p[i]) <= 0) --k;
        h[k++] = p[i];
    }
    for (std::size_t i = p.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && cross2(h[k - 2], h[k - 1], p[i]) <= 0) --k;
        h[k++] = p[i];
    }
    h.resize(k - 1);
    return h;
}

float segment_distance(P2 q, P2 a, P2 b) {
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float l2 = dx * dx + dy * dy;
    const float t = l2 > 0 ? std::clamp(((q.x - a.x) * dx + (q.y - a.y) * dy) / l2, 0.0f, 1.0f) : 0.0f;
    const float ex = a.x + dx * t - q.x, ey = a.y + dy * t - q.y;
    return std::sqrt(ex * ex + ey * ey);
}

// Signed distance from q to a convex polygon (positive inside).
float signed_distance(P2 q, const std::vector<P2>& poly) {
    if (poly.empty()) return -1.0f;
    if (poly.size() == 1) return -std::hypot(q.x - poly[0].x, q.y - poly[0].y);
    float d = 1e30f;
    bool inside = poly.size() >= 3;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const P2 a = poly[i], b = poly[(i + 1) % poly.size()];
        d = std::min(d, segment_distance(q, a, b));
        if (cross2(a, b, q) < 0) inside = false;
    }
    return inside ? d : -d;
}

} // namespace

void MuscleFatigue::step(float drive, float dt, float fatigue_rate, float recovery_rate) {
    constexpr float kDevelop = 10.0f, kRelax = 10.0f; // L_D, L_R (1/s), Xia & Frey-Law 2008
    drive = std::clamp(std::isfinite(drive) ? drive : 0.0f, 0.0f, 1.0f);
    if (!std::isfinite(dt)) return; // ADR-1334
    const int sub = math::ceil_to_int(dt * kDevelop / 0.25f, 1, 4096);
    const float h = dt / static_cast<float>(sub);
    for (int s = 0; s < sub; ++s) {
        float c;
        if (active < drive) c = resting > drive - active ? kDevelop * (drive - active) : kDevelop * resting;
        else c = kRelax * (drive - active);
        const float da = c - fatigue_rate * active;
        const float df = fatigue_rate * active - recovery_rate * fatigued;
        const float dr = -c + recovery_rate * fatigued;
        active = std::max(0.0f, active + da * h);
        fatigued = std::max(0.0f, fatigued + df * h);
        resting = std::max(0.0f, resting + dr * h);
        const float sum = active + fatigued + resting;
        if (sum > 0) {
            active /= sum;
            fatigued /= sum;
            resting /= sum;
        } else {
            resting = 1;
        }
    }
}

Profile human_profile() { return {}; }

Profile quadruped_profile() {
    Profile p;
    p.species = "quadruped";
    p.reflex_latency = 0.06f; // shorter conduction paths in a smaller animal
    p.com_gain = 1.8f;
    p.trunk_kp = 1400.0f;
    p.trunk_kd = 120.0f;
    p.hip_margin = 0.02f;
    p.step_margin = -0.005f;
    p.max_hip_lean = 0.15f; // a horizontal trunk has little hip strategy
    p.step_duration = 0.22f;
    p.step_height = 0.06f;
    p.max_step = 0.6f;
    p.max_steps = 6;
    p.fall_tilt = 0.9f;
    p.fall_tone = 0.7f;
    p.protect_head_with_arms = false;
    p.tuck_head = true;
    p.brace_with_legs = true;
    return p;
}

const char* strategy_name(Strategy s) {
    switch (s) {
    case Strategy::Inactive: return "inactive";
    case Strategy::Ankle: return "ankle";
    case Strategy::Hip: return "hip";
    case Strategy::Step: return "step";
    case Strategy::Fall: return "fall";
    case Strategy::Down: return "down";
    case Strategy::GettingUp: return "getting_up";
    }
    return "?";
}

Controller::Controller(Entity root, Profile profile) : root_(root), profile_(std::move(profile)) {}

int Controller::bone_index(Entity bone) const {
    for (std::size_t i = 0; i < bones_.size(); ++i)
        if (bones_[i].bone == bone) return static_cast<int>(i);
    return -1;
}
float Controller::injury(std::size_t bone) const { return bone < injury_.size() ? injury_[bone] : 0.0f; }
float Controller::capacity(std::size_t bone) const { return bone < fatigue_.size() ? fatigue_[bone].capacity() : 1.0f; }
float Controller::strength(std::size_t bone) const { return bone < strength_.size() ? strength_[bone] : 1.0f; }

void Controller::injure(std::size_t bone, float amount) {
    if (bone < injury_.size() && std::isfinite(amount)) injury_[bone] = std::clamp(injury_[bone] + amount, 0.0f, 1.0f);
}
void Controller::heal() { std::fill(injury_.begin(), injury_.end(), 0.0f); }

bool Controller::request_step(std::size_t limb, math::Vec3 ground_point) {
    if (!built_ || limb >= morph_.limbs.size() || swing_.limb >= 0 || !finite(ground_point)) return false;
    const Limb& l = morph_.limbs[limb];
    if (l.kind != LimbKind::Support || !touching(l.effector())) return false;
    if (telemetry_.strategy != Strategy::Ankle && telemetry_.strategy != Strategy::Hip) return false;
    swing_ = {};
    swing_.limb = static_cast<int>(limb);
    swing_.start = tip(l.effector());
    swing_.fixed = true;
    swing_.target = flat(ground_point, up_);
    telemetry_.strategy = Strategy::Step;
    return true;
}

void Controller::reset_balance() {
    telemetry_.strategy = built_ ? Strategy::Ankle : Strategy::Inactive;
    telemetry_.steps = 0;
    swing_ = {};
    down_timer_ = 0;
    // Forget what was perceived before (ADR-1448): after a get-up the delayed history still
    // shows the body lying down and would make the next strategy choice a fall.
    std::fill(history_.begin(), history_.end(), Perception{});
    history_head_ = 0;
}

void Controller::end_get_up() {
    if (!getting_up_) return;
    getting_up_ = false;
    ++telemetry_.get_ups;
    reset_balance();
}

void Controller::reset_telemetry() {
    telemetry_.min_margin = now_.margin;
    telemetry_.max_tilt = now_.tilt;
    telemetry_.total_steps = 0;
    telemetry_.falls = 0;
}

void Controller::hit(physics::PhysicsWorld& world, std::size_t bone, math::Vec3 impulse) {
    if (bone >= bones_.size() || !finite(impulse)) return;
    world.add_impulse(bones_[bone].bone, impulse);
    reflexes_.push_back({time_ + profile_.reflex_latency, static_cast<int>(bone), math::normalize(impulse)});
}

math::Vec3 Controller::tip(int bone) const {
    const auto& b = bones_[static_cast<std::size_t>(bone)];
    return b.pivot + b.axis * b.length;
}

bool Controller::touching(int bone) const { return bone >= 0 && contact_[static_cast<std::size_t>(bone)] != 0; }

void Controller::build(scene::Scene& scene, physics::PhysicsWorld& world) {
    const auto* rc = scene.world().get<physics::RagdollComponent>(root_);
    if (!rc || !world.ragdoll_bones(root_, bones_) || bones_.empty()) return;
    max_torque_ = std::max(1.0f, rc->max_motor_torque);
    const math::Vec3 f = scene.world_matrix(root_).transform_vector(rc->front);
    front_ = math::length(flat(f, up_)) > 1e-4f ? math::normalize(flat(f, up_)) : math::Vec3{0, 0, -1};
    morph_ = analyse_morphology(bones_, up_, front_);
    const std::size_t n = bones_.size();
    rest_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& b = bones_[i];
        const math::Quat parent = b.parent >= 0 ? bones_[static_cast<std::size_t>(b.parent)].rotation : math::Quat{};
        rest_[i].rel = math::normalize(parent.conjugate() * b.rotation);
        rest_[i].axis_local = math::normalize(b.rotation.conjugate().rotate(b.axis));
    }
    trunk_rest_ = bones_[static_cast<std::size_t>(morph_.root)].rotation;
    offset_.assign(n, {});
    tone_.assign(n, 1.0f);
    gravity_scale_.assign(n, 1.0f);
    load_.assign(n, 0.0f);
    fatigue_.assign(n, {});
    injury_.assign(n, 0.0f);
    strength_.assign(n, 1.0f);
    contact_.assign(n, 0);
    contact_height_.assign(n, 0.0f);
    history_.assign(64, {});
    history_head_ = 0;
    built_ = true;
    telemetry_ = {};
    telemetry_.strategy = Strategy::Ankle;
    now_ = sense(world);
    seen_ = now_;
    telemetry_.min_margin = now_.margin;
}

Perception Controller::sense(const physics::PhysicsWorld& world) {
    Perception p;
    p.time = time_;
    float mass = 0;
    for (const auto& b : bones_) {
        p.com = p.com + b.center_of_mass * b.mass;
        p.com_velocity = p.com_velocity + b.velocity * b.mass;
        mass += b.mass;
    }
    if (mass <= 0) return p;
    p.com = p.com * (1.0f / mass);
    p.com_velocity = p.com_velocity * (1.0f / mass);

    // Ground probes at the corners of each support effector.
    std::fill(contact_.begin(), contact_.end(), std::uint8_t{0});
    std::vector<P2> pts;
    const math::Vec3 left = math::cross(up_, front_);
    float ground_sum = 0;
    int ground_n = 0;
    support_count_ = 0;
    for (const Limb& limb : morph_.limbs) {
        if (limb.kind != LimbKind::Support) continue;
        const int e = limb.effector();
        const auto& b = bones_[static_cast<std::size_t>(e)];
        math::Vec3 side = math::cross(b.axis, up_);
        side = math::length(side) < 1e-3f ? left : math::normalize(side);
        const math::Vec3 a = b.pivot - b.axis * b.behind, t = tip(e);
        const math::Vec3 corners[4] = {a + side * b.radius, a - side * b.radius, t + side * b.radius, t - side * b.radius};
        for (const math::Vec3& c : corners) {
            const auto hit = world.raycast(c + up_ * 0.3f, up_ * -1.0f, 0.3f + b.radius + 0.25f, physics::kDefaultQueryMask, root_);
            if (!hit) continue;
            const float h = math::dot(hit->point, up_);
            ground_sum += h;
            ++ground_n;
            if (math::dot(c, up_) - b.radius - h < 0.035f) {
                contact_[static_cast<std::size_t>(e)] = 1;
                contact_height_[static_cast<std::size_t>(e)] = h;
                const math::Vec3 g = c - up_ * (math::dot(c, up_) - h);
                pts.push_back({math::dot(g, front_), math::dot(g, left)});
                if (support_count_ < 64) support_points_[support_count_++] = g;
            }
        }
        if (contact_[static_cast<std::size_t>(e)]) ++p.contacts;
    }
    if (ground_n > 0) {
        p.ground = ground_sum / static_cast<float>(ground_n);
    } else if (const auto hit = world.raycast(p.com, up_ * -1.0f, 50.0f, physics::kDefaultQueryMask, root_)) {
        p.ground = math::dot(hit->point, up_);
    } else {
        p.ground = math::dot(p.com, up_) - morph_.com_height;
    }
    const float h = std::max(0.2f, math::dot(p.com, up_) - p.ground);
    const float w0 = std::sqrt(gravity_ / h);
    const math::Vec3 c = flat(p.com, up_), v = flat(p.com_velocity, up_);
    p.xcom = c + v * (1.0f / w0) + up_ * p.ground;
    const std::vector<P2> poly = hull(pts);
    const P2 q{math::dot(p.xcom, front_), math::dot(p.xcom, left)};
    p.margin = signed_distance(q, poly);
    P2 centre{0, 0};
    for (const P2& s : poly) {
        centre.x += s.x;
        centre.y += s.y;
    }
    if (!poly.empty()) {
        centre.x /= static_cast<float>(poly.size());
        centre.y /= static_cast<float>(poly.size());
        p.support_center = front_ * centre.x + left * centre.y + up_ * p.ground;
    } else {
        p.support_center = c + up_ * p.ground;
    }
    const math::Quat delta = math::normalize(bones_[static_cast<std::size_t>(morph_.root)].rotation * trunk_rest_.conjugate());
    p.tilt = std::acos(std::clamp(math::dot(delta.rotate(up_), up_), -1.0f, 1.0f));
    p.valid = finite(p.com) && finite(p.com_velocity) && std::isfinite(p.margin);
    return p;
}

void Controller::choose_strategy(float dt) {
    Strategy& s = telemetry_.strategy;
    const Perception& p = seen_;
    if (!p.valid) {
        s = Strategy::Fall;
        return;
    }
    const float height = math::dot(p.com, up_) - p.ground;
    if (s == Strategy::Down) return;
    if (s == Strategy::Fall) {
        if (height < 0.55f * morph_.com_height && math::length(p.com_velocity) < 0.5f) down_timer_ += dt;
        else down_timer_ = 0;
        if (down_timer_ > 0.5f) s = Strategy::Down;
        return;
    }
    const bool lost = p.tilt > profile_.fall_tilt || height < 0.6f * morph_.com_height ||
                      (telemetry_.steps >= profile_.max_steps && p.margin < profile_.step_margin) ||
                      (p.contacts == 0 && swing_.limb < 0 && height < 0.9f * morph_.com_height);
    if (lost) {
        s = Strategy::Fall;
        ++telemetry_.falls;
        swing_ = {};
        math::Vec3 d = flat(p.xcom - p.support_center, up_);
        if (math::length(d) < 1e-3f) d = flat(p.com_velocity, up_);
        fall_dir_ = math::length(d) < 1e-4f ? front_ : math::normalize(d);
        down_timer_ = 0;
        return;
    }
    if (swing_.limb >= 0) {
        s = Strategy::Step;
        return;
    }
    std::size_t supports = 0;
    for (const Limb& l : morph_.limbs)
        if (l.kind == LimbKind::Support && injury_[static_cast<std::size_t>(l.effector())] < 0.8f) ++supports;
    if (profile_.can_step && p.margin < profile_.step_margin && p.contacts >= 2 && supports >= 2) {
        // Swing the support limb furthest towards the XCoM, preferring an injured one (it keeps the
        // weight off it) and not the limb that just landed.
        math::Vec3 dir = flat(p.xcom - p.support_center, up_);
        dir = math::length(dir) < 1e-4f ? front_ : math::normalize(dir);
        float best = -1e30f;
        for (std::size_t i = 0; i < morph_.limbs.size(); ++i) {
            const Limb& l = morph_.limbs[i];
            if (l.kind != LimbKind::Support || !touching(l.effector())) continue;
            const math::Vec3 mid = (bones_[static_cast<std::size_t>(l.effector())].pivot + tip(l.effector())) * 0.5f;
            float score = math::dot(flat(mid - p.support_center, up_), dir) + 0.1f * injury_[static_cast<std::size_t>(l.effector())];
            if (static_cast<int>(i) == last_swing_) score -= 0.02f;
            if (score > best) {
                best = score;
                swing_.limb = static_cast<int>(i);
            }
        }
        if (swing_.limb >= 0) {
            swing_.t = 0;
            swing_.start = tip(morph_.limbs[static_cast<std::size_t>(swing_.limb)].effector());
            s = Strategy::Step;
            return;
        }
    }
    s = p.margin < profile_.hip_margin ? Strategy::Hip : Strategy::Ankle;
    if (s == Strategy::Ankle && math::length(flat(p.com_velocity, up_)) < 0.15f) {
        stable_timer_ += dt;
        if (stable_timer_ > 0.5f) telemetry_.steps = 0;
    } else {
        stable_timer_ = 0;
    }
}

void Controller::joint_torque(physics::PhysicsWorld& world, int bone, math::Vec3 torque) {
    if (bone < 0 || bones_[static_cast<std::size_t>(bone)].parent < 0 || !finite(torque)) return;
    const std::size_t i = static_cast<std::size_t>(bone);
    const float limit = max_torque_ * strength_[i];
    const float len = math::length(torque);
    if (len > limit) torque = torque * (limit / std::max(len, 1e-6f));
    world.add_ragdoll_joint_torque(root_, i, torque);
    load_[i] += std::min(len, limit) / max_torque_;
}

void Controller::aim_bone(int bone, math::Quat desired_world) {
    if (bone < 0) return;
    const std::size_t i = static_cast<std::size_t>(bone);
    const auto& b = bones_[i];
    if (b.parent < 0) return;
    const math::Quat parent = bones_[static_cast<std::size_t>(b.parent)].rotation;
    // offset * animated relative = desired relative (RagdollBoneDrive::offset).
    offset_[i] = math::normalize((parent.conjugate() * desired_world) * b.target_relative.conjugate());
}

void Controller::balance(physics::PhysicsWorld& world, float dt) {
    (void)dt;
    const Perception& p = seen_;
    const float mass = std::max(morph_.total_mass, 1.0f);
    const float h = std::max(0.2f, math::dot(p.com, up_) - p.ground);
    const float w0 = std::sqrt(gravity_ / h);
    // Stance limbs share the work by remaining strength.
    std::vector<std::pair<int, float>> stance;
    float total = 0;
    for (std::size_t i = 0; i < morph_.limbs.size(); ++i) {
        const Limb& l = morph_.limbs[i];
        if (l.kind != LimbKind::Support || static_cast<int>(i) == swing_.limb || !touching(l.effector())) continue;
        const float inj = injury_[static_cast<std::size_t>(l.chain.front())];
        if (inj >= 0.8f) continue;
        const float w = 1.05f - inj;
        stance.push_back({static_cast<int>(i), w});
        total += w;
    }
    if (stance.empty() || total <= 0) return;

    // Virtual force on the centre of mass towards the support centre (delayed feedback).
    // Antalgic shift: the target moves from the plain foot centroid towards the strength-weighted
    // one (weights squared), so a weakened limb carries less of the body.
    math::Vec3 target = flat(p.support_center, up_);
    {
        math::Vec3 plain, weighted;
        float wsum = 0;
        for (const auto& [li, w] : stance) {
            const math::Vec3 foot = flat(tip(morph_.limbs[static_cast<std::size_t>(li)].effector()), up_);
            plain = plain + foot * (1.0f / static_cast<float>(stance.size()));
            weighted = weighted + foot * (w * w);
            wsum += w * w;
        }
        if (wsum > 0) target = target + (weighted * (1.0f / wsum) - plain);
    }
    const math::Vec3 err = target - flat(p.com, up_);
    math::Vec3 force = (err * (profile_.com_gain * w0 * w0) - flat(p.com_velocity, up_) * (profile_.com_damping * w0)) * mass;
    const float fmax = 0.6f * mass * gravity_;
    if (const float l = math::length(force); l > fmax) force = force * (fmax / l);
    // Vertical: damp the centre of mass's vertical speed and pull it down above standing height.
    // Without it a lunging stance leg that straightens under its drives launches the body off the
    // ground (a 90 N s forward push lifted the hips 38 cm and the feet left the floor).
    const float rise = math::dot(p.com_velocity, up_);
    const float above = std::max(0.0f, h - morph_.com_height);
    constexpr float vgain = 3.0f; // 1/s; 6 and 12 cost 10-20 N s in the push sweep
    const math::Vec3 vertical = up_ * (-(rise * vgain + above * 4.0f * vgain) * mass);

    // Trunk orientation in the world frame: upright, heading kept, leaning in the hip strategy.
    const auto& trunk = bones_[static_cast<std::size_t>(morph_.root)];
    const math::Quat delta = math::normalize(trunk.rotation * trunk_rest_.conjugate());
    math::Quat goal = twist_about(delta, up_) * trunk_rest_;
    if (telemetry_.strategy == Strategy::Hip) {
        math::Vec3 d = flat(p.xcom - p.support_center, up_);
        if (math::length(d) > 1e-4f) {
            d = math::normalize(d);
            const float lean = std::copysign(std::clamp((profile_.hip_margin - p.margin) * 6.0f, 0.0f, std::abs(profile_.max_hip_lean)), profile_.max_hip_lean);
            goal = math::Quat::axis_angle(math::cross(up_, d), lean) * goal;
        }
    }
    const float scale = mass / 70.0f;
    const math::Vec3 e = rotation_vector(math::normalize(goal * trunk.rotation.conjugate()));
    const math::Vec3 tau_trunk = e * (profile_.trunk_kp * scale) - trunk.angular_velocity * (profile_.trunk_kd * scale);

    // Ground load per stance foot, from where the centre of mass is over the feet: the lever rule
    // for two feet, inverse distance otherwise. A foot can only push sideways in proportion to the
    // weight on it (friction), so the horizontal force is shared by load as well as strength, and
    // capped at mu times the load: an unloaded foot given an equal share slides under the body.
    std::vector<float> load(stance.size(), 1.0f / static_cast<float>(stance.size()));
    {
        const math::Vec3 c = flat(p.com, up_);
        auto foot_at = [&](std::size_t k) { return flat(tip(morph_.limbs[static_cast<std::size_t>(stance[k].first)].effector()), up_); };
        if (stance.size() == 2) {
            const math::Vec3 a = foot_at(0), b = foot_at(1);
            const float ab = math::dot(a - b, a - b);
            if (ab > 1e-4f) {
                load[0] = std::clamp(math::dot(c - b, a - b) / ab, 0.0f, 1.0f);
                load[1] = 1.0f - load[0];
            }
        } else if (stance.size() > 2) {
            float sum = 0;
            for (std::size_t k = 0; k < stance.size(); ++k) sum += (load[k] = 1.0f / (math::length(foot_at(k) - c) + 0.05f));
            for (float& v : load) v /= sum;
        }
    }
    float share_total = 0;
    std::vector<float> shares(stance.size());
    for (std::size_t k = 0; k < stance.size(); ++k) share_total += (shares[k] = stance[k].second * (std::max(load[k], 0.05f)));
    constexpr float kMu = 0.8f;
    const float force_len = math::length(force);
    std::size_t k = 0;
    for (const auto& [li, w] : stance) {
        const Limb& l = morph_.limbs[static_cast<std::size_t>(li)];
        const float share = shares[k] / share_total;
        const float fshare = force_len > 1e-3f ? std::min(share, kMu * load[k] * mass * gravity_ / force_len) : share;
        ++k;
        for (const int j : l.chain) gravity_scale_[static_cast<std::size_t>(j)] = 0.0f;
        // Jacobian transpose: each joint of the stance chain pushes the COM with `force`.
        for (const int j : l.chain) {
            const math::Vec3 tau = math::cross(p.com - bones_[static_cast<std::size_t>(j)].pivot, force * fshare + vertical * share);
            joint_torque(world, j, tau * -1.0f); // child gets -tau, the side carrying the COM +tau
        }
        joint_torque(world, l.chain.front(), tau_trunk * -share);
        // Static load of carrying the body, for fatigue.
        for (const int j : l.chain) {
            const math::Vec3 arm = flat(p.com - bones_[static_cast<std::size_t>(j)].pivot, up_);
            load_[static_cast<std::size_t>(j)] += math::length(arm) * mass * gravity_ * share / max_torque_;
        }
    }
}

void Controller::swing_leg(float dt) {
    if (swing_.limb < 0) return;
    const Limb& l = morph_.limbs[static_cast<std::size_t>(swing_.limb)];
    swing_.t += dt;
    const float phase = swing_.t / std::max(profile_.step_duration, 0.05f);
    const int eff = l.effector();
    // Lands on touch once the foot is close to its landing point or the swing is over; a toe
    // scraping the ground on the way is not a landing.
    if ((touching(eff) && ((phase > 0.55f && swing_.remaining < 0.06f) || phase > 1.0f)) || phase > 1.8f) {
        last_swing_ = swing_.limb;
        swing_ = {};
        ++telemetry_.steps;
        ++telemetry_.total_steps;
        return;
    }
    if (l.chain.size() < 2) return;
    const Perception& p = seen_;
    const math::Vec3 left = math::cross(up_, front_);
    const int thigh = l.chain[0];
    const int shin = l.chain.size() >= 3 ? l.chain[l.chain.size() - 2] : -1;
    const math::Vec3 hip = bones_[static_cast<std::size_t>(thigh)].pivot;
    // Capture-point step: land a little beyond the XCoM, never crossing the stance feet.
    math::Vec3 dir = flat(p.xcom - p.support_center, up_);
    dir = math::length(dir) < 1e-4f ? front_ : math::normalize(dir);
    math::Vec3 goal = swing_.fixed ? swing_.target : flat(p.xcom, up_) + dir * 0.05f;
    const float side = l.side >= 0 ? 1.0f : -1.0f;
    for (const Limb& o : morph_.limbs) {
        if (&o == &l || o.kind != LimbKind::Support || !touching(o.effector())) continue;
        if (std::abs(o.side - l.side) < 1e-3f) continue;
        const float lat = math::dot(goal - flat(bones_[static_cast<std::size_t>(o.effector())].pivot, up_), left) * side;
        if (lat < 0.12f) goal = goal + left * ((0.12f - lat) * side);
    }
    const math::Vec3 hip_ground = flat(hip, up_);
    math::Vec3 reach = goal - hip_ground;
    const float max_reach = profile_.max_step * morph_.leg_length;
    if (const float r = math::length(reach); r > max_reach) reach = reach * (max_reach / r);
    goal = hip_ground + reach;
    const auto& foot = bones_[static_cast<std::size_t>(eff)];
    const float ankle_height = std::max(0.0f, math::dot(foot.pivot - tip(eff), up_)) + foot.radius;
    float lift = profile_.step_height * std::sin(kPi * std::clamp(phase, 0.0f, 1.0f));
    // The horizontal target travels from lift-off to the landing point on a smoothstep, so the
    // drives track a moving target instead of chasing (and overshooting) the final one.
    const float sp = std::clamp(phase * 1.25f, 0.0f, 1.0f);
    const float ease = sp * sp * (3.0f - 2.0f * sp);
    const math::Vec3 start = flat(swing_.start, up_) + (flat(foot.pivot - tip(eff), up_));
    swing_.remaining = math::length(flat(foot.pivot, up_) - goal); // the path takes the ankle to `goal`
    math::Vec3 path = start + (goal - start) * ease;
    // Plant once the ankle reaches or passes its landing point in the second half of the swing:
    // the swinging leg carries momentum and would otherwise fly past it.
    if (phase > 0.5f) {
        const math::Vec3 along = goal - start;
        const float span = math::length(along);
        const float passed = span > 1e-3f ? math::dot(flat(foot.pivot, up_) - goal, along / span) : 0.0f;
        if (passed > -0.04f) {
            swing_.planting = true;
        }
    }
    if (swing_.planting) {
        lift = 0;
        path = goal;
    }
    const math::Vec3 ankle = path + up_ * (p.ground + ankle_height + lift);

    if (shin < 0) {
        const auto& b = bones_[static_cast<std::size_t>(thigh)];
        aim_bone(thigh, from_to(b.axis, ankle - hip) * b.rotation);
        tone_[static_cast<std::size_t>(thigh)] = 1.5f;
        return;
    }
    // Two-bone inverse kinematics, knee bending towards the front.
    const auto& tb = bones_[static_cast<std::size_t>(thigh)];
    const auto& sb = bones_[static_cast<std::size_t>(shin)];
    const float a = math::length(sb.pivot - tb.pivot), b = math::length(foot.pivot - sb.pivot);
    const math::Vec3 d = ankle - hip;
    const float len = std::clamp(math::length(d), 0.35f * (a + b), 0.99f * (a + b));
    const math::Vec3 dn = math::normalize(d);
    math::Vec3 k = front_ - dn * math::dot(front_, dn);
    k = math::length(k) < 1e-3f ? front_ : math::normalize(k);
    const float cos_a = std::clamp((a * a + len * len - b * b) / (2.0f * a * len), -1.0f, 1.0f);
    const float alpha = std::acos(cos_a);
    const math::Vec3 u = dn * std::cos(alpha) + k * std::sin(alpha);
    const math::Quat thigh_goal = from_to(tb.axis, u) * tb.rotation;
    aim_bone(thigh, thigh_goal);
    // Shin: early in the swing it bends relative to the planned thigh (the knee folds and the foot
    // clears the ground); towards landing it is aimed from where the knee actually is, so a thigh
    // lagging its goal does not swing the foot backwards (one-way knees, ADR-1322).
    const math::Vec3 w = math::normalize(hip + dn * len - (hip + u * a));
    const math::Vec3 shin_axis_planned = thigh_goal.rotate(tb.rotation.conjugate().rotate(sb.axis));
    const math::Quat shin_planned = from_to(shin_axis_planned, w) * (thigh_goal * tb.rotation.conjugate() * sb.rotation);
    math::Vec3 to_ankle = ankle - sb.pivot;
    if (math::length(to_ankle) < 1e-4f) to_ankle = sb.axis;
    const math::Quat shin_aimed = from_to(sb.axis, math::normalize(to_ankle)) * sb.rotation;
    const float aim = std::clamp((phase - 0.3f) / 0.4f, 0.0f, 1.0f);
    const math::Quat rel_planned = thigh_goal.conjugate() * shin_planned;
    const math::Quat rel_aimed = tb.rotation.conjugate() * shin_aimed;
    const math::Quat rel = math::normalize(math::slerp(rel_planned, rel_aimed, aim * aim * (3.0f - 2.0f * aim)));
    const math::Quat shin_goal = math::normalize(thigh_goal * rel);
    offset_[static_cast<std::size_t>(shin)] = math::normalize(rel * sb.target_relative.conjugate());
    // Foot kept level with the current heading.
    const math::Quat heading = twist_about(math::normalize(bones_[static_cast<std::size_t>(morph_.root)].rotation * trunk_rest_.conjugate()), up_);
    const math::Quat foot_rest = rest_world(eff);
    const math::Quat foot_goal = heading * foot_rest;
    offset_[static_cast<std::size_t>(eff)] = math::normalize((shin_goal.conjugate() * foot_goal) * foot.target_relative.conjugate());
    for (const int j : l.chain) tone_[static_cast<std::size_t>(j)] = 1.6f;
}

math::Quat Controller::rest_world(int bone) const {
    // Rest world rotation rebuilt from the rest relative chain (the root at its rest rotation).
    math::Quat q = rest_[static_cast<std::size_t>(bone)].rel;
    for (int p = bones_[static_cast<std::size_t>(bone)].parent; p >= 0; p = bones_[static_cast<std::size_t>(p)].parent)
        q = (bones_[static_cast<std::size_t>(p)].parent >= 0 ? rest_[static_cast<std::size_t>(p)].rel : trunk_rest_) * q;
    return math::normalize(q);
}

void Controller::fall_reactions() {
    const bool down = telemetry_.strategy == Strategy::Down;
    const float tone = down ? profile_.down_tone : profile_.fall_tone;
    std::fill(tone_.begin(), tone_.end(), tone);
    if (down) return;
    const math::Quat heading = twist_about(math::normalize(bones_[static_cast<std::size_t>(morph_.root)].rotation * trunk_rest_.conjugate()), up_);
    for (const Limb& l : morph_.limbs) {
        if (l.kind == LimbKind::Reach && profile_.protect_head_with_arms && !l.chain.empty()) {
            // Reach towards where the body will land.
            const math::Vec3 u = math::normalize(fall_dir_ * 0.8f - up_ * 0.6f);
            for (std::size_t c = 0; c + 1 < l.chain.size() && c < 2; ++c) {
                const int j = l.chain[c];
                const auto& b = bones_[static_cast<std::size_t>(j)];
                aim_bone(j, from_to(b.axis, u) * b.rotation);
                tone_[static_cast<std::size_t>(j)] = 1.4f;
            }
        } else if (l.kind == LimbKind::Head && profile_.tuck_head) {
            // Bend the head away from the fall (a chin tuck when falling backwards).
            const math::Vec3 axis = math::cross(up_, fall_dir_ * -1.0f);
            const int j = l.chain.front();
            aim_bone(j, math::Quat::axis_angle(axis, 0.5f) * heading * rest_world(j));
            tone_[static_cast<std::size_t>(j)] = 1.6f;
        } else if (l.kind == LimbKind::Support && profile_.brace_with_legs) {
            for (const int j : l.chain) tone_[static_cast<std::size_t>(j)] = 1.3f;
        }
    }
}

void Controller::apply_muscles(physics::PhysicsWorld& world, float dt) {
    for (std::size_t i = 0; i < bones_.size(); ++i) {
        if (profile_.heal_rate > 0) injury_[i] = std::max(0.0f, injury_[i] - profile_.heal_rate * dt);
        const float drive = std::min(1.0f, load_[i] + 0.05f * tone_[i]);
        fatigue_[i].step(drive, dt, profile_.fatigue_rate, profile_.recovery_rate);
        strength_[i] = std::clamp(fatigue_[i].capacity() * (1.0f - injury_[i]), 0.0f, 1.0f);
        if (bones_[i].parent < 0) continue;
        // An injured joint also loses tone: it gives way rather than holding a pose weakly.
        const float tone = tone_[i] * (0.3f + 0.7f * (1.0f - injury_[i]));
        world.set_ragdoll_bone_drive(root_, i, {offset_[i], tone, strength_[i], gravity_scale_[i]});
    }
}

void Controller::update(scene::Scene& scene, physics::PhysicsWorld& world, float dt) {
    GAMUT_PROFILE_SCOPE("embody.control");
    const auto t0 = std::chrono::steady_clock::now();
    if (!(dt > 0) || !std::isfinite(dt)) return;
    time_ += dt;
    if (!built_) {
        build(scene, world);
        if (!built_) return;
    }
    if (!world.ragdoll_bones(root_, bones_) || bones_.size() != rest_.size()) {
        built_ = false;
        telemetry_.strategy = Strategy::Inactive;
        return;
    }
    const auto* rc = scene.world().get<physics::RagdollComponent>(root_);
    if (!rc || rc->mode != physics::RagdollComponent::Mode::Powered) {
        telemetry_.strategy = getting_up_ ? Strategy::GettingUp : Strategy::Inactive;
        return;
    }
    if (telemetry_.strategy == Strategy::Inactive) telemetry_.strategy = Strategy::Ankle;
    max_torque_ = std::max(1.0f, rc->max_motor_torque);

    // Perception through the sensory delay.
    now_ = sense(world);
    history_[history_head_] = now_;
    history_head_ = (history_head_ + 1) % history_.size();
    seen_ = now_;
    for (std::size_t k = 0; k < history_.size(); ++k) {
        const Perception& h = history_[(history_head_ + history_.size() - 1 - k) % history_.size()];
        if (!h.valid && h.time == 0) break;
        seen_ = h;
        if (h.time <= time_ - profile_.reflex_latency + 1e-6) break;
    }

    std::fill(offset_.begin(), offset_.end(), math::Quat{});
    std::fill(tone_.begin(), tone_.end(), 1.0f);
    std::fill(gravity_scale_.begin(), gravity_scale_.end(), 1.0f);
    std::fill(load_.begin(), load_.end(), 0.0f);

    choose_strategy(dt);
    switch (telemetry_.strategy) {
    case Strategy::Ankle:
    case Strategy::Hip:
    case Strategy::Step:
        swing_leg(dt);
        balance(world, dt);
        break;
    case Strategy::Fall:
    case Strategy::Down:
        fall_reactions();
        break;
    case Strategy::Inactive:
    case Strategy::GettingUp: break;
    }
    // Delayed reactions to hits: a short startle stiffening (Euphoria-style flinch).
    for (auto it = reflexes_.begin(); it != reflexes_.end();) {
        if (it->at <= time_) {
            flinch_ = 0.2f;
            it = reflexes_.erase(it);
        } else {
            ++it;
        }
    }
    if (flinch_ > 0) {
        flinch_ -= dt;
        if (telemetry_.strategy != Strategy::Down)
            for (std::size_t i = 0; i < bones_.size(); ++i)
                if (morph_.limb_of[i] < 0) tone_[i] = std::max(tone_[i], 1.5f);
    }
    apply_muscles(world, dt);

    telemetry_.min_margin = std::min(telemetry_.min_margin, now_.margin);
    telemetry_.max_tilt = std::max(telemetry_.max_tilt, now_.tilt);
    telemetry_.cost_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
}

Controller& Embodiment::add(Entity root, Profile profile) {
    if (Controller* c = find(root)) {
        c->profile() = std::move(profile);
        return *c;
    }
    controllers_.push_back(std::make_unique<Controller>(root, std::move(profile)));
    return *controllers_.back();
}

void Embodiment::remove(Entity root) {
    std::erase_if(controllers_, [root](const std::unique_ptr<Controller>& c) { return c->root() == root; });
}

Controller* Embodiment::find(Entity root) {
    for (auto& c : controllers_)
        if (c->root() == root) return c.get();
    return nullptr;
}

void Embodiment::sync(scene::Scene& scene) {
    auto& w = scene.world();
    // Drop managed controllers whose component went away or was disabled.
    std::erase_if(managed_, [&](const Managed& m) {
        const auto* c = w.alive(m.root) ? w.get<EmbodiedComponent>(m.root) : nullptr;
        if (c && c->enabled) return false;
        remove(m.root);
        return true;
    });
    w.each<EmbodiedComponent>([&](Entity e, EmbodiedComponent& c) {
        if (!c.enabled) return;
        auto it = std::find_if(managed_.begin(), managed_.end(), [e](const Managed& m) { return m.root == e; });
        if (it == managed_.end()) {
            if (auto* rc = w.get<physics::RagdollComponent>(e); rc && c.power_ragdoll &&
                (rc->mode == physics::RagdollComponent::Mode::Off || rc->mode == physics::RagdollComponent::Mode::Kinematic))
                rc->mode = physics::RagdollComponent::Mode::Powered;
            add(e, profile_for(c));
            managed_.push_back({e, c});
        } else if (!(it->config == c)) {
            if (Controller* ctl = find(e)) ctl->profile() = profile_for(c);
            it->config = c;
        }
    });
}

void Embodiment::update(scene::Scene& scene, physics::PhysicsWorld& world, float dt) {
    sync(scene);
    std::erase_if(controllers_, [&](const std::unique_ptr<Controller>& c) { return !scene.world().alive(c->root()); });
    for (auto& c : controllers_) c->update(scene, world, dt);
    drive_get_ups(scene, world, dt);
}

void Embodiment::drive_get_ups(scene::Scene& scene, physics::PhysicsWorld& world, float dt) {
    using Mode = physics::RagdollComponent::Mode;
    for (Managed& m : managed_) {
        Controller* c = find(m.root);
        auto* rc = scene.world().get<physics::RagdollComponent>(m.root);
        if (!c || !rc) continue;
        if (c->getting_up()) {
            // The blend ends with the ragdoll kinematic on its animation: power it again and balance.
            if (world.ragdoll_state(m.root).getting_up) continue;
            if (m.resume_powered && rc->mode == Mode::Kinematic) rc->mode = Mode::Powered;
            m.resume_powered = false;
            c->end_get_up();
            m.down_for = 0;
            continue;
        }
        if (!(m.config.get_up_after > 0) || c->strategy() != Strategy::Down) {
            m.down_for = 0;
            continue;
        }
        m.down_for += dt;
        if (m.down_for < m.config.get_up_after) continue;
        m.down_for = 0;
        const bool powered = rc->mode == Mode::Powered;
        const physics::RagdollGetUp g = world.begin_ragdoll_get_up(scene, m.root, std::clamp(m.config.get_up_blend, 0.05f, 5.0f));
        if (!g.started) continue; // retried after another get_up_after
        m.resume_powered = powered;
        c->begin_get_up();
    }
}

namespace {
struct Binding {
    Embodiment* embodiment{nullptr};
};
} // namespace

void bind(scene::Scene& scene, Embodiment* embodiment) {
    if (auto* b = scene.world().resource<Binding>()) b->embodiment = embodiment;
    else scene.world().set_resource<Binding>().embodiment = embodiment;
}

Embodiment* embodiment_of(scene::Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->embodiment : nullptr;
}

void add_embody_systems(gameplay::Simulation& sim, physics::PhysicsWorld& world, Embodiment& embodiment) {
    register_components();
    gameplay::SystemOptions opts;
    opts.before = {"physics.step"};
    sim.add_system("embody.control", gameplay::Phase::FixedUpdate,
                   [w = &world, e = &embodiment](scene::Scene& scene, const gameplay::FrameTime& t) {
                       if (embodiment_of(scene) != e) bind(scene, e);
                       e->update(scene, *w, t.dt);
                   },
                   opts);
}

void add_embody_systems(gameplay::Simulation& sim, Embodiment& embodiment) {
    register_components();
    gameplay::SystemOptions opts;
    opts.before = {"physics.step"};
    sim.add_system("embody.control", gameplay::Phase::FixedUpdate,
                   [e = &embodiment](scene::Scene& scene, const gameplay::FrameTime& t) {
                       if (embodiment_of(scene) != e) bind(scene, e);
                       if (physics::PhysicsWorld* w = physics::world_of(scene)) e->update(scene, *w, t.dt);
                   },
                   opts);
}

} // namespace gamut::embody
