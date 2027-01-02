// SPDX-License-Identifier: Apache-2.0
// The textures a game export ships, shared by `gamut export` and the Studio / `gamut run`
// preview (ADR-0501).
//
// An export re-encodes cooked textures and models for its target (texture_export_profile): it
// drops the variants the target cannot sample and block-compresses 3D-surface textures (model
// textures and textures of linear-filtered materials, ADR-0435). Results are cached in
// `.gamut/export_cache`, keyed by the cooked bytes, the profile and the engine version.
//
// ShippedTextures is that pass as an object. The exporter asks it for the shipped bytes of each
// cooked texture/model; AssetDatabase::set_shipped_preview() makes the editor and `gamut run`
// load the same shipped files, so Studio samples, and spends GPU memory on, exactly what the
// exported game will. Both share one cache: previewing first makes the next export fast and
// vice versa.
#pragma once
#include "gamut/assets/export_profile.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gamut::assets {

class AssetDatabase;
struct AssetRecord;

class ShippedTextures {
public:
    // `target`: an export target (desktop, android, all). `compress`: export-time compression
    // (false = only drop variants, like `gamut export --no-compress-textures`). Reads the
    // project's materials to learn which textures are 3D surfaces.
    [[nodiscard]] static Result<std::shared_ptr<ShippedTextures>> create(const AssetDatabase& db, std::string_view target,
                                                                         bool compress = true);

    [[nodiscard]] const TextureExportProfile& profile() const noexcept { return profile_; }
    [[nodiscard]] const std::string& target() const noexcept { return profile_.target; }
    // Re-reads material filters (a material switched between linear and nearest changes which
    // textures may be compressed). Called by the editor when assets change.
    void rescan(const AssetDatabase& db);
    // Whether export-time compression applies to this texture/model record.
    [[nodiscard]] bool compressible(const AssetRecord& r) const;

    // The shipped form of `cooked` (the cooked bytes of `r`), from the export cache when an
    // earlier export or preview encoded it. `from_cache` reports a cache hit of a compressible
    // asset. Thread-safe.
    [[nodiscard]] Result<std::vector<std::uint8_t>> ship(const AssetRecord& r, std::span<const std::uint8_t> cooked,
                                                         TextureProfileStats* stats = nullptr, bool* from_cache = nullptr) const;
    // A file holding the shipped form of the cooked file `cooked` of `r`: `cooked` itself when
    // the profile leaves it unchanged, else an export-cache entry (written on a miss). Remembers
    // the answer per asset until the cooked file changes. Thread-safe.
    [[nodiscard]] Result<fs::Path> shipped_path(const AssetRecord& r, const fs::Path& cooked) const;

    // Totals of the preview so far (shipped_path calls that re-encoded or reused an entry).
    struct Stats {
        std::size_t assets{0};      // texture/model files resolved
        std::size_t changed{0};     // ... whose shipped form differs from the cooked one
        std::size_t encoded{0};     // ... encoded now (cache misses)
        std::size_t cached{0};      // ... reused from the export cache
        std::uint64_t cooked_bytes{0};
        std::uint64_t shipped_bytes{0};
    };
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] const fs::Path& cache_dir() const noexcept { return cache_dir_; }

private:
    ShippedTextures() = default;
    [[nodiscard]] fs::Path cache_entry(std::span<const std::uint8_t> cooked, bool compressible) const;

    TextureExportProfile profile_;
    std::uint64_t profile_key_{0};
    fs::Path cache_dir_;
    mutable std::mutex mutex_;
    std::set<std::string> material_textures_, exact_textures_;
    // A cooked file's time alone does not identify its content: a shared-cache hit in any project
    // touches the entry it is hard-linked to (ADR-0180), which moves this project's cooked time
    // too. A time-only change is therefore checked against the cooked header (source key and
    // dependency hashes) before the answer is recomputed (ADR-2675).
    struct Memo {
        std::uint64_t size{0};
        std::int64_t mtime{0};
        fs::Path path;
        bool has_header{false};
        std::uint64_t header_hash{0}; // fingerprint of the cooked header
    };
    mutable std::unordered_map<std::string, Memo> memo_;
    mutable Stats stats_;
};

} // namespace gamut::assets
