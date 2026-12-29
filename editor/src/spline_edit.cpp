// SPDX-License-Identifier: Apache-2.0
// Spline point editing in the viewport (ADR-0598): the math, and the Editor tool that uses it.
#include "gamut/editor/spline_edit.hpp"

#include "gamut/editor/editor.hpp"
#include "gamut/scene/prefab.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gamut::editor {
namespace spline_edit {
namespace {
float pixel_distance_to_segment(math::Vec2 p, math::Vec2 a, math::Vec2 b, float& t) {
    const math::Vec2 ab = b - a;
    const float len2 = math::dot(ab, ab);
    t = len2 > 1e-9f ? std::clamp(math::dot(p - a, ab) / len2, 0.0f, 1.0f) : 0.0f;
    return math::length(p - (a + ab * t));
}
} // namespace

int pick_point(const gizmo::View& view, const math::Mat4& world, const gameplay::SplineComponent& spline, math::Vec2 pixel,
               float pick) {
    int best = -1;
    float best_px = pick, best_depth = 1e30f;
    for (std::size_t i = 0; i < spline.points.size(); ++i) {
        const math::Vec3 w = world.transform_point(spline.points[i]);
        const auto s = view.project(w);
        if (!s) continue;
        const float d = math::length(*s - pixel);
        if (d > pick) continue;
        const float depth = math::length(w - view.ray(pixel).origin);
        if (d < best_px - 2.0f || (d <= best_px + 2.0f && depth < best_depth)) {
            best = static_cast<int>(i);
            best_px = std::min(best_px, d);
            best_depth = depth;
        }
    }
    return best;
}

std::optional<Insert> pick_insert(const gizmo::View& view, const math::Mat4& world, const gameplay::SplineComponent& spline,
                                  math::Vec2 pixel, float pick) {
    const std::size_t segs = gameplay::spline_segments(spline);
    if (segs == 0 || spline.points.size() < 2) return std::nullopt;
    // spline_segments counts the cleaned points; map segment k back to the authored points by
    // walking them (duplicates are rare and only shift where the new point lands).
    constexpr int kSteps = 24;
    float best = pick;
    std::optional<Insert> out;
    for (std::size_t k = 0; k < segs; ++k) {
        for (int j = 0; j < kSteps; ++j) {
            const float u0 = static_cast<float>(k) + static_cast<float>(j) / kSteps;
            const float u1 = static_cast<float>(k) + static_cast<float>(j + 1) / kSteps;
            const math::Vec3 l0 = gameplay::spline_point(spline, u0), l1 = gameplay::spline_point(spline, u1);
            const auto a = view.project(world.transform_point(l0)), b = view.project(world.transform_point(l1));
            if (!a || !b) continue;
            float t = 0;
            const float d = pixel_distance_to_segment(pixel, *a, *b, t);
            if (d < best) {
                best = d;
                out = Insert{static_cast<int>(std::min(k + 1, spline.points.size())), gameplay::spline_point(spline, u0 + (u1 - u0) * t)};
            }
        }
    }
    return out;
}

Plane drag_plane(const gizmo::View& view, math::Vec3 world_point, math::Vec3 up, bool vertical) {
    math::Vec3 n = math::length(up) > 1e-6f ? math::normalize(up) : math::Vec3{0, 1, 0};
    const math::Vec3 dir = view.view_direction(world_point);
    if (vertical || std::abs(math::dot(dir, n)) < 0.2f) {
        // Face the camera, but keep it upright so a vertical drag lifts the point straight up.
        math::Vec3 flat = dir - n * math::dot(dir, n);
        n = math::length(flat) > 1e-4f ? math::normalize(flat) : dir;
    }
    return {world_point, n};
}

std::optional<math::Vec3> drag_to(const gizmo::View& view, const Plane& plane, math::Vec2 pixel, float step) {
    const gizmo::View::Ray r = view.ray(pixel);
    const float denom = math::dot(r.direction, plane.normal);
    if (std::abs(denom) < 1e-5f) return std::nullopt;
    const float t = math::dot(plane.point - r.origin, plane.normal) / denom;
    if (t < 0 || !std::isfinite(t)) return std::nullopt;
    math::Vec3 p = r.origin + r.direction * t;
    if (step > 0) {
        math::Vec3 d = p - plane.point;
        d = {std::round(d.x / step) * step, std::round(d.y / step) * step, std::round(d.z / step) * step};
        // Keep the snapped point on the plane: drop the part of the rounding off it.
        d = d - plane.normal * math::dot(d, plane.normal);
        p = plane.point + d;
    }
    return p;
}

} // namespace spline_edit

// ---- the Editor tool ----------------------------------------------------------------------------

