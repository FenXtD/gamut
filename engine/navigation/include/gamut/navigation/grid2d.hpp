// SPDX-License-Identifier: Apache-2.0
// 2D navigation (ADR-0440): a walkability grid over the XY plane built from the scene's static 2D
// colliders (Collider2D without a RigidBody2D or with a Static one, and the StaticShapes2D that
// tilemaps generate), A* with 8-way moves that never cut a blocked corner, and paths shortened by
// line of sight. NavAgent2D entities walk them: CharacterController2D agents through
// move_character (top-down characters walk X and Y), agents with a 2D body through their
// velocity, others by moving their Transform.
//
// This is top-down navigation (enemies chasing in a dungeon or an arena). Side-view platformer
// movement (jumps, gravity) is not planned.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/navigation/avoidance2d.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace gamut::navigation {

// Grid settings for the scene's 2D navigation (the first entity with it; defaults otherwise).
struct NavGrid2DComponent {
    float cell_size{0.25f};       // world units per cell (keep at or below agent_radius)
    float agent_radius{0.3f};     // clearance kept from obstacles
    bool diagonal{true};          // 8-way moves (never through a blocked corner)
    std::uint32_t layer_mask{0xFFFFu}; // collider layers (bit per layer) that block
    // Area covered: empty (max <= min) = the obstacles' bounds grown by `margin`.
    math::Vec2 bounds_min{0, 0};
    math::Vec2 bounds_max{0, 0};
    float margin{4.0f};
    bool auto_rebuild{true};      // rebuild when static 2D colliders change
    // Agent avoidance (ADR-0495): seconds ahead other agents are avoided, and how far away they
    // are considered (centre to centre).
    float avoidance_horizon{1.0f};
    float avoidance_neighbor_distance{3.0f};
    friend bool operator==(const NavGrid2DComponent&, const NavGrid2DComponent&) = default;
};

// An entity that walks the 2D grid. Give it a destination with `entity:set_destination` (x, y).
struct NavAgent2DComponent {
    float speed{3.0f};             // units per second
    float stopping_distance{0.05f};
    bool rotate{false};            // turn the entity's Z rotation toward the movement direction
    float repath_interval{0.5f};   // seconds between re-plans while moving (0 = only on changes)
    // Steer around other NavAgent2D entities (ADR-0495). Walking agents share the effort; agents
    // that never got a destination and agents with avoidance off are walked around.
    bool avoidance{true};
    float radius{0.3f};            // body radius for agent avoidance (units)
    // After arriving, step aside for walking agents instead of standing as a fixed obstacle (the
    // agent keeps `reached` and does not walk back). Off = arrived agents stay put.
    bool yield_when_arrived{true};
    friend bool operator==(const NavAgent2DComponent&, const NavAgent2DComponent&) = default;
};

// A box on the 2D grid with a travel cost (ADR-1230): agents take a longer way round when walking
// through it would cost more (mud, water, a lawn to keep off), or never enter it when not walkable.
// The box is in the entity's space (rotation and scale apply). Where boxes overlap the higher cost
// wins; an unwalkable box wins over any cost.
struct NavArea2DComponent {
    math::Vec2 size{4, 4};
    math::Vec2 offset{0, 0};
    float cost{3.0f};              // per unit of distance, relative to plain ground (1)
    bool walkable{true};
    bool enabled{true};
    friend bool operator==(const NavArea2DComponent&, const NavArea2DComponent&) = default;
};

// World-space cost region for Grid2D::build: cells whose centre is inside the polygon.
struct Area2D {
    std::vector<math::Vec2> loop;
    float cost{1.0f};
    bool walkable{true};
};

// World-space obstacle: `filled` loops block their inside (even-odd over all loops, so holes
// work); unfilled ones are walls (open chains, arena loops that collide on their inside).
struct Obstacle2D {
    std::vector<std::vector<math::Vec2>> loops;
    bool filled{true};
    bool closed{true};             // unfilled only: false = open polyline
};

struct Grid2DSettings {
    float cell_size{0.25f};
    float agent_radius{0.3f};
    bool diagonal{true};
    math::Vec2 bounds_min{0, 0}, bounds_max{0, 0}; // empty = obstacle bounds + margin
    float margin{4.0f};
    std::uint32_t max_cells{4u << 20};
};

class Grid2D {
public:
    // Fails (LimitExceeded) when the area needs more than max_cells cells.
    [[nodiscard]] static Result<Grid2D> build(const std::vector<Obstacle2D>& obstacles, const Grid2DSettings& settings,
                                              const std::vector<Area2D>& areas = {});

