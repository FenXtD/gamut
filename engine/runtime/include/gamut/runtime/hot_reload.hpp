// SPDX-License-Identifier: Apache-2.0
// Asset hot reload for development runs (`gamut run`, the editor): watches the project's
// assets/ folder, re-imports textures and models whose sources (or .meta settings, or glTF
// dependencies) changed, and tells the caller what to refresh. What cannot be swapped safely
// while a game runs is reported instead of reloaded:
//   - textures, models (mesh data and materials)   reloaded in place (GpuAssetCache::evict)
//   - audio clips                                  reported in `audio`; AudioEngine::reload_clip
//   - scripts (.luau)                              ignored here; ScriptHost reloads them itself
//   - prefabs (.vprefab)                           reported in `prefabs`; new instances use the
//                                                  new version, the editor updates existing ones
//   - materials (.vmat)                            reported in `materials`; apply() drops cached
//                                                  materials so the next frame uses the new file
//   - surface shaders (.vshader)                   reported in `shaders`; apply() recompiles them
//   - behaviour trees (.vbt)                       reported in `behavior_trees`; AiSystem::reload
//   - sequences (.vseq)                            reported in `sequences`; SequencerSystem::reload
//                                                  drops the cached tree and restarts its users
//   - animation controllers (.vanim)               reported in `anim_controllers`; apply() calls
//                                                  AnimationSystem::reload_controllers
//   - string tables (.vstrings)                    reported in `string_tables`; hosts call
//                                                  ScriptHost::reload_localization
//   - sprite sheets (.vsheet)                      reported in `sprite_sheets`; apply() re-reads them
//                                                  (a compile error is logged, built-in PBR used)
//   - grooms (.vgroom)                             reported in `grooms`; apply() rebinds the Groom
//                                                  components drawing them (ADR-1930)
//   - procedural graphs (.vpcg)                    reported in `procedural_graphs`; hosts call
//                                                  ProceduralGraphSystem::reload (ADR-2686)
//   - scenes, fonts, other files                   `restart_needed`: picked up on the next start
//   - built-in shaders and engine code             built into the engine; never hot-reloaded
// A failed re-import keeps the previous cooked data (and GPU resources) in use and is reported
// in `failed`, so a half-saved file never breaks the running game.
#pragma once
#include "gamut/animation/animation.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/terrain/terrain.hpp"

#include <functional>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::runtime {

struct HotReloadReport {
    std::vector<std::string> changed;        // changed/added/removed files (relative to assets/)
    std::vector<Uuid> reimported;            // assets re-imported successfully
    std::vector<std::string> reimported_paths;
    std::vector<std::string> failed;         // "path: error" (previous version kept)
    std::vector<std::string> audio;          // audio clips to reload (paths relative to assets/)
    std::vector<std::string> prefabs;        // changed prefabs (paths relative to assets/)
    std::vector<std::string> materials;      // changed materials (paths relative to assets/)
    std::vector<std::string> shaders;        // changed surface shaders (paths relative to assets/)
    std::vector<std::string> sprite_sheets;  // changed sprite sheets (paths relative to assets/)
    std::vector<std::string> tilesets;       // changed tile sets (paths relative to assets/)
    std::vector<std::string> terrains;       // changed .vterrain heightfields (clear TerrainSystem caches)
    std::vector<std::string> string_tables;  // changed .vstrings tables (ScriptHost::reload_localization)
    std::vector<std::string> behavior_trees; // changed .vbt trees (AiSystem::reload restarts their users)
    std::vector<std::string> sequences;      // changed .vseq timelines (SequencerSystem::reload keeps the playhead)
    std::vector<std::string> anim_controllers; // changed .vanim state machines (apply() reloads them)
    std::vector<std::string> grooms;         // changed .vgroom grooms (apply() rebinds their components)
    std::vector<std::string>
        procedural_graphs; // changed .vpcg graphs (ProceduralGraphSystem::reload rebuilds their points)
    std::vector<std::string> restart_needed; // files whose changes appear on the next start
    [[nodiscard]] bool empty() const noexcept { return changed.empty(); }
    // One human-readable line per event, for logs and editor notifications.
    [[nodiscard]] std::vector<std::string> lines() const;
};

class AssetHotReloader {
public:
    // Takes a baseline snapshot of assets/ immediately. Packaged databases never report changes.
    explicit AssetHotReloader(assets::AssetDatabase& db, double interval_seconds = 0.5);

    // Scans at most every `interval_seconds` (pass a monotonic clock); see check().
    [[nodiscard]] HotReloadReport poll(double now_seconds);
    // Scans now: compares file sizes and modification times with the last scan; when anything
    // changed, refreshes metadata and re-imports every stale texture/model.
    [[nodiscard]] HotReloadReport check();

    // Evicts re-imported assets from the GPU cache, animation, tile set, terrain and collision
    // mesh caches (any may be null); bodies with convex/mesh colliders of a re-imported model are rebuilt.
    static void apply(const HotReloadReport& report, GpuAssetCache* cache, animation::AnimationSystem* animations,
                      tilemap::TilemapSystem* tilemaps = nullptr, terrain::TerrainSystem* terrains = nullptr,
                      physics::PhysicsWorld* physics = nullptr);

    [[nodiscard]] std::uint64_t scans() const noexcept { return scans_; }
    // Runs right before a detected change refreshes the database (e.g.
    // GpuAssetCache::wait_loads, so no background decode reads records while they change).
    void set_before_refresh(std::function<void()> fn) { before_refresh_ = std::move(fn); }
    // Asked for each stale texture or model before check() imports it; returning true leaves the
    // import to the caller (Studio's background import queue already has it, ADR-2608), so the
    // asset is neither imported here nor reported as re-imported.
    void set_skip_import(std::function<bool(const assets::AssetRecord&)> fn) { skip_import_ = std::move(fn); }

private:
    struct Stamp {
        std::int64_t time{0};
        std::uintmax_t size{0};
        friend bool operator==(const Stamp&, const Stamp&) = default;
    };
    [[nodiscard]] std::unordered_map<std::string, Stamp> snapshot() const;

    assets::AssetDatabase& db_;
    double interval_;
    double next_{0};
    std::uint64_t scans_{0};
    std::unordered_map<std::string, Stamp> stamps_;
    std::function<void()> before_refresh_;
    std::function<bool(const assets::AssetRecord&)> skip_import_;
};

} // namespace gamut::runtime
