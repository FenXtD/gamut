// SPDX-License-Identifier: Apache-2.0
// Terrain authoring (ADR-0063): creating terrain assets and entities, sculpt and paint brushes
// (one undo entry per stroke holding the changed samples before and after), whole-terrain
// generate / auto paint, and writing edited heightfields back on save.
#include "gamut/procgen/tree.hpp"
#include "gamut/project/starter_materials.hpp"
#include "gamut/editor/editor.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/terrain/terrain.hpp"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <numbers>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;

Result<Entity> Editor::create_terrain(std::string_view relative_path, std::uint32_t resolution) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode to create terrain");
    const std::string ext(terrain::kTerrainExtension);
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = "terrain/Terrain" + ext;
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("terrain/Terrain_{}{}", i, ext);
    } else if (!rel.ends_with(ext)) {
        rel += ext;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");

    terrain::TerrainComponent comp;
    auto hf = terrain::make_flat(resolution);
    if (!hf) return std::move(hf).error();
    terrain::generate(*hf, {});
    terrain::auto_paint(*hf, comp.size);
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(terrain::save_file(db_->assets_dir() / *clean, *hf));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "terrain was written but not registered: " + *clean);
    comp.data = rec->uuid;

    Scene& s = *scene_;
    const Entity e = s.create("Terrain");
    auto& w = s.world();
    // Centre the terrain under the camera focus on the ground plane.
    w.get<Transform>(e)->position = {camera_.target.x, 0.0f, camera_.target.z};
    w.add<terrain::TerrainComponent>(e) = comp;
    s.update_transforms();
    if (terrains_) terrains_->update(s);
    const Uuid id = s.uuid(e);
    auto after = capture(s, {id});
    undo_.push({"Create Terrain", absent(after), std::move(after)});
    update_title();
    selection_ = {id};
    notify("Created terrain " + *clean);
    return e;
}

Result<Entity> Editor::add_foliage(Entity terrain_entity, std::int32_t layer) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode to add foliage");
    Scene& s = *scene_;
    if (!s.world().alive(terrain_entity) || !s.world().has<terrain::TerrainComponent>(terrain_entity))
        return make_error(ErrorCode::InvalidArgument, "add_foliage needs an entity with a Terrain");
    const Entity e = s.create("Foliage", terrain_entity);
    auto& w = s.world();
    terrain::FoliageComponent f;
    f.layer = std::clamp<std::int32_t>(layer, -1, static_cast<std::int32_t>(terrain::kMaxLayers) - 1);
    // The default species is a procedural grass tuft (ADR-0969), so a first scatter reads as a
    // meadow; swap in any mesh from the species palette.
    f.density = 1.5f;
    f.min_scale = 0.7f;
    f.max_scale = 1.25f;
    f.align_to_normal = 0.6f;
    f.draw_distance = 90.0f;
    f.fade_distance = 25.0f;
    f.min_distance = 0.3f; // blue-noise spacing, no stacked tufts (ADR-0967)
    f.clumping = 0.5f;     // patchy like a real meadow
    f.clump_size = 8.0f;
    f.slope_falloff = 10.0f;
    w.add<terrain::FoliageComponent>(e) = f;
    procgen::TreeComponent grass;
    grass.kind = procgen::TreeKind::Grass;
    grass.height = 0.45f;
    grass.crown_radius = 0.22f;
    grass.leaf_color = {0.33f, 0.52f, 0.2f, 1};
    grass.cast_shadows = false; // thousands of thin blades: shadows cost more than they show
    grass.single_mesh = true;
    // The starter leaves material sways in the wind and bends around FoliageBenders (ADR-0976).
    if (db_ && db_->find(project::starter_leaves_uuid())) grass.leaf_material = project::starter_leaves_uuid();
    w.add<procgen::TreeComponent>(e) = grass;
    (void)procgen::build_trees(s);
    s.update_transforms();
    if (terrains_) terrains_->update(s);
    const Uuid id = s.uuid(e);
    auto after = capture(s, {id});
    undo_.push({"Add Foliage", absent(after), std::move(after)});
    update_title();
    selection_ = {id};
    return e;
}

Result<Entity> Editor::add_tree_foliage(Entity terrain_entity, std::int32_t layer) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode to add foliage");
    Scene& s = *scene_;
    if (!s.world().alive(terrain_entity) || !s.world().has<terrain::TerrainComponent>(terrain_entity))
        return make_error(ErrorCode::InvalidArgument, "add_tree_foliage needs an entity with a Terrain");
    const Entity e = s.create("Tree Foliage", terrain_entity);
    auto& w = s.world();
    terrain::FoliageComponent f;
    f.layer = std::clamp<std::int32_t>(layer, -1, static_cast<std::int32_t>(terrain::kMaxLayers) - 1);
    f.density = 0.01f; // about one tree per 100 square metres before the weight and density masks
    f.min_scale = 0.7f;
    f.max_scale = 1.15f;
    f.max_slope = 30.0f;
    f.offset = -0.1f; // sink the trunk base into the ground
    f.draw_distance = 400.0f;
    f.fade_distance = 40.0f;
    f.impostor_distance = 60.0f;
    f.max_instances = 20000;
    f.min_distance = 0.5f; // no two trunks side by side (ADR-0967)
    f.priority = 10;       // grass and shrubs stay clear of the trunks (ADR-0968)
    f.footprint = 1.5f;
    w.add<terrain::FoliageComponent>(e) = f;
    procgen::TreeComponent tree;
    tree.kind = procgen::TreeKind::Branched;
    tree.single_mesh = true;
    w.add<procgen::TreeComponent>(e) = tree;
    (void)procgen::build_trees(s); // the MeshRenderer and merged mesh exist before the first frame
    s.update_transforms();
    if (terrains_) terrains_->update(s);
    const Uuid id = s.uuid(e);
    auto after = capture(s, {id});
    undo_.push({"Add Tree Foliage", absent(after), std::move(after)});
    update_title();
    selection_ = {id};
    return e;
}

