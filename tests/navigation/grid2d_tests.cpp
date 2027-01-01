// SPDX-License-Identifier: Apache-2.0
// 2D grid navigation (ADR-0440): walkability from static 2D colliders and tilemap shapes, A*
// with line-of-sight smoothing, rebuilds on change and NavAgent2D movement.
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numbers>
#include <ostream>
#include <vector>

// Sanitizer builds run this code several times slower, so timing budgets scale with them.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr double kNavTimeScale = 4.0;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr double kNavTimeScale = 4.0;
#else
constexpr double kNavTimeScale = 1.0;
#endif
#else
constexpr double kNavTimeScale = 1.0;
#endif

using namespace gamut;
using namespace gamut::navigation;
using physics::Collider2DComponent;
using scene::Scene;
using scene::Transform;

namespace {

Entity wall(Scene& s, math::Vec2 centre, math::Vec2 size) {
    const Entity e = s.create("Wall");
    s.world().get<Transform>(e)->position = {centre.x, centre.y, 0};
    Collider2DComponent c;
    c.size = size;
    s.world().add<Collider2DComponent>(e, c);
    return e;
}

float length(const std::vector<math::Vec2>& p) {
    float l = 0;
    for (std::size_t i = 1; i < p.size(); ++i) l += std::hypot(p[i].x - p[i - 1].x, p[i].y - p[i - 1].y);
    return l;
}

bool clear_path(const Grid2D& g, const std::vector<math::Vec2>& p) {
    for (std::size_t i = 1; i < p.size(); ++i)
        if (!g.line_of_sight(p[i - 1], p[i])) return false;
    return true;
}

} // namespace

TEST_CASE("nav2d: open space gives a straight path") {
    Scene s;
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    std::vector<math::Vec2> path;
    REQUIRE(nav.find_path({-3, 0}, {3, 1}, path));
    CHECK(path.size() == 2);
    CHECK(path.back().x == doctest::Approx(3));
}

