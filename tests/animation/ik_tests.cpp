// SPDX-License-Identifier: Apache-2.0
// Inverse kinematics (ADR-0073): solver properties and the IKConstraint scene component.
#include "gamut/animation/animation.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <ostream>
#include <string>
#include <vector>
#include <numbers>

using namespace gamut;
using namespace gamut::animation;
using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

constexpr float kPi = std::numbers::pi_v<float>;
bool near(float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; }
bool near(Vec3 a, Vec3 b, float eps = 1e-3f) { return math::length(a - b) <= eps; }
float angle_between(Vec3 a, Vec3 b) {
    return std::acos(std::clamp(math::dot(math::normalize(a), math::normalize(b)), -1.0f, 1.0f));
}
Vec3 world_pos(Scene& s, Entity e) { return s.world_matrix(e).transform_point({}); }
Vec3 world_dir(Scene& s, Entity e, Vec3 local) { return math::normalize(s.world_matrix(e).transform_vector(local)); }

// Hip at (0, 2, 0); knee 1 m below, bent slightly forward (+Z); foot 1 m below the knee.
struct Leg {
    Scene scene;
    Entity root, hip, knee, foot;
    Leg() {
        root = scene.create("Character");
        hip = scene.create("Hip", root);
        knee = scene.create("Knee", hip);
        foot = scene.create("Foot", knee);
        t(hip).position = {0, 2, 0};
        t(knee).position = {0, -1, 0};
        t(hip).rotation = Quat::axis_angle({1, 0, 0}, -0.2f); // knee forward
        t(knee).rotation = Quat::axis_angle({1, 0, 0}, 0.4f);  // shin back
        t(foot).position = {0, -1, 0};
    }
    Transform& t(Entity e) { return *scene.world().get<Transform>(e); }
    IkConstraintComponent& ik() {
        if (!scene.world().has<IkConstraintComponent>(foot)) scene.world().add<IkConstraintComponent>(foot);
        return *scene.world().get<IkConstraintComponent>(foot);
    }
};

} // namespace

TEST_CASE("ik: rotation_between handles general, parallel and opposite directions") {
    const Quat q = rotation_between({1, 0, 0}, {0, 1, 0});
    CHECK(near(q.rotate({1, 0, 0}), {0, 1, 0}));
    CHECK(near(rotation_between({0, 0, 2}, {0, 0, 5}).rotate({0, 0, 1}), {0, 0, 1}));
    const Quat flip = rotation_between({0, 1, 0}, {0, -3, 0});
    CHECK(near(flip.rotate({0, 1, 0}), {0, -1, 0}));
    CHECK(near(rotation_between({}, {1, 0, 0}).w, 1.0f)); // degenerate input: identity
}

TEST_CASE("ik: two-bone solve reaches, keeps bone lengths and bends toward the hint") {
    const Vec3 root{0, 2, 0}, mid{0, 1, 0.2f}, tip{0, 0, 0};
    const Vec3 target{0.4f, 0.6f, 0.3f};
    const TwoBoneResult r = solve_two_bone(root, mid, tip, target, {0, 1, 5});
    CHECK(r.reached);
    CHECK(near(r.tip, target));
    CHECK(near(math::length(r.mid - root), math::length(mid - root)));
    CHECK(near(math::length(r.tip - r.mid), math::length(tip - mid)));
    CHECK(r.mid.z > 0.3f); // bends toward the pole in front

    const TwoBoneResult back = solve_two_bone(root, mid, tip, target, {0, 1, -5});
    CHECK(near(back.tip, target));
    CHECK(back.mid.z < r.mid.z); // pole behind: the knee bends the other way

    // Out of reach: straight toward the target, short of it, softened by max_extension.
    const Vec3 far{0, -3, 0};
    const TwoBoneResult o = solve_two_bone(root, mid, tip, far, mid, 0.99f);
    CHECK_FALSE(o.reached);
    CHECK(near(math::length(o.tip - root), (math::length(mid - root) + math::length(tip - mid)) * 0.99f, 2e-3f));
    CHECK(angle_between(o.tip - root, far - root) < 1e-3f);

    // Target on the root: clamped to the shortest reach, never NaN.
    const TwoBoneResult in = solve_two_bone(root, mid, tip, root, mid);
    CHECK_FALSE(in.reached);
    CHECK(std::isfinite(in.mid.x + in.mid.y + in.mid.z + in.tip.x + in.tip.y + in.tip.z));
}

TEST_CASE("ik: FABRIK reaches reachable targets and straightens toward unreachable ones") {
    std::vector<Vec3> p{{0, 0, 0}, {0, 1, 0}, {0, 2, 0}, {0, 3, 0}, {0, 4, 0}};
    const std::vector<Vec3> orig = p;
    const FabrikResult r = solve_fabrik(p, {2, 2, 1}, 20, 1e-4f);
    CHECK(r.reached);
    CHECK(r.iterations >= 1);
    CHECK(near(p.back(), {2, 2, 1}, 2e-4f));
    CHECK(near(p.front(), orig.front()));
    for (std::size_t i = 0; i + 1 < p.size(); ++i) CHECK(near(math::length(p[i + 1] - p[i]), 1.0f));

    std::vector<Vec3> q = orig;
    const FabrikResult u = solve_fabrik(q, {10, 0, 0});
    CHECK_FALSE(u.reached);
    CHECK(near(q.back(), {4, 0, 0}));
    CHECK(near(u.error, 6.0f));
}

TEST_CASE("ik: FABRIK joint limits keep every bend inside its cone (ADR-0161)") {
    const auto angle = [](Vec3 a, Vec3 b) {
        return std::acos(std::clamp(math::dot(math::normalize(a), math::normalize(b)), -1.0f, 1.0f));
    };
    const std::vector<Vec3> orig{{0, 0, 0}, {0, 1, 0}, {0, 2, 0}, {0, 3, 0}, {0, 4, 0}};
    const float limit = 20.0f * 3.14159265f / 180.0f;
    for (const Vec3 target : {Vec3{2, 2, 1}, Vec3{3, 1, 0}, Vec3{0, -2, 0.5f}, Vec3{10, 0, 0}}) {
        CAPTURE(target.x);
        CAPTURE(target.y);
        std::vector<Vec3> free = orig, lim = orig;
        const FabrikResult rf = solve_fabrik(free, target, 30, 1e-4f);
        const FabrikResult rl = solve_fabrik(lim, target, 30, 1e-4f, limit);
        CHECK(near(lim.front(), orig.front()));
        for (std::size_t i = 0; i + 1 < lim.size(); ++i) CHECK(near(math::length(lim[i + 1] - lim[i]), 1.0f));
        CHECK(angle(lim[1] - lim[0], orig[1] - orig[0]) <= limit + 1e-3f);
        for (std::size_t i = 1; i + 1 < lim.size(); ++i) CHECK(angle(lim[i + 1] - lim[i], lim[i] - lim[i - 1]) <= limit + 1e-3f);
        CHECK(rl.error + 1e-4f >= rf.error); // a limit never gets closer than the free chain
        CHECK(std::isfinite(rl.error));
    }
    // A target the cones allow is still reached (limited chains converge more slowly: ~2 mm after
    // 30 iterations here, measured).
    std::vector<Vec3> soft = orig;
    const FabrikResult rs = solve_fabrik(soft, {0.6f, 3.9f, 0}, 30, 1e-4f, limit);
    CHECK(rs.error < 0.005f);
    // 180 degrees behaves like no limit.
    std::vector<Vec3> a = orig, b = orig;
    (void)solve_fabrik(a, {2, 2, 1}, 20, 1e-4f);
    (void)solve_fabrik(b, {2, 2, 1}, 20, 1e-4f, 3.14159265f);
    for (std::size_t i = 0; i < a.size(); ++i) CHECK(near(a[i], b[i]));

    // The IKConstraint field applies it in the scene: a tail never folds back on itself.
    Scene scene;
    std::vector<Entity> tail{scene.create("Tail0")};
    for (int i = 1; i < 5; ++i) {
        tail.push_back(scene.create("Tail" + std::to_string(i), tail.back()));
        scene.world().get<Transform>(tail.back())->position = {0, 1, 0};
    }
    auto& c = scene.world().add<IkConstraintComponent>(tail.back());
    c.solver = IkSolver::Chain;
    c.chain_length = 4;
    c.iterations = 30;
    c.max_bend = 25.0f;
    c.target_position = {0, -1, 0.3f}; // behind the root: a free chain would fold over
    (void)apply_ik(scene);
    std::vector<Vec3> w;
    for (const Entity e : tail) w.push_back(world_pos(scene, e));
    for (std::size_t i = 1; i + 1 < w.size(); ++i)
        CHECK(angle(w[i + 1] - w[i], w[i] - w[i - 1]) <= 25.0f * 3.14159265f / 180.0f + 2e-3f);
    CHECK(angle(w[1] - w[0], {0, 1, 0}) <= 25.0f * 3.14159265f / 180.0f + 2e-3f);
}

