// SPDX-License-Identifier: Apache-2.0
// Navigation tests (Slice 16): navmesh generation from static colliders (Recast), path/nearest/
// raycast queries (Detour) and crowd agents, including CharacterController agents driven through
// the physics character mover.
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"
#include "../timing_budget.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>
#include <thread>

using namespace gamut;
using namespace gamut::navigation;
using physics::ColliderComponent;
using scene::Scene;
using scene::Transform;

namespace {

Entity box(Scene& s, math::Vec3 center, math::Vec3 size, const char* name = "Box") {
    const Entity e = s.create(name);
    s.world().get<Transform>(e)->position = center;
    ColliderComponent c;
    c.size = size;
    s.world().add<ColliderComponent>(e, c);
    return e;
}

// 20 x 20 floor with its top at y = 0 and a wall across x = 0 from z = -6 to z = 10 (open at z < -6).
void arena(Scene& s, bool wall = true) {
    box(s, {0, -0.5f, 0}, {20, 1, 20}, "Floor");
    if (wall) box(s, {0, 1, 2}, {1, 2, 16}, "Wall");
}

float horizontal(math::Vec3 a, math::Vec3 b) { return std::hypot(a.x - b.x, a.z - b.z); }

float path_length(const std::vector<math::Vec3>& p) {
    float l = 0;
    for (std::size_t i = 1; i < p.size(); ++i) l += math::length(p[i] - p[i - 1]);
    return l;
}

} // namespace

TEST_CASE("navigation: navmesh builds from static colliders and paths go around obstacles") {
    Scene s;
    arena(s);
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.valid());
    CHECK(nav.stats().source_triangles == 24);
    CHECK(nav.stats().polygons > 0);

    const auto ground = nav.nearest({-5, 3, 5}, {2, 4, 2});
    REQUIRE(ground.has_value());
    CHECK(std::fabs(ground->y) < 0.25f);

    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-5, 0, 5}, {5, 0, 5}, path, &partial));
    CHECK_FALSE(partial);
    REQUIRE(path.size() >= 3); // has to turn around the wall end
    CHECK(horizontal(path.front(), {-5, 0, 5}) < 0.3f);
    CHECK(horizontal(path.back(), {5, 0, 5}) < 0.3f);
    // Detour goes through the opening at z < -6 (wall spans z in [-6, 10]).
    bool via_gap = false;
    for (const auto& p : path) via_gap |= p.z < -6.0f;
    CHECK(via_gap);
    CHECK(path_length(path) > 2 * std::hypot(5.0f, 11.0f) - 1.0f);

    // Without the wall the path is a straight line.
    Scene open;
    arena(open, false);
    NavigationSystem nav2;
    REQUIRE(nav2.build(open).ok());
    REQUIRE(nav2.find_path({-5, 0, 5}, {5, 0, 5}, path));
    CHECK(path.size() == 2);
    CHECK(path_length(path) == doctest::Approx(10.0f).epsilon(0.03));
}

TEST_CASE("navigation: clearance, unreachable targets, raycast and random points") {
    Scene s;
    arena(s);
    // Closed room on the far side: walls all around a 4x4 area at x in [6, 10], z in [-9, -5].
    box(s, {8, 1, -9.25f}, {4.5f, 2, 0.5f});
    box(s, {8, 1, -4.75f}, {4.5f, 2, 0.5f});
    box(s, {5.75f, 1, -7}, {0.5f, 2, 4.5f});
    box(s, {10.25f, 1, -7}, {0.5f, 2, 4.5f});
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());

    // The wall's own top (2 m high, 1 m wide) is walkable but disconnected from the floor.
    // Agent clearance: points right next to the wall snap away from it by >= the agent radius.
    const auto near_wall = nav.nearest({-0.55f, 0, 0}, {1, 2, 1});
    REQUIRE(near_wall.has_value());
    CHECK(near_wall->x <= -0.5f - 0.3f);

    std::vector<math::Vec3> path;
    bool partial = false;
    REQUIRE(nav.find_path({-5, 0, 5}, {8, 0, -7}, path, &partial));
    CHECK(partial); // inside the closed room: the path ends at the closest reachable point
    CHECK(horizontal(path.back(), {8, 0, -7}) > 1.5f);

    const RaycastResult blocked = nav.raycast({-5, 0, 5}, {5, 0, 5});
    CHECK(blocked.hit);
    CHECK(blocked.point.x < -0.5f);
    CHECK(blocked.normal.x < -0.5f); // the wall faces -x on this side
    const RaycastResult clear = nav.raycast({-5, 0, 5}, {-5, 0, -5});
    CHECK_FALSE(clear.hit);

    const auto r1 = nav.random_point(7), r2 = nav.random_point(7), r3 = nav.random_point(8);
    REQUIRE(r1.has_value());
    REQUIRE(r3.has_value());
    CHECK(math::length(*r1 - *r2) < 1e-6f); // deterministic per seed
    CHECK(math::length(*r1 - *r3) > 1e-4f);
    CHECK(std::fabs(r1->x) < 10.0f);

    // Nothing walkable.
    Scene empty;
    NavigationSystem none;
    REQUIRE(none.build(empty).ok());
    CHECK_FALSE(none.valid());
    CHECK_FALSE(none.nearest({0, 0, 0}).has_value());
    CHECK_FALSE(none.find_path({0, 0, 0}, {1, 0, 0}, path));
}

TEST_CASE("navigation: triggers and dynamic bodies are ignored; kinematic bodies are upright obstacles") {
    Scene s;
    box(s, {0, -0.5f, 0}, {10, 1, 10});
    const Entity trigger = box(s, {0, 1, 0}, {1, 2, 10});
    s.world().get<ColliderComponent>(trigger)->is_trigger = true;
    const Entity crate = box(s, {2, 0.5f, 0}, {1, 1, 10});
    s.world().add<physics::RigidBodyComponent>(crate, physics::RigidBodyComponent{});
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.stats().source_triangles == 12);
    std::vector<math::Vec3> path;
    REQUIRE(nav.find_path({-4, 0, 0}, {4, 0, 0}, path));
    CHECK(path.size() == 2);

    // A spinning kinematic block in the way: carved out as a bounding cylinder (radius ~0.71 for a
    // 1 m cube), so paths bend around it and spinning it about Y does not trigger rebuilds.
    const Entity spinner = box(s, {0, 0.5f, 0}, {1, 1, 1});
    s.world().add<physics::RigidBodyComponent>(spinner).type = physics::BodyType::Kinematic;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 2);
    REQUIRE(nav.find_path({-4, 0, 0}, {4, 0, 0}, path));
    CHECK(path.size() >= 3);
    for (const auto& p : path) CHECK(std::hypot(p.x, p.z) > 0.7f);
    for (int i = 1; i <= 8; ++i) {
        s.world().get<Transform>(spinner)->rotation = math::Quat::axis_angle({0, 1, 0}, 0.4f * static_cast<float>(i));
        REQUIRE(nav.ensure_built(s).ok());
    }
    CHECK(nav.stats().builds == 2);
    s.world().get<Transform>(spinner)->position = {0, 0.5f, 3};
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 3);
}

TEST_CASE("navigation: agents walk to their destination around obstacles") {
    Scene s;
    arena(s);
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-5, 0, 5};
    NavAgentComponent a;
    a.speed = 4;
    s.world().add<NavAgentComponent>(agent, a);

    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.valid());
    CHECK(navigation_of(s) == &nav);
    CHECK(nav.agent_state(agent).active);
    REQUIRE(nav.set_destination(s, agent, {5, 0, 5}));
    CHECK(nav.agent_state(agent).has_destination);

    float min_z = 100;
    int frames = 0;
    for (; frames < 60 * 20 && !nav.agent_state(agent).reached; ++frames) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 p = s.world().get<Transform>(agent)->position;
        min_z = std::min(min_z, p.z);
        CHECK_FALSE((std::fabs(p.x) < 0.5f && p.z > -6.0f)); // never inside the wall
    }
    CHECK(nav.agent_state(agent).reached);
    const math::Vec3 end = s.world().get<Transform>(agent)->position;
    CHECK(horizontal(end, {5, 0, 5}) <= 0.25f);
    CHECK(min_z < -6.0f);
    // ~ 2 * hypot(5, 11.4) = 25 m at 4 m/s: a bit over 6 s.
    CHECK(frames > 60 * 5);
    CHECK(frames < 60 * 12);
    // Faces its last movement direction (+x/+z quadrant), stays put once arrived.
    sim.tick(s, 1.0f / 60.0f);
    CHECK(horizontal(s.world().get<Transform>(agent)->position, end) < 1e-3f);
    CHECK(nav.stats().agents == 1);
    CHECK(nav.stats().moving == 0);

    // Teleporting the entity re-places the agent; stop() cancels a destination.
    s.world().get<Transform>(agent)->position = {-5, 0, -8};
    REQUIRE(nav.set_destination(s, agent, {-5, 0, 8}));
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    const math::Vec3 moving = s.world().get<Transform>(agent)->position;
    CHECK(moving.z > -8.0f + 0.5f);
    CHECK(std::fabs(moving.x + 5) < 0.5f);
    nav.stop(s, agent);
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK_FALSE(nav.agent_state(agent).has_destination);
    CHECK(s.world().get<Transform>(agent)->position.z < moving.z + 2.5f); // decelerates and halts

    // Removing the component unregisters the agent.
    s.world().remove<NavAgentComponent>(agent);
    sim.tick(s, 1.0f / 60.0f);
    CHECK_FALSE(nav.agent_state(agent).active);
}