namespace {
// The project path of a layer's mesh for the species palette ("(none)" when unset).
std::string palette_asset_label(assets::AssetDatabase* db, const Uuid& id) {
    if (id.is_nil()) return "(none)";
    if (db)
        if (const auto* r = db->find(id)) return r->path;
    return "(missing)";
}
} // namespace

std::vector<Entity> Editor::foliage_layers(Entity terrain_entity) {
    std::vector<Entity> out;
    Scene& s = active_scene();
    auto& w = s.world();
    if (terrain_entity.is_null() || !w.alive(terrain_entity)) return out;
    if (w.has<terrain::FoliageComponent>(terrain_entity)) out.push_back(terrain_entity);
    for (const Entity c : s.children(terrain_entity))
        if (w.has<terrain::FoliageComponent>(c)) out.push_back(c);
    return out;
}

Result<std::uint32_t> Editor::give_foliage_own_density(Entity foliage) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode to change foliage density");
    Scene& s = active_scene();
    auto& w = s.world();
    auto* f = w.alive(foliage) ? w.get<terrain::FoliageComponent>(foliage) : nullptr;
    if (!f) return make_error(ErrorCode::InvalidArgument, "the entity has no Foliage component");
    if (f->density_channel != 0)
        return make_error(ErrorCode::InvalidArgument, std::format("this layer already paints its own density (channel {})", f->density_channel));
    const Entity t = w.has<terrain::TerrainComponent>(foliage) ? foliage : s.parent(foliage);
    if (t.is_null() || !w.has<terrain::TerrainComponent>(t))
        return make_error(ErrorCode::InvalidArgument, "the Foliage layer is not on a terrain");
    Uuid data_id;
    const auto data = editable_terrain(t, &data_id);
    if (!data) return make_error(ErrorCode::InvalidArgument, "the terrain has no loaded heightfield");
    const std::uint32_t channel = terrain::free_foliage_channel(s, t);
    if (channel == 0)
        return make_error(ErrorCode::InvalidArgument,
                          std::format("all {} species channels on this terrain are in use", terrain::kFoliageChannels));
    // The channel may hold paint left by a deleted layer: undo restores it exactly.
    auto masks = std::make_shared<const std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>>(
        data->foliage_channels[channel - 1], data->has_foliage_mask() ? data->foliage : std::vector<std::uint8_t>{});
    const Uuid id = s.uuid(foliage);
    auto before = capture(s, {id});
    f->density_channel = channel;
    data->foliage_channels[channel - 1] = masks->second;
    data->touch_all();
    dirty_terrains_.insert(data_id);
    SceneCommand c;
    c.label = "Give foliage its own density";
    c.before = std::move(before);
    c.after = capture(s, {id});
    c.external = [this, data_id, channel, masks](bool redo) -> Status {
        const auto hf = terrains_ ? terrains_->data(data_id) : nullptr;
        if (!hf) return make_error(ErrorCode::NotFound, "terrain data " + data_id.to_string() + " is not loaded");
        hf->foliage_channels[channel - 1] = redo ? masks->second : masks->first;
        hf->touch_all();
        dirty_terrains_.insert(data_id);
        return {};
    };
    undo_.push(std::move(c));
    update_title();
    terrain_brush_.channel = channel;
    return channel;
}

void Editor::paint_foliage_layer(Entity foliage) {
    const auto* f = active_scene().world().get<terrain::FoliageComponent>(foliage);
    if (!f) return;
    terrain_brush_.channel = std::min(f->density_channel, terrain::kFoliageChannels);
    if (terrain_brush_.mode != terrain::BrushMode::Plant && terrain_brush_.mode != terrain::BrushMode::Clear)
        terrain_brush_.mode = terrain::BrushMode::Plant;
    terrain_tool_ = true;
}

Entity Editor::terrain_target() {
    if (play_state_ != PlayState::Editing) return kNullEntity;
    const Entity e = selected();
    if (e.is_null() || !active_scene().world().has<terrain::TerrainComponent>(e)) return kNullEntity;
    return e;
}

std::shared_ptr<terrain::Heightfield> Editor::editable_terrain(Entity t, Uuid* id) {
    Scene& s = active_scene();
    const auto* comp = t.is_null() ? nullptr : s.world().get<terrain::TerrainComponent>(t);
    if (!comp || !terrains_) return nullptr;
    auto data = terrains_->data(comp->data);
    if (!data || data->empty()) return nullptr;
    terrains_->add_data(comp->data, data); // survives clear_cache() on asset reloads
    if (id) *id = comp->data;
    return data;
}

std::optional<terrain::TerrainHit> Editor::terrain_under(math::Vec2 pixel, math::Vec2 viewport_size) {
    if (viewport_size.x <= 0 || viewport_size.y <= 0) return std::nullopt;
    Scene& s = active_scene();
    if (runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) return std::nullopt;
    if (terrains_) terrains_->update(s);
    const gizmo::View::Ray ray = gizmo_view(viewport_size).ray(pixel);
    return terrain::raycast(s, ray.origin, ray.direction, 1e5f);
}

Status Editor::load_terrain_stamp(const std::filesystem::path& image) {
    auto bytes = fs::read_binary(image, 256ull << 20);
    if (!bytes) return bytes.error();
    auto decoded = terrain::decode_heightmap(*bytes, terrain::heightmap_format_for(image));
    if (!decoded) return decoded.error();
    auto shape = terrain::stamp_from_heightmap(*decoded);
    if (!shape) return shape.error();
    terrain_stamp_image_ = image.string();
    terrain_brush_.stamp = std::make_shared<const terrain::StampShape>(std::move(*shape));
    terrain_brush_.mode = terrain::BrushMode::Stamp;
    return {};
}

void Editor::ensure_terrain_stamp() {
    if (terrain_brush_.stamp && !terrain_brush_.stamp->empty()) return;
    terrain_stamp_image_.clear();
    const auto preset = static_cast<terrain::StampPreset>(std::clamp<int>(terrain_stamp_preset_, 0, static_cast<int>(terrain::kStampPresetCount) - 1));
    terrain_brush_.stamp = std::make_shared<const terrain::StampShape>(terrain::make_stamp(preset, terrain_stamp_seed_));
}