TEST_CASE("ik: aim rotation points an axis at the target and respects the angle clamp") {
    const Quat q = aim_rotation({0, 0, 0}, {0, 0, 1}, {5, 0, 0}, kPi);
    CHECK(near(q.rotate({0, 0, 1}), {1, 0, 0}));
    const Quat c = aim_rotation({0, 0, 0}, {0, 0, 1}, {5, 0, 0}, kPi / 6);
    CHECK(near(angle_between(c.rotate({0, 0, 1}), {0, 0, 1}), kPi / 6));
    CHECK(near(aim_rotation({1, 1, 1}, {0, 0, 1}, {1, 1, 1}, kPi).w, 1.0f));
}

TEST_CASE("ik: two-bone constraint places the foot on the target in the scene") {
    Leg leg;
    auto& c = leg.ik();
    c.target_position = {0.3f, 0.5f, 0.0f};
    const float thigh = math::length(world_pos(leg.scene, leg.knee) - world_pos(leg.scene, leg.hip));
    const IkStats st = apply_ik(leg.scene);
    CHECK(st.constraints == 1);
    CHECK(st.solved == 1);
    CHECK(st.unreachable == 0);
    CHECK(near(world_pos(leg.scene, leg.foot), leg.ik().target_position)); // (re-fetched: IK adds runtime state)
    CHECK(near(world_pos(leg.scene, leg.hip), {0, 2, 0}));
    CHECK(near(math::length(world_pos(leg.scene, leg.knee) - world_pos(leg.scene, leg.hip)), thigh));
    CHECK(world_pos(leg.scene, leg.knee).z > 0.1f); // kept the animated forward knee
    CHECK(leg.t(leg.knee).position == Vec3{0, -1, 0}); // translations untouched

    // A pole entity behind the leg flips the bend.
    const Entity pole = leg.scene.create("Pole");
    leg.t(pole).position = {0, 1, -3};
    leg.ik().pole = leg.scene.uuid(pole);
    apply_ik(leg.scene);
    CHECK(near(world_pos(leg.scene, leg.foot), leg.ik().target_position));
    CHECK(world_pos(leg.scene, leg.knee).z < -0.1f);

    // A target entity with match_rotation also orients the foot.
    const Entity target = leg.scene.create("Target");
    leg.t(target).position = {-0.2f, 0.4f, 0.2f};
    leg.t(target).rotation = Quat::axis_angle({0, 1, 0}, 1.0f);
    leg.ik().target = leg.scene.uuid(target);
    leg.ik().match_rotation = true;
    apply_ik(leg.scene);
    CHECK(near(world_pos(leg.scene, leg.foot), {-0.2f, 0.4f, 0.2f}));
    CHECK(near(world_dir(leg.scene, leg.foot, {0, 0, 1}), leg.t(target).rotation.rotate({0, 0, 1})));
}

TEST_CASE("ik: partial weight on a procedural rig is stable from frame to frame") {
    Leg leg;
    auto& c = leg.ik();
    c.target_position = {0.5f, 0.5f, 0.2f};
    c.weight = 0.5f;
    const Quat hip0 = leg.t(leg.hip).rotation;
    apply_ik(leg.scene);
    const Quat hip1 = leg.t(leg.hip).rotation;
    const Vec3 foot1 = world_pos(leg.scene, leg.foot);
    CHECK_FALSE(near(foot1, leg.ik().target_position)); // half way only
    for (int i = 0; i < 10; ++i) apply_ik(leg.scene);
    CHECK(leg.t(leg.hip).rotation == hip1); // no drift toward the full solution
    CHECK(near(world_pos(leg.scene, leg.foot), foot1));

    // Weight 0 is skipped; an external pose change is taken as the new input.
    leg.t(leg.hip).rotation = hip0;
    leg.ik().weight = 1.0f;
    apply_ik(leg.scene);
    CHECK(near(world_pos(leg.scene, leg.foot), leg.ik().target_position));
}

TEST_CASE("ik: chain and look-at constraints") {
    Scene scene;
    // A five-joint tail along +Y from the origin.
    Entity base = scene.create("Tail0");
    std::vector<Entity> tail{base};
    for (int i = 1; i < 5; ++i) {
        tail.push_back(scene.create("Tail" + std::to_string(i), tail.back()));
        scene.world().get<Transform>(tail.back())->position = {0, 1, 0};
    }
    auto& chain = scene.world().add<IkConstraintComponent>(tail.back());
    chain.solver = IkSolver::Chain;
    chain.chain_length = 4;
    chain.iterations = 30;
    chain.tolerance = 1e-4f;
    chain.target_position = {1.5f, 2.5f, 1.0f};
    IkStats st = apply_ik(scene);
    CHECK(st.solved == 1);
    CHECK(near(world_pos(scene, tail.back()), {1.5f, 2.5f, 1.0f}, 2e-3f));
    for (std::size_t i = 0; i + 1 < tail.size(); ++i)
        CHECK(near(math::length(world_pos(scene, tail[i + 1]) - world_pos(scene, tail[i])), 1.0f));

    // Head (aim +Z) on a neck: the turn is shared and the head ends up facing the target.
    const Entity neck = scene.create("Neck");
    const Entity head = scene.create("Head", neck);
    scene.world().get<Transform>(neck)->position = {10, 1.5f, 0};
    scene.world().get<Transform>(head)->position = {0, 0.2f, 0};
    auto& look = scene.world().add<IkConstraintComponent>(head);
    look.solver = IkSolver::LookAt;
    look.chain_length = 1;
    look.max_angle = 180;
    look.target_position = {20, 1.7f, 0}; // +X, level with the head
    apply_ik(scene);
    CHECK(near(world_dir(scene, head, {0, 0, 1}), {1, 0, 0}, 2e-3f));
    const Vec3 neck_fwd = world_dir(scene, neck, {0, 0, 1});
    CHECK(near(angle_between(neck_fwd, {0, 0, 1}), kPi / 4, 2e-3f)); // half of the 90 degree turn

    auto& look2 = *scene.world().get<IkConstraintComponent>(head);
    look2.max_angle = 30;
    look2.chain_length = 0;
    scene.world().get<Transform>(neck)->rotation = {};
    scene.world().get<Transform>(head)->rotation = {};
    apply_ik(scene);
    CHECK(near(angle_between(world_dir(scene, head, {0, 0, 1}), {0, 0, 1}), kPi / 6, 2e-3f));
}

