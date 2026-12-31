// SPDX-License-Identifier: Apache-2.0
// Procedural city (ADR-0202): one deterministic pass from a seed to a road network, city
// blocks, lots, building massing, street furniture and pedestrian paths, then to renderable
// per-cell meshes, a traffic lane graph (ADR-0167) and crowd pedestrians (ADR-0200).
//
// Layout: an irregular grid. Column and row spacings vary per seed; every `avenue_every`-th road
// is a wider avenue. Each block is a raised kerb plate (sidewalk ring plus interior), split into
// lots along its frontage: two back-to-back rows when the block is shallow, a perimeter ring of
// lots around a courtyard when it is deep. Lots get a building whose height falls off with the
// distance from the downtown centre; tall buildings step back in tiers. Some blocks are parks.
// Street lights and trees line the sidewalks; pedestrians walk loops around the blocks.
//
// Conventions: Y up, metres, the city centred on the origin of its owner entity, ground at y = 0.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/traffic/traffic.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gamut::procgen {

struct CitySettings {
    std::uint32_t seed{1};
    std::uint32_t columns{6}, rows{6}; // blocks along X and Z
    float block_min{60.0f}, block_max{100.0f}; // spacing between road centre lines, m
    std::uint32_t lanes{1};            // street lanes each way
    std::uint32_t avenue_lanes{2};     // avenue lanes each way
    std::uint32_t avenue_every{3};     // every n-th road line is an avenue (0 = none)
    float lane_width{3.5f};
    float sidewalk{3.5f};              // sidewalk width, m
    float kerb_height{0.15f};
    float lot_min{12.0f}, lot_max{26.0f}; // lot frontage, m
    float lot_depth{24.0f};            // deep blocks keep a courtyard behind lots this deep
    float floor_height{3.3f};
    std::uint32_t floors_min{2}, floors_max{28};
    float downtown_radius{0.0f};       // m; 0 = 40% of the city's half-diagonal
    float setback_chance{0.4f};        // tall buildings stepping back in tiers
    float park_chance{0.08f};
    float light_spacing{24.0f};        // street lights along sidewalks (0 = none)
    float tree_spacing{14.0f};         // sidewalk trees (0 = none)
    float speed_limit{13.9f};          // streets, m/s; avenues get 1.25x
};

struct Rect {
    math::Vec2 min, max; // XZ
    [[nodiscard]] math::Vec2 size() const noexcept { return max - min; }
    [[nodiscard]] math::Vec2 center() const noexcept { return (min + max) * 0.5f; }
    [[nodiscard]] float area() const noexcept { return size().x * size().y; }
};

struct Block {
    Rect kerb;      // outer edge of the sidewalk (the kerb line)
    Rect inner;     // buildable area inside the sidewalk
    bool park{false};
};

struct Tier {
    Rect footprint;
    float top{0}; // m above the kerb
};

struct Building {
    std::uint32_t block{0};
    Rect lot;
    std::vector<Tier> tiers; // bottom to top; each inside the one below
    std::uint32_t floors{1};
    std::uint32_t style{0};  // facade palette index (kStyleCount)
    [[nodiscard]] float height() const noexcept { return tiers.empty() ? 0.0f : tiers.back().top; }
};

enum class PropKind : std::uint8_t { StreetLight, Tree };
struct Prop {
    PropKind kind{PropKind::StreetLight};
    math::Vec3 position;
    float yaw{0};   // radians about +Y; street lights face the road along local +Z
    float scale{1};
};

// A closed walking path (sidewalk centre line around one block), counter-clockwise seen from above.
struct WalkLoop {
    std::vector<math::Vec3> points;
    float length{0};
    [[nodiscard]] math::Vec3 point_at(float s, math::Vec3* tangent = nullptr) const;
    // Distance along the loop of the loop point nearest to `p` (XZ).
    [[nodiscard]] float nearest(math::Vec3 p) const;
};

// A zebra crossing between the walking loops of the two blocks on either side of a road
// (ADR-0293). `path` runs from the loop point of end 0 to the kerb, across the road to the other
// kerb and on to the loop point of end 1; the middle segment (path[1] to path[2]) is the road.
struct Crosswalk {
    std::uint32_t loop[2]{0, 0};
    float s[2]{0, 0};           // where each end leaves its loop
    math::Vec3 path[4];
    float length{0};            // along the path
    [[nodiscard]] math::Vec3 point_at(float d) const; // 0 = end 0, length = end 1
    [[nodiscard]] math::Vec3 center() const noexcept { return (path[1] + path[2]) * 0.5f; }
};

