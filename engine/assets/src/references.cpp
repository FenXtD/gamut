// SPDX-License-Identifier: Apache-2.0
// Asset reference index, reference-safe rename/move and delete (ADR-0175).
#include "gamut/assets/references.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <chrono>
#include <format>
#include <optional>
#include <fstream>
#include <map>
#include <set>
#include <unordered_map>

namespace gamut::assets {
namespace {

namespace sfs = std::filesystem;
constexpr std::uint64_t kMaxScanBytes = 16ull << 20;
constexpr std::uint64_t kMaxGlbRewriteBytes = 1ull << 30; // a .glb whose texture URI is rewritten (ADR-1535)

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Files that cannot name another asset: decoded media, model containers and archives.
bool binary_extension(const std::string& ext) {
    static const std::set<std::string> kBinary = {".png", ".jpg", ".jpeg", ".tga", ".bmp", ".webp", ".hdr", ".exr", ".ktx2", ".dds",
                                                  ".glb", ".fbx", ".bin", ".wav", ".ogg", ".mp3", ".flac", ".ttf", ".otf",
                                                  ".zip", ".vpak", ".meta", ".blend", ".psd"};
    return kBinary.contains(ext);
}

bool is_hex(char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }

// "8-4-4-4-12" hex at text[i].
bool uuid_at(std::string_view text, std::size_t i) {
    if (i + 36 > text.size()) return false;
    for (std::size_t k = 0; k < 36; ++k) {
        const char c = text[i + k];
        if (k == 8 || k == 13 || k == 18 || k == 23) {
            if (c != '-') return false;
        } else if (!is_hex(c)) {
            return false;
        }
    }
    return i + 36 == text.size() || !is_hex(text[i + 36]);
}

// The records the scan looks names up in (ADR-1536): a copy, so the scan can run on a worker
// thread while the database refreshes on the UI thread.
struct RecordLookup {
    std::vector<AssetRecord> recs;
    std::unordered_map<Uuid, std::size_t, UuidHash> by_uuid;
    std::unordered_map<std::string, std::size_t> by_path;
    explicit RecordLookup(std::vector<AssetRecord> r) : recs(std::move(r)) {
        for (std::size_t i = 0; i < recs.size(); ++i) {
            by_uuid.emplace(recs[i].uuid, i);
            by_path.emplace(recs[i].path, i);
        }
    }
    [[nodiscard]] const AssetRecord* find(const Uuid& u) const {
        const auto it = by_uuid.find(u);
        return it == by_uuid.end() ? nullptr : &recs[it->second];
    }
    [[nodiscard]] const AssetRecord* find_path(std::string_view p) const {
        const auto it = by_path.find(std::string(p));
        return it == by_path.end() ? nullptr : &recs[it->second];
    }
};

void scan_text(const RecordLookup& db, const std::string& file, std::string_view text, std::vector<AssetReference>& out) {
    std::map<std::pair<Uuid, bool>, std::uint32_t> found;
    const AssetRecord* self = file.starts_with("assets/") ? db.find_path(std::string_view(file).substr(7)) : nullptr;
    // UUIDs.
    for (std::size_t i = 0; i + 36 <= text.size(); ++i) {
        if (!is_hex(text[i]) || (i > 0 && is_hex(text[i - 1])) || !uuid_at(text, i)) continue;
        Uuid u;
        if (Uuid::parse(text.substr(i, 36), u) && !u.is_nil()) {
            if (const AssetRecord* r = db.find(u); r && r != self) ++found[{u, false}];
        }
        i += 35;
    }
    // Quoted asset paths ("audio/hit.wav" or 'audio/hit.wav', optionally prefixed "assets/").
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char q = text[i];
        if (q != '"' && q != '\'') continue;
        const std::size_t end = text.find(q, i + 1);
        if (end == std::string_view::npos) break;
        std::string_view lit = text.substr(i + 1, end - i - 1);
        if (!lit.empty() && lit.size() < 512 && lit.find('\n') == std::string_view::npos && lit.find('.') != std::string_view::npos) {
            if (lit.starts_with("assets/")) lit.remove_prefix(7);
            if (const AssetRecord* r = db.find_path(lit); r && r != self) ++found[{r->uuid, true}];
        }
        i = end;
    }
    for (const auto& [key, n] : found) out.push_back({file, key.first, key.second, n});
}

void scan_dir(const RecordLookup& db, const fs::Path& root, const fs::Path& dir, std::vector<AssetReference>& out, std::size_t& scanned) {
    std::error_code ec;
    if (!sfs::is_directory(dir, ec)) return;
    for (auto it = sfs::recursive_directory_iterator(dir, ec); !ec && it != sfs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::Path& p = it->path();
        const std::string name = p.filename().string();
        if (!name.empty() && name[0] == '.') {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec) || binary_extension(lower(p.extension().string()))) continue;
        if (it->file_size(ec) > kMaxScanBytes) continue;
        auto text = fs::read_text(p, kMaxScanBytes);
        if (!text || text->find('\0') != std::string::npos) continue;
        ++scanned;
        scan_text(db, sfs::relative(p, root, ec).generic_string(), *text, out);
    }
}

