// SPDX-License-Identifier: Apache-2.0
// Traffic (ADR-0167): road networks, lane graphs, signals and IDM agents.
#include "gamut/traffic/traffic.hpp"

#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace gamut;
using namespace gamut::traffic;
using math::Vec3;

namespace {

constexpr float kDt = 1.0f / 30.0f;

std::size_t count_connectors(const LaneGraph& g) {
    return static_cast<std::size_t>(std::count_if(g.lanes.begin(), g.lanes.end(), [](const Lane& l) { return l.connector; }));
}

// Smallest bumper gap between consecutive agents sharing a lane.
float min_same_lane_gap(scene::Scene& s) {
    std::map<std::uint32_t, std::vector<std::pair<float, float>>> by_lane;
    s.world().each<TrafficAgentComponent>([&](const TrafficAgentComponent& c) { by_lane[c.lane].push_back({c.distance, c.length}); });
    float best = 1e9f;
    for (auto& [lane, v] : by_lane) {
        std::sort(v.begin(), v.end());
        for (std::size_t i = 1; i < v.size(); ++i) best = std::min(best, v[i].first - v[i].second - v[i - 1].first);
    }
    return best;
}

} // namespace

TEST_CASE("traffic: grid network, validation and JSON round trip") {
    const RoadNetwork net = grid_network(3, 2, 50.0f);
    CHECK(net.nodes.size() == 6);
    CHECK(net.roads.size() == 7); // 2 rows x 2 + 3 columns x 1
    CHECK(validate(net).empty());
    CHECK(net.nodes[0].position.x == doctest::Approx(-50.0f));
    CHECK(net.nodes[5].position.z == doctest::Approx(25.0f));

    const std::string text = json::stringify(road_network_to_json(net));
    auto back = parse_road_network(std::string_view(text));
    REQUIRE(back.ok());
    CHECK(back->nodes.size() == net.nodes.size());
    REQUIRE(back->roads.size() == net.roads.size());
    CHECK(back->roads[3].a == net.roads[3].a);
    CHECK(back->roads[3].b == net.roads[3].b);
    CHECK(back->roads[3].speed_limit == doctest::Approx(net.roads[3].speed_limit));

    RoadNetwork bad = net;
    bad.roads.push_back({0, 99});
    bad.roads.push_back({1, 1});
    bad.roads.push_back({0, 1, 0, 0});
    CHECK(validate(bad).size() == 3);
    CHECK_FALSE(parse_road_network(std::string_view(R"({"format":"gamut.roads","version":2})")).ok());
    CHECK_FALSE(parse_road_network(std::string_view(R"({"format":"other","version":1})")).ok());
    CHECK_FALSE(parse_road_network(std::string_view(
                    R"({"format":"gamut.roads","version":1,"nodes":[{"position":[0,0,0]}],"roads":[{"a":0,"b":3}]})"))
                    .ok());
    // ADR-1422: node 2^32 used to wrap to node 0 and 2^32 + 2 lanes to 2, so both loaded.
    const std::string two = R"({"format":"gamut.roads","version":1,"nodes":[{"position":[0,0,0]},{"position":[50,0,0]}],"roads":[)";
    CHECK(parse_road_network(std::string_view(two + R"({"a":1,"b":0}]})")).ok());
    CHECK_FALSE(parse_road_network(std::string_view(two + R"({"a":1,"b":4294967296}]})")).ok());
    CHECK_FALSE(parse_road_network(std::string_view(two + R"({"a":0,"b":1,"lanes":4294967298}]})")).ok());
    CHECK_FALSE(parse_road_network(std::string_view(two + R"({"a":0,"b":1,"lanes_back":4294967297}]})")).ok());
}

TEST_CASE("traffic: lane graph topology, lane sides and signals") {
    const RoadNetwork net = grid_network(3, 3, 60.0f);
    const LaneGraph g = build_lane_graph(net);
    // 12 two-way roads -> 24 driving lanes. Connectors: corners 2x1x4, edges 3x2x4, centre 4x3.
    CHECK(g.lanes.size() - count_connectors(g) == 24);
    CHECK(count_connectors(g) == 8 + 24 + 12);
    CHECK(g.signals.size() == 5);

    for (const Lane& l : g.lanes) {
        CHECK(l.length > 0.5f);
        CHECK_FALSE(l.next.empty()); // every lane continues somewhere on a grid
        if (l.connector) CHECK(l.speed_limit <= 13.9f + 1e-3f);
    }
    // A lane driving +X sits on its right, i.e. +Z of the road axis (right = forward x up).
    bool found = false;
    for (const Lane& l : g.lanes) {
        if (l.connector) continue;
        const Vec3 d = l.points.back() - l.points.front();
        if (d.x > 10 && std::abs(d.z) < 1e-3f) {
            const Road& r = net.roads[l.road];
            CHECK(l.points.front().z == doctest::Approx(net.nodes[r.a].position.z + 1.75f));
            found = true;
        }
    }
    CHECK(found);

    LaneGraphSettings lh;
    lh.left_hand = true;
    const LaneGraph gl = build_lane_graph(net, lh);
    for (const Lane& l : gl.lanes) {
        if (l.connector) continue;
        const Vec3 d = l.points.back() - l.points.front();
        if (d.x > 10 && std::abs(d.z) < 1e-3f) CHECK(l.points.front().z == doctest::Approx(net.nodes[net.roads[l.road].a].position.z - 1.75f));
    }

    // Connectors are continuous with their lanes.
    for (std::uint32_t i = 0; i < g.lanes.size(); ++i) {
        const Lane& l = g.lanes[i];
        for (std::uint32_t n : l.next) CHECK(math::length(g.lanes[n].points.front() - l.points.back()) < 1e-3f);
    }

    // Split phase: at any time at most one approach of a signal is not red, and each gets green.
    const Signal& sig = g.signals[0];
    std::vector<int> greens(sig.phases, 0);
    for (double t = 0; t < sig.cycle() * 2; t += 0.25) {
        std::vector<bool> open(sig.phases, false);
        for (std::uint32_t i = 0; i < g.lanes.size(); ++i) {
            const Lane& l = g.lanes[i];
            if (!l.connector || l.signal != 0) continue;
            const Light light = g.light(i, t);
            if (light != Light::Red) open[l.phase] = true;
            if (light == Light::Green) ++greens[l.phase];
        }
        CHECK(std::count(open.begin(), open.end(), true) <= 1);
    }
    for (int gcount : greens) CHECK(gcount > 0);

    const auto lines = lane_graph_lines(g);
    CHECK(lines.size() % 2 == 0);
    CHECK(lines.size() > g.lanes.size() * 2 - 1);
}

TEST_CASE("traffic: a lone car accelerates to the limit and U-turns at a dead end") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 400});
    net.add_road({0, 1, 1, 1, 3.5f, 13.9f});
    scene::Scene s;
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
    const auto cars = spawn_traffic(s, 1, 3);
    REQUIRE(cars.size() == 1);
    auto* c = s.world().get<TrafficAgentComponent>(cars[0]);
    c->max_speed = 20.0f; // the lane limit governs
    float peak = 0;
    bool turned = false;
    for (int f = 0; f < 30 * 90; ++f) {
        update_traffic(s, kDt);
        peak = std::max(peak, c->speed);
        if (traffic_graph(s)->lanes[c->lane].connector) turned = true;
    }
    MESSAGE("lone car peak speed " << peak << " m/s");
    CHECK(peak == doctest::Approx(13.9f).epsilon(0.03));
    CHECK(peak <= 13.9f + 1e-3f);
    CHECK(turned); // it drove onto a U-turn connector at the end
    CHECK(c->turns >= 2);
    const Vec3 p = s.world().get<scene::Transform>(cars[0])->position;
    CHECK(std::isfinite(p.x));
    CHECK(std::abs(p.x) < 5.0f);
}

TEST_CASE("traffic: queues at lights without collisions and stays deterministic") {
    const RoadNetwork net = grid_network(4, 4, 70.0f);
    auto graph = std::make_shared<LaneGraph>(build_lane_graph(net));
    auto run = [&](std::vector<Vec3>& final_positions, TrafficStats& peak_wait, float& min_gap, double& seconds) {
        scene::Scene s;
        set_traffic_graph(s, graph);
        const auto cars = spawn_traffic(s, 120, 42);
        REQUIRE(cars.size() == 120);
        min_gap = 1e9f;
        std::vector<float> travelled(cars.size(), 0);
        std::vector<Vec3> last(cars.size());
        for (std::size_t i = 0; i < cars.size(); ++i) last[i] = s.world().get<scene::Transform>(cars[i])->position;
        for (int f = 0; f < 30 * 180; ++f) {
            update_traffic(s, kDt);
            const TrafficStats* st = traffic_stats(s);
            if (st->waiting_at_light > peak_wait.waiting_at_light) peak_wait = *st;
            seconds += st->update_ms;
            min_gap = std::min(min_gap, min_same_lane_gap(s));
            for (std::size_t i = 0; i < cars.size(); ++i) {
                const Vec3 p = s.world().get<scene::Transform>(cars[i])->position;
                travelled[i] += math::length(p - last[i]);
                last[i] = p;
            }
        }
        final_positions = last;
        const float least = *std::min_element(travelled.begin(), travelled.end());
        MESSAGE("least distance driven in 180 s: " << least << " m; mean speed " << traffic_stats(s)->mean_speed);
        CHECK(least > 100.0f); // nobody is gridlocked for the whole run
    };
    std::vector<Vec3> a, b;
    TrafficStats wa, wb;
    float gap_a = 0, gap_b = 0;
    double ms_a = 0, ms_b = 0;
    run(a, wa, gap_a, ms_a);
    run(b, wb, gap_b, ms_b);
    MESSAGE("peak waiting at lights " << wa.waiting_at_light << ", min same-lane gap " << gap_a << " m, update "
                                      << ms_a / (30 * 180) << " ms/frame");
    CHECK(wa.waiting_at_light > 0);
    CHECK(gap_a > 0.0f);
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].x == b[i].x);
        CHECK(a[i].z == b[i].z);
    }
}

TEST_CASE("traffic: agent component is reflected and resumes after a graph swap") {
    register_components();
    CHECK(scene::find_schema("TrafficAgent") != nullptr);
    scene::Scene s;
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(2, 2, 50.0f))));
    const auto cars = spawn_traffic(s, 4, 9);
    for (int f = 0; f < 60; ++f) update_traffic(s, kDt);
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(2, 2, 50.0f))));
    for (auto e : cars) CHECK(s.world().get<TrafficAgentComponent>(e)->lane == kNone);
    update_traffic(s, kDt);
    for (auto e : cars) CHECK(s.world().get<TrafficAgentComponent>(e)->lane != kNone);
}

TEST_CASE("traffic: 2,000 agents on a 10x10 grid (measurement)") {
    scene::Scene s;
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(10, 10, 80.0f, 2))));
    const auto cars = spawn_traffic(s, 2000, 5);
    REQUIRE(cars.size() == 2000);
    for (int f = 0; f < 30; ++f) update_traffic(s, kDt);
    double total = 0;
    const int frames = 120;
    for (int f = 0; f < frames; ++f) {
        update_traffic(s, kDt);
        total += traffic_stats(s)->update_ms;
    }
    MESSAGE("2,000 agents: " << total / frames << " ms per update, mean speed " << traffic_stats(s)->mean_speed << " m/s");
    CHECK(traffic_stats(s)->agents == 2000);
    CHECK(min_same_lane_gap(s) > 0.0f);
}

TEST_CASE("traffic: authored TrafficNetwork builds a grid or loads a .vroads file") {
    register_components();
    CHECK(scene::find_schema("TrafficNetwork") != nullptr);
    {
        scene::Scene s;
        const scene::Entity owner = s.create("Traffic");
        TrafficNetworkComponent n;
        n.columns = 3;
        n.rows = 3;
        n.block = 60;
        n.vehicles = 12;
        s.world().add<TrafficNetworkComponent>(owner, n);
        const scene::Entity templ = s.create("Car", owner);
        s.world().add<scene::MeshRendererComponent>(templ).primitive = "cube";
        CHECK(build_authored_network(s));
        REQUIRE(traffic_graph(s) != nullptr);
        CHECK(traffic_graph(s)->signals.size() == 5);
        CHECK(s.world().count<TrafficAgentComponent>() == 12);
        CHECK_FALSE(s.world().get<scene::MeshRendererComponent>(templ)->visible);
        std::size_t visible = 0;
        s.world().each<scene::MeshRendererComponent>([&](const scene::MeshRendererComponent& m) { visible += m.visible ? 1 : 0; });
        CHECK(visible == 12);
        CHECK(s.world().get<TrafficNetworkComponent>(owner)->built);
        const auto* before = traffic_graph(s);
        CHECK(build_authored_network(s)); // already built: nothing changes
        CHECK(traffic_graph(s) == before);
        CHECK(s.world().count<TrafficAgentComponent>() == 12);

        gameplay::Simulation sim;
        add_traffic_systems(sim);
        CHECK(sim.find("traffic.update") != nullptr);
    }
    {
        RoadNetwork net;
        net.add_node({0, 0, 0});
        net.add_node({100, 0, 0});
        net.add_node({100, 0, 100});
        net.add_road({0, 1});
        net.add_road({1, 2});
        const std::string text = json::stringify(road_network_to_json(net));
        scene::Scene s;
        const scene::Entity owner = s.create("Traffic");
        TrafficNetworkComponent n;
        n.network = "roads/town.vroads";
        n.vehicles = 3;
        s.world().add<TrafficNetworkComponent>(owner, n);
        std::string asked;
        CHECK(build_authored_network(s, [&](std::string_view p) -> Result<std::string> {
            asked = std::string(p);
            return text;
        }));
        CHECK(asked == "roads/town.vroads");
        REQUIRE(traffic_graph(s) != nullptr);
        CHECK(traffic_graph(s)->signals.empty());
        CHECK(s.world().count<TrafficAgentComponent>() == 3);

        scene::Scene bad;
        TrafficNetworkComponent nb;
        nb.network = "missing.vroads";
        bad.world().add<TrafficNetworkComponent>(bad.create("T"), nb);
        CHECK_FALSE(build_authored_network(bad, [](std::string_view) -> Result<std::string> {
            return make_error(ErrorCode::NotFound, "missing");
        }));
        CHECK(traffic_graph(bad) == nullptr);
    }
}

