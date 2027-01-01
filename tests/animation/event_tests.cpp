// SPDX-License-Identifier: Apache-2.0
// Clip markers and animation events (ADR-0321): marker validation, controller "markers", events
// from plain clips, controller states, blend spaces, cross-fades, one-shots, layers and LOD.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/gameplay/sim_lod.hpp"

#include <doctest.h>

#include <map>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using scene::Entity;
using scene::Scene;

namespace {

Clip moving_clip(std::string name, float duration, std::vector<ClipMarker> markers = {}) {
    Clip c{.name = std::move(name), .duration = duration};
    Channel ch{.node = 0, .path = Path::Translation, .interpolation = Interpolation::Linear, .times = {0, duration}};
    ch.values = {0, 0, 0, 1, 0, 0};
    c.channels.push_back(std::move(ch));
    c.markers = std::move(markers);
    return c;
}

std::shared_ptr<AnimationSet> make_set() {
    auto set = std::make_shared<AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1});
    set->nodes.push_back({.name = "Spine", .parent = 0});
    set->clips.push_back(moving_clip("Walk", 1.0f, {{"foot_l", 0.0f}, {"foot_r", 0.5f}}));
    set->clips.push_back(moving_clip("Run", 0.5f));
    set->clips.push_back(moving_clip("Jump", 0.5f, {{"takeoff", 0.0f}, {"land", 0.5f}}));
    set->clips.push_back(moving_clip("Wave", 1.0f));
    return set;
}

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
    explicit Rig(const char* controller = nullptr, std::string clip = "Walk") {
        system.add_set(model, make_set());
        root = scene.create("Character");
        hips = scene.create("Hips", root);
        scene.create("Spine", hips);
        auto& a = scene.world().add<AnimatorComponent>(root);
        a.model = model;
        a.clip = std::move(clip);
        a.crossfade = 0;
        if (controller) {
            files["c.vanim"] = controller;
            a.controller = "c.vanim";
        }
    }
    AnimatorComponent& animator() { return *scene.world().get<AnimatorComponent>(root); }
    std::vector<AnimationEvent> step(float dt) {
        system.update(scene, dt);
        return system.events(scene, root);
    }
    // Names fired per frame over `frames` updates of `dt`.
    std::vector<std::vector<std::string>> run(int frames, float dt) {
        std::vector<std::vector<std::string>> out;
        for (int f = 0; f < frames; ++f) {
            std::vector<std::string> names;
            for (const AnimationEvent& e : step(dt)) names.push_back(e.name);
            out.push_back(std::move(names));
        }
        return out;
    }
};

using Frames = std::vector<std::vector<std::string>>;

} // namespace

TEST_CASE("clip markers: validate checks names and times") {
    Clip c = moving_clip("Walk", 1.0f, {{"foot_l", 0.0f}, {"foot_r", 1.0f}});
    CHECK(validate(c, 1).ok());
    c.markers.push_back({"", 0.5f});
    CHECK_FALSE(validate(c, 1).ok());
    c.markers.back() = {"late", 1.5f};
    CHECK_FALSE(validate(c, 1).ok());
    c.markers.back() = {"nan", NAN};
    CHECK_FALSE(validate(c, 1).ok());
    c.markers.back() = {"early", -0.1f};
    CHECK_FALSE(validate(c, 1).ok());
}

