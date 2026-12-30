// SPDX-License-Identifier: Apache-2.0
// Material assets in the editor: creating .vmat files, assigning them to mesh renderers (undoable)
// and the Material Editor window, which edits one material file with live viewport feedback.
// Material files are project assets, not scene data: their edits are saved to disk directly and are
// not part of scene undo (like prefab files). The Material Editor keeps its own undo history of
// saved states instead (ADR-0514).
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "editor_client.hpp"

#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/graph/material_graph.hpp"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;

namespace {
constexpr const char* kAssetPayload = "GAMUT_ASSET"; // matches the asset browser's drag source

std::string clean_base(std::string_view name, std::string_view fallback) {
    std::string base(name);
    for (char& ch : base)
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_') ch = '_';
    return base.empty() ? std::string(fallback) : base;
}
} // namespace

Result<Uuid> Editor::create_material(std::string_view relative_path, const assets::MaterialAsset& material) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const std::string ext(assets::kMaterialExtension);
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = "materials/Material" + ext;
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("materials/Material_{}{}", i, ext);
    } else if (!rel.ends_with(ext)) {
        rel += ext;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(assets::save_material_file(db_->assets_dir() / *clean, material));
    if (auto text = fs::read_text(db_->assets_dir() / *clean); text) written_materials_[*clean] = fnv1a64(*text);
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "material was written but not registered: " + *clean);
    notify("Created material " + *clean);
    return rec->uuid;
}

Status Editor::save_material(const Uuid& asset, const assets::MaterialAsset& material) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec || rec->kind != assets::AssetKind::Material)
        return make_error(ErrorCode::NotFound, "material asset " + asset.to_string() + " not found");
    const fs::Path path = db_->source_path(*rec);
    GAMUT_TRY_STATUS(assets::save_material_file(path, material));
    if (auto text = fs::read_text(path); text) written_materials_[rec->path] = fnv1a64(*text);
    if (cache_) cache_->evict_materials();
    ++material_revision_; // the Material Editor preview re-renders (ADR-1060)
    if (thumbnails_) {
        // Material instances inherit from the saved one, and prefabs may wear it.
        thumbnails_->invalidate_kind(assets::AssetKind::Material);
        thumbnails_->invalidate_kind(assets::AssetKind::Prefab);
    }
    return {};
}

Result<Uuid> Editor::create_material_instance(const Uuid& parent, std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* p = db_->find(parent);
    if (!p || p->kind != assets::AssetKind::Material)
        return make_error(ErrorCode::NotFound, "material asset " + parent.to_string() + " not found");
    std::string rel(relative_path);
    if (rel.empty()) {
        const fs::Path src(p->path);
        const std::string dir = src.parent_path().empty() ? std::string() : src.parent_path().generic_string() + "/";
        const std::string stem = src.stem().string();
        rel = dir + stem + "_instance" + std::string(assets::kMaterialExtension);
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i)
            rel = std::format("{}{}_instance_{}{}", dir, stem, i, assets::kMaterialExtension);
    }
    assets::MaterialAsset m;
    m.parent = parent;
    m.overrides = 0; // inherits everything
    return create_material(rel, m);
}

