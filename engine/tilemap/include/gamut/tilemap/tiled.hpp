// SPDX-License-Identifier: Apache-2.0
// Tiled map import (ADR-2689): reads the JSON maps (.tmj) and tilesets (.tsj) the Tiled editor
// writes and turns them into Gamut tile sets and Tilemap layers.
//
// What is read: orthogonal maps, finite or infinite (chunks); tile layers as CSV arrays or base64
// (uncompressed, zlib, gzip or zstd), in group layers to any depth; embedded and external
// tilesets cut from one image; per-tile flips and rotations (Tiled's H, V and D flags as Gamut
// orientations); layer visibility, opacity, tint colour and whole-tile offsets; tile animations
// (ADR-2704); and a custom "collision" property ("solid", "one_way" or "none") on a tileset (its
// default) or on a tile. Everything else (object and image layers, collision shapes drawn in Tiled, other
// properties) is skipped with a warning, so an import never silently loses content.
//
// Coordinates: Tiled's row r (down) and column c become Gamut cell (c, -1 - r), so the map's
// top-left corner stays at the entity's origin and the map extends right and down (+Y is up in
// Gamut, ADR-0256). A cell is tilewidth / pixels_per_unit wide.
#pragma once

#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"
#include "gamut/tilemap/tilemap.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::tilemap {

inline constexpr std::string_view kTiledMapExtension = ".tmj";
inline constexpr std::string_view kTiledTilesetExtension = ".tsj";

struct TiledTileset {
    std::string name;
    std::string source;          // external tileset as the map names it; empty when embedded
    std::string image;           // tile image relative to the map's folder ('/'-separated)
    std::uint32_t first_gid{1};
    std::uint32_t tile_width{0}, tile_height{0};
    std::uint32_t image_width{0}, image_height{0};
    std::uint32_t tile_count{0};
    Tileset tileset;             // grid and collision; `texture` is left for the caller to set
};

struct TiledLayer {
    std::string name;            // "Group/Layer"; "Layer (tileset)" when a layer uses several tilesets
    std::size_t tileset{0};      // index into TiledMap::tilesets
    TilemapComponent map;        // cells, cell size, draw order (`layer`), visibility and tint
};

struct TiledMap {
    std::uint32_t width{0}, height{0};           // in tiles (0 for infinite maps)
    std::uint32_t tile_width{0}, tile_height{0}; // pixels
    bool infinite{false};
    std::vector<TiledTileset> tilesets;          // only tilesets some layer uses
    std::vector<TiledLayer> layers;              // bottom to top
    std::vector<std::string> warnings;           // what was skipped or approximated
};

struct TiledImportOptions {
    // Pixels per world unit; 0 uses the map's tile width, so a cell is one unit wide.
    float pixels_per_unit{0};
    // Reads an external tileset the map names (the `source` string as written). Null: maps with
    // external tilesets fail to import. load_tiled_map_file supplies one that reads .tsj files.
    std::function<Result<json::Value>(std::string_view source)> load_tileset;
    // Cells decoded across all layers and chunks, empty ones included (untrusted input).
    std::uint64_t max_cells{1u << 24};
};

// Untrusted input: every size, gid and encoded block is checked; errors name the layer or tileset.
[[nodiscard]] Result<TiledMap> import_tiled_map(const json::Value& map, const TiledImportOptions& options = {});
// Reads a .tmj and the .tsj tilesets it names (relative to the map's folder).
[[nodiscard]] Result<TiledMap> load_tiled_map_file(const std::filesystem::path& path, TiledImportOptions options = {});

} // namespace gamut::tilemap
