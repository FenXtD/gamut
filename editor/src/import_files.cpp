// SPDX-License-Identifier: Apache-2.0
// Bringing outside files into a project: drag and drop onto the Studio window, or Assets > Import.
#include "gamut/editor/editor.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/assets/references.hpp"
#include "gamut/core/log.hpp"
#include "gamut/platform/platform.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace gamut::editor {

namespace sfs = std::filesystem;

namespace {

std::string lower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const char* default_folder(assets::AssetKind kind) {
    switch (kind) {
    case assets::AssetKind::Texture:
        return "textures";
    case assets::AssetKind::Model:
        return "models";
    case assets::AssetKind::Audio:
        return "audio";
    case assets::AssetKind::Script:
        return "scripts";
    case assets::AssetKind::Material:
        return "materials";
    case assets::AssetKind::Shader:
        return "shaders";
    case assets::AssetKind::Scene:
        return "scenes";
    case assets::AssetKind::Prefab:
        return "prefabs";
    default:
        return "";
    }
}

std::string unsupported_reason(const sfs::path& p) {
    const std::string ext = lower(p.extension().string());
    if (ext == ".dae" || ext == ".3ds" || ext == ".max" || ext == ".ma" || ext == ".mb")
        return std::format("{}: {} models are not supported yet. Export it as glTF (.glb) or FBX first.",
                           p.filename().string(), ext.substr(1));
    if (ext == ".psd" || ext == ".gif" || ext == ".webp" || ext == ".tif" || ext == ".tiff" || ext == ".exr")
        return std::format("{}: save it as PNG or JPG first.", p.filename().string());
    if (ext == ".aiff" || ext == ".aif" || ext == ".m4a" || ext == ".aac" || ext == ".wma")
        return std::format("{}: save it as WAV, OGG, MP3 or FLAC first.", p.filename().string());
    if (ext.empty()) return std::format("{}: files without an extension cannot be imported.", p.filename().string());
    return std::format("{}: Gamut does not use {} files.", p.filename().string(), ext);
}

// A free name in `dir`: "robot.glb", then "robot 2.glb", "robot 3.glb"...
sfs::path free_name(const sfs::path& dir, const sfs::path& name) {
    std::error_code ec;
    sfs::path out = dir / name;
    for (int n = 2; sfs::exists(out, ec); ++n)
        out = dir / std::format("{} {}{}", name.stem().string(), n, name.extension().string());
    return out;
}

bool inside(const sfs::path& child, const sfs::path& parent) {
    std::error_code ec;
    const sfs::path c = sfs::weakly_canonical(child, ec), p = sfs::weakly_canonical(parent, ec);
    const auto rel = c.lexically_relative(p);
    return !rel.empty() && *rel.begin() != "..";
}

} // namespace

Editor::ImportedFiles Editor::import_files(const std::vector<sfs::path>& sources) {
    ImportedFiles result;
    if (!project_ || !db_) {
        result.skipped.push_back("Open a project first, then drop files on it.");
        return result;
    }
    const sfs::path assets = project_->assets_dir();
    std::vector<sfs::path> written;
    std::error_code ec;
    for (const sfs::path& src : sources) {
        if (!sfs::exists(src, ec)) {
            result.skipped.push_back(std::format("{}: not found.", src.string()));
            continue;
        }
        if (inside(src, assets)) {
            result.skipped.push_back(std::format("{}: already in this project.", src.filename().string()));
            continue;
        }
        if (sfs::is_directory(src, ec)) {
            // A whole folder (e.g. a model with its textures): copied as it is, as one folder.
            const sfs::path base = asset_folder_.empty() ? assets : assets / asset_folder_;
            sfs::create_directories(base, ec);
            const sfs::path dest = free_name(base, src.filename());
            sfs::copy(src, dest, sfs::copy_options::recursive, ec);
            if (ec) {
                result.skipped.push_back(
                    std::format("{}: could not copy ({}).", src.filename().string(), ec.message()));
                continue;
            }
            written.push_back(dest);
            continue;
        }
        const assets::AssetKind kind = assets::kind_for_extension(src.extension().string());
        if (kind == assets::AssetKind::Unknown) {
            result.skipped.push_back(unsupported_reason(src));
            continue;
        }
        const sfs::path dir = asset_folder_.empty() ? assets / default_folder(kind) : assets / asset_folder_;
        sfs::create_directories(dir, ec);
        sfs::path dest = free_name(dir, src.filename());
        const auto companions = assets::model_companions(src); // .gltf buffers/images, .obj .mtl/maps
        if (!companions.empty()) {
            // The .gltf/.obj finds its files by relative path: keep them together in their own folder.
            const sfs::path folder = free_name(dir, src.stem());
            sfs::create_directories(folder, ec);
            dest = folder / src.filename();
            for (const std::string& c : companions) {
                const sfs::path from = src.parent_path() / c;
                const sfs::path to = folder / c;
                sfs::create_directories(to.parent_path(), ec);
                sfs::copy_file(from, to, sfs::copy_options::skip_existing, ec);
                if (ec)
                    result.skipped.push_back(std::format("{}: the model needs {}, which could not be copied ({}).",
                                                         src.filename().string(), c, ec.message()));
            }
        }
        sfs::copy_file(src, dest, ec);
        if (ec) {
            result.skipped.push_back(std::format("{}: could not copy ({}).", src.filename().string(), ec.message()));
            continue;
        }
        written.push_back(dest);
    }
    if (written.empty()) {
        for (const auto& s : result.skipped)
            notify(s, true);
        return result;
    }

    const auto refresh = db_->refresh();
    for (const auto& e : refresh.errors)
        notify("asset metadata: " + e, true);
    std::vector<assets::ImportRequest> queued;
    for (const auto& rec : db_->records()) {
        const sfs::path full = assets / rec.path;
        const bool ours = std::any_of(written.begin(), written.end(),
                                      [&](const sfs::path& w) { return full == w || inside(full, w); });
        if (!ours) continue;
        if (assets::is_importable(rec)) {
            if (imports_) {
                // Cooked on the import queue; failures show there and in the Console (ADR-0189).
                queued.push_back({rec.uuid, rec.path});
            } else {
                std::vector<std::string> messages;
                if (auto r = db_->import(rec.uuid, &messages); !r)
                    result.skipped.push_back(
                        std::format("{}: copied, but the import failed: {}", rec.path, r.error().message));
            }
        }
        result.added.push_back(rec.path);
    }
    if (!queued.empty()) (void)imports_->enqueue(queued);
    std::sort(result.added.begin(), result.added.end());
    if (!result.added.empty()) {
        // Show where they went: clear filters that would hide them.
        asset_search_.clear();
        asset_kind_filter_.reset();
        show_panel(Panel::Assets);
        notify(result.added.size() == 1 ? std::format("Added {}", result.added.front())
                                        : std::format("Added {} assets", result.added.size()));
    }
    for (const auto& s : result.skipped)
        notify(s, true);
    return result;
}

void Editor::open_import_dialog() {
    if (!project_ || !platform_) return;
    platform_->show_open_files_dialog(window_, {}, [this](std::vector<std::string> files) {
        if (files.empty()) return;
        std::vector<sfs::path> paths(files.begin(), files.end());
        (void)import_files(paths);
    });
}

} // namespace gamut::editor