bool Editor::begin_terrain_stroke(Entity t, math::Vec3 world_point, bool invert) {
    if (terrain_stroke_.active) end_terrain_stroke();
    if (play_state_ != PlayState::Editing) return false;
    Scene& s = active_scene();
    Uuid id;
    const auto data = editable_terrain(t, &id);
    const auto* wt = data ? s.world().get<WorldTransform>(t) : nullptr;
    if (!wt) return false;
    terrain_stroke_ = {};
    terrain_stroke_.active = true;
    terrain_stroke_.data = id;
    terrain_stroke_.brush = terrain_brush_;
    if (invert && terrain_brush_.mode == terrain::BrushMode::Raise) terrain_stroke_.brush.mode = terrain::BrushMode::Lower;
    else if (invert && terrain_brush_.mode == terrain::BrushMode::Lower) terrain_stroke_.brush.mode = terrain::BrushMode::Raise;
    else if (invert && terrain_brush_.mode == terrain::BrushMode::Plant) terrain_stroke_.brush.mode = terrain::BrushMode::Clear;
    else if (invert && terrain_brush_.mode == terrain::BrushMode::Clear) terrain_stroke_.brush.mode = terrain::BrushMode::Plant;
    else if (invert && terrain_brush_.mode == terrain::BrushMode::Hole) terrain_stroke_.brush.mode = terrain::BrushMode::Fill;
    else if (invert && terrain_brush_.mode == terrain::BrushMode::Fill) terrain_stroke_.brush.mode = terrain::BrushMode::Hole;
    if (terrain_brush_.mode == terrain::BrushMode::Stamp) {
        ensure_terrain_stamp();
        terrain_stroke_.brush.stamp = terrain_brush_.stamp;
        if (invert) terrain_stroke_.brush.stamp_height = -terrain_brush_.stamp_height; // Shift digs the shape in
    }
    terrain_stroke_.to_local = math::inverse(terrain::rigid_matrix(wt->matrix));
    terrain_stroke_.last = terrain_stroke_.to_local.transform_point(world_point);
    terrain_stroke_.original.resolution = data->resolution;
    terrain_stroke_.original.splat_scale = data->splat_scale;
    terrain_stroke_.original.heights = data->heights;
    terrain_stroke_.original.splat = data->splat;
    terrain_stroke_.original.splat_extra = data->splat_extra;
    terrain_stroke_.original.foliage = data->foliage;
    terrain_stroke_.original.foliage_channels = data->foliage_channels;
    terrain_stroke_.original.holes = data->holes;
    return true;
}

void Editor::continue_terrain_stroke(math::Vec3 world_point, float amount) {
    TerrainStroke& st = terrain_stroke_;
    if (!st.active || !terrains_) return;
    const auto data = terrains_->data(st.data);
    if (!data || data->resolution != st.original.resolution || data->splat_scale != st.original.splat_scale) return;
    const Entity t = terrain_target();
    const auto* comp = t.is_null() ? nullptr : active_scene().world().get<terrain::TerrainComponent>(t);
    if (!comp || comp->data != st.data) return;
    const math::Vec3 p = st.to_local.transform_point(world_point);
    if (st.brush.mode == terrain::BrushMode::Stamp) {
        // One shape per click: dragging does not smear copies across the terrain.
        if (!st.stamped) st.changed.merge(terrain::apply_brush(*data, comp->size, st.brush, p.x, p.z, 1.0f));
        st.stamped = true;
        st.last = p;
        return;
    }
    // Dabs at most a quarter radius apart so fast drags leave no gaps; the amount is shared.
    const float dx = p.x - st.last.x, dz = p.z - st.last.z;
    const float dist = std::sqrt(dx * dx + dz * dz);
    const float spacing = std::max(st.brush.radius * 0.25f, 1e-3f);
    const int steps = std::clamp(static_cast<int>(std::ceil(dist / spacing)), 1, 256);
    for (int i = 1; i <= steps; ++i) {
        const float f = static_cast<float>(i) / static_cast<float>(steps);
        st.changed.merge(terrain::apply_brush(*data, comp->size, st.brush, st.last.x + dx * f, st.last.z + dz * f,
                                              amount / static_cast<float>(steps)));
    }
    st.last = p;
}

void Editor::push_terrain_edit(std::string label, const Uuid& data, terrain::HeightfieldRegion before,
                               terrain::HeightfieldRegion after) {
    dirty_terrains_.insert(data);
    if (play_state_ != PlayState::Editing) return;
    auto regions = std::make_shared<const std::pair<terrain::HeightfieldRegion, terrain::HeightfieldRegion>>(
        std::move(before), std::move(after));
    SceneCommand c;
    c.label = std::move(label);
    c.external = [this, data, regions](bool redo) -> Status {
        const auto hf = terrains_ ? terrains_->data(data) : nullptr;
        if (!hf) return make_error(ErrorCode::NotFound, "terrain data " + data.to_string() + " is not loaded");
        terrain::paste_region(*hf, redo ? regions->second : regions->first);
        dirty_terrains_.insert(data);
        return {};
    };
    undo_.push(std::move(c));
    update_title();
}

void Editor::end_terrain_stroke() {
    if (!terrain_stroke_.active) return;
    TerrainStroke st = std::move(terrain_stroke_);
    terrain_stroke_ = {};
    if (st.changed.empty() || !terrains_) return; // nothing changed: no undo entry
    const auto data = terrains_->data(st.data);
    if (!data) return;
    const bool foliage = st.brush.mode == terrain::BrushMode::Plant || st.brush.mode == terrain::BrushMode::Clear;
    const bool holes = st.brush.mode == terrain::BrushMode::Hole || st.brush.mode == terrain::BrushMode::Fill;
    push_terrain_edit(holes     ? "Cut terrain holes"
                      : foliage ? "Paint foliage"
                      : st.brush.mode == terrain::BrushMode::Paint ? "Paint terrain"
                      : st.brush.mode == terrain::BrushMode::Stamp ? "Stamp terrain"
                                                                    : "Sculpt terrain",
                      st.data,
                      terrain::copy_region(st.original, st.changed), terrain::copy_region(*data, st.changed));
}