bool safe_relative(std::string_view rel) {
    if (rel.empty() || rel.front() == '/' || rel.back() == '/' || rel.find('\\') != std::string_view::npos ||
        rel.find(':') != std::string_view::npos)
        return false;
    std::size_t start = 0;
    while (start <= rel.size()) {
        const std::size_t slash = std::min(rel.find('/', start), rel.size());
        const std::string_view part = rel.substr(start, slash - start);
        if (part.empty() || part == "." || part == ".." || part.front() == '.' || part.ends_with(".meta")) return false;
        for (const char c : part)
            if (static_cast<unsigned char>(c) < 0x20 || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
        start = slash + 1;
    }
    return true;
}

std::string parent_of(std::string_view rel) {
    const auto slash = rel.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(rel.substr(0, slash));
}

void replace_all(std::string& s, std::string_view from, std::string_view to, std::size_t& n) {
    for (std::size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size())) {
        s.replace(pos, from.size(), to);
        ++n;
    }
}

constexpr std::size_t kMaxModelTextBytes = 64u << 20; // only the JSON or text is read

// Binary glTF (ADR-1535): a 12-byte header ("glTF", version 2, total length) and chunks of
// (length, type, data); the first chunk is the JSON document. Only that chunk is read.
constexpr std::uint32_t kGlbMagic = 0x46546C67u;  // "glTF"
constexpr std::uint32_t kGlbJson = 0x4E4F534Au;   // "JSON"
std::uint32_t le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}
void put_le32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

// The JSON chunk of a .glb, or nothing when the file is not a well-formed glTF 2 binary.
std::optional<std::string> glb_json(const fs::Path& glb) {
    std::ifstream in(glb, std::ios::binary);
    std::uint8_t head[20];
    if (!in.read(reinterpret_cast<char*>(head), sizeof head)) return std::nullopt;
    const std::uint32_t total = le32(head + 8), length = le32(head + 12);
    if (le32(head) != kGlbMagic || le32(head + 4) != 2 || le32(head + 16) != kGlbJson) return std::nullopt;
    if (length == 0 || length > kMaxModelTextBytes || 20ull + length > total) return std::nullopt;
    std::string json(length, '\0');
    if (!in.read(json.data(), static_cast<std::streamsize>(length))) return std::nullopt;
    return json;
}

// Replaces the JSON chunk of a .glb held in `bytes`, padding it with spaces to four bytes as the
// format requires and fixing the chunk and total lengths. Binary chunks are kept byte for byte.
bool replace_glb_json(std::vector<std::uint8_t>& bytes, std::string_view json) {
    if (bytes.size() < 20 || le32(bytes.data()) != kGlbMagic || le32(bytes.data() + 4) != 2 || le32(bytes.data() + 16) != kGlbJson)
        return false;
    const std::uint64_t old_len = le32(bytes.data() + 12);
    if (20 + old_len > bytes.size() || le32(bytes.data() + 8) != bytes.size()) return false;
    std::string padded(json);
    while (padded.size() % 4) padded += ' ';
    if (bytes.size() - old_len + padded.size() > 0xFFFFFFFFull) return false;
    std::vector<std::uint8_t> out(bytes.begin(), bytes.begin() + 20);
    out.insert(out.end(), padded.begin(), padded.end());
    out.insert(out.end(), bytes.begin() + static_cast<std::ptrdiff_t>(20 + old_len), bytes.end());
    put_le32(out.data() + 8, static_cast<std::uint32_t>(out.size()));
    put_le32(out.data() + 12, static_cast<std::uint32_t>(padded.size()));
    bytes = std::move(out);
    return true;
}

} // namespace

std::string project_relative(const AssetRecord& r) { return "assets/" + r.path; }

ReferenceIndex ReferenceIndex::build(const AssetDatabase& db) { return build(db.project_root(), db.records()); }

ReferenceIndex ReferenceIndex::build(const fs::Path& root, std::vector<AssetRecord> records) {
    ReferenceIndex idx;
    const RecordLookup db(std::move(records));
    const fs::Path assets_dir = root / "assets";
    scan_dir(db, root, root / "scenes", idx.refs_, idx.files_scanned_);
    scan_dir(db, root, assets_dir, idx.refs_, idx.files_scanned_);
    if (auto text = fs::read_text(root / "gamut.project", kMaxScanBytes); text) {
        ++idx.files_scanned_;
        scan_text(db, "gamut.project", *text, idx.refs_);
    }
    // Models naming files beside them (ADR-1356): glTF buffer and image URIs, OBJ mtllib and the
    // .mtl's maps. Relative to the model's folder, so the quoted-path scan above misses them.
    std::set<std::pair<std::string, Uuid>> seen;
    for (const AssetReference& r : idx.refs_) seen.emplace(r.file, r.target);
    for (const AssetRecord& rec : db.recs) {
        const std::string ext = lower(fs::Path(rec.path).extension().string());
        if (ext != ".gltf" && ext != ".glb" && ext != ".obj") continue;
        const std::string file = project_relative(rec);
        for (const std::string& c : model_companions(assets_dir / fs::Path(rec.path))) {
            const std::string path = (fs::Path(rec.path).parent_path() / c).lexically_normal().generic_string();
            const AssetRecord* t = db.find_path(path);
            if (!t || t->uuid == rec.uuid) continue;
            if (!seen.emplace(file, t->uuid).second) {
                for (AssetReference& r : idx.refs_)
                    if (r.file == file && r.target == t->uuid) r.by_model = true;
                continue;
            }
            AssetReference ref;
            ref.file = file;
            ref.target = t->uuid;
            ref.by_model = true;
            idx.refs_.push_back(std::move(ref));
        }
    }
    std::sort(idx.refs_.begin(), idx.refs_.end(), [](const AssetReference& a, const AssetReference& b) {
        return a.file != b.file ? a.file < b.file : a.target.to_string() < b.target.to_string();
    });
    return idx;
}

