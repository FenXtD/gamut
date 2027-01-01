// SPDX-License-Identifier: Apache-2.0
// Sync markers in blend spaces (ADR-1456): parsing and round-trip, clips lined up by shared
// markers instead of normalized phase, segment timing, events, root motion and the fallback to
// phase sync when the markers do not match.
#include "gamut/animation/animation.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <cmath>
#include <map>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using scene::Entity;
using scene::Scene;

namespace {

bool near(float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; }

// Node `node` moves along x from 0 to 1 (z from 0 to `travel` when `travel` is set) over the
// clip, so its x in the pose is the clip's phase.
Clip phase_clip(std::string name, float duration, std::uint32_t node, std::vector<ClipMarker> markers, float travel = 0.0f) {
    Clip c{.name = std::move(name), .duration = duration};
    Channel ch{.node = node, .path = Path::Translation, .interpolation = Interpolation::Linear, .times = {0, duration}};
    ch.values = {0, 0, 0, 1, 0, travel};
    c.channels.push_back(std::move(ch));
    c.markers = std::move(markers);
    return c;
}

std::string controller(bool sync, const char* extra = "") {
    return std::string(R"({
  "version": 1,
  "parameters": [ { "name": "speed", "type": "float", "default": 0.5 } ],
  "default_state": "Move",
  "root_node": "Hips",
  "states": [
    { "name": "Move", )") + (sync ? R"("sync_markers": true, )" : "") + extra + R"("blend1d": { "parameter": "speed",
        "points": [ { "clip": "Walk", "at": 0 }, { "clip": "Run", "at": 1 } ] } }
  ]
})";
}

// Walk (1 s) moves Hips and plants foot_l at 0.0 and foot_r at 0.5; Run (0.6 s) moves Spine
// and plants foot_l at phase 0.3 and foot_r at phase 0.7. With weights 0.5/0.5 the pose holds
// Hips.x = 0.5 * walk phase and Spine.x = 0.5 * run phase.
struct SyncRig {
    Scene scene;
    Entity root, hips, spine;
    Uuid model = Uuid::generate();
    std::string doc;
    AnimationSystem system{AnimationSettings{.controllers = [this](std::string_view) -> Result<std::string> { return doc; }}};
    explicit SyncRig(std::string d, std::vector<ClipMarker> run_markers = {{"foot_l", 0.18f}, {"foot_r", 0.42f}})
        : doc(std::move(d)) {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Hips", .parent = -1});
        set->nodes.push_back({.name = "Spine", .parent = 0});
        set->clips.push_back(phase_clip("Walk", 1.0f, 0, {{"foot_l", 0.0f}, {"foot_r", 0.5f}}));
        set->clips.push_back(phase_clip("Run", 0.6f, 1, std::move(run_markers)));
        system.add_set(model, set);
        root = scene.create("Character");
        hips = scene.create("Hips", root);
        spine = scene.create("Spine", hips);
        auto& a = scene.world().add<AnimatorComponent>(root);
        a.model = model;
        a.controller = "c.vanim";
        a.crossfade = 0;
    }
    float walk_phase() { return scene.world().get<scene::Transform>(hips)->position.x / 0.5f; }
    float run_phase() { return scene.world().get<scene::Transform>(spine)->position.x / 0.5f; }
    std::vector<AnimationEvent> step(float dt) {
        system.update(scene, dt);
        return system.events(scene, root);
    }
};

// Where Run should be when Walk is at `pw`: foot_l 0 -> 0.3, foot_r 0.5 -> 0.7, linear between.
float expected_run(float pw) {
    const float r = pw < 0.5f ? 0.3f + pw / 0.5f * 0.4f : 0.7f + (pw - 0.5f) / 0.5f * 0.6f;
    return r - std::floor(r);
}

float wrap_dist(float a, float b) {
    const float d = std::abs(a - b);
    return std::min(d, 1.0f - d);
}

} // namespace