TEST_CASE("ik: invalid constraints are counted and leave the pose alone") {
    Leg leg;
    auto& c = leg.ik();
    c.solver = IkSolver::Chain;
    c.chain_length = 9; // deeper than the hierarchy
    const Quat before = leg.t(leg.hip).rotation;
    IkStats st = apply_ik(leg.scene);
    CHECK(st.invalid == 1);
    CHECK(st.solved == 0);
    CHECK(leg.t(leg.hip).rotation == before);

    leg.ik().solver = IkSolver::TwoBone;
    leg.ik().target = Uuid::generate(); // no such entity
    st = apply_ik(leg.scene);
    CHECK(st.invalid == 1);
    leg.ik().enabled = false;
    CHECK(apply_ik(leg.scene).constraints == 0);
}

TEST_CASE("ik: IKConstraint serializes and runs after the animated pose") {
    register_components();
    Leg leg;
    auto& c = leg.ik();
    c.solver = IkSolver::TwoBone;
    c.weight = 0.75f;
    c.target_position = {0.1f, 0.4f, 0.3f};
    c.max_extension = 0.98f;
    const json::Value doc = leg.scene.save();
    Scene copy;
    REQUIRE(copy.load(doc));
    const Entity foot = copy.find_by_name("Foot");
    const auto* loaded = copy.world().get<IkConstraintComponent>(foot);
    REQUIRE(loaded);
    CHECK(loaded->solver == IkSolver::TwoBone);
    CHECK(near(loaded->weight, 0.75f));
    CHECK(near(loaded->target_position, {0.1f, 0.4f, 0.3f}));
    CHECK(near(loaded->max_extension, 0.98f));

    // An Animator swings the hip every frame; IK still lands the foot after each update.
    auto set = std::make_shared<AnimationSet>();
    set->nodes.push_back({.name = "Hip", .parent = -1, .rest = {.translation = {0, 2, 0}}});
    Clip swing{.name = "Swing", .duration = 1.0f};
    Channel ch{.node = 0, .path = Path::Rotation, .interpolation = Interpolation::Linear, .times = {0, 1}};
    for (const float a : {-0.5f, 0.5f}) {
        const Quat q = Quat::axis_angle({1, 0, 0}, a);
        ch.values.insert(ch.values.end(), {q.x, q.y, q.z, q.w});
    }
    swing.channels.push_back(ch);
    set->clips.push_back(swing);
    const Uuid model = Uuid::generate();
    AnimationSystem system;
    system.add_set(model, set);
    auto& a = leg.scene.world().add<AnimatorComponent>(leg.root);
    a.model = model;
    a.clip = "Swing";
    leg.ik().weight = 1.0f;
    for (int i = 0; i < 4; ++i) {
        system.update(leg.scene, 0.2f);
        CHECK(system.stats().ik.solved == 1);
        CHECK(near(world_pos(leg.scene, leg.foot), leg.ik().target_position));
    }
    std::size_t lines = 0;
    ik_lines(leg.scene, [&](Vec3, Vec3) { ++lines; });
    CHECK(lines == 5); // two bones + three target cross strokes
}

// ---- ADR-0479: chain poles and per-joint limits ------------------------------------------------

namespace {
// Mean offset of the interior joints from the root-to-end line, projected on `side`.
float bend_toward(const std::vector<Vec3>& p, Vec3 side) {
    const Vec3 axis = math::normalize(p.back() - p.front());
    float sum = 0;
    for (std::size_t i = 1; i + 1 < p.size(); ++i) {
        Vec3 d = p[i] - p.front();
        d = d - axis * math::dot(d, axis);
        sum += math::dot(d, side);
    }
    return sum / static_cast<float>(p.size() - 2);
}
std::vector<Vec3> straight_chain(std::size_t joints) {
    std::vector<Vec3> p;
    for (std::size_t i = 0; i < joints; ++i) p.push_back({0, static_cast<float>(i), 0});
    return p;
}
} // namespace

TEST_CASE("ik: a FABRIK pole decides which way a straight chain bends") {
    for (const float side : {1.0f, -1.0f}) {
        auto p = straight_chain(5); // 4 m along +Y
        const FabrikResult r = solve_fabrik(p, {0, 2.5f, 0}, FabrikOptions{.max_iterations = 50, .tolerance = 1e-4f, .has_pole = true,
                                                                          .pole = {side * 5.0f, 1.5f, 0}});
        CHECK(r.reached);
        CHECK(near(p.back(), {0, 2.5f, 0}, 2e-4f));
        CHECK(bend_toward(p, {side, 0, 0}) > 0.2f); // bent toward the pole, not away or sideways
        CHECK(std::abs(bend_toward(p, {0, 0, 1})) < 0.05f);
        for (std::size_t i = 0; i + 1 < p.size(); ++i) CHECK(near(math::length(p[i + 1] - p[i]), 1.0f, 1e-4f));
    }
}

TEST_CASE("ik: a FABRIK pole turns an existing bend to its side and keeps the limits") {
    // Bent toward +Z; the pole on -X turns the bend there.
    std::vector<Vec3> p{{0, 0, 0}, {0, 1, 0.3f}, {0, 2, 0.4f}, {0, 3, 0.3f}, {0, 4, 0}};
    for (std::size_t i = 1; i < p.size(); ++i) p[i] = p[i - 1] + math::normalize(p[i] - p[i - 1]); // unit bones
    const float limit = 40.0f * kPi / 180.0f;
    const FabrikResult r = solve_fabrik(p, {0, 3.0f, 0}, FabrikOptions{.max_iterations = 60, .tolerance = 1e-4f, .max_bend = limit,
                                                                       .has_pole = true, .pole = {-4, 2, 0}});
    CHECK(r.error < 0.05f);
    CHECK(bend_toward(p, {-1, 0, 0}) > 0.2f);
    for (std::size_t i = 1; i + 1 < p.size(); ++i) CHECK(angle_between(p[i] - p[i - 1], p[i + 1] - p[i]) <= limit + 1e-3f);
}

TEST_CASE("ik: per-joint FABRIK limits hold each joint to its own cone") {
    auto p = straight_chain(5);
    // A stiff base (5 degrees) and a loose tip (90 degrees).
    const std::vector<float> limits{5 * kPi / 180, 5 * kPi / 180, 90 * kPi / 180, 90 * kPi / 180};
    const FabrikResult r = solve_fabrik(p, {2.0f, 2.5f, 0}, FabrikOptions{.max_iterations = 80, .tolerance = 1e-4f, .joint_max_bend = limits});
    (void)r;
    CHECK(angle_between(p[1] - p[0], {0, 1, 0}) <= 5 * kPi / 180 + 1e-3f);
    CHECK(angle_between(p[1] - p[0], p[2] - p[1]) <= 5 * kPi / 180 + 1e-3f);
    // The loose joints do the work: the end is far closer than a uniformly stiff chain gets.
    auto q = straight_chain(5);
    const FabrikResult stiff = solve_fabrik(q, {2.0f, 2.5f, 0}, FabrikOptions{.max_iterations = 80, .tolerance = 1e-4f, .max_bend = 5 * kPi / 180});
    CHECK(math::length(p.back() - Vec3{2.0f, 2.5f, 0}) < stiff.error * 0.5f);
    // Missing entries fall back to max_bend; the old overload equals the options form.
    auto a = straight_chain(4), b = straight_chain(4);
    (void)solve_fabrik(a, {1, 2, 0.5f}, 20, 1e-4f, 0.6f);
    (void)solve_fabrik(b, {1, 2, 0.5f}, FabrikOptions{.max_iterations = 20, .tolerance = 1e-4f, .max_bend = 0.6f});
    for (std::size_t i = 0; i < a.size(); ++i) CHECK(near(a[i], b[i], 1e-6f));
}