TEST_CASE("clip markers: controllers parse, validate and round-trip markers") {
    constexpr const char* doc = R"({ "version": 1, "states": [ { "name": "Walk", "clip": "Walk" } ],
        "markers": [ { "clip": "Walk", "name": "foot_l", "at": 0.25 }, { "clip": "Run", "name": "foot_r", "time": 0.3 } ] })";
    auto c = Controller::parse(doc);
    REQUIRE(c);
    REQUIRE((*c)->markers.size() == 2);
    CHECK((*c)->markers[0] == ControllerMarker{.clip = "Walk", .name = "foot_l", .at = 0.25f});
    CHECK((*c)->markers[1] == ControllerMarker{.clip = "Run", .name = "foot_r", .time = 0.3f});
    auto again = Controller::from_json((*c)->to_json());
    REQUIRE(again);
    CHECK((*again)->markers == (*c)->markers);

    auto bad = [](const char* markers) {
        const std::string text = std::string(R"({ "states": [ { "name": "Walk", "clip": "Walk" } ], "markers": )") + markers + "}";
        return !Controller::parse(text).ok();
    };
    CHECK(bad(R"([ { "clip": "Walk", "name": "x" } ])"));                         // neither at nor time
    CHECK(bad(R"([ { "clip": "Walk", "name": "x", "at": 0.1, "time": 0.1 } ])")); // both
    CHECK(bad(R"([ { "clip": "Walk", "name": "x", "at": 1.5 } ])"));
    CHECK(bad(R"([ { "clip": "Walk", "name": "x", "time": -1 } ])"));
    CHECK(bad(R"([ { "name": "x", "at": 0 } ])"));
    CHECK(bad(R"([ { "clip": "Walk", "at": 0 } ])"));
    CHECK(bad(R"({ "Walk": [] })"));
    // Layers share the controller's markers.
    CHECK_FALSE(Controller::parse(R"({ "states": [ { "name": "A", "clip": "Walk" } ],
        "layers": [ { "name": "L", "states": [ { "name": "B", "clip": "Wave" } ],
                      "markers": [ { "clip": "Wave", "name": "x", "at": 0 } ] } ] })")
                     .ok());
}

TEST_CASE("animation events: a looping clip fires each marker once per pass") {
    Rig rig;
    // dt 1/8: exact in binary, so the marker at 0.5 s falls exactly on a frame end.
    const Frames f = rig.run(17, 0.125f);
    CHECK(f[0] == std::vector<std::string>{"foot_l"}); // a marker at the start fires when the clip starts
    for (int i : {1, 2, 4, 5, 6, 9, 10, 12, 13, 14}) CHECK(f[static_cast<std::size_t>(i)].empty());
    CHECK(f[3] == std::vector<std::string>{"foot_r"});   // time 0.375 -> 0.5
    CHECK(f[7] == std::vector<std::string>{"foot_l"});   // 0.875 -> 1.0 (the wrap)
    CHECK(f[11] == std::vector<std::string>{"foot_r"});
    CHECK(f[15] == std::vector<std::string>{"foot_l"});
    const std::vector<AnimationEvent> ev = rig.step(0.5f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "foot_r");
    CHECK(ev[0].clip == "Walk");
    CHECK(ev[0].state.empty());
    CHECK(ev[0].layer.empty());
    CHECK(ev[0].weight == doctest::Approx(1.0f));
    CHECK(ev[0].time == doctest::Approx(0.5f));
    CHECK(rig.system.stats().events == 1);
}

TEST_CASE("animation events: long steps, pauses, reverse playback and restarts") {
    Rig rig;
    (void)rig.step(0.01f); // foot_l at the start
    // 3.4 s in one step passes every marker several times: each fires once.
    std::vector<AnimationEvent> ev = rig.step(3.4f);
    CHECK(ev.size() == 2);
    // Paused: nothing fires, and the last update's events are gone.
    rig.animator().playing = false;
    CHECK(rig.step(0.25f).empty());
    // Backwards: from 0.41 s down past the 0.0 marker.
    rig.animator().playing = true;
    rig.animator().speed = -1.0f;
    ev = rig.step(0.5f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "foot_l");
    // Restarting the clip fires its start marker again.
    rig.animator().speed = 1.0f;
    REQUIRE(rig.system.play(rig.scene, rig.root, "Walk", 0.0f, true));
    ev = rig.step(0.01f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "foot_l");
}

TEST_CASE("animation events: a one-shot fires its end marker once and holds") {
    Rig rig(nullptr, "Jump");
    rig.animator().loop = false;
    const Frames f = rig.run(8, 0.125f);
    CHECK(f[0] == std::vector<std::string>{"takeoff"});
    CHECK(f[3] == std::vector<std::string>{"land"});
    for (int i : {1, 2, 4, 5, 6, 7}) CHECK(f[static_cast<std::size_t>(i)].empty());
    CHECK(rig.system.status(rig.scene, rig.root).finished);
}