TEST_CASE("traffic: a fast car overtakes a slow one on a two-lane road and returns to the kerb lane") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 2000});
    net.add_road({0, 1, 2, 0, 3.5f, 25.0f}); // one-way, two lanes
    const LaneGraph built = build_lane_graph(net);
    std::uint32_t kerb = kNone, inner = kNone;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector) (built.lanes[i].index == 0 ? kerb : inner) = i;
    REQUIRE(kerb != kNone);
    REQUIRE(inner != kNone);
    CHECK(built.lanes[kerb].inner == inner);
    CHECK(built.lanes[kerb].outer == kNone);
    CHECK(built.lanes[inner].outer == kerb);
    CHECK(built.lanes[inner].inner == kNone);

    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(built));
    const auto car = [&](const char* name, float distance, float max_speed) {
        const scene::Entity e = s.create(name);
        TrafficAgentComponent c;
        c.lane = kerb;
        c.distance = distance;
        c.max_speed = max_speed;
        c.speed = max_speed;
        s.world().add<TrafficAgentComponent>(e, c);
        return e;
    };
    const scene::Entity slow = car("Slow", 300, 8);
    const scene::Entity fast = car("Fast", 150, 20);
    const auto get = [&](scene::Entity e) { return s.world().get<TrafficAgentComponent>(e); };
    std::uint32_t overtakes = 0;
    bool went_inner = false, passed_in_inner = false, slid = false;
    float x_kerb = 0, x_inner = 0;
    x_kerb = built.point_at(kerb, 100).x;
    x_inner = built.point_at(inner, 100).x;
    for (int f = 0; f < 30 * 60; ++f) {
        update_traffic(s, kDt);
        overtakes += traffic_stats(s)->overtakes;
        CHECK(get(slow)->lane == kerb); // nothing to gain: the slow car keeps to the kerb
        if (get(fast)->lane == inner) {
            went_inner = true;
            if (get(fast)->distance > get(slow)->distance) passed_in_inner = true;
        }
        const float x = s.world().get<scene::Transform>(fast)->position.x;
        if (get(fast)->change_from != kNone && std::abs(x - x_kerb) > 0.3f && std::abs(x - x_inner) > 0.3f) slid = true;
    }
    CHECK(went_inner);
    CHECK(passed_in_inner);
    CHECK(slid); // the change is a sideways slide, not a jump
    CHECK(get(fast)->lane == kerb); // back to the kerb lane once past
    CHECK(get(fast)->change_from == kNone);
    CHECK(get(fast)->distance > get(slow)->distance + 50);
    CHECK(overtakes == 2);
    CHECK(get(fast)->speed > 15.0f); // it was not stuck behind the slow car

    // With lane changes off the fast car queues behind.
    scene::Scene s2;
    set_traffic_graph(s2, std::make_shared<LaneGraph>(built));
    const auto car2 = [&](float distance, float max_speed, bool change) {
        const scene::Entity e = s2.create("Car");
        TrafficAgentComponent c;
        c.lane = kerb;
        c.distance = distance;
        c.max_speed = max_speed;
        c.speed = max_speed;
        c.change_lanes = change;
        s2.world().add<TrafficAgentComponent>(e, c);
        return e;
    };
    const scene::Entity slow2 = car2(300, 8, false); // (with changes on it would move over politely)
    const scene::Entity fast2 = car2(150, 20, false);
    for (int f = 0; f < 30 * 60; ++f) update_traffic(s2, kDt);
    CHECK(s2.world().get<TrafficAgentComponent>(fast2)->lane == kerb);
    CHECK(s2.world().get<TrafficAgentComponent>(fast2)->distance < s2.world().get<TrafficAgentComponent>(slow2)->distance);
    CHECK(s2.world().get<TrafficAgentComponent>(fast2)->speed == doctest::Approx(8.0f).epsilon(0.1));
}

TEST_CASE("traffic: lane changes in dense multi-lane traffic keep every gap open") {
    scene::Scene s;
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(3, 3, 150.0f, 2))));
    const auto cars = spawn_traffic(s, 60, 5);
    REQUIRE(cars.size() == 60);
    std::uint32_t overtakes = 0;
    float worst = 1e9f;
    for (int f = 0; f < 30 * 120; ++f) {
        update_traffic(s, kDt);
        overtakes += traffic_stats(s)->overtakes;
        if (f % 10 == 0) worst = std::min(worst, min_same_lane_gap(s));
    }
    MESSAGE("dense grid: " << overtakes << " lane changes, smallest gap " << worst << " m");
    CHECK(overtakes > 0);
    CHECK(worst > 0.0f);
    s.world().each<TrafficAgentComponent>([&](const TrafficAgentComponent& c) {
        CHECK(std::isfinite(c.distance));
        CHECK(c.change_progress <= 1.0f);
    });
    for (const auto e : cars) {
        const Vec3 p = s.world().get<scene::Transform>(e)->position;
        CHECK(std::isfinite(p.x));
        CHECK(std::isfinite(p.z));
    }
}

TEST_CASE("traffic: with Brake For Bodies cars stop for moving physics bodies in their lane (ADR-1614)") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 1000});
    net.add_road({0, 1, 1, 0, 3.5f, 15.0f});
    const LaneGraph built = build_lane_graph(net);
    std::uint32_t lane = kNone;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector) lane = i;
    REQUIRE(lane != kNone);
    const auto run = [&](bool brake, physics::BodyType type, bool trigger, bool on_car) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(built));
        s.world().resource<TrafficWorld>()->brake_for_bodies = brake;
        const scene::Entity car = s.create("Car");
        TrafficAgentComponent c;
        c.lane = lane;
        c.distance = 50;
        c.speed = 15;
        c.max_speed = 15;
        s.world().add<TrafficAgentComponent>(car, c);
        // A crate on the lane, and (optionally) a body on the car itself, which never counts.
        const scene::Entity crate = s.create("Crate");
        s.world().get<scene::Transform>(crate)->position = built.point_at(lane, 250);
        s.world().add<physics::RigidBodyComponent>(crate).type = type;
        auto& col = s.world().add<physics::ColliderComponent>(crate);
        col.size = {2, 2, 2};
        col.is_trigger = trigger;
        if (on_car) s.world().add<physics::RigidBodyComponent>(s.create("Chassis", car)).type = physics::BodyType::Kinematic;
        for (int f = 0; f < 30 * 40; ++f) update_traffic(s, kDt);
        return std::pair{s.world().get<TrafficAgentComponent>(car)->distance, traffic_stats(s)->obstacles};
    };
    const auto [stopped, seen] = run(true, physics::BodyType::Dynamic, false, true);
    MESSAGE("stopped " << 250 - stopped << " m before the crate");
    CHECK(seen == 1); // the crate, not the car's own chassis
    CHECK(stopped < 250 - 1.4f); // short of the box's half diagonal
    CHECK(stopped > 250 - 1.5f - 6.0f);
    CHECK(run(true, physics::BodyType::Kinematic, false, false).first < 250);  // kinematic bodies count
    CHECK(run(false, physics::BodyType::Dynamic, false, false).first > 300);   // off: driven through
    CHECK(run(true, physics::BodyType::Static, false, false).first > 300);     // scenery never counts
    CHECK(run(true, physics::BodyType::Dynamic, true, false).first > 300);     // triggers never count
    // The authored component sets it, and it is saved.
    const auto* info = scene::find_schema("TrafficNetwork");
    REQUIRE(info);
    CHECK(info->field("brake_for_bodies") != nullptr);
}

TEST_CASE("traffic: cars brake for an obstacle in their lane, follow it when it moves and ignore it beside the road") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 1000});
    net.add_road({0, 1, 1, 0, 3.5f, 15.0f});
    const LaneGraph built = build_lane_graph(net);
    std::uint32_t lane = kNone;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector) lane = i;
    REQUIRE(lane != kNone);
    CHECK(built.lanes[lane].width == doctest::Approx(3.5f));

    // The graph lives under a moved parent: obstacles are found through world space.
    scene::Scene s;
    register_components();
    const scene::Entity city = s.create("City");
    s.world().get<scene::Transform>(city)->position = {100, 0, 0};
    set_traffic_graph(s, std::make_shared<LaneGraph>(built), city);
    const scene::Entity car = s.create("Car", city);
    TrafficAgentComponent c;
    c.lane = lane;
    c.distance = 50;
    c.speed = 15;
    c.max_speed = 15;
    s.world().add<TrafficAgentComponent>(car, c);
    const Vec3 on_lane = built.point_at(lane, 250);
    const scene::Entity block = s.create("Roadblock");
    s.world().get<scene::Transform>(block)->position = on_lane + Vec3{100, 0, 0};
    s.world().add<TrafficObstacleComponent>(block);
    const auto agent = [&] { return s.world().get<TrafficAgentComponent>(car); };
    for (int f = 0; f < 30 * 40; ++f) update_traffic(s, kDt);
    CHECK(traffic_stats(s)->obstacles == 1);
    CHECK(traffic_stats(s)->held_by_obstacle == 1);
    CHECK(agent()->speed < 0.1f);
    const float stop = agent()->distance;
    MESSAGE("stopped with the front bumper " << 250 - stop << " m before the obstacle's centre");
    CHECK(stop < 250 - 1.5f);           // short of the obstacle's radius
    CHECK(stop > 250 - 1.5f - 6.0f);    // and queued at about the minimum gap, not far back

    // The obstacle drives off along the road at 6 m/s: the car follows at that speed.
    for (int f = 0; f < 30 * 30; ++f) {
        s.world().get<scene::Transform>(block)->position += Vec3{0, 0, 6.0f * kDt};
        update_traffic(s, kDt);
    }
    CHECK(agent()->speed == doctest::Approx(6.0f).epsilon(0.1));

    // Moved beside the road (5 m off the lane centre with a 1.5 m radius): the car drives on.
    s.world().get<scene::Transform>(block)->position += Vec3{5, 0, 0};
    for (int f = 0; f < 30 * 10; ++f) update_traffic(s, kDt);
    CHECK(traffic_stats(s)->held_by_obstacle == 0);
    CHECK(agent()->speed > 12.0f);
    CHECK(agent()->distance > s.world().get<scene::Transform>(block)->position.z);

    // Disabled obstacles are ignored entirely.
    s.world().get<TrafficObstacleComponent>(block)->enabled = false;
    update_traffic(s, kDt);
    CHECK(traffic_stats(s)->obstacles == 0);
}

TEST_CASE("traffic: on a two-lane road cars change lanes around a stopped obstacle") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 1500});
    net.add_road({0, 1, 2, 0, 3.5f, 15.0f});
    const LaneGraph built = build_lane_graph(net);
    std::uint32_t kerb = kNone;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector && built.lanes[i].index == 0) kerb = i;
    REQUIRE(kerb != kNone);
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(built));
    std::vector<scene::Entity> cars;
    for (int k = 0; k < 3; ++k) {
        const scene::Entity e = s.create("Car");
        TrafficAgentComponent c;
        c.lane = kerb;
        c.distance = 40.0f + 30.0f * static_cast<float>(k);
        c.max_speed = 14;
        c.speed = 10;
        s.world().add<TrafficAgentComponent>(e, c);
        cars.push_back(e);
    }
    const scene::Entity broken = s.create("Broken-down truck");
    s.world().get<scene::Transform>(broken)->position = built.point_at(kerb, 300);
    s.world().add<TrafficObstacleComponent>(broken).radius = 2.0f;
    for (int f = 0; f < 30 * 90; ++f) update_traffic(s, kDt);
    for (const scene::Entity e : cars) {
        const auto* c = s.world().get<TrafficAgentComponent>(e);
        CHECK(c->distance > 400.0f); // every car got past
        CHECK(c->speed > 10.0f);
    }
    CHECK(min_same_lane_gap(s) > 0.0f);
}

TEST_CASE("traffic: a car stopped by an obstacle just after a junction still pulls out (ADR-2621)") {
    // Lane changes wait until a car is 10 m into a road (cars on the junction's connectors are
    // not seen by the gap checks); an obstacle closer than that used to hold the car for ever.
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 600});
    net.add_road({0, 1, 2, 0, 3.5f, 15.0f});
    const LaneGraph built = build_lane_graph(net);
    std::uint32_t kerb = kNone;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector && built.lanes[i].index == 0) kerb = i;
    REQUIRE(kerb != kNone);
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(built));
    const scene::Entity car = s.create("Car");
    TrafficAgentComponent c;
    c.lane = kerb;
    c.distance = 6.0f;
    c.max_speed = 14;
    c.speed = 0;
    s.world().add<TrafficAgentComponent>(car, c);
    const scene::Entity works = s.create("Roadworks");
    s.world().get<scene::Transform>(works)->position = built.point_at(kerb, 11.0f);
    s.world().add<TrafficObstacleComponent>(works).radius = 1.5f;
    for (int f = 0; f < 30 * 30; ++f) update_traffic(s, kDt);
    const auto* after = s.world().get<TrafficAgentComponent>(car);
    CHECK(after->distance > 100.0f); // round it (and back into the kerb lane, past it)
}

