// SPDX-License-Identifier: Apache-2.0
// Hair panel (ADR-0568): strand hair (groom::GroomComponent, ADR-0370) on the selected
// character without typing region lists. Looks and colour swatches, region toggles, shape,
// motion and shading controls (live while dragging, one undo step per drag), and what the hair
// costs per region with warnings. New hair goes on the character's head joint so it follows the
// head.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/alembic.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/rig.hpp"
#include "gamut/runtime/groom_access.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

constexpr std::array<groom::Region, 7> kRegions{groom::Region::Scalp,     groom::Region::Eyebrows,  groom::Region::Eyelashes,
                                                groom::Region::Moustache, groom::Region::Beard,     groom::Region::Sideburns,
                                                groom::Region::Body};
constexpr const char* kRegionLabels[] = {"Scalp", "Eyebrows", "Eyelashes", "Moustache", "Beard", "Sideburns", "Body fur"};

constexpr HairColor kColors[] = {
    {"Black", {0.012f, 0.010f, 0.009f, 1}, {0.020f, 0.017f, 0.015f, 1}},
    {"Dark brown", {0.045f, 0.032f, 0.024f, 1}, {0.075f, 0.055f, 0.040f, 1}},
    {"Brown", {0.110f, 0.065f, 0.035f, 1}, {0.180f, 0.110f, 0.060f, 1}},
    {"Auburn", {0.170f, 0.050f, 0.020f, 1}, {0.260f, 0.090f, 0.040f, 1}},
    {"Ginger", {0.350f, 0.120f, 0.040f, 1}, {0.500f, 0.200f, 0.070f, 1}},
    {"Blonde", {0.450f, 0.320f, 0.170f, 1}, {0.620f, 0.480f, 0.280f, 1}},
    {"Platinum", {0.700f, 0.650f, 0.550f, 1}, {0.820f, 0.780f, 0.700f, 1}},
    {"Grey", {0.250f, 0.250f, 0.250f, 1}, {0.400f, 0.400f, 0.400f, 1}},
};


// ADR-2628: one source for every hair setting's label, limits and help: the Groom schema, which
// the Inspector draws too. The panel keeps its own units (cm, mm) and slider feel on top.
const FieldInfo* hair_field(std::string_view name) {
    static const ComponentSchema* schema = find_schema("Groom");
    if (!schema) schema = find_schema("Groom");
    return schema ? schema->field(name) : nullptr;
}

const char* hair_label(std::string_view name) {
    const FieldInfo* f = hair_field(name);
    return f && !f->label.empty() ? f->label.c_str() : "?";
}

void hair_tooltip(std::string_view name) {
    if (const FieldInfo* f = hair_field(name); f && !f->tooltip.empty()) kit::tooltip(f->tooltip.c_str());
}

// A slider over the schema range, shown times `scale` (metres as cm...), with the schema's label
// and tooltip. Writes back unscaled.
bool hair_slider(std::string_view name, float& value, const char* format, float scale = 1.0f, ImGuiSliderFlags flags = 0) {
    const FieldInfo* f = hair_field(name);
    const float lo = f && f->bounded() ? f->min : 0.0f, hi = f && f->bounded() ? f->max : 1.0f;
    float shown = value * scale;
    const std::string id = std::string(hair_label(name)) + "##" + std::string(name);
    const bool ch = ImGui::SliderFloat(kit::prop(id.c_str()), &shown, lo * scale, hi * scale, format, flags);
    if (ch) value = std::clamp(shown / scale, lo, hi);
    hair_tooltip(name);
    return ch;
}

bool hair_slider_int(std::string_view name, std::uint32_t& value) {
    const FieldInfo* f = hair_field(name);
    const int lo = f && f->bounded() ? static_cast<int>(f->min) : 0, hi = f && f->bounded() ? static_cast<int>(f->max) : 100;
    int v = static_cast<int>(value);
    const std::string id = std::string(hair_label(name)) + "##" + std::string(name);
    const bool ch = ImGui::SliderInt(kit::prop(id.c_str()), &v, lo, hi);
    if (ch) value = static_cast<std::uint32_t>(std::clamp(v, lo, hi));
    hair_tooltip(name);
    return ch;
}

bool hair_drag3(std::string_view name, math::Vec3& v, float speed_fallback, float lo, float hi) {
    const FieldInfo* f = hair_field(name);
    const std::string id = std::string(hair_label(name)) + "##" + std::string(name);
    const bool ch = ImGui::DragFloat3(kit::prop(id.c_str()), &v.x, f && f->speed > 0 ? f->speed : speed_fallback, lo, hi, "%.2f");
    hair_tooltip(name);
    return ch;
}

std::string lower(std::string_view v) {
    std::string out(v);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string entity_name(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

bool has_region(const groom::GroomComponent& c, groom::Region r) {
    const auto list = groom::parse_regions(c.regions);
    return std::find(list.begin(), list.end(), r) != list.end();
}

// Rebuilds the comma list in the fixed region order, so toggling never reorders it.
std::string with_region(const groom::GroomComponent& c, groom::Region r, bool on) {
    const auto list = groom::parse_regions(c.regions);
    std::string out;
    for (const groom::Region k : kRegions) {
        const bool keep = k == r ? on : std::find(list.begin(), list.end(), k) != list.end();
        if (!keep) continue;
        if (!out.empty()) out += ", ";
        out += groom::region_name(k);
    }
    return out;
}

ImVec4 display(const math::Color& linear) {
    const auto enc = [](float v) {
        v = std::clamp(v, 0.0f, 1.0f);
        return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    };
    return {enc(linear.r), enc(linear.g), enc(linear.b), 1.0f};
}

std::string bytes_text(std::size_t b) {
    if (b >= 1024u * 1024u) return std::format("{:.1f} MB", static_cast<double>(b) / (1024.0 * 1024.0));
    return std::format("{:.0f} KB", static_cast<double>(b) / 1024.0);
}

} // namespace

const char* hair_look_name(HairLook look) noexcept {
    switch (look) {
    case HairLook::Short:
        return "Short";
    case HairLook::Long:
        return "Long";
    case HairLook::Curly:
        return "Curly";
    case HairLook::Buzz:
        return "Buzz cut";
    case HairLook::Bearded:
        return "Bearded";
    case HairLook::BrowsAndLashes:
        return "Brows & lashes";
    case HairLook::Fur:
        return "Fur";
    case HairLook::Count:
        break;
    }
    return "";
}

void apply_hair_look(groom::GroomComponent& c, HairLook look) noexcept {
    c.length_scale = 1.0f;
    c.density_scale = 1.0f;
    c.curl = 0.0f;
    c.stiffness = 1.0f;
    c.simulate = true;
    switch (look) {
    case HairLook::Short:
    case HairLook::Count:
        c.regions = "scalp, eyebrows, eyelashes";
        break;
    case HairLook::Long:
        c.regions = "scalp, eyebrows, eyelashes";
        c.length_scale = 3.2f;
        c.stiffness = 0.7f;
        break;
    case HairLook::Curly:
        c.regions = "scalp, eyebrows, eyelashes";
        c.length_scale = 1.6f;
        c.density_scale = 0.9f;
        c.curl = 6.0f;
        break;
    case HairLook::Buzz:
        c.regions = "scalp, eyebrows, eyelashes";
        c.length_scale = 0.15f;
        c.stiffness = 2.0f;
        c.simulate = false;
        break;
    case HairLook::Bearded:
        c.regions = "scalp, eyebrows, eyelashes, moustache, beard, sideburns";
        break;
    case HairLook::BrowsAndLashes:
        c.regions = "eyebrows, eyelashes";
        break;
    case HairLook::Fur:
        c.regions = "body";
        c.length_scale = 0.6f;
        c.density_scale = 0.6f;
        break;
    }
}

std::span<const HairColor> hair_colors() noexcept { return kColors; }

Entity Editor::hair_target(Entity e) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return {};
    if (w.get<groom::GroomComponent>(e)) return e;
    // Breadth first, so the character's own head wins over a deeper "head_end" helper.
    Entity partial{};
    std::deque<Entity> queue{e};
    while (!queue.empty()) {
        const Entity cur = queue.front();
        queue.pop_front();
        if (cur != e) {
            if (w.get<groom::GroomComponent>(cur)) return cur;
            const std::string n = lower(entity_name(s, cur));
            if (n == "head" || n.ends_with(":head") || n.ends_with("_head") || n.ends_with(" head")) return cur;
            if (partial.is_null() && n.find("head") != std::string::npos && n.find("end") == std::string::npos &&
                n.find("top") == std::string::npos)
                partial = cur;
        }
        for (const Entity c : s.children(cur)) queue.push_back(c);
    }
    return partial.is_null() ? e : partial;
}