TEST_CASE("nav2d: paths go around a wall, stay clear and are near the shortest") {
    Scene s;
    wall(s, {0, 1}, {1, 10}); // x in [-0.5, 0.5], y in [-4, 6]
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    REQUIRE(nav.grid());
    CHECK(nav.grid()->blocked_cells() > 0);
    CHECK(nav.grid()->blocked_at({0, 0}));
    CHECK(nav.grid()->blocked_at({0.6f, 0})); // inside agent_radius (0.3) of the wall
    CHECK_FALSE(nav.grid()->blocked_at({1.0f, 0}));
    std::vector<math::Vec2> path;
    bool partial = true;
    REQUIRE(nav.find_path({-3, 0}, {3, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(path.size() >= 3);
    CHECK(clear_path(*nav.grid(), path));
    // Around the inflated bottom corners (+-0.8, -4.3): 2 * hypot(2.2, 4.3) + 1.6 = 11.26.
    CHECK(length(path) == doctest::Approx(2 * std::hypot(2.2f, 4.3f) + 1.6f).epsilon(0.05));
    CHECK(path.front().x == doctest::Approx(-3));
    CHECK(path.back().x == doctest::Approx(3));
}

TEST_CASE("nav2d: an enclosed goal gives a partial path to the closest point") {
    Scene s;
    // A closed 4 x 4 room around (10, 0) made of four walls.
    wall(s, {10, 2}, {4.5f, 0.5f});
    wall(s, {10, -2}, {4.5f, 0.5f});
    wall(s, {8, 0}, {0.5f, 4.5f});
    wall(s, {12, 0}, {0.5f, 4.5f});
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    std::vector<math::Vec2> path;
    bool partial = false;
    REQUIRE(nav.find_path({0, 0}, {10, 0}, path, &partial));
    CHECK(partial);
    // Ends just outside the room (beside a wall), as close to the goal as the walls allow.
    const math::Vec2 end = path.back();
    CHECK((end.x < 7.5f || end.x > 12.5f || std::fabs(end.y) > 2.5f));
    CHECK(std::hypot(end.x - 10, end.y) < 3.0f);
    CHECK(clear_path(*nav.grid(), path));
}

TEST_CASE("nav2d: tilemap shapes (boxes, loops with holes) block; one-way boxes do not") {
    Scene s;
    const Entity tm = s.create("Tilemap");
    physics::StaticShapes2DComponent shapes;
    shapes.boxes.push_back({{-1, -1}, {1, 1}, false});
    shapes.boxes.push_back({{4, -1}, {6, 1}, true});
    // A ring: outer square 20..30 counter-clockwise, hole 22..28 clockwise.
    shapes.loops.push_back({{20, -5}, {30, -5}, {30, 5}, {20, 5}});
    shapes.loops.push_back({{22, -3}, {22, 3}, {28, 3}, {28, -3}});
    s.world().add<physics::StaticShapes2DComponent>(tm, shapes);
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    const Grid2D& g = *nav.grid();
    CHECK(g.blocked_at({0, 0}));
    CHECK_FALSE(g.blocked_at({5, 0}));
    CHECK(g.blocked_at({21, 0}));
    CHECK_FALSE(g.blocked_at({25, 0})); // the hole is walkable
    std::vector<math::Vec2> path;
    bool partial = false;
    REQUIRE(nav.find_path({15, 0}, {25, 0}, path, &partial));
    CHECK(partial); // the hole has no way in
}

TEST_CASE("nav2d: blocked start or goal snaps to the nearest free cell; too large areas fail") {
    Scene s;
    wall(s, {0, 0}, {2, 2});
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    std::vector<math::Vec2> path;
    REQUIRE(nav.find_path({0, 0}, {5, 0}, path));
    CHECK(path.size() >= 2);
    CHECK_FALSE(nav.grid()->blocked_at(path[1]));

    Scene big;
    const Entity g = big.create("Grid");
    NavGrid2DComponent settings;
    settings.cell_size = 0.01f;
    settings.bounds_min = {-500, -500};
    settings.bounds_max = {500, 500};
    big.world().add<NavGrid2DComponent>(g, settings);
    Navigator2D huge;
    const Status st = huge.build(big);
    CHECK_FALSE(st.ok());
    CHECK_FALSE(huge.valid());
}

TEST_CASE("nav2d: huge and non-finite positions are sampled safely (ADR-1320)") {
    Scene s;
    wall(s, {0, 0}, {2, 2});
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    const Grid2D& g = *nav.grid();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    // A segment from far outside the grid still hits the wall it crosses, and misses the one it passes.
    CHECK_FALSE(g.line_of_sight({-1e30f, 0}, {1e30f, 0}));
    CHECK_FALSE(g.line_of_sight({-1e9f, 0.25f}, {3, 0.25f}));
    CHECK(g.line_of_sight({-1e30f, 50}, {1e30f, 50}));
    CHECK_FALSE(g.line_of_sight({nan, 0}, {0, 5}));
    CHECK_FALSE(g.blocked_at({1e30f, 0}));
    CHECK_FALSE(g.blocked_at({nan, nan}));
    // A far goal used to walk a third of a cell at a time for the whole distance.
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<math::Vec2> path;
    (void)nav.find_path({-3, 0}, {1e8f, 0}, path);
    (void)nav.find_path({-3, 0}, {nan, 0}, path);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 1000.0 * kNavTimeScale);
    // Path ends far outside the grid clamp onto its border without an out-of-range conversion
    // (ADR-1325; checked by the UBSan build).
    CHECK(nav.find_path({-1e30f, 0}, {3, 0}, path));
    CHECK(nav.find_path({-3, 0}, {1e30f, 0.5f}, path));
}

TEST_CASE("nav2d: agents walk around walls; the grid rebuilds when a wall appears") {
    Scene s;
    wall(s, {0, 1}, {1, 10});
    const Entity npc = s.create("Npc");
    s.world().get<Transform>(npc)->position = {-3, 0, 0};
    NavAgent2DComponent a;
    a.speed = 4;
    s.world().add<NavAgent2DComponent>(npc, a);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().stats().builds == 1);
    REQUIRE(nav.nav2d().set_destination(s, npc, {3, 0}));
    float closest_to_wall = 1e9f;
    int frames = 0;
    for (; frames < 60 * 10 && !nav.nav2d().agent_state(npc).reached; ++frames) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 p = s.world().get<Transform>(npc)->position;
        if (p.y > -4 && p.y < 6) closest_to_wall = std::min(closest_to_wall, std::fabs(p.x) - 0.5f);
    }
    CHECK(nav.nav2d().agent_state(npc).reached);
    const math::Vec3 p = s.world().get<Transform>(npc)->position;
    CHECK(std::hypot(p.x - 3, p.y) < 0.1f);
    CHECK(closest_to_wall > 0.15f); // never walked through the wall
    // Arrived: no further movement.
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(std::hypot(s.world().get<Transform>(npc)->position.x - p.x, s.world().get<Transform>(npc)->position.y - p.y) < 1e-4f);

    // A new wall: the change check rebuilds the grid and paths bend around it.
    wall(s, {6, 0}, {1, 6});
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().stats().builds == 2);
    std::vector<math::Vec2> path;
    REQUIRE(nav.nav2d().find_path({3, 0}, {9, 0}, path));
    CHECK(path.size() >= 3);
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().stats().builds == 2); // no change, no rebuild
}