TEST_CASE("navigation: agents avoid each other") {
    Scene s;
    box(s, {0, -0.5f, 0}, {20, 1, 20});
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    const Entity a = s.create("A"), b = s.create("B");
    s.world().get<Transform>(a)->position = {-5, 0, 0};
    s.world().get<Transform>(b)->position = {5, 0, 0};
    s.world().add<NavAgentComponent>(a, NavAgentComponent{});
    s.world().add<NavAgentComponent>(b, NavAgentComponent{});
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, a, {5, 0, 0}));
    REQUIRE(nav.set_destination(s, b, {-5, 0, 0}));
    float closest = 100;
    for (int i = 0; i < 60 * 8; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        closest = std::min(closest, math::length(s.world().get<Transform>(a)->position - s.world().get<Transform>(b)->position));
    }
    CHECK(closest > 0.5f); // radii 0.4 + 0.4: they sidestep instead of passing through
    CHECK(nav.agent_state(a).reached);
    CHECK(nav.agent_state(b).reached);
}

TEST_CASE("navigation: CharacterController agents move through the physics character mover") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    arena(s);
    const Entity npc = s.create("Npc");
    s.world().get<Transform>(npc)->position = {-5, 0, 5};
    s.world().add<physics::CharacterControllerComponent>(npc, physics::CharacterControllerComponent{});
    NavAgentComponent a;
    a.speed = 4;
    a.radius = 0.3f;
    s.world().add<NavAgentComponent>(npc, a);

    NavigationSystem nav;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, npc, {5, 0, 5}));
    int frames = 0;
    for (; frames < 60 * 20 && !nav.agent_state(npc).reached; ++frames) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.agent_state(npc).reached);
    const math::Vec3 p = s.world().get<Transform>(npc)->position;
    CHECK(horizontal(p, {5, 0, 5}) <= 0.35f);
    CHECK(std::fabs(p.y) < 0.1f);
    CHECK(world.value()->character_state(npc).grounded);
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(math::length(world.value()->character_state(npc).velocity) < 0.2f);
}

TEST_CASE("navigation: rebuilds when static geometry changes; surface settings apply") {
    Scene s;
    box(s, {0, -0.5f, 0}, {20, 1, 20});
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-5, 0, 0};
    s.world().add<NavAgentComponent>(agent, NavAgentComponent{});
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.stats().builds == 1);
    std::vector<math::Vec3> path;
    REQUIRE(nav.find_path({-5, 0, 0}, {5, 0, 0}, path));
    CHECK(path.size() == 2);

    // A new wall appears: the next change check rebuilds and paths bend around it.
    box(s, {0, 1, 0}, {1, 2, 12});
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.stats().builds == 2);
    REQUIRE(nav.find_path({-5, 0, 0}, {5, 0, 0}, path));
    CHECK(path.size() >= 3);
    CHECK(nav.agent_state(agent).active); // agents survive rebuilds
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.stats().builds == 2); // no change, no rebuild

    // A bigger agent radius closes a 1.4 m gap.
    Scene g;
    box(g, {0, -0.5f, 0}, {20, 1, 20});
    box(g, {0, 1, -5.35f}, {1, 2, 9.3f});
    box(g, {0, 1, 5.35f}, {1, 2, 9.3f}); // gap at z in [-0.7, 0.7]
    NavigationSystem thin;
    REQUIRE(thin.build(g).ok());
    bool partial = true;
    REQUIRE(thin.find_path({-5, 0, 0}, {5, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    const Entity surface = g.create("Navigation");
    NavMeshSurfaceComponent wide;
    wide.agent_radius = 0.8f;
    g.world().add<NavMeshSurfaceComponent>(surface, wide);
    NavigationSystem fat;
    REQUIRE(fat.ensure_built(g).ok());
    REQUIRE(fat.find_path({-5, 0, 0}, {5, 0, 0}, path, &partial));
    CHECK(partial);

    std::vector<DebugLine> lines;
    fat.debug_lines(lines);
    CHECK(lines.size() > 8);
}

TEST_CASE("navigation: turning a round static collider in place does not rebuild; moving it does") {
    // The 3D template's sentry sweeps a cylinder base back and forth; that used to rebuild the
    // whole navmesh every change check.
    Scene s;
    box(s, {0, -0.5f, 0}, {20, 1, 20});
    const Entity post = s.create("Post");
    s.world().get<Transform>(post)->position = {3, 1, 0};
    ColliderComponent c;
    c.shape = ColliderComponent::Shape::Cylinder;
    c.radius = 0.5f, c.height = 2.0f;
    s.world().add<ColliderComponent>(post, c);
    const Entity crate = box(s, {-3, 0.5f, 0}, {1, 1, 1}, "Crate");
    NavigationSystem nav;
    REQUIRE(nav.ensure_built(s).ok());
    REQUIRE(nav.stats().builds == 1);
    for (int i = 1; i <= 20; ++i) {
        s.world().get<Transform>(post)->rotation = math::Quat::euler(0, 0.37f * static_cast<float>(i), 0);
        REQUIRE(nav.ensure_built(s).ok());
    }
    CHECK(nav.stats().builds == 1);
    // A box turned in place does change the walkable area.
    s.world().get<Transform>(crate)->rotation = math::Quat::euler(0, 0.6f, 0);
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 2);
    // Tipping the cylinder over or moving it changes the area too.
    s.world().get<Transform>(post)->rotation = math::Quat::euler(1.2f, 0, 0);
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 3);
    s.world().get<Transform>(post)->position = {3, 1, 2};
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 4);
}

TEST_CASE("navigation: components are reflected and serialize") {
    register_components();
    const scene::ComponentSerializer* agent = scene::SerializerRegistry::instance().by_name("NavAgent");
    const scene::ComponentSerializer* surf = scene::SerializerRegistry::instance().by_name("NavMeshSurface");
    REQUIRE(agent);
    REQUIRE(surf);
    Scene s;
    const Entity e = s.create("Agent");
    NavAgentComponent a;
    a.speed = 6.5f;
    a.avoidance = false;
    s.world().add<NavAgentComponent>(e, a);
    const json::Value doc = s.save();
    Scene t;
    REQUIRE(t.load(doc).ok());
    const auto* back = t.world().get<NavAgentComponent>(t.find_by_name("Agent"));
    REQUIRE(back);
    CHECK(*back == a);
}

TEST_CASE("navigation: static height fields (terrain) are walkable and steep ridges block paths") {
    // 33 x 33 samples, 0.75 m apart (24 m), ground at y = 1 with a 6 m ridge across the middle
    // column band for z rows 0..23 (open near +z).
    Scene s;
    const Entity t = s.create("Terrain");
    s.world().get<Transform>(t)->position = {50, 0, 0};
    s.world().get<Transform>(t)->scale = {4, 4, 4}; // ignored, like the physics body
    physics::StaticHeightfieldComponent hf;
    hf.resolution = 33;
    auto heights = std::make_shared<std::vector<float>>(33 * 33, 1.0f);
    for (int z = 0; z <= 23; ++z)
        for (int x = 15; x <= 17; ++x) (*heights)[static_cast<std::size_t>(z) * 33 + static_cast<std::size_t>(x)] = 7.0f;
    hf.heights = heights;
    hf.offset = {-12, 0, -12};
    hf.spacing = {0.75f, 0.75f};
    hf.revision = 1;
    s.world().add<physics::StaticHeightfieldComponent>(t, hf);
    s.update_transforms();

    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    REQUIRE(nav.valid());
    CHECK(nav.stats().source_triangles == 32u * 32u * 2u);
    const auto ground = nav.nearest({45, 3, -5}, {2, 4, 2});
    REQUIRE(ground);
    CHECK(ground->y == doctest::Approx(1.0f).epsilon(0.05));
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({42, 1, -5}, {58, 1, -5}, path, &partial));
    CHECK_FALSE(partial);
    bool around = false;
    for (const auto& p : path) around |= p.z > 5.0f; // through the gap near +z
    CHECK(around);
    CHECK(path_length(path) > 25.0f);

    // Removing the ridge (new heights, new revision) is picked up by ensure_built.
    auto flat = std::make_shared<std::vector<float>>(33 * 33, 1.0f);
    auto* c = s.world().get<physics::StaticHeightfieldComponent>(t);
    c->heights = flat;
    ++c->revision;
    const std::uint32_t builds = nav.stats().builds;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == builds + 1);
    REQUIRE(nav.find_path({42, 1, -5}, {58, 1, -5}, path));
    CHECK(path_length(path) == doctest::Approx(16.0f).epsilon(0.05));

    // Layer masks exclude fields like colliders.
    Scene masked;
    const Entity m = masked.create("Terrain");
    hf.layer = 3;
    masked.world().add<physics::StaticHeightfieldComponent>(m, hf);
    NavMeshSurfaceComponent surface;
    surface.layer_mask = 1u;
    masked.world().add<NavMeshSurfaceComponent>(m, surface);
    masked.update_transforms();
    NavigationSystem nav3;
    REQUIRE(nav3.build(masked).ok());
    CHECK_FALSE(nav3.valid());
}

