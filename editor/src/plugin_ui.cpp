// SPDX-License-Identifier: Apache-2.0
// Studio side of gamut.editor.2 (ADR-0966): plugin panels, inspectors for plugin components,
// gizmos, Add Component entries and the ImGui-backed gamut.ui.1 table plugins draw with.
#include "gamut/editor/editor.hpp"
#include "gamut/editor/spline_edit.hpp"
#include "widgets.hpp"

#include "gamut/core/json.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/plugin/gamut_plugin.h"
#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

// The opaque GamutUi plugins receive: the component data an inspector edits (null for panels).
struct GamutUi {
    gamut::json::Value* data{nullptr};
    bool dirty{false};
};

namespace gamut::editor {

using namespace scene;

namespace {

const char* safe(const char* s) { return s ? s : ""; }

void ui_text(GamutUi*, const char* t) { ImGui::TextUnformatted(safe(t)); }
void ui_text_muted(GamutUi*, const char* t) { ImGui::TextDisabled("%s", safe(t)); }
void ui_heading(GamutUi*, const char* t) { ImGui::SeparatorText(safe(t)); }
void ui_separator(GamutUi*) { ImGui::Separator(); }
void ui_same_line(GamutUi*) { ImGui::SameLine(); }
int ui_button(GamutUi*, const char* label) { return ImGui::Button(safe(label)) ? 1 : 0; }
int ui_checkbox(GamutUi*, const char* label, int* value) {
    if (!value) return 0;
    bool b = *value != 0;
    if (!ImGui::Checkbox(safe(label), &b)) return 0;
    *value = b ? 1 : 0;
    return 1;
}
int ui_slider_float(GamutUi*, const char* label, float* v, float lo, float hi) {
    return v && ImGui::SliderFloat(safe(label), v, lo, hi) ? 1 : 0;
}
int ui_drag_float3(GamutUi*, const char* label, float v[3], float speed) {
    return v && ImGui::DragFloat3(safe(label), v, speed > 0.0f ? speed : 0.05f) ? 1 : 0;
}
int ui_input_text(GamutUi*, const char* label, char* buffer, std::size_t cap) {
    return buffer && cap > 0 && ImGui::InputText(safe(label), buffer, cap) ? 1 : 0;
}
int ui_color_edit(GamutUi*, const char* label, float rgba[4]) { return rgba && ImGui::ColorEdit4(safe(label), rgba) ? 1 : 0; }
int ui_combo(GamutUi*, const char* label, int* index, const char* items) {
    return index && items && ImGui::Combo(safe(label), index, items) ? 1 : 0;
}

// ---- Fields bound to the inspected component's JSON object ----
json::Value* field(GamutUi* ui, const char* key) {
    if (!ui || !ui->data || !ui->data->is_object() || !key || !*key) return nullptr;
    return ui->data;
}
void store(GamutUi* ui, const char* key, json::Value v) {
    ui->data->set(key, std::move(v));
    ui->dirty = true;
}
void read_floats(const json::Value* v, float* out, int n) {
    if (!v || !v->is_array()) return;
    const auto& a = v->as_array();
    for (int i = 0; i < n && i < static_cast<int>(a.size()); ++i) out[i] = a[static_cast<std::size_t>(i)].as_float(out[i]);
}
json::Value floats(const float* f, int n) {
    json::Value a = json::Value::array();
    for (int i = 0; i < n; ++i) a.push(f[i]);
    return a;
}
int f_float(GamutUi* ui, const char* key, const char* label, float lo, float hi, float fallback) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    float v = (*d)[key].as_float(fallback);
    const bool edited = hi > lo ? ImGui::SliderFloat(safe(label), &v, lo, hi) : ImGui::DragFloat(safe(label), &v, 0.05f);
    if (!edited || !std::isfinite(v)) return 0;
    store(ui, key, v);
    return 1;
}
int f_int(GamutUi* ui, const char* key, const char* label, int lo, int hi, int fallback) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    int v = static_cast<int>((*d)[key].as_int(fallback));
    const bool edited = hi > lo ? ImGui::SliderInt(safe(label), &v, lo, hi) : ImGui::DragInt(safe(label), &v);
    if (!edited) return 0;
    store(ui, key, v);
    return 1;
}
int f_bool(GamutUi* ui, const char* key, const char* label, int fallback) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    bool v = (*d)[key].as_bool(fallback != 0);
    if (!ImGui::Checkbox(safe(label), &v)) return 0;
    store(ui, key, v);
    return 1;
}
int f_text(GamutUi* ui, const char* key, const char* label, const char* fallback) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    std::string v = (*d)[key].as_string_or(safe(fallback));
    if (!ImGui::InputText(safe(label), &v)) return 0;
    store(ui, key, std::move(v));
    return 1;
}
int f_vec3(GamutUi* ui, const char* key, const char* label, const float fallback[3]) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    float v[3]{0, 0, 0};
    if (fallback) std::memcpy(v, fallback, sizeof v);
    read_floats(d->find(key), v, 3);
    if (!ImGui::DragFloat3(safe(label), v, 0.05f)) return 0;
    store(ui, key, floats(v, 3));
    return 1;
}
int f_color(GamutUi* ui, const char* key, const char* label, const float fallback[4]) {
    json::Value* d = field(ui, key);
    if (!d) return 0;
    float v[4]{1, 1, 1, 1};
    if (fallback) std::memcpy(v, fallback, sizeof v);
    read_floats(d->find(key), v, 4);
    if (!ImGui::ColorEdit4(safe(label), v)) return 0;
    store(ui, key, floats(v, 4));
    return 1;
}

