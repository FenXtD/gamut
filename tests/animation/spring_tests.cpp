// SPDX-License-Identifier: Apache-2.0
// Critically damped springs, inertialized controller transitions (ADR-0262) and spring bones
// (ADR-0263).
#include "gamut/animation/animation.hpp"
#include "gamut/animation/spring.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <cmath>
#include <map>
#include <numbers>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::animation;
using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

bool near(float a, float b, float eps = 1e-4f) { return std::abs(a - b) <= eps; }
bool near(Vec3 a, Vec3 b, float eps = 1e-3f) { return math::length(a - b) <= eps; }
Vec3 world_pos(Scene& s, Entity e) { return s.world_matrix(e).transform_point({}); }

Clip constant_clip(std::string name, float duration, float x) {
    Clip c{.name = std::move(name), .duration = duration};
    Channel ch{.node = 0, .path = Path::Translation, .interpolation = Interpolation::Linear, .times = {0, duration}};
    ch.values = {x, 0, 0, x, 0, 0};
    c.channels.push_back(std::move(ch));
    return c;
}

// Hips.x moves at 2 m/s for 10 s: a clip with a velocity the inertializer should carry.
Clip moving_clip(std::string name) {
    Clip c{.name = std::move(name), .duration = 10.0f};
    Channel ch{.node = 0, .path = Path::Translation, .interpolation = Interpolation::Linear, .times = {0, 10}};
    ch.values = {0, 0, 0, 20, 0, 0};
    c.channels.push_back(std::move(ch));
    return c;
}

constexpr const char* kInertial = R"({
  "parameters": [ { "name": "go", "type": "trigger" } ],
  "states": [ { "name": "A", "clip": "Move" }, { "name": "B", "clip": "Hold" } ],
  "transitions": [
    { "from": "A", "to": "B", "duration": 0.5, "blend": "inertial", "conditions": [ { "parameter": "go" } ] } ]
})";

struct Rig {
    Scene scene;
    Entity root, hips;
    Uuid model = Uuid::generate();
    std::map<std::string, std::string> files;
    AnimationSystem system{AnimationSettings{.controllers = [this](std::string_view p) -> Result<std::string> {
        const auto it = files.find(std::string(p));
        if (it == files.end()) return make_error(ErrorCode::NotFound, "no such file");
        return it->second;
    }}};
    explicit Rig(const char* doc) {
        files["anim/c.vanim"] = doc;
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Hips", .parent = -1});
        set->clips.push_back(moving_clip("Move"));
        set->clips.push_back(constant_clip("Hold", 1.0f, 0.0f));
        system.add_set(model, set);
        root = scene.create("Character");
        hips = scene.create("Hips", root);
        auto& a = scene.world().add<AnimatorComponent>(root);
        a.model = model;
        a.controller = "anim/c.vanim";
        a.crossfade = 0;
    }
    float x() { return scene.world().get<Transform>(hips)->position.x; }
};

// A vertical chain hanging from `root`: root -> j1 -> j2 -> j3, 0.25 m bones along -Y.
struct Tail {
    Scene scene;
    Entity root, j1, j2, j3;
    Tail() {
        register_components();
        root = scene.create("TailRoot");
        j1 = scene.create("T1", root);
        j2 = scene.create("T2", j1);
        j3 = scene.create("T3", j2);
        for (Entity e : {j1, j2, j3}) t(e).position = {0, -0.25f, 0};
        auto& sb = scene.world().add<SpringBoneComponent>(root);
        sb.stiffness = 0.0f;
        sb.drag = 0.2f;
        sb.gravity = 0.0f;
        sb.tip_length = 0.0f;
    }
    Transform& t(Entity e) { return *scene.world().get<Transform>(e); }
    SpringBoneComponent& sb() { return *scene.world().get<SpringBoneComponent>(root); }
};

} // namespace