TEST_CASE("navigation: height-field holes are not walkable and in-place edits re-cook (ADR-0411)") {
    // Flat field with a band of hole samples (x 15..17, z 0..23): paths go round it near +z.
    Scene s;
    const Entity t = s.create("Terrain");
    physics::StaticHeightfieldComponent hf;
    hf.resolution = 33;
    auto heights = std::make_shared<std::vector<float>>(33 * 33, 1.0f);
    for (int z = 0; z <= 23; ++z)
        for (int x = 15; x <= 17; ++x) (*heights)[static_cast<std::size_t>(z) * 33 + static_cast<std::size_t>(x)] = physics::kHeightfieldHole;
    hf.heights = heights;
    hf.offset = {-12, 0, -12};
    hf.spacing = {0.75f, 0.75f};
    hf.revision = 1;
    s.world().add<physics::StaticHeightfieldComponent>(t, hf);
    s.update_transforms();
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    REQUIRE(nav.valid());
    CHECK(nav.stats().source_triangles < 32u * 32u * 2u);
    CHECK_FALSE(nav.nearest({0, 1, -5}, {0.3f, 2, 0.3f})); // over the hole
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-8, 1, -5}, {8, 1, -5}, path, &partial));
    CHECK_FALSE(partial);
    bool around = false;
    for (const auto& p : path) around |= p.z > 5.0f;
    CHECK(around);

    // Filling the samples in place (same array, height_revision bumped, as the terrain does for
    // edits) is picked up by ensure_built: the straight path is open again.
    auto* c = s.world().get<physics::StaticHeightfieldComponent>(t);
    auto& h = const_cast<std::vector<float>&>(*c->heights);
    std::fill(h.begin(), h.end(), 1.0f);
    ++c->height_revision;
    const std::uint32_t builds = nav.stats().builds;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == builds + 1);
    REQUIRE(nav.find_path({-8, 1, -5}, {8, 1, -5}, path));
    CHECK(path_length(path) == doctest::Approx(16.0f).epsilon(0.05));
}

TEST_CASE("navigation: static triangle-mesh colliders are walkable with their concave shape") {
    // Two 10 x 10 slabs at y = 0 separated by a 2 m gap along x, as one triangle-mesh collider.
    scene::ProceduralMesh pm;
    for (const float x0 : {-11.0f, 1.0f}) {
        const auto b = static_cast<std::uint32_t>(pm.positions.size());
        const float x1 = x0 + 10;
        pm.positions.insert(pm.positions.end(), {{x0, 0, -5}, {x1, 0, -5}, {x1, 0, 5}, {x0, 0, 5}});
        pm.indices.insert(pm.indices.end(), {b, b + 2, b + 1, b, b + 3, b + 2});
    }
    auto mesh = scene::publish_mesh(std::move(pm));
    REQUIRE(mesh.ok());
    Scene s;
    const Entity floor = s.create("Floor");
    s.world().add<scene::ProceduralMeshComponent>(floor, scene::ProceduralMeshComponent{*mesh});
    ColliderComponent c;
    c.shape = ColliderComponent::Shape::Mesh;
    s.world().add<ColliderComponent>(floor, c);

    // Without a physics world bound to the scene, mesh geometry is not resolved and is skipped.
    {
        NavigationSystem nav;
        (void)nav.build(s);
        CHECK(nav.stats().source_triangles == 0);
    }
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    physics::bind(s, world.value().get());
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.stats().source_triangles == 4);
    const auto left = nav.nearest({-6, 1, 0}, {1, 2, 1});
    REQUIRE(left.has_value());
    CHECK(std::fabs(left->y) < 0.25f);
    CHECK_FALSE(nav.nearest({0, 1, 0}, {0.3f, 2, 0.3f}).has_value()); // the gap is not walkable
    std::vector<math::Vec3> path;
    bool partial = false;
    (void)nav.find_path({-6, 0, 0}, {6, 0, 0}, path, &partial);
    CHECK(partial); // the slabs are not connected
    physics::bind(s, nullptr);
}

TEST_CASE("navigation: large navmeshes build in the background without blocking callers") {
    Scene s;
    arena(s);
    NavigationSettings settings;
    settings.async_min_cells = 1000; // force the background path for this small arena
    NavigationSystem nav(settings);
    REQUIRE(nav.ensure_built_async(s).ok());
    // The first call returns at once; queries fail until the cooked mesh is installed.
    std::vector<math::Vec3> path;
    bool installed = nav.valid();
    for (int i = 0; i < 2000 && !installed; ++i) {
        if (!nav.valid()) CHECK_FALSE(nav.find_path({-5, 0, 5}, {5, 0, 5}, path));
        REQUIRE(nav.ensure_built_async(s).ok());
        installed = nav.valid();
        if (!installed) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(installed);
    CHECK_FALSE(nav.building());
    CHECK_FALSE(nav.stats().building);
    CHECK(nav.stats().builds == 1);
    CHECK(nav.stats().polygons > 0);
    REQUIRE(nav.find_path({-5, 0, 5}, {5, 0, 5}, path));
    CHECK(path.size() >= 3); // same mesh as the synchronous build: goes around the wall

    // Unchanged geometry: no new build. A moved wall: a new background build, and the old mesh keeps
    // answering queries meanwhile.
    REQUIRE(nav.ensure_built_async(s).ok());
    CHECK(nav.stats().builds == 1);
    box(s, {0, 1, -8}, {1, 2, 4}, "Plug"); // closes the gap at z < -6
    REQUIRE(nav.ensure_built_async(s).ok());
    CHECK(nav.stats().builds == 2);
    if (nav.building()) {
        CHECK(nav.valid());
        CHECK(nav.find_path({-5, 0, 5}, {5, 0, 5}, path)); // previous mesh
    }
    // ensure_built finishes an in-flight build synchronously.
    REQUIRE(nav.ensure_built(s).ok());
    CHECK_FALSE(nav.building());
    bool partial = false;
    REQUIRE(nav.find_path({-5, 0, 5}, {5, 0, 5}, path, &partial));
    CHECK(partial); // the plug sealed the only way around

    // A synchronous build discards a pending one; destroying the system mid-build is safe.
    box(s, {5, 0.5f, 5}, {1, 1, 1}, "Crate");
    REQUIRE(nav.ensure_built_async(s).ok());
    REQUIRE(nav.build(s).ok());
    CHECK_FALSE(nav.building());
    {
        NavigationSystem doomed(settings);
        REQUIRE(doomed.ensure_built_async(s).ok());
    }
}

TEST_CASE("navigation: forced tiles give the same paths as a single tile on small levels") {
    Scene s;
    arena(s);
    const Entity surface = s.create("Navigation");
    NavMeshSurfaceComponent tiled;
    tiled.tile_size = 6.0f; // 40 voxels per tile: a 4 x 4 grid over the 20 m arena
    s.world().add<NavMeshSurfaceComponent>(surface, tiled);
    NavigationSystem nav;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.valid());
    CHECK(nav.stats().tiles >= 9);
    CHECK(nav.stats().tiles_rebuilt == nav.stats().tiles);
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-5, 0, 5}, {5, 0, 5}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(horizontal(path.back(), {5, 0, 5}) < 0.3f);
    bool via_gap = false;
    for (const auto& p : path) via_gap |= p.z < -6.0f;
    CHECK(via_gap);
    CHECK(path_length(path) > 2 * std::hypot(5.0f, 11.0f) - 1.0f);
    CHECK(path_length(path) < 2 * std::hypot(5.0f, 11.0f) + 3.0f);
    std::vector<DebugLine> lines;
    nav.debug_lines(lines);
    CHECK(lines.size() > 8);
}