Entity Editor::add_hair(Entity e, HairLook look) {
    Scene& s = active_scene();
    const Entity target = hair_target(e);
    if (target.is_null()) return {};
    auto& w = s.world();
    if (w.get<groom::GroomComponent>(target)) return target;
    groom::register_components();
    auto before = capture(s, {s.uuid(target)});
    auto& g = w.add<groom::GroomComponent>(target);
    apply_hair_look(g, look);
    record_edit(std::format("Add Hair ({})", hair_look_name(look)), std::move(before));
    hair_cache_.valid = false;
    return target;
}

bool Editor::set_hair(Entity e, const groom::GroomComponent& hair, std::string label) {
    Scene& s = active_scene();
    auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (!g) return false;
    if (*g == hair) return true;
    auto before = capture(s, {s.uuid(e)});
    *g = hair;
    record_edit(std::move(label), std::move(before));
    return true;
}

Entity Editor::attach_groom_file(Entity root, const std::string& asset) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(root) || asset.empty()) return {};
    Entity mesh{};
    std::deque<Entity> queue{root};
    while (!queue.empty() && mesh.is_null()) {
        const Entity cur = queue.front();
        queue.pop_front();
        if (w.get<animation::SkinnedMeshComponent>(cur) && w.get<MeshRendererComponent>(cur)) mesh = cur;
        for (const Entity c : s.children(cur)) queue.push_back(c);
    }
    if (mesh.is_null()) return {};
    groom::register_components();
    auto before = capture(s, {s.uuid(mesh)});
    groom::GroomComponent g = w.get<groom::GroomComponent>(mesh) ? *w.get<groom::GroomComponent>(mesh) : groom::GroomComponent{};
    g.surface = groom::GroomSurface::Mesh;
    g.asset = asset;
    g.regions = "scalp";
    g.density_scale = 1.0f, g.width_scale = 1.0f; // the file holds the grown density
    if (w.get<groom::GroomComponent>(mesh))
        *w.get<groom::GroomComponent>(mesh) = g;
    else
        w.add<groom::GroomComponent>(mesh) = g;
    record_edit("Add Strand Hair", std::move(before));
    hair_cache_.valid = false;
    return mesh;
}

Result<std::string> Editor::save_hair_groom(Entity e, std::string path) {
    Scene& s = active_scene();
    auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (!g) return make_error(ErrorCode::NotFound, "this object has no hair");
    if (!db_ || db_->packaged()) return make_error(ErrorCode::Unsupported, "open a project to save grooms");
    if (!g->asset.empty()) return make_error(ErrorCode::InvalidArgument, "this hair already draws " + g->asset);
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.starts_with("/")) path.erase(0, 1);
    if (path.starts_with("assets/")) path.erase(0, 7);
    if (path.empty() || path.find("..") != std::string::npos || path.find(':') != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, "give a file name inside the project's assets folder");
    if (!path.ends_with(".vgroom")) path += ".vgroom";
    groom::Groom built;
    if (g->surface == groom::GroomSurface::Mesh) {
        // ADR-1934: hair on a character mesh is grown by the viewport from the skinned surface,
        // which Studio does not hold; save the groom it grew (mesh space, rest pose).
        auto grown = cache_ ? runtime::grown_groom(*cache_, s.uuid(e), *g) : std::nullopt;
        if (!grown)
            return make_error(ErrorCode::Pending,
                              "the hair has not grown on the mesh yet: let the viewport draw it (it needs a MeshRenderer with a model), then save");
        built = std::move(*grown);
    } else {
        built = groom::build_component_groom(*g);
    }
    if (built.layers.empty()) return make_error(ErrorCode::InvalidArgument, "no strands grew: tick a region first");
    built.name = entity_name(s, e);
    const fs::Path file = db_->assets_dir() / fs::Path(path);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (auto st = fs::write_text_atomic(file, json::stringify(groom::to_json(built))); !st) return st.error();
    (void)db_->refresh();
    groom::GroomComponent c = *g;
    c.asset = path;
    // The file stores the grown density; the component no longer scales it twice.
    c.density_scale = 1.0f;
    c.width_scale = 1.0f;
    (void)set_hair(e, c, "Save Hair as Groom");
    return path;
}

namespace {
// A file name inside assets/ with ".vgroom" appended, or empty when it would leave the folder.
std::string groom_asset_path(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.starts_with("/")) path.erase(0, 1);
    if (path.starts_with("assets/")) path.erase(0, 7);
    if (path.empty() || path.find("..") != std::string::npos || path.find(':') != std::string::npos) return {};
    if (!path.ends_with(".vgroom")) path += ".vgroom";
    return path;
}
} // namespace