TEST_CASE("nav2d: top-down CharacterController2D agents walk through the character mover") {
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    Scene s;
    wall(s, {0, 1}, {1, 10});
    const Entity npc = s.create("Npc");
    s.world().get<Transform>(npc)->position = {-3, 0, 0};
    physics::CharacterController2DComponent cc;
    cc.top_down = true;
    cc.size = {0.4f, 0.4f};
    s.world().add<physics::CharacterController2DComponent>(npc, cc);
    s.world().add<NavAgent2DComponent>(npc, NavAgent2DComponent{});
    NavigationSystem nav;
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *world.value());
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.nav2d().set_destination(s, npc, {3, 0}));
    for (int f = 0; f < 60 * 15 && !nav.nav2d().agent_state(npc).reached; ++f) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().agent_state(npc).reached);
    const math::Vec3 p = s.world().get<Transform>(npc)->position;
    CHECK(std::hypot(p.x - 3, p.y) < 0.2f);
}

// ---- agent avoidance (ADR-0495) -----------------------------------------------------------------

TEST_CASE("nav2d avoidance: ORCA lines and the velocity solver") {
    // Head-on, 4 units apart, closing at 2 m/s each: both must give up some of their velocity.
    Avoidance2DAgent a{.position = {0, 0}, .velocity = {2, 0}, .preferred = {2, 0}, .radius = 0.5f, .max_speed = 2};
    Avoidance2DAgent b{.position = {4, 0}, .velocity = {-2, 0}, .preferred = {-2, 0}, .radius = 0.5f, .max_speed = 2};
    const VelocityLine la = orca_line(a, b, 2.0f, 0.1f, 0.5f);
    CHECK(std::fabs(std::hypot(la.direction.x, la.direction.y) - 1.0f) < 1e-4f);
    // The current velocity collides within the horizon, so it is outside the allowed half-plane.
    const auto allowed = [](const VelocityLine& l, math::Vec2 v) {
        return l.direction.x * (l.point.y - v.y) - l.direction.y * (l.point.x - v.x) <= 1e-4f;
    };
    CHECK_FALSE(allowed(la, a.velocity));
    const VelocityLine lines[] = {la};
    bool infeasible = true;
    const math::Vec2 v = solve_velocity(lines, 2.0f, a.preferred, &infeasible);
    CHECK_FALSE(infeasible);
    CHECK(allowed(la, v));
    CHECK(std::hypot(v.x, v.y) <= 2.0f + 1e-4f);
    // Far apart (beyond the horizon): the preferred velocity is already allowed.
    b.position = {40, 0};
    const VelocityLine far[] = {orca_line(a, b, 2.0f, 0.1f, 0.5f)};
    const math::Vec2 vf = solve_velocity(far, 2.0f, a.preferred);
    CHECK(std::fabs(vf.x - 2.0f) < 1e-4f);
    CHECK(std::fabs(vf.y) < 1e-4f);
    // No lines: the preferred velocity clamped to the speed limit.
    const math::Vec2 vc = solve_velocity({}, 1.0f, {3, 4});
    CHECK(std::fabs(std::hypot(vc.x, vc.y) - 1.0f) < 1e-4f);
    // Overlapping agents are pushed apart within the step.
    b.position = {0.5f, 0};
    b.velocity = {};
    a.velocity = {};
    const VelocityLine push[] = {orca_line(a, b, 2.0f, 0.1f, 1.0f)};
    const math::Vec2 vp = solve_velocity(push, 20.0f, {0, 0});
    CHECK(vp.x < -1.0f); // away from b, to cover the 0.5 overlap in 0.1 s
    // Boxed in from every side: the least-violation fallback still returns a finite velocity.
    std::vector<VelocityLine> boxed;
    for (int k = 0; k < 6; ++k) {
        const float ang = static_cast<float>(k) * 1.0471976f;
        boxed.push_back({{std::cos(ang) * 1.0f, std::sin(ang) * 1.0f}, {-std::sin(ang), std::cos(ang)}});
    }
    for (auto& l : boxed) l.direction = {-l.direction.x, -l.direction.y}; // allowed side: outside each line -> none
    const math::Vec2 vb = solve_velocity(boxed, 1.0f, {0, 0}, &infeasible);
    CHECK(std::isfinite(vb.x));
    CHECK(std::isfinite(vb.y));
}