TEST_CASE("navigation: large levels build tiled navmeshes and rebuild only touched tiles") {
    // 200 m x 200 m at 0.15 m voxels is 1.78 M columns: above the automatic tiling threshold.
    Scene s;
    box(s, {0, -0.5f, 0}, {200, 1, 200}, "Floor");
    for (int i = -4; i <= 4; ++i) box(s, {i * 20.0f, 1, 0}, {1, 2, 30}, "Wall");
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-30, 0, 20};
    s.world().add<NavAgentComponent>(agent, NavAgentComponent{});

    NavigationSystem nav;
    auto t0 = std::chrono::steady_clock::now();
    REQUIRE(nav.ensure_built(s).ok());
    const double full_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(nav.valid());
    const std::uint32_t tiles = nav.stats().tiles;
    CHECK(tiles >= 25);
    CHECK(nav.stats().tiles_rebuilt == tiles);

    // Long paths cross many tile borders without detours or gaps.
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-90, 0, -90}, {90, 0, 90}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(horizontal(path.back(), {90, 0, 90}) < 0.3f);
    CHECK(path_length(path) == doctest::Approx(std::hypot(180.0f, 180.0f)).epsilon(0.03));
    // Walls still bend paths (z = 0 row, walls span z in [-15, 15]).
    REQUIRE(nav.find_path({-30, 0, 0}, {30, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(path_length(path) > 2 * std::hypot(10.0f, 15.0f) + 40.0f - 1.0f); // over the wall ends at z = 15

    // A crate dropped in one spot re-cooks only the tiles it overlaps.
    box(s, {50, 0.5f, 50}, {2, 1, 2}, "Crate");
    t0 = std::chrono::steady_clock::now();
    REQUIRE(nav.ensure_built(s).ok());
    const double incr_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(nav.stats().builds == 2);
    CHECK(nav.stats().tiles == tiles);
    CHECK(nav.stats().tiles_rebuilt >= 1);
    CHECK(nav.stats().tiles_rebuilt <= 4);
    REQUIRE(nav.find_path({45, 0, 50}, {55, 0, 50}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(path.size() >= 3); // around the crate
    REQUIRE(nav.find_path({-90, 0, -90}, {90, 0, 90}, path, &partial));
    CHECK_FALSE(partial);
    MESSAGE("tiled navmesh 200x200 m: " << tiles << " tiles, full build " << full_ms << " ms, one-crate rebuild "
                                        << incr_ms << " ms (" << nav.stats().tiles_rebuilt << " tiles)");
    GAMUT_CHECK_BUDGET(incr_ms, full_ms);

    // Agents keep walking across tile borders and through incremental rebuilds.
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, agent, {30, 0, 20}));
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 30.0f);
    box(s, {-50, 0.5f, -50}, {2, 1, 2}, "Crate2");
    for (int i = 0; i < 900 && !nav.agent_state(agent).reached; ++i) sim.tick(s, 1.0f / 30.0f);
    CHECK(nav.stats().builds == 3);
    CHECK(nav.agent_state(agent).reached);
    CHECK(horizontal(s.world().get<Transform>(agent)->position, {30, 0, 20}) < 0.6f);
}

namespace {
// Two 8 x 8 platforms with a 2 m gap between x = -1 and x = 1, and a NavLink across it.
Entity gap_level(Scene& s, bool bidirectional = true) {
    box(s, {-5, -0.5f, 0}, {8, 1, 8}, "West");
    box(s, {5, -0.5f, 0}, {8, 1, 8}, "East");
    const Entity link = s.create("Jump");
    s.world().get<Transform>(link)->position = {0, 0, 0};
    NavLinkComponent l;
    l.start = {-1.6f, 0, 0};
    l.end = {1.6f, 0, 0};
    l.bidirectional = bidirectional;
    s.world().add<NavLinkComponent>(link, l);
    return link;
}
} // namespace

TEST_CASE("navigation: NavLinks connect gaps; one-way links and disabling them (ADR-0417)") {
    for (const float tile : {0.0f, 3.0f}) {
        CAPTURE(tile);
        Scene s;
        const Entity link = gap_level(s);
        if (tile > 0) s.world().add<NavMeshSurfaceComponent>(s.create("Navigation")).tile_size = tile;
        NavigationSystem nav;
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().links == 1);
        std::vector<math::Vec3> path;
        bool partial = true;
        REQUIRE(nav.find_path({-6, 0, 0}, {6, 0, 0}, path, &partial));
        CHECK_FALSE(partial);
        CHECK(horizontal(path.back(), {6, 0, 0}) < 0.3f);
        bool at_start = false, at_end = false;
        for (const auto& p : path) at_start |= horizontal(p, {-1.6f, 0, 0}) < 0.3f, at_end |= horizontal(p, {1.6f, 0, 0}) < 0.3f;
        CHECK(at_start);
        CHECK(at_end);
        REQUIRE(nav.find_path({6, 0, 0}, {-6, 0, 0}, path, &partial));
        CHECK_FALSE(partial); // bidirectional
        std::vector<DebugLine> lines;
        nav.debug_lines(lines);
        CHECK(std::count_if(lines.begin(), lines.end(), [](const DebugLine& l) { return l.color.r > 0.9f && l.color.g < 0.5f; }) >= 9);

        // one way: the drop can be taken east but not climbed back
        s.world().get<NavLinkComponent>(link)->bidirectional = false;
        REQUIRE(nav.ensure_built(s).ok());
        REQUIRE(nav.find_path({-6, 0, 0}, {6, 0, 0}, path, &partial));
        CHECK_FALSE(partial);
        REQUIRE(nav.find_path({6, 0, 0}, {-6, 0, 0}, path, &partial));
        CHECK(partial);

        // disabled (or removed): the gap splits the level again
        s.world().get<NavLinkComponent>(link)->enabled = false;
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().links == 0);
        REQUIRE(nav.find_path({-6, 0, 0}, {6, 0, 0}, path, &partial));
        CHECK(partial);
    }
}

TEST_CASE("navigation: agents cross a NavLink to reach the other side (ADR-0417)") {
    Scene s;
    (void)gap_level(s);
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-6, 0, 0};
    s.world().add<NavAgentComponent>(agent);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, agent, {6, 0, 0}));
    bool crossed = false;
    int frames = 0;
    for (; frames < 60 * 15 && !nav.agent_state(agent).reached; ++frames) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 p = s.world().get<Transform>(agent)->position;
        if (nav.agent_state(agent).on_link) {
            crossed = true;
            CHECK(std::fabs(p.z) < 0.5f); // straight along the link
        }
    }
    CHECK(crossed);
    CHECK(nav.agent_state(agent).reached);
    CHECK_FALSE(nav.agent_state(agent).on_link);
    CHECK(horizontal(s.world().get<Transform>(agent)->position, {6, 0, 0}) <= 0.25f);
}

TEST_CASE("navigation: NavLinks cross with a jump arc, their own duration and a tag (ADR-1240)") {
    Scene s;
    const Entity link = gap_level(s);
    auto* l = s.world().get<NavLinkComponent>(link);
    l->arc_height = 1.5f;
    l->duration = 1.0f;
    l->tag = "jump";
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-6, 0, 0};
    s.world().add<NavAgentComponent>(agent);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, agent, {6, 0, 0}));
    int link_frames = 0;
    float peak = -1, last_progress = -1;
    bool monotonic = true, tagged = true;
    for (int f = 0; f < 60 * 15 && !nav.agent_state(agent).reached; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        const AgentState st = nav.agent_state(agent);
        if (!st.on_link) continue;
        ++link_frames;
        const math::Vec3 p = s.world().get<Transform>(agent)->position;
        peak = std::max(peak, p.y);
        tagged &= st.link == link && st.link_tag == "jump";
        monotonic &= st.link_progress >= last_progress;
        last_progress = st.link_progress;
        CHECK(std::fabs(p.z) < 0.5f);
    }
    MESSAGE("link frames " << link_frames << ", peak " << peak);
    CHECK(link_frames >= 58); // about one second at 60 Hz (Detour alone takes ~0.27 s here)
    CHECK(link_frames <= 63);
    CHECK(peak > 1.3f);       // the arc rises close to arc_height above the link
    CHECK(peak < 1.6f);
    CHECK(tagged);
    CHECK(monotonic);
    CHECK(nav.agent_state(agent).reached); // rejoins the crowd and finishes the walk
    CHECK(horizontal(s.world().get<Transform>(agent)->position, {6, 0, 0}) <= 0.25f);

    // A new destination while crossing is taken up at the far end.
    s.world().get<Transform>(agent)->position = {6, 0, 0};
    REQUIRE(nav.set_destination(s, agent, {-6, 0, 0}));
    bool redirected = false;
    for (int f = 0; f < 60 * 15 && !nav.agent_state(agent).reached; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        if (nav.agent_state(agent).on_link && !redirected) {
            REQUIRE(nav.set_destination(s, agent, {-5, 0, 2}));
            redirected = true;
        }
    }
    CHECK(redirected);
    CHECK(nav.agent_state(agent).reached);
    CHECK(horizontal(s.world().get<Transform>(agent)->position, {-5, 0, 2}) <= 0.25f);
}

namespace {
// Agents at (-6, 0, z) for each z, each sent to (6, 0, 3z) across gap_level's link. Returns the most
// agents seen on the link in one frame; counts frames in which someone waited.
struct LinkRun {
    int most_on_link{0};
    int wait_frames{0};
    bool all_reached{false};
    bool wait_reported_link{true};
};
LinkRun run_link_crowd(std::uint32_t capacity, std::initializer_list<float> zs) {
    Scene s;
    const Entity link = gap_level(s);
    auto* l = s.world().get<NavLinkComponent>(link);
    l->duration = 1.0f;
    l->capacity = capacity;
    std::vector<Entity> agents;
    for (float z : zs) {
        const Entity a = s.create("Agent");
        s.world().get<Transform>(a)->position = {-6, 0, z};
        s.world().add<NavAgentComponent>(a);
        agents.push_back(a);
    }
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    std::size_t i = 0;
    for (float z : zs) REQUIRE(nav.set_destination(s, agents[i++], {6, 0, z * 3.0f}));
    LinkRun r;
    for (int f = 0; f < 60 * 30; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        int on = 0;
        bool waiting = false, done = true;
        for (Entity a : agents) {
            const AgentState st = nav.agent_state(a);
            on += st.on_link ? 1 : 0;
            if (st.link_waiting) {
                waiting = true;
                r.wait_reported_link &= st.link == link && !st.on_link;
            }
            done &= st.reached;
        }
        r.most_on_link = std::max(r.most_on_link, on);
        r.wait_frames += waiting ? 1 : 0;
        if (done) {
            r.all_reached = true;
            break;
        }
    }
    return r;
}
} // namespace

