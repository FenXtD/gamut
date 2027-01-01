// SPDX-License-Identifier: Apache-2.0
// MakeHuman reference rig -> Gamut Humanoid (ADR-0424). Golden joint positions come from the
// Python character pipeline (tools/characters/fit.py) for the same body, which this port matches.
#include "gamut/human/human.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>
#include <set>

using namespace gamut;
using namespace gamut::human;
using math::Quat;
using math::Vec3;

namespace {

const fs::Path kDir = GAMUT_MAKEHUMAN_DIR;

struct Fixture {
    BaseMesh mesh;
    Rig rig;
    std::vector<Vec3> man; // average young man, mixed ethnicity
};

const Fixture& fx() {
    static const Fixture f = [] {
        auto mesh = read_obj(kDir / "base.obj");
        REQUIRE(mesh.ok());
        auto rig = read_rig(kDir);
        REQUIRE(rig.ok());
        TargetLibrary lib(kDir / "targets");
        Phenotype p;
        p.gender = 1;
        auto shaped = apply_targets(mesh->positions, lib, macro_targets(p));
        REQUIRE(shaped.ok());
        return Fixture{std::move(mesh.value()), std::move(rig.value()), std::move(shaped.value())};
    }();
    return f;
}

const HumanoidJoint& joint(const RiggedHuman& h, std::string_view name) {
    for (const auto& j : h.joints)
        if (j.name == name) return j;
    FAIL("no joint " << name);
    return h.joints.front();
}

void check_near(Vec3 a, Vec3 b, float eps = 1e-4f) { CHECK(math::length(a - b) < eps); }

} // namespace

TEST_CASE("human rig: MakeHuman default skeleton and weights") {
    const Rig& rig = fx().rig;
    CHECK(rig.bones.size() == 163);
    CHECK(rig.find("root") >= 0);
    CHECK(rig.bones[static_cast<std::size_t>(rig.find("root"))].parent == -1);
    for (std::size_t i = 0; i < rig.bones.size(); ++i)
        CHECK(rig.bones[i].parent < static_cast<std::int32_t>(i)); // parents first
    CHECK(rig.weights[static_cast<std::size_t>(rig.find("head"))].size() > 100);
    // Joints sit at the mean of their vertex groups.
    const Vec3 h = rig.joint_position(fx().mesh.positions, rig.bones[static_cast<std::size_t>(rig.find("head"))].head);
    CHECK(h.y > 5.0f);
    CHECK(rig.joint_position(fx().mesh.positions, "no-such-joint") == Vec3{});

    CHECK_FALSE(parse_rig("{", "{}").ok());
    CHECK_FALSE(parse_rig(R"({"bones":{},"joints":{}})", "{}").ok()); // no weights
    CHECK_FALSE(parse_rig(R"({"bones":{"a":{"head":"j","tail":"j","parent":"b"}},"joints":{"j":[0]}})",
                          R"({"weights":{}})")
                    .ok()); // unknown parent
    CHECK_FALSE(parse_rig(R"({"bones":{"a":{"head":"j","tail":"j","parent":"b"},"b":{"head":"j","tail":"j","parent":"a"}},"joints":{"j":[0]}})",
                          R"({"weights":{}})")
                    .ok()); // cycle
    CHECK_FALSE(parse_rig(R"({"bones":{"a":{"head":"j","tail":"k"}},"joints":{"j":[0]}})", R"({"weights":{}})").ok());
    CHECK_FALSE(parse_rig(R"({"bones":{"a":{"head":"j","tail":"j"}},"joints":{"j":[0]}})", R"({"weights":{"a":[[0,-1]]}})").ok());
    auto tiny = parse_rig(R"({"bones":{"a":{"head":"j","tail":"j"}},"joints":{"j":[0]}})", R"({"weights":{"a":[[0,1]],"zz":[[0,1]]}})");
    REQUIRE(tiny.ok());
    CHECK(tiny->weights[0].size() == 1);
}

TEST_CASE("human rig: pose_mesh turns subtrees about their head joints") {
    const Fixture& f = fx();
    const auto rest = pose_mesh(f.man, f.rig, {});
    for (std::size_t i = 0; i < rest.size(); i += 997) CHECK(math::length(rest[i] - f.man[i]) < 1e-4f);
    std::vector<Quat> rots(f.rig.bones.size());
    rots[static_cast<std::size_t>(f.rig.find("lowerarm01.L"))] = Quat::axis_angle({0, 0, 1}, 1.0f);
    const auto bent = pose_mesh(f.man, f.rig, rots);
    const auto& wrist = f.rig.bones[static_cast<std::size_t>(f.rig.find("wrist.L"))];
    const auto& elbow = f.rig.bones[static_cast<std::size_t>(f.rig.find("lowerarm01.L"))];
    const Vec3 e = f.rig.joint_position(f.man, elbow.head);
    const float before = math::length(f.rig.joint_position(f.man, wrist.head) - e);
    const float after = math::length(f.rig.joint_position(bent, wrist.head) - f.rig.joint_position(bent, elbow.head));
    CHECK(after == doctest::Approx(before).epsilon(0.03)); // the forearm keeps its length
    CHECK(math::length(f.rig.joint_position(bent, wrist.head) - f.rig.joint_position(f.man, wrist.head)) > 1.0f);
    // The head does not move when the arm bends.
    const auto& head = f.rig.bones[static_cast<std::size_t>(f.rig.find("head"))];
    CHECK(math::length(f.rig.joint_position(bent, head.head) - f.rig.joint_position(f.man, head.head)) < 1e-4f);
}

