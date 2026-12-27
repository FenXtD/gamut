// SPDX-License-Identifier: Apache-2.0
// Test bodies for the embodiment controller (ADR-1311), shared by tests/embody and the benchmark.
#pragma once

#include "gamut/embody/embody.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/scene.hpp"

#include <cmath>
#include <map>
#include <memory>
#include <string>

namespace gamut::embody_test {

using scene::Entity;
using physics::RagdollBoneComponent;
using physics::RagdollComponent;

struct Body {
    Entity root;
    std::map<std::string, Entity> bones;
    Entity operator[](const std::string& n) const { return bones.at(n); }
};

// Every bone shares the world rotation Ry(90 deg), so bone-local Z (the ragdoll's swing axis) is
// the body's lateral axis and knees, hips and ankles flex in the sagittal plane.
inline const math::Quat kBoneFrame = math::Quat::axis_angle({0, 1, 0}, 1.5707963f);

// Adds a bone at a world offset from its parent (parent world rotation kBoneFrame below the root).
class Builder {
public:
    Builder(scene::Scene& scene, Body& body) : scene_(scene), body_(body) {}
    Entity add(const std::string& name, const std::string& parent, math::Vec3 world_offset) {
        const bool top = parent.empty();
        const Entity p = top ? body_.root : body_.bones.at(parent);
        const Entity e = scene_.create(name, p);
        auto* t = scene_.world().get<scene::Transform>(e);
        if (top) {
            t->position = world_offset;
            t->rotation = kBoneFrame;
        } else {
            t->position = kBoneFrame.conjugate().rotate(world_offset);
        }
        body_.bones[name] = e;
        return e;
    }
    void bone(const std::string& name, RagdollBoneComponent::Shape shape, float radius, float swing, float plane, float twist,
              float length = 0) {
        RagdollBoneComponent b;
        b.shape = shape;
        b.radius = radius;
        b.swing = swing;
        b.swing_plane = plane;
        b.twist_min = -twist;
        b.twist_max = twist;
        b.length = length;
        scene_.world().add<RagdollBoneComponent>(body_.bones.at(name), b);
    }

private:
    scene::Scene& scene_;
    Body& body_;
};

// A 16-bone humanoid (1.7 m, 70 kg) standing on the ground plane y = 0. Bone names follow
// make_humanoid_ragdoll, which adds the bones; feet point at a Toe end joint. The ankles sit 6 cm
// behind the hips so the body's weight falls mid-foot.
inline Body humanoid(scene::Scene& scene, math::Vec3 at = {}) {
    Body b;
    b.root = scene.create("Character");
    scene.world().get<scene::Transform>(b.root)->position = at;
    Builder m(scene, b);
    m.add("Hips", "", {0, 0.955f, 0});
    m.add("Spine", "Hips", {0, 0.15f, 0});
    m.add("Chest", "Spine", {0, 0.2f, 0});
    m.add("Neck", "Chest", {0, 0.25f, 0});
    m.add("Head", "Neck", {0, 0.08f, 0});
    m.add("HeadTop", "Head", {0, 0.2f, 0});
    for (const char* side : {"L", "R"}) {
        const float s = std::string(side) == "L" ? 1.0f : -1.0f;
        const std::string t = std::string(".") + side;
        m.add("Shoulder" + t, "Chest", {s * 0.05f, 0.18f, 0});
        m.add("UpperArm" + t, "Shoulder" + t, {s * 0.12f, 0, 0});
        m.add("LowerArm" + t, "UpperArm" + t, {s * 0.28f, 0, 0});
        m.add("Hand" + t, "LowerArm" + t, {s * 0.25f, 0, 0});
        m.add("UpperLeg" + t, "Hips", {s * 0.1f, -0.05f, 0});
        m.add("LowerLeg" + t, "UpperLeg" + t, {0, -0.425f, 0.03f});
        m.add("Foot" + t, "LowerLeg" + t, {0, -0.425f, 0.03f});
        m.add("Toe" + t, "Foot" + t, {0, 0, -0.17f});
    }
    physics::make_humanoid_ragdoll(scene, b.root);
    return b;
}

// A 30 kg four-legged animal (no humanoid bone names): pelvis, spine, chest, neck, head, a
// two-bone tail and four three-bone legs, built with explicit RagdollBone components.
inline Body quadruped(scene::Scene& scene, math::Vec3 at = {}) {
    using S = RagdollBoneComponent::Shape;
    Body b;
    b.root = scene.create("Creature");
    scene.world().get<scene::Transform>(b.root)->position = at;
    Builder m(scene, b);
    // Limb bones have local Z lateral, so flexion is rotation about the constraint normal and its
    // limit is `swing_plane` (RagdollBoneComponent; before ADR-1324 the rig had the two swapped,
    // leaving hocks and elbows with 5 degrees of flexion).
    m.add("Pelvis", "", {0, 0.55f, 0.3f});
    m.add("Back", "Pelvis", {0, 0.01f, -0.3f});
    m.add("Withers", "Back", {0, 0, -0.3f});
    m.add("Neck", "Withers", {0, 0.06f, -0.12f});
    m.add("Skull", "Neck", {0, 0.1f, -0.08f});
    m.add("Snout", "Skull", {0, -0.02f, -0.16f});
    m.add("Tail1", "Pelvis", {0, 0.03f, 0.12f});
    m.add("Tail2", "Tail1", {0, -0.02f, 0.2f});
    m.add("TailTip", "Tail2", {0, -0.06f, 0.18f});
    for (const char* side : {"L", "R"}) {
        const float s = std::string(side) == "L" ? 1.0f : -1.0f;
        const std::string t = std::string(".") + side;
        m.add("Haunch" + t, "Pelvis", {s * 0.1f, -0.05f, 0.0f});
        m.add("Hock" + t, "Haunch" + t, {0, -0.22f, 0.03f});
        m.add("HindPaw" + t, "Hock" + t, {0, -0.23f, -0.03f});
        m.add("HindToe" + t, "HindPaw" + t, {0, 0, -0.08f});
        m.add("Shoulder" + t, "Withers", {s * 0.1f, -0.05f, 0});
        m.add("Elbow" + t, "Shoulder" + t, {0, -0.22f, 0});
        m.add("ForePaw" + t, "Elbow" + t, {0, -0.23f, 0});
        m.add("ForeToe" + t, "ForePaw" + t, {0, 0, -0.08f});
    }
    m.bone("Pelvis", S::Box, 0.09f, 0, 0, 0);
    m.bone("Back", S::Capsule, 0.09f, 15, 15, 10);
    m.bone("Withers", S::Box, 0.1f, 15, 15, 10, 0.2f);
    m.bone("Neck", S::Capsule, 0.05f, 35, 35, 20);
    m.bone("Skull", S::Capsule, 0.06f, 30, 30, 20);
    m.bone("Tail1", S::Capsule, 0.03f, 35, 35, 10);
    m.bone("Tail2", S::Capsule, 0.025f, 35, 35, 10);
    for (const char* side : {"L", "R"}) {
        const std::string t = std::string(".") + side;
        m.bone("Haunch" + t, S::Capsule, 0.05f, 25, 55, 15);
        m.bone("Hock" + t, S::Capsule, 0.035f, 5, 65, 5);
        m.bone("HindPaw" + t, S::Box, 0.035f, 10, 35, 5, 0.09f);
        m.bone("Shoulder" + t, S::Capsule, 0.045f, 25, 55, 15);
        m.bone("Elbow" + t, S::Capsule, 0.035f, 5, 65, 5);
        m.bone("ForePaw" + t, S::Box, 0.035f, 10, 35, 5, 0.09f);
    }
    RagdollComponent rc;
    rc.total_mass = 30;
    rc.max_motor_torque = 200;
    scene.world().add<RagdollComponent>(b.root, rc);
    return b;
}

inline void ground(scene::Scene& scene) {
    const Entity e = scene.create("Ground");
    scene.world().get<scene::Transform>(e)->position = {0, -0.5f, 0};
    physics::ColliderComponent c;
    c.size = {60, 1, 60};
    c.friction = 0.9f;
    scene.world().add<physics::ColliderComponent>(e, c);
}

// A scene with ground, physics and embodiment systems at 60 Hz.
struct World {
    scene::Scene scene;
    std::unique_ptr<physics::PhysicsWorld> physics;
    embody::Embodiment bodies;
    gameplay::Simulation sim{1.0f / 60.0f};
    float dt{1.0f / 60.0f};
    World() {
        physics::register_components();
        auto w = physics::PhysicsWorld::create({});
        physics = std::move(w.value());
        physics::add_physics_systems(sim, *physics);
        embody::add_embody_systems(sim, *physics, bodies);
        ground(scene);
    }
    void run(float seconds) {
        for (int i = 0; i < static_cast<int>(seconds / dt + 0.5f); ++i) sim.tick(scene, dt);
    }
};

inline math::Vec3 world_pos(const scene::Scene& scene, Entity e) { return scene.world_matrix(e).transform_point({}); }

} // namespace gamut::embody_test
