// SPDX-License-Identifier: Apache-2.0
// City component, generation into a scene, and pedestrians (ADR-0202).
#include "gamut/procgen/city.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/procgen/tree.hpp"

#include "gamut/animation/crowd.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>

namespace gamut::procgen {

using math::Vec3;
using scene::Entity;

namespace {

constexpr const char* kLayerNames[kCityLayerCount] = {"Ground", "Buildings", "Props", "Foliage", "Glass"};

CityWorld& city_world(scene::Scene& scene) {
    auto& w = scene.world();
    if (auto* c = w.resource<CityWorld>()) return *c;
    return w.set_resource<CityWorld>();
}

std::uint64_t mix(std::uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}
float hash_unit(std::uint64_t seed, std::uint64_t i) { return static_cast<float>(mix(seed * 0x9E3779B97F4A7C15ull + i) >> 40) / 16777216.0f; }

Entity transient_child(scene::Scene& scene, Entity parent, std::string_view name) {
    const Entity e = scene.create(name, parent);
    scene.world().add<scene::TransientComponent>(e);
    return e;
}

void static_box(scene::Scene& scene, Entity parent, Vec3 center, Vec3 size) {
    const Entity e = transient_child(scene, parent, "Collider");
    scene.world().get<scene::Transform>(e)->position = center;
    scene.world().add<physics::RigidBodyComponent>(e).type = physics::BodyType::Static;
    auto& col = scene.world().add<physics::ColliderComponent>(e);
    col.shape = physics::ColliderComponent::Shape::Box;
    col.size = size;
}

} // namespace

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using C = CityComponent;
        scene::Schema<C>("City", "World")
            .field(&C::seed, "seed", {.tooltip = "Same seed, same city"})
            .field(&C::columns, "columns", {.min = 1, .max = 64, .tooltip = "Blocks along X"})
            .field(&C::rows, "rows", {.min = 1, .max = 64, .tooltip = "Blocks along Z"})
            .field(&C::block_min, "block_min", {.min = 20, .max = 400, .tooltip = "Shortest spacing between road centre lines, m"})
            .field(&C::block_max, "block_max", {.min = 20, .max = 400, .tooltip = "Longest spacing between road centre lines, m"})
            .field(&C::lanes, "lanes", {.min = 1, .max = 4, .tooltip = "Street lanes each way"})
            .field(&C::avenue_lanes, "avenue_lanes", {.min = 1, .max = 4, .tooltip = "Avenue lanes each way"})
            .field(&C::avenue_every, "avenue_every", {.min = 0, .max = 64, .tooltip = "Every n-th road is an avenue (0 = none)"})
            .field(&C::sidewalk, "sidewalk", {.min = 0, .max = 12, .tooltip = "Sidewalk width, m"})
            .field(&C::lot_min, "lot_min", {.min = 3, .max = 200, .tooltip = "Narrowest lot frontage, m"})
            .field(&C::lot_max, "lot_max", {.min = 3, .max = 200, .tooltip = "Widest lot frontage, m"})
            .field(&C::lot_depth, "lot_depth", {.min = 3, .max = 200, .tooltip = "Deep blocks keep a courtyard behind lots this deep, m"})
            .field(&C::floors_min, "floors_min", {.min = 1, .max = 200})
            .field(&C::floors_max, "floors_max", {.min = 1, .max = 200})
            .field(&C::floor_height, "floor_height", {.min = 2, .max = 10, .tooltip = "m"})
            .field(&C::downtown_radius, "downtown_radius", {.min = 0, .max = 10000, .tooltip = "Height falloff from the centre, m (0 = automatic)"})
            .field(&C::setback_chance, "setback_chance", {.min = 0, .max = 1})
            .field(&C::park_chance, "park_chance", {.min = 0, .max = 1})
            .field(&C::light_spacing, "light_spacing", {.min = 0, .max = 200, .tooltip = "Street lights along sidewalks, m (0 = none)"})
            .field(&C::tree_spacing, "tree_spacing", {.min = 0, .max = 200, .tooltip = "Sidewalk trees, m (0 = none)"})
            .field(&C::cell_size, "cell_size", {.min = 0, .max = 5000, .tooltip = "Mesh cell size for culling, m (0 = one cell)"})
            .field(&C::colliders, "colliders", {.tooltip = "Static colliders for buildings, kerbs and the ground"})
            .field(&C::vehicles, "vehicles", {.min = 0, .max = 20000, .tooltip = "Traffic agents; the first child is the vehicle template"})
            .field(&C::protected_turns, "protected_turns", {.label = "Protected Turns", .tooltip = "Signals give avenues a protected phase for turns across traffic, then opposite approaches go together"})
            .field(&C::permissive_turns, "permissive_turns", {.label = "Permissive Turns", .tooltip = "Opposite approaches share one green; cars turning across traffic yield to oncoming cars"})
            .field(&C::actuated_signals, "actuated_signals", {.label = "Actuated Signals", .tooltip = "Signals give green to the approaches cars are waiting at, extend it while cars keep coming and skip empty phases"})
            .field(&C::pedestrians, "pedestrians", {.min = 0, .max = 100000, .tooltip = "Crowd agents walking the sidewalks"})
            .field(&C::pedestrian_model, "pedestrian_model", {.tooltip = "Skinned model drawn by each pedestrian", .hint = "model"})
            .field(&C::pedestrian_clip, "pedestrian_clip", {.tooltip = "Walk clip of the pedestrian model"})
            .field(&C::walk_speed, "walk_speed", {.min = 0, .max = 5, .tooltip = "m/s"})
            .field(&C::clip_speed, "clip_speed", {.min = 0.1f, .max = 10, .tooltip = "m/s the walk clip covers at speed 1"})
            .field(&C::cross_chance, "cross_chance",
                   {.min = 0, .max = 1, .tooltip = "Chance a pedestrian crosses the road at each zebra crossing it passes"})
            .field(&C::built, "built")
            .commit();
        scene::Schema<PedestrianComponent>("Pedestrian", "World")
            .field(&PedestrianComponent::loop, "loop", {.min = 0, .max = 1000000})
            .field(&PedestrianComponent::distance, "distance", {.min = -1e6f, .max = 1e6f})
            .field(&PedestrianComponent::speed, "speed", {.min = -10, .max = 10, .tooltip = "m/s; negative walks the loop the other way"})
            .field(&PedestrianComponent::offset, "offset", {.min = -10, .max = 10, .tooltip = "m to the side of the path"})
            .field(&PedestrianComponent::enabled, "enabled")
            .field(&PedestrianComponent::cross_chance, "cross_chance", {.min = 0, .max = 1, .tooltip = "Chance of crossing at each crossing"})
            .commit();
    });
    register_tree_components();
    register_procedural_graph_components();
    animation::register_components();
    physics::register_components();
    traffic::register_components();
}