TEST_CASE("sync markers: parse, validate and round-trip") {
    auto c = Controller::parse(controller(true));
    REQUIRE(c);
    CHECK((*c)->states[0].sync_markers);
    auto again = Controller::from_json((*c)->to_json());
    REQUIRE(again);
    CHECK((*again)->states == (*c)->states);
    CHECK(json::stringify((*c)->to_json()).find("sync_markers") != std::string::npos);
    auto off = Controller::parse(controller(false));
    REQUIRE(off);
    CHECK_FALSE((*off)->states[0].sync_markers);
    CHECK(json::stringify((*off)->to_json()).find("sync_markers") == std::string::npos);

    auto not_bool = Controller::parse(R"({"states": [{"name": "A", "sync_markers": 1, "blend1d": {"parameter": "s",
        "points": [{"clip": "x", "at": 0}]}}], "parameters": [{"name": "s", "type": "float"}]})");
    REQUIRE_FALSE(not_bool);
    CHECK(not_bool.error().message.find("sync_markers") != std::string::npos);
    // Single-clip states take the flag too: their cross-fades line up (ADR-1462).
    auto single = Controller::parse(R"({"states": [{"name": "A", "clip": "x", "sync_markers": true}]})");
    REQUIRE(single);
    CHECK((*single)->states[0].sync_markers);
    CHECK(json::stringify((*single)->to_json()).find("sync_markers") != std::string::npos);
}

TEST_CASE("sync markers: blended clips plant the same foot together") {
    SyncRig rig(controller(true));
    rig.system.update(rig.scene, 0.0f);
    CHECK(near(rig.walk_phase(), 0.0f));
    CHECK(near(rig.run_phase(), 0.3f)); // Run starts on its own foot_l
    float worst = 0;
    for (int f = 0; f < 150; ++f) {
        rig.system.update(rig.scene, 1.0f / 60.0f);
        worst = std::max(worst, wrap_dist(rig.run_phase(), expected_run(rig.walk_phase())));
    }
    CHECK(worst < 2e-3f);

    SUBCASE("phase sync, for contrast, keeps both clips at the same normalized time") {
        SyncRig plain(controller(false));
        plain.system.update(plain.scene, 0.0f);
        plain.system.update(plain.scene, 0.2f);
        CHECK(near(plain.run_phase(), plain.walk_phase()));
        CHECK(wrap_dist(plain.run_phase(), expected_run(plain.walk_phase())) > 0.1f);
    }
}

TEST_CASE("sync markers: each segment lasts the weighted time between its markers") {
    // Segment foot_l -> foot_r: 0.5 * 0.5 s (Walk) + 0.5 * 0.4 * 0.6 s (Run) = 0.37 s; the other
    // 0.43 s, so the whole cycle keeps the phase-synced 0.8 s.
    SyncRig rig(controller(true));
    rig.system.update(rig.scene, 0.0f);
    rig.system.update(rig.scene, 0.37f);
    CHECK(near(rig.walk_phase(), 0.5f));
    CHECK(near(rig.run_phase(), 0.7f));
    rig.system.update(rig.scene, 0.43f);
    CHECK(wrap_dist(rig.walk_phase(), 0.0f) < 1e-3f);
    CHECK(near(rig.run_phase(), 0.3f));
    // A long step crosses whole cycles and keeps the alignment.
    rig.system.update(rig.scene, 0.8f * 3 + 0.37f);
    CHECK(near(rig.walk_phase(), 0.5f));
    CHECK(near(rig.run_phase(), 0.7f));
    // Backward playback walks the segments in reverse.
    rig.scene.world().get<AnimatorComponent>(rig.root)->speed = -1.0f;
    rig.system.update(rig.scene, 0.37f);
    CHECK(wrap_dist(rig.walk_phase(), 0.0f) < 1e-3f);
    CHECK(near(rig.run_phase(), 0.3f));
    rig.system.update(rig.scene, 0.215f); // half of the 0.43 s segment, backward
    CHECK(near(rig.walk_phase(), 0.75f));
    CHECK(wrap_dist(rig.run_phase(), 0.0f) < 2e-3f);
}

