// SPDX-License-Identifier: Apache-2.0
// World streaming (ADR-0090): a world is a persistent scene plus streamable cells. Each cell is
// an ordinary gamut.scene file whose entities are added to the running scene when a streaming
// source comes within its load radius and removed when every source has moved beyond the radius
// plus a hysteresis margin. Cell files are read and parsed on background jobs; a parsed cell
// requests the assets it references through V.A.U.L.T. (6g) and becomes active in one step, only
// once they are resident (or after a bounded wait), so a cell is never half present.
//
// A world descriptor (`.vworld`) is JSON:
//
//     {"format": "gamut.world", "version": 1, "name": "Island",
//      "load_radius": 96, "unload_margin": 16,
//      "cells": [{"id": "<uuid>", "name": "cell_0_0", "scene": "worlds/island/cell_0_0.vscene",
//                 "bounds": {"min": [x, y, z], "max": [x, y, z]}, "load_radius": 0,
//                 "layers": ["night"]}, ...],
//      "layers": [{"name": "night", "enabled": false}, ...]}
//
// HLOD proxies (ADR-2452, optional): a cell may name a proxy scene ("hlod", usually written by
// `gamut hlod`: the cell's static meshes merged per colour and simplified) that is shown while the
// cell is not active and a source is within the HLOD radius ("hlod_radius" on the cell, else on
// the world, else 4 x the load radius), so distant cells stay visible as cheap stand-ins. A
// proxy stays up until its cell is active (no hole while the cell loads) and is removed in the
// same update the cell activates.
//
// Data layers (ADR-0713, optional): a cell listing layers streams only while every one of them
// is enabled (as in Unreal, an actor in several layers needs all of them); a disabled layer
// unloads its cells at the next update and keeps their state. "enabled" is the initial state.
// Pinned cells (WorldStreamer::pin) stay loaded regardless of distance and memory pressure.
//
// Cell paths are relative to the project root. Cell identity is the uuid, stable across edits.
// Entities keep their uuids; the state of an unloaded cell (moved, destroyed or changed
// entities) is kept and restored on reload, and can be written into a save game.
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/scene/scene.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::world {

inline constexpr int kWorldFormatVersion = 1;
// The versioned gamut.world format and its migration chain (ADR-0100).
[[nodiscard]] const migration::Format& world_format();
inline constexpr std::string_view kWorldExtension = ".vworld";

struct CellDesc {
    Uuid id;
    std::string name;
    std::string scene; // project-relative path of the cell's gamut.scene file
    math::Aabb bounds; // world-space extent of the cell's content
    float load_radius{0.0f}; // 0 = the world's load_radius
    std::vector<std::string> layers; // data layers (ADR-0713); all must be enabled to stream
    std::string hlod;          // project-relative proxy gamut.scene (ADR-2452); empty = none
    float hlod_radius{0.0f};   // 0 = the world's hlod_radius
};

struct DataLayerDesc {
    std::string name;
    bool enabled{true}; // initial state
};

struct WorldDesc {
    std::string name{"World"};
    float load_radius{96.0f};   // cells within this distance of a source load
    float unload_margin{16.0f}; // and unload beyond load_radius + unload_margin (hysteresis)
    float hlod_radius{0.0f};    // proxies show within this distance (ADR-2452); 0 = 4 x load_radius
    std::vector<CellDesc> cells;
    std::vector<DataLayerDesc> layers;
};

// Validates format/version, unique non-nil cell ids, non-empty scene paths, valid bounds,
// non-negative radii, unique non-empty layer names and that cells name only declared layers.
[[nodiscard]] Result<WorldDesc> parse_world(const json::Value& doc);
[[nodiscard]] json::Value world_to_json(const WorldDesc& world);
[[nodiscard]] Result<WorldDesc> load_world_file(const fs::Path& path);
[[nodiscard]] Status save_world_file(const WorldDesc& world, const fs::Path& path);
// The union of every cell's bounds (invalid for a world without cells): what a navmesh tile grid
// must cover so cells streaming in and out never change it (ADR-2706).
[[nodiscard]] math::Aabb world_extent(const WorldDesc& world) noexcept;

// --- Components -------------------------------------------------------------------------------

// Loads cells around this entity (Unreal's streaming-source component; the player's camera is
// the fallback source when a scene has none). radius_scale multiplies every load radius.
struct StreamingSourceComponent {
    float radius_scale{1.0f};
    bool enabled{true};
    // Runtime (not saved): last world position, for the velocity gather_sources reports.
    math::Vec3 last{};
    bool seen{false};
};

// On an entity of the persistent scene: the world (`.vworld`, project-relative) the player streams.
struct WorldStreamingComponent {
    std::string world;
};

// Added (not serialized) to every entity a cell created; `cell` is the owning cell's id.
struct CellMember {
    Uuid cell;
};
// Added (not serialized) to every entity of a cell's HLOD proxy (ADR-2452). Proxy entities are
// not cell members: scripts see no cell for them and they are never part of a cell's state.
struct HlodProxy {
    Uuid cell;
};
// The HLOD radius that applies to `cell` in `world` (cell, else world, else 4 x load radius).
[[nodiscard]] float hlod_radius(const WorldDesc& world, const CellDesc& cell) noexcept;

void register_components();

// --- Streaming --------------------------------------------------------------------------------

struct StreamingSource {
    math::Vec3 position;
    float radius_scale{1.0f};
    math::Vec3 velocity{}; // m/s; cells ahead of a moving source are prefetched (ADR-0302)
};

// Enabled StreamingSourceComponent entities, else `fallback` when given. With `dt` > 0 each
// component source's velocity is estimated from its position at the previous call (zero on the
// first); the fallback source gets `fallback_velocity` when given.
[[nodiscard]] std::vector<StreamingSource> gather_sources(scene::Scene& scene, const math::Vec3* fallback = nullptr,
                                                          float dt = 0.0f, const math::Vec3* fallback_velocity = nullptr);

// How cells reach V.A.U.L.T.: `request` starts loading an asset uuid referenced by a cell (it is
// called for every uuid-shaped string in the cell's components, so it must ignore unknown ids),
// and `ready` reports whether it is resident, failed or unknown (anything that will never block).
struct Dependencies {
    std::function<void(const Uuid&)> request;
    std::function<bool(const Uuid&)> ready;
};

enum class CellState : std::uint8_t { Unloaded, Loading, Waiting, Active, Failed };
[[nodiscard]] std::string_view cell_state_name(CellState s) noexcept;

struct StreamerSettings {
    std::uint32_t max_loading{2};             // cell files read/parsed at once
    std::uint32_t activations_per_update{1};  // cells added to the scene per update()
    std::uint32_t max_wait_updates{600};      // a cell waits at most this long for its assets
    // Prefetch (ADR-0302): a moving source also wants the cells within its load radius of where
    // it will be in `prefetch_seconds` (the look-ahead is capped at twice its load radius).
    // Prefetched cells load after every cell a source wants now. 0 disables prefetch.
    float prefetch_seconds{2.0f};
    // Memory pressure (ADR-0302, set_pressure): at full pressure load radii shrink to this
    // fraction and prefetch stops; the cell a source stands in is always kept.
    float pressure_min_scale{0.5f};
    // Networked worlds (ADR-0714). Entities of a cell that carry one of these components (with
    // their descendants) are left out when the cell activates: a client passes
    // {"NetworkIdentity"} because the server streams those and replicates them.
    std::vector<std::string> skip_components;
    // Leave out cell entities whose uuid is already in the scene (with their descendants)
    // instead of failing the cell, e.g. an entity the network built before the cell loaded.
    bool skip_existing{false};
    // Show cells' HLOD proxies (ADR-2452). Headless servers turn this off.
    bool hlod{true};
};

struct StreamerStats {
    std::uint32_t active{0}, loading{0}, waiting{0}, failed{0};
    std::uint32_t active_entities{0};
    std::uint32_t prefetching{0}; // cells wanted only for a source's predicted position (last update)
    float pressure{0};            // the pressure the last update used
    std::uint64_t loads{0}, unloads{0}, cancelled{0}, dependency_timeouts{0};
    std::uint64_t pressure_unloads{0}; // cells unloaded while under memory pressure
    std::uint64_t skipped_entities{0}; // left out by skip_components / skip_existing (ADR-0714)
    std::uint64_t detached_entities{0}; // foreign children kept in the scene when a cell unloaded
    std::uint64_t updates{0};
    // HLOD proxies (ADR-2452): shown now, their entities, and how often proxies appeared and went.
    std::uint32_t hlod_proxies{0}, hlod_entities{0}, hlod_failed{0};
    std::uint64_t hlod_shows{0}, hlod_hides{0};
};

// A cell became active (its entities are in the scene) or stopped being active (unloaded,
// including by unload_all and memory pressure). `id` increases by one per event for the
// lifetime of the streamer; scripts receive them as on_cell_loaded / on_cell_unloaded.
struct CellEvent {
    std::uint64_t id{0};
    Uuid cell;
    bool loaded{false};
};
inline constexpr std::size_t kMaxCellEvents = 1024; // older events are dropped

class WorldStreamer {
public:
    // `root` resolves cell paths. `jobs` null = cells load synchronously inside update().
    WorldStreamer(WorldDesc world, fs::Path root, jobs::JobSystem* jobs = nullptr, Dependencies deps = {},
                  StreamerSettings settings = {});
    ~WorldStreamer();
    WorldStreamer(const WorldStreamer&) = delete;
    WorldStreamer& operator=(const WorldStreamer&) = delete;

    // Decides which cells each source wants, starts/cancels loads (nearest first), activates
    // parsed cells whose assets are ready and removes cells no source wants (keeping their state).
    void update(scene::Scene& scene, std::span<const StreamingSource> sources);
    // Unloading a cell destroys only the entities it created: other entities parented under
    // them (spawned by scripts or built by the network) are moved to the scene root first,
    // keeping their world transform, and are not part of the cell's saved state (ADR-0714).
    // Removes every active cell from the scene (their state is kept) and cancels loads.
    void unload_all(scene::Scene& scene);
    // Blocks until running cell reads finish (tests, shutdown).
    void wait_idle();
    // Memory pressure from the asset budget, 0 (none) to 1 (over budget); clamped. Under
    // pressure the streamer keeps fewer cells (see StreamerSettings::pressure_min_scale).
    void set_pressure(float pressure) noexcept;
    [[nodiscard]] float pressure() const noexcept { return pressure_; }

    [[nodiscard]] CellState state(const Uuid& cell) const;
    [[nodiscard]] const Error* error(const Uuid& cell) const;
    [[nodiscard]] const WorldDesc& world() const noexcept { return world_; }
    [[nodiscard]] StreamerStats stats() const;
    // The most recent cell events, oldest first (at most kMaxCellEvents).
    [[nodiscard]] const std::vector<CellEvent>& events() const noexcept { return events_; }
    // The cell whose uuid (canonical text) or name is `key`, or nullptr.
    [[nodiscard]] const CellDesc* find_cell(std::string_view key) const;
    // The first cell (world order) whose bounds contain `p` in X and Z, or nullptr.
    [[nodiscard]] const CellDesc* cell_at(const math::Vec3& p) const;
    // Entities the cell has in the scene right now (0 unless Active).
    [[nodiscard]] std::uint32_t cell_entities(const Uuid& cell) const;
    // Whether the cell's HLOD proxy is in the scene right now (ADR-2452).
    [[nodiscard]] bool hlod_shown(const Uuid& cell) const;

    // Data layers (ADR-0713). set_layer returns false for an undeclared layer; the change takes
    // effect at the next update(). layer_enabled is nullopt for an undeclared layer.
    bool set_layer(std::string_view layer, bool enabled);
    [[nodiscard]] std::optional<bool> layer_enabled(std::string_view layer) const;
    // True when every layer the cell lists is enabled (always for a cell with no layers).
    [[nodiscard]] bool layers_allow(const CellDesc& cell) const;
    // Pinned cells load (ahead of every distance-wanted cell) and stay loaded with no source near
    // them and under memory pressure, but not while one of their layers is disabled. Returns
    // false for an unknown cell. Takes effect at the next update().
    bool pin(const Uuid& cell, bool pinned = true);
    [[nodiscard]] bool pinned(const Uuid& cell) const;

    // Saved state of cells that have been unloaded at least once, plus the current state of
    // active cells (snapshots of their entities), layer states and pins. load_state() must run
    // before cells activate; layers and pins it reads apply at the next update().
    [[nodiscard]] json::Value save_state(const scene::Scene& scene) const;
    [[nodiscard]] Status load_state(const json::Value& state);

private:
    void push_event(const Uuid& cell, bool loaded);
    struct Job;
    struct Cell {
        const CellDesc* desc{nullptr};
        CellState state{CellState::Unloaded};
        std::shared_ptr<Job> job;     // Loading
        json::Value doc;              // Waiting: the parsed cell (file or saved state)
        std::vector<Uuid> deps;       // Waiting: asset uuids it references
        std::uint32_t waited{0};
        std::vector<Uuid> roots;      // Active: uuids of the cell's root entities
        std::uint32_t entities{0};
        std::optional<json::Value> saved; // state captured at the last unload
        bool pinned{false};
        Error error;
        // HLOD proxy (ADR-2452): its parsed scene (read on first need, dropped when out of range),
        // the assets it references, its root entities while shown, and its failure.
        std::optional<json::Value> hlod_doc;
        std::vector<Uuid> hlod_deps;
        std::vector<Uuid> hlod_roots;
        std::uint32_t hlod_entities{0};
        std::uint32_t hlod_waited{0};
        bool hlod_visible{false};
        bool hlod_failed{false};
    };
    void update_hlod(scene::Scene& scene, std::span<const StreamingSource> sources);
    void show_hlod(scene::Scene& scene, Cell& cell);
    void hide_hlod(scene::Scene& scene, Cell& cell);
    void start_load(Cell& cell);
    void collect(Cell& cell);
    void activate(scene::Scene& scene, Cell& cell);
    void filter_cell(const scene::Scene& scene, Cell& cell);
    void deactivate(scene::Scene& scene, Cell& cell);
    [[nodiscard]] json::Value snapshot(const scene::Scene& scene, const Cell& cell) const;

    WorldDesc world_;
    fs::Path root_;
    jobs::JobSystem* jobs_;
    Dependencies deps_;
    StreamerSettings settings_;
    std::unordered_map<Uuid, Cell, UuidHash> cells_;
    std::vector<Cell*> order_; // cells_ in the world's cell order; updates walk this
    jobs::Counter counter_;
    StreamerStats totals_;
    float pressure_{0};
    std::vector<CellEvent> events_;
    std::uint64_t next_event_{1};
    std::map<std::string, bool, std::less<>> layers_;
};

// Makes `streamer` the world scripts see in `scene` (world.* in Luau); nullptr unbinds. The
// streamer must outlive the binding. Players bind the streamer they run.
void bind(scene::Scene& scene, WorldStreamer* streamer);
[[nodiscard]] WorldStreamer* streamer_of(scene::Scene& scene);

// Streaming pressure for an asset budget (ADR-0302): 0 below 85 % of `budget_bytes`, rising to 1
// at the budget, and 1 when the cache reports it could not get under it. No budget = 0.
[[nodiscard]] float residency_pressure(std::size_t resident_bytes, std::size_t budget_bytes, bool over_budget) noexcept;

// Reads and parses a cell document and lists the uuid-shaped strings in its components that are
// not entities of the cell itself (candidate asset references).
[[nodiscard]] Result<json::Value> read_cell(const fs::Path& path);
[[nodiscard]] std::vector<Uuid> referenced_uuids(const json::Value& cell_doc);

// --- Authoring --------------------------------------------------------------------------------

struct PartitionSettings {
    float cell_size{64.0f}; // XZ grid
    std::string directory;  // project-relative folder for cell files, e.g. "worlds/island"
    std::string name{"World"};
    float load_radius{0.0f}; // 0 = 1.5 x cell_size
};

struct Partition {
    WorldDesc world;
    std::vector<std::pair<std::string, json::Value>> cells; // (project-relative path, gamut.scene doc)
    json::Value persistent;                                 // the scene with the cell content removed
    std::size_t moved_entities{0};
};

// Splits `scene`'s root subtrees into XZ grid cells by the root's world position. Subtrees that
// hold a camera, streaming source, world-streaming marker, environment, directional light,
// audio listener, script, terrain, tilemap, UI canvas, character controller or network
// identity stay persistent, as do subtrees whose root is scaled wider than a cell (ground
// planes). The persistent scene gains a WorldStreaming entity pointing at `world_path`.
[[nodiscard]] Result<Partition> partition_scene(const scene::Scene& scene, const PartitionSettings& settings,
                                                const std::string& world_path);

} // namespace gamut::world