TEST_CASE("spring: critically damped decay is exact, stable at any step and halves at the half-life") {
    float x = 1.0f, v = 0.0f;
    decay_spring(x, v, 0.1f, 0.0f);
    CHECK(near(x, 1.0f));
    // Same end state whether stepped once or in many small steps (exact solution).
    float xa = 1.0f, va = 0.5f, xb = 1.0f, vb = 0.5f;
    decay_spring(xa, va, 0.2f, 0.5f);
    for (int i = 0; i < 500; ++i) decay_spring(xb, vb, 0.2f, 0.001f);
    CHECK(near(xa, xb, 1e-4f));
    CHECK(near(va, vb, 1e-4f));
    // Huge steps never overshoot or blow up.
    float xc = 1.0f, vc = 0.0f;
    decay_spring(xc, vc, 0.01f, 10.0f);
    CHECK(std::abs(xc) < 1e-6f);
    CHECK(std::isfinite(vc));
    // From rest the offset is monotonic and below half after one half-life... and well below 1%
    // after five.
    float xd = 1.0f, vd = 0.0f, prev = 1.0f;
    for (int i = 0; i < 100; ++i) {
        decay_spring(xd, vd, 0.1f, 0.005f);
        CHECK(xd <= prev + 1e-6f);
        prev = xd;
    }
    CHECK(xd < 0.01f);
}

TEST_CASE("spring: scaled angle-axis round-trips rotations and measures angular velocity") {
    const Quat q = Quat::axis_angle(math::normalize(Vec3{1, 2, -1}), 1.3f);
    const Quat back = scaled_axis_to_quat(quat_to_scaled_axis(q));
    CHECK(near(back.rotate({1, 0, 0}), q.rotate({1, 0, 0})));
    CHECK(near(math::length(quat_to_scaled_axis(q)), 1.3f));
    // Shortest arc: -q is the same rotation.
    CHECK(near(quat_to_scaled_axis(Quat{-q.x, -q.y, -q.z, -q.w}), quat_to_scaled_axis(q)));
    const Vec3 w = angular_velocity(Quat{}, Quat::axis_angle({0, 1, 0}, 0.5f), 0.25f);
    CHECK(near(w, {0, 2, 0}));
    CHECK(near(angular_velocity(Quat{}, q, 0.0f), {}));
}

TEST_CASE("inertializer: starts at the old pose, keeps its velocity and settles on the new pose") {
    const NodePose prev{.translation = {0.9f, 0, 0}};
    const NodePose cur{.translation = {1.0f, 0, 0}, .rotation = Quat::axis_angle({0, 0, 1}, 0.4f)};
    const NodePose target{};
    Inertializer in;
    in.begin(std::span(&prev, 1), std::span(&cur, 1), 0.1f, std::span(&target, 1), 0.5f);
    REQUIRE(in.active());
    CHECK(near(in.max_translation_offset(), 1.0f));
    CHECK(near(in.max_rotation_offset(), 0.4f));
    NodePose p = target;
    in.apply(std::span(&p, 1), 0.0f);
    CHECK(near(p.translation, cur.translation)); // no pop at the switch
    // The source was moving at +1 m/s: the offset keeps growing briefly before decaying.
    p = target;
    in.apply(std::span(&p, 1), 0.002f);
    CHECK(p.translation.x > 1.0f);
    float t = 0.002f;
    while (in.active() && t < 2.0f) {
        p = target;
        in.apply(std::span(&p, 1), 1.0f / 60.0f);
        t += 1.0f / 60.0f;
    }
    CHECK_FALSE(in.active());
    CHECK(t <= 1.0f + 1e-3f); // settles within twice the duration
    CHECK(in.progress() == 1.0f);
    // A mismatched pose size resets instead of reading out of bounds.
    in.begin(std::span(&prev, 1), std::span(&cur, 1), 0.1f, std::span(&target, 1), 0.5f);
    NodePose two[2]{};
    CHECK_FALSE(in.apply(std::span(two, 2), 0.1f));
    CHECK_FALSE(in.active());
}

TEST_CASE("controller: blend inertial parses, round-trips and is refused on layers") {
    auto c = Controller::parse(kInertial, "t.vanim");
    REQUIRE(c);
    CHECK((*c)->transitions[0].inertial);
    CHECK((*c)->has_inertial_transitions());
    const std::string text = json::stringify((*c)->to_json());
    CHECK(text.find("\"inertial\"") != std::string::npos);
    auto again = Controller::parse(text, "t.vanim");
    REQUIRE(again);
    CHECK((*again)->transitions[0].inertial);

    auto bad = Controller::parse(R"({ "states": [ { "name": "A", "clip": "X" }, { "name": "B", "clip": "Y" } ],
        "transitions": [ { "from": "A", "to": "B", "exit_time": 1, "blend": "smooth" } ] })", "t.vanim");
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("unknown blend") != std::string::npos);

    auto layered = Controller::parse(R"({ "parameters": [ { "name": "go", "type": "trigger" } ],
        "states": [ { "name": "A", "clip": "X" } ],
        "layers": [ { "name": "Up", "states": [ { "name": "N" }, { "name": "S", "clip": "Y" } ],
          "transitions": [ { "from": "N", "to": "S", "blend": "inertial", "conditions": [ { "parameter": "go" } ] } ] } ] })",
                                         "t.vanim");
    REQUIRE_FALSE(layered);
    CHECK(layered.error().message.find("base layer") != std::string::npos);
}

