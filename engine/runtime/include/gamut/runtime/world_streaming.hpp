// SPDX-License-Identifier: Apache-2.0
// World streaming (6h) on V.A.U.L.T. (6g): cells request the textures, models and material
// textures they reference through the GPU asset cache, and activate once those are resident.
#pragma once
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/world/world.hpp"

#include <functional>

namespace gamut::runtime {

// Dependencies backed by `cache` (and its asset database): textures and models are prefetched
// at Normal priority, materials prefetch their textures; anything else is ready at once. With
// synchronous loading every dependency is ready (it loads on first use).
[[nodiscard]] world::Dependencies world_dependencies(GpuAssetCache& cache);

// --- HLOD proxies (ADR-2452) -------------------------------------------------------------------

struct HlodSettings {
    // Simplification error allowed, relative to the extent of the cell's merged geometry.
    float max_error{0.02f};
    // Objects whose world bounds are smaller than this (diagonal, metres) are left out.
    float min_size{0.5f};
    // Proxy meshes are simplified further while they have more triangles than this (per cell).
    std::uint32_t max_triangles{20000};
    // Proxies cast no shadows by default: they stand in for distant cells.
    bool cast_shadows{false};
    // Project-relative output: models go to `assets/<model_dir>/<cell>.gltf`, proxy scenes to
    // `<scene_dir>/<cell>.vscene`. Empty = "hlod/<world file stem>" and "<world dir>/hlod".
    std::string model_dir;
    std::string scene_dir;
    // Runs on each loaded cell scene before its meshes are gathered, e.g. to build procedural
    // trees and cities (procgen::build_trees) whose meshes only exist at run time.
    std::function<void(scene::Scene&)> prepare;
};

struct CellHlodReport {
    std::string cell;
    std::uint32_t objects{0};          // mesh renderers merged
    std::uint32_t skipped{0};          // smaller than min_size, or without static geometry
    std::uint32_t triangles_in{0}, triangles_out{0};
    std::uint32_t meshes{0};           // proxy meshes (one per colour)
    std::string model;                 // project-relative model path (empty: no proxy)
    std::string scene;                 // project-relative proxy scene path
    std::vector<std::string> warnings;
};

struct WorldHlodReport {
    std::vector<CellHlodReport> cells;
    std::uint32_t proxies{0}; // cells that got a proxy
};

// Builds an HLOD proxy for every cell of the world `world_rel` (project-relative .vworld): the
// cell's visible static meshes (primitives, procedural meshes and unskinned, unmorphed model
// meshes, as the lightmap baker reads them) in world space, merged into one mesh per base colour
// (quantised), simplified with meshoptimizer, written as a glTF model under assets/ and imported,
// plus a proxy scene that draws it. The descriptor gets each cell's `hlod` path (cells with no
// static geometry get none). Components must be registered. Cell content parented under
// persistent entities is placed as if those parents were at the origin.
[[nodiscard]] Result<WorldHlodReport> build_world_hlod(assets::AssetDatabase& db, std::string_view world_rel,
                                                       const HlodSettings& settings = {});

} // namespace gamut::runtime
