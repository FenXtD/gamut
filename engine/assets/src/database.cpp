// SPDX-License-Identifier: Apache-2.0
#include "gamut/assets/database.hpp"
#include "gamut/assets/blend_import.hpp"
#include "gamut/assets/import_cancel.hpp"
#include "gamut/assets/import_presets.hpp"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/assets/human_model.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"

#include <algorithm>
#include <optional>
#include <map>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <set>
#include <unordered_map>
#include <mutex>

namespace gamut::assets {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string default_importer(AssetKind kind) {
    switch (kind) {
    case AssetKind::Texture: return "texture";
    case AssetKind::Model: return "gltf";
    case AssetKind::Scene: return "scene";
    case AssetKind::Script: return ""; // used directly from source, nothing to cook
    case AssetKind::Audio: return "";  // decoded at runtime by the audio engine
    default: return "";
    }
}

bool importable(const AssetRecord& r) { return is_importable(r); }

std::uint32_t importer_version(const std::string& importer) {
    return importer == "texture" ? kTextureImporterVersion : importer == "gltf" ? kModelImporterVersion : 0;
}

// Linear-data textures by naming convention (normal, ORM, roughness...). Overridable in .meta.
bool looks_linear(std::string_view relative) {
    std::string stem = lower(fs::Path(std::string(relative)).stem().string());
    for (const char* suffix : {"_n", "_nrm", "_normal", "_normals", "_orm", "_mr", "_rough", "_roughness", "_metal",
                               "_metallic", "_metalness", "_ao", "_occlusion", "_height", "_mask", "_data"}) {
        if (stem.ends_with(suffix)) return true;
    }
    return false;
}

json::Value default_settings(const std::string& importer, std::string_view relative) {
    if (importer == "texture") {
        TextureImportSettings s;
        s.srgb = !looks_linear(relative);
        return s.to_json();
    }
    if (importer == "gltf") return ModelImportSettings{}.to_json();
    return json::Value::object();
}

Result<std::vector<std::uint8_t>> read_prefix(const fs::Path& p, std::size_t max) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return make_error(ErrorCode::NotFound, p.string());
    std::vector<std::uint8_t> bytes(max);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(max));
    bytes.resize(static_cast<std::size_t>(in.gcount()));
    return bytes;
}

// fnv1a64 of a file's bytes from `seed`, remembered per (path, seed) while the file's size and
// modification time stay the same: up-to-date checks re-hash every source on each load, and the
// starter characters are 20 MB each. As in git's "racy" check, a file modified within the last
// few seconds is never cached, so an edit that keeps the size inside one timestamp tick is still
// seen.
Result<std::uint64_t> hash_file_seeded(const fs::Path& p, std::uint64_t seed) {
    struct Entry {
        std::uintmax_t size{0};
        std::filesystem::file_time_type mtime{};
        std::uint64_t hash{0};
    };
    static std::mutex mutex;
    static std::unordered_map<std::string, Entry> cache;
    if (fs::is_virtual(p)) { // pack entries cannot change while mounted, but have no mtime
        auto bytes = fs::read_binary(p);
        if (!bytes) return std::move(bytes).error();
        return fnv1a64(*bytes, seed);
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(p, ec);
    const auto mtime = ec ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(p, ec);
    const std::string key = std::format("{}|{:016x}", p.string(), seed);
    if (!ec) {
        std::lock_guard lock(mutex);
        if (const auto it = cache.find(key); it != cache.end() && it->second.size == size && it->second.mtime == mtime)
            return it->second.hash;
    }
    auto bytes = fs::read_binary(p);
    if (!bytes) return std::move(bytes).error();
    const std::uint64_t hash = fnv1a64(*bytes, seed);
    if (!ec && bytes->size() == size && std::filesystem::file_time_type::clock::now() - mtime > std::chrono::seconds(3)) {
        std::lock_guard lock(mutex);
        if (cache.size() > 4096) cache.clear();
        cache[key] = {size, mtime, hash};
    }
    return hash;
}

Result<std::uint64_t> hash_file(const fs::Path& p) { return hash_file_seeded(p, 0xcbf29ce484222325ull); }

// ---- shared cooked-data cache (ADR-0180) --------------------------------------------------------

fs::Path shared_entry(const fs::Path& dir, const AssetRecord& r, std::uint64_t key) {
    return dir / std::format("{}-v{}-{:016x}.vcooked", r.importer, kCookedFormatVersion, key);
}

std::uint64_t shared_cache_limit() {
    if (const char* e = std::getenv("GAMUT_SHARED_CACHE_MB"); e && *e) {
        char* end = nullptr;
        const unsigned long long mb = std::strtoull(e, &end, 10);
        if (end && *end == '\0') return static_cast<std::uint64_t>(mb) << 20;
    }
    return std::uint64_t{8192} << 20;
}

// Links `from` to `to` (replacing it) through a temporary name, so readers never see a partial
// file; copies when the two paths are on different file systems.
bool link_or_copy(const fs::Path& from, const fs::Path& to) {
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    fs::Path tmp = to;
    tmp += std::format(".link{:08x}", static_cast<std::uint32_t>(fnv1a64(to.string()) ^
                                                                   static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())));
    std::filesystem::create_hard_link(from, tmp, ec);
    if (ec) {
        ec.clear();
        std::filesystem::copy_file(from, tmp, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) return false;
    }
    std::filesystem::rename(tmp, to, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

// Least recently used entries go first once the cache is over its size limit.
void trim_shared_cache(const fs::Path& dir) {
    const std::uint64_t limit = shared_cache_limit();
    struct Entry {
        fs::Path path;
        std::uint64_t size;
        std::filesystem::file_time_type time;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec) || e.path().extension() != ".vcooked") continue;
        const auto size = e.file_size(ec);
        if (ec) continue;
        entries.push_back({e.path(), size, e.last_write_time(ec)});
        total += size;
    }
    if (total <= limit) return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
    for (const Entry& e : entries) {
        if (total <= limit) break;
        if (std::filesystem::remove(e.path, ec)) total -= e.size;
    }
}

} // namespace