TEST_CASE("ik: IKConstraint chain uses the pole entity and joint_limits keys") {
    Scene scene;
    std::vector<Entity> tail{scene.create("Tail0")};
    for (int i = 1; i < 5; ++i) {
        tail.push_back(scene.create("Tail" + std::to_string(i), tail.back()));
        scene.world().get<Transform>(tail.back())->position = {0, 1, 0};
    }
    const Entity pole = scene.create("Pole");
    scene.world().get<Transform>(pole)->position = {0, 1.5f, -5}; // behind (-Z)
    auto& c = scene.world().add<IkConstraintComponent>(tail.back());
    c.solver = IkSolver::Chain;
    c.chain_length = 4;
    c.iterations = 50;
    c.tolerance = 1e-4f;
    c.target_position = {0, 2.5f, 0};
    c.pole = scene.uuid(pole);
    IkStats st = apply_ik(scene);
    CHECK(st.solved == 1);
    std::vector<Vec3> pos;
    for (const Entity e : tail) pos.push_back(world_pos(scene, e));
    CHECK(near(pos.back(), {0, 2.5f, 0}, 2e-3f));
    CHECK(bend_toward(pos, {0, 0, -1}) > 0.2f);

    // joint_limits: keys (joint, degrees); the base joint cannot leave its input direction.
    for (std::size_t i = 0; i < tail.size(); ++i) scene.world().get<Transform>(tail[i])->rotation = {};
    auto& c2 = *scene.world().get<IkConstraintComponent>(tail.back());
    c2.pole = {};
    c2.target_position = {2.0f, 2.5f, 0};
    c2.joint_limits = {{0, 0.0f}, {1, 0.0f}, {2, 120.0f}};
    (void)apply_ik(scene);
    CHECK(near(world_dir(scene, tail[0], {0, 1, 0}), {0, 1, 0}, 2e-3f));

    // Serialized with the component (and read back).
    const json::Value saved = scene.save_entity(tail.back());
    const json::Value& jl = saved["components"]["IKConstraint"]["joint_limits"];
    REQUIRE(jl.is_array());
    CHECK(jl.size() == 3);
    scene.world().get<IkConstraintComponent>(tail.back())->joint_limits.clear();
    REQUIRE(scene.restore_entity(saved));
    CHECK(scene.world().get<IkConstraintComponent>(scene.find(scene.uuid(tail.back())))->joint_limits.size() == 3);
}

// ---- humanoid IK rig (ADR-0487) ----------------------------------------------------------------

namespace {
// A small humanoid: Hips > Spine > Neck > Head (+ HeadEnd), Spine > UpperArm.L > LowerArm.L >
// Hand.L > Index1.L, Hips > UpperLeg.R > LowerLeg.R > Foot.R > Toe.R. Arms hang straight down.
struct Humanoid {
    Scene scene;
    Entity root, hips, spine, neck, head, upper_arm, lower_arm, hand, index, upper_leg, lower_leg, foot, toe;
    Humanoid() {
        root = scene.create("Hero");
        const auto bone = [&](const char* n, Entity parent, Vec3 offset) {
            const Entity e = scene.create(n, parent);
            scene.world().get<Transform>(e)->position = offset;
            return e;
        };
        hips = bone("Hips", root, {0, 1, 0});
        spine = bone("Spine", hips, {0, 0.3f, 0});
        neck = bone("Neck", spine, {0, 0.3f, 0});
        head = bone("Head", neck, {0, 0.1f, 0});
        (void)bone("HeadEnd", head, {0, 0.2f, 0});
        upper_arm = bone("UpperArm.L", spine, {0.2f, 0.2f, 0});
        lower_arm = bone("LowerArm.L", upper_arm, {0, -0.3f, 0});
        hand = bone("Hand.L", lower_arm, {0, -0.3f, 0});
        index = bone("Index1.L", hand, {0, -0.08f, 0});
        upper_leg = bone("UpperLeg.R", hips, {-0.1f, 0, 0});
        lower_leg = bone("LowerLeg.R", upper_leg, {0, -0.45f, 0.02f}); // slight forward knee
        foot = bone("Foot.R", lower_leg, {0, -0.45f, -0.02f});
        toe = bone("Toe.R", foot, {0, -0.05f, 0.1f});
        scene.update_transforms();
    }
};
} // namespace

TEST_CASE("ik: make_humanoid_ik_rig adds targets, poles and a head look-at that pose the body") {
    register_components(); // IKConstraint must be reflected for the save/load round trip
    Humanoid h;
    Scene& s = h.scene;
    const json::Value saved = s.save();
    const IkRigReport r = make_humanoid_ik_rig(s, h.root);
    CHECK(r.constraints == 3);  // hand, foot, head (fingers, toes and HeadEnd excluded)
    CHECK(r.targets == 1 + 5);  // group + hand target/pole, foot target/pole, head look target
    CHECK(r.skipped == 0);
    const Entity group = ik_rig_group(s, h.root);
    REQUIRE_FALSE(group.is_null());
    CHECK(s.children(group).size() == 5);
    for (const Entity e : {h.hand, h.foot, h.head}) REQUIRE(s.world().has<IkConstraintComponent>(e));
    for (const Entity e : {h.index, h.toe, h.lower_arm, h.neck}) CHECK_FALSE(s.world().has<IkConstraintComponent>(e));
    const IkConstraintComponent hand_ik = *s.world().get<IkConstraintComponent>(h.hand);
    CHECK(hand_ik.solver == IkSolver::TwoBone);
    CHECK(hand_ik.match_rotation);
    const Entity hand_target = s.find(hand_ik.target);
    REQUIRE_FALSE(hand_target.is_null());
    CHECK(s.is_descendant(hand_target, group));
    CHECK(near(world_pos(s, hand_target), world_pos(s, h.hand)));
    REQUIRE_FALSE(s.find(hand_ik.pole).is_null());
    // The knee pole sits in front of the (forward-bent) knee; the straight arm's elbow pole behind.
    const IkConstraintComponent foot_ik = *s.world().get<IkConstraintComponent>(h.foot);
    CHECK(world_pos(s, s.find(foot_ik.pole)).z > world_pos(s, h.lower_leg).z + 0.1f);
    CHECK(world_pos(s, s.find(hand_ik.pole)).z < world_pos(s, h.lower_arm).z - 0.1f);
    const IkConstraintComponent head_ik = *s.world().get<IkConstraintComponent>(h.head);
    CHECK(head_ik.solver == IkSolver::LookAt);
    CHECK(near(world_dir(s, h.head, head_ik.aim_axis), Vec3{0, 0, 1}));

    // In place, the rig changes nothing: every target sits where its joint already is.
    const Vec3 hand_before = world_pos(s, h.hand);
    (void)apply_ik(s);
    s.update_transforms();
    CHECK(near(world_pos(s, h.hand), hand_before, 2e-3f));

    // Moving the hand target pulls the hand there; the elbow bends toward its pole (behind).
    const Vec3 reach = world_pos(s, h.upper_arm) + Vec3{0, -0.35f, 0.25f};
    s.world().get<Transform>(hand_target)->position += reach - world_pos(s, hand_target);
    s.update_transforms();
    (void)apply_ik(s);
    s.update_transforms();
    CHECK(near(world_pos(s, h.hand), reach, 2e-3f));
    CHECK(world_pos(s, h.lower_arm).z < reach.z);
    // The head turns toward its look target moved to the side.
    const Entity look = s.find(head_ik.target);
    s.world().get<Transform>(look)->position.x += 3.0f;
    s.update_transforms();
    (void)apply_ik(s);
    s.update_transforms();
    CHECK(world_dir(s, h.head, head_ik.aim_axis).x > 0.3f);

    // The rig saves and loads with its targets.
    Scene copy;
    REQUIRE(copy.load(s.save()).ok());
    const Entity copy_root = copy.find(s.uuid(h.root));
    CHECK_FALSE(ik_rig_group(copy, copy_root).is_null());
    const auto* copied = copy.world().get<IkConstraintComponent>(copy.find(s.uuid(h.hand)));
    REQUIRE(copied != nullptr);
    CHECK(copy.find(copied->target) != scene::kNullEntity);

    // A second call adds nothing; removal takes the rig and its constraints and keeps others.
    const IkRigReport again = make_humanoid_ik_rig(s, h.root);
    CHECK(again.constraints == 0);
    CHECK(again.skipped == 3);
    s.world().add<IkConstraintComponent>(h.toe); // a hand-made constraint without a rig target
    CHECK(remove_ik_rig(s, h.root) == 3);
    CHECK(ik_rig_group(s, h.root).is_null());
    CHECK_FALSE(s.world().has<IkConstraintComponent>(h.hand));
    CHECK(s.world().has<IkConstraintComponent>(h.toe));
    CHECK(remove_ik_rig(s, h.root) == 0);
    (void)saved;
}