Status Editor::generate_terrain(Entity t, const terrain::GenerateSettings& settings) {
    Uuid id;
    const auto data = editable_terrain(t, &id);
    if (!data) return make_error(ErrorCode::InvalidArgument, "entity has no loaded terrain");
    const terrain::SampleRect all{0, 0, static_cast<std::int32_t>(data->resolution) - 1,
                                  static_cast<std::int32_t>(data->resolution) - 1};
    auto before = terrain::copy_region(*data, all);
    terrain::generate(*data, settings);
    data->touch_all();
    push_terrain_edit("Generate terrain", id, std::move(before), terrain::copy_region(*data, all));
    return {};
}

Status Editor::import_terrain_heightmap(Entity t, const std::filesystem::path& file, const terrain::HeightmapImport& settings,
                                        const TerrainHeightmapSource& source) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before importing a heightmap");
    Uuid id;
    const auto data = editable_terrain(t, &id);
    if (!data) return make_error(ErrorCode::InvalidArgument, "entity has no loaded terrain");
    Result<terrain::HeightImage> img = make_error(ErrorCode::InvalidArgument, "heightmap: nothing to import");
    if (source.tile_set) {
        img = terrain::load_heightmap_tiles(file, source.shared_edges, source.raw_width);
    } else {
        auto bytes = fs::read_binary(file, 512ull << 20);
        if (!bytes) return bytes.error();
        img = terrain::decode_heightmap(*bytes, terrain::heightmap_format_for(file), source.raw_width);
    }
    if (!img) return img.error();
    const terrain::SampleRect all{0, 0, static_cast<std::int32_t>(data->resolution) - 1,
                                  static_cast<std::int32_t>(data->resolution) - 1};
    auto before = terrain::copy_region(*data, all);
    auto import_settings = settings;
    import_settings.resolution = data->resolution; // resample onto the existing terrain
    terrain::apply_heightmap(*data, *img, import_settings);
    push_terrain_edit("Import heightmap", id, std::move(before), terrain::copy_region(*data, all));
    notify(std::format("Imported {}{} ({} x {}) onto a {} x {} terrain", file.filename().string(), source.tile_set ? " tile set" : "",
                       img->width, img->height, data->resolution, data->resolution));
    return {};
}

namespace {
const char* heightmap_extension(terrain::HeightmapFormat f) {
    switch (f) {
    case terrain::HeightmapFormat::Raw16: return ".r16";
    case terrain::HeightmapFormat::Raw32: return ".r32";
    case terrain::HeightmapFormat::Exr: return ".exr";
    case terrain::HeightmapFormat::Tiff: return ".tif";
    case terrain::HeightmapFormat::Pfm: return ".pfm";
    default: return ".png";
    }
}
} // namespace

Result<std::filesystem::path> Editor::export_terrain_heightmap(Entity t, std::filesystem::path file, terrain::HeightmapFormat format) {
    const auto data = editable_terrain(t, nullptr);
    if (!data) return make_error(ErrorCode::InvalidArgument, "entity has no loaded terrain");
    if (file.empty()) {
        if (!project_) return make_error(ErrorCode::InvalidArgument, "open a project first or pass a path");
        std::string name = "terrain";
        if (const auto* n = active_scene().world().get<scene::Name>(t); n && !n->value.empty()) name = n->value;
        for (char& c : name)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
        file = project_->root() / "exports" / "heightmaps" / (name + heightmap_extension(format));
    }
    const auto* comp = active_scene().world().get<terrain::TerrainComponent>(t);
    const float metres = comp ? comp->size.y : 1.0f; // float formats carry real heights
    std::error_code ec;
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
    if (auto st = terrain::export_heightmap_file(file, *data, metres); !st) return st.error();
    return file;
}

Status Editor::auto_paint_terrain(Entity t, const terrain::AutoPaintSettings& settings) {
    Uuid id;
    const auto data = editable_terrain(t, &id);
    if (!data) return make_error(ErrorCode::InvalidArgument, "entity has no loaded terrain");
    const terrain::SampleRect all{0, 0, static_cast<std::int32_t>(data->resolution) - 1,
                                  static_cast<std::int32_t>(data->resolution) - 1};
    auto before = terrain::copy_region(*data, all);
    terrain::auto_paint(*data, active_scene().world().get<terrain::TerrainComponent>(t)->size, settings);
    data->touch_all();
    push_terrain_edit("Auto paint terrain", id, std::move(before), terrain::copy_region(*data, all));
    return {};
}

Status Editor::set_terrain_splat_scale(Entity t, std::uint32_t scale) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before changing the paint detail");
    Uuid id;
    const auto data = editable_terrain(t, &id);
    if (!data) return make_error(ErrorCode::InvalidArgument, "entity has no loaded terrain");
    if (data->splat_scale == scale) return {};
    const terrain::SampleRect all{0, 0, static_cast<std::int32_t>(data->resolution) - 1,
                                  static_cast<std::int32_t>(data->resolution) - 1};
    auto before = terrain::copy_region(*data, all);
    if (auto st = terrain::set_splat_scale(*data, scale); !st) return st;
    push_terrain_edit("Change paint detail", id, std::move(before), terrain::copy_region(*data, all));
    return {};
}

Status Editor::save_terrains() {
    if (!db_ || !terrains_) return {};
    for (auto it = dirty_terrains_.begin(); it != dirty_terrains_.end();) {
        const assets::AssetRecord* rec = db_->find(*it);
        const auto data = terrains_->data(*it);
        if (!rec || !data) {
            it = dirty_terrains_.erase(it); // the asset is gone: nothing to write
            continue;
        }
        GAMUT_TRY_STATUS(terrain::save_file(db_->assets_dir() / rec->path, *data));
        it = dirty_terrains_.erase(it);
    }
    return {};
}