TEST_CASE("navigation: NavLink capacity queues agents at the start (ADR-1457)") {
    SUBCASE("one at a time") {
        const LinkRun r = run_link_crowd(1, {-0.6f, 0.6f, 0.0f});
        MESSAGE("most on link " << r.most_on_link << ", wait frames " << r.wait_frames);
        CHECK(r.most_on_link == 1);
        CHECK(r.wait_frames > 30); // somebody stood waiting for a one-second crossing
        CHECK(r.wait_reported_link);
        CHECK(r.all_reached);      // everyone crosses in turn
    }
    SUBCASE("two at a time") {
        const LinkRun r = run_link_crowd(2, {-0.6f, 0.6f, 0.0f});
        CHECK(r.most_on_link <= 2);
        CHECK(r.all_reached);
    }
    SUBCASE("0 keeps the old behaviour: no limit, nobody waits") {
        const LinkRun r = run_link_crowd(0, {-0.6f, 0.6f, 0.0f});
        CHECK(r.wait_frames == 0);
        CHECK(r.all_reached);
    }
}

TEST_CASE("navigation: walking agents avoid an agent crossing a NavLink (ADR-1464)") {
    // The link starts 2 m back from the gap edge, so the first part of the crossing is over the
    // West platform where another agent walks across its line.
    Scene s;
    const Entity link = gap_level(s);
    auto* l = s.world().get<NavLinkComponent>(link);
    l->start = {-3.5f, 0, 0};
    l->end = {3.5f, 0, 0};
    l->duration = 3.0f;
    const Entity jumper = s.create("Jumper");
    s.world().get<Transform>(jumper)->position = {-6, 0, 0};
    s.world().add<NavAgentComponent>(jumper);
    const Entity walker = s.create("Walker");
    s.world().get<Transform>(walker)->position = {-2.6f, 0, -1.6f};
    NavAgentComponent slow;
    slow.speed = 1.5f;
    s.world().add<NavAgentComponent>(walker, slow);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, jumper, {6, 0, 0}));
    bool started = false;
    float closest = 1e9f;
    int crossing_frames = 0;
    for (int f = 0; f < 60 * 15; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        const bool on = nav.agent_state(jumper).on_link;
        if (on && !started) {
            started = true;
            REQUIRE(nav.set_destination(s, walker, {-2.6f, 0, 2.5f})); // walks across the link's line
        }
        if (!on) continue;
        ++crossing_frames;
        const math::Vec3 a = s.world().get<Transform>(jumper)->position;
        const math::Vec3 b = s.world().get<Transform>(walker)->position;
        if (a.x < -1.0f) closest = std::min(closest, horizontal(a, b)); // while the jumper is over the platform
    }
    MESSAGE("closest approach while crossing: " << closest << " m over " << crossing_frames << " frames");
    REQUIRE(started);
    CHECK(closest > 0.8f); // two 0.4 m agents; before ADR-1464 the walker came within 0.45 m
    for (int f = 0; f < 60 * 15 && !(nav.agent_state(walker).reached && nav.agent_state(jumper).reached); ++f)
        sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.agent_state(walker).reached);
    CHECK(nav.agent_state(jumper).reached);
    CHECK(horizontal(s.world().get<Transform>(walker)->position, {-2.6f, 0, 2.5f}) <= 0.25f);
    CHECK(horizontal(s.world().get<Transform>(jumper)->position, {6, 0, 0}) <= 0.25f);
}

TEST_CASE("navigation: agents with goals a few metres apart all arrive (separation fades at the goal, ADR-1457)") {
    Scene s;
    (void)gap_level(s);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    std::vector<Entity> agents;
    for (float z : {-1.5f, 0.0f, 1.5f}) {
        const Entity a = s.create("Agent");
        s.world().get<Transform>(a)->position = {-8, 0, z};
        s.world().add<NavAgentComponent>(a);
        agents.push_back(a);
    }
    sim.tick(s, 1.0f / 60.0f);
    for (std::size_t i = 0; i < agents.size(); ++i)
        REQUIRE(nav.set_destination(s, agents[i], {-3, 0, -1.5f + 1.5f * static_cast<float>(i)}));
    bool all = false;
    for (int f = 0; f < 60 * 10 && !all; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        all = true;
        for (Entity a : agents) all &= nav.agent_state(a).reached;
    }
    CHECK(all); // before: the side agents settled ~0.27 m out, pushed apart by the middle one
    for (std::size_t i = 0; i < agents.size(); ++i)
        CHECK(horizontal(s.world().get<Transform>(agents[i])->position, {-3, 0, -1.5f + 1.5f * static_cast<float>(i)}) <= 0.25f);
}

TEST_CASE("navigation: agents waiting at a full NavLink leave the queue on stop or a new destination (ADR-1457)") {
    Scene s;
    const Entity link = gap_level(s);
    auto* l = s.world().get<NavLinkComponent>(link);
    l->duration = 3.0f;
    l->capacity = 1;
    const Entity first = s.create("First");
    s.world().get<Transform>(first)->position = {-3, 0, 0};
    s.world().add<NavAgentComponent>(first);
    const Entity second = s.create("Second");
    s.world().get<Transform>(second)->position = {-6, 0, 1};
    s.world().add<NavAgentComponent>(second);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, first, {6, 0, 0}));
    REQUIRE(nav.set_destination(s, second, {6, 0, 0}));
    bool waited = false;
    for (int f = 0; f < 60 * 10 && !waited; ++f) {
        sim.tick(s, 1.0f / 60.0f);
        waited = nav.agent_state(second).link_waiting;
    }
    REQUIRE(waited);
    CHECK(nav.agent_state(first).on_link);
    // Turned back: it walks off to its new goal without waiting for the link.
    REQUIRE(nav.set_destination(s, second, {-6, 0, -2}));
    CHECK_FALSE(nav.agent_state(second).link_waiting);
    for (int f = 0; f < 60 * 10 && !nav.agent_state(second).reached; ++f) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.agent_state(second).reached);
    CHECK(horizontal(s.world().get<Transform>(second)->position, {-6, 0, -2}) <= 0.25f);
}

TEST_CASE("navigation: CharacterController agents cross a NavLink without falling into the gap (ADR-0417)") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    (void)gap_level(s);
    const Entity npc = s.create("Npc");
    s.world().get<Transform>(npc)->position = {-6, 0, 0};
    s.world().add<physics::CharacterControllerComponent>(npc, physics::CharacterControllerComponent{});
    NavAgentComponent a;
    a.radius = 0.3f;
    s.world().add<NavAgentComponent>(npc, a);
    NavigationSystem nav;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, npc, {6, 0, 0}));
    float min_y = 0;
    for (int frames = 0; frames < 60 * 15 && !nav.agent_state(npc).reached; ++frames) {
        sim.tick(s, 1.0f / 60.0f);
        min_y = std::min(min_y, s.world().get<Transform>(npc)->position.y);
    }
    CHECK(nav.agent_state(npc).reached);
    const math::Vec3 p = s.world().get<Transform>(npc)->position;
    CHECK(horizontal(p, {6, 0, 0}) <= 0.35f);
    CHECK(min_y > -0.5f);
}

namespace {

Entity area(Scene& s, math::Vec3 center, math::Vec3 size, float cost, bool walkable = true) {
    const Entity e = s.create("Area");
    s.world().get<Transform>(e)->position = center;
    NavAreaComponent a;
    a.size = size;
    a.cost = cost;
    a.walkable = walkable;
    s.world().add<NavAreaComponent>(e, a);
    return e;
}

float max_abs_z(const std::vector<math::Vec3>& p) {
    float m = 0;
    for (const math::Vec3& q : p) m = std::max(m, std::fabs(q.z));
    return m;
}

} // namespace

