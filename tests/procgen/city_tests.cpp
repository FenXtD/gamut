// SPDX-License-Identifier: Apache-2.0
// Procedural city (ADR-0202): layout, meshes, scene build, traffic and pedestrians.
#include "gamut/procgen/city.hpp"

#include "gamut/animation/crowd.hpp"
#include "gamut/core/json.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/traffic/traffic.hpp"
#include "../timing_budget.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::procgen;
using math::Vec3;

namespace {

bool inside(const Rect& in, const Rect& out, float eps = 1e-3f) {
    return in.min.x >= out.min.x - eps && in.min.y >= out.min.y - eps && in.max.x <= out.max.x + eps && in.max.y <= out.max.y + eps;
}

bool overlaps(const Rect& a, const Rect& b, float eps = 1e-3f) {
    return a.min.x < b.max.x - eps && b.min.x < a.max.x - eps && a.min.y < b.max.y - eps && b.min.y < a.max.y - eps;
}

City make(std::uint32_t seed, std::uint32_t cols = 5, std::uint32_t rows = 4) {
    CitySettings s;
    s.seed = seed;
    s.columns = cols;
    s.rows = rows;
    auto c = generate_city(s);
    REQUIRE(c);
    return std::move(c).value();
}


} // namespace

TEST_CASE("procgen city: deterministic layout with nested, contained buildings") {
    const City a = make(7);
    const City b = make(7);
    const City c = make(8);
    REQUIRE(a.buildings.size() == b.buildings.size());
    REQUIRE(a.props.size() == b.props.size());
    for (std::size_t i = 0; i < a.buildings.size(); ++i) {
        CHECK(a.buildings[i].lot.min.x == b.buildings[i].lot.min.x);
        CHECK(a.buildings[i].height() == b.buildings[i].height());
    }
    CHECK(a.xs == b.xs);
    CHECK(a.xs != c.xs); // a different seed is a different city

    CHECK(a.blocks.size() == 20);
    CHECK(a.xs.size() == 6);
    CHECK(a.zs.size() == 5);
    CHECK(a.roads.nodes.size() == 30);
    CHECK(a.roads.roads.size() == 2 * 5 * 4 + 5 + 4);
    CHECK(a.walks.size() == a.blocks.size());
    CHECK(a.buildings.size() > 60);
    CHECK(a.props.size() > 100);

    std::size_t parks = 0, tall = 0, tiered = 0;
    for (const Block& bl : a.blocks) {
        parks += bl.park;
        CHECK(inside(bl.inner, bl.kerb));
    }
    for (std::size_t i = 0; i < a.buildings.size(); ++i) {
        const Building& bd = a.buildings[i];
        REQUIRE(bd.block < a.blocks.size());
        const Block& bl = a.blocks[bd.block];
        CHECK_FALSE(bl.park);
        CHECK(inside(bd.lot, bl.inner));
        REQUIRE_FALSE(bd.tiers.empty());
        CHECK(inside(bd.tiers[0].footprint, bd.lot));
        for (std::size_t t = 1; t < bd.tiers.size(); ++t) {
            CHECK(inside(bd.tiers[t].footprint, bd.tiers[t - 1].footprint));
            CHECK(bd.tiers[t].top > bd.tiers[t - 1].top);
        }
        CHECK(bd.floors >= a.settings.floors_min);
        CHECK(bd.floors <= a.settings.floors_max);
        CHECK(bd.style < kStyleCount);
        tall += bd.floors >= 12;
        tiered += bd.tiers.size() > 1;
        for (std::size_t j = i + 1; j < a.buildings.size(); ++j)
            if (a.buildings[j].block == bd.block) CHECK_FALSE(overlaps(bd.lot, a.buildings[j].lot));
    }
    CHECK(tall > 0);   // downtown rises
    CHECK(tiered > 0); // and steps back
    MESSAGE("seed 7: " << a.buildings.size() << " buildings, " << parks << " parks, " << tall << " tall, " << tiered << " tiered, "
                       << a.props.size() << " props");

    // Walk loops close and wrap.
    const WalkLoop& wl = a.walks[0];
    REQUIRE(wl.length > 0);
    Vec3 t0;
    const Vec3 p0 = wl.point_at(0.0f, &t0);
    const Vec3 p1 = wl.point_at(wl.length);
    const Vec3 p2 = wl.point_at(wl.length * 2.0f + 1.0f);
    const Vec3 p3 = wl.point_at(1.0f);
    CHECK(std::abs(p0.x - p1.x) < 1e-2f);
    CHECK(std::abs(p0.z - p1.z) < 1e-2f);
    CHECK(std::abs(p2.x - p3.x) < 1e-2f);
    CHECK(std::abs(p2.z - p3.z) < 1e-2f);
    CHECK(std::abs(math::dot(t0, t0) - 1.0f) < 1e-3f);
    // On the sidewalk: between the block's kerb and inner rects.
    const Block& bl0 = a.blocks[0];
    for (float s = 0; s < wl.length; s += 5.0f) {
        const Vec3 p = wl.point_at(s);
        CHECK(p.x >= bl0.kerb.min.x - 1e-2f);
        CHECK(p.x <= bl0.kerb.max.x + 1e-2f);
        CHECK(p.z >= bl0.kerb.min.y - 1e-2f);
        CHECK(p.z <= bl0.kerb.max.y + 1e-2f);
        const bool in_inner = p.x > bl0.inner.min.x + 1e-2f && p.x < bl0.inner.max.x - 1e-2f && p.z > bl0.inner.min.y + 1e-2f &&
                              p.z < bl0.inner.max.y - 1e-2f;
        CHECK_FALSE(in_inner);
    }

    // The road network makes a valid lane graph.
    const auto g = traffic::build_lane_graph(a.roads);
    CHECK(g.lanes.size() > a.roads.roads.size() * 2);
    CHECK_FALSE(g.signals.empty());
}