fs::Path shared_cooked_cache_dir() {
    if (const char* e = std::getenv("GAMUT_SHARED_CACHE")) {
        const std::string_view v(e);
        if (v == "off" || v == "0" || v == "none") return {};
        if (!v.empty()) return fs::Path(v);
    }
#if defined(_WIN32)
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) return fs::Path(local) / "Gamut" / "Cache" / "cooked";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) return fs::Path(home) / "Library" / "Caches" / "Gamut" / "cooked";
#elif defined(__ANDROID__)
    return {};
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) return fs::Path(xdg) / "gamut" / "cooked";
    if (const char* home = std::getenv("HOME"); home && *home) return fs::Path(home) / ".cache" / "gamut" / "cooked";
#endif
    return {};
}

namespace {
// Labels from a .meta or index entry (ADR-0591); anything malformed is dropped.
std::vector<std::string> read_labels(const json::Value& v) {
    std::vector<std::string> out;
    if (!v.is_array()) return out;
    for (const json::Value& l : v.as_array())
        if (l.is_string()) out.push_back(l.as_string());
    return normalize_asset_labels(out);
}
json::Value labels_json(const std::vector<std::string>& labels) {
    json::Value a = json::Value::array();
    for (const auto& l : labels) a.push(l);
    return a;
}
} // namespace

bool is_importable(const AssetRecord& r) noexcept { return r.importer == "texture" || r.importer == "gltf"; }

AssetKind kind_for_extension(std::string_view extension) noexcept {
    std::string e;
    for (const char c : extension) e.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".tga" || e == ".bmp" || e == ".webp" || e == ".ktx2" || e == ".hdr" || e == ".ies")
        return AssetKind::Texture; // .ies: photometric profile baked to a light cookie (ADR-0235)
    if (e == ".gltf" || e == ".glb" || e == ".fbx" || e == ".obj" || e == ".mhm" || e == ".blend")
        return AssetKind::Model; // .mhm: ADR-0431; .blend through Blender: ADR-1157
    if (e == ".vscene") return AssetKind::Scene;
    if (e == ".luau" || e == ".vgraph") return AssetKind::Script;
    if (e == ".vprefab") return AssetKind::Prefab;
    if (e == ".vmat") return AssetKind::Material;
    if (e == ".vshader" || e == ".vmatgraph") return AssetKind::Shader;
    if (e == ".vsheet") return AssetKind::SpriteSheet;
    if (e == ".vtileset") return AssetKind::Tileset;
    if (e == terrain::kTerrainExtension) return AssetKind::Terrain;
    if (e == ".vbt") return AssetKind::BehaviorTree;
    if (e == ".vseq") return AssetKind::Sequence;
    if (e == ".vstrings") return AssetKind::StringTable;
    if (e == ".vanim") return AssetKind::AnimController;
    if (e == ".vdlg") return AssetKind::Dialogue; // screenplay (ADR-0351)
    if (e == ".vtable") return AssetKind::DataTable; // CSV with typed columns (ADR-1153)
    if (e == ".vcurve") return AssetKind::Curve;     // keyed float channels (ADR-1158)
    if (e == ".vgroom") return AssetKind::Groom;     // strand groom (ADR-1929)
    if (e == ".vpcg") return AssetKind::ProceduralGraph; // procedural content graph (ADR-2686)
    if (e == ".wav" || e == ".ogg" || e == ".mp3" || e == ".flac" || e == ".vsnd") return AssetKind::Audio; // .vsnd: sound graph (ADR-2512)
    return AssetKind::Unknown;
}