TEST_CASE("traffic: routed cars drive the shortest way to a destination, stop there and say so") {
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 100.0f))));
    const LaneGraph& g = *traffic_graph(s);
    const auto cars = spawn_traffic(s, 1, 9);
    REQUIRE(cars.size() == 1);
    auto* c = s.world().get<TrafficAgentComponent>(cars[0]);
    std::vector<std::pair<scene::Entity, double>> arrived;
    gameplay::listen(s, "traffic_arrived", [&](scene::Scene&, const gameplay::GameplayEvent& ev) {
        arrived.push_back({ev.target, ev.payload["distance"].as_number()});
    });
    const auto drive_to = [&](Vec3 where, int max_seconds) {
        c->route = true;
        c->destination = where;
        float odometer = 0, last = c->distance;
        std::uint32_t lane = c->lane;
        int frames = 0;
        for (; frames < 30 * max_seconds && (frames == 0 || !c->arrived); ++frames) { // the next update re-plans
            update_traffic(s, kDt);
            odometer += c->lane == lane ? c->distance - last : c->distance + (g.lanes[lane].length - last);
            lane = c->lane;
            last = c->distance;
        }
        return std::pair{frames, odometer};
    };
    // The far corner road, from wherever the car starts.
    const Vec3 far{150, 0, 140};
    const auto [frames, odometer] = drive_to(far, 300);
    MESSAGE("arrived after " << frames / 30.0f << " s and " << odometer << " m");
    REQUIRE(c->arrived);
    REQUIRE(arrived.size() == 1);
    CHECK(arrived[0].first == cars[0]);
    const Vec3 at = s.world().get<scene::Transform>(cars[0])->position;
    CHECK(math::length(Vec3{at.x - far.x, 0, at.z - far.z}) < 12.0f); // on the road beside the point
    CHECK(odometer < 4 * 300.0f);   // not a random tour: the grid is 300 m across
    // It stays parked while routing is on.
    for (int f = 0; f < 30 * 5; ++f) update_traffic(s, kDt);
    CHECK(c->speed < 0.5f);
    CHECK(arrived.size() == 1);
    CHECK(traffic_stats(s)->routed == 1);
    // A new destination: it sets off again and arrives there.
    const Vec3 back{-150, 0, -50};
    drive_to(back, 300);
    CHECK(c->arrived);
    CHECK(arrived.size() == 2);
    // Routing off: it drives on.
    c->route = false;
    const std::uint32_t turns = c->turns;
    for (int f = 0; f < 30 * 60; ++f) update_traffic(s, kDt);
    CHECK(c->turns > turns + 1);
    CHECK_FALSE(c->arrived);

    // route_next always picks a next lane that leads to the goal.
    float gs = 0;
    const std::uint32_t goal = g.nearest_lane(far, &gs);
    for (std::uint32_t l = 0; l < g.lanes.size(); ++l) {
        const std::uint32_t n = route_next(s, l, goal);
        if (!g.lanes[l].next.empty()) CHECK(n != kNone);
        if (n != kNone) CHECK(std::find(g.lanes[l].next.begin(), g.lanes[l].next.end(), n) != g.lanes[l].next.end());
    }
}

TEST_CASE("traffic: routed cars avoid a blocked road and come back once it clears (ADR-0303)") {
    // F - A - B - E along x, with a detour A - C - D - B 100 m to the side.
    RoadNetwork net;
    const auto F = net.add_node({-100, 0, 0}), A = net.add_node({0, 0, 0}), B = net.add_node({200, 0, 0});
    const auto E = net.add_node({320, 0, 0}), C = net.add_node({0, 0, 100}), D = net.add_node({200, 0, 100});
    const auto fa = net.add_road({F, A}), ab = net.add_road({A, B});
    (void)net.add_road({B, E});
    const auto ac = net.add_road({A, C});
    (void)net.add_road({C, D});
    (void)net.add_road({D, B});
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
    const LaneGraph& g = *traffic_graph(s);
    const auto lane_of = [&](std::uint32_t road, std::uint32_t to) {
        for (std::uint32_t i = 0; i < g.lanes.size(); ++i)
            if (!g.lanes[i].connector && g.lanes[i].road == road && g.lanes[i].node == to) return i;
        return kNone;
    };
    const std::uint32_t start = lane_of(fa, A), direct = lane_of(ab, B);
    REQUIRE(start != kNone);
    REQUIRE(direct != kNone);
    const Vec3 dest{270, 0, 0};
    float gs = 0;
    const std::uint32_t goal = g.nearest_lane(dest, &gs);
    REQUIRE(goal != kNone);
    // The road taken after the junction at A.
    const auto road_after = [&](std::uint32_t connector) { return connector == kNone ? kNone : g.lanes[g.lanes[connector].next.front()].road; };

    // Free flow: a straight lane costs its length at the limit; a signalled connector adds the mean red wait.
    CHECK(lane_travel_time(s, direct) == doctest::Approx(g.lanes[direct].length / g.lanes[direct].speed_limit));
    for (std::uint32_t i = 0; i < g.lanes.size(); ++i)
        if (g.lanes[i].signal != kNone) CHECK(lane_travel_time(s, i) > g.lanes[i].length / g.lanes[i].speed_limit + 1.0f);
    CHECK(lane_travel_time(s, 9999) == std::numeric_limits<float>::infinity());
    // With empty roads the quickest way is the direct one, as is the shortest.
    CHECK(road_after(route_next_fastest(s, start, goal)) == ab);
    CHECK(road_after(route_next(s, start, goal)) == ab);
    const float free_eta = route_time(s, start, goal);
    CHECK(std::isfinite(free_eta));

    // A broken-down truck on the direct road and six cars queued behind it.
    const scene::Entity truck = s.create("Truck");
    s.world().get<scene::Transform>(truck)->position = g.point_at(direct, 120.0f);
    s.world().add<TrafficObstacleComponent>(truck, TrafficObstacleComponent{.radius = 1.0f});
    for (int k = 0; k < 6; ++k) {
        const scene::Entity e = s.create("Queued " + std::to_string(k));
        TrafficAgentComponent c;
        c.lane = direct;
        c.distance = 10.0f + 12.0f * static_cast<float>(k);
        c.route = true;
        c.destination = dest;
        c.avoid_traffic = false;
        s.world().add<TrafficAgentComponent>(e, c);
    }
    for (int f = 0; f < 30 * 120; ++f) update_traffic(s, kDt);
    CHECK(lane_travel_time(s, direct) > 60.0f);
    CHECK(traffic_stats(s)->congested_lanes >= 1);
    CHECK(route_time(s, start, goal) > free_eta);
    CHECK(road_after(route_next_fastest(s, start, goal)) == ac); // the detour
    CHECK(road_after(route_next(s, start, goal)) == ab);         // shortest distance still goes into the queue

    // A routed car arriving now drives the detour and reaches the destination.
    const scene::Entity taxi = s.create("Taxi");
    TrafficAgentComponent tc;
    tc.lane = start;
    tc.distance = 5.0f;
    tc.route = true;
    tc.destination = dest;
    s.world().add<TrafficAgentComponent>(taxi, tc);
    auto* t = s.world().get<TrafficAgentComponent>(taxi);
    bool via_detour = false, via_direct = false;
    for (int f = 0; f < 30 * 120 && !t->arrived; ++f) {
        update_traffic(s, kDt);
        if (!g.lanes[t->lane].connector) {
            via_detour |= g.lanes[t->lane].road == ac;
            via_direct |= t->lane == direct;
        }
    }
    CHECK(t->arrived);
    CHECK(via_detour);
    CHECK_FALSE(via_direct);

    // The truck is towed: the queue drains, the estimate decays and the direct road is quickest again.
    s.world().get<TrafficObstacleComponent>(truck)->enabled = false;
    for (int f = 0; f < 30 * 60; ++f) update_traffic(s, kDt);
    // Cars still pulling away from the old queue keep the estimate a little above free flow.
    CHECK(lane_travel_time(s, direct) < 1.5f * g.lanes[direct].length / g.lanes[direct].speed_limit);
    CHECK(road_after(route_next_fastest(s, start, goal)) == ab);

    // The field round-trips through the schema.
    t->avoid_traffic = false;
    scene::Scene copy;
    REQUIRE(copy.load(s.save()).ok());
    const auto* loaded = copy.world().get<TrafficAgentComponent>(copy.find(s.uuid(taxi)));
    REQUIRE(loaded != nullptr);
    CHECK_FALSE(loaded->avoid_traffic);
}

namespace {

// A road from (0,0,0) to (R,0,R) bending along a quarter circle of radius R around (R,0,0),
// plus straight roads of `lead` metres before and after it.
RoadNetwork quarter_bend(float R, float lead, std::uint32_t lanes = 1) {
    RoadNetwork net;
    const auto s = net.add_node({0, 0, -lead}), a = net.add_node({0, 0, 0}), b = net.add_node({R, 0, R});
    const auto e = net.add_node({R + lead, 0, R});
    net.add_road({s, a, lanes, lanes, 3.5f, 20.0f});
    Road bend{a, b, lanes, lanes, 3.5f, 20.0f};
    for (int k = 1; k < 6; ++k) {
        const float t = 1.5707963f * static_cast<float>(k) / 6.0f;
        bend.shape.push_back({R - R * std::cos(t), 0, R * std::sin(t)});
    }
    net.add_road(bend);
    net.add_road({b, e, lanes, lanes, 3.5f, 20.0f});
    return net;
}

} // namespace

TEST_CASE("traffic: curved road centre lines pass through their shape points smoothly (ADR-0304)") {
    const RoadNetwork net = quarter_bend(40.0f, 50.0f);
    const auto c = road_centerline(net, net.roads[1], 2.0f);
    REQUIRE(c.size() > 20);
    CHECK(math::length(c.front() - net.nodes[1].position) < 1e-3f);
    CHECK(math::length(c.back() - net.nodes[2].position) < 1e-3f);
    for (const Vec3& p : net.roads[1].shape) {
        float best = 1e9f;
        for (const Vec3& q : c) best = std::min(best, math::length(q - p));
        CHECK(best < 1e-3f);
    }
    for (std::size_t i = 1; i < c.size(); ++i) {
        CHECK(math::length(c[i] - c[i - 1]) < 3.0f);
        // Within a metre of the circle the shape points sample.
        CHECK(std::abs(math::length(c[i] - Vec3{40, 0, 0}) - 40.0f) < 1.0f);
        if (i + 1 < c.size()) {
            const Vec3 u = math::normalize(c[i] - c[i - 1]), v = math::normalize(c[i + 1] - c[i]);
            CHECK(math::dot(u, v) > std::cos(0.2f)); // no kinks
        }
    }
    // A straight road is just its two nodes.
    CHECK(road_centerline(net, net.roads[0]).size() == 2);
}

TEST_CASE("traffic: road shapes round-trip through .vroads and are validated (ADR-0304)") {
    const RoadNetwork net = quarter_bend(40.0f, 50.0f);
    auto back = parse_road_network(road_network_to_json(net));
    REQUIRE(back.ok());
    REQUIRE(back.value().roads[1].shape.size() == 5);
    CHECK(back.value().roads[1].shape[2].x == doctest::Approx(net.roads[1].shape[2].x));
    CHECK(back.value().roads[0].shape.empty());
    CHECK_FALSE(road_network_to_json(net)["roads"][0].find("shape"));

    auto bad = parse_road_network(std::string_view(R"({"format":"gamut.roads","version":1,"nodes":[{"position":[0,0,0]},{"position":[50,0,0]}],
        "roads":[{"a":0,"b":1,"shape":[[10,0]]}]})"));
    CHECK_FALSE(bad.ok());
    // A hairpin tighter than the road is wide is refused.
    RoadNetwork tight;
    tight.add_node({0, 0, 0});
    tight.add_node({4, 0, 0});
    Road hair{0, 1, 2, 2, 3.5f, 13.9f};
    hair.shape = {{0, 0, 3}, {4, 0, 3}};
    tight.add_road(hair);
    const auto problems = validate(tight);
    REQUIRE_FALSE(problems.empty());
    CHECK(problems.front().find("bends tighter") != std::string::npos);
    RoadNetwork nan_net = quarter_bend(40.0f, 50.0f);
    nan_net.roads[1].shape[0].x = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(validate(nan_net).empty());
}

