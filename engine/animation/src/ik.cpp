// SPDX-License-Identifier: Apache-2.0
#include "gamut/animation/ik.hpp"
#include "ik_internal.hpp"

#include "gamut/scene/reflect.hpp"
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <numbers>
#include <string>

namespace gamut::animation {

using namespace math;
using scene::Entity;
using scene::Scene;

namespace {
constexpr float kEps = 1e-6f;

Quat nlerp(Quat a, Quat b, float t) noexcept {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
}

// Any unit vector perpendicular to v.
Vec3 perpendicular(Vec3 v) noexcept {
    const Vec3 axis = std::abs(v.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    return normalize(cross(v, axis));
}

// Scales the rotation angle of a unit quaternion (shortest arc) by t.
Quat scale_rotation(Quat q, float t) noexcept {
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    const float s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < kEps) return {};
    const float angle = 2.0f * std::atan2(s, q.w);
    return Quat::axis_angle({q.x / s, q.y / s, q.z / s}, angle * t);
}
} // namespace

Quat rotation_between(Vec3 from, Vec3 to) noexcept {
    const float lf = length(from), lt = length(to);
    if (lf < kEps || lt < kEps) return {};
    const Vec3 a = from * (1.0f / lf), b = to * (1.0f / lt);
    const float d = dot(a, b);
    if (d < -1.0f + 1e-6f) {
        const Vec3 axis = perpendicular(a);
        return {axis.x, axis.y, axis.z, 0.0f};
    }
    const Vec3 c = cross(a, b);
    return normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

TwoBoneResult solve_two_bone(Vec3 root, Vec3 mid, Vec3 tip, Vec3 target, Vec3 bend_hint, float max_extension) noexcept {
    TwoBoneResult r{mid, tip, true};
    const float l1 = length(mid - root), l2 = length(tip - mid);
    if (l1 < kEps || l2 < kEps) {
        r.reached = false;
        return r;
    }
    const Vec3 to_target = target - root;
    float dist = length(to_target);
    const Vec3 dir = dist > kEps ? to_target * (1.0f / dist) : normalize(tip - root);
    const float reach = (l1 + l2) * std::clamp(max_extension, 0.01f, 1.0f);
    const float min_reach = std::abs(l1 - l2) + 1e-4f * (l1 + l2);
    if (dist > reach) {
        r.reached = dist <= l1 + l2 + 1e-4f; // within the true reach, only softened
        dist = reach;
    } else if (dist < min_reach) {
        r.reached = false;
        dist = min_reach;
    }
    // Bend plane: perpendicular to dir, toward the hint (pole or current middle joint).
    Vec3 up = bend_hint - root;
    up = up - dir * dot(up, dir);
    if (length(up) < kEps) {
        up = mid - root;
        up = up - dir * dot(up, dir);
    }
    up = length(up) < kEps ? perpendicular(dir) : normalize(up);
    const float cos_a = std::clamp((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f, 1.0f);
    const float sin_a = std::sqrt(std::max(0.0f, 1.0f - cos_a * cos_a));
    r.mid = root + (dir * cos_a + up * sin_a) * l1;
    r.tip = r.mid + normalize(root + dir * dist - r.mid) * l2;
    return r;
}

namespace {
// `d` (unit) turned toward `ref` (unit) until the angle between them is at most `max_angle`.
Vec3 clamp_direction(Vec3 d, Vec3 ref, float max_angle) noexcept {
    const float angle = std::acos(std::clamp(dot(d, ref), -1.0f, 1.0f));
    if (angle <= max_angle || angle < kEps) return d;
    return normalize(scale_rotation(rotation_between(ref, d), std::max(0.0f, max_angle) / angle).rotate(ref));
}
} // namespace

FabrikResult solve_fabrik(std::span<Vec3> p, Vec3 target, std::uint32_t max_iterations, float tolerance,
                          float max_bend) noexcept {
    return solve_fabrik(p, target, FabrikOptions{.max_iterations = max_iterations, .tolerance = tolerance, .max_bend = max_bend});
}

namespace {
// Turns the chain about the root-to-target axis so its bend faces `pole` (ADR-0479). A chain with
// no bend away from that axis is bent slightly toward the pole first. Lengths are kept.
void orient_toward_pole(std::span<Vec3> p, std::span<const float> len, Vec3 target, Vec3 pole) noexcept {
    const std::size_t n = p.size();
    if (n < 3) return;
    const Vec3 root = p[0];
    Vec3 axis = target - root;
    if (length(axis) < kEps) axis = p[n - 1] - root;
    if (length(axis) < kEps) return;
    axis = normalize(axis);
    const auto off_axis = [&](Vec3 v) { return v - axis * dot(v, axis); };
    Vec3 want = off_axis(pole - root);
    if (length(want) < kEps) return; // pole on the axis: no side to prefer
    want = normalize(want);
    Vec3 bend{};
    for (std::size_t i = 1; i + 1 < n; ++i) bend = bend + off_axis(p[i] - root);
    float total = 0;
    for (const float l : len) total += l;
    if (length(bend) < 1e-3f * std::max(total, kEps)) {
        // Straight (or symmetric) chain: an arc toward the pole, a few percent of its length deep.
        std::vector<Vec3> q(p.begin(), p.end());
        for (std::size_t i = 1; i + 1 < n; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(n - 1);
            q[i] = q[i] + want * (0.05f * total * std::sin(std::numbers::pi_v<float> * t));
        }
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const Vec3 d = q[i + 1] - p[i];
            p[i + 1] = p[i] + (length(d) > kEps ? normalize(d) : axis) * len[i];
        }
        return;
    }
    const Quat turn = rotation_between(normalize(bend), want); // both perpendicular to the axis
    for (std::size_t i = 1; i < n; ++i) p[i] = root + turn.rotate(p[i] - root);
}
} // namespace

FabrikResult solve_fabrik(std::span<Vec3> p, Vec3 target, const FabrikOptions& o) noexcept {
    FabrikResult out;
    const std::size_t n = p.size();
    if (n < 2) return out;
    const std::uint32_t max_iterations = o.max_iterations;
    const float tolerance = o.tolerance;
    std::vector<float> len(n - 1);
    float total = 0;
    for (std::size_t i = 0; i + 1 < n; ++i) total += len[i] = length(p[i + 1] - p[i]);
    const Vec3 root = p[0];
    if (o.has_pole) orient_toward_pole(p, len, target, o.pole);
    constexpr float kFree = std::numbers::pi_v<float> - 1e-4f;
    std::vector<float> limit(n - 1);
    bool limited = false;
    for (std::size_t i = 0; i + 1 < n; ++i) {
        float l = i < o.joint_max_bend.size() ? o.joint_max_bend[i] : o.max_bend;
        if (!std::isfinite(l)) l = std::numbers::pi_v<float>;
        limit[i] = std::max(0.0f, l);
        limited = limited || limit[i] < kFree;
    }
    const Vec3 first_dir = len[0] > kEps ? (p[1] - p[0]) * (1.0f / len[0]) : Vec3{0, 1, 0};
    // Places joint i + 1 from joint i along `dir`, inside the cone around the previous bone.
    auto place = [&](std::size_t i, Vec3 dir) {
        if (limit[i] < kFree) dir = clamp_direction(dir, i == 0 ? first_dir : normalize(p[i] - p[i - 1]), limit[i]);
        p[i + 1] = p[i] + dir * len[i];
    };
    if (length(target - root) >= total) { // out of reach: straighten toward the target
        const Vec3 dir = length(target - root) > kEps ? normalize(target - root) : Vec3{0, 1, 0};
        for (std::size_t i = 0; i + 1 < n; ++i) place(i, dir);
        out.error = length(p[n - 1] - target);
        out.reached = out.error <= tolerance;
        return out;
    }
    auto toward = [](Vec3 from, Vec3 to, float l, Vec3 fallback) {
        const Vec3 d = to - from;
        const float dl = length(d);
        return from + (dl > kEps ? d * (1.0f / dl) : fallback) * l;
    };
    out.error = length(p[n - 1] - target);
    while (out.error > tolerance && out.iterations < max_iterations) {
        ++out.iterations;
        p[n - 1] = target; // backward: end on the target
        for (std::size_t i = n - 1; i-- > 0;) {
            p[i] = toward(p[i + 1], p[i], len[i], Vec3{0, -1, 0});
            // The bend at joint i + 1 is limited on the way back too, so the forward pass is not left
            // with a pose it can only clamp away from the target (a stalled fixed point otherwise).
            if (i + 2 < n && limit[i + 1] < kFree && len[i] > kEps) {
                const Vec3 next_bone = normalize(p[i + 2] - p[i + 1]);
                const Vec3 dir = clamp_direction((p[i + 1] - p[i]) * (1.0f / len[i]), next_bone, limit[i + 1]);
                p[i] = p[i + 1] - dir * len[i];
            }
        }
        p[0] = root; // forward: root back in place (and the joint limits applied)
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const Vec3 next = toward(p[i], p[i + 1], len[i], Vec3{0, 1, 0});
            place(i, len[i] > kEps ? (next - p[i]) * (1.0f / len[i]) : Vec3{0, 1, 0});
        }
        const float error = length(p[n - 1] - target);
        if (limited && std::abs(error - out.error) < tolerance * 0.01f) {
            out.error = error; // a limit holds the chain: further passes cannot get closer
            break;
        }
        out.error = error;
    }
    out.reached = out.error <= tolerance;
    return out;
}

void rotations_from_positions(std::span<const Vec3> before, std::span<const Vec3> after, std::span<Quat> rot) noexcept {
    const std::size_t n = std::min({before.size(), after.size(), rot.size()});
    Quat acc{}; // turn accumulated from the ancestors in the chain
    for (std::size_t i = 0; i < n; ++i) {
        if (i + 1 < n) {
            const Vec3 old_dir = acc.rotate(before[i + 1] - before[i]);
            const Quat delta = rotation_between(old_dir, after[i + 1] - after[i]);
            acc = normalize(delta * acc);
        }
        rot[i] = normalize(acc * rot[i]);
    }
}

Quat aim_rotation(Vec3 pivot, Vec3 aim, Vec3 target, float max_angle) noexcept {
    const Vec3 want = target - pivot;
    if (length(want) < kEps || length(aim) < kEps) return {};
    Quat q = rotation_between(aim, want);
    const float angle = std::acos(std::clamp(dot(normalize(aim), normalize(want)), -1.0f, 1.0f));
    if (angle > max_angle && angle > kEps) q = scale_rotation(q, std::max(0.0f, max_angle) / angle);
    return q;
}

Vec3 solve_body_offset(std::span<const BodyLimb> reach, std::span<const BodyLimb> support, const BodyOffsetOptions& o) noexcept {
    const float max_offset = std::isfinite(o.max_offset) ? std::max(o.max_offset, 0.0f) : 0.0f;
    Vec3 d{};
    if (max_offset <= 0.0f) return d;
    const auto limit = [&](Vec3 v) {
        const float l = length(v);
        return l > max_offset ? v * (max_offset / l) : v;
    };
    // Each planted limb pulls the body back onto the shell it can reach (in order; later passes
    // settle the conflicts between two feet).
    const auto supported = [&](Vec3 off) {
        for (const BodyLimb& l : support) {
            if (!(l.weight > 0.0f)) continue;
            const Vec3 v = l.root + off - l.target;
            const float dl = length(v);
            if (dl < kEps) continue;
            if (dl > l.reach) off = l.target + v * (l.reach / dl) - l.root;
            else if (dl < l.min_reach) off = l.target + v * (l.min_reach / dl) - l.root;
        }
        return off;
    };
    const std::uint32_t iterations = std::clamp(o.iterations, 1u, 64u);
    for (std::uint32_t it = 0; it < iterations; ++it) {
        Vec3 sum{};
        float weights = 0.0f;
        for (const BodyLimb& l : reach) {
            if (!(l.weight > 0.0f)) continue;
            const Vec3 v = l.target - (l.root + d);
            const float dl = length(v);
            if (dl <= l.reach || dl < kEps) continue;
            sum = sum + v * ((dl - l.reach) / dl * l.weight);
            weights += l.weight;
        }
        if (weights <= 0.0f) break;
        const Vec3 next = limit(supported(limit(d + sum * (1.0f / weights))));
        const bool settled = length(next - d) < 1e-5f;
        d = next;
        if (settled) break;
    }
    for (int pass = 0; pass < 4; ++pass) d = supported(d);
    d = limit(d);
    if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z)) return {};
    return d;
}