namespace {
gameplay::SplineComponent* editable_spline(Editor& ed, scene::Entity& e) {
    e = ed.selected();
    if (e.is_null()) return nullptr;
    return ed.active_scene().world().get<gameplay::SplineComponent>(e);
}
math::Vec3 world_up(scene::Scene& s, scene::Entity e, const gameplay::SplineComponent& sc) {
    const math::Vec3 up = s.world_matrix(e).transform_vector(math::length(sc.up) > 1e-6f ? sc.up : math::Vec3{0, 1, 0});
    return math::length(up) > 1e-6f ? math::normalize(up) : math::Vec3{0, 1, 0};
}
} // namespace

int Editor::spline_point_hover(math::Vec2 pixel, math::Vec2 size) {
    if (play_state_ != PlayState::Editing) return -1;
    scene::Entity e;
    const auto* sc = editable_spline(*this, e);
    if (!sc) return -1;
    return spline_edit::pick_point(gizmo_view(size), active_scene().world_matrix(e), *sc, pixel);
}

bool Editor::spline_point_press(math::Vec2 pixel, math::Vec2 size, SplinePointClick click) {
    spline_point_cancel();
    if (play_state_ != PlayState::Editing) return false;
    scene::Entity e;
    auto* sc = editable_spline(*this, e);
    if (!sc) return false;
    scene::Scene& s = active_scene();
    const gizmo::View view = gizmo_view(size);
    const math::Mat4 world = s.world_matrix(e);
    const Uuid id = s.uuid(e);
    std::vector<Uuid> ids{id};
    if (const scene::Entity root = scene::instance_root(s, e); !root.is_null() && root != e) ids.push_back(s.uuid(root));
    int index = spline_edit::pick_point(view, world, *sc, pixel);
    if (click == SplinePointClick::Delete) {
        if (index < 0) return false;
        auto before = capture(s, ids);
        sc->points.erase(sc->points.begin() + index);
        mark_prefab_overrides(e, before);
        record_edit("Delete Spline Point", std::move(before));
        spline_point_selected_ = -1;
        return true;
    }
    SplineDrag d;
    d.entity = id;
    d.before = capture(s, ids);
    if (click == SplinePointClick::Insert) {
        const auto ins = spline_edit::pick_insert(view, world, *sc, pixel);
        if (!ins) return false;
        sc->points.insert(sc->points.begin() + ins->index, ins->local);
        index = ins->index;
        d.inserted = true;
    }
    if (index < 0) return false;
    d.index = index;
    d.original = sc->points[static_cast<std::size_t>(index)];
    const math::Vec3 w = world.transform_point(d.original);
    d.plane = spline_edit::drag_plane(view, w, world_up(s, e, *sc), false);
    const auto grab = spline_edit::drag_to(view, d.plane, pixel);
    d.grab = grab ? *grab - w : math::Vec3{};
    spline_drag_ = std::move(d);
    spline_point_selected_ = index;
    return true;
}

void Editor::spline_point_drag(math::Vec2 pixel, math::Vec2 size, bool invert_snap, bool vertical) {
    if (!spline_drag_) return;
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(spline_drag_->entity);
    auto* sc = e.is_null() ? nullptr : s.world().get<gameplay::SplineComponent>(e);
    if (!sc || spline_drag_->index >= static_cast<int>(sc->points.size())) {
        spline_drag_.reset();
        return;
    }
    const gizmo::View view = gizmo_view(size);
    const math::Mat4 world = s.world_matrix(e);
    const math::Vec3 start = world.transform_point(spline_drag_->original);
    if (vertical != spline_drag_->vertical) { // Shift switches planes mid-drag from where the point is now
        spline_drag_->vertical = vertical;
        const math::Vec3 now = world.transform_point(sc->points[static_cast<std::size_t>(spline_drag_->index)]);
        spline_drag_->plane = spline_edit::drag_plane(view, now, world_up(s, e, *sc), vertical);
        const auto g = spline_edit::drag_to(view, spline_drag_->plane, pixel);
        spline_drag_->grab = g ? *g - now : math::Vec3{};
    }
    const bool snap = gizmo_.snap != invert_snap;
    const auto hit = spline_edit::drag_to(view, spline_drag_->plane, pixel);
    if (!hit) return;
    math::Vec3 p = *hit - spline_drag_->grab;
    if (snap && gizmo_.steps.translate > 0) {
        math::Vec3 d = p - start;
        const float st = gizmo_.steps.translate;
        p = start + math::Vec3{std::round(d.x / st) * st, std::round(d.y / st) * st, std::round(d.z / st) * st};
    }
    sc->points[static_cast<std::size_t>(spline_drag_->index)] = math::inverse(world).transform_point(p);
}