Result<std::unique_ptr<AssetDatabase>> AssetDatabase::open(const fs::Path& project_root, RefreshReport* report) {
    std::error_code ec;
    if (!std::filesystem::is_directory(project_root, ec))
        return make_error(ErrorCode::NotFound, std::format("project directory not found: {}", project_root.string()));
    std::unique_ptr<AssetDatabase> db(new AssetDatabase(std::filesystem::absolute(project_root)));
    std::filesystem::create_directories(db->assets_dir(), ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", db->assets_dir().string(), ec.message()));
    std::filesystem::create_directories(db->cache_dir(), ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", db->cache_dir().string(), ec.message()));
    RefreshReport r = db->refresh();
    for (const auto& e : r.errors) GAMUT_LOG_WARN("assets", "{}", e);
    if (report) *report = std::move(r);
    return db;
}

Result<std::unique_ptr<AssetDatabase>> AssetDatabase::open_packaged(const fs::Path& project_root) {
    std::unique_ptr<AssetDatabase> db(new AssetDatabase(std::filesystem::absolute(project_root)));
    db->packaged_ = true;
    auto text = fs::read_text(db->index_path(), 64u << 20);
    if (!text) return make_error(ErrorCode::NotFound, std::format("not an exported game (no asset index): {}", text.error().message));
    auto doc = json::parse(*text);
    if (!doc) return std::move(doc).error();
    // `extra` documents come from DLC packs (ADR-2451): they may only add assets.
    const auto add_index = [&](const json::Value& index, bool extra, const std::string& where) -> Status {
        if (index["gamut_asset_index"].as_int(0) != 1 || !index["assets"].is_array())
            return make_error(ErrorCode::VersionMismatch, std::format("unsupported asset index version{}", where));
        for (const json::Value& a : index["assets"].as_array()) {
            AssetRecord r;
            auto path = fs::sanitize_relative(a["path"].as_string_or(""));
            if (!path || !Uuid::parse(a["uuid"].as_string_or(""), r.uuid) || r.uuid.is_nil())
                return make_error(ErrorCode::ParseError, std::format("invalid asset index entry{}", where));
            r.path = *path;
            r.kind = kind_for_extension(fs::Path(r.path).extension().string());
            r.importer = a["importer"].as_string_or("");
            r.settings = a["settings"].is_object() ? a["settings"] : json::Value::object();
            r.labels = read_labels(a["labels"]);
            if (const auto it = db->by_uuid_.find(r.uuid); it != db->by_uuid_.end()) {
                // A DLC built after a patch may list an asset the patched game already has.
                if (extra && db->records_[it->second].path == r.path) continue;
                return make_error(ErrorCode::ParseError, std::format("duplicate UUID in asset index{}", where));
            }
            if (extra && db->by_path_.contains(r.path))
                return make_error(ErrorCode::ParseError, std::format("asset '{}'{} is already in the game", r.path, where));
            db->by_uuid_.emplace(r.uuid, db->records_.size());
            db->by_path_.emplace(r.path, db->records_.size());
            db->records_.push_back(std::move(r));
        }
        return {};
    };
    GAMUT_TRY_STATUS(add_index(*doc, false, ""));
    const fs::Path extra_dir = db->root_ / ".gamut" / std::string(kExtraIndexFolder);
    for (const std::string& f : fs::list_files(extra_dir)) {
        if (!f.ends_with(".json") || f.find('/') != std::string::npos) continue;
        auto extra = fs::read_text(extra_dir / f, 64u << 20);
        if (!extra) return std::move(extra).error();
        auto edoc = json::parse(*extra);
        if (!edoc) return make_error(ErrorCode::ParseError, std::format("{}: {}", f, edoc.error().message));
        GAMUT_TRY_STATUS(add_index(*edoc, true, std::format(" (DLC index {})", f)));
    }
    return db;
}


std::optional<std::string> normalize_asset_label(std::string_view label) {
    std::string out;
    bool space = false;
    for (const char c0 : label) {
        const auto c = static_cast<unsigned char>(c0);
        if (c == ' ' || c == '\t') {
            space = !out.empty();
            continue;
        }
        if (space) out += '-';
        space = false;
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
        else if (c == '-' || c == '_' || c == '.') out += static_cast<char>(c);
        else return std::nullopt;
    }
    if (out.empty() || out.size() > kMaxAssetLabelLength) return std::nullopt;
    return out;
}

std::vector<std::string> normalize_asset_labels(const std::vector<std::string>& labels) {
    std::vector<std::string> out;
    for (const auto& l : labels)
        if (auto n = normalize_asset_label(l)) out.push_back(std::move(*n));
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.size() > kMaxAssetLabels) out.resize(kMaxAssetLabels);
    return out;
}

json::Value AssetDatabase::index_json() const {
    json::Value assets = json::Value::array();
    for (const AssetRecord& r : records()) {
        json::Value a = json::Value::object();
        a.set("uuid", r.uuid.to_string());
        a.set("path", r.path);
        a.set("importer", r.importer);
        a.set("settings", r.settings);
        if (!r.labels.empty()) a.set("labels", labels_json(r.labels));
        assets.push(std::move(a));
    }
    json::Value doc = json::Value::object();
    doc.set("gamut_asset_index", 1);
    doc.set("assets", std::move(assets));
    return doc;
}

fs::Path AssetDatabase::source_path(const AssetRecord& r) const { return assets_dir() / fs::Path(r.path); }

fs::Path AssetDatabase::cooked_path(const Uuid& uuid) const { return cache_dir() / (uuid.to_string() + ".vcooked"); }
fs::Path AssetDatabase::skeleton_path(const Uuid& uuid) const { return cache_dir() / (uuid.to_string() + ".vskel"); }

namespace {
std::string meta_text(const AssetRecord& r, int version) {
    json::Value meta = json::Value::object();
    meta.set("gamut_meta", version);
    meta.set("uuid", r.uuid.to_string());
    meta.set("importer", r.importer);
    meta.set("settings", r.settings);
    if (!r.labels.empty()) meta.set("labels", labels_json(r.labels));
    return json::stringify(meta, true) + "\n";
}
} // namespace

Status AssetDatabase::write_meta(const AssetRecord& r) const {
    return fs::write_text_atomic(fs::Path(source_path(r).string() + ".meta"), meta_text(r, kMetaVersion));
}

Result<bool> AssetDatabase::create_meta(const AssetRecord& r) const {
    return fs::write_text_if_absent(fs::Path(source_path(r).string() + ".meta"), meta_text(r, kMetaVersion));
}

RefreshReport AssetDatabase::refresh() {
    RefreshReport report;
    if (packaged_) return report;
    std::vector<std::string> sources;
    std::set<std::string> metas;
    const fs::Path base = assets_dir();
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(base, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const fs::Path& p = it->path();
        const std::string name = p.filename().string();
        if (!name.empty() && name[0] == '.') {
            if (it->is_directory()) it.disable_recursion_pending();
            continue;
        }
        std::error_code fe; // non-throwing: files may vanish while we walk
        if (!it->is_regular_file(fe) || fe) continue;
        const std::string rel = p.lexically_relative(base).generic_string();
        if (p.extension() == ".meta") metas.insert(rel.substr(0, rel.size() - 5));
        else sources.push_back(rel);
    }
    std::sort(sources.begin(), sources.end());

    std::vector<AssetRecord> records;
    std::unordered_map<Uuid, std::size_t, UuidHash> by_uuid;
    for (const std::string& rel : sources) {
        AssetRecord r;
        r.path = rel;
        r.kind = kind_for_extension(fs::Path(rel).extension().string());
        const fs::Path meta_path = fs::Path((base / fs::Path(rel)).string() + ".meta");
        bool write = false;
        if (metas.erase(rel)) {
            auto text = fs::read_text(meta_path, 1u << 20);
            auto doc = text ? json::parse(*text) : Result<json::Value>(std::move(text).error());
            if (!doc || !doc->is_object() || !Uuid::parse((*doc)["uuid"].as_string_or(""), r.uuid) || r.uuid.is_nil()) {
                report.errors.push_back(std::format("{}.meta is invalid; asset ignored until fixed", rel));
                continue;
            }
            r.importer = (*doc)["importer"].as_string_or(default_importer(r.kind));
            r.settings = (*doc)["settings"].is_object() ? (*doc)["settings"] : default_settings(r.importer, rel);
            r.labels = read_labels((*doc)["labels"]);
        } else {
            r.uuid = Uuid::generate();
            r.importer = default_importer(r.kind);
            // New assets take their folder's default import preset (ADR-0605).
            r.settings = settings_with_folder_default(root_, rel, r.importer, default_settings(r.importer, rel));
            write = true;
            report.added.push_back(rel);
        }
        if (write) {
            // A new sidecar is created exclusively: another database open on the same project
            // (Studio's background project check, `gamut check`, a second editor) may be giving
            // the same file its identity right now, and the first writer must win everywhere.
            auto created = create_meta(r);
            if (!created) {
                report.errors.push_back(std::format("{}: {}", rel, created.error().message));
            } else if (!*created) {
                if (!report.added.empty() && report.added.back() == rel) report.added.pop_back();
                auto text = fs::read_text(meta_path, 1u << 20);
                auto doc = text ? json::parse(*text) : Result<json::Value>(std::move(text).error());
                Uuid theirs;
                if (doc && doc->is_object() && Uuid::parse((*doc)["uuid"].as_string_or(""), theirs) && !theirs.is_nil()) {
                    r.uuid = theirs;
                    r.importer = (*doc)["importer"].as_string_or(default_importer(r.kind));
                    r.settings = (*doc)["settings"].is_object() ? (*doc)["settings"] : default_settings(r.importer, rel);
                    r.labels = read_labels((*doc)["labels"]);
                } else {
                    report.errors.push_back(std::format("{}.meta is invalid; asset ignored until fixed", rel));
                    continue;
                }
            }
            write = false;
        }
        if (by_uuid.contains(r.uuid)) {
            // A copied file+meta pair: the later path (sorted order) gets a fresh identity.
            r.uuid = Uuid::generate();
            write = true;
            report.reassigned.push_back(rel);
        }
        if (write) {
            if (auto st = write_meta(r); !st.ok()) report.errors.push_back(std::format("{}: {}", rel, st.error().message));
        }
        by_uuid.emplace(r.uuid, records.size());
        records.push_back(std::move(r));
    }
    report.missing.assign(metas.begin(), metas.end());

    std::lock_guard lock(mutex_);
    records_ = std::move(records);
    by_uuid_ = std::move(by_uuid);
    by_path_.clear();
    for (std::size_t i = 0; i < records_.size(); ++i) by_path_.emplace(records_[i].path, i);
    return report;
}

const AssetRecord* AssetDatabase::find(const Uuid& uuid) const {
    std::lock_guard lock(mutex_);
    const auto it = by_uuid_.find(uuid);
    return it == by_uuid_.end() ? nullptr : &records_[it->second];
}

const AssetRecord* AssetDatabase::find_path(std::string_view relative) const {
    std::lock_guard lock(mutex_);
    const auto it = by_path_.find(std::string(relative));
    return it == by_path_.end() ? nullptr : &records_[it->second];
}

std::vector<AssetRecord> AssetDatabase::records() const {
    std::lock_guard lock(mutex_);
    return records_;
}

Result<std::uint64_t> AssetDatabase::source_key(const AssetRecord& r) const {
    const std::string salt = std::format("{}/{}/{}", r.importer, importer_version(r.importer), json::stringify(r.settings, false));
    return hash_file_seeded(source_path(r), fnv1a64(salt));
}

Result<bool> AssetDatabase::is_up_to_date(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec) return make_error(ErrorCode::NotFound, "unknown asset " + uuid.to_string());
    const AssetRecord r = *rec;
    if (!importable(r)) return true;
    if (packaged_) return fs::exists(cooked_path(uuid));
    auto prefix = read_prefix(cooked_path(uuid), 1u << 20);
    if (!prefix) return false;
    auto header = read_header(*prefix);
    if (!header) return false;
    auto key = source_key(r);
    if (!key) return std::move(key).error();
    if (header->key != *key) return false;
    for (const auto& dep : header->dependencies) {
        auto h = hash_file(root_ / fs::Path(dep.path));
        if (!h || *h != dep.hash) return false;
    }
    return true;
}

