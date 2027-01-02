// SPDX-License-Identifier: Apache-2.0
// Tiled maps into a project (ADR-2694): a .tmj inside the project's assets folder becomes one
// .vtileset per Tiled tileset (next to its image, which must be a project texture) and a .vprefab
// whose root holds one Tilemap child per layer. `gamut tilemap import` calls this.
//
// Re-importing updates in place: an existing .vtileset keeps its UUID and its autotiling terrains
// (terrains naming tiles the new grid no longer has are dropped, with a warning) while the grid,
// texture and collision come from Tiled; prefab entities get UUIDs derived from the map and layer
// names, so scene instances of the prefab keep their overrides.
#pragma once

#include "gamut/assets/database.hpp"
#include "gamut/core/result.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::assets {

struct TiledProjectOptions {
    float pixels_per_unit{0};   // 0: one unit per tile (see tilemap::TiledImportOptions)
    std::string prefab;         // prefab path inside assets/; empty: next to the map, same stem
};

struct TiledProjectImport {
    Uuid prefab;                              // asset UUID of the written .vprefab
    std::string prefab_path;                  // relative to assets/
    std::vector<std::string> tilesets;        // .vtileset paths written, relative to assets/
    std::size_t layers{0};                    // Tilemap entities under the prefab root
    std::size_t cells{0};                     // painted cells across layers
    std::vector<std::string> warnings;        // the importer's, plus what re-import dropped
};

// `map` is relative to the assets folder ("levels/cave.tmj"; a leading "assets/" is accepted).
[[nodiscard]] Result<TiledProjectImport> import_tiled_project_map(AssetDatabase& db, std::string_view map,
                                                                  const TiledProjectOptions& options = {});

} // namespace gamut::assets
