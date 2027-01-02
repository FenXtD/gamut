// SPDX-License-Identifier: Apache-2.0
#include "gamut/assets/shipped_textures.hpp"

#include "gamut/assets/cooked.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/core/build_info.hpp"
#include "gamut/core/hash.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <system_error>

namespace gamut::assets {

Result<std::shared_ptr<ShippedTextures>> ShippedTextures::create(const AssetDatabase& db, std::string_view target, bool compress) {
    auto profile = texture_export_profile(target);
    if (!profile) return std::move(profile).error();
    std::shared_ptr<ShippedTextures> s(new ShippedTextures());
    s->profile_ = std::move(*profile);
    if (!compress) s->profile_.compress_codecs.clear();
    const TextureExportProfile& p = s->profile_;
    // The key of the export cache (unchanged from the exporter's v1 layout, ADR-0435).
    std::string desc = std::format("v1|{}|{}|{}|{}|{}|{}|{}", p.target, p.max_size, p.drop_desktop_codecs, p.drop_mobile_codecs,
                                   p.rgba8_max_size, p.compress_min_size, build::version());
    for (const TextureCodec c : p.compress_codecs) desc += std::string("|") + to_string(c);
    s->profile_key_ = fnv1a64(desc);
    s->cache_dir_ = db.project_root() / ".gamut" / "export_cache";
    s->rescan(db);
    return s;
}

void ShippedTextures::rescan(const AssetDatabase& db) {
    std::set<std::string> material_textures, exact_textures;
    if (!profile_.compress_codecs.empty()) {
        for (const AssetRecord& r : db.records()) {
            if (r.kind != AssetKind::Material) continue;
            auto m = load_material_file(db.source_path(r));
            if (!m) continue; // reported by export validation
            auto& into = m->filter == TextureFilter::Nearest ? exact_textures : material_textures;
            for (const Uuid& t : {m->base_color_texture, m->metallic_roughness_texture, m->normal_texture, m->emissive_texture})
                if (!t.is_nil()) into.insert(t.to_string());
        }
    }
    std::lock_guard lock(mutex_);
    // Keep the memo when no texture changed compressibility: a rescan after an unrelated change
    // then costs the viewport no new lookups (the memo still checks each cooked file's size and
    // time, so re-imported textures are resolved again anyway).
    if (material_textures == material_textures_ && exact_textures == exact_textures_) return;
    material_textures_ = std::move(material_textures);
    exact_textures_ = std::move(exact_textures);
    memo_.clear(); // compressibility changed
}

bool ShippedTextures::compressible(const AssetRecord& r) const {
    if (profile_.compress_codecs.empty()) return false;
    if (r.importer == "gltf") return true; // model textures are 3D surfaces
    if (r.importer != "texture") return false;
    const std::string id = r.uuid.to_string();
    std::lock_guard lock(mutex_);
    return material_textures_.contains(id) && !exact_textures_.contains(id);
}

fs::Path ShippedTextures::cache_entry(std::span<const std::uint8_t> cooked, bool compressible) const {
    return cache_dir_ / std::format("{:016x}-{:016x}-{}.vcooked", fnv1a64(cooked), profile_key_, compressible ? "c" : "u");
}

Result<std::vector<std::uint8_t>> ShippedTextures::ship(const AssetRecord& r, std::span<const std::uint8_t> cooked,
                                                        TextureProfileStats* stats, bool* from_cache) const {
    if (from_cache) *from_cache = false;
    const bool comp = compressible(r);
    const fs::Path cached = cache_entry(cooked, comp);
    // Only encoded results are worth a lookup: re-profiling an uncompressible texture is cheap,
    // and doing it keeps `stats` complete.
    if (comp) {
        if (auto hit = fs::read_binary(cached)) {
            if (from_cache) *from_cache = true;
            if (stats) ++stats->textures_cached;
            return hit;
        }
    }
    TextureProfileStats local;
    TextureProfileStats& st = stats ? *stats : local;
    const std::size_t before = st.textures_compressed;
    auto shipped = apply_texture_profile(cooked, profile_, &st, comp);
    if (shipped && st.textures_compressed > before) {
        std::error_code ec;
        std::filesystem::create_directories(cache_dir_, ec);
        (void)fs::write_atomic(cached, *shipped); // a cache: failures only cost time
    }
    return shipped;
}

namespace {
std::int64_t mtime_of(const fs::Path& p) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(p, ec);
    return ec ? 0 : static_cast<std::int64_t>(t.time_since_epoch().count());
}

// What identifies a cooked file's content without hashing it: the source key (source bytes,
// importer version and settings) and every dependency hash in its header. Empty when the header
// does not parse, so a damaged file is never matched.
std::optional<std::uint64_t> header_fingerprint(std::span<const std::uint8_t> cooked) {
    auto h = read_header(cooked);
    if (!h) return std::nullopt;
    std::string desc = std::format("{}|{}|{:016x}", h->version, static_cast<int>(h->kind), h->key);
    for (const auto& d : h->dependencies) desc += std::format("|{}|{:016x}", d.path, d.hash);
    return fnv1a64(desc);
}
} // namespace