namespace {
struct Crowd {
    Scene s;
    NavigationSystem nav;
    gameplay::Simulation sim;
    Crowd() { add_navigation_systems(sim, nav); }
    Entity agent(math::Vec2 p, float speed = 2.0f, bool avoid = true) {
        const Entity e = s.create("Agent");
        s.world().get<Transform>(e)->position = {p.x, p.y, 0};
        NavAgent2DComponent a;
        a.speed = speed;
        a.avoidance = avoid;
        a.radius = 0.4f;
        a.repath_interval = 0.25f;
        s.world().add<NavAgent2DComponent>(e, a);
        return e;
    }
    math::Vec2 pos(Entity e) {
        const math::Vec3 p = s.world().get<Transform>(e)->position;
        return {p.x, p.y};
    }
};
float gap(math::Vec2 a, math::Vec2 b) { return std::hypot(a.x - b.x, a.y - b.y); }
} // namespace

TEST_CASE("nav2d avoidance: two agents swap places head-on without passing through each other") {
    Crowd c;
    wall(c.s, {0, 30}, {1, 1}); // far away: only gives the grid an area
    const Entity a = c.agent({-4, 0});
    const Entity b = c.agent({4, 0});
    c.sim.tick(c.s, 1.0f / 60.0f);
    REQUIRE(c.nav.nav2d().set_destination(c.s, a, {4, 0}));
    REQUIRE(c.nav.nav2d().set_destination(c.s, b, {-4, 0}));
    float closest = 1e9f, sideways = 0;
    int f = 0;
    for (; f < 60 * 12 && !(c.nav.nav2d().agent_state(a).reached && c.nav.nav2d().agent_state(b).reached); ++f) {
        c.sim.tick(c.s, 1.0f / 60.0f);
        closest = std::min(closest, gap(c.pos(a), c.pos(b)));
        sideways = std::max(sideways, std::fabs(c.pos(a).y));
    }
    CAPTURE(f);
    CHECK(c.nav.nav2d().agent_state(a).reached);
    CHECK(c.nav.nav2d().agent_state(b).reached);
    CHECK(closest > 0.8f * 0.9f); // radii 0.4 + 0.4, with a little step slack
    CHECK(sideways > 0.2f);       // they stepped aside rather than through
    CHECK(gap(c.pos(a), {4, 0}) < 0.2f);
    CHECK(gap(c.pos(b), {-4, 0}) < 0.2f);
    CHECK(c.nav.nav2d().stats().avoidance_pairs == 0); // both arrived: nobody avoids any more

    // With avoidance off the same walk goes straight through.
    Crowd d;
    wall(d.s, {0, 30}, {1, 1});
    const Entity x = d.agent({-4, 0}, 2.0f, false);
    const Entity y = d.agent({4, 0}, 2.0f, false);
    d.sim.tick(d.s, 1.0f / 60.0f);
    REQUIRE(d.nav.nav2d().set_destination(d.s, x, {4, 0}));
    REQUIRE(d.nav.nav2d().set_destination(d.s, y, {-4, 0}));
    float closest_off = 1e9f;
    for (int i = 0; i < 60 * 6; ++i) {
        d.sim.tick(d.s, 1.0f / 60.0f);
        closest_off = std::min(closest_off, gap(d.pos(x), d.pos(y)));
    }
    CHECK(closest_off < 0.2f);
}