Vec3 balance_offset(Vec3 com, std::span<const Vec3> support, float margin, Vec3 up) noexcept {
    if (support.empty() || length(up) < kEps) return {};
    up = normalize(up);
    margin = std::isfinite(margin) ? std::max(margin, 0.0f) : 0.0f;
    // A basis of the ground plane; everything is measured in it.
    const Vec3 side = std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1};
    const Vec3 u = normalize(cross(up, side)), v = cross(up, u);
    struct P {
        float x, y;
    };
    const auto flat = [&](Vec3 q) { return P{dot(q, u), dot(q, v)}; };
    std::vector<P> pts;
    pts.reserve(support.size());
    for (const Vec3& q : support)
        if (std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z)) pts.push_back(flat(q));
    if (pts.empty()) return {};
    const P c = flat(com);
    if (!std::isfinite(c.x) || !std::isfinite(c.y)) return {};
    // Convex hull (Andrew's monotone chain), counter-clockwise.
    std::sort(pts.begin(), pts.end(), [](P a, P b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    const auto turn = [](P o, P a, P b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };
    std::vector<P> hull;
    for (int pass = 0; pass < 2; ++pass) {
        const std::size_t start = hull.size();
        for (std::size_t k = 0; k < pts.size(); ++k) {
            const P q = pass == 0 ? pts[k] : pts[pts.size() - 1 - k];
            while (hull.size() >= start + 2 && turn(hull[hull.size() - 2], hull.back(), q) <= 1e-9f) hull.pop_back();
            hull.push_back(q);
        }
        hull.pop_back();
    }
    if (hull.empty()) hull.push_back(pts.front());
    // Inside a hull of three or more points: balanced.
    if (hull.size() >= 3) {
        bool inside = true;
        for (std::size_t i = 0; i < hull.size() && inside; ++i) inside = turn(hull[i], hull[(i + 1) % hull.size()], c) >= 0.0f;
        if (inside) return {};
    }
    // Closest point of the hull's outline (a point or segment for one or two feet).
    P best = hull.front();
    float best_d2 = (c.x - best.x) * (c.x - best.x) + (c.y - best.y) * (c.y - best.y);
    const std::size_t edges = hull.size() == 1 ? 0 : (hull.size() == 2 ? 1 : hull.size());
    for (std::size_t i = 0; i < edges; ++i) {
        const P a = hull[i], b = hull[(i + 1) % hull.size()];
        const float ex = b.x - a.x, ey = b.y - a.y, len2 = ex * ex + ey * ey;
        const float t = len2 > 0.0f ? std::clamp(((c.x - a.x) * ex + (c.y - a.y) * ey) / len2, 0.0f, 1.0f) : 0.0f;
        const P q{a.x + ex * t, a.y + ey * t};
        const float d2 = (c.x - q.x) * (c.x - q.x) + (c.y - q.y) * (c.y - q.y);
        if (d2 < best_d2) {
            best_d2 = d2;
            best = q;
        }
    }
    const float dist = std::sqrt(best_d2);
    if (dist <= margin || dist < kEps) return {};
    const float k = (dist - margin) / dist;
    return u * ((best.x - c.x) * k) + v * ((best.y - c.y) * k);
}

Vec3 step_arc(Vec3 from, Vec3 to, float t, float height, Vec3 up) noexcept {
    const float u = std::isfinite(t) ? std::clamp(t, 0.0f, 1.0f) : 1.0f;
    const float s = u * u * (3.0f - 2.0f * u);
    const Vec3 n = length(up) > kEps ? normalize(up) : Vec3{0, 1, 0};
    return from + (to - from) * s + n * (4.0f * height * u * (1.0f - u));
}

int plan_balance_step(Vec3 com, std::span<const Vec3> feet, float margin, float max_step, Vec3& to, Vec3 up) noexcept {
    if (feet.empty() || !(max_step > 0.0f)) return -1;
    const Vec3 back = balance_offset(com, feet, margin, up);
    const float over = length(back);
    if (over < 1e-6f) return -1;
    const Vec3 dir = back * (-1.0f / over); // toward where the mass went
    std::vector<Vec3> moved(feet.begin(), feet.end());
    int best = -1;
    float best_left = over;
    for (std::size_t i = 0; i < feet.size(); ++i) {
        // Far enough that the mass ends inside the feet with the margin to spare, at most max_step.
        const float reach = std::min(over + margin, max_step);
        moved.assign(feet.begin(), feet.end());
        moved[i] = feet[i] + dir * reach;
        const float left = length(balance_offset(com, moved, margin, up));
        if (left + 1e-5f < best_left) {
            best_left = left;
            best = static_cast<int>(i);
            to = moved[i];
        }
    }
    return best;
}

// ---- component and scene application ---------------------------------------------------------

namespace {

using detail::IkRuntime;

struct Joint {
    Entity e;
    Vec3 pos;
    Quat rot;   // world
    Quat local; // current local rotation (animated input)
};

Quat parent_world_rotation(Scene& scene, Entity e) {
    const Entity p = scene.parent(e);
    if (p.is_null()) return {};
    Vec3 t, s;
    Quat r;
    decompose(scene.world_matrix(p), t, r, s);
    return r;
}

bool target_of(Scene& scene, const IkConstraintComponent& c, Vec3& pos, Quat* rot) {
    if (c.target == Uuid{}) {
        pos = c.target_position;
        return true;
    }
    const Entity t = scene.find(c.target);
    if (t.is_null()) return false;
    Vec3 s;
    Quat r;
    decompose(scene.world_matrix(t), pos, r, s);
    if (rot) *rot = r;
    return true;
}

std::uint32_t depth_of(Scene& scene, Entity e) {
    const auto* h = scene.world().get<scene::Hierarchy>(e);
    return h ? h->depth : 0;
}

// Collects `count` ancestors plus `end`, top first; false when the hierarchy is too shallow.
bool collect_chain(Scene& scene, Entity end, std::uint32_t count, std::vector<Entity>& out) {
    out.assign(count + 1, Entity{});
    Entity e = end;
    for (std::uint32_t i = 0; i <= count; ++i) {
        if (e.is_null() || !scene.world().get<scene::Transform>(e)) return false;
        out[count - i] = e;
        if (i < count) e = scene.parent(e);
    }
    return true;
}

} // namespace

void register_ik_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<IkConstraintComponent>("IKConstraint", "Animation")
            .enumeration(&IkConstraintComponent::solver, "solver", {"two_bone", "chain", "look_at"},
                         {.tooltip = "two_bone: limb (2 parents); chain: FABRIK over chain_length parents; look_at: aim"})
            .field(&IkConstraintComponent::enabled, "enabled")
            .field(&IkConstraintComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&IkConstraintComponent::target, "target", {.tooltip = "Entity to reach; empty = target_position", .hint = "entity"})
            .field(&IkConstraintComponent::target_position, "target_position", {.speed = 0.01f, .tooltip = "World position (no target entity)"})
            .field(&IkConstraintComponent::pole, "pole",
                   {.tooltip = "two_bone: the knee/elbow bends toward this entity; chain: the chain bends toward it", .hint = "entity"})
            .field(&IkConstraintComponent::match_rotation, "match_rotation", {.tooltip = "End joint takes the target entity's rotation"})
            .field(&IkConstraintComponent::chain_length, "chain_length", {.min = 0, .max = 64, .tooltip = "Parents the solver may rotate"})
            .field(&IkConstraintComponent::iterations, "iterations", {.min = 1, .max = 100})
            .field(&IkConstraintComponent::tolerance, "tolerance", {.min = 0, .max = 1, .speed = 0.0001f, .tooltip = "metres"})
            .field(&IkConstraintComponent::max_extension, "max_extension", {.min = 0.5f, .max = 1, .speed = 0.001f})
            .field(&IkConstraintComponent::aim_axis, "aim_axis", {.speed = 0.01f, .tooltip = "look_at: local axis pointed at the target"})
            .field(&IkConstraintComponent::max_angle, "max_angle", {.min = 0, .max = 180, .speed = 0.5f, .tooltip = "look_at: degrees"})
            .field(&IkConstraintComponent::max_bend, "max_bend",
                   {.min = 0, .max = 180, .speed = 0.5f, .tooltip = "chain: largest bend at each joint, degrees (180 = free)"})
            .field(&IkConstraintComponent::joint_limits, "joint_limits",
                   {.tooltip = "chain: (joint, degrees) keys from the top of the chain, interpolated; empty = max_bend"})
            .field(&IkConstraintComponent::max_twist, "max_twist",
                   {.min = 0, .max = 180, .speed = 0.5f, .tooltip = "two_bone and chain with match_rotation: largest twist of the end joint about its bone, degrees (180 = free)"})
            .field(&IkConstraintComponent::twist_share, "twist_share",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "two_bone: share of the end joint's twist given to the middle bone; chain: given to the bones above, fading toward the top"})
            .field(&IkConstraintComponent::twist_limits, "twist_limits",
                   {.tooltip = "(joint, degrees) keys from the top of the chain: the most shared twist each joint above the end takes; empty = no caps"})
            .commit();
        scene::Schema<FullBodyIkComponent>("FullBodyIK", "Animation")
            .field(&FullBodyIkComponent::enabled, "enabled")
            .field(&FullBodyIkComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&FullBodyIkComponent::hips_weight, "hips_weight",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of a hand's shortfall the hips move to close"})
            .field(&FullBodyIkComponent::max_hips_offset, "max_hips_offset", {.min = 0, .max = 2, .speed = 0.01f, .tooltip = "metres"})
            .field(&FullBodyIkComponent::spine_weight, "spine_weight",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of the remaining shortfall the spine lean closes"})
            .field(&FullBodyIkComponent::max_spine_angle, "max_spine_angle", {.min = 0, .max = 90, .speed = 0.5f, .tooltip = "degrees"})
            .field(&FullBodyIkComponent::pin_feet, "pin_feet", {.tooltip = "Leg targets stay in reach: crouch or lean instead of lifting a foot"})
            .field(&FullBodyIkComponent::iterations, "iterations",
                   {.min = 1, .max = 16, .tooltip = "Passes that solve hips, spine and balance together (1 = one hips move, then the spine)"})
            .field(&FullBodyIkComponent::balance, "balance",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of the centre of mass's overhang past the planted feet the hips move back"})
            .field(&FullBodyIkComponent::balance_margin, "balance_margin",
                   {.min = 0, .max = 0.5f, .speed = 0.005f, .tooltip = "metres the centre of mass may pass the feet's outline"})
            .field(&FullBodyIkComponent::stepping, "stepping",
                   {.tooltip = "Feet stay planted and step when their targets move away or the body leans past them"})
            .field(&FullBodyIkComponent::step_trigger, "step_trigger",
                   {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "metres a target moves (or the mass overhangs) before a foot steps"})
            .field(&FullBodyIkComponent::step_duration, "step_duration", {.min = 0.01f, .max = 2, .speed = 0.01f, .tooltip = "seconds"})
            .field(&FullBodyIkComponent::step_height, "step_height", {.min = 0, .max = 0.5f, .speed = 0.005f, .tooltip = "metres the foot lifts"})
            .field(&FullBodyIkComponent::max_step, "max_step", {.min = 0, .max = 2, .speed = 0.01f, .tooltip = "metres, the longest step that catches the body"})
            .commit();
    });
}