TEST_CASE("animation events: a cross-fade fires both clips' markers at their weights") {
    Rig rig;
    (void)rig.step(0.125f); // foot_l
    rig.animator().crossfade = 1.0f;
    rig.animator().clip = "Jump";
    // The fade starts this frame: Jump's start marker fires at the weight it has in the pose.
    std::vector<AnimationEvent> ev = rig.step(0.25f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "takeoff");
    CHECK(ev[0].weight == doctest::Approx(0.25f));
    // Jump (looping here) reaches its end, which is also the start of its next cycle, and Walk keeps
    // playing underneath and passes 0.5 s (0.375 -> 0.625), both at weight 0.5.
    ev = rig.step(0.25f);
    REQUIRE(ev.size() == 3);
    std::map<std::string, AnimationEvent> by_name;
    for (const AnimationEvent& e : ev) by_name[e.name] = e;
    CHECK(by_name["land"].weight == doctest::Approx(0.5f));
    CHECK(by_name["takeoff"].weight == doctest::Approx(0.5f));
    CHECK(by_name["foot_r"].clip == "Walk");
    CHECK(by_name["foot_r"].weight == doctest::Approx(0.5f));
}

namespace {
constexpr const char* kController = R"({
  "version": 1,
  "parameters": [ { "name": "speed", "type": "float" }, { "name": "jump", "type": "trigger" },
                  { "name": "wave", "type": "bool" } ],
  "default_state": "Move",
  "states": [
    { "name": "Move", "blend1d": { "parameter": "speed", "points": [ { "clip": "Walk", "at": 0 }, { "clip": "Run", "at": 1 } ] } },
    { "name": "Jump", "clip": "Jump", "loop": false }
  ],
  "transitions": [
    { "from": "Move", "to": "Jump", "duration": 0, "conditions": [ { "parameter": "jump" } ] },
    { "from": "Jump", "to": "Move", "duration": 0.25, "exit_time": 1 }
  ],
  "markers": [ { "clip": "Run", "name": "foot_l", "at": 0.1 }, { "clip": "Run", "name": "foot_r", "at": 0.6 },
               { "clip": "Wave", "name": "wave_peak", "time": 0.5 } ],
  "layers": [ { "name": "Arms", "mask": [ "Spine" ], "default_state": "None",
                "states": [ { "name": "None" }, { "name": "Wave", "clip": "Wave" } ],
                "transitions": [ { "from": "None", "to": "Wave", "duration": 0, "conditions": [ { "parameter": "wave", "op": "true" } ] } ] } ]
})";
} // namespace

TEST_CASE("animation events: controller states fire the leading clip's markers") {
    Rig rig(kController);
    // Walk leads (speed 0.25): its markers fire, at the state's weight, named by state.
    REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "speed", 0.25f));
    std::vector<AnimationEvent> ev = rig.step(0.01f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "foot_l");
    CHECK(ev[0].clip == "Walk");
    CHECK(ev[0].state == "Move");
    CHECK(ev[0].weight == doctest::Approx(1.0f));
    // Run leads (speed 0.75): the controller's markers on Run fire instead; one cycle passes each once.
    REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "speed", 0.75f));
    std::map<std::string, int> count;
    for (int f = 0; f < 100; ++f)
        for (const AnimationEvent& e : rig.step(0.01f)) {
            CHECK(e.clip == "Run");
            ++count[e.name];
        }
    // Cycle: 0.25 * 1 s + 0.75 * 0.5 s = 0.625 s, so one second runs from phase 0.011 to 1.611 and
    // passes 0.1, 0.6, 1.1 and 1.6.
    CHECK(count["foot_l"] == 2);
    CHECK(count["foot_r"] == 2);

    // A triggered one-shot fires its start marker on entry and its end marker once.
    REQUIRE(rig.system.set_trigger(rig.scene, rig.root, "jump"));
    ev = rig.step(0.01f);
    bool takeoff = false;
    for (const AnimationEvent& e : ev) takeoff = takeoff || (e.name == "takeoff" && e.state == "Jump" && e.weight == 1.0f);
    CHECK(takeoff);
    int lands = 0;
    for (int f = 0; f < 60; ++f)
        for (const AnimationEvent& e : rig.step(0.01f)) lands += e.name == "land";
    CHECK(lands == 1);
    CHECK(rig.system.status(rig.scene, rig.root).state == "Move");
}

