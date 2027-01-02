// SPDX-License-Identifier: Apache-2.0
// Gameplay AI tests (Slice 73): blackboard, behaviour tree parsing and execution semantics,
// navigation-driven move_to, perception (sight cone, teams, occlusion, memory, hearing) and the
// BehaviorTree component with a tree loader.
#include "gamut/ai/ai.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <cmath>
#include <limits>
#include <algorithm>
#include <map>
#include <numbers>
#include <ostream>

using namespace gamut;
using namespace gamut::ai;
using scene::Scene;
using scene::Transform;

namespace {

std::shared_ptr<const BehaviorTree> tree(std::string_view text) {
    auto t = BehaviorTree::parse(text, "test");
    if (!t) FAIL_CHECK(t.error().message);
    REQUIRE(t.ok());
    return *t;
}

Entity actor(Scene& s, math::Vec3 p = {}, const char* name = "Actor") {
    const Entity e = s.create(name);
    s.world().get<Transform>(e)->position = p;
    return e;
}

Entity box(Scene& s, math::Vec3 center, math::Vec3 size) {
    const Entity e = s.create("Box");
    s.world().get<Transform>(e)->position = center;
    physics::ColliderComponent c;
    c.size = size;
    s.world().add<physics::ColliderComponent>(e, c);
    return e;
}

// Counts calls per action name and returns the scripted status.
struct Recorder {
    std::map<std::string, int> calls, firsts, aborts;
    std::map<std::string, NodeStatus> result;
    void install(AiSystem& ai, const std::string& name) {
        result[name] = NodeStatus::Success;
        ai.register_action(name, [this, name](ActionContext& c) {
            if (c.aborted) {
                ++aborts[name];
                return NodeStatus::Idle;
            }
            ++calls[name];
            if (c.first) ++firsts[name];
            return result[name];
        });
    }
};

} // namespace

TEST_CASE("ai: blackboard values, comparisons and tree validation") {
    Blackboard bb;
    CHECK_FALSE(bb.has("hp"));
    bb.set("hp", 10.0);
    bb.set("alert", true);
    bb.set("home", math::Vec3{1, 2, 3});
    const std::uint64_t rev = bb.revision();
    bb.set("hp", 10.0); // unchanged value: no revision bump
    CHECK(bb.revision() == rev);
    CHECK(bb.number("hp") == 10.0);
    CHECK(bb.boolean("alert"));
    CHECK(bb.vec3("home")->y == 2.0f);
    CHECK(bb.entity("hp").is_null());
    CHECK(bb.entries().front().first == "alert"); // sorted keys
    CHECK(bb.erase("alert"));
    CHECK_FALSE(bb.erase("alert"));
    CHECK(to_string(Value{math::Vec3{1, 2, 3}}) == "(1.00, 2.00, 3.00)");
    CHECK(std::holds_alternative<math::Vec3>(value_from_json(*json::parse("[1, 2, 3]"))));
    CHECK(std::holds_alternative<std::monostate>(value_from_json(*json::parse("{}"))));

    auto ok = tree(R"({"blackboard": {"speed": 3, "mode": "patrol"},
        "root": {"type": "sequence", "children": [
            {"type": "check", "key": "speed", "op": ">=", "value": 3},
            {"type": "inverter", "child": {"type": "check", "key": "mode", "value": "chase"}},
            {"type": "wait", "seconds": 1}]}})");
    CHECK(ok->nodes().size() == 5);
    CHECK(ok->nodes()[0].children.size() == 3);
    CHECK(ok->nodes()[3].depth == 2);
    CHECK(ok->nodes()[1].op == CompareOp::GreaterEqual);
    CHECK(ok->nodes()[2].type == NodeType::Inverter);
    CHECK(ok->defaults().number("speed") == 3.0);

    for (const char* bad : {
             R"({"root": {"type": "dance"}})",
             R"({"root": {"type": "check"}})",
             R"({"root": {"type": "inverter"}})",
             R"({"root": {"type": "inverter", "children": [{"type": "succeed"}, {"type": "fail"}]}})",
             R"({"root": {"type": "sequence", "children": []}})",
             R"({"root": {"type": "wait", "child": {"type": "succeed"}}})",
             R"({"root": {"type": "set", "key": "x"}})",
             R"({"root": {"type": "check", "key": "x", "op": "~="}})",
             R"({"root": {"type": "action"}})",
             R"({"tree": {}})",
             R"([1, 2])",
             R"({"root": )",
         }) {
        CAPTURE(bad);
        auto r = BehaviorTree::parse(bad);
        CHECK_FALSE(r.ok());
    }
}

TEST_CASE("ai: composites remember running children; reactive selectors and guards pre-empt") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"a", "b", "c", "attack", "patrol"}) rec.install(ai, n);
    const Entity e = actor(s);

    // Sequence with memory: a runs for two ticks, then b; a is not re-ticked once done.
    ai.set_tree(s, e, tree(R"({"root": {"type": "sequence", "children": [
        {"type": "action", "action": "a"}, {"type": "action", "action": "b"}]}})"));
    rec.result["a"] = NodeStatus::Running;
    ai.update(s, 0.1f);
    ai.update(s, 0.1f);
    CHECK(rec.calls["a"] == 2);
    CHECK(rec.firsts["a"] == 1);
    rec.result["a"] = NodeStatus::Success;
    ai.update(s, 0.1f);
    CHECK(rec.calls["a"] == 3);
    CHECK(rec.calls["b"] == 1);
    auto d = ai.debug(s, e);
    REQUIRE(d);
    CHECK(d->completions == 1);
    CHECK(d->last_root == NodeStatus::Success);
    CHECK(d->nodes.size() == 3);
    CHECK(d->nodes[1].label == "action a");

    // Reactive selector: attack pre-empts a running patrol as soon as the guard passes; patrol
    // gets an abort call.
    ai.set_tree(s, e, tree(R"({"root": {"type": "selector", "reactive": true, "children": [
        {"type": "guard", "key": "target", "child": {"type": "action", "action": "attack"}},
        {"type": "action", "action": "patrol"}]}})"));
    rec.result["patrol"] = NodeStatus::Running;
    rec.result["attack"] = NodeStatus::Running;
    ai.update(s, 0.1f);
    ai.update(s, 0.1f);
    CHECK(rec.calls["patrol"] == 2);
    CHECK(rec.calls["attack"] == 0);
    ai.blackboard(s, e)->set("target", math::Vec3{1, 0, 0});
    ai.update(s, 0.1f);
    CHECK(rec.calls["attack"] == 1);
    CHECK(rec.aborts["patrol"] == 1);
    d = ai.debug(s, e);
    CHECK(d->nodes[1].status == NodeStatus::Running); // guard
    CHECK(d->nodes[3].status == NodeStatus::Idle);    // patrol not reached
    CHECK_FALSE(d->nodes[3].active);
    // The target disappears: the guard fails, attack is aborted and patrol restarts.
    ai.blackboard(s, e)->erase("target");
    ai.update(s, 0.1f);
    CHECK(rec.aborts["attack"] == 1);
    CHECK(rec.firsts["patrol"] == 2);

    // Unknown actions fail without crashing.
    ai.set_tree(s, e, tree(R"({"root": {"type": "action", "action": "nope"}})"));
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Failure);
}

TEST_CASE("ai: parallel, repeat, cooldown, timeout, wait and blackboard leaves") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"x", "y", "z"}) rec.install(ai, n);
    const Entity e = actor(s);

    // Parallel needing one success: y succeeds on the second tick, x (still running) is aborted.
    ai.set_tree(s, e, tree(R"({"root": {"type": "parallel", "threshold": 1, "children": [
        {"type": "action", "action": "x"}, {"type": "action", "action": "y"}]}})"));
    rec.result["x"] = NodeStatus::Running;
    rec.result["y"] = NodeStatus::Running;
    ai.update(s, 0.1f);
    rec.result["y"] = NodeStatus::Success;
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Success);
    CHECK(rec.aborts["x"] == 1);

    // Repeat 3 times, one child run per tick, then succeed.
    ai.set_tree(s, e, tree(R"({"root": {"type": "repeat", "count": 3, "child": {"type": "action", "action": "z"}}})"));
    for (int i = 0; i < 3; ++i) ai.update(s, 0.1f);
    CHECK(rec.calls["z"] == 3);
    CHECK(ai.debug(s, e)->completions == 1);

    // Wait 0.5 s, then set a key; cooldown 1 s blocks re-entry.
    ai.set_tree(s, e, tree(R"({"root": {"type": "selector", "children": [
        {"type": "cooldown", "seconds": 1, "child": {"type": "sequence", "children": [
            {"type": "wait", "seconds": 0.5}, {"type": "set", "key": "count", "value": 1}]}},
        {"type": "set", "key": "blocked", "value": true}]}})"));
    Blackboard& bb = *ai.blackboard(s, e);
    for (int i = 0; i < 4; ++i) ai.update(s, 0.1f);
    CHECK_FALSE(bb.has("count"));
    ai.update(s, 0.1f); // 0.5 s elapsed
    CHECK(bb.number("count") == 1.0);
    CHECK_FALSE(bb.has("blocked"));
    ai.update(s, 0.1f); // cooling down: the selector falls through
    CHECK(bb.boolean("blocked"));
    bb.erase("count");
    for (int i = 0; i < 9; ++i) ai.update(s, 0.1f); // cooling down until 1.5 s
    CHECK_FALSE(bb.has("count"));
    for (int i = 0; i < 5; ++i) ai.update(s, 0.1f); // re-entered at 1.5 s, waited 0.5 s
    CHECK(bb.has("count"));

    // Timeout fails a long action and aborts it; clear removes keys; tick_interval batches dt.
    ai.set_tree(s, e, tree(R"({"root": {"type": "sequence", "children": [
        {"type": "clear", "key": "count"},
        {"type": "timeout", "seconds": 0.3, "child": {"type": "action", "action": "x"}}]}})"));
    const int aborts = rec.aborts["x"];
    for (int i = 0; i < 3; ++i) ai.update(s, 0.1f); // fails on the tick 0.3 s is reached
    CHECK_FALSE(bb.has("count"));
    CHECK(rec.aborts["x"] == aborts + 1);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Failure);
}