Result<bool> AssetDatabase::import(const Uuid& uuid, std::vector<std::string>* messages, const std::atomic<bool>* cancel) {
    const ImportCancelScope cancel_scope(cancel ? cancel : import_cancel_flag());
    if (import_cancel_requested()) return import_cancelled_error();
    const AssetRecord* rec = find(uuid);
    if (!rec) return make_error(ErrorCode::NotFound, "unknown asset " + uuid.to_string());
    const AssetRecord r = *rec;
    if (!importable(r)) return false;
    if (packaged_) {
        if (fs::exists(cooked_path(uuid))) return false;
        return make_error(ErrorCode::NotFound, std::format("{}: cooked data missing from the exported game", r.path));
    }
    auto fresh = is_up_to_date(uuid);
    if (!fresh) return std::move(fresh).error();
    if (*fresh) return false;

    auto key = source_key(r);
    if (!key) return std::move(key).error();
    const fs::Path shared_dir = shared_cooked_cache_dir();
    const fs::Path shared = shared_dir.empty() ? fs::Path{} : shared_entry(shared_dir, r, *key);
    if (!shared.empty()) {
        // An entry only counts when its header carries the same key and no dependency files
        // (it was written that way; this guards against foreign or truncated files).
        if (auto prefix = read_prefix(shared, 1u << 20)) {
            auto header = read_header(*prefix);
            if (header && header->key == *key && header->dependencies.empty() && link_or_copy(shared, cooked_path(uuid))) {
                std::error_code ec;
                std::filesystem::last_write_time(shared, std::filesystem::file_time_type::clock::now(), ec);
                ++shared_hits_;
                return true;
            }
        }
    }
    CookedHeader header;
    header.key = *key;
    std::vector<std::uint8_t> bytes;
    bool clean = true; // no importer warnings: a later cache hit would not repeat them
    const fs::Path src = source_path(r);
    if (r.importer == "texture") {
        auto tex = import_texture(src, TextureImportSettings::from_json(r.settings));
        if (!tex) return tex.error().code == ErrorCode::Cancelled ? std::move(tex).error()
                                                                 : make_error(tex.error().code, std::format("{}: {}", r.path, tex.error().message));
        bytes = serialize(header, *tex);
    } else {
        ImportResult result;
        std::string ext = src.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const ModelImportSettings settings = ModelImportSettings::from_json(r.settings);
        auto model = ext == ".mhm"                   ? import_mhm(src, default_makehuman_dir())
                     : ext == ".fbx" || ext == ".obj" ? import_fbx(src, settings, assets_dir(), &result)
                     : ext == ".blend"                ? import_blend(src, settings, &result)
                                                      : import_gltf(src, settings, assets_dir(), &result);
        clean = result.warnings.empty();
        if (messages)
            for (const auto& w : result.warnings) messages->push_back(std::format("{}: warning: {}", r.path, w));
        if (!model) return model.error().code == ErrorCode::Cancelled ? std::move(model).error()
                                                                     : make_error(model.error().code, std::format("{}: {}", r.path, model.error().message));
        for (const auto& dep : result.dependencies) {
            auto h = hash_file(dep);
            if (!h) return std::move(h).error();
            header.dependencies.push_back(
                {std::filesystem::relative(std::filesystem::weakly_canonical(dep), std::filesystem::weakly_canonical(root_))
                     .generic_string(),
                 *h});
        }
        bytes = serialize(header, *model);
    }
    // Last check before the cooked file is replaced: a cancelled import leaves the previous one.
    if (import_cancel_requested()) return import_cancelled_error();
    if (auto st = fs::write_atomic(cooked_path(uuid), bytes); !st.ok()) return std::move(st).error();
    // Share clean, self-contained results worth sharing (small ones cook faster than they link).
    if (!shared.empty() && clean && header.dependencies.empty() && bytes.size() >= (std::size_t{256} << 10)) {
        std::error_code ec;
        if (!std::filesystem::exists(shared, ec) && link_or_copy(cooked_path(uuid), shared)) trim_shared_cache(shared_dir);
    }
    return true;
}