TEST_CASE("nav2d avoidance: walkers go around an idle agent, which is not pushed") {
    Crowd c;
    wall(c.s, {0, 30}, {1, 1});
    const Entity idle = c.agent({0, 0});
    const Entity walker = c.agent({-4, 0.05f});
    c.sim.tick(c.s, 1.0f / 60.0f);
    REQUIRE(c.nav.nav2d().set_destination(c.s, walker, {4, 0}));
    float closest = 1e9f;
    for (int f = 0; f < 60 * 10 && !c.nav.nav2d().agent_state(walker).reached; ++f) {
        c.sim.tick(c.s, 1.0f / 60.0f);
        closest = std::min(closest, gap(c.pos(idle), c.pos(walker)));
    }
    CHECK(c.nav.nav2d().agent_state(walker).reached);
    CHECK(closest > 0.8f * 0.9f);
    CHECK(gap(c.pos(idle), {0, 0}) < 1e-5f); // idle agents stay where the game put them
}

TEST_CASE("nav2d avoidance: 400 agents crossing stay apart within a frame budget") {
    Crowd c;
    wall(c.s, {0, 60}, {1, 1});
    std::vector<Entity> left, right;
    for (int row = 0; row < 20; ++row)
        for (int col = 0; col < 10; ++col) {
            left.push_back(c.agent({-20.0f - col * 1.2f, -12.0f + row * 1.2f}, 2.5f));
            right.push_back(c.agent({20.0f + col * 1.2f, -12.0f + row * 1.2f + 0.6f}, 2.5f));
        }
    c.sim.tick(c.s, 1.0f / 30.0f);
    for (std::size_t i = 0; i < left.size(); ++i) {
        REQUIRE(c.nav.nav2d().set_destination(c.s, left[i], c.pos(right[i])));
        REQUIRE(c.nav.nav2d().set_destination(c.s, right[i], c.pos(left[i])));
    }
    double worst_ms = 0, total_ms = 0;
    int overlaps = 0;
    const int frames = 30 * 90;
    for (int f = 0; f < frames; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        c.sim.tick(c.s, 1.0f / 30.0f);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        worst_ms = std::max(worst_ms, ms);
        total_ms += ms;
        if (f % 15 == 0) {
            std::vector<math::Vec2> p;
            for (Entity e : left) p.push_back(c.pos(e));
            for (Entity e : right) p.push_back(c.pos(e));
            for (std::size_t i = 0; i < p.size(); ++i)
                for (std::size_t j = i + 1; j < p.size(); ++j)
                    if (gap(p[i], p[j]) < 0.8f * 0.5f) ++overlaps; // deeper than half the radii
        }
    }
    const auto& st = c.nav.nav2d().stats();
    MESSAGE("400 agents: mean " << total_ms / frames << " ms, worst " << worst_ms << " ms per update; overlaps " << overlaps);
    CHECK(overlaps == 0);
    int arrived = 0;
    for (Entity e : left) arrived += c.nav.nav2d().agent_state(e).reached ? 1 : 0;
    for (Entity e : right) arrived += c.nav.nav2d().agent_state(e).reached ? 1 : 0;
    MESSAGE("arrived " << arrived << " of 400; infeasible last frame " << st.avoidance_infeasible);
    CHECK(arrived >= 390); // measured: 400 of 400 (dense formations swapping through each other)
    // Generous for Debug runners; ASan/UBSan measured 30.5 ms (run 51840691010), so sanitizer
    // builds get four times the budget.
    CHECK(total_ms / frames < 25.0 * kNavTimeScale);
}

