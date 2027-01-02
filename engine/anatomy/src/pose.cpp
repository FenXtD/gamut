// SPDX-License-Identifier: Apache-2.0
// Pose presets (ADR-0603). Each pose is a short list of rotations about axes of the rest pose's
// world frame (Y up, +Z forward, +X the character's left), applied at a joint and inherited by
// its children, so a pose reads like a sculptor's instructions ("raise the left upper arm 50
// degrees about Z") and works on every body the generator makes. Afterwards the hips are moved
// vertically so the lowest foot joint is back at its rest height: squats sit, they do not sink.
#include "gamut/anatomy/anatomy.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace gamut::anatomy {

namespace {

using math::Quat;
using math::Vec3;

struct Turn {
    std::string_view joint;
    Vec3 axis;
    float degrees;
};

struct PoseDef {
    PoseInfo info;
    std::initializer_list<Turn> turns;
};

constexpr Vec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1};

// Rest is the A-pose: upper arms about 50 degrees below horizontal.
const PoseDef kPoses[] = {
    {{"a_pose", "A-pose", "The rest pose the body is built in"}, {}},
    {{"t_pose", "T-pose", "Arms level with the shoulders"},
     {{"UpperArm.L", Z, 50}, {"UpperArm.R", Z, -50}}},
    {{"relaxed", "Relaxed", "Arms down, elbows soft, weight even"},
     {{"UpperArm.L", Z, -32}, {"UpperArm.R", Z, 32}, {"LowerArm.L", X, -14}, {"LowerArm.R", X, -14},
      {"Hand.L", Z, -6}, {"Hand.R", Z, 6}}},
    {{"contrapposto", "Contrapposto", "Weight on the right leg, hips and shoulders counter-tilted"},
     {{"Hips", Z, 4}, {"Spine", Z, -3}, {"Chest", Z, -3}, {"Neck", Z, 2}, {"Head", Z, 3},
      {"UpperLeg.R", Z, -4}, {"UpperLeg.L", Z, -4}, {"UpperLeg.L", X, -10}, {"LowerLeg.L", X, 18}, {"Foot.L", X, -6},
      {"UpperArm.L", Z, -34}, {"UpperArm.R", Z, 30}, {"LowerArm.L", X, -10}, {"LowerArm.R", X, -24}}},
    {{"stride", "Stride", "Mid-step: left leg forward, arms swinging opposite"},
     {{"Hips", Y, -6}, {"Chest", Y, 10}, {"UpperLeg.L", X, -26}, {"LowerLeg.L", X, 12}, {"Foot.L", X, 10},
      {"UpperLeg.R", X, 18}, {"LowerLeg.R", X, 26}, {"Foot.R", X, -12},
      {"UpperArm.L", Z, -36}, {"UpperArm.L", X, 22}, {"UpperArm.R", Z, 36}, {"UpperArm.R", X, -24},
      {"LowerArm.L", X, -12}, {"LowerArm.R", X, -30}}},
    {{"squat", "Squat", "Deep squat, heels down, arms forward for balance"},
     {{"Spine", X, 22}, {"Chest", X, 10}, {"Head", X, -20},
      {"UpperLeg.L", X, -100}, {"UpperLeg.R", X, -100}, {"UpperLeg.L", Y, -10}, {"UpperLeg.R", Y, 10},
      {"LowerLeg.L", X, 115}, {"LowerLeg.R", X, 115}, {"Foot.L", X, -15}, {"Foot.R", X, -15},
      {"UpperArm.L", Z, -38}, {"UpperArm.R", Z, 38}, {"UpperArm.L", X, -75}, {"UpperArm.R", X, -75}}},
    {{"reach", "Reach", "Right arm stretched overhead, body leaning into it"},
     {{"Spine", Z, 4}, {"Chest", Z, 6}, {"Head", X, -12}, {"UpperArm.R", Z, -138}, {"UpperArm.R", X, -8},
      {"UpperArm.L", Z, -30}, {"LowerArm.L", X, -12}}},
};

