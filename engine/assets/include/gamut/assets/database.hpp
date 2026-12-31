// SPDX-License-Identifier: Apache-2.0
// Project asset database.
//
// Layout of a Gamut project:
//   <project>/assets/...            source files owned by the developer (versioned)
//   <project>/assets/foo.png.meta   sidecar: stable UUID, importer, import settings (versioned)
//   <project>/.gamut/cache/        cooked artefacts, safe to delete (not versioned)
//
// UUIDs, not paths, are the identity of an asset: moving a file together with its .meta keeps
// every reference intact. A cooked entry is reused only when its header key (source bytes +
// importer id/version + settings) and all dependency hashes still match.
#pragma once
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/terrain/terrain.hpp"

#include <atomic>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::assets {

inline constexpr int kMetaVersion = 1;

struct AssetRecord {
    Uuid uuid;
    std::string path; // relative to assets/, '/' separated
    AssetKind kind{AssetKind::Unknown};
    std::string importer; // "texture", "gltf", "scene", "" (copied verbatim / not imported)
    json::Value settings;
    // Labels for searching and grouping (ADR-0591): normalised (normalize_asset_label), sorted and
    // unique. Saved in the `.meta` as "labels" (left out when empty); not part of the import key.
    std::vector<std::string> labels;
};

inline constexpr std::size_t kMaxAssetLabelLength = 32;
inline constexpr std::size_t kMaxAssetLabels = 16;
// Lowercases, trims and turns runs of spaces into one '-'; letters, digits, '-', '_' and '.' are
// kept. Empty, too long or with other characters: nullopt.
[[nodiscard]] std::optional<std::string> normalize_asset_label(std::string_view label);
// Normalised, sorted and unique; invalid entries are dropped, at most kMaxAssetLabels.
[[nodiscard]] std::vector<std::string> normalize_asset_labels(const std::vector<std::string>& labels);

struct RefreshReport {
    std::vector<std::string> added;          // new sources that received a .meta
    std::vector<std::string> missing;        // .meta files whose source is gone
    std::vector<std::string> reassigned;     // duplicate UUIDs (copied files) given a fresh UUID
    std::vector<std::string> errors;         // unreadable/invalid .meta files (left untouched)
};

struct ImportReport {
    std::size_t imported{0};
    std::size_t up_to_date{0};
    std::size_t failed{0};
    std::vector<std::string> messages; // errors and warnings, prefixed with the asset path
};

[[nodiscard]] AssetKind kind_for_extension(std::string_view extension) noexcept;
// True for assets that are cooked into the cache (textures, models); others are used from source.
[[nodiscard]] bool is_importable(const AssetRecord& r) noexcept;

// Machine-wide cache of cooked assets shared by every project on this machine (ADR-0180), like a
// local derived-data cache: an import whose source bytes, importer, importer version and settings
// match an entry is satisfied by hard-linking (or copying) that entry instead of cooking again.
// Only self-contained results are shared (no external dependency files). `GAMUT_SHARED_CACHE`
// overrides the location, or disables the cache when set to "off"; the default is the user cache
// directory (`$XDG_CACHE_HOME/gamut/cooked`, `~/Library/Caches/Gamut/cooked`,
// `%LOCALAPPDATA%\Gamut\Cache\cooked`). `GAMUT_SHARED_CACHE_MB` caps its size (default 8192 MB;
// least recently used entries go first). Returns an empty path when disabled.
[[nodiscard]] fs::Path shared_cooked_cache_dir();

class ShippedTextures;

class AssetDatabase {
public:
    // Opens (and creates assets/ and .gamut/cache/ if missing) and runs refresh().
    [[nodiscard]] static Result<std::unique_ptr<AssetDatabase>> open(const fs::Path& project_root,
                                                                     RefreshReport* report = nullptr);