ImportReport AssetDatabase::import_all(jobs::JobSystem* jobs) {
    if (packaged_) return {};
    std::vector<Uuid> todo;
    for (const auto& r : records())
        if (importable(r)) todo.push_back(r.uuid);
    struct Outcome {
        int state{0}; // 0 up to date, 1 imported, 2 failed
        std::vector<std::string> messages;
    };
    std::vector<Outcome> outcomes(todo.size());
    auto work = [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) {
            auto res = import(todo[i], &outcomes[i].messages);
            if (!res) {
                outcomes[i].state = 2;
                outcomes[i].messages.push_back(res.error().message);
            } else {
                outcomes[i].state = *res ? 1 : 0;
            }
        }
    };
    if (jobs && todo.size() > 1) jobs->parallel_for(0, todo.size(), 1, work);
    else work(0, todo.size());
    ImportReport report;
    for (auto& o : outcomes) {
        if (o.state == 0) ++report.up_to_date;
        else if (o.state == 1) ++report.imported;
        else ++report.failed;
        for (auto& m : o.messages) report.messages.push_back(std::move(m));
    }
    return report;
}

void AssetDatabase::set_shipped_preview(std::shared_ptr<const ShippedTextures> shipped) {
    std::lock_guard lock(mutex_);
    shipped_ = packaged_ ? nullptr : std::move(shipped);
}

