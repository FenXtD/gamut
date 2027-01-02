// SPDX-License-Identifier: Apache-2.0
// Navigation: navmesh generation from a scene's static colliders (Recast), path queries
// (Detour) and agents that steer along paths with local avoidance (DetourCrowd).
//
// A scene opts in by having NavAgent entities or by calling the query API; the navmesh is built
// on demand from every static, non-trigger 3D Collider (no RigidBody, or a Static one) and every
// static height field (terrain collision, physics::StaticHeightfieldComponent), and
// rebuilt when those colliders change. An optional NavMeshSurface component (any entity, the
// first one found) sets the agent dimensions the mesh is built for. Agents with a
// CharacterController are driven through PhysicsWorld::move_character (the controller handles
// gravity, steps and collisions); other agents are placed on the navmesh surface directly.
#pragma once

#include <string>
#include <string_view>
#include "gamut/core/result.hpp"
#include "gamut/navigation/grid2d.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace gamut::navigation {

using scene::Entity;

// Build settings for the scene's navmesh (Recast parameters in metres/degrees).
struct NavMeshSurfaceComponent {
    float agent_radius{0.4f};   // clearance kept from walls and obstacles
    float agent_height{1.8f};   // minimum free height
    float max_climb{0.4f};      // highest ledge/step walked up or down
    float max_slope{45.0f};     // degrees
    float cell_size{0.15f};     // horizontal voxel size (smaller = more accurate, slower build)
    float cell_height{0.1f};    // vertical voxel size
    std::uint32_t layer_mask{0xFFFFu}; // collider layers (bit per layer) that contribute geometry
    bool auto_rebuild{true};    // rebuild when static colliders change
    // Metres per tile; 0 = automatic: one tile for small levels, 256-voxel tiles once the level
    // exceeds a million voxel columns. Tiled meshes keep full voxel detail at any size, cook
    // tiles on several threads and, after a change, rebuild only the tiles it touches.
    float tile_size{0.0f};
    // Agent type this navmesh is built for (ADR-2699). Empty = the default navmesh. A scene may
    // have one surface per type (the first one of each type counts); agents whose
    // NavAgentComponent::agent_type names it walk that navmesh, with its own clearance and crowd.
    std::string agent_type;
    friend bool operator==(const NavMeshSurfaceComponent&, const NavMeshSurfaceComponent&) = default;
};

// An entity that walks the navmesh. Give it a destination from Luau (`entity:set_destination`)
// or C++ (NavigationSystem::set_destination).
struct NavAgentComponent {
    float speed{3.5f};             // m/s
    float acceleration{12.0f};     // m/s^2
    float radius{0.4f};            // avoidance radius
    float height{1.8f};
    float stopping_distance{0.2f}; // arrival tolerance (m)
    float base_offset{0.0f};       // entity origin above the navmesh (agents without a CharacterController)
    bool avoidance{true};          // steer around other agents
    bool rotate{true};             // turn to face the movement direction (yaw)
    float turn_speed{540.0f};      // degrees per second
    // How much NavArea costs (ADR-1229) matter to this agent (ADR-1231): an area of cost c costs
    // 1 + (c - 1) * scale for it. 0 = walks straight through mud, 1 = as authored, 2 = twice as
    // picky. Unwalkable areas stay closed for every agent. Up to 16 distinct scales per scene.
    float area_cost_scale{1.0f};
    // Navmesh to walk (ADR-2699): the NavMeshSurface with this agent_type. Empty, or a type no
    // surface names, = the default navmesh. Agents only avoid agents of their own type.
    std::string agent_type;
    friend bool operator==(const NavAgentComponent&, const NavAgentComponent&) = default;
};

