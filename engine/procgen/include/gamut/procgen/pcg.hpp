// SPDX-License-Identifier: Apache-2.0
// Spawning procedural graph points into a scene (ADR-2501).
//
// gamut::graph evaluates a `.vpcg` graph into points (gamut/graph/procedural_graph.hpp); this
// turns them into entities. Each point becomes one transient child of `parent` (so it is not
// saved with the scene and is rebuilt instead): its Transform takes the point's position (in the
// parent's space), its yaw about its up direction and its scale, and what it shows depends on the
// point's asset:
// - "cube", "sphere", "plane", "cylinder" (or no asset, with `default_primitive`): a MeshRenderer
//   drawing that built-in primitive;
// - a `.vprefab` path: an instance of that prefab, through `resolve` and `prefabs`;
// - any other path (a model or mesh): a MeshRenderer with that mesh asset, through `resolve`.
// Assets that do not resolve are counted and skipped, never spawned as empty entities.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gamut::procgen {

// Put on every object spawned for a point (ADR-2690): which point it is and the values the graph
// gave it, so scripts and gameplay can vary spawned objects by them (procgen.point in Luau). It is
// transient with its object, so never saved.
struct ProceduralPointComponent {
    std::uint32_t index{0}; // the point's place in ProceduralResult::points
    std::uint32_t seed{0};  // ProceduralPoint::seed, stable across rebuilds
    float density{1.0f};
    // The graph's attribute names (shared by every point of one spawn) and this point's values.
    std::shared_ptr<const std::vector<std::string>> names;
    std::array<float, graph::kMaxPointAttributes> attributes{};
    // The attribute's value, or nothing when the graph has no attribute of that name.
    [[nodiscard]] std::optional<float> attribute(std::string_view name) const noexcept;
    // Runtime, for reusing the object in a later spawn (ADR-2693): what it shows (asset,
    // default primitive and PcgSpawnOptions::generation) and its transform before the point's.
    std::uint64_t source{0};
    math::Quat base_rotation{};
    math::Vec3 base_scale{1, 1, 1};
};

struct PcgSpawnOptions {
    // Project-relative asset path -> asset UUID (nil when unknown). Needed for meshes and prefabs.
    std::function<Uuid(std::string_view path)> resolve;
    // Loads a prefab by asset UUID (the same loader scenes use). Needed for prefabs.
    scene::PrefabLoader prefabs;
    // What points without an asset show ("" = they are skipped).
    std::string default_primitive{"cube"};
    std::string name{"Point"}; // entity name prefix: "Point 12"
    bool point_data{true};     // add a ProceduralPointComponent to each spawned object (ADR-2690)
    // Reuse the parent's earlier spawned objects (ADR-2693): an object whose point is still there
    // (same seed, asset and generation) is moved instead of destroyed and spawned again, the rest
    // are destroyed. Needs point_data. Other transient children are left alone.
    bool reuse{false};
    std::uint64_t generation{0}; // bump to stop reusing objects (e.g. after assets change)
    // A number per Set Asset path that changes when that asset's file does (ADR-2702): objects
    // spawned from an older revision are spawned again rather than kept, so an edited prefab
    // shows its new version. Empty: every asset counts as unchanged.
    std::function<std::uint64_t(std::string_view asset)> asset_revision;
};

struct PcgSpawnStats {
    std::uint32_t spawned{0};
    std::uint32_t unresolved{0}; // points whose asset did not resolve or load
    std::uint32_t reused{0};     // of `spawned`, objects kept from an earlier spawn (ADR-2693)
    std::uint32_t removed{0};    // earlier objects destroyed because their point is gone
};

// Spawns one transient child of `parent` per point (see the header comment).
[[nodiscard]] PcgSpawnStats spawn_procedural_points(scene::Scene& scene, scene::Entity parent,
                                                    const graph::ProceduralResult& result, const PcgSpawnOptions& options = {});

// The rotation that turns +Y to `up` and then turns `yaw` radians about it.
[[nodiscard]] math::Quat procedural_point_rotation(math::Vec3 up, float yaw) noexcept;