TEST_CASE("ik: make_humanoid_ik_rig options and rigs without limbs") {
    Humanoid h;
    IkRigOptions o;
    o.head = false;
    o.poles = false;
    o.weight = 0.5f;
    const IkRigReport r = make_humanoid_ik_rig(h.scene, h.root, o);
    CHECK(r.constraints == 2);
    CHECK(r.targets == 1 + 2);
    CHECK(h.scene.world().get<IkConstraintComponent>(h.hand)->pole == Uuid{});
    CHECK(h.scene.world().get<IkConstraintComponent>(h.hand)->weight == doctest::Approx(0.5f));
    CHECK_FALSE(h.scene.world().has<IkConstraintComponent>(h.head));

    Scene s;
    const Entity prop = s.create("Crate");
    (void)s.create("Lid", prop);
    const IkRigReport none = make_humanoid_ik_rig(s, prop);
    CHECK(none.constraints == 0);
    CHECK(ik_rig_group(s, prop).is_null());
    CHECK(make_humanoid_ik_rig(s, scene::kNullEntity).constraints == 0);
}

// ---- full-body IK and twist (ADR-0975) -------------------------------------------------------

TEST_CASE("ik: solve_body_offset moves the body to close a reach and keeps planted feet") {
    // An arm 0.2 m short of its target straight ahead: the body steps 0.2 m toward it.
    const BodyLimb arm{{0, 1.5f, 0}, {0, 1.5f, 1.0f}, 0.8f, 0.0f, 1.0f};
    Vec3 d = solve_body_offset(std::span<const BodyLimb>(&arm, 1), {});
    CHECK(near(d, Vec3{0, 0, 0.2f}, 1e-3f));
    // Already in reach, or weight 0: no motion.
    BodyLimb easy = arm;
    easy.target = {0, 1.5f, 0.5f};
    CHECK(near(solve_body_offset(std::span<const BodyLimb>(&easy, 1), {}), Vec3{}));
    BodyLimb off = arm;
    off.weight = 0;
    CHECK(near(solve_body_offset(std::span<const BodyLimb>(&off, 1), {}), Vec3{}));
    // Capped by max_offset.
    d = solve_body_offset(std::span<const BodyLimb>(&arm, 1), {}, {.max_offset = 0.05f});
    CHECK(near(math::length(d), 0.05f, 1e-4f));
    // A planted leg whose hip is at full reach above the foot: the body can only swing on the
    // leg's sphere, so it moves forward and down and the foot target stays in reach.
    const BodyLimb leg{{0, 1.0f, 0}, {0, 0.1f, 0}, 0.9f, 0.0f, 1.0f};
    d = solve_body_offset(std::span<const BodyLimb>(&arm, 1), std::span<const BodyLimb>(&leg, 1));
    CHECK(d.z > 0.1f);
    CHECK(d.y < 0.0f);
    CHECK(math::length(leg.root + d - leg.target) <= leg.reach + 1e-4f);
}

namespace {
// Pose a humanoid's hand target `ahead` metres in front of the shoulder at shoulder height and
// return how far the hand ends from it.
float reach_ahead(Humanoid& h, float ahead, bool full_body, Vec3* hips_moved = nullptr, float* foot_error = nullptr) {
    Scene& s = h.scene;
    IkRigOptions o;
    o.head = false;
    o.full_body = full_body;
    const IkRigReport r = make_humanoid_ik_rig(s, h.root, o);
    CHECK(r.full_body == full_body);
    const Vec3 hips_before = world_pos(s, h.hips), foot_before = world_pos(s, h.foot);
    const Entity target = s.find(s.world().get<IkConstraintComponent>(h.hand)->target);
    const Vec3 goal = world_pos(s, h.upper_arm) + Vec3{0, 0, ahead};
    s.world().get<Transform>(target)->position += goal - world_pos(s, target);
    s.update_transforms();
    for (int i = 0; i < 3; ++i) { // repeated solves of a procedural rig must not drift
        (void)apply_ik(s);
        s.update_transforms();
    }
    if (hips_moved) *hips_moved = world_pos(s, h.hips) - hips_before;
    if (foot_error) *foot_error = math::length(world_pos(s, h.foot) - foot_before);
    return math::length(world_pos(s, h.hand) - goal);
}
} // namespace