TEST_CASE("navigation: NavArea costs make paths go around expensive ground (ADR-1229)") {
    Scene s;
    arena(s, false);
    // Mud across the straight line from x = -8 to x = 8: 6 m wide, from z = -3 to z = 3.
    area(s, {0, 0, 0}, {6, 2, 6}, 10.0f);
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.stats().areas == 1);
    REQUIRE(nav.area_cost_at({0, 0, 0}).has_value());
    CHECK(*nav.area_cost_at({0, 0, 0}) == doctest::Approx(10.0f));
    CHECK(*nav.area_cost_at({-8, 0, -8}) == doctest::Approx(1.0f));
    CHECK_FALSE(nav.area_cost_at({50, 0, 50}).has_value());

    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(max_abs_z(path) > 2.9f); // around the mud, not through it
    CHECK(path_length(path) < 22.0f);

    // Cheap ground is still crossed: a detour costs more than walking through at 1.01.
    Scene cheap;
    arena(cheap, false);
    area(cheap, {0, 0, 0}, {6, 2, 6}, 1.01f);
    NavigationSystem nav2;
    REQUIRE(nav2.build(cheap).ok());
    REQUIRE(nav2.find_path({-8, 0, 0}, {8, 0, 0}, path, &partial));
    CHECK(max_abs_z(path) < 0.5f);
    CHECK(path_length(path) == doctest::Approx(16.0f).epsilon(0.03));

    // A destination inside the mud is still reached; only the way there changes.
    REQUIRE(nav.find_path({-8, 0, 0}, {0, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(horizontal(path.back(), {0, 0, 0}) < 0.3f);
}

TEST_CASE("navigation: unwalkable NavAreas cut the navmesh and win over costs (ADR-1229)") {
    Scene s;
    arena(s, false);
    // A no-go strip across the whole floor except a gap at z > 6, inside a costly box.
    area(s, {0, 0, -2}, {2, 2, 16}, 1.0f, false);
    area(s, {0, 0, -2}, {4, 2, 18}, 5.0f);
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.stats().areas == 2);
    CHECK_FALSE(nav.area_cost_at({0, 0, -2}, {0.2f, 1, 0.2f}).has_value());
    CHECK(*nav.area_cost_at({1.6f, 0, -2}, {0.1f, 1, 0.1f}) == doctest::Approx(5.0f));
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-6, 0, -6}, {6, 0, -6}, path, &partial));
    CHECK_FALSE(partial);
    bool via_gap = false;
    for (const auto& p : path) via_gap |= p.z > 6.0f;
    CHECK(via_gap);
    const RaycastResult r = nav.raycast({-6, 0, -6}, {6, 0, -6});
    CHECK(r.hit);
    CHECK(r.point.x < -0.9f);

    // A cost of 1 or a disabled volume changes nothing.
    Scene plain;
    arena(plain, false);
    area(plain, {0, 0, 0}, {6, 2, 6}, 1.0f);
    const Entity off = area(plain, {0, 0, 0}, {6, 2, 6}, 1.0f, false);
    plain.world().get<NavAreaComponent>(off)->enabled = false;
    NavigationSystem nav2;
    REQUIRE(nav2.build(plain).ok());
    CHECK(nav2.stats().areas == 0);
    REQUIRE(nav2.find_path({-8, 0, 0}, {8, 0, 0}, path));
    CHECK(path.size() == 2);
}

TEST_CASE("navigation: NavArea edits rebuild; tiled meshes re-cook only touched tiles unless costs change (ADR-1229)") {
    Scene s;
    arena(s, false);
    s.world().add<NavMeshSurfaceComponent>(s.create("Surface"), NavMeshSurfaceComponent{.tile_size = 5.0f});
    const Entity mud = area(s, {0, 0, 0}, {6, 2, 6}, 10.0f);
    NavigationSystem nav;
    REQUIRE(nav.ensure_built(s).ok());
    const std::uint32_t tiles = nav.stats().tiles;
    REQUIRE(tiles >= 9);
    std::vector<math::Vec3> path;
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path));
    CHECK(max_abs_z(path) > 2.9f);
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 1); // unchanged: no rebuild

    // Moving the volume with the same cost re-cooks only the tiles it left and entered.
    s.world().get<Transform>(mud)->position = {-6, 0, -6};
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 2);
    CHECK(nav.stats().tiles_rebuilt < tiles);
    CHECK(*nav.area_cost_at({-6, 0, -6}) == doctest::Approx(10.0f));
    CHECK(*nav.area_cost_at({0, 0, 0}) == doctest::Approx(1.0f));
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path));
    CHECK(max_abs_z(path) < 0.5f);

    // A new cost renumbers the area ids: every tile is cooked again.
    s.world().get<NavAreaComponent>(mud)->cost = 4.0f;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 3);
    CHECK(nav.stats().tiles_rebuilt == nav.stats().tiles);
    CHECK(*nav.area_cost_at({-6, 0, -6}) == doctest::Approx(4.0f));
}

TEST_CASE("navigation: crowd agents walk around NavArea costs (ADR-1229)") {
    Scene s;
    arena(s, false);
    area(s, {0, 0, 0}, {6, 2, 6}, 10.0f);
    const Entity agent = s.create("Agent");
    s.world().get<Transform>(agent)->position = {-8, 0, 0};
    NavAgentComponent a;
    a.speed = 5;
    s.world().add<NavAgentComponent>(agent, a);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, agent, {8, 0, 0}));
    float max_z = 0;
    bool in_mud = false;
    for (int i = 0; i < 60 * 12 && !nav.agent_state(agent).reached; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 p = s.world().get<Transform>(agent)->position;
        max_z = std::max(max_z, std::fabs(p.z));
        in_mud |= std::fabs(p.x) < 2.5f && std::fabs(p.z) < 2.5f;
    }
    CHECK(nav.agent_state(agent).reached);
    CHECK(max_z > 2.5f);
    CHECK_FALSE(in_mud);
}

TEST_CASE("navigation: NavArea is reflected and serializes (ADR-1229)") {
    register_components();
    REQUIRE(scene::SerializerRegistry::instance().by_name("NavArea"));
    Scene s;
    const Entity e = s.create("Mud");
    NavAreaComponent a;
    a.size = {3, 1, 7};
    a.offset = {0, 0.5f, 1};
    a.cost = 6.5f;
    a.walkable = false;
    s.world().add<NavAreaComponent>(e, a);
    Scene t;
    REQUIRE(t.load(s.save()).ok());
    const auto* back = t.world().get<NavAreaComponent>(t.find_by_name("Mud"));
    REQUIRE(back);
    CHECK(*back == a);
}

TEST_CASE("navigation: agents weigh NavArea costs by their own area_cost_scale (ADR-1231)") {
    Scene s;
    arena(s, false);
    area(s, {0, 0, 0}, {6, 2, 6}, 10.0f);
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    std::vector<math::Vec3> path;
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, nullptr, 0.0f));
    CHECK(max_abs_z(path) < 0.5f); // indifferent: straight through
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, nullptr, 1.0f));
    CHECK(max_abs_z(path) > 2.9f);
    // 0.01 makes the mud cost 1.09: still cheaper than the detour.
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, nullptr, 0.01f));
    CHECK(max_abs_z(path) < 0.5f);

    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    auto spawn = [&](const char* name, math::Vec3 at, float scale) {
        const Entity e = s.create(name);
        s.world().get<Transform>(e)->position = at;
        NavAgentComponent a;
        a.speed = 5;
        a.avoidance = false;
        a.area_cost_scale = scale;
        s.world().add<NavAgentComponent>(e, a);
        return e;
    };
    const Entity careful = spawn("Careful", {-8, 0, 0.5f}, 1.0f);
    const Entity brute = spawn("Brute", {-8, 0, -0.5f}, 0.0f);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.set_destination(s, careful, {8, 0, 0.5f}));
    REQUIRE(nav.set_destination(s, brute, {8, 0, -0.5f}));
    bool careful_in_mud = false, brute_in_mud = false;
    for (int i = 0; i < 60 * 12 && !(nav.agent_state(careful).reached && nav.agent_state(brute).reached); ++i) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 c = s.world().get<Transform>(careful)->position, b = s.world().get<Transform>(brute)->position;
        careful_in_mud |= std::fabs(c.x) < 2.5f && std::fabs(c.z) < 2.5f;
        brute_in_mud |= std::fabs(b.x) < 2.5f && std::fabs(b.z) < 2.5f;
    }
    CHECK(nav.agent_state(careful).reached);
    CHECK(nav.agent_state(brute).reached);
    CHECK_FALSE(careful_in_mud);
    CHECK(brute_in_mud);

    // The scales survive a rebuild (new crowd, same filters).
    area(s, {0, 0, 7}, {2, 2, 2}, 3.0f);
    REQUIRE(nav.ensure_built(s).ok());
    REQUIRE(nav.set_destination(s, brute, {-8, 0, -0.5f}));
    brute_in_mud = false;
    for (int i = 0; i < 60 * 8 && !nav.agent_state(brute).reached; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 b = s.world().get<Transform>(brute)->position;
        brute_in_mud |= std::fabs(b.x) < 2.5f && std::fabs(b.z) < 2.5f;
    }
    CHECK(nav.agent_state(brute).reached);
    CHECK(brute_in_mud);
}