Result<std::string> Editor::import_hair_alembic(Entity e, std::string abc, std::string path, float scale) {
    Scene& s = active_scene();
    auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (!g) return make_error(ErrorCode::NotFound, "this object has no hair: add hair first");
    if (!db_ || db_->packaged()) return make_error(ErrorCode::Unsupported, "open a project to import grooms");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::Unsupported, "stop playing to import a groom");
    if (!(scale > 0.0f) || !std::isfinite(scale)) return make_error(ErrorCode::InvalidArgument, "the unit scale must be positive");
    while (!abc.empty() && (abc.back() == ' ' || abc.back() == '"')) abc.pop_back();
    while (!abc.empty() && (abc.front() == ' ' || abc.front() == '"')) abc.erase(0, 1);
    if (abc.empty()) return make_error(ErrorCode::InvalidArgument, "give the Alembic (.abc) file to import");
    fs::Path src(abc);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec)) {
        std::string rel = abc;
        if (rel.starts_with("assets/")) rel.erase(0, 7);
        src = db_->assets_dir() / fs::Path(rel);
    }
    if (!std::filesystem::is_regular_file(src, ec)) return make_error(ErrorCode::NotFound, "no Alembic file at " + abc);
    if (path.empty()) path = "hair/" + lower(src.stem().string());
    path = groom_asset_path(std::move(path));
    if (path.empty()) return make_error(ErrorCode::InvalidArgument, "give a file name inside the project's assets folder");
    auto bytes = fs::read_binary(src);
    if (!bytes) return std::move(bytes).error();
    groom::AlembicImport options;
    options.scale = scale;
    auto imported = groom::import_alembic_groom(*bytes, options, nullptr, src.stem().string());
    if (!imported) return std::move(imported).error();
    groom::GroomComponent c = *g;
    if (c.surface == groom::GroomSurface::Head) {
        // The file's roots sit on the character's head wherever the DCC scene put it; the
        // procedural head is a sphere at the entity's origin. Move the roots' fitted sphere
        // there and size the head to it, so the guides re-root on the scalp (ADR-1929).
        std::vector<math::Vec3> roots;
        for (const groom::Layer& l : imported->layers)
            for (const groom::Guide& gd : l.guides) roots.push_back(gd.root);
        const groom::Sphere fit = groom::fit_sphere(roots);
        for (groom::Layer& l : imported->layers)
            for (groom::Guide& gd : l.guides) {
                gd.root = gd.root - fit.centre;
                for (math::Vec3& p : gd.points) p = p - fit.centre;
            }
        if (fit.radius >= 0.05f && fit.radius <= 0.3f) c.head_radius = fit.radius;
    }
    const fs::Path file = db_->assets_dir() / fs::Path(path);
    std::filesystem::create_directories(file.parent_path(), ec);
    if (auto st = fs::write_text_atomic(file, json::stringify(groom::to_json(*imported))); !st) return st.error();
    (void)db_->refresh();
    c.asset = path;
    c.density_scale = 1.0f;
    c.width_scale = 1.0f;
    (void)set_hair(e, c, "Import Alembic Groom");
    hair_cache_.valid = false;
    return path;
}

Result<groom::Groom> Editor::read_hair_file(Entity e, std::string* path) {
    Scene& s = active_scene();
    const auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (!g) return make_error(ErrorCode::NotFound, "this object has no hair");
    if (g->asset.empty()) return make_error(ErrorCode::InvalidArgument, "save the hair as a groom file first (Groom file)");
    if (!db_ || db_->packaged()) return make_error(ErrorCode::Unsupported, "open a project to edit groom files");
    const assets::AssetRecord* rec = db_->find_path(g->asset);
    if (!rec) return make_error(ErrorCode::NotFound, "the groom file " + g->asset + " is not in the project");
    const fs::Path file = db_->source_path(*rec);
    auto text = fs::read_text(file);
    if (!text) return std::move(text).error();
    if (path) *path = file.string();
    return groom::parse_groom(*text);
}

Status Editor::edit_hair_file(Entity e, std::string label, const std::function<Status(groom::Groom&)>& edit,
                              const std::function<void(groom::GroomComponent&)>& component) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::Unsupported, "stop playing to edit the groom file");
    std::string path;
    auto parsed = read_hair_file(e, &path);
    if (!parsed) return std::move(parsed).error();
    auto old_text = fs::read_text(fs::Path(path));
    if (!old_text) return std::move(old_text).error();
    groom::Groom g = std::move(*parsed);
    GAMUT_TRY_STATUS(edit(g));
    std::string new_text = json::stringify(groom::to_json(g));
    if (auto check = groom::parse_groom(new_text); !check) return std::move(check).error(); // never write a file that cannot load
    GAMUT_TRY_STATUS(fs::write_text_atomic(fs::Path(path), new_text));
    (void)db_->refresh();
    Scene& s = active_scene();
    const Uuid id = s.uuid(e);
    auto before = capture(s, {id});
    if (component)
        if (auto* c = s.world().get<groom::GroomComponent>(e)) component(*c);
    SceneCommand cmd;
    cmd.label = std::move(label);
    cmd.before = std::move(before);
    cmd.after = capture(s, {id});
    auto texts = std::make_shared<const std::pair<std::string, std::string>>(std::move(*old_text), std::move(new_text));
    cmd.external = [this, path, texts](bool redo) -> Status {
        GAMUT_TRY_STATUS(fs::write_text_atomic(fs::Path(path), redo ? texts->second : texts->first));
        if (db_) (void)db_->refresh();
        hair_cache_.valid = false;
        hair_key_.synced = false;
        hair_key_.cached.reset();
        return {};
    };
    undo_.push(std::move(cmd));
    update_title();
    hair_cache_.valid = false;
    hair_key_.synced = false;
        hair_key_.cached.reset();
    return {};
}

Result<std::vector<Editor::HairRigLayerInfo>> Editor::hair_file_rig(Entity e) {
    auto g = read_hair_file(e);
    if (!g) return std::move(g).error();
    std::vector<HairRigLayerInfo> out;
    for (const groom::Layer& l : g->layers) {
        HairRigLayerInfo info;
        info.layer = l.name.empty() ? std::string(groom::region_name(l.region)) : l.name;
        info.joints = static_cast<std::uint32_t>(l.rig.joints.size());
        for (std::uint32_t j = 0; j < info.joints; ++j)
            if (l.rig.joints[j].parent == groom::kNoJoint) info.roots.push_back(j);
        for (const groom::RigClip& c : l.rig.clips) {
            HairRigClipInfo ci{c.name, c.duration, c.loop, {}};
            for (const groom::RigKey& k : c.keys) ci.keys.push_back(k.time);
            info.clips.push_back(std::move(ci));
        }
        out.push_back(std::move(info));
    }
    return out;
}

