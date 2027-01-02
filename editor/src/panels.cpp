// SPDX-License-Identifier: Apache-2.0
// Editor UI: launcher, dockspace workspace and panels (Dear ImGui).
#include "gamut/gameui/localization.hpp"
#include "gamut/editor/editor.hpp"
#include "import_presets_ui.hpp"
#include "widgets.hpp"
#include "studio_internal.hpp"

#include "editor_client.hpp"

#include "gamut/core/build_info.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/particles/effects.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/behaviours.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;

namespace {

// Drafts for the Inspector's "Start Timer" and "Apply Effect" rows (ADR-1309). Studio has one
// Inspector, so one draft of each is enough.
struct GameplayDrafts {
    std::string timer_name{"timer"};
    float timer_seconds{1.0f};
    bool timer_repeat{false};
    gameplay::EffectSpec effect{.name = "effect", .magnitude = 1.0f, .duration = 5.0f};
};
GameplayDrafts& gameplay_drafts() {
    static GameplayDrafts d;
    return d;
}
constexpr const char* kEntityPayload = "GAMUT_ENTITY";
constexpr const char* kAssetPayload = "GAMUT_ASSET";
constexpr const char* kViewportWindow = "Viewport";
constexpr const char* kHierarchyWindow = "Hierarchy";
constexpr const char* kInspectorWindow = "Inspector";
constexpr const char* kAssetsWindow = "Assets";


bool color_edit(const char* label, math::Color& c, bool alpha = true) {
    float v[4] = {c.r, c.g, c.b, c.a};
    const bool changed = kit::color_edit(kit::prop(label), v, alpha);
    if (changed) c = {v[0], v[1], v[2], v[3]};
    return changed;
}

// Full-width bar showing a gradient over 0..1 (checkerboard behind the alpha), one tick per key.
void gradient_preview(const std::vector<scene::GradientKey>& keys) {
    if (keys.empty()) return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = std::max(32.0f, ImGui::GetContentRegionAvail().x), h = 14.0f;
    for (float x = 0; x < w; x += 7)
        for (int r = 0; r < 2; ++r)
            dl->AddRectFilled({p0.x + x, p0.y + r * 7.0f}, {p0.x + std::min(w, x + 7), p0.y + r * 7.0f + 7},
                              ((static_cast<int>(x / 7) + r) & 1) ? IM_COL32(150, 150, 150, 255) : IM_COL32(90, 90, 90, 255));
    constexpr int kSteps = 48;
    for (int i = 0; i < kSteps; ++i) {
        const auto col = [&](float t) {
            const math::Color c = scene::sample_gradient(keys, t, keys.size(), {});
            return ImGui::ColorConvertFloat4ToU32({std::clamp(c.r, 0.0f, 1.0f), std::clamp(c.g, 0.0f, 1.0f), std::clamp(c.b, 0.0f, 1.0f),
                                                   std::clamp(c.a, 0.0f, 1.0f)});
        };
        const float t0 = static_cast<float>(i) / kSteps, t1 = static_cast<float>(i + 1) / kSteps;
        dl->AddRectFilledMultiColor({p0.x + t0 * w, p0.y}, {p0.x + t1 * w, p0.y + h}, col(t0), col(t1), col(t1), col(t0));
    }
    for (const auto& k : keys) {
        const float x = p0.x + std::clamp(k.time, 0.0f, 1.0f) * w;
        dl->AddTriangleFilled({x, p0.y + h - 5}, {x - 4, p0.y + h + 2}, {x + 4, p0.y + h + 2}, IM_COL32(240, 240, 240, 255));
    }
    ImGui::Dummy({w, h + 4});
}

bool vec3_edit(const char* label, math::Vec3& v, float speed = 0.05f) {
    float f[3] = {v.x, v.y, v.z};
    const bool changed = kit::axis_drag(label, f, 3, speed);
    if (changed) v = {f[0], f[1], f[2]};
    return changed;
}

bool vec2_edit(const char* label, math::Vec2& v, float speed = 0.05f) {
    float f[2] = {v.x, v.y};
    const bool changed = kit::axis_drag(label, f, 2, speed);
    if (changed) v = {f[0], f[1]};
    return changed;
}


std::string asset_label(assets::AssetDatabase* db, const Uuid& id);

// The icon and tint the Hierarchy shows for an entity, from its most telling component.
kit::Icon entity_icon(Scene& s, Entity e, ImVec4& tint) {
    namespace tk = ui::tokens;
    const ecs::World& w = s.world();
    tint = tk::kTextMuted;
    if (w.has<scene::PrefabInstance>(e)) {
        tint = tk::kInfo;
        return kit::Icon::Prefab;
    }
    if (const auto* part = w.get<scene::PrefabPart>(e); part && !part->prefab.is_nil()) {
        tint = ui::with_alpha(tk::kInfo, 0.78f); // root of a nested prefab instance
        return kit::Icon::Prefab;
    }
    if (w.has<CameraComponent>(e)) return kit::Icon::Camera;
    // Characters (anything a player or AI drives) read as characters, not as folders of parts.
    if (w.has<physics::CharacterControllerComponent>(e) || w.has<physics::CharacterController2DComponent>(e) ||
        w.has<script::PlatformerMovementComponent>(e) || w.has<script::TopDownMovementComponent>(e) ||
        w.has<animation::AnimatorComponent>(e)) {
        tint = ImVec4(0.40f, 0.86f, 0.84f, 1.0f); // the Animation/Character category colour
        return kit::Icon::Animation;
    }
    if (w.has<LightComponent>(e) || w.has<gameplay::Light2DComponent>(e)) {
        tint = tk::kWarning;
        return kit::Icon::Light;
    }
    if (w.has<terrain::TerrainComponent>(e)) {
        tint = tk::kSuccess;
        return kit::Icon::Terrain;
    }
    if (w.has<tilemap::TilemapComponent>(e)) return kit::Icon::Tileset;
    if (w.has<particles::ParticleEmitterComponent>(e)) return kit::Icon::Particles;
    if (w.has<particles::ParticleForceFieldComponent>(e)) return kit::Icon::Particles;
    if (w.has<audio::AudioSourceComponent>(e)) return kit::Icon::Audio;
    if (w.has<gameui::UiCanvasComponent>(e)) return kit::Icon::Ui;
    if (w.has<gameplay::DecalComponent>(e)) return kit::Icon::Texture;
    if (w.has<gameplay::FogVolumeComponent>(e)) return kit::Icon::Particles;
    if (w.has<SpriteComponent>(e)) return kit::Icon::Sprite;
    if (w.has<MeshRendererComponent>(e) || w.has<ProceduralMeshComponent>(e)) return kit::Icon::Mesh;
    if (w.has<script::ScriptComponent>(e)) {
        tint = tk::kSuccess;
        return kit::Icon::Script;
    }
    if (!s.children(e).empty()) return kit::Icon::Folder;
    return kit::Icon::Entity;
}

// Asset kind accepted by a reflected UUID field's hint ("model", "texture", ...).
assets::AssetKind asset_kind_for_hint(std::string_view hint) {
    if (hint == "model") return assets::AssetKind::Model;
    if (hint == "texture") return assets::AssetKind::Texture;
    if (hint == "material") return assets::AssetKind::Material;
    if (hint == "prefab") return assets::AssetKind::Prefab;
    if (hint == "spritesheet") return assets::AssetKind::SpriteSheet;
    if (hint == "tileset") return assets::AssetKind::Tileset;
    if (hint == "terrain") return assets::AssetKind::Terrain;
    return assets::AssetKind::Unknown;
}

// A reference to an object or asset: a wide button showing the current choice that opens a
// searchable list, a clear button and the label. Also accepts drag and drop of `payload`.
template <class Accept>
bool reference_field(const char* id_label, const std::string& display, const std::string& shown, kit::Icon icon,
                     Uuid& id, const std::vector<std::pair<Uuid, std::string>>& options, const char* payload,
                     Accept accept, const std::string& help) {
    namespace tk = ui::tokens;
    bool changed = false;
    ImGui::PushID(id_label);
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool row = kit::in_props(); // label-left property list (ADR-0450)
    if (row) (void)kit::prop(display.c_str());
    const float full = row ? ImGui::GetContentRegionAvail().x : ImGui::CalcItemWidth();
    const float h = ImGui::GetFrameHeight();
    const float main_w = std::max(h, full - h - st.ItemInnerSpacing.x);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
    const std::string text = std::string("      ") + shown + "##pick";
    if (ImGui::Button(text.c_str(), ImVec2(main_w, h))) ImGui::OpenPopup("##refpick");
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    const float isz = ImGui::GetTextLineHeight();
    kit::draw_icon(ImGui::GetWindowDrawList(), icon, ImVec2(p0.x + st.FramePadding.x, p0.y + (h - isz) * 0.5f), isz,
                   ImGui::GetColorU32(id.is_nil() ? tk::kTextDisabled : tk::kAccent));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", help.c_str());
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload(payload)) {
            Uuid dropped;
            std::memcpy(&dropped, pl->Data, sizeof(Uuid));
            bool ok = true;
            if constexpr (!std::is_same_v<Accept, std::nullptr_t>) ok = accept(dropped);
            if (ok && dropped != id) {
                id = dropped;
                changed = true;
            }
        }
        ImGui::EndDragDropTarget();
    }
    ImGui::SameLine(0, st.ItemInnerSpacing.x);
    ImGui::BeginDisabled(id.is_nil());
    if (kit::icon_button("##clear", kit::Icon::Close, "Clear (set to None)")) {
        id = {};
        changed = true;
    }
    ImGui::EndDisabled();
    if (!row) {
        ImGui::SameLine(0, st.ItemInnerSpacing.x);
        ImGui::TextUnformatted(display.c_str());
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::max(main_w, 280.0f), 0), ImVec2(FLT_MAX, h * 14));
    if (ImGui::BeginPopup("##refpick")) {
        static std::string query;
        if (ImGui::IsWindowAppearing()) {
            query.clear();
            ImGui::SetKeyboardFocusHere();
        }
        (void)kit::search_input("##refq", "Search", query, -1);
        ImGui::Separator();
        if (ImGui::Selectable("None", id.is_nil())) {
            if (!id.is_nil()) changed = true;
            id = {};
        }
        std::size_t shown_count = 0;
        for (const auto& [uuid, name] : options) {
            if (!query.empty() && !kit::contains_icase(name, query)) continue;
            ++shown_count;
            ImGui::PushID(&uuid);
            if (ImGui::Selectable(name.c_str(), uuid == id) && uuid != id) {
                id = uuid;
                changed = true;
            }
            ImGui::PopID();
        }
        if (shown_count == 0)
            ImGui::TextDisabled(options.empty() ? "Nothing of this type in the project yet" : "Nothing matches");
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return changed;
}

// Asset reference of one kind: click to pick, drop one from Assets, clear.
bool asset_reference_field(const char* id_label, const std::string& display, assets::AssetDatabase* db, assets::AssetKind kind, Uuid& id,
                           std::string_view extra_help = {}) {
    const std::string path = id.is_nil() ? std::string() : asset_label(db, id);
    const std::string shown = id.is_nil() ? std::string("None") : std::filesystem::path(path).filename().string();
    std::vector<std::pair<Uuid, std::string>> options;
    if (db)
        for (const auto& r : db->records())
            if (r.kind == kind) options.emplace_back(r.uuid, r.path);
    std::ranges::sort(options, {}, &std::pair<Uuid, std::string>::second);
    const auto accept = [db, kind](const Uuid& dropped) {
        const auto* rec = db ? db->find(dropped) : nullptr;
        return rec && rec->kind == kind;
    };
    return reference_field(id_label, display, shown, kit::icon_for(kind), id, options, kAssetPayload, accept,
                           std::format("{}{}{}{}Click to choose: {}. You can also drag one here from Assets.", path, path.empty() ? "" : "\n\n",
                                       extra_help, extra_help.empty() ? "" : "\n\n", Editor::asset_kind_label(kind)));
}

// Collision layer names of the open project for "physics_layer(s)" fields (ADR-0505); set by
// Editor::draw_inspector and the other panels that edit reflected fields.
const project::ProjectSettings* g_layer_settings = nullptr;

std::string layer_label(int i) {
    return g_layer_settings ? project::physics_layer_label(*g_layer_settings, i) : std::to_string(i);
}