int find_joint(std::span<const Joint> rest, std::string_view name) {
    for (std::size_t i = 0; i < rest.size(); ++i)
        if (rest[i].name == name) return int(i);
    return -1;
}

Quat normalized(Quat q) {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return n > 0 ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{};
}

} // namespace

std::span<const PoseInfo> poses() noexcept {
    static const auto list = [] {
        std::vector<PoseInfo> v;
        for (const PoseDef& p : kPoses) v.push_back(p.info);
        return v;
    }();
    return list;
}

std::optional<Pose> pose(std::span<const Joint> rest, std::string_view id) {
    const PoseDef* def = nullptr;
    for (const PoseDef& p : kPoses)
        if (p.info.id == id) def = &p;
    if (!def) return std::nullopt;
    const std::size_t n = rest.size();
    // Per-joint delta in rest world space (later turns of the same joint apply after earlier ones).
    std::vector<Quat> delta(n);
    for (const Turn& t : def->turns) {
        const int j = find_joint(rest, t.joint);
        if (j < 0) continue;
        delta[std::size_t(j)] = Quat::axis_angle(t.axis, t.degrees * 3.14159265f / 180.0f) * delta[std::size_t(j)];
    }
    return pose_from_turns(rest, delta, std::string(def->info.label));
}

namespace {

// ADR-0649: how far the hanging forearm and hand of one side sink into the rest of the body.
// The body's outer surface is sampled on a 1.5 cm (height, depth) grid as the outermost lateral
// coordinate of every vertex not on that arm; each forearm or hand vertex in an occupied cell is
// compared with it. Returns the deepest penetration plus `clearance` (metres, <= 0 when clear) and
// that vertex's distance from the shoulder joint, so the caller can turn the arm by about p / r.
struct ArmGap {
    float depth{-1};
    float radius{0.3f};
};

ArmGap arm_gap(const Body& body, const std::vector<Vec3>& pos, const std::vector<int>& side_of, int side, Vec3 shoulder,
               float clearance) {
    constexpr float cell = 0.015f;
    const float sx = side == 0 ? 1.0f : -1.0f; // left is +x
    std::unordered_map<std::int64_t, float> outer;
    const auto key = [&](const Vec3& q) {
        return (std::int64_t(std::floor(q.y / cell)) << 32) ^ (std::int64_t(std::floor(q.z / cell)) & 0xffffffff);
    };
    for (std::size_t v = 0; v < pos.size(); ++v) {
        if (side_of[v] >= 0) continue; // either arm (including the upper arms and armpits)
        const float x = sx * pos[v].x;
        auto [it, fresh] = outer.try_emplace(key(pos[v]), x);
        if (!fresh) it->second = std::max(it->second, x);
    }
    ArmGap g;
    for (std::size_t v = 0; v < pos.size(); ++v) {
        if (side_of[v] != side * 2 + 1) continue; // the forearm and hand of this side only
        const auto it = outer.find(key(pos[v]));
        if (it == outer.end()) continue;
        const float d = it->second + clearance - sx * pos[v].x;
        if (d > g.depth) g.depth = d, g.radius = std::max(0.05f, math::length(pos[v] - shoulder));
    }
    (void)body;
    return g;
}

} // namespace

namespace {
// The preset fitted to the skin (ADR-0649); `turns_out` receives the per-joint turns it used.
std::optional<Pose> pose_fitted(const Body& body, std::string_view id, std::vector<Quat>* turns_out);
} // namespace

std::optional<Pose> pose(const Body& body, std::string_view id) { return pose_fitted(body, id, nullptr); }