inline constexpr std::uint32_t kStyleCount = 6;

struct City {
    CitySettings settings;
    std::vector<float> xs, zs;          // road centre lines (ascending)
    std::vector<float> x_width, z_width; // full road width of each line (kerb to kerb)
    traffic::RoadNetwork roads;
    std::vector<Block> blocks;
    std::vector<Building> buildings;
    std::vector<Prop> props;
    std::vector<WalkLoop> walks;
    std::vector<Crosswalk> crossings;                  // at both ends of every road between two blocks
    std::vector<std::vector<std::uint32_t>> loop_crossings; // per walk loop: crossings with an end on it
    math::Aabb bounds;
    [[nodiscard]] std::uint32_t floors() const noexcept;
};

// Deterministic for a given settings value on every platform (own integer RNG, no std
// distributions). Fails on zero columns/rows, non-positive or inverted ranges, or a block too
// small for its roads and sidewalks.
[[nodiscard]] Result<City> generate_city(const CitySettings& settings);

// ---- meshes ---------------------------------------------------------------------------------

// Glass holds the window panes so they can be drawn glossy (sky reflections) apart from walls.
enum class CityLayer : std::uint8_t { Ground, Buildings, Props, Foliage, Glass };
inline constexpr std::uint32_t kCityLayerCount = 5;

struct CityMesh {
    CityLayer layer{CityLayer::Ground};
    math::Vec2 cell;              // cell index (x, z)
    scene::ProceduralMesh mesh;   // vertex-coloured, unpublished
};

// Merges the city into one mesh per (cell, layer): asphalt with lane markings and crossings,
// kerb plates, parks, building tiers with windows, piers, cornices, shopfronts and roofs, glass
// panes (their own layer), light poles and trees with soft leaf clumps. Cells are
// `cell_size` metres square (<= 0: one cell). Empty meshes are omitted.
[[nodiscard]] std::vector<CityMesh> build_city_meshes(const City& city, float cell_size = 200.0f);

// ---- scene integration ----------------------------------------------------------------------

// Put on an entity to generate a city under it when the simulation starts ("procgen.update"):
// meshes per cell, optional static colliders, a traffic network with `vehicles` agents (the first
// child is the vehicle template, as with TrafficNetwork) and `pedestrians` CrowdAgents walking
// the sidewalks. Generated entities are Transient (not saved). Only the settings are serialized.
struct CityComponent {
    // Mirrors CitySettings field by field (flat for reflection); see there for meaning.
    std::uint32_t seed{1};
    std::uint32_t columns{6}, rows{6};
    float block_min{60.0f}, block_max{100.0f};
    std::uint32_t lanes{1}, avenue_lanes{2}, avenue_every{3};
    float sidewalk{3.5f};
    float lot_min{12.0f}, lot_max{26.0f}, lot_depth{24.0f};
    float floor_height{3.3f};
    std::uint32_t floors_min{2}, floors_max{28};
    float downtown_radius{0.0f};
    float setback_chance{0.4f}, park_chance{0.08f};
    float light_spacing{24.0f}, tree_spacing{14.0f};
    float cell_size{200.0f};
    bool colliders{true};
    std::uint32_t vehicles{60};
    // Signal plans of the city's traffic (ADR-1705): traffic::LaneGraphSettings::protected_turns
    // (ADR-1703, avenues of two or more lanes) and permissive_turns (ADR-1704, every street).
    bool protected_turns{false};
    bool permissive_turns{false};
    // traffic::LaneGraphSettings::actuated (ADR-1706): signals serve the approaches cars wait at.
    bool actuated_signals{false};
    std::uint32_t pedestrians{300};
    Uuid pedestrian_model;        // skinned model drawn by each pedestrian; nil = none spawned
    std::string pedestrian_clip{"Walk"};
    float walk_speed{1.4f};       // m/s average; each pedestrian varies +-20%
    float clip_speed{1.4f};       // m/s the clip was authored at (playback scales with speed)
    float cross_chance{0.3f};     // chance a pedestrian crosses the road at each crossing it passes (ADR-0293)
    bool built{false};            // runtime
    [[nodiscard]] CitySettings settings() const;
};