TEST_CASE("sync markers: footfalls fire once per cycle while the weights move") {
    SyncRig rig(controller(true));
    int left = 0, right = 0;
    for (int f = 0; f < 120; ++f) {
        // Sweep the blend from Walk to Run and back over the two seconds.
        const float x = 0.5f + 0.45f * std::sin(static_cast<float>(f) * 0.05f);
        REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "speed", x));
        for (const AnimationEvent& e : rig.step(1.0f / 60.0f)) {
            if (e.name == "foot_l") ++left;
            if (e.name == "foot_r") ++right;
        }
    }
    // Cycles last 0.5 * (1 s + 0.6 s) +- the sweep, about 2.5 cycles in 2 s: never a double step.
    CHECK(left >= 2);
    CHECK(left <= 4);
    CHECK(std::abs(left - right) <= 1);
}

TEST_CASE("sync markers: root motion stays continuous") {
    auto set = std::make_shared<AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1});
    set->nodes.push_back({.name = "Spine", .parent = 0});
    set->clips.push_back(phase_clip("Walk", 1.0f, 0, {{"foot_l", 0.0f}, {"foot_r", 0.5f}}, 1.0f));
    set->clips.push_back(phase_clip("Run", 0.6f, 0, {{"foot_l", 0.18f}, {"foot_r", 0.42f}}, 2.0f));
    Scene scene;
    const std::string doc = controller(true, R"("root_motion": true, )");
    AnimationSystem system{AnimationSettings{.controllers = [&](std::string_view) -> Result<std::string> { return doc; }}};
    const Uuid model = Uuid::generate();
    system.add_set(model, set);
    const Entity root = scene.create("Character");
    scene.create("Hips", root);
    auto& a = scene.world().add<AnimatorComponent>(root);
    a.model = model;
    a.controller = "c.vanim";
    a.crossfade = 0;
    system.update(scene, 0.0f);
    float last = scene.world().get<scene::Transform>(root)->position.z, biggest = 0;
    for (int f = 0; f < 96; ++f) { // 1.6 s = two sync cycles
        system.update(scene, 1.0f / 60.0f);
        const float z = scene.world().get<scene::Transform>(root)->position.z;
        CHECK(z > last); // never steps back at a segment or loop boundary
        biggest = std::max(biggest, z - last);
        last = z;
    }
    // Each sync cycle carries each clip through exactly one of its cycles: 0.5 * 1 m + 0.5 * 2 m.
    CHECK(near(last, 3.0f, 2e-3f));
    CHECK(biggest < 0.1f);
}

TEST_CASE("sync markers: mismatched markers fall back to phase sync") {
    SUBCASE("markers only some clips have are left out of the sync") {
        SyncRig rig(controller(true), {{"foot_l", 0.06f}, {"hand", 0.09f}, {"foot_r", 0.3f}});
        // Walk has no "hand", so foot_l and foot_r alone line the clips up.
        rig.system.update(rig.scene, 0.0f);
        CHECK(near(rig.run_phase(), 0.1f));
    }
    SUBCASE("no shared marker") {
        SyncRig rig(controller(true), {{"step", 0.1f}});
        rig.system.update(rig.scene, 0.0f);
        rig.system.update(rig.scene, 0.2f);
        CHECK(near(rig.run_phase(), rig.walk_phase()));
    }
    SUBCASE("two shared markers at the same time") {
        SyncRig rig(controller(true), {{"foot_l", 0.3f}, {"foot_r", 0.3f}});
        rig.system.update(rig.scene, 0.0f);
        rig.system.update(rig.scene, 0.2f);
        CHECK(near(rig.run_phase(), rig.walk_phase()));
    }
}

// ---- cross-fades between synced states (ADR-1462) ----