namespace {
std::optional<Pose> pose_fitted(const Body& body, std::string_view id, std::vector<Quat>* turns_out) {
    const std::span<const Joint> rest = body.joints;
    const PoseDef* def = nullptr;
    for (const PoseDef& p : kPoses)
        if (p.info.id == id) def = &p;
    if (!def) return std::nullopt;
    const std::size_t n = rest.size();
    std::vector<Quat> base(n);
    for (const Turn& t : def->turns) {
        const int j = find_joint(rest, t.joint);
        if (j < 0) continue;
        base[std::size_t(j)] = Quat::axis_angle(t.axis, t.degrees * 3.14159265f / 180.0f) * base[std::size_t(j)];
    }
    Pose out = pose_from_turns(rest, base, std::string(def->info.label));
    if (turns_out) *turns_out = base;
    if (body.skin_weights.size() != body.positions.size() || body.skin_joints.size() != body.positions.size())
        return out;
    // ADR-0649: arms that hang beside the body open just enough for the forearm and hand to clear
    // the hips and thighs (wider hips, fuller bodies), at most kMaxOpen degrees per side.
    const int ua[2] = {find_joint(rest, "UpperArm.L"), find_joint(rest, "UpperArm.R")};
    const int la[2] = {find_joint(rest, "LowerArm.L"), find_joint(rest, "LowerArm.R")};
    const int hips = find_joint(rest, "Hips");
    if (ua[0] < 0 || ua[1] < 0 || la[0] < 0 || la[1] < 0 || hips < 0) return out;
    // Per joint: -1 not on an arm, side*2 the upper arm, side*2+1 below the elbow.
    std::vector<int> joint_side(n, -1);
    for (std::size_t j = 0; j < n; ++j) {
        for (int s = 0; s < 2; ++s) {
            if (int(j) == ua[s]) joint_side[j] = s * 2;
            for (int a = int(j); a >= 0; a = rest[std::size_t(a)].parent)
                if (a == la[s]) joint_side[j] = s * 2 + 1;
            if (joint_side[j] < 0)
                for (int a = rest[j].parent; a >= 0; a = rest[std::size_t(a)].parent)
                    if (a == ua[s]) joint_side[j] = s * 2;
        }
    }
    std::vector<int> side_of(body.positions.size(), -1);
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        int best = 0;
        for (int k = 1; k < 4; ++k)
            if (body.skin_weights[v][std::size_t(k)] > body.skin_weights[v][std::size_t(best)]) best = k;
        // A vertex belongs to an arm when most of its weight is on that arm's joints.
        float on[4] = {0, 0, 0, 0};
        for (int k = 0; k < kSkinInfluences; ++k) {
            const int js = joint_side[body.skin_joints[v][std::size_t(k)]];
            if (js >= 0) on[js] += body.skin_weights[v][std::size_t(k)];
        }
        const int js = joint_side[body.skin_joints[v][std::size_t(best)]];
        if (js >= 0) side_of[v] = (on[js & ~1] + on[js | 1]) > 0.5f ? js : -1;
    }
    constexpr float kMaxOpen = 20.0f, kClearance = 0.004f;
    float open[2] = {0, 0};
    std::vector<Vec3> P, N;
    for (int iter = 0; iter < 8; ++iter) {
        skin(body, out, P, N);
        bool moved = false;
        for (int s = 0; s < 2; ++s) {
            // Only an arm whose elbow hangs below the shoulder and beside the hips.
            const Vec3 sh = out.world_position[std::size_t(ua[s])], el = out.world_position[std::size_t(la[s])];
            if (el.y > sh.y - 0.1f || el.y < out.world_position[std::size_t(hips)].y - 0.25f) continue;
            if (open[s] >= kMaxOpen) continue;
            const ArmGap g = arm_gap(body, P, side_of, s, sh, kClearance);
            if (g.depth <= 0.0f) continue;
            const float step = std::clamp(g.depth / g.radius * 57.29578f * 1.1f, 0.5f, 6.0f);
            open[s] = std::min(kMaxOpen, open[s] + step);
            moved = true;
        }
        if (!moved) break;
        std::vector<Quat> delta = base;
        for (int s = 0; s < 2; ++s)
            if (open[s] > 0.0f)
                delta[std::size_t(ua[s])] =
                    Quat::axis_angle(Z, (s == 0 ? open[s] : -open[s]) * 3.14159265f / 180.0f) * delta[std::size_t(ua[s])];
        out = pose_from_turns(rest, delta, std::string(def->info.label));
        if (turns_out) *turns_out = delta;
    }
    return out;
}