// Walks a CrowdAgent along a WalkLoop of the scene's city (written by the procgen system).
struct PedestrianComponent {
    std::uint32_t loop{0};
    float distance{0};
    float speed{1.4f};  // negative walks the loop clockwise
    float offset{0};    // m to the right of the loop direction
    bool enabled{true};
    float cross_chance{0.3f}; // chance of crossing the road at each crossing passed (ADR-0293)
    // Runtime (not saved): the crossing being used (-1 = none), from which end, how far along,
    // how long it has waited at the kerb for a gap in traffic, and a counter for the decisions.
    std::int32_t crossing{-1};
    std::uint8_t from_end{0};
    float cross_distance{0};
    float waited{0};
    std::uint32_t decisions{0};
    std::uint32_t id{0};
};

struct CityStats {
    std::uint32_t blocks{0}, buildings{0}, props{0}, meshes{0}, triangles{0}, colliders{0};
    std::uint32_t vehicles{0}, pedestrians{0};
    std::uint32_t crossings{0};                   // crosswalks in the city
    std::uint32_t crossing_now{0}, waiting_now{0}; // pedestrians on a crossing / at the kerb (last update)
    std::uint32_t crossed{0};                     // crossings completed
    std::uint32_t signal_crossings{0};            // crossings at a signalled junction (ADR-0300)
    std::uint32_t waiting_for_light{0};           // of waiting_now: held by the signal (last update)
    double generate_ms{0}, mesh_ms{0};
};

// The traffic signal that controls a crossing (ADR-0300): the approach whose cars cross it on
// their way into the junction. signal = traffic::kNone when the junction has no signal.
struct CrossingSignal {
    std::uint32_t signal{traffic::kNone};
    std::uint32_t phase{0};
    // Every phase in which the approach's cars drive into the junction, one bit per phase
    // (protected-turn plans give an approach a turn and a through phase, ADR-1703). 0 = `phase`.
    std::uint32_t phase_mask{0};
};
// Finds, for each crossing, the driving lane that ends just before it heading into a signalled
// junction and returns that lane's signal phases. Crossings away from signals get kNone.
[[nodiscard]] std::vector<CrossingSignal> crossing_signals(const City& city, const traffic::LaneGraph& graph);
// Seconds a pedestrian may still start crossing under `cs` at traffic time `t`: while every
// phase of the approach is red, the time until the next of them turns green; 0 while one is
// green or amber; +inf without a signal. At an actuated signal (ADR-1706, read from `state`):
// 0 while one is green or amber, +inf while no car calls any of them (a pedestrian on the
// crossing then holds them red), otherwise the least time until one of them could turn green.
[[nodiscard]] float walk_time_left(const traffic::LaneGraph& graph, const CrossingSignal& cs, double t,
                                   const std::vector<traffic::SignalState>* state = nullptr);

// Scene resource: the generated city of the scene (for scripts, debugging, spawning).
struct CityWorld {
    std::shared_ptr<const City> city;
    scene::Entity owner{};
    CityStats stats;
    // crossing_signals() for the scene's traffic graph, recomputed when the graph changes.
    std::vector<CrossingSignal> signals;
    const traffic::LaneGraph* signals_graph{nullptr};
};

void register_components();

// Generates the city of the first unbuilt CityComponent. Returns false and logs on failure.
bool build_city(scene::Scene& scene);
[[nodiscard]] const City* scene_city(const scene::Scene& scene);
[[nodiscard]] const CityStats* city_stats(const scene::Scene& scene);
// Advances every PedestrianComponent along its loop and writes its Transform. At a crossing a
// pedestrian may cross to the next block (cross_chance): it waits at the kerb until no car is
// on the crossing or about to reach it (or gives up after 20 s), and while on the road it is a
// TrafficObstacle that cars stop for.
void update_pedestrians(scene::Scene& scene, float dt);

// Registers "procgen.update" in Phase::Update (before traffic, which it feeds).
void add_procgen_systems(gameplay::Simulation& sim);

} // namespace gamut::procgen