TEST_CASE("ai: move_to drives navmesh agents and plain transforms; random_point stays nearby") {
    Scene s;
    box(s, {0, -0.5f, 0}, {30, 1, 30});
    navigation::NavigationSystem nav;
    AiSystem ai;
    gameplay::Simulation sim;
    navigation::add_navigation_systems(sim, nav);
    add_ai_systems(sim, ai);

    const Entity agent = actor(s, {-6, 0, -6}, "Agent");
    s.world().add<navigation::NavAgentComponent>(agent, navigation::NavAgentComponent{});
    const Entity walker = actor(s, {0, 0, 0}, "Walker");
    const Entity goal = actor(s, {6, 0, 6}, "Goal");
    const auto chase = tree(R"({"root": {"type": "sequence", "children": [
        {"type": "move_to", "key": "goal", "acceptance": 0.6},
        {"type": "set", "key": "arrived", "value": true}]}})");
    sim.tick(s, 1.0f / 60.0f);
    ai.set_tree(s, agent, chase);
    ai.set_tree(s, walker, chase);
    ai.blackboard(s, agent)->set("goal", goal);
    ai.blackboard(s, walker)->set("goal", math::Vec3{-4, 0, 3});
    for (int i = 0; i < 60 * 10 && !(ai.blackboard(s, agent)->has("arrived") && ai.blackboard(s, walker)->has("arrived")); ++i)
        sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.blackboard(s, agent)->boolean("arrived"));
    CHECK(ai.blackboard(s, walker)->boolean("arrived"));
    const math::Vec3 a = s.world().get<Transform>(agent)->position;
    CHECK(std::hypot(a.x - 6, a.z - 6) <= 0.7f);
    CHECK(math::length(s.world().get<Transform>(walker)->position - math::Vec3{-4, 0, 3}) < 0.7f);

    // A moving goal is re-pathed; an unreachable one fails.
    ai.blackboard(s, agent)->erase("arrived");
    s.world().get<Transform>(goal)->position = {-8, 0, 8};
    for (int i = 0; i < 60 * 10 && !ai.blackboard(s, agent)->has("arrived"); ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.blackboard(s, agent)->boolean("arrived"));
    ai.blackboard(s, agent)->set("goal", Entity{});
    sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.debug(s, agent)->last_root == NodeStatus::Failure);

    // random_point picks reachable points within the radius, deterministically per entity.
    ai.set_tree(s, agent, tree(R"({"root": {"type": "random_point", "key": "p", "radius": 5}})"));
    sim.tick(s, 1.0f / 60.0f);
    const auto p = ai.blackboard(s, agent)->vec3("p");
    REQUIRE(p);
    const math::Vec3 at = s.world().get<Transform>(agent)->position;
    CHECK(std::hypot(p->x - at.x, p->z - at.z) <= 5.2f);
    CHECK(std::fabs(p->y) < 0.3f);
}

TEST_CASE("ai: tree nodes check the navmesh is current once per update, and still see level edits") {
    // ADR-2684: the navmesh's up-to-date check hashes every collider, so 40 agents querying and
    // picking random points run it once per update; a collider added between updates rebuilds.
    Scene s;
    box(s, {0, -0.5f, 0}, {20, 1, 20});
    navigation::NavigationSystem nav;
    navigation::bind(s, &nav);
    AiSystem ai;
    const auto t = tree(R"({"root": {"type": "parallel", "children": [
        {"type": "random_point", "key": "p", "radius": 3},
        {"type": "query", "key": "q", "radius": 3, "per_tick": 2}]}})");
    std::vector<Entity> agents;
    for (int i = 0; i < 40; ++i) {
        agents.push_back(actor(s, {-8.0f + 0.4f * static_cast<float>(i), 0, 0}, "Agent"));
        ai.set_tree(s, agents.back(), t);
    }
    const float dt = 1.0f / 60.0f;
    ai.update(s, dt);
    CHECK(nav.valid());
    CHECK(nav.stats().builds == 1);
    for (int i = 0; i < 5; ++i) ai.update(s, dt);
    CHECK(nav.stats().builds == 1); // nothing changed: no rebuild
    box(s, {5, 1, 5}, {2, 2, 2});
    ai.update(s, dt);
    CHECK(nav.stats().builds == 2); // the edit is seen on the next update, by one rebuild
    for (const Entity a : agents) CHECK(ai.blackboard(s, a)->vec3("p"));
    const auto q = ai.blackboard(s, agents.front())->vec3("q");
    REQUIRE(q);
    CHECK(nav.nearest(*q, {0.2f, 1.0f, 0.2f}));
}

TEST_CASE("ai: perception sees teams in the cone, respects walls and memory, and hears noises") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    AiSystem ai;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_ai_systems(sim, ai);

    const Entity guard = actor(s, {0, 0, 0}, "Guard"); // looks along +Z
    PerceptionComponent pc;
    pc.sight_range = 10;
    pc.fov = 90;
    pc.memory = 0.5f;
    pc.hearing_range = 6;
    pc.target_mask = 0b10;
    s.world().add<PerceptionComponent>(guard, pc);
    const Entity player = actor(s, {0, 0, 5}, "Player");
    s.world().add<PerceptibleComponent>(player, PerceptibleComponent{.team = 0b10});
    const Entity ally = actor(s, {1, 0, 3}, "Ally");
    s.world().add<PerceptibleComponent>(ally, PerceptibleComponent{.team = 0b01});
    const float dt = 1.0f / 60.0f;
    sim.tick(s, dt);
    const PerceptionState* ps = ai.perception(s, guard);
    REQUIRE(ps);
    CHECK(ps->visible);
    CHECK(ps->target == player);
    CHECK(ps->seen.size() == 1); // the ally's team is not in the mask
    Blackboard& bb = *ai.blackboard(s, guard);
    CHECK(bb.entity("target") == player);
    CHECK(bb.boolean("target_visible"));
    CHECK(bb.vec3("target_position")->z == doctest::Approx(5));

    // Behind the guard: out of the cone; remembered for `memory` seconds, then forgotten.
    s.world().get<Transform>(player)->position = {0, 0, -5};
    sim.tick(s, dt);
    CHECK_FALSE(ps->visible);
    CHECK(bb.entity("target") == player);
    CHECK_FALSE(bb.boolean("target_visible"));
    CHECK(bb.vec3("target_position")->z == doctest::Approx(5)); // last known position
    for (int i = 0; i < 40; ++i) sim.tick(s, dt);
    CHECK(ps->target.is_null());
    CHECK_FALSE(bb.has("target"));

    // In front but out of range, then in range behind a wall.
    s.world().get<Transform>(player)->position = {0, 0, 12};
    sim.tick(s, dt);
    CHECK_FALSE(ps->visible);
    s.world().get<Transform>(player)->position = {0, 0, 6};
    box(s, {0, 1, 3}, {4, 4, 0.5f});
    sim.tick(s, dt);
    sim.tick(s, dt);
    CHECK_FALSE(ps->visible);
    s.world().get<PerceptionComponent>(guard)->line_of_sight = false;
    sim.tick(s, dt);
    CHECK(ps->visible);

    // Noises within the hearing range (plus loudness) are heard; the guard's own are not.
    CHECK_FALSE(bb.boolean("heard"));
    ai.report_noise({20, 0, 0}, 1.0f);
    sim.tick(s, dt);
    CHECK_FALSE(bb.boolean("heard"));
    ai.report_noise({0, 0, 0}, 0.0f, guard);
    sim.tick(s, dt);
    CHECK_FALSE(bb.boolean("heard"));
    ai.report_noise({-10, 0, 0}, 5.0f);
    sim.tick(s, dt);
    CHECK(bb.boolean("heard"));
    CHECK(bb.vec3("noise_position")->x == doctest::Approx(-10));
    for (int i = 0; i < 40; ++i) sim.tick(s, dt);
    CHECK_FALSE(bb.boolean("heard"));

    std::vector<DebugLine> lines;
    ai.debug_lines(s, lines);
    CHECK(lines.size() > 16);
}

TEST_CASE("ai: BehaviorTree components load trees through the loader, reload and report errors") {
    std::map<std::string, std::string> files{
        {"ai/idle.vbt", R"({"blackboard": {"mood": "calm"}, "root": {"type": "set", "key": "ran", "value": 1}})"},
        {"ai/broken.vbt", R"({"root": {"type": "nope"}})"},
    };
    int loads = 0;
    AiSystem ai([&](std::string_view path) -> Result<std::string> {
        ++loads;
        const auto it = files.find(std::string(path));
        if (it == files.end()) return make_error(ErrorCode::NotFound, "missing");
        return it->second;
    });
    Scene s;
    const Entity a = actor(s, {}, "A"), b = actor(s, {}, "B"), c = actor(s, {}, "C");
    s.world().add<BehaviorTreeComponent>(a, BehaviorTreeComponent{.tree = "ai/idle.vbt"});
    s.world().add<BehaviorTreeComponent>(b, BehaviorTreeComponent{.tree = "ai/idle.vbt", .tick_interval = 0.5f});
    s.world().add<BehaviorTreeComponent>(c, BehaviorTreeComponent{.tree = "ai/broken.vbt"});
    ai.update(s, 0.1f);
    CHECK(loads == 2); // cached per path
    CHECK(ai.blackboard(s, a)->number("ran") == 1.0);
    CHECK(ai.blackboard(s, a)->find("mood"));
    CHECK_FALSE(ai.blackboard(s, b)->has("ran")); // waits for its first 0.5 s interval
    CHECK(ai.stats().trees == 2);
    CHECK(ai.stats().load_errors == 1);
    auto dc = ai.debug(s, c);
    REQUIRE(dc);
    CHECK(dc->error.find("unknown node type") != std::string::npos);
    for (int i = 0; i < 4; ++i) ai.update(s, 0.1f);
    CHECK(ai.blackboard(s, b)->number("ran") == 1.0);
    CHECK(ai.debug(s, b)->ticks == 1);
    CHECK(ai.debug(s, a)->ticks == 5);

    // Fix the broken file and reload: it loads again and runs.
    files["ai/broken.vbt"] = files["ai/idle.vbt"];
    ai.reload("ai/broken.vbt");
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, c)->error.empty());
    CHECK(ai.blackboard(s, c)->number("ran") == 1.0);

    // Disabling stops ticking; removing the component drops the instance.
    s.world().get<BehaviorTreeComponent>(a)->enabled = false;
    const auto ticks = ai.debug(s, a)->ticks;
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, a)->ticks == ticks);
    s.world().remove<BehaviorTreeComponent>(a);
    ai.update(s, 0.1f);
    CHECK_FALSE(ai.debug(s, a));

    // Components are reflected for scenes and the inspector.
    for (const char* n : {"BehaviorTree", "Perception", "Perceptible", "SmartObject"}) CHECK(scene::find_schema(n));
    CHECK(scene::find_schema("Perception")->field("fov")->hint == "degrees");
}

TEST_CASE("ai: simulation LOD ticks far trees less often with the same simulated time (ADR-0165)") {
    gameplay::register_components();
    Scene s;
    AiSystem ai;
    gameplay::Simulation sim;
    gameplay::add_builtin_systems(sim);
    add_ai_systems(sim, ai);
    const Entity src = actor(s, {0, 0, 0}, "Player");
    s.world().add<gameplay::SimulationLodSource>(src);
    const Entity near = actor(s, {2, 0, 0}, "Near");
    const Entity far = actor(s, {400, 0, 0}, "Far");
    for (const Entity e : {near, far}) s.world().add<gameplay::SimulationLodComponent>(e);
    const auto waiter = tree(R"({"root": {"type": "sequence", "children": [
        {"type": "wait", "seconds": 1}, {"type": "set", "key": "done", "value": true}]}})");
    sim.tick(s, 1.0f / 60.0f);
    sim.tick(s, 1.0f / 60.0f);
    ai.set_tree(s, near, waiter);
    ai.set_tree(s, far, waiter);
    std::uint32_t skipped = 0;
    int near_frames = -1, far_frames = -1;
    for (int i = 0; i < 120 && (near_frames < 0 || far_frames < 0); ++i) {
        sim.tick(s, 1.0f / 60.0f);
        skipped += ai.stats().lod_skipped;
        if (near_frames < 0 && ai.blackboard(s, near)->has("done")) near_frames = i;
        if (far_frames < 0 && ai.blackboard(s, far)->has("done")) far_frames = i;
    }
    CHECK(s.world().get<gameplay::SimulationLodComponent>(far)->tier == 3);
    CHECK(skipped > 40); // the far tree runs on one frame in eight
    REQUIRE(near_frames >= 0);
    REQUIRE(far_frames >= 0);
    CHECK(near_frames >= 58);
    CHECK(near_frames <= 62);
    // The far agent finishes on its first due frame after one second: at most one interval late.
    CHECK(far_frames >= near_frames);
    CHECK(far_frames <= near_frames + 8);
}