CitySettings CityComponent::settings() const {
    CitySettings s;
    s.seed = seed;
    s.columns = columns;
    s.rows = rows;
    s.block_min = block_min;
    s.block_max = block_max;
    s.lanes = lanes;
    s.avenue_lanes = avenue_lanes;
    s.avenue_every = avenue_every;
    s.sidewalk = sidewalk;
    s.lot_min = lot_min;
    s.lot_max = lot_max;
    s.lot_depth = lot_depth;
    s.floor_height = floor_height;
    s.floors_min = floors_min;
    s.floors_max = floors_max;
    s.downtown_radius = downtown_radius;
    s.setback_chance = setback_chance;
    s.park_chance = park_chance;
    s.light_spacing = light_spacing;
    s.tree_spacing = tree_spacing;
    return s;
}

bool build_city(scene::Scene& scene) {
    GAMUT_PROFILE_SCOPE("procgen.build_city");
    auto& w = scene.world();
    Entity owner{};
    CityComponent* cc = nullptr;
    w.each<CityComponent>([&](Entity e, CityComponent& c) {
        if (!cc && !c.built) {
            owner = e;
            cc = &c;
        }
    });
    if (!cc) return true;
    cc->built = true;
    const CityComponent conf = *cc; // the ECS may move components while entities are created
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    auto generated = generate_city(conf.settings());
    if (!generated) {
        GAMUT_LOG_WARN("procgen", "city: {}", generated.error().message);
        return false;
    }
    auto city = std::make_shared<const City>(std::move(generated).value());
    const auto t1 = clock::now();
    CityStats st;
    st.blocks = static_cast<std::uint32_t>(city->blocks.size());
    st.buildings = static_cast<std::uint32_t>(city->buildings.size());
    st.props = static_cast<std::uint32_t>(city->props.size());
    st.generate_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // The vehicle template is the owner's first child, picked before anything is generated.
    const std::vector<Entity> kids = scene.children(owner);
    const Entity templ = kids.empty() ? Entity{} : kids.front();

    const Entity root = transient_child(scene, owner, "Generated City");
    for (CityMesh& m : build_city_meshes(*city, conf.cell_size)) {
        st.triangles += static_cast<std::uint32_t>(m.mesh.indices.size() / 3);
        auto mesh = scene::publish_mesh(std::move(m.mesh));
        if (!mesh) {
            GAMUT_LOG_WARN("procgen", "city mesh: {}", mesh.error().message);
            continue;
        }
        const auto layer = static_cast<std::uint32_t>(m.layer);
        const Entity e = transient_child(scene, root, std::format("{} {},{}", kLayerNames[layer], m.cell.x, m.cell.y));
        auto& mr = w.add<scene::MeshRendererComponent>(e);
        switch (m.layer) {
        case CityLayer::Buildings: mr.roughness = 0.7f; break;
        case CityLayer::Props: mr.roughness = 0.45f; break;
        case CityLayer::Glass: mr.roughness = 0.14f; break; // reflects the sky and the street
        default: mr.roughness = 0.9f; break;
        }
        mr.cast_shadows = m.layer != CityLayer::Ground;
        w.add<scene::ProceduralMeshComponent>(e).mesh = std::move(*mesh);
        ++st.meshes;
    }
    if (conf.colliders) {
        const Entity cols = transient_child(scene, root, "Colliders");
        const math::Aabb& b = city->bounds;
        static_box(scene, cols, {(b.min.x + b.max.x) * 0.5f, -0.5f, (b.min.z + b.max.z) * 0.5f}, {b.max.x - b.min.x, 1.0f, b.max.z - b.min.z});
        ++st.colliders;
        const float kerb = city->settings.kerb_height;
        for (const Block& bl : city->blocks) {
            if (kerb > 0.0f) {
                const auto c = bl.kerb.center();
                const auto sz = bl.kerb.size();
                static_box(scene, cols, {c.x, kerb * 0.5f, c.y}, {sz.x, kerb, sz.y});
                ++st.colliders;
            }
        }
        for (const Building& bd : city->buildings) {
            float y0 = kerb;
            for (const Tier& t : bd.tiers) {
                const float y1 = kerb + t.top;
                const auto c = t.footprint.center();
                const auto sz = t.footprint.size();
                static_box(scene, cols, {c.x, (y0 + y1) * 0.5f, c.y}, {sz.x, y1 - y0, sz.y});
                ++st.colliders;
                y0 = y1;
            }
        }
    }
    if (conf.vehicles > 0) {
        traffic::LaneGraphSettings ls;
        // Junctions clear the zebra crossings (painted 0.5..3.5 m past the junction box), so cars
        // wait at a red light before the stripes rather than on them (ADR-0293).
        float widest = 0;
        for (const float wdt : city->x_width) widest = std::max(widest, wdt);
        for (const float wdt : city->z_width) widest = std::max(widest, wdt);
        ls.intersection_radius = widest * 0.5f + 4.0f;
        ls.protected_turns = conf.protected_turns; // ADR-1705
        ls.permissive_turns = conf.permissive_turns;
        ls.actuated = conf.actuated_signals; // ADR-1706
        traffic::set_traffic_graph(scene, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(city->roads, ls)), owner);
        const std::vector<Entity> cars = traffic::spawn_traffic(scene, conf.vehicles, conf.seed, owner);
        for (const Entity car : cars) {
            w.add<scene::TransientComponent>(car);
            if (templ != Entity{}) scene.set_parent(scene.duplicate(templ), car);
        }
        if (templ != Entity{}) {
            std::vector<Entity> stack{templ};
            while (!stack.empty()) {
                const Entity e = stack.back();
                stack.pop_back();
                if (auto* mr = w.get<scene::MeshRendererComponent>(e)) mr->visible = false;
                for (const Entity k : scene.children(e)) stack.push_back(k);
            }
        }
        st.vehicles = static_cast<std::uint32_t>(cars.size());
    }
    if (conf.pedestrians > 0 && !conf.pedestrian_model.is_nil() && !city->walks.empty()) {
        float total = 0;
        for (const WalkLoop& l : city->walks) total += l.length;
        const Entity peds = transient_child(scene, root, "Pedestrians");
        const float clip_speed = std::max(conf.clip_speed, 0.1f);
        std::size_t loop = 0;
        float acc = city->walks[0].length;
        for (std::uint32_t i = 0; i < conf.pedestrians; ++i) {
            // Spread evenly over the summed loop length, jittered, so every block gets walkers.
            const float s = (static_cast<float>(i) + hash_unit(conf.seed, i * 4)) * total / static_cast<float>(conf.pedestrians);
            while (s > acc && loop + 1 < city->walks.size()) acc += city->walks[++loop].length;
            const WalkLoop& wl = city->walks[loop];
            PedestrianComponent pc;
            pc.loop = static_cast<std::uint32_t>(loop);
            pc.distance = wl.length - (acc - s);
            const float speed = conf.walk_speed * (0.8f + 0.4f * hash_unit(conf.seed, i * 4 + 1));
            pc.speed = hash_unit(conf.seed, i * 4 + 2) < 0.5f ? speed : -speed;
            pc.offset = (hash_unit(conf.seed, i * 4 + 3) - 0.5f) * city->settings.sidewalk * 0.6f;
            pc.cross_chance = conf.cross_chance;
            pc.id = conf.seed * 7919u + i;
            const Entity e = scene.create("Pedestrian", peds);
            animation::CrowdAgentComponent ca;
            ca.model = conf.pedestrian_model;
            ca.clip = conf.pedestrian_clip;
            ca.time = 10.0f * hash_unit(conf.seed, i * 4 + 5);
            ca.speed = speed / clip_speed;
            const float tint = 0.75f + 0.25f * hash_unit(conf.seed, i * 4 + 6);
            ca.tint = {tint, tint * (0.9f + 0.1f * hash_unit(conf.seed, i * 4 + 7)), tint, 1.0f};
            w.add<animation::CrowdAgentComponent>(e, ca);
            w.add<PedestrianComponent>(e, pc);
            w.add<traffic::TrafficObstacleComponent>(e, traffic::TrafficObstacleComponent{.radius = 0.5f, .enabled = false});
            ++st.pedestrians;
        }
    }
    st.crossings = static_cast<std::uint32_t>(city->crossings.size());
    st.mesh_ms = std::chrono::duration<double, std::milli>(clock::now() - t1).count();
    CityWorld& cw = city_world(scene);
    cw.city = std::move(city);
    cw.owner = owner;
    cw.stats = st;
    update_pedestrians(scene, 0.0f); // place them before the first frame
    GAMUT_LOG_INFO("procgen", "city: {} blocks, {} buildings, {} props, {} meshes ({} triangles), {} colliders, {} vehicles, {} pedestrians in {:.1f} + {:.1f} ms",
                    st.blocks, st.buildings, st.props, st.meshes, st.triangles, st.colliders, st.vehicles, st.pedestrians, st.generate_ms,
                    st.mesh_ms);
    return true;
}

