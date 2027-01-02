// SPDX-License-Identifier: Apache-2.0
// Asset size audit (ADR-1145): what every asset adds to an exported game and which assets
// nothing uses, for Studio's Asset Audit panel and `gamut size`.
//
// An export packs every asset record (player/export.hpp): textures and models in their cooked
// form (.gamut/cache/<uuid>.vcooked, before the target's texture profile and zstd), everything
// else as its source bytes. "Unused" follows the reference index (ADR-0175) and adds what it
// cannot see: a model file naming a texture or buffer beside it (glTF URIs, OBJ/MTL maps, FBX
// relative file names). An asset is used when a chain of references leads to it from a scene,
// a file outside assets/ (scenes/, gamut.project) or a string table; scenes, string tables and
// unknown files are never unused.
#pragma once
#include "gamut/assets/database.hpp"
#include "gamut/assets/references.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace gamut::assets {

struct AssetSize {
    Uuid uuid;
    std::string path; // assets-relative
    AssetKind kind{AssetKind::Unknown};
    std::uint64_t source_bytes{0};
    std::uint64_t cooked_bytes{0}; // .vcooked plus .vskel, 0 for kinds packed as source
    std::uint64_t packed_bytes{0}; // what the export adds before compression
    bool cooked{false};            // packed in cooked form (texture and model importers)
    bool not_imported{false};      // cooked kind with no cooked data yet: packed_bytes is the source size
    std::uint32_t users{0};        // files that refer to it
    bool unused{false};            // no chain of references from a scene or the project reaches it
    bool used_only_by_unused{false}; // unused although other (unused) assets refer to it
};

struct SizeAudit {
    std::vector<AssetSize> assets; // largest packed_bytes first, then by path
    std::uint64_t packed_bytes{0};
    std::uint64_t source_bytes{0};
    std::uint64_t unused_bytes{0}; // packed bytes of unused assets
    std::size_t unused{0};
    std::size_t not_imported{0};
    // Packed bytes and asset count per AssetKind (indexed by the enum value).
    static constexpr std::size_t kKinds = static_cast<std::size_t>(AssetKind::ProceduralGraph) + 1;
    std::array<std::uint64_t, kKinds> kind_bytes{};
    std::array<std::size_t, kKinds> kind_count{};
};

// Audits every asset record of `db`. Builds the reference index unless one is passed.
[[nodiscard]] SizeAudit audit_sizes(const AssetDatabase& db, const ReferenceIndex* refs = nullptr);

} // namespace gamut::assets