std::vector<AssetReference> ReferenceIndex::users(const Uuid& asset) const {
    std::vector<AssetReference> out;
    for (const auto& r : refs_)
        if (r.target == asset) {
            if (!out.empty() && out.back().file == r.file) {
                out.back().count += r.count; // referenced both by UUID and by path
                out.back().by_path = out.back().by_path || r.by_path;
                out.back().by_model = out.back().by_model || r.by_model;
            } else {
                out.push_back(r);
            }
        }
    return out;
}

std::vector<AssetReference> ReferenceIndex::dependencies(std::string_view file) const {
    std::vector<AssetReference> out;
    for (const auto& r : refs_)
        if (r.file == file) out.push_back(r);
    return out;
}

std::vector<Uuid> ReferenceIndex::unreferenced(const AssetDatabase& db) const {
    std::unordered_map<Uuid, bool, UuidHash> used;
    for (const auto& r : refs_) used[r.target] = true;
    std::vector<Uuid> out;
    for (const auto& rec : db.records())
        if (rec.kind != AssetKind::Scene && !used.contains(rec.uuid)) out.push_back(rec.uuid);
    return out;
}

Result<RenameReport> rename_asset(AssetDatabase& db, const Uuid& asset, std::string_view new_relative) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    const AssetRecord* rec = db.find(asset);
    if (!rec) return make_error(ErrorCode::NotFound, "asset not found");
    const AssetRecord r = *rec; // copy: refresh() below replaces the records
    if (!safe_relative(new_relative))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a valid name (no '..', hidden names or special characters)", new_relative));
    if (new_relative == r.path) return make_error(ErrorCode::InvalidArgument, "the new name is the same as the old one");
    const std::string old_ext = lower(fs::Path(r.path).extension().string());
    if (lower(fs::Path(std::string(new_relative)).extension().string()) != old_ext)
        return make_error(ErrorCode::InvalidArgument, std::format("keep the {} extension so the asset stays the same type", old_ext));
    // A .glb moves freely unless it names files beside it (ADR-1535); most embed everything.
    if ((old_ext == ".gltf" || old_ext == ".obj" || (old_ext == ".glb" && !model_companions(db.source_path(r)).empty())) &&
        parent_of(new_relative) != parent_of(r.path))
        return make_error(ErrorCode::InvalidArgument,
                          std::format("{} files name their buffers and textures relative to their folder; move the whole folder instead", old_ext));
    const fs::Path from = db.source_path(r);
    const fs::Path to = db.assets_dir() / fs::Path(std::string(new_relative));
    std::error_code ec;
    if (sfs::exists(to, ec) || sfs::exists(fs::Path(to.string() + ".meta"), ec))
        return make_error(ErrorCode::AlreadyExists, std::format("assets/{} already exists", new_relative));

    const ReferenceIndex idx = ReferenceIndex::build(db);
    const auto users = idx.users(asset);

    sfs::create_directories(to.parent_path(), ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", to.parent_path().string(), ec.message()));
    sfs::rename(from, to, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot move {}: {}", r.path, ec.message()));
    const fs::Path meta_from(from.string() + ".meta");
    if (sfs::exists(meta_from, ec)) {
        sfs::rename(meta_from, fs::Path(to.string() + ".meta"), ec);
        if (ec) {
            std::error_code undo;
            sfs::rename(to, from, undo);
            return make_error(ErrorCode::IoError, std::format("cannot move {}.meta: {}", r.path, ec.message()));
        }
    }

    RenameReport report;
    report.from = r.path;
    report.to = std::string(new_relative);
    for (const auto& u : users) {
        if (!u.by_path) continue;
        const fs::Path file = db.project_root() / fs::Path(u.file);
        auto text = fs::read_text(file, kMaxScanBytes);
        if (!text) continue;
        std::size_t n = 0;
        for (const char q : {'"', '\''}) {
            replace_all(*text, std::format("{}{}{}", q, r.path, q), std::format("{}{}{}", q, new_relative, q), n);
            replace_all(*text, std::format("{}assets/{}{}", q, r.path, q), std::format("{}assets/{}{}", q, new_relative, q), n);
        }
        if (n == 0) continue;
        if (auto st = fs::write_text_atomic(file, *text); !st) return make_error(ErrorCode::IoError, std::format("moved, but could not update {}: {}", u.file, st.error().message));
        report.rewritten.push_back(u.file);
    }
    // Models naming the file beside them (ADR-1356): rewrite the folder-relative name in the
    // .gltf (buffer/image URI) or in the .obj's .mtl libraries (map lines) while the new place is
    // still under the model's folder; a name that would need "../" is left as it was.
    for (const auto& u : users) {
        if (!u.by_model || !u.file.starts_with("assets/")) continue;
        const std::string model = u.file.substr(7);
        const std::string folder = parent_of(model);
        const std::string pre = folder.empty() ? std::string() : folder + "/";
        if (!r.path.starts_with(pre) || !std::string_view(new_relative).starts_with(pre)) continue;
        const std::string old_rel = r.path.substr(pre.size()), new_rel = std::string(new_relative.substr(pre.size()));
        const fs::Path model_file = db.project_root() / fs::Path(u.file);
        std::vector<std::pair<fs::Path, std::string>> targets; // file, project-relative name
        const std::string model_ext = lower(model_file.extension().string());
        if (model_ext == ".glb") {
            // ADR-1535: rewrite the URI inside the binary's JSON chunk.
            const auto json_text = glb_json(model_file);
            if (!json_text) continue;
            std::string text = *json_text;
            std::size_t n = 0;
            replace_all(text, std::format("\"{}\"", old_rel), std::format("\"{}\"", new_rel), n);
            if (n == 0) continue;
            auto bytes = fs::read_binary(model_file, kMaxGlbRewriteBytes);
            if (!bytes || !replace_glb_json(*bytes, text))
                return make_error(ErrorCode::IoError, std::format("moved, but could not update {}", u.file));
            if (auto st = fs::write_atomic(model_file, *bytes); !st)
                return make_error(ErrorCode::IoError, std::format("moved, but could not update {}: {}", u.file, st.error().message));
            report.rewritten.push_back(u.file);
            continue;
        }
        if (model_ext == ".gltf") {
            targets.emplace_back(model_file, u.file);
        } else {
            for (const std::string& c : model_companions(model_file))
                if (lower(fs::Path(c).extension().string()) == ".mtl") targets.emplace_back(model_file.parent_path() / c, "assets/" + pre + c);
        }
        for (const auto& [file, rel] : targets) {
            auto text = fs::read_text(file, kMaxScanBytes);
            if (!text) continue;
            std::size_t n = 0;
            if (lower(file.extension().string()) == ".gltf") {
                replace_all(*text, std::format("\"{}\"", old_rel), std::format("\"{}\"", new_rel), n);
            } else { // .mtl: the file name ends a map line
                std::string out;
                std::string_view rest = *text;
                while (!rest.empty()) {
                    const std::size_t nl = rest.find('\n');
                    std::string line(rest.substr(0, nl == std::string_view::npos ? rest.size() : nl + 1));
                    rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
                    std::size_t end = line.size();
                    while (end > 0 && (line[end - 1] == '\n' || line[end - 1] == '\r' || line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
                    if (end >= old_rel.size() && std::string_view(line).substr(end - old_rel.size(), old_rel.size()) == old_rel) {
                        const std::size_t at = end - old_rel.size();
                        if (at > 0 && (line[at - 1] == ' ' || line[at - 1] == '\t')) {
                            line.replace(at, old_rel.size(), new_rel);
                            ++n;
                        }
                    }
                    out += line;
                }
                *text = std::move(out);
            }
            if (n == 0) continue;
            if (auto st = fs::write_text_atomic(file, *text); !st)
                return make_error(ErrorCode::IoError, std::format("moved, but could not update {}: {}", rel, st.error().message));
            report.rewritten.push_back(rel);
        }
    }
    (void)db.refresh();
    return report;
}

Result<FolderRenameReport> rename_folder(AssetDatabase& db, std::string_view from_folder, std::string_view to_folder) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    std::string from(from_folder), to(to_folder);
    while (from.ends_with('/')) from.pop_back();
    while (to.ends_with('/')) to.pop_back();
    if (from.empty() || !safe_relative(from)) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a folder in assets/", from_folder));
    if (to.empty() || !safe_relative(to))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a valid folder name (no '..', hidden names or special characters)", to_folder));
    if (from == to) return make_error(ErrorCode::InvalidArgument, "the new name is the same as the old one");
    if (to.starts_with(from + "/")) return make_error(ErrorCode::InvalidArgument, "a folder cannot be moved inside itself");
    const fs::Path src = db.assets_dir() / fs::Path(from);
    const fs::Path dst = db.assets_dir() / fs::Path(to);
    std::error_code ec;
    if (!sfs::is_directory(src, ec)) return make_error(ErrorCode::NotFound, std::format("assets/{} is not a folder", from));
    if (sfs::exists(dst, ec)) return make_error(ErrorCode::AlreadyExists, std::format("assets/{} already exists", to));

    // Old path -> new path for every asset in the folder, and the files that name them by path.
    const std::string prefix = from + "/";
    std::unordered_map<std::string, std::string> moved;
    std::vector<Uuid> ids;
    for (const AssetRecord& r : db.records())
        if (r.path.starts_with(prefix)) {
            moved.emplace(r.path, to + r.path.substr(from.size()));
            ids.push_back(r.uuid);
        }
    const ReferenceIndex idx = ReferenceIndex::build(db);
    std::vector<std::string> files;
    for (const Uuid& id : ids)
        for (const auto& u : idx.users(id))
            if (u.by_path && std::find(files.begin(), files.end(), u.file) == files.end()) files.push_back(u.file);

    sfs::create_directories(dst.parent_path(), ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", dst.parent_path().string(), ec.message()));
    sfs::rename(src, dst, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot move assets/{}: {}", from, ec.message()));

    FolderRenameReport report;
    report.from = from;
    report.to = to;
    report.moved = moved.size();
    const std::string old_file_prefix = "assets/" + prefix;
    for (std::string file : files) {
        if (file.starts_with(old_file_prefix)) file = "assets/" + to + file.substr(old_file_prefix.size() - 1);
        const fs::Path path = db.project_root() / fs::Path(file);
        auto text = fs::read_text(path, kMaxScanBytes);
        if (!text) continue;
        std::size_t n = 0;
        for (const auto& [old_path, new_path] : moved)
            for (const char q : {'"', '\''}) {
                replace_all(*text, std::format("{}{}{}", q, old_path, q), std::format("{}{}{}", q, new_path, q), n);
                replace_all(*text, std::format("{}assets/{}{}", q, old_path, q), std::format("{}assets/{}{}", q, new_path, q), n);
            }
        if (n == 0) continue;
        if (auto st = fs::write_text_atomic(path, *text); !st)
            return make_error(ErrorCode::IoError, std::format("moved, but could not update {}: {}", file, st.error().message));
        report.rewritten.push_back(file);
    }
    std::sort(report.rewritten.begin(), report.rewritten.end());
    (void)db.refresh();
    return report;
}

// ---- model companions (ADR-1280) -------------------------------------------------------------

namespace {


// A relative path that stays inside the model's folder, '/' separated; empty when it leaves it.
std::string companion_relative(std::string u) {
    std::replace(u.begin(), u.end(), '\\', '/');
    const fs::Path rel = fs::Path(u).lexically_normal();
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || *rel.begin() == "..") return {};
    std::string out = rel.generic_string();
    if (out == "." || out.ends_with('/')) return {};
    return out;
}

std::vector<std::string> gltf_json_companions(std::string_view text) {
    std::vector<std::string> out;
    auto doc = json::parse(text);
    if (!doc || !doc->is_object()) return out;
    for (const char* key : {"buffers", "images"}) {
        const json::Value* list = doc->find(key);
        if (!list || !list->is_array()) continue;
        for (std::size_t i = 0; i < list->size(); ++i) {
            const json::Value* uri = (*list)[i].find("uri");
            if (!uri || !uri->is_string()) continue;
            std::string u = uri->as_string();
            if (u.starts_with("data:") || u.find("://") != std::string::npos) continue;
            for (std::size_t at; (at = u.find("%20")) != std::string::npos;) // the escape exporters write
                u.replace(at, 3, " ");
            if (std::string r = companion_relative(std::move(u)); !r.empty()) out.push_back(std::move(r));
        }
    }
    return out;
}

std::vector<std::string> gltf_companions(const fs::Path& gltf) {
    auto text = fs::read_text(gltf, kMaxModelTextBytes);
    return text ? gltf_json_companions(*text) : std::vector<std::string>{};
}

// External buffers and images of a .glb (most embed theirs and name none). Only files that exist
// count, so an exporter's leftover URI does not pin a move.
std::vector<std::string> glb_companions(const fs::Path& glb) {
    const auto text = glb_json(glb);
    if (!text) return {};
    std::vector<std::string> out = gltf_json_companions(*text);
    std::error_code ec;
    std::erase_if(out, [&](const std::string& r) { return !sfs::is_regular_file(glb.parent_path() / r, ec); });
    return out;
}

template <typename Fn> void for_each_text_line(const fs::Path& p, Fn&& fn) {
    auto text = fs::read_text(p, kMaxModelTextBytes);
    if (!text) return;
    std::string_view rest = *text;
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t b = line.find_first_not_of(" \t");
        if (b != std::string_view::npos) fn(line.substr(b));
    }
}

std::vector<std::string> obj_companions(const fs::Path& obj) {
    std::vector<std::string> out, libs;
    for_each_text_line(obj, [&](std::string_view l) {
        if (!l.starts_with("mtllib ") && !l.starts_with("mtllib\t")) return;
        const std::size_t b = l.find_first_not_of(" \t", 7);
        if (b == std::string_view::npos) return;
        std::string_view name = l.substr(b);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.remove_suffix(1);
        if (std::string r = companion_relative(std::string(name)); !r.empty()) libs.push_back(std::move(r));
    });
    const fs::Path dir = obj.parent_path();
    for (const std::string& lib : libs) {
        out.push_back(lib);
        for_each_text_line(dir / lib, [&](std::string_view l) {
            const std::string key = lower(l.substr(0, l.find_first_of(" \t")));
            if (!(key.starts_with("map_") || key == "bump" || key == "disp" || key == "norm" || key == "refl")) return;
            const std::size_t e = l.find_last_not_of(" \t");
            const std::size_t b = l.find_last_of(" \t", e);
            if (b == std::string_view::npos) return; // a key without a file
            if (std::string r = companion_relative(std::string(l.substr(b + 1, e - b))); !r.empty()) out.push_back(std::move(r));
        });
    }
    std::error_code ec;
    std::erase_if(out, [&](const std::string& r) { return !sfs::is_regular_file(dir / r, ec); });
    return out;
}

bool model_extension(const fs::Path& p) {
    const std::string ext = lower(p.extension().string());
    return ext == ".gltf" || ext == ".glb" || ext == ".obj";
}

// Assets-relative path of a companion `rel` of the model at assets-relative `model`.
std::string companion_asset_path(std::string_view model, std::string_view rel) {
    return (fs::Path(std::string(model)).parent_path() / std::string(rel)).lexically_normal().generic_string();
}

// Companions of `rec` that travel with it (Trash, Delete): files that exist, have no asset kind of
// their own (a .bin or .mtl is listed as Unknown; a texture is a Texture others may use by ID) and
// are not used by another .gltf or .obj in the project. Their .meta travels with them.
std::vector<std::string> owned_companions(const AssetDatabase& db, const AssetRecord& rec) {
    std::vector<std::string> own;
    const fs::Path src = db.source_path(rec);
    if (!model_extension(src)) return own;
    std::error_code ec;
    for (std::string& c : model_companions(src)) {
        const std::string path = companion_asset_path(rec.path, c);
        const AssetRecord* own_rec = db.find_path(path);
        if ((own_rec && own_rec->kind != AssetKind::Unknown) || !sfs::is_regular_file(db.assets_dir() / path, ec)) continue;
        own.push_back(std::move(c));
    }
    if (own.empty()) return own;
    std::set<std::string> shared;
    for (const AssetRecord& other : db.records()) {
        if (other.uuid == rec.uuid) continue;
        const fs::Path other_src = db.source_path(other);
        if (!model_extension(other_src)) continue;
        for (const std::string& c : model_companions(other_src)) shared.insert(companion_asset_path(other.path, c));
    }
    std::erase_if(own, [&](const std::string& c) { return shared.contains(companion_asset_path(rec.path, c)); });
    return own;
}

} // namespace

std::vector<std::string> model_companions(const fs::Path& model) {
    const std::string ext = lower(model.extension().string());
    std::vector<std::string> out = ext == ".gltf" ? gltf_companions(model)
                                   : ext == ".glb" ? glb_companions(model)
                                   : ext == ".obj" ? obj_companions(model)
                                                   : std::vector<std::string>{};
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Status delete_asset(AssetDatabase& db, const Uuid& asset) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    const AssetRecord* rec = db.find(asset);
    if (!rec) return make_error(ErrorCode::NotFound, "asset not found");
    const fs::Path src = db.source_path(*rec);
    const std::vector<std::string> companions = owned_companions(db, *rec); // before the model goes
    std::error_code ec;
    sfs::remove(src, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot delete {}: {}", rec->path, ec.message()));
    sfs::remove(fs::Path(src.string() + ".meta"), ec);
    for (const std::string& c : companions) {
        sfs::remove(src.parent_path() / c, ec);
        sfs::remove(fs::Path((src.parent_path() / c).string() + ".meta"), ec);
    }
    sfs::remove(db.cooked_path(asset), ec);
    (void)db.refresh();
    return {};
}

fs::Path trash_dir(const AssetDatabase& db) { return db.project_root() / ".gamut" / "trash"; }

namespace {

bool valid_trash_id(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; });
}

// Moves a file, falling back to copy + remove across filesystems.
Status move_file(const fs::Path& from, const fs::Path& to) {
    std::error_code ec;
    sfs::create_directories(to.parent_path(), ec);
    sfs::rename(from, to, ec);
    if (!ec) return {};
    ec.clear();
    sfs::copy_file(from, to, sfs::copy_options::overwrite_existing, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot move {}: {}", from.string(), ec.message()));
    sfs::remove(from, ec);
    return {};
}

std::optional<TrashEntry> read_entry(const fs::Path& folder) {
    auto text = fs::read_text(folder / "entry.json", 1u << 16);
    if (!text) return std::nullopt;
    auto doc = json::parse(*text);
    if (!doc || !doc->is_object()) return std::nullopt;
    TrashEntry e;
    e.id = folder.filename().string();
    e.original_path = (*doc)["path"].as_string_or("");
    if (e.original_path.empty()) return std::nullopt;
    e.folder = (*doc)["kind"].as_string_or("") == "folder";
    if (e.folder) {
        const json::Value& ids = (*doc)["uuids"];
        for (std::size_t i = 0; ids.is_array() && i < ids.size(); ++i) {
            Uuid u;
            if (Uuid::parse(ids[i].as_string_or(""), u)) e.uuids.push_back(u);
        }
        e.assets = static_cast<std::size_t>(std::max<std::int64_t>((*doc)["assets"].as_int(0), 0));
        if (!sfs::is_directory(folder / "content")) return std::nullopt;
    } else if (!Uuid::parse((*doc)["uuid"].as_string_or(""), e.uuid)) {
        return std::nullopt;
    }
    if (const json::Value& cs = (*doc)["companions"]; cs.is_array() && !e.folder)
        for (std::size_t i = 0; i < cs.size(); ++i)
            if (std::string c = companion_relative(cs[i].as_string_or("")); !c.empty()) e.companions.push_back(std::move(c));
    e.deleted_unix = (*doc)["deleted"].as_int(0);
    e.bytes = static_cast<std::uint64_t>(std::max<std::int64_t>((*doc)["bytes"].as_int(0), 0));
    return e;
}

// Moves a directory, falling back to a recursive copy + remove across filesystems.
Status move_dir(const fs::Path& from, const fs::Path& to) {
    std::error_code ec;
    sfs::create_directories(to.parent_path(), ec);
    sfs::rename(from, to, ec);
    if (!ec) return {};
    ec.clear();
    sfs::copy(from, to, sfs::copy_options::recursive, ec);
    if (ec) {
        std::error_code ignore;
        sfs::remove_all(to, ignore);
        return make_error(ErrorCode::IoError, std::format("cannot move {}: {}", from.string(), ec.message()));
    }
    sfs::remove_all(from, ec);
    return {};
}

bool in_folder_path(std::string_view path, std::string_view folder) {
    return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/';
}

} // namespace

Result<TrashEntry> trash_folder(AssetDatabase& db, std::string_view relative) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    auto clean = fs::sanitize_relative(relative);
    if (!clean || clean->empty()) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a folder in assets/", relative));
    const fs::Path dir = db.assets_dir() / *clean;
    std::error_code ec;
    if (!sfs::is_directory(dir, ec)) return make_error(ErrorCode::NotFound, std::format("assets/{} is not a folder", *clean));
    TrashEntry e;
    e.folder = true;
    e.original_path = *clean;
    for (const AssetRecord& r : db.records())
        if (in_folder_path(r.path, *clean)) e.uuids.push_back(r.uuid);
    e.assets = e.uuids.size();
    for (auto it = sfs::recursive_directory_iterator(dir, ec); !ec && it != sfs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) e.bytes += it->file_size(ec);
    e.deleted_unix = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string tag = std::format("{:08x}", static_cast<std::uint32_t>(std::hash<std::string>{}(*clean)));
    e.id = std::format("{}-d{}", e.deleted_unix, tag);
    for (int i = 2; sfs::exists(trash_dir(db) / e.id); ++i) e.id = std::format("{}-d{}-{}", e.deleted_unix, tag, i);
    const fs::Path folder = trash_dir(db) / e.id;
    sfs::create_directories(folder, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", folder.string(), ec.message()));
    json::Value doc = json::Value::object();
    doc.set("kind", "folder");
    doc.set("path", e.original_path);
    doc.set("deleted", e.deleted_unix);
    doc.set("bytes", e.bytes);
    doc.set("assets", static_cast<std::int64_t>(e.assets));
    json::Value ids = json::Value::array();
    for (const Uuid& u : e.uuids) ids.push(json::Value(u.to_string()));
    doc.set("uuids", std::move(ids));
    GAMUT_TRY_STATUS(fs::write_text_atomic(folder / "entry.json", json::stringify(doc, true)));
    if (auto st = move_dir(dir, folder / "content"); !st.ok()) {
        sfs::remove_all(folder, ec);
        return std::move(st).error();
    }
    for (const Uuid& u : e.uuids) sfs::remove(db.cooked_path(u), ec);
    (void)db.refresh();
    return e;
}

Result<TrashEntry> trash_asset(AssetDatabase& db, const Uuid& asset) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    const AssetRecord* rec = db.find(asset);
    if (!rec) return make_error(ErrorCode::NotFound, "asset not found");
    const fs::Path src = db.source_path(*rec);
    TrashEntry e;
    e.original_path = rec->path;
    e.uuid = asset;
    e.deleted_unix = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::error_code ec;
    e.bytes = sfs::file_size(src, ec);
    if (ec) e.bytes = 0;
    e.companions = owned_companions(db, *rec);
    for (const std::string& c : e.companions) {
        const std::uintmax_t size = sfs::file_size(src.parent_path() / c, ec);
        if (!ec) e.bytes += size;
    }
    e.id = std::format("{}-{}", e.deleted_unix, asset.to_string().substr(0, 8));
    for (int i = 2; sfs::exists(trash_dir(db) / e.id); ++i) e.id = std::format("{}-{}-{}", e.deleted_unix, asset.to_string().substr(0, 8), i);
    const fs::Path folder = trash_dir(db) / e.id;
    sfs::create_directories(folder, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", folder.string(), ec.message()));
    json::Value doc = json::Value::object();
    doc.set("path", e.original_path);
    doc.set("uuid", asset.to_string());
    doc.set("deleted", e.deleted_unix);
    doc.set("bytes", e.bytes);
    if (!e.companions.empty()) {
        json::Value cs = json::Value::array();
        for (const std::string& c : e.companions) cs.push(json::Value(c));
        doc.set("companions", std::move(cs));
    }
    GAMUT_TRY_STATUS(fs::write_text_atomic(folder / "entry.json", json::stringify(doc, true)));
    const std::string file = src.filename().string();
    if (auto st = move_file(src, folder / file); !st.ok()) {
        sfs::remove_all(folder, ec);
        return std::move(st).error();
    }
    const fs::Path meta(src.string() + ".meta");
    if (sfs::exists(meta)) (void)move_file(meta, folder / (file + ".meta"));
    // Companions go to companions/<path relative to the model>; one that cannot move stays put.
    for (const std::string& c : e.companions) {
        const fs::Path from = src.parent_path() / c, to = folder / "companions" / c;
        if (!move_file(from, to).ok()) continue;
        if (const fs::Path m(from.string() + ".meta"); sfs::exists(m, ec)) (void)move_file(m, fs::Path(to.string() + ".meta"));
    }
    sfs::remove(db.cooked_path(asset), ec);
    (void)db.refresh();
    return e;
}

std::vector<TrashEntry> list_trash(const AssetDatabase& db) {
    std::vector<TrashEntry> out;
    std::error_code ec;
    for (sfs::directory_iterator it(trash_dir(db), ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec))
            if (auto e = read_entry(it->path())) out.push_back(std::move(*e));
    std::sort(out.begin(), out.end(), [](const TrashEntry& a, const TrashEntry& b) {
        return a.deleted_unix != b.deleted_unix ? a.deleted_unix > b.deleted_unix : a.id > b.id;
    });
    return out;
}

Status restore_from_trash(AssetDatabase& db, std::string_view id, std::string_view to) {
    if (db.packaged()) return make_error(ErrorCode::InvalidArgument, "an exported game cannot be changed");
    if (!valid_trash_id(id)) return make_error(ErrorCode::InvalidArgument, "not a trash entry");
    const fs::Path folder = trash_dir(db) / std::string(id);
    auto e = read_entry(folder);
    if (!e) return make_error(ErrorCode::NotFound, std::format("trash entry {} not found", id));
    auto rel = fs::sanitize_relative(to.empty() ? std::string_view(e->original_path) : to);
    if (!rel) return std::move(rel).error();
    if (e->folder) {
        if (rel->empty()) return make_error(ErrorCode::InvalidArgument, "restore the folder under a name inside assets/");
        const fs::Path dest = db.assets_dir() / *rel;
        if (sfs::exists(dest)) return make_error(ErrorCode::AlreadyExists, "assets/" + *rel + " already exists; restore under another name");
        for (const Uuid& u : e->uuids)
            if (const AssetRecord* back = db.find(u))
                return make_error(ErrorCode::AlreadyExists, std::format("{} (an asset of this folder) is back in the project at {}", u.to_string(), back->path));
        GAMUT_TRY_STATUS(move_dir(folder / "content", dest));
        std::error_code ec;
        sfs::remove_all(folder, ec);
        (void)db.refresh();
        return {};
    }
    const fs::Path original(e->original_path);
    if (fs::Path(*rel).extension() != original.extension())
        return make_error(ErrorCode::InvalidArgument, "keep the file extension " + original.extension().string());
    const fs::Path dest = db.assets_dir() / *rel;
    if (sfs::exists(dest)) return make_error(ErrorCode::AlreadyExists, *rel + " already exists; restore under another name");
    if (db.find(e->uuid)) return make_error(ErrorCode::AlreadyExists, "an asset with the same ID is back in the project");
    // ADR-1280: companions go back beside the model, at the same relative paths; a taken one
    // refuses the whole restore before anything moves.
    std::error_code ec;
    std::vector<std::string> companions;
    for (const std::string& c : e->companions) {
        if (!sfs::is_regular_file(folder / "companions" / c, ec)) continue;
        if (sfs::exists(dest.parent_path() / c, ec)) {
            const std::string taken = companion_asset_path(*rel, c);
            return make_error(ErrorCode::AlreadyExists, std::format("{} (used by {}) already exists; restore under another folder", taken, original.filename().string()));
        }
        companions.push_back(c);
    }
    const std::string file = original.filename().string();
    GAMUT_TRY_STATUS(move_file(folder / file, dest));
    if (sfs::exists(folder / (file + ".meta"))) (void)move_file(folder / (file + ".meta"), fs::Path(dest.string() + ".meta"));
    for (const std::string& c : companions) {
        const fs::Path from = folder / "companions" / c, back = dest.parent_path() / c;
        if (!move_file(from, back).ok()) continue;
        if (const fs::Path m(from.string() + ".meta"); sfs::exists(m, ec)) (void)move_file(m, fs::Path(back.string() + ".meta"));
    }
    sfs::remove_all(folder, ec);
    (void)db.refresh();
    return {};
}

Status purge_trash(AssetDatabase& db, std::string_view id) {
    std::error_code ec;
    if (id.empty()) {
        sfs::remove_all(trash_dir(db), ec);
        if (ec) return make_error(ErrorCode::IoError, "cannot empty the trash: " + ec.message());
        return {};
    }
    if (!valid_trash_id(id)) return make_error(ErrorCode::InvalidArgument, "not a trash entry");
    const fs::Path folder = trash_dir(db) / std::string(id);
    if (!sfs::is_directory(folder)) return make_error(ErrorCode::NotFound, std::format("trash entry {} not found", id));
    sfs::remove_all(folder, ec);
    if (ec) return make_error(ErrorCode::IoError, "cannot delete: " + ec.message());
    return {};
}

// ---- reference graph (ADR-1152) --------------------------------------------------------------

int ReferenceGraph::min_depth() const noexcept {
    int d = 0;
    for (const auto& n : nodes) d = std::min(d, n.depth);
    return d;
}

int ReferenceGraph::max_depth() const noexcept {
    int d = 0;
    for (const auto& n : nodes) d = std::max(d, n.depth);
    return d;
}

std::size_t ReferenceGraph::find(std::string_view file) const noexcept {
    for (std::size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].file == file) return i;
    return static_cast<std::size_t>(-1);
}

ReferenceGraph reference_graph(const ReferenceIndex& index, const AssetDatabase& db, std::string_view centre_file, int user_depth,
                               int dependency_depth, std::size_t max_nodes) {
    ReferenceGraph g;
    std::map<std::string, std::size_t, std::less<>> at;
    const auto node_for = [&](std::string_view file, int depth) -> std::size_t {
        if (const auto it = at.find(file); it != at.end()) return it->second;
        if (g.nodes.size() >= std::max<std::size_t>(max_nodes, 1)) {
            g.truncated = true;
            return static_cast<std::size_t>(-1);
        }
        ReferenceGraphNode n;
        n.file = std::string(file);
        n.depth = depth;
        if (n.file.starts_with("assets/"))
            if (const AssetRecord* r = db.find_path(std::string_view(n.file).substr(7))) {
                n.asset = r->uuid;
                n.kind = r->kind;
            }
        at.emplace(n.file, g.nodes.size());
        g.nodes.push_back(std::move(n));
        return g.nodes.size() - 1;
    };
    std::set<std::pair<std::size_t, std::size_t>> seen_edges;
    const auto add_edge = [&](std::size_t user, std::size_t target, const AssetReference& ref) {
        if (user == target || !seen_edges.emplace(user, target).second) return;
        g.edges.push_back({user, target, ref.by_path, ref.count});
    };
    (void)node_for(centre_file, 0);

    // Users, outwards to the left.
    std::vector<std::size_t> frontier{0};
    for (int depth = 1; depth <= user_depth && !frontier.empty(); ++depth) {
        std::vector<std::size_t> next;
        for (const std::size_t t : frontier) {
            const Uuid asset = g.nodes[t].asset;
            if (asset.is_nil()) continue; // only assets can be referred to
            for (const AssetReference& ref : index.users(asset)) {
                const bool fresh = !at.contains(ref.file);
                const std::size_t u = node_for(ref.file, -depth);
                if (u == static_cast<std::size_t>(-1)) continue;
                add_edge(u, t, ref);
                if (fresh) next.push_back(u);
            }
        }
        frontier = std::move(next);
    }
    // Dependencies, outwards to the right.
    frontier = {0};
    for (int depth = 1; depth <= dependency_depth && !frontier.empty(); ++depth) {
        std::vector<std::size_t> next;
        for (const std::size_t u : frontier) {
            const std::string file = g.nodes[u].file; // node_for may reallocate g.nodes
            for (const AssetReference& ref : index.dependencies(file)) {
                const AssetRecord* r = db.find(ref.target);
                if (!r) continue;
                const std::string target_file = project_relative(*r);
                const bool fresh = !at.contains(target_file);
                const std::size_t t = node_for(target_file, depth);
                if (t == static_cast<std::size_t>(-1)) continue;
                add_edge(u, t, ref);
                if (fresh) next.push_back(t);
            }
        }
        frontier = std::move(next);
    }
    return g;
}

} // namespace gamut::assets