TEST_CASE("ai: tree_to_json writes every node field and reads back to the same tree (ADR-0176)") {
    const char* text = R"({
      "root": {"type": "selector", "reactive": true, "name": "Brain", "children": [
        {"type": "guard", "key": "target", "child":
          {"type": "sequence", "children": [
            {"type": "move_to", "key": "target", "acceptance": 1.25, "speed": 5},
            {"type": "action", "action": "attack"},
            {"type": "set", "key": "pos", "value": [1, 2, 3]}]}},
        {"type": "parallel", "threshold": 1, "children": [
          {"type": "repeat", "count": 3, "child": {"type": "wait", "seconds": 2, "deviation": 0.5}},
          {"type": "timeout", "seconds": 4, "child": {"type": "random_point", "key": "dest", "radius": 12}},
          {"type": "cooldown", "seconds": 1.5, "child": {"type": "log", "message": "hi"}}]},
        {"type": "check", "key": "hp", "op": "<=", "value": 10},
        {"type": "inverter", "child": {"type": "check", "key": "name", "value": "bob"}},
        {"type": "clear", "key": "alert"}, {"type": "succeeder", "child": {"type": "fail"}},
        {"type": "failer", "child": {"type": "succeed"}}]},
      "blackboard": {"hp": 100, "alert": true, "name": "guard", "home": [0, 0, 5]}
    })";
    auto a = BehaviorTree::parse(text);
    REQUIRE(a.ok());
    auto j = tree_to_json((*a)->nodes(), (*a)->defaults());
    REQUIRE(j.ok());
    auto b = BehaviorTree::from_json(*j);
    REQUIRE(b.ok());
    const auto& na = (*a)->nodes();
    const auto& nb = (*b)->nodes();
    REQUIRE(na.size() == nb.size());
    for (std::size_t i = 0; i < na.size(); ++i) {
        CAPTURE(i);
        CHECK(na[i].type == nb[i].type);
        CHECK(na[i].name == nb[i].name);
        CHECK(na[i].children == nb[i].children);
        CHECK(na[i].depth == nb[i].depth);
        CHECK(na[i].key == nb[i].key);
        CHECK(na[i].op == nb[i].op);
        CHECK(na[i].value == nb[i].value);
        CHECK(na[i].seconds == nb[i].seconds);
        CHECK(na[i].deviation == nb[i].deviation);
        CHECK(na[i].count == nb[i].count);
        CHECK(na[i].threshold == nb[i].threshold);
        CHECK(na[i].reactive == nb[i].reactive);
        CHECK(na[i].acceptance == nb[i].acceptance);
        CHECK(na[i].speed == nb[i].speed);
        CHECK(na[i].radius == nb[i].radius);
        CHECK(na[i].action == nb[i].action);
    }
    CHECK((*a)->defaults().entries() == (*b)->defaults().entries());
    // Default-valued fields are left out of the file.
    const json::Value& root = (*j)["root"];
    CHECK(root.find("seconds") == nullptr);
    CHECK(root["children"][0].find("reactive") == nullptr);

    CHECK(node_arity(NodeType::Parallel) == NodeArity::Many);
    CHECK(node_arity(NodeType::Guard) == NodeArity::One);
    CHECK(node_arity(NodeType::Log) == NodeArity::Leaf);
    CHECK(node_type_from_name("random_point") == NodeType::RandomPoint);
    CHECK_FALSE(node_type_from_name("nope").has_value());
    CHECK(compare_op_name(CompareOp::GreaterEqual) == ">=");
    CHECK(value_to_json(Value{Entity{}}).is_null());

    // Malformed node lists are refused, not written.
    std::vector<Node> cyclic(2);
    cyclic[0].type = NodeType::Sequence;
    cyclic[0].children = {1};
    cyclic[1].type = NodeType::Sequence;
    cyclic[1].children = {0};
    CHECK_FALSE(tree_to_json(cyclic, {}).ok());
    std::vector<Node> dangling(1);
    dangling[0].type = NodeType::Inverter;
    dangling[0].children = {7};
    CHECK_FALSE(tree_to_json(dangling, {}).ok());
    CHECK_FALSE(tree_to_json({}, {}).ok());
}

TEST_CASE("ai: environment queries parse, round-trip and report errors") {
    auto bad = [](std::string_view q) { return BehaviorTree::parse(std::string(R"({"root": {"type": "query", "key": "p")") + std::string(q) + "}}", "t").ok(); };
    CHECK(bad(""));
    CHECK_FALSE(BehaviorTree::parse(R"({"root": {"type": "query"}})", "t").ok()); // needs a key
    CHECK_FALSE(bad(R"(, "generator": "sphere")"));
    CHECK_FALSE(bad(R"(, "radius": -1)"));
    CHECK_FALSE(bad(R"(, "rings": 0)"));
    CHECK_FALSE(bad(R"(, "tests": {})"));
    CHECK_FALSE(bad(R"(, "tests": [{"test": "smell"}])"));
    CHECK_FALSE(bad(R"(, "tests": [{"test": "distance", "min": 5, "max": 2}])"));
    CHECK_FALSE(bad(R"(, "tests": [{"test": "visible", "prefer": "far"}])"));
    CHECK_FALSE(bad(R"(, "tests": [{"test": "distance", "prefer": "closest"}])"));
    CHECK_FALSE(bad(R"(, "tests": [{"test": "distance", "from": ""}])"));

    const auto t = tree(R"({"root": {"type": "query", "key": "cover", "generator": "grid", "radius": 6, "spacing": 1.5,
        "around": "home", "project": false, "tests": [
          {"test": "visible", "from": "enemy", "want": false},
          {"test": "distance", "from": "enemy", "min": 3, "max": 20, "prefer": "far", "weight": 2},
          {"test": "reachable", "prefer": "near"}]}})");
    const EnvQuery& q = t->nodes()[0].query;
    CHECK(q.generator == QueryGenerator::Grid);
    CHECK(q.around == "home");
    CHECK(q.spacing == doctest::Approx(1.5f));
    CHECK_FALSE(q.project);
    REQUIRE(q.tests.size() == 3);
    CHECK_FALSE(q.tests[0].want);
    CHECK(q.tests[1].prefer == QueryPrefer::Far);
    CHECK(q.tests[1].weight == doctest::Approx(2));
    CHECK(q.tests[2].from == "self");
    CHECK(query_summary(q) == "grid 6 m around home, hidden from enemy, far from enemy, reachable");

    auto j = tree_to_json(t->nodes(), t->defaults());
    REQUIRE(j.ok());
    const json::Value& root = (*j)["root"];
    CHECK(root.find("rings") == nullptr); // defaults are left out
    auto again = BehaviorTree::parse(json::stringify(*j), "again");
    REQUIRE(again.ok());
    const EnvQuery& q2 = (*again)->nodes()[0].query;
    CHECK(q2.generator == q.generator);
    CHECK(q2.radius == q.radius);
    REQUIRE(q2.tests.size() == 3);
    CHECK(q2.tests[1].max == doctest::Approx(20));
    CHECK(std::isinf(q2.tests[2].max));
    CHECK(query_summary(q2) == query_summary(q));
}

TEST_CASE("ai: environment query candidates, filters and scoring") {
    EnvQuery ring;
    ring.radius = 4;
    ring.rings = 2;
    ring.per_ring = 8;
    const auto pts = query_candidates(ring, {1, 0, 1});
    CHECK(pts.size() == 1 + 4 + 8); // centre, inner ring (half the points), outer ring
    for (const auto& p : pts) CHECK(std::hypot(p.x - 1, p.z - 1) <= 4.001f);
    EnvQuery grid;
    grid.generator = QueryGenerator::Grid;
    grid.radius = 2;
    grid.spacing = 1;
    CHECK(query_candidates(grid, {}).size() == 13); // the disc of radius 2 on a unit lattice
    grid.radius = 1000;
    grid.spacing = 0.1f;
    CHECK(query_candidates(grid, {}).size() == EnvQuery::kMaxCandidates);

    // Fake world: a wall along x = 2 hides everything beyond it from the enemy at x = 10.
    QueryWorld w;
    w.self = {0, 0, 0};
    w.resolve = [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "enemy") return math::Vec3{10, 0, 0};
        return std::nullopt;
    };
    w.line_clear = [](math::Vec3 a, math::Vec3 b) { return (a.x - 2) * (b.x - 2) > 0; };
    EnvQuery q = ring;
    q.tests = {QueryTest{.kind = QueryTestKind::Visible, .from = "enemy", .want = false},
               QueryTest{.kind = QueryTestKind::Distance, .from = "enemy", .prefer = QueryPrefer::Far}};
    QueryResult r = run_query(q, w);
    REQUIRE_FALSE(r.items.empty());
    CHECK(r.error.empty());
    CHECK(r.generated == 13);
    CHECK(r.filtered + r.items.size() == 13);
    for (const auto& it : r.items) CHECK(it.position.x <= 2.0001f);
    CHECK(r.items.front().position.x == doctest::Approx(-4 * std::cos(std::numbers::pi_v<float> / 8))); // farthest hidden point (outer ring is offset half a step)
    CHECK(r.items.front().score == doctest::Approx(1));
    for (std::size_t i = 1; i < r.items.size(); ++i) CHECK(r.items[i - 1].score >= r.items[i].score);

    // Distance bands filter, Near flips the ranking, and unreachable points drop out.
    q.tests = {QueryTest{.kind = QueryTestKind::Distance, .from = "enemy", .min = 7, .max = 12, .prefer = QueryPrefer::Near}};
    r = run_query(q, w);
    REQUIRE_FALSE(r.items.empty());
    for (const auto& it : r.items) CHECK(math::length(it.position - math::Vec3{10, 0, 0}) >= 7);
    CHECK(math::length(r.items.front().position - math::Vec3{10, 0, 0}) == doctest::Approx(7).epsilon(0.2));
    w.path_length = [](math::Vec3 a, math::Vec3 b) -> std::optional<float> {
        if (b.z > 0.5f) return std::nullopt;
        return math::length(b - a);
    };
    q.tests = {QueryTest{.kind = QueryTestKind::Reachable}};
    r = run_query(q, w);
    for (const auto& it : r.items) CHECK(it.position.z <= 0.5f);
    CHECK(r.filtered > 0);
    // Projection drops points off the mesh and merges ones that snap together.
    w.project = [](math::Vec3 p) -> std::optional<math::Vec3> {
        if (p.x > 3) return std::nullopt;
        return math::Vec3{std::round(p.x / 4) * 4, 0, std::round(p.z / 4) * 4};
    };
    q.tests.clear();
    r = run_query(q, w);
    CHECK(r.items.size() < 13);
    for (std::size_t i = 0; i < r.items.size(); ++i)
        for (std::size_t k = i + 1; k < r.items.size(); ++k) CHECK(math::length(r.items[i].position - r.items[k].position) > 0.01f);

    // An unset key is an error with no items.
    q.tests = {QueryTest{.kind = QueryTestKind::Distance, .from = "ghost"}};
    r = run_query(q, w);
    CHECK(r.items.empty());
    CHECK(r.error.find("ghost") != std::string::npos);
}