// Editor widgets for one reflected field. Returns true when the value changed.
bool field_edit(const scene::FieldInfo& f, void* comp, assets::AssetDatabase* db, const scene::Scene* scene) {
    // Readable label, stable ID: "linear_damping" shows as "Linear Damping".
    const std::string shown_label = kit::humanize(f.label.empty() ? f.name : f.label) + "##" + f.name;
    const char* label = shown_label.c_str();
    const float speed = f.speed > 0 ? f.speed : 0.05f;
    const float lo = f.bounded() ? f.min : 0.0f, hi = f.bounded() ? f.max : 0.0f;
    bool changed = false;
    switch (f.kind) {
    case scene::FieldKind::Bool: changed = ImGui::Checkbox(kit::prop(label), &f.ref<bool>(comp)); break;
    case scene::FieldKind::Float: {
        float& fv = f.ref<float>(comp);
        changed = ImGui::DragFloat(kit::prop(label), &fv, speed, lo, hi, kit::value_float_format(fv));
        break;
    }
    case scene::FieldKind::Int:
    case scene::FieldKind::UInt: {
        if (f.hint == "physics_layer") {
            const int cur = static_cast<int>(f.get_int(comp));
            if (ImGui::BeginCombo(kit::prop(label), layer_label(cur).c_str())) {
                for (int i = 0; i < project::kPhysicsLayers; ++i)
                    if (ImGui::Selectable(layer_label(i).c_str(), i == cur)) {
                        f.set_int(comp, i);
                        changed = true;
                    }
                ImGui::EndCombo();
            }
            kit::tooltip("Name layers in Project Settings > Physics; the collision matrix there decides which layers touch");
            break;
        }
        if (f.hint == "physics_layers") {
            auto bits = static_cast<std::uint32_t>(f.get_int(comp));
            int on_count = 0;
            for (int i = 0; i < project::kPhysicsLayers; ++i) on_count += (bits >> i) & 1u;
            const std::string preview = on_count == project::kPhysicsLayers ? std::string("Everything")
                                        : on_count == 0                      ? std::string("Nothing")
                                                                             : std::format("{} layers", on_count);
            if (ImGui::BeginCombo(kit::prop(label), preview.c_str())) {
                if (ImGui::Selectable("Everything", false, ImGuiSelectableFlags_NoAutoClosePopups)) {
                    bits = project::kAllPhysicsLayers;
                    changed = true;
                }
                if (ImGui::Selectable("Nothing", false, ImGuiSelectableFlags_NoAutoClosePopups)) {
                    bits = 0;
                    changed = true;
                }
                ImGui::Separator();
                for (int i = 0; i < project::kPhysicsLayers; ++i) {
                    bool on = (bits >> i) & 1u;
                    ImGui::PushID(i);
                    if (ImGui::Checkbox(layer_label(i).c_str(), &on)) {
                        bits = on ? (bits | (1u << i)) : (bits & ~(1u << i));
                        changed = true;
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            if (changed) f.set_int(comp, bits);
            break;
        }
        if (f.hint == "bitmask16") {
            auto bits = static_cast<std::uint32_t>(f.get_int(comp));
            if (ImGui::TreeNode(label)) {
                for (int i = 0; i < 16; ++i) {
                    bool on = (bits >> i) & 1u;
                    if (i % 8) ImGui::SameLine();
                    ImGui::PushID(i);
                    if (ImGui::Checkbox("##bit", &on)) {
                        bits = on ? (bits | (1u << i)) : (bits & ~(1u << i));
                        changed = true;
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Layer %d", i);
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            if (changed) f.set_int(comp, bits);
            break;
        }
        int v = static_cast<int>(f.get_int(comp));
        if (ImGui::DragInt(kit::prop(label), &v, 0.1f, static_cast<int>(lo), static_cast<int>(hi))) {
            if (f.kind == scene::FieldKind::UInt && v < 0) v = 0;
            f.set_int(comp, v);
            changed = true;
        }
        break;
    }
    case scene::FieldKind::Vec2: changed = vec2_edit(label, f.ref<math::Vec2>(comp), speed); break;
    case scene::FieldKind::Vec3: changed = vec3_edit(label, f.ref<math::Vec3>(comp), speed); break;
    case scene::FieldKind::Gradient: {
        // Preview bar (checkerboard under the alpha), then one row per key: time and colour.
        // Keys are re-sorted by time after every edit so the runtime always sees ascending keys.
        auto& keys = f.ref<std::vector<scene::GradientKey>>(comp);
        const std::string head = shown_label.substr(0, shown_label.find("##")) + " (" + std::to_string(keys.size()) + ")##" + f.name;
        const bool open = ImGui::TreeNode(head.c_str());
        if (!f.tooltip.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.tooltip.c_str());
        gradient_preview(keys);
        if (open) {
            for (std::size_t i = 0; i < keys.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("x")) {
                    keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(i));
                    changed = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70);
                changed |= ImGui::DragFloat("##t", &keys[i].time, 0.005f, 0.0f, 1.0f, "%.3f");
                ImGui::SameLine();
                changed |= color_edit("##c", keys[i].color);
                ImGui::PopID();
            }
            if (keys.size() < scene::kMaxListLength && ImGui::SmallButton("+ key")) {
                // Insert halfway along the widest gap, with the colour the gradient has there.
                float t = keys.empty() ? 0.0f : 1.0f;
                if (keys.size() >= 2) {
                    float gap = -1;
                    for (std::size_t i = 1; i < keys.size(); ++i)
                        if (keys[i].time - keys[i - 1].time > gap) {
                            gap = keys[i].time - keys[i - 1].time;
                            t = 0.5f * (keys[i].time + keys[i - 1].time);
                        }
                }
                keys.push_back({t, scene::sample_gradient(keys, t, keys.size(), math::Color(1, 1, 1, 1))});
                changed = true;
            }
            ImGui::TreePop();
        }
        if (changed)
            std::stable_sort(keys.begin(), keys.end(), [](const scene::GradientKey& a, const scene::GradientKey& b) { return a.time < b.time; });
        break;
    }
    case scene::FieldKind::Vec2List: {
        // Outline points: one row per point, "+" appends a copy of the last point, "x" removes.
        // Curves (hint "curve"): a plot of the curve over 0..1 and the points kept in time order.
        auto& list = f.ref<std::vector<math::Vec2>>(comp);
        const bool curve = f.hint == "curve";
        const std::string head = shown_label.substr(0, shown_label.find("##")) + " (" + std::to_string(list.size()) + ")##" + f.name;
        const bool open = ImGui::TreeNode(head.c_str());
        if (!f.tooltip.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.tooltip.c_str());
        if (curve && !list.empty()) {
            float samples[64];
            for (int i = 0; i < 64; ++i) samples[i] = scene::sample_curve(list, static_cast<float>(i) / 63.0f, list.size(), 1.0f);
            const auto [lo_it, hi_it] = std::minmax_element(std::begin(samples), std::end(samples));
            ImGui::PlotLines(("##plot" + f.name).c_str(), samples, 64, 0, nullptr, std::min(0.0f, *lo_it), std::max(1.0f, *hi_it),
                             ImVec2(-1, 48));
        }
        if (open) {
            for (std::size_t i = 0; i < list.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("x")) {
                    list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
                    changed = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::SameLine();
                changed |= vec2_edit(std::to_string(i).c_str(), list[i], speed);
                ImGui::PopID();
            }
            if (list.size() < scene::kMaxListLength && ImGui::SmallButton("+ point")) {
                if (curve)
                    list.push_back(list.empty() ? math::Vec2{0, 1} : math::Vec2{1, list.back().y});
                else
                    list.push_back(list.empty() ? math::Vec2{} : list.back() + math::Vec2{0.5f, 0});
                changed = true;
            }
            ImGui::TreePop();
        }
        if (curve && changed)
            std::stable_sort(list.begin(), list.end(), [](const math::Vec2& a, const math::Vec2& b) { return a.x < b.x; });
        break;
    }
    case scene::FieldKind::Vec3List: {
        // Line points: one row per point, "+ point" appends one a metre past the last, "x" removes.
        auto& list = f.ref<std::vector<math::Vec3>>(comp);
        const std::string head = shown_label.substr(0, shown_label.find("##")) + " (" + std::to_string(list.size()) + ")##" + f.name;
        const bool open = ImGui::TreeNode(head.c_str());
        if (!f.tooltip.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.tooltip.c_str());
        if (open) {
            for (std::size_t i = 0; i < list.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("x")) {
                    list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
                    changed = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::SameLine();
                changed |= vec3_edit(std::to_string(i).c_str(), list[i], speed);
                ImGui::PopID();
            }
            if (list.size() < scene::kMaxListLength && ImGui::SmallButton("+ point")) {
                const math::Vec3 step = list.size() >= 2 ? list.back() - list[list.size() - 2] : math::Vec3{0, 0, 1};
                list.push_back(list.empty() ? math::Vec3{} : list.back() + step);
                changed = true;
            }
            ImGui::TreePop();
        }
        break;
    }
    case scene::FieldKind::Color: changed = color_edit(label, f.ref<math::Color>(comp)); break;
    case scene::FieldKind::String: {
        auto& str = f.ref<std::string>(comp);
        // Input-action fields (`*_action`, Studio 3): pick from the project's actions instead of
        // typing a name that must match Project Settings > Input exactly. A name that is not in
        // the map stays shown (and flagged) so nothing is lost; "Custom..." keeps free typing.
        if (std::string_view(f.name).ends_with("_action") && g_layer_settings && !g_layer_settings->input.actions.empty()) {
            const auto& acts = g_layer_settings->input.actions;
            const bool known = str.empty() || std::any_of(acts.begin(), acts.end(), [&](const auto& a) { return a.name == str; });
            const std::string preview = str.empty() ? std::string("(none)") : known ? str : str + "  (not in Input)";
            if (ImGui::BeginCombo(kit::prop(label), preview.c_str())) {
                if (ImGui::Selectable("(none)", str.empty()) && !str.empty()) {
                    str.clear();
                    changed = true;
                }
                for (const auto& a : acts)
                    if (ImGui::Selectable(a.name.c_str(), a.name == str) && a.name != str) {
                        str = a.name;
                        changed = true;
                    }
                ImGui::Separator();
                ImGui::TextDisabled("Add or rebind actions in Project Settings > Input");
                ImGui::EndCombo();
            }
            if (!known && ImGui::IsItemHovered())
                ImGui::SetTooltip("No input action is called \"%s\". Pick one, or add it under Project Settings > Input", str.c_str());
            break;
        }
        changed = ImGui::InputText(kit::prop(label), &str);
        // Asset-path fields accept a drop from the asset table when the kind matches the hint.
        const assets::AssetKind want = f.hint == "audio"              ? assets::AssetKind::Audio
                                       : f.hint == "sequence"         ? assets::AssetKind::Sequence
                                       : f.hint == "behavior_tree"    ? assets::AssetKind::BehaviorTree
                                       : f.hint == "anim_controller"  ? assets::AssetKind::AnimController
                                       : f.hint == "dialogue"         ? assets::AssetKind::Dialogue
                                       : f.hint == "data_table"       ? assets::AssetKind::DataTable
                                       : f.hint == "curve"            ? assets::AssetKind::Curve
                                       : f.hint == "groom"            ? assets::AssetKind::Groom
                                       : f.hint == "procedural_graph" ? assets::AssetKind::ProceduralGraph
                                                                      : assets::AssetKind::Unknown;
        if (want != assets::AssetKind::Unknown && ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* rec = db ? db->find(id) : nullptr; rec && rec->kind == want) {
                    str = rec->path;
                    changed = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        break;
    }
    case scene::FieldKind::Enum: {
        int cur = static_cast<int>(f.get_int(comp));
        const std::string preview =
            cur >= 0 && cur < static_cast<int>(f.enum_names.size()) ? kit::humanize(f.enum_names[cur]) : "?";
        if (ImGui::BeginCombo(kit::prop(label), preview.c_str())) {
            for (int i = 0; i < static_cast<int>(f.enum_names.size()); ++i) {
                const std::string item = kit::humanize(f.enum_names[i]) + "##" + f.enum_names[i];
                if (ImGui::Selectable(item.c_str(), i == cur) && i != cur) {
                    f.set_int(comp, i);
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        break;
    }
    case scene::FieldKind::Uuid: {
        Uuid& id = f.ref<Uuid>(comp);
        const std::string display = kit::humanize(f.label.empty() ? f.name : f.label);
        if (f.hint == "entity") {
            // Entity reference: click to pick from the scene, or drop an entity from the Hierarchy.
            std::string shown = "None";
            if (!id.is_nil()) {
                const Entity target = scene ? scene->find(id) : Entity{};
                const auto* n = target.is_null() ? nullptr : scene->world().get<scene::Name>(target);
                shown = n ? n->value : "Missing object";
            }
            std::vector<std::pair<Uuid, std::string>> options;
            if (scene) {
                std::vector<Entity> stack = scene->roots();
                while (!stack.empty() && options.size() < 2000) {
                    const Entity e = stack.back();
                    stack.pop_back();
                    const auto* n = scene->world().get<scene::Name>(e);
                    options.emplace_back(scene->uuid(e), n ? n->value : std::string("Entity"));
                    for (const Entity c : scene->children(e)) stack.push_back(c);
                }
                std::ranges::sort(options, {}, &std::pair<Uuid, std::string>::second);
            }
            changed = reference_field(label, display, shown, kit::Icon::Entity, id, options, kEntityPayload, nullptr,
                                      "Click to choose an object, or drag one here from the Hierarchy");
        } else if (const auto kind = asset_kind_for_hint(f.hint); kind != assets::AssetKind::Unknown) {
            // Asset reference: click to pick an asset of the right type, or drop one from Assets.
            changed = asset_reference_field(label, display, db, kind, id);
        } else {
            ImGui::Text("%s: %s", label, id.to_string().c_str());
        }
        break;
    }
    }
    if (!f.tooltip.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.tooltip.c_str());
    return changed;
}

std::string asset_label(assets::AssetDatabase* db, const Uuid& id) {
    if (id.is_nil()) return "(none)";
    if (db)
        if (const auto* r = db->find(id)) return r->path;
    return "(missing) " + id.to_string();
}

// "Label: file.png" with the full project path in the tooltip, so the row fits a narrow
// Inspector and leaves room for the buttons after it. The text stays the last item (drop target).
void asset_row(const char* label, assets::AssetDatabase* db, const Uuid& id, const char* help = nullptr) {
    const std::string full = asset_label(db, id);
    const std::size_t slash = full.find_last_of('/');
    const bool path = !id.is_nil() && slash != std::string::npos && full.rfind("(missing)", 0) != 0;
    ImGui::Text("%s: %s", label, path ? full.c_str() + slash + 1 : full.c_str());
    if (ImGui::IsItemHovered()) {
        if (path && help) ImGui::SetTooltip("%s\n%s", full.c_str(), help);
        else if (path) ImGui::SetTooltip("%s", full.c_str());
        else if (help) ImGui::SetTooltip("%s", help);
    }
}

// A "Pick" button after an asset row that opens a searchable list of assets of one kind, like
// Unity's object picker; "None" clears the slot. Drag and drop onto the row still works
// (Studio 3: picking no longer requires the Assets panel to be open).
bool asset_picker(const char* id, assets::AssetDatabase* db, Uuid& slot, assets::AssetKind kind) {
    if (!db) return false;
    bool changed = false;
    ImGui::SameLine();
    ImGui::PushID(id);
    if (ImGui::SmallButton("Pick")) ImGui::OpenPopup("##pick");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Choose from the project's assets (or drop one from Assets onto the row)");
    if (ImGui::BeginPopup("##pick")) {
        static std::string filter;
        if (ImGui::IsWindowAppearing()) {
            filter.clear();
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputTextWithHint("##filter", "Search", &filter);
        if (ImGui::Selectable("None", slot.is_nil())) {
            changed = !slot.is_nil();
            slot = {};
        }
        std::vector<assets::AssetRecord> recs = db->records();
        std::erase_if(recs, [&](const assets::AssetRecord& r) { 
            if (r.kind != kind) return true;
            const auto lower = [](std::string v) {
                for (char& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
                return v;
            };
            return !filter.empty() && lower(r.path).find(lower(filter)) == std::string::npos;
        });
        std::sort(recs.begin(), recs.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
        if (ImGui::BeginChild("##list", ImVec2(260.0f, std::min(320.0f, 24.0f * float(recs.size() + 1))))) {
            for (const auto& r : recs)
                if (ImGui::Selectable(r.path.c_str(), r.uuid == slot) && r.uuid != slot) {
                    slot = r.uuid;
                    changed = true;
                    ImGui::CloseCurrentPopup();
                }
            if (recs.empty()) ImGui::TextDisabled("No matching assets");
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return changed;
}

} // namespace

kit::Icon studio_entity_icon(scene::Scene& s, scene::Entity e, ImVec4& tint) { return entity_icon(s, e, tint); }

bool edit_reflected_field(const scene::FieldInfo& field, void* component, assets::AssetDatabase* db, const scene::Scene* scene) {
    return field_edit(field, component, db, scene);
}

// ---- frame --------------------------------------------------------------------------------------

void Editor::frame(float dt) {
    g_layer_settings = project_ ? &project_->settings() : nullptr; // ADR-0505 layer names
    // While a script is stopped in the debugger this runs as a nested frame inside that script
    // call (ADR-0106): draw the Studio, but advance nothing that the stopped game uses.
    const bool stopped = debug_stopped();
    run_pending_component_ops();
    if (!stopped) update_collab(); // ADR-2607: others' edits and presence
    update_startup();
    update_profiler();
    if (play_state_ == PlayState::Editing && !stopped) update_autosave(dt);
    {
        // Measured frame time. Gaps over 0.5 s are idle waits (redraw-when-needed, ADR-0503),
        // not slow frames, and keep the last value instead of dragging it towards 0.
        const auto now = std::chrono::steady_clock::now();
        const float wall = fps_last_.time_since_epoch().count() == 0 ? dt : std::chrono::duration<float>(now - fps_last_).count();
        fps_last_ = now;
        const bool idle_gap = wall > 0.5f && !play_scene_;
        if (wall > 0 && !idle_gap) fps_ = fps_ <= 0 ? 1.0f / wall : fps_ * 0.9f + 0.1f / wall;
    }
    view_->renderer().set_frame_time(dt); // auto exposure adapts in real time
    if (status_time_ > 0) status_time_ -= dt;
    if (notifications_dirty_ && (notifications_save_in_ -= dt) <= 0.0f) save_notification_history(); // ADR-1522
    if (input_ && capturing_binding()) {
        input_->set_enabled(true); // "press a control to bind" listens to every device
        (void)capture_from(*input_);
    }
    if (input_) input_->set_enabled(play_state_ == PlayState::Playing && viewport_focused_ && !stopped);
    {
        // A game text field being edited in play mode needs platform text input (ADR-0274); the
        // ImGui backend only turns it on for the Studio's own widgets. Never stop it under one of those.
        const bool want_text = window_ && play_scene_ && play_state_ == PlayState::Playing && viewport_focused_ && !stopped &&
                               !gameui::editing(*play_scene_).is_null();
        if (want_text != game_text_input_ && (want_text || !ImGui::GetIO().WantTextInput)) {
            window_->set_text_input(want_text);
            game_text_input_ = want_text;
            game_ime_area_.reset();
        }
        // Open the IME candidate list at the game field's caret, mapped from the game view's
        // pixels to the window like the mouse is mapped the other way.
        if (game_text_input_ && input_)
            if (const auto area = gameui::text_input_area(*play_scene_); area && area != game_ime_area_) {
                const float fb = std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1e-3f);
                const math::Vec2 a = input_->to_platform({area->rect.x, area->rect.y});
                const math::Vec2 b = input_->to_platform({area->rect.x + area->rect.w, area->rect.y + area->rect.h});
                const math::Vec2 c = input_->to_platform({area->rect.x + area->cursor, area->rect.y});
                window_->set_text_input_area({a.x / fb, a.y / fb}, {(b.x - a.x) / fb, (b.y - a.y) / fb}, static_cast<int>((c.x - a.x) / fb));
                game_ime_area_ = area;
            }
    }
    if (stopped) {
        // the game is stopped in the debugger
    } else if (play_state_ == PlayState::Playing && play_scene_) {
        if (game_mouse_captured_ && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) game_mouse_released_ = true;
        if (game_mouse_released_ && viewport_focused_ && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            !ImGui::GetIO().WantCaptureMouse)
            game_mouse_released_ = false;
        gameplay::set_mouse_look_suspended(*play_scene_, gameplay::mouse_capture_wanted(*play_scene_) && !game_mouse_captured_);
        tick_play(dt);
        if (debug_stop_after_resume_) { // Stop was pressed while a script was stopped
            debug_stop_after_resume_ = false;
            stop();
        }
    } else if (!play_scene_) {
        if (edit_sprites_) edit_sprites_->update_sprites(active_scene(), 0); // frame preview
        if (terrains_) terrains_->update(active_scene());                   // terrain chunks in edit mode
        if (tilemaps_) {                                                    // tile sets for drawing;
            tilemaps_->set_time(0);                                         // animated tiles show their
            tilemaps_->update(active_scene());                              // first frame, as sprites do
        }
        (void)procgen::build_trees(active_scene());                         // tree meshes (ADR-0243)
        if (procedural_graphs_) (void)procedural_graphs_->update(active_scene()); // ProceduralGraph points (ADR-2501)
        (void)gameplay::build_spline_geometry(active_scene());              // spline meshes and copies (ADR-0597)
    }
    {
        // Mouse-look games (ADR-0343) lock the cursor while Play has the viewport; Escape gives it back.
        const bool want_capture = window_ && play_scene_ && play_state_ == PlayState::Playing && viewport_focused_ && !stopped &&
                                  !game_mouse_released_ && gameplay::mouse_capture_wanted(*play_scene_) &&
                                  gameui::editing(*play_scene_).is_null();
        if (want_capture != game_mouse_captured_) {
            window_->set_relative_mouse(want_capture);
            game_mouse_captured_ = want_capture;
            if (want_capture) notify("Mouse captured for the game: press Escape to release it, click the viewport to capture it again");
        }
        if (play_state_ != PlayState::Playing) game_mouse_released_ = false;
    }
    if (!stopped) {
        update_graph_debug(dt);
        update_sequence_preview(dt);
        update_animation_preview(dt);
        update_effect_preview(dt);
        update_ik_posing();
        update_pilot();
    }
    // Inspector property discovery follows script edits made in an external editor.
    (void)poll_imports(); // background imports that finished: swap them in (ADR-0189)
    if (!stopped && (script_poll_ += dt) >= 1.0f) {
        script_poll_ = 0;
        if (edit_scripts_) (void)edit_scripts_->reload_changed();
        (void)poll_asset_changes(); // outside edits of textures, models and audio (ADR-2612)
        (void)check_plugin_changes(ImGui::GetTime()); // rebuilt plugin libraries (ADR-0707)
        sync_graph_from_disk();
    }
    if (!project_) draw_launcher();
    else draw_workspace(dt);
    draw_modals();
    draw_export_dialog();
    poll_video_export(); // also when the Sequencer panel is closed
    poll_lighting_bake();
    poll_character_save(); // ADR-2664: also when the Character Creator is closed
    draw_diagnostics_dialog();
    draw_about_dialog();
    draw_crash_notice();
    draw_safe_mode_card();
    if (show_demo_) ImGui::ShowDemoWindow(&show_demo_);
    observe_guide();
    save_workspace_if_changed();
    apply_ui_scale(); // takes effect from the next frame
}

// ---- launcher -----------------------------------------------------------------------------------

// ---- workspace ----------------------------------------------------------------------------------

void Editor::draw_workspace(float) {
    // A stopped script keeps the Studio read-only except for the Script Debugger (ADR-0106).
    const bool stopped = debug_stopped();
    ImGui::BeginDisabled(stopped);
    draw_menu_bar(); // also the workspace tabs and the command search (ADR-2619)
    draw_toolbar();
    ImGui::EndDisabled();
    // The menu bar, toolbar and status bar are viewport side bars, so WorkPos/WorkSize already
    // leave room for them; subtracting the status bar again left a dead strip above it (ADR-2619).
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##workspace", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    const ImGuiID dock_id = ImGui::GetID("GamutDockSpace");
    if (!layout_built_ || layout_rebuild_) {
        // First frame: build the default layout unless the saved one (editor_layout.ini) has
        // docked panels. Reset Layout and the presets always rebuild.
        if (layout_rebuild_ || !ImGui::DockBuilderGetNode(dock_id) || ImGui::DockBuilderGetNode(dock_id)->IsLeafNode())
            build_layout(dock_id, layout_);
        layout_built_ = true;
        layout_rebuild_ = false;
    }
    // No per-panel window-menu button on the tab strips (the "v" arrow on every tab bar): panels are
    // closed with their tab's x and reopened from Window, as in Unreal and Unity.
    apply_quad_view_dock(); // Quad View splits the main viewport's dock node (ADR-1065)
    ImGui::DockSpace(dock_id, ImVec2(0, 0), static_cast<ImGuiDockNodeFlags>(ImGuiDockNodeFlags_NoWindowMenuButton));
    ImGui::End();

    ImGui::BeginDisabled(stopped);
    draw_viewport();
    draw_extra_viewports(); // ADR-1065
    draw_hierarchy();
    draw_inspector();
    draw_assets();
    draw_console();
    draw_problems();
    draw_input_actions();
    draw_network();
    draw_collaboration();
    draw_profiler();
    draw_command_palette();
    draw_material_editor();
    draw_graph_editor();
    draw_tile_palette();
    draw_terrain_tools();
    draw_ai_debugger();
    draw_animation_panel();
    draw_sequencer();
    update_lesson();
    draw_getting_started();
    draw_help();
    draw_history();
    draw_project_settings();
    draw_preferences();
    draw_asset_store();
    draw_import_queue();
    draw_string_tables();
    draw_hair_panel();
    draw_face_panel();
    draw_navigation_panel();
    draw_physics_panel();
    draw_gameplay_panel();
    draw_version_control_panel();
    draw_test_runner();
    draw_find_in_files();
    draw_asset_audit();
    draw_reference_viewer();
    draw_data_table_editor();
    draw_curve_editor();
    draw_embodiment_panel();
    draw_frame_debugger();
    draw_plugins_panel();
    draw_plugin_panels();
    draw_behavior_tree_editor();
    draw_ui_editor();
    draw_place_panel();
    draw_systems_panel();
    draw_environment_panel();
    draw_character_creator();
    draw_audio_mixer();
    draw_world_panel();
    draw_trash();
    draw_scene_versions();
    draw_asset_dialogs();
    ImGui::EndDisabled();
    draw_script_debugger();
    draw_script_editor(); // also during Play and while stopped at a breakpoint
    poll_gpu_captures(); // report files RenderDoc wrote (ADR-0979)
    draw_status_bar();
    if (focus_panel_ >= 0) {
        // The window exists from the frame after it opens; try until it does (a few frames at most).
        const char* id = panel_title(static_cast<Panel>(focus_panel_));
        if (static_cast<Panel>(focus_panel_) == Panel::GraphEditor) id = "###GraphEditor";
        if (static_cast<Panel>(focus_panel_) == Panel::Problems) id = "###Problems";
        if (ImGui::FindWindowByName(id)) {
            ImGui::SetWindowFocus(id);
            focus_panel_ = -1;
        } else if (++focus_attempts_ > 3) {
            focus_panel_ = -1;
        }
        if (focus_panel_ < 0) focus_attempts_ = 0;
    }
    if (!stopped) handle_shortcuts(); // the Script Debugger handles its own keys while stopped
}

void Editor::draw_menu_bar() {
    if (!ImGui::BeginMainMenuBar()) return;
    const bool editing = play_state_ == PlayState::Editing;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("New Scene", nullptr, false, editing)) {
            new_scene();
        }
        if (ImGui::BeginMenu("Open Scene", editing && project_)) {
            for (const std::string& s : project_->scenes())
                if (ImGui::MenuItem(s.c_str(), nullptr, s == scene_path_)) (void)request_open_scene(s);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Open Recent", editing && project_ && !recent_scenes_.empty())) {
            std::string open;
            for (const std::string& s : recent_scenes_) {
                auto path = project_->resolve(s);
                const bool exists = path && sfs::exists(*path);
                if (ImGui::MenuItem(s.c_str(), nullptr, s == scene_path_, exists)) open = s;
                if (!exists) kit::tooltip("This scene was moved or deleted");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Clear Recent Scenes")) {
                recent_scenes_.clear();
                recent_scenes_dirty_ = true;
            }
            ImGui::EndMenu();
            if (!open.empty()) (void)request_open_scene(open);
        }
        if (ImGui::MenuItem("Save Scene", shortcuts_.label(ShortcutAction::Save).c_str(), false, editing)) {
            if (scene_path_.empty()) show_save_as_ = true;
            else if (auto st = save_scene(); !st.ok()) notify(st.error().message, true);
        }
        kit::mark_anchor("toolbar.save");
        if (ImGui::MenuItem("Save Scene As...", nullptr, false, editing)) show_save_as_ = true;
        if (ImGui::MenuItem("Previous Versions...", nullptr, show_scene_versions_, project_.has_value()))
            show_scene_versions_ = true;
        kit::tooltip("Earlier saves of this scene, its prefabs and the project settings, kept beside them; restore one if a change went wrong");
        if (ImGui::MenuItem("Set As Startup Scene", nullptr, false, editing && !scene_path_.empty())) {
            project_->settings().startup_scene = scene_path_;
            if (auto st = project_->save(); !st.ok()) notify(st.error().message, true);
            else notify("Startup scene: " + scene_path_);
        }
        ImGui::Separator();
        // Collaboration (ADR-2607)
        if (ImGui::MenuItem(collab_ ? "Collaboration..." : "Share Scene...", nullptr, false, project_.has_value())) show_collab_ = true;
        kit::tooltip("Work on this scene together with others, live");
        if (ImGui::MenuItem("Join Session...", nullptr, false, editing && project_.has_value() && !collab_)) show_collab_ = true;
        if (collab_ && ImGui::MenuItem(collab_->is_host() ? "Stop Sharing" : "Leave Session")) collab_leave();
        ImGui::Separator();
        if (ImGui::MenuItem("Export Game...", nullptr, false, editing && project_.has_value() && !exporting()))
            open_export_dialog();
        ImGui::Separator();
        if (ImGui::MenuItem("Close Project")) {
            if (has_unsaved_work()) pending_action_ = Pending::CloseProject;
            else close_project();
        }
        if (ImGui::MenuItem("Quit", "Alt+F4")) {
            if (request_quit() && platform_) platform_->request_quit();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        const SceneCommand* u = undo_.next_undo();
        const SceneCommand* r = undo_.next_redo();
        if (ImGui::MenuItem(u ? ("Undo " + u->label).c_str() : "Undo", shortcuts_.label(ShortcutAction::Undo).c_str(), false, editing && u)) undo();
        if (ImGui::MenuItem(r ? ("Redo " + r->label).c_str() : "Redo", shortcuts_.label(ShortcutAction::Redo).c_str(), false, editing && r)) redo();
        ImGui::Separator();
        if (ImGui::MenuItem("Cut", shortcuts_.label(ShortcutAction::Cut).c_str(), false, editing && !selection_.empty())) (void)cut_selected();
        if (ImGui::MenuItem("Copy", shortcuts_.label(ShortcutAction::Copy).c_str(), false, !selection_.empty())) (void)copy_selected();
        if (ImGui::MenuItem("Paste", shortcuts_.label(ShortcutAction::Paste).c_str(), false, editing && can_paste_entities())) (void)paste_entities();
        kit::tooltip("Paste next to the selection, in the same world place; works between scenes and Studio windows");
        if (ImGui::MenuItem("Duplicate", shortcuts_.label(ShortcutAction::Duplicate).c_str(), false, !selection_.empty())) duplicate_selected();
        if (ImGui::MenuItem("Delete", shortcuts_.label(ShortcutAction::Delete).c_str(), false, !selection_.empty())) delete_selected();
        if (ImGui::MenuItem("Group", shortcuts_.label(ShortcutAction::GroupSelected).c_str(), false, !selection_.empty())) group_selected();
        kit::tooltip("Put the selected objects under a new empty parent, keeping where they are");
        if (ImGui::MenuItem("Rename Selected...", shortcuts_.label(ShortcutAction::RenameSelected).c_str(), false, editing && !selection_.empty()))
            rename_popup_ = true;
        kit::tooltip("Rename every selected object at once: find and replace, {name}, and numbers with # (Crate_## gives Crate_01...)");
        ImGui::Separator();
        if (ImGui::MenuItem("Select All", shortcuts_.label(ShortcutAction::SelectAll).c_str(), false, editing)) (void)select_all();
        if (ImGui::MenuItem("Invert Selection", shortcuts_.label(ShortcutAction::InvertSelection).c_str(), false, editing)) (void)invert_selection();
        if (ImGui::MenuItem("Select Similar", shortcuts_.label(ShortcutAction::SelectSimilar).c_str(), false, editing && !selection_.empty()))
            (void)select_similar();
        kit::tooltip("Add every object that uses the same prefab, mesh, sprite or light type as the selected one");
        if (ImGui::BeginMenu("Select Similar By", editing && !selection_.empty())) { // ADR-1483
            if (ImGui::MenuItem("Material")) (void)select_similar(SimilarBy::Material);
            kit::tooltip("Add every mesh that uses the same material asset as the selected one");
            if (ImGui::MenuItem("Tags")) (void)select_similar(SimilarBy::Tags);
            kit::tooltip("Add every object that has all of the selected one's tags");
            if (ImGui::MenuItem("Components")) (void)select_similar(SimilarBy::Components);
            kit::tooltip("Add every object with exactly the same kinds of components");
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Previous Selection", shortcuts_.label(ShortcutAction::SelectionBack).c_str(), false,
                            editing && can_step_selection_history(false)))
            (void)selection_history_step(false);
        if (ImGui::MenuItem("Next Selection", shortcuts_.label(ShortcutAction::SelectionForward).c_str(), false,
                            editing && can_step_selection_history(true)))
            (void)selection_history_step(true);
        if (ImGui::MenuItem("Select Parent", shortcuts_.label(ShortcutAction::SelectParent).c_str(), false, editing && !selection_.empty()))
            (void)select_parent();
        if (ImGui::MenuItem("Select Children", shortcuts_.label(ShortcutAction::SelectChildren).c_str(), false, editing && !selection_.empty()))
            (void)select_children();
        if (ImGui::MenuItem("Select Whole Hierarchy", nullptr, false, editing && !selection_.empty())) (void)select_children(true);
        kit::tooltip("Select every object under the selected ones");
        if (ImGui::BeginMenu("Transform", editing && !selection_.empty())) {
            if (ImGui::MenuItem("Reset Transform", shortcuts_.label(ShortcutAction::ResetTransform).c_str()))
                (void)reset_selected_transform();
            kit::tooltip("Local position 0, no rotation, scale 1");
            if (ImGui::MenuItem("Snap to Grid")) (void)snap_selected_to_grid();
            kit::tooltip(std::format("Round positions to the {:g} m move snap step", gizmo_.steps.translate).c_str());
            if (ImGui::MenuItem("Move to View", shortcuts_.label(ShortcutAction::MoveToView).c_str())) (void)move_selected_to_view();
            kit::tooltip("Bring the selection to the point the viewport camera orbits");
            if (ImGui::MenuItem("Align With View", shortcuts_.label(ShortcutAction::AlignWithView).c_str())) (void)align_selected_with_view();
            kit::tooltip("Give the selection the viewport camera's position and rotation (aim a camera or light from here)");
            ImGui::Separator();
            static constexpr const char* kAxes[] = {"X", "Y", "Z"};
            const bool many = selection_.size() >= 2;
            for (int a = 0; a < 3; ++a) {
                const std::string menu = std::string("Align ") + kAxes[a];
                if (ImGui::BeginMenu(menu.c_str(), many)) {
                    if (ImGui::MenuItem("Min")) (void)align_selected(a, AlignEdge::Min);
                    if (ImGui::MenuItem("Center")) (void)align_selected(a, AlignEdge::Center);
                    if (ImGui::MenuItem("Max")) (void)align_selected(a, AlignEdge::Max);
                    ImGui::EndMenu();
                }
            }
            kit::tooltip("Line the objects' bounds up with the first selected object");
            for (int a = 0; a < 3; ++a) {
                const std::string item = std::string("Distribute ") + kAxes[a];
                if (ImGui::MenuItem(item.c_str(), nullptr, false, selection_.size() >= 3)) (void)distribute_selected(a);
            }
            kit::tooltip("Space three or more objects evenly between the outermost two");
            for (int a = 0; a < 3; ++a) { // ADR-1488
                const std::string item = std::string("Distribute Gaps ") + kAxes[a];
                if (ImGui::MenuItem(item.c_str(), nullptr, false, selection_.size() >= 3)) (void)distribute_selected(a, true);
            }
            kit::tooltip("Leave the same space between neighbouring objects, the outermost two staying put");
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Frame Selected", shortcuts_.label(ShortcutAction::FrameSelected).c_str(), false, !selection_.empty())) frame_selected();
        if (ImGui::MenuItem("Frame All", shortcuts_.label(ShortcutAction::FrameAll).c_str())) (void)frame_all();
        if (ImGui::MenuItem("Drop to Floor", shortcuts_.label(ShortcutAction::DropToFloor).c_str(), false, editing && !selection_.empty())) drop_to_floor();
        if (ImGui::MenuItem("Drop with Physics", nullptr, false, editing && !selection_.empty())) (void)drop_with_physics();
        kit::tooltip("Let the selection fall and settle on the level as it would in Play, as one undo step");
        if (piloting()) {
            if (ImGui::MenuItem("Eject Pilot")) eject_pilot();
        } else if (ImGui::MenuItem("Pilot Selected", nullptr, false, editing && selection_.size() == 1 && strip_three_d_)) {
            pilot(active_scene().find(selection_.front()));
        }
        kit::tooltip("Look through the selected object (a camera, light or anything else) and move it by flying the camera");
        if (ImGui::MenuItem("Hide Selected in Studio", shortcuts_.label(ShortcutAction::HideSelected).c_str(), false, editing && !selection_.empty())) toggle_hide_selected();
        if (ImGui::MenuItem("Hide Unselected", shortcuts_.label(ShortcutAction::HideUnselected).c_str(), false, editing && !selection_.empty())) (void)hide_unselected();
        kit::tooltip("Work on the selection alone: hide everything else in Studio only (the game is not changed)");
        if (ImGui::MenuItem("End Isolation", nullptr, false, editing && isolating())) (void)end_isolation();
        kit::tooltip("Show what Hide Unselected hid, keeping objects you hid yourself hidden");
        if (ImGui::MenuItem("Show All Hidden", shortcuts_.label(ShortcutAction::ShowAllHidden).c_str(), false, editing)) show_all_editor_hidden();
        if (ImGui::MenuItem("Lock / Unlock Selected", shortcuts_.label(ShortcutAction::ToggleLockSelected).c_str(), false,
                            editing && !selection_.empty()))
            (void)toggle_lock_selected();
        kit::tooltip("Locked objects stay selectable in the Hierarchy but viewport clicks and box select skip them");
        if (ImGui::MenuItem("Unlock All", nullptr, false, editing)) unlock_all_editor_locked();
        if (ImGui::BeginMenu("Camera Bookmarks", project_.has_value())) {
            const std::vector<int> used = camera_bookmark_slots();
            for (int i = 1; i <= 9; ++i) {
                const bool set = std::find(used.begin(), used.end(), i) != used.end();
                const std::string go = "Go to " + std::to_string(i), keys = "Ctrl+" + std::to_string(i);
                if (ImGui::MenuItem(go.c_str(), keys.c_str(), false, set)) (void)recall_camera_bookmark(i);
            }
            ImGui::Separator();
            for (int i = 1; i <= 9; ++i) {
                const std::string st = "Store " + std::to_string(i), keys = "Ctrl+Shift+" + std::to_string(i);
                if (ImGui::MenuItem(st.c_str(), keys.c_str())) (void)store_camera_bookmark(i);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Selection Sets", project_.has_value() && editing)) {
            const std::vector<int> used = selection_set_slots();
            for (int i = 1; i <= 9; ++i) {
                const bool set = std::find(used.begin(), used.end(), i) != used.end();
                const std::string nm = set ? selection_set_name(i) : std::string();
                const std::string go = "Select Set " + std::to_string(i) + (nm.empty() ? "" : ": " + nm) + "###selset" + std::to_string(i),
                                  keys = "Alt+" + std::to_string(i);
                if (ImGui::MenuItem(go.c_str(), keys.c_str(), false, set)) (void)recall_selection_set(i);
            }
            ImGui::Separator();
            for (int i = 1; i <= 9; ++i) {
                const std::string st = "Store Set " + std::to_string(i), keys = "Alt+Shift+" + std::to_string(i);
                if (ImGui::MenuItem(st.c_str(), keys.c_str())) (void)store_selection_set(i);
            }
            if (!used.empty() && ImGui::BeginMenu("Name Sets")) { // ADR-1494
                for (const int i : used) {
                    std::string& buf = selection_set_name_edit_[static_cast<std::size_t>(i - 1)];
                    if (ImGui::IsWindowAppearing()) buf = selection_set_name(i);
                    const std::string label = "Set " + std::to_string(i) + "##selsetname" + std::to_string(i);
                    ImGui::SetNextItemWidth(180);
                    if (ImGui::InputText(label.c_str(), &buf, ImGuiInputTextFlags_EnterReturnsTrue) ||
                        ImGui::IsItemDeactivatedAfterEdit())
                        (void)name_selection_set(i, buf);
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        kit::tooltip("Store the selection in a numbered set and select it again later (kept per scene, on this computer)");
        ImGui::Separator();
        if (ImGui::MenuItem("Find in Files...", shortcuts_.label(ShortcutAction::FindInFiles).c_str(), false, project_.has_value()))
            open_find_in_files();
        kit::tooltip("Search every script, scene and text file of the project, and replace in all of them");
        if (ImGui::MenuItem("Undo History", nullptr, show_history_)) show_panel(Panel::History);
        ImGui::Separator();
        if (ImGui::MenuItem("Project Settings...", nullptr, show_project_settings_)) show_panel(Panel::ProjectSettings);
        if (ImGui::MenuItem("Preferences...", nullptr, show_preferences_)) open_preferences();
        ImGui::MenuItem("Input Actions...", nullptr, &show_input_actions_);
        if (ImGui::MenuItem("Code Editor...")) show_code_editor_pref_ = true;
        kit::tooltip("Whether scripts open in Studio's Script Editor or another program (errors in the Console and Problems too)");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Entity")) {
        draw_create_entity_items(kNullEntity);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Assets")) {
        if (ImGui::MenuItem("Asset Store...", nullptr, show_asset_store_)) show_panel(Panel::AssetStore);
        if (ImGui::MenuItem("New Folder...", nullptr, false, db_ != nullptr)) begin_new_folder(asset_folder_);
        if (ImGui::MenuItem("Trash...", nullptr, show_trash_, db_ != nullptr)) show_trash_ = true;
        kit::tooltip("Free models, materials, skies and sounds with their licences, added to this project in one click");
        ImGui::Separator();
        if (ImGui::MenuItem("Reimport All")) (void)reimport_assets();
        if (ImGui::MenuItem("Import Tiled Map...", nullptr, false, editing && db_ != nullptr && !db_->packaged()))
            tiled_popup_ = true;
        kit::tooltip("A Tiled .tmj in this project becomes tile sets and a prefab with one Tilemap per layer");
        if (ImGui::MenuItem("Import Queue...", nullptr, show_import_queue_)) show_panel(Panel::ImportQueue);
        kit::tooltip("Background imports: progress, errors per file, cancel and retry");
        if (ImGui::MenuItem("Asset Audit...", nullptr, show_asset_audit_, db_ != nullptr)) show_panel(Panel::AssetAudit);
        kit::tooltip("What every asset adds to the exported game, and which assets nothing uses");
        if (ImGui::MenuItem("Reference Viewer...", nullptr, show_reference_viewer_, db_ != nullptr)) show_panel(Panel::ReferenceViewer);
        kit::tooltip("A graph of what uses an asset and what it uses; right-click an asset to centre it");
        if (ImGui::MenuItem(baking_lighting() ? "Baking Lighting..." : "Bake Lighting", nullptr, false,
                            editing && project_ && !baking_lighting()))
            if (auto st = start_lighting_bake(); !st.ok()) notify("Bake Lighting: " + st.error().message, true);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Bakes soft light and bounces into the meshes marked Static Lighting.\n"
                              "Cheap at runtime on every device; re-bake after moving them.");
        if (ImGui::MenuItem("New Script", nullptr, false, db_ != nullptr)) {
            if (auto id = create_script(); !id) notify("cannot create script: " + id.error().message, true);
            else if (const auto* rec = db_->find(*id)) (void)open_script(rec->path);
        }
        kit::tooltip("A Luau behaviour with start and update, in the current folder, opened in your code editor");
        if (ImGui::MenuItem("New Material", nullptr, false, db_ != nullptr)) new_material_for_selection();
        if (ImGui::MenuItem("New Surface Shader", nullptr, false, db_ != nullptr)) {
            if (auto id = create_surface_shader(); !id) notify("cannot create shader: " + id.error().message, true);
            else if (show_material_editor_) (void)set_editing_material_shader(*id);
        }
        ImGui::MenuItem("Material Editor", nullptr, &show_material_editor_);
        ImGui::Separator();
        if (ImGui::MenuItem("New Visual Script", nullptr, false, db_ != nullptr)) {
            if (auto id = create_graph(); !id) notify("cannot create visual script: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        if (ImGui::MenuItem("New Material Graph", nullptr, false, db_ != nullptr)) {
            if (auto id = create_material_graph(); !id) notify("cannot create material graph: " + id.error().message, true);
            else {
                if (show_material_editor_) (void)set_editing_material_shader(*id);
                if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
            }
        }
        if (ImGui::MenuItem("New Procedural Graph", nullptr, false, db_ != nullptr)) {
            if (auto id = create_procedural_graph(); !id) notify("cannot create procedural graph: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        if (ImGui::MenuItem("New Particle Graph", nullptr, false, db_ != nullptr)) {
            if (auto id = create_particle_graph(); !id) notify("cannot create particle graph: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        if (ImGui::MenuItem("New Sound Graph", nullptr, false, db_ != nullptr)) {
            if (auto id = create_sound_graph(); !id) notify("cannot create sound graph: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        ImGui::MenuItem("Graph Editor", nullptr, &show_graph_editor_);
        if (ImGui::MenuItem("New Behaviour Tree", nullptr, false, db_ != nullptr)) {
            if (auto id = create_behavior_tree(); !id) notify("cannot create behaviour tree: " + id.error().message, true);
        }
        ImGui::MenuItem("Sequencer", nullptr, &show_sequencer_);
        if (ImGui::MenuItem("New Data Table", nullptr, false, db_ != nullptr))
            if (auto id = create_data_table(); !id) notify("cannot create data table: " + id.error().message, true);
        kit::tooltip("Rows of typed values (CSV) that scripts read by key with data.get");
        if (ImGui::MenuItem("New Curve", nullptr, false, db_ != nullptr))
            if (auto id = create_curve(); !id) notify("cannot create curve: " + id.error().message, true);
        kit::tooltip("A curve of keys that scripts sample by time with curve.eval");
        if (ImGui::MenuItem("Copy Assets Folder Path") && platform_) platform_->set_clipboard(project_->assets_dir().string());
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Command Palette...", shortcuts_.label(ShortcutAction::CommandPalette).c_str())) open_command_palette();
        if (ImGui::BeginMenu("Interface Size")) {
            for (const UiScaleChoice& c : kUiScales) {
                const std::string label = std::format("{}  ({:.0f} %)", c.name, static_cast<double>(c.scale) * 100.0);
                if (ImGui::MenuItem(label.c_str(), nullptr, std::abs(ui_scale_ - c.scale) < 1e-3f)) set_ui_scale(c.scale);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Bigger", shortcuts_.label(ShortcutAction::ZoomIn).c_str())) step_ui_scale(1);
            if (ImGui::MenuItem("Smaller", shortcuts_.label(ShortcutAction::ZoomOut).c_str())) step_ui_scale(-1);
            if (ImGui::MenuItem("Default Size", shortcuts_.label(ShortcutAction::ZoomReset).c_str())) step_ui_scale(0);
            ImGui::EndMenu();
        }
        kit::tooltip("Make all text and buttons bigger or smaller");
        if (ImGui::BeginMenu("Theme")) { // ADR-1066
            if (ImGui::MenuItem("Dark", nullptr, theme_ == Theme::Dark)) set_theme(Theme::Dark);
            if (ImGui::MenuItem("High Contrast", nullptr, theme_ == Theme::HighContrast)) set_theme(Theme::HighContrast);
            kit::tooltip("Black panels, white text and outlines, and yellow selection and focus for low vision or bright rooms");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Redraw")) { // ADR-0503
            if (ImGui::MenuItem("Only When Needed", nullptr, redraw_mode_ == RedrawMode::WhenNeeded)) set_redraw_mode(RedrawMode::WhenNeeded);
            kit::tooltip("Draw while something moves or you are working; otherwise wait for input. Uses far less CPU, GPU and remote-desktop bandwidth. In the background the Studio runs at 10 fps");
            if (ImGui::MenuItem("Always", nullptr, redraw_mode_ == RedrawMode::Always)) set_redraw_mode(RedrawMode::Always);
            kit::tooltip("Draw every frame at the display rate, even when nothing changes");
            ImGui::Separator();
            if (const char* why = continuous_frame_reason()) ImGui::TextDisabled("Drawing continuously: %s", why);
            else ImGui::TextDisabled("Idle: waiting for input");
            ImGui::EndMenu();
        }
        ImGui::Separator();
        ImGui::MenuItem("Icons", nullptr, &show_icons_);
        ImGui::MenuItem("Physics Colliders", nullptr, &show_colliders_);
        ImGui::MenuItem("Navigation Mesh", nullptr, &show_navmesh_);
        ImGui::MenuItem("Traffic Lanes", nullptr, &show_traffic_);
        ImGui::MenuItem("Bounds", nullptr, &show_bounds_);
        ImGui::MenuItem("IK and Foot Placement", nullptr, &show_ik_);
        if (bool live = ik_posing_enabled_; ImGui::MenuItem("IK Posing in Edit Mode", nullptr, &live)) set_ik_posing_enabled(live);
        ImGui::MenuItem("Bones", nullptr, &show_bones_);
        if (ImGui::BeginMenu("Effect Preview")) { // ADR-0484: particles simulate while editing
            if (ImGui::MenuItem("Selected Effect", nullptr, effect_preview_mode_ == EffectPreview::Selected)) set_effect_preview(EffectPreview::Selected);
            if (ImGui::MenuItem("All Effects", nullptr, effect_preview_mode_ == EffectPreview::All)) set_effect_preview(EffectPreview::All);
            if (ImGui::MenuItem("Off", nullptr, effect_preview_mode_ == EffectPreview::Off)) set_effect_preview(EffectPreview::Off);
            ImGui::EndMenu();
        }
        ImGui::MenuItem("Skin Weights", nullptr, &show_weights_);
        kit::tooltip("IK chains and targets; in play, foot probes, ground points and locked feet");
        ImGui::MenuItem("UI Demo Window", nullptr, &show_demo_);
        if (ImGui::BeginMenu("Rendering Quality")) {
            if (ImGui::MenuItem("Auto", nullptr, quality_auto_) && !quality_auto_)
                if (auto st = set_quality_auto(); !st.ok()) notify("could not save quality: " + st.error().message, true);
            for (auto tier : {render::QualityTier::Low, render::QualityTier::Medium, render::QualityTier::High,
                              render::QualityTier::Ultra}) {
                const std::string label(render::quality_tier_label(tier));
                if (ImGui::MenuItem(label.c_str(), nullptr, !quality_auto_ && quality_ == tier) && (quality_auto_ || quality_ != tier))
                    if (auto st = set_quality(tier); !st.ok()) notify("could not save quality: " + st.error().message, true);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Texture Preview", project_.has_value())) { // ADR-0501
            static constexpr std::pair<const char*, const char*> kModes[] = {
                {"Cooked (Editor)", "off"}, {"As Shipped: Desktop", "desktop"}};
            for (const auto& [label, mode] : kModes)
                if (ImGui::MenuItem(label, nullptr, texture_preview_ == mode) && texture_preview_ != mode)
                    if (auto st = set_texture_preview(mode); !st.ok()) notify("texture preview: " + st.error().message, true);
            ImGui::EndMenu();
        }
        kit::tooltip("Sample the textures an export for that platform ships (block-compressed, same GPU memory); saved in the project");
        if (ImGui::BeginMenu("View Mode")) { // ADR-0567
            using DV = render::DebugView;
            static constexpr std::pair<const char*, DV> kViews[] = {
                {"Lit", DV::None},          {"Base Colour", DV::BaseColor}, {"Normals", DV::Normals},
                {"Roughness", DV::Roughness}, {"Metallic", DV::Metallic},   {"Lighting Only", DV::LightingOnly},
                {"Overdraw", DV::Overdraw}, {"Wireframe", DV::Wireframe},       {"LOD Colouring", DV::Lod},
            {"Texel Density", DV::TexelDensity}};
            for (const auto& [label, v] : kViews)
                if (ImGui::MenuItem(label, nullptr, debug_view_ == v && !reference_view_)) {
                    set_reference_view(false);
                    set_debug_view(v);
                }
            if (ImGui::MenuItem("Path Traced (Reference)", nullptr, reference_view_)) set_reference_view(!reference_view_);
            kit::tooltip("Ground truth (ADR-2431): the scene through the GPU path tracer from the editor camera, refining while "
                         "the view is still. Perspective, Edit mode only; slow on software GPUs");
            if (ImGui::MenuItem("Denoise Path Traced View", nullptr, reference_denoise_)) set_reference_view_denoise(!reference_denoise_);
            kit::tooltip("ADR-2443: filter the path-traced view with the variance-guided denoiser (CPU), refreshed at 4, 8 ... 64 "
                         "samples and every 64 after. Smooth but biased: contact shadows and reflections blur");
            if (ImGui::BeginMenu("Texel Density Target")) { // ADR-1061
                for (const float t : {128.0f, 256.0f, 512.0f, 1024.0f, 2048.0f})
                    if (ImGui::MenuItem(std::format("{:.0f} texels per metre", static_cast<double>(t)).c_str(), nullptr,
                                        texel_density_target_ == t)) {
                        set_texel_density_target(t);
                        set_debug_view(render::DebugView::TexelDensity);
                    }
                ImGui::EndMenu();
            }
            kit::tooltip("The density the Texel Density view shows green: 512 suits first-person games, 256 third-person");
            ImGui::EndMenu();
        }
        kit::tooltip("Show one input of the lighting, the triangle edges or each mesh's level of detail instead of the lit image "
                     "(editor only, never saved)");
        if (ImGui::MenuItem("Overdraw View", nullptr, debug_view_ == render::DebugView::Overdraw))
            set_debug_view(debug_view_ == render::DebugView::Overdraw ? render::DebugView::None : render::DebugView::Overdraw);
        ImGui::EndMenu();
    }
    draw_window_menu();
    if (ImGui::BeginMenu("Plugins")) {
        draw_plugin_menu_items();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Play")) {
        if (ImGui::MenuItem(editing ? "Play" : "Resume", editing ? shortcuts_.label(ShortcutAction::PlayStop).c_str() : nullptr, false, play_state_ != PlayState::Playing)) play();
        if (ImGui::MenuItem("Play From Here", nullptr, false, editing)) (void)play_from_here();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Start with the player where the viewport camera is looking");
        if (ImGui::MenuItem("Pause", nullptr, false, play_state_ == PlayState::Playing)) pause();
        if (ImGui::MenuItem("Step Frame", shortcuts_.label(ShortcutAction::StepFrame).c_str(), false, can_step_frame())) (void)step_frame();
        if (ImGui::BeginMenu("Time Scale")) {
            constexpr float kScales[] = {0.1f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f};
            for (const float k : kScales)
                if (ImGui::MenuItem(std::format("{}x", k).c_str(), nullptr, play_time_scale_ == k)) set_play_time_scale(k);
            ImGui::Separator();
            ImGui::TextDisabled("Offline play only; hosting runs at 1x");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Language", project_.has_value())) { // ADR-0561
            const std::string& def = project_->settings().default_locale;
            const auto pick = [this](std::string code) {
                if (!set_play_locale(code)) notify("the running game has no string table for '" + code + "'", true);
            };
            if (ImGui::MenuItem(std::format("Project Default ({})", def).c_str(), nullptr, play_locale_.empty())) pick({});
            const auto locales = project_locales();
            for (const auto& code : locales)
                if (code != def && ImGui::MenuItem(code.c_str(), nullptr, play_locale_ == code)) pick(code);
            ImGui::Separator();
            if (ImGui::MenuItem("Pseudo-Localization", nullptr, play_locale_ == gameui::kPseudoLocale, !locales.empty()))
                pick(std::string(gameui::kPseudoLocale));
            kit::tooltip("Accented text, about 30% longer and in [brackets]: plain text is hard-coded, cut-off brackets are clipped");
            if (locales.empty()) ImGui::TextDisabled("No string tables in assets/localization yet");
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Stop", shortcuts_.label(ShortcutAction::PlayStop).c_str(), false, !editing)) stop();
        ImGui::Separator();
        if (ImGui::MenuItem("Play as Host", nullptr, false, editing && project_.has_value())) play_host();
        if (ImGui::BeginMenu("Network Mode", editing)) {
            NetPlaySettings s = net_settings_;
            if (ImGui::MenuItem("Offline", nullptr, s.mode == NetPlaySettings::Mode::Offline)) s.mode = NetPlaySettings::Mode::Offline;
            if (ImGui::MenuItem("Host (listen server)", nullptr, s.mode == NetPlaySettings::Mode::Host)) s.mode = NetPlaySettings::Mode::Host;
            (void)set_net_settings(s);
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Network Settings...")) show_network_ = true;
        ImGui::Separator();
        if (ImGui::MenuItem("Record Capture", nullptr, false, editing && project_.has_value())) record();
        const auto list = captures();
        if (ImGui::MenuItem("Replay Last Capture", nullptr, false, !list.empty() && !recording()))
            if (auto st = replay(list.front()); !st.ok()) notify("cannot replay: " + st.error().message, true);
        if (ImGui::BeginMenu("Replay Capture", !list.empty() && !recording())) {
            for (const auto& c : list)
                if (ImGui::MenuItem(c.filename().string().c_str()))
                    if (auto st = replay(c); !st.ok()) notify("cannot replay: " + st.error().message, true);
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Copy Captures Folder Path", nullptr, false, project_.has_value() && platform_ != nullptr) &&
            project_.has_value() && platform_ != nullptr)
            platform_->set_clipboard((project_->root() / ".gamut" / "captures").string());
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        draw_help_menu_items();
        ImGui::Separator();
        if (ImGui::MenuItem("Command Palette", shortcuts_.label(ShortcutAction::CommandPalette).c_str())) open_command_palette();
        ImGui::Separator();
        if (ImGui::MenuItem("Report a Problem (Diagnostics Bundle)...", nullptr, false, !creating_bundle()))
            open_diagnostics_dialog();
        if (ImGui::MenuItem("Copy Diagnostics Folder Path", nullptr, false, platform_ != nullptr) && platform_)
            platform_->set_clipboard(diagnostics_dir().string());
        if (safe_mode_) {
            if (ImGui::MenuItem("Restart Normally", nullptr, false, !dirty()))
                if (auto st = reopen_normally(); !st.ok()) notify("cannot restart normally: " + st.error().message, true);
        } else if (ImGui::MenuItem("Reopen in Safe Mode", nullptr, false, !dirty() && play_state_ == PlayState::Editing)) {
            const fs::Path root = project_->root();
            close_project();
            if (auto st = open_project_safe(root); !st.ok()) notify("cannot reopen in safe mode: " + st.error().message, true);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("About Gamut Studio")) open_about_dialog();
        ImGui::EndMenu();
    }
    draw_workspace_bar();
    ImGui::EndMainMenuBar();
}

void Editor::draw_toolbar() {
    // Under the menu: file actions on the left, play controls centred, play state and the
    // command search on the right. Every control is an icon button with a tooltip naming its
    // shortcut, so the bar stays compact without hiding what anything does.
    namespace tk = ui::tokens;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
    const float pad = tk::kSpace2;
    const float h = ImGui::GetFrameHeight() + pad * 2.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(tk::kSpace3, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(tk::kSpace2, tk::kSpace2));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tk::kSurfaceBase);
    if (ImGui::BeginViewportSideBar("##toolbar", vp, ImGuiDir_Up, h, flags)) {
        const bool editing = play_state_ == PlayState::Editing;
        const float side = ImGui::GetFrameHeight();
        const float gap = ImGui::GetStyle().ItemSpacing.x;

        // Left: save, undo, redo.
        const std::string save_tip = !project_ ? std::string("Save Scene (Ctrl+S) - open a project first")
                                     : !editing ? std::string("Save Scene (Ctrl+S) - stop play mode first")
                                     : dirty()  ? std::format("Save {} (Ctrl+S) - unsaved changes", scene_path_.empty() ? "scene" : scene_path_)
                                                : std::string("Save Scene (Ctrl+S) - no unsaved changes");
        if (kit::icon_button("save", kit::Icon::Save, save_tip.c_str(), false, project_.has_value() && editing,
                             dirty() ? tk::kAccent : tk::kText)) {
            if (scene_path_.empty()) show_save_as_ = true;
            else if (auto st = save_scene(); !st.ok()) notify(st.error().message, true);
        }
        ImGui::SameLine();
        const auto* nu = undo_.next_undo();
        const auto* nr = undo_.next_redo();
        const std::string undo_tip = nu ? std::format("Undo {} (Ctrl+Z)", nu->label) : std::string("Nothing to undo (Ctrl+Z)");
        const std::string redo_tip = nr ? std::format("Redo {} (Ctrl+Y)", nr->label) : std::string("Nothing to redo (Ctrl+Y)");
        if (kit::icon_button("undo", kit::Icon::Undo, undo_tip.c_str(), false, editing && nu != nullptr)) undo();
        ImGui::SameLine();
        if (kit::icon_button("redo", kit::Icon::Redo, redo_tip.c_str(), false, editing && nr != nullptr)) redo();
        ImGui::SameLine(0, tk::kSpace4);
        if (kit::icon_button("export", kit::Icon::Export,
                             exporting() ? "Exporting the game..." : "Export Game: build a folder with your game that runs without Gamut",
                             false, editing && project_.has_value() && !exporting()))
            open_export_dialog();
        kit::mark_anchor("toolbar.export");
        // Quick Add (Unreal's toolbar "+"): the Hierarchy's create menu, reachable from any workspace.
        ImGui::SameLine(0, tk::kSpace4);
        if (kit::icon_text_button("Add##toolbar", kit::Icon::Plus, false, editing && project_.has_value())) ImGui::OpenPopup("##tbadd");
        kit::mark_anchor("toolbar.add");
        kit::tooltip("Quick Add: place a shape, light, camera, sprite, terrain or ready-made object in the scene");
        if (ImGui::BeginPopup("##tbadd")) {
            draw_create_entity_items(kNullEntity);
            ImGui::EndPopup();
        }
        ImGui::SameLine(0, tk::kSpace4);
        draw_collab_toolbar(); // ADR-2607

        // Centre: play, pause, stop, record.
        const float group_w = side * 5.0f + gap * 4.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + tk::kSpace6, (ImGui::GetWindowWidth() - group_w) * 0.5f));
        const bool host = net_settings_.mode == NetPlaySettings::Mode::Host;
        if (editing) {
            if (kit::icon_button("play", kit::Icon::Play, host ? "Play as a listen server (Ctrl+P) - Play > Network Mode" : "Play (Ctrl+P)",
                                 false, true, tk::kSuccess))
                play();
        } else if (play_state_ == PlayState::Paused) {
            if (kit::icon_button("resume", kit::Icon::Play, "Resume", false, true, tk::kSuccess)) play();
        } else {
            kit::icon_button("playing", kit::Icon::Play, "Playing - edits made now are temporary", true, true);
        }
        kit::mark_anchor("toolbar.play");
        ImGui::SameLine();
        if (kit::icon_button("pause", kit::Icon::Pause, "Pause", play_state_ == PlayState::Paused, play_state_ == PlayState::Playing))
            pause();
        ImGui::SameLine();
        if (kit::icon_button("step", kit::Icon::Step, "Step one frame while paused (F6)", false, can_step_frame()))
            (void)step_frame();
        kit::mark_anchor("toolbar.step");
        ImGui::SameLine();
        if (kit::icon_button("stop", kit::Icon::Stop, "Stop and restore the edited scene (Ctrl+P)", false, !editing,
                             tk::kDanger))
            stop();
        kit::mark_anchor("toolbar.stop");
        ImGui::SameLine();
        if (kit::icon_button("record", kit::Icon::Record,
                             recording() ? "Recording input for a deterministic replay"
                                         : "Play while recording input for a deterministic replay (Play > Replay Capture)",
                             recording(), editing && project_.has_value(), tk::kDanger))
            record();

        // Right of the play group: what the session is doing.
        ImGui::SameLine(0, tk::kSpace4);
        if (play_server_) {
            const auto d = play_server_->diagnostics();
            kit::pill(std::format("Host - {} players", d.clients + 1), ui::Tone::Info);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%u players, %.1f kbps out - click for Window > Network", d.clients + 1, static_cast<double>(d.send_kbps));
            if (ImGui::IsItemClicked()) show_network_ = true;
            if (!play_clients_.empty()) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(130);
                if (ImGui::BeginCombo("##viewpeer", peer_label(view_peer_).c_str())) {
                    for (std::size_t i = 0; i <= play_clients_.size(); ++i)
                        if (ImGui::Selectable(std::format("{}  (Ctrl+{})", peer_label(i), i + 1).c_str(), view_peer_ == i)) set_view_peer(i);
                    ImGui::EndCombo();
                }
                kit::tooltip("Which player the viewport shows and the keyboard drives");
            }
        } else if (recording()) {
            kit::pill("Recording", ui::Tone::Danger);
        } else if (replay_ && !replay_result_.empty()) {
            kit::pill(replay_diverged_ ? "Replay diverged" : "Replay matched", replay_diverged_ ? ui::Tone::Warning : ui::Tone::Success);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", replay_result_.c_str());
        } else if (replay_) {
            kit::pill(std::format("Replaying {}/{}", replay_->frame(), replay_capture_ ? replay_capture_->frames.size() : std::size_t{0}),
                      ui::Tone::Info);
        } else if (play_state_ == PlayState::Playing) {
            kit::pill("Playing", ui::Tone::Success);
        } else if (play_state_ == PlayState::Paused) {
            kit::pill("Paused", ui::Tone::Warning);
        }
        if (effective_play_time_scale() != 1.0f && !editing) {
            ImGui::SameLine();
            kit::pill(std::format("{}x time", effective_play_time_scale()), ui::Tone::Info);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Game time runs at %.2fx - Play > Time Scale", static_cast<double>(effective_play_time_scale()));
            if (ImGui::IsItemClicked()) set_play_time_scale(1.0f);
        }
        if (!play_locale_.empty()) { // ADR-0561
            ImGui::SameLine();
            const bool pseudo = play_locale_ == gameui::kPseudoLocale;
            kit::pill(pseudo ? std::string("Pseudo text") : "Language: " + play_locale_, ui::Tone::Info);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Play runs in this language - Play > Language. Click for the project default");
            if (ImGui::IsItemClicked()) (void)set_play_locale({});
        }

        // Far right: quality and the experience level; the command search is in the menu bar.
        draw_session_controls(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x);
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

void Editor::draw_status_bar() {
    // Project and scene on the left (with an unsaved-changes marker), the latest notification in
    // the middle, problem counts (click: Console) and performance on the right.
    namespace tk = ui::tokens;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
    const float line = ImGui::GetTextLineHeight();
    const float h = line + tk::kSpace2 * 2.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(tk::kSpace3, tk::kSpace2));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(tk::kSpace2, 0));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tk::kSurfaceBase);
    if (ImGui::BeginViewportSideBar("##statusbar", vp, ImGuiDir_Down, h, flags)) {
        const auto sep = [] {
            ImGui::SameLine(0, tk::kSpace4);
            ImGui::TextColored(tk::kBorder, "|");
            ImGui::SameLine(0, tk::kSpace4);
        };
        if (project_) {
            kit::icon(kit::Icon::Folder);
            ImGui::SameLine();
            ImGui::TextUnformatted(project_->settings().name.c_str());
            sep();
        }
        kit::icon(kit::Icon::Scene, tk::kAccent);
        ImGui::SameLine();
        ImGui::TextUnformatted(scene_path_.empty() ? "Untitled scene" : scene_path_.c_str());
        ImGui::SameLine();
        if (dirty()) {
            ImGui::TextColored(tk::kWarning, "  Unsaved");
            kit::tooltip("This scene has unsaved changes (Ctrl+S saves)");
        } else if (!scene_path_.empty()) {
            ImGui::TextColored(tk::kTextMuted, "  Saved");
        }
        sep();
        ImGui::TextColored(tk::kTextMuted, "%zu entities", active_scene().size());
        // Selection size, and the distance between two selected objects (ADR-1259).
        if (!selection_.empty() && play_state_ == PlayState::Editing)
            if (const std::string measure = selection_measure_label(); !measure.empty()) {
                sep();
                ImGui::TextColored(tk::kTextMuted, "%s", measure.c_str());
                kit::tooltip("World size of the selection's bounds; with two objects selected, the distance between their pivots");
            }
        // Imports, checks, bakes, exports, tests, and VCS jobs (ADR-1147).
        if (const std::vector<BackgroundTask> tasks = background_tasks(); !tasks.empty() || !finished_tasks_.empty()) {
            sep();
            draw_background_tasks_button(tasks);
        }
        // The latest notification, then dimmed; click for the history (ADR-1148).
        if (!notifications_.empty()) {
            sep();
            draw_notifications_button();
        }

        // Right-aligned: errors, warnings, fps.
        const ConsoleCounts cc = console_counts();
        const std::string errs = std::format("{}", cc.errors);
        const std::string warns = std::format("{}", cc.warnings);
        const std::string perf = fps_ > 0 && fps_ < 1.0f ? std::format("{:.1f} s/frame", 1.0 / static_cast<double>(fps_))
                                                         : std::format("{:.0f} fps", static_cast<double>(fps_));
        // Failing project tests count as errors (ADR-1057).
        const std::size_t problem_errors = (problems_ ? problems_->errors() : 0) + test_problems_.size();
        const std::size_t problem_count = (problems_ ? problems_->diagnostics.size() : 0) + test_problems_.size();
        std::string probs = "Not checked";
        if (problem_count > 0) probs = std::format("{} problem{}", problem_count, problem_count == 1 ? "" : "s");
        else if (!problems_ && checking_project()) probs = "Checking...";
        else if (problems_) probs = "No problems";
        const float right = line * 3 + ImGui::CalcTextSize(errs.c_str()).x + ImGui::CalcTextSize(warns.c_str()).x +
                            ImGui::CalcTextSize(probs.c_str()).x + ImGui::CalcTextSize(perf.c_str()).x + tk::kSpace4 * 5 +
                            tk::kSpace2 * 3;
        const float x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - right;
        ImGui::SameLine();
        if (ImGui::GetCursorPosX() < x) ImGui::SetCursorPosX(x);
        const auto counter = [&](const char* id, kit::Icon ic, const std::string& n, ImVec4 col, const char* tip,
                                 Panel target = Panel::Console) {
            ImGui::PushID(id);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            ImGui::BeginGroup();
            kit::icon(ic, col);
            ImGui::SameLine();
            ImGui::TextColored(col, "%s", n.c_str());
            ImGui::EndGroup();
            const ImVec2 sz = ImGui::GetItemRectSize();
            ImGui::SetCursorScreenPos(p0);
            if (ImGui::InvisibleButton("##hit", sz)) {
                if (target == Panel::Console) focus_console();
                else show_panel(target);
            }
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            kit::tooltip(tip);
            ImGui::PopID();
        };
        ImVec4 prob_col = tk::kTextMuted;
        if (problem_errors) prob_col = tk::kDanger;
        else if (problem_count) prob_col = tk::kWarning;
        else if (problems_) prob_col = tk::kSuccess;
        counter("problems", problems_ && problem_count == 0 ? kit::Icon::Check : kit::Icon::Problems, probs, prob_col,
                "Problems found in the project's scenes, scripts and assets, and failing tests - click to see them", Panel::Problems);
        ImGui::SameLine(0, tk::kSpace4);
        counter("errors", kit::Icon::Error, errs, cc.errors ? tk::kDanger : tk::kTextMuted, "Errors in the Console - click to open it");
        ImGui::SameLine(0, tk::kSpace4);
        counter("warnings", kit::Icon::Warning, warns, cc.warnings ? tk::kWarning : tk::kTextMuted,
                "Warnings in the Console - click to open it");
        ImGui::SameLine(0, tk::kSpace4);
        ImGui::TextColored(tk::kTextMuted, "%s", perf.c_str());
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

// ---- viewport -----------------------------------------------------------------------------------

void Editor::draw_viewport() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    if (focus_viewport_) {
        ImGui::SetNextWindowFocus(); // Play hands keyboard input to the game
        focus_viewport_ = false;
    }
    const bool open = ImGui::Begin(kViewportWindow, nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!open) {
        ImGui::End();
        return;
    }
    draw_prefab_stage_bar(); // prefab mode (ADR-0577): breadcrumb, Save and Back above the view
    // A tool bar above the image holds the gizmo strip (Edit mode) and the render summary, so
    // neither covers the game's own HUD in the corners of the view (ADR-0402). It stays in Play
    // too, so the game sees the same aspect ratio in both modes.
    ImVec2 avail = ImGui::GetContentRegionAvail();
    const float band = viewport_bar_height();
    const ImVec2 bar_origin = ImGui::GetCursorScreenPos();
    {
        namespace tk = ui::tokens;
        ImDrawList* bdl = ImGui::GetWindowDrawList();
        bdl->AddRectFilled(bar_origin, ImVec2(bar_origin.x + avail.x, bar_origin.y + band), ImGui::GetColorU32(tk::kSurfaceBase));
        bdl->AddLine(ImVec2(bar_origin.x, bar_origin.y + band - 1.0f), ImVec2(bar_origin.x + avail.x, bar_origin.y + band - 1.0f),
                     ImGui::GetColorU32(tk::kBorder));
    }
    ImGui::SetCursorScreenPos(ImVec2(bar_origin.x, bar_origin.y + band));
    avail.y = std::max(1.0f, avail.y - band);
    const float scale = ImGui::GetIO().DisplayFramebufferScale.x;
    const auto w = static_cast<std::uint32_t>(std::max(1.0f, avail.x * scale));
    const auto h = static_cast<std::uint32_t>(std::max(1.0f, avail.y * scale));
    // The texture is sized here (before ImGui::Image references it) and drawn in render().
    // While playing, a game view size letterboxes the panel or renders a fixed resolution.
    const bool sized = game_view_sized();
    const float panel_w = forced_w_ ? static_cast<float>(forced_w_) : static_cast<float>(w);
    const float panel_h = forced_h_ ? static_cast<float>(forced_h_) : static_cast<float>(h);
    const GameViewFit fit = sized ? fit_game_view(current_game_view_size(), panel_w, panel_h) : GameViewFit{};
    Status vst = sized ? ensure_viewport(fit.render_w, fit.render_h)
                       : (forced_w_ ? ensure_viewport(forced_w_, forced_h_) : ensure_viewport(w, h));
    if (!vst.ok()) notify("viewport: " + vst.error().message, true);
    if (viewport_tex_) {
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImVec2 img_origin = origin, img_size = avail;
        if (sized) {
            const float kx = avail.x / std::max(panel_w, 1.0f), ky = avail.y / std::max(panel_h, 1.0f);
            img_origin = ImVec2(std::floor(origin.x + fit.x * kx), std::floor(origin.y + fit.y * ky));
            img_size = ImVec2(std::max(1.0f, fit.w * kx), std::max(1.0f, fit.h * ky));
            ImGui::GetWindowDrawList()->AddRectFilled(origin, ImVec2(origin.x + avail.x, origin.y + avail.y), IM_COL32(0, 0, 0, 255));
            ImGui::SetCursorScreenPos(img_origin);
        }
        ImGui::Image(ImTextureRef(ui::UiContext::texture_id(viewport_tex_)), img_size);
        const bool hovered = ImGui::IsItemHovered();
        if (sized) draw_device_frame({img_origin.x, img_origin.y}, {img_size.x, img_size.y}); // ADR-1155
        viewport_focused_ = ImGui::IsWindowFocused();
        if (input_) {
            const float fb = ImGui::GetIO().DisplayFramebufferScale.x;
            input_->set_mouse_origin({img_origin.x * fb, img_origin.y * fb});
            // The game reads mouse positions in its own pixels, also when the image is scaled to fit.
            const float sx = static_cast<float>(viewport_w_) / std::max(img_size.x * fb, 1.0f);
            const float sy = static_cast<float>(viewport_h_) / std::max(img_size.y * fb, 1.0f);
            input_->set_mouse_scale(sized ? math::Vec2{sx, sy} : math::Vec2{1.0f, 1.0f});
        }
        // Accept model drops.
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                const ImVec2 m = ImGui::GetMousePos();
                (void)drop_asset_in_viewport(id, -1, math::Vec2{m.x - img_origin.x, m.y - img_origin.y}, {img_size.x, img_size.y});
            }
            ImGui::EndDragDropTarget();
        }
        // Overlay: view mode and render stats on a translucent backdrop, below the gizmo strip.
        {
            namespace tk = ui::tokens;
            const bool two_d = runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD;
            const std::string tier(render::quality_tier_label(quality_));
            const auto& rs = render_stats();
            std::vector<std::string> lines;
            lines.push_back(std::format("{} {}  |  {} quality  |  {} meshes ({} draws, {:.1f}k tris, {} at LOD, {:.1f}k shadow tris)  {} sprites  {} lights",
                                        two_d ? "2D" : "3D", play_state_ == PlayState::Editing ? "editor camera" : "game camera", tier,
                                        last_view_stats_.extract.meshes, rs.main_batches, static_cast<double>(rs.triangles) / 1000.0,
                                        rs.lod_draws, static_cast<double>(rs.shadow_triangles) / 1000.0, last_view_stats_.sprites,
                                        last_view_stats_.extract.lights));
            if (!two_d && rs.temporal_upscale)
                lines.push_back(std::format("temporal upscale from {}x{}", rs.render_width, rs.render_height));
            // Shading cost apart from geometry: alpha tests, project shaders and blended layers.
            if (!two_d && (rs.alpha_tested_draws > 0 || rs.surface_shader_draws > 0 || rs.transparent_draws > 0))
                lines.push_back(std::format("shading: {} alpha-tested, {} surface-shader, {} blended ({:.1f}k tris)", rs.alpha_tested_draws,
                                            rs.surface_shader_draws, rs.transparent_draws,
                                            static_cast<double>(rs.transparent_triangles) / 1000.0));
            // Rendering-path diagnostics (ADR-0103): what runs below the Ultra reference and why.
            if (!two_d) {
                // Compact: the quality tier is already on the first line, so only other reasons are named.
                std::string reduced;
                for (const auto& f : view_->renderer().path_report().features) {
                    using render::PathReason, render::PathState;
                    const bool lowered = f.state == PathState::Reduced ||
                                         (f.state == PathState::Off && (f.reason == PathReason::QualityTier || f.reason == PathReason::Setting ||
                                                                        f.reason == PathReason::Budget || f.reason == PathReason::Unsupported));
                    if (!lowered) continue;
                    if (!reduced.empty()) reduced += ", ";
                    reduced += f.name;
                    if (f.state == PathState::Off) reduced += " off";
                    if (f.reason != PathReason::QualityTier) reduced += std::format(" ({})", render::path_reason_name(f.reason));
                }
                if (!reduced.empty()) lines.push_back("below ultra: " + reduced);
            }
            if (!two_d && debug_view_ == render::DebugView::Overdraw)
                lines.push_back("overdraw view: layers per pixel, black 0  blue 1  green 2  yellow 3  orange 4  red 5-7  white 8+");
            if (!two_d && debug_view_ == render::DebugView::Lod)
                lines.push_back("LOD colouring: level drawn, white 0  red 1  green 2  blue 3  yellow 4  magenta 5  cyan 6+");
            if (!two_d && debug_view_ == render::DebugView::TexelDensity)
                lines.push_back(std::format("texel density: {:.0f} texels/m green, blue below half, red above twice, grey untextured",
                                            static_cast<double>(view_->renderer().settings().texel_density_target)));
            // A one-line summary sits in the top-right corner, away from the gizmo strip (top left)
            // and the game's own HUD and control hints (along the bottom); hovering it opens every
            // line above (Unity's Stats and Godot's View Information overlays work the same way).
            std::string tier_label = tier;
            if (!tier_label.empty()) tier_label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(tier_label[0])));
            std::string summary = std::format("{}  {}  ·  {} draws  ·  {:.1f}k tris", two_d ? "2D" : "3D", tier_label,
                                              rs.main_batches, static_cast<double>(rs.triangles) / 1000.0);
            if (two_d || last_view_stats_.sprites > 0) summary += std::format("  ·  {} sprites", last_view_stats_.sprites);
            if (reference_view_active()) {
                const std::string& why = reference_view_status();
                summary += why.empty() ? std::format("  ·  path traced, {} / {} samples", reference_view_samples(), kReferenceMaxSamples)
                                       : "  ·  path traced: " + why;
            } else if (!two_d && debug_view_ != render::DebugView::None)
                summary += std::format("  ·  {} view", render::debug_view_name(debug_view_));
            const float lh = ImGui::GetTextLineHeight();
            const float pad = tk::kSpace3;
            const ImVec2 s_size = ImGui::CalcTextSize(summary.c_str());
            const float pill_h = lh + tk::kSpace2 * 2.0f;
            const float pill_y = bar_origin.y + (band - pill_h) * 0.5f;
            const ImVec2 s1(origin.x + avail.x - pad, pill_y + pill_h);
            const float left_tools = (play_state_ == PlayState::Editing ? gizmo_strip_width() : 0.0f) + game_view_picker_width();
            const ImVec2 s0(std::max(origin.x + pad + left_tools, s1.x - s_size.x - pad * 2.0f), pill_y);
            const bool corner_hovered = ImGui::IsMouseHoveringRect(s0, s1);
            const bool show_all = debug_view_ == render::DebugView::Overdraw || debug_view_ == render::DebugView::Lod ||
                                  debug_view_ == render::DebugView::TexelDensity || corner_hovered;
            // While playing, the game's own HUD owns the corners (score, lives, health bars): the
            // summary appears only when the pointer is in that corner (ADR-0397).
            // ADR-0402 moved the summary into the tool bar above the image, so it is shown in Play too.
            const bool hide_summary = false;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->PushClipRect(bar_origin, ImVec2(origin.x + avail.x, origin.y + avail.y), true);
            if (!hide_summary) {
                dl->AddRectFilled(s0, s1, ImGui::GetColorU32(ui::with_alpha(tk::kSurfaceBase, show_all ? 0.85f : 0.55f)), 999.0f);
                dl->AddText(ImVec2(s0.x + pad, s0.y + tk::kSpace2), ImGui::GetColorU32(show_all ? tk::kText : tk::kTextMuted),
                            summary.c_str());
            }
            if (show_all) {
                float tw = 0;
                for (const auto& l : lines) tw = std::max(tw, ImGui::CalcTextSize(l.c_str()).x);
                const float box_h = lh * static_cast<float>(lines.size()) + tk::kSpace2 * 2.0f;
                const ImVec2 b1(s1.x, s1.y + tk::kSpace2 + box_h);
                const ImVec2 b0(std::max(origin.x + pad, b1.x - std::min(tw, avail.x - pad * 4.0f) - pad * 2.0f), s1.y + tk::kSpace2);
                dl->AddRectFilled(b0, b1, ImGui::GetColorU32(ui::with_alpha(tk::kSurfaceBase, 0.85f)), tk::kRadius);
                for (std::size_t i = 0; i < lines.size(); ++i)
                    dl->AddText(ImVec2(b0.x + pad, b0.y + tk::kSpace2 + lh * static_cast<float>(i)), ImGui::GetColorU32(tk::kTextMuted),
                                lines[i].c_str());
            }
            dl->PopClipRect();
        }
        draw_viewport_icons({origin.x, origin.y}, {avail.x, avail.y});
        draw_effect_preview_overlay({origin.x, origin.y}, {avail.x, avail.y});
        const bool two_d = runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD;
        // The tile tool owns plain left clicks while a tilemap is selected in a 2D scene.
        // The terrain tool does the same while a terrain is selected in a 3D scene.
        const bool painting = ((tile_tool_ && two_d && !tile_target().is_null()) ||
                               (terrain_tool_ && !two_d && !terrain_target().is_null()) ||
                               (hair_brush_tool_ && !two_d && !hair_brush_target().is_null())) &&
                              !ImGui::GetIO().KeyAlt;
        // The transform gizmo takes clicks on its handles before camera navigation and picking.
        // A joint handle (ADR-1519) or spline point (ADR-1520) under the pointer wins over the
        // transform gizmo: the anchor usually sits on the pivot, a hinge axis or a point on an arrow.
        bool joint_hot = joint_drag_.has_value() || spline_drag_.has_value();
        if (!joint_hot && hovered && !painting && !gizmo_dragging() && play_state_ == PlayState::Editing) {
            const ImVec2 mp = ImGui::GetIO().MousePos;
            joint_hot = joint_gizmo_hover({mp.x - origin.x, mp.y - origin.y}, {avail.x, avail.y}) != joint_gizmo::Part::None ||
                        spline_point_hover({mp.x - origin.x, mp.y - origin.y}, {avail.x, avail.y}) >= 0; // ADR-1520
        }
        gizmo_viewport({origin.x, origin.y}, {avail.x, avail.y}, hovered, painting || joint_hot);
        {
            // Spline points (ADR-0598) take clicks the gizmo did not: drag a point, Shift+click the
            // curve to add one, Ctrl+click a point to delete it.
            const ImGuiIO& sio = ImGui::GetIO();
            const bool usable = hovered && !painting && !gizmo_consumed_click_ && !gizmo_dragging() &&
                                gizmo_hot_ == gizmo::Handle::None && !sio.KeyAlt && !ImGui::IsMouseDown(ImGuiMouseButton_Right) &&
                                !ImGui::IsMouseDown(ImGuiMouseButton_Middle);
            if (spline_point_viewport({origin.x, origin.y}, {avail.x, avail.y}, usable)) gizmo_consumed_click_ = true;
            // The joint gizmo (ADR-1519): the selected joint's anchor, axis and limit handles.
            if (joint_gizmo_viewport({origin.x, origin.y}, {avail.x, avail.y}, usable && !gizmo_consumed_click_ && !spline_drag_))
                gizmo_consumed_click_ = true;
            // Plugin gizmo handles (ADR-1071) next: drag a point, Shift drags it vertically.
            const bool handles_usable = usable && !gizmo_consumed_click_ && !spline_drag_ && !joint_drag_;
            if (plugin_handle_viewport({origin.x, origin.y}, {avail.x, avail.y}, handles_usable)) gizmo_consumed_click_ = true;
        }
        if (play_state_ == PlayState::Editing) {
            if (!gizmo_consumed_click_) viewport_input({avail.x, avail.y}, hovered);
            if (!gizmo_consumed_click_) tile_viewport_input({origin.x, origin.y}, {avail.x, avail.y}, hovered);
            if (!gizmo_consumed_click_) terrain_viewport_input({origin.x, origin.y}, {avail.x, avail.y}, hovered);
            if (!gizmo_consumed_click_) hair_viewport_input({origin.x, origin.y}, {avail.x, avail.y}, hovered); // ADR-2313
        }
        // Click-to-select (after input so a drag does not select).
        if (hovered && !painting && !gizmo_consumed_click_ && play_state_ == PlayState::Editing &&
            ImGui::IsMouseReleased(ImGuiMouseButton_Left) && !lmb_dragged_) {
            const ImVec2 m = ImGui::GetMousePos();
            const Entity hit = pick({m.x - origin.x, m.y - origin.y}, {avail.x, avail.y});
            select(hit, ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper);
        }
        // Box select: a left drag that starts on the viewport (not on a gizmo handle, not
        // painting tiles, no Alt orbit). Ctrl/Shift add to the selection.
        if (hovered && !painting && !gizmo_consumed_click_ && play_state_ == PlayState::Editing &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyAlt)
            box_selecting_ = true;
        if (box_selecting_ && (gizmo_consumed_click_ || play_state_ != PlayState::Editing)) box_selecting_ = false;
        if (box_selecting_ && lmb_dragged_) {
            const ImVec2 m = ImGui::GetMousePos();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 p0(std::min(drag_origin_.x, m.x), std::min(drag_origin_.y, m.y));
            const ImVec2 p1(std::max(drag_origin_.x, m.x), std::max(drag_origin_.y, m.y));
            dl->AddRectFilled(p0, p1, IM_COL32(90, 160, 255, 40));
            dl->AddRect(p0, p1, IM_COL32(90, 160, 255, 200));
        }
        if (box_selecting_ && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            if (lmb_dragged_) {
                const ImVec2 m = ImGui::GetMousePos();
                const ImGuiIO& io = ImGui::GetIO();
                (void)box_select({drag_origin_.x - origin.x, drag_origin_.y - origin.y}, {m.x - origin.x, m.y - origin.y},
                                 {avail.x, avail.y}, io.KeyCtrl || io.KeyShift);
            }
            box_selecting_ = false;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) gizmo_consumed_click_ = false;
        draw_gizmo_toolbar({bar_origin.x, bar_origin.y}, {avail.x, band});
        draw_game_view_size_picker(bar_origin.x + ui::tokens::kSpace3 + (play_state_ == PlayState::Editing ? gizmo_strip_width() : 0.0f),
                                   bar_origin.y + (band - ImGui::GetFrameHeight()) * 0.5f);
        kit::mark_anchor("viewport", origin, ImVec2(origin.x + avail.x, origin.y + avail.y));
    }
    ImGui::End();
}

void Editor::viewport_input(math::Vec2 size, bool hovered) {
    ImGuiIO& io = ImGui::GetIO();
    const bool two_d = runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD;
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        drag_origin_ = {io.MousePos.x, io.MousePos.y};
        lmb_dragged_ = false;
    }
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const float dx = io.MousePos.x - drag_origin_.x, dy = io.MousePos.y - drag_origin_.y;
        if (dx * dx + dy * dy > 16.0f) lmb_dragged_ = true;
    }
    if (!hovered && !ImGui::IsMouseDown(ImGuiMouseButton_Right) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle)) return;
    const ImVec2 d = io.MouseDelta;
    if (two_d) {
        render::Camera2D& c = camera_.cam2d;
        const float units_per_px = camera_.view_height / std::max(size.y * c.zoom, 1e-3f);
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
            (io.KeyAlt && ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
            c.position.x -= d.x * units_per_px;
            c.position.y += d.y * units_per_px;
        }
        if (hovered && io.MouseWheel != 0) c.zoom = std::clamp(c.zoom * std::pow(1.15f, io.MouseWheel), 0.05f, 40.0f);
        return;
    }
    // Viewport projection keys (ADR-0954), near Unreal's Alt+G/J/K (Alt+H stays "show all hidden").
    if (hovered && io.KeyAlt && !io.KeyCtrl && !io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_G, false)) set_viewport_view(ViewportView::Perspective);
        // Shift picks the opposite side, as Unreal's Alt+Shift+J/K do.
        if (ImGui::IsKeyPressed(ImGuiKey_J, false)) set_viewport_view(io.KeyShift ? ViewportView::Bottom : ViewportView::Top);
        if (ImGui::IsKeyPressed(ImGuiKey_K, false)) set_viewport_view(io.KeyShift ? ViewportView::Back : ViewportView::Front);
        if (ImGui::IsKeyPressed(ImGuiKey_L, false)) set_viewport_view(io.KeyShift ? ViewportView::Right : ViewportView::Left);
    }
    const bool rmb = ImGui::IsMouseDown(ImGuiMouseButton_Right);
    const bool ortho = camera_.orthographic();
    // Orthographic views never rotate (ADR-0954): every drag pans, as in Unreal's Top/Side views.
    const bool orbit = !ortho && (rmb || (io.KeyAlt && ImGui::IsMouseDown(ImGuiMouseButton_Left)));
    const bool pan = ImGui::IsMouseDown(ImGuiMouseButton_Middle) || (rmb && (io.KeyShift || ortho)) ||
                     (ortho && io.KeyAlt && ImGui::IsMouseDown(ImGuiMouseButton_Left));
    // Camera basis from the view matrix: also valid looking straight down.
    const render::Camera3D cam = camera_.camera3d();
    const math::Vec3 right{cam.view.c[0].x, cam.view.c[1].x, cam.view.c[2].x};
    const math::Vec3 up{cam.view.c[0].y, cam.view.c[1].y, cam.view.c[2].y};
    const math::Vec3 fwd{-cam.view.c[0].z, -cam.view.c[1].z, -cam.view.c[2].z};
    if (pan) {
        // Orthographic: the point under the cursor stays under it. Perspective: scaled by distance.
        const float k = ortho ? camera_.distance / std::max(size.y, 1.0f) : camera_.distance * 0.0016f;
        camera_.target = camera_.target - right * (d.x * k) + up * (d.y * k);
    } else if (orbit) {
        // Alt+LMB orbits the focus point. The right button looks around from where the camera is,
        // as in Unreal: the eye stays put and the focus point swings around it.
        const bool look = rmb && !io.KeyAlt;
        const math::Vec3 eye = camera_.target - fwd * camera_.distance;
        camera_.yaw -= d.x * 0.006f;
        camera_.pitch = std::clamp(camera_.pitch - d.y * 0.006f, -1.55f, 1.55f);
        if (look) {
            const math::Vec3 nf{-std::sin(camera_.yaw) * std::cos(camera_.pitch), std::sin(camera_.pitch),
                                -std::cos(camera_.yaw) * std::cos(camera_.pitch)};
            camera_.target = eye + nf * camera_.distance;
        }
    }
    if (hovered && io.MouseWheel != 0) {
        if (rmb && !ortho) // Unreal: the wheel while flying changes the camera speed
            camera_.speed = std::clamp(camera_.speed + (io.MouseWheel > 0 ? 1 : -1), 1, kCameraSpeedSteps);
        else
            camera_.distance = std::clamp(camera_.distance * std::pow(0.88f, io.MouseWheel), 0.2f, 2000.0f);
    }
    // WASD fly while orbiting (moves the focus point); Q/E down/up, Shift triples the speed.
    if (orbit && !io.WantTextInput) {
        const math::Vec3 flat_right = math::normalize(math::cross(fwd, {0, 1, 0}));
        const float speed = camera_.distance * io.DeltaTime * camera_.speed_scale() * (io.KeyShift ? 3.0f : 1.0f);
        if (ImGui::IsKeyDown(ImGuiKey_W)) camera_.target = camera_.target + fwd * speed;
        if (ImGui::IsKeyDown(ImGuiKey_S)) camera_.target = camera_.target - fwd * speed;
        if (ImGui::IsKeyDown(ImGuiKey_D)) camera_.target = camera_.target + flat_right * speed;
        if (ImGui::IsKeyDown(ImGuiKey_A)) camera_.target = camera_.target - flat_right * speed;
        if (ImGui::IsKeyDown(ImGuiKey_E)) camera_.target.y += speed;
        if (ImGui::IsKeyDown(ImGuiKey_Q)) camera_.target.y -= speed;
    }
}

// ---- hierarchy ----------------------------------------------------------------------------------

void Editor::draw_hierarchy_node(Entity e, int depth) {
    Scene& s = active_scene();
    const Uuid id = s.uuid(e);
    const bool filtering = !hierarchy_filter_.empty() || !hierarchy_scope_.empty();
    if (filtering && !hierarchy_keep_.contains(id)) return;
    const std::vector<Entity> kids = s.children(e);
    const Name* n = s.world().get<Name>(e);
    ++hierarchy_rows_;
    // Only top-level entities start expanded, so deep trees (a character's bones) stay tidy;
    // a search, or selecting something inside a collapsed branch, opens the way to it.
    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth |
        ImGuiTreeNodeFlags_AllowOverlap; // the eye and lock toggles sit on the row
    if (depth == 0) flags |= ImGuiTreeNodeFlags_DefaultOpen;
    const bool force_open = !kids.empty() && (filtering || hierarchy_reveal_.contains(id));
    // ADR-1256: a row scrolled out of view only reserves its height (the measured height of a
    // real row) and walks its children if open, so scenes with thousands of objects stay fast.
    const bool scroll_target = hierarchy_scroll_ && !selection_.empty() && selection_.back() == id;
    if (hierarchy_row_h_ > 0.0f && !scroll_target &&
        !ImGui::IsRectVisible(ImVec2(std::max(1.0f, ImGui::GetContentRegionAvail().x), hierarchy_row_h_))) {
        ImGui::PushID(static_cast<int>(e.index));
        const ImGuiID nid = ImGui::GetID("##node");
        ImGuiStorage* st = ImGui::GetStateStorage();
        if (force_open) st->SetInt(nid, 1); // as SetNextItemOpen(true) would
        const bool open = !kids.empty() && st->GetInt(nid, depth == 0 ? 1 : 0) != 0;
        ImGui::Dummy(ImVec2(1.0f, hierarchy_row_h_));
        if (open) {
            ImGui::TreePush("##node");
            for (const Entity c : kids)
                if (!s.find(id).is_null()) draw_hierarchy_node(c, depth + 1);
            ImGui::TreePop();
        }
        ImGui::PopID();
        return;
    }
    ++hierarchy_rows_drawn_;
    if (kids.empty()) flags |= ImGuiTreeNodeFlags_Leaf;
    else if (force_open) ImGui::SetNextItemOpen(true);
    const bool dim = filtering && !hierarchy_entity_matches(e);
    if (is_selected(e)) flags |= ImGuiTreeNodeFlags_Selected;
    ImGui::PushID(static_cast<int>(e.index));
    const bool prefab_root = s.world().has<scene::PrefabInstance>(e);
    const auto* part_info = prefab_root ? nullptr : s.world().get<scene::PrefabPart>(e);
    const bool prefab_part = part_info != nullptr;
    const bool nested_root = part_info && !part_info->prefab.is_nil();
    ImVec4 icon_tint;
    const kit::Icon icon = entity_icon(s, e, icon_tint);
    // The label is indented by blanks wide enough for the type icon, drawn over them below.
    const float icon_size = ImGui::GetTextLineHeight();
    const float blank = std::max(1.0f, ImGui::CalcTextSize(" ").x);
    const int pad = static_cast<int>(std::ceil((icon_size + ui::tokens::kSpace2) / blank));
    const bool tinted = prefab_root || prefab_part || dim;
    if (tinted)
        ImGui::PushStyleColor(ImGuiCol_Text, dim           ? ui::tokens::kTextMuted
                                             : prefab_root ? ui::tokens::kInfo
                                                           : ui::with_alpha(ui::tokens::kInfo, 0.78f));
    const bool open = ImGui::TreeNodeEx("##node", flags, "%*s%s", pad, "", n ? n->value.c_str() : "Entity");
    hierarchy_row_h_ = ImGui::GetItemRectSize().y;
    if (tinted) ImGui::PopStyleColor();
    if (n) kit::mark_anchor(("entity." + n->value).c_str()); // demo pointer target (ADR-0490)
    if (hierarchy_scroll_ && !selection_.empty() && selection_.back() == id) {
        ImGui::SetScrollHereY(0.4f);
        hierarchy_scroll_ = false;
    }
    {
        const ImVec2 r0 = ImGui::GetItemRectMin();
        const float x = r0.x + ImGui::GetTreeNodeToLabelSpacing();
        const float y = r0.y + (ImGui::GetItemRectSize().y - icon_size) * 0.5f;
        const float inset = std::round(icon_size * 0.08f);
        kit::draw_icon(ImGui::GetWindowDrawList(), icon, ImVec2(x + inset, y + inset), icon_size - 2 * inset,
                       ImGui::GetColorU32(icon_tint));
    }
    if (inline_rename_id_ == id) {
        // Inline rename (ADR-1261): a text field over the label.
        const ImVec2 saved = ImGui::GetCursorScreenPos();
        const ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
        const float lx = r0.x + ImGui::GetTreeNodeToLabelSpacing() + icon_size + ui::tokens::kSpace2;
        ImGui::SetCursorScreenPos(ImVec2(lx, r0.y));
        ImGui::SetNextItemWidth(std::max(60.0f, r1.x - lx - 2.0f * icon_size));
        if (inline_rename_frames_++ == 0) ImGui::SetKeyboardFocusHere();
        const bool enter = ImGui::InputText("##inline_rename", &inline_rename_buf_,
                                            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape)) cancel_inline_rename();
        else if (enter || (inline_rename_frames_ > 2 && ImGui::IsItemDeactivated())) commit_inline_rename();
        ImGui::SetCursorScreenPos(saved);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen()) {
        if (ImGui::GetIO().KeyShift) select_range(e);
        else select(e, ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper);
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) frame_selected();
    if ((prefab_root || nested_root) && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        const Uuid pa = prefab_root ? s.world().get<scene::PrefabInstance>(e)->prefab : part_info->prefab;
        const assets::AssetRecord* pr = db_ ? db_->find(pa) : nullptr;
        ImGui::SetTooltip("%s %s", prefab_root ? "Prefab instance:" : "Nested prefab (part of the parent instance):",
                          pr ? pr->path.c_str() : "(missing prefab asset)");
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kEntityPayload, &id, sizeof(Uuid));
        ImGui::Text("%s", n ? n->value.c_str() : "Entity");
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kEntityPayload)) {
            Uuid dragged;
            std::memcpy(&dragged, p->Data, sizeof(Uuid));
            // Drop on the upper quarter inserts before this node; otherwise makes it a child.
            const float y = ImGui::GetMousePos().y - ImGui::GetItemRectMin().y;
            const Entity de = s.find(dragged);
            if (!de.is_null() && de != e) {
                if (y < ImGui::GetItemRectSize().y * 0.25f) reparent(de, s.parent(e), e);
                else reparent(de, e);
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopupContextItem()) {
        if (!is_selected(e)) select(e);
        if (ImGui::BeginMenu("Create Child")) {
            draw_create_entity_items(e);
            ImGui::EndMenu();
        }
        const bool editing_now = play_state_ == PlayState::Editing;
        if (ImGui::MenuItem("Cut", shortcuts_.label(ShortcutAction::Cut).c_str(), false, editing_now)) (void)cut_selected();
        if (ImGui::MenuItem("Copy", shortcuts_.label(ShortcutAction::Copy).c_str())) (void)copy_selected();
        if (ImGui::MenuItem("Paste", shortcuts_.label(ShortcutAction::Paste).c_str(), false, editing_now && can_paste_entities()))
            (void)paste_entities();
        if (ImGui::MenuItem("Duplicate", shortcuts_.label(ShortcutAction::Duplicate).c_str())) duplicate_selected();
        if (ImGui::MenuItem("Delete", shortcuts_.label(ShortcutAction::Delete).c_str())) delete_selected();
        if (ImGui::MenuItem("Rename Selected...", shortcuts_.label(ShortcutAction::RenameSelected).c_str(), false, editing_now))
            rename_popup_ = true;
        if (ImGui::MenuItem("Group", shortcuts_.label(ShortcutAction::GroupSelected).c_str())) group_selected();
        if (ImGui::MenuItem("Unparent", nullptr, false, !s.parent(e).is_null())) reparent(e, kNullEntity);
        if (ImGui::MenuItem("Select Similar", shortcuts_.label(ShortcutAction::SelectSimilar).c_str(), false, editing_now))
            (void)select_similar();
        if (ImGui::MenuItem("Hide Unselected", shortcuts_.label(ShortcutAction::HideUnselected).c_str(), false, editing_now))
            (void)hide_unselected();
        if (const Uuid src = entity_source_asset(e); ImGui::MenuItem("Show Asset in Assets", nullptr, false, !src.is_nil()))
            (void)show_asset_in_assets(src);
        kit::tooltip("Find the prefab, model, sprite, script or sound this object uses in the Assets panel");
        ImGui::Separator();
        if (ImGui::MenuItem("Create Prefab", nullptr, false, play_state_ == PlayState::Editing)) {
            if (auto r = create_prefab(e); !r) notify("Create prefab failed: " + r.error().message, true);
        }
        const Entity inst_root = scene::instance_root(s, e);
        if (ImGui::MenuItem("Apply to Prefab", nullptr, false, !inst_root.is_null() && play_state_ == PlayState::Editing)) {
            if (auto st = apply_prefab(inst_root); !st) notify("Apply failed: " + st.error().message, true);
        }
        if (ImGui::MenuItem("Revert to Prefab", nullptr, false, !inst_root.is_null())) {
            if (auto st = revert_prefab(inst_root); !st) notify("Revert failed: " + st.error().message, true);
        }
        if (ImGui::MenuItem("Unpack Prefab", nullptr, false, !inst_root.is_null())) unpack_prefab(inst_root);
        ImGui::Separator();
        // Editor-only: never changes the scene or the game.
        if (ImGui::MenuItem("Hide in Studio", nullptr, editor_hidden_self(e))) set_editor_hidden(e, !editor_hidden_self(e));
        if (ImGui::MenuItem("Lock in Studio", nullptr, editor_locked_self(e))) set_editor_locked(e, !editor_locked_self(e));
        ImGui::EndPopup();
    }
    {
        // Eye and lock toggles at the right edge of the row. Inherited state (from a hidden or
        // locked parent) shows dimmed; the toggle always edits this entity's own state.
        const bool hid_self = editor_hidden_self(e), lock_self = editor_locked_self(e);
        const bool hid = hid_self || is_editor_hidden(e), lock = lock_self || is_editor_locked(e);
        const ImVec2 rmin = ImGui::GetItemRectMin(), rmax = ImGui::GetItemRectMax();
        const float sz = icon_size;
        const float right = rmax.x; // the row spans the available width
        const float y = rmin.y + (rmax.y - rmin.y - sz) * 0.5f;
        const ImVec2 saved = ImGui::GetCursorScreenPos();
        const auto toggle = [&](const char* button_id, float x, kit::Icon on, kit::Icon off, bool state, bool self,
                                const char* tip) {
            ImGui::SetCursorScreenPos(ImVec2(x, y));
            const bool clicked = ImGui::InvisibleButton(button_id, ImVec2(sz, sz));
            const bool hov = ImGui::IsItemHovered();
            // Off state is quiet until hovered so the tree stays readable.
            if (state || hov) {
                const ImVec4 c = !state ? ui::tokens::kTextMuted : self ? ui::tokens::kText : ui::tokens::kTextMuted;
                kit::draw_icon(ImGui::GetWindowDrawList(), state ? on : off, ImVec2(x, y), sz, ImGui::GetColorU32(c));
            }
            if (hov) ImGui::SetTooltip("%s", tip);
            return clicked;
        };
        if (toggle("##hide", right - 2 * sz - ui::tokens::kSpace1, kit::Icon::EyeOff, kit::Icon::Eye, hid, hid_self,
                   hid_self ? "Hidden in Studio (the game still shows it). Click to show"
                   : hid    ? "Hidden because a parent is hidden"
                            : "Hide in Studio only"))
            set_editor_hidden(e, !hid_self);
        if (toggle("##lock", right - sz, kit::Icon::Lock, kit::Icon::Unlock, lock, lock_self,
                   lock_self ? "Locked: cannot be picked in the viewport. Click to unlock"
                   : lock    ? "Locked because a parent is locked"
                             : "Lock: stop picking it in the viewport"))
            set_editor_locked(e, !lock_self);
        ImGui::SetCursorScreenPos(saved);
    }
    if (open) {
        for (const Entity c : kids)
            if (!s.find(id).is_null()) draw_hierarchy_node(c, depth + 1);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void Editor::collect_hierarchy_matches(Entity e, std::unordered_set<Uuid, UuidHash>& keep, bool& any) {
    Scene& s = active_scene();
    const bool self = hierarchy_entity_matches(e);
    bool below = false;
    for (const Entity c : s.children(e)) collect_hierarchy_matches(c, keep, below);
    if (self) ++hierarchy_matches_;
    if (self || below) {
        keep.insert(s.uuid(e));
        any = true;
    }
}

void Editor::draw_create_entity_items(Entity parent) {
    namespace tk = ui::tokens;
    const bool editing = play_state_ == PlayState::Editing;
    const auto item = [&](const char* label, kit::Icon ic, const char* help, Primitive p) {
        const float h = ImGui::GetTextLineHeight();
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const std::string text = std::string("      ") + label;
        if (ImGui::MenuItem(text.c_str())) create_entity(p, parent); // selects the new entity
        kit::draw_icon(ImGui::GetWindowDrawList(), ic, ImVec2(pos.x, pos.y + (ImGui::GetItemRectSize().y - h) * 0.5f), h,
                       ImGui::GetColorU32(tk::kTextMuted));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", help);
    };
    ImGui::SeparatorText("Basic");
    item("Empty", kit::Icon::Entity, "An empty entity: a folder for grouping, or a spot to attach components", Primitive::Empty);
    ImGui::SeparatorText("3D Shapes");
    item("Cube", kit::Icon::Cube, "A 1 m box with physics-ready size", Primitive::Cube);
    item("Sphere", kit::Icon::Mesh, "A 1 m ball", Primitive::Sphere);
    item("Plane", kit::Icon::Mesh, "A flat 10 m floor", Primitive::Plane);
    item("Cylinder", kit::Icon::Mesh, "A 1 m pillar", Primitive::Cylinder);
    ImGui::SeparatorText("Lights and Camera");
    item("Sun (Directional Light)", kit::Icon::Light, "Light from far away that lights the whole scene and casts shadows",
         Primitive::DirectionalLight);
    item("Point Light", kit::Icon::Light, "A bulb that lights everything around it", Primitive::PointLight);
    item("Spot Light", kit::Icon::Light, "A cone of light, like a torch or stage light", Primitive::SpotLight);
    item("Area Light", kit::Icon::Light, "A glowing rectangle, like a window, screen or softbox", Primitive::AreaLight);
    item("Camera", kit::Icon::Camera, "What the player sees when the game runs", Primitive::Camera);
    if (project_) {
        ImGui::SeparatorText("Characters");
        const auto character = [&](const char* label, const char* help, auto&& fn) {
            const float h = ImGui::GetTextLineHeight();
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            if (ImGui::MenuItem((std::string("      ") + label).c_str(), nullptr, false, editing)) fn();
            kit::draw_icon(ImGui::GetWindowDrawList(), kit::Icon::Model,
                           ImVec2(pos.x, pos.y + (ImGui::GetItemRectSize().y - h) * 0.5f), h, ImGui::GetColorU32(tk::kTextMuted));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", help);
        };
        const math::Vec3 at = parent.is_null() ? camera_.target : math::Vec3{};
        character("Mannequin M", "Basic masculine mannequin (same 60-joint rig and 41 clips, 24k triangles): for blockouts and previs",
                  [&] { (void)add_character("mannequin_m", parent, at); });
        character("Ragdoll Lab", "Two Mannequin M ragdolls on a floor: press Play to watch one go limp and the other stumble",
                  [&] { (void)add_ragdoll_lab(); });
    }
    ImGui::SeparatorText("2D");
    item("Sprite", kit::Icon::Sprite, "A 2D image; drop a texture on it in the Inspector", Primitive::Sprite);
    item("2D Light", kit::Icon::Light, "Lights sprites in a 2D scene", Primitive::Light2D);
    ImGui::SeparatorText("World and Effects");
    item("Decal", kit::Icon::Texture, "Projects a texture onto surfaces, like a sticker or a stain", Primitive::Decal);
    item("Fog Volume", kit::Icon::Particles, "A box of extra fog (shows when the Environment has volumetric fog on)", Primitive::FogVolume);
    if (ImGui::BeginMenu("      Particle Effects", editing)) {
        // Ready-made layered effects (ADR-0348), grouped like the presets' categories.
        std::string_view category;
        const math::Vec3 at = parent.is_null() ? camera_.target : math::Vec3{};
        for (const particles::EffectPreset& p : particles::effect_presets()) {
            if (p.category != category) {
                category = p.category;
                ImGui::SeparatorText(std::string(category).c_str());
            }
            if (ImGui::MenuItem(std::string(p.name).c_str())) (void)add_effect(p.id, parent, at);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", std::string(p.description).c_str());
        }
        ImGui::EndMenu();
    }
    if (parent.is_null()) {
        const float h = ImGui::GetTextLineHeight();
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        if (ImGui::MenuItem("      Terrain", nullptr, false, db_ != nullptr && editing))
            if (auto t = create_terrain(); !t) notify("cannot create terrain: " + t.error().message, true);
        kit::draw_icon(ImGui::GetWindowDrawList(), kit::Icon::Terrain,
                       ImVec2(pos.x, pos.y + (ImGui::GetItemRectSize().y - h) * 0.5f), h,
                       ImGui::GetColorU32(tk::kTextMuted));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("A large ground you sculpt and paint with Window > Terrain Tools");
    }
}

void Editor::draw_hierarchy() {
    if (!core_open_[1]) return;
    if (!ImGui::Begin(kHierarchyWindow, &core_open_[1])) {
        ImGui::End();
        return;
    }
    hierarchy_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    Scene& s = active_scene();
    namespace tk = ui::tokens;
    bool auto_open = false; // open_add_menu(): after the workspace settles
    if (hierarchy_open_add_ > 0) auto_open = --hierarchy_open_add_ == 0;
    kit::mark_anchor("panel.hierarchy", ImGui::GetWindowPos(),
                     ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
    if (kit::icon_text_button("Add", kit::Icon::Plus, true, true) || auto_open) ImGui::OpenPopup("##add");
    kit::mark_anchor("hierarchy.add"); // demo pointer target (ADR-0490)
    kit::tooltip("Add something to the scene: a shape, light, camera, sprite or terrain");
    if (ImGui::BeginPopup("##add")) {
        draw_create_entity_items(kNullEntity);
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    kit::search_input("hierarchy_search", "Search objects", hierarchy_filter_);
    kit::tooltip("Search by name; t:Light, t:Script or t:RigidBody finds objects with that component, tag:Enemy by tag. Combine terms: t:light lamp");

    // Reveal the selection: when it changes (e.g. a click in the viewport), open every parent
    // and scroll it into view.
    const Uuid sel = selection_.empty() ? Uuid{} : selection_.back();
    hierarchy_reveal_.clear();
    if (sel != hierarchy_revealed_for_) {
        hierarchy_revealed_for_ = sel;
        if (const Entity se = s.find(sel); !se.is_null()) {
            for (Entity p = s.parent(se); !p.is_null(); p = s.parent(p)) hierarchy_reveal_.insert(s.uuid(p));
            hierarchy_scroll_ = true;
        }
    }
    // Workspace focus chip (Studio 3).
    if (!hierarchy_scope_.empty()) {
        bool any = false;
        hierarchy_keep_.clear();
        hierarchy_matches_ = 0;
        const std::string user = std::move(hierarchy_filter_);
        hierarchy_filter_.clear();
        for (const Entity e : s.roots()) collect_hierarchy_matches(e, hierarchy_keep_, any);
        hierarchy_filter_ = user;
        if (!any) {
            hierarchy_scope_.clear(); // nothing to focus on in this scene: show the whole tree
        } else {
            ImGui::Dummy(ImVec2(0, tk::kSpace1));
            kit::pill(std::format("Showing {} ({})", hierarchy_scope_label_, hierarchy_matches_), ui::Tone::Info);
            // Same line when it fits, else under the pill (a narrow Hierarchy clipped it).
            const ImGuiStyle& st = ImGui::GetStyle();
            const float need = ImGui::CalcTextSize("Show all").x + st.FramePadding.x * 2.0f + st.ItemSpacing.x;
            ImGui::SameLine();
            if (ImGui::GetContentRegionAvail().x < need) ImGui::NewLine();
            if (ImGui::SmallButton("Show all")) hierarchy_scope_.clear();
            kit::tooltip("This workspace shows only what it works on. Show all brings back every object in the scene");
        }
    }
    const bool filtering = !hierarchy_filter_.empty() || !hierarchy_scope_.empty();
    hierarchy_keep_.clear();
    hierarchy_matches_ = 0;
    if (filtering) {
        bool any = false;
        for (const Entity e : s.roots()) collect_hierarchy_matches(e, hierarchy_keep_, any);
    }
    hierarchy_rows_ = 0;
    hierarchy_rows_drawn_ = 0;
    ImGui::Dummy(ImVec2(0, tk::kSpace1));
    ImGui::BeginChild("##tree");
    const std::vector<Entity> roots = s.roots();
    if (roots.empty()) {
        if (kit::empty_state(kit::Icon::Scene, "This scene is empty",
                             "Add a shape, light or camera to start building. Drag files from Assets into the "
                             "viewport to place models and sprites.",
                             "Add a Cube"))
            create_entity(Primitive::Cube);
    } else if (filtering && hierarchy_matches_ == 0) {
        ImGui::Dummy(ImVec2(0, tk::kSpace3));
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(tk::kTextMuted, "Nothing in this scene matches \"%s\".", hierarchy_filter_.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::SmallButton("Clear search")) hierarchy_filter_.clear();
    } else if (!hierarchy_filter_.empty() && hierarchy_matches_ > 0) {
        if (ImGui::SmallButton(std::format("Select {}", hierarchy_matches_).c_str()))
            (void)select_hierarchy_matches(ImGui::GetIO().KeyCtrl);
        kit::tooltip("Select every object this search matches (Ctrl+A here does the same; Ctrl-click adds them)");
    }
    ImGui::PushStyleColor(ImGuiCol_Header, tk::kAccentSubtle);
    // Search results open their own copy of the tree, so clearing the search brings back
    // exactly what was open before.
    if (filtering) ImGui::PushID("##search_results");
    for (const Entity e : roots) draw_hierarchy_node(e);
    if (filtering) ImGui::PopID();
    ImGui::PopStyleColor();
    // Empty space: drop to unparent, click to deselect.
    ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, std::max(40.0f, ImGui::GetContentRegionAvail().y)));
    if (ImGui::IsItemClicked()) clear_selection();
    if (ImGui::BeginPopupContextItem("##tree_ctx")) {
        draw_create_entity_items(kNullEntity);
        ImGui::EndPopup();
    }
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kEntityPayload)) {
            Uuid dragged;
            std::memcpy(&dragged, p->Data, sizeof(Uuid));
            if (const Entity de = s.find(dragged); !de.is_null()) reparent(de, kNullEntity);
        }
        ImGui::EndDragDropTarget();
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- inspector ----------------------------------------------------------------------------------

void Editor::begin_inspector_frame(Entity e) {
    Scene& s = active_scene();
    const Uuid id = s.uuid(e);
    if (pending_dirty_ && pending_entity_ != id) {
        record_edit("Edit", std::move(pending_before_));
        pending_dirty_ = false;
    }
    if (!pending_dirty_) {
        std::vector<Uuid> ids{id};
        // Multi-selection edits change every selected entity: capture them all for one undo step.
        for (const Uuid& other : selection_)
            if (other != id)
                if (const Entity oe = s.find(other); !oe.is_null()) ids.push_back(other);
        // Edits to a prefab part record overrides on the instance root: capture it for undo.
        if (const Entity root = scene::instance_root(s, e); !root.is_null() && root != e &&
            std::find(ids.begin(), ids.end(), s.uuid(root)) == ids.end())
            ids.push_back(s.uuid(root));
        pending_before_ = capture(s, ids);
        pending_entity_ = id;
    }
}

void Editor::end_inspector_frame(Entity e, bool changed) {
    if (changed) pending_dirty_ = true;
    if (pending_dirty_ && !ImGui::IsAnyItemActive()) {
        mark_prefab_overrides(e, pending_before_);
        record_edit("Edit", std::move(pending_before_));
        pending_before_.clear();
        pending_dirty_ = false;
    }
}

bool Editor::inspect_components(Entity e) {
    Scene& s = active_scene();
    ecs::World& w = s.world();
    bool changed = false;
    changed |= draw_inspector_header(e);
    kit::begin_props();
    struct PropsScope {
        PropsScope() = default;
        PropsScope(const PropsScope&) = delete;
        PropsScope& operator=(const PropsScope&) = delete;
        ~PropsScope() { kit::end_props(); }
    } props_scope;
    // The property filter (ADR-0450): hides components whose name does not match and, inside
    // reflected components, the fields that do not match.
    const auto shown = [this](std::string_view name) { return inspector_filter_.empty() || kit::contains_icase(name, inspector_filter_); };

    // Right-click on a component header: Copy Component, Paste Component Values, Reset.
    const auto card_menu = [&](ecs::ComponentId id) {
        if (const auto* ser = scene::SerializerRegistry::instance().by_id(id)) component_card_menu(e, ser->name);
    };
    if (Transform* t = w.get<Transform>(e); t && shown("Transform Position Rotation Scale") && [&] {
            const bool open = kit::component_card("Transform", kit::Icon::Move, ui::tokens::kAccent, nullptr);
            card_menu(ecs::component_id<Transform>());
            return open;
        }()) {
        changed |= vec3_edit("Position", t->position);
        // Euler editing with a cache so values do not jump while dragging.
        if (euler_cache_.entity != s.uuid(e) || !(euler_cache_.rotation == t->rotation)) {
            const math::Vec3 r = math::to_euler(t->rotation);
            euler_cache_ = {s.uuid(e), t->rotation, {math::degrees(r.x), math::degrees(r.y), math::degrees(r.z)}};
        }
        math::Vec3 deg = euler_cache_.degrees;
        if (vec3_edit("Rotation", deg, 0.5f)) {
            t->rotation = math::Quat::euler(math::radians(deg.x), math::radians(deg.y), math::radians(deg.z));
            euler_cache_ = {s.uuid(e), t->rotation, deg};
            changed = true;
        }
        changed |= vec3_edit("Scale", t->scale, 0.02f);
    }
    bool remove_camera = false, remove_light = false, remove_mesh = false, remove_sprite = false, remove_rot = false,
         remove_osc = false, remove_script = false;
    // A component card with a remove button; the icon and stripe come from the category.
    const auto removable = [&shown, &card_menu](ecs::ComponentId id, const char* label, bool& remove, std::string_view category = "Gameplay") {
        const char* end = ImGui::FindRenderedTextEnd(label);
        if (!shown(std::string_view(label, static_cast<std::size_t>(end - label)))) return false;
        bool keep = true;
        const kit::CategoryStyle cs = kit::category_style(category);
        const bool open = kit::component_card(label, cs.icon, cs.color, &keep);
        card_menu(id);
        if (!keep) remove = true;
        return open;
    };
    if (auto* c = w.get<CameraComponent>(e); c && removable(ecs::component_id<CameraComponent>(), "Camera", remove_camera, "Rendering")) {
        int proj = static_cast<int>(c->projection);
        if (ImGui::Combo(kit::prop("Projection"), &proj, "Perspective\0Orthographic\0")) {
            c->projection = static_cast<CameraComponent::Projection>(proj);
            changed = true;
        }
        if (c->projection == CameraComponent::Projection::Perspective)
            changed |= ImGui::DragFloat(kit::prop("Field of View"), &c->fov_y_degrees, 0.2f, 5.0f, 170.0f, "%.1f deg");
        else {
            changed |= ImGui::DragFloat(kit::prop("Ortho Height"), &c->ortho_height, 0.05f, 0.01f, 10000.0f);
            changed |= ImGui::Checkbox(kit::prop("3D Scene"), &c->ortho_3d);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Draw the 3D scene with this flat projection (isometric, top-down) instead of the 2D sprite view");
            if (!c->ortho_3d) {
                changed |= ImGui::Checkbox(kit::prop("Pixel Snap"), &c->pixel_snap);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("2D: round the camera position to whole screen pixels");
            }
        }
        changed |= ImGui::DragFloat(kit::prop("Near"), &c->z_near, 0.01f, 0.001f, c->z_far);
        changed |= ImGui::DragFloat(kit::prop("Far"), &c->z_far, 1.0f, c->z_near, 100000.0f);
        changed |= ImGui::Checkbox(kit::prop("Primary"), &c->primary);
    }
    if (auto* l = w.get<LightComponent>(e); l && removable(ecs::component_id<LightComponent>(), "Light", remove_light, "Rendering")) {
        int type = static_cast<int>(l->type);
        if (ImGui::Combo(kit::prop("Type"), &type, "Directional\0Point\0Spot\0Area\0")) {
            l->type = static_cast<LightComponent::Type>(type);
            changed = true;
        }
        changed |= ImGui::Checkbox(kit::prop("Enabled"), &l->enabled);
        changed |= color_edit("Color", l->color, false);
        changed |= ImGui::DragFloat(kit::prop("Intensity"), &l->intensity, 0.05f, 0.0f, 1000.0f);
        if (l->type != LightComponent::Type::Directional) changed |= ImGui::DragFloat(kit::prop("Range"), &l->range, 0.05f, 0.01f, 1000.0f);
        if (l->type == LightComponent::Type::Spot) {
            changed |= ImGui::DragFloat(kit::prop("Inner Angle"), &l->inner_angle_degrees, 0.25f, 0.0f, l->outer_angle_degrees, "%.1f deg");
            changed |= ImGui::DragFloat(kit::prop("Outer Angle"), &l->outer_angle_degrees, 0.25f, 0.1f, 89.5f, "%.1f deg");
        }
        if (l->type == LightComponent::Type::Point) {
            changed |= ImGui::DragFloat(kit::prop("Radius"), &l->radius, 0.01f, 0.0f, 100.0f, "%.2f m");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Size of the bulb: larger gives softer, wider highlights");
        }
        if (l->type == LightComponent::Type::Area) {
            changed |= ImGui::DragFloat(kit::prop("Width"), &l->width, 0.01f, 0.01f, 1000.0f, "%.2f m");
            changed |= ImGui::DragFloat(kit::prop("Height"), &l->height, 0.01f, 0.01f, 1000.0f, "%.2f m");
        }
        changed |= ImGui::Checkbox(kit::prop("Shadows"), &l->shadows);
        if (l->type == LightComponent::Type::Area && !l->baked && ImGui::IsItemHovered())
            ImGui::SetTooltip("Area lights cast shadows only when Baked");
        if (l->type == LightComponent::Type::Point || l->type == LightComponent::Type::Spot) {
            changed |= ImGui::DragFloat(kit::prop("Contact Shadows"), &l->contact_shadow_length, 0.01f, 0.0f, 10.0f, "%.2f m");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Screen-space contact shadow ray length towards the light (0 = off).\n"
                                  "Catches small shadows the shadow map misses: feet, cracks, props on shelves.\n"
                                  "The nearest two lights that use it get it each frame; needs High or Ultra quality.");
        }
        if (l->type == LightComponent::Type::Spot) {
            changed |= asset_reference_field("Cookie", "Cookie", db_.get(), assets::AssetKind::Texture, l->cookie,
                                             "Texture projected through the cone (a gobo): its colour tints the light and "
                                             "black blocks it. Its top follows the light's +Y axis.");
        } else if (l->type == LightComponent::Type::Point) {
            changed |= asset_reference_field("Cookie", "Cookie", db_.get(), assets::AssetKind::Texture, l->cookie,
                                             "Panorama (latitude-longitude) wrapped around the bulb, like a lamp shade: "
                                             "its centre faces the light's -Z, its top row points along +Y.");
        } else if (l->type == LightComponent::Type::Directional) {
            changed |= asset_reference_field("Cookie", "Cookie", db_.get(), assets::AssetKind::Texture, l->cookie,
                                             "Texture tiled across the world as seen from the sun (leaf dapples, window "
                                             "frames, caustics): its colour tints the sunlight.");
            if (!l->cookie.is_nil()) {
                changed |= ImGui::DragFloat(kit::prop("Cookie Size"), &l->cookie_size, 0.1f, 0.01f, 10000.0f, "%.2f m");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Metres covered by one repeat of the cookie");
            }
        }
        if (l->type != LightComponent::Type::Directional) {
            changed |= ImGui::DragFloat(kit::prop("Volumetric"), &l->volumetric, 0.01f, 0.0f, 4.0f, "%.2f");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("How much of this light scatters in volumetric fog (1 = physical, 0 = none).\n"
                                  "Surface lighting is unchanged.");
            changed |= ImGui::Checkbox(kit::prop("Baked"), &l->baked);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Bake Lighting stores this light (with soft shadows) in the lightmap and light probes;\n"
                                  "it is then not lit in real time while that lightmap is loaded");
        }
    }
    if (auto* m = w.get<MeshRendererComponent>(e); m && removable(ecs::component_id<MeshRendererComponent>(), "Mesh Renderer", remove_mesh, "Rendering")) {
        if (m->mesh_asset.is_nil()) {
            static constexpr const char* kPrims[] = {"cube", "sphere", "plane", "cylinder"};
            int cur = 0;
            for (int i = 0; i < 4; ++i)
                if (m->primitive == kPrims[i]) cur = i;
            if (ImGui::Combo(kit::prop("Primitive"), &cur, "cube\0sphere\0plane\0cylinder\0")) {
                m->primitive = kPrims[cur];
                changed = true;
            }
        } else {
            ImGui::Text("Mesh: %s #%u", asset_label(db_.get(), m->mesh_asset).c_str(), m->mesh_index);
        }
        ImGui::TextUnformatted("Material");
        const float mat_buttons = m->material_asset.is_nil() ? ImGui::CalcTextSize("New").x + 24.0f
                                                             : ImGui::CalcTextSize("EditClear").x + 40.0f;
        ImGui::Button((asset_label(db_.get(), m->material_asset) + "##material").c_str(), ImVec2(-mat_buttons, 0));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drop a material (.vmat) from Assets here");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* rec = db_->find(id); rec && rec->kind == assets::AssetKind::Material) {
                    m->material_asset = id;
                    changed = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        if (m->material_asset.is_nil()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("New")) new_material_for_selection();
        } else {
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit")) open_material_editor(m->material_asset);
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear##mat")) {
                m->material_asset = {};
                changed = true;
            }
        }
        changed |= color_edit(m->material_asset.is_nil() ? "Base Color" : "Tint", m->base_color);
        if (m->material_asset.is_nil()) {
            changed |= ImGui::SliderFloat(kit::prop("Metallic"), &m->metallic, 0.0f, 1.0f);
            changed |= ImGui::SliderFloat(kit::prop("Roughness"), &m->roughness, 0.0f, 1.0f);
        }
        changed |= ImGui::Checkbox(kit::prop("Cast Shadows"), &m->cast_shadows);
        changed |= ImGui::Checkbox(kit::prop("Visible"), &m->visible);
        changed |= ImGui::Checkbox(kit::prop("Static Lighting"), &m->lightmapped);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Receives baked lighting (lightmap) after Bake Lighting. The object must not move afterwards.");
        {
            static const char* kLayers[] = {"All views", "Reflections only", "Main view only"};
            int layer = static_cast<int>(m->layer);
            if (ImGui::Combo(kit::prop("Render Layer"), &layer, kLayers, 3)) {
                m->layer = static_cast<RenderLayer>(layer);
                changed = true;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Reflections only: seen only in mirrors and water. Main view only: never reflected.");
        }
        {
            // Peripheral visibility (ADR-0284).
            bool on = m->peripheral_outer > 0.0f;
            if (ImGui::Checkbox(kit::prop("Peripheral Only"), &on)) {
                m->peripheral_inner = on ? 10.0f : 0.0f;
                m->peripheral_outer = on ? 30.0f : 0.0f;
                changed = true;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Hidden when looked at directly; fades in towards the edge of view.");
            if (on) {
                float range[2] = {m->peripheral_inner, m->peripheral_outer};
                if (ImGui::DragFloat2(kit::prop("Hidden / Solid Angle"), range, 0.25f, 0.0f, 180.0f, "%.1f deg")) {
                    m->peripheral_outer = std::clamp(range[1], 0.1f, 180.0f);
                    m->peripheral_inner = std::clamp(range[0], 0.0f, m->peripheral_outer);
                    changed = true;
                }
            }
        }
    }
    if (auto* sp = w.get<SpriteComponent>(e); sp && removable(ecs::component_id<SpriteComponent>(), "Sprite", remove_sprite, "Rendering")) {
        asset_row("Texture", db_.get(), sp->texture_asset, "Drop an image from Assets here");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* rec = db_->find(id); rec && rec->kind == assets::AssetKind::Texture) {
                    sp->texture_asset = id;
                    changed = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        changed |= asset_picker("tex", db_.get(), sp->texture_asset, assets::AssetKind::Texture);
        asset_row("Normal Map", db_.get(), sp->normal_map_asset, "Tangent-space normal map (green up) shaded by 2D lights");
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                if (const auto* rec = db_->find(id); rec && rec->kind == assets::AssetKind::Texture) {
                    sp->normal_map_asset = id;
                    changed = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        changed |= asset_picker("normal_map", db_.get(), sp->normal_map_asset, assets::AssetKind::Texture);
        changed |= vec2_edit("Size", sp->size);
        changed |= vec2_edit("Pivot", sp->pivot, 0.01f);
        changed |= color_edit("Tint", sp->tint);
        changed |= ImGui::DragInt(kit::prop("Layer"), &sp->layer);
        changed |= ImGui::Checkbox(kit::prop("Flip X"), &sp->flip_x);
        changed |= ImGui::Checkbox(kit::prop("Flip Y"), &sp->flip_y);
        changed |= ImGui::Checkbox(kit::prop("Unlit"), &sp->unlit);
        changed |= ImGui::Checkbox(kit::prop("Visible"), &sp->visible);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ignore lights: 2D lights in 2D scenes, the sun and lamps in 3D scenes");
        if (ImGui::TreeNodeEx("In 3D scenes", ImGuiTreeNodeFlags_SpanAvailWidth)) {
            static constexpr const char* kFacing[] = {"Fixed", "Face camera (upright)", "Face camera (fully)"};
            int facing = static_cast<int>(sp->billboard);
            if (ImGui::Combo(kit::prop("Facing"), &facing, kFacing, 3)) {
                sp->billboard = static_cast<SpriteComponent::Billboard>(facing);
                changed = true;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Fixed keeps the card in its own XY plane. Upright turns it to the camera around the\n"
                                  "vertical axis (characters, trees); fully also tilts it (signs, effects).");
            changed |= ImGui::Checkbox(kit::prop("Cast Shadows"), &sp->cast_shadows);
            changed |= ImGui::SliderFloat(kit::prop("Alpha Cutoff"), &sp->alpha_cutoff, 0.0f, 1.0f, "%.2f");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Pixels more transparent than this are cut out (0 = draw the whole quad)");
            ImGui::TreePop();
        }
        if (w.has<animation::SpriteAnimatorComponent>(e)) {
            ImGui::TextDisabled("UV region set by the Sprite Animator");
        } else {
            // Two labelled corners instead of four bare numbers (Studio 3).
            float uv0[2] = {sp->uv.x, sp->uv.y}, uv1[2] = {sp->uv.z, sp->uv.w};
            if (kit::axis_drag("UV Top Left", uv0, 2, 0.001f, 0.0f, 1.0f)) {
                sp->uv.x = uv0[0];
                sp->uv.y = uv0[1];
                changed = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Top-left corner of the part of the texture drawn (0..1)");
            if (kit::axis_drag("UV Bottom Right", uv1, 2, 0.001f, 0.0f, 1.0f)) {
                sp->uv.z = uv1[0];
                sp->uv.w = uv1[1];
                changed = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Bottom-right corner of the part of the texture drawn (0..1); 1, 1 is the whole texture");
            changed |= ImGui::Checkbox(kit::prop("UV Rotated"), &sp->uv_rotated);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("The region holds the image a quarter turn clockwise (a rotated atlas frame); it is drawn upright");
        }
    }
    if (auto* r = w.get<gameplay::RotatorComponent>(e); r && removable(ecs::component_id<gameplay::RotatorComponent>(), "Rotator", remove_rot)) {
        changed |= vec3_edit("Axis", r->axis, 0.01f);
        changed |= ImGui::DragFloat(kit::prop("Degrees / s"), &r->degrees_per_second, 0.5f);
    }
    if (auto* o = w.get<gameplay::OscillatorComponent>(e); o && removable(ecs::component_id<gameplay::OscillatorComponent>(), "Oscillator", remove_osc)) {
        changed |= vec3_edit("Amplitude", o->amplitude, 0.01f);
        changed |= ImGui::DragFloat(kit::prop("Frequency (Hz)"), &o->frequency, 0.01f, 0.0f, 100.0f);
        changed |= ImGui::DragFloat(kit::prop("Phase (rad)"), &o->phase, 0.01f);
    }
    if (auto* sc = w.get<script::ScriptComponent>(e); sc && removable(ecs::component_id<script::ScriptComponent>(), "Script", remove_script, "Script")) changed |= inspect_script(*sc);
    // Gameplay framework state: items can be edited (a starting Key), timers and attributes are
    // shown as they run so play mode shows what the game is doing.
    bool remove_inv = false, remove_timers = false, remove_attrs = false;
    if (auto* inv = w.get<gameplay::InventoryComponent>(e); inv && removable(ecs::component_id<gameplay::InventoryComponent>(), "Inventory", remove_inv)) {
        int cap = static_cast<int>(inv->capacity);
        if (ImGui::DragInt(kit::prop("Slots"), &cap, 0.2f, 0, 1 << 16)) {
            inv->capacity = static_cast<std::uint32_t>(std::max(cap, 0));
            changed = true;
        }
        int stack = static_cast<int>(inv->max_stack);
        if (ImGui::DragInt(kit::prop("Per Stack"), &stack, 0.2f, 1, 1 << 30)) {
            inv->max_stack = static_cast<std::uint32_t>(std::max(stack, 1));
            changed = true;
        }
        if (inv->slots.empty()) ImGui::TextDisabled("Empty. Items picked up with an Item collectible appear here.");
        int drop = -1;
        for (std::size_t i = 0; i < inv->slots.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            auto& st = inv->slots[i];
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
            changed |= ImGui::InputTextWithHint(kit::prop("##item"), "Item name", &st.item);
            ImGui::SameLine();
            int n = static_cast<int>(st.count);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - 8);
            if (ImGui::DragInt(kit::prop("##count"), &n, 0.1f, 1, 1 << 30)) {
                st.count = static_cast<std::uint32_t>(std::max(n, 1));
                changed = true;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) drop = static_cast<int>(i);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove this item");
            ImGui::PopID();
        }
        if (drop >= 0) {
            inv->slots.erase(inv->slots.begin() + drop);
            changed = true;
        }
        if (inv->slots.size() < inv->capacity && ImGui::SmallButton("+ Add Item")) {
            inv->slots.push_back({"Key", 1});
            changed = true;
        }
    }
    if (auto* tm = w.get<gameplay::TimersComponent>(e); tm && removable(ecs::component_id<gameplay::TimersComponent>(), "Timers", remove_timers)) {
        if (tm->timers.empty()) ImGui::TextDisabled("No timers running. Scripts start them with timer.start, or start one here.");
        // Pause, resume and stop by hand (ADR-1309); the names are copied because stopping
        // erases from the list.
        std::string stop, toggle;
        bool pause_to = false;
        for (std::size_t i = 0; i < tm->timers.size(); ++i) {
            const auto& t = tm->timers[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::BulletText("%s  %.2f s%s%s", t.name.c_str(), static_cast<double>(t.remaining),
                              t.repeat ? std::format("  every {:.2f} s", t.interval).c_str() : "", t.paused ? "  (paused)" : "");
            ImGui::SameLine();
            if (ImGui::SmallButton(t.paused ? "Resume" : "Pause")) toggle = t.name, pause_to = !t.paused;
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) stop = t.name;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stop this timer without firing it");
            ImGui::PopID();
        }
        if (!toggle.empty()) changed |= gameplay::pause_timer(s, e, toggle, pause_to);
        if (!stop.empty()) changed |= gameplay::stop_timer(s, e, stop);
        auto& d = gameplay_drafts();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
        ImGui::InputTextWithHint("##timer_name", "Event name", &d.timer_name);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::DragFloat("##timer_s", &d.timer_seconds, 0.05f, 0.0f, 86400.0f, "%.2f s");
        ImGui::SameLine();
        ImGui::Checkbox("Repeat##timer", &d.timer_repeat);
        ImGui::SameLine();
        if (kit::icon_text_button("Start", kit::Icon::Play, false, !d.timer_name.empty() && std::isfinite(d.timer_seconds))) {
            gameplay::start_timer(s, e, d.timer_name, std::max(d.timer_seconds, 0.0f), d.timer_repeat);
            changed = true;
        }
        kit::tooltip("Starts (or restarts) a timer that fires this event from the entity, as timer.start does");
    }
    if (auto* at = w.get<gameplay::AttributesComponent>(e); at && removable(ecs::component_id<gameplay::AttributesComponent>(), "Attributes", remove_attrs)) {
        if (at->attributes.empty()) ImGui::TextDisabled("Filled in from the Attribute Set when the game runs.");
        // Base values are edited in place (ADR-1595): set_attribute_base clamps to the bounds and
        // re-applies the active effects, as `entity:set_attribute` does from a script.
        std::string edit_name;
        float edit_base = 0;
        for (const auto& a : at->attributes) {
            ImGui::PushID(a.name.c_str());
            ImGui::Bullet();
            ImGui::TextUnformatted(a.name.c_str());
            ImGui::SameLine();
            float base = a.base;
            ImGui::SetNextItemWidth(90);
            if (ImGui::DragFloat("##base", &base, 0.1f, 0, 0, "%g") && std::isfinite(base) && base != a.base) {
                edit_name = a.name;
                edit_base = base;
            }
            kit::tooltip("Base value (clamped to the attribute's bounds); active effects apply on top");
            if (a.value != a.base) {
                ImGui::SameLine();
                ImGui::TextDisabled("now %g", static_cast<double>(a.value));
            }
            ImGui::PopID();
        }
        if (!edit_name.empty()) {
            gameplay::set_attribute_base(s, e, edit_name, edit_base);
            changed = true;
        }
        std::uint64_t drop_fx = 0;
        for (const auto& fx : at->effects) {
            ImGui::PushID(static_cast<int>(fx.id));
            ImGui::TextDisabled("  effect %s on %s%s%s", fx.spec.name.empty() ? "(unnamed)" : fx.spec.name.c_str(),
                                fx.spec.attribute.empty() ? "(tag only)" : fx.spec.attribute.c_str(),
                                fx.stacks > 1 ? std::format(" x{}", fx.stacks).c_str() : "",
                                fx.spec.duration >= 0 ? std::format(", {:.1f} s left", fx.remaining).c_str() : "");
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) drop_fx = fx.id;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove this effect");
            ImGui::PopID();
        }
        if (drop_fx != 0) changed |= gameplay::remove_effect(s, e, drop_fx);
        // Apply an effect by hand (ADR-1309), to try out a buff or damage while playing.
        if (!at->attributes.empty() && ImGui::TreeNodeEx("Apply Effect", ImGuiTreeNodeFlags_SpanAvailWidth)) {
            auto& fx = gameplay_drafts().effect;
            ImGui::InputText(kit::prop("Name"), &fx.name);
            if (ImGui::BeginCombo(kit::prop("Attribute"), fx.attribute.empty() ? "(tag only)" : fx.attribute.c_str())) {
                if (ImGui::Selectable("(tag only)", fx.attribute.empty())) fx.attribute.clear();
                for (const auto& a : at->attributes)
                    if (ImGui::Selectable(a.name.c_str(), fx.attribute == a.name)) fx.attribute = a.name;
                ImGui::EndCombo();
            }
            int op = static_cast<int>(fx.op);
            if (ImGui::Combo(kit::prop("Operation"), &op, "Add\0Multiply\0Override\0")) fx.op = static_cast<gameplay::ModifierOp>(op);
            ImGui::DragFloat(kit::prop("Magnitude"), &fx.magnitude, 0.05f);
            ImGui::DragFloat(kit::prop("Duration"), &fx.duration, 0.05f, -1.0f, 86400.0f, "%.2f s");
            kit::tooltip("0 changes the base value once; -1 lasts until removed");
            ImGui::DragFloat(kit::prop("Period"), &fx.period, 0.05f, 0.0f, 3600.0f, "%.2f s");
            kit::tooltip("Above 0, applies the magnitude to the base value every period (damage over time, regeneration)");
            ImGui::InputText(kit::prop("Grants Tag"), &fx.grant_tag);
            int stacking = static_cast<int>(fx.stacking);
            if (ImGui::Combo(kit::prop("Stacking"), &stacking, "Refresh\0Stack\0Independent\0"))
                fx.stacking = static_cast<gameplay::Stacking>(stacking);
            int max_stacks = static_cast<int>(fx.max_stacks);
            if (ImGui::DragInt(kit::prop("Max Stacks"), &max_stacks, 0.1f, 1, 1000)) fx.max_stacks = static_cast<std::uint32_t>(std::max(max_stacks, 1));
            const bool valid = std::isfinite(fx.magnitude) && std::isfinite(fx.duration) && std::isfinite(fx.period) &&
                               (!fx.attribute.empty() || !fx.grant_tag.empty());
            if (kit::icon_text_button("Apply", kit::Icon::Check, false, valid)) {
                gameplay::EffectSpec spec = fx;
                if (spec.duration < 0) spec.duration = -1.0f;
                (void)gameplay::apply_effect(s, e, spec);
                changed = true;
            }
            if (!valid) kit::tooltip("Pick an attribute or a tag to grant");
            ImGui::TreePop();
        }
    }
    if (remove_inv) {
        w.remove<gameplay::InventoryComponent>(e);
        changed = true;
    }
    if (remove_timers) {
        w.remove<gameplay::TimersComponent>(e);
        changed = true;
    }
    if (remove_attrs) {
        w.remove<gameplay::AttributesComponent>(e);
        changed = true;
    }
    // Reflected components (physics and every future schema-driven component).
    const scene::ComponentSchema* remove_schema = nullptr;
    // The scene overrides of `component` on this prefab entity (ADR-0297): field names, "" for a
    // whole-component override. Uses the levels the prefab section refreshed this frame.
    const Entity prefab_root = scene::instance_root(s, e);
    const auto prefab_overridden_fields = [&](const Scene& sc, Entity ent, const std::string& component) {
        std::vector<std::string> out;
        if (prefab_root.is_null() || prefab_levels_cache_.entity != sc.uuid(ent)) return out;
        const auto& levels = prefab_levels_cache_.levels;
        const Uuid local = levels.empty() ? Uuid{} : levels.front().local;
        for (const auto& o : sc.world().get<scene::PrefabInstance>(prefab_root)->overrides)
            if (o.component == component && ((prefab_root == ent && levels.empty()) || o.part == local)) out.push_back(o.field);
        return out;
    };
    for (const scene::ComponentSchema* schema : scene::schemas()) {
        void* comp = w.get_raw(e, schema->id);
        if (!comp) continue;
        ImGui::PushID(schema->name.c_str());
        bool remove = false;
        const std::string pretty = kit::humanize(schema->name);
        const std::string comp_header = pretty + "###" + schema->name;
        // With a filter, a component shows when its name or any of its fields match.
        const bool name_match = shown(pretty) || shown(schema->category);
        bool any_field = false;
        if (!name_match)
            for (const auto& f : schema->fields) any_field = any_field || shown(kit::humanize(f.label.empty() ? f.name : f.label));
        if (!name_match && !any_field) {
            ImGui::PopID();
            continue;
        }
        if (any_field) ImGui::SetNextItemOpen(true);
        const kit::CategoryStyle cs = kit::category_style(schema->category);
        bool keep_comp = true;
        const std::string_view badge = experience_ == Experience::Expert ? std::string_view(schema->category) : std::string_view{};
        const bool comp_open = kit::component_card(comp_header.c_str(), cs.icon, cs.color, &keep_comp, badge);
        component_card_menu(e, schema->name);
        if (comp_open) {
            const std::vector<std::string> overridden = prefab_overridden_fields(s, e, schema->name);
            // Studio 3: the everyday fields first; input actions fold into "Controls" and fine
            // tuning (FieldOptions::advanced) into "Advanced". Expert, or a property filter, shows
            // every field in place.
            const auto draw_field = [&](const scene::FieldInfo& f) {
                if (!name_match && !shown(kit::humanize(f.label.empty() ? f.name : f.label))) return;
                changed |= field_edit(f, comp, db_.get(), &s);
                // Overridden prefab fields (ADR-0297): an accent bar at the left edge and a
                // right-click "Revert to prefab".
                const bool whole = std::find(overridden.begin(), overridden.end(), std::string()) != overridden.end();
                // An array field is marked when any of its elements is overridden (ADR-0482).
                const auto mine = [&](const std::string& o) { return o == f.name || (o.starts_with(f.name + "[") && o.ends_with("]")); };
                if (!whole && std::none_of(overridden.begin(), overridden.end(), mine)) return;
                const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
                const float x = ImGui::GetWindowPos().x + 2.0f;
                ImGui::GetWindowDrawList()->AddRectFilled({x, lo.y}, {x + 3.0f, hi.y}, ImGui::GetColorU32(ui::tokens::kInfo));
                if (ImGui::IsItemHovered() && !ImGui::IsItemActive())
                    ImGui::SetTooltip("Overridden in this scene; right-click to take it from the prefab");
                if (ImGui::BeginPopupContextItem(("##revert_" + f.name).c_str())) {
                    ImGui::BeginDisabled(play_state_ != PlayState::Editing);
                    if (ImGui::MenuItem(whole ? "Revert Component to Prefab" : "Revert to Prefab"))
                        pending_field_revert_ = std::pair{schema->name, whole ? std::string() : f.name};
                    ImGui::EndDisabled();
                    ImGui::EndPopup();
                }
            };
            const auto is_control = [](const scene::FieldInfo& f) {
                return f.kind == scene::FieldKind::String && std::string_view(f.name).ends_with("_action");
            };
            const bool flat = experience_ == Experience::Expert || !inspector_filter_.empty();
            std::size_t n_controls = 0, n_advanced = 0;
            for (const auto& f : schema->fields) {
                if (!flat && is_control(f)) ++n_controls;
                else if (!flat && f.advanced) ++n_advanced;
                else if (flat || f.section.empty()) draw_field(f);
            }
            const auto fold = [&](const char* title, std::size_t n, const char* tip, auto pick) {
                if (n == 0) return;
                // A fold with a prefab-overridden field opens, so the override marker is seen.
                for (const auto& f : schema->fields)
                    if (pick(f) && std::any_of(overridden.begin(), overridden.end(), [&](const std::string& o) {
                            return o.empty() || o == f.name || o.starts_with(f.name + "[");
                        }))
                        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
                const std::string head = std::format("{} ({})###fold_{}", title, n, title);
                const bool open = ImGui::TreeNodeEx(head.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
                kit::tooltip(tip);
                if (!open) return;
                for (const auto& f : schema->fields)
                    if (pick(f)) draw_field(f);
                ImGui::TreePop();
            };
            fold("Controls", n_controls, "Which input actions drive this component (Project Settings > Input)", is_control);
            // Sectioned fields (ADR-1286), one fold per section in first-use order.
            if (!flat) {
                std::vector<std::string_view> sections;
                for (const auto& f : schema->fields)
                    if (!f.section.empty() && !f.advanced && !is_control(f) &&
                        std::find(sections.begin(), sections.end(), f.section) == sections.end())
                        sections.push_back(f.section);
                for (const std::string_view sec : sections) {
                    const auto in = [&](const scene::FieldInfo& f) { return f.section == sec && !f.advanced && !is_control(f); };
                    const auto n = static_cast<std::size_t>(std::count_if(schema->fields.begin(), schema->fields.end(), in));
                    fold(std::string(sec).c_str(), n, "", in);
                }
            }
            fold("Advanced", n_advanced, "Fine tuning; the defaults suit most games",
                 [&](const scene::FieldInfo& f) { return f.advanced && !is_control(f); });
            // Behaviour tree fields get a shortcut into the Behaviour Tree Editor.
            for (const auto& f : schema->fields) {
                if (f.kind != scene::FieldKind::String || f.hint != "behavior_tree" || !db_) continue;
                auto& tree = f.ref<std::string>(comp);
                ImGui::PushID(f.name.c_str());
                if (tree.empty()) {
                    if (kit::icon_text_button("New Tree", kit::Icon::Tree, true)) {
                        const auto* n = w.get<scene::Name>(e);
                        const std::string rel = suggested_behavior_tree_path(n ? n->value : std::string());
                        if (auto id = create_behavior_tree(rel); !id) {
                            notify("cannot create behaviour tree: " + id.error().message, true);
                        } else if (const auto* rec = db_->find(*id)) {
                            tree = rec->path;
                            changed = true;
                        }
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Create a new behaviour tree for this object and open it");
                } else {
                    if (kit::icon_text_button("Edit Tree", kit::Icon::Tree, false)) {
                        if (auto st = open_behavior_tree_path(tree); !st.ok()) notify(st.error().message, true);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open %s in the Behaviour Tree Editor", tree.c_str());
                }
                ImGui::PopID();
            }
        }
        if (!keep_comp) remove = true;
        if (remove) remove_schema = schema;
        ImGui::PopID();
    }
    if (remove_schema) {
        w.remove_raw(e, remove_schema->id);
        changed = true;
    }
    // Plugin components (ADR-0966): a plugin inspector when one is registered, otherwise
    // generic fields; data no loaded plugin owns is still kept and shown.
    changed |= draw_plugin_components(e);
    if (remove_camera) {
        w.remove<CameraComponent>(e);
        changed = true;
    }
    if (remove_light) {
        w.remove<LightComponent>(e);
        changed = true;
    }
    if (remove_mesh) {
        w.remove<MeshRendererComponent>(e);
        changed = true;
    }
    if (remove_sprite) {
        w.remove<SpriteComponent>(e);
        changed = true;
    }
    if (remove_rot) {
        w.remove<gameplay::RotatorComponent>(e);
        changed = true;
    }
    if (remove_osc) {
        w.remove<gameplay::OscillatorComponent>(e);
        changed = true;
    }
    if (remove_script) {
        w.remove<script::ScriptComponent>(e);
        changed = true;
    }

    draw_roles(e); // applied after the inspector frame, as its own undo step
    changed |= draw_add_component(e);
    return changed;
}

// Script path (drop a .luau asset), enable toggle, and the module's public fields. Fields keep the
// script's default until edited; edited values are stored as per-entity overrides.
bool Editor::inspect_script(script::ScriptComponent& c) {
    bool changed = ImGui::Checkbox(kit::prop("Enabled"), &c.enabled);
    changed |= ImGui::InputTextWithHint(kit::prop("Script"), "scripts/name.luau", &c.script);
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
            Uuid id;
            std::memcpy(&id, p->Data, sizeof(Uuid));
            if (const auto* rec = db_ ? db_->find(id) : nullptr; rec && rec->kind == assets::AssetKind::Script) {
                c.script = rec->path;
                changed = true;
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (c.script.empty()) {
        ImGui::TextDisabled("Drop a .luau or .vgraph file from Assets here.");
        return changed;
    }
    if (!edit_scripts_) return changed;
    auto props = edit_scripts_->describe(c.script);
    if (!props) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(ui::tokens::kDanger, "%s", props.error().message.c_str());
        ImGui::PopTextWrapPos();
        return changed;
    }
    if (!c.properties.is_object()) c.properties = json::Value::object();
    if (props->empty()) ImGui::TextDisabled("No public fields (declare e.g. `MyScript.speed = 5`).");
    for (const auto& info : *props) {
        ImGui::PushID(info.name.c_str());
        const std::string prop_label = kit::humanize(info.name) + "##" + info.name;
        const json::Value* over = c.properties.find(info.name);
        const json::Value& cur = over ? *over : info.default_value;
        bool edited = false;
        json::Value next;
        if (cur.is_number()) {
            float f = static_cast<float>(cur.as_number());
            if ((edited = ImGui::DragFloat(kit::prop(prop_label.c_str()), &f, 0.05f))) next = json::Value(static_cast<double>(f));
        } else if (cur.is_bool()) {
            bool b = cur.as_bool();
            if ((edited = ImGui::Checkbox(kit::prop(prop_label.c_str()), &b))) next = json::Value(b);
        } else if (cur.is_string()) {
            std::string str = cur.as_string();
            if ((edited = ImGui::InputText(kit::prop(prop_label.c_str()), &str))) next = json::Value(str);
        } else if (cur.is_array() && cur.size() == 3) {
            float v[3];
            for (std::size_t i = 0; i < 3; ++i) v[i] = static_cast<float>(cur[i].as_number());
            if ((edited = kit::axis_drag(prop_label.c_str(), v, 3, 0.05f))) {
                next = json::Value::array();
                for (float x : v) next.push(json::Value(static_cast<double>(x)));
            }
        } else {
            ImGui::TextDisabled("%s (unsupported type)", info.name.c_str());
        }
        if (edited) {
            c.properties.set(info.name, std::move(next));
            changed = true;
        }
        if (over) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Reset")) {
                json::Value kept = json::Value::object();
                for (const auto& [k, v] : c.properties.as_object())
                    if (k != info.name) kept.set(k, v);
                c.properties = std::move(kept);
                changed = true;
            }
        }
        ImGui::PopID();
    }
    return changed;
}

void Editor::draw_prefab_section(Entity e) {
    Scene& s = active_scene();
    const Entity root = scene::instance_root(s, e);
    if (root.is_null()) return;
    const auto* inst = s.world().get<scene::PrefabInstance>(root);
    const assets::AssetRecord* rec = db_ ? db_->find(inst->prefab) : nullptr;
    ImGui::PushStyleColor(ImGuiCol_Text, ui::tokens::kInfo);
    ImGui::TextWrapped("Prefab: %s%s", rec ? rec->path.c_str() : "(missing prefab asset)", root == e ? "" : "  (part)");
    ImGui::PopStyleColor();
    const bool editing = play_state_ == PlayState::Editing;
    const auto flush = [&] {
        if (pending_dirty_) {
            record_edit("Edit", std::move(pending_before_));
            pending_before_.clear();
            pending_dirty_ = false;
        }
    };
    ImGui::BeginDisabled(!rec || !editing);
    if (ImGui::Button("Apply")) {
        flush();
        if (auto st = apply_prefab(root); !st) notify("Apply failed: " + st.error().message, true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Write this instance to the prefab and update every instance");
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
        flush();
        if (auto st = revert_prefab(root); !st) notify("Revert failed: " + st.error().message, true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Discard overrides and match the prefab");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Unpack")) {
        flush();
        unpack_prefab(root);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Turn the instance into ordinary entities");
    if (rec && editing && !(prefab_stage_ && prefab_stage_->asset == inst->prefab)) {
        ImGui::SameLine();
        if (ImGui::Button("Open")) {
            flush();
            if (auto st = open_prefab(inst->prefab); !st) notify(st.error().message, true);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Edit the prefab on its own (prefab mode)");
    }
    if (root != e) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Select root")) select(root);
    }
    // Where the entity comes from (outermost prefab first) and what each level overrides.
    auto& cache = prefab_levels_cache_;
    const double now = ImGui::GetTime();
    if (cache.entity != s.uuid(e) || cache.time < 0.0 || now - cache.time > 0.5) {
        cache.entity = s.uuid(e);
        cache.time = now;
        cache.levels.clear();
        cache.error.clear();
        cache.removed.clear();
        if (auto lv = prefab_levels(e)) cache.levels = std::move(*lv);
        else cache.error = lv.error().message;
        if (root == e && !inst->removed.empty())
            if (auto p = load_prefab(inst->prefab)) cache.removed = scene::removed_parts(s, root, *p);
    }
    const auto level_label = [&](const scene::PrefabLevel& l) {
        const assets::AssetRecord* lr = db_ ? db_->find(l.asset) : nullptr;
        return lr ? lr->path : l.name;
    };
    if (!cache.error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ui::tokens::kWarning);
        ImGui::TextWrapped("%s", cache.error.c_str());
        ImGui::PopStyleColor();
    } else if (cache.levels.size() > 1) {
        std::string chain;
        for (std::size_t i = 1; i < cache.levels.size(); ++i) chain += (i > 1 ? " > " : "") + level_label(cache.levels[i]);
        ImGui::TextDisabled("From: %s", chain.c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Nested prefabs and bases this entity comes from, outer to inner.\n"
                              "An override at an outer level wins over the inner ones; scene overrides win over all.");
    }
    // Scene overrides of this entity (components that differ from the prefab on purpose).
    // One row per whole-component override and one per field override (ADR-0292), each with its
    // own Revert (ADR-0297); Apply always writes the whole component.
    std::vector<std::string> scene_overrides;
    std::vector<std::string> override_fields; // parallel: "" = the whole component
    {
        const Uuid local = cache.levels.empty() ? Uuid{} : cache.levels.front().local;
        for (const auto& o : inst->overrides) {
            if (!(root == e && cache.levels.empty()) && o.part != local) continue;
            bool dup = false;
            for (std::size_t i = 0; i < scene_overrides.size(); ++i)
                dup = dup || (scene_overrides[i] == o.component && override_fields[i] == o.field);
            if (dup) continue;
            scene_overrides.push_back(o.component);
            override_fields.push_back(o.field);
        }
    }
    if (!scene_overrides.empty() || !cache.removed.empty() ||
        std::any_of(cache.levels.begin(), cache.levels.end(), [](const scene::PrefabLevel& l) { return !l.overrides.empty(); })) {
        if (ImGui::TreeNodeEx("##prefab_overrides", ImGuiTreeNodeFlags_DefaultOpen, "Overrides")) {
            std::string pending_revert, pending_revert_field, pending_apply, pending_apply_field;
            std::size_t pending_level = 0;
            // Prefab entities deleted from this instance (ADR-0478); Apply on the instance deletes
            // them from the prefab, Restore brings one back.
            std::optional<Uuid> pending_restore;
            for (std::size_t ri = 0; ri < cache.removed.size(); ++ri) {
                ImGui::PushID(static_cast<int>(10000 + ri));
                ImGui::TextColored(ui::tokens::kWarning, "Deleted");
                ImGui::SameLine();
                ImGui::TextUnformatted(cache.removed[ri].name.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("(this scene)");
                ImGui::SameLine();
                ImGui::BeginDisabled(!editing);
                if (ImGui::SmallButton("Restore")) pending_restore = cache.removed[ri].part;
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("Bring this prefab entity back into the instance");
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            for (std::size_t oi = 0; oi < scene_overrides.size(); ++oi) {
                const std::string& c = scene_overrides[oi];
                ImGui::PushID(static_cast<int>(oi));
                ImGui::TextColored(ui::tokens::kInfo, "%s", c.c_str());
                if (!override_fields[oi].empty()) {
                    ImGui::SameLine();
                    ImGui::TextUnformatted(override_fields[oi].c_str());
                }
                ImGui::SameLine();
                ImGui::TextDisabled("(this scene)");
                ImGui::SameLine();
                ImGui::BeginDisabled(!editing);
                if (ImGui::SmallButton("Revert")) {
                    pending_revert = c;
                    pending_revert_field = override_fields[oi];
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip(override_fields[oi].empty() ? "Take this component from the prefab again"
                                                                  : "Take this field from the prefab again");
                ImGui::SameLine();
                if (ImGui::SmallButton("Apply...")) ImGui::OpenPopup("##apply_level");
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip(override_fields[oi].empty() ? "Write this component into a prefab this entity comes from"
                                                                  : "Write this field into a prefab this entity comes from");
                ImGui::EndDisabled();
                if (ImGui::BeginPopup("##apply_level")) {
                    for (std::size_t i = 0; i < cache.levels.size(); ++i)
                        if (ImGui::MenuItem(("Apply to " + level_label(cache.levels[i])).c_str())) {
                            pending_apply = c;
                            pending_apply_field = override_fields[oi];
                            pending_level = i;
                        }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            for (std::size_t i = 0; i < cache.levels.size(); ++i)
                for (const auto& c : cache.levels[i].overrides) {
                    ImGui::TextUnformatted(c.c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("(set by %s)", level_label(cache.levels[i]).c_str());
                }
            ImGui::TreePop();
            if (pending_restore) {
                flush();
                if (auto st = restore_prefab_part(root, *pending_restore); !st) notify("Restore failed: " + st.error().message, true);
            }
            if (!pending_revert.empty()) {
                flush();
                if (auto st = revert_prefab_override(e, pending_revert, pending_revert_field); !st)
                    notify("Revert failed: " + st.error().message, true);
            }
            if (!pending_apply.empty()) {
                flush();
                if (auto st = apply_prefab_override(e, pending_apply, pending_level, pending_apply_field); !st)
                    notify("Apply failed: " + st.error().message, true);
            }
        }
    }
    ImGui::Separator();
}

void Editor::draw_inspector() {
    g_layer_settings = project_ ? &project_->settings() : nullptr;
    if (!core_open_[2]) return;
    if (!ImGui::Begin(kInspectorWindow, &core_open_[2])) {
        ImGui::End();
        return;
    }
    prune_selection();
    kit::mark_anchor("panel.inspector", ImGui::GetWindowPos(),
                     ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
    const Entity e = selected();
    if (e.is_null()) {
        kit::empty_state(kit::Icon::Entity, "Nothing selected",
                         "Click something in the Viewport or the Hierarchy to see and change its settings here.");
        if (pending_dirty_) {
            record_edit("Edit", std::move(pending_before_));
            pending_dirty_ = false;
        }
    } else {
        const bool multi = selection_.size() > 1;
        if (multi) ImGui::TextColored(ui::tokens::kInfo, "%zu selected: changes apply to all", selection_.size());
        draw_prefab_section(e);
        begin_inspector_frame(e);
        const json::Value before_frame = multi ? active_scene().save_entity(e) : json::Value();
        const bool changed = inspect_components(e);
        if (changed && multi) apply_multi_edit(e, before_frame);
        if (changed) active_scene().update_transforms();
        end_inspector_frame(e, changed);
        if (auto r = std::exchange(pending_field_revert_, std::nullopt)) {
            if (pending_dirty_) {
                record_edit("Edit", std::move(pending_before_));
                pending_before_.clear();
                pending_dirty_ = false;
            }
            if (auto st = revert_prefab_override(e, r->first, r->second); !st) notify("Revert failed: " + st.error().message, true);
        }
        if (auto r = std::exchange(pending_role_, std::nullopt)) make_role(e, *r);
        // Character and vehicle tools come after the entity's own settings, so its name and
        // Transform are the first thing the Inspector shows (they used to sit below four cards).
        if (!multi) {
            draw_ragdoll_section(e);
            draw_foot_section(e);
            draw_ik_rig_section(e);
            draw_skeleton_section(e);
            draw_vehicle_section(e);
        }
        draw_network_section(e);
    }
    if (play_state_ != PlayState::Editing) {
        ImGui::Spacing();
        ImGui::TextColored(ui::tokens::kWarning, "Play mode: edits are temporary.");
    }
    ImGui::End();
}

// ---- assets & console ---------------------------------------------------------------------------

void Editor::draw_asset_item(const assets::AssetRecord& r) {
    ++asset_items_drawn_;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) click_asset(r, false);
    else if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) click_asset(r, true);
    if (ImGui::BeginPopupContextItem("##assetctx")) {
        draw_asset_selection_items(r); // bulk actions when several assets are selected (ADR-0589)
        if (r.kind == assets::AssetKind::Model && db_ && !db_->packaged()) {
            if (ImGui::MenuItem("Import Settings...")) (void)open_model_import_settings(r.uuid);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Scale, LODs, texture compression, lights and cameras of this model");
        }
        if (r.kind == assets::AssetKind::Texture) {
            if (ImGui::MenuItem("Import Settings...")) {
                import_texture_ = r.uuid;
                import_edit_ = assets::TextureImportSettings::from_json(r.settings);
            }
            if (ImGui::MenuItem("Create Sprite Sheet...")) sheet_texture_ = r.uuid;
            if (const std::string json_rel = atlas_json_for(r.uuid); !json_rel.empty()) {
                const std::string label = "Create Sprite Sheet from " + fs::Path(json_rel).filename().string();
                if (ImGui::MenuItem(label.c_str())) {
                    if (auto made = import_sprite_atlas(r.uuid); !made) notify(made.error().message, true);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Frames and tags from the Aseprite or TexturePacker JSON next to this image");
            }
            if (ImGui::MenuItem("Pack Folder into Atlas...")) {
                const auto slash = r.path.find_last_of('/');
                atlas_folder_ = slash == std::string::npos ? std::string() : r.path.substr(0, slash);
                atlas_popup_ = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Pack every image in this folder into one atlas texture and a sprite sheet");
            if (ImGui::MenuItem("Create Tile Set...")) tileset_texture_ = r.uuid;
            ImGui::Separator();
        }
        if (r.kind == assets::AssetKind::Prefab) {
            if (ImGui::MenuItem("Open Prefab", nullptr, false, play_state_ == PlayState::Editing)) {
                if (auto st = open_prefab(r.uuid); !st) notify(st.error().message, true);
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Edit the prefab on its own; Back to scene updates its instances");
            if (ImGui::MenuItem("Create Variant")) {
                if (auto v = create_prefab_variant(r.uuid); !v) notify("Create variant failed: " + v.error().message, true);
                else asset_focus_ = *v;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("New prefab based on this one: changes here flow into it except what it overrides");
            ImGui::Separator();
        }
        draw_asset_context_items(r);
        ImGui::EndPopup();
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kAssetPayload, &r.uuid, sizeof(Uuid));
        kit::icon(kit::icon_for(r.kind), kit::tint_for(r.kind));
        ImGui::SameLine();
        ImGui::TextUnformatted(r.path.c_str());
        if (const std::size_t n = selected_assets().size(); n > 1 && asset_selected(r.uuid))
            ImGui::TextDisabled("and %zu more (drop on a folder to move all)", n - 1);
        ImGui::EndDragDropSource();
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        if (r.kind == assets::AssetKind::Model) instantiate_asset(r.uuid);
        else if (r.kind == assets::AssetKind::Prefab) instantiate_prefab(r.uuid);
        else if ((r.kind == assets::AssetKind::Script && r.path.ends_with(".vgraph")) ||
                 (r.kind == assets::AssetKind::Shader && r.path.ends_with(".vmatgraph")) || r.path.ends_with(".vpcg")) {
            if (auto st = open_graph_editor(r.uuid); !st.ok()) notify(st.error().message, true);
        } else if (r.kind == assets::AssetKind::DataTable) {
            if (auto st = open_data_table(r.path); !st.ok()) notify(st.error().message, true);
        } else if (r.kind == assets::AssetKind::Curve) {
            if (auto st = open_curve(r.path); !st.ok()) notify(st.error().message, true);
        } else if (r.path.ends_with(".vbt")) {
            if (auto st = open_behavior_tree(r.uuid); !st.ok()) notify(st.error().message, true);
        } else if (r.kind == assets::AssetKind::Script) {
            const Entity e = selected();
            if (e.is_null()) {
                if (auto st = open_script(r.path); !st.ok()) notify(st.error().message, true);
            } else {
                auto before = capture(active_scene(), {active_scene().uuid(e)});
                auto& w = active_scene().world();
                if (!w.has<script::ScriptComponent>(e)) w.add<script::ScriptComponent>(e);
                w.get<script::ScriptComponent>(e)->script = r.path;
                record_edit("Assign script", std::move(before));
            }
        } else if (r.kind == assets::AssetKind::Audio && r.path.ends_with(".vsnd")) {
            if (auto st = open_graph_editor(r.uuid); !st.ok()) notify(st.error().message, true); // ADR-2512
        } else if (r.kind == assets::AssetKind::Audio) {
            if (auto* a = audio()) {
                if (auto st = a->play_one_shot(r.path, {.bus = audio::Bus::Ui}); !st) notify(st.error().message, true);
            }
        } else if (r.kind == assets::AssetKind::Material) {
            open_material_editor(r.uuid);
        } else if (r.kind == assets::AssetKind::SpriteSheet) {
            (void)assign_sprite_sheet(selected(), r.uuid);
        } else if (r.kind == assets::AssetKind::Tileset) {
            Entity e = selected();
            if (e.is_null()) {
                e = create_entity(Primitive::Empty);
                rename(e, "Tilemap");
            }
            (void)assign_tileset(e, r.uuid);
        } else if (r.kind == assets::AssetKind::Shader) {
            if (show_material_editor_) (void)set_editing_material_shader(r.uuid);
        } else if (r.kind == assets::AssetKind::Texture) {
            const Entity e = selected();
            if (auto* sp = e.is_null() ? nullptr : active_scene().world().get<SpriteComponent>(e)) {
                auto before = capture(active_scene(), {active_scene().uuid(e)});
                sp->texture_asset = r.uuid;
                record_edit("Assign texture", std::move(before));
            }
        }
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nUUID %s\nDouble-click: %s", r.path.c_str(), r.uuid.to_string().c_str(),
                                                  r.kind == assets::AssetKind::Model || r.kind == assets::AssetKind::Prefab
                                                      ? "add to scene"
                                                  : r.kind == assets::AssetKind::Texture ? "assign to selected sprite"
                                                  : r.kind == assets::AssetKind::Script
                                                      ? (selected().is_null() ? "open in your code editor" : "attach to selected entity")
                                                  : r.kind == assets::AssetKind::Audio  ? "preview"
                                                  : r.kind == assets::AssetKind::Material || r.kind == assets::AssetKind::DataTable || r.kind == assets::AssetKind::Curve ? "edit"
                                                  : r.kind == assets::AssetKind::Shader ? "use in the open material"
                                                  : r.kind == assets::AssetKind::SpriteSheet ? "animate the selected entity"
                                                  : r.kind == assets::AssetKind::Tileset ? "paint with it on the selected (or a new) entity"
                                                                                         : "-");
}

void Editor::draw_assets() {
    asset_items_drawn_ = 0;
    if (!core_open_[3]) return;
    assets_focused_ = false;
    if (!ImGui::Begin(kAssetsWindow, &core_open_[3])) {
        ImGui::End();
        return;
    }
    assets_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !asset_focus_.is_nil();
    kit::mark_anchor("panel.assets", ImGui::GetWindowPos(),
                     ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
    handle_asset_shortcuts();
    std::vector<assets::AssetRecord> all = db_ ? db_->records() : std::vector<assets::AssetRecord>{};
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
    std::vector<assets::AssetRecord> recs;
    for (const auto& r : all)
        if (asset_visible(r)) recs.push_back(r);
    asset_visible_.clear();
    for (const auto& r : recs) asset_visible_.push_back(r.uuid);

    // ---- toolbar: search, type, view, reimport, help ----
    {
        namespace tk = ui::tokens;
        const char* import_label = "Import";
        const float import_w =
            ImGui::CalcTextSize(import_label).x + ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.x * 2 + tk::kSpace2;
        const float tools_w =
            ImGui::GetFrameHeight() * 5 + tk::kSpace2 * 6 + import_w + (asset_grid_ ? 110 + tk::kSpace2 : 0);
        const float avail = ImGui::GetContentRegionAvail().x;
        const float type_w = std::clamp(avail * 0.22f, 110.0f, 170.0f);
        (void)kit::search_input("##asset_search", "Search assets", asset_search_,
                                std::max(120.0f, avail - type_w - tools_w - tk::kSpace4 * 2));
        ImGui::SameLine(0, tk::kSpace4);
        // Type filter: only kinds the project has, with how many of each.
        std::map<assets::AssetKind, std::size_t> kinds;
        for (const auto& r : all) ++kinds[r.kind];
        const std::string preview =
            asset_kind_filter_ ? std::string(asset_kind_label(*asset_kind_filter_)) : std::string("All types");
        ImGui::SetNextItemWidth(type_w);
        if (ImGui::BeginCombo("##asset_kind", preview.c_str())) {
            if (ImGui::Selectable("All types", !asset_kind_filter_)) asset_kind_filter_.reset();
            for (const auto& [k, n] : kinds) {
                const std::string item = std::format("{}  ({})##{}", asset_kind_label(k), n, static_cast<int>(k));
                if (ImGui::Selectable(item.c_str(), asset_kind_filter_ == k)) asset_kind_filter_ = k;
            }
            ImGui::EndCombo();
        }
        kit::tooltip("Show one type of asset");
        ImGui::SameLine();
        const float x = ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - tools_w);
        ImGui::SetCursorPosX(x);
        if (kit::icon_text_button(import_label, kit::Icon::Plus, true)) open_import_dialog();
        kit::tooltip("Copy images, 3D models, sounds or scripts into the project. You can also drop files on this window.");
        ImGui::SameLine(0, tk::kSpace2);
        if (asset_grid_) {
            ImGui::SetNextItemWidth(110);
            ImGui::SliderFloat("##tile", &asset_tile_size_, 32.0f, 256.0f, "%.0f px");
            kit::tooltip("Thumbnail size");
            ImGui::SameLine(0, tk::kSpace2);
        }
        if (kit::icon_button("##list", kit::Icon::Layout, "List: names, types and import status", !asset_grid_))
            asset_grid_ = false;
        ImGui::SameLine(0, tk::kSpace2);
        if (kit::icon_button("##grid", kit::Icon::Texture, "Grid: large thumbnails", asset_grid_)) asset_grid_ = true;
        ImGui::SameLine(0, tk::kSpace2);
        draw_asset_labels_button(); // labels and saved searches (ADR-0591)
        ImGui::SameLine(0, tk::kSpace2);
        if (kit::icon_button("##reimport", kit::Icon::Rotate, "Reimport every asset (after changing files outside Gamut)"))
            (void)reimport_assets();
        ImGui::SameLine(0, tk::kSpace2);
        (void)kit::icon_button("##assets_help", kit::Icon::Help,
                               "To add assets, click Import or drop files on the Studio window. Files copied into "
                               "the project's assets folder show up too (click to copy its path).\n\n"
                               "Double-click an asset to use it: models and prefabs are added to the scene, "
                               "materials open in the editor, sounds play.");
        if (ImGui::IsItemClicked() && platform_) platform_->set_clipboard(project_->assets_dir().string());
    }
    ImGui::Separator();

    if (all.empty()) {
        (void)kit::empty_state(kit::Icon::Folder, "No assets yet",
                               std::format("Drop images, 3D models (.glb, .gltf), sounds or scripts on this window, or click "
                                           "Import. They are copied into {}.",
                                           project_->assets_dir().string()));
        ImGui::End();
        return;
    }
    // Folder list on the left when there is room for it.
    const std::vector<std::string> folders = asset_folders();
    const bool sidebar = !folders.empty() && ImGui::GetContentRegionAvail().x > 520;
    if (sidebar) {
        ImGui::BeginChild("##asset_folders", ImVec2(170, 0), ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
        draw_asset_folders(folders);
        ImGui::EndChild();
        ImGui::SameLine();
    }
    ImGui::BeginChild("##asset_body");
    if (recs.empty()) {
        if (kit::empty_state(kit::Icon::Search, "Nothing matches",
                             std::format("{} asset{} hidden by the search, type or folder.", all.size(),
                                         all.size() == 1 ? " is" : "s are"),
                             "Show all assets")) {
            asset_search_.clear();
            asset_kind_filter_.reset();
            asset_folder_.clear();
        }
    }
    // Draws an asset's thumbnail aspect-fitted into a square cell (or its text icon).
    const auto draw_thumb = [this](const assets::AssetRecord& r, float cell) {
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p0, ImVec2(p0.x + cell, p0.y + cell), ImGui::GetColorU32(ui::tokens::kSurfaceRaised), ui::tokens::kRadiusSmall);
        if (auto t = asset_thumbnail(r.uuid)) {
            float w = cell, h = cell;
            if (t->aspect > 1.0f) h = cell / t->aspect;
            else w = cell * t->aspect;
            const ImVec2 a(p0.x + (cell - w) * 0.5f, p0.y + (cell - h) * 0.5f);
            if (t->uv_rotated) {
                // A rotated atlas frame (ADR-1523) is turned back a quarter turn: the image's
                // top-left lies at the region's top-right.
                dl->AddImageQuad(ImTextureRef(ui::UiContext::texture_id(t->texture)), a, ImVec2(a.x + w, a.y), ImVec2(a.x + w, a.y + h),
                                 ImVec2(a.x, a.y + h), ImVec2(t->uv.z, t->uv.y), ImVec2(t->uv.z, t->uv.w), ImVec2(t->uv.x, t->uv.w),
                                 ImVec2(t->uv.x, t->uv.y));
            } else {
                dl->AddImage(ImTextureRef(ui::UiContext::texture_id(t->texture)), a, ImVec2(a.x + w, a.y + h), ImVec2(t->uv.x, t->uv.y),
                             ImVec2(t->uv.z, t->uv.w));
            }
        } else {
            // Vector type icon until (or instead of) a rendered thumbnail; dimmed while one is pending.
            const bool pending = ThumbnailCache::supports(r.kind) && ThumbnailCache::renders(r.kind);
            const float isz = std::round(cell * 0.5f);
            ImVec4 tint = kit::tint_for(r.kind);
            if (pending) tint = ui::with_alpha(tint, 0.45f);
            kit::draw_icon(dl, kit::icon_for(r.kind), ImVec2(p0.x + (cell - isz) * 0.5f, p0.y + (cell - isz) * 0.5f), isz,
                           ImGui::GetColorU32(tint));
        }
        ImGui::Dummy(ImVec2(cell, cell));
    };
    if (asset_grid_) {
        if (ImGui::BeginChild("##assetgrid")) {
            const float cell = asset_tile_size_;
            const float pad = ImGui::GetStyle().ItemSpacing.x;
            const float label_h = ImGui::GetTextLineHeightWithSpacing();
            const int columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + pad) / (cell + pad)));
            // Only the rows of tiles in view are built (ADR-1257): thumbnails are requested for
            // what is on screen, not for the whole project.
            const int count = static_cast<int>(recs.size());
            ImGuiListClipper grid_clip;
            grid_clip.Begin((count + columns - 1) / columns);
            int scroll_index = -1; // Show Asset in Assets (ADR-1262)
            for (int i = 0; !asset_scroll_to_.is_nil() && i < count; ++i)
                if (recs[static_cast<std::size_t>(i)].uuid == asset_scroll_to_) scroll_index = i;
            if (scroll_index >= 0) grid_clip.IncludeItemByIndex(scroll_index / columns);
            while (grid_clip.Step())
            for (int gr = grid_clip.DisplayStart; gr < grid_clip.DisplayEnd; ++gr)
            for (int col = 0; col < columns && gr * columns + col < count; ++col) {
                const auto& r = recs[static_cast<std::size_t>(gr * columns + col)];
                ImGui::PushID(r.path.c_str());
                if (col > 0) ImGui::SameLine();
                if (gr * columns + col == scroll_index) {
                    ImGui::SetScrollHereY(0.4f);
                    asset_scroll_to_ = {};
                }
                ImGui::BeginGroup();
                const ImVec2 p0 = ImGui::GetCursorPos();
                ImGui::Selectable("##tile", asset_selected(r.uuid), ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_AllowOverlap,
                                  ImVec2(cell, cell + label_h));
                draw_asset_item(r);
                ImGui::SetCursorPos(p0);
                draw_thumb(r, cell);
                const std::string name = fs::Path(r.path).filename().string();
                std::string shown = name;
                while (shown.size() > 3 && ImGui::CalcTextSize(shown.c_str()).x > cell) shown = shown.substr(0, shown.size() - 4) + "..";
                ImGui::TextUnformatted(shown.c_str());
                ImGui::EndGroup();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    } else if (const float list_w = ImGui::GetContentRegionAvail().x; !recs.empty() &&
               // A narrow Assets dock keeps the Name column readable: Type goes first, then Status
               // Below these widths the extra columns squeezed names to "..." (2026-12-23).
               ImGui::BeginTable(list_w >= 460.0f ? "##assets3" : list_w >= 330.0f ? "##assets2" : "##assets1",
                                 list_w >= 460.0f ? 3 : list_w >= 330.0f ? 2 : 1,
                                 ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) {
        const bool show_type = list_w >= 330.0f, show_status = list_w >= 460.0f;
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        if (show_type) ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 120);
        if (show_status) ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableHeadersRow();
        const float row = ImGui::GetTextLineHeight() * 1.6f;
        ImGuiListClipper list_clip; // rows in view only (ADR-1257)
        list_clip.Begin(static_cast<int>(recs.size()));
        int scroll_index = -1; // Show Asset in Assets (ADR-1262)
        for (std::size_t i = 0; !asset_scroll_to_.is_nil() && i < recs.size(); ++i)
            if (recs[i].uuid == asset_scroll_to_) scroll_index = static_cast<int>(i);
        if (scroll_index >= 0) list_clip.IncludeItemByIndex(scroll_index);
        while (list_clip.Step())
        for (int ri = list_clip.DisplayStart; ri < list_clip.DisplayEnd; ++ri) {
            const auto& r = recs[static_cast<std::size_t>(ri)];
            ImGui::TableNextRow();
            if (ri == scroll_index) {
                ImGui::SetScrollHereY(0.4f);
                asset_scroll_to_ = {};
            }
            ImGui::TableNextColumn();
            ImGui::PushID(r.path.c_str());
            ImGui::Selectable("##row", asset_selected(r.uuid),
                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_AllowOverlap,
                              ImVec2(0, row));
            draw_asset_item(r);
            ImGui::SameLine(0, 0);
            draw_thumb(r, row);
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (row - ImGui::GetTextLineHeight()) * 0.5f);
            {
                const fs::Path path(r.path);
                const float text_y = ImGui::GetCursorPosY();
                ImGui::TextUnformatted(path.filename().string().c_str());
                if (const std::string folder = path.parent_path().generic_string(); !folder.empty()) {
                    ImGui::SameLine(0, ui::tokens::kSpace3);
                    ImGui::SetCursorPosY(text_y);
                    ImGui::TextColored(ui::tokens::kTextDisabled, "%s", folder.c_str());
                }
                for (const auto& l : r.labels) { // labels as #tags after the name (ADR-0591)
                    ImGui::SameLine(0, ui::tokens::kSpace2);
                    ImGui::SetCursorPosY(text_y);
                    ImGui::TextColored(ui::tokens::kAccent, "#%s", l.c_str());
                }
            }
            if (!show_status && !r.importer.empty()) {
                // The Status column is hidden: still flag files that need attention next to the name.
                const auto up = db_->is_up_to_date(r.uuid);
                if (!up || !*up) {
                    ImGui::SameLine(0, ui::tokens::kSpace2);
                    ImGui::TextColored(up ? ui::tokens::kWarning : ui::tokens::kDanger, up ? "(reimport)" : "(failed)");
                }
            }
            if (!show_type) {
                ImGui::PopID();
                continue;
            }
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ui::tokens::kTextMuted, "%s", asset_kind_label(r.kind));
            if (!show_status) {
                ImGui::PopID();
                continue;
            }
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            if (r.importer.empty()) ImGui::TextColored(ui::tokens::kTextMuted, "Ready");
            else {
                auto up = db_->is_up_to_date(r.uuid);
                if (up && *up) ImGui::TextColored(ui::tokens::kTextMuted, "Ready");
                else if (up) {
                    ImGui::TextColored(ui::tokens::kWarning, "Needs reimport");
                    kit::tooltip("The file changed since it was imported. Click the reimport button above.");
                } else {
                    ImGui::TextColored(ui::tokens::kDanger, "Import failed");
                    kit::tooltip("This file could not be imported. Check the Console and the Problems panel.");
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild(); // ##asset_body
    if (!import_texture_.is_nil()) ImGui::OpenPopup("Texture Import Settings");
    if (ImGui::BeginPopupModal("Texture Import Settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto* tex = db_ ? db_->find(import_texture_) : nullptr;
        ImGui::Text("%s", tex ? tex->path.c_str() : "?");
        if (project_) {
            // Saved presets (ADR-0605): apply one, or save these settings for other textures.
            static std::string preset_message;
            json::Value js = import_edit_.to_json();
            if (import_presets_ui::preset_row(project_->root(), "texture", js, preset_message))
                import_edit_ = assets::TextureImportSettings::from_json(js);
            ImGui::Separator();
        }
        int filter = import_edit_.nearest ? 1 : 0;
        const char* filters[] = {"Linear (smooth)", "Nearest (pixel art)"};
        if (ImGui::Combo("Filter", &filter, filters, 2)) import_edit_.nearest = filter == 1;
        ImGui::Checkbox("sRGB colour", &import_edit_.srgb);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Off for data textures (normal, metallic-roughness maps)");
        ImGui::Checkbox("Mipmaps", &import_edit_.mipmaps);
        {
            bool cutout = import_edit_.alpha_coverage_cutoff > 0.0f;
            ImGui::BeginDisabled(!import_edit_.mipmaps);
            if (ImGui::Checkbox("Preserve alpha coverage", &cutout)) import_edit_.alpha_coverage_cutoff = cutout ? 0.5f : 0.0f;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("For alpha-tested (cutout) foliage and fences: keeps them from fading away with distance");
            if (cutout) ImGui::SliderFloat("Alpha cutoff", &import_edit_.alpha_coverage_cutoff, 0.01f, 0.99f, "%.2f");
            ImGui::EndDisabled();
        }
        ImGui::Checkbox("Flip Y", &import_edit_.flip_y);
        int max_size = static_cast<int>(import_edit_.max_size);
        if (ImGui::InputInt("Max Size", &max_size, 256)) import_edit_.max_size = static_cast<std::uint32_t>(std::clamp(max_size, 1, 16384));
        {
            // Presets plus whatever custom codec list the .meta already holds.
            const char* presets[] = {"none", "auto", "small", "bc7", "astc4x4", "astc6x6"};
            const char* labels[] = {"None (RGBA8)", "Auto (BC7 + ASTC 4x4)", "Small (BC1 + ASTC 6x6)", "Desktop only (BC7)",
                                    "Mobile only (ASTC 4x4)", "Mobile small (ASTC 6x6)"};
            int current = -1;
            for (int i = 0; i < 6; ++i)
                if (import_edit_.compression == presets[i]) current = i;
            if (ImGui::BeginCombo("GPU Compression", current >= 0 ? labels[current] : import_edit_.compression.c_str())) {
                for (int i = 0; i < 6; ++i)
                    if (ImGui::Selectable(labels[i], i == current)) import_edit_.compression = presets[i];
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Block-compressed copies baked by the cooker; each device loads the first one it supports");
            ImGui::Checkbox("Thorough encoding", &import_edit_.compression_thorough);
        }
        if (ImGui::Button("Apply")) {
            if (auto st = queue_texture_import_settings(import_texture_, import_edit_); !st) notify(st.error().message, true);
            import_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            import_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    draw_model_import_settings();
    if (rename_popup_) {
        ImGui::OpenPopup("Rename Selected");
        rename_popup_ = false;
    }
    if (ImGui::BeginPopupModal("Rename Selected", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        // ADR-1242: find/replace, then the pattern; the preview shows the first names it gives.
        ImGui::Text("%zu selected, numbered in Hierarchy order", selection_.size());
        ImGui::InputText("Find", &rename_dialog_.find);
        ImGui::InputText("Replace with", &rename_dialog_.replace);
        // ADR-1453: regular expressions, case-blind finding and a case change.
        ImGui::Checkbox("Regex", &rename_dialog_.regex);
        kit::tooltip("Read Find as a regular expression; $1..$9 in Replace with insert its groups and $& the whole match");
        ImGui::SameLine();
        ImGui::Checkbox("Match case", &rename_dialog_.match_case);
        ImGui::SameLine();
        {
            static constexpr const char* kCases[] = {"Keep case", "lower case", "UPPER CASE", "Title Case"};
            int lc = static_cast<int>(rename_dialog_.letter_case);
            ImGui::SetNextItemWidth(120);
            if (ImGui::Combo("##case", &lc, kCases, 4)) rename_dialog_.letter_case = static_cast<RenameCase>(lc);
            kit::tooltip("Changes the case of the old name after Find/Replace (ASCII letters)");
        }
        if (auto st = batch_rename_check(rename_dialog_); !st) ImGui::TextColored(ui::tokens::kDanger, "%s", st.error().message.c_str());
        ImGui::InputText("New name", &rename_dialog_.pattern);
        kit::tooltip("{name} is the old name (after Find/Replace); # is the number, ## pads it to two digits; {n} is the plain number");
        ImGui::InputInt("Start at", &rename_dialog_.start);
        ImGui::InputInt("Step", &rename_dialog_.step);
        ImGui::Separator();
        for (const auto& [from, to] : preview_rename_selected(rename_dialog_)) ImGui::Text("%s  ->  %s", from.c_str(), to.c_str());
        if (selection_.size() > 8) ImGui::TextDisabled("...");
        ImGui::Separator();
        if (ImGui::Button("Rename") || ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            const std::size_t n = rename_selected(rename_dialog_);
            notify(std::format("Renamed {} {}", n, n == 1 ? "object" : "objects"), false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!sheet_texture_.is_nil()) ImGui::OpenPopup("Create Sprite Sheet");
    if (ImGui::BeginPopupModal("Create Sprite Sheet", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto* tex = db_ ? db_->find(sheet_texture_) : nullptr;
        ImGui::Text("Slice %s into a grid of frames", tex ? tex->path.c_str() : "?");
        ImGui::InputInt("Columns", &sheet_columns_);
        ImGui::InputInt("Rows", &sheet_rows_);
        ImGui::DragFloat("FPS", &sheet_fps_, 0.5f, 0.5f, 120.0f);
        sheet_columns_ = std::clamp(sheet_columns_, 1, 256);
        sheet_rows_ = std::clamp(sheet_rows_, 1, 256);
        if (ImGui::Button("Create")) {
            auto made = create_sprite_sheet(sheet_texture_, static_cast<std::uint32_t>(sheet_columns_),
                                            static_cast<std::uint32_t>(sheet_rows_), sheet_fps_);
            if (!made) notify(made.error().message, true);
            sheet_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            sheet_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (atlas_popup_) {
        ImGui::OpenPopup("Pack Sprite Atlas");
        atlas_popup_ = false;
    }
    if (ImGui::BeginPopupModal("Pack Sprite Atlas", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const std::vector<Uuid> images = atlas_candidates(atlas_folder_);
        ImGui::Text("Pack %zu images from %s/", images.size(), atlas_folder_.empty() ? "assets" : atlas_folder_.c_str());
        ImGui::InputText("Atlas name", atlas_name_, sizeof(atlas_name_));
        ImGui::InputInt("Padding", &atlas_padding_);
        atlas_padding_ = std::clamp(atlas_padding_, 0, 64);
        const char* sizes[] = {"512", "1024", "2048", "4096", "8192"};
        int size_index = 0;
        while (size_index < 4 && (512 << size_index) < atlas_max_size_) ++size_index;
        if (ImGui::Combo("Max size", &size_index, sizes, 5)) atlas_max_size_ = 512 << size_index;
        ImGui::DragFloat("Pixels per unit", &atlas_ppu_, 1.0f, 0.0f, 4096.0f);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("0 keeps the Sprite's size; otherwise each frame is drawn at its pixel size / this");
        ImGui::DragFloat("FPS", &atlas_fps_, 0.5f, 0.5f, 120.0f);
        ImGui::TextDisabled("Numbered names (run_01, run_02) become clips");
        ImGui::BeginDisabled(images.empty() || atlas_name_[0] == 0);
        if (ImGui::Button("Pack")) {
            assets::AtlasPackOptions o;
            o.padding = static_cast<std::uint32_t>(atlas_padding_);
            o.max_size = static_cast<std::uint32_t>(atlas_max_size_);
            o.pixels_per_unit = atlas_ppu_;
            o.fps = atlas_fps_;
            const std::string rel = (atlas_folder_.empty() ? std::string() : atlas_folder_ + "/") + atlas_name_;
            if (auto made = pack_sprite_atlas(images, rel, o); !made) notify(made.error().message, true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (tiled_popup_) {
        ImGui::OpenPopup("Import Tiled Map");
        tiled_popup_ = false;
    }
    if (ImGui::BeginPopupModal("Import Tiled Map", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        // Listed once per open, not per frame: the listing walks the assets folder.
        if (ImGui::IsWindowAppearing()) tiled_map_list_ = tiled_maps();
        ImGui::DragFloat("Pixels per unit", &tiled_ppu_, 1.0f, 0.0f, 4096.0f);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("0 makes each tile one unit; otherwise a tile is its pixel size / this");
        if (tiled_map_list_.empty())
            ImGui::TextDisabled("No .tmj files in assets/. Export the map from Tiled as JSON into the project.");
        for (const std::string& m : tiled_map_list_) {
            ImGui::PushID(m.c_str());
            if (ImGui::Button("Import")) {
                assets::TiledProjectOptions o;
                o.pixels_per_unit = tiled_ppu_;
                if (auto made = import_tiled_map(m, o); !made) notify(m + ": " + made.error().message, true);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(m.c_str());
            ImGui::PopID();
        }
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!tileset_texture_.is_nil()) ImGui::OpenPopup("Create Tile Set");
    if (ImGui::BeginPopupModal("Create Tile Set", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto* tex = db_ ? db_->find(tileset_texture_) : nullptr;
        ImGui::Text("Slice %s into a grid of tiles", tex ? tex->path.c_str() : "?");
        ImGui::InputInt("Columns", &tileset_columns_);
        ImGui::InputInt("Rows", &tileset_rows_);
        tileset_columns_ = std::clamp(tileset_columns_, 1, 256);
        tileset_rows_ = std::clamp(tileset_rows_, 1, 256);
        const char* collisions[] = {"None", "Solid", "One-way"};
        ImGui::Combo("Collision", &tileset_collision_, collisions, 3);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Default for every tile; edit per-tile overrides in the .vtileset file");
        if (ImGui::Button("Create")) {
            auto made = create_tileset(tileset_texture_, static_cast<std::uint32_t>(tileset_columns_),
                                       static_cast<std::uint32_t>(tileset_rows_),
                                       static_cast<tilemap::TileCollision>(std::clamp(tileset_collision_, 0, 2)));
            if (!made) notify(made.error().message, true);
            tileset_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            tileset_texture_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::End();
}

// ---- input actions -------------------------------------------------------------------------------

void Editor::draw_input_actions() {
    if (!show_input_actions_ || !project_) return;
    ImGui::SetNextWindowSize(ImVec2(720, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Input Actions", &show_input_actions_)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Scripts read these with input.action(\"jump\"), input.value(\"move_x\") and "
                       "input.vector(\"move_x\", \"move_y\"). Changes are saved to gamut.project.");
    if (!input_error_.empty()) ImGui::TextColored(ui::tokens::kDanger, "%s", input_error_.c_str());
    ImGui::Separator();

    gameplay::InputMap map = project_->settings().input;
    bool changed = false;
    int remove_action = -1;
    const auto binding_chips = [&](gameplay::InputAction& a, std::vector<gameplay::InputBinding>& list, bool negative) {
        int remove = -1;
        // Items flow left to right and wrap onto indented lines when the row is full.
        const ImGuiStyle& style = ImGui::GetStyle();
        const auto fit = [&](float width) {
            if (ImGui::GetContentRegionAvail().x < width) {
                ImGui::NewLine();
                ImGui::SetCursorPosX(90);
            }
        };
        for (std::size_t i = 0; i < list.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const std::string label = gameplay::binding_to_string(list[i]) + "  x";
            fit(ImGui::CalcTextSize(label.c_str()).x + style.FramePadding.x * 2);
            if (ImGui::SmallButton(label.c_str())) remove = static_cast<int>(i);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove this binding");
            ImGui::PopID();
            ImGui::SameLine();
        }
        if (remove >= 0) {
            list.erase(list.begin() + remove);
            changed = true;
        }
        const bool listening = capture_action_ == a.name && capture_negative_ == negative;
        fit(ImGui::CalcTextSize(listening ? "press a control... (Esc cancels)" : "+ Listen").x + style.FramePadding.x * 2);
        if (ImGui::SmallButton(listening ? "press a control... (Esc cancels)" : "+ Listen")) {
            if (listening) cancel_binding_capture();
            else begin_binding_capture(a.name, negative);
        }
        // Or type a control by name (e.g. Escape, which Listen uses to cancel).
        ImGui::SameLine();
        fit(130);
        std::string& text = binding_text_[a.name + (negative ? "-" : "+")];
        ImGui::SetNextItemWidth(130);
        if (ImGui::InputTextWithHint("##type", "or type + Enter", &text, ImGuiInputTextFlags_EnterReturnsTrue)) {
            if (auto b = gameplay::parse_binding(text)) {
                list.push_back(*b);
                changed = true;
                text.clear();
            } else {
                input_error_ = b.error().message;
            }
        }
    };
    for (std::size_t ai = 0; ai < map.actions.size(); ++ai) {
        auto& a = map.actions[ai];
        ImGui::PushID(static_cast<int>(ai));
        const bool axis = !a.negative.empty();
        const bool open = ImGui::TreeNodeEx("##action", ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth,
                                            "%s   (%s)", a.name.c_str(), axis ? "axis" : "button");
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - 60));
        if (ImGui::SmallButton("Delete")) remove_action = static_cast<int>(ai);
        if (open) {
            std::string name = a.name;
            ImGui::SetNextItemWidth(200);
            if (ImGui::InputText("Name", &name, ImGuiInputTextFlags_EnterReturnsTrue) && !name.empty() && name != a.name) {
                a.name = name;
                changed = true;
            }
            ImGui::TextDisabled(axis ? "Positive" : "Bindings");
            ImGui::SameLine(90);
            ImGui::PushID("pos");
            binding_chips(a, a.positive, false);
            ImGui::PopID();
            if (axis) {
                ImGui::TextDisabled("Negative");
                ImGui::SameLine(90);
                ImGui::PushID("neg");
                binding_chips(a, a.negative, true);
                ImGui::PopID();
            } else if (ImGui::SmallButton("Make Axis")) {
                // An axis needs a negative side; start listening for it.
                begin_binding_capture(a.name, true);
            }
            float dz = a.dead_zone;
            ImGui::SetNextItemWidth(200);
            if (ImGui::SliderFloat("Dead zone", &dz, 0.0f, 0.9f, "%.2f")) a.dead_zone = dz;
            if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (remove_action >= 0) {
        map.actions.erase(map.actions.begin() + remove_action);
        changed = true;
    }
    ImGui::Separator();
    if (ImGui::Button("Add Action")) {
        int n = 1;
        std::string name = "action";
        while (map.find(name)) name = "action_" + std::to_string(++n);
        map.actions.push_back({.name = name});
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset to Defaults")) {
        map = gameplay::default_input_map();
        changed = true;
    }
    if (changed) {
        if (auto st = set_input_map(std::move(map)); !st) input_error_ = st.error().message;
        else input_error_.clear();
    }
    ImGui::End();
}

// ---- modals & shortcuts -------------------------------------------------------------------------

void Editor::draw_modals() {
    draw_recovery_modal();
    if (pending_action_ != Pending::None && !ImGui::IsPopupOpen("Unsaved Changes")) ImGui::OpenPopup("Unsaved Changes");
    if (ImGui::BeginPopupModal("Unsaved Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const std::size_t scripts = modified_script_count();
        const std::vector<std::string> unsaved = pending_action_ == Pending::OpenScene ? std::vector<std::string>{} : unsaved_documents();
        std::string what = !dirty() && scripts > 0 ? std::format("{} script{}", scripts, scripts == 1 ? "" : "s")
                                 : scripts > 0 ? std::format("{} and {} script{}", scene_path_.empty() ? "the untitled scene" : scene_path_, scripts, scripts == 1 ? "" : "s")
                                               : (scene_path_.empty() ? std::string("the untitled scene") : scene_path_);
        if (!unsaved.empty()) { // Quit / Close Project: every open document with edits (ADR-1266)
            what.clear();
            for (std::size_t i = 0; i < unsaved.size(); ++i)
                what += (i == 0 ? "" : i + 1 == unsaved.size() ? " and " : ", ") + unsaved[i];
        }
        ImGui::Text("Save changes to %s before %s?", what.c_str(),
                    pending_action_ == Pending::Quit ? "quitting" : pending_action_ == Pending::OpenScene ? "opening another scene" : "closing");
        ImGui::Spacing();
        const auto finish = [&] {
            const Pending a = pending_action_;
            pending_action_ = Pending::None;
            ImGui::CloseCurrentPopup();
            if (dirty() && project_) {
                remove_autosave(autosave_written_ ? autosave_scene_ : scene_path_); // Don't Save discards the autosave too
                autosave_written_ = false;
            }
            if (a == Pending::Quit) {
                quit_confirmed_ = true;
                if (platform_) platform_->request_quit();
            } else if (a == Pending::CloseProject) {
                close_project();
            } else if (a == Pending::OpenScene) {
                if (dirty()) undo_.mark_saved(); // Don't Save: the edits are dropped with the scene
                if (auto st = open_scene(pending_scene_); !st.ok()) notify(st.error().message, true);
                pending_scene_.clear();
            }
        };
        if (ImGui::Button("Save", ImVec2(110, 0))) {
            Status st;
            if (pending_action_ != Pending::OpenScene) st = save_unsaved_documents();
            else if (dirty()) { // scripts and asset editors stay open across scenes
                if (scene_path_.empty()) (void)save_scene_as("scenes/untitled");
                st = save_scene();
            }
            if (!st.ok()) notify(st.error().message, true);
            else finish();
        }
        ImGui::SameLine();
        if (ImGui::Button("Don't Save", ImVec2(110, 0))) finish();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(110, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            pending_action_ = Pending::None;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (show_save_as_) {
        ImGui::OpenPopup("Save Scene As");
        show_save_as_ = false;
        save_as_path_ = scene_path_.empty() ? "scenes/new_scene.vscene" : scene_path_;
    }
    if (ImGui::BeginPopupModal("Save Scene As", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Project-relative path:");
        ImGui::SetNextItemWidth(360);
        const bool enter = ImGui::InputText("##path", &save_as_path_, ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("Save", ImVec2(110, 0)) || enter) {
            if (auto st = save_scene_as(save_as_path_); !st.ok()) notify(st.error().message, true);
            else ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(110, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (show_code_editor_pref_) { // ADR-0504
        ImGui::OpenPopup("Code Editor");
        show_code_editor_pref_ = false;
        code_editor_edit_ = code_editor_command_;
    }
    if (ImGui::BeginPopupModal("Code Editor", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        bool studio = studio_script_editor_;
        if (ImGui::Checkbox("Open scripts in Studio's Script Editor", &studio)) set_studio_script_editor(studio);
        kit::tooltip("Off: scripts, Console errors and Problems open in the program below");
        ImGui::Spacing();
        ImGui::TextUnformatted("Command that opens a script (leave empty to find one for you):");
        ImGui::SetNextItemWidth(460);
        const bool enter = ImGui::InputTextWithHint("##cmd", "code -g {file}:{line}:{column}", &code_editor_edit_,
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::TextColored(ui::tokens::kTextMuted, "{file}, {line}, {column} and {project} are replaced. Empty: VS Code, VSCodium,\n"
                                           "Zed or Sublime Text when installed, else the program your system opens .luau with.");
        if (ImGui::Button("Save", ImVec2(110, 0)) || enter) {
            if (auto words = split_command_line(code_editor_edit_); !words) {
                notify(words.error().message, true);
            } else {
                set_code_editor_command(code_editor_edit_);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(110, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void Editor::handle_shortcuts() {
    const ImGuiIO& io = ImGui::GetIO();
    if (play_state_ == PlayState::Editing) note_selection_history(); // ADR-1253: before any early return
    if (io.WantTextInput || shortcuts_blocked()) return; // a key being recorded in Preferences is not a command
    const bool editing = play_state_ == PlayState::Editing;
    if (shortcut_pressed(ShortcutAction::CommandPalette)) {
        open_command_palette();
        return;
    }
    if (project_ && shortcut_pressed(ShortcutAction::FindInFiles)) {
        open_find_in_files();
        return;
    }
    if (shortcut_pressed(ShortcutAction::ZoomIn)) step_ui_scale(1);
    if (shortcut_pressed(ShortcutAction::ZoomOut)) step_ui_scale(-1);
    if (shortcut_pressed(ShortcutAction::ZoomReset)) step_ui_scale(0);
    // F2 renames the focused asset while the Assets panel has focus (as in Unity, Unreal and
    // Godot), renames a symbol in the Script Editor (ADR-1149); elsewhere it opens Help.
    // In the Hierarchy, F2 renames the selection in place (one object) or in the batch dialog.
    const bool hierarchy_rename = hierarchy_focused_ && editing && !selection_.empty();
    if (hierarchy_rename && shortcut_pressed(ShortcutAction::Help)) {
        if (selection_.size() == 1) begin_inline_rename(active_scene().find(selection_.front()));
        else rename_popup_ = true;
    } else if (!assets_focused_ && !script_editor_focused_ && shortcut_pressed(ShortcutAction::Help)) open_help();
    if (shortcut_pressed(ShortcutAction::PlayStop)) {
        if (editing) play();
        else stop();
    }
    if (play_state_ == PlayState::Paused && shortcut_pressed(ShortcutAction::StepFrame)) (void)step_frame();
    // Ctrl+1..4 switch the viewed player of a hosted session with in-editor clients (also while
    // the game has the keyboard, so testing several players needs no mouse).
    if (!editing && !play_clients_.empty()) {
        constexpr ImGuiKey keys[] = {ImGuiKey_1, ImGuiKey_2, ImGuiKey_3, ImGuiKey_4};
        for (std::size_t i = 0; i <= play_clients_.size() && i < 4; ++i)
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | keys[i])) set_view_peer(i);
    }
    // While the game has the keyboard, editor shortcuts other than Play/Stop stay out of its way.
    if (!editing && viewport_focused_) return;
    if (graph_focused_ || bt_focused_ || script_editor_focused_) return; // these editors handle their own save, undo and delete
    if (curve_focused_ || data_table_focused_) return;                    // so do these (ADR-1267)
    if (sequencer_focused_) { // the Sequencer's history is its own; Delete there removes keys, not entities
        if (editing && shortcut_pressed(ShortcutAction::Save) && seq_doc_ && seq_dirty_)
            if (auto st = save_sequence(); !st.ok()) notify(st.error().message, true);
        if (shortcut_pressed(ShortcutAction::Undo)) (void)sequence_undo();
        if (shortcut_pressed(ShortcutAction::Redo)) (void)sequence_redo();
        return;
    }
    // The Material Editor and String Tables have their own undo (ADR-0514, ADR-0562).
    const bool material_keys = material_focused_ || string_tables_focused_ || character_creator_focused_; // ADR-2662: the Creator too
    if (editing && shortcut_pressed(ShortcutAction::Save)) {
        if (scene_path_.empty()) show_save_as_ = true;
        else if (auto st = save_scene(); !st.ok()) notify(st.error().message, true);
    }
    if (!material_keys && shortcut_pressed(ShortcutAction::Undo)) undo();
    if (!material_keys && shortcut_pressed(ShortcutAction::Redo)) redo();
    if (shortcut_pressed(ShortcutAction::Duplicate)) duplicate_selected();
    if (shortcut_pressed(ShortcutAction::GroupSelected)) group_selected();
    const bool mouse_nav = ImGui::IsMouseDown(ImGuiMouseButton_Right);
    if (!mouse_nav && !assets_focused_ && shortcut_pressed(ShortcutAction::Delete)) delete_selected();
    if (!mouse_nav && shortcut_pressed(ShortcutAction::FrameSelected)) frame_selected();
    // Home also frames graphs and curves: only from the viewport or the Hierarchy here.
    if (!mouse_nav && (viewport_focused_ || hierarchy_focused_) && shortcut_pressed(ShortcutAction::FrameAll)) (void)frame_all();
    if (!mouse_nav && editing && shortcut_pressed(ShortcutAction::DropToFloor)) drop_to_floor();
    if (!mouse_nav && editing && !selection_.empty() && shortcut_pressed(ShortcutAction::RenameSelected)) rename_popup_ = true;
    if (!mouse_nav && editing && shortcut_pressed(ShortcutAction::ShowAllHidden)) show_all_editor_hidden();
    if (!mouse_nav && editing && shortcut_pressed(ShortcutAction::HideSelected)) toggle_hide_selected();
    if (!mouse_nav && editing && (viewport_focused_ || hierarchy_focused_) && !selection_.empty() &&
        shortcut_pressed(ShortcutAction::ToggleLockSelected))
        (void)toggle_lock_selected();
    if (!mouse_nav && editing && !selection_.empty() && shortcut_pressed(ShortcutAction::HideUnselected)) (void)hide_unselected();
    // Panels with their own Ctrl+A (curves, sequencer, assets, text) keep it: only here or the viewport.
    if (!mouse_nav && editing && (viewport_focused_ || hierarchy_focused_)) {
        if (shortcut_pressed(ShortcutAction::SelectAll)) {
            // While the Hierarchy is filtered, Ctrl+A takes what the search shows (as in Unity).
            if (hierarchy_focused_ && !hierarchy_filter_.empty()) (void)select_hierarchy_matches();
            else (void)select_all();
        }
        if (shortcut_pressed(ShortcutAction::InvertSelection)) (void)invert_selection();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::SelectSimilar)) (void)select_similar();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::Copy)) (void)copy_selected();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::Cut)) (void)cut_selected();
        if (shortcut_pressed(ShortcutAction::Paste)) (void)paste_entities();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::MoveToView)) (void)move_selected_to_view();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::AlignWithView)) (void)align_selected_with_view();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::SelectParent)) (void)select_parent();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::SelectChildren)) (void)select_children();
        if (!selection_.empty() && shortcut_pressed(ShortcutAction::ResetTransform)) (void)reset_selected_transform();
        if (shortcut_pressed(ShortcutAction::SelectionBack)) (void)selection_history_step(false);
        if (shortcut_pressed(ShortcutAction::SelectionForward)) (void)selection_history_step(true);
    }
    if (!mouse_nav) camera_bookmark_shortcuts();
    if (!mouse_nav && editing) selection_set_shortcuts();
    gizmo_shortcuts();
}

} // namespace gamut::editor