    // Opens an exported game: records come from `.gamut/assets.index.json` (written by
    // index_json() at export time), nothing is scanned, imported or written, and cooked data is
    // read as-is. Works on loose folders and on packs mounted at `project_root` (fs::mount).
    // Records of DLC packs (ADR-2451) come from `.gamut/assets.index.d/*.json` too, in file-name
    // order; they may only add assets.
    [[nodiscard]] static Result<std::unique_ptr<AssetDatabase>> open_packaged(const fs::Path& project_root);
    static constexpr std::string_view kExtraIndexFolder = "assets.index.d";
    [[nodiscard]] bool packaged() const noexcept { return packaged_; }
    // Serializes every record (uuid, path, kind, importer, settings) for open_packaged().
    [[nodiscard]] json::Value index_json() const;
    [[nodiscard]] fs::Path index_path() const { return root_ / ".gamut" / "assets.index.json"; }

    // Rescans assets/, creating .meta files for new sources. No-op for packaged databases.
    [[nodiscard]] RefreshReport refresh();
    // Imports every importable asset whose cooked entry is stale. Parallel when jobs != null.
    [[nodiscard]] ImportReport import_all(jobs::JobSystem* jobs = nullptr);
    // Imports one asset if stale. Returns true when an import actually ran. Setting `*cancel`
    // while it runs stops the importer at its next check and returns ErrorCode::Cancelled; the
    // previous cooked file, if any, is kept (ADR-1143).
    [[nodiscard]] Result<bool> import(const Uuid& uuid, std::vector<std::string>* messages = nullptr,
                                      const std::atomic<bool>* cancel = nullptr);
    [[nodiscard]] Result<bool> is_up_to_date(const Uuid& uuid) const;

    [[nodiscard]] const AssetRecord* find(const Uuid& uuid) const;
    [[nodiscard]] const AssetRecord* find_path(std::string_view relative) const;
    [[nodiscard]] std::vector<AssetRecord> records() const;

    // Loads cooked data, importing first when stale.
    [[nodiscard]] Result<CookedTexture> load_texture(const Uuid& uuid);
    [[nodiscard]] Result<CookedModel> load_model(const Uuid& uuid, const VariantFilter& keep = {});
    // One embedded texture of a model (index into CookedModel::textures) without its meshes.
    [[nodiscard]] Result<CookedTexture> load_model_texture(const Uuid& uuid, std::uint32_t index, const VariantFilter& keep = {});
    // Nodes, skins, clips and morph names only (deserialize_model_skeleton): what the animation
    // system needs, without copying the model's texture and mesh data. An exported game reads the
    // `.vskel` entry export writes next to the model (make_skeleton_sidecar) when it has one, so it
    // does not decompress the whole model from the pack for its skeleton.
    [[nodiscard]] Result<CookedModel> load_model_skeleton(const Uuid& uuid);
    // Meshes, nodes and clips without textures (deserialize_model_geometry): collision meshes.
    [[nodiscard]] Result<CookedModel> load_model_geometry(const Uuid& uuid);
    // Material assets (.vmat) are read from source; texture references are not resolved here.
    [[nodiscard]] Result<MaterialAsset> load_material(const Uuid& uuid) const;
    // The material with its parent chain applied (instances inherit unset fields). Fails on a
    // missing parent, a cycle or a chain deeper than kMaxMaterialDepth.
    [[nodiscard]] Result<MaterialAsset> resolve_material(const Uuid& uuid) const;
    // Source text of a surface shader asset (.vshader).
    [[nodiscard]] Result<std::string> load_shader_source(const Uuid& uuid) const;
    // A sprite sheet asset (.vsheet), validated (its texture must be a texture asset).
    [[nodiscard]] Result<animation::SpriteSheet> load_sprite_sheet(const Uuid& uuid) const;
    // A tile set asset (.vtileset), validated (its texture must be a texture asset).
    [[nodiscard]] Result<tilemap::Tileset> load_tileset(const Uuid& uuid) const;
    // Loads a .vterrain heightfield (source file, not cooked).
    [[nodiscard]] Result<terrain::Heightfield> load_terrain(const Uuid& uuid) const;

    // Changes import settings (writes the .meta); the next import re-cooks.
    [[nodiscard]] Status set_settings(const Uuid& uuid, json::Value settings);
    // Replaces an asset's labels (normalised) and writes the .meta. Does not re-import.
    [[nodiscard]] Status set_labels(const Uuid& uuid, const std::vector<std::string>& labels);
    // Every label in use with how many assets carry it, sorted by name.
    [[nodiscard]] std::vector<std::pair<std::string, std::size_t>> labels() const;