TEST_CASE("nav2d avoidance: arrived agents step aside unless yield_when_arrived is off") {
    for (const bool yield : {true, false}) {
        Crowd c;
        wall(c.s, {0, 30}, {1, 1});
        const Entity parked = c.agent({0, 0});
        c.s.world().get<NavAgent2DComponent>(parked)->yield_when_arrived = yield;
        const Entity walker = c.agent({-4, 0.1f});
        c.sim.tick(c.s, 1.0f / 60.0f);
        REQUIRE(c.nav.nav2d().set_destination(c.s, parked, {0, 0})); // arrives at once
        c.sim.tick(c.s, 1.0f / 60.0f);
        REQUIRE(c.nav.nav2d().agent_state(parked).reached);
        // The walker wants the spot the parked agent stands on.
        REQUIRE(c.nav.nav2d().set_destination(c.s, walker, {0.2f, 0}));
        float closest = 1e9f;
        for (int f = 0; f < 60 * 8 && !c.nav.nav2d().agent_state(walker).reached; ++f) {
            c.sim.tick(c.s, 1.0f / 60.0f);
            closest = std::min(closest, gap(c.pos(parked), c.pos(walker)));
        }
        CAPTURE(yield);
        CHECK(c.nav.nav2d().agent_state(parked).reached); // still counts as arrived
        CHECK(closest > 0.8f * 0.85f);
        if (yield) {
            CHECK(c.nav.nav2d().agent_state(walker).reached); // the parked agent made room
            CHECK(gap(c.pos(parked), {0, 0}) > 0.3f);
        } else {
            CHECK_FALSE(c.nav.nav2d().agent_state(walker).reached); // blocked by a fixed obstacle
            CHECK(gap(c.pos(parked), {0, 0}) < 1e-5f);
        }
        // Once things settle the parked agent stops (no drift).
        for (int i = 0; i < 120; ++i) c.sim.tick(c.s, 1.0f / 60.0f);
        const math::Vec2 rest = c.pos(parked);
        for (int i = 0; i < 30; ++i) c.sim.tick(c.s, 1.0f / 60.0f);
        CHECK(gap(c.pos(parked), rest) < 1e-3f);
    }
}

namespace {

Entity area2d(Scene& s, math::Vec2 centre, math::Vec2 size, float cost, bool walkable = true) {
    const Entity e = s.create("Area");
    s.world().get<Transform>(e)->position = {centre.x, centre.y, 0};
    NavArea2DComponent a;
    a.size = size;
    a.cost = cost;
    a.walkable = walkable;
    s.world().add<NavArea2DComponent>(e, a);
    return e;
}

float max_abs_y(const std::vector<math::Vec2>& p) {
    float m = 0;
    for (const math::Vec2 q : p) m = std::max(m, std::fabs(q.y));
    return m;
}

// Highest area cost sampled along the path.
float worst_cost(const Grid2D& g, const std::vector<math::Vec2>& p) {
    float m = 1;
    for (std::size_t i = 1; i < p.size(); ++i)
        for (int k = 0; k <= 64; ++k) {
            const float t = static_cast<float>(k) / 64.0f;
            m = std::max(m, g.cost_at({p[i - 1].x + (p[i].x - p[i - 1].x) * t, p[i - 1].y + (p[i].y - p[i - 1].y) * t}));
        }
    return m;
}

} // namespace