TEST_CASE("procgen city: settings are validated") {
    CitySettings s;
    s.columns = 0;
    CHECK_FALSE(generate_city(s));
    s = {};
    s.block_min = 120;
    s.block_max = 80;
    CHECK_FALSE(generate_city(s));
    s = {};
    s.block_min = s.block_max = 18; // too small for two avenues and sidewalks
    CHECK_FALSE(generate_city(s));
    s = {};
    s.floors_min = 10;
    s.floors_max = 3;
    CHECK_FALSE(generate_city(s));
    s = {};
    s.columns = s.rows = 1;
    CHECK(generate_city(s));
}

TEST_CASE("procgen city: meshes are outward-facing and split into cells") {
    const City city = make(3, 6, 6);
    const auto one = build_city_meshes(city, 0.0f);
    CHECK(one.size() == kCityLayerCount);
    const auto cells = build_city_meshes(city, 150.0f);
    CHECK(cells.size() > one.size());
    std::size_t tris_one = 0, tris_cells = 0;
    for (const auto& m : one) tris_one += m.mesh.indices.size() / 3;
    for (const auto& m : cells) tris_cells += m.mesh.indices.size() / 3;
    CHECK(tris_one == tris_cells); // splitting moves geometry, it does not add or drop any
    MESSAGE("6x6 city: " << tris_one << " triangles, " << cells.size() << " cell meshes");

    std::size_t bad = 0, degenerate = 0, total = 0, outside = 0;
    for (const auto& m : one) {
        const auto& me = m.mesh;
        REQUIRE(me.normals.size() == me.positions.size());
        REQUIRE(me.colors.size() == me.positions.size());
        REQUIRE(me.indices.size() % 3 == 0);
        for (std::size_t i = 0; i < me.indices.size(); i += 3) {
            const Vec3 a = me.positions[me.indices[i]], b = me.positions[me.indices[i + 1]], c = me.positions[me.indices[i + 2]];
            const Vec3 n = math::cross(b - a, c - a);
            const float len = std::sqrt(math::dot(n, n));
            ++total;
            if (len < 1e-6f) {
                ++degenerate;
                continue;
            }
            // Counter-clockwise front faces agree with the shading normal.
            if (math::dot(n, me.normals[me.indices[i]]) <= 0.0f) ++bad;
        }
        REQUIRE(me.bounds.valid());
        for (const Vec3& p : me.positions)
            if (p.x < me.bounds.min.x - 1e-3f || p.y > me.bounds.max.y + 1e-3f || p.y < -1e-3f) ++outside;
    }
    CHECK(bad == 0);
    CHECK(degenerate == 0);
    CHECK(outside == 0);
    CHECK(total > 10000);
}