// A jump, drop, ladder or gap the navmesh cannot walk (ADR-0417): agents path through it and
// cross from `start` to `end` (local to the entity) in a straight line, like Unity's NavMesh Link
// and Unreal's Nav Link Proxy. Both ends must be within `radius` of the navmesh.
struct NavLinkComponent {
    math::Vec3 start{0, 0, 0};
    math::Vec3 end{0, 0, 2};
    float radius{0.5f};          // how far from each end the navmesh may be
    bool bidirectional{true};    // false: only from start to end (a drop)
    bool enabled{true};
    // ADR-1236: crossing costs `cost` times its length, like Unity's NavMesh Link cost modifier and
    // a Recast area cost on an off-mesh connection, so agents take a longer walk instead of a
    // jump or a ladder when that is cheaper. Shares NavArea's area ids and agents' area_cost_scale.
    float cost{1.0f};
    // ADR-1240: how the crossing looks. The agent rises `arc_height` above the straight line at
    // the middle (a jump), takes `duration` seconds (0 = its length at twice the agent's speed,
    // Detour's own timing), and reports `tag` (e.g. "jump", "ladder") in AgentState::link_tag so
    // animation can play the right clip, like Unity's OffMeshLinkData and Unreal's smart links.
    float arc_height{0.0f};
    float duration{0.0f};
    std::string tag;
    // ADR-1457: how many agents may cross at once (both directions together), like a ladder one
    // climber wide. 0 = no limit. Agents that reach a full link wait at its start in arrival order,
    // standing in the crowd so others steer around them, and report AgentState::link_waiting.
    std::uint32_t capacity{0};
    friend bool operator==(const NavLinkComponent&, const NavLinkComponent&) = default;
};

// A box volume that changes the navmesh under it (ADR-1229), like Unity's NavMesh Modifier
// Volume with an area cost and Unreal's Nav Modifier Volume: walking through it costs `cost`
// times the distance, so agents take a longer way around mud, water or a road's verge when it is
// cheaper; with `walkable` off the navmesh inside it is cut out. The box is `size` (local to the
// entity, centred on `offset`); turned boxes use the outline of their footprint seen from above.
// Where volumes overlap the higher cost wins, and an unwalkable volume wins over every cost.
struct NavAreaComponent {
    math::Vec3 size{4, 2, 4};
    math::Vec3 offset{0, 0, 0};
    float cost{3.0f};        // travel cost multiplier, at least 1
    bool walkable{true};     // false: no navmesh inside the volume
    bool enabled{true};
    friend bool operator==(const NavAreaComponent&, const NavAreaComponent&) = default;
};

// A moving obstacle that carves a hole in the navmesh (ADR-2604), like Unity's NavMesh Obstacle
// with Carve and Recast's TileCache obstacles: a box (`size`, local to the entity, centred on
// `offset`; turned boxes use the outline of their footprint seen from above) whose footprint,
// grown by the agent radius, is cut out of the navmesh. It is not rasterised like a collider:
// each tile it touches keeps its voxelised, eroded heightfield, so when the obstacle moves only
// the later stages (areas, regions, contours, polygons) run again for those tiles. Use it for
// doors, crates and vehicles that agents must path around; colliders (static or kinematic) remain
// the walkable geometry. A scene with obstacles always builds a tiled navmesh.
struct NavObstacleComponent {
    math::Vec3 size{1, 2, 1};
    math::Vec3 offset{0, 0, 0};
    bool enabled{true};
    friend bool operator==(const NavObstacleComponent&, const NavObstacleComponent&) = default;
};

struct NavStats {
    bool valid{false};               // a navmesh exists
    std::uint32_t source_triangles{0};
    std::uint32_t polygons{0};
    std::uint32_t vertices{0};
    std::uint32_t builds{0};         // total builds since creation
    std::uint32_t tiles{0};          // tiles in the live navmesh (1 for a single-tile mesh)
    std::uint32_t tiles_rebuilt{0};  // tiles cooked by the last build
    std::uint32_t links{0};          // enabled NavLink connections in the last build
    std::uint32_t areas{0};          // enabled NavArea volumes in the last build (ADR-1229)
    std::uint32_t obstacles{0};      // enabled NavObstacle boxes in the last build (ADR-2604)
    std::uint32_t tiles_carved{0};   // of tiles_rebuilt, those cooked from a cached heightfield
    std::uint32_t cached_tiles{0};   // tile heightfields kept for carving
    std::uint64_t cache_bytes{0};    // their memory
    std::uint32_t tiles_reused{0};   // of tiles_rebuilt, those copied from the tile cache (ADR-2706)
    std::uint32_t tile_cache_entries{0};
    std::uint64_t tile_cache_bytes{0};
    double build_ms{0};
    bool building{false};            // a background build is in flight (ensure_built_async)
    std::uint32_t agents{0};
    std::uint32_t moving{0};
};

