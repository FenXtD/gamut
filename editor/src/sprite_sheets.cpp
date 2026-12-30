// SPDX-License-Identifier: Apache-2.0
// Sprite sheets in the editor: creating .vsheet assets from textures, packing atlases and
// importing Aseprite/TexturePacker JSON (ADR-0496), and assigning sheets to entities.
#include "gamut/editor/editor.hpp"

#include "editor_client.hpp"

#include "gamut/animation/animation.hpp"

#include "gamut/render/image.hpp"

#include <algorithm>
#include <filesystem>
#include <format>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;

Result<Uuid> Editor::create_sprite_sheet(const Uuid& texture, std::uint32_t columns, std::uint32_t rows, float fps,
                                         std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* t = db_->find(texture);
    if (!t || t->kind != assets::AssetKind::Texture)
        return make_error(ErrorCode::NotFound, "texture asset " + texture.to_string() + " not found");
    if (columns < 1 || rows < 1 || static_cast<std::uint64_t>(columns) * rows > animation::kMaxSpriteSheetFrames)
        return make_error(ErrorCode::InvalidArgument, std::format("a sheet needs 1..{} frames", animation::kMaxSpriteSheetFrames));
    if (!(fps > 0) || fps > 1000) return make_error(ErrorCode::InvalidArgument, "fps must be in (0, 1000]");
    const std::string ext(animation::kSpriteSheetExtension);
    std::string rel(relative_path);
    if (rel.empty()) {
        const fs::Path src(t->path);
        const std::string dir = src.parent_path().empty() ? std::string() : src.parent_path().generic_string() + "/";
        const std::string stem = src.stem().string();
        rel = dir + stem + ext;
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("{}{}_{}{}", dir, stem, i, ext);
    } else if (!rel.ends_with(ext)) {
        rel += ext;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    animation::SpriteSheet sheet;
    sheet.texture = texture;
    sheet.columns = columns;
    sheet.rows = rows;
    animation::SpriteClip clip;
    clip.name = "default";
    clip.fps = fps;
    for (std::uint32_t i = 0; i < columns * rows; ++i) clip.frames.push_back(i);
    sheet.clips.push_back(std::move(clip));
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(animation::save_sprite_sheet_file(db_->assets_dir() / *clean, sheet));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "sprite sheet was written but not registered: " + *clean);
    const Uuid id = rec->uuid;
    notify("Created sprite sheet " + *clean);
    return id;
}

namespace {

std::string folder_of(std::string_view path) {
    const auto slash = path.find_last_of('/');
    return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash));
}

std::string stem_of(std::string_view path) {
    const fs::Path p{std::string(path)};
    return p.stem().string();
}

} // namespace

std::vector<Uuid> Editor::atlas_candidates(std::string_view folder) const {
    std::vector<Uuid> out;
    if (!db_) return out;
    std::string dir(folder);
    while (!dir.empty() && dir.back() == '/') dir.pop_back();
    auto records = db_->records();
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
    // Textures already used by a packed sheet in this folder are atlases, not frames.
    std::vector<Uuid> atlases;
    for (const auto& r : records) {
        if (r.kind != assets::AssetKind::SpriteSheet || folder_of(r.path) != dir) continue;
        if (auto sheet = db_->load_sprite_sheet(r.uuid); sheet && sheet->packed()) atlases.push_back(sheet->texture);
    }
    for (const auto& r : records)
        if (r.kind == assets::AssetKind::Texture && folder_of(r.path) == dir && std::find(atlases.begin(), atlases.end(), r.uuid) == atlases.end())
            out.push_back(r.uuid);
    return out;
}

Result<Uuid> Editor::pack_sprite_atlas(std::span<const Uuid> textures, std::string_view relative_png,
                                       const assets::AtlasPackOptions& options) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (textures.empty()) return make_error(ErrorCode::InvalidArgument, "no textures to pack");
    std::string rel(relative_png);
    if (!rel.ends_with(".png")) rel += ".png";
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    const std::string sheet_rel = clean->substr(0, clean->size() - 4) + std::string(animation::kSpriteSheetExtension);
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    if (sfs::exists(db_->assets_dir() / sheet_rel)) return make_error(ErrorCode::AlreadyExists, sheet_rel + " already exists");
    std::vector<assets::AtlasInput> inputs;
    for (const Uuid& id : textures) {
        const assets::AssetRecord* t = db_->find(id);
        if (!t || t->kind != assets::AssetKind::Texture) return make_error(ErrorCode::NotFound, "texture asset " + id.to_string() + " not found");
        auto img = render::load_image(db_->source_path(*t));
        if (!img) return make_error(img.error().code, t->path + ": " + img.error().message);
        std::string name = stem_of(t->path);
        for (int k = 2; std::any_of(inputs.begin(), inputs.end(), [&](const auto& in) { return in.name == name; }); ++k)
            name = std::format("{}_{}", stem_of(t->path), k);
        inputs.push_back({std::move(name), std::move(*img)});
    }
    auto packed = assets::pack_sprite_atlas(inputs, options);
    if (!packed) return std::move(packed).error();
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(render::save_png(db_->assets_dir() / *clean, packed->image));
    (void)db_->refresh();
    const assets::AssetRecord* tex = db_->find_path(*clean);
    if (!tex) return make_error(ErrorCode::IoError, "atlas image was written but not registered: " + *clean);
    packed->sheet.texture = tex->uuid;
    for (std::size_t i = 0; i < packed->sheet.frames.size() && i < textures.size(); ++i) packed->sheet.frames[i].source = textures[i];
    GAMUT_TRY_STATUS(animation::save_sprite_sheet_file(db_->assets_dir() / sheet_rel, packed->sheet));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(sheet_rel);
    if (!rec) return make_error(ErrorCode::IoError, "sprite sheet was written but not registered: " + sheet_rel);
    const Uuid id = rec->uuid;
    notify(std::format("Packed {} images into {} ({}x{}) and {}", inputs.size(), *clean, packed->image.width, packed->image.height, sheet_rel));
    return id;
}