TEST_CASE("ik: FullBodyIK moves the hips and leans the spine so a far hand target is reached") {
    register_components();
    Humanoid without;
    const float short_by = reach_ahead(without, 0.8f, false);
    Humanoid with;
    Vec3 hips{};
    float foot = 1;
    const float error = reach_ahead(with, 0.8f, true, &hips, &foot);
    MESSAGE("hand error without " << short_by << " m, with " << error << " m; hips moved " << hips.x << ", " << hips.y << ", " << hips.z
                                  << "; foot moved " << foot);
    CHECK(short_by > 0.19f);
    CHECK(error < 0.02f);
    CHECK(hips.z > 0.05f); // the hips step toward the target
    CHECK(foot < 0.01f);   // the planted foot stays where it was
    CHECK(with.scene.world().has<FullBodyIkComponent>(with.hips));

    // With the hips held to 5 cm the spine leans for the rest (up to its angle limit).
    {
        Humanoid lean;
        Scene& s = lean.scene;
        (void)make_humanoid_ik_rig(s, lean.root);
        s.world().get<FullBodyIkComponent>(lean.hips)->max_hips_offset = 0.05f;
        const Entity target = s.find(s.world().get<IkConstraintComponent>(lean.hand)->target);
        const Vec3 goal = world_pos(s, lean.upper_arm) + Vec3{0, 0, 0.8f};
        s.world().get<Transform>(target)->position += goal - world_pos(s, target);
        s.update_transforms();
        (void)apply_ik(s);
        s.update_transforms();
        const float lean_error = math::length(world_pos(s, lean.hand) - goal);
        const float spine_tilt = angle_between(world_dir(s, lean.spine, {0, 1, 0}), {0, 1, 0}) * 180.0f / kPi;
        MESSAGE("capped hips: hand error " << lean_error << " m, spine lean " << spine_tilt << " deg");
        CHECK(spine_tilt > 5.0f);
        CHECK(spine_tilt < 35.5f);
        CHECK(lean_error < short_by * 0.7f);
        CHECK(math::length(world_pos(s, lean.hips) - Vec3{0, 1, 0}) <= 0.0501f);
    }

    // Weight 0 (or a reachable target) leaves the hips alone.
    Humanoid easy;
    Vec3 still{};
    CHECK(reach_ahead(easy, 0.4f, true, &still) < 2e-3f);
    CHECK(math::length(still) < 1e-4f);

    // Removing the rig takes the FullBodyIK too and puts the hips back.
    const Vec3 hips_rest = Vec3{0, 1, 0};
    CHECK(remove_ik_rig(with.scene, with.root) == 2);
    with.scene.update_transforms();
    CHECK_FALSE(with.scene.world().has<FullBodyIkComponent>(with.hips));
    CHECK(near(world_pos(with.scene, with.hips), hips_rest, 1e-5f));

    // It saves and loads.
    Humanoid saved;
    (void)make_humanoid_ik_rig(saved.scene, saved.root);
    saved.scene.world().get<FullBodyIkComponent>(saved.hips)->max_hips_offset = 0.2f;
    Scene copy;
    REQUIRE(copy.load(saved.scene.save()).ok());
    const auto* body = copy.world().get<FullBodyIkComponent>(copy.find(saved.scene.uuid(saved.hips)));
    REQUIRE(body != nullptr);
    CHECK(body->max_hips_offset == doctest::Approx(0.2f));
}

// ---- iterative full-body IK and balance (ADR-2500) ----------------------------------------------

TEST_CASE("ik: balance_offset moves a centre of mass back over the feet") {
    const Vec3 left{-0.1f, 0, 0}, right{0.1f, 0, 0};
    // Over the capsule between two feet (within the margin): balanced.
    const Vec3 two[] = {left, right};
    CHECK(near(balance_offset({0, 1, 0.05f}, two, 0.08f), Vec3{}));
    CHECK(near(balance_offset({0.15f, 0.9f, 0}, two, 0.08f), Vec3{}));
    // 0.3 m ahead of the feet: back to the margin, only along the ground.
    Vec3 d = balance_offset({0, 1.2f, 0.3f}, two, 0.08f);
    CHECK(near(d, Vec3{0, 0, -0.22f}, 1e-4f));
    // One foot is a disc.
    const Vec3 one[] = {right};
    d = balance_offset({0.1f, 1, -0.5f}, one, 0.1f);
    CHECK(near(d, Vec3{0, 0, 0.4f}, 1e-4f));
    // Three feet (or a foot's heel and toe points) make a polygon: inside is balanced, past an
    // edge comes back perpendicular to it.
    const Vec3 tri[] = {{-0.2f, 0, 0}, {0.2f, 0, 0}, {0, 0, 0.4f}};
    CHECK(near(balance_offset({0, 1, 0.1f}, tri, 0.0f), Vec3{}));
    d = balance_offset({0, 1, -0.3f}, tri, 0.05f);
    CHECK(near(d, Vec3{0, 0, 0.25f}, 1e-4f));
    // Another up axis (a Z-up world) measures along it.
    d = balance_offset({0, 0.5f, 1}, one, 0.0f, {0, 0, 1});
    CHECK(near(d, Vec3{0.1f, -0.5f, 0}, 1e-4f));
    // No feet, or non-finite input: nothing.
    CHECK(near(balance_offset({0, 1, 3}, {}, 0.1f), Vec3{}));
    const Vec3 bad[] = {{std::nanf(""), 0, 0}};
    CHECK(near(balance_offset({0, 1, 3}, bad, 0.1f), Vec3{}));
}

namespace {
struct BodyReach {
    float hand_error{0};
    Vec3 hips{};
    float foot_error{0};
    float spine_tilt{0}; // degrees
    float com_overhang{0}; // metres the estimated mass is past the foot (horizontally)
};
BodyReach reach_with(float ahead, const std::function<void(FullBodyIkComponent&)>& set) {
    Humanoid h;
    Scene& s = h.scene;
    IkRigOptions o;
    o.head = false;
    (void)make_humanoid_ik_rig(s, h.root, o);
    set(*s.world().get<FullBodyIkComponent>(h.hips));
    const Vec3 hips_before = world_pos(s, h.hips), foot_before = world_pos(s, h.foot);
    const Entity target = s.find(s.world().get<IkConstraintComponent>(h.hand)->target);
    const Vec3 goal = world_pos(s, h.upper_arm) + Vec3{0, 0, ahead};
    s.world().get<Transform>(target)->position += goal - world_pos(s, target);
    s.update_transforms();
    for (int i = 0; i < 3; ++i) {
        (void)apply_ik(s);
        s.update_transforms();
    }
    BodyReach r;
    r.hand_error = math::length(world_pos(s, h.hand) - goal);
    r.hips = world_pos(s, h.hips) - hips_before;
    r.foot_error = math::length(world_pos(s, h.foot) - foot_before);
    r.spine_tilt = angle_between(world_dir(s, h.spine, {0, 1, 0}), {0, 1, 0}) * 180.0f / kPi;
    // Length-weighted bone midpoints under the hips, as the solver estimates the mass.
    Vec3 sum{};
    float mass = 0;
    std::vector<Entity> stack{h.hips};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity ch : s.children(e)) {
            const Vec3 a = world_pos(s, e), b = world_pos(s, ch);
            const float m = math::length(b - a);
            sum = sum + (a + b) * (0.5f * m);
            mass += m;
            stack.push_back(ch);
        }
    }
    const Vec3 com = sum * (1.0f / mass), foot = world_pos(s, h.foot);
    r.com_overhang = std::hypot(com.x - foot.x, com.z - foot.z);
    return r;
}
} // namespace

TEST_CASE("ik: iterative FullBodyIK shares a far reach between the hips and the spine") {
    register_components();
    // Hips capped at 5 cm: one pass leans the spine for what that left; passes that re-measure
    // the shoulders after each lean close more of it.
    const auto capped = [](std::uint32_t passes) {
        return reach_with(0.8f, [&](FullBodyIkComponent& c) {
            c.max_hips_offset = 0.05f;
            c.iterations = passes;
        });
    };
    const BodyReach one = capped(1), four = capped(4);
    MESSAGE("capped hips, 1 pass: hand error " << one.hand_error << " m, spine " << one.spine_tilt << " deg; 4 passes: "
                                               << four.hand_error << " m, spine " << four.spine_tilt << " deg");
    CHECK(four.hand_error < one.hand_error * 0.8f);
    CHECK(four.spine_tilt > one.spine_tilt);
    CHECK(four.spine_tilt < 35.5f); // the spine limit holds over the passes
    CHECK(math::length(four.hips) <= 0.0501f);
    CHECK(four.foot_error < 0.01f);
    // Weight 0.5 stays between the animated pose and the solve.
    const BodyReach half = reach_with(0.8f, [](FullBodyIkComponent& c) {
        c.max_hips_offset = 0.05f;
        c.weight = 0.5f;
    });
    CHECK(half.spine_tilt < four.spine_tilt * 0.75f);
    CHECK(half.spine_tilt > 1.0f);
}