// Shortest-arc rotation taking direction a to direction b.
Quat arc(Vec3 a, Vec3 b) {
    a = math::normalize(a), b = math::normalize(b);
    const float c = std::clamp(math::dot(a, b), -1.0f, 1.0f);
    Vec3 ax = math::cross(a, b);
    if (math::length(ax) < 1e-6f) {
        if (c > 0) return Quat{};
        ax = std::abs(a.x) < 0.9f ? math::cross(a, Vec3{1, 0, 0}) : math::cross(a, Vec3{0, 1, 0});
    }
    return Quat::axis_angle(math::normalize(ax), std::acos(c));
}

// Per joint: the posed world rotation relative to rest (A_j = A_parent * D_j, see pose_from_turns).
std::vector<Quat> world_turns(std::span<const Joint> rest, std::span<const Quat> D) {
    std::vector<Quat> A(rest.size());
    for (std::size_t j = 0; j < rest.size(); ++j) A[j] = rest[j].parent >= 0 ? A[std::size_t(rest[j].parent)] * D[j] : D[j];
    return A;
}

// Turn joint j (and its children) by the world rotation R about its own position.
void turn_world(std::span<const Joint> rest, std::vector<Quat>& D, int j, Quat R) {
    const std::vector<Quat> A = world_turns(rest, D);
    const Quat Ap = rest[std::size_t(j)].parent >= 0 ? A[std::size_t(rest[std::size_t(j)].parent)] : Quat{};
    D[std::size_t(j)] = normalized(Ap.conjugate() * R * Ap * D[std::size_t(j)]);
}
} // namespace