namespace {
Status check_layer(const groom::Groom& g, std::size_t layer) {
    if (layer >= g.layers.size())
        return make_error(ErrorCode::InvalidArgument, std::format("the groom file has no layer {} (it has {})", layer, g.layers.size()));
    return {};
}
} // namespace

Status Editor::add_hair_file_rig(Entity e, std::size_t layer, std::uint32_t chains, std::uint32_t joints_per_chain) {
    return edit_hair_file(
        e, "Add Hair Rig",
        [&](groom::Groom& g) -> Status {
            GAMUT_TRY_STATUS(check_layer(g, layer));
            groom::RigSpec spec;
            spec.chains = std::max(chains, 1u);
            spec.joints_per_chain = std::max(joints_per_chain, 2u);
            auto rig = groom::make_layer_rig(g.layers[layer], spec);
            if (!rig) return std::move(rig).error();
            g.layers[layer].rig = std::move(*rig);
            return {};
        },
        [](groom::GroomComponent& c) { c.rig = groom::HairRigSource::File; });
}

Status Editor::key_hair_joint(Entity e, std::size_t layer, std::string_view clip, float time, std::uint32_t joint, math::Quat rotation) {
    const std::string name(clip);
    return edit_hair_file(
        e, std::format("Key Hair Joint {} at {:.2f} s", joint, time),
        [&](groom::Groom& g) -> Status {
            GAMUT_TRY_STATUS(check_layer(g, layer));
            return groom::set_rig_key(g.layers[layer].rig, name, time, joint, rotation);
        },
        [name](groom::GroomComponent& c) {
            c.rig = groom::HairRigSource::File;
            c.rig_clip = name;
        });
}

Status Editor::delete_hair_key(Entity e, std::size_t layer, std::string_view clip, float time) {
    const std::string name(clip);
    return edit_hair_file(e, std::format("Delete Hair Key at {:.2f} s", time), [&](groom::Groom& g) -> Status {
        GAMUT_TRY_STATUS(check_layer(g, layer));
        if (!groom::remove_rig_key(g.layers[layer].rig, name, time))
            return make_error(ErrorCode::NotFound, std::format("clip '{}' has no key at {:.2f} s", name, time));
        return {};
    });
}

Result<std::vector<math::Quat>> Editor::hair_rig_pose(Entity e, std::size_t layer, std::string_view clip, float time) {
    auto g = read_hair_file(e);
    if (!g) return std::move(g).error();
    GAMUT_TRY_STATUS(check_layer(*g, layer));
    const groom::LayerRig& rig = g->layers[layer].rig;
    std::vector<math::Quat> pose(rig.joints.size(), math::Quat{});
    if (const groom::RigClip* c = groom::find_rig_clip(rig, clip)) (void)groom::sample_rig_clip(*c, time, rig.joints.size(), pose);
    return pose;
}

// ADR-1933: key the file's hair joints. Pick a layer, clip, time and joint, set its rotation and
// "Set key"; the keys of the clip are buttons that jump to their time.
void Editor::draw_hair_keying(Entity e, groom::GroomComponent& c) {
    if (c.asset.empty() || !db_) return;
    HairKeying& k = hair_key_;
    // The file is read again only when it changes (it can hold many megabytes of guides).
    const assets::AssetRecord* rec = db_->find_path(c.asset);
    std::error_code ec;
    const auto stamp = rec ? std::filesystem::last_write_time(db_->source_path(*rec), ec) : std::filesystem::file_time_type{};
    if (k.cached_asset != c.asset || k.cached_stamp != stamp || !k.cached) {
        k.cached = hair_file_rig(e);
        k.cached_asset = c.asset;
        k.cached_stamp = stamp;
    }
    const auto& rigs = *k.cached;
    if (!rigs) {
        ImGui::TextColored(tk::kWarning, "%s", rigs.error().message.c_str());
        return;
    }
    if (rigs->empty()) return;
    k.layer = std::clamp(k.layer, 0, static_cast<int>(rigs->size()) - 1);
    if (rigs->size() > 1) {
        std::string items;
        for (const HairRigLayerInfo& l : *rigs) items += l.layer + '\0';
        if (ImGui::Combo(kit::prop("Layer"), &k.layer, items.c_str())) k.synced = false;
    }
    const HairRigLayerInfo& info = (*rigs)[static_cast<std::size_t>(k.layer)];
    const auto layer = static_cast<std::size_t>(k.layer);
    if (info.joints == 0) {
        ImGui::TextDisabled("This layer of the groom file has no rig yet.");
        static int chains = 12, joints = 6;
        ImGui::SliderInt(kit::prop("Chains"), &chains, 1, 64);
        ImGui::SliderInt(kit::prop("Joints per chain"), &joints, 2, 16);
        if (ImGui::SmallButton("Add rig to the groom file")) {
            if (auto st = add_hair_file_rig(e, layer, static_cast<std::uint32_t>(chains), static_cast<std::uint32_t>(joints)); !st)
                notify("Could not add the rig: " + st.error().message, true);
        }
        kit::tooltip("Joint chains through clusters of guides, saved in the groom file so you can key them");
        return;
    }
    ImGui::TextDisabled("%u joints in %zu chains", info.joints, info.roots.size());
    char clip[64]{};
    k.clip.copy(clip, sizeof(clip) - 1);
    if (ImGui::InputText(kit::prop("Key clip"), clip, sizeof(clip))) {
        k.clip = clip;
        k.synced = false;
    }
    kit::tooltip("The clip to key; a new name makes a new looping clip");
    const HairRigClipInfo* ci = nullptr;
    for (const HairRigClipInfo& x : info.clips)
        if (x.name == k.clip) ci = &x;
    const float end = ci ? ci->duration : 1.0f;
    if (ImGui::SliderFloat(kit::prop("Time"), &k.time, 0.0f, std::max(end, 0.1f), "%.2f s")) k.synced = false;
    if (ci && !ci->keys.empty()) {
        ImGui::TextDisabled("Keys:");
        for (std::size_t i = 0; i < ci->keys.size(); ++i) {
            ImGui::SameLine();
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::SmallButton(std::format("{:.2f}", ci->keys[i]).c_str())) {
                k.time = ci->keys[i];
                k.synced = false;
            }
            ImGui::PopID();
        }
    }
    if (ImGui::SliderInt(kit::prop("Joint"), &k.joint, 0, static_cast<int>(info.joints) - 1)) k.synced = false;
    k.joint = std::clamp(k.joint, 0, static_cast<int>(info.joints) - 1);
    const bool is_root = std::find(info.roots.begin(), info.roots.end(), static_cast<std::uint32_t>(k.joint)) != info.roots.end();
    kit::tooltip(is_root ? "A chain root: it swings the whole chain" : "Rotations are relative to the joint's bind pose and add down the chain");
    if (!k.synced) {
        if (auto pose = hair_rig_pose(e, layer, k.clip, k.time); pose && static_cast<std::size_t>(k.joint) < pose->size()) {
            const math::Vec3 r = math::to_euler((*pose)[static_cast<std::size_t>(k.joint)]);
            k.euler = r * (180.0f / 3.14159265f);
        }
        k.synced = true;
    }
    ImGui::DragFloat3(kit::prop("Rotation"), &k.euler.x, 0.5f, -180.0f, 180.0f, "%.1f deg");
    kit::tooltip("Pitch, yaw and roll from the bind pose, in degrees");
    if (ImGui::SmallButton("Set key")) {
        const math::Vec3 r = k.euler * (3.14159265f / 180.0f);
        if (auto st = key_hair_joint(e, layer, k.clip, k.time, static_cast<std::uint32_t>(k.joint), math::Quat::euler(r.x, r.y, r.z)); !st)
            notify("Could not key the hair: " + st.error().message, true);
        else if (auto* now = active_scene().world().get<groom::GroomComponent>(e))
            c = *now;
    }
    bool keyed = false;
    if (ci)
        for (const float t : ci->keys) keyed |= std::abs(t - k.time) <= groom::kRigKeyEpsilon;
    if (keyed) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Delete key"))
            if (auto st = delete_hair_key(e, layer, k.clip, k.time); !st) notify("Could not delete the key: " + st.error().message, true);
    }
}

