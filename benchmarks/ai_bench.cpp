// SPDX-License-Identifier: Apache-2.0
// Gameplay AI benchmarks (ADR-2684): one AiSystem update (perception, then behaviour trees) for
// 500 agents on the navigation benchmark's 60 x 60 m level with 100 obstacles, a built navmesh and
// a physics world for line-of-sight rays. Three workloads:
//   - patrol: every agent perceives (15 m, 120 degrees, line of sight) 20 moving intruders and
//     either chases its target or walks to a random navmesh point and waits;
//   - sliced_query: every agent searches, over and over, for cover hidden from an intruder with
//     a two-ring query time-sliced at 4 candidates a tick (ADR-1167), so every update tests
//     about 2,000 candidates (navmesh projection plus a line-of-sight ray each);
//   - smart_objects: every agent reserves the nearest free seat of 100 two-seat benches
//     (ADR-2683), walks there, sits briefly and releases it.
// Agents have no NavAgent, so move_to moves their transforms straight (the crowd's cost is in
// gamut_bench_navigation); the numbers are the AI's own cost per update.
#include "bench_harness.hpp"

#include "gamut/ai/ai.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"

#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace gamut;

namespace {

constexpr int kAgents = 500;
constexpr int kIntruders = 20;
constexpr int kBenches = 100;
constexpr float kDt = 1.0f / 60.0f;

void level(scene::Scene& s) {
    const scene::Entity floor = s.create("Floor");
    s.world().get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    s.world().add<physics::ColliderComponent>(floor).size = {60, 1, 60};
    for (int i = 0; i < 10; ++i) {
        for (int j = 0; j < 10; ++j) {
            const scene::Entity e = s.create("Obstacle");
            s.world().get<scene::Transform>(e)->position = {-27.0f + 6.0f * static_cast<float>(i), 1,
                                                            -27.0f + 6.0f * static_cast<float>(j)};
            auto& c = s.world().add<physics::ColliderComponent>(e);
            if ((i + j) % 2) {
                c.shape = physics::ColliderComponent::Shape::Cylinder;
                c.radius = 0.8f;
                c.height = 2;
            } else {
                c.size = {3, 2, 0.6f};
            }
        }
    }
}

// A deterministic spread of points over the level (a 2D Halton sequence).
math::Vec3 spread(int i, float y = 0) {
    auto halton = [](int n, int base) {
        float f = 1, r = 0;
        for (; n > 0; n /= base) {
            f /= static_cast<float>(base);
            r += f * static_cast<float>(n % base);
        }
        return r;
    };
    return {-28.0f + 56.0f * halton(i + 1, 2), y, -28.0f + 56.0f * halton(i + 1, 3)};
}

struct World {
    scene::Scene scene;
    std::unique_ptr<physics::PhysicsWorld> physics;
    navigation::NavigationSystem nav;
    gameplay::Simulation sim;
    ai::AiSystem ai;
    std::vector<scene::Entity> agents, intruders;
};

// Builds the level, the navmesh and the physics world, and binds them to the scene.
bool setup(World& w, const char* tree_text, bool perceive) {
    level(w.scene);
    auto pw = physics::PhysicsWorld::create({});
    if (!pw) return false;
    w.physics = std::move(*pw);
    physics::add_physics_systems(w.sim, *w.physics);
    navigation::add_navigation_systems(w.sim, w.nav);
    ai::add_ai_systems(w.sim, w.ai);
    if (!w.nav.build(w.scene).ok()) return false;
    auto tree = ai::BehaviorTree::parse(tree_text, "bench");
    if (!tree) return false;
    for (int i = 0; i < kIntruders; ++i) {
        const scene::Entity e = w.scene.create("Intruder");
        w.scene.world().get<scene::Transform>(e)->position = spread(1000 + i);
        w.scene.world().add<ai::PerceptibleComponent>(e, ai::PerceptibleComponent{.team = 0b10, .height = 1.6f});
        w.intruders.push_back(e);
    }
    for (int i = 0; i < kAgents; ++i) {
        const scene::Entity e = w.scene.create("Agent");
        w.scene.world().get<scene::Transform>(e)->position = spread(i);
        if (perceive) {
            ai::PerceptionComponent pc;
            pc.sight_range = 15;
            pc.fov = 120;
            pc.target_mask = 0b10;
            w.scene.world().add<ai::PerceptionComponent>(e, pc);
        }
        w.ai.set_tree(w.scene, e, *tree);
        if (!perceive) w.ai.blackboard(w.scene, e)->set("target", w.intruders[static_cast<std::size_t>(i % kIntruders)]);
        w.agents.push_back(e);
    }
    w.sim.tick(w.scene, kDt); // binds physics, navigation and AI to the scene and steps once
    return true;
}

// Intruders walk in circles so perception and cover searches see a changing world.
void move_intruders(World& w, int frame) {
    for (std::size_t i = 0; i < w.intruders.size(); ++i) {
        const math::Vec3 c = spread(1000 + static_cast<int>(i));
        const float a = 0.01f * static_cast<float>(frame) + static_cast<float>(i);
        w.scene.world().get<scene::Transform>(w.intruders[i])->position = {c.x + 3 * std::sin(a), 0, c.z + 3 * std::cos(a)};
    }
    w.scene.update_transforms();
}

constexpr const char* kPatrol = R"({"root": {"type": "selector", "reactive": true, "children": [
    {"type": "guard", "key": "target_visible", "op": "true", "child":
        {"type": "move_to", "key": "target", "acceptance": 1.5, "speed": 3}},
    {"type": "sequence", "children": [
        {"type": "random_point", "key": "dest", "radius": 10},
        {"type": "move_to", "key": "dest", "acceptance": 0.5, "speed": 2},
        {"type": "wait", "seconds": 1, "deviation": 0.5}]}]}})";