void Editor::spline_point_release() {
    if (!spline_drag_) return;
    SplineDrag d = std::move(*spline_drag_);
    spline_drag_.reset();
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(d.entity);
    const auto* sc = e.is_null() ? nullptr : s.world().get<gameplay::SplineComponent>(e);
    if (!sc) return;
    const bool moved = d.index < static_cast<int>(sc->points.size()) && sc->points[static_cast<std::size_t>(d.index)] != d.original;
    if (!moved && !d.inserted) return;
    mark_prefab_overrides(e, d.before);
    record_edit(d.inserted ? "Add Spline Point" : "Move Spline Point", std::move(d.before));
}

void Editor::spline_point_cancel() {
    if (!spline_drag_) return;
    SplineDrag d = std::move(*spline_drag_);
    spline_drag_.reset();
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(d.entity);
    auto* sc = e.is_null() ? nullptr : s.world().get<gameplay::SplineComponent>(e);
    if (!sc || d.index >= static_cast<int>(sc->points.size())) return;
    if (d.inserted) sc->points.erase(sc->points.begin() + d.index);
    else sc->points[static_cast<std::size_t>(d.index)] = d.original;
}

bool Editor::spline_point_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view) {
    ImGuiIO& io = ImGui::GetIO();
    const math::Vec2 mouse{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
    if (play_state_ != PlayState::Editing) {
        spline_point_cancel();
        return false;
    }
    bool consumed = false;
    if (spline_drag_ && handle_drag_view_ == view) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) spline_point_cancel();
        else if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) spline_point_drag(mouse, size, io.KeyCtrl, io.KeyShift);
        else spline_point_release();
        consumed = true;
    } else if (!spline_drag_ && usable && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const SplinePointClick click = io.KeyCtrl ? SplinePointClick::Delete : io.KeyShift ? SplinePointClick::Insert : SplinePointClick::Move;
        consumed = spline_point_press(mouse, size, click);
        if (consumed) handle_drag_view_ = view;
        // A plain click on empty space clears the highlighted point (the click then selects).
        if (!consumed) spline_point_selected_ = -1;
    }
    // Hover and drag highlight over the overlay's crosses.
    scene::Entity e;
    const auto* sc = editable_spline(*this, e);
    if (!sc) return consumed;
    const gizmo::View gv = gizmo_view(size);
    const math::Mat4 world = active_scene().world_matrix(e);
    const int hot = spline_drag_ ? spline_drag_->index : usable ? spline_edit::pick_point(gv, world, *sc, mouse) : -1;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(origin.x, origin.y), ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (std::size_t i = 0; i < sc->points.size(); ++i) {
        const auto p = gv.project(world.transform_point(sc->points[i]));
        if (!p) continue;
        const ImVec2 c(origin.x + p->x, origin.y + p->y);
        const bool is_hot = static_cast<int>(i) == hot, is_sel = static_cast<int>(i) == spline_point_selected_;
        dl->AddCircleFilled(c, is_hot ? 6.5f : 4.5f, is_hot ? IM_COL32(255, 230, 150, 255) : is_sel ? IM_COL32(255, 190, 60, 255) : IM_COL32(240, 170, 40, 200));
        dl->AddCircle(c, is_hot ? 6.5f : 4.5f, IM_COL32(20, 20, 24, 220), 0, 1.5f);
    }
    if (!spline_drag_ && usable && hot < 0 && io.KeyShift) {
        if (const auto ins = spline_edit::pick_insert(gv, world, *sc, mouse)) {
            if (const auto p = gv.project(world.transform_point(ins->local))) {
                const ImVec2 c(origin.x + p->x, origin.y + p->y);
                dl->AddCircle(c, 6.0f, IM_COL32(255, 230, 150, 255), 0, 2.0f);
                dl->AddLine(ImVec2(c.x - 3, c.y), ImVec2(c.x + 3, c.y), IM_COL32(255, 230, 150, 255), 2.0f);
                dl->AddLine(ImVec2(c.x, c.y - 3), ImVec2(c.x, c.y + 3), IM_COL32(255, 230, 150, 255), 2.0f);
            }
        }
    }
    if (spline_drag_ && spline_drag_->index < static_cast<int>(sc->points.size())) {
        const math::Vec3 l = sc->points[static_cast<std::size_t>(spline_drag_->index)];
        char text[96];
        std::snprintf(text, sizeof text, "Point %d  (%.2f, %.2f, %.2f)%s", spline_drag_->index + 1, static_cast<double>(l.x),
                      static_cast<double>(l.y), static_cast<double>(l.z), spline_drag_->vertical ? "  vertical" : "");
        const ImVec2 at(io.MousePos.x + 16, io.MousePos.y + 12);
        const ImVec2 ts = ImGui::CalcTextSize(text);
        dl->AddRectFilled(ImVec2(at.x - 4, at.y - 2), ImVec2(at.x + ts.x + 4, at.y + ts.y + 2), IM_COL32(20, 20, 24, 210), 3.0f);
        dl->AddText(at, IM_COL32(255, 230, 150, 255), text);
    }
    dl->PopClipRect();
    return consumed;
}

} // namespace gamut::editor