Result<Uuid> Editor::create_surface_shader(std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const std::string ext(assets::kShaderExtension);
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = "shaders/Surface" + ext;
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("shaders/Surface_{}{}", i, ext);
    } else if (!rel.ends_with(ext)) {
        rel += ext;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    const std::string_view text = runtime::surface_shader_template();
    GAMUT_TRY_STATUS(fs::write_atomic(db_->assets_dir() / *clean,
                                       std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "shader was written but not registered: " + *clean);
    notify("Created surface shader " + *clean + " (edit it in any text editor; changes reload live)");
    return rec->uuid;
}

bool Editor::set_editing_material_shader(const Uuid& shader) {
    if (!db_ || material_editing_.is_nil()) return false;
    if (!shader.is_nil()) {
        const assets::AssetRecord* rec = db_->find(shader);
        if (!rec || rec->kind != assets::AssetKind::Shader) return false;
    }
    material_edit_.shader = shader;
    if (material_edit_.is_instance()) material_edit_.overrides |= assets::field_bit(assets::MaterialField::Shader);
    if (auto st = commit_material_edit(); !st) {
        notify("Material save failed: " + st.error().message, true);
        return false;
    }
    return true;
}

namespace {
constexpr std::size_t kMaterialUndoLimit = 128;
constexpr std::size_t kMaterialParkLimit = 16; // materials whose history is kept after switching (ADR-1634)
} // namespace

std::string material_step_label(const assets::MaterialAsset& before, const assets::MaterialAsset& after) {
    std::vector<std::string> changed;
    for (std::size_t i = 0; i < assets::kMaterialFieldCount; ++i) {
        const auto f = static_cast<assets::MaterialField>(i);
        assets::MaterialAsset one = before;
        one.copy_field(after, f);
        if (!(one == before)) changed.push_back(kit::humanize(assets::field_key(f)));
    }
    if (before.parent != after.parent) changed.emplace_back("Parent");
    else if (before.overrides != after.overrides && changed.empty()) changed.emplace_back("Overrides");
    if (changed.empty()) return "Material change";
    if (changed.size() > 3) return std::format("{} values", changed.size());
    std::string out;
    for (const auto& c : changed) out += (out.empty() ? "" : ", ") + c;
    return out;
}

void Editor::clear_material_history() noexcept {
    material_undo_.clear();
    material_redo_.clear();
    material_parked_.clear();
}

void Editor::park_material_history() {
    if (material_editing_.is_nil()) return;
    if (material_dirty_) (void)commit_material_edit();
    if (material_undo_.empty() && material_redo_.empty()) {
        material_parked_.erase(material_editing_);
        return;
    }
    ParkedMaterialHistory& p = material_parked_[material_editing_];
    p.saved = material_saved_;
    p.undo = std::move(material_undo_);
    p.redo = std::move(material_redo_);
    p.stamp = ++material_park_stamp_;
    material_undo_.clear();
    material_redo_.clear();
    while (material_parked_.size() > kMaterialParkLimit) {
        auto oldest = material_parked_.begin();
        for (auto it = material_parked_.begin(); it != material_parked_.end(); ++it)
            if (it->second.stamp < oldest->second.stamp) oldest = it;
        material_parked_.erase(oldest);
    }
}

void Editor::forget_parked_material(const std::string& path) {
    if (!db_) return;
    std::erase_if(material_parked_, [&](const auto& kv) {
        const auto* rec = db_->find(kv.first);
        return !rec || rec->path == path;
    });
}

Status Editor::commit_material_edit() {
    material_dirty_ = false;
    if (material_editing_.is_nil()) return make_error(ErrorCode::InvalidArgument, "no material open");
    if (material_edit_ == material_saved_) return {}; // e.g. a slider released where it started
    GAMUT_TRY_STATUS(save_material(material_editing_, material_edit_));
    material_undo_.push_back({material_saved_, material_step_label(material_saved_, material_edit_)});
    if (material_undo_.size() > kMaterialUndoLimit) material_undo_.erase(material_undo_.begin());
    material_redo_.clear();
    material_saved_ = material_edit_;
    return {};
}

bool Editor::edit_material(const std::function<void(assets::MaterialAsset&)>& edit) {
    if (!db_ || material_editing_.is_nil() || !edit) return false;
    if (material_dirty_) (void)commit_material_edit(); // a held slider's value is its own step
    const assets::MaterialAsset before = material_saved_;
    edit(material_edit_);
    if (material_edit_ == before) return false;
    if (auto st = commit_material_edit(); !st) {
        notify("Material save failed: " + st.error().message, true);
        return false;
    }
    return true;
}

bool Editor::material_undo() {
    if (!db_ || material_editing_.is_nil()) return false;
    if (material_dirty_) (void)commit_material_edit();
    if (material_undo_.empty()) return false;
    assets::MaterialAsset target = material_undo_.back().state;
    if (auto st = save_material(material_editing_, target); !st) {
        notify("Material undo failed: " + st.error().message, true);
        return false;
    }
    std::string label = std::move(material_undo_.back().label);
    material_undo_.pop_back();
    material_redo_.push_back({material_saved_, std::move(label)});
    // Instances show inherited values; re-resolve so they match the parent as it is now.
    if (target.is_instance())
        if (auto fresh = db_->resolve_material(material_editing_); fresh) target = *fresh;
    material_saved_ = target;
    material_edit_ = target;
    return true;
}

bool Editor::material_redo() {
    if (!db_ || material_editing_.is_nil() || material_redo_.empty()) return false;
    assets::MaterialAsset target = material_redo_.back().state;
    if (auto st = save_material(material_editing_, target); !st) {
        notify("Material redo failed: " + st.error().message, true);
        return false;
    }
    std::string label = std::move(material_redo_.back().label);
    material_redo_.pop_back();
    material_undo_.push_back({material_saved_, std::move(label)});
    if (target.is_instance())
        if (auto fresh = db_->resolve_material(material_editing_); fresh) target = *fresh;
    material_saved_ = target;
    material_edit_ = target;
    return true;
}

Editor::MaterialHistory Editor::material_history() const {
    MaterialHistory h;
    if (!db_ || material_editing_.is_nil()) return h;
    if (const auto* rec = db_->find(material_editing_)) h.material = fs::Path(rec->path).filename().string();
    for (const auto& st : material_undo_) h.steps.push_back(st.label);
    h.position = h.steps.size();
    for (auto it = material_redo_.rbegin(); it != material_redo_.rend(); ++it) h.steps.push_back(it->label);
    return h;
}

bool Editor::material_undo_to(std::ptrdiff_t index) {
    if (play_state_ != PlayState::Editing || !db_ || material_editing_.is_nil()) return false;
    if (material_dirty_) (void)commit_material_edit();
    const auto total = static_cast<std::ptrdiff_t>(material_undo_.size() + material_redo_.size());
    if (index < -1 || index >= total) return false;
    const auto target = static_cast<std::size_t>(index + 1);
    while (material_undo_.size() > target)
        if (!material_undo()) return false;
    while (material_undo_.size() < target)
        if (!material_redo()) return false;
    return true;
}

bool Editor::assign_material(Entity e, const Uuid& material) {
    Scene& s = active_scene();
    auto* mr = s.world().alive(e) ? s.world().get<MeshRendererComponent>(e) : nullptr;
    if (!mr) return false;
    if (!material.is_nil()) {
        const assets::AssetRecord* rec = db_ ? db_->find(material) : nullptr;
        if (!rec || rec->kind != assets::AssetKind::Material) return false;
    }
    if (mr->material_asset == material) return true;
    auto before = capture(s, {s.uuid(e)});
    s.world().get<MeshRendererComponent>(e)->material_asset = material;
    record_edit(material.is_nil() ? "Clear material" : "Assign material", std::move(before));
    return true;
}

void Editor::open_material_editor(const Uuid& asset) {
    if (!db_) return;
    // Instances are edited with their inherited values shown; a broken parent chain still opens
    // the file itself so it can be repaired.
    auto m = db_->resolve_material(asset);
    if (!m) {
        notify(m.error().message, true);
        m = db_->load_material(asset);
        if (!m) return;
    }
    if (material_editing_ != asset) {
        // Switching keeps the history of the material being left (ADR-1634) and gives back the
        // reopened one's, unless its file no longer holds the state the history ends at.
        park_material_history();
        material_undo_.clear();
        material_redo_.clear();
        if (const auto it = material_parked_.find(asset); it != material_parked_.end()) {
            if (it->second.saved == *m) {
                material_undo_ = std::move(it->second.undo);
                material_redo_ = std::move(it->second.redo);
            }
            material_parked_.erase(it);
        }
    }
    material_editing_ = asset;
    material_edit_ = *m;
    material_saved_ = *m;
    material_dirty_ = false;
    show_material_editor_ = true;
}

void Editor::draw_material_editor() {
    material_focused_ = false;
    if (!show_material_editor_) return;
    ImGui::SetNextWindowSize(ImVec2(430, 620), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Material Editor", &show_material_editor_)) {
        ImGui::End();
        return;
    }
    material_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const assets::AssetRecord* rec = db_ && !material_editing_.is_nil() ? db_->find(material_editing_) : nullptr;
    if (!rec || rec->kind != assets::AssetKind::Material) {
        ImGui::TextDisabled("Double-click a material in Assets, or use Assets > New Material.");
        ImGui::End();
        return;
    }
    // Material shortcuts (the scene's Ctrl+Z / Ctrl+Y are suppressed while this window has focus).
    if (material_focused_ && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive()) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)) (void)material_undo();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z))
            (void)material_redo();
    }
    ImGui::BeginDisabled(!material_can_undo());
    if (ImGui::SmallButton("Undo")) (void)material_undo();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Undo the last material change (Ctrl+Z while this window has focus)");
    ImGui::SameLine();
    ImGui::BeginDisabled(!material_can_redo());
    if (ImGui::SmallButton("Redo")) (void)material_redo();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Redo (Ctrl+Y)");
    ImGui::SameLine();
    ImGui::TextUnformatted(rec->path.c_str());
    assets::MaterialAsset& m = material_edit_;
    bool changed = false;
    using F = assets::MaterialField;
    // Instances: editing a field overrides it; the "x" next to an overridden field goes back to
    // the parent's value. Standalone materials own every field.
    const bool instance = m.is_instance();
    auto mark = [&](bool ch, F f) {
        if (!ch) return false;
        m.overrides |= assets::field_bit(f);
        changed = true;
        return true;
    };
    auto inherit_button = [&](F f) {
        if (!instance) return;
        ImGui::SameLine();
        ImGui::PushID(static_cast<int>(f) + 1000);
        if (m.overrides_field(f)) {
            if (ImGui::SmallButton("x")) {
                if (auto parent = db_->resolve_material(m.parent); parent) m.copy_field(*parent, f);
                m.overrides &= ~assets::field_bit(f);
                changed = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Overridden here; click to use the parent's value");
        } else {
            ImGui::TextDisabled("inherited");
        }
        ImGui::PopID();
    };
    if (instance) {
        const assets::AssetRecord* p = db_->find(m.parent);
        ImGui::TextDisabled("Instance of %s", p ? p->path.c_str() : ("(missing) " + m.parent.to_string()).c_str());
        if (p) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit Parent")) {
                const Uuid parent_id = m.parent;
                open_material_editor(parent_id);
                ImGui::End();
                return;
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Detach")) {
            m.parent = {}; // keeps the current (resolved) values as its own
            m.overrides = assets::kAllMaterialFields;
            changed = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Make this a standalone material with the values shown");
    }
    draw_material_preview(); // ADR-1060
    ImGui::Separator();
    // Instances need room for the inherited/override marker after each field.
    ImGui::PushItemWidth(instance ? ImGui::GetContentRegionAvail().x * 0.48f : ImGui::GetContentRegionAvail().x * 0.62f);

    auto color = [&](const char* label, math::Color& c, bool alpha) {
        float v[4] = {c.r, c.g, c.b, c.a};
        const bool ch = alpha ? ImGui::ColorEdit4(label, v, ImGuiColorEditFlags_Float)
                              : ImGui::ColorEdit3(label, v, ImGuiColorEditFlags_Float);
        if (ch) c = {v[0], v[1], v[2], alpha ? v[3] : 1.0f};
        return ch;
    };
    constexpr F kSlotFields[4] = {F::BaseColorTexture, F::MetallicRoughnessTexture, F::NormalTexture, F::EmissiveTexture};
    auto texture_slot = [&](int slot) {
        const F field = kSlotFields[slot];
        Uuid& ref = *m.textures()[static_cast<std::size_t>(slot)];
        ImGui::PushID(slot);
        const assets::AssetRecord* t = ref.is_nil() ? nullptr : db_->find(ref);
        const std::string label = ref.is_nil() ? "(none)" : t ? t->path : "(missing) " + ref.to_string();
        ImGui::Text("%s:", assets::kMaterialTextureSlotNames[slot]);
        ImGui::SameLine();
        ImGui::Button(label.c_str(), ImVec2(instance ? -150.0f : -60.0f, 0.0f));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drop a texture from Assets here");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* r = db_->find(id); r && r->kind == assets::AssetKind::Texture) {
                    ref = id;
                    mark(true, field);
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear") && !ref.is_nil()) {
            ref = {};
            mark(true, field);
        }
        inherit_button(field);
        // Data textures must be imported as linear; sRGB decoding would skew normals and roughness.
        if (t && slot != 0 && slot != 3 && t->settings["srgb"].as_bool(true))
            ImGui::TextColored(ui::tokens::kWarning, "  imported as sRGB; set srgb = false in its .meta");
        ImGui::PopID();
    };

    if (ImGui::CollapsingHeader("Surface", ImGuiTreeNodeFlags_DefaultOpen)) {
        mark(color("Base Color", m.base_color, true), F::BaseColor);
        inherit_button(F::BaseColor);
        texture_slot(0);
        mark(ImGui::SliderFloat("Metallic", &m.metallic, 0.0f, 1.0f), F::Metallic);
        inherit_button(F::Metallic);
        mark(ImGui::SliderFloat("Roughness", &m.roughness, 0.0f, 1.0f), F::Roughness);
        inherit_button(F::Roughness);
        mark(ImGui::SliderFloat("Occlusion", &m.occlusion_strength, 0.0f, 1.0f), F::OcclusionStrength);
        ImGui::SetItemTooltip("Ambient occlusion from the red channel of the metallic-roughness (ORM) texture");
        inherit_button(F::OcclusionStrength);
        texture_slot(1);
        texture_slot(2);
        mark(ImGui::DragFloat("Normal Scale", &m.normal_scale, 0.01f, 0.0f, 4.0f), F::NormalScale);
        inherit_button(F::NormalScale);
        mark(ImGui::SliderFloat("Clear Coat", &m.clearcoat, 0.0f, 1.0f), F::Clearcoat);
        ImGui::SetItemTooltip("A glossy transparent layer over the surface: lacquer, car paint, glazed ceramic, varnish");
        inherit_button(F::Clearcoat);
        if (m.clearcoat > 0.0f) {
            mark(ImGui::SliderFloat("Coat Roughness", &m.clearcoat_roughness, 0.0f, 1.0f), F::ClearcoatRoughness);
            ImGui::SetItemTooltip("How blurry the coat's reflection is, independent of the surface underneath");
            inherit_button(F::ClearcoatRoughness);
        }
        mark(ImGui::ColorEdit3("Sheen", &m.sheen_color.x, ImGuiColorEditFlags_Float), F::SheenColor);
        ImGui::SetItemTooltip("Soft glow at grazing angles from fibres and fuzz: velvet, cotton, felt, peach skin. Black = off");
        inherit_button(F::SheenColor);
        if (m.sheen_color != math::Vec3{}) {
            mark(ImGui::SliderFloat("Sheen Roughness", &m.sheen_roughness, 0.0f, 1.0f), F::SheenRoughness);
            ImGui::SetItemTooltip("Low: a thin bright rim (satin, silk). High: a wide soft haze (velvet, wool)");
            inherit_button(F::SheenRoughness);
        }
        mark(ImGui::SliderFloat("Anisotropy", &m.anisotropy, 0.0f, 1.0f), F::Anisotropy);
        ImGui::SetItemTooltip("Stretches highlights along one direction: brushed metal, hair, satin, machined parts");
        inherit_button(F::Anisotropy);
        if (m.anisotropy > 0.0f) {
            mark(ImGui::SliderAngle("Anisotropy Rotation", &m.anisotropy_rotation, -180.0f, 180.0f), F::AnisotropyRotation);
            ImGui::SetItemTooltip("Turns the stretch direction away from the mesh tangent");
            inherit_button(F::AnisotropyRotation);
        }
        mark(ImGui::ColorEdit3("Subsurface", &m.subsurface_color.x, ImGuiColorEditFlags_Float), F::SubsurfaceColor);
        ImGui::SetItemTooltip("Light scattering inside the material: skin, wax, marble, jade, leaves. Black = off");
        inherit_button(F::SubsurfaceColor);
        if (m.subsurface_color != math::Vec3{}) {
            mark(ImGui::SliderFloat("Thickness", &m.subsurface_thickness, 0.0f, 1.0f), F::SubsurfaceThickness);
            ImGui::SetItemTooltip("1: a solid body (softer shadow edge only). 0: thin, light shines through (ears, leaves)");
            inherit_button(F::SubsurfaceThickness);
            mark(ImGui::Checkbox("Skin Profile", &m.subsurface_skin), F::SubsurfaceSkin);
            ImGui::SetItemTooltip("Human skin: the shadow edge softens with the surface's curvature and turns red (d'Eon's skin "
                                  "profile). Off: one even grey softening for wax, marble and leaves");
            inherit_button(F::SubsurfaceSkin);
            if (m.subsurface_skin) {
                mark(ImGui::SliderFloat("Scatter Radius", &m.subsurface_radius, 0.25f, 4.0f, "%.2fx"), F::SubsurfaceRadius);
                ImGui::SetItemTooltip("Scales the skin scattering distance; 1 = human skin at real size");
                inherit_button(F::SubsurfaceRadius);
            }
        }
    }
    if (ImGui::CollapsingHeader("Emission")) {
        mark(color("Emissive", m.emissive, false), F::Emissive);
        inherit_button(F::Emissive);
        mark(ImGui::DragFloat("Strength", &m.emissive_strength, 0.05f, 0.0f, 100.0f), F::EmissiveStrength);
        inherit_button(F::EmissiveStrength);
        texture_slot(3);
    }
    if (ImGui::CollapsingHeader("Texture Coordinates", ImGuiTreeNodeFlags_DefaultOpen)) {
        float sc[2] = {m.uv_scale.x, m.uv_scale.y}, of[2] = {m.uv_offset.x, m.uv_offset.y};
        if (mark(ImGui::DragFloat2("Tiling", sc, 0.05f, -1000.0f, 1000.0f), F::UvScale)) m.uv_scale = {sc[0], sc[1]};
        inherit_button(F::UvScale);
        if (mark(ImGui::DragFloat2("Offset", of, 0.01f), F::UvOffset)) m.uv_offset = {of[0], of[1]};
        inherit_button(F::UvOffset);
        mark(ImGui::Checkbox("Triplanar", &m.triplanar), F::Triplanar);
        ImGui::SetItemTooltip("Project the textures along the world axes instead of using the mesh's UVs, so scaled "
                              "blocks and rocks tile evenly. Tiling then counts repeats per metre.");
        inherit_button(F::Triplanar);
        if (m.triplanar) {
            mark(ImGui::SliderFloat("Blend Sharpness", &m.triplanar_sharpness, 1.0f, 64.0f, "%.1f",
                                    ImGuiSliderFlags_Logarithmic),
                 F::TriplanarSharpness);
            ImGui::SetItemTooltip("How quickly one projection gives way to the next on curved surfaces");
            inherit_button(F::TriplanarSharpness);
            mark(ImGui::Checkbox("Object Space", &m.triplanar_object), F::TriplanarObject);
            ImGui::SetItemTooltip("Project along the object's own axes so the texture moves, turns and bends with it "
                                  "(props, vehicles, characters). Off: world axes, for level geometry");
            inherit_button(F::TriplanarObject);
        }
        mark(ImGui::SliderFloat("Anti-Tiling", &m.anti_tiling, 0.0f, 1.0f), F::AntiTiling);
        ImGui::SetItemTooltip("Breaks up visible texture repeats: large-scale brightness variation, and above 0.5 a "
                              "larger copy of the texture blended in with distance (for grass, rock, dirt)");
        inherit_button(F::AntiTiling);
        int filter = m.filter == assets::TextureFilter::Nearest ? 1 : 0;
        if (mark(ImGui::Combo("Filter", &filter, "Linear (smooth)\0Nearest (pixel art)\0"), F::Filter))
            m.filter = filter == 1 ? assets::TextureFilter::Nearest : assets::TextureFilter::Linear;
        inherit_button(F::Filter);
    }
    if (ImGui::CollapsingHeader("Shader", ImGuiTreeNodeFlags_DefaultOpen)) {
        const assets::AssetRecord* sh = m.shader.is_nil() ? nullptr : db_->find(m.shader);
        const std::string label = m.shader.is_nil() ? "(built-in PBR)" : sh ? sh->path : "(missing) " + m.shader.to_string();
        ImGui::TextUnformatted("Surface:");
        ImGui::SameLine();
        ImGui::Button(label.c_str(), ImVec2(-100, 0));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drop a .vshader surface shader or .vmatgraph material graph from Assets here");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* r = db_->find(id); r && r->kind == assets::AssetKind::Shader) {
                    m.shader = id;
                    mark(true, F::Shader);
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("New")) {
            if (auto id = create_surface_shader(); id) {
                m.shader = *id;
                mark(true, F::Shader); // the template's parameters take their declared defaults
            } else {
                notify("cannot create shader: " + id.error().message, true);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Graph")) {
            if (auto id = create_material_graph(); id) {
                m.shader = *id;
                mark(true, F::Shader);
                if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
            } else {
                notify("cannot create material graph: " + id.error().message, true);
            }
        }
        ImGui::SetItemTooltip("New node-based material graph as this material's shader");
        if (sh && sh->path.ends_with(graph::kMaterialGraphExtension)) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit Graph"))
                if (auto st = open_graph_editor(m.shader); !st.ok()) notify(st.error().message, true);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear##shader") && !m.shader.is_nil()) {
            m.shader = {};
            mark(true, F::Shader);
        }
        inherit_button(F::Shader);
        if (sh && cache_) {
            // Compile status as the renderer sees it (the cache recompiles after hot reload).
            if (auto compiled = cache_->surface_shader(m.shader); !compiled)
                ImGui::TextColored(ui::tokens::kDanger, "%s", compiled.error().message.c_str());
            else
                ImGui::TextDisabled("compiled; saved edits reload live");
        }
        if (!m.shader.is_nil()) {
            mark(ImGui::DragFloat("Max Vertex Offset", &m.max_vertex_offset, 0.01f, 0.0f, 100.0f, "%.2f m"), F::MaxVertexOffset);
            ImGui::SetItemTooltip("How far the shader's vertex() function moves vertices from the mesh. Culling bounds grow by "
                                  "this much so swaying or displaced geometry is not culled while on screen");
            inherit_button(F::MaxVertexOffset);
        }
        // Named parameters and textures declared by the shader (ADR-0171); raw slots otherwise.
        const render::SurfaceDeclarations* decl = sh && cache_ ? cache_->surface_declarations(m.shader) : nullptr;
        const bool named = decl && (!decl->params.empty() || !decl->textures.empty());
        // Marks slot `slot` as set; earlier unset slots get the shader's defaults so they keep their look.
        auto set_slot = [&](std::size_t slot) {
            if (decl)
                for (const render::SurfaceParamDecl& d : decl->params)
                    if (d.slot < slot && !m.shader_param_set(d.slot)) m.shader_params[d.slot] = d.value;
            m.shader_params_set.count = static_cast<std::uint8_t>(std::max<std::size_t>(m.shader_params_set.count, slot + 1));
        };
        if (named) {
            for (const render::SurfaceParamDecl& d : decl->params) {
                const math::Vec4 cur = m.shader_param_set(d.slot) ? m.shader_params[d.slot] : d.value;
                float v[4] = {cur.x, cur.y, cur.z, cur.w};
                const int n = d.components;
                bool ch = false;
                if (d.color) ch = n == 4 ? ImGui::ColorEdit4(d.name.c_str(), v, ImGuiColorEditFlags_Float)
                                         : ImGui::ColorEdit3(d.name.c_str(), v, ImGuiColorEditFlags_Float);
                else if (d.has_range) ch = ImGui::SliderScalarN(d.name.c_str(), ImGuiDataType_Float, v, n, &d.min, &d.max);
                else ch = ImGui::DragScalarN(d.name.c_str(), ImGuiDataType_Float, v, n, 0.01f);
                if (d.has_range && d.step > 0.0f)
                    for (float& f : v) f = d.min + std::round((f - d.min) / d.step) * d.step;
                if (mark(ch, F::ShaderParams)) {
                    set_slot(d.slot);
                    m.shader_params[d.slot] = {v[0], v[1], v[2], v[3]};
                }
            }
            if (!decl->params.empty()) inherit_button(F::ShaderParams);
            for (const render::SurfaceTextureDecl& d : decl->textures) {
                if (d.array) { // bound by engine systems only (ADR-1282)
                    ImGui::TextDisabled("%s: texture array (default; set by the engine)", d.name.c_str());
                    continue;
                }
                Uuid& ref = m.shader_textures[d.slot];
                ImGui::PushID(100 + d.slot);
                const assets::AssetRecord* t = ref.is_nil() ? nullptr : db_->find(ref);
                static constexpr const char* kDefaults[] = {"(white)", "(black)", "(flat normal)"};
                const std::string slot_label = ref.is_nil() ? kDefaults[static_cast<int>(d.fallback)] : t ? t->path : "(missing) " + ref.to_string();
                ImGui::Text("%s:", d.name.c_str());
                ImGui::SameLine();
                ImGui::Button(slot_label.c_str(), ImVec2(instance ? -150.0f : -60.0f, 0.0f));
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drop a texture from Assets here");
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                        Uuid id;
                        std::memcpy(&id, pl->Data, sizeof(Uuid));
                        if (const auto* r = db_->find(id); r && r->kind == assets::AssetKind::Texture) {
                            ref = id;
                            mark(true, F::ShaderTextures);
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear") && !ref.is_nil()) {
                    ref = {};
                    mark(true, F::ShaderTextures);
                }
                ImGui::PopID();
            }
            if (!decl->textures.empty()) inherit_button(F::ShaderTextures);
        }
        if (!named || ImGui::TreeNode("Raw parameter slots")) {
            for (int i = 0; i < 4; ++i) {
                math::Vec4& p = m.shader_params[static_cast<std::size_t>(i)];
                float v[4] = {p.x, p.y, p.z, p.w};
                if (mark(ImGui::DragFloat4(std::format("params[{}]", i).c_str(), v, 0.01f), F::ShaderParams)) {
                    set_slot(static_cast<std::size_t>(i));
                    p = {v[0], v[1], v[2], v[3]};
                }
            }
            if (!named) inherit_button(F::ShaderParams); // the four rows are one field
            else ImGui::TreePop();
        }
    }
    if (ImGui::CollapsingHeader("Rendering", ImGuiTreeNodeFlags_DefaultOpen)) {
        mark(ImGui::SliderFloat("Alpha Cutoff", &m.alpha_cutoff, 0.0f, 1.0f), F::AlphaCutoff);
        inherit_button(F::AlphaCutoff);
        mark(ImGui::Checkbox("Unlit", &m.unlit), F::Unlit);
        inherit_button(F::Unlit);
        mark(ImGui::Checkbox("Double Sided", &m.double_sided), F::DoubleSided);
        inherit_button(F::DoubleSided);
        int blend = static_cast<int>(m.blend);
        if (mark(ImGui::Combo("Blend", &blend, "Opaque\0Alpha (glass, smoke)\0Additive (glow)\0"), F::Blend))
            m.blend = static_cast<assets::MaterialBlendMode>(std::clamp(blend, 0, 2));
        ImGui::SetItemTooltip("Blended materials draw after everything opaque, far to near, and do not cast shadows");
        inherit_button(F::Blend);
        if (m.blend != assets::MaterialBlendMode::Opaque) {
            mark(ImGui::SliderFloat("Responsive", &m.responsive, 0.0f, 1.0f), F::Responsive);
            ImGui::SetItemTooltip("Raise for moving glass, holograms or screens that leave trails with TAA: anti-aliasing trusts the\n"
                                  "current frame where this surface covers the screen (0 = smoothest, 1 = no trails)");
            inherit_button(F::Responsive);
        }
        mark(ImGui::SliderFloat("Coverage Response", &m.coverage_response, 0.0f, 1.0f), F::CoverageResponse);
        ImGui::SetItemTooltip("How much the scene's snow or dust layer settles on this material (0 = never)");
        inherit_button(F::CoverageResponse);
    }
    ImGui::PopItemWidth();
    ImGui::Separator();
    const Entity sel = selected();
    const auto* mr = sel.is_null() ? nullptr : active_scene().world().get<MeshRendererComponent>(sel);
    ImGui::BeginDisabled(!mr || mr->material_asset == material_editing_);
    if (ImGui::Button("Assign to Selected")) (void)assign_material(sel, material_editing_);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Create Instance")) {
        if (auto id = create_material_instance(material_editing_); id) {
            open_material_editor(*id);
        } else {
            notify("cannot create instance: " + id.error().message, true);
        }
        ImGui::End();
        return;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("New material that inherits everything from this one; override what differs");

    material_dirty_ |= changed;
    // Save once the user lets go of a slider/colour (not on every drag step); the viewport updates
    // from the saved file, so what you see is what ships.
    // Each save is one Material Editor undo step.
    if (material_dirty_ && !ImGui::IsAnyItemActive()) {
        if (auto st = commit_material_edit(); !st) notify("Material save failed: " + st.error().message, true);
    }
    ImGui::End();
}