TEST_CASE("controller: an inertial transition has no pop, carries momentum and samples one state") {
    Rig r(kInertial);
    r.system.update(r.scene, 0);
    for (int i = 0; i < 30; ++i) r.system.update(r.scene, 1.0f / 60.0f); // A moves at 2 m/s
    const float before = r.x();
    CHECK(near(before, 1.0f, 1e-3f));
    r.system.set_trigger(r.scene, r.root, "go");
    r.system.update(r.scene, 0); // switch, no time: the old pose stays on screen
    CHECK(r.system.status(r.scene, r.root).state == "B");
    CHECK(near(r.x(), before, 1e-4f));
    CHECK(r.system.controller_status(r.scene, r.root).previous_state == "(inertial)");
    // Momentum: still moving forward right after the switch although B holds x = 0.
    r.system.update(r.scene, 1.0f / 60.0f);
    CHECK(r.x() > before);
    const std::uint32_t channels = r.system.stats().channels_sampled;
    CHECK(channels == 1); // only B is sampled (a cross-fade samples both)
    // Settles on B's pose within twice the duration, never undershooting far.
    float lowest = r.x();
    for (int i = 0; i < 60; ++i) {
        r.system.update(r.scene, 1.0f / 60.0f);
        lowest = std::min(lowest, r.x());
    }
    CHECK(near(r.x(), 0.0f, 1e-3f));
    CHECK(lowest > -0.05f);
    CHECK(r.system.controller_status(r.scene, r.root).previous_state.empty());
}

TEST_CASE("spring tail: keeps bone length, pulls back toward the animated direction and leaves spheres") {
    const SpringParams p{.stiffness = 1.0f, .drag = 0.4f};
    const Vec3 head{0, 0, 0}, animated{0, -1, 0};
    Vec3 cur{1, 0, 0}, prev{1, 0, 0};
    for (int i = 0; i < 2000; ++i) {
        const Vec3 next = step_spring_tail(head, animated, cur, prev, 1.0f, p, {}, 1.0f / 60.0f);
        CHECK(near(math::length(next - head), 1.0f, 1e-4f));
        prev = cur;
        cur = next;
    }
    CHECK(near(cur, animated, 0.02f));
    // A sphere in the way pushes the tail out to radius + tail radius.
    const SpringSphere ball{{0, -1, 0}, 0.3f};
    SpringParams q = p;
    q.radius = 0.05f;
    const Vec3 hit = step_spring_tail(head, animated, animated, animated, 1.0f, q, std::span(&ball, 1), 1.0f / 60.0f);
    CHECK(math::length(hit - ball.center) >= 0.35f - 1e-3f);
    CHECK(near(math::length(hit - head), 1.0f, 1e-4f));
    // Zero-length bones return the animated tail.
    CHECK(near(step_spring_tail(head, head, cur, prev, 0.0f, p, {}, 0.1f), head));
}

TEST_CASE("spring bones: a chain lags behind a moving root, swings back and keeps its lengths") {
    Tail tail;
    apply_spring_bones(tail.scene, 1.0f / 60.0f); // primes from the animated pose
    CHECK(near(world_pos(tail.scene, tail.j3), {0, -0.75f, 0}));
    // Move the root sideways: the tail trails behind (toward -X) instead of moving rigidly.
    tail.sb().stiffness = 2.0f;
    for (int i = 0; i < 10; ++i) {
        tail.t(tail.root).position.x += 0.02f;
        const SpringBoneStats st = apply_spring_bones(tail.scene, 1.0f / 60.0f);
        CHECK(st.chains == 1);
        CHECK(st.joints == 3); // root, T1, T2 aim at their children; T3 is a leaf without a tip
    }
    const Vec3 rootp = world_pos(tail.scene, tail.root);
    const Vec3 tip = world_pos(tail.scene, tail.j3);
    CHECK(tip.x < rootp.x - 0.01f);
    CHECK(near(math::length(world_pos(tail.scene, tail.j1) - rootp), 0.25f, 1e-3f));
    CHECK(near(math::length(world_pos(tail.scene, tail.j2) - world_pos(tail.scene, tail.j1)), 0.25f, 1e-3f));
    CHECK(near(math::length(tip - world_pos(tail.scene, tail.j2)), 0.25f, 1e-3f));
    // Stopped, the stiffness brings it back under the root.
    for (int i = 0; i < 600; ++i) apply_spring_bones(tail.scene, 1.0f / 60.0f);
    CHECK(near(world_pos(tail.scene, tail.j3), rootp + Vec3{0, -0.75f, 0}, 0.02f));
}