TEST_CASE("procgen city: builds into a scene with transient content, traffic and pedestrians") {
    register_components();
    scene::Scene s;
    const scene::Entity owner = s.create("City");
    const scene::Entity car = s.create("Car", owner); // vehicle template
    s.world().add<scene::MeshRendererComponent>(car);
    CityComponent cc;
    cc.columns = 4;
    cc.rows = 3;
    cc.vehicles = 20;
    cc.pedestrians = 50;
    cc.pedestrian_model = Uuid{1, 2};
    s.world().add<CityComponent>(owner, cc);
    const std::string before = json::stringify(s.save());

    gameplay::Simulation sim;
    add_procgen_systems(sim);
    traffic::add_traffic_systems(sim);
    REQUIRE(sim.find("procgen.update") != nullptr);
    sim.tick(s, 1.0f / 30.0f);

    const CityStats* st = city_stats(s);
    REQUIRE(st != nullptr);
    REQUIRE(scene_city(s) != nullptr);
    CHECK(st->blocks == 12);
    CHECK(st->meshes >= 3);
    CHECK(st->triangles > 1000);
    CHECK(st->colliders == 1 + 12 + [&] {
              std::uint32_t n = 0;
              for (const auto& b : scene_city(s)->buildings) n += static_cast<std::uint32_t>(b.tiers.size());
              return n;
          }());
    CHECK(st->vehicles == 20);
    CHECK(st->pedestrians == 50);
    CHECK(s.world().count<animation::CrowdAgentComponent>() == 50);
    CHECK(s.world().count<PedestrianComponent>() == 50);
    CHECK(s.world().count<traffic::TrafficAgentComponent>() == 20);
    CHECK(s.world().count<physics::ColliderComponent>() == st->colliders);
    CHECK_FALSE(s.world().get<scene::MeshRendererComponent>(car)->visible); // template hidden
    CHECK(s.world().get<CityComponent>(owner)->built);

    // Generated content is not saved: the document only gains the built flag.
    const std::string after = json::stringify(s.save());
    CHECK(after.size() < before.size() + 64);
    CHECK(after.find("Generated City") == std::string::npos);
    CHECK(after.find("Pedestrian\"") == std::string::npos);

    // A second tick builds nothing more; pedestrians walk along their sidewalks.
    scene::Entity ped{};
    s.world().each<PedestrianComponent>([&](scene::Entity e, PedestrianComponent&) {
        if (ped == scene::Entity{}) ped = e;
    });
    const Vec3 p0 = s.world().get<scene::Transform>(ped)->position;
    const float speed = std::abs(s.world().get<PedestrianComponent>(ped)->speed);
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 30.0f);
    CHECK(s.world().count<PedestrianComponent>() == 50);
    const Vec3 p1 = s.world().get<scene::Transform>(ped)->position;
    const Vec3 d = p1 - p0;
    const float moved = std::sqrt(math::dot(d, d));
    CHECK(moved > speed * 0.5f);
    CHECK(moved < speed * 1.05f);

    // Loading the saved scene and ticking rebuilds the same city.
    scene::Scene s2;
    REQUIRE(s2.load(json::parse(before).value()));
    sim.tick(s2, 1.0f / 30.0f);
    REQUIRE(city_stats(s2) != nullptr);
    CHECK(city_stats(s2)->buildings == st->buildings);
    CHECK(city_stats(s2)->triangles == st->triangles);
}