Status Editor::repack_sprite_atlas(const Uuid& sheet_id) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(sheet_id);
    if (!rec || rec->kind != assets::AssetKind::SpriteSheet) return make_error(ErrorCode::NotFound, "sprite sheet " + sheet_id.to_string() + " not found");
    const std::string sheet_rel = rec->path;
    auto sheet = db_->load_sprite_sheet(sheet_id);
    if (!sheet) return std::move(sheet).error();
    if (!sheet->repackable()) return make_error(ErrorCode::InvalidArgument, sheet_rel + " was not packed by Studio (its frames have no source textures)");
    const assets::AssetRecord* atlas = db_->find(sheet->texture);
    if (!atlas || atlas->kind != assets::AssetKind::Texture) return make_error(ErrorCode::NotFound, sheet_rel + ": its atlas texture is missing");
    const fs::Path atlas_path = db_->source_path(*atlas);
    std::vector<assets::AtlasInput> inputs;
    for (const animation::SpriteFrame& f : sheet->frames) {
        const assets::AssetRecord* t = db_->find(f.source);
        if (!t || t->kind != assets::AssetKind::Texture)
            return make_error(ErrorCode::NotFound, std::format("{}: the source of frame '{}' was deleted", sheet_rel, f.name));
        if (t->uuid == sheet->texture) return make_error(ErrorCode::InvalidArgument, sheet_rel + ": a frame's source is the atlas itself");
        auto img = render::load_image(db_->source_path(*t));
        if (!img) return make_error(img.error().code, t->path + ": " + img.error().message);
        inputs.push_back({f.name, std::move(*img)});
    }
    assets::AtlasPackOptions o;
    o.padding = sheet->pack.padding;
    o.max_size = sheet->pack.max_size;
    o.extrude = sheet->pack.extrude;
    o.fps = sheet->pack.fps;
    o.pixels_per_unit = sheet->pixels_per_unit;
    auto packed = assets::pack_sprite_atlas(inputs, o);
    if (!packed) return make_error(packed.error().code, sheet_rel + ": " + packed.error().message);
    // Frames keep their order, names, sources and pivots, and the clips (which may have been
    // edited) stay as they are; only the rectangles and the atlas size change.
    for (std::size_t i = 0; i < sheet->frames.size(); ++i) {
        const animation::SpriteFrame& nf = packed->sheet.frames[i];
        animation::SpriteFrame& f = sheet->frames[i];
        f.x = nf.x;
        f.y = nf.y;
        f.w = nf.w;
        f.h = nf.h;
    }
    sheet->width = packed->sheet.width;
    sheet->height = packed->sheet.height;
    GAMUT_TRY_STATUS(render::save_png(atlas_path, packed->image));
    GAMUT_TRY_STATUS(animation::save_sprite_sheet_file(db_->assets_dir() / sheet_rel, *sheet));
    (void)db_->refresh();
    notify(std::format("Re-packed {} ({} frames, {}x{})", sheet_rel, sheet->frames.size(), sheet->width, sheet->height));
    return {};
}

std::vector<Uuid> Editor::atlases_using(const Uuid& texture) const {
    std::vector<Uuid> out;
    if (!db_ || texture.is_nil()) return out;
    for (const auto& r : db_->records()) {
        if (r.kind != assets::AssetKind::SpriteSheet) continue;
        auto sheet = db_->load_sprite_sheet(r.uuid);
        if (!sheet || !sheet->repackable() || sheet->texture == texture) continue;
        if (std::any_of(sheet->frames.begin(), sheet->frames.end(), [&](const auto& f) { return f.source == texture; })) out.push_back(r.uuid);
    }
    return out;
}

std::string Editor::atlas_json_for(const Uuid& texture) const {
    if (!db_) return {};
    const assets::AssetRecord* t = db_->find(texture);
    if (!t || t->kind != assets::AssetKind::Texture) return {};
    const std::string dir = folder_of(t->path);
    const std::string rel = (dir.empty() ? std::string() : dir + "/") + stem_of(t->path) + ".json";
    return sfs::is_regular_file(db_->assets_dir() / rel) ? rel : std::string();
}