const GamutUiV1 kUi{sizeof(GamutUiV1), &ui_text,     &ui_text_muted, &ui_heading,  &ui_separator, &ui_same_line,
                    &ui_button,        &ui_checkbox, &ui_slider_float, &ui_drag_float3, &ui_input_text, &ui_color_edit,
                    &ui_combo,         &f_float,     &f_int,         &f_bool,      &f_text,       &f_vec3,
                    &f_color};

// Generic editing for components without a plugin inspector: numbers, booleans and strings.
bool generic_fields(json::Value& data) {
    if (!data.is_object()) {
        ImGui::TextDisabled("(not an object)");
        return false;
    }
    bool changed = false;
    std::size_t shown = 0;
    for (auto& [key, value] : data.as_object()) {
        if (!key.empty() && key[0] == '$') continue; // version markers
        const std::string label = kit::humanize(key);
        ImGui::PushID(key.c_str());
        if (value.is_number()) {
            float f = value.as_float();
            if (ImGui::DragFloat(label.c_str(), &f, 0.05f) && std::isfinite(f)) {
                value = json::Value(f);
                changed = true;
            }
        } else if (value.is_bool()) {
            bool b = value.as_bool();
            if (ImGui::Checkbox(label.c_str(), &b)) {
                value = json::Value(b);
                changed = true;
            }
        } else if (value.is_string()) {
            std::string s = value.as_string();
            if (ImGui::InputText(label.c_str(), &s)) {
                value = json::Value(std::move(s));
                changed = true;
            }
        } else {
            ImGui::TextDisabled("%s: %s", label.c_str(), value.is_array() ? "list" : value.is_object() ? "group" : "empty");
        }
        ImGui::PopID();
        ++shown;
    }
    if (shown == 0) ImGui::TextDisabled("No settings");
    return changed;
}

} // namespace

const void* Editor::plugin_ui_interface(std::string_view name) noexcept {
    return name == GAMUT_UI_INTERFACE_1 ? &kUi : nullptr;
}

std::vector<plugin::PanelInfo> Editor::plugin_panels() const {
    return editor_plugins_ ? editor_plugins_->panels() : std::vector<plugin::PanelInfo>{};
}

void Editor::set_plugin_panel_open(std::string_view id, bool open) {
    if (open) open_plugin_panels_.insert(std::string(id));
    else open_plugin_panels_.erase(std::string(id));
}

bool Editor::plugin_panel_open(std::string_view id) const { return open_plugin_panels_.contains(std::string(id)); }

void Editor::run_requested_plugin_commands() {
    if (!editor_plugins_) return;
    for (const std::string& id : editor_plugins_->take_requested_commands()) {
        if (play_state_ != PlayState::Editing) break; // refused during Play; dropped
        if (auto st = run_plugin_command(id); !st.ok()) notify(st.error().message, true);
    }
}

