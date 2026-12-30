// SPDX-License-Identifier: Apache-2.0
// The viewport transform tool: connects gizmo math (gizmo.cpp) to the selection, undo,
// prefab overrides, the viewport pointer and its tool strip.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/scene/prefab.hpp"

#include "gamut/runtime/scene_view.hpp"

#include <imgui.h>

#include <algorithm>
#include <format>
#include <string>

namespace gamut::editor {

using namespace scene;

namespace {
bool has_selected_ancestor(Scene& s, Entity e, const std::vector<Uuid>& selection) {
    for (Entity p = s.parent(e); !p.is_null(); p = s.parent(p))
        if (std::find(selection.begin(), selection.end(), s.uuid(p)) != selection.end()) return true;
    return false;
}
const char* gizmo_label(gizmo::Mode m) {
    switch (m) {
    case gizmo::Mode::Translate: return "Move";
    case gizmo::Mode::Rotate: return "Rotate";
    case gizmo::Mode::Scale: return "Scale";
    }
    return "Edit";
}
} // namespace

gizmo::View Editor::gizmo_view(math::Vec2 size) {
    size = {std::max(size.x, 1.0f), std::max(size.y, 1.0f)};
    if (runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD)
        return gizmo::View(camera_.camera2d(size.y).view_projection(size.x, size.y), size);
    const render::Camera3D cam = camera_.camera3d();
    return gizmo::View(cam.projection(size.x / size.y) * cam.view, size);
}

std::optional<gizmo::Frame> Editor::gizmo_frame() {
    if (play_state_ != PlayState::Editing || !gizmo_.visible) return std::nullopt;
    const Entity e = selected();
    if (e.is_null() || !active_scene().world().has<Transform>(e)) return std::nullopt;
    if (gizmo_active_) return gizmo_active_->frame();
    math::Vec3 t, sc;
    math::Quat r;
    math::decompose(active_scene().world_matrix(e), t, r, sc);
    gizmo::Frame f{t, {}};
    if (gizmo_.space == gizmo::Space::Local || gizmo_.mode == gizmo::Mode::Scale) f.orientation = math::normalize(r);
    return f;
}

gizmo::Handle Editor::gizmo_hover(math::Vec2 pixel, math::Vec2 size) {
    const auto frame = gizmo_frame();
    if (!frame) return gizmo::Handle::None;
    return gizmo::hit_test(gizmo_.mode, gizmo_view(size), *frame, pixel);
}

bool Editor::gizmo_press(math::Vec2 pixel, math::Vec2 size) {
    if (gizmo_active_) gizmo_cancel();
    const auto frame = gizmo_frame();
    if (!frame) return false;
    const gizmo::View view = gizmo_view(size);
    const gizmo::Handle h = gizmo::hit_test(gizmo_.mode, view, *frame, pixel);
    if (h == gizmo::Handle::None) return false;
    auto drag = gizmo::Drag::begin(gizmo_.mode, h, view, *frame, pixel);
    if (!drag) return false;
    Scene& s = active_scene();
    gizmo_targets_.clear();
    std::vector<Uuid> ids;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null() || !s.world().has<Transform>(e) || has_selected_ancestor(s, e, selection_)) continue;
        GizmoTarget t;
        t.id = u;
        t.local = *s.world().get<Transform>(e);
        math::decompose(s.world_matrix(e), t.position, t.rotation, t.scale);
        t.rotation = math::normalize(t.rotation);
        gizmo_targets_.push_back(t);
        ids.push_back(u);
        // Edits to a prefab part record overrides on the instance root: capture it for undo.
        if (const Entity root = instance_root(s, e); !root.is_null() && root != e) {
            const Uuid ru = s.uuid(root);
            if (std::find(ids.begin(), ids.end(), ru) == ids.end()) ids.push_back(ru);
        }
    }
    if (gizmo_targets_.empty()) return false;
    gizmo_before_ = capture(s, ids);
    gizmo_active_ = drag;
    gizmo_hot_ = h;
    return true;
}