const City* scene_city(const scene::Scene& scene) {
    const auto* c = const_cast<scene::Scene&>(scene).world().resource<CityWorld>();
    return c ? c->city.get() : nullptr;
}

const CityStats* city_stats(const scene::Scene& scene) {
    const auto* c = const_cast<scene::Scene&>(scene).world().resource<CityWorld>();
    return c && c->city ? &c->stats : nullptr;
}

namespace {

// Cars that keep a waiting pedestrian at the kerb: on the crossing (stopped or not), or moving
// and less than kGap seconds (at least kNear metres) from it.
constexpr float kGap = 4.0f, kNear = 8.0f, kOnCrossing = 3.0f, kGiveUp = 20.0f;

struct Car {
    Vec3 p;
    float speed;
};

float distance_to_segment(Vec3 p, Vec3 a, Vec3 b) {
    const float abx = b.x - a.x, abz = b.z - a.z;
    const float len2 = abx * abx + abz * abz;
    const float t = len2 > 1e-9f ? std::clamp(((p.x - a.x) * abx + (p.z - a.z) * abz) / len2, 0.0f, 1.0f) : 0.0f;
    const float dx = p.x - (a.x + abx * t), dz = p.z - (a.z + abz * t);
    return std::sqrt(dx * dx + dz * dz);
}

bool road_clear(const Crosswalk& x, const std::vector<Car>& cars) {
    for (const Car& c : cars) {
        const float d = distance_to_segment(c.p, x.path[1], x.path[2]);
        if (d < kOnCrossing) return false;
        if (c.speed > 0.5f && d < std::max(kNear, c.speed * kGap)) return false;
    }
    return true;
}

// True when one step from `from` to `to` (not yet wrapped into [0, length)) passes `s`.
bool passes(float from, float to, float s, float length) {
    if (to >= from) return (s > from && s <= to) || (s + length > from && s + length <= to);
    return (s < from && s >= to) || (s - length < from && s - length >= to);
}

} // namespace