TEST_CASE("procgen city: actuated signals, and pedestrians hold their phase red while crossing (ADR-1706)") {
    register_components();
    scene::Scene s;
    const scene::Entity owner = s.create("City");
    CityComponent cc;
    cc.columns = 4;
    cc.rows = 4;
    cc.vehicles = 40;
    cc.pedestrians = 80;
    cc.pedestrian_model = Uuid{1, 2};
    cc.colliders = false;
    cc.actuated_signals = true;
    s.world().add<CityComponent>(owner, cc);
    gameplay::Simulation sim;
    add_procgen_systems(sim);
    traffic::add_traffic_systems(sim);
    for (int i = 0; i < 30 * 30; ++i) sim.tick(s, 1.0f / 30.0f);
    const traffic::LaneGraph* g = traffic::traffic_graph(s);
    REQUIRE(g != nullptr);
    REQUIRE_FALSE(g->signals.empty());
    for (const traffic::Signal& sg : g->signals) CHECK(sg.actuated);
    const auto* tw = s.world().resource<traffic::TrafficWorld>();
    REQUIRE(tw != nullptr);
    CHECK(tw->signal_state.size() == g->signals.size());
    CHECK(tw->signal_holds.size() == g->signals.size());
    CHECK(traffic::traffic_stats(s)->mean_speed > 0.5f);
    CHECK(city_stats(s)->crossed > 0);

    // walk_time_left at an actuated signal follows its state.
    const std::vector<CrossingSignal> sigs = crossing_signals(*scene_city(s), *g);
    const auto at = std::find_if(sigs.begin(), sigs.end(), [](const CrossingSignal& c) { return c.signal != traffic::kNone; });
    REQUIRE(at != sigs.end());
    CrossingSignal cs = *at;
    cs.phase_mask = 1u << cs.phase;
    const traffic::Signal& sig = g->signals[cs.signal];
    std::vector<traffic::SignalState> state(g->signals.size());
    traffic::SignalState& st = state[cs.signal];
    st.phase = cs.phase;
    st.stage = traffic::Light::Green;
    CHECK(walk_time_left(*g, cs, 0.0, &state) == 0.0f); // cars are going
    st.phase = (cs.phase + 1) % sig.phases;
    st.calls = 0;
    CHECK(std::isinf(walk_time_left(*g, cs, 0.0, &state))); // nobody calls: safe to cross
    st.calls = 1u << cs.phase;
    st.elapsed = 1.0f;
    CHECK(walk_time_left(*g, cs, 0.0, &state) == doctest::Approx(sig.min_green - 1.0f + sig.amber + sig.all_red));
    st.stage = traffic::Light::Red;
    st.elapsed = 0.25f;
    CHECK(walk_time_left(*g, cs, 0.0, &state) == doctest::Approx(sig.all_red - 0.25f));
}

TEST_CASE("procgen city: traffic signals can run protected and permissive plans (ADR-1705)") {
    register_components();
    const auto build = [](bool protect, bool permissive, std::map<std::string, int>& plans) {
        scene::Scene s;
        const scene::Entity owner = s.create("City");
        CityComponent cc;
        cc.columns = 4;
        cc.rows = 4;
        cc.vehicles = 40;
        cc.pedestrians = 40;
        cc.pedestrian_model = Uuid{1, 2};
        cc.colliders = false;
        cc.protected_turns = protect;
        cc.permissive_turns = permissive;
        s.world().add<CityComponent>(owner, cc);
        gameplay::Simulation sim;
        add_procgen_systems(sim);
        traffic::add_traffic_systems(sim);
        for (int i = 0; i < 30 * 20; ++i) sim.tick(s, 1.0f / 30.0f);
        const traffic::LaneGraph* g = traffic::traffic_graph(s);
        REQUIRE(g != nullptr);
        for (const traffic::Signal& sg : g->signals)
            ++plans[sg.protected_turns() ? (sg.permissive ? "both" : "protected") : sg.permissive ? "permissive" : "split"];
        // Every pedestrian crossing at a signal still finds the phases its approach drives in.
        for (const CrossingSignal& c : crossing_signals(*scene_city(s), *g))
            if (c.signal != traffic::kNone) CHECK(c.phase_mask != 0);
        CHECK(traffic::traffic_stats(s)->mean_speed > 0.5f);
    };
    std::map<std::string, int> split, both;
    build(false, false, split);
    build(true, true, both);
    MESSAGE("signals: split " << split["split"] << "; with both settings: protected " << both["protected"] << ", both kinds "
                              << both["both"] << ", permissive " << both["permissive"] << ", split " << both["split"]);
    CHECK(split.size() == 1);
    CHECK(split.count("split") == 1);
    CHECK(both["split"] == 0);
    CHECK(both["permissive"] > 0); // street meets street
    CHECK(both["both"] + both["protected"] > 0); // avenues pair for protected turns
}