TEST_CASE("ai: the query node finds cover behind a physics wall") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    AiSystem ai;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_ai_systems(sim, ai);
    const Entity soldier = actor(s, {0, 0, 0}, "Soldier");
    const Entity enemy = actor(s, {0, 0, 10}, "Enemy");
    box(s, {0, 1.5f, 4}, {3, 3, 0.5f}); // wall between them
    const auto t = tree(R"({"root": {"type": "sequence", "children": [
        {"type": "query", "key": "cover", "radius": 6, "rings": 3, "per_ring": 12, "tests": [
          {"test": "visible", "from": "enemy", "want": false},
          {"test": "distance", "from": "enemy", "max": 12},
          {"test": "distance", "prefer": "near"}]},
        {"type": "set", "key": "found", "value": true}]}})");
    sim.tick(s, 1.0f / 60.0f);
    ai.set_tree(s, soldier, t);
    ai.blackboard(s, soldier)->set("enemy", enemy);
    sim.tick(s, 1.0f / 60.0f);
    Blackboard& bb = *ai.blackboard(s, soldier);
    REQUIRE(bb.boolean("found"));
    const auto cover = bb.vec3("cover");
    REQUIRE(cover);
    CHECK(bb.has("cover_score"));
    // The chosen point is hidden: the line from the enemy's eyes to it crosses the wall.
    const math::Vec3 eye{0, 1.6f, 10};
    const math::Vec3 to = *cover + math::Vec3{0, 1.6f, 0};
    const auto hit = (*world.value()).raycast(eye, math::normalize(to - eye), math::length(to - eye));
    CHECK(hit.has_value());
    CHECK(std::fabs(cover->x) <= 1.6f);
    // The AI debugger draws the query: rejected candidates (grey) and a line to the best point.
    std::vector<DebugLine> lines;
    ai.debug_lines(s, lines);
    const auto grey = std::count_if(lines.begin(), lines.end(), [](const DebugLine& l) { return l.color.r == 0.5f; });
    CHECK(grey >= 2);
    CHECK(std::any_of(lines.begin(), lines.end(), [&](const DebugLine& l) {
        return math::length(l.a) < 1e-4f && math::length(l.b - *cover) < 1e-4f;
    }));

    // With nowhere to hide (enemy beside the soldier, inside the ring) the node fails.
    s.world().get<Transform>(enemy)->position = {0, 0, -1};
    bb.erase("found");
    ai.set_tree(s, soldier, tree(R"({"root": {"type": "query", "key": "cover", "radius": 2,
        "tests": [{"test": "visible", "from": "enemy", "want": false}]}})"));
    sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Failure);
    lines.clear();
    ai.debug_lines(s, lines);
    CHECK_FALSE(lines.empty()); // every candidate is drawn as rejected
}

TEST_CASE("ai: a sliced query starts over when its origins move (ADR-1612)") {
    math::Vec3 enemy{10, 0, 0};
    QueryWorld w;
    w.self = {0, 0, 0};
    w.resolve = [&](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "enemy") return enemy;
        return std::nullopt;
    };
    EnvQuery q;
    q.radius = 4;
    q.rings = 2;
    q.per_ring = 12;
    q.tests = {QueryTest{.kind = QueryTestKind::Distance, .from = "enemy", .prefer = QueryPrefer::Near}};
    const auto best_now = [&]() { return *run_query(q, w).best(); };
    const auto sliced = [&](float restart, bool move_every_step) {
        q.restart_distance = restart;
        enemy = {10, 0, 0};
        QueryProgress run;
        int steps = 0;
        while (!query_step(q, w, run, 3)) {
            ++steps;
            if (steps == 2) enemy = {-10, 0, 0}; // the enemy runs to the other side
            if (move_every_step) enemy.z += 2.0f;
            REQUIRE(steps < 1000);
        }
        return run;
    };
    // Without restart_distance the run finishes from where the enemy was: near +x.
    auto fixed = sliced(0, false);
    CHECK(fixed.restarts == 0);
    REQUIRE(fixed.result.best());
    CHECK(fixed.result.best()->x > 0);
    // With it the run starts over once and ends with run_query's answer for the new position.
    auto follow = sliced(1.0f, false);
    CHECK(follow.restarts == 1);
    REQUIRE(follow.result.best());
    CHECK(follow.result.best()->x < 0);
    CHECK(math::length(*follow.result.best() - best_now()) < 1e-5f);
    CHECK(follow.result.generated == fixed.result.generated);
    // An origin that never settles restarts at most kMaxRestarts times, then the run finishes.
    auto chase = sliced(1.0f, true);
    CHECK(chase.restarts == EnvQuery::kMaxRestarts);
    CHECK(chase.finished);
    // restart_distance parses, is limited and round-trips; 0 is the default and left out.
    auto parse = [](std::string_view extra) {
        return BehaviorTree::parse(std::string(R"({"root": {"type": "query", "key": "p")") + std::string(extra) + "}}", "t");
    };
    CHECK_FALSE(parse(R"(, "restart_distance": -1)").ok());
    auto t = parse(R"(, "per_tick": 4, "restart_distance": 2.5)");
    REQUIRE(t.ok());
    CHECK((*t)->nodes()[0].query.restart_distance == doctest::Approx(2.5f));
    auto j = tree_to_json((*t)->nodes(), (*t)->defaults());
    REQUIRE(j.ok());
    auto again = BehaviorTree::parse(json::stringify(*j), "again");
    REQUIRE(again.ok());
    CHECK((*again)->nodes()[0].query.restart_distance == doctest::Approx(2.5f));
    auto zero = parse("");
    REQUIRE(zero.ok());
    auto jz = tree_to_json((*zero)->nodes(), (*zero)->defaults());
    REQUIRE(jz.ok());
    CHECK((*jz)["root"].find("restart_distance") == nullptr);
}

TEST_CASE("ai: time-sliced environment queries match one-tick runs (ADR-1167)") {
    QueryWorld w;
    w.self = {0, 0, 0};
    w.resolve = [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "enemy") return math::Vec3{10, 0, 0};
        return std::nullopt;
    };
    int rays = 0;
    w.line_clear = [&](math::Vec3 a, math::Vec3 b) { ++rays; return (a.x - 2) * (b.x - 2) > 0; };
    w.project = [](math::Vec3 p) -> std::optional<math::Vec3> {
        if (p.z > 3.5f) return std::nullopt;
        return math::Vec3{std::round(p.x * 2) / 2, 0, std::round(p.z * 2) / 2};
    };
    EnvQuery q;
    q.radius = 4;
    q.rings = 3;
    q.per_ring = 16;
    q.tests = {QueryTest{.kind = QueryTestKind::Visible, .from = "enemy", .want = false},
               QueryTest{.kind = QueryTestKind::Distance, .from = "enemy", .prefer = QueryPrefer::Far}};
    const QueryResult whole = run_query(q, w);
    REQUIRE_FALSE(whole.items.empty());
    for (std::uint32_t budget : {1u, 5u, 7u, 64u}) {
        CAPTURE(budget);
        QueryProgress run;
        int calls = 0;
        rays = 0;
        while (!query_step(q, w, run, budget)) {
            ++calls;
            CHECK(rays <= static_cast<int>(budget)); // each call does at most `budget` tests
            rays = 0;
            REQUIRE(calls < 1000);
        }
        ++calls;
        CHECK(calls == static_cast<int>((whole.generated + budget - 1) / budget));
        CHECK(run.finished);
        CHECK(run.result.generated == whole.generated);
        CHECK(run.result.filtered == whole.filtered);
        CHECK(run.result.rejected.size() == whole.rejected.size());
        REQUIRE(run.result.items.size() == whole.items.size());
        for (std::size_t i = 0; i < whole.items.size(); ++i) {
            CHECK(math::length(run.result.items[i].position - whole.items[i].position) < 1e-6f);
            CHECK(run.result.items[i].score == doctest::Approx(whole.items[i].score));
        }
        CHECK(query_step(q, w, run, budget)); // a finished run stays finished
    }
    // A missing key finishes the run at once with the error.
    q.tests[0].from = "ghost";
    QueryProgress bad;
    CHECK(query_step(q, w, bad, 3));
    CHECK(bad.result.error.find("ghost") != std::string::npos);

    // per_tick parses, is limited and round-trips; 0 is the default and left out.
    auto parse = [](std::string_view extra) {
        return BehaviorTree::parse(std::string(R"({"root": {"type": "query", "key": "p")") + std::string(extra) + "}}", "t");
    };
    CHECK_FALSE(parse(R"(, "per_tick": -1)").ok());
    CHECK_FALSE(parse(R"(, "per_tick": 5000)").ok());
    auto t = parse(R"(, "per_tick": 12)");
    REQUIRE(t.ok());
    CHECK((*t)->nodes()[0].query.per_tick == 12);
    auto j = tree_to_json((*t)->nodes(), (*t)->defaults());
    REQUIRE(j.ok());
    auto again = BehaviorTree::parse(json::stringify(*j), "again");
    REQUIRE(again.ok());
    CHECK((*again)->nodes()[0].query.per_tick == 12);
    auto zero = parse("");
    REQUIRE(zero.ok());
    auto jz = tree_to_json((*zero)->nodes(), (*zero)->defaults());
    REQUIRE(jz.ok());
    CHECK((*jz)["root"].find("per_tick") == nullptr);
}

TEST_CASE("ai: a sliced query node stays Running until every candidate is tested (ADR-1167)") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    AiSystem ai;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_ai_systems(sim, ai);
    const Entity soldier = actor(s, {0, 0, 0}, "Soldier");
    const Entity enemy = actor(s, {0, 0, 10}, "Enemy");
    box(s, {0, 1.5f, 4}, {3, 3, 0.5f});
    // 1 + 6 + 12 = 19 candidates (navmesh-free scene, so nothing is projected away), 5 per tick.
    const char* json = R"({"root": {"type": "sequence", "children": [
        {"type": "query", "key": "cover", "radius": 6, "rings": 2, "per_ring": 12, "per_tick": 5, "tests": [
          {"test": "visible", "from": "enemy", "want": false},
          {"test": "distance", "prefer": "near"}]},
        {"type": "set", "key": "found", "value": true}]}})";
    sim.tick(s, 1.0f / 60.0f);
    ai.set_tree(s, soldier, tree(json));
    ai.blackboard(s, soldier)->set("enemy", enemy);
    Blackboard& bb = *ai.blackboard(s, soldier);
    for (int i = 0; i < 3; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Running);
        CHECK_FALSE(bb.has("cover"));
    }
    sim.tick(s, 1.0f / 60.0f); // fourth tick tests the last 4
    REQUIRE(bb.boolean("found"));
    const auto sliced = bb.vec3("cover");
    REQUIRE(sliced);

    // The same tree without slicing picks the same point in one tick.
    bb.erase("found");
    bb.erase("cover");
    std::string one(json);
    one.replace(one.find(R"("per_tick": 5, )"), std::string_view(R"("per_tick": 5, )").size(), "");
    ai.set_tree(s, soldier, tree(one));
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(bb.boolean("found"));
    REQUIRE(bb.vec3("cover"));
    CHECK(math::length(*bb.vec3("cover") - *sliced) < 1e-4f);

    // A sliced query that is pre-empted starts over the next time it runs.
    bb.erase("found");
    bb.erase("cover");
    bb.set("go", true);
    ai.set_tree(s, soldier, tree(R"({"root": {"type": "selector", "reactive": true, "children": [
        {"type": "guard", "key": "go", "op": "==", "value": false, "child": {"type": "succeed"}},
        {"type": "query", "key": "cover", "radius": 6, "rings": 2, "per_ring": 12, "per_tick": 5}]}})"));
    sim.tick(s, 1.0f / 60.0f);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Running);
    bb.set("go", false); // the guard branch wins and aborts the query
    sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Success);
    bb.set("go", true);
    for (int i = 0; i < 3; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Running); // a fresh run needs all 4 ticks
    }
    sim.tick(s, 1.0f / 60.0f);
    CHECK(ai.debug(s, soldier)->last_root == NodeStatus::Success);
    CHECK(bb.vec3("cover"));
}

