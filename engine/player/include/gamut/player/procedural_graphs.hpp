// SPDX-License-Identifier: Apache-2.0
// The ProceduralGraph settings a game runs with (ADR-2697), shared by the player and the CLI's
// headless game so `gamut simulate`, `gamut test` and `gamut serve` place the same points.
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/procgen/pcg.hpp"

namespace gamut::assets {
class AssetDatabase;
}

namespace gamut::player {

// Graphs load from `assets_dir`; points land on the scene's terrain; Set Asset paths resolve
// through `db` to meshes and prefabs and Mesh Surface reads its static meshes (both need `db`;
// without one, points show the component's default primitive and Mesh Surface finds no mesh).
// `db` must outlive the settings.
[[nodiscard]] procgen::ProceduralGraphSettings game_procedural_graph_settings(const fs::Path& assets_dir,
                                                                              assets::AssetDatabase* db);
// The static-mesh geometry behind Mesh Surface nodes (ADR-2519): the settings' mesh_data and
// script::HostOptions::procedural_mesh_data (ADR-2701). `db` must outlive it.
[[nodiscard]] procgen::MeshDataSource game_procedural_mesh_data(assets::AssetDatabase* db);
// One entity's static-mesh geometry from `db` (nullptr: none), for hosts whose database opens
// after they hand out the callback.
[[nodiscard]] bool load_procedural_mesh(scene::Scene& scene, scene::Entity entity, assets::AssetDatabase* db,
                                        graph::ProceduralMesh& local);

} // namespace gamut::player