void Editor::apply_gizmo_delta(const gizmo::Delta& d) {
    if (!gizmo_active_) return;
    Scene& s = active_scene();
    const gizmo::Frame& f = gizmo_active_->frame();
    const math::Quat finv = f.orientation.conjugate();
    for (const GizmoTarget& t : gizmo_targets_) {
        const Entity e = s.find(t.id);
        if (e.is_null()) continue;
        math::Vec3 pos = t.position, scale = t.scale;
        math::Quat rot = t.rotation;
        switch (gizmo_active_->mode()) {
        case gizmo::Mode::Translate: pos = t.position + d.translation; break;
        case gizmo::Mode::Rotate:
            pos = f.pivot + d.rotation.rotate(t.position - f.pivot);
            rot = math::normalize(d.rotation * t.rotation);
            break;
        case gizmo::Mode::Scale: {
            // Offsets from the pivot scale along the frame axes; each entity's own scale is
            // multiplied by the factors (exact for the active entity, whose axes are the frame).
            const math::Vec3 off = finv.rotate(t.position - f.pivot) * d.scale;
            pos = f.pivot + f.orientation.rotate(off);
            scale = t.scale * d.scale;
            break;
        }
        }
        Transform* tr = s.world().get<Transform>(e);
        const Entity parent = s.parent(e);
        if (gizmo_active_->mode() == gizmo::Mode::Translate) { // rotation and scale stay bit-exact
            tr->position = parent.is_null() ? pos : math::inverse(s.world_matrix(parent)).transform_point(pos);
        } else if (parent.is_null()) {
            tr->position = pos;
            tr->rotation = rot;
            tr->scale = scale;
        } else {
            const math::Mat4 local = math::inverse(s.world_matrix(parent)) * math::Mat4::trs(pos, rot, scale);
            math::decompose(local, tr->position, tr->rotation, tr->scale);
            tr->rotation = math::normalize(tr->rotation);
        }
    }
    s.update_transforms();
}

void Editor::gizmo_drag(math::Vec2 pixel, math::Vec2 size, bool invert_snap) {
    if (!gizmo_active_) return;
    const bool snap = gizmo_.snap != invert_snap;
    gizmo::Snap steps = gizmo_.steps;
    steps.origin = grid_.origin; // grid-aligned Move snapping measures from the grid origin (ADR-1577)
    gizmo::Delta d = gizmo_active_->update(gizmo_view(size), pixel, snap ? &steps : nullptr);
    vertex_snap_point_.reset();
    if (vertex_snap_held_ && gizmo_active_->mode() == gizmo::Mode::Translate) {
        // The pivot goes onto the vertex in all three axes, whichever handle was grabbed (as in Unreal).
        if (const auto v = vertex_snap_target(pixel, size)) {
            d.translation = *v - gizmo_active_->frame().pivot;
            vertex_snap_point_ = v;
        }
    } else if (surface_snap_held_ && gizmo_active_->mode() == gizmo::Mode::Translate) {
        // Surface snapping (ADR-0960): measured from where the drag began, so the result does not
        // depend on the previous frame's move.
        if (const auto hit = surface_snap_target(pixel, size)) {
            apply_gizmo_delta(gizmo::Delta{});
            const math::Vec3 pivot = gizmo_active_->frame().pivot;
            d.translation = surface_snap_pivot(*hit, pivot) - pivot;
            vertex_snap_point_ = hit->point;
        }
    }
    apply_gizmo_delta(d);
}

void Editor::gizmo_release() {
    if (!gizmo_active_) return;
    const gizmo::Mode mode = gizmo_active_->mode();
    Scene& s = active_scene();
    bool moved = false;
    for (const GizmoTarget& t : gizmo_targets_) {
        const Entity e = s.find(t.id);
        if (e.is_null()) continue;
        const Transform* tr = s.world().get<Transform>(e);
        if (tr->position != t.local.position || tr->rotation != t.local.rotation || tr->scale != t.local.scale) moved = true;
    }
    if (moved) {
        for (const GizmoTarget& t : gizmo_targets_)
            if (const Entity e = s.find(t.id); !e.is_null()) mark_prefab_overrides(e, gizmo_before_);
        record_edit(gizmo_label(mode), std::move(gizmo_before_));
    }
    gizmo_before_.clear();
    gizmo_targets_.clear();
    gizmo_active_.reset();
    gizmo_click_view_ = kNoGizmoView;
    vertex_snap_point_.reset();
}