constexpr const char* kSlicedQuery = R"({"root": {"type": "sequence", "children": [
    {"type": "query", "key": "cover", "radius": 8, "rings": 2, "per_ring": 8, "per_tick": 4, "tests": [
        {"test": "visible", "from": "target", "want": false},
        {"test": "distance", "prefer": "near"}]},
    {"type": "wait", "seconds": 0}]}})";

constexpr const char* kSmartObjects = R"({"root": {"type": "sequence", "children": [
    {"type": "reserve_object", "activity": "sit", "key": "seat", "radius": 0},
    {"type": "move_to", "key": "seat", "acceptance": 0.3, "speed": 4},
    {"type": "wait", "seconds": 0.2},
    {"type": "release_object", "key": "seat"},
    {"type": "wait", "seconds": 0.2}]}})";

} // namespace

int main(int argc, char** argv) {
    bench::Harness h(bench::parse_options(argc, argv));
    physics::register_components();
    navigation::register_components();
    ai::register_components();
    struct Case {
        const char* name;
        const char* tree;
        bool perceive;
        bool benches;
    };
    for (const Case& c : {Case{"ai/patrol_500_agents_perception", kPatrol, true, false},
                          Case{"ai/sliced_cover_query_500_agents", kSlicedQuery, false, false},
                          Case{"ai/smart_objects_500_agents_100_benches", kSmartObjects, false, true}}) {
        if (!h.selected(c.name)) continue;
        World w;
        if (!setup(w, c.tree, c.perceive)) return 2;
        if (c.benches) {
            for (int i = 0; i < kBenches; ++i) {
                const scene::Entity b = w.scene.create("Bench");
                w.scene.world().get<scene::Transform>(b)->position = spread(2000 + i);
                ai::SmartObjectComponent so;
                so.activity = "sit";
                so.slots = {{-0.5f, 0, 0}, {0.5f, 0, 0}};
                so.cooldown = 0.5f;
                w.scene.world().add<ai::SmartObjectComponent>(b, so);
            }
        }
        int frame = 0;
        h.run(c.name, kAgents, [&] {
            move_intruders(w, ++frame);
            w.ai.update(w.scene, kDt);
        });
        if (w.ai.stats().trees != static_cast<std::uint32_t>(kAgents)) return 3;
        if (c.benches && w.ai.stats().reservations == 0) return 4;
    }
    return h.finish();
}