    [[nodiscard]] const fs::Path& project_root() const noexcept { return root_; }
    [[nodiscard]] fs::Path assets_dir() const { return root_ / "assets"; }
    [[nodiscard]] fs::Path cache_dir() const { return root_ / ".gamut" / "cache"; }
    [[nodiscard]] fs::Path source_path(const AssetRecord& r) const;
    [[nodiscard]] fs::Path cooked_path(const Uuid& uuid) const;
    [[nodiscard]] fs::Path skeleton_path(const Uuid& uuid) const; // exported `.vskel` sidecar
    // Imports satisfied from the shared cooked-data cache (see shared_cooked_cache_dir) since open.
    [[nodiscard]] std::uint32_t shared_cache_hits() const noexcept { return shared_hits_.load(); }

    // Shipped-texture preview (ADR-0501): load_texture, load_model and load_model_texture return
    // textures in the form `shipped`'s export target ships (variants dropped, 3D-surface textures
    // block-compressed, from the shared export cache), so the editor samples and budgets what the
    // exported game will. Null (the default) loads the cooked data. Ignored by packaged databases
    // (their data is already shipped). Not to be changed while loads are in flight.
    void set_shipped_preview(std::shared_ptr<const ShippedTextures> shipped);
    [[nodiscard]] std::shared_ptr<const ShippedTextures> shipped_preview() const;

private:
    explicit AssetDatabase(fs::Path root) : root_(std::move(root)) {}
    [[nodiscard]] Result<std::uint64_t> source_key(const AssetRecord& r) const;
    [[nodiscard]] Status write_meta(const AssetRecord& r) const;
    // Writes a new sidecar only if none exists; false when another writer created it first.
    [[nodiscard]] Result<bool> create_meta(const AssetRecord& r) const;
    // The file a texture/model load reads: the cooked file, or its shipped form under preview.
    [[nodiscard]] Result<fs::Path> load_path(const AssetRecord& r) const;

    fs::Path root_;
    bool packaged_{false};
    std::atomic<std::uint32_t> shared_hits_{0};
    std::shared_ptr<const ShippedTextures> shipped_;
    mutable std::mutex mutex_;
    std::vector<AssetRecord> records_;
    std::unordered_map<Uuid, std::size_t, UuidHash> by_uuid_;
    std::unordered_map<std::string, std::size_t> by_path_;
};

// Animation sets for the animation system, loaded from cooked models in `db` (which must outlive
// the provider). Returns null for unknown assets, non-models and models without nodes.
[[nodiscard]] animation::SetProvider animation_provider(AssetDatabase& db);
// Sheets for SpriteAnimator (AnimationSettings::sheets); invalid sheets resolve to null (logged).
[[nodiscard]] animation::SheetProvider sprite_sheet_provider(AssetDatabase& db);
// Tile sets for tilemap::TilemapSystem; invalid tile sets resolve to null (logged).
[[nodiscard]] tilemap::TilesetProvider tileset_provider(AssetDatabase& db);
[[nodiscard]] terrain::TerrainProvider terrain_provider(AssetDatabase& db);
// Convex/mesh collider geometry (physics::PhysicsWorld::set_mesh_provider): LOD 0 positions and
// indices of a cooked model mesh, or a MeshRenderer primitive generated exactly as the renderer
// draws it. Unknown assets, non-models and out-of-range mesh indices resolve to null (logged).
[[nodiscard]] physics::CollisionMeshProvider collision_mesh_provider(AssetDatabase& db);
// Collision geometry of a CPU mesh (LOD 0, no morph or skin deformation).
[[nodiscard]] std::shared_ptr<const physics::CollisionMesh> collision_mesh(const render::MeshData& mesh);
// The geometry of a MeshRenderer primitive (cube|sphere|plane|cylinder), or null for other names.
[[nodiscard]] std::shared_ptr<const physics::CollisionMesh> primitive_collision_mesh(std::string_view name);

} // namespace gamut::assets