TEST_CASE("traffic: curved roads get aligned offset lanes with bend speeds (ADR-0304)") {
    const RoadNetwork net = quarter_bend(30.0f, 60.0f, 2);
    const LaneGraph g = build_lane_graph(net);
    std::vector<std::uint32_t> curved;
    for (std::uint32_t i = 0; i < g.lanes.size(); ++i)
        if (!g.lanes[i].connector && g.lanes[i].road == 1) curved.push_back(i);
    REQUIRE(curved.size() == 4);
    const auto center = road_centerline(net, net.roads[1]);
    for (const std::uint32_t id : curved) {
        const Lane& l = g.lanes[id];
        REQUIRE(l.points.size() == l.distance.size());
        CHECK(l.points.size() > 10);
        // Lanes sit their offset away from the centre line: 1.75 m and 5.25 m.
        const float expect = l.index == 0 ? 5.25f : 1.75f;
        for (std::size_t i = 0; i < l.points.size(); i += 4) {
            float best = 1e9f;
            for (std::size_t j = 1; j < center.size(); ++j) {
                const Vec3 a = center[j - 1], ab = center[j] - a;
                const float t = std::clamp(math::dot(l.points[i] - a, ab) / math::dot(ab, ab), 0.0f, 1.0f);
                best = std::min(best, math::length(l.points[i] - (a + ab * t)));
            }
            CHECK(best == doctest::Approx(expect).epsilon(0.08));
        }
        // Neighbours share distances, so a lane change keeps the place along the road.
        if (l.inner != kNone) {
            CHECK(g.lanes[l.inner].length == doctest::Approx(l.length));
            CHECK(g.lanes[l.inner].distance.size() == l.distance.size());
        }
        // Radius 30 m with 3 m/s^2 lateral: about 9.5 m/s, below the 20 m/s limit.
        REQUIRE_FALSE(l.bends.empty());
        float slowest = 1e9f;
        for (const auto& [at, v] : l.bends) {
            CHECK(at >= 0.0f);
            CHECK(at <= l.length);
            slowest = std::min(slowest, v);
        }
        CHECK(slowest > 6.0f);
        CHECK(slowest < 12.0f);
    }
    // Straight lanes have no bends; junction connectors leave in the lane's own direction.
    for (const Lane& l : g.lanes) {
        if (!l.connector && l.road != 1) CHECK(l.bends.empty());
        if (!l.connector || l.prev.empty()) continue;
        const Lane& in = g.lanes[l.prev.front()];
        const Vec3 tin = math::normalize(in.points.back() - in.points[in.points.size() - 2]);
        const Vec3 tc = math::normalize(l.points[1] - l.points[0]);
        if (math::dot(tin, math::normalize(l.points.back() - l.points.front())) > -0.5f) CHECK(math::dot(tin, tc) > 0.97f);
    }
}

TEST_CASE("traffic: cars slow for a bend and speed up after it (ADR-0304)") {
    const RoadNetwork net = quarter_bend(30.0f, 150.0f);
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
    const LaneGraph& g = *traffic_graph(s);
    std::uint32_t lead_in = kNone, bend = kNone;
    for (std::uint32_t i = 0; i < g.lanes.size(); ++i) {
        const Lane& l = g.lanes[i];
        if (l.connector) continue;
        if (l.road == 0 && l.node == 1) lead_in = i;
        if (l.road == 1 && l.node == 2) bend = i;
    }
    REQUIRE(lead_in != kNone);
    REQUIRE(bend != kNone);
    float slowest_bend = 1e9f;
    for (const auto& [at, v] : g.lanes[bend].bends) slowest_bend = std::min(slowest_bend, v);

    const scene::Entity car = s.create("Car");
    TrafficAgentComponent c;
    c.lane = lead_in;
    c.distance = 0.0f;
    c.max_speed = 20.0f;
    c.speed = 20.0f;
    s.world().add<TrafficAgentComponent>(car, c);
    float top_before = 0, worst_in_bend = 0, top_after = 0;
    bool entered = false, left = false;
    for (int f = 0; f < 30 * 40; ++f) {
        update_traffic(s, kDt);
        const auto* t = s.world().get<TrafficAgentComponent>(car);
        const Lane& l = g.lanes[t->lane];
        if (t->lane == lead_in) top_before = std::max(top_before, t->speed);
        if (t->lane == bend && t->distance > 0.25f * l.length && t->distance < 0.75f * l.length) {
            entered = true;
            worst_in_bend = std::max(worst_in_bend, t->speed);
        }
        if (entered && !l.connector && l.road == 2) {
            left = true;
            top_after = std::max(top_after, t->speed);
        }
        // The car (its centre, half a length behind the front bumper) stays on its lane.
        const Vec3 p = s.world().get<scene::Transform>(car)->position;
        if (t->distance > t->length) CHECK(math::length(p - g.point_at(t->lane, t->distance - 0.5f * t->length)) < 0.5f);
    }
    REQUIRE(entered);
    REQUIRE(left);
    CHECK(top_before > 15.0f);
    CHECK(worst_in_bend < slowest_bend + 1.0f);
    CHECK(top_after > worst_in_bend + 3.0f);
}

TEST_CASE("traffic: signals are retimed while traffic runs and routing follows the new waits (ADR-1436)") {
    scene::Scene s;
    CHECK(set_signal_timing(s, kNone, 20, 3, 1) == 0); // no traffic yet
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(3, 3, 60.0f))));
    const std::vector<scene::Entity> cars = spawn_traffic(s, 12, 4);
    REQUIRE(cars.size() == 12);
    for (int f = 0; f < 120; ++f) update_traffic(s, 1.0f / 30.0f);
    const LaneGraph* before = traffic_graph(s);
    REQUIRE(before);
    REQUIRE(before->signals.size() == 5);
    std::uint32_t signalled = kNone;
    for (std::uint32_t i = 0; i < before->lanes.size() && signalled == kNone; ++i)
        if (before->lanes[i].signal != kNone) signalled = i;
    REQUIRE(signalled != kNone);
    const float wait_before = lane_travel_time(s, signalled);
    const std::uint32_t node = before->signals[1].node;
    const float amber_before = before->signals[1].amber;
    const float green0_before = before->signals[0].green;
    // Retiming replaces the graph with a retimed copy: `before` must not be used past here.

    // One intersection: only its signal changes; NaN keeps amber, all-red is clamped to 60 s.
    CHECK(set_signal_timing(s, node, 30, NAN, 500) == 1);
    const LaneGraph* one = traffic_graph(s);
    CHECK(one->signals[1].green == doctest::Approx(30));
    CHECK(one->signals[1].amber == doctest::Approx(amber_before));
    CHECK(one->signals[1].all_red == doctest::Approx(60));
    CHECK(one->signals[0].green == doctest::Approx(green0_before));
    CHECK(set_signal_timing(s, 999999, 30, 3, 1) == 0); // no such intersection

    // Every signal, with out-of-range values clamped: a 0.1 s green becomes 1 s.
    CHECK(set_signal_timing(s, kNone, 0.1f, 2, 0) == 5);
    for (const Signal& sg : traffic_graph(s)->signals) {
        CHECK(sg.green == doctest::Approx(1));
        CHECK(sg.amber == doctest::Approx(2));
        CHECK(sg.all_red == doctest::Approx(0));
        CHECK(sg.cycle() == doctest::Approx(static_cast<float>(sg.phases) * 3.0f));
    }
    // Shorter cycles mean shorter expected red waits on the signalled connectors.
    CHECK(lane_travel_time(s, signalled) < wait_before);
    // Long greens mean long waits for the other approaches.
    CHECK(set_signal_timing(s, kNone, 90, 3, 1) == 5);
    CHECK(lane_travel_time(s, signalled) > wait_before);

    // The agents keep driving on the retimed graph.
    for (int f = 0; f < 300; ++f) update_traffic(s, 1.0f / 30.0f);
    std::size_t agents = 0;
    s.world().each<TrafficAgentComponent>([&](const TrafficAgentComponent&) { ++agents; });
    CHECK(agents == 12);
    for (const scene::Entity c : cars) {
        const auto* t = s.world().get<scene::Transform>(c);
        REQUIRE(t);
        CHECK(std::isfinite(t->position.x));
        CHECK(std::isfinite(t->position.z));
    }
}

TEST_CASE("traffic: overlay lines show lanes, direction arrows and live lights (ADR-1437)") {
    const LaneGraph g = build_lane_graph(grid_network(3, 3, 50.0f));
    REQUIRE(g.signals.size() == 5);
    std::size_t segments = 0, driving = 0;
    for (const Lane& l : g.lanes) {
        segments += l.points.size() > 1 ? l.points.size() - 1 : 0;
        if (!l.connector && l.points.size() > 1) ++driving;
    }
    const math::Mat4 shift = math::Mat4::translation({100, 0, 0});
    const std::vector<OverlayLine> edit = lane_overlay_lines(g, shift);
    // Every lane segment, two arrow strokes per driving lane and one post per signal.
    CHECK(edit.size() == segments + 2 * driving + g.signals.size());
    float min_x = 1e9f;
    for (const OverlayLine& l : edit) {
        min_x = std::min({min_x, l.a.x, l.b.x});
        CHECK(l.a.y >= 0.1f - 1e-4f); // lifted over the road
    }
    CHECK(min_x > 40.0f); // moved by the frame transform (the grid spans -50..50 m untransformed)
    // Without a time, connectors are grey; at a time, signalled ones take their light's colour.
    const auto has_colour = [](const std::vector<OverlayLine>& lines, float r, float gr) {
        return std::any_of(lines.begin(), lines.end(), [&](const OverlayLine& l) {
            return std::abs(l.color.r - r) < 1e-3f && std::abs(l.color.g - gr) < 1e-3f;
        });
    };
    CHECK_FALSE(has_colour(edit, 0.2f, 0.9f));
    {
        const std::vector<OverlayLine> live = lane_overlay_lines(g, math::Mat4::identity(), 0.0);
        CHECK(has_colour(live, 0.2f, 0.9f)); // some approach is green
        CHECK(has_colour(live, 1.0f, 0.2f)); // and the others red
    }
    scene::Scene s;
    CHECK(traffic_time(s) < 0);
    set_traffic_graph(s, std::make_shared<LaneGraph>(g));
    update_traffic(s, 0.5f);
    CHECK(traffic_time(s) == doctest::Approx(0.5));
}

TEST_CASE("traffic: a crowd routing at once spreads over two equal ways (ADR-1438)") {
    // S - A, then two equally long ways A - C - B and A - D - B, then B - E.
    RoadNetwork net;
    const auto S = net.add_node({-100, 0, 0}), A = net.add_node({0, 0, 0}), B = net.add_node({200, 0, 0});
    const auto E = net.add_node({320, 0, 0}), C = net.add_node({0, 0, 100}), D = net.add_node({0, 0, -100});
    const auto C2 = net.add_node({200, 0, 100}), D2 = net.add_node({200, 0, -100});
    const auto sa = net.add_road({S, A});
    (void)net.add_road({B, E});
    const auto ac = net.add_road({A, C}), ad = net.add_road({A, D});
    (void)net.add_road({C, C2});
    (void)net.add_road({C2, B});
    (void)net.add_road({D, D2});
    (void)net.add_road({D2, B});
    const auto count_ways = [&](bool avoid) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
        const LaneGraph& g = *traffic_graph(s);
        std::uint32_t start = kNone;
        for (std::uint32_t i = 0; i < g.lanes.size(); ++i)
            if (!g.lanes[i].connector && g.lanes[i].road == sa && g.lanes[i].node == A) start = i;
        REQUIRE(start != kNone);
        std::vector<scene::Entity> cars;
        for (int k = 0; k < 12; ++k) {
            const scene::Entity e = s.create("Car " + std::to_string(k));
            TrafficAgentComponent c;
            c.lane = start;
            c.distance = 5.0f + 7.0f * static_cast<float>(k);
            c.route = true;
            c.destination = {300, 0, 0};
            c.avoid_traffic = avoid;
            s.world().add<TrafficAgentComponent>(e, c);
            cars.push_back(e);
        }
        update_traffic(s, kDt);
        std::pair<int, int> ways{0, 0};
        for (const scene::Entity e : cars) {
            const auto* c = s.world().get<TrafficAgentComponent>(e);
            REQUIRE(c->next < g.lanes.size());
            const std::uint32_t road = g.lanes[g.lanes[c->next].next.front()].road;
            if (road == ac) ++ways.first;
            if (road == ad) ++ways.second;
        }
        return ways;
    };
    // Shortest-distance routing has no reservations: every car takes the same way.
    const auto plain = count_ways(false);
    CHECK(plain.first + plain.second == 12);
    CHECK((plain.first == 12 || plain.second == 12));
    // Traffic-avoiding cars count the ones that chose before them and split evenly.
    const auto spread = count_ways(true);
    CHECK(spread.first + spread.second == 12);
    CHECK(spread.first == 6);
    CHECK(spread.second == 6);
}