namespace detail {
void restore_body_ik(Scene& scene) {
    ecs::World& world = scene.world();
    world.each<BodyIkRuntime>([&](Entity e, BodyIkRuntime& rt) {
        if (!rt.has_written) return;
        rt.has_written = false;
        if (auto* t = world.get<scene::Transform>(e); t && t->position == rt.pelvis_written) t->position = rt.pelvis_input;
        for (std::size_t i = 0; i < rt.spine.size() && i < rt.spine_input.size() && i < rt.spine_written.size(); ++i)
            if (auto* t = world.alive(rt.spine[i]) ? world.get<scene::Transform>(rt.spine[i]) : nullptr; t && t->rotation == rt.spine_written[i])
                t->rotation = rt.spine_input[i];
    });
}
} // namespace detail

namespace {

Vec3 world_position(Scene& scene, Entity e) { return scene.world_matrix(e).transform_point({}); }

Quat world_rotation(Scene& scene, Entity e) {
    Vec3 t, sc;
    Quat r;
    decompose(scene.world_matrix(e), t, r, sc);
    return r;
}

// Moves every FullBodyIK pelvis (and leans its spine) before the limbs solve (ADR-0975).
void apply_body_ik(Scene& scene, IkStats& stats, float dt) {
    ecs::World& world = scene.world();
    std::vector<Entity> bodies;
    world.each<FullBodyIkComponent>([&](Entity e, FullBodyIkComponent& c) {
        if (c.enabled && c.weight > 0.0f && world.get<scene::Transform>(e)) bodies.push_back(e);
    });
    if (bodies.empty()) return;
    struct Limb {
        Entity top;
        Entity branch; // child of the pelvis holding the limb
        BodyLimb limb;
        Entity end;
    };
    std::vector<Limb> arms, legs;
    std::vector<BodyLimb> arm_limbs, leg_limbs;
    std::vector<Entity> chain;
    for (const Entity pelvis : bodies) {
        const FullBodyIkComponent c = *world.get<FullBodyIkComponent>(pelvis);
        arms.clear();
        legs.clear();
        world.each<IkConstraintComponent>([&](Entity end, IkConstraintComponent& ik) {
            if (!ik.enabled || !(ik.weight > 0.0f) || ik.solver != IkSolver::TwoBone) return;
            if (!scene.is_descendant(end, pelvis) || !collect_chain(scene, end, 2, chain) || chain[0] == pelvis) return;
            if (!scene.is_descendant(chain[0], pelvis)) return;
            Vec3 target;
            if (!target_of(scene, ik, target, nullptr)) return;
            const Vec3 a = world_position(scene, chain[0]), b = world_position(scene, chain[1]), t = world_position(scene, chain[2]);
            const float l1 = length(b - a), l2 = length(t - b);
            if (l1 < kEps || l2 < kEps) return;
            Entity branch = chain[0];
            while (!branch.is_null() && scene.parent(branch) != pelvis) branch = scene.parent(branch);
            if (branch.is_null()) return;
            Limb limb{chain[0], branch,
                      {a, target, (l1 + l2) * std::clamp(ik.max_extension, 0.01f, 1.0f), std::abs(l1 - l2) * 1.05f,
                       std::clamp(ik.weight, 0.0f, 1.0f)},
                      end};
            (branch == chain[0] ? legs : arms).push_back(limb);
        });
        const bool stepping = c.stepping && c.pin_feet && dt > 0.0f && std::isfinite(dt) && !legs.empty();
        if (arms.empty() && !stepping) continue;
        if (!world.has<detail::BodyIkRuntime>(pelvis)) world.add<detail::BodyIkRuntime>(pelvis);
        if (!stepping) world.get<detail::BodyIkRuntime>(pelvis)->feet.clear();
        if (stepping) {
            // Feet stay where they were planted; a foot whose target moved away steps to it (ADR-2508).
            for (const Limb& l : legs)
                if (!world.has<IkRuntime>(l.end)) world.add<IkRuntime>(l.end);
            auto& feet_state = world.get<detail::BodyIkRuntime>(pelvis)->feet;
            std::erase_if(feet_state, [&](const detail::FootStepState& f) {
                return std::none_of(legs.begin(), legs.end(), [&](const Limb& l) { return l.end == f.end; });
            });
            const float trigger = std::isfinite(c.step_trigger) ? std::max(c.step_trigger, 0.0f) : 0.15f;
            const float duration = std::isfinite(c.step_duration) ? std::max(c.step_duration, 0.01f) : 0.3f;
            const float height = std::isfinite(c.step_height) ? std::max(c.step_height, 0.0f) : 0.0f;
            bool any_flying = false;
            for (detail::FootStepState& f : feet_state) any_flying = any_flying || f.flying;
            for (Limb& l : legs) {
                auto it = std::find_if(feet_state.begin(), feet_state.end(), [&](const detail::FootStepState& f) { return f.end == l.end; });
                if (it == feet_state.end()) {
                    feet_state.push_back({l.end, l.limb.target, l.limb.target});
                    it = feet_state.end() - 1;
                }
                detail::FootStepState& f = *it;
                if (f.flying) {
                    f.t += dt;
                    if (f.t >= duration) {
                        f.flying = false;
                        f.planted = f.to;
                    }
                } else if (!any_flying && length(l.limb.target - f.target_at_plant) > trigger) {
                    f = {f.end, f.planted, l.limb.target, true, f.planted, l.limb.target, 0.0f};
                    any_flying = true;
                    ++stats.steps;
                }
                const Vec3 at = f.flying ? step_arc(f.from, f.to, f.t / duration, height) : f.planted;
                l.limb.target = at;
                IkRuntime& leg_rt = *world.get<IkRuntime>(l.end);
                leg_rt.has_step_target = true;
                leg_rt.step_target = at;
            }
            if (arms.empty()) continue;
        }
        auto& rt = *world.get<detail::BodyIkRuntime>(pelvis);
        auto* pt = world.get<scene::Transform>(pelvis);
        rt.spine.clear();
        rt.spine_input.clear();
        rt.spine_written.clear();
        const float w = std::clamp(c.weight, 0.0f, 1.0f);
        const float hips_w = std::clamp(c.hips_weight, 0.0f, 1.0f);
        const float spine_w = std::clamp(c.spine_weight, 0.0f, 1.0f);
        const float balance_w = std::isfinite(c.balance) ? std::clamp(c.balance, 0.0f, 1.0f) : 0.0f;
        const float max_offset = std::isfinite(c.max_hips_offset) ? std::max(c.max_hips_offset, 0.0f) : 0.0f;
        const float max_angle = std::clamp(c.max_spine_angle, 0.0f, 90.0f) * std::numbers::pi_v<float> / 180.0f;
        const std::uint32_t passes = std::clamp(c.iterations, 1u, 16u);
        const Entity parent = scene.parent(pelvis);
        const Mat4 parent_inv = parent.is_null() ? Mat4::identity() : inverse(scene.world_matrix(parent));
        const Vec3 pelvis_input = pt->position;
        rt.pelvis_input = pelvis_input;
        arm_limbs.clear();
        leg_limbs.clear();
        for (const Limb& l : arms) arm_limbs.push_back(l.limb);
        // A foot in the air does not hold the body (stepping, ADR-2508).
        std::vector<bool> leg_grounded(legs.size(), true);
        for (std::size_t i = 0; i < legs.size(); ++i)
            for (const detail::FootStepState& f : rt.feet)
                if (f.end == legs[i].end && f.flying) leg_grounded[i] = false;
        std::vector<std::size_t> support_legs;
        if (c.pin_feet)
            for (std::size_t i = 0; i < legs.size(); ++i)
                if (leg_grounded[i]) {
                    leg_limbs.push_back(legs[i].limb);
                    support_legs.push_back(i);
                }

        // Spine joints: the branch that holds the arms down to the joint they share (one arm: its
        // parent, skipping a clavicle).
        const Entity branch = arms.front().branch;
        std::size_t in_branch = 0;
        for (const Limb& l : arms) in_branch += l.branch == branch;
        std::vector<Entity> spine;
        if (branch != pelvis) {
            Entity shared = scene.parent(arms.front().top);
            for (const Limb& l : arms) {
                if (l.branch != branch) continue;
                while (!shared.is_null() && shared != branch && l.top != shared && !scene.is_descendant(l.top, shared)) shared = scene.parent(shared);
            }
            if (in_branch == 1 && shared != branch) {
                std::string n = world.get<scene::Name>(shared) ? world.get<scene::Name>(shared)->value : std::string{};
                for (char& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (n.find("shoulder") != std::string::npos || n.find("clavicle") != std::string::npos || n.find("collar") != std::string::npos)
                    shared = scene.parent(shared);
            }
            for (Entity e = shared; !e.is_null() && e != pelvis; e = scene.parent(e)) {
                spine.push_back(e);
                if (e == branch) break;
            }
            std::reverse(spine.begin(), spine.end());
            if (spine.empty() || spine.front() != branch) spine.clear();
        }
        std::vector<Quat> spine_local_input(spine.size());
        for (std::size_t i = 0; i < spine.size(); ++i) spine_local_input[i] = world.get<scene::Transform>(spine[i])->rotation;

        // Puts the pose at (hips offset, whole-spine turn) from the animated input, the turn shared
        // evenly along the spine and taken about the animated joints.
        std::vector<Quat> world_rot_input(spine.size());
        const auto pose = [&](Vec3 offset, Quat turn) {
            for (std::size_t i = 0; i < spine.size(); ++i) world.get<scene::Transform>(spine[i])->rotation = spine_local_input[i];
            pt->position = pelvis_input + parent_inv.transform_vector(offset);
            if (spine.empty()) return;
            for (std::size_t i = 0; i < spine.size(); ++i) world_rot_input[i] = world_rotation(scene, spine[i]);
            const Quat part = scale_rotation(turn, 1.0f / static_cast<float>(spine.size()));
            Quat parent_rot = world_rotation(scene, pelvis);
            Quat acc{};
            for (std::size_t i = 0; i < spine.size(); ++i) {
                acc = normalize(part * acc);
                const Quat solved = normalize(acc * world_rot_input[i]);
                world.get<scene::Transform>(spine[i])->rotation = normalize(parent_rot.conjugate() * solved);
                parent_rot = solved;
            }
        };
        const auto clamp_turn = [&](Quat q) {
            const float angle = 2.0f * std::acos(std::clamp(std::abs(q.w), 0.0f, 1.0f));
            return angle > max_angle && angle > kEps ? scale_rotation(q, max_angle / angle) : q;
        };
        const auto clamp_offset = [&](Vec3 v) {
            const float l = length(v);
            return l > max_offset ? v * (max_offset / l) : v;
        };

        // Centre of mass of everything under the pelvis, each bone weighted by its length at its
        // middle; a reaching arm counts as pointing at its target (it will once the limbs solve).
        std::vector<Entity> body_joints;
        if ((balance_w > 0.0f || stepping) && c.pin_feet && !legs.empty()) {
            std::vector<Entity> stack{pelvis};
            while (!stack.empty()) {
                const Entity e = stack.back();
                stack.pop_back();
                bool arm_part = false;
                for (const Limb& l : arms) arm_part = arm_part || (e != l.top && (scene.parent(e) == l.top || scene.is_descendant(e, l.top)));
                if (arm_part) continue;
                body_joints.push_back(e);
                for (const Entity ch : scene.children(e)) stack.push_back(ch);
            }
        }
        const auto centre_of_mass = [&] {
            Vec3 sum{};
            float mass = 0.0f;
            for (const Entity e : body_joints) {
                const Entity p = scene.parent(e);
                if (e == pelvis || p.is_null()) continue;
                const Vec3 a = world_position(scene, p), b = world_position(scene, e);
                const float m = length(b - a);
                sum = sum + (a + b) * (0.5f * m);
                mass += m;
            }
            for (const Limb& l : arms) {
                const Vec3 root = world_position(scene, l.top);
                Vec3 to = l.limb.target - root;
                const float dl = length(to);
                if (dl > l.limb.reach && dl > kEps) to = to * (l.limb.reach / dl);
                sum = sum + (root + to * 0.5f) * l.limb.reach;
                mass += l.limb.reach;
            }
            return mass > kEps ? sum * (1.0f / mass) : world_position(scene, pelvis);
        };
        std::vector<Vec3> feet;
        for (const std::size_t i : support_legs) feet.push_back(legs[i].limb.target);

        // Passes: hips toward what the arms fall short by (feet kept in reach), back under the mass,
        // then the spine leans for what is left. Every pass measures the current pose.
        Vec3 offset{};
        Quat turn{};
        for (std::uint32_t pass = 0; pass < passes; ++pass) {
            pose(offset, turn);
            for (std::size_t i = 0; i < arms.size(); ++i) arm_limbs[i].root = world_position(scene, arms[i].top);
            if (c.pin_feet)
                for (std::size_t i = 0; i < support_legs.size(); ++i) leg_limbs[i].root = world_position(scene, legs[support_legs[i]].top);
            const Vec3 step = solve_body_offset(arm_limbs, leg_limbs, {.max_offset = max_offset}) * hips_w;
            offset = clamp_offset(offset + step);
            pose(offset, turn);
            if (!body_joints.empty() && balance_w > 0.0f) {
                const Vec3 back = balance_offset(centre_of_mass(), feet, c.balance_margin) * balance_w;
                if (length(back) > 1e-6f) {
                    Vec3 next = clamp_offset(offset + back);
                    // The feet still win: a step back the legs cannot reach is pulled in again.
                    pose(next, turn);
                    for (std::size_t i = 0; i < support_legs.size(); ++i) leg_limbs[i].root = world_position(scene, legs[support_legs[i]].top);
                    next = clamp_offset(next + solve_body_offset({}, leg_limbs, {.max_offset = max_offset}));
                    offset = next;
                    pose(offset, turn);
                }
            }
            if (spine_w > 0.0f && !spine.empty()) {
                Vec3 mean{}, gap{};
                float gap_w = 0.0f;
                for (const Limb& l : arms) {
                    if (l.branch != branch) continue;
                    const Vec3 root = world_position(scene, l.top);
                    mean = mean + root;
                    const Vec3 v = l.limb.target - root;
                    const float dl = length(v);
                    if (dl > l.limb.reach && dl > kEps) {
                        gap = gap + v * ((dl - l.limb.reach) / dl * l.limb.weight);
                        gap_w += l.limb.weight;
                    }
                }
                if (gap_w > 0.0f && in_branch > 0) {
                    mean = mean * (1.0f / static_cast<float>(in_branch));
                    gap = gap * (1.0f / gap_w);
                    const Vec3 pivot = world_position(scene, branch);
                    turn = clamp_turn(normalize(rotation_between(mean - pivot, mean + gap * spine_w - pivot) * turn));
                    pose(offset, turn);
                }
            }
        }
        // Stepping (ADR-2508): a centre of mass still past the planted feet by more than the
        // trigger after the hips and spine did what they could takes a step to catch it.
        if (stepping && !body_joints.empty() && feet.size() == legs.size()) {
            const float trigger = std::isfinite(c.step_trigger) ? std::max(c.step_trigger, 0.0f) : 0.15f;
            const Vec3 com = centre_of_mass();
            if (length(balance_offset(com, feet, c.balance_margin)) > trigger) {
                Vec3 to;
                const float max_step = std::isfinite(c.max_step) ? std::max(c.max_step, 0.0f) : 0.0f;
                if (const int foot = plan_balance_step(com, feet, c.balance_margin, max_step, to); foot >= 0) {
                    for (detail::FootStepState& f : rt.feet)
                        if (f.end == legs[static_cast<std::size_t>(foot)].end) {
                            // The leg target stays where it was, so no drift step brings it back.
                            f = {f.end, f.planted, f.target_at_plant, true, f.planted, to, 0.0f};
                            ++stats.steps;
                        }
                }
            }
        }
        // The weight blends the solved body with the animated one.
        pose(offset * w, clamp_turn(scale_rotation(turn, w)));
        rt.pelvis_written = pt->position;
        for (std::size_t i = 0; i < spine.size(); ++i) {
            rt.spine.push_back(spine[i]);
            rt.spine_input.push_back(spine_local_input[i]);
            rt.spine_written.push_back(world.get<scene::Transform>(spine[i])->rotation);
        }
        rt.has_written = true;
        const bool turned = 2.0f * std::acos(std::clamp(std::abs(turn.w), 0.0f, 1.0f)) * w > 1e-5f;
        if (length(offset * w) > 1e-6f || turned) ++stats.bodies;
    }
}

} // namespace

IkStats apply_ik(Scene& scene, float dt) {
    IkStats stats;
    ecs::World& world = scene.world();
    detail::restore_body_ik(scene);
    world.each<IkRuntime>([](Entity, IkRuntime& rt) { rt.has_step_target = false; });
    std::vector<Entity> ends;
    world.each<IkConstraintComponent>([&](Entity e, IkConstraintComponent& c) {
        if (c.enabled && c.weight > 0.0f) ends.push_back(e);
    });
    if (ends.empty()) return stats;
    apply_body_ik(scene, stats, dt);
    // Parents first: a spine look-at runs before the arm IK that hangs off it.
    std::stable_sort(ends.begin(), ends.end(), [&](Entity a, Entity b) { return depth_of(scene, a) < depth_of(scene, b); });
    for (const Entity e : ends)
        if (!world.has<IkRuntime>(e)) world.add<IkRuntime>(e);

    std::vector<Joint> joints;
    std::vector<Vec3> before, after;
    std::vector<Quat> world_rot;
    for (const Entity end : ends) {
        const IkConstraintComponent c = *world.get<IkConstraintComponent>(end);
        IkRuntime& rt = *world.get<IkRuntime>(end);
        ++stats.constraints;
        const std::uint32_t count = c.solver == IkSolver::TwoBone ? 2u : c.chain_length;
        Vec3 target;
        Quat target_rot{};
        const bool has_target_rot = c.target != Uuid{};
        if ((c.solver != IkSolver::LookAt && count == 0) || !collect_chain(scene, end, count, rt.joints) ||
            !target_of(scene, c, target, &target_rot)) {
            ++stats.invalid;
            continue;
        }
        if (rt.has_step_target) target = rt.step_target; // a stepping foot (ADR-2508)
        const std::size_t n = rt.joints.size();
        // Input pose: the current local rotations, unless they are exactly what IK wrote last time
        // (nothing re-animated them), in which case the remembered input is used.
        const bool cached = rt.input.size() == n && rt.output.size() == n;
        joints.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            auto* t = world.get<scene::Transform>(rt.joints[i]);
            Quat local = t->rotation;
            if (cached && local == rt.output[i]) local = rt.input[i];
            t->rotation = local;
            joints[i].e = rt.joints[i];
            joints[i].local = local;
        }
        for (std::size_t i = 0; i < n; ++i) {
            Vec3 s;
            decompose(scene.world_matrix(joints[i].e), joints[i].pos, joints[i].rot, s);
        }
        const Quat top_parent = parent_world_rotation(scene, joints[0].e);

        world_rot.resize(n);
        for (std::size_t i = 0; i < n; ++i) world_rot[i] = joints[i].rot;
        bool valid = true;
        if (c.solver == IkSolver::LookAt) {
            const Vec3 aim = joints[n - 1].rot.rotate(length(c.aim_axis) > kEps ? normalize(c.aim_axis) : Vec3{0, 0, 1});
            const Quat total = aim_rotation(joints[n - 1].pos, aim, target, c.max_angle * std::numbers::pi_v<float> / 180.0f);
            // Shared evenly: joint k (top first) gets (k + 1) parts of the turn in world space.
            const Quat part = scale_rotation(total, 1.0f / static_cast<float>(n));
            Quat acc{};
            for (std::size_t i = 0; i < n; ++i) {
                acc = normalize(part * acc);
                world_rot[i] = normalize(acc * joints[i].rot);
            }
        } else {
            before.resize(n);
            for (std::size_t i = 0; i < n; ++i) before[i] = joints[i].pos;
            after = before;
            if (c.solver == IkSolver::TwoBone) {
                Vec3 hint = joints[1].pos;
                if (c.pole != Uuid{}) {
                    const Entity pole = scene.find(c.pole);
                    if (!pole.is_null()) hint = scene.world_matrix(pole).transform_point({});
                }
                const TwoBoneResult r = solve_two_bone(before[0], before[1], before[2], target, hint, c.max_extension);
                if (length(before[1] - before[0]) < kEps || length(before[2] - before[1]) < kEps) valid = false;
                if (!r.reached) ++stats.unreachable;
                after[1] = r.mid;
                after[2] = r.tip;
            } else {
                for (std::size_t i = 0; i + 1 < n; ++i)
                    if (length(before[i + 1] - before[i]) < kEps) valid = false;
                constexpr float kRad = std::numbers::pi_v<float> / 180.0f;
                FabrikOptions fo{.max_iterations = std::max(1u, c.iterations),
                                 .tolerance = std::max(0.0f, c.tolerance),
                                 .max_bend = std::clamp(c.max_bend, 0.0f, 180.0f) * kRad};
                // Joint j's limit applies to the bone leaving joint j (index j).
                std::vector<float> limits;
                if (!c.joint_limits.empty()) {
                    limits.resize(n - 1);
                    for (std::size_t j = 0; j + 1 < n; ++j)
                        limits[j] = std::clamp(scene::sample_curve(c.joint_limits, static_cast<float>(j), scene::kMaxListLength, c.max_bend),
                                               0.0f, 180.0f) * kRad;
                    fo.joint_max_bend = limits;
                }
                if (c.pole != Uuid{})
                    if (const Entity pole = scene.find(c.pole); !pole.is_null()) {
                        fo.has_pole = true;
                        fo.pole = scene.world_matrix(pole).transform_point({});
                    }
                const FabrikResult r = solve_fabrik(after, target, fo);
                if (!r.reached) ++stats.unreachable;
            }
            rotations_from_positions(before, after, world_rot);
            if (c.match_rotation && has_target_rot) {
                const bool twist_rules = n >= 2 && (c.max_twist < 180.0f || c.twist_share > 0.0f);
                const Vec3 bone = after[n - 1] - after[n - 2];
                if (twist_rules && length(bone) > kEps) {
                    // Swing-twist split of the end's turn away from the solved chain, about the last
                    // bone (ADR-0975; chains since ADR-1463): the twist is limited and `twist_share` of
                    // it is handed to the bones above, the bone just above the end taking all of the
                    // share and each one higher up a linearly smaller part (the top bone none, unless
                    // it is the only one), each about its own solved bone so no joint moves.
                    const Vec3 axis = normalize(bone);
                    Quat delta = normalize(target_rot * world_rot[n - 1].conjugate());
                    if (delta.w < 0) delta = {-delta.x, -delta.y, -delta.z, -delta.w};
                    const float p = delta.x * axis.x + delta.y * axis.y + delta.z * axis.z;
                    const float twist = 2.0f * std::atan2(p, delta.w); // (-pi, pi]
                    const Quat twist_q = std::abs(p) + std::abs(delta.w) > kEps ? normalize(Quat{axis.x * p, axis.y * p, axis.z * p, delta.w}) : Quat{};
                    const Quat swing = normalize(delta * twist_q.conjugate());
                    const float lim = std::clamp(c.max_twist, 0.0f, 180.0f) * std::numbers::pi_v<float> / 180.0f;
                    const float kept = std::clamp(twist, -lim, lim);
                    const float share = std::clamp(c.twist_share, 0.0f, 1.0f);
                    // Bones above the end: joint i owns the bone after[i] -> after[i + 1].
                    const std::size_t inner = n - 2; // joints 1..n-2 (joint 0 only when n == 2)
                    for (std::size_t i = (n == 2 ? 0 : 1); i + 1 < n && share > 0.0f; ++i) {
                        const Vec3 own = after[i + 1] - after[i];
                        if (length(own) <= kEps) continue;
                        const float part = n == 2 ? share : share * static_cast<float>(i) / static_cast<float>(inner);
                        float angle = kept * part;
                        if (!c.twist_limits.empty()) {
                            const float cap = std::clamp(scene::sample_curve(c.twist_limits, static_cast<float>(i), scene::kMaxListLength, 180.0f),
                                                         0.0f, 180.0f) * std::numbers::pi_v<float> / 180.0f;
                            angle = std::clamp(angle, -cap, cap);
                        }
                        world_rot[i] = normalize(Quat::axis_angle(normalize(own), angle) * world_rot[i]);
                    }
                    world_rot[n - 1] = normalize(swing * Quat::axis_angle(axis, kept) * world_rot[n - 1]);
                } else {
                    world_rot[n - 1] = target_rot;
                }
            }
        }
        if (!valid) {
            ++stats.invalid;
            continue;
        }
        // World rotations back to local, blended with the animated pose by weight.
        const float w = std::clamp(c.weight, 0.0f, 1.0f);
        rt.input.resize(n);
        rt.output.resize(n);
        Quat parent = top_parent;
        for (std::size_t i = 0; i < n; ++i) {
            const Quat solved = normalize(parent.conjugate() * world_rot[i]);
            const Quat local = w >= 1.0f ? solved : nlerp(joints[i].local, solved, w);
            auto* t = world.get<scene::Transform>(joints[i].e);
            t->rotation = local;
            rt.input[i] = joints[i].local;
            rt.output[i] = local;
            parent = normalize(parent * local);
        }
        ++stats.solved;
    }
    return stats;
}