TEST_CASE("procgen city: zebra crossings link the sidewalks of neighbouring blocks (ADR-0293)") {
    CitySettings cs;
    cs.columns = 3;
    cs.rows = 2;
    auto city = generate_city(cs);
    REQUIRE(city);
    // Two crossings per road segment between two blocks: X roads 3 x 1, Z roads 2 x 2.
    CHECK(city->crossings.size() == 2 * (3 * 1 + 2 * 2));
    REQUIRE(city->loop_crossings.size() == city->walks.size());
    for (std::size_t i = 0; i < city->crossings.size(); ++i) {
        const Crosswalk& x = city->crossings[i];
        CHECK(x.loop[0] != x.loop[1]);
        for (int end = 0; end < 2; ++end) {
            const WalkLoop& wl = city->walks[x.loop[end]];
            CHECK(math::length(wl.point_at(x.s[end]) - x.path[end == 0 ? 0 : 3]) < 1e-3f);
            const auto& list = city->loop_crossings[x.loop[end]];
            CHECK(std::find(list.begin(), list.end(), static_cast<std::uint32_t>(i)) != list.end());
        }
        // The road part is at street level and spans the road kerb to kerb, across it.
        CHECK(x.path[1].y == doctest::Approx(0.0f));
        CHECK(x.path[2].y == doctest::Approx(0.0f));
        const float road = math::length(x.path[2] - x.path[1]);
        CHECK(road >= 2.0f * cs.lanes * cs.lane_width - 1e-3f);
        CHECK(road <= 2.0f * cs.avenue_lanes * cs.lane_width + 1e-3f);
        CHECK(x.length > road);
        CHECK(math::length(x.point_at(x.length) - x.path[3]) < 1e-3f);
    }
}