TEST_CASE("traffic: an arrived car pulls over to the kerb and the cars behind drive past (ADR-1439)") {
    // One long straight two-way road along +X, 400 m.
    RoadNetwork net;
    const auto A = net.add_node({0, 0, 0}), B = net.add_node({400, 0, 0});
    const auto ab = net.add_road({A, B});
    const auto run = [&](float park_offset) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
        const LaneGraph& g = *traffic_graph(s);
        std::uint32_t lane = kNone;
        for (std::uint32_t i = 0; i < g.lanes.size(); ++i)
            if (!g.lanes[i].connector && g.lanes[i].road == ab && g.lanes[i].node == B) lane = i;
        REQUIRE(lane != kNone);
        const scene::Entity taxi = s.create("Taxi"), bus = s.create("Bus");
        TrafficAgentComponent tc;
        tc.lane = lane;
        tc.distance = 40.0f;
        tc.route = true;
        tc.destination = {150, 0, 0};
        tc.park_offset = park_offset;
        s.world().add<TrafficAgentComponent>(taxi, tc);
        TrafficAgentComponent bc;
        bc.lane = lane;
        bc.distance = 10.0f;
        s.world().add<TrafficAgentComponent>(bus, bc);
        for (int f = 0; f < 30 * 30; ++f) update_traffic(s, kDt);
        auto* t = s.world().get<TrafficAgentComponent>(taxi);
        const auto* b = s.world().get<TrafficAgentComponent>(bus);
        CHECK(t->arrived);
        struct Out {
            bool bus_past;
            float side;
            std::uint32_t parked;
        } out{};
        out.bus_past = b->lane != lane || b->distance > t->distance + 1.0f;
        // Sideways distance of the taxi from its lane's centre line.
        const Vec3 p = s.world().get<scene::Transform>(taxi)->position;
        const Vec3 on_lane = g.point_at(lane, t->distance - 0.5f * t->length);
        out.side = math::length(p - on_lane);
        out.parked = traffic_stats(s)->parked;
        if (park_offset > 0) {
            // Towards the kerb, on the side the lane is offset to (+Z for +X driving).
            CHECK(on_lane.z > 0.0f);
            CHECK(p.z > on_lane.z);
            // A new destination: it eases back into the lane and drives on.
            t->destination = {350, 0, 0};
            for (int f = 0; f < 30 * 20; ++f) update_traffic(s, kDt);
            CHECK_FALSE(t->arrived);
            CHECK(t->parked == 0.0f);
            CHECK(t->distance > 200.0f);
            CHECK(traffic_stats(s)->parked == 0);
        }
        return out;
    };
    const auto parked = run(1.75f);
    CHECK(parked.parked == 1);
    CHECK(parked.side == doctest::Approx(1.75f).epsilon(0.02));
    CHECK(parked.bus_past);
    // park_offset 0: the old behaviour, stopped in the lane with the bus queued behind.
    const auto in_lane = run(0.0f);
    CHECK(in_lane.parked == 0);
    CHECK(in_lane.side < 0.01f);
    CHECK_FALSE(in_lane.bus_past);
}

namespace {

// Turn of connector `c` seen from its approach lane: +1 towards the kerb, -1 away, 0 straight.
int turn_of(const LaneGraph& g, const Lane& c, bool left_hand) {
    const Lane& in = g.lanes[c.prev[0]];
    const Lane& out = g.lanes[c.next[0]];
    Vec3 f = in.points.back() - in.points[in.points.size() - 2];
    Vec3 o = out.points[1] - out.points[0];
    f = math::normalize(Vec3{f.x, 0, f.z});
    o = math::normalize(Vec3{o.x, 0, o.z});
    const float kerbward = math::dot(o, math::cross(f, Vec3{0, 1, 0})) * (left_hand ? -1.0f : 1.0f);
    return std::abs(kerbward) < 0.5f ? 0 : kerbward > 0 ? 1 : -1;
}

} // namespace

TEST_CASE("traffic: turn lanes turn towards the kerb from the kerb lane and across from the inner lane (ADR-1452)") {
    for (const bool left_hand : {false, true}) {
        CAPTURE(left_hand);
        LaneGraphSettings st;
        st.left_hand = left_hand;
        const LaneGraph g = build_lane_graph(grid_network(3, 3, 150.0f, 2), st);
        int approaches = 0;
        for (const Lane& l : g.lanes) {
            if (l.connector || l.node != 4) continue; // the centre crossroads
            ++approaches;
            std::vector<int> turns;
            for (const std::uint32_t n : l.next) turns.push_back(turn_of(g, g.lanes[n], left_hand));
            std::sort(turns.begin(), turns.end());
            if (l.index == 0) CHECK(turns == std::vector<int>{0, 1}); // straight or towards the kerb
            else CHECK(turns == std::vector<int>{-1, 0});             // straight or across traffic
        }
        CHECK(approaches == 8); // 4 roads x 2 lanes
        // The setting off, or single-lane approaches, keep every turn on every lane.
        st.turn_lanes = false;
        const LaneGraph all = build_lane_graph(grid_network(3, 3, 150.0f, 2), st);
        for (const Lane& l : all.lanes)
            if (!l.connector && l.node == 4) CHECK(l.next.size() == 3);
        LaneGraphSettings one_st;
        one_st.left_hand = left_hand;
        const LaneGraph one = build_lane_graph(grid_network(3, 3, 150.0f, 1), one_st);
        for (const Lane& l : one.lanes)
            if (!l.connector && l.node == 4) CHECK(l.next.size() == 3);
    }
}

TEST_CASE("traffic: a routed car in the kerb lane moves over to turn across traffic (ADR-1452)") {
    scene::Scene s;
    register_components();
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(3, 3, 150.0f, 2))));
    const LaneGraph& g = *traffic_graph(s);
    std::uint32_t start = kNone; // the kerb lane of an approach to the centre crossroads
    for (std::uint32_t i = 0; i < g.lanes.size() && start == kNone; ++i)
        if (!g.lanes[i].connector && g.lanes[i].node == 4 && g.lanes[i].index == 0) start = i;
    REQUIRE(start != kNone);
    // The road across traffic: where the inner lane's turn away from the kerb leads, 50 m along.
    const std::uint32_t inner = g.lanes[start].inner;
    REQUIRE(inner != kNone);
    std::uint32_t exit_lane = kNone;
    for (const std::uint32_t n : g.lanes[inner].next)
        if (turn_of(g, g.lanes[n], false) == -1) exit_lane = g.lanes[n].next[0];
    REQUIRE(exit_lane != kNone);

    const scene::Entity e = s.create("Car");
    TrafficAgentComponent c;
    c.lane = start;
    c.distance = 20;
    c.speed = 8;
    c.route = true;
    c.destination = g.point_at(exit_lane, 50.0f);
    c.avoid_traffic = false;
    s.world().add<TrafficAgentComponent>(e, c);
    const auto* a = s.world().get<TrafficAgentComponent>(e);
    std::uint32_t through = kNone; // the junction connector it drove
    for (int f = 0; f < 30 * 120 && !a->arrived; ++f) {
        update_traffic(s, kDt);
        if (g.lanes[a->lane].connector && g.lanes[a->lane].node == 4) through = a->lane;
    }
    REQUIRE(a->arrived);
    REQUIRE(through != kNone);
    CHECK(turn_of(g, g.lanes[through], false) == -1);    // the turn across traffic ...
    CHECK(g.lanes[g.lanes[through].prev[0]].index == 1); // ... from the inner lane
    CHECK(g.lanes[through].next[0] == exit_lane);         // straight onto the destination road
}

TEST_CASE("traffic: lane arrows in .vroads choose each lane's turns (ADR-1605)") {
    CHECK(parse_turn_arrows("lsr") == (kArrowLeft | kArrowStraight | kArrowRight));
    CHECK(parse_turn_arrows("U") == kArrowUTurn);
    CHECK(parse_turn_arrows("") == 0);
    CHECK(parse_turn_arrows("sx") == 0);
    CHECK(format_turn_arrows(kArrowUTurn | kArrowLeft) == "lu");

    // Driver's left/right/straight/U-turn of a connector (the turn_of helper calls U-turns straight).
    auto move_of = [](const LaneGraph& g, const Lane& c) {
        const Lane& in = g.lanes[c.prev[0]];
        const Lane& out = g.lanes[c.next[0]];
        if (out.road == in.road) return 'u';
        Vec3 f = in.points.back() - in.points[in.points.size() - 2];
        Vec3 o = out.points[1] - out.points[0];
        f = math::normalize(Vec3{f.x, 0, f.z});
        o = math::normalize(Vec3{o.x, 0, o.z});
        const float r = math::dot(o, math::cross(f, Vec3{0, 1, 0}));
        return std::abs(r) < 0.5f ? 's' : r > 0 ? 'r' : 'l';
    };
    for (const bool left_hand : {false, true}) {
        CAPTURE(left_hand);
        RoadNetwork net = grid_network(3, 3, 150.0f, 2);
        std::uint32_t arrowed = kNone;
        for (std::uint32_t i = 0; i < net.roads.size() && arrowed == kNone; ++i)
            if (net.roads[i].b == 4) arrowed = i;
        REQUIRE(arrowed != kNone);
        net.roads[arrowed].arrows = {kArrowRight, static_cast<std::uint8_t>(kArrowLeft | kArrowStraight | kArrowUTurn)};
        LaneGraphSettings st;
        st.left_hand = left_hand;
        for (const bool rule : {true, false}) { // authored arrows apply with or without the turn-lane rule
            st.turn_lanes = rule;
            const LaneGraph g = build_lane_graph(net, st);
            int lanes = 0;
            for (const Lane& l : g.lanes) {
                if (l.connector || l.node != 4) continue;
                std::string moves;
                for (const std::uint32_t n : l.next) moves += move_of(g, g.lanes[n]);
                std::sort(moves.begin(), moves.end());
                if (l.road == arrowed) {
                    ++lanes;
                    CHECK(moves == (l.index == 0 ? "r" : "lsu"));
                } else if (rule) {
                    CHECK(moves.size() == 2); // the ADR-1452 rule elsewhere
                } else {
                    CHECK(moves == "lrs");
                }
            }
            CHECK(lanes == 2);
        }
    }

    // Round trip and validation.
    RoadNetwork net = grid_network(2, 1, 100.0f, 2);
    net.roads[0].arrows = {kArrowStraight, static_cast<std::uint8_t>(kArrowLeft | kArrowUTurn)};
    auto back = parse_road_network(road_network_to_json(net));
    REQUIRE(back.ok());
    CHECK(back->roads[0].arrows == net.roads[0].arrows);
    CHECK(back->roads[0].arrows_back.empty());
    const std::string text = json::stringify(road_network_to_json(net));
    CHECK(text.find("\"arrows\"") != std::string::npos);
    CHECK(text.find("\"lu\"") != std::string::npos);
    net.roads[0].arrows.pop_back();
    CHECK_FALSE(validate(net).empty());
    auto bad = parse_road_network(std::string_view(R"({"format": "gamut.roads", "version": 1, "nodes": [{"position": [0,0,0]}, {"position": [50,0,0]}],
                                      "roads": [{"a": 0, "b": 1, "lanes": 1, "arrows": ["q"]}]})"));
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("arrows 0") != std::string::npos);
    auto counted = parse_road_network(std::string_view(R"({"format": "gamut.roads", "version": 1, "nodes": [{"position": [0,0,0]}, {"position": [50,0,0]}],
                                      "roads": [{"a": 0, "b": 1, "lanes": 1, "arrows": ["s", "s"]}]})"));
    CHECK_FALSE(counted.ok());
}

TEST_CASE("traffic: cars on every lane of a bend drive at their true ground speed (ADR-1613)") {
    const RoadNetwork net = quarter_bend(30.0f, 150.0f, 2);
    const LaneGraph built = build_lane_graph(net);
    std::vector<std::uint32_t> bend_lanes;
    for (std::uint32_t i = 0; i < built.lanes.size(); ++i)
        if (!built.lanes[i].connector && built.lanes[i].road == 1 && built.lanes[i].node == 2) bend_lanes.push_back(i);
    REQUIRE(bend_lanes.size() == 2);
    // The two lanes share the centre line's distance but differ in metres (both lie on one side
    // of the centre line, so on this bend both are longer, the outer one more).
    const float mid = 0.5f * built.lanes[bend_lanes[0]].length;
    const float k0 = built.stretch_at(bend_lanes[0], mid), k1 = built.stretch_at(bend_lanes[1], mid);
    MESSAGE("stretch: " << k0 << ", " << k1);
    CHECK(std::abs(k0 - k1) > 0.05f);
    CHECK(std::max(k0, k1) > 1.0f);
    CHECK(built.stretch_at(bend_lanes[0] == 0 ? 1 : 0, 1.0f) == doctest::Approx(1.0f)); // a straight lane
    for (const std::uint32_t lane : bend_lanes) {
        CAPTURE(lane);
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(built));
        const scene::Entity car = s.create("Car");
        TrafficAgentComponent c;
        c.lane = lane;
        c.distance = 8.0f;
        c.max_speed = 6.0f; // below every bend cap, so it cruises
        c.speed = 6.0f;
        s.world().add<TrafficAgentComponent>(car, c);
        update_traffic(s, kDt);
        Vec3 last = s.world().get<scene::Transform>(car)->position;
        float travelled = 0;
        const int frames = 60; // two seconds, well inside the bend
        for (int f = 0; f < frames; ++f) {
            update_traffic(s, kDt);
            const Vec3 now = s.world().get<scene::Transform>(car)->position;
            travelled += math::length(now - last);
            last = now;
            REQUIRE(s.world().get<TrafficAgentComponent>(car)->lane == lane);
        }
        CHECK(travelled == doctest::Approx(6.0f * kDt * frames).epsilon(0.02));
    }
}