// ---- scene integration ----------------------------------------------------------------------
//
// Put on an entity to regenerate a procedural graph's points under it whenever a scene loads or
// the component changes. The points are evaluated in world space (so Project lands on the
// scene's terrain wherever the entity is) and spawned as transient children, moved into the
// entity's space, so they are never saved: the scene keeps only the graph path and the settings.
// The entity should not be rotated or scaled if the points are meant to sit on the surface.
struct ProceduralGraphComponent {
    std::string graph;                   // project-relative .vpcg path
    std::uint32_t seed{0};               // mixed into every seed node (0 = the graph's own seeds)
    std::string default_primitive{"cube"}; // what points without an asset show ("" = skipped)
    bool project{true};                  // give the graph the scene's surface (the terrain)
    bool enabled{true};                  // off: no points
    std::uint64_t built{0};              // runtime: what the current points were made from
};

struct ProceduralGraphStats {
    std::uint32_t graphs{0};     // components in the scene (last update)
    std::uint32_t built{0};      // components rebuilt (last update)
    std::uint32_t points{0};     // points spawned (last update)
    std::uint32_t failed{0};     // components whose graph did not load or evaluate (last update)
    std::uint32_t unresolved{0}; // points whose asset did not resolve (last update)
    std::uint32_t pending{0};    // stale components left for a later update (budget or settling, ADR-2687)
    std::uint32_t reused{0};     // of `points`, objects moved rather than spawned again (ADR-2693)
};

// Project-relative path -> file text (e.g. procedural_graph_directory_loader).
using ProceduralGraphTextLoader = std::function<Result<std::string>(std::string_view path)>;
[[nodiscard]] ProceduralGraphTextLoader procedural_graph_directory_loader(std::filesystem::path assets_root);

// Splines for procedural graphs (ADR-2505): `name` is an entity with a SplineComponent, flattened
// to world space with gameplay::build_spline_path. The lookup holds a reference to `scene`.
[[nodiscard]] graph::SplineLookup scene_spline_lookup(scene::Scene& scene);
// Changes when any spline in the scene (its name, points, type or world transform) does; graphs
// with spline nodes rebuild when it changes.
[[nodiscard]] std::uint64_t scene_spline_revision(scene::Scene& scene);
// The same over the splines called one of `names` only (graph::procedural_graph_spline_names):
// a graph that reads the spline "Road" ignores edits to "River" (ADR-2680). Every spline with a
// matching name counts, not only the one a lookup finds first.
[[nodiscard]] std::uint64_t scene_spline_revision(scene::Scene& scene, std::span<const std::string> names);

// Local-space triangles of an entity's MeshRenderer (e.g. runtime::static_mesh_data); false when
// it has none. Supplied by the caller because procgen does not load mesh assets itself.
using MeshDataSource = std::function<bool(scene::Scene& scene, scene::Entity entity, graph::ProceduralMesh& local)>;
// Meshes for procedural graphs (ADR-2519): `name` is a non-transient entity with a MeshRenderer,
// its geometry from `source`, moved to world space. The lookup holds a reference to `scene`.
[[nodiscard]] graph::MeshLookup scene_mesh_lookup(scene::Scene& scene, MeshDataSource source);
// Changes when any non-transient MeshRenderer (its name, mesh, primitive or world transform)
// does; graphs with Mesh Surface nodes rebuild when it changes.
[[nodiscard]] std::uint64_t scene_mesh_revision(scene::Scene& scene);
// The same over the MeshRenderers called one of `names` only (ADR-2680).
[[nodiscard]] std::uint64_t scene_mesh_revision(scene::Scene& scene, std::span<const std::string> names);

// A volume procedural graphs can fill or filter by (ADR-2681): a box `size` metres across, or the
// ellipsoid inscribed in it, centred on its entity and moved, rotated and scaled with it. Volume
// Sampler and Inside Volume nodes name the entity.
enum class ProceduralVolumeShape : std::uint8_t { Box, Sphere };
struct ProceduralVolumeComponent {
    ProceduralVolumeShape shape{ProceduralVolumeShape::Box};
    math::Vec3 size{10, 10, 10};
};
// Volumes for procedural graphs: `name` is a non-transient entity with a ProceduralVolumeComponent.
// The lookup holds a reference to `scene`.
[[nodiscard]] graph::VolumeLookup scene_volume_lookup(scene::Scene& scene);
// Changes when any volume (its name, shape, size or world transform) does.
[[nodiscard]] std::uint64_t scene_volume_revision(scene::Scene& scene);
// The same over the volumes called one of `names` only (as ADR-2680 does for splines).
[[nodiscard]] std::uint64_t scene_volume_revision(scene::Scene& scene, std::span<const std::string> names);