std::vector<CrossingSignal> crossing_signals(const City& city, const traffic::LaneGraph& graph) {
    std::vector<CrossingSignal> out(city.crossings.size());
    for (std::size_t i = 0; i < city.crossings.size(); ++i) {
        const Crosswalk& x = city.crossings[i];
        float best = 8.0f; // m from the lane's end to the crossing
        for (const traffic::Lane& l : graph.lanes) {
            if (l.connector || l.points.size() < 2 || l.next.empty()) continue;
            const traffic::Lane& into = graph.lanes[l.next.front()];
            if (!into.connector || into.signal >= graph.signals.size()) continue;
            const Vec3 end = l.points.back();
            const Vec3 dir = end - l.points[l.points.size() - 2];
            const Vec3 to = x.center() - end;
            if (dir.x * to.x + dir.z * to.z <= 0.0f) continue; // the crossing must be ahead
            const float d = distance_to_segment(end, x.path[1], x.path[2]);
            if (d < best) {
                best = d;
                std::uint32_t mask = 0;
                for (const std::uint32_t n : l.next)
                    if (n < graph.lanes.size() && graph.lanes[n].signal == into.signal && graph.lanes[n].phase < 32)
                        mask |= 1u << graph.lanes[n].phase;
                out[i] = {into.signal, into.phase, mask};
            }
        }
    }
    return out;
}