TEST_CASE("ik: FullBodyIK balance keeps the centre of mass over the planted foot") {
    register_components();
    const BodyReach free = reach_with(0.8f, [](FullBodyIkComponent& c) { c.balance = 0.0f; });
    const BodyReach balanced = reach_with(0.8f, [](FullBodyIkComponent& c) {
        c.balance = 1.0f;
        c.balance_margin = 0.08f;
    });
    MESSAGE("free: hips z " << free.hips.z << ", mass past foot " << free.com_overhang << " m, spine " << free.spine_tilt
                            << " deg, hand " << free.hand_error << " m; balanced: hips z " << balanced.hips.z << ", mass past foot "
                            << balanced.com_overhang << " m, spine " << balanced.spine_tilt << " deg, hand " << balanced.hand_error << " m");
    CHECK(free.com_overhang > 0.1f);            // without balance the mass hangs ahead of the foot
    CHECK(balanced.com_overhang < free.com_overhang);
    CHECK(balanced.hips.z < free.hips.z - 0.02f); // the hips stay back...
    CHECK(balanced.spine_tilt > free.spine_tilt);  // ...and the spine leans further instead
    CHECK(balanced.foot_error < 0.01f);
    // It saves and loads.
    Humanoid saved;
    (void)make_humanoid_ik_rig(saved.scene, saved.root);
    auto* body = saved.scene.world().get<FullBodyIkComponent>(saved.hips);
    body->balance = 0.7f;
    body->iterations = 6;
    Scene copy;
    REQUIRE(copy.load(saved.scene.save()).ok());
    const auto* loaded = copy.world().get<FullBodyIkComponent>(copy.find(saved.scene.uuid(saved.hips)));
    REQUIRE(loaded != nullptr);
    CHECK(loaded->balance == doctest::Approx(0.7f));
    CHECK(loaded->iterations == 6);
}

TEST_CASE("ik: step_arc and plan_balance_step (ADR-2508)") {
    const Vec3 from{0, 0, 0}, to{0, 0, 0.4f};
    CHECK(near(step_arc(from, to, 0.0f, 0.1f), from));
    CHECK(near(step_arc(from, to, 1.0f, 0.1f), to));
    CHECK(near(step_arc(from, to, 0.5f, 0.1f), Vec3{0, 0.1f, 0.2f}, 1e-5f)); // apex halfway, lifted by the height
    CHECK(near(step_arc(from, to, 7.0f, 0.1f), to));                          // clamped
    // Two feet side by side, mass 0.4 m ahead: a foot steps forward and the mass is over the feet again.
    const Vec3 feet[] = {{-0.1f, 0, 0}, {0.1f, 0, 0}};
    Vec3 dest;
    const int foot = plan_balance_step({0.05f, 1, 0.4f}, feet, 0.08f, 0.5f, dest);
    REQUIRE(foot >= 0);
    CHECK(dest.z > 0.25f);
    Vec3 after[] = {feet[0], feet[1]};
    after[foot] = dest;
    CHECK(math::length(balance_offset({0.05f, 1, 0.4f}, after, 0.08f)) < 1e-3f);
    // The nearer foot (right, on the side the mass leans) is the better one.
    CHECK(foot == 1);
    // A short max_step still helps but leaves some overhang; balanced or no feet: no step.
    CHECK(plan_balance_step({0, 1, 0.4f}, feet, 0.08f, 0.1f, dest) >= 0);
    CHECK(plan_balance_step({0, 1, 0.0f}, feet, 0.08f, 0.5f, dest) == -1);
    CHECK(plan_balance_step({0, 1, 0.4f}, {}, 0.08f, 0.5f, dest) == -1);
    CHECK(plan_balance_step({0, 1, 0.4f}, feet, 0.08f, 0.0f, dest) == -1);
}

TEST_CASE("ik: FullBodyIK stepping keeps a foot planted, then steps it along an arc (ADR-2508)") {
    register_components();
    Humanoid h;
    Scene& s = h.scene;
    IkRigOptions o;
    o.head = false;
    (void)make_humanoid_ik_rig(s, h.root, o);
    auto* body = s.world().get<FullBodyIkComponent>(h.hips);
    body->stepping = true;
    body->step_trigger = 0.15f;
    body->step_duration = 0.3f;
    body->step_height = 0.08f;
    const float dt = 1.0f / 60.0f;
    IkStats st = apply_ik(s, dt); // plants the foot
    s.update_transforms();
    CHECK(st.steps == 0);
    const Vec3 planted = world_pos(s, h.foot);

    // The character walks 0.1 m forward: under the trigger, the foot stays where it stood.
    s.world().get<Transform>(h.root)->position.z += 0.1f;
    s.update_transforms();
    st = apply_ik(s, dt);
    s.update_transforms();
    CHECK(st.steps == 0);
    CHECK(math::length(world_pos(s, h.foot) - planted) < 0.01f);

    // Another 0.2 m: past the trigger, the foot steps to its target, lifting on the way.
    s.world().get<Transform>(h.root)->position.z += 0.2f;
    s.update_transforms();
    const Entity target = s.find(s.world().get<IkConstraintComponent>(h.foot)->target);
    const Vec3 goal = world_pos(s, target);
    std::uint32_t steps = 0;
    float highest = -1e9f;
    for (int frame = 0; frame < 30; ++frame) {
        steps += apply_ik(s, dt).steps;
        s.update_transforms();
        highest = std::max(highest, world_pos(s, h.foot).y);
    }
    MESSAGE("step: highest foot " << highest << " (planted " << planted.y << "), lands " << math::length(world_pos(s, h.foot) - goal) << " m from its target");
    CHECK(steps == 1);
    CHECK(highest > planted.y + 0.04f);
    CHECK(math::length(world_pos(s, h.foot) - goal) < 0.02f);

    // No frame time (editor posing, scripts): the foot follows its target as before.
    s.world().get<Transform>(h.root)->position.z += 0.3f;
    s.update_transforms();
    CHECK(apply_ik(s).steps == 0);
    s.update_transforms();
    CHECK(math::length(world_pos(s, h.foot) - world_pos(s, target)) < 0.02f);

    // It saves and loads.
    body = s.world().get<FullBodyIkComponent>(h.hips);
    body->max_step = 0.4f;
    Scene copy;
    REQUIRE(copy.load(s.save()).ok());
    const auto* loaded = copy.world().get<FullBodyIkComponent>(copy.find(s.uuid(h.hips)));
    REQUIRE(loaded != nullptr);
    CHECK(loaded->stepping);
    CHECK(loaded->max_step == doctest::Approx(0.4f));
    CHECK(loaded->step_duration == doctest::Approx(0.3f));
}

TEST_CASE("ik: FullBodyIK stepping catches a far reach with a step (ADR-2508)") {
    register_components();
    const auto run = [](bool stepping, float& overhang, std::uint32_t& steps) {
        Humanoid h;
        Scene& s = h.scene;
        IkRigOptions o;
        o.head = false;
        (void)make_humanoid_ik_rig(s, h.root, o);
        auto* body = s.world().get<FullBodyIkComponent>(h.hips);
        body->stepping = stepping;
        body->step_trigger = 0.05f;
        body->max_step = 0.5f;
        const Entity target = s.find(s.world().get<IkConstraintComponent>(h.hand)->target);
        const Vec3 goal = world_pos(s, h.upper_arm) + Vec3{0, 0, 0.9f};
        s.world().get<Transform>(target)->position += goal - world_pos(s, target);
        s.update_transforms();
        steps = 0;
        for (int frame = 0; frame < 60; ++frame) {
            steps += apply_ik(s, 1.0f / 60.0f).steps;
            s.update_transforms();
        }
        // Horizontal distance from the foot to the length-weighted middle of the reaching body.
        const Vec3 foot = world_pos(s, h.foot);
        const Vec3 mid = (world_pos(s, h.hips) + world_pos(s, h.neck) + world_pos(s, h.hand)) * (1.0f / 3.0f);
        overhang = std::hypot(mid.x - foot.x, mid.z - foot.z);
    };
    float still = 0, stepped = 0;
    std::uint32_t n0 = 0, n1 = 0;
    run(false, still, n0);
    run(true, stepped, n1);
    MESSAGE("far reach: body " << still << " m past the foot standing still, " << stepped << " m after " << n1 << " step(s)");
    CHECK(n0 == 0);
    CHECK(n1 >= 1);
    CHECK(stepped < still - 0.1f);
}