TEST_CASE("navigation: NavLink costs send agents to a cheaper crossing (ADR-1236)") {
    for (const float tile : {0.0f, 3.0f}) {
        CAPTURE(tile);
        Scene s;
        const Entity jump = gap_level(s); // straight across at z = 0
        const Entity bridge = s.create("Bridge");
        NavLinkComponent b;
        b.start = {-1.6f, 0, 3};
        b.end = {1.6f, 0, 3};
        s.world().add<NavLinkComponent>(bridge, b);
        if (tile > 0) s.world().add<NavMeshSurfaceComponent>(s.create("Navigation")).tile_size = tile;
        NavigationSystem nav;
        const auto crosses_at = [&](float z) {
            std::vector<math::Vec3> path;
            bool partial = true;
            REQUIRE(nav.ensure_built(s).ok());
            REQUIRE(nav.find_path({-6, 0, 0}, {6, 0, 0}, path, &partial));
            CHECK_FALSE(partial);
            return std::any_of(path.begin(), path.end(), [&](const math::Vec3& p) { return horizontal(p, {-1.6f, 0, z}) < 0.3f; });
        };
        CHECK(crosses_at(0.0f)); // equal costs: the direct jump
        s.world().get<NavLinkComponent>(jump)->cost = 10.0f; // 3.2 m x 10 > the 6 m detour
        CHECK(crosses_at(3.0f));
        CHECK_FALSE(crosses_at(0.0f));
        // An agent that ignores costs still jumps.
        std::vector<math::Vec3> path;
        REQUIRE(nav.find_path({-6, 0, 0}, {6, 0, 0}, path, nullptr, 0.0f));
        CHECK(std::any_of(path.begin(), path.end(), [](const math::Vec3& p) { return horizontal(p, {-1.6f, 0, 0}) < 0.3f; }));
        // A cheap jump again.
        s.world().get<NavLinkComponent>(jump)->cost = 1.0f;
        CHECK(crosses_at(0.0f));
    }
    register_components();
    Scene s;
    const Entity e = s.create("Ladder");
    NavLinkComponent l;
    l.cost = 4.5f;
    l.capacity = 2;
    s.world().add<NavLinkComponent>(e, l);
    Scene t;
    REQUIRE(t.load(s.save()).ok());
    const auto* back = t.world().get<NavLinkComponent>(t.find_by_name("Ladder"));
    REQUIRE(back);
    CHECK(back->cost == 4.5f);
    CHECK(back->capacity == 2u); // ADR-1457
}

namespace {

Entity obstacle(Scene& s, math::Vec3 center, math::Vec3 size) {
    const Entity e = s.create("Obstacle");
    s.world().get<Transform>(e)->position = center;
    NavObstacleComponent o;
    o.size = size;
    s.world().add<NavObstacleComponent>(e, o);
    return e;
}

} // namespace