TEST_CASE("animation events: layer markers carry the layer name and weight") {
    Rig rig(kController);
    REQUIRE(rig.system.set_layer_weight(rig.scene, rig.root, "Arms", 0.5f));
    REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "wave", 1.0f));
    std::vector<AnimationEvent> wave;
    for (int f = 0; f < 120; ++f)
        for (const AnimationEvent& e : rig.step(1.0f / 60.0f))
            if (e.name == "wave_peak") wave.push_back(e);
    REQUIRE(wave.size() == 2); // 2 s of a 1 s loop
    CHECK(wave[0].layer == "Arms");
    CHECK(wave[0].state == "Wave");
    CHECK(wave[0].weight == doctest::Approx(0.5f));
}

TEST_CASE("animation events: simulation LOD drops stale events and catches up when due") {
    Rig rig;
    (void)rig.step(0.125f);
    auto& lod = rig.scene.world().add<gameplay::SimulationLodComponent>(rig.root);
    lod.due = false;
    CHECK(rig.step(0.5f).empty());
    auto& l2 = *rig.scene.world().get<gameplay::SimulationLodComponent>(rig.root);
    l2.due = true;
    l2.due_dt = 0.5f; // the skipped time is simulated now: 0.125 -> 0.625 passes foot_r
    const std::vector<AnimationEvent> ev = rig.step(0.5f);
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].name == "foot_r");
}

TEST_CASE("clip markers: retargeting keeps a clip's markers") {
    auto src = make_set();
    auto dst = make_set();
    dst->clips.clear();
    auto merged = retarget_set(*src, *dst);
    REQUIRE(merged);
    const std::int32_t walk = merged->find_clip("Walk");
    REQUIRE(walk >= 0);
    CHECK(merged->clips[static_cast<std::size_t>(walk)].markers == src->clips[0].markers);
}

TEST_CASE("animation events: a blend state can report every clip's markers, or none") {
    auto with_events = [](const char* mode) {
        std::string doc = kController;
        const std::string move = R"("name": "Move", )";
        doc.insert(doc.find(move) + move.size(), std::string(R"("events": ")") + mode + "\", ");
        return doc;
    };
    {
        const std::string doc = with_events("all");
        auto c = Controller::parse(doc);
        REQUIRE(c);
        CHECK((*c)->states[0].events == MarkerEvents::All);
        auto again = Controller::from_json((*c)->to_json());
        REQUIRE(again);
        CHECK((*again)->states[0].events == MarkerEvents::All);
        CHECK((*again)->states[1].events == MarkerEvents::Leading);
        CHECK_FALSE(Controller::parse(with_events("loudest")).ok());
    }
    {
        const std::string doc = with_events("all");
        Rig rig(doc.c_str());
        // Walk 0.75, Run 0.25: both clips speak, each at its own weight and its own phases.
        REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "speed", 0.25f));
        std::map<std::string, int> count;
        std::map<std::string, float> weight;
        for (int f = 0; f < 100; ++f)
            for (const AnimationEvent& e : rig.step(0.01f)) {
                ++count[e.clip + "/" + e.name];
                weight[e.clip] = e.weight;
                CHECK(e.state == "Move");
            }
        // Cycle 0.75 * 1 s + 0.25 * 0.5 s = 0.875 s, so one second runs from phase 0 to 1.14.
        // Walk marks 0 and 0.5 (passes 0, 0.5, 1.0); Run marks 0.1 and 0.6 (0.1, 0.6, 1.1).
        CHECK(count["Walk/foot_l"] == 2);
        CHECK(count["Walk/foot_r"] == 1);
        CHECK(count["Run/foot_l"] == 2);
        CHECK(count["Run/foot_r"] == 1);
        CHECK(weight["Walk"] == doctest::Approx(0.75f));
        CHECK(weight["Run"] == doctest::Approx(0.25f));
    }
    {
        const std::string doc = with_events("none");
        Rig rig(doc.c_str());
        REQUIRE(rig.system.set_parameter(rig.scene, rig.root, "speed", 0.25f));
        int fired = 0;
        for (int f = 0; f < 100; ++f) fired += static_cast<int>(rig.step(0.01f).size());
        CHECK(fired == 0);
    }
}