TEST_CASE("nav2d: NavArea2D costs make paths go around expensive ground (ADR-1230)") {
    Scene s;
    wall(s, {0, 12}, {1, 1}); // something to size the grid around
    area2d(s, {0, 0}, {4, 6}, 10.0f);
    Navigator2D nav;
    REQUIRE(nav.build(s).ok());
    CHECK(nav.stats().areas == 1);
    REQUIRE(nav.grid());
    CHECK(nav.grid()->has_costs());
    CHECK(nav.grid()->cost_at({0, 0}) == doctest::Approx(10.0f));
    CHECK(nav.grid()->cost_at({-5, 0}) == doctest::Approx(1.0f));

    std::vector<math::Vec2> path;
    bool partial = true;
    REQUIRE(nav.find_path({-6, 0}, {6, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(max_abs_y(path) > 2.9f);                       // around the mud
    CHECK(worst_cost(*nav.grid(), path) == doctest::Approx(1.0f)); // string pulling kept off it
    CHECK(length(path) < 16.0f);
    CHECK(clear_path(*nav.grid(), path));

    // Cheap ground is crossed in a straight line.
    Scene cheap;
    wall(cheap, {0, 12}, {1, 1});
    area2d(cheap, {0, 0}, {4, 6}, 1.02f);
    Navigator2D nav2;
    REQUIRE(nav2.build(cheap).ok());
    REQUIRE(nav2.find_path({-6, 0}, {6, 0}, path));
    CHECK(max_abs_y(path) < 0.3f);
    CHECK(length(path) == doctest::Approx(12.0f).epsilon(0.02));

    // A goal inside the mud is still reached.
    REQUIRE(nav.find_path({-6, 0}, {0, 0}, path, &partial));
    CHECK_FALSE(partial);
    CHECK(std::hypot(path.back().x, path.back().y) < 1e-3f);
}

TEST_CASE("nav2d: unwalkable NavArea2D boxes block, rotate with the entity and rebuild the grid (ADR-1230)") {
    Scene s;
    wall(s, {0, 12}, {1, 1});
    const Entity gate = area2d(s, {0, 0}, {1, 16}, 1.0f, false); // across y in [-8, 8]
    const Entity npc = s.create("Npc");
    s.world().get<Transform>(npc)->position = {-4, 0, 0};
    NavAgent2DComponent a;
    a.speed = 6;
    s.world().add<NavAgent2DComponent>(npc, a);
    NavigationSystem nav;
    gameplay::Simulation sim;
    add_navigation_systems(sim, nav);
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(nav.nav2d().grid());
    CHECK(nav.nav2d().grid()->blocked_at({0, 0}));
    CHECK(nav.nav2d().stats().builds == 1);
    REQUIRE(nav.nav2d().set_destination(s, npc, {4, 0}));
    bool crossed_gate = false;
    for (int i = 0; i < 60 * 10 && !nav.nav2d().agent_state(npc).reached; ++i) {
        sim.tick(s, 1.0f / 60.0f);
        const math::Vec3 p = s.world().get<Transform>(npc)->position;
        crossed_gate |= std::fabs(p.x) < 0.4f && std::fabs(p.y) < 7.9f;
    }
    CHECK(nav.nav2d().agent_state(npc).reached);
    CHECK_FALSE(crossed_gate);

    // Turning the box 90 degrees moves the cut-out; the change check rebuilds.
    s.world().get<Transform>(gate)->rotation = math::Quat::axis_angle({0, 0, 1}, std::numbers::pi_v<float> * 0.5f);
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().stats().builds == 2);
    CHECK_FALSE(nav.nav2d().grid()->blocked_at({0, 5}));
    CHECK(nav.nav2d().grid()->blocked_at({5, 0}));

    // Disabled: ignored.
    s.world().get<NavArea2DComponent>(gate)->enabled = false;
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(nav.nav2d().stats().builds == 3);
    CHECK(nav.nav2d().stats().areas == 0);
    CHECK_FALSE(nav.nav2d().grid()->blocked_at({5, 0}));
}

TEST_CASE("nav2d: NavArea2D is reflected and serializes (ADR-1230)") {
    register_components();
    REQUIRE(scene::SerializerRegistry::instance().by_name("NavArea2D"));
    Scene s;
    NavArea2DComponent a;
    a.size = {3, 7};
    a.offset = {1, -1};
    a.cost = 4.5f;
    a.walkable = false;
    s.world().add<NavArea2DComponent>(s.create("Water"), a);
    Scene t;
    REQUIRE(t.load(s.save()).ok());
    const auto* back = t.world().get<NavArea2DComponent>(t.find_by_name("Water"));
    REQUIRE(back);
    CHECK(*back == a);
}

TEST_CASE("nav2d avoidance: agents at huge or non-finite positions are hashed safely (ADR-1332)") {
    // Cell indices came from an unchecked float-to-int conversion (undefined past int range,
    // caught by UBSan); they now saturate. Two far-away agents still avoid each other.
    const float far = 1e30f;
    std::vector<Avoidance2DAgent> agents{
        {.position = {far, far}, .velocity = {0, 0}, .preferred = {1, 0}, .radius = 0.5f, .max_speed = 2},
        {.position = {-far, std::numeric_limits<float>::quiet_NaN()}, .velocity = {0, 0}, .preferred = {0, 1}, .radius = 0.5f, .max_speed = 2},
        {.position = {0, 0}, .velocity = {0, 0}, .preferred = {1, 0}, .radius = 0.5f, .max_speed = 2},
    };
    std::vector<math::Vec2> out;
    solve_avoidance_2d(agents, {}, 1.0f / 60.0f, out);
    REQUIRE(out.size() == 3);
    CHECK(out[2].x == doctest::Approx(1.0f)); // alone at the origin: keeps its preferred velocity
}