TEST_CASE("traffic: each car's lateral acceleration sets its bend and turn speeds (ADR-1606)") {
    // Bends: the 30 m quarter bend, driven by a cautious, a typical and a sporty car.
    const RoadNetwork net = quarter_bend(30.0f, 150.0f);
    auto bend_speed = [&](float lateral) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
        const LaneGraph& g = *traffic_graph(s);
        std::uint32_t lead_in = kNone, bend = kNone;
        for (std::uint32_t i = 0; i < g.lanes.size(); ++i) {
            const Lane& l = g.lanes[i];
            if (l.connector) continue;
            if (l.road == 0 && l.node == 1) lead_in = i;
            if (l.road == 1 && l.node == 2) bend = i;
        }
        REQUIRE(lead_in != kNone);
        REQUIRE(bend != kNone);
        const scene::Entity car = s.create("Car");
        TrafficAgentComponent c;
        c.lane = lead_in;
        c.max_speed = 30.0f;
        c.speed = 15.0f;
        c.lateral_accel = lateral;
        s.world().add<TrafficAgentComponent>(car, c);
        float worst = 0;
        for (int f = 0; f < 30 * 40; ++f) {
            update_traffic(s, kDt);
            const auto* t = s.world().get<TrafficAgentComponent>(car);
            if (t->lane == bend && t->distance > 0.3f * g.lanes[bend].length && t->distance < 0.7f * g.lanes[bend].length)
                worst = std::max(worst, t->speed);
        }
        return worst;
    };
    const float slow = bend_speed(1.5f), typical = bend_speed(3.0f), fast = bend_speed(6.0f);
    MESSAGE("bend speeds: " << slow << ", " << typical << ", " << fast << " m/s");
    REQUIRE(slow > 0.0f);
    CHECK(slow < typical * 0.8f);
    CHECK(fast > typical * 1.2f);
    CHECK(fast / slow == doctest::Approx(2.0f).epsilon(0.2)); // sqrt(6 / 1.5)

    // Turns: a corner connector's speed scales the same way (no signal at a two-road corner).
    auto turn_speed = [&](float lateral, float* curve) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(2, 2, 150.0f, 1, {}, 25.0f))));
        const LaneGraph& g = *traffic_graph(s);
        std::uint32_t turn = kNone;
        for (std::uint32_t i = 0; i < g.lanes.size() && turn == kNone; ++i)
            if (g.lanes[i].connector && std::isfinite(g.lanes[i].curve_speed) && g.lanes[i].prev[0] != kNone) turn = i;
        REQUIRE(turn != kNone);
        const Lane& tl = g.lanes[turn];
        *curve = tl.curve_speed;
        CHECK(tl.speed_limit == doctest::Approx(std::max(std::min(tl.curve_speed, 25.0f), 2.0f)));
        const scene::Entity car = s.create("Car");
        TrafficAgentComponent c;
        c.lane = tl.prev[0];
        c.distance = g.lanes[c.lane].length - 80.0f;
        c.max_speed = 30.0f;
        c.speed = 10.0f;
        c.lateral_accel = lateral;
        c.seed = 1;
        s.world().add<TrafficAgentComponent>(car, c);
        float worst = 0;
        for (int f = 0; f < 30 * 30; ++f) {
            update_traffic(s, kDt);
            const auto* t = s.world().get<TrafficAgentComponent>(car);
            if (t->lane == turn && t->distance > 0.4f * tl.length && t->distance < 0.6f * tl.length) worst = std::max(worst, t->speed);
        }
        return worst;
    };
    float curve = 0;
    const float t_slow = turn_speed(1.5f, &curve), t_fast = turn_speed(12.0f, &curve);
    MESSAGE("turn curve speed " << curve << " m/s; driven " << t_slow << " and " << t_fast << " m/s");
    REQUIRE(t_slow > 0.0f);
    CHECK(t_slow <= std::max(curve * std::sqrt(0.5f), 2.0f) + 0.3f);
    CHECK(t_fast > t_slow * 1.5f);
    // (No upper bound for the fast car: on a corner this short, the IDM approach is still braking at the midpoint.)
}

TEST_CASE("traffic: a car that pulls over parks clear of junctions (ADR-1607)") {
    const RoadNetwork net = grid_network(3, 3, 150.0f, 1);
    auto park = [&](bool in_junction, float park_offset) {
        scene::Scene s;
        register_components();
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(net)));
        const LaneGraph& g = *traffic_graph(s);
        std::uint32_t start = kNone; // a lane arriving at the centre crossroads
        for (std::uint32_t i = 0; i < g.lanes.size() && start == kNone; ++i)
            if (!g.lanes[i].connector && g.lanes[i].node == 4) start = i;
        REQUIRE(start != kNone);
        const scene::Entity e = s.create("Taxi");
        TrafficAgentComponent c;
        c.lane = start;
        c.distance = 10.0f;
        c.route = true;
        c.avoid_traffic = false;
        // A leaving lane's start (just past the crossroads) or the approach's last 2 m.
        const std::uint32_t leave = g.lanes[g.lanes[start].next[0]].next[0];
        c.destination = in_junction ? g.point_at(leave, 2.0f) : g.point_at(start, g.lanes[start].length - 2.0f);
        c.park_offset = park_offset;
        s.world().add<TrafficAgentComponent>(e, c);
        const auto* a = s.world().get<TrafficAgentComponent>(e);
        for (int f = 0; f < 30 * 90 && !a->arrived; ++f) update_traffic(s, kDt);
        CAPTURE(park_offset);
        CAPTURE(a->lane);
        CAPTURE(a->distance);
        CAPTURE(a->goal_lane);
        CAPTURE(a->goal_distance);
        CAPTURE(a->speed);
        REQUIRE(a->arrived);
        struct Out {
            bool connector;
            float to_end, from_start;
        };
        const Lane& l = g.lanes[a->lane];
        return Out{l.connector, l.length - a->distance, a->distance};
    };
    // 2 m before the stop line: it parks about 12 m back instead.
    const auto approach = park(false, 1.75f);
    CHECK_FALSE(approach.connector);
    CHECK(approach.to_end > 10.0f);
    CHECK(approach.to_end < 14.5f);
    // In the middle of the crossroads (goals snap to driving lanes, here the end of an approach
    // or the start of a road leaving it): it parks at least about 12 m from the junction.
    const auto inside = park(true, 1.75f);
    CHECK_FALSE(inside.connector);
    CHECK(std::min(inside.to_end, inside.from_start) > 9.5f);
    // park_offset 0 stops where it was sent, in the lane (as before ADR-1607).
    const auto in_lane = park(false, 0.0f);
    CHECK(in_lane.to_end < 4.0f);
}

namespace {

// True when segments ab and cd cross in the ground (XZ) plane, endpoints excluded.
bool segments_cross_xz(Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
    const auto side = [](Vec3 p, Vec3 q, Vec3 r) { return (q.x - p.x) * (r.z - p.z) - (q.z - p.z) * (r.x - p.x); };
    const float d1 = side(c, d, a), d2 = side(c, d, b), d3 = side(a, b, c), d4 = side(a, b, d);
    constexpr float kEps = 1e-4f;
    return ((d1 > kEps && d2 < -kEps) || (d1 < -kEps && d2 > kEps)) &&
           ((d3 > kEps && d4 < -kEps) || (d3 < -kEps && d4 > kEps));
}

bool connectors_cross(const Lane& a, const Lane& b) {
    for (std::size_t i = 1; i < a.points.size(); ++i)
        for (std::size_t j = 1; j < b.points.size(); ++j)
            if (segments_cross_xz(a.points[i - 1], a.points[i], b.points[j - 1], b.points[j])) return true;
    return false;
}

} // namespace

TEST_CASE("traffic: protected-turn plans give opposite approaches a shared green (ADR-1703)") {
    LaneGraphSettings split_settings;
    split_settings.stagger_signals = false;
    LaneGraphSettings settings = split_settings;
    settings.protected_turns = true;
    settings.turn_green = 5.0f;
    const RoadNetwork net = grid_network(3, 3, 60.0f, 2);
    const LaneGraph split = build_lane_graph(net, split_settings);
    const LaneGraph g = build_lane_graph(net, settings);
    // Single-lane approaches keep split phase: a car waiting for a turn phase would block the lane.
    for (const Signal& sg : build_lane_graph(grid_network(3, 3, 60.0f), settings).signals) CHECK_FALSE(sg.protected_turns());
    REQUIRE(g.signals.size() == split.signals.size());
    REQUIRE(g.signals.size() == 5);

    std::size_t four_way = 0, three_way = 0;
    for (const Signal& sg : g.signals) {
        CHECK(sg.protected_turns());
        CHECK(sg.turn_green == 5.0f);
        REQUIRE(sg.turn_phase.size() == sg.phases);
        std::uint32_t turns = 0;
        for (const std::uint8_t t : sg.turn_phase) turns += t;
        float expect = 0;
        for (std::uint32_t p = 0; p < sg.phases; ++p) expect += (sg.turn_phase[p] ? 5.0f : sg.green) + sg.amber + sg.all_red;
        CHECK(sg.cycle() == doctest::Approx(expect));
        if (sg.phases == 4) {
            ++four_way; // two opposite pairs, each a turn phase then a through phase
            CHECK(turns == 2);
        } else {
            ++three_way; // T-junction: the through pair keeps one turn phase, the stem goes alone
            CHECK(sg.phases == 3);
            CHECK(turns == 1);
        }
    }
    CHECK(four_way == 1);
    CHECK(three_way == 4);

    // Every phase is used, and the connectors green together never cross or merge.
    std::vector<std::vector<std::vector<std::uint32_t>>> by_phase(g.signals.size());
    for (std::size_t i = 0; i < g.signals.size(); ++i) by_phase[i].resize(g.signals[i].phases);
    for (std::uint32_t l = 0; l < g.lanes.size(); ++l) {
        const Lane& lane = g.lanes[l];
        if (!lane.connector || lane.signal == kNone) continue;
        REQUIRE(lane.phase < g.signals[lane.signal].phases);
        by_phase[lane.signal][lane.phase].push_back(l);
    }
    for (std::size_t i = 0; i < by_phase.size(); ++i)
        for (std::size_t p = 0; p < by_phase[i].size(); ++p) {
            const auto& green = by_phase[i][p];
            CHECK_FALSE(green.empty());
            for (std::size_t x = 0; x < green.size(); ++x)
                for (std::size_t y = x + 1; y < green.size(); ++y) {
                    const Lane& a = g.lanes[green[x]];
                    const Lane& b = g.lanes[green[y]];
                    if (a.prev == b.prev) continue; // same approach lane
                    CHECK(a.next != b.next);        // no merge into one exit
                    CHECK_FALSE(connectors_cross(a, b));
                }
        }

    // The light walks the phases with their own greens.
    const Signal& centre = *std::find_if(g.signals.begin(), g.signals.end(), [](const Signal& sg) { return sg.phases == 4; });
    const std::uint32_t ci = static_cast<std::uint32_t>(&centre - g.signals.data());
    for (std::uint32_t p = 0; p < centre.phases; ++p) {
        const auto& lanes = by_phase[ci][p];
        REQUIRE_FALSE(lanes.empty());
        const double start = centre.phase_start(p) - centre.offset + centre.cycle() * 4;
        CHECK(g.light(lanes[0], start + 0.5) == Light::Green);
        CHECK(g.light(lanes[0], start + centre.phase_green(p) - 0.1) == Light::Green);
        CHECK(g.light(lanes[0], start + centre.phase_green(p) + 0.5) == Light::Amber);
        CHECK(g.light(lanes[0], start + centre.phase_green(p) + centre.amber + 0.5) == Light::Red);
    }
    // Opposing turns across traffic share the turn phase and pass each other.
    std::uint32_t across = 0;
    for (std::uint32_t p = 0; p < centre.phases; ++p)
        if (centre.turn_phase[p]) across += static_cast<std::uint32_t>(by_phase[ci][p].size());
    CHECK(across == 4);
    // Through traffic waits less of the cycle than under split phase.
    CHECK(centre.cycle() < split.signals[ci].cycle());
}

TEST_CASE("traffic: cars flow through protected-turn signals and set_signal_timing retimes turns (ADR-1703)") {
    const auto run = [](bool protect, float& mean_speed, float& gap) {
        scene::Scene s;
        LaneGraphSettings ls;
        ls.protected_turns = protect;
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 70.0f, 2), ls)));
        const auto cars = spawn_traffic(s, 80, 3);
        REQUIRE(cars.size() == 80);
        double speed = 0;
        gap = std::numeric_limits<float>::infinity();
        const int warmup = 30 * 60, frames = 30 * 240;
        for (int f = 0; f < frames; ++f) {
            update_traffic(s, kDt);
            if (f >= warmup) speed += traffic_stats(s)->mean_speed;
            if (f % 15 == 0) gap = std::min(gap, min_same_lane_gap(s));
        }
        mean_speed = static_cast<float>(speed / (frames - warmup));
        if (protect) {
            CHECK(set_signal_timing(s, kNone, 10.0f, NAN, NAN, 4.0f) == traffic_graph(s)->signals.size());
            for (const Signal& sg : traffic_graph(s)->signals) {
                CHECK(sg.turn_green == 4.0f);
                CHECK(sg.green == 10.0f);
            }
            CHECK(set_signal_timing(s, kNone, 10.0f, NAN, NAN, 0.0f) > 0);
            CHECK(traffic_graph(s)->signals[0].turn_green == 1.0f); // clamped
        }
    };
    float split_speed = 0, split_gap = 0, protected_speed = 0, protected_gap = 0;
    run(false, split_speed, split_gap);
    run(true, protected_speed, protected_gap);
    MESSAGE("mean speed split " << split_speed << " m/s, protected " << protected_speed << " m/s");
    CHECK(split_gap > 0.0f);
    CHECK(protected_gap > 0.0f);
    CHECK(protected_speed > split_speed);
}