void Editor::new_material_for_selection() {
    const Entity e = selected();
    std::string base = "Material";
    if (!e.is_null())
        if (const auto* n = active_scene().world().get<Name>(e)) base = clean_base(n->value, "Material");
    std::string rel = "materials/" + base + std::string(assets::kMaterialExtension);
    for (int i = 2; db_ && sfs::exists(db_->assets_dir() / rel); ++i)
        rel = std::format("materials/{}_{}{}", base, i, assets::kMaterialExtension);
    assets::MaterialAsset m;
    if (const auto* mr = e.is_null() ? nullptr : active_scene().world().get<MeshRendererComponent>(e)) {
        // Start from what the entity looks like now, so assigning the new material changes nothing.
        m.base_color = mr->base_color;
        m.metallic = mr->metallic;
        m.roughness = mr->roughness;
    }
    auto id = create_material(rel, m);
    if (!id) {
        notify("cannot create material: " + id.error().message, true);
        return;
    }
    if (!e.is_null() && active_scene().world().has<MeshRendererComponent>(e)) {
        // Keep the look: the material now carries the colour, the entity tint goes back to white.
        auto before = capture(active_scene(), {active_scene().uuid(e)});
        auto* mr = active_scene().world().get<MeshRendererComponent>(e);
        mr->material_asset = *id;
        mr->base_color = {1, 1, 1, 1};
        record_edit("Assign material", std::move(before));
    }
    open_material_editor(*id);
}

} // namespace gamut::editor