void Editor::gizmo_cancel() {
    if (!gizmo_active_) return;
    Scene& s = active_scene();
    for (const GizmoTarget& t : gizmo_targets_)
        if (const Entity e = s.find(t.id); !e.is_null()) *s.world().get<Transform>(e) = t.local;
    s.update_transforms();
    gizmo_before_.clear();
    gizmo_targets_.clear();
    gizmo_active_.reset();
    gizmo_click_view_ = kNoGizmoView;
    vertex_snap_point_.reset();
}

// ---- UI -----------------------------------------------------------------------------------------

void Editor::gizmo_shortcuts() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || shortcuts_blocked() || play_state_ != PlayState::Editing || gizmo_active_) return;
    // While the right button flies the camera, W/E steer it instead.
    if (ImGui::IsMouseDown(ImGuiMouseButton_Right)) return;
    if (shortcut_pressed(ShortcutAction::GizmoMove)) gizmo_.mode = gizmo::Mode::Translate;
    if (shortcut_pressed(ShortcutAction::GizmoRotate)) gizmo_.mode = gizmo::Mode::Rotate;
    if (shortcut_pressed(ShortcutAction::GizmoScale)) gizmo_.mode = gizmo::Mode::Scale;
    if (shortcut_pressed(ShortcutAction::GizmoSpace))
        gizmo_.space = gizmo_.space == gizmo::Space::World ? gizmo::Space::Local : gizmo::Space::World;
}

void Editor::gizmo_viewport(math::Vec2 origin, math::Vec2 size, bool hovered, bool painting, int view) {
    // `view` is -1 for the main viewport or an extra viewport's index (ADR-1514); each keeps its
    // own hovered handle, and a drag is driven only by the view whose click started it.
    gizmo::Handle& hot = view < 0 ? gizmo_hot_ : extra_gizmo_hot_[view];
    ImGuiIO& io = ImGui::GetIO();
    const math::Vec2 mouse{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
    if (play_state_ != PlayState::Editing) {
        gizmo_cancel();
        hot = gizmo::Handle::None;
        return;
    }
    // API drags (tests, tools) have no view; the main viewport lets Escape cancel them.
    const bool owns = gizmo_click_view_ == view || (view < 0 && gizmo_click_view_ == kNoGizmoView);
    if (gizmo_active_ && owns) {
        // Drags started through the API (tests, tools) are driven by their caller; only a drag
        // started by a viewport click follows the mouse.
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            gizmo_cancel();
        } else if (gizmo_click_view_ == view) {
            vertex_snap_held_ = ImGui::IsKeyDown(ImGuiKey_V);
            surface_snap_held_ = io.KeyCtrl && io.KeyShift;
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) gizmo_drag(mouse, size, io.KeyCtrl && !io.KeyShift);
            else gizmo_release();
        }
    } else if (!gizmo_active_) {
        // Alt over a handle duplicates the selection and drags the copies (Unreal and Unity's
        // Alt+drag / Ctrl+D-and-move); Alt anywhere else still orbits.
        const bool usable = hovered && !painting && !ImGui::IsMouseDown(ImGuiMouseButton_Right) &&
                            !ImGui::IsMouseDown(ImGuiMouseButton_Middle);
        hot = usable ? gizmo_hover(mouse, size) : gizmo::Handle::None;
        if (usable && hot != gizmo::Handle::None && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (io.KeyAlt) duplicate_selected();
            const gizmo::Handle main_hot = gizmo_hot_;
            const bool pressed = gizmo_press(mouse, size);
            if (view >= 0) gizmo_hot_ = main_hot; // gizmo_press marks the main view's handle
            if (pressed) {
                gizmo_click_view_ = view;
                hot = gizmo_active_->handle();
            }
            if (view < 0) gizmo_consumed_click_ = pressed;
        }
    }

    // Draw.
    const auto frame = gizmo_frame();
    if (!frame) return;
    gizmo_draw_.clear();
    gizmo::build(gizmo_.mode, gizmo_view(size), *frame, gizmo_active_ && !owns ? gizmo::Handle::None : hot, gizmo_active_ ? &*gizmo_active_ : nullptr, gizmo_draw_);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(origin.x, origin.y), ImVec2(origin.x + size.x, origin.y + size.y), true);
    const auto at = [&](math::Vec2 p) { return ImVec2(origin.x + p.x, origin.y + p.y); };
    for (const auto& poly : gizmo_draw_.polygons) {
        std::vector<ImVec2> pts;
        pts.reserve(poly.points.size());
        for (const auto& p : poly.points) pts.push_back(at(p));
        dl->AddConvexPolyFilled(pts.data(), static_cast<int>(pts.size()), poly.color);
    }
    for (const auto& l : gizmo_draw_.lines) dl->AddLine(at(l.a), at(l.b), l.color, l.thickness);
    if (vertex_snap_point_) {
        // The vertex the pivot snapped to: a ringed dot, as Unreal marks its vertex snap.
        if (const auto p = gizmo_view(size).project(*vertex_snap_point_)) {
            dl->AddCircleFilled(at(*p), 4.0f, IM_COL32(255, 200, 60, 255));
            dl->AddCircle(at(*p), 8.0f, IM_COL32(255, 200, 60, 200), 0, 1.5f);
        }
    } else if (gizmo_active_ && vertex_snap_held_ && gizmo_active_->mode() == gizmo::Mode::Translate) {
        dl->AddCircle(io.MousePos, kVertexSnapPixels, IM_COL32(255, 200, 60, 110), 0, 1.0f); // search radius
    }
    if (gizmo_active_) {
        const std::string text = gizmo::describe(gizmo_active_->mode(), gizmo_active_->delta());
        const ImVec2 p(io.MousePos.x + 16, io.MousePos.y + 12);
        const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
        dl->AddRectFilled(ImVec2(p.x - 4, p.y - 2), ImVec2(p.x + ts.x + 4, p.y + ts.y + 2), IM_COL32(20, 20, 24, 210), 3.0f);
        dl->AddText(p, IM_COL32(255, 230, 150, 255), text.c_str());
    }
    dl->PopClipRect();
}