TEST_CASE("procgen city: pedestrians wait for a gap, cross as traffic obstacles and join the next block (ADR-0293)") {
    register_components();
    scene::Scene s;
    const scene::Entity owner = s.create("City");
    CityComponent cc;
    cc.columns = 2;
    cc.rows = 1;
    cc.vehicles = 0;
    cc.pedestrians = 1;
    cc.cross_chance = 1.0f;
    cc.colliders = false;
    cc.pedestrian_model = Uuid{1, 2};
    s.world().add<CityComponent>(owner, cc);
    gameplay::Simulation sim;
    add_procgen_systems(sim);
    sim.tick(s, 1.0f / 30.0f);
    const City* city = scene_city(s);
    REQUIRE(city);
    REQUIRE(city->crossings.size() == 2);
    CHECK(city_stats(s)->crossings == 2);
    scene::Entity ped{};
    s.world().each<PedestrianComponent>([&](scene::Entity e, PedestrianComponent&) { ped = e; });
    REQUIRE(s.world().has<traffic::TrafficObstacleComponent>(ped));
    CHECK_FALSE(s.world().get<traffic::TrafficObstacleComponent>(ped)->enabled);

    // Put the walker just before crossing 0 on its loop; a stopped car sits on the crossing.
    const Crosswalk& x = city->crossings[0];
    auto* p = s.world().get<PedestrianComponent>(ped);
    p->loop = x.loop[0];
    p->speed = 1.4f;
    p->distance = x.s[0] - 0.3f;
    if (p->distance < 0) p->distance += city->walks[x.loop[0]].length;
    const scene::Entity car = s.create("Car");
    s.world().add<traffic::TrafficAgentComponent>(car).speed = 0.0f;
    s.world().get<scene::Transform>(car)->position = x.center();
    const auto tick = [&](int n) {
        for (int i = 0; i < n; ++i) sim.tick(s, 1.0f / 30.0f);
    };
    tick(5 * 30);
    p = s.world().get<PedestrianComponent>(ped);
    CHECK(p->crossing == 0);
    CHECK(p->waited > 2.0f);
    CHECK(city_stats(s)->waiting_now == 1);
    CHECK_FALSE(s.world().get<traffic::TrafficObstacleComponent>(ped)->enabled);
    const Vec3 kerb = s.world().get<scene::Transform>(ped)->position;
    CHECK(math::length(kerb - x.path[1]) < 0.1f); // waiting on the kerb

    // A car driving towards the crossing fast keeps it waiting too; far away or gone, it goes.
    s.world().get<scene::Transform>(car)->position = x.center() + Vec3{30.0f, 0, 30.0f};
    s.world().get<traffic::TrafficAgentComponent>(car)->speed = 12.0f; // 42 m away < 4 s
    tick(30);
    CHECK(s.world().get<PedestrianComponent>(ped)->waited > 3.0f);
    s.world().get<traffic::TrafficAgentComponent>(car)->speed = 3.0f; // 42 m > 12 m
    bool obstacle_seen = false;
    for (int i = 0; i < 30 * 30 && s.world().get<PedestrianComponent>(ped)->crossing >= 0; ++i) {
        tick(1);
        if (s.world().get<traffic::TrafficObstacleComponent>(ped)->enabled) {
            obstacle_seen = true;
            CHECK(s.world().get<scene::Transform>(ped)->position.y < 0.05f); // on the road (or stepping off the kerb)
        }
    }
    CHECK(obstacle_seen);
    p = s.world().get<PedestrianComponent>(ped);
    CHECK(p->crossing == -1);
    CHECK(p->loop == x.loop[1]);
    CHECK(city_stats(s)->crossed == 1);
    CHECK_FALSE(s.world().get<traffic::TrafficObstacleComponent>(ped)->enabled);
    // It walks on along the other block's sidewalk.
    p->cross_chance = 0.0f;
    const Vec3 a = s.world().get<scene::Transform>(ped)->position;
    tick(30);
    CHECK(math::length(s.world().get<scene::Transform>(ped)->position - a) > 1.0f);
    CHECK(s.world().get<PedestrianComponent>(ped)->loop == x.loop[1]);

    // A walker that never gets a gap gives up after a while and walks on.
    p = s.world().get<PedestrianComponent>(ped);
    p->cross_chance = 1.0f;
    p->loop = x.loop[0];
    p->distance = x.s[0] - 0.3f;
    if (p->distance < 0) p->distance += city->walks[x.loop[0]].length;
    s.world().get<scene::Transform>(car)->position = x.center();
    s.world().get<traffic::TrafficAgentComponent>(car)->speed = 0.0f;
    tick(25 * 30);
    CHECK(s.world().get<PedestrianComponent>(ped)->loop == x.loop[0]);
    CHECK(city_stats(s)->crossed == 1);
}

TEST_CASE("procgen city: generation time") {
    CitySettings s;
    s.columns = s.rows = 12;
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    auto city = generate_city(s);
    REQUIRE(city);
    const auto t1 = clock::now();
    const auto meshes = build_city_meshes(*city, 200.0f);
    const auto t2 = clock::now();
    std::size_t tris = 0;
    for (const auto& m : meshes) tris += m.mesh.indices.size() / 3;
    const double gen = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double mesh = std::chrono::duration<double, std::milli>(t2 - t1).count();
    std::printf("[perf] city 12x12: %zu buildings, %zu props, %zu meshes, %zu triangles; generate %.2f ms, meshes %.2f ms\n",
                city->buildings.size(), city->props.size(), meshes.size(), tris, gen, mesh);
    GAMUT_CHECK_BUDGET(gen, 500.0); // ADR-2677
    GAMUT_CHECK_BUDGET(mesh, 5000.0);
}