float walk_time_left(const traffic::LaneGraph& graph, const CrossingSignal& cs, double t,
                     const std::vector<traffic::SignalState>* state) {
    if (cs.signal >= graph.signals.size()) return std::numeric_limits<float>::infinity();
    const traffic::Signal& sig = graph.signals[cs.signal];
    if (sig.actuated && state && cs.signal < state->size()) {
        const traffic::SignalState& st = (*state)[cs.signal];
        const std::uint32_t mask = cs.phase_mask != 0 ? cs.phase_mask : (cs.phase < 32 ? 1u << cs.phase : 0u);
        if (st.phase < 32 && (mask & (1u << st.phase)) && st.stage != traffic::Light::Red) return 0.0f; // cars are going
        if ((st.calls & mask) == 0) return std::numeric_limits<float>::infinity(); // held red once we step out
        switch (st.stage) {
        case traffic::Light::Green: return std::max(sig.min_green - st.elapsed, 0.0f) + sig.amber + sig.all_red;
        case traffic::Light::Amber: return std::max(sig.amber - st.elapsed, 0.0f) + sig.all_red;
        case traffic::Light::Red: return std::max(sig.all_red - st.elapsed, 0.0f);
        }
    }
    const double cycle = sig.cycle();
    if (!(cycle > 0)) return std::numeric_limits<float>::infinity();
    double local = std::fmod(t + static_cast<double>(sig.offset), cycle);
    if (local < 0) local += cycle;
    const std::uint32_t mask = cs.phase_mask != 0 ? cs.phase_mask : (cs.phase < 32 ? 1u << cs.phase : 0u);
    double soonest = std::numeric_limits<double>::infinity();
    for (std::uint32_t p = 0; p < sig.phases && p < 32; ++p) {
        if (!(mask & (1u << p))) continue;
        const double start = static_cast<double>(sig.phase_start(p)); // this phase's green begins
        const double into = local - start;
        if (into >= 0 && into < static_cast<double>(sig.phase_green(p) + sig.amber)) return 0.0f; // cars are going
        double left = start - local;
        if (left < 0) left += cycle;
        soonest = std::min(soonest, left);
    }
    return static_cast<float>(soonest);
}