namespace {

// Two single-clip states: Walk (1 s, foot_l 0.0, foot_r 0.5) moves Hips, Run (0.6 s, foot_l at
// phase 0.3, foot_r at 0.7) moves Spine, and node Weight sits at x = 0 in Walk and 1 in Run, so its x is the
// cross-fade weight. "fast" switches Walk -> Run over `fade` seconds; "slow" goes back.
std::string fade_controller(bool sync, float fade, float offset = 0.0f) {
    const std::string flag = sync ? R"("sync_markers": true, )" : "";
    return R"({
  "version": 1,
  "parameters": [ { "name": "fast", "type": "bool" } ],
  "default_state": "Walk",
  "states": [
    { "name": "Walk", )" + flag + R"("clip": "Walk" },
    { "name": "Run", )" + flag + R"("clip": "Run" }
  ],
  "transitions": [
    { "from": "Walk", "to": "Run", "duration": )" + std::to_string(fade) + R"(, "offset": )" + std::to_string(offset) +
           R"(, "conditions": [ { "parameter": "fast", "op": "true" } ] },
    { "from": "Run", "to": "Walk", "duration": )" + std::to_string(fade) + R"(, "conditions": [ { "parameter": "fast", "op": "false" } ] }
  ]
})";
}

Clip weight_clip(std::string name, float duration, std::uint32_t node, std::vector<ClipMarker> markers, float weight) {
    Clip c = phase_clip(std::move(name), duration, node, std::move(markers));
    Channel w{.node = 2, .path = Path::Translation, .interpolation = Interpolation::Linear, .times = {0, duration}};
    w.values = {weight, 0, 0, weight, 0, 0};
    c.channels.push_back(std::move(w));
    return c;
}

struct FadeRig {
    Scene scene;
    Entity root, hips, spine, weight;
    Uuid model = Uuid::generate();
    std::string doc;
    AnimationSystem system{AnimationSettings{.controllers = [this](std::string_view) -> Result<std::string> { return doc; }}};
    explicit FadeRig(std::string d) : doc(std::move(d)) {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Hips", .parent = -1});
        set->nodes.push_back({.name = "Spine", .parent = 0});
        set->nodes.push_back({.name = "Weight", .parent = 0});
        set->clips.push_back(weight_clip("Walk", 1.0f, 0, {{"foot_l", 0.0f}, {"foot_r", 0.5f}}, 0.0f));
        set->clips.push_back(weight_clip("Run", 0.6f, 1, {{"foot_l", 0.18f}, {"foot_r", 0.42f}}, 1.0f)); // phases 0.3, 0.7
        system.add_set(model, set);
        root = scene.create("Character");
        hips = scene.create("Hips", root);
        spine = scene.create("Spine", hips);
        weight = scene.create("Weight", hips);
        auto& a = scene.world().add<AnimatorComponent>(root);
        a.model = model;
        a.controller = "c.vanim";
        a.crossfade = 0;
    }
    float x(Entity e) { return scene.world().get<scene::Transform>(e)->position.x; }
    float fade() { return x(weight); }
    // Phases of both clips, recovered from the blended pose (valid while the weight is inside 0..1).
    float walk_phase() { return x(hips) / (1.0f - fade()); }
    float run_phase() { return x(spine) / fade(); }
    void fast(bool on) { REQUIRE(system.set_parameter(scene, root, "fast", on ? 1.0f : 0.0f)); }
};

} // namespace