void Editor::terrain_viewport_input(math::Vec2 origin, math::Vec2 size, bool hovered, int view) {
    // Every viewport calls this (ADR-1521): the hovered one shows the brush, and only the view
    // that started a stroke continues and ends it.
    if (hovered || brush_hover_view_ == view) terrain_hover_.reset();
    const Entity t = terrain_tool_ ? terrain_target() : kNullEntity;
    if (t.is_null() || runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD) {
        if (terrain_stroke_.active) end_terrain_stroke();
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const bool owns_stroke = terrain_stroke_.active && brush_stroke_view_ == view;
    std::optional<terrain::TerrainHit> hit;
    if (hovered || owns_stroke) {
        hit = terrain_under({io.MousePos.x - origin.x, io.MousePos.y - origin.y}, size);
        if (hit && hit->entity != t) hit.reset();
    }
    if (hovered) {
        terrain_hover_ = hit;
        brush_hover_view_ = view;
    }
    if (hovered && hit && !terrain_stroke_.active && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (io.KeyCtrl && terrain_brush_.mode == terrain::BrushMode::Flatten) {
            const auto* comp = active_scene().world().get<terrain::TerrainComponent>(t);
            if (comp && comp->size.y > 0) terrain_brush_.target = std::clamp(hit->local.y / comp->size.y, 0.0f, 1.0f);
        } else if (begin_terrain_stroke(t, hit->point, io.KeyShift)) {
            brush_stroke_view_ = view;
            continue_terrain_stroke(hit->point, io.DeltaTime);
        }
    } else if (owns_stroke && hit && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        continue_terrain_stroke(hit->point, io.DeltaTime);
    }
    if (owns_stroke && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) end_terrain_stroke();
    if (hovered && !io.WantTextInput && !io.KeyCtrl && !terrain_stroke_.active) {
        if (ImGui::IsKeyPressed(ImGuiKey_1, false)) terrain_brush_.mode = terrain::BrushMode::Raise;
        if (ImGui::IsKeyPressed(ImGuiKey_2, false)) terrain_brush_.mode = terrain::BrushMode::Lower;
        if (ImGui::IsKeyPressed(ImGuiKey_3, false)) terrain_brush_.mode = terrain::BrushMode::Smooth;
        if (ImGui::IsKeyPressed(ImGuiKey_4, false)) terrain_brush_.mode = terrain::BrushMode::Flatten;
        if (ImGui::IsKeyPressed(ImGuiKey_5, false)) terrain_brush_.mode = terrain::BrushMode::Paint;
        if (ImGui::IsKeyPressed(ImGuiKey_6, false)) terrain_brush_.mode = terrain::BrushMode::Plant;
        if (ImGui::IsKeyPressed(ImGuiKey_7, false)) terrain_brush_.mode = terrain::BrushMode::Clear;
        if (ImGui::IsKeyPressed(ImGuiKey_8, false)) terrain_brush_.mode = terrain::BrushMode::Hole;
        if (ImGui::IsKeyPressed(ImGuiKey_9, false)) terrain_brush_.mode = terrain::BrushMode::Fill;
        if (ImGui::IsKeyPressed(ImGuiKey_0, false)) terrain_brush_.mode = terrain::BrushMode::Noise;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) terrain_brush_.radius = std::max(terrain_brush_.radius / 1.15f, 0.25f);
        if (ImGui::IsKeyPressed(ImGuiKey_RightBracket)) terrain_brush_.radius = std::min(terrain_brush_.radius * 1.15f, 512.0f);
    }
}

void Editor::draw_terrain_overlay(render::SceneRenderer& r) {
    if (!terrain_hover_ || !terrain_tool_) return;
    const Entity t = terrain_target();
    if (t.is_null() || t != terrain_hover_->entity) return;
    Scene& s = active_scene();
    const auto* comp = s.world().get<terrain::TerrainComponent>(t);
    const auto* wt = s.world().get<WorldTransform>(t);
    if (!comp || !wt) return;
    const math::Mat4 m = terrain::rigid_matrix(wt->matrix);
    const math::Vec3 c = terrain_hover_->local;
    // Outer radius and the inner full-strength ring, draped over the surface.
    auto ring = [&](float radius, math::Color color) {
        constexpr int kSegments = 48;
        std::optional<math::Vec3> prev;
        for (int i = 0; i <= kSegments; ++i) {
            const float a = static_cast<float>(i) / kSegments * 2.0f * std::numbers::pi_v<float>;
            const float x = c.x + std::cos(a) * radius, z = c.z + std::sin(a) * radius;
            const math::Vec3 world = m.transform_point({x, c.y, z});
            const auto h = terrain::height_at(s, t, world.x, world.z);
            const math::Vec3 p = h ? math::Vec3{world.x, *h + 0.05f, world.z} : world;
            if (prev) r.line(*prev, p, color);
            prev = p;
        }
    };
    const bool foliage = terrain_brush_.mode == terrain::BrushMode::Plant || terrain_brush_.mode == terrain::BrushMode::Clear;
    const bool hole_mode = terrain_brush_.mode == terrain::BrushMode::Hole || terrain_brush_.mode == terrain::BrushMode::Fill;
    const math::Color color = hole_mode                                    ? math::Color{0.85f, 0.35f, 1.0f, 1}
                              : foliage                                    ? math::Color{0.35f, 0.95f, 0.35f, 1}
                              : terrain_brush_.mode == terrain::BrushMode::Paint ? math::Color{0.3f, 0.8f, 1.0f, 1}
                                                                                 : math::Color{1.0f, 0.75f, 0.2f, 1};
    ring(terrain_brush_.radius, color);
    if (terrain_brush_.falloff > 0.01f && terrain_brush_.falloff < 0.99f)
        ring(terrain_brush_.radius * (1.0f - terrain_brush_.falloff), {color.r * 0.6f, color.g * 0.6f, color.b * 0.6f, 1});
    r.line(terrain_hover_->point, terrain_hover_->point + terrain_hover_->normal * std::max(terrain_brush_.radius * 0.3f, 0.5f),
           color);
}


