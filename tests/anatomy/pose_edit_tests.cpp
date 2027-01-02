// SPDX-License-Identifier: Apache-2.0
// Pose edits (ADR-0772): a preset, then turns, then two-bone reaches.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
int jid(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}
} // namespace

TEST_CASE("Pose edits: a reach puts a fingertip at a point beside the head, with the elbow towards the pole (ADR-0772)") {
    const Body b = mimic::generate();
    PoseEdit e;
    e.base = "relaxed";
    e.reach.push_back({"Index3.R", "Head", {-0.078f, 0.10f, 0.065f}, {-1, -1, 0.3f}});
    float miss = 1;
    const std::optional<Pose> P = pose(b, e, &miss);
    REQUIRE(P);
    CHECK(miss < 0.002f);
    const int head = jid(b, "Head"), tip = jid(b, "Index3.R"), elbow = jid(b, "LowerArm.R"), sh = jid(b, "UpperArm.R");
    const math::Vec3 goal = P->world_position[std::size_t(head)] + math::Vec3{-0.078f, 0.10f, 0.065f};
    CHECK(math::length(P->world_position[std::size_t(tip)] - goal) < 0.003f);
    // The elbow is out to the right and below the shoulder; the left arm hangs as in "relaxed".
    CHECK(P->world_position[std::size_t(elbow)].x < P->world_position[std::size_t(sh)].x);
    CHECK(P->world_position[std::size_t(elbow)].y < P->world_position[std::size_t(sh)].y);
    const std::optional<Pose> R = pose(b, "relaxed");
    const int hl = jid(b, "Hand.L");
    CHECK(math::length(P->world_position[std::size_t(hl)] - R->world_position[std::size_t(hl)]) < 1e-4f);
    // Bone lengths are kept.
    const int la = jid(b, "Hand.R");
    CHECK(math::length(P->world_position[std::size_t(la)] - P->world_position[std::size_t(elbow)]) ==
          doctest::Approx(math::length(b.joints[std::size_t(la)].world_position - b.joints[std::size_t(elbow)].world_position)).epsilon(0.001));
    // Out of reach: the arm points at the target and reports the miss.
    PoseEdit far;
    far.reach.push_back({"Hand.L", "Hips", {2.0f, 0, 0}, {0, -1, 0}});
    float m2 = 0;
    REQUIRE(pose(b, far, &m2));
    CHECK(m2 > 1.0f);
    // Unknown presets fail; unknown joints are skipped.
    PoseEdit bad;
    bad.base = "moonwalk";
    CHECK_FALSE(pose(b, bad));
    PoseEdit skip;
    skip.turns.push_back({"Tail", {1, 0, 0}, 30});
    CHECK(pose(b, skip));
}

TEST_CASE("Pose edits: turns add to the preset and the look text round-trips them (ADR-0772)") {
    const Body b = mimic::generate();
    PoseEdit e;
    e.base = "relaxed";
    e.turns.push_back({"Head", {0, 0, 1}, 10});
    const std::optional<Pose> P = pose(b, e), R = pose(b, "relaxed");
    REQUIRE(P);
    const int eye = jid(b, "Eye.L"), arm = jid(b, "Hand.R");
    CHECK(P->world_position[std::size_t(eye)].x < R->world_position[std::size_t(eye)].x); // the head tilts to the right
    CHECK(math::length(P->world_position[std::size_t(arm)] - R->world_position[std::size_t(arm)]) < 1e-4f);

    mimic::Look l;
    l.pose = e;
    l.pose.turns.push_back({"Chest", {0.6f, 0.8f, 0}, -5});
    l.pose.reach.push_back({"Index3.R", "Head", {-0.078f, 0.1f, 0.065f}, {-1, -1, 0.3f}});
    const std::string text = mimic::write_look(l);
    CHECK(text.find("pose relaxed\n") != std::string::npos);
    CHECK(text.find("pose.turn Head z 10\n") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.pose == l.pose);
    CHECK(mimic::parse_text("model mimic\n" + text).warnings.empty());
    CHECK_FALSE(mimic::parse_look("pose.turn Head q 5\n").warnings.empty());
    CHECK_FALSE(mimic::parse_look("pose moonwalk\n").warnings.empty());
}

TEST_CASE("Pose edits: add_turns turns the head on a fitted pose like a preset turn does (ADR-2634)") {
    const Body b = mimic::generate();
    const std::optional<Pose> base = pose(b, "a_pose");
    REQUIRE(base);
    const int neck = jid(b, "Neck"), head = jid(b, "Head"), eye = jid(b, "Eye.L"), hips = jid(b, "Hips");
    REQUIRE(neck >= 0);
    REQUIRE(eye >= 0);
    // No turns, or turns of unknown joints, change nothing.
    Pose same = *base;
    const JointTurn none[] = {{-1, math::Quat::axis_angle({0, 1, 0}, 1.0f)}, {9999, math::Quat::axis_angle({0, 1, 0}, 1.0f)}};
    add_turns(b, same, none);
    for (std::size_t j = 0; j < b.joints.size(); ++j) CHECK(math::length(same.world_position[j] - base->world_position[j]) < 1e-6f);
    // A 30 degree head turn to the character's left (+Y) swings the eyes towards +X, keeps bone lengths
    // and leaves the hips and neck where they were.
    Pose turned = *base;
    const JointTurn yaw[] = {{head, math::Quat::axis_angle({0, 1, 0}, math::radians(30.0f))}};
    add_turns(b, turned, yaw);
    CHECK(math::length(turned.world_position[std::size_t(hips)] - base->world_position[std::size_t(hips)]) < 1e-6f);
    CHECK(math::length(turned.world_position[std::size_t(neck)] - base->world_position[std::size_t(neck)]) < 1e-6f);
    const math::Vec3 h = base->world_position[std::size_t(head)];
    const math::Vec3 e0 = base->world_position[std::size_t(eye)] - h, e1 = turned.world_position[std::size_t(eye)] - h;
    CHECK(math::length(e1) == doctest::Approx(math::length(e0)).epsilon(1e-4));
    CHECK(e1.x > e0.x + 0.01f);
    const float a0 = std::atan2(e0.x, e0.z), a1 = std::atan2(e1.x, e1.z);
    CHECK((a1 - a0) * 180.0f / math::kPi == doctest::Approx(30.0f).epsilon(0.01));
    // In the A pose (rest-like orientations) it matches the same turn given to pose() as an edit.
    PoseEdit edit;
    edit.base = "a_pose";
    edit.turns.push_back({"Head", {0, 1, 0}, 30});
    const std::optional<Pose> ref = pose(b, edit);
    REQUIRE(ref);
    CHECK(math::length(ref->world_position[std::size_t(eye)] - ref->world_position[std::size_t(head)] - e1) < 1e-3f);
}