TEST_CASE("ik: two-bone twist is shared with the middle bone and limited") {
    const auto run = [](float max_twist, float share, float& mid_twist, float& end_twist) {
        Scene s;
        const Entity root = s.create("Arm");
        const Entity upper = s.create("Upper", root);
        const Entity lower = s.create("Lower", upper);
        const Entity hand = s.create("Hand", lower);
        s.world().get<Transform>(lower)->position = {0, -0.3f, 0.02f};
        s.world().get<Transform>(hand)->position = {0, -0.3f, -0.02f};
        s.update_transforms();
        const Entity target = s.create("Target");
        s.world().get<Transform>(target)->position = world_pos(s, hand);
        s.world().get<Transform>(target)->rotation = Quat::axis_angle({0, 1, 0}, kPi / 2); // 90 deg about the forearm
        s.update_transforms();
        IkConstraintComponent ik;
        ik.target = s.uuid(target);
        ik.match_rotation = true;
        ik.max_twist = max_twist;
        ik.twist_share = share;
        s.world().add<IkConstraintComponent>(hand, ik);
        (void)apply_ik(s);
        s.update_transforms();
        // Twist of each bone about the vertical bone axis: where its local +X now points.
        const auto yaw = [&](Entity e) {
            const Vec3 x = world_dir(s, e, {1, 0, 0});
            return std::atan2(-x.z, x.x);
        };
        mid_twist = yaw(lower) * 180.0f / kPi;
        end_twist = yaw(hand) * 180.0f / kPi;
    };
    float mid = 0, end = 0;
    run(180.0f, 0.0f, mid, end); // the old behaviour: the hand takes the full turn, the forearm none
    CHECK(near(mid, 0.0f, 2.0f));
    CHECK(near(end, 90.0f, 2.0f));
    run(180.0f, 0.5f, mid, end);
    MESSAGE("shared twist: forearm " << mid << " hand " << end);
    CHECK(near(mid, 45.0f, 3.0f));
    CHECK(near(end, 90.0f, 2.0f));
    run(30.0f, 0.5f, mid, end);
    CHECK(near(end, 30.0f, 3.0f));
    CHECK(near(mid, 15.0f, 3.0f));
}

TEST_CASE("ik: chain twist is limited and spread up the chain (ADR-1463)") {
    // Top -> J1 -> J2 -> End hanging straight down; the target sits at the end, turned about the chain.
    const auto run = [](float max_twist, float share, float out[4], Vec3& end_pos, Vec3& end_before) {
        Scene s;
        const Entity top = s.create("Top");
        const Entity j1 = s.create("J1", top);
        const Entity j2 = s.create("J2", j1);
        const Entity end = s.create("End", j2);
        for (const Entity e : {j1, j2, end}) s.world().get<Transform>(e)->position = {0, -0.25f, 0};
        s.update_transforms();
        end_before = world_pos(s, end);
        const Entity target = s.create("Target");
        s.world().get<Transform>(target)->position = end_before;
        s.world().get<Transform>(target)->rotation = Quat::axis_angle({0, 1, 0}, kPi / 2);
        s.update_transforms();
        IkConstraintComponent ik;
        ik.solver = IkSolver::Chain;
        ik.chain_length = 3;
        ik.target = s.uuid(target);
        ik.match_rotation = true;
        ik.max_twist = max_twist;
        ik.twist_share = share;
        s.world().add<IkConstraintComponent>(end, ik);
        (void)apply_ik(s);
        s.update_transforms();
        const Entity joints[4] = {top, j1, j2, end};
        for (int i = 0; i < 4; ++i) {
            const Vec3 x = world_dir(s, joints[i], {1, 0, 0});
            out[i] = std::atan2(-x.z, x.x) * 180.0f / kPi;
        }
        end_pos = world_pos(s, end);
    };
    float yaw[4];
    Vec3 pos, rest;
    run(180.0f, 0.0f, yaw, pos, rest); // no rules: the end takes the whole turn
    CHECK(near(yaw[0], 0.0f, 1.0f));
    CHECK(near(yaw[1], 0.0f, 1.0f));
    CHECK(near(yaw[2], 0.0f, 1.0f));
    CHECK(near(yaw[3], 90.0f, 1.0f));
    run(180.0f, 0.6f, yaw, pos, rest); // J2 takes 60 %, J1 30 %, the top none
    CHECK(near(yaw[0], 0.0f, 1.0f));
    CHECK(near(yaw[1], 27.0f, 1.0f));
    CHECK(near(yaw[2], 54.0f, 1.0f));
    CHECK(near(yaw[3], 90.0f, 1.0f));
    CHECK(near(pos, rest, 1e-4f)); // twisting moves no joint
    run(40.0f, 0.6f, yaw, pos, rest); // limited to 40 degrees, shared the same way
    CHECK(near(yaw[1], 12.0f, 1.0f));
    CHECK(near(yaw[2], 24.0f, 1.0f));
    CHECK(near(yaw[3], 40.0f, 1.0f));
    CHECK(near(pos, rest, 1e-4f));
}

TEST_CASE("ik: per-joint twist caps hold back the shared twist") {
    // The chain of the test above, with J1 capped at 10 degrees and J2 at 30.
    Scene s;
    const Entity top = s.create("Top");
    const Entity j1 = s.create("J1", top);
    const Entity j2 = s.create("J2", j1);
    const Entity end = s.create("End", j2);
    for (const Entity e : {j1, j2, end}) s.world().get<Transform>(e)->position = {0, -0.25f, 0};
    s.update_transforms();
    const Vec3 rest = world_pos(s, end);
    const Entity target = s.create("Target");
    s.world().get<Transform>(target)->position = rest;
    s.world().get<Transform>(target)->rotation = Quat::axis_angle({0, 1, 0}, kPi / 2);
    s.update_transforms();
    IkConstraintComponent ik;
    ik.solver = IkSolver::Chain;
    ik.chain_length = 3;
    ik.target = s.uuid(target);
    ik.match_rotation = true;
    ik.twist_share = 0.6f;
    ik.twist_limits = {{1, 10}, {2, 30}};
    s.world().add<IkConstraintComponent>(end, ik);
    (void)apply_ik(s);
    s.update_transforms();
    float yaw[4];
    const Entity joints[4] = {top, j1, j2, end};
    for (int i = 0; i < 4; ++i) {
        const Vec3 x = world_dir(s, joints[i], {1, 0, 0});
        yaw[i] = std::atan2(-x.z, x.x) * 180.0f / kPi;
    }
    CHECK(near(yaw[0], 0.0f, 1.0f));
    CHECK(near(yaw[1], 10.0f, 1.0f)); // would take 27 uncapped
    CHECK(near(yaw[2], 30.0f, 1.0f)); // would take 54
    CHECK(near(yaw[3], 90.0f, 1.0f)); // the end still matches the target
    CHECK(near(world_pos(s, end), rest, 1e-4f));
}