Result<Uuid> Editor::import_sprite_atlas(const Uuid& texture, std::string_view json_relative,
                                         const animation::AtlasImportOptions& options) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* t = db_->find(texture);
    if (!t || t->kind != assets::AssetKind::Texture)
        return make_error(ErrorCode::NotFound, "texture asset " + texture.to_string() + " not found");
    std::string json_rel(json_relative);
    if (json_rel.empty()) json_rel = atlas_json_for(texture);
    if (json_rel.empty()) return make_error(ErrorCode::NotFound, "no " + stem_of(t->path) + ".json next to " + t->path);
    auto clean_json = fs::sanitize_relative(json_rel);
    if (!clean_json) return std::move(clean_json).error();
    auto text = fs::read_text(db_->assets_dir() / *clean_json, 64ull << 20);
    if (!text) return std::move(text).error();
    auto doc = json::parse(*text);
    if (!doc) return make_error(ErrorCode::ParseError, *clean_json + ": " + doc.error().message);
    animation::AtlasImportReport report;
    auto sheet = animation::import_atlas_json(*doc, texture, options, &report);
    if (!sheet) return make_error(sheet.error().code, *clean_json + ": " + sheet.error().message);
    // The JSON must describe this texture: same size as the image on disk.
    if (auto img = render::load_image(db_->source_path(*t)); img && (img->width != sheet->width || img->height != sheet->height))
        return make_error(ErrorCode::InvalidArgument, std::format("{} describes a {}x{} image but {} is {}x{}", *clean_json, sheet->width,
                                                                  sheet->height, t->path, img->width, img->height));
    const std::string ext(animation::kSpriteSheetExtension);
    const std::string dir = folder_of(t->path);
    const std::string base = (dir.empty() ? std::string() : dir + "/") + stem_of(t->path);
    std::string rel = base + ext;
    for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("{}_{}{}", base, i, ext);
    GAMUT_TRY_STATUS(animation::save_sprite_sheet_file(db_->assets_dir() / rel, *sheet));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(rel);
    if (!rec) return make_error(ErrorCode::IoError, "sprite sheet was written but not registered: " + rel);
    const Uuid id = rec->uuid;
    for (const auto& w : report.warnings) notify(*clean_json + ": " + w, true);
    if (report.slices > 0)
        notify(std::format("{}: {} slices gave {} frame pivots and {} named regions", *clean_json, report.slices, report.slice_pivots,
                           report.slice_regions));
    notify(std::format("Imported {} frames and {} clips from {} ({}) into {}", sheet->frames.size(), sheet->clips.size(), *clean_json,
                       report.source, rel));
    return id;
}

Status Editor::set_texture_import_settings(const Uuid& texture, const assets::TextureImportSettings& settings) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* t = db_->find(texture);
    if (!t || t->kind != assets::AssetKind::Texture)
        return make_error(ErrorCode::NotFound, "texture asset " + texture.to_string() + " not found");
    const std::string path = t->path; // records move when the database changes
    GAMUT_TRY_STATUS(db_->set_settings(texture, settings.to_json()));
    std::vector<std::string> messages;
    auto imported = db_->import(texture, &messages);
    for (const auto& m : messages) notify(m, !imported);
    if (!imported) return std::move(imported).error();
    // The same refresh as a change on disk: GPU cache, previews and atlases packed from it.
    runtime::HotReloadReport changes;
    changes.changed.push_back(path + ".meta");
    changes.reimported.push_back(texture);
    changes.reimported_paths.push_back(path);
    (void)apply_asset_changes(changes);
    notify("Updated import settings of " + path);
    return {};
}

bool Editor::assign_sprite_sheet(Entity e, const Uuid& sheet) {
    if (!db_ || e.is_null()) return false;
    auto data = db_->load_sprite_sheet(sheet);
    if (!data) {
        notify(data.error().message, true);
        return false;
    }
    Scene& s = active_scene();
    auto before = capture(s, {s.uuid(e)});
    auto& w = s.world();
    if (!w.has<SpriteComponent>(e)) w.add<SpriteComponent>(e);
    if (!w.has<animation::SpriteAnimatorComponent>(e)) w.add<animation::SpriteAnimatorComponent>(e);
    auto* a = w.get<animation::SpriteAnimatorComponent>(e);
    a->sheet = sheet;
    a->clip = data->clips.empty() ? std::string() : data->clips.front().name;
    a->time = 0;
    a->frame = 0;
    a->playing = true;
    auto* sp = w.get<SpriteComponent>(e);
    if (!data->texture.is_nil()) sp->texture_asset = data->texture;
    animation::apply_sprite_frame(*data, data->clips.empty() ? 0 : data->clips.front().frames.front(), *sp);
    record_edit("Assign sprite sheet", std::move(before));
    return true;
}

} // namespace gamut::editor