std::optional<Pose> pose(const Body& body, const PoseEdit& edit, float* miss_m) {
    const std::span<const Joint> rest = body.joints;
    const std::size_t n = rest.size();
    std::vector<Quat> D(n);
    std::string name = "Custom";
    if (!edit.base.empty()) {
        const std::optional<Pose> b = pose_fitted(body, edit.base, &D);
        if (!b) return std::nullopt;
        name = b->name;
        D.resize(n);
    }
    for (const PoseEdit::Turn& t : edit.turns) {
        const int j = find_joint(rest, t.joint);
        if (j < 0 || math::length(t.axis) < 1e-6f) continue;
        D[std::size_t(j)] = Quat::axis_angle(math::normalize(t.axis), t.degrees * 3.14159265f / 180.0f) * D[std::size_t(j)];
    }
    float miss = 0;
    for (const PoseEdit::Reach& r : edit.reach) {
        const int e = find_joint(rest, r.effector), an = find_joint(rest, r.anchor);
        if (e < 0 || an < 0) continue;
        // The limb: the nearest ancestors LowerArm.*/LowerLeg.* (middle) and UpperArm.*/UpperLeg.* (root).
        int mid = -1, root = -1;
        for (int a = rest[std::size_t(e)].parent; a >= 0; a = rest[std::size_t(a)].parent) {
            const std::string& nm = rest[std::size_t(a)].name;
            if (mid < 0 && (nm.starts_with("LowerArm.") || nm.starts_with("LowerLeg."))) mid = a; // not the twist joints
            else if (mid >= 0 && (nm.starts_with("UpperArm.") || nm.starts_with("UpperLeg."))) { root = a; break; }
        }
        if (mid < 0 || root < 0) continue;
        float last = 0;
        for (int iter = 0; iter < 4; ++iter) {
            Pose P = pose_from_turns(rest, D);
            const std::vector<Quat> A = world_turns(rest, D);
            const Vec3 goal = P.world_position[std::size_t(an)] + A[std::size_t(an)].rotate(r.offset);
            Vec3 S = P.world_position[std::size_t(root)], E = P.world_position[std::size_t(mid)], T = P.world_position[std::size_t(e)];
            const float l1 = math::length(E - S), l2 = math::length(T - E);
            const float d = std::clamp(math::length(goal - S), std::abs(l1 - l2) + 1e-3f, l1 + l2 - 1e-3f);
            // 1. Bend the middle joint to the interior angle the distance needs.
            const float th = std::acos(std::clamp(math::dot(math::normalize(S - E), math::normalize(T - E)), -1.0f, 1.0f));
            const float th2 = std::acos(std::clamp((l1 * l1 + l2 * l2 - d * d) / (2 * l1 * l2), -1.0f, 1.0f));
            Vec3 bend = math::cross(E - S, T - E);
            if (math::length(bend) < 1e-6f) bend = math::cross(E - S, r.pole);
            if (math::length(bend) > 1e-6f) turn_world(rest, D, mid, Quat::axis_angle(math::normalize(bend), th - th2));
            // 2. Swing the root so the effector points at the goal.
            P = pose_from_turns(rest, D);
            T = P.world_position[std::size_t(e)];
            turn_world(rest, D, root, arc(T - S, goal - S));
            // 3. Twist about the root-goal axis so the middle joint lies towards the pole.
            P = pose_from_turns(rest, D);
            E = P.world_position[std::size_t(mid)];
            const Vec3 ax = math::normalize(goal - S);
            const Vec3 pe = (E - S) - ax * math::dot(E - S, ax), pp = r.pole - ax * math::dot(r.pole, ax);
            if (math::length(pe) > 1e-4f && math::length(pp) > 1e-4f) turn_world(rest, D, root, arc(pe, pp));
            P = pose_from_turns(rest, D);
            last = math::length(P.world_position[std::size_t(e)] - goal);
            if (last < 5e-4f) break;
        }
        miss = std::max(miss, last);
    }
    if (miss_m) *miss_m = miss;
    return pose_from_turns(rest, D, name);
}

Pose pose_from_turns(std::span<const Joint> rest, std::span<const Quat> delta, std::string name) {
    const std::size_t n = rest.size();
    Pose out;
    out.name = std::move(name);
    out.rotation.resize(n);
    out.translation.resize(n);
    for (std::size_t j = 0; j < n; ++j) {
        // local' = W_parent^-1 * D * W_joint: the joint turns by D in the parent's rest frame.
        const Quat wp = rest[j].parent >= 0 ? rest[std::size_t(rest[j].parent)].world_rotation : Quat{};
        out.rotation[j] = normalized(wp.conjugate() * delta[j] * rest[j].world_rotation);
        out.translation[j] = rest[j].translation;
    }
    // Forward kinematics, then ground the feet. Joints are stored parents first.
    std::vector<Quat> wr(n);
    std::vector<Vec3> wt(n);
    const auto fk = [&] {
        for (std::size_t j = 0; j < n; ++j) {
            const int p = rest[j].parent;
            if (p < 0) {
                wr[j] = out.rotation[j];
                wt[j] = out.translation[j];
            } else {
                wr[j] = wr[std::size_t(p)] * out.rotation[j];
                wt[j] = wt[std::size_t(p)] + wr[std::size_t(p)].rotate(out.translation[j]);
            }
        }
    };
    fk();
    // Feet anchor: the lowest foot joint returns to its rest height and the mid-point of the two
    // ankles to its rest ground position, so a squat sits back over its feet.
    float rest_low = 1e9f, posed_low = 1e9f;
    Vec3 rest_mid{}, posed_mid{};
    int ankles = 0;
    for (std::size_t j = 0; j < n; ++j) {
        const bool foot = rest[j].name.starts_with("Foot.");
        if (foot || rest[j].name.starts_with("Toe.")) {
            rest_low = std::min(rest_low, rest[j].world_position.y);
            posed_low = std::min(posed_low, wt[j].y);
        }
        if (foot) {
            rest_mid = rest_mid + rest[j].world_position;
            posed_mid = posed_mid + wt[j];
            ++ankles;
        }
    }
    if (rest_low < 1e8f && ankles > 0) {
        const Vec3 shift{(rest_mid.x - posed_mid.x) / float(ankles), rest_low - posed_low, (rest_mid.z - posed_mid.z) / float(ankles)};
        for (std::size_t j = 0; j < n; ++j)
            if (rest[j].parent < 0) out.translation[j] = out.translation[j] + shift;
    }
    fk();
    out.world_position = std::move(wt);
    return out;
}

