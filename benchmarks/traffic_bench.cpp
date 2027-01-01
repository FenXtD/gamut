// SPDX-License-Identifier: Apache-2.0
// Traffic benchmarks (ADR-2621): one repetition is 30 update_traffic ticks of
// 1/60 s, measured after 20 s of settling so queues at the lights have formed. The networks are
// grid_network cities with two lanes each way (overtaking and turn lanes active) and split-phase
// signals; "_wander" cars turn at random, "_routed" cars drive to destinations with
// congestion-aware routing (ADR-0303) and get a new one on arrival. Items are car-ticks.
#include "bench_harness.hpp"

#include "gamut/scene/scene.hpp"
#include "gamut/traffic/traffic.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace gamut;

namespace {

constexpr int kTicks = 30;
constexpr float kDt = 1.0f / 60.0f;

struct City {
    scene::Scene scene;
    std::vector<ecs::Entity> cars;
    std::uint32_t side{0};
    float block{0};
    std::uint32_t next_goal{1};
};

math::Vec3 goal(City& c) {
    // A deterministic walk over the intersections, offset half a block so it lands on a road.
    const std::uint32_t k = c.next_goal++ * 2654435761u;
    const float half = static_cast<float>(c.side - 1) * c.block * 0.5f;
    const float x = static_cast<float>(k % c.side) * c.block - half;
    const float z = static_cast<float>((k / c.side) % c.side) * c.block - half + c.block * 0.5f;
    return {x, 0, z};
}

void tick(City& c, bool routed) {
    traffic::update_traffic(c.scene, kDt);
    if (!routed) return;
    auto& w = c.scene.world();
    for (const ecs::Entity e : c.cars)
        if (auto* a = w.get<traffic::TrafficAgentComponent>(e); a && a->arrived) a->destination = goal(c);
}

std::unique_ptr<City> city(std::uint32_t side, std::uint32_t cars, bool routed) {
    traffic::register_components();
    auto c = std::make_unique<City>();
    c->side = side;
    c->block = 80.0f;
    const traffic::RoadNetwork net = traffic::grid_network(side, side, c->block, 2);
    auto graph = std::make_shared<const traffic::LaneGraph>(traffic::build_lane_graph(net));
    traffic::set_traffic_graph(c->scene, graph);
    c->cars = traffic::spawn_traffic(c->scene, cars, 1);
    if (routed) {
        auto& w = c->scene.world();
        for (const ecs::Entity e : c->cars)
            if (auto* a = w.get<traffic::TrafficAgentComponent>(e)) {
                a->route = true;
                a->destination = goal(*c);
            }
    }
    for (int i = 0; i < 20 * 60; ++i)
        tick(*c, routed);
    return c;
}

} // namespace

int main(int argc, char** argv) {
    bench::Harness h(bench::parse_options(argc, argv));
    struct Case {
        std::uint32_t side, cars;
    };
    // 100 cars on 6x6 intersections; 1 000 on 12x12 (about 48 km of lanes, a car per 50 m).
    for (const Case k : {Case{6, 100}, Case{12, 1000}}) {
        const auto items = static_cast<std::uint64_t>(k.cars) * kTicks;
        const std::string tag = std::to_string(k.cars) + "_cars";
        for (const bool routed : {false, true}) {
            const std::string name = "traffic/tick_" + tag + (routed ? "_routed" : "_wander");
            if (!h.selected(name)) continue;
            auto c = city(k.side, k.cars, routed);
            h.run(name, items, [&] {
                for (int t = 0; t < kTicks; ++t)
                    tick(*c, routed);
            });
        }
    }
    return h.finish();
}