    [[nodiscard]] int width() const noexcept { return w_; }
    [[nodiscard]] int height() const noexcept { return h_; }
    [[nodiscard]] float cell_size() const noexcept { return cell_; }
    [[nodiscard]] math::Vec2 origin() const noexcept { return origin_; }
    [[nodiscard]] std::uint32_t blocked_cells() const noexcept { return blocked_count_; }
    // Outside the grid counts as free (the grid covers every obstacle plus a margin).
    [[nodiscard]] bool blocked(int x, int y) const noexcept;
    [[nodiscard]] bool blocked_at(math::Vec2 p) const noexcept;
    // Travel cost of the cell under p (1 = plain ground, also outside the grid; ADR-1230).
    [[nodiscard]] float cost_at(math::Vec2 p) const noexcept;
    [[nodiscard]] bool has_costs() const noexcept { return !cost_.empty(); }
    // Straight walk from a to b stays clear of obstacles (sampled at a third of a cell).
    [[nodiscard]] bool line_of_sight(math::Vec2 a, math::Vec2 b) const noexcept;
    // Closest free point within `max_distance` (the centre of the nearest free cell).
    [[nodiscard]] std::optional<math::Vec2> nearest_free(math::Vec2 p, float max_distance) const;
    // Path with `from` first and the destination last (corner points only). False when `from` has
    // no free cell nearby. `partial`: the destination is unreachable, the path ends at the closest
    // reachable point.
    bool find_path(math::Vec2 from, math::Vec2 to, std::vector<math::Vec2>& out, bool* partial = nullptr) const;

private:
    [[nodiscard]] math::Vec2 centre(int x, int y) const noexcept;
    [[nodiscard]] float cell_cost(int i) const noexcept { return cost_.empty() ? 1.0f : cost_[static_cast<std::size_t>(i)]; }
    // Highest cell cost sampled along a to b (1 without costs).
    [[nodiscard]] float max_cost_along(math::Vec2 a, math::Vec2 b) const noexcept;
    // Range-safe cell lookups and segment sampling for huge or non-finite positions (ADR-1320).
    [[nodiscard]] int axis_cell(float offset, int n) const noexcept;
    [[nodiscard]] bool clip_to_grid(math::Vec2 a, math::Vec2 d, float& t0, float& t1) const noexcept;
    [[nodiscard]] int sample_steps(float length) const noexcept;
    int w_{0}, h_{0};
    float cell_{0.25f};
    bool diagonal_{true};
    math::Vec2 origin_;
    std::vector<std::uint8_t> blocked_;
    std::uint32_t blocked_count_{0};
    std::vector<float> cost_; // per cell, empty when every cell costs 1
};

struct Nav2DStats {
    bool valid{false};
    int width{0}, height{0};
    std::uint32_t blocked_cells{0};
    std::uint32_t obstacles{0};
    std::uint32_t areas{0};        // enabled NavArea2D boxes in the grid (ADR-1230)
    std::uint32_t builds{0};
    double build_ms{0};
    std::uint32_t agents{0}, moving{0};
    std::uint32_t avoidance_pairs{0};      // neighbour half-planes built last update (ADR-0495)
    std::uint32_t avoidance_infeasible{0}; // agents too crowded to satisfy every neighbour
};

struct Agent2DState {
    bool active{false};
    bool has_destination{false};
    bool reached{false};
    bool partial{false};
    math::Vec2 destination;
    math::Vec2 velocity;
    float remaining_distance{0}; // along the current path
    math::Vec2 preferred_velocity; // along the path, before agent avoidance
};

// The scene's 2D navigation; owned by NavigationSystem (NavigationSystem::nav2d()).
class Navigator2D {
public:
    Navigator2D();
    ~Navigator2D();
    Navigator2D(const Navigator2D&) = delete;
    Navigator2D& operator=(const Navigator2D&) = delete;

    // The static 2D obstacles of a scene in world space (exposed for tests and debug views).
    [[nodiscard]] static std::vector<Obstacle2D> gather(scene::Scene& scene, std::uint32_t layer_mask);
    // The enabled NavArea2D boxes in world space (cost-1 walkable boxes are skipped).
    [[nodiscard]] static std::vector<Area2D> gather_areas(scene::Scene& scene);

    [[nodiscard]] Status build(scene::Scene& scene);
    // Builds when there is no grid yet, or (auto_rebuild) static 2D geometry changed.
    [[nodiscard]] Status ensure_built(scene::Scene& scene);
    [[nodiscard]] bool valid() const noexcept { return grid_ != nullptr; }
    [[nodiscard]] const Grid2D* grid() const noexcept { return grid_.get(); }

    bool find_path(math::Vec2 from, math::Vec2 to, std::vector<math::Vec2>& out, bool* partial = nullptr) const;

    bool set_destination(scene::Scene& scene, scene::Entity agent, math::Vec2 destination);
    void stop(scene::Scene& scene, scene::Entity agent);
    [[nodiscard]] Agent2DState agent_state(scene::Entity agent) const;
    [[nodiscard]] bool is_agent(scene::Scene& scene, scene::Entity e) const;

    // Rebuilds when needed (scenes with NavAgent2D entities only) and moves the agents.
    void update(scene::Scene& scene, float dt);
    [[nodiscard]] const Nav2DStats& stats() const noexcept { return stats_; }

private:
    struct Agent {
        Agent2DState state;
        std::vector<math::Vec2> path;
        std::size_t next{1};
        float since_plan{0};
        std::uint32_t planned_build{0};
        bool yielding{false}; // an arrived agent stepped aside last update
    };
    [[nodiscard]] std::uint64_t signature(scene::Scene& scene, const NavGrid2DComponent& settings) const;
    bool plan(scene::Scene& scene, scene::Entity e, Agent& a);
    std::unique_ptr<Grid2D> grid_;
    std::uint64_t built_signature_{0};
    float check_timer_{0};
    std::unordered_map<scene::Entity, Agent, ecs::EntityHash> agents_;
    Nav2DStats stats_;
    // Per-update scratch for agent avoidance.
    std::vector<scene::Entity> order_;
    std::vector<Avoidance2DAgent> crowd_;
    std::vector<math::Vec2> avoided_;
    std::vector<std::uint8_t> drive_;
};

} // namespace gamut::navigation