void Editor::draw_plugin_panels() {
    run_requested_plugin_commands(); // queued by last frame's panels and inspectors
    if (!editor_plugins_ || open_plugin_panels_.empty()) return;
    for (const auto& p : editor_plugins_->panels()) {
        if (!open_plugin_panels_.contains(p.id)) continue;
        bool open = true;
        ImGui::SetNextWindowSize(ImVec2(320, 240), ImGuiCond_FirstUseEver);
        const std::string title = std::format("{}###plugin_panel_{}", p.title, p.id);
        if (ImGui::Begin(title.c_str(), &open)) {
            GamutUi ui;
            editor_plugins_->draw_panel(p.id, &ui, active_scene());
        }
        ImGui::End();
        if (!open) open_plugin_panels_.erase(p.id);
        ++plugin_panel_draws_;
    }
}

bool Editor::add_plugin_component_raw(Entity e, std::string_view component) {
    if (!editor_plugins_) return false;
    for (const auto& t : editor_plugins_->component_types()) {
        if (t.component != component) continue;
        ecs::World& w = active_scene().world();
        auto* u = w.get<UnknownComponents>(e);
        if (u)
            for (const auto& kv : u->components)
                if (kv.first == component) return false;
        auto defaults = json::parse(t.defaults_json);
        if (!u) u = &w.add<UnknownComponents>(e);
        u->components.emplace_back(t.component, defaults && defaults->is_object() ? *defaults : json::Value::object());
        return true;
    }
    return false;
}

Status Editor::set_plugin_component(Entity e, std::string_view component, json::Value data) {
    Scene& s = active_scene();
    if (e.is_null() || !s.world().alive(e)) return make_error(ErrorCode::InvalidArgument, "no such entity");
    if (!data.is_object()) return make_error(ErrorCode::InvalidArgument, "component data must be an object");
    auto* u = s.world().get<UnknownComponents>(e);
    json::Value* slot = nullptr;
    if (u)
        for (auto& kv : u->components)
            if (kv.first == component) slot = &kv.second;
    if (!slot) return make_error(ErrorCode::NotFound, std::format("the entity has no '{}' component", component));
    auto before = capture(s, {s.uuid(e)});
    *slot = std::move(data);
    record_edit("Edit " + std::string(component), std::move(before));
    return {};
}

bool Editor::remove_plugin_component(Entity e, std::string_view component) {
    Scene& s = active_scene();
    if (e.is_null() || !s.world().alive(e)) return false;
    auto* u = s.world().get<UnknownComponents>(e);
    if (!u) return false;
    auto before = capture(s, {s.uuid(e)});
    if (std::erase_if(u->components, [&](const auto& kv) { return kv.first == component; }) == 0) return false;
    if (u->components.empty()) s.world().remove<UnknownComponents>(e);
    record_edit("Remove " + std::string(component), std::move(before));
    return true;
}

bool Editor::draw_plugin_components(Entity e) {
    ecs::World& w = active_scene().world();
    auto* u = w.get<UnknownComponents>(e);
    if (!u || u->components.empty()) return false;
    bool changed = false;
    std::string remove;
    for (auto& [name, value] : u->components) {
        std::string label = name;
        std::string owner;
        if (editor_plugins_)
            for (const auto& t : editor_plugins_->component_types())
                if (t.component == name) {
                    label = t.label;
                    owner = t.plugin;
                }
        ImGui::PushID(name.c_str());
        const bool open = ImGui::CollapsingHeader(std::format("{}###plugin_comp", label).c_str(), ImGuiTreeNodeFlags_DefaultOpen);
        if (ImGui::BeginPopupContextItem("##plugin_comp_menu")) {
            if (ImGui::MenuItem("Remove Component")) remove = name;
            ImGui::EndPopup();
        }
        kit::tooltip((owner.empty() ? std::format("{}: no loaded plugin owns this; its data is kept as saved", name)
                                    : std::format("{} (plugin {})", name, owner))
                         .c_str());
        if (open) {
            if (editor_plugins_ && editor_plugins_->has_inspector(name)) {
                GamutUi ui{&value, false};
                editor_plugins_->draw_inspector(name, &ui, active_scene(), e);
                changed |= ui.dirty;
            } else {
                if (owner.empty()) ImGui::TextDisabled("Kept as saved (no plugin loaded for it)");
                changed |= generic_fields(value);
            }
            if (ImGui::SmallButton("Remove")) remove = name;
        }
        ImGui::PopID();
    }
    if (!remove.empty()) {
        std::erase_if(u->components, [&](const auto& kv) { return kv.first == remove; });
        if (u->components.empty()) w.remove<UnknownComponents>(e);
        changed = true;
    }
    return changed;
}