// Appends the volume's outline in world space for Studio to draw when it is selected: a box's 12
// edges, or an ellipsoid's three axis ellipses of `segments` lines each (ADR-2688). Returns the
// number of lines appended; non-finite or non-positive sizes append nothing.
std::size_t procedural_volume_outline(const ProceduralVolumeComponent& volume, const math::Mat4& world,
                                      std::vector<std::pair<math::Vec3, math::Vec3>>& out, int segments = 48);

struct ProceduralGraphSettings {
    ProceduralGraphTextLoader loader;
    std::function<Uuid(std::string_view path)> resolve; // see PcgSpawnOptions
    scene::PrefabLoader prefabs;                        // see PcgSpawnOptions
    // The surface Project samples in `scene` (e.g. terrain::sample_at); none = points keep their height.
    std::function<graph::SurfaceSampler(scene::Scene& scene)> surface;
    // Changes when that surface does (e.g. terrain::surface_revision); components with `project`
    // rebuild when it changes (ADR-2504). None: they rebuild only when their settings change.
    std::function<std::uint64_t(scene::Scene& scene)> surface_revision;
    // Mesh geometry for Mesh Surface nodes (ADR-2519); none = those nodes report no meshes.
    MeshDataSource mesh_data;
    // Spreading rebuilds over updates (ADR-2687). After each rebuild, update() stops once this
    // many seconds have passed since it began, leaving the other stale components (with their
    // old points) for the next updates, longest-waiting first. At least one is rebuilt per
    // update. 0: rebuild every stale component at once.
    double rebuild_budget_seconds{0};
    // While the surface keeps changing (a terrain being sculpted), projecting components wait
    // until it has held still for this many updates, then rebuild once. 0: follow every change.
    std::uint32_t surface_settle_updates{0};
    // Monotonic seconds for the budget; none = std::chrono::steady_clock.
    std::function<double()> clock;
};

class ProceduralGraphSystem {
public:
    explicit ProceduralGraphSystem(ProceduralGraphSettings settings = {});
    // Rebuilds the points of every ProceduralGraphComponent that changed or was never built.
    // Returns the number rebuilt. Cheap when nothing changed (one hash per component).
    std::uint32_t update(scene::Scene& scene);
    // Forgets loaded graphs and rebuilds every component on the next update (after .vpcg files
    // or the terrain changed).
    void reload();
    // The asset files at `paths` (project-relative, as Set Asset names them; usually changed
    // prefabs from hot reload) changed (ADR-2702): every component rebuilds on the next update,
    // and the objects spawned from those assets are spawned again while the rest are kept.
    void assets_changed(std::span<const std::string> paths);
    [[nodiscard]] const ProceduralGraphStats& stats() const noexcept { return stats_; }

private:
    [[nodiscard]] Result<std::shared_ptr<const graph::ScriptGraph>> graph(const std::string& path);
    ProceduralGraphSettings settings_;
    // The spline, mesh and volume names a loaded graph reads (ADR-2680, ADR-2681); null when it
    // is not loaded.
    struct Reads {
        std::vector<std::string> splines;
        std::vector<std::string> meshes;
        std::vector<std::string> volumes;
        [[nodiscard]] bool any() const noexcept { return !splines.empty() || !meshes.empty() || !volumes.empty(); }
    };
    [[nodiscard]] const Reads* reads(const std::string& path) const;
    std::unordered_map<std::string, Reads> reads_;
    std::unordered_map<std::string, std::shared_ptr<const graph::ScriptGraph>> cache_;
    std::unordered_map<std::string, std::uint64_t> asset_revisions_; // ADR-2702
    std::uint64_t revision_{1};
    ProceduralGraphStats stats_;
    // Budget and settling state (ADR-2687): updates run, the update each stale component was
    // first seen stale in (by entity bits), and the surface revision and when it last changed.
    std::uint64_t updates_{0};
    std::unordered_map<std::uint64_t, std::uint64_t> stale_since_;
    std::optional<std::uint64_t> last_surface_;
    std::uint64_t surface_changed_{0};
};

// Registers ProceduralGraphComponent and ProceduralVolumeComponent with the scene reflection (register_components calls
// it).
void register_procedural_graph_components();

// Runs update() in Phase::PreUpdate ("procgen.graphs"), after the terrain system resolved its
// height fields for the frame.
void add_procedural_graph_systems(gameplay::Simulation& sim, ProceduralGraphSystem& system);

} // namespace gamut::procgen