void add_turns(const Body& body, Pose& P, std::span<const JointTurn> turns) {
    const std::span<const Joint> rest = body.joints;
    const std::size_t n = rest.size();
    if (P.rotation.size() != n || P.translation.size() != n) return;
    bool any = false;
    for (const JointTurn& t : turns) {
        if (t.joint < 0 || std::size_t(t.joint) >= n) continue;
        // As pose_from_turns: the turn is expressed in the parent's rest frame, then applied to the
        // joint's current local rotation (local' = W_parent_rest^-1 * D * W_parent_rest * local).
        const int parent = rest[std::size_t(t.joint)].parent;
        const Quat wp = parent >= 0 ? rest[std::size_t(parent)].world_rotation : Quat{};
        Quat& local = P.rotation[std::size_t(t.joint)];
        local = normalized(wp.conjugate() * t.rotation * wp * local);
        any = true;
    }
    if (!any) return;
    std::vector<Quat> wr(n);
    P.world_position.resize(n);
    for (std::size_t j = 0; j < n; ++j) {
        const int p = rest[j].parent;
        if (p < 0) {
            wr[j] = P.rotation[j];
            P.world_position[j] = P.translation[j];
        } else {
            wr[j] = wr[std::size_t(p)] * P.rotation[j];
            P.world_position[j] = P.world_position[std::size_t(p)] + wr[std::size_t(p)].rotate(P.translation[j]);
        }
    }
}

void skin(const Body& body, const Pose& P, std::vector<Vec3>& positions, std::vector<Vec3>& normals) {
    const std::size_t nj = body.joints.size(), nv = body.positions.size();
    // Per joint: posed world rotation * rest world rotation^-1, and the matching translation.
    struct Xf {
        Quat q;
        Vec3 t;
    };
    std::vector<Quat> wr(nj);
    std::vector<Xf> xf(nj);
    for (std::size_t j = 0; j < nj; ++j) {
        const int p = body.joints[j].parent;
        wr[j] = p < 0 ? P.rotation[j] : wr[std::size_t(p)] * P.rotation[j];
        const Quat d = normalized(wr[j] * body.joints[j].world_rotation.conjugate());
        xf[j] = {d, P.world_position[j] - d.rotate(body.joints[j].world_position)};
    }
    positions.resize(nv);
    normals.resize(nv);
    for (std::size_t v = 0; v < nv; ++v) {
        Vec3 pos{}, nrm{};
        for (int k = 0; k < kSkinInfluences; ++k) {
            const float w = body.skin_weights[v][std::size_t(k)];
            if (w <= 0.0f) continue;
            const Xf& x = xf[body.skin_joints[v][std::size_t(k)]];
            pos = pos + (x.q.rotate(body.positions[v]) + x.t) * w;
            nrm = nrm + x.q.rotate(body.normals[v]) * w;
        }
        positions[v] = pos;
        const float l = math::length(nrm);
        normals[v] = l > 1e-8f ? nrm * (1.0f / l) : body.normals[v];
    }
}

} // namespace gamut::anatomy