// The species palette (ADR-0955): one row per Foliage layer on the terrain with its mesh, live
// instance count and density channel. Clicking a row points Plant/Clear at what it follows.
void Editor::draw_foliage_palette(Entity t) {
    const std::vector<Entity> layers = foliage_layers(t);
    if (layers.empty()) return;
    Scene& s = active_scene();
    auto& w = s.world();
    ImGui::SeparatorText("Foliage species");
    const bool painting = terrain_brush_.mode == terrain::BrushMode::Plant || terrain_brush_.mode == terrain::BrushMode::Clear;
    if (ImGui::Selectable("Shared density (every layer without its own)", painting && terrain_brush_.channel == 0)) {
        terrain_brush_.channel = 0;
        if (!painting) terrain_brush_.mode = terrain::BrushMode::Plant;
        terrain_tool_ = true;
    }
    if (!ImGui::BeginTable("##foliage_species", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) return;
    ImGui::TableSetupColumn("Layer", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("Mesh", ImGuiTableColumnFlags_WidthStretch, 1.5f);
    ImGui::TableSetupColumn("Instances", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Density", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    Entity own_request;
    for (const Entity e : layers) {
        const auto* f = w.get<terrain::FoliageComponent>(e);
        const auto* rt = w.get<terrain::FoliageRuntime>(e);
        const auto* mr = w.get<MeshRendererComponent>(e);
        const auto* n = w.get<scene::Name>(e);
        ImGui::PushID(static_cast<int>(e.index));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool current = painting && f->density_channel != 0 && terrain_brush_.channel == f->density_channel;
        const std::string label = n && !n->value.empty() ? n->value : std::string("Foliage");
        if (ImGui::Selectable(label.c_str(), current, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
            paint_foliage_layer(e);
            if (ImGui::GetIO().KeyCtrl) selection_ = {s.uuid(e)};
        }
        ImGui::SetItemTooltip("Click to paint what this layer follows; Ctrl-click also selects it");
        ImGui::TableNextColumn();
        const auto* tree = w.get<procgen::TreeComponent>(e);
        if (tree && tree->single_mesh) ImGui::TextUnformatted(tree->kind == procgen::TreeKind::Conifer ? "tree (conifer)"
                                                               : tree->kind == procgen::TreeKind::Branched ? "tree (branched)"
                                                                                                           : "tree (broadleaf)");
        else if (!mr) ImGui::TextDisabled("no mesh");
        else if (!mr->mesh_asset.is_nil()) ImGui::TextUnformatted(palette_asset_label(db_.get(), mr->mesh_asset).c_str());
        else ImGui::TextUnformatted(mr->primitive.empty() ? "mesh" : mr->primitive.c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%u", rt ? rt->instances : 0u);
        ImGui::TableNextColumn();
        if (f->density_channel == 0) {
            ImGui::TextDisabled("shared");
            ImGui::SameLine();
            if (ImGui::SmallButton("Own")) own_request = e;
            ImGui::SetItemTooltip("Give this species its own painted density (starts as a copy of the shared one)");
        } else {
            ImGui::Text("#%u", f->density_channel);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
    if (!own_request.is_null()) {
        if (auto c = give_foliage_own_density(own_request); !c) notify("foliage density: " + c.error().message, true);
        else notify(std::format("The layer now paints its own density (channel {})", *c));
    }
}

void Editor::draw_terrain_tools() {
    if (!show_terrain_tools_) return;
    const Entity t = terrain_target();
    if (t.is_null()) return; // only shown while a terrain is selected
    if (!ImGui::Begin("Terrain Tools", &show_terrain_tools_)) {
        ImGui::End();
        return;
    }
    ImGui::Checkbox("Sculpt in viewport", &terrain_tool_);
    if (runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD)
        ImGui::TextDisabled("Sculpting works in 3D scenes.");
    static constexpr terrain::BrushMode kModes[] = {terrain::BrushMode::Raise, terrain::BrushMode::Lower,
                                                    terrain::BrushMode::Smooth, terrain::BrushMode::Flatten,
                                                    terrain::BrushMode::Paint, terrain::BrushMode::Plant,
                                                    terrain::BrushMode::Clear, terrain::BrushMode::Hole,
                                                    terrain::BrushMode::Fill, terrain::BrushMode::Noise,
                                                    terrain::BrushMode::Erode, terrain::BrushMode::Terrace,
                                                    terrain::BrushMode::Stamp};
    for (std::size_t i = 0; i < std::size(kModes); ++i) {
        if (i && i != 5 && i != 9) ImGui::SameLine(); // foliage and hole brushes, then shaping brushes, on their own rows
        const std::string label(terrain::brush_mode_name(kModes[i]));
        const std::string text = i < 9 ? std::format("{} ({})", label, i + 1) : (i == 9 ? label + " (0)" : label);
        if (ImGui::RadioButton(text.c_str(), terrain_brush_.mode == kModes[i])) {
            terrain_brush_.mode = kModes[i];
            terrain_tool_ = true;
        }
    }
    ImGui::DragFloat("Radius (m)", &terrain_brush_.radius, 0.1f, 0.25f, 512.0f, "%.2f");
    ImGui::SliderFloat("Strength", &terrain_brush_.strength, 0.0f, 1.0f);
    ImGui::SliderFloat("Falloff", &terrain_brush_.falloff, 0.0f, 1.0f);
    if (terrain_brush_.mode == terrain::BrushMode::Flatten) {
        ImGui::SliderFloat("Target height", &terrain_brush_.target, 0.0f, 1.0f);
        ImGui::TextDisabled("Ctrl-click the terrain to pick the target.");
    }
    if (terrain_brush_.mode == terrain::BrushMode::Paint) {
        // 16 paint layers (ADR-1286); 4..15 show on Vulkan, Metal and D3D12 (OpenGL ES draws 0..3).
        static constexpr const char* kLayers[] = {"Layer 0 (grass)", "Layer 1 (rock)", "Layer 2 (sand)", "Layer 3 (snow)",
                                                  "Layer 4",         "Layer 5",        "Layer 6",        "Layer 7",
                                                  "Layer 8",         "Layer 9",        "Layer 10",       "Layer 11",
                                                  "Layer 12",        "Layer 13",       "Layer 14",       "Layer 15"};
        static_assert(std::size(kLayers) == terrain::kMaxLayers);
        int layer = static_cast<int>(std::min(terrain_brush_.layer, terrain::kMaxLayers - 1));
        if (ImGui::Combo("Layer", &layer, kLayers, static_cast<int>(std::size(kLayers))))
            terrain_brush_.layer = static_cast<std::uint32_t>(layer);
    }
    if (terrain_brush_.mode == terrain::BrushMode::Noise) {
        ImGui::DragFloat("Bump size (m)", &terrain_brush_.scale, 0.1f, 0.5f, 256.0f, "%.1f");
        int nseed = static_cast<int>(terrain_brush_.seed & 0x7fffffff);
        if (ImGui::InputInt("Pattern", &nseed)) terrain_brush_.seed = static_cast<std::uint32_t>(std::max(nseed, 0));
        ImGui::TextDisabled("Adds rough ground; brushing the same spot again deepens the same bumps.");
    }
    if (terrain_brush_.mode == terrain::BrushMode::Erode)
        ImGui::TextDisabled("Water carves gullies down slopes and drops sediment below; steep cliffs crumble.");
    if (terrain_brush_.mode == terrain::BrushMode::Terrace) {
        ImGui::DragFloat("Step height (m)", &terrain_brush_.step, 0.05f, 0.1f, 100.0f, "%.2f");
        ImGui::TextDisabled("Pulls slopes onto flat steps, for fields, rice terraces and stepped cliffs.");
    }
    if (terrain_brush_.mode == terrain::BrushMode::Stamp) {
        const bool from_image = !terrain_stamp_image_.empty();
        std::string preview = from_image ? std::filesystem::path(terrain_stamp_image_).filename().string()
                                         : std::string(terrain::stamp_preset_name(static_cast<terrain::StampPreset>(terrain_stamp_preset_)));
        if (ImGui::BeginCombo("Shape", preview.c_str())) {
            for (std::uint32_t i = 0; i < terrain::kStampPresetCount; ++i) {
                const std::string name(terrain::stamp_preset_name(static_cast<terrain::StampPreset>(i)));
                if (ImGui::Selectable(name.c_str(), !from_image && terrain_stamp_preset_ == static_cast<int>(i))) {
                    terrain_stamp_preset_ = static_cast<int>(i);
                    terrain_stamp_image_.clear();
                    terrain_brush_.stamp.reset();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("Image...")) {
            pick_files([this](std::vector<std::string> files) {
                if (files.empty()) return;
                if (auto st = load_terrain_stamp(files.front()); !st) notify("stamp image: " + st.error().message, true);
                else notify("Stamp shape from " + std::filesystem::path(files.front()).filename().string());
            });
        }
        ImGui::SetItemTooltip("Use a greyscale heightmap image as the shape (black = ground, white = full height)");
        if (!from_image) {
            int sseed = static_cast<int>(terrain_stamp_seed_ & 0x7fffffff);
            if (ImGui::InputInt("Variation", &sseed)) {
                terrain_stamp_seed_ = static_cast<std::uint32_t>(std::max(sseed, 0));
                terrain_brush_.stamp.reset();
            }
        }
        ImGui::DragFloat("Height (m)", &terrain_brush_.stamp_height, 0.25f, -500.0f, 500.0f, "%.1f");
        ImGui::SliderFloat("Rotation", &terrain_brush_.rotation, -180.0f, 180.0f, "%.0f deg");
        ImGui::TextDisabled("Click to place the whole shape; Shift-click digs it in. Radius sets its size.");
    }
    if (terrain_brush_.mode == terrain::BrushMode::Plant || terrain_brush_.mode == terrain::BrushMode::Clear) {
        if (terrain_brush_.channel == 0) ImGui::TextDisabled("Painting the shared density: every layer without its own follows it.");
        else ImGui::TextDisabled("Painting species channel %u: only the layers below marked #%u change.", terrain_brush_.channel, terrain_brush_.channel);
    }
    if (terrain_brush_.mode == terrain::BrushMode::Hole || terrain_brush_.mode == terrain::BrushMode::Fill)
        ImGui::TextDisabled("Hole cuts the surface, collision and navmesh for cave and tunnel entrances; Fill closes it.");
    ImGui::TextDisabled("Shift swaps raise/lower, plant/clear and hole/fill, [ and ] resize, 1-9 and 0 pick a mode.");
    ImGui::Separator();
    int seed = static_cast<int>(terrain_generate_.seed & 0x7fffffff);
    if (ImGui::InputInt("Seed", &seed)) terrain_generate_.seed = static_cast<std::uint64_t>(std::max(seed, 0));
    ImGui::SliderFloat("Frequency", &terrain_generate_.frequency, 0.5f, 16.0f);
    ImGui::SliderFloat("Amplitude", &terrain_generate_.amplitude, 0.0f, 1.0f);
    ImGui::SliderFloat("Ridges", &terrain_generate_.ridge, 0.0f, 1.0f);
    if (ImGui::Button("Generate"))
        if (auto st = generate_terrain(t, terrain_generate_); !st) notify("generate failed: " + st.error().message, true);
    ImGui::SameLine();
    if (ImGui::Button("Auto Paint"))
        if (auto st = auto_paint_terrain(t); !st) notify("auto paint failed: " + st.error().message, true);
    if (const auto data = editable_terrain(t, nullptr)) {
        // Paint grid finer than the heights (ADR-1289): sharper paint without more geometry.
        static const char* kDetail[] = {"1x (height grid)", "2x", "4x"};
        int detail = data->splat_scale >= 4 ? 2 : data->splat_scale >= 2 ? 1 : 0;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140);
        if (ImGui::Combo("Paint detail", &detail, kDetail, 3)) {
            const std::uint32_t scale = 1u << detail;
            if (!terrain::valid_splat_scale(data->resolution, scale))
                notify(std::format("{}x paint detail needs at most {} samples a side; this terrain has {}", scale, terrain::kMaxResolution,
                                   data->resolution),
                       true);
            else if (auto st = set_terrain_splat_scale(t, scale); !st)
                notify("paint detail failed: " + st.error().message, true);
        }
        ImGui::SetItemTooltip("Paint samples per height cell. 2x and 4x paint sharper edges and paths and cost 4x and 16x the "
                              "paint memory; OpenGL ES still draws the height grid's samples.");
    }
    ImGui::Separator();
    ImGui::Checkbox("Flip rows", &terrain_heightmap_import_.flip_rows);
    ImGui::SetItemTooltip("For tools that store the far (+z) edge in the first image row");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160);
    ImGui::DragFloatRange2("Range", &terrain_heightmap_import_.min_height, &terrain_heightmap_import_.max_height, 0.005f, 0.0f,
                           1.0f, "%.2f", "%.2f", ImGuiSliderFlags_AlwaysClamp);
    {
        static const char* kRanges[] = {"File range", "Metres", "Custom"};
        ImGui::SetNextItemWidth(110);
        ImGui::Combo("Float values", &terrain_heightmap_float_range_, kRanges, 3);
        ImGui::SetItemTooltip("EXR, TIFF, PFM and raw 32-bit files: map the file's lowest..highest value, metres (0..this "
                              "terrain's height) or a custom range onto Range");
        if (terrain_heightmap_float_range_ == 2) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160);
            ImGui::DragFloatRange2("Source", &terrain_heightmap_import_.source_low, &terrain_heightmap_import_.source_high, 1.0f,
                                   -1e6f, 1e6f, "%.1f", "%.1f");
        }
        int raw_width = static_cast<int>(terrain_heightmap_source_.raw_width);
        ImGui::SetNextItemWidth(110);
        if (ImGui::InputInt("Raw width", &raw_width)) terrain_heightmap_source_.raw_width = static_cast<std::uint32_t>(std::clamp(raw_width, 0, 8192));
        ImGui::SetItemTooltip("Row length of a non-square .r16/.raw/.r32 file; 0 = square");
        ImGui::SameLine();
        ImGui::Checkbox("Tile set", &terrain_heightmap_source_.tile_set);
        ImGui::SetItemTooltip("Pick any tile (name_x0_y0, name_y0_x0, name_x0y0 or name_0_0) to join the whole set");
        if (terrain_heightmap_source_.tile_set) {
            ImGui::SameLine();
            ImGui::Checkbox("Shared edges", &terrain_heightmap_source_.shared_edges);
            ImGui::SetItemTooltip("Tiles repeat their neighbour's edge row and column (World Machine \"share edges\", Unreal)");
        }
    }
    if (ImGui::Button("Import Heightmap...")) {
        const Uuid scene_terrain = active_scene().world().get<terrain::TerrainComponent>(t)->data;
        pick_files([this, scene_terrain](std::vector<std::string> files) {
            if (files.empty()) return;
            const Entity target = terrain_target();
            const auto* comp = target.is_null() ? nullptr : active_scene().world().get<terrain::TerrainComponent>(target);
            if (!comp || comp->data != scene_terrain) return notify("heightmap import: the terrain is no longer selected", true);
            terrain::HeightmapImport settings = terrain_heightmap_import_;
            if (terrain_heightmap_float_range_ == 0) settings.source_low = settings.source_high = 0.0f;
            else if (terrain_heightmap_float_range_ == 1) {
                settings.source_low = 0.0f;
                settings.source_high = comp->size.y;
            }
            if (auto st = import_terrain_heightmap(target, files.front(), settings, terrain_heightmap_source_); !st)
                notify("heightmap import failed: " + st.error().message, true);
        });
    }
    ImGui::SetItemTooltip("PNG (8/16-bit), raw 16-bit (.r16/.raw) or 32-bit float (.r32), OpenEXR, TIFF/GeoTIFF or PFM; "
                          "resampled to this terrain");
    ImGui::SameLine();
    static const terrain::HeightmapFormat kExportFormats[] = {terrain::HeightmapFormat::Png, terrain::HeightmapFormat::Raw16,
                                                              terrain::HeightmapFormat::Exr, terrain::HeightmapFormat::Tiff,
                                                              terrain::HeightmapFormat::Raw32, terrain::HeightmapFormat::Pfm};
    static const char* kExportNames[] = {"PNG 16-bit", "Raw 16-bit", "EXR float", "TIFF float", "Raw float", "PFM float"};
    terrain_heightmap_export_format_ = std::clamp(terrain_heightmap_export_format_, 0, 5);
    if (ImGui::Button("Export Heightmap")) {
        if (auto p = export_terrain_heightmap(t, {}, kExportFormats[terrain_heightmap_export_format_]); p)
            notify_file("Exported " + p->string(), *p);
        else notify("heightmap export failed: " + p.error().message, true);
    }
    ImGui::SetItemTooltip("Writes to exports/heightmaps in the project; float formats store metres");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##heightmap_format", &terrain_heightmap_export_format_, kExportNames, 6);
    ImGui::Separator();
    if (ImGui::Button("Add Foliage")) {
        const auto layer = static_cast<std::int32_t>(std::min(terrain_brush_.layer, terrain::kMaxLayers - 1));
        if (auto e = add_foliage(t, layer); !e) notify("add foliage failed: " + e.error().message, true);
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Tree Foliage")) {
        const auto layer = static_cast<std::int32_t>(std::min(terrain_brush_.layer, terrain::kMaxLayers - 1));
        if (auto e = add_tree_foliage(t, layer); !e) notify("add tree foliage failed: " + e.error().message, true);
    }
    ImGui::SetItemTooltip("A procedural branched tree as a species, with impostors past 60 m");
    ImGui::SameLine();
    ImGui::TextDisabled("scatters on the paint layer; Plant/Clear (6, 7) thin it");
    draw_foliage_palette(t);
    if (!dirty_terrains_.empty()) ImGui::TextDisabled("%zu edited terrain(s) are written on save.", dirty_terrains_.size());
    ImGui::End();
}

} // namespace gamut::editor