void update_pedestrians(scene::Scene& scene, float dt) {
    const City* city = scene_city(scene);
    if (!city || city->walks.empty()) return;
    auto& w = scene.world();
    CityWorld& cw = city_world(scene);
    // City space = the owner's local space; cars are compared there.
    const math::Mat4 to_city = w.alive(cw.owner) ? math::inverse(scene.world_matrix(cw.owner)) : math::Mat4{};
    std::vector<Car> cars;
    bool cars_ready = false;
    const auto gather_cars = [&] {
        if (cars_ready) return;
        cars_ready = true;
        w.each<traffic::TrafficAgentComponent>([&](Entity e, traffic::TrafficAgentComponent& a) {
            const math::Mat4 m = to_city * scene.world_matrix(e);
            cars.push_back({{m[3].x, m[3].y, m[3].z}, a.speed});
        });
    };
    std::uint32_t crossing_now = 0, waiting_now = 0, waiting_for_light = 0;
    // Signals of the crossings (ADR-0300), when the city has traffic.
    const traffic::LaneGraph* graph = traffic::traffic_graph(scene);
    if (graph != cw.signals_graph) {
        cw.signals_graph = graph;
        cw.signals = graph ? crossing_signals(*city, *graph) : std::vector<CrossingSignal>{};
        cw.stats.signal_crossings = static_cast<std::uint32_t>(
            std::count_if(cw.signals.begin(), cw.signals.end(), [](const CrossingSignal& c) { return c.signal != traffic::kNone; }));
    }
    auto* tw = w.resource<traffic::TrafficWorld>();
    const double traffic_time = tw ? tw->time : 0.0;
    const std::vector<traffic::SignalState>* signal_state = tw ? &tw->signal_state : nullptr;
    // Actuated signals (ADR-1706) do not start a phase whose crossing has pedestrians on it.
    std::vector<std::uint32_t> holds(graph ? graph->signals.size() : 0, 0u);
    w.each<PedestrianComponent, scene::Transform>([&](Entity e, PedestrianComponent& p, scene::Transform& t) {
        if (!p.enabled || p.loop >= city->walks.size()) return;
        auto* obstacle = w.get<traffic::TrafficObstacleComponent>(e);
        // On a crossing: wait at the kerb for a gap, then walk across as a traffic obstacle.
        if (p.crossing >= 0 && static_cast<std::size_t>(p.crossing) < city->crossings.size()) {
            const Crosswalk& x = city->crossings[static_cast<std::size_t>(p.crossing)];
            const float kerb = math::length(x.path[1] - x.path[0]);
            const bool at_kerb = p.cross_distance >= kerb - 0.05f && p.cross_distance < kerb + 0.05f && p.waited >= 0.0f;
            const float speed = std::abs(p.speed);
            float step = speed * dt;
            if (at_kerb) {
                gather_cars();
                // At a signalled junction, only start while the approach is red with time to get
                // across (ADR-0300); wait up to a full cycle for it.
                const std::size_t xi = static_cast<std::size_t>(p.crossing);
                const bool signalled = graph && xi < cw.signals.size() && cw.signals[xi].signal != traffic::kNone;
                const float road = math::length(x.path[2] - x.path[1]);
                const bool light_ok = !signalled || walk_time_left(*graph, cw.signals[xi], traffic_time, signal_state) >= road / std::max(speed, 0.1f) + 1.0f;
                const float give_up = signalled ? std::max(kGiveUp, graph->signals[cw.signals[xi].signal].cycle() + 5.0f) : kGiveUp;
                if (!light_ok || !road_clear(x, cars)) {
                    p.waited += dt;
                    step = 0.0f;
                    if (!light_ok) ++waiting_for_light;
                    if (p.waited > give_up) { // give up: back onto the loop it came from
                        p.crossing = -1;
                        p.waited = 0.0f;
                        p.distance = x.s[p.from_end];
                        if (obstacle) obstacle->enabled = false;
                        return;
                    }
                    ++waiting_now;
                } else {
                    p.waited = -1.0f; // committed: no more waiting on this crossing
                }
            }
            if (step > 0.0f) {
                const float before = p.cross_distance;
                p.cross_distance = before < kerb && before + step > kerb && p.waited >= 0.0f ? kerb : before + step; // stop at the kerb to look
            }
            const float d = p.from_end == 0 ? p.cross_distance : x.length - p.cross_distance;
            const Vec3 at = x.point_at(d);
            const Vec3 ahead = x.point_at(p.from_end == 0 ? d + 0.5f : d - 0.5f);
            const Vec3 fwd = ahead - at;
            t.position = at;
            if (fwd.x * fwd.x + fwd.z * fwd.z > 1e-8f) t.rotation = math::Quat::axis_angle({0, 1, 0}, std::atan2(fwd.x, fwd.z));
            const float road_end = x.length - math::length(x.path[3] - x.path[2]);
            const bool on_road = p.cross_distance > kerb - 0.3f && p.cross_distance < road_end + 0.3f && p.waited < 0.0f;
            if (obstacle) obstacle->enabled = on_road;
            if (on_road) {
                ++crossing_now;
                const std::size_t ci = static_cast<std::size_t>(p.crossing);
                if (ci < cw.signals.size() && cw.signals[ci].signal < holds.size()) {
                    const CrossingSignal& cs = cw.signals[ci];
                    holds[cs.signal] |= cs.phase_mask != 0 ? cs.phase_mask : (cs.phase < 32 ? 1u << cs.phase : 0u);
                }
            }
            if (p.cross_distance >= x.length) { // across: join the other block's loop
                const std::uint8_t to = p.from_end == 0 ? 1 : 0;
                p.loop = x.loop[to];
                p.distance = x.s[to];
                p.crossing = -1;
                p.waited = 0.0f;
                if (obstacle) obstacle->enabled = false;
                if (hash_unit(p.id, 0x5eedull + p.decisions++) < 0.5f) p.speed = -p.speed;
                ++cw.stats.crossed;
            }
            return;
        }
        const WalkLoop& wl = city->walks[p.loop];
        const float from = p.distance;
        p.distance += p.speed * dt;
        // Passing a crossing: maybe take it.
        if (p.cross_chance > 0.0f && p.loop < city->loop_crossings.size() && dt > 0.0f) {
            for (const std::uint32_t id : city->loop_crossings[p.loop]) {
                const Crosswalk& x = city->crossings[id];
                const std::uint8_t end = x.loop[0] == p.loop ? 0 : 1;
                if (!passes(from, p.distance, x.s[end], wl.length)) continue;
                if (hash_unit(p.id, 0xc055ull + p.decisions++) >= p.cross_chance) continue;
                p.crossing = static_cast<std::int32_t>(id);
                p.from_end = end;
                p.cross_distance = 0.0f;
                p.waited = 0.0f;
                p.distance = x.s[end];
                t.position = x.path[end == 0 ? 0 : 3];
                return;
            }
        }
        if (wl.length > 0.0f) {
            p.distance = std::fmod(p.distance, wl.length);
            if (p.distance < 0.0f) p.distance += wl.length;
        }
        Vec3 tan;
        const Vec3 at = wl.point_at(p.distance, &tan);
        const Vec3 fwd = p.speed < 0.0f ? tan * -1.0f : tan;
        const Vec3 side{tan.z, 0.0f, -tan.x}; // to the right of the loop direction; fixed for both walking directions
        t.position = at + side * p.offset;
        t.rotation = math::Quat::axis_angle({0, 1, 0}, std::atan2(fwd.x, fwd.z));
    });
    if (tw) tw->signal_holds = std::move(holds);
    cw.stats.crossing_now = crossing_now;
    cw.stats.waiting_now = waiting_now;
    cw.stats.waiting_for_light = waiting_for_light;
}

void add_procgen_systems(gameplay::Simulation& sim) {
    register_components();
    sim.add_system("procgen.update", gameplay::Phase::Update, [](scene::Scene& s, const gameplay::FrameTime& t) {
        if (s.world().count<CityComponent>() > 0) (void)build_city(s);
        (void)build_trees(s);
        if (gameplay::game_paused(s)) return;
        update_pedestrians(s, t.dt);
    });
}

} // namespace gamut::procgen