TEST_CASE("navigation: NavObstacles carve the navmesh from cached heightfields (ADR-2604)") {
    Scene s;
    arena(s, false);
    // A crate across the straight line from x = -8 to x = 8, leaving the floor open at |z| > 3.
    const Entity crate = obstacle(s, {0, 1, 0}, {2, 2, 6});
    NavigationSystem nav;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().obstacles == 1);
    const std::uint32_t tiles = nav.stats().tiles;
    REQUIRE(tiles >= 1);
    CHECK(nav.stats().cached_tiles >= 1);
    CHECK(nav.stats().cache_bytes > 0);
    CHECK(nav.stats().tiles_carved == 0); // nothing cached before the first build
    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(max_abs_z(path) > 3.0f); // around the crate and the agent radius
    CHECK(nav.raycast({-8, 0, 0}, {8, 0, 0}).hit);
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 1); // unchanged: no rebuild

    // Sliding the crate a little re-cooks only its tiles, from the cached heightfields.
    s.world().get<Transform>(crate)->position = {0.5f, 1, 0.5f};
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().builds == 2);
    CHECK(nav.stats().tiles_carved >= 1);
    CHECK(nav.stats().tiles_carved <= nav.stats().tiles_rebuilt);
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, &partial));
    CHECK(max_abs_z(path) > 3.0f);

    // A carved mesh gives the same paths as a fresh build with the crate there.
    NavigationSystem fresh;
    REQUIRE(fresh.ensure_built(s).ok());
    std::vector<math::Vec3> fresh_path;
    REQUIRE(fresh.find_path({-8, 0, 0}, {8, 0, 0}, fresh_path));
    CHECK(path_length(path) == doctest::Approx(path_length(fresh_path)).epsilon(0.02));

    // Disabling it restores the straight line and empties the cache.
    s.world().get<NavObstacleComponent>(crate)->enabled = false;
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.stats().obstacles == 0);
    REQUIRE(nav.find_path({-8, 0, 0}, {8, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(max_abs_z(path) < 0.5f);
    CHECK_FALSE(nav.raycast({-8, 0, 0}, {8, 0, 0}).hit);
}

TEST_CASE("navigation: NavObstacle is reflected and serializes (ADR-2604)") {
    register_components();
    REQUIRE(scene::SerializerRegistry::instance().by_name("NavObstacle"));
    Scene s;
    const Entity e = s.create("Crate");
    NavObstacleComponent o;
    o.size = {3, 1, 7};
    o.offset = {0, 0.5f, 1};
    o.enabled = false;
    s.world().add<NavObstacleComponent>(e, o);
    Scene t;
    REQUIRE(t.load(s.save()).ok());
    const auto* back = t.world().get<NavObstacleComponent>(t.find_by_name("Crate"));
    REQUIRE(back);
    CHECK(*back == o);
}

namespace {

// Floor 20 x 20 with a wall across x = 0 that has a 1.4 m doorway at z in [-0.7, 0.7] and a 3 m
// opening at z < -7. A second NavMeshSurface for agent type "Large" keeps 0.8 m clearance, so its
// agents cannot fit through the doorway and walk round by the opening.
void doorway_level(Scene& s) {
    box(s, {0, -0.5f, 0}, {20, 1, 20}, "Floor");
    box(s, {0, 1, -3.85f}, {1, 2, 6.3f}, "WallLow");   // z in [-7, -0.7]
    box(s, {0, 1, 5.35f}, {1, 2, 9.3f}, "WallHigh");   // z in [0.7, 10]
    const Entity small = s.create("SmallSurface");
    NavMeshSurfaceComponent thin;
    thin.agent_radius = 0.3f;
    s.world().add<NavMeshSurfaceComponent>(small, thin);
    const Entity large = s.create("LargeSurface");
    NavMeshSurfaceComponent wide;
    wide.agent_radius = 0.8f;
    wide.agent_type = "Large";
    s.world().add<NavMeshSurfaceComponent>(large, wide);
}

} // namespace

TEST_CASE("navigation: each agent type gets its own navmesh from its NavMeshSurface (ADR-2699)") {
    Scene s;
    doorway_level(s);
    NavigationSystem nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.agent_type().empty());
    REQUIRE(nav.agent_types() == std::vector<std::string>{"Large"});
    NavigationSystem& large = nav.for_agent_type("Large");
    REQUIRE(&large != &nav);
    CHECK(large.agent_type() == "Large");
    CHECK(large.valid());
    CHECK(&nav.for_agent_type("") == &nav);
    CHECK(&nav.for_agent_type("Giant") == &nav); // no surface names it: the default navmesh
    CHECK(&large.for_agent_type("") == &large);  // child systems have no children

    std::vector<math::Vec3> path;
    bool partial = true;
    REQUIRE(nav.find_path({-5, 0, 0}, {5, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(path_length(path) < 10.5f); // straight through the doorway
    REQUIRE(large.find_path({-5, 0, 0}, {5, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
    bool round = false;
    for (const auto& p : path) round |= p.z < -7.0f;
    CHECK(round); // the doorway is too narrow for 0.8 m clearance
    // Clearance shows on queries: right by the doorway post only the thin mesh reaches.
    const auto thin_near = nav.nearest({-0.55f, 0, 0}, {1, 2, 1});
    const auto wide_near = large.nearest({-0.55f, 0, 0}, {1, 2, 1});
    REQUIRE(thin_near.has_value());
    REQUIRE(wide_near.has_value());
    CHECK(thin_near->x > wide_near->x + 0.3f);

    // Both meshes are drawn.
    std::vector<DebugLine> all, own;
    nav.debug_lines(all, false);
    large.debug_lines(own, false);
    CHECK(all.size() > own.size());
    CHECK(own.size() > 8);

    // No typed surface, no child systems; a type no surface names walks the default mesh.
    s.world().remove<NavMeshSurfaceComponent>(s.find_by_name("LargeSurface"));
    REQUIRE(nav.ensure_built(s).ok());
    CHECK(nav.agent_types().empty());
}

TEST_CASE("navigation: agents walk the navmesh of their agent type and only avoid their own type (ADR-2699)") {
    Scene s;
    doorway_level(s);
    const auto agent = [&](const char* name, float radius, const char* type) {
        const Entity e = s.create(name);
        s.world().get<Transform>(e)->position = {-5, 0, 0};
        NavAgentComponent a;
        a.speed = 5;
        a.radius = radius;
        a.agent_type = type;
        s.world().add<NavAgentComponent>(e, a);
        return e;
    };
    const Entity small = agent("Small", 0.3f, "");
    const Entity big = agent("Big", 0.8f, "Large");
    s.world().get<Transform>(big)->position = {-5, 0, -1.5f};

    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    // Agent calls work before the first update: the type's system is created on demand.
    REQUIRE(nav.set_destination(s, big, {5, 0, -1.5f}));
    REQUIRE(nav.set_destination(s, small, {5, 0, 0}));
    NavigationSystem& large = nav.for_agent_type("Large");
    REQUIRE(&large != &nav);
    CHECK(&nav.for_agent(s, big) == &large);
    CHECK(&nav.for_agent(s, small) == &nav);
    CHECK(nav.agent_state(big).has_destination); // routed to the child system
    CHECK(large.agent_state(big).has_destination);

    float small_min_z = 100, big_min_z = 100;
    for (int i = 0; i < 60 * 20 && !(nav.agent_state(big).reached && nav.agent_state(small).reached); ++i) {
        sim.tick(s, 1.0f / 60.0f);
        small_min_z = std::min(small_min_z, s.world().get<Transform>(small)->position.z);
        big_min_z = std::min(big_min_z, s.world().get<Transform>(big)->position.z);
    }
    CHECK(nav.agent_state(small).reached);
    CHECK(nav.agent_state(big).reached);
    CHECK(horizontal(s.world().get<Transform>(small)->position, {5, 0, 0}) <= 0.3f);
    CHECK(horizontal(s.world().get<Transform>(big)->position, {5, 0, -1.5f}) <= 0.3f);
    CHECK(small_min_z > -2.0f); // through the doorway
    CHECK(big_min_z < -7.0f);   // round by the wide opening
    CHECK(nav.stats().agents == 1);
    CHECK(large.stats().agents == 1);

    // Changing the type moves the agent to the other system.
    s.world().get<NavAgentComponent>(big)->agent_type.clear();
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.stats().agents == 2);
    CHECK(large.stats().agents == 0);
    CHECK(nav.agent_state(big).active);
    nav.stop(s, big);
    CHECK_FALSE(nav.agent_state(big).has_destination);

    // Removing the typed surface drops its system; its agents fall back to the default mesh.
    s.world().get<NavAgentComponent>(small)->agent_type = "Large";
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.stats().agents == 1);
    s.world().remove<NavMeshSurfaceComponent>(s.find_by_name("LargeSurface"));
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.agent_types().empty());
    CHECK(nav.stats().agents == 2);
    CHECK(nav.agent_state(small).active);
}

TEST_CASE("navigation: agent types are reflected and serialize (ADR-2699)") {
    register_components();
    Scene s;
    doorway_level(s);
    const Entity e = s.create("Agent");
    NavAgentComponent a;
    a.agent_type = "Large";
    s.world().add<NavAgentComponent>(e, a);
    const json::Value doc = s.save();
    Scene t;
    REQUIRE(t.load(doc).ok());
    const auto* back = t.world().get<NavAgentComponent>(t.find_by_name("Agent"));
    REQUIRE(back);
    CHECK(back->agent_type == "Large");
    const auto* surf = t.world().get<NavMeshSurfaceComponent>(t.find_by_name("LargeSurface"));
    REQUIRE(surf);
    CHECK(surf->agent_type == "Large");
    CHECK(surf->agent_radius == doctest::Approx(0.8f));
}

TEST_CASE("navigation: a streaming extent keeps the tile grid while cells load and unload (ADR-2706)") {
    // Four 20 x 20 m cells in a row along x; only the west one is loaded at first.
    const auto cell = [](Scene& s, int i) { return box(s, {-30.0f + 20.0f * static_cast<float>(i), -0.5f, 0}, {20, 1, 20}, "Cell"); };
    const auto surface = [](Scene& s) {
        NavMeshSurfaceComponent c;
        c.tile_size = 6.0f;
        s.world().add<NavMeshSurfaceComponent>(s.create("Navigation"), c);
    };
    math::Aabb world;
    world.expand({-40, -1, -10});
    world.expand({40, 0, 10});

    SUBCASE("without an extent a cell beyond the loaded bounds rebuilds every tile") {
        Scene s;
        surface(s);
        cell(s, 0);
        NavigationSystem nav;
        REQUIRE(nav.ensure_built(s).ok());
        cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().tiles_rebuilt == nav.stats().tiles); // the grid grew: full rebuild
    }

    SUBCASE("with an extent cells swap only their tiles and revisits reuse cooked tiles") {
        Scene s;
        surface(s);
        cell(s, 0);
        NavigationSystem nav;
        nav.set_streaming_extent(world);
        CHECK(nav.streaming_extent().has_value());
        REQUIRE(nav.ensure_built(s).ok());
        REQUIRE(nav.valid());
        const std::uint32_t west_tiles = nav.stats().tiles;
        CHECK(west_tiles >= 9);
        std::vector<math::Vec3> path;
        bool partial = false;

        // Stream the next cell in: only the tiles it covers (plus the shared border) re-cook.
        Entity east = cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        const std::uint32_t both_tiles = nav.stats().tiles, first_cook = nav.stats().tiles_rebuilt;
        const std::uint32_t both_polys = nav.stats().polygons;
        CHECK(both_tiles > west_tiles);
        CHECK(first_cook < both_tiles);
        CHECK(nav.stats().tiles_reused == 0);
        CHECK(nav.stats().tile_cache_entries >= both_tiles);
        CHECK(nav.stats().tile_cache_bytes > 0);
        REQUIRE(nav.find_path({-35, 0, 0}, {-5, 0, 0}, path, &partial));
        CHECK_FALSE(partial);

        // Stream it out: its tiles go away and the path stops at the border.
        s.destroy(east);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().tiles == west_tiles);
        CHECK(nav.stats().tiles_rebuilt < both_tiles);
        const bool found = nav.find_path({-35, 0, 0}, {-5, 0, 0}, path, &partial);
        CHECK((!found || partial));

        // Stream it back in: every walkable tile comes from the cache, nothing is cooked.
        east = cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().tiles == both_tiles);
        CHECK(nav.stats().polygons == both_polys);
        CHECK(nav.stats().tiles_rebuilt == first_cook);
        CHECK(nav.stats().tiles_reused > 0);
        REQUIRE(nav.find_path({-35, 0, 0}, {-5, 0, 0}, path, &partial));
        CHECK_FALSE(partial);
        CHECK(horizontal(path.back(), {-5, 0, 0}) < 0.3f);

        // The far cells load without touching the grid either.
        cell(s, 3);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().tiles_rebuilt < nav.stats().tiles);

        // Clearing the extent fits the grid to the loaded geometry again. Cells 0 to 3 now span the
        // whole extent, so the fitted grid is the same one and nothing re-cooks.
        const std::uint32_t builds = nav.stats().builds;
        nav.set_streaming_extent(std::nullopt);
        CHECK_FALSE(nav.streaming_extent().has_value());
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().builds == builds + 1);
        CHECK(nav.stats().tiles_rebuilt == 0);
        CHECK(nav.valid());
    }

    SUBCASE("a zero tile cache budget cooks every time") {
        Scene s;
        surface(s);
        cell(s, 0);
        NavigationSettings settings;
        settings.tile_cache_bytes = 0;
        NavigationSystem nav(settings);
        nav.set_streaming_extent(world);
        REQUIRE(nav.ensure_built(s).ok());
        Entity east = cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        s.destroy(east);
        REQUIRE(nav.ensure_built(s).ok());
        cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(nav.stats().tiles_reused == 0);
        CHECK(nav.stats().tile_cache_entries == 0);
    }

    SUBCASE("agent types share the extent") {
        Scene s;
        NavMeshSurfaceComponent big;
        big.tile_size = 6.0f;
        big.agent_type = "ogre";
        big.agent_radius = 1.0f;
        s.world().add<NavMeshSurfaceComponent>(s.create("Ogres"), big);
        surface(s);
        cell(s, 0);
        NavigationSystem nav;
        nav.set_streaming_extent(world);
        REQUIRE(nav.ensure_built(s).ok());
        NavigationSystem& ogre = nav.for_agent_type("ogre");
        REQUIRE(&ogre != &nav);
        CHECK(ogre.streaming_extent().has_value());
        cell(s, 1);
        REQUIRE(nav.ensure_built(s).ok());
        CHECK(ogre.stats().tiles_rebuilt < ogre.stats().tiles);
    }
}

TEST_CASE("navigation: a navmesh with no agents still follows geometry changes once built (ADR-2706)") {
    Scene s;
    box(s, {-10, -0.5f, 0}, {20, 1, 20}, "West");
    NavigationSystem nav;
    nav.update(s, 1.0f); // nothing asked for a navmesh: nothing is built
    CHECK(nav.stats().builds == 0);
    REQUIRE(nav.ensure_built(s).ok()); // a script or AI query builds it
    std::vector<math::Vec3> path;
    bool partial = false;
    CHECK_FALSE((nav.find_path({-15, 0, 0}, {15, 0, 0}, path, &partial) && !partial));
    box(s, {10, -0.5f, 0}, {20, 1, 20}, "East"); // a streamed cell loads
    nav.update(s, 0.3f); // past rebuild_check_interval
    CHECK(nav.stats().builds == 2);
    REQUIRE(nav.find_path({-15, 0, 0}, {15, 0, 0}, path, &partial));
    CHECK_FALSE(partial);
}