std::shared_ptr<const ShippedTextures> AssetDatabase::shipped_preview() const {
    std::lock_guard lock(mutex_);
    return shipped_;
}

Result<fs::Path> AssetDatabase::load_path(const AssetRecord& r) const {
    const auto shipped = shipped_preview();
    if (!shipped) return cooked_path(r.uuid);
    return shipped->shipped_path(r, cooked_path(r.uuid));
}

Result<CookedTexture> AssetDatabase::load_texture(const Uuid& uuid) {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->importer != "texture") return make_error(ErrorCode::NotFound, "no texture asset " + uuid.to_string());
    auto imported = import(uuid);
    if (!imported) {
        // Keep using the last good import (e.g. a source saved half-way while hot reloading).
        std::error_code ec;
        if (packaged_ || !std::filesystem::is_regular_file(cooked_path(uuid), ec)) return std::move(imported).error();
        GAMUT_LOG_WARN("assets", "{}; using the previous import", imported.error().message);
    }
    auto path = load_path(*rec);
    if (!path) return std::move(path).error();
    auto bytes = fs::read_binary(*path);
    if (!bytes) return std::move(bytes).error();
    return deserialize_texture(*bytes);
}

Result<CookedModel> AssetDatabase::load_model(const Uuid& uuid, const VariantFilter& keep) {
    GAMUT_PROFILE_SCOPE("assets.load_model");
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->importer != "gltf") return make_error(ErrorCode::NotFound, "no model asset " + uuid.to_string());
    auto imported = import(uuid);
    if (!imported) {
        // Keep using the last good import (e.g. a source saved half-way while hot reloading).
        std::error_code ec;
        if (packaged_ || !std::filesystem::is_regular_file(cooked_path(uuid), ec)) return std::move(imported).error();
        GAMUT_LOG_WARN("assets", "{}; using the previous import", imported.error().message);
    }
    auto path = load_path(*rec);
    if (!path) return std::move(path).error();
    auto bytes = fs::map_file(*path); // no file-sized copy next to the decoded model
    if (!bytes) return std::move(bytes).error();
    return keep ? deserialize_model(bytes->bytes(), keep) : deserialize_model(bytes->bytes());
}

Result<CookedModel> AssetDatabase::load_model_geometry(const Uuid& uuid) {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->importer != "gltf") return make_error(ErrorCode::NotFound, "no model asset " + uuid.to_string());
    if (auto imported = import(uuid); !imported) {
        std::error_code ec;
        if (packaged_ || !std::filesystem::is_regular_file(cooked_path(uuid), ec)) return std::move(imported).error();
    }
    auto view = fs::map_file(cooked_path(uuid));
    if (!view) return std::move(view).error();
    return deserialize_model_geometry(view->bytes());
}

Result<CookedModel> AssetDatabase::load_model_skeleton(const Uuid& uuid) {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->importer != "gltf") return make_error(ErrorCode::NotFound, "no model asset " + uuid.to_string());
    if (auto imported = import(uuid); !imported) {
        std::error_code ec;
        if (packaged_ || !std::filesystem::is_regular_file(cooked_path(uuid), ec)) return std::move(imported).error();
    }
    if (packaged_) {
        // Exported games: a pack entry is decompressed whole on every read, so the small sidecar
        // saves decompressing tens of MB of textures and meshes per character.
        const fs::Path sidecar = skeleton_path(uuid);
        if (fs::exists(sidecar)) {
            auto view = fs::map_file(sidecar);
            if (!view) return std::move(view).error();
            return deserialize_model_skeleton(view->bytes());
        }
    }
    // Mapped, so only the pages the skeleton decoder touches are read (the textures and meshes
    // that make up nearly all of a cooked character are skipped).
    auto view = fs::map_file(cooked_path(uuid));
    if (!view) return std::move(view).error();
    return deserialize_model_skeleton(view->bytes());
}