TEST_CASE("spring bones: gravity, colliders, weight, teleport reset and hierarchy changes") {
    Tail tail;
    // Lay the chain out horizontally along +X; gravity pulls it down.
    tail.t(tail.root).rotation = Quat::axis_angle({0, 0, 1}, std::numbers::pi_v<float> / 2.0f);
    tail.sb().gravity = 2.0f;
    tail.sb().stiffness = 0.2f;
    apply_spring_bones(tail.scene, 1.0f / 60.0f);
    const Vec3 start = world_pos(tail.scene, tail.j3);
    CHECK(near(start, {0.75f, 0, 0}));
    for (int i = 0; i < 120; ++i) apply_spring_bones(tail.scene, 1.0f / 60.0f);
    CHECK(world_pos(tail.scene, tail.j3).y < -0.1f);

    // Weight 0 leaves the animated pose untouched (the component is skipped).
    tail.sb().weight = 0.0f;
    CHECK(apply_spring_bones(tail.scene, 1.0f / 60.0f).chains == 0);
    tail.sb().weight = 1.0f;

    // A collider sphere under the chain holds it up.
    Tail held;
    held.t(held.root).rotation = Quat::axis_angle({0, 0, 1}, std::numbers::pi_v<float> / 2.0f);
    held.sb().gravity = 2.0f;
    held.sb().stiffness = 0.0f;
    held.sb().radius = 0.0f;
    const Entity ball = held.scene.create("Ball");
    held.t(ball).position = {0.5f, -0.3f, 0};
    held.scene.world().add<SpringColliderComponent>(ball).radius = 0.25f;
    apply_spring_bones(held.scene, 1.0f / 60.0f);
    for (int i = 0; i < 240; ++i) {
        const SpringBoneStats st = apply_spring_bones(held.scene, 1.0f / 60.0f);
        CHECK(st.colliders == 1);
        for (Entity e : {held.j1, held.j2, held.j3})
            CHECK(math::length(world_pos(held.scene, e) - Vec3{0.5f, -0.3f, 0}) >= 0.25f - 2e-3f);
    }
    // Masked-out colliders are ignored.
    held.scene.world().get<SpringColliderComponent>(ball)->groups = 2;
    held.sb().collider_mask = 1;
    for (int i = 0; i < 240; ++i) apply_spring_bones(held.scene, 1.0f / 60.0f);
    // Without the ball the chain hangs straight down from the root.
    CHECK(math::length(world_pos(held.scene, held.j3) - Vec3{0, -0.75f, 0}) < 0.05f);

    // Teleporting the root resets the chain to its animated pose instead of whipping it.
    Tail tp;
    tp.sb().gravity = 0.0f;
    apply_spring_bones(tp.scene, 1.0f / 60.0f);
    tp.t(tp.root).position = {50, 0, 0};
    const SpringBoneStats st = apply_spring_bones(tp.scene, 1.0f / 60.0f);
    CHECK(st.resets == 1);
    CHECK(near(world_pos(tp.scene, tp.j3), {50, -0.75f, 0}));

    // Adding a joint is picked up (and resets) on the next update.
    const Entity j4 = tp.scene.create("T4", tp.j3);
    tp.t(j4).position = {0, -0.25f, 0};
    const SpringBoneStats st2 = apply_spring_bones(tp.scene, 1.0f / 60.0f);
    CHECK(st2.resets == 1);
    CHECK(st2.joints == 4);
}