TEST_CASE("traffic: permissive turns share one green and yield across oncoming traffic (ADR-1704)") {
    LaneGraphSettings ls;
    ls.stagger_signals = false;
    ls.permissive_turns = true;
    const LaneGraph g = build_lane_graph(grid_network(3, 3, 60.0f), ls);
    REQUIRE(g.signals.size() == 5);
    for (const Signal& sg : g.signals) {
        CHECK(sg.permissive);
        CHECK_FALSE(sg.protected_turns());
        CHECK(sg.phases == 2); // a two-phase plan: each pair of opposite approaches together
        CHECK(sg.cycle() == doctest::Approx(2 * (sg.green + sg.amber + sg.all_red)));
    }
    std::size_t yielding = 0, crossings = 0;
    for (std::uint32_t l = 0; l < g.lanes.size(); ++l) {
        const Lane& a = g.lanes[l];
        if (!a.connector) continue;
        yielding += a.yield ? 1 : 0;
        for (const Lane::Conflict& cf : a.conflicts) {
            ++crossings;
            const Lane& b = g.lanes[cf.lane];
            CHECK(b.node == a.node);
            CHECK(cf.at >= 0.0f);
            CHECK(cf.at <= a.length);
            // The conflict is listed both ways, at the same place.
            const auto back = std::find_if(b.conflicts.begin(), b.conflicts.end(), [&](const Lane::Conflict& c) { return c.lane == l; });
            REQUIRE(back != b.conflicts.end());
            CHECK(back->other_at == doctest::Approx(cf.at));
            CHECK(math::length(g.point_at(l, cf.at) - g.point_at(cf.lane, cf.other_at)) < 0.05f);
            // Crossings green together always have a turn that yields.
            if (a.phase == b.phase) CHECK((a.yield || b.yield));
        }
    }
    CHECK(yielding == 1 * 4 + 4 * 1); // the centre's four left turns, one at each T
    CHECK(crossings > 0);

    // With protected turns too, approaches of two or more lanes get protected turns instead.
    ls.protected_turns = true;
    for (const Signal& sg : build_lane_graph(grid_network(3, 3, 60.0f, 2), ls).signals) {
        CHECK(sg.protected_turns());
        CHECK_FALSE(sg.permissive);
    }
    // Split phase has no crossings to check.
    for (const Lane& l : build_lane_graph(grid_network(3, 3, 60.0f)).lanes) CHECK(l.conflicts.empty());
}

namespace {

// Pairs of cars whose bodies are both within 1 m of the same crossing point.
std::uint32_t cars_sharing_crossings(scene::Scene& s) {
    const LaneGraph& g = *traffic_graph(s);
    std::map<std::uint32_t, std::vector<std::pair<float, float>>> on; // lane -> (front, rear)
    s.world().each<TrafficAgentComponent>([&](const TrafficAgentComponent& c) {
        if (c.lane != kNone) on[c.lane].push_back({c.distance, c.distance - c.length});
    });
    std::uint32_t shared = 0;
    const auto inside = [](std::pair<float, float> body, float at) { return body.first > at - 1.0f && body.second < at + 1.0f; };
    for (const auto& [lane, cars] : on)
        for (const Lane::Conflict& cf : g.lanes[lane].conflicts) {
            if (cf.lane < lane) continue; // each pair once
            const auto it = on.find(cf.lane);
            if (it == on.end()) continue;
            for (const auto& a : cars)
                if (inside(a, cf.at))
                    for (const auto& b : it->second)
                        if (inside(b, cf.other_at)) ++shared;
        }
    return shared;
}

} // namespace

TEST_CASE("traffic: cars at permissive junctions never share a crossing and flow better than split phase (ADR-1704)") {
    const auto run = [](std::uint32_t lanes, std::uint32_t count, bool permissive, float& mean_speed, std::uint32_t& shared,
                        float& gap) {
        scene::Scene s;
        LaneGraphSettings ls;
        ls.permissive_turns = permissive;
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 70.0f, lanes), ls)));
        REQUIRE(spawn_traffic(s, count, 3).size() == count);
        double speed = 0;
        shared = 0;
        gap = std::numeric_limits<float>::infinity();
        const int warmup = 30 * 60, frames = 30 * 240;
        for (int f = 0; f < frames; ++f) {
            update_traffic(s, kDt);
            if (f >= warmup) speed += traffic_stats(s)->mean_speed;
            if (f % 3 == 0) shared += cars_sharing_crossings(s);
            if (f % 15 == 0) gap = std::min(gap, min_same_lane_gap(s));
        }
        mean_speed = static_cast<float>(speed / (frames - warmup));
    };
    for (const std::uint32_t lanes : {1u, 2u}) {
        const std::uint32_t count = lanes == 1 ? 80 : 160;
        float split_speed = 0, speed = 0, split_gap = 0, gap = 0;
        std::uint32_t split_shared = 0, shared = 0;
        run(lanes, count, false, split_speed, split_shared, split_gap);
        run(lanes, count, true, speed, shared, gap);
        MESSAGE(lanes << " lane(s), " << count << " cars: mean speed split " << split_speed << " m/s, permissive " << speed << " m/s");
        CHECK(shared == 0);
        CHECK(gap > 0.0f);
        CHECK(split_gap > 0.0f);
        CHECK(speed > split_speed * 1.1f);
    }
}

TEST_CASE("traffic: actuated signals serve called phases, extend green while cars come and wait for pedestrians (ADR-1706)") {
    LaneGraphSettings ls;
    ls.actuated = true;
    ls.green = 12.0f;
    ls.min_green = 5.0f;
    ls.passage = 2.5f;
    const LaneGraph g = build_lane_graph(grid_network(3, 3, 70.0f, 1), ls);
    std::uint32_t si = kNone;
    for (std::uint32_t i = 0; i < g.signals.size(); ++i)
        if (g.signals[i].phases == 4) si = i;
    REQUIRE(si != kNone);
    const Signal& sig = g.signals[si];
    CHECK(sig.actuated);
    CHECK(sig.min_green == 5.0f);
    std::uint32_t lane_of[4] = {kNone, kNone, kNone, kNone};
    for (std::uint32_t l = 0; l < g.lanes.size(); ++l)
        if (g.lanes[l].connector && g.lanes[l].signal == si && g.lanes[l].phase < 4) lane_of[g.lanes[l].phase] = l;
    for (const std::uint32_t l : lane_of) REQUIRE(l != kNone);

    const float dt = 0.1f;
    std::vector<SignalState> st;
    std::vector<std::uint32_t> calls(g.signals.size(), 0u), holds(g.signals.size(), 0u);
    const auto run = [&](float seconds) {
        for (int i = 0; i < static_cast<int>(std::lround(seconds / dt)); ++i) step_signals(g, st, calls, dt, &holds);
    };
    // No calls: the green rests on phase 0.
    run(60.0f);
    REQUIRE(st.size() == g.signals.size());
    CHECK(st[si].phase == 0);
    CHECK(st[si].stage == Light::Green);
    CHECK(g.light(lane_of[0], 60.0, &st) == Light::Green);
    CHECK(g.light(lane_of[2], 60.0, &st) == Light::Red);
    // Phase 2 called, nobody at phase 0: it gaps out at once (the rest already passed min green),
    // skips phase 1 and turns 2 green after amber and all-red.
    calls[si] = 1u << 2;
    run(0.2f);
    CHECK(st[si].stage == Light::Amber);
    CHECK(g.light(lane_of[0], 0.0, &st) == Light::Amber);
    run(sig.amber + sig.all_red + 0.2f);
    CHECK(st[si].phase == 2);
    CHECK(st[si].stage == Light::Green);
    CHECK(g.light(lane_of[2], 0.0, &st) == Light::Green);
    CHECK(g.light(lane_of[1], 0.0, &st) == Light::Red);
    // Cars keep coming on 2 and phase 3 is called: green holds until `green` after the call.
    calls[si] = (1u << 2) | (1u << 3);
    run(sig.green - 0.5f);
    CHECK(st[si].phase == 2);
    CHECK(st[si].stage == Light::Green);
    run(1.0f);
    CHECK(st[si].stage == Light::Amber);
    // Pedestrians on phase 3's crossing while cars still come on 2: 2 gets its green back.
    holds[si] = 1u << 3;
    run(sig.amber + sig.all_red + 0.2f);
    CHECK(st[si].phase == 2);
    CHECK(st[si].stage == Light::Green);
    // A held call does not end a green; once 2 is empty and only 3 is called, it ends, and the
    // all-red waits for the pedestrians.
    run(sig.green + 1.0f);
    CHECK(st[si].stage == Light::Green);
    calls[si] = 1u << 3;
    holds[si] = 0;
    run(sig.passage + 0.2f);
    CHECK(st[si].stage == Light::Amber);
    holds[si] = 1u << 3;
    run(sig.amber + sig.all_red + 3.0f);
    CHECK(st[si].phase == 2);
    CHECK(st[si].stage == Light::Red);
    holds[si] = 0;
    run(0.2f);
    CHECK(st[si].phase == 3);
    CHECK(st[si].stage == Light::Green);
    // Cars on 3 stop coming and 0 is called: min green, then gap out after `passage`.
    calls[si] = 1u << 0;
    run(sig.min_green - 0.3f);
    CHECK(st[si].stage == Light::Green);
    run(0.5f);
    CHECK(st[si].stage == Light::Amber);
    // Without the state an actuated graph still answers with its fixed-time cycle.
    CHECK(g.light(lane_of[0], 1.0 - static_cast<double>(sig.offset), nullptr) == Light::Green);
}

TEST_CASE("traffic: actuated signals let cars through grids faster than fixed time (ADR-1706)") {
    const auto run = [](std::uint32_t count, bool actuated, bool permissive, float& mean_speed, float& gap, std::uint32_t& through_red) {
        scene::Scene s;
        LaneGraphSettings ls;
        ls.actuated = actuated;
        ls.permissive_turns = permissive;
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 70.0f, 1), ls)));
        REQUIRE(spawn_traffic(s, count, 3).size() == count);
        double speed = 0;
        gap = std::numeric_limits<float>::infinity();
        through_red = 0;
        std::unordered_map<std::uint32_t, std::uint32_t> lane_before;
        const int warmup = 30 * 60, frames = 30 * 240;
        for (int f = 0; f < frames; ++f) {
            update_traffic(s, kDt);
            if (f >= warmup) speed += traffic_stats(s)->mean_speed;
            if (f % 15 == 0) gap = std::min(gap, min_same_lane_gap(s));
            // Nobody enters a junction on red.
            const auto* tw = s.world().resource<TrafficWorld>();
            const LaneGraph& g = *tw->graph;
            s.world().each<TrafficAgentComponent>([&](Entity e, TrafficAgentComponent& c) {
                const auto it = lane_before.find(e.index);
                if (it != lane_before.end() && it->second != c.lane && c.lane < g.lanes.size() && g.lanes[c.lane].connector &&
                    it->second < g.lanes.size() && !g.lanes[it->second].connector && g.light(c.lane, tw->time, &tw->signal_state) == Light::Red &&
                    c.distance < 1.0f)
                    ++through_red;
                lane_before[e.index] = c.lane;
            });
        }
        mean_speed = static_cast<float>(speed / (frames - warmup));
    };
    for (const bool permissive : {false, true})
        for (const std::uint32_t count : {20u, 80u}) {
            float fixed_speed = 0, speed = 0, fixed_gap = 0, gap = 0;
            std::uint32_t fixed_red = 0, red = 0;
            run(count, false, permissive, fixed_speed, fixed_gap, fixed_red);
            run(count, true, permissive, speed, gap, red);
            MESSAGE(count << (permissive ? std::string(" cars, permissive") : std::string(" cars, split")) << ": mean speed fixed " << fixed_speed
                          << " m/s, actuated " << speed << " m/s; red entries " << fixed_red << " / " << red);
            CHECK(gap > 0.0f);
            CHECK(red == 0);
            CHECK(speed > fixed_speed);
        }
}