TEST_CASE("sync markers: a cross-fade between synced states keeps the feet together (ADR-1462)") {
    FadeRig rig(fade_controller(true, 0.5f));
    rig.system.update(rig.scene, 0.0f);
    for (int f = 0; f < 21; ++f) rig.system.update(rig.scene, 1.0f / 60.0f); // Walk at 0.35
    const float walk_before = rig.x(rig.hips);
    CHECK(near(walk_before, 0.35f, 2e-3f));
    rig.fast(true);
    float worst = 0;
    int samples = 0;
    for (int f = 0; f < 40; ++f) {
        rig.system.update(rig.scene, 1.0f / 60.0f);
        const float w = rig.fade();
        if (w < 0.05f || w > 0.95f) continue;
        ++samples;
        worst = std::max(worst, wrap_dist(rig.run_phase(), expected_run(rig.walk_phase())));
    }
    CHECK(samples > 20);
    CHECK(worst < 3e-3f); // Run entered between foot_l and foot_r where Walk was, and Walk followed it
    // After the fade Run plays at its own speed from where it entered.
    for (int f = 0; f < 10; ++f) rig.system.update(rig.scene, 1.0f / 60.0f);
    CHECK(near(rig.fade(), 1.0f));

    SUBCASE("back to Walk lines up the same way") {
        rig.fast(false);
        float back = 0;
        for (int f = 0; f < 30; ++f) {
            rig.system.update(rig.scene, 1.0f / 60.0f);
            const float w = rig.fade();
            if (w < 0.05f || w > 0.95f) continue;
            back = std::max(back, wrap_dist(rig.run_phase(), expected_run(rig.walk_phase())));
        }
        CHECK(back < 3e-3f);
    }
}

TEST_CASE("sync markers: without the flag, or with a transition offset, cross-fades start where they are told (ADR-1462)") {
    {
        FadeRig plain(fade_controller(false, 0.5f));
        plain.system.update(plain.scene, 0.0f);
        for (int f = 0; f < 21; ++f) plain.system.update(plain.scene, 1.0f / 60.0f);
        plain.fast(true);
        plain.system.update(plain.scene, 1.0f / 60.0f);
        plain.system.update(plain.scene, 1.0f / 60.0f);
        // Run started at 0 and moved one frame (1/36 of its cycle).
        CHECK(near(plain.run_phase(), 1.0f / 36.0f, 2e-3f));
    }
    {
        FadeRig offset(fade_controller(true, 0.5f, 0.25f));
        offset.system.update(offset.scene, 0.0f);
        for (int f = 0; f < 21; ++f) offset.system.update(offset.scene, 1.0f / 60.0f);
        offset.fast(true);
        offset.system.update(offset.scene, 1.0f / 60.0f);
        offset.system.update(offset.scene, 1.0f / 60.0f);
        CHECK(near(offset.run_phase(), 0.25f + 1.0f / 36.0f, 2e-3f));
    }
}

TEST_CASE("sync markers: a one-shot blend plays once through its markers and holds the last frame (ADR-1466)") {
    // Walk's foot_l sits on its first frame, so only foot_r steers: Walk 0 -> 0.5 -> 1 runs with
    // Run 0 -> 0.7 -> 1. The pass lasts 0.5 * (0.5 + 0.42) + 0.5 * (0.5 + 0.18) = 0.8 s.
    SyncRig rig(controller(true, R"("loop": false, )"));
    rig.system.update(rig.scene, 0.0f);
    const auto expected_run = [](float walk) { return walk < 0.5f ? walk / 0.5f * 0.7f : 0.7f + (walk - 0.5f) / 0.5f * 0.3f; };
    float worst = 0, elapsed = 0, ended_at = -1;
    for (int f = 0; f < 120; ++f) {
        (void)rig.step(0.01f);
        elapsed += 0.01f;
        const float w = rig.walk_phase(), run = rig.run_phase();
        worst = std::max(worst, std::abs(run - expected_run(w)));
        if (ended_at < 0 && w >= 1.0f - 1e-4f) ended_at = elapsed;
    }
    MESSAGE("worst " << worst << ", pass ended at " << ended_at << " s");
    CHECK(worst < 2e-3f);
    CHECK(near(ended_at, 0.8f, 0.015f));
    CHECK(near(rig.walk_phase(), 1.0f)); // both clips hold their last frame, not their first
    CHECK(near(rig.run_phase(), 1.0f));

    SUBCASE("without sync markers the one-shot blends by phase") {
        SyncRig plain(controller(false, R"("loop": false, )"));
        plain.system.update(plain.scene, 0.0f);
        for (int f = 0; f < 30; ++f) (void)plain.step(0.01f);
        CHECK(near(plain.run_phase(), plain.walk_phase(), 2e-3f));
    }
}