namespace {

json::Value* plugin_slot(Scene& s, Entity e, std::string_view component) {
    auto* u = e.is_null() || !s.world().alive(e) ? nullptr : s.world().get<UnknownComponents>(e);
    if (!u) return nullptr;
    for (auto& kv : u->components)
        if (kv.first == component) return &kv.second;
    return nullptr;
}

math::Vec3 read_point(const json::Value& data, std::string_view key) {
    const json::Value& v = data[key];
    if (!v.is_array() || v.size() != 3) return {};
    const math::Vec3 p{v[std::size_t{0}].as_float(), v[std::size_t{1}].as_float(), v[std::size_t{2}].as_float()};
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) ? p : math::Vec3{};
}

void write_point(json::Value& data, std::string_view key, math::Vec3 p) {
    json::Value a = json::Value::array();
    a.push(static_cast<double>(p.x));
    a.push(static_cast<double>(p.y));
    a.push(static_cast<double>(p.z));
    data.set(key, std::move(a));
}

constexpr float kHandlePickPixels = 9.0f;

} // namespace

bool Editor::plugin_handle_press(math::Vec2 pixel, math::Vec2 size, bool vertical) {
    plugin_handle_cancel();
    if (play_state_ != PlayState::Editing) return false;
    Scene& s = active_scene();
    const gizmo::View view = gizmo_view(size);
    const PluginHandle* best = nullptr;
    float best_d = kHandlePickPixels;
    for (const PluginHandle& h : plugin_handles_) {
        const auto p = view.project(h.world);
        if (!p) continue;
        const float d = std::hypot(p->x - pixel.x, p->y - pixel.y);
        if (d <= best_d) best_d = d, best = &h;
    }
    if (!best) return false;
    const Entity e = s.find(best->entity);
    json::Value* slot = plugin_slot(s, e, best->component);
    if (!slot) return false;
    PluginHandleDrag d;
    d.entity = best->entity;
    d.component = best->component;
    d.key = best->key;
    d.original = read_point(*slot, best->key);
    d.before = capture(s, {best->entity});
    const math::Vec3 w = s.world_matrix(e).transform_point(d.original);
    d.plane = spline_edit::drag_plane(view, w, {0, 1, 0}, vertical);
    const auto grab = spline_edit::drag_to(view, d.plane, pixel);
    d.grab = grab ? *grab - w : math::Vec3{};
    plugin_handle_drag_ = std::move(d);
    return true;
}

void Editor::plugin_handle_drag(math::Vec2 pixel, math::Vec2 size) {
    if (!plugin_handle_drag_) return;
    Scene& s = active_scene();
    const Entity e = s.find(plugin_handle_drag_->entity);
    json::Value* slot = plugin_slot(s, e, plugin_handle_drag_->component);
    if (!slot) {
        plugin_handle_drag_.reset();
        return;
    }
    const auto hit = spline_edit::drag_to(gizmo_view(size), plugin_handle_drag_->plane, pixel);
    if (!hit) return;
    const math::Mat4 world = s.world_matrix(e);
    math::Vec3 p = *hit - plugin_handle_drag_->grab;
    if (gizmo_.snap && gizmo_.steps.translate > 0) {
        const math::Vec3 start = world.transform_point(plugin_handle_drag_->original);
        const math::Vec3 d = p - start;
        const float st = gizmo_.steps.translate;
        p = start + math::Vec3{std::round(d.x / st) * st, std::round(d.y / st) * st, std::round(d.z / st) * st};
    }
    write_point(*slot, plugin_handle_drag_->key, math::inverse(world).transform_point(p));
}

bool Editor::plugin_handle_release() {
    if (!plugin_handle_drag_) return false;
    PluginHandleDrag d = std::move(*plugin_handle_drag_);
    plugin_handle_drag_.reset();
    Scene& s = active_scene();
    const json::Value* slot = plugin_slot(s, s.find(d.entity), d.component);
    if (!slot || read_point(*slot, d.key) == d.original) return false;
    record_edit(std::format("Move {} {}", d.component, d.key), std::move(d.before));
    return true;
}