TEST_CASE("spring bones: capsule colliders hold a chain along their whole length") {
    // The capsule's closest point is clamped to its segment.
    const SpringSphere cap{{0, 0, 0}, 0.1f, {1, 0, 0}, true};
    CHECK(near(spring_collider_closest(cap, {0.4f, 2, 0}), {0.4f, 0, 0}));
    CHECK(near(spring_collider_closest(cap, {-3, 0, 0}), {0, 0, 0}));
    CHECK(near(spring_collider_closest(cap, {5, 1, 0}), {1, 0, 0}));
    CHECK(near(spring_collider_closest(SpringSphere{{2, 0, 0}, 0.1f}, {9, 9, 9}), {2, 0, 0}));

    // A horizontal chain under gravity drapes over a capsule running along it. A sphere at the
    // capsule's start alone would let the far joints fall.
    auto settle = [](bool capsule) {
        Tail held;
        held.t(held.root).rotation = Quat::axis_angle({0, 0, 1}, std::numbers::pi_v<float> / 2.0f);
        held.sb().gravity = 2.0f;
        held.sb().stiffness = 0.0f;
        held.sb().radius = 0.0f;
        const Entity bar = held.scene.create("Bar");
        held.t(bar).position = {0.2f, -0.12f, 0};
        auto& col = held.scene.world().add<SpringColliderComponent>(bar);
        col.radius = 0.1f;
        col.capsule = capsule;
        col.tail = {0.8f, 0, 0};
        apply_spring_bones(held.scene, 1.0f / 60.0f);
        for (int i = 0; i < 240; ++i) {
            apply_spring_bones(held.scene, 1.0f / 60.0f);
            if (!capsule) continue;
            const SpringSphere world{{0.2f, -0.12f, 0}, 0.1f, {1.0f, -0.12f, 0}, true};
            for (Entity e : {held.j1, held.j2, held.j3}) {
                const Vec3 p = world_pos(held.scene, e);
                CHECK(math::length(p - spring_collider_closest(world, p)) >= 0.1f - 2e-3f);
            }
        }
        return world_pos(held.scene, held.j3);
    };
    const Vec3 on_capsule = settle(true);
    const Vec3 on_sphere = settle(false);
    CHECK(on_capsule.y > -0.3f);           // held near the bar
    CHECK(on_sphere.y < on_capsule.y - 0.2f); // a sphere alone lets the tip drop
}

TEST_CASE("spring bones: frame rate independent, virtual tips, lines and serialization") {
    // Same motion at 30, 60 and 144 fps ends in nearly the same place (fixed 60 Hz sub-steps).
    auto run = [](float fps) {
        Tail tail;
        tail.sb().stiffness = 1.0f;
        apply_spring_bones(tail.scene, 1.0f / fps);
        const int frames = static_cast<int>(fps);
        for (int i = 0; i < frames; ++i) {
            tail.t(tail.root).position.x = 0.5f * static_cast<float>(i + 1) / static_cast<float>(frames);
            apply_spring_bones(tail.scene, 1.0f / fps);
        }
        return world_pos(tail.scene, tail.j3);
    };
    const Vec3 a = run(30), b = run(60), c = run(144);
    CHECK(near(a, b, 0.03f));
    CHECK(near(b, c, 0.03f));

    // A leaf with a virtual tip also swings.
    Tail tipped;
    tipped.sb().tip_length = 0.1f;
    CHECK(apply_spring_bones(tipped.scene, 1.0f / 60.0f).joints == 4);

    int lines = 0;
    spring_bone_lines(tipped.scene, [&](Vec3, Vec3) { ++lines; });
    CHECK(lines == 4);

    // Components round-trip through the scene format.
    Tail saved;
    saved.sb().stiffness = 3.5f;
    saved.sb().collider_mask = 6;
    const Entity ball = saved.scene.create("Ball");
    saved.scene.world().add<SpringColliderComponent>(ball).radius = 0.4f;
    const json::Value doc = saved.scene.save();
    Scene loaded;
    REQUIRE(loaded.load(doc));
    int bones = 0, cols = 0;
    loaded.world().each<SpringBoneComponent>([&](Entity, SpringBoneComponent& sb) {
        ++bones;
        CHECK(near(sb.stiffness, 3.5f));
        CHECK(sb.collider_mask == 6u);
    });
    loaded.world().each<SpringColliderComponent>([&](Entity, SpringColliderComponent& col) {
        ++cols;
        CHECK(near(col.radius, 0.4f));
    });
    CHECK(bones == 1);
    CHECK(cols == 1);
}