const Editor::HairReport& Editor::hair_report(Entity e) {
    static const HairReport kEmpty;
    Scene& s = active_scene();
    const auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (!g) return kEmpty;
    const Uuid id = s.uuid(e);
    if (hair_cache_.valid && hair_cache_.id == id && hair_cache_.key == *g) return hair_cache_.report;
    HairReport r;
    const auto t0 = std::chrono::steady_clock::now();
    // ADR-1930: hair drawing a .vgroom reports the file bound to the head, as the viewport draws it.
    std::string asset_error;
    const groom::Groom built = [&]() -> groom::Groom {
        if (g->asset.empty()) return groom::build_component_groom(*g);
        const assets::AssetRecord* rec = db_ ? db_->find_path(g->asset) : nullptr;
        if (!rec) {
            asset_error = std::format("The groom file {} is not in the project, so nothing is drawn.", g->asset);
            return {};
        }
        auto text = fs::read_text(db_->source_path(*rec));
        auto parsed = text ? groom::parse_groom(*text) : Result<groom::Groom>(text.error());
        auto bound = parsed ? groom::bind_authored_groom(*g, *parsed) : Result<groom::Groom>(parsed.error());
        if (!bound) {
            asset_error = std::format("The groom file {} cannot be drawn: {}", g->asset, bound.error().message);
            return {};
        }
        return std::move(*bound);
    }();
    r.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    r.total = groom::stats(built);
    for (const groom::Layer& l : built.layers) {
        HairRegionRow row;
        row.region = std::string(groom::region_name(l.region));
        row.guides = static_cast<std::uint32_t>(l.guides.size());
        row.strands = static_cast<std::uint32_t>(l.strands.size());
        row.points = row.strands * (l.style.segments + 1);
        for (const groom::Guide& gd : l.guides) r.bytes += sizeof(groom::Guide) + gd.points.size() * sizeof(math::Vec3) * 3; // rest + sim
        r.bytes += l.strands.size() * (sizeof(groom::Strand) + sizeof(math::Vec3));
        r.bytes += static_cast<std::size_t>(row.points) * sizeof(math::Vec4);
        r.regions.push_back(std::move(row));
    }
    const auto regions = groom::parse_regions(g->regions);
    if (!g->enabled) r.warnings.emplace_back("Hair is turned off: it is not drawn or simulated.");
    if (!asset_error.empty())
        r.warnings.push_back(asset_error);
    else if (!g->asset.empty() && g->surface == groom::GroomSurface::Mesh)
        r.warnings.emplace_back("The cost is for the file on the procedural head; on the mesh the count follows the mesh.");
    else if (g->asset.empty() && regions.empty()) // with a file, regions are unused
        r.warnings.emplace_back("No regions are ticked, so nothing grows.");
    else if (g->asset.empty() && built.layers.size() < regions.size())
        r.warnings.emplace_back("Some regions grew no strands: raise Density or Head size.");
    if (r.total.strands > 80000)
        r.warnings.push_back(std::format("{} strands is heavy for laptops and phones: Low and Medium quality draw fewer, but "
                                         "lower Density if this is a crowd character.",
                                         r.total.strands));
    const std::string n = lower(entity_name(s, e));
    if (n.find("head") == std::string::npos)
        r.warnings.emplace_back("This object is not a head joint. Hair grows on a built-in head shape centred on it; put it on the "
                                "character's head so it follows the head.");
    hair_cache_ = {id, *g, std::move(r), true};
    return hair_cache_.report;
}