float Editor::viewport_bar_height() const {
    return ImGui::GetFrameHeight() + ui::tokens::kSpace2 * 4.0f;
}

float Editor::gizmo_strip_width() const {
    namespace tk = ui::tokens;
    const float side = ImGui::GetFrameHeight();
    // Six icon buttons, then the view-mode menu (Lit, Wireframe, ...) as in Unreal's viewport bar.
    const float base = side * 6.0f + tk::kSpace2 * 4.0f + tk::kSpace4 + tk::kSpace2 * 2.0f + tk::kSpace3 + tk::kSpace4 + view_mode_menu_width();
    // 3D: the projection menu and the camera speed chip follow the view mode.
    const float show = tk::kSpace2 + show_menu_width();
    return strip_three_d_ ? base + tk::kSpace2 + projection_menu_width() + tk::kSpace2 + speed_chip_width() + show : base + show;
}

float Editor::show_menu_width() const { return ImGui::CalcTextSize("Show").x + ui::tokens::kSpace3 * 2.0f; }

void Editor::set_viewport_view(ViewportView view) {
    if (view == camera_.view || view == ViewportView::Count) return;
    // Orthographic zoom is the height in world units; perspective keeps its orbit distance.
    // Switching keeps the focus point, so the selection stays centred.
    if (camera_.orthographic() == (view != ViewportView::Perspective)) {
        camera_.view = view;
        return;
    }
    std::swap(camera_.distance, ortho_saved_distance_);
    if (camera_.distance <= 0.0f) camera_.distance = std::max(ortho_saved_distance_, 1.0f);
    camera_.view = view;
}

// ---- pilot (Unreal's "Pilot actor") ----------------------------------------------------------
// The viewport looks through the piloted object; flying the camera moves and turns it. The whole
// session is one undo step, recorded when the pilot ejects.