Result<CookedTexture> AssetDatabase::load_model_texture(const Uuid& uuid, std::uint32_t index, const VariantFilter& keep) {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->importer != "gltf") return make_error(ErrorCode::NotFound, "no model asset " + uuid.to_string());
    auto imported = import(uuid);
    if (!imported) {
        std::error_code ec;
        if (packaged_ || !std::filesystem::is_regular_file(cooked_path(uuid), ec)) return std::move(imported).error();
    }
    auto path = load_path(*rec);
    if (!path) return std::move(path).error();
    auto bytes = fs::map_file(*path); // only the pages up to this texture are read
    if (!bytes) return std::move(bytes).error();
    return deserialize_model_texture(bytes->bytes(), index, keep);
}

Status AssetDatabase::set_settings(const Uuid& uuid, json::Value settings) {
    if (packaged_) return make_error(ErrorCode::Unsupported, "exported games are read-only");
    AssetRecord copy;
    {
        std::lock_guard lock(mutex_);
        const auto it = by_uuid_.find(uuid);
        if (it == by_uuid_.end()) return make_error(ErrorCode::NotFound, "unknown asset " + uuid.to_string());
        records_[it->second].settings = std::move(settings);
        copy = records_[it->second];
    }
    return write_meta(copy);
}

Status AssetDatabase::set_labels(const Uuid& uuid, const std::vector<std::string>& labels) {
    if (packaged_) return make_error(ErrorCode::Unsupported, "exported games are read-only");
    AssetRecord copy;
    {
        std::lock_guard lock(mutex_);
        const auto it = by_uuid_.find(uuid);
        if (it == by_uuid_.end()) return make_error(ErrorCode::NotFound, "unknown asset " + uuid.to_string());
        records_[it->second].labels = normalize_asset_labels(labels);
        copy = records_[it->second];
    }
    return write_meta(copy);
}

std::vector<std::pair<std::string, std::size_t>> AssetDatabase::labels() const {
    std::map<std::string, std::size_t> counts;
    {
        std::lock_guard lock(mutex_);
        for (const auto& r : records_)
            for (const auto& l : r.labels) ++counts[l];
    }
    return {counts.begin(), counts.end()};
}

animation::SetProvider animation_provider(AssetDatabase& db) {
    return [&db](const Uuid& uuid) -> std::shared_ptr<const animation::AnimationSet> {
        const AssetRecord* r = db.find(uuid);
        if (!r || r->kind != AssetKind::Model) return nullptr;
        auto model = db.load_model_skeleton(uuid);
        if (!model || model->nodes.empty()) return nullptr;
        return std::make_shared<animation::AnimationSet>(make_animation_set(*model));
    };
}

} // namespace gamut::assets

namespace gamut::assets {

Result<MaterialAsset> AssetDatabase::load_material(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->kind != AssetKind::Material)
        return make_error(ErrorCode::NotFound, "material asset " + uuid.to_string() + " not found");
    return load_material_file(source_path(*rec));
}

Result<MaterialAsset> AssetDatabase::resolve_material(const Uuid& uuid) const {
    std::vector<MaterialAsset> chain; // leaf first
    std::vector<Uuid> ids;
    Uuid cur = uuid;
    for (;;) {
        if (std::find(ids.begin(), ids.end(), cur) != ids.end()) {
            std::string path;
            for (const Uuid& id : ids) {
                const AssetRecord* r = find(id);
                path += (r ? r->path : id.to_string()) + " -> ";
            }
            const AssetRecord* r = find(cur);
            return make_error(ErrorCode::InvalidArgument, "material inheritance cycle: " + path + (r ? r->path : cur.to_string()));
        }
        if (ids.size() >= kMaxMaterialDepth)
            return make_error(ErrorCode::LimitExceeded, std::format("material {} has more than {} parent levels", uuid.to_string(),
                                                                    kMaxMaterialDepth));
        auto m = load_material(cur);
        if (!m) {
            if (ids.empty()) return std::move(m).error();
            const AssetRecord* child = find(ids.back());
            return make_error(ErrorCode::NotFound, std::format("{}: parent material {} is missing ({})",
                                                               child ? child->path : ids.back().to_string(), cur.to_string(),
                                                               m.error().message));
        }
        ids.push_back(cur);
        const Uuid parent = m->parent;
        chain.push_back(std::move(m).value());
        if (parent.is_nil()) break;
        cur = parent;
    }
    MaterialAsset out = chain.back();
    for (std::size_t i = chain.size() - 1; i-- > 0;) out = apply_instance(out, chain[i]);
    return out;
}

Result<std::string> AssetDatabase::load_shader_source(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->kind != AssetKind::Shader)
        return make_error(ErrorCode::NotFound, "shader asset " + uuid.to_string() + " not found");
    return fs::read_text(source_path(*rec), 1u << 20);
}

Result<animation::SpriteSheet> AssetDatabase::load_sprite_sheet(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->kind != AssetKind::SpriteSheet)
        return make_error(ErrorCode::NotFound, "sprite sheet asset " + uuid.to_string() + " not found");
    const std::string path = rec->path; // records may move when the database refreshes
    auto sheet = animation::load_sprite_sheet_file(source_path(*rec));
    if (!sheet) return make_error(sheet.error().code, std::format("{}: {}", path, sheet.error().message));
    if (!sheet->texture.is_nil()) {
        const AssetRecord* tex = find(sheet->texture);
        if (!tex || tex->kind != AssetKind::Texture)
            return make_error(ErrorCode::NotFound, std::format("{}: texture {} is not a texture asset", path, sheet->texture.to_string()));
    }
    return sheet;
}