TEST_CASE("ai: the debugger draws queries run from scripts for a second (ADR-1168)") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    AiSystem ai;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_ai_systems(sim, ai);
    const Entity scout = actor(s, {0, 0, 0}, "Scout"); // no behaviour tree
    box(s, {0, 1.5f, 4}, {3, 3, 0.5f});
    sim.tick(s, 1.0f / 60.0f);
    std::vector<DebugLine> lines;
    ai.debug_lines(s, lines);
    const auto violet = [&] {
        return std::count_if(lines.begin(), lines.end(), [](const DebugLine& l) { return l.color.b == 1.0f && l.color.r > 0.7f && l.color.g < 0.5f; });
    };
    CHECK(violet() == 0);
    EnvQuery q;
    q.radius = 4;
    q.tests = {QueryTest{.kind = QueryTestKind::Distance, .from = "spot", .prefer = QueryPrefer::Near}};
    const QueryResult r = ai.query(s, scout, q, [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "spot") return math::Vec3{3, 0, 0};
        return std::nullopt;
    });
    REQUIRE_FALSE(r.items.empty());
    lines.clear();
    ai.debug_lines(s, lines);
    CHECK(violet() > 4);
    const math::Vec3 best = r.items.front().position;
    CHECK(std::any_of(lines.begin(), lines.end(), [&](const DebugLine& l) {
        return math::length(l.a) < 1e-4f && math::length(l.b - best) < 1e-4f; // joined to the scout
    }));
    // Still shown half a second later, gone after more than a second.
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    lines.clear();
    ai.debug_lines(s, lines);
    CHECK(violet() > 4);
    for (int i = 0; i < 40; ++i) sim.tick(s, 1.0f / 60.0f);
    lines.clear();
    ai.debug_lines(s, lines);
    CHECK(violet() == 0);
    // A destroyed entity's query is dropped.
    (void)ai.query(s, scout, q, [](std::string_view) { return std::optional<math::Vec3>(math::Vec3{1, 0, 0}); });
    s.destroy(scout);
    sim.tick(s, 1.0f / 60.0f);
    lines.clear();
    ai.debug_lines(s, lines);
    CHECK(violet() == 0);
}

// ---- utility AI (ADR-0494) ----------------------------------------------------------------------

TEST_CASE("ai: utility response curves and the compensated product") {
    Consideration c;
    c.min = 0;
    c.max = 100;
    CHECK(consideration_response(c, 50) == doctest::Approx(0.5f));
    CHECK(consideration_response(c, -20) == doctest::Approx(0.0f)); // clamped
    CHECK(consideration_response(c, 250) == doctest::Approx(1.0f));
    CHECK(consideration_response(c, std::nan("")) == doctest::Approx(0.0f));
    c.invert = true;
    CHECK(consideration_response(c, 25) == doctest::Approx(0.75f));
    c.invert = false;
    c.curve = ResponseCurve::Power;
    c.exponent = 2;
    CHECK(consideration_response(c, 50) == doctest::Approx(0.25f));
    c.curve = ResponseCurve::Logistic;
    c.steepness = 10;
    c.midpoint = 0.5f;
    CHECK(consideration_response(c, 50) == doctest::Approx(0.5f));
    CHECK(consideration_response(c, 100) > 0.99f);
    CHECK(consideration_response(c, 0) < 0.01f);
    c.curve = ResponseCurve::Step;
    c.midpoint = 0.3f;
    CHECK(consideration_response(c, 29) == 0.0f);
    CHECK(consideration_response(c, 30) == 1.0f);
    // Points (ADR-1166): straight lines through the points, flat outside them, a jump at equal x.
    c.curve = ResponseCurve::Points;
    c.points = {{0.2f, 0.0f}, {0.5f, 1.0f}, {0.5f, 0.4f}, {0.9f, 0.2f}};
    CHECK(consideration_response(c, 0) == doctest::Approx(0.0f));    // before the first point
    CHECK(consideration_response(c, 35) == doctest::Approx(0.5f));   // halfway up the first line
    CHECK(consideration_response(c, 50) == doctest::Approx(1.0f));   // the jump takes the earlier point at x
    CHECK(consideration_response(c, 51) == doctest::Approx(0.395f)); // just after the jump
    CHECK(consideration_response(c, 70) == doctest::Approx(0.3f));
    CHECK(consideration_response(c, 100) == doctest::Approx(0.2f));  // after the last point
    c.invert = true;
    CHECK(consideration_response(c, 100) == doctest::Approx(0.8f));
    c.invert = false;
    c.points = {{0.5f, 0.9f}}; // fewer than two points: linear
    CHECK(consideration_response(c, 30) == doctest::Approx(0.3f));
    std::vector<std::array<float, 2>> messy{{0.9f, 2.0f}, {std::nanf(""), 0.5f}, {-1.0f, 0.3f}, {0.4f, 0.6f}};
    tidy_curve_points(messy);
    REQUIRE(messy.size() == 3);
    CHECK(messy[0] == std::array<float, 2>{0.0f, 0.3f});
    CHECK(messy[1] == std::array<float, 2>{0.4f, 0.6f});
    CHECK(messy[2] == std::array<float, 2>{0.9f, 1.0f});
    // A reversed range (max < min) counts down.
    Consideration r;
    r.min = 10;
    r.max = 0;
    CHECK(consideration_response(r, 2.5) == doctest::Approx(0.75f));

    // No considerations: the weight. One: the plain product. More: compensated upwards.
    CHECK(combine_considerations(nullptr, 0, 0.7f) == doctest::Approx(0.7f));
    const float one[] = {0.5f};
    CHECK(combine_considerations(one, 1, 1.0f) == doctest::Approx(0.5f));
    const float two[] = {0.5f, 0.5f};
    // mod = 0.5: each 0.5 -> 0.5 + 0.5*0.5*0.5 = 0.625; 0.625^2 = 0.390625 (plain product 0.25).
    CHECK(combine_considerations(two, 2, 1.0f) == doctest::Approx(0.390625f));
    const float zero[] = {1.0f, 0.0f, 1.0f};
    CHECK(combine_considerations(zero, 3, 2.0f) == 0.0f); // a zero vetoes
    const float ones[] = {1.0f, 1.0f, 1.0f, 1.0f};
    CHECK(combine_considerations(ones, 4, 2.0f) == doctest::Approx(2.0f));
    CHECK(combine_considerations(ones, 4, -1.0f) == 0.0f);
}

TEST_CASE("ai: utility composites pick the best child, keep it with momentum and fall through") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"heal", "fight", "idle"}) rec.install(ai, n);
    const Entity e = actor(s);
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "momentum": 0.25, "children": [
        {"type": "action", "action": "heal", "utility": {"considerations": [
            {"key": "health", "min": 0, "max": 100, "invert": true}]}},
        {"type": "action", "action": "fight", "utility": {"considerations": [
            {"key": "threat", "min": 0, "max": 1}]}},
        {"type": "action", "action": "idle", "utility": {"weight": 0.05}}]}})"));
    for (const char* n : {"heal", "fight", "idle"}) rec.result[n] = NodeStatus::Running;
    Blackboard* bb = ai.blackboard(s, e);
    REQUIRE(bb);
    bb->set("health", 90.0); // heal 0.1
    bb->set("threat", 0.6);  // fight 0.6
    ai.update(s, 0.1f);
    CHECK(rec.calls["fight"] == 1);
    CHECK(rec.calls["heal"] == 0);
    auto d = ai.debug(s, e);
    REQUIRE(d);
    CHECK(d->nodes[0].score == -1.0f);
    CHECK(d->nodes[1].score == doctest::Approx(0.1f));
    CHECK(d->nodes[2].score == doctest::Approx(0.6f));
    CHECK(d->nodes[3].score == doctest::Approx(0.05f));

    // Heal now scores 0.65 against fight's 0.6: momentum (0.6 * 1.25 = 0.75) keeps fighting.
    bb->set("health", 35.0);
    ai.update(s, 0.1f);
    CHECK(rec.calls["fight"] == 2);
    CHECK(rec.aborts["fight"] == 0);
    // Heal pulls clearly ahead (0.9): fight is aborted before heal starts.
    bb->set("health", 10.0);
    ai.update(s, 0.1f);
    CHECK(rec.aborts["fight"] == 1);
    CHECK(rec.firsts["heal"] == 1);

    // The chosen child fails: the next best runs in the same tick.
    rec.result["heal"] = NodeStatus::Failure;
    ai.update(s, 0.1f);
    CHECK(rec.firsts["fight"] == 2);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Running);

    // A missing input scores 0 and is never chosen; when everything else fails the idle option runs.
    bb->erase("threat");
    rec.result["fight"] = NodeStatus::Failure;
    ai.update(s, 0.1f);
    CHECK(rec.calls["idle"] == 1);
    CHECK(ai.debug(s, e)->nodes[2].score == 0.0f);

    // Nothing scores above zero: the composite fails.
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "children": [
        {"type": "action", "action": "fight", "utility": {"considerations": [{"key": "threat"}]}}]}})"));
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Failure);
}

TEST_CASE("ai: utility re-scoring interval and distance considerations") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"near", "far"}) rec.install(ai, n);
    const Entity e = actor(s);
    const Entity enemy = actor(s, {3, 0, 4}, "Enemy"); // 5 m away
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "seconds": 0.5, "momentum": 0, "children": [
        {"type": "action", "action": "near", "utility": {"considerations": [
            {"key": "enemy", "input": "distance", "min": 0, "max": 10, "invert": true}]}},
        {"type": "action", "action": "far", "utility": {"considerations": [
            {"key": "enemy", "input": "distance", "curve": "step", "min": 0, "max": 10, "midpoint": 0.6}]}}]}})"));
    rec.result["near"] = rec.result["far"] = NodeStatus::Running;
    ai.blackboard(s, e)->set("enemy", enemy);
    ai.update(s, 0.1f);
    CHECK(rec.calls["near"] == 1);
    CHECK(ai.debug(s, e)->nodes[1].score == doctest::Approx(0.5f));
    // The enemy moves away (8 m): "far" wins, but only once the 0.5 s interval has passed.
    s.world().get<Transform>(enemy)->position = {0, 0, 8};
    ai.update(s, 0.1f);
    ai.update(s, 0.1f);
    CHECK(rec.calls["far"] == 0);
    CHECK(rec.calls["near"] == 3);
    ai.update(s, 0.2f);
    ai.update(s, 0.1f);
    CHECK(rec.calls["far"] >= 1);
    CHECK(rec.aborts["near"] == 1);
    // A destroyed entity cannot be measured to: both options score 0 and the tree fails.
    s.destroy(enemy);
    ai.update(s, 0.6f);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Failure);
    CHECK(rec.aborts["far"] == 1);
}

