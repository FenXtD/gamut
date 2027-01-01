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
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace gamut::procgen {

struct PcgSpawnOptions {
    // Project-relative asset path -> asset UUID (nil when unknown). Needed for meshes and prefabs.
    std::function<Uuid(std::string_view path)> resolve;
    // Loads a prefab by asset UUID (the same loader scenes use). Needed for prefabs.
    scene::PrefabLoader prefabs;
    // What points without an asset show ("" = they are skipped).
    std::string default_primitive{"cube"};
    std::string name{"Point"}; // entity name prefix: "Point 12"
};

struct PcgSpawnStats {
    std::uint32_t spawned{0};
    std::uint32_t unresolved{0}; // points whose asset did not resolve or load
};

// Spawns one transient child of `parent` per point (see the header comment).
[[nodiscard]] PcgSpawnStats spawn_procedural_points(scene::Scene& scene, scene::Entity parent,
                                                    const graph::ProceduralResult& result, const PcgSpawnOptions& options = {});

// The rotation that turns +Y to `up` and then turns `yaw` radians about it.
[[nodiscard]] math::Quat procedural_point_rotation(math::Vec3 up, float yaw) noexcept;

} // namespace gamut::procgen