void Editor::pilot(Entity e) {
    Scene& s = active_scene();
    if (piloting()) eject_pilot();
    if (e.is_null() || !s.world().alive(e) || play_state_ != PlayState::Editing ||
        runtime::scene_view_mode(s) == runtime::ViewMode::TwoD || !s.world().has<Transform>(e))
        return;
    s.update_transforms();
    pilot_ = s.uuid(e);
    pilot_moved_ = false;
    pilot_before_ = capture(s, {pilot_});
    pilot_saved_camera_ = camera_;
    set_viewport_view(ViewportView::Perspective);
    const math::Mat4 world = s.world_matrix(e);
    const math::Vec3 eye = world.transform_point({});
    math::Vec3 f = world.transform_point({0, 0, -1}) - eye; // cameras and lights face -Z
    f = math::length(f) > 1e-6f ? math::normalize(f) : math::Vec3{0, 0, -1};
    camera_.yaw = std::atan2(-f.x, -f.z);
    camera_.pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
    camera_.distance = std::max(camera_.distance, 1.0f);
    camera_.target = eye + f * camera_.distance;
    const Name* n = s.world().get<Name>(e);
    notify("Piloting " + (n && !n->value.empty() ? n->value : std::string("object")) +
           ": fly the camera to move it, Eject to stop");
}

void Editor::update_pilot() {
    if (!piloting()) return;
    Scene& s = active_scene();
    const Entity e = s.find(pilot_);
    if (e.is_null() || play_state_ != PlayState::Editing || camera_.orthographic()) {
        eject_pilot();
        return;
    }
    Transform* t = s.world().get<Transform>(e);
    if (!t) return;
    const math::Vec3 offset{std::sin(camera_.yaw) * std::cos(camera_.pitch) * camera_.distance,
                            -std::sin(camera_.pitch) * camera_.distance,
                            std::cos(camera_.yaw) * std::cos(camera_.pitch) * camera_.distance};
    const math::Vec3 eye = camera_.target + offset;
    // Yaw about +Y then pitch about +X turns -Z into the camera's forward direction.
    const math::Quat rot = math::Quat::axis_angle({0, 1, 0}, camera_.yaw) * math::Quat::axis_angle({1, 0, 0}, camera_.pitch);
    const math::Mat4 world = math::Mat4::trs(eye, rot, {1, 1, 1}); // the local scale is kept
    const Entity p = s.parent(e);
    const math::Mat4 parent_world = p.is_null() ? math::Mat4{} : s.world_matrix(p);
    math::Vec3 pos, sc;
    math::Quat r;
    math::decompose(math::inverse(parent_world) * world, pos, r, sc);
    const float qd = r.x * t->rotation.x + r.y * t->rotation.y + r.z * t->rotation.z + r.w * t->rotation.w;
    if (math::length(pos - t->position) < 1e-5f && std::abs(qd) > 0.999999f) return;
    pilot_moved_ = true;
    t->position = pos;
    t->rotation = r;
    s.update_transforms();
}

void Editor::eject_pilot() {
    if (!piloting()) return;
    Scene& s = active_scene();
    const Uuid id = pilot_;
    pilot_ = Uuid{};
    const Entity e = s.find(id);
    if (!e.is_null() && play_state_ == PlayState::Editing) {
        if (pilot_moved_) record_edit("Pilot", std::move(pilot_before_));
    }
    pilot_before_.clear();
    pilot_moved_ = false;
    camera_ = pilot_saved_camera_;
}

float Editor::projection_menu_width() const {
    return ImGui::CalcTextSize("Perspective").x + ImGui::GetFrameHeight() + ui::tokens::kSpace3 * 2.0f;
}

float Editor::speed_chip_width() const { return ImGui::CalcTextSize("Speed 8").x + ui::tokens::kSpace3 * 2.0f; }

float Editor::view_mode_menu_width() const {
    return ImGui::CalcTextSize("Lighting Only").x + ImGui::GetFrameHeight() + ui::tokens::kSpace3 * 2.0f;
}