TEST_CASE("ai: utility trees round-trip through tree_to_json and reject bad considerations") {
    const auto t = tree(R"({"root": {"type": "utility", "momentum": 0.3, "seconds": 0.25, "children": [
        {"type": "wait", "seconds": 1, "utility": {"weight": 0.5, "considerations": [
            {"key": "hunger", "curve": "power", "exponent": 3, "min": 0, "max": 10},
            {"key": "enemy", "input": "distance", "curve": "logistic", "steepness": 8, "midpoint": 0.4,
             "min": 2, "max": 20, "invert": true},
            {"key": "ammo", "curve": "points", "points": [[0.6, 1], [0, 0], [0.2, 0.9]], "smooth": true, "max": 30}]}},
        {"type": "succeed"}]}})");
    REQUIRE(t->nodes().size() == 3);
    CHECK(t->nodes()[0].type == NodeType::Utility);
    CHECK(t->nodes()[0].momentum == doctest::Approx(0.3f));
    const Node& w = t->nodes()[1];
    CHECK(w.utility_weight == doctest::Approx(0.5f));
    REQUIRE(w.considerations.size() == 3);
    CHECK(w.considerations[2].curve == ResponseCurve::Points);
    REQUIRE(w.considerations[2].points.size() == 3);
    CHECK(w.considerations[2].points[0][0] == 0.0f); // sorted on load
    CHECK(w.considerations[2].smooth);
    CHECK(w.considerations[2].points[2][0] == doctest::Approx(0.6f));
    CHECK(w.considerations[0].curve == ResponseCurve::Power);
    CHECK(w.considerations[1].input == ConsiderationInput::Distance);
    CHECK(w.considerations[1].invert);
    auto j = tree_to_json(t->nodes(), t->defaults());
    REQUIRE(j);
    auto back = BehaviorTree::from_json(*j, "back");
    REQUIRE(back);
    REQUIRE((*back)->nodes().size() == 3);
    CHECK((*back)->nodes()[0].momentum == doctest::Approx(0.3f));
    CHECK((*back)->nodes()[0].seconds == doctest::Approx(0.25f));
    CHECK((*back)->nodes()[1].considerations == w.considerations);
    CHECK((*back)->nodes()[1].utility_weight == doctest::Approx(0.5f));
    CHECK((*back)->nodes()[2].considerations.empty());

    const char* bad[] = {
        R"({"root": {"type": "utility"}})",
        R"({"root": {"type": "succeed", "utility": 3}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"min": 0}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "cubic"}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "input": "mood"}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "min": 4, "max": 4}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "points"}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "points", "points": [[0, 0]]}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "points", "points": [[0, 0], [1]]}]}}})",
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "points", "points": [[0, 0], "x"]}]}}})",
        // Finite doubles that overflow to infinite floats (ADR-1318).
        R"({"root": {"type": "succeed", "utility": {"considerations": [{"key": "a", "curve": "points", "points": [[0, 0], [1, 1e39]]}]}}})",
    };
    for (const char* b : bad) CHECK_FALSE(BehaviorTree::parse(b).ok());
}

TEST_CASE("ai: tagged-entity candidates and the angle test (ADR-1190)") {
    auto parsed = query_from_json(json::parse(R"({"generator": "tagged", "tag": "Cover", "radius": 20,
        "tests": [{"test": "angle", "from": "enemy", "toward": "self", "min": 60, "prefer": "far"}]})").value());
    REQUIRE(parsed);
    CHECK(parsed->generator == QueryGenerator::Tagged);
    CHECK(parsed->tests[0].kind == QueryTestKind::Angle);
    CHECK(parsed->tests[0].toward == "self");
    json::Value back = json::Value::object();
    query_to_json(*parsed, back);
    auto again = query_from_json(back);
    REQUIRE(again);
    CHECK(*again == *parsed);
    CHECK_FALSE(query_from_json(json::parse(R"({"generator": "tagged"})").value()));
    CHECK_FALSE(query_from_json(json::parse(R"({"tests": [{"test": "angle", "max": 200}]})").value()));

    // Self at the origin, enemy at x = 10: points beside the enemy flank it, the one between does not.
    QueryWorld w;
    w.self = {0, 0, 0};
    w.resolve = [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "enemy") return math::Vec3{10, 0, 0};
        return std::nullopt;
    };
    w.tagged = [](std::string_view tag) {
        CHECK(tag == "Cover");
        return std::vector<math::Vec3>{{5, 0, 0}, {10, 0, 6}, {14, 0, 0}, {50, 0, 0}};
    };
    EnvQuery q = *parsed;
    q.project = false;
    QueryResult r = run_query(q, w);
    CHECK(r.error.empty());
    CHECK(r.generated == 3);     // (50, 0, 0) is outside the radius
    REQUIRE(r.items.size() == 2); // (5, 0, 0) is at 0 degrees, straight toward self
    CHECK(r.items.front().position.x == doctest::Approx(14)); // behind the enemy: 180 degrees, preferred far
    CHECK(r.items.back().position.z == doctest::Approx(6));   // 90 degrees
    CHECK(query_candidates(q, {0, 0, 0}, {{3, 0, 0}, {1, 0, 0}}).front().x == doctest::Approx(1)); // nearest first

    q.tests[0].toward = "missing";
    CHECK_FALSE(run_query(q, w).error.empty());
}

TEST_CASE("ai: the tagged generator reads TagsComponent entities (ADR-1190)") {
    Scene s;
    gameplay::register_framework_components();
    const Entity a = s.create("CoverA");
    s.world().add<gameplay::TagsComponent>(a).tags = "Cover.Low";
    s.world().get<Transform>(a)->position = {3, 0, 0};
    const Entity b = s.create("Crate");
    s.world().add<gameplay::TagsComponent>(b).tags = "Prop";
    s.world().get<Transform>(b)->position = {1, 0, 0};
    AiSystem ai;
    auto parsed = query_from_json(json::parse(R"({"generator": "tagged", "tag": "Cover", "project": false})").value());
    REQUIRE(parsed);
    const Entity self = s.create("Self");
    const QueryResult r = ai.query(s, self, *parsed);
    REQUIRE(r.items.size() == 1);
    CHECK(r.items[0].position.x == doctest::Approx(3));
}

TEST_CASE("ai: smooth points curves pass through every point and never overshoot (ADR-1232)") {
    Consideration c;
    c.curve = ResponseCurve::Points;
    c.smooth = true;
    // A bell: rises to a peak at 0.5, a plateau from 0.7 to 0.8, then falls.
    c.points = {{0.0f, 0.0f}, {0.2f, 0.3f}, {0.5f, 1.0f}, {0.7f, 0.6f}, {0.8f, 0.6f}, {1.0f, 0.0f}};
    for (const auto& p : c.points) CHECK(consideration_response(c, p[0]) == doctest::Approx(p[1]).epsilon(1e-5));
    // Between two points the curve stays inside their y range (no overshoot past the peak or below the plateau).
    for (std::size_t i = 1; i < c.points.size(); ++i) {
        const float lo = std::min(c.points[i - 1][1], c.points[i][1]), hi = std::max(c.points[i - 1][1], c.points[i][1]);
        float prev = c.points[i - 1][1];
        const bool rising = c.points[i][1] >= c.points[i - 1][1];
        for (int k = 1; k <= 50; ++k) {
            const double x = c.points[i - 1][0] + (c.points[i][0] - c.points[i - 1][0]) * (k / 50.0);
            const float y = consideration_response(c, x);
            CHECK(y >= lo - 1e-5f);
            CHECK(y <= hi + 1e-5f);
            CHECK((rising ? y >= prev - 1e-5f : y <= prev + 1e-5f)); // monotone on each segment
            prev = y;
        }
    }
    CHECK(consideration_response(c, 0.75) == doctest::Approx(0.6f)); // the plateau stays flat
    // Smooth: no kink at a middle point (left and right slopes agree), unlike the straight lines.
    const double e = 1e-4;
    const double left = (curve_points_value(c.points, true, 0.2) - curve_points_value(c.points, true, 0.2 - e)) / e;
    const double right = (curve_points_value(c.points, true, 0.2 + e) - curve_points_value(c.points, true, 0.2)) / e;
    CHECK(left == doctest::Approx(right).epsilon(0.01));
    const double lline = (curve_points_value(c.points, false, 0.2) - curve_points_value(c.points, false, 0.2 - e)) / e;
    const double rline = (curve_points_value(c.points, false, 0.2 + e) - curve_points_value(c.points, false, 0.2)) / e;
    CHECK(std::fabs(lline - rline) > 0.5);
    // Two points: the same straight line. A jump (equal x) still jumps. Flat outside the points.
    c.points = {{0.2f, 0.1f}, {0.6f, 0.9f}};
    CHECK(consideration_response(c, 0.4) == doctest::Approx(0.5f));
    c.points = {{0.0f, 0.0f}, {0.5f, 1.0f}, {0.5f, 0.2f}, {1.0f, 0.4f}};
    CHECK(consideration_response(c, 0.5) == doctest::Approx(1.0f));
    CHECK(consideration_response(c, 0.5001) == doctest::Approx(0.2f).epsilon(0.01));
    for (int k = 0; k <= 100; ++k) {
        const float y = consideration_response(c, k / 100.0);
        CHECK(y >= 0.0f);
        CHECK(y <= 1.0f);
    }
    c.points = {{0.3f, 0.2f}, {0.6f, 0.7f}, {0.9f, 0.4f}};
    CHECK(consideration_response(c, 0.1) == doctest::Approx(0.2f));
    CHECK(consideration_response(c, 1.0) == doctest::Approx(0.4f));
    c.invert = true;
    CHECK(consideration_response(c, 0.6) == doctest::Approx(0.3f));
}

TEST_CASE("ai: the facing test keeps points in front of or behind an entity (ADR-1233)") {
    auto parsed = query_from_json(json::parse(R"({"generator": "ring", "radius": 6, "rings": 1, "per_ring": 8, "project": false,
        "tests": [{"test": "facing", "from": "guard", "min": 120, "prefer": "far"}]})").value());
    REQUIRE(parsed);
    CHECK(parsed->tests[0].kind == QueryTestKind::Facing);
    json::Value back = json::Value::object();
    query_to_json(*parsed, back);
    auto again = query_from_json(back);
    REQUIRE(again);
    CHECK(*again == *parsed);
    CHECK(query_summary(*parsed).find("faces") != std::string::npos);
    CHECK_FALSE(query_from_json(json::parse(R"({"tests": [{"test": "facing", "max": 190}]})").value()));

    // The guard stands at the origin facing +X; points behind it (x < 0) pass.
    QueryWorld w;
    w.self = {0, 0, 0};
    w.resolve = [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "guard" || k == "self") return math::Vec3{0, 0, 0};
        if (k == "spot") return math::Vec3{1, 0, 1};
        return std::nullopt;
    };
    w.facing = [](std::string_view k) -> std::optional<math::Vec3> {
        if (k == "guard") return math::Vec3{1, 0.5f, 0}; // height is ignored
        return std::nullopt;
    };
    EnvQuery q = *parsed;
    QueryResult r = run_query(q, w);
    CHECK(r.error.empty());
    REQUIRE(r.items.size() == 3); // 135, 180 and 225 (= 135) degrees of the eight on the ring
    for (const QueryItem& it : r.items) CHECK(it.position.x < -3.0f);
    CHECK(r.items.front().position.x == doctest::Approx(-6)); // straight behind scores best (far)
    // A key that holds a position has no facing.
    q.tests[0].from = "spot";
    CHECK(run_query(q, w).error.find("facing") != std::string::npos);
    // Without a facing callback the test passes at 0 degrees.
    QueryWorld plain = w;
    plain.facing = nullptr;
    q.tests[0].from = "guard";
    q.tests[0].min = 0;
    q.tests[0].max = 10;
    CHECK(run_query(q, plain).items.size() == 9);

    // Through the AI system: an entity's +Z, turned by its rotation.
    Scene s;
    AiSystem ai;
    const Entity self = s.create("Self");
    s.world().get<Transform>(self)->rotation = math::Quat::axis_angle({0, 1, 0}, std::numbers::pi_v<float> * 0.5f); // +Z -> +X
    auto front = query_from_json(json::parse(R"({"generator": "ring", "radius": 6, "rings": 1, "per_ring": 8, "project": false,
        "tests": [{"test": "facing", "max": 30}]})").value());
    REQUIRE(front);
    const QueryResult f = ai.query(s, self, *front);
    REQUIRE(f.items.size() == 2); // the ring's centre (on top of self: 0 degrees) and the point ahead
    CHECK(f.items[1].position.x == doctest::Approx(6).epsilon(0.01));
    CHECK(std::fabs(f.items[1].position.z) < 0.01f);
}