TEST_CASE("traffic: routing prices actuated signals by the waits their cars got (ADR-1708)") {
    // The estimate: a 10 s wait and a 20 s one in 100 s, 30 s of it red with nobody calling.
    PhaseWaits w;
    CHECK(observed_red_wait(w) < 0.0f); // nothing seen yet: routing keeps the fixed-cycle estimate
    w.squares = 100.0f + 400.0f;
    w.sum = 30.0f;
    w.count = 2.0f;
    w.uncalled = 30.0f;
    w.total = 100.0f;
    CHECK(observed_red_wait(w) == doctest::Approx((250.0f + 30.0f * 15.0f) / 100.0f));

    // A few cars on an actuated grid: their phases come round quickly, so the waits they get are
    // far below the fixed cycle's red^2 / (2 cycle), and their connectors are priced by them.
    scene::Scene s;
    LaneGraphSettings ls;
    ls.actuated = true;
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(3, 3, 70.0f, 1), ls)));
    REQUIRE(spawn_traffic(s, 6, 5).size() == 6u);
    // Also measured: how long cars actually stand at the stop lines, per junction entry.
    double stopped = 0, estimated = 0;
    std::uint32_t entries = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> lane_before;
    for (int f = 0; f < 30 * 240; ++f) {
        update_traffic(s, kDt);
        const auto* t = s.world().resource<TrafficWorld>();
        const LaneGraph& lg = *t->graph;
        s.world().each<TrafficAgentComponent>([&](Entity e, TrafficAgentComponent& c) {
            if (c.lane >= lg.lanes.size()) return;
            const Lane& at = lg.lanes[c.lane];
            if (f >= 30 * 60 && !at.connector && c.speed < 0.5f && c.next < lg.lanes.size() && lg.lanes[c.next].signal != kNone)
                stopped += kDt;
            const auto it = lane_before.find(e.index);
            if (f >= 30 * 60 && it != lane_before.end() && it->second != c.lane && at.connector && at.signal != kNone) {
                ++entries;
                estimated += t->red_wait[c.lane];
            }
            lane_before[e.index] = c.lane;
        });
    }
    const auto* tw = s.world().resource<TrafficWorld>();
    const LaneGraph& g = *tw->graph;
    REQUIRE(tw->signal_waits.size() == g.signals.size());
    REQUIRE(entries > 20u);
    MESSAGE("per junction entry: stood " << stopped / entries << " s at the stop line, routing estimated " << estimated / entries << " s");
    // Standing still is most of a red wait (braking and pulling away add the rest).
    CHECK(estimated / entries == doctest::Approx(stopped / entries).epsilon(1.0));
    std::uint32_t priced = 0;
    double fixed_sum = 0, seen_sum = 0;
    for (std::uint32_t i = 0; i < g.lanes.size(); ++i) {
        const Lane& l = g.lanes[i];
        if (!l.connector || l.signal >= g.signals.size()) continue;
        const PhaseWaits& pw = tw->signal_waits[l.signal][l.phase];
        CHECK(pw.lead == doctest::Approx(kSignalDetect / g.lanes[0].speed_limit));
        const Signal& sg = g.signals[l.signal];
        const float red = std::max(sg.cycle() - sg.phase_green(l.phase), 0.0f);
        const float fixed = red * red / (2.0f * sg.cycle());
        const float seen = observed_red_wait(pw);
        CHECK(lane_travel_time(s, i) >= tw->red_wait[i]);
        if (seen < 0) {
            CHECK(tw->red_wait[i] == doctest::Approx(fixed));
            continue;
        }
        ++priced;
        CHECK(tw->red_wait[i] == doctest::Approx(seen).epsilon(0.05)); // refreshed every 2 s
        fixed_sum += fixed;
        seen_sum += seen;
    }
    MESSAGE(priced << " actuated connectors priced by observed waits: mean " << seen_sum / std::max(priced, 1u) << " s, fixed cycle "
                   << fixed_sum / std::max(priced, 1u) << " s");
    REQUIRE(priced > 4u);
    CHECK(seen_sum < 0.5 * fixed_sum);

    // A new graph forgets the waits.
    set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(3, 3, 70.0f, 1), ls)));
    CHECK(s.world().resource<TrafficWorld>()->signal_waits.empty());
}

TEST_CASE("traffic: drivers differ in the gaps they accept at permissive turns (ADR-1709)") {
    // A held driver accepts less, down to 40% after 30 s.
    TrafficAgentComponent c;
    c.gap_acceptance = 2.0f;
    CHECK(traffic_gap_margin(c) == doctest::Approx(2.0f));
    c.crossing_wait = 15.0f;
    CHECK(traffic_gap_margin(c) == doctest::Approx(1.4f));
    c.crossing_wait = 60.0f;
    CHECK(traffic_gap_margin(c) == doctest::Approx(0.8f));
    c.crossing_wait = 0;
    c.gap_acceptance = 100.0f;
    CHECK(traffic_gap_margin(c) == doctest::Approx(6.0f));
    c.gap_acceptance = std::numeric_limits<float>::quiet_NaN();
    CHECK(traffic_gap_margin(c) == doctest::Approx(1.5f));
    // spawn_traffic gives each car its own margin, without moving any car.
    {
        scene::Scene s;
        LaneGraphSettings ls;
        ls.permissive_turns = true;
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 70.0f, 1), ls)));
        float lo = 10, hi = 0;
        for (const Entity e : spawn_traffic(s, 40, 3)) {
            const float a = s.world().get<TrafficAgentComponent>(e)->gap_acceptance;
            lo = std::min(lo, a);
            hi = std::max(hi, a);
        }
        CHECK(lo >= 1.0f);
        CHECK(hi <= 2.5f);
        CHECK(hi - lo > 0.8f);
    }
    // Bold drivers (0.3 s) keep a busy permissive grid moving better than cautious ones (5 s),
    // and nobody shares a crossing either way.
    const auto run = [](float accept, float& mean_speed, std::uint32_t& shared) {
        scene::Scene s;
        LaneGraphSettings ls;
        ls.permissive_turns = true;
        set_traffic_graph(s, std::make_shared<LaneGraph>(build_lane_graph(grid_network(4, 4, 70.0f, 1), ls)));
        for (const Entity e : spawn_traffic(s, 80, 3)) s.world().get<TrafficAgentComponent>(e)->gap_acceptance = accept;
        double speed = 0;
        shared = 0;
        const int warmup = 30 * 60, frames = 30 * 240;
        for (int f = 0; f < frames; ++f) {
            update_traffic(s, kDt);
            if (f >= warmup) speed += traffic_stats(s)->mean_speed;
            if (f % 3 == 0) shared += cars_sharing_crossings(s);
        }
        mean_speed = static_cast<float>(speed / (frames - warmup));
    };
    float bold = 0, cautious = 0;
    std::uint32_t bold_shared = 0, cautious_shared = 0;
    run(0.3f, bold, bold_shared);
    run(5.0f, cautious, cautious_shared);
    MESSAGE("80 cars, permissive: mean speed with 0.3 s gaps " << bold << " m/s, with 5 s gaps " << cautious << " m/s");
    CHECK(bold_shared == 0);
    CHECK(cautious_shared == 0);
    CHECK(bold > cautious);
}

namespace {

scene::Entity add_road_spline(scene::Scene& s, scene::Entity parent, const char* name, std::vector<Vec3> points, bool closed = false,
                              std::uint32_t lanes = 1, std::uint32_t back = 1) {
    const scene::Entity e = s.create(name, parent);
    gameplay::SplineComponent sp;
    sp.points = std::move(points);
    sp.closed = closed;
    s.world().add<gameplay::SplineComponent>(e, sp);
    TrafficRoadComponent r;
    r.lanes = lanes;
    r.lanes_back = back;
    s.world().add<TrafficRoadComponent>(e, r);
    return e;
}

} // namespace

TEST_CASE("traffic: a TrafficNetwork builds its roads from TrafficRoad splines (ADR-1710)") {
    register_components();
    CHECK(scene::find_schema("TrafficRoad") != nullptr);
    scene::Scene s;
    const scene::Entity owner = s.create("Traffic");
    s.world().get<scene::Transform>(owner)->position = {1000, 0, 0}; // roads are read in its space
    TrafficNetworkComponent n;
    n.vehicles = 10;
    s.world().add<TrafficNetworkComponent>(owner, n);
    // A road child comes first in the hierarchy: the car template is still the first other child.
    // Main street east-west with a point at x = 0; a side street ends on that point (a T), and
    // runs on north to a loop drawn as one closed spline, and a two-lane-each-way avenue through
    // the side street's middle point (a crossing of two drawn points) is grouped below a folder.
    const scene::Entity main = add_road_spline(s, owner, "Main", {{-100, 0, 0}, {0, 0, 0}, {100, 0, 0}});
    const scene::Entity templ = s.create("Car", owner);
    s.world().add<scene::MeshRendererComponent>(templ).primitive = "cube";
    add_road_spline(s, owner, "Side", {{0, 0, 1.5f}, {0, 0, 80}, {0, 0, 160}});
    const scene::Entity folder = s.create("Avenues", owner);
    s.world().get<scene::Transform>(folder)->position = {0, 0, 80}; // its roads are drawn in its space
    add_road_spline(s, folder, "Avenue", {{-80, 0, 0}, {-1, 0, 0}, {80, 0, 0}}, false, 2, 2);
    add_road_spline(s, owner, "Loop", {{0, 0, 160}, {50, 0, 220}, {-50, 0, 220}}, true);
    CHECK(has_spline_roads(s, owner));

    const auto net = spline_road_network(s, owner);
    REQUIRE(net);
    CHECK(validate(*net).empty());
    // Junctions: Main's two ends, Side's far end (also the loop's start), the avenue's two ends,
    // Main's middle (Side's end, 1.5 m away), the side street's middle (the avenue's point) and
    // the loop's middle point.
    CHECK(net->nodes.size() == 8);
    // Main 2, Side 2, Avenue 2, Loop 2.
    CHECK(net->roads.size() == 8);
    const auto degree = [&](Vec3 p) {
        std::uint32_t d = 0;
        for (const Road& r : net->roads)
            for (const std::uint32_t k : {r.a, r.b})
                if (math::length(net->nodes[k].position - p) < kRoadSnap) ++d;
        return d;
    };
    CHECK(degree({0, 0, 0}) == 3);  // the T
    CHECK(degree({0, 0, 80}) == 4); // the crossing
    CHECK(degree({0, 0, 160}) == 3); // the side street meets both ends of the loop
    for (const Road& r : net->roads)
        if (math::length(net->nodes[r.a].position - Vec3{-80, 0, 80}) < 1.0f || math::length(net->nodes[r.b].position - Vec3{80, 0, 80}) < 1.0f)
            CHECK(r.lanes == 2);

    // Play builds that network, takes the right template and drives cars on it.
    REQUIRE(build_authored_network(s));
    const LaneGraph* g = traffic_graph(s);
    REQUIRE(g != nullptr);
    CHECK(g->signals.size() == 3); // the T, the crossing and the loop's junction
    CHECK(s.world().count<TrafficAgentComponent>() == 10);
    CHECK_FALSE(s.world().get<scene::MeshRendererComponent>(templ)->visible);
    CHECK(s.world().get<gameplay::SplineComponent>(main) != nullptr);
    float driven = 0;
    for (int f = 0; f < 30 * 60; ++f) {
        update_traffic(s, kDt);
        driven += traffic_stats(s)->mean_speed * kDt;
    }
    MESSAGE("mean distance driven in 60 s on the drawn roads: " << driven << " m");
    CHECK(driven > 100.0f);

    // A bad road is reported by name; a disabled one is left out; with a .vroads file set the
    // splines are ignored.
    {
        scene::Scene t;
        const scene::Entity o = t.create("Traffic");
        t.world().add<TrafficNetworkComponent>(o);
        add_road_spline(t, o, "Stub", {{0, 0, 0}});
        const auto bad = spline_road_network(t, o);
        REQUIRE_FALSE(bad);
        CHECK(bad.error().message.find("TrafficRoad 'Stub'") != std::string::npos);
        const scene::Entity tight = add_road_spline(t, o, "Hairpin", {{0, 0, 0}, {40, 0, 0}, {0, 0, 8}, {40, 0, 16}}, false, 2, 2);
        t.world().get<TrafficRoadComponent>(t.children(o).front())->enabled = false;
        const auto hairpin = spline_road_network(t, o);
        REQUIRE_FALSE(hairpin);
        MESSAGE(hairpin.error().message);
        CHECK(hairpin.error().message.find("TrafficRoad 'Hairpin' bends tighter") != std::string::npos);
        t.world().get<TrafficRoadComponent>(tight)->enabled = false;
        CHECK_FALSE(has_spline_roads(t, o));
        const auto grid = authored_road_network(t, o, *t.world().get<TrafficNetworkComponent>(o), {});
        REQUIRE(grid);
        CHECK(grid->nodes.size() == 16); // the default 4 x 4 grid
    }
}

// ADR-1942: validate() only had lower bounds, so an infinite or 1e38 lane width or speed limit
// was accepted and became Inf/NaN lane offsets and car positions.
TEST_CASE("traffic: validate rejects non-finite and out-of-range lane widths and speed limits") {
    RoadNetwork net;
    net.add_node({0, 0, 0});
    net.add_node({0, 0, 200});
    net.add_road({0, 1, 1, 1, kMaxLaneWidth, kMaxSpeedLimit}); // the bounds themselves are fine
    CHECK(validate(net).empty());
    constexpr float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto problems_with = [&](float width, float speed) {
        RoadNetwork bad = net;
        bad.roads[0].lane_width = width;
        bad.roads[0].speed_limit = speed;
        return validate(bad);
    };
    for (const float w : {inf, -inf, nan, 1e38f, 10.5f, 0.5f}) {
        const auto p = problems_with(w, 13.9f);
        REQUIRE(p.size() == 1);
        CHECK(p[0] == "road 0 lane width must be above 0.5 m and at most 10 m");
    }
    for (const float v : {inf, -inf, nan, 1e38f, 100.5f, 0.0f, -5.0f}) {
        const auto p = problems_with(3.5f, v);
        REQUIRE(p.size() == 1);
        CHECK(p[0] == "road 0 speed limit must be positive and at most 100 m/s");
    }

    // A file with numbers beyond float range (as_float gives infinity, ADR-1941) is refused.
    for (const char* field : {R"("lane_width":1e300)", R"("speed_limit":1e300)", R"("speed_limit":1e30)"}) {
        const std::string text = std::string(R"({"format":"gamut.roads","version":1,"nodes":[{"position":[0,0,0]},{"position":[0,0,200]}],)") +
                                 R"("roads":[{"a":0,"b":1,)" + field + "}]}";
        const auto parsed = parse_road_network(std::string_view(text));
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().message.find("road network: road 0") != std::string::npos);
    }

    // The component's grid goes through the same checks.
    TrafficNetworkComponent c;
    CHECK(authored_road_network(c, {}).ok());
    c.speed_limit = inf;
    auto g = authored_road_network(c, {});
    REQUIRE_FALSE(g);
    CHECK(g.error().message == "grid network: road 0 speed limit must be positive and at most 100 m/s");
    c.speed_limit = 13.9f;
    c.block = inf;
    CHECK_FALSE(authored_road_network(c, {}).ok());
}