void ik_lines(Scene& scene, const std::function<void(Vec3, Vec3)>& emit) {
    std::vector<Entity> chain;
    scene.world().each<IkConstraintComponent>([&](Entity end, IkConstraintComponent& c) {
        if (!c.enabled) return;
        const std::uint32_t count = c.solver == IkSolver::TwoBone ? 2u : c.chain_length;
        if (!collect_chain(scene, end, count, chain)) return;
        for (std::size_t i = 0; i + 1 < chain.size(); ++i)
            emit(scene.world_matrix(chain[i]).transform_point({}), scene.world_matrix(chain[i + 1]).transform_point({}));
        // Pole: a line from the middle of the chain to the pole entity.
        if (c.pole != Uuid{} && c.solver != IkSolver::LookAt && chain.size() >= 3)
            if (const Entity pole = scene.find(c.pole); !pole.is_null())
                emit(scene.world_matrix(chain[chain.size() / 2]).transform_point({}), scene.world_matrix(pole).transform_point({}));
        Vec3 t;
        if (!target_of(scene, c, t, nullptr)) return;
        constexpr float s = 0.05f;
        emit(t - Vec3{s, 0, 0}, t + Vec3{s, 0, 0});
        emit(t - Vec3{0, s, 0}, t + Vec3{0, s, 0});
        emit(t - Vec3{0, 0, s}, t + Vec3{0, 0, s});
    });
}

namespace detail {
void restore_ik_input(Scene& scene, Entity end) {
    auto* rt = scene.world().get<IkRuntime>(end);
    if (!rt || rt->input.size() != rt->joints.size() || rt->output.size() != rt->joints.size()) return;
    for (std::size_t i = 0; i < rt->joints.size(); ++i)
        if (auto* t = scene.world().alive(rt->joints[i]) ? scene.world().get<scene::Transform>(rt->joints[i]) : nullptr;
            t && t->rotation == rt->output[i])
            t->rotation = rt->input[i];
}

void set_ik_output_rotation(Scene& scene, Entity end, Entity joint, Quat local) {
    auto* rt = scene.world().get<IkRuntime>(end);
    if (!rt || rt->output.size() != rt->joints.size()) return;
    for (std::size_t i = 0; i < rt->joints.size(); ++i)
        if (rt->joints[i] == joint) rt->output[i] = local;
}
} // namespace detail

} // namespace gamut::animation