TEST_CASE("ai: utility considerations read attributes, tags and the angle to a key (ADR-1592)") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"heal", "flee", "face"}) rec.install(ai, n);
    const Entity e = actor(s);                          // faces +Z
    const Entity enemy = actor(s, {4, 0, 4}, "Enemy"); // 45 degrees to the right
    gameplay::set_attribute_base(s, e, "health", 80);
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "momentum": 0, "children": [
        {"type": "action", "action": "heal", "utility": {"considerations": [
            {"key": "health", "input": "attribute", "min": 0, "max": 100, "invert": true}]}},
        {"type": "action", "action": "flee", "utility": {"considerations": [
            {"key": "Status.Scared", "input": "tag"}]}},
        {"type": "action", "action": "face", "utility": {"considerations": [
            {"key": "enemy", "input": "angle", "min": 0, "max": 180}]}}]}})"));
    rec.result["heal"] = rec.result["flee"] = rec.result["face"] = NodeStatus::Running;
    ai.blackboard(s, e)->set("enemy", enemy);
    ai.update(s, 0.1f);
    auto d = ai.debug(s, e);
    REQUIRE(d);
    CHECK(d->nodes[1].score == doctest::Approx(0.2f));  // 80 health, inverted
    CHECK(d->nodes[2].score == doctest::Approx(0.0f));  // not scared
    CHECK(d->nodes[3].score == doctest::Approx(0.25f)); // 45 of 180 degrees
    CHECK(rec.calls["face"] == 1);
    // Hurt, scared and the enemy behind: each input follows the entity's own state.
    gameplay::set_attribute_base(s, e, "health", 10);
    CHECK(gameplay::add_tag(s, e, "Status.Scared.Badly"));
    s.world().get<Transform>(enemy)->position = {0, 0, -5};
    ai.update(s, 0.1f);
    d = ai.debug(s, e);
    CHECK(d->nodes[1].score == doctest::Approx(0.9f));
    CHECK(d->nodes[2].score == doctest::Approx(1.0f)); // hierarchical tag match
    CHECK(d->nodes[3].score == doctest::Approx(1.0f)); // dead behind
    CHECK(rec.calls["flee"] == 1);
    // A missing attribute or target scores 0, as a missing blackboard key does.
    ai.blackboard(s, e)->erase("enemy");
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "children": [
        {"type": "action", "action": "heal", "utility": {"considerations": [{"key": "mana", "input": "attribute"}]}},
        {"type": "action", "action": "face", "utility": {"considerations": [{"key": "enemy", "input": "angle"}]}}]}})"));
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->last_root == NodeStatus::Failure);
    // The new inputs round-trip and an unknown one names all five.
    const auto t = tree(R"({"root": {"type": "utility", "children": [{"type": "succeed", "utility": {"considerations": [
        {"key": "health", "input": "attribute"}, {"key": "Status", "input": "tag"}, {"key": "enemy", "input": "angle"}]}}]}})");
    auto j = tree_to_json(t->nodes(), t->defaults());
    REQUIRE(j);
    auto back = BehaviorTree::from_json(*j, "back");
    REQUIRE(back);
    REQUIRE((*back)->nodes()[1].considerations.size() == 3);
    CHECK((*back)->nodes()[1].considerations[0].input == ConsiderationInput::Attribute);
    CHECK((*back)->nodes()[1].considerations[1].input == ConsiderationInput::Tag);
    CHECK((*back)->nodes()[1].considerations[2].input == ConsiderationInput::Angle);
    auto bad = json::parse(R"({"root": {"type": "utility", "children": [{"type": "succeed", "utility": {"considerations": [{"key": "x", "input": "mood"}]}}]}})");
    REQUIRE(bad);
    auto r = BehaviorTree::from_json(*bad, "bad");
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("attribute, tag, angle or time_since") != std::string::npos);
}

TEST_CASE("ai: time_since considerations score how long ago a key changed (ADR-1593)") {
    Blackboard b;
    b.set_clock(2.0);
    b.set("alarm", true);
    b.set_clock(5.0);
    b.set("alarm", true); // same value: not a change
    CHECK(b.changed_at("alarm") == doctest::Approx(2.0));
    b.set("alarm", false);
    CHECK(b.changed_at("alarm") == doctest::Approx(5.0));
    b.set("a_first", 1.0); // inserted before: times stay with their keys
    CHECK(b.changed_at("alarm") == doctest::Approx(5.0));
    CHECK(b.changed_at("a_first") == doctest::Approx(5.0));
    CHECK(b.erase("a_first"));
    CHECK(b.changed_at("alarm") == doctest::Approx(5.0));
    CHECK_FALSE(b.changed_at("missing"));

    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"search", "idle"}) rec.install(ai, n);
    const Entity e = actor(s);
    // Search hard right after the noise and give up over ten seconds.
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "momentum": 0, "children": [
        {"type": "action", "action": "search", "utility": {"considerations": [
            {"key": "noise_at", "input": "time_since", "min": 0, "max": 10, "invert": true}]}},
        {"type": "action", "action": "idle", "utility": {"weight": 0.3}}]}})"));
    rec.result["search"] = rec.result["idle"] = NodeStatus::Running;
    ai.update(s, 1.0f);
    CHECK(rec.calls["idle"] == 1); // no noise yet: search scores 0
    ai.blackboard(s, e)->set("noise_at", math::Vec3{3, 0, 0});
    ai.update(s, 1.0f);
    CHECK(ai.debug(s, e)->nodes[1].score == doctest::Approx(0.9f)); // heard one update ago
    CHECK(rec.calls["search"] == 1);
    for (int i = 0; i < 7; ++i) ai.update(s, 1.0f);
    CHECK(ai.debug(s, e)->nodes[1].score == doctest::Approx(0.2f));
    CHECK(rec.calls["idle"] >= 2); // the old noise lost to idling
    ai.blackboard(s, e)->set("noise_at", math::Vec3{0, 0, 5}); // a new noise: fresh again
    ai.update(s, 1.0f);
    CHECK(ai.debug(s, e)->nodes[1].score == doctest::Approx(0.9f));
}

TEST_CASE("ai: attribute and tag considerations read another entity through a key (ADR-1594)") {
    Scene s;
    AiSystem ai;
    Recorder rec;
    for (const char* n : {"finish", "wait"}) rec.install(ai, n);
    const Entity e = actor(s);
    const Entity enemy = actor(s, {2, 0, 0}, "Enemy");
    gameplay::set_attribute_base(s, enemy, "health", 75);
    gameplay::set_attribute_base(s, e, "health", 5); // its own health must not be read
    ai.set_tree(s, e, tree(R"({"root": {"type": "utility", "momentum": 0, "children": [
        {"type": "action", "action": "finish", "utility": {"considerations": [
            {"key": "target:health", "input": "attribute", "min": 0, "max": 100, "invert": true},
            {"key": "target:Status.Stunned", "input": "tag"}]}},
        {"type": "action", "action": "wait", "utility": {"weight": 0.1}}]}})"));
    rec.result["finish"] = rec.result["wait"] = NodeStatus::Running;
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->nodes[1].score == 0.0f); // no target yet
    ai.blackboard(s, e)->set("target", enemy);
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->nodes[1].score == 0.0f); // not stunned
    CHECK(gameplay::add_tag(s, enemy, "Status.Stunned"));
    ai.update(s, 0.1f);
    const float both = ai.debug(s, e)->nodes[1].score;
    CHECK(both > 0.25f);
    CHECK(both < 0.5f); // 0.25 from the enemy's 75 health, compensated for two considerations
    CHECK(rec.calls["finish"] == 1);
    s.destroy(enemy);
    ai.update(s, 0.1f);
    CHECK(ai.debug(s, e)->nodes[1].score == 0.0f);
}

TEST_CASE("ai: perception shares a parallel batch with animation pose evaluation, with the serial result (L2, ADR-2618)") {
    // Animated guards walk their hips along +X while perceiving each other through a wall.
    // Pose evaluation reads Transforms and writes only animator state; perception reads
    // Transforms and physics rays; both run in one batch, and the poses are written after it.
    const auto make_set = [] {
        auto set = std::make_shared<animation::AnimationSet>();
        set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {.translation = {0, 1, 0}}});
        animation::Clip move{.name = "Move", .duration = 1.0f};
        animation::Channel ch{.node = 0, .path = animation::Path::Translation,
                              .interpolation = animation::Interpolation::Linear, .times = {0, 1}};
        ch.values = {0, 1, 0, 3, 1, 0};
        move.channels.push_back(ch);
        set->clips.push_back(move);
        return set;
    };
    struct Outcome {
        std::vector<float> hips;
        std::vector<std::uint64_t> targets;
        std::vector<std::vector<std::string>> batches;
        std::uint64_t parallel_batches{0};
        std::vector<std::string> diagnostics;
    };
    const auto run = [&](jobs::JobSystem* js) {
        auto world = physics::PhysicsWorld::create({});
        REQUIRE(world.ok());
        Scene s;
        const Uuid model = Uuid::generate();
        animation::AnimationSystem anim({.jobs = js});
        anim.add_set(model, make_set());
        AiSystem ai;
        gameplay::Simulation sim;
        sim.jobs = js;
        physics::add_physics_systems(sim, *world.value());
        animation::add_animation_systems(sim, anim);
        add_ai_systems(sim, ai);
        std::vector<Entity> guards, hips;
        for (int i = 0; i < 24; ++i) {
            const float z = static_cast<float>(i % 6) * 2.0f, x = static_cast<float>(i / 6) * 4.0f;
            const Entity g = actor(s, {x, 0, z}, "Guard");
            auto& a = s.world().add<animation::AnimatorComponent>(g);
            a.model = model;
            a.clip = "Move";
            a.speed = 0.5f + 0.05f * static_cast<float>(i);
            const Entity h = s.create("Hips", g);
            PerceptionComponent pc;
            pc.sight_range = 30;
            pc.fov = 360;
            pc.target_mask = 0b1;
            s.world().add<PerceptionComponent>(g, pc);
            s.world().add<PerceptibleComponent>(h, PerceptibleComponent{.team = 0b1});
            guards.push_back(g);
            hips.push_back(h);
        }
        box(s, {6, 1, 5}, {0.5f, 4, 20});
        for (int f = 0; f < 90; ++f) sim.tick(s, 1.0f / 60.0f);
        Outcome o;
        for (const Entity h : hips) {
            const math::Vec3 p = s.world().get<Transform>(h)->position;
            o.hips.insert(o.hips.end(), {p.x, p.y, p.z});
        }
        for (const Entity g : guards) o.targets.push_back(ai.blackboard(s, g)->entity("target").bits());
        o.batches = sim.schedule_batches(gameplay::Phase::Update);
        o.parallel_batches = sim.parallel_batches();
        o.diagnostics = sim.schedule_diagnostics();
        return o;
    };
    const Outcome serial = run(nullptr);
    jobs::JobSystem workers(2);
    const Outcome parallel = run(&workers);
    const std::vector<std::string> shared{"animation.evaluate", "ai.perceive"};
    CHECK(std::find(parallel.batches.begin(), parallel.batches.end(), shared) != parallel.batches.end());
    CHECK(parallel.parallel_batches >= 90);
    for (const auto& d : parallel.diagnostics) FAIL_CHECK(d);
    CHECK(parallel.hips == serial.hips);
    CHECK(parallel.targets == serial.targets);
    // The clips moved the hips and the guards saw someone.
    CHECK(serial.hips[0] > 0.5f);
    CHECK(std::count(serial.targets.begin(), serial.targets.end(), scene::Entity{}.bits()) == 0);
}