void Editor::draw_gizmo_toolbar(math::Vec2 origin, math::Vec2 size) {
    if (play_state_ != PlayState::Editing) return;
    strip_three_d_ = runtime::scene_view_mode(active_scene()) != runtime::ViewMode::TwoD;
    // A floating icon strip in the viewport's top-left corner: tool, space, snapping, options.
    namespace tk = ui::tokens;
    (void)size;
    const float side = ImGui::GetFrameHeight();
    const float pad = tk::kSpace2;
    const float gap = tk::kSpace2;
    const float group_gap = tk::kSpace4;
    const float w = gizmo_strip_width() - tk::kSpace3;
    // Centred vertically in the viewport's tool bar (ADR-0402).
    const ImVec2 p0(origin.x + tk::kSpace3, origin.y + (viewport_bar_height() - side - pad * 2.0f) * 0.5f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + side + pad * 2.0f), ImGui::GetColorU32(ui::with_alpha(tk::kSurfaceBase, 0.88f)),
                      tk::kRadiusLarge);
    dl->AddRect(p0, ImVec2(p0.x + w, p0.y + side + pad * 2.0f), ImGui::GetColorU32(tk::kBorder), tk::kRadiusLarge);
    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, p0.y + pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    const auto tool = [&](const char* id, kit::Icon icon, gizmo::Mode m, const char* tip) {
        if (kit::icon_button(id, icon, tip, gizmo_.mode == m)) gizmo_.mode = m;
        ImGui::SameLine();
    };
    tool("move", kit::Icon::Move, gizmo::Mode::Translate, "Move (W): drag an arrow, a plane square or the centre");
    tool("rotate", kit::Icon::Rotate, gizmo::Mode::Rotate, "Rotate (E): drag a ring, or the outer ring to turn about the view");
    tool("scale", kit::Icon::Scale, gizmo::Mode::Scale, "Scale (R): drag an axis box, or the centre for uniform scale");
    ImGui::SameLine(0, group_gap - gap);
    const bool local = gizmo_.space == gizmo::Space::Local || gizmo_.mode == gizmo::Mode::Scale;
    if (kit::icon_button("space", local ? kit::Icon::Cube : kit::Icon::Globe,
                         local ? "Local axes (T toggles): handles follow the active entity (scale is always local)"
                               : "World axes (T toggles): handles align to the world",
                         false, gizmo_.mode != gizmo::Mode::Scale))
        gizmo_.space = gizmo_.space == gizmo::Space::World ? gizmo::Space::Local : gizmo::Space::World;
    ImGui::SameLine();
    if (kit::icon_button("snap", kit::Icon::Magnet, gizmo_.snap ? "Snapping on (hold Ctrl while dragging to invert)"
                                                                : "Snapping off (hold Ctrl while dragging to snap)",
                         gizmo_.snap)) {
        gizmo_.snap = !gizmo_.snap;
        save_preferences();
    }
    ImGui::SameLine();
    if (kit::icon_button("steps", kit::Icon::Gear, "Snap steps, grid and gizmo visibility")) ImGui::OpenPopup("##snapsteps");
    // View mode (ADR-0567) in the viewport itself, not only under View > View Mode.
    ImGui::SameLine(0, group_gap);
    {
        using DV = render::DebugView;
        static constexpr std::pair<const char*, DV> kViews[] = {
            {"Lit", DV::None},          {"Base Colour", DV::BaseColor}, {"Normals", DV::Normals},
            {"Roughness", DV::Roughness}, {"Metallic", DV::Metallic},   {"Lighting Only", DV::LightingOnly},
            {"Overdraw", DV::Overdraw}, {"Wireframe", DV::Wireframe},       {"LOD Colouring", DV::Lod},
            {"Texel Density", DV::TexelDensity}};
        const char* current = "Lit";
        for (const auto& [label, v] : kViews)
            if (v == debug_view_) current = label;
        ImGui::SetNextItemWidth(view_mode_menu_width());
        if (ImGui::BeginCombo("##viewmode", current, ImGuiComboFlags_HeightLarge)) {
            for (const auto& [label, v] : kViews)
                if (ImGui::Selectable(label, debug_view_ == v)) set_debug_view(v);
            ImGui::EndCombo();
        }
        kit::mark_anchor("viewport.view_mode");
        kit::tooltip("View mode: the lit image, one input of the lighting, triangle edges or each mesh's level of detail "
                     "(editor only, never saved)");
    }
    if (strip_three_d_) {
        // Projection (ADR-0954): perspective or an orthographic view along a world axis.
        ImGui::SameLine();
        ImGui::SetNextItemWidth(projection_menu_width());
        if (ImGui::BeginCombo("##projection", viewport_view_name(camera_.view), ImGuiComboFlags_HeightLarge)) {
            for (int i = 0; i < static_cast<int>(ViewportView::Count); ++i) {
                const auto v = static_cast<ViewportView>(i);
                if (i == 1) ImGui::SeparatorText("Orthographic");
                if (ImGui::Selectable(viewport_view_name(v), camera_.view == v)) set_viewport_view(v);
            }
            ImGui::EndCombo();
        }
        kit::mark_anchor("viewport.projection");
        kit::tooltip("Perspective, or a flat orthographic view from the top, bottom, front, back, left or right. "
                     "Alt+G perspective, Alt+J top, Alt+K front, Alt+L left side (add Shift for the opposite side); orthographic views pan with any mouse drag");
        // Camera speed (Unreal's 1..8): the mouse wheel while holding the right button changes it.
        ImGui::SameLine();
        const std::string chip = std::format("Speed {}", camera_.speed);
        if (ImGui::Button(chip.c_str(), ImVec2(speed_chip_width(), 0))) ImGui::OpenPopup("##camspeed");
        kit::mark_anchor("viewport.camera_speed");
        kit::tooltip("Camera fly speed (WASD while holding the right mouse button). The mouse wheel while flying "
                     "changes it too");
        if (ImGui::BeginPopup("##camspeed")) {
            ImGui::SetNextItemWidth(160);
            if (ImGui::SliderInt("Camera speed", &camera_.speed, 1, kCameraSpeedSteps)) save_preferences();
            ImGui::TextDisabled("%.3gx", static_cast<double>(camera_.speed_scale()));
            ImGui::EndPopup();
        }
    }
    // Show flags (Unreal's viewport "Show" menu): editor-only overlays, never saved in the scene.
    ImGui::SameLine();
    if (ImGui::Button("Show", ImVec2(show_menu_width(), 0))) ImGui::OpenPopup("##showflags");
    kit::mark_anchor("viewport.show");
    kit::tooltip("Show or hide editor overlays: grid, gizmo, icons, colliders, navigation mesh, bounds, bones, IK and skin weights");
    if (ImGui::BeginPopup("##showflags")) {
        GridSettings g = grid_;
        if (ImGui::MenuItem("Grid", nullptr, &g.visible)) set_grid(g);
        ImGui::MenuItem("Gizmo", nullptr, &gizmo_.visible);
        ImGui::MenuItem("Icons", nullptr, &show_icons_);
        kit::tooltip("Clickable icons for lights, cameras, sounds, particle emitters and reflection probes");
        ImGui::Separator();
        ImGui::MenuItem("Physics Colliders", nullptr, &show_colliders_);
        kit::tooltip("Every collider; selected ones are always drawn");
        ImGui::MenuItem("Navigation Mesh", nullptr, &show_navmesh_);
        ImGui::MenuItem("Traffic Lanes", nullptr, &show_traffic_);
        kit::tooltip("Lanes of every Traffic Network, with live lights in Play");
        if (strip_three_d_) {
            ImGui::MenuItem("Bounds", nullptr, &show_bounds_);
            kit::tooltip("The world-space box of every visible object");
            ImGui::MenuItem("Bones", nullptr, &show_bones_);
            ImGui::MenuItem("IK and Foot Placement", nullptr, &show_ik_);
            ImGui::MenuItem("Skin Weights", nullptr, &show_weights_);
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    if (piloting()) {
        // Unreal's "[ Pilot Active ]" banner, with the eject button beside it.
        const Entity pe = active_scene().find(pilot_);
        const Name* n = pe.is_null() ? nullptr : active_scene().world().get<Name>(pe);
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + side + pad * 2.0f + tk::kSpace2));
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(tk::kAccent, "Piloting %s", n && !n->value.empty() ? n->value.c_str() : "object");
        ImGui::SameLine();
        if (ImGui::SmallButton("Eject")) eject_pilot();
        kit::mark_anchor("viewport.eject_pilot");
        kit::tooltip("Stop piloting and put the viewport camera back");
    }
    if (ImGui::BeginPopup("##snapsteps")) {
        kit::heading("Snap steps", tk::kTypeBody);
        ImGui::SetNextItemWidth(120);
        ImGui::DragFloat("Move", &gizmo_.steps.translate, 0.01f, 0.001f, 1000.0f, "%.3f");
        bool changed = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetNextItemWidth(120);
        ImGui::DragFloat("Rotate (deg)", &gizmo_.steps.rotate_degrees, 0.5f, 0.1f, 180.0f, "%.1f");
        changed |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetNextItemWidth(120);
        ImGui::DragFloat("Scale", &gizmo_.steps.scale, 0.005f, 0.001f, 10.0f, "%.3f");
        changed |= ImGui::IsItemDeactivatedAfterEdit();
        changed |= ImGui::Checkbox("Align moves to grid", &gizmo_.steps.absolute);
        kit::tooltip("Snap moved objects onto whole Move steps from the grid origin instead of in steps from where they started");
        gizmo_.steps.translate = std::max(gizmo_.steps.translate, 0.001f);
        gizmo_.steps.rotate_degrees = std::max(gizmo_.steps.rotate_degrees, 0.1f);
        gizmo_.steps.scale = std::max(gizmo_.steps.scale, 0.001f);
        ImGui::Separator();
        kit::heading("Grid", tk::kTypeBody);
        GridSettings g = grid_;
        bool grid_changed = ImGui::Checkbox("Show grid", &g.visible);
        ImGui::SetNextItemWidth(120);
        ImGui::DragFloat("Spacing (m)", &g.spacing, 0.01f, 0.01f, 100.0f, "%.2f");
        grid_changed |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetNextItemWidth(120);
        ImGui::DragFloat("Size (m)", &g.half_size, 0.5f, 0.01f, 5000.0f, "%.1f");
        grid_changed |= ImGui::IsItemDeactivatedAfterEdit();
        kit::tooltip("Distance from the centre to the edge. At most 200 cells per side are drawn.");
        ImGui::SetNextItemWidth(120);
        if (ImGui::BeginCombo("Plane", grid_plane_name(g.plane))) {
            for (int i = 0; i < 4; ++i) {
                const auto p = static_cast<GridSettings::Plane>(i);
                if (ImGui::Selectable(grid_plane_name(p), p == g.plane)) {
                    g.plane = p;
                    grid_changed = true;
                }
            }
            ImGui::EndCombo();
        }
        kit::tooltip("Auto lays the grid on the ground, and upright in the Front, Back, Left and Right views");
        ImGui::SetNextItemWidth(180);
        ImGui::DragFloat3("Origin (m)", &g.origin.x, 0.05f, -1e6f, 1e6f, "%.2f");
        grid_changed |= ImGui::IsItemDeactivatedAfterEdit();
        kit::tooltip("A point the grid passes through: raise it to an upper floor or shift its lines");
        ImGui::SameLine();
        const bool to_selection = ImGui::SmallButton("To selection");
        kit::tooltip("Move the grid origin to the selected object's pivot");
        const bool tilt = ImGui::SmallButton("Tilt to selection");
        kit::tooltip("Lay the grid on the selected object's own axes through its pivot, e.g. a ramp or a turned wall");
        bool level = false;
        if (grid_frame(g)) {
            ImGui::SameLine();
            level = ImGui::SmallButton("Level");
            kit::tooltip("Put the tilted grid back on the world axes");
        }
        grid_changed |= ImGui::Checkbox("Follow camera", &g.follow_camera);
        kit::tooltip("Centre the grid under the camera so it never runs out while you move around");
        grid_ = clamp_grid(g); // live while dragging; saved when the drag ends
        if (grid_changed) set_grid(grid_);
        if (to_selection) grid_to_selection();
        if (tilt) (void)tilt_grid_to_selection();
        if (level) level_grid();
        if (ImGui::Button("Snap Move to grid")) match_snap_to_grid();
        kit::tooltip("Set the Move snap step to the grid spacing so objects land on grid lines");
        ImGui::Separator();
        ImGui::Checkbox("Show gizmo", &gizmo_.visible);
        ImGui::EndPopup();
        if (changed) save_preferences();
    }
}

} // namespace gamut::editor