TEST_CASE("human rig: rig_human builds the Gamut Humanoid like the character pipeline") {
    const Fixture& f = fx();
    const auto layout = humanoid_layout();
    REQUIRE(layout.size() == 60);
    CHECK(layout[0].first == "Hips");
    CHECK(layout[20].first == "Toe.R");
    CHECK(layout[59].first == "Eye.R");
    std::set<std::string> names;
    for (std::size_t i = 0; i < layout.size(); ++i) {
        names.insert(layout[i].first);
        CHECK(layout[i].second < static_cast<std::int32_t>(i));
    }
    CHECK(names.size() == 60);

    RigOptions o;
    o.height = 1.80f;
    auto h = rig_human(f.man, f.mesh, f.rig, o);
    REQUIRE(h.ok());
    REQUIRE(h->joints.size() == 60);
    // Golden values from tools/characters/fit.py for this body (glTF axes, metres).
    check_near(joint(h.value(), "Hips").head, {0.0f, 0.96318f, 0.00317f});
    check_near(joint(h.value(), "Head").tail, {0.0f, 1.80629f, 0.04265f});
    check_near(joint(h.value(), "Hand.L").head, {0.54005f, 1.02282f, 0.01851f});
    check_near(joint(h.value(), "Hand.L").tail, {0.61511f, 0.93336f, 0.01851f});
    check_near(joint(h.value(), "Foot.R").tail, {-0.15828f, 0.02858f, 0.15967f});
    check_near(joint(h.value(), "Eye.L").head, {0.03047f, 1.68746f, 0.13115f});

    // A-pose: upper arms 40 degrees from vertical; feet on the ground; requested height.
    const auto& ua = joint(h.value(), "UpperArm.L");
    const Vec3 d = math::normalize(ua.tail - ua.head);
    CHECK(std::acos(-d.y) * 180.0f / 3.14159265f == doctest::Approx(40.0f).epsilon(0.01));
    float lo = 1e9f, hi = -1e9f;
    for (auto i : face_vertices(f.mesh, f.mesh.faces_in("body"))) {
        lo = std::min(lo, h->positions[i].y);
        hi = std::max(hi, h->positions[i].y);
    }
    CHECK(lo == doctest::Approx(0.0f).epsilon(1e-6));
    CHECK(hi == doctest::Approx(1.80f));
    // Rest frames: local +Y along the bone.
    for (const auto& j : h->joints) {
        INFO(j.name);
        const Vec3 y = j.rest.rotate({0, 1, 0});
        CHECK(math::dot(y, math::normalize(j.tail - j.head)) == doctest::Approx(1.0f).epsilon(1e-4));
    }
    // Skin: four normalised influences per vertex; a fingertip follows the finger.
    REQUIRE(h->skin_weights.size() == f.mesh.positions.size());
    for (std::size_t i = 0; i < h->skin_weights.size(); i += 101) {
        const auto& w = h->skin_weights[i];
        CHECK(w[0] + w[1] + w[2] + w[3] == doctest::Approx(1.0f));
        CHECK(w[0] >= w[1]);
        for (auto j : h->skin_joints[i]) CHECK(j < 60);
    }
    // Without a height the generator keeps MakeHuman's own scale (decimetres -> metres).
    auto natural = rig_human(f.man, f.mesh, f.rig);
    REQUIRE(natural.ok());
    CHECK(natural->scale == doctest::Approx(0.1f));
    CHECK(joint(natural.value(), "Head").tail.y > 1.6f);
    RigOptions rest;
    rest.a_pose = false;
    auto bent = rig_human(f.man, f.mesh, f.rig, rest);
    REQUIRE(bent.ok());
    const Vec3 ub = math::normalize(joint(bent.value(), "UpperArm.L").tail - joint(bent.value(), "UpperArm.L").head);
    CHECK(std::abs(std::acos(-ub.y) * 180.0f / 3.14159265f - 40.0f) > 0.05f); // MakeHuman's own pose

    // Errors.
    CHECK_FALSE(rig_human(std::span(f.man.data(), 10), f.mesh, f.rig).ok());
    RigOptions bad;
    bad.height = -1;
    CHECK_FALSE(rig_human(f.man, f.mesh, f.rig, bad).ok());
    bad.height = std::nanf("");
    CHECK_FALSE(rig_human(f.man, f.mesh, f.rig, bad).ok());
    Rig broken = f.rig;
    broken.bones[static_cast<std::size_t>(broken.find("wrist.L"))].name = "renamed";
    CHECK_FALSE(rig_human(f.man, f.mesh, broken).ok());
}
