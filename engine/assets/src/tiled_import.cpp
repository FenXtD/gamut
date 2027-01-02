// SPDX-License-Identifier: Apache-2.0
// Tiled maps into a project (ADR-2694): tile sets next to their images, one prefab per map.
#include "gamut/assets/tiled_import.hpp"

#include "gamut/core/hash.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/tilemap/tiled.hpp"
#include "gamut/tilemap/tilemap.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <utility>

namespace gamut::assets {
namespace {

Error bad(std::string message) { return make_error(ErrorCode::InvalidArgument, std::move(message)); }

// A '/'-separated path inside assets/, or empty when it leaves the folder.
std::string inside_assets(const std::filesystem::path& p) {
    const std::string s = p.lexically_normal().generic_string();
    if (s.empty() || s == "." || s == ".." || s.starts_with("../") || p.has_root_path() || p.has_root_name()) return {};
    return s;
}

// Version-4-shaped UUID from a name, stable across imports of the same map.
Uuid named_uuid(std::string_view scope, std::string_view name) {
    const std::string key = std::format("gamut.tiled:{}\n{}", scope, name);
    Uuid u{fnv1a64(key), fnv1a64(key, 0x84222325cbf29ce4ull)};
    u.hi = (u.hi & ~0xF000ull) | 0x4000ull;
    u.lo = (u.lo & ~(0xC000000000000000ull)) | 0x8000000000000000ull;
    return u;
}

} // namespace

Result<TiledProjectImport> import_tiled_project_map(AssetDatabase& db, std::string_view map, const TiledProjectOptions& options) {
    std::string rel(map);
    std::ranges::replace(rel, '\\', '/');
    if (rel.starts_with("./")) rel.erase(0, 2);
    if (rel.starts_with("assets/")) rel.erase(0, 7);
    const std::string map_path = inside_assets(rel);
    if (map_path.empty()) return bad(std::format("{} is not inside the project's assets folder", map));
    const std::filesystem::path map_folder = std::filesystem::path(map_path).parent_path();

    tilemap::TiledImportOptions io;
    io.pixels_per_unit = options.pixels_per_unit;
    auto tiled = tilemap::load_tiled_map_file(db.assets_dir() / map_path, io);
    if (!tiled) return make_error(tiled.error().code, std::format("{}: {}", map_path, tiled.error().message));

    TiledProjectImport out;
    out.warnings = tiled->warnings;

    // Tile sets: next to their image, which must already be a texture of the project.
    std::vector<std::string> tileset_paths;   // unique files written
    std::vector<std::size_t> file_of;         // tiled->tilesets index -> tileset_paths index
    for (auto& ts : tiled->tilesets) {
        const std::string image = inside_assets(map_folder / ts.image);
        const AssetRecord* tex = image.empty() ? nullptr : db.find_path(image);
        if (!tex || tex->kind != AssetKind::Texture)
            return bad(std::format("tileset \"{}\": its image {} is not a texture in the project's assets folder", ts.name,
                                   image.empty() ? ts.image : image));
        const std::string path = (std::filesystem::path(image).parent_path() /
                                  (std::filesystem::path(image).stem().string() + std::string(tilemap::kTilesetExtension)))
                                     .generic_string();
        if (const auto seen = std::ranges::find(tileset_paths, path); seen != tileset_paths.end()) {
            out.warnings.push_back(std::format("tileset \"{}\" shares its image with another tileset and uses {}", ts.name, path));
            file_of.push_back(static_cast<std::size_t>(seen - tileset_paths.begin()));
            continue;
        }
        tilemap::Tileset written = ts.tileset;
        written.texture = tex->uuid;
        if (std::filesystem::exists(db.assets_dir() / path)) {
            // Re-import: keep the terrains painted in Studio where the new grid still has their tiles.
            if (auto old = tilemap::load_tileset_file(db.assets_dir() / path)) {
                const auto count = static_cast<std::int32_t>(written.tile_count());
                for (auto& terrain : old->terrains) {
                    if (std::ranges::all_of(terrain.tiles, [&](std::int32_t t) { return t < count; }))
                        written.terrains.push_back(std::move(terrain));
                    else
                        out.warnings.push_back(std::format("{}: terrain \"{}\" names tiles the new grid does not have; dropped",
                                                           path, terrain.name));
                }
            } else {
                out.warnings.push_back(std::format("{}: the existing file could not be read ({}); replaced", path,
                                                   old.error().message));
            }
        }
        if (auto st = tilemap::save_tileset_file(db.assets_dir() / path, written); !st) return st.error();
        file_of.push_back(tileset_paths.size());
        tileset_paths.push_back(path);
    }
    (void)db.refresh();
    std::vector<Uuid> tileset_ids;
    for (const auto& path : tileset_paths) {
        const AssetRecord* rec = db.find_path(path);
        if (!rec) return bad(std::format("{} was written but is not an asset of the project", path));
        tileset_ids.push_back(rec->uuid);
    }

    // The prefab: a root named after the map with one Tilemap child per layer, bottom first.
    tilemap::register_components();
    const std::string stem = std::filesystem::path(map_path).stem().string();
    scene::Scene s;
    const scene::Entity root = s.create(stem, scene::kNullEntity, named_uuid(map_path, ""));
    std::vector<std::string> keys; // Tiled allows repeated layer names; their UUIDs must differ
    for (auto& layer : tiled->layers) {
        std::string key = layer.name;
        for (int n = 2; std::ranges::find(keys, key) != keys.end(); ++n) key = std::format("{}#{}", layer.name, n);
        keys.push_back(key);
        const scene::Entity e = s.create(layer.name, root, named_uuid(map_path, key));
        layer.map.tileset = tileset_ids[file_of[layer.tileset]];
        out.cells += layer.map.cells.size();
        s.world().add<tilemap::TilemapComponent>(e, std::move(layer.map));
        ++out.layers;
    }
    scene::Prefab prefab = scene::make_prefab(s, root);
    prefab.name = stem;
    std::string prefab_path = options.prefab.empty()
                                  ? std::filesystem::path(map_path).replace_extension(scene::kPrefabExtension).generic_string()
                                  : inside_assets(options.prefab.starts_with("assets/") ? options.prefab.substr(7) : options.prefab);
    if (prefab_path.empty() || !prefab_path.ends_with(scene::kPrefabExtension))
        return bad(std::format("the prefab {} must be a .vprefab inside the assets folder", options.prefab));
    if (auto st = scene::save_prefab_file(prefab, db.assets_dir() / prefab_path); !st) return st.error();
    (void)db.refresh();
    const AssetRecord* rec = db.find_path(prefab_path);
    if (!rec) return bad(std::format("{} was written but is not an asset of the project", prefab_path));
    out.prefab = rec->uuid;
    out.prefab_path = std::move(prefab_path);
    out.tilesets = std::move(tileset_paths);
    return out;
}

} // namespace gamut::assets