void Editor::draw_hair_panel() {
    if (!show_hair_) return;
    ImGui::SetNextWindowSize(ImVec2(400, 640), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Hair), &show_hair_)) {
        ImGui::End();
        return;
    }
    Scene& s = active_scene();
    auto& w = s.world();
    const Entity sel = selected();
    if (sel.is_null() || !w.alive(sel)) {
        (void)kit::empty_state(kit::Icon::Search, "Select a character",
                               "Pick a character or object in the scene, then give it scalp hair, brows, lashes, a beard or fur.");
        ImGui::End();
        return;
    }
    const Entity e = hair_target(sel);
    auto* g = w.get<groom::GroomComponent>(e);
    ImGui::PushTextWrapPos(0);
    if (!g) {
        ImGui::TextColored(tk::kTextMuted, "%s has no hair yet.", entity_name(s, sel).c_str());
        if (e != sel) ImGui::TextColored(tk::kInfo, "It goes on \"%s\" so it follows the head.", entity_name(s, e).c_str());
        ImGui::PopTextWrapPos();
        kit::section_label("Start from");
        for (int i = 0; i < static_cast<int>(HairLook::Count); ++i) {
            if (i % 3 != 0) ImGui::SameLine();
            if (ImGui::Button(hair_look_name(static_cast<HairLook>(i)), ImVec2(118, 0))) {
                const Entity t = add_hair(sel, static_cast<HairLook>(i));
                if (!t.is_null() && t != sel) select(t);
            }
        }
        ImGui::End();
        return;
    }
    ImGui::PopTextWrapPos();
    if (e != sel) {
        ImGui::TextColored(tk::kInfo, "Hair on \"%s\"", entity_name(s, e).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Select")) select(e);
    }
    // ADR-2314: the hair on its own, turnable, without leaving the panel.
    if (ImGui::CollapsingHeader("Preview", ImGuiTreeNodeFlags_DefaultOpen))
        draw_hair_preview(e);
    else
        hair_preview_entity_ = {};
    groom::GroomComponent c = *g;
    // Sliders write live and record one undo step per drag.
    const auto track = [&](bool changed, const char* label) {
        if (ImGui::IsItemActivated() && hair_drag_before_.empty()) hair_drag_before_ = capture(s, {s.uuid(e)});
        if (changed) *g = c;
        if (ImGui::IsItemDeactivatedAfterEdit() && !hair_drag_before_.empty()) {
            record_edit(label, std::move(hair_drag_before_));
            hair_drag_before_.clear();
        } else if (ImGui::IsItemDeactivated()) {
            hair_drag_before_.clear();
        }
    };

    bool on = c.enabled;
    if (kit::toggle(hair_label("enabled"), &on)) {
        c.enabled = on;
        (void)set_hair(e, c, on ? "Hair On" : "Hair Off");
    }

    kit::section_label("Look");
    for (int i = 0; i < static_cast<int>(HairLook::Count); ++i) {
        if (i % 4 != 0) ImGui::SameLine();
        if (ImGui::SmallButton(hair_look_name(static_cast<HairLook>(i)))) {
            apply_hair_look(c, static_cast<HairLook>(i));
            (void)set_hair(e, c, std::format("Hair Look: {}", hair_look_name(static_cast<HairLook>(i))));
        }
    }

    // ADR-1930: save the grown hair as a .vgroom asset, or go back to growing it.
    kit::section_label("Groom file");
    ImGui::PushTextWrapPos(0);
    if (!c.asset.empty()) {
        ImGui::TextColored(tk::kInfo, "Draws %s", c.asset.c_str());
        ImGui::TextDisabled("Its guides are fitted to this head. Saving the file again updates the hair live.");
        if (ImGui::SmallButton("Grow from regions instead")) {
            c.asset.clear();
            (void)set_hair(e, c, "Hair: Grow From Regions");
        }
        // ADR-2313: sculpt the file's guides in the viewport.
        (void)kit::toggle("Brush in viewport", &hair_brush_tool_);
        if (hair_brush_tool_) {
            static constexpr groom::BrushOp kOps[] = {groom::BrushOp::Comb,   groom::BrushOp::Cut,   groom::BrushOp::Length,
                                                      groom::BrushOp::Lift,   groom::BrushOp::Smooth, groom::BrushOp::Puff,
                                                      groom::BrushOp::Clump,  groom::BrushOp::Curl,  groom::BrushOp::Straighten,
                                                      groom::BrushOp::Frizz,  groom::BrushOp::Relax};
            const std::string current(groom::brush_name(hair_brush_.op));
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##hair_brush_op", current.c_str())) {
                for (const groom::BrushOp op : kOps) {
                    const std::string name(groom::brush_name(op));
                    if (ImGui::Selectable(name.c_str(), op == hair_brush_.op)) hair_brush_.op = op;
                }
                ImGui::EndCombo();
            }
            float radius_cm = hair_brush_.radius * 100.0f;
            if (ImGui::SliderFloat("Radius (cm)", &radius_cm, 0.2f, 50.0f, "%.1f", ImGuiSliderFlags_Logarithmic)) hair_brush_.radius = radius_cm / 100.0f;
            ImGui::SliderFloat("Strength", &hair_brush_.strength, 0.0f, 1.0f, "%.2f");
            if (hair_brush_.op == groom::BrushOp::Cut || hair_brush_.op == groom::BrushOp::Curl) {
                float value_cm = hair_brush_.value * 100.0f;
                if (ImGui::SliderFloat(hair_brush_.op == groom::BrushOp::Cut ? "Keep (cm)" : "Curl radius (cm)", &value_cm, 0.1f, 60.0f, "%.1f",
                                       ImGuiSliderFlags_Logarithmic))
                    hair_brush_.value = value_cm / 100.0f;
            }
            ImGui::Checkbox("Mirror left-right", &hair_brush_.mirror_x);
            ImGui::SameLine();
            ImGui::Checkbox("Reach tips", &hair_brush_.affect_tips);
            ImGui::TextDisabled("Drag over the hair; [ and ] resize, Shift grows with Length. Each stroke is one undo step.");
        }
    } else {
        ImGui::TextDisabled("Save the grown hair as a groom file to reuse it on other characters and edit it outside Studio.");
        if (hair_save_path_.empty()) hair_save_path_ = "hair/" + lower(entity_name(s, e)) + ".vgroom";
        char buf[160]{};
        hair_save_path_.copy(buf, sizeof(buf) - 1);
        ImGui::SetNextItemWidth(-90);
        if (ImGui::InputText("##hair_save", buf, sizeof(buf))) hair_save_path_ = buf;
        ImGui::SameLine();
        if (ImGui::SmallButton("Save groom")) {
            if (auto saved = save_hair_groom(e, hair_save_path_))
                notify("Saved hair to " + *saved);
            else
                notify("Could not save the hair: " + saved.error().message, true);
            hair_save_path_.clear();
        }
        if (c.surface == groom::GroomSurface::Mesh) kit::tooltip("Saves the hair the viewport grew on the mesh, in the mesh's space");
        // ADR-1936: bring in a groom from Maya XGen, Houdini, Ornatrix or Yeti.
        ImGui::TextDisabled("Or import an Alembic groom (.abc) exported from your groom tool.");
        char abc[260]{};
        hair_abc_path_.copy(abc, sizeof(abc) - 1);
        ImGui::SetNextItemWidth(-90);
        if (ImGui::InputTextWithHint("##hair_abc", "path to .abc", abc, sizeof(abc))) hair_abc_path_ = abc;
        ImGui::SameLine();
        if (ImGui::SmallButton("Import")) {
            if (auto done = import_hair_alembic(e, hair_abc_path_, {}, hair_abc_metres_ ? 1.0f : 0.01f))
                notify("Imported the groom to " + *done);
            else
                notify("Could not import the groom: " + done.error().message, true);
        }
        kit::tooltip("Converts the file's curves to a groom file in assets/hair; its guides keep their shapes");
        ImGui::Checkbox("File is in metres", &hair_abc_metres_);
        kit::tooltip("Maya, Houdini and Unreal grooms are usually in centimetres");
    }
    ImGui::PopTextWrapPos();
    if (auto* now = w.get<groom::GroomComponent>(e)) c = *now;

    kit::section_label("Regions");
    for (std::size_t i = 0; i < kRegions.size(); ++i) {
        if (i % 3 != 0) ImGui::SameLine(static_cast<float>(i % 3) * 120.0f);
        bool has = has_region(c, kRegions[i]);
        if (ImGui::Checkbox(kRegionLabels[i], &has)) {
            c.regions = with_region(c, kRegions[i], has);
            (void)set_hair(e, c, std::format("{} {}", has ? "Grow" : "Remove", kRegionLabels[i]));
        }
    }

    kit::section_label("Colour");
    for (std::size_t i = 0; i < std::size(kColors); ++i) {
        if (i % 8 != 0) ImGui::SameLine();
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::ColorButton(kColors[i].name, display(kColors[i].tip), ImGuiColorEditFlags_NoTooltip, ImVec2(28, 28))) {
            c.root_color = kColors[i].root;
            c.tip_color = kColors[i].tip;
            (void)set_hair(e, c, std::format("Hair Colour: {}", kColors[i].name));
        }
        kit::tooltip(kColors[i].name);
        ImGui::PopID();
    }
    kit::begin_props();
    const bool preset = c.root_color.a <= 0 && c.tip_color.a <= 0;
    float root[3] = {c.root_color.r, c.root_color.g, c.root_color.b};
    float tip[3] = {c.tip_color.r, c.tip_color.g, c.tip_color.b};
    const ImGuiColorEditFlags cf = ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoInputs;
    bool ch = ImGui::ColorEdit3(kit::prop(hair_label("root_color")), root, cf);
    if (ch) c.root_color = {root[0], root[1], root[2], 1};
    hair_tooltip("root_color");
    track(ch, "Hair Root Colour");
    ch = ImGui::ColorEdit3(kit::prop(hair_label("tip_color")), tip, cf);
    if (ch) c.tip_color = {tip[0], tip[1], tip[2], 1};
    hair_tooltip("tip_color");
    track(ch, "Hair Tip Colour");
    kit::end_props();
    if (preset)
        ImGui::TextDisabled("Each region uses its natural colour; pick a swatch to dye it all.");
    else if (ImGui::SmallButton("Use natural colours")) {
        c.root_color.a = 0;
        c.tip_color.a = 0;
        (void)set_hair(e, c, "Hair Colour: Natural");
    }

    kit::section_label("Shape");
    kit::begin_props();
    track(hair_slider("length_scale", c.length_scale, "%.2fx", 1.0f, ImGuiSliderFlags_Logarithmic), "Hair Length");
    track(hair_slider("density_scale", c.density_scale, "%.2fx", 1.0f, ImGuiSliderFlags_Logarithmic), "Hair Density");
    track(hair_slider("width_scale", c.width_scale, "%.2fx", 1.0f, ImGuiSliderFlags_Logarithmic), "Hair Thickness");
    track(hair_slider("curl", c.curl, c.curl > 0 ? "%.1f mm" : "straight"), "Hair Curl");
    int surface = c.surface == groom::GroomSurface::Mesh ? 1 : 0;
    ch = ImGui::Combo(kit::prop(hair_label("surface")), &surface, "Procedural head\0Character mesh\0");
    if (ch) {
        c.surface = surface == 1 ? groom::GroomSurface::Mesh : groom::GroomSurface::Head;
        (void)set_hair(e, c, "Hair Surface");
    }
    hair_tooltip("surface");
    if (c.surface == groom::GroomSurface::Mesh) {
        char joint[64]{};
        c.bind_joint.copy(joint, sizeof(joint) - 1);
        ch = ImGui::InputText(kit::prop(hair_label("bind_joint")), joint, sizeof(joint), ImGuiInputTextFlags_EnterReturnsTrue);
        if (ch) {
            c.bind_joint = joint;
            (void)set_hair(e, c, "Hair Bind Joint");
        }
        hair_tooltip("bind_joint");
        track(hair_slider("bind_weight", c.bind_weight, "%.2f"), "Hair Bind Weight");
        if (experience_ == Experience::Expert) track(hair_drag3("face_forward", c.face_forward, 0.01f, -1.0f, 1.0f), "Hair Face Forward");
    } else {
        track(hair_slider("head_radius", c.head_radius, "%.1f cm radius", 100.0f, ImGuiSliderFlags_Logarithmic), "Hair Head Size");
    }
    int seed = static_cast<int>(c.seed);
    ch = ImGui::InputInt(kit::prop(hair_label("seed")), &seed);
    if (ch) c.seed = static_cast<std::uint32_t>(std::max(seed, 0));
    hair_tooltip("seed");
    track(ch, "Hair Variation");
    kit::end_props();

    kit::section_label("Motion");
    bool sim = c.simulate;
    if (kit::toggle("Moves with the head and wind", &sim)) {
        c.simulate = sim;
        (void)set_hair(e, c, sim ? "Hair Simulation On" : "Hair Simulation Off");
    }
    kit::begin_props();
    ImGui::BeginDisabled(!c.simulate);
    track(hair_slider("stiffness", c.stiffness, "%.2f"), "Hair Stiffness");
    track(hair_slider("gravity", c.gravity, "%.2fx"), "Hair Gravity");
    track(hair_drag3("wind", c.wind, 0.02f, -20.0f, 20.0f), "Hair Wind");
    track(hair_slider("scene_wind", c.scene_wind, "%.2fx"), "Hair Scene Wind");
    track(hair_slider("wind_eddy", c.wind_eddy, "%.2f"), "Hair Wind Eddies");
    track(hair_slider("volume", c.volume, "%.2f"), "Hair Volume");
    if (experience_ != Experience::Guided) {
        track(hair_slider("sim_pixels", c.sim_pixels, "%.0f px"), "Hair Still Below");
        int solver = c.solver == groom::Solver::Rods ? 1 : 0;
        if (ImGui::Combo(kit::prop(hair_label("solver")), &solver, "Guides (fast)\0Cosserat rods (close-ups)\0")) {
            c.solver = solver == 1 ? groom::Solver::Rods : groom::Solver::Guides;
            (void)set_hair(e, c, "Hair Solver");
        }
        hair_tooltip("solver");
    }
    ImGui::EndDisabled();
    kit::end_props();

    // Art-directed animation (ADR-1918): a hair rig poses the hair and the simulation plays on top.
    kit::section_label("Animation");
    kit::begin_props();
    ImGui::BeginDisabled(!c.simulate);
    int rig = static_cast<int>(c.rig);
    if (ImGui::Combo(kit::prop(hair_label("rig")), &rig, "None\0Automatic chains\0Character skeleton\0From the groom file\0")) {
        c.rig = static_cast<groom::HairRigSource>(std::clamp(rig, 0, 3));
        (void)set_hair(e, c, "Hair Rig");
    }
    hair_tooltip("rig");
    if (c.rig == groom::HairRigSource::Skeleton) {
        if (c.surface != groom::GroomSurface::Mesh) ImGui::TextColored(tk::kWarning, "Needs the hair to grow on the character mesh");
        char bones[64]{};
        c.rig_bones.copy(bones, sizeof(bones) - 1);
        if (ImGui::InputText(kit::prop(hair_label("rig_bones")), bones, sizeof(bones), ImGuiInputTextFlags_EnterReturnsTrue)) {
            c.rig_bones = bones;
            (void)set_hair(e, c, "Hair Rig Joints");
        }
        hair_tooltip("rig_bones");
    } else if (c.rig == groom::HairRigSource::File) { // ADR-1931
        if (c.asset.empty()) ImGui::TextColored(tk::kWarning, "Needs a groom file (Groom file, above) with a rig");
        char clip[64]{};
        c.rig_clip.copy(clip, sizeof(clip) - 1);
        if (ImGui::InputText(kit::prop(hair_label("rig_clip")), clip, sizeof(clip), ImGuiInputTextFlags_EnterReturnsTrue)) {
            c.rig_clip = clip;
            (void)set_hair(e, c, "Hair Rig Clip");
        }
        hair_tooltip("rig_clip");
        draw_hair_keying(e, c);
    } else if (c.rig == groom::HairRigSource::Auto) {
        if (experience_ != Experience::Guided) {
            track(hair_slider_int("rig_chains", c.rig_chains), "Hair Rig Chains");
            track(hair_slider_int("rig_joints", c.rig_joints), "Hair Rig Joints");
        }
        track(hair_slider("rig_sway", c.rig_sway, "%.2f rad"), "Hair Sway");
        track(hair_slider("rig_sway_rate", c.rig_sway_rate, "%.2f /s"), "Hair Sway Rate");
        track(hair_drag3("rig_bend", c.rig_bend, 0.01f, -3.0f, 3.0f), "Hair Bend");
    }
    if (c.rig != groom::HairRigSource::None) {
        track(hair_slider("animation_root", c.animation_root, "%.2f"), "Hair Animation Roots");
        track(hair_slider("animation_tip", c.animation_tip, "%.2f"), "Hair Animation Tips");
    }
    ImGui::EndDisabled();
    kit::end_props();

    // A groom file with a baked guide animation (an animated Alembic groom, ADR-2312).
    if (!c.asset.empty()) {
        kit::section_label("Guide cache");
        bool play = c.play_cache;
        if (kit::toggle(hair_label("play_cache"), &play)) {
            c.play_cache = play;
            (void)set_hair(e, c, play ? "Hair Guide Cache On" : "Hair Guide Cache Off");
        }
        hair_tooltip("play_cache");
        kit::begin_props();
        ImGui::BeginDisabled(!c.play_cache);
        track(hair_slider("cache_speed", c.cache_speed, "%.2fx"), "Hair Cache Speed");
        track(hair_slider("cache_pin", c.cache_pin, "%.2f"), "Hair Cache Pin");
        ImGui::EndDisabled();
        kit::end_props();
    }

    if (experience_ != Experience::Guided) {
        kit::section_label("Shading");
        kit::begin_props();
        track(hair_slider("roughness", c.roughness, "%.2f"), "Hair Roughness");
        track(hair_slider("shift", c.shift, "%.3f"), "Hair Highlight Shift");
        track(hair_slider("scatter", c.scatter, "%.2f"), "Hair Scatter");
        track(hair_slider("quality", c.quality, "%.2fx", 1.0f, ImGuiSliderFlags_Logarithmic), "Hair Detail Distance");
        kit::end_props();
    }

    // Cost, from the grown groom; not rebuilt while a slider is held.
    if (hair_drag_before_.empty() || hair_cache_.valid) {
        const HairReport& r = hair_drag_before_.empty() ? hair_report(e) : hair_cache_.report;
        kit::section_label("Cost");
        if (ImGui::BeginTable("##hair_cost", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Region");
            ImGui::TableSetupColumn("Guides");
            ImGui::TableSetupColumn("Strands");
            ImGui::TableSetupColumn("Points");
            ImGui::TableHeadersRow();
            for (const HairRegionRow& row : r.regions) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.region.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.guides);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.strands);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.points);
            }
            ImGui::EndTable();
        }
        ImGui::Text("%u strands, %u simulated guides, %s", r.total.strands, r.total.guides, bytes_text(r.bytes).c_str());
        if (experience_ == Experience::Expert) ImGui::TextDisabled("Grown in %.1f ms on this machine", r.build_ms);
        ImGui::PushTextWrapPos(0);
        for (const std::string& warn : r.warnings) ImGui::TextColored(tk::kWarning, "%s", warn.c_str());
        ImGui::PopTextWrapPos();
    }
    // Live LOD (ADR-1627): what the viewport drew last frame.
    kit::section_label("Detail now");
    ImGui::PushTextWrapPos(0);
    if (const auto lod = hair_lod(e))
        ImGui::TextUnformatted(hair_lod_text(*lod).c_str());
    else
        ImGui::TextDisabled("Not drawn yet: the readout appears once the viewport shows the hair");
    ImGui::PopTextWrapPos();
    kit::tooltip("Strands thin out and segments drop as the head gets smaller on screen; Detail distance and the "
                 "project's hair detail setting move the thresholds");
    ImGui::End();
}