Result<fs::Path> ShippedTextures::shipped_path(const AssetRecord& r, const fs::Path& cooked) const {
    if (r.importer != "texture" && r.importer != "gltf") return cooked;
    const std::string id = r.uuid.to_string();
    std::error_code ec;
    const std::uint64_t size = std::filesystem::file_size(cooked, ec);
    if (ec) return cooked; // the caller reports the missing file
    const std::int64_t mtime = mtime_of(cooked);
    bool header_check = false;
    {
        std::lock_guard lock(mutex_);
        if (auto it = memo_.find(id); it != memo_.end() && it->second.size == size) {
            if (it->second.mtime == mtime) return it->second.path;
            header_check = it->second.has_header;
        }
    }
    auto view = fs::map_file(cooked);
    if (!view) return std::move(view).error();
    const auto fingerprint = header_fingerprint(view->bytes());
    if (header_check && fingerprint) {
        // Only the time moved (a shared-cache touch, a copy that kept the bytes): the same header
        // means the same cooked content, so the earlier answer stands without hashing the file.
        std::lock_guard lock(mutex_);
        if (auto it = memo_.find(id);
            it != memo_.end() && it->second.size == size && it->second.has_header && it->second.header_hash == *fingerprint) {
            it->second.mtime = mtime;
            return it->second.path;
        }
    }
    const bool comp = compressible(r);
    const fs::Path entry = cache_entry(view->bytes(), comp);
    fs::Path result = cooked;
    bool changed = false, encoded = false, cached = false;
    std::uint64_t shipped_size = size;
    if (std::filesystem::is_regular_file(entry, ec)) {
        result = entry;
        changed = cached = true;
        shipped_size = std::filesystem::file_size(entry, ec);
    } else {
        auto shipped = apply_texture_profile(view->bytes(), profile_, nullptr, comp);
        if (!shipped) return std::move(shipped).error();
        const auto in = view->bytes();
        if (shipped->size() != in.size() || !std::equal(shipped->begin(), shipped->end(), in.begin())) {
            std::filesystem::create_directories(cache_dir_, ec);
            if (auto st = fs::write_atomic(entry, *shipped); !st) return std::move(st).error();
            result = entry;
            changed = encoded = true;
            shipped_size = shipped->size();
        }
    }
    std::lock_guard lock(mutex_);
    memo_[id] = Memo{size, mtime, result, fingerprint.has_value(), fingerprint.value_or(0)};
    ++stats_.assets;
    stats_.changed += changed;
    stats_.encoded += encoded;
    stats_.cached += cached;
    stats_.cooked_bytes += size;
    stats_.shipped_bytes += shipped_size;
    return result;
}

ShippedTextures::Stats ShippedTextures::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

} // namespace gamut::assets