// ---- smart objects (ADR-2683) ----

namespace {
Entity smart_object(Scene& s, math::Vec3 p, std::string activity, std::vector<math::Vec3> slots = {}) {
    const Entity e = actor(s, p, "Bench");
    SmartObjectComponent so;
    so.activity = std::move(activity);
    so.slots = std::move(slots);
    s.world().add<SmartObjectComponent>(e, so);
    return e;
}
} // namespace

TEST_CASE("ai: smart-object slots are reserved nearest first, one user each (ADR-2683)") {
    Scene s;
    AiSystem ai;
    const Entity bench = smart_object(s, {10, 0, 0}, "sit", {{-1, 0, 0}, {1, 0, 0}});
    const Entity far_chair = smart_object(s, {30, 0, 0}, "sit");
    (void)smart_object(s, {0, 0, 0}, "cover"); // another activity is never picked
    const Entity a = actor(s, {0, 0, 0}, "A"), b = actor(s, {0, 0, 0}, "B"), c = actor(s, {0, 0, 0}, "C"),
                 d = actor(s, {0, 0, 0}, "D");

    auto ra = ai.reserve_smart_object(s, a, "sit");
    REQUIRE(ra);
    CHECK(ra->object == bench);
    CHECK(ra->slot == 0);
    CHECK(ra->position.x == doctest::Approx(9.0f));
    // Reserving again keeps the same slot instead of taking a second one.
    auto again = ai.reserve_smart_object(s, a, "sit");
    REQUIRE(again);
    CHECK(again->slot == 0);
    auto rb = ai.reserve_smart_object(s, b, "sit");
    REQUIRE(rb);
    CHECK(rb->object == bench);
    CHECK(rb->slot == 1);
    // The bench is full: C gets the far chair, unless it only looks within 20 m.
    CHECK_FALSE(ai.reserve_smart_object(s, c, "sit", 20.0f));
    auto rc = ai.reserve_smart_object(s, c, "sit");
    REQUIRE(rc);
    CHECK(rc->object == far_chair);
    CHECK_FALSE(ai.reserve_smart_object(s, d, "sit"));
    CHECK_FALSE(ai.reserve_smart_object(s, d, ""));
    CHECK_FALSE(ai.reserve_smart_object_slot(s, d, bench, 1)); // held by B
    CHECK_FALSE(ai.reserve_smart_object_slot(s, d, bench, 2)); // no such slot

    const auto slots = ai.smart_object_slots(s, bench);
    REQUIRE(slots.size() == 2);
    CHECK(slots[0].state == SlotState::Reserved);
    CHECK(slots[0].user == a);
    CHECK(slots[1].user == b);
    CHECK(ai.smart_object_reservation(s, b)->slot == 1);
    CHECK(slot_state_name(SlotState::Cooling) == "cooling");

    // Releasing frees the slot for the next user.
    CHECK(ai.release_smart_object(s, b));
    CHECK_FALSE(ai.release_smart_object(s, b));
    CHECK_FALSE(ai.smart_object_reservation(s, b));
    CHECK(ai.reserve_smart_object_slot(s, d, bench, 1));
    CHECK(ai.smart_object_reservation(s, d)->object == bench);
    ai.update(s, 0.1f);
    CHECK(ai.stats().reservations == 3);
}

TEST_CASE("ai: smart-object slots follow the object, cool down, expire and free when users die (ADR-2683)") {
    Scene s;
    AiSystem ai;
    const Entity chair = smart_object(s, {5, 0, 0}, "sit");
    auto& so = *s.world().get<SmartObjectComponent>(chair);
    so.cooldown = 1.0f;
    so.reservation_time = 3.0f;
    const Entity a = actor(s, {}, "A"), b = actor(s, {}, "B");
    REQUIRE(ai.reserve_smart_object(s, a, "sit"));

    // The claim reports where the slot is now.
    s.world().get<Transform>(chair)->position = {6, 0, 0};
    CHECK(ai.smart_object_reservation(s, a)->position.x == doctest::Approx(6.0f));

    // Released: cooling for a second, then free.
    CHECK(ai.release_smart_object(s, a));
    CHECK(ai.smart_object_slots(s, chair)[0].state == SlotState::Cooling);
    CHECK_FALSE(ai.reserve_smart_object(s, b, "sit"));
    ai.update(s, 0.6f);
    CHECK_FALSE(ai.reserve_smart_object(s, b, "sit"));
    ai.update(s, 0.6f);
    REQUIRE(ai.reserve_smart_object(s, b, "sit"));

    // Held longer than reservation_time: it expires (and cools down).
    ai.update(s, 2.0f);
    CHECK(ai.smart_object_reservation(s, b));
    ai.update(s, 1.1f);
    CHECK_FALSE(ai.smart_object_reservation(s, b));
    CHECK(ai.smart_object_slots(s, chair)[0].state == SlotState::Cooling);
    ai.update(s, 1.1f);
    CHECK(ai.smart_object_slots(s, chair)[0].state == SlotState::Free);

    // A user that dies gives its slot back; disabling the object ends reservations.
    so.cooldown = 0.0f;
    so.reservation_time = 0.0f;
    REQUIRE(ai.reserve_smart_object(s, a, "sit"));
    s.destroy(a);
    ai.update(s, 0.1f);
    CHECK(ai.smart_object_slots(s, chair)[0].state == SlotState::Free);
    REQUIRE(ai.reserve_smart_object(s, b, "sit"));
    so.enabled = false;
    ai.update(s, 0.1f);
    CHECK_FALSE(ai.smart_object_reservation(s, b));
    CHECK(ai.smart_object_slots(s, chair)[0].state == SlotState::Disabled);
    CHECK_FALSE(ai.reserve_smart_object(s, b, "sit"));
    so.enabled = true;
    REQUIRE(ai.reserve_smart_object(s, b, "sit"));
    s.destroy(chair);
    ai.update(s, 0.1f);
    CHECK_FALSE(ai.smart_object_reservation(s, b));
    CHECK(ai.smart_object_slots(s, chair).empty());
    CHECK(ai.stats().reservations == 0);
}

TEST_CASE("ai: reserving another activity gives up the old slot (ADR-2683)") {
    Scene s;
    AiSystem ai;
    const Entity chair = smart_object(s, {2, 0, 0}, "sit");
    const Entity bench = smart_object(s, {4, 0, 0}, "work");
    const Entity a = actor(s, {}, "A"), b = actor(s, {}, "B");
    REQUIRE(ai.reserve_smart_object(s, a, "sit"));
    REQUIRE(ai.reserve_smart_object(s, a, "work"));
    CHECK(ai.smart_object_reservation(s, a)->object == bench);
    auto rb = ai.reserve_smart_object(s, b, "sit");
    REQUIRE(rb);
    CHECK(rb->object == chair);
    // An object is not its own user; non-finite slot positions are skipped.
    CHECK_FALSE(ai.reserve_smart_object_slot(s, chair, chair, 0));
    s.world().get<SmartObjectComponent>(bench)->slots = {{std::numeric_limits<float>::quiet_NaN(), 0, 0}};
    ai.update(s, 0.1f);
    CHECK_FALSE(ai.smart_object_reservation(s, a)); // the claim has no valid position now
}

TEST_CASE("ai: reserve_object and release_object nodes drive a sit-down behaviour (ADR-2683)") {
    Scene s;
    AiSystem ai;
    const Entity bench = smart_object(s, {3, 0, 0}, "sit", {{0, 0, -1}, {0, 0, 1}});
    const auto t = tree(R"({"root": {"type": "sequence", "children": [
        {"type": "reserve_object", "activity": "sit", "key": "seat", "radius": 10},
        {"type": "move_to", "key": "seat", "acceptance": 0.05, "speed": 100},
        {"type": "wait", "seconds": 0.5},
        {"type": "release_object", "key": "seat"},
        {"type": "set", "key": "rested", "value": true}]}})");
    const Entity a = actor(s, {}, "A"), b = actor(s, {}, "B"), c = actor(s, {}, "C");
    for (Entity e : {a, b, c}) ai.set_tree(s, e, t);
    ai.update(s, 0.1f);
    // Two of the three got a seat (each a different slot); the third found both taken.
    std::vector<Entity> seated, standing;
    for (Entity e : {a, b, c}) (ai.blackboard(s, e)->find("seat_object") ? seated : standing).push_back(e);
    REQUIRE(seated.size() == 2);
    REQUIRE(standing.size() == 1);
    CHECK(std::get<Entity>(*ai.blackboard(s, seated[0])->find("seat_object")) == bench);
    CHECK(std::get<double>(*ai.blackboard(s, seated[0])->find("seat_slot")) !=
          std::get<double>(*ai.blackboard(s, seated[1])->find("seat_slot")));
    CHECK(ai.debug(s, standing[0])->last_root == NodeStatus::Failure);
    CHECK(ai.stats().reservations == 2);
    for (int i = 0; i < 10; ++i) ai.update(s, 0.1f);
    // The first two sat, rested and stood up; the third then got a seat.
    for (Entity e : seated) {
        CHECK(ai.blackboard(s, e)->find("rested"));
        const math::Vec3 p = s.world().get<Transform>(e)->position;
        CHECK(std::fabs(p.x - 3.0f) < 0.1f);
        CHECK(std::fabs(std::fabs(p.z) - 1.0f) < 0.1f);
    }
    CHECK(ai.blackboard(s, standing[0])->find("seat_object"));

    // Parse errors and round-trip.
    CHECK_FALSE(BehaviorTree::parse(R"({"root": {"type": "reserve_object", "key": "k"}})").ok());
    CHECK_FALSE(BehaviorTree::parse(R"({"root": {"type": "reserve_object", "activity": "sit"}})").ok());
    auto j = tree_to_json(t->nodes(), t->defaults());
    REQUIRE(j.ok());
    auto back = BehaviorTree::parse(json::stringify(*j), "again");
    REQUIRE(back.ok());
    CHECK((*back)->nodes()[1].activity == "sit");
    CHECK((*back)->nodes()[1].radius == 10.0f);
    CHECK((*back)->nodes()[4].key == "seat");
    const auto dbg = ai.debug(s, a);
    REQUIRE(dbg);
    CHECK(dbg->nodes[1].label == "reserve_object sit");
}