std::optional<runtime::GroomLodReport> Editor::hair_lod(Entity e) {
    Scene& s = active_scene();
    if (!cache_ || !s.world().alive(e) || !s.world().get<groom::GroomComponent>(e)) return std::nullopt;
    return cache_->groom_lod(s.uuid(e));
}

std::string hair_lod_text(const runtime::GroomLodReport& r) {
    if (r.layers_drawn == 0) return std::format("Head {:.0f} px tall: out of view, nothing drawn", r.head_pixels);
    const char* sim = r.sim_tier == 0 ? "full simulation" : r.sim_tier == 1 ? "simulation at half substeps" : "rest pose (no simulation)";
    std::string out = std::format("Head {:.0f} px tall: {:.0f}% of strands, {} of {} segments, {}", r.head_pixels,
                                  std::clamp(r.strands, 0.0f, 1.0f) * 100.0f, r.segments, r.full_segments, sim);
    if (r.layers_drawn < r.layers) out += std::format(" ({} of {} layers in view)", r.layers_drawn, r.layers);
    if (r.clump_layers > 0) // ADR-1924
        out += r.clump_layers == r.layers_drawn ? std::string("; clump strands (one per clump)")
                                                : std::format("; {} {} as clump strands", r.clump_layers, r.clump_layers == 1 ? "layer" : "layers");
    return out;
}

} // namespace gamut::editor