Result<tilemap::Tileset> AssetDatabase::load_tileset(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->kind != AssetKind::Tileset)
        return make_error(ErrorCode::NotFound, "tile set asset " + uuid.to_string() + " not found");
    const std::string path = rec->path;
    auto tileset = tilemap::load_tileset_file(source_path(*rec));
    if (!tileset) return make_error(tileset.error().code, std::format("{}: {}", path, tileset.error().message));
    if (!tileset->texture.is_nil()) {
        const AssetRecord* tex = find(tileset->texture);
        if (!tex || tex->kind != AssetKind::Texture)
            return make_error(ErrorCode::NotFound, std::format("{}: texture {} is not a texture asset", path, tileset->texture.to_string()));
    }
    return tileset;
}

Result<terrain::Heightfield> AssetDatabase::load_terrain(const Uuid& uuid) const {
    const AssetRecord* rec = find(uuid);
    if (!rec || rec->kind != AssetKind::Terrain)
        return make_error(ErrorCode::NotFound, "terrain asset " + uuid.to_string() + " not found");
    auto hf = terrain::load_file(source_path(*rec));
    if (!hf) return make_error(hf.error().code, std::format("{}: {}", rec->path, hf.error().message));
    return hf;
}

terrain::TerrainProvider terrain_provider(AssetDatabase& db) {
    return [&db](const Uuid& uuid) -> std::shared_ptr<terrain::Heightfield> {
        auto hf = db.load_terrain(uuid);
        if (!hf) {
            GAMUT_LOG_WARN("assets", "{}", hf.error().message);
            return nullptr;
        }
        return std::make_shared<terrain::Heightfield>(std::move(*hf));
    };
}

std::shared_ptr<const physics::CollisionMesh> collision_mesh(const render::MeshData& mesh) {
    std::vector<math::Vec3> positions;
    positions.reserve(mesh.vertices.size());
    for (const render::Vertex3D& v : mesh.vertices) positions.push_back(v.position);
    auto made = physics::make_collision_mesh(std::move(positions), mesh.indices);
    if (!made) {
        GAMUT_LOG_WARN("assets", "collision mesh: {}", made.error().message);
        return nullptr;
    }
    return *made;
}

std::shared_ptr<const physics::CollisionMesh> primitive_collision_mesh(std::string_view name) {
    // Same parameters as runtime::GpuAssetCache::primitive. Built once and shared by every cache
    // (immutable; function-local statics are thread-safe).
    if (name == "cube") {
        static const auto mesh = collision_mesh(render::make_cube());
        return mesh;
    }
    if (name == "sphere") {
        static const auto mesh = collision_mesh(render::make_uv_sphere());
        return mesh;
    }
    if (name == "plane") {
        static const auto mesh = collision_mesh(render::make_plane({1, 1}));
        return mesh;
    }
    if (name == "cylinder") {
        static const auto mesh = collision_mesh(render::make_cylinder());
        return mesh;
    }
    return nullptr;
}

physics::CollisionMeshProvider collision_mesh_provider(AssetDatabase& db) {
    return [&db](const physics::CollisionMeshSource& src) -> std::shared_ptr<const physics::CollisionMesh> {
        if (src.model.is_nil()) {
            auto mesh = primitive_collision_mesh(src.primitive);
            if (!mesh) GAMUT_LOG_WARN("assets", "collision mesh: unknown primitive '{}'", src.primitive);
            return mesh;
        }
        auto model = db.load_model_geometry(src.model);
        if (!model) {
            GAMUT_LOG_WARN("assets", "collision mesh: {}", model.error().message);
            return nullptr;
        }
        if (src.mesh_index >= model->meshes.size()) {
            GAMUT_LOG_WARN("assets", "collision mesh: model {} has {} meshes, mesh_index {} is out of range",
                            src.model.to_string(), model->meshes.size(), src.mesh_index);
            return nullptr;
        }
        return collision_mesh(model->meshes[src.mesh_index].data);
    };
}

tilemap::TilesetProvider tileset_provider(AssetDatabase& db) {
    return [&db](const Uuid& uuid) -> std::shared_ptr<const tilemap::Tileset> {
        auto tileset = db.load_tileset(uuid);
        if (!tileset) {
            GAMUT_LOG_WARN("assets", "{}", tileset.error().message);
            return nullptr;
        }
        return std::make_shared<tilemap::Tileset>(std::move(*tileset));
    };
}

animation::SheetProvider sprite_sheet_provider(AssetDatabase& db) {
    return [&db](const Uuid& uuid) -> std::shared_ptr<const animation::SpriteSheet> {
        auto sheet = db.load_sprite_sheet(uuid);
        if (!sheet) {
            GAMUT_LOG_WARN("assets", "{}", sheet.error().message);
            return nullptr;
        }
        return std::make_shared<animation::SpriteSheet>(std::move(*sheet));
    };
}

} // namespace gamut::assets