TEST_CASE("procgen city: pedestrians at signalled junctions wait for the walk phase (ADR-0300)") {
    register_components();
    scene::Scene s;
    const scene::Entity owner = s.create("City");
    CityComponent cc;
    cc.columns = 2;
    cc.rows = 1;
    cc.vehicles = 0;
    cc.pedestrians = 1;
    cc.cross_chance = 1.0f;
    cc.colliders = false;
    cc.pedestrian_model = Uuid{1, 2};
    s.world().add<CityComponent>(owner, cc);
    gameplay::Simulation sim;
    add_procgen_systems(sim);
    sim.tick(s, 1.0f / 30.0f);
    const City* city = scene_city(s);
    REQUIRE(city);
    REQUIRE(city->crossings.size() == 2);
    // The traffic graph the city builds for its cars (same junction clearance); no cars, so the
    // signal clock only moves when the test sets it.
    traffic::LaneGraphSettings ls;
    float widest = 0;
    for (const float wdt : city->x_width) widest = std::max(widest, wdt);
    for (const float wdt : city->z_width) widest = std::max(widest, wdt);
    ls.intersection_radius = widest * 0.5f + 4.0f;
    ls.stagger_signals = false;
    auto graph = std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(city->roads, ls));
    REQUIRE_FALSE(graph->signals.empty());
    traffic::set_traffic_graph(s, graph, owner);
    const std::vector<CrossingSignal> sigs = crossing_signals(*city, *graph);
    REQUIRE(sigs.size() == 2);
    for (const CrossingSignal& c : sigs) REQUIRE(c.signal != traffic::kNone); // both are at T-junctions
    sim.tick(s, 1.0f / 30.0f);
    CHECK(city_stats(s)->signal_crossings == 2);

    // walk_time_left: 0 during the approach's green and amber, then counts down to its next green.
    const traffic::Signal& sig = graph->signals[sigs[0].signal];
    const double slot = sig.green + sig.amber + sig.all_red;
    const double green_at = sigs[0].phase * slot - sig.offset;
    CHECK(walk_time_left(*graph, sigs[0], green_at + 1.0) == 0.0f);
    CHECK(walk_time_left(*graph, sigs[0], green_at + sig.green + 0.5) == 0.0f); // amber
    CHECK(walk_time_left(*graph, sigs[0], green_at + slot + 1.0) == doctest::Approx(sig.cycle() - slot - 1.0).epsilon(0.001));
    CHECK(std::isinf(walk_time_left(*graph, CrossingSignal{}, 0.0)));

    scene::Entity ped{};
    s.world().each<PedestrianComponent>([&](scene::Entity e, PedestrianComponent&) { ped = e; });
    const Crosswalk& x = city->crossings[0];
    auto* p = s.world().get<PedestrianComponent>(ped);
    p->loop = x.loop[0];
    p->speed = 1.4f;
    p->distance = x.s[0] - 0.3f;
    if (p->distance < 0) p->distance += city->walks[x.loop[0]].length;
    auto& tw = *s.world().resource<traffic::TrafficWorld>();
    const auto tick = [&](int n) {
        for (int i = 0; i < n; ++i) sim.tick(s, 1.0f / 30.0f);
    };
    // Cars have green: the walker waits at the kerb with an empty road.
    tw.time = green_at + 0.5;
    tick(5 * 30);
    p = s.world().get<PedestrianComponent>(ped);
    CHECK(p->crossing == 0);
    CHECK(p->waited > 2.0f);
    CHECK(city_stats(s)->waiting_for_light == 1);
    CHECK_FALSE(s.world().get<traffic::TrafficObstacleComponent>(ped)->enabled);
    // Waiting longer than the 20 s gap limit does not make it give up at a light.
    tick(22 * 30);
    CHECK(s.world().get<PedestrianComponent>(ped)->crossing == 0);
    // The approach turns red with plenty of time left: it crosses.
    tw.time = green_at + slot + 0.5;
    for (int i = 0; i < 30 * 30 && s.world().get<PedestrianComponent>(ped)->crossing >= 0; ++i) tick(1);
    CHECK(s.world().get<PedestrianComponent>(ped)->loop == x.loop[1]);
    CHECK(city_stats(s)->crossed == 1);
    CHECK(city_stats(s)->waiting_for_light == 0);
}