void Editor::plugin_handle_cancel() {
    if (!plugin_handle_drag_) return;
    PluginHandleDrag d = std::move(*plugin_handle_drag_);
    plugin_handle_drag_.reset();
    Scene& s = active_scene();
    if (json::Value* slot = plugin_slot(s, s.find(d.entity), d.component)) write_point(*slot, d.key, d.original);
}

bool Editor::plugin_handle_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view) {
    ImGuiIO& io = ImGui::GetIO();
    const math::Vec2 mouse{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
    if (play_state_ != PlayState::Editing) {
        plugin_handle_cancel();
        return false;
    }
    bool consumed = false;
    if (plugin_handle_drag_ && handle_drag_view_ == view) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) plugin_handle_cancel();
        else if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) plugin_handle_drag(mouse, size);
        else plugin_handle_release();
        consumed = true;
    } else if (!plugin_handle_drag_ && usable && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        consumed = plugin_handle_press(mouse, size, io.KeyShift);
        if (consumed) handle_drag_view_ = view;
    }
    if (plugin_handles_.empty()) return consumed;
    const gizmo::View gv = gizmo_view(size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(origin.x, origin.y), ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (const PluginHandle& h : plugin_handles_) {
        const auto p = gv.project(h.world);
        if (!p) continue;
        const bool active = plugin_handle_drag_ && plugin_handle_drag_->entity == h.entity && plugin_handle_drag_->component == h.component &&
                            plugin_handle_drag_->key == h.key;
        const bool hot = !plugin_handle_drag_ && usable && std::hypot(p->x - mouse.x, p->y - mouse.y) <= kHandlePickPixels;
        const float r = active || hot ? 6.0f : 4.5f;
        const ImVec2 c(origin.x + p->x, origin.y + p->y);
        const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(h.color.x, h.color.y, h.color.z, h.color.w));
        dl->AddRectFilled(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), active || hot ? IM_COL32(255, 240, 170, 255) : col);
        dl->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), IM_COL32(20, 20, 24, 220), 0.0f, 1.5f);
        if (hot || active) {
            const std::string text = std::format("{}.{}  ({:.2f}, {:.2f}, {:.2f})", h.component, h.key, static_cast<double>(h.local.x), static_cast<double>(h.local.y), static_cast<double>(h.local.z));
            dl->AddText(ImVec2(c.x + 10, c.y + 6), IM_COL32(255, 240, 170, 255), text.c_str());
        }
    }
    dl->PopClipRect();
    return consumed;
}

std::size_t Editor::collect_plugin_gizmo_lines(Scene& s) {
    plugin_gizmo_scratch_.clear();
    plugin_handles_.clear();
    if (!editor_plugins_ || play_state_ != PlayState::Editing) return 0;
    const plugin::LineSink sink = [this](const float a[3], const float b[3], const float c[4]) {
        if (plugin_gizmo_scratch_.size() >= 65536) return; // a runaway plugin cannot flood the frame
        plugin_gizmo_scratch_.push_back({{a[0], a[1], a[2]}, {b[0], b[1], b[2]}, {c[0], c[1], c[2], c[3]}});
    };
    for (const Uuid& id : selection_) {
        const Entity e = s.find(id);
        if (e.is_null()) continue;
        const plugin::HandleSink handles = [&](std::string_view component, std::string_view key, const float c[4]) {
            if (plugin_handles_.size() >= 256) return;
            for (const PluginHandle& h : plugin_handles_)
                if (h.entity == id && h.component == component && h.key == key) return; // drawn twice
            const json::Value* slot = plugin_slot(s, e, component);
            if (!slot) return;
            PluginHandle h;
            h.entity = id;
            h.component = component;
            h.key = key;
            h.local = read_point(*slot, key);
            h.world = s.world_matrix(e).transform_point(h.local);
            h.color = {c[0], c[1], c[2], c[3]};
            plugin_handles_.push_back(std::move(h));
        };
        (void)editor_plugins_->draw_gizmos(s, e, sink, handles);
    }
    return plugin_gizmo_scratch_.size();
}

} // namespace gamut::editor