struct AgentState {
    bool active{false};           // registered on the navmesh
    bool has_destination{false};
    bool reached{false};          // arrived within stopping_distance (cleared by a new destination)
    bool partial{false};          // the destination is unreachable; heading to the closest point
    math::Vec3 destination;
    math::Vec3 velocity;
    float remaining_distance{0};  // straight-line distance to the destination
    bool on_link{false};          // crossing a NavLink right now
    // While on_link (ADR-1240): the link entity, its tag, and how far across (0 to 1).
    Entity link;
    std::string link_tag;
    float link_progress{0};
    // ADR-1457: waiting at the start of `link` because it is at capacity (on_link stays false).
    bool link_waiting{false};
};

struct RaycastResult {
    bool hit{false};        // the ray left the navmesh (hit a wall/edge) before reaching `to`
    math::Vec3 point;       // where it stopped
    math::Vec3 normal;      // wall normal at the hit (xz)
};

struct DebugLine {
    math::Vec3 a, b;
    math::Color color;
};

struct NavigationSettings {
    std::uint32_t max_agents{256};
    float rebuild_check_interval{0.25f}; // seconds between change checks when auto_rebuild is on
    // ensure_built_async cooks navmeshes with at least this many voxel columns on a worker thread
    // (a square kilometre of terrain takes seconds); smaller ones build immediately.
    double async_min_cells{2.0e6};
    std::uint32_t build_threads{0};  // tiled builds: 0 = hardware threads (at most 8)
    // Memory for the heightfields of tiles under NavObstacles (ADR-2604); tiles over the budget
    // are rasterised again when an obstacle on them moves.
    std::uint64_t carve_cache_bytes{256ull << 20};
    // Memory for cooked Detour tiles kept for reuse (ADR-2706): a tile whose content hash (its
    // geometry, areas, obstacles, links and settings) matches one cooked before is copied from
    // here instead of cooked again, so streamed cells that come back, and edits that are undone,
    // cost no Recast work. Least recently used tiles go first; 0 turns the cache off.
    std::uint64_t tile_cache_bytes{64ull << 20};
};

class NavigationSystem {
public:
    explicit NavigationSystem(NavigationSettings settings = {});
    ~NavigationSystem();
    NavigationSystem(const NavigationSystem&) = delete;
    NavigationSystem& operator=(const NavigationSystem&) = delete;

    // Builds (or rebuilds) the navmesh from the scene's static colliders. Agents are re-added.
    [[nodiscard]] Status build(scene::Scene& scene);
    // Builds when there is no navmesh yet or static geometry changed since the last build.
    [[nodiscard]] Status ensure_built(scene::Scene& scene);
    // Like ensure_built, but large navmeshes are cooked on a worker thread: the call returns at once
    // and a later call (or update()) installs the result. Until then the previous navmesh, if any,
    // keeps answering queries (valid() is false on the first build). Used by the per-frame update
    // and the script API so a big level does not stall the frame or a script's time budget.
    [[nodiscard]] Status ensure_built_async(scene::Scene& scene);
    [[nodiscard]] bool building() const noexcept;
    [[nodiscard]] bool valid() const noexcept;

    // Straight path (corner points, start and end included). False when either end is off the
    // navmesh; `partial` is set when the end is unreachable and the path leads to the closest point.
    // The path is the cheapest one, counting NavArea costs (ADR-1229).
    // `area_cost_scale` weighs NavArea costs as for an agent with that scale (ADR-1231).
    bool find_path(math::Vec3 from, math::Vec3 to, std::vector<math::Vec3>& out, bool* partial = nullptr,
                   float area_cost_scale = 1.0f) const;
    // Travel cost of the navmesh at `point` (the nearest polygon within `extent`): 1 for plain
    // ground, a NavArea's cost inside one, nothing off the navmesh.
    [[nodiscard]] std::optional<float> area_cost_at(math::Vec3 point, math::Vec3 extent = {0.5f, 2, 0.5f}) const;
    // Closest navmesh point within `extent` (half size of the search box).
    [[nodiscard]] std::optional<math::Vec3> nearest(math::Vec3 point, math::Vec3 extent = {2, 4, 2}) const;
    [[nodiscard]] RaycastResult raycast(math::Vec3 from, math::Vec3 to) const;
    // Uniformly random navmesh point (deterministic for a given seed).
    [[nodiscard]] std::optional<math::Vec3> random_point(std::uint32_t seed) const;

    // Agents (entities with NavAgentComponent).
    bool set_destination(scene::Scene& scene, Entity agent, math::Vec3 destination);
    void stop(scene::Scene& scene, Entity agent);
    [[nodiscard]] AgentState agent_state(Entity agent) const;

    // Streaming worlds (ADR-2706): a fixed XZ extent (usually the union of a .vworld's cell bounds)
    // that the tile grid covers whatever is loaded, so cells streaming in and out re-cook only the
    // tiles they touch instead of changing the grid and rebuilding everything. Setting an extent
    // makes the navmesh tiled; geometry outside it still grows the grid. Applies to every agent
    // type and takes effect at the next build or change check. nullopt = fit the loaded geometry.
    void set_streaming_extent(const std::optional<math::Aabb>& extent);
    [[nodiscard]] const std::optional<math::Aabb>& streaming_extent() const noexcept;

    // Agent types (ADR-2699). This system owns the default navmesh (surface with an empty
    // agent_type) and one child system per other agent type named by a NavMeshSurface in the
    // scene, created, built and updated along with it (build, ensure_built, ensure_built_async,
    // update). Agent calls above are routed to the agent's system; queries on this object answer
    // for the default navmesh: use for_agent_type / for_agent to ask another type's navmesh.
    [[nodiscard]] std::string_view agent_type() const noexcept;
    // Types with their own navmesh, sorted (the default one not included).
    [[nodiscard]] std::vector<std::string> agent_types() const;
    // The system for `type`; this one for "" or a type no surface names.
    [[nodiscard]] NavigationSystem& for_agent_type(std::string_view type) noexcept;
    [[nodiscard]] const NavigationSystem& for_agent_type(std::string_view type) const noexcept;
    // The system an agent walks with (this one for non-agents).
    [[nodiscard]] NavigationSystem& for_agent(scene::Scene& scene, Entity agent) noexcept;

    // Syncs agents with the scene, steers them and moves their entities.
    void update(scene::Scene& scene, float dt);

    // Navmesh polygon outlines (and agent paths) for debug overlays.
    void debug_lines(std::vector<DebugLine>& out, bool include_paths = true) const;
    [[nodiscard]] const NavStats& stats() const noexcept { return stats_; }

    // 2D (top-down) grid navigation for NavAgent2D entities, updated by update() (ADR-0440).
    [[nodiscard]] Navigator2D& nav2d() noexcept { return nav2d_; }
    [[nodiscard]] const Navigator2D& nav2d() const noexcept { return nav2d_; }

private:
    Navigator2D nav2d_;
    struct Impl;
    struct BuildJob;
    struct Cooked;
    BuildJob gather(scene::Scene& scene);
    static std::shared_ptr<Cooked> cook(BuildJob job);
    static std::shared_ptr<Cooked> cook_tiles(BuildJob job, std::shared_ptr<Cooked> out);
    Status install(scene::Scene& scene, std::shared_ptr<Cooked> cooked);
    Status install_tiles(scene::Scene& scene, std::shared_ptr<Cooked> cooked);
    Status finish_install(scene::Scene& scene, const Cooked& cooked);
    void cross_links(scene::Scene& scene, float dt); // ADR-1240
    void sync_agent_types(scene::Scene& scene);       // ADR-2699
    Status build_self(scene::Scene& scene);           // this agent type only
    Status ensure_built_self(scene::Scene& scene);
    Status ensure_built_async_self(scene::Scene& scene);
    [[nodiscard]] bool owns(const NavAgentComponent& agent) const noexcept;
    std::unique_ptr<Impl> impl_;
    NavStats stats_;
};

// Registers "NavMeshSurface", "NavAgent", "NavLink", "NavArea", "NavGrid2D" and "NavAgent2D"
// (inspector category "Navigation"). Idempotent.
void register_components();
// Installs "navigation.update" (Phase::Update, after scripts so destinations set this frame apply).
void add_navigation_systems(gameplay::Simulation& sim, NavigationSystem& nav);
// The navigation system driving `scene` (set by the installed systems), for scripts.
[[nodiscard]] NavigationSystem* navigation_of(scene::Scene& scene);
void bind(scene::Scene& scene, NavigationSystem* nav);

} // namespace gamut::navigation
