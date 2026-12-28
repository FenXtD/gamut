// SPDX-License-Identifier: Apache-2.0
// Transform tools for the selection (ADR-1248): Move to View (the camera's focus point), Align
// With View (cameras and lights take the viewport camera's position and rotation), and 3D
// Align / Distribute by world bounds along X, Y or Z, as in Unity, Unreal and Maya. Each acts on
// the top-level selected objects (children move with them) and is one undo step.
#include "gamut/editor/editor.hpp"
#include "gamut/runtime/scene_rendering.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {
using namespace scene;
namespace {

float axis_of(math::Vec3 v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
void add_axis(math::Vec3& v, int axis, float d) { (axis == 0 ? v.x : axis == 1 ? v.y : v.z) += d; }

// Moves `e` so its world position becomes `world`, keeping rotation and scale.
void set_world_position(Scene& s, Entity e, math::Vec3 world) {
    Transform* t = s.world().get<Transform>(e);
    if (!t) return;
    const Entity p = s.parent(e);
    t->position = p.is_null() ? world : math::inverse(s.world_matrix(p)).transform_point(world);
}

} // namespace

std::vector<Entity> Editor::selected_roots() {
    prune_selection();
    Scene& s = active_scene();
    std::vector<Entity> roots;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        bool nested = false;
        for (Entity p = s.parent(e); !p.is_null() && !nested; p = s.parent(p)) nested = is_selected(p);
        if (!nested) roots.push_back(e);
    }
    return roots;
}

math::Aabb Editor::subtree_world_bounds(Entity root) {
    Scene& s = active_scene();
    math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
    bool any = false;
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity c : s.children(e)) stack.push_back(c);
        bool mesh = false;
        const math::Aabb local = entity_bounds(e, &mesh);
        if (!mesh) continue;
        any = true;
        const math::Mat4 m = s.world_matrix(e);
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 c = m.transform_point({i & 1 ? local.max.x : local.min.x, i & 2 ? local.max.y : local.min.y,
                                                    i & 4 ? local.max.z : local.min.z});
            box.min = math::min(box.min, c);
            box.max = math::max(box.max, c);
        }
    }
    if (!any) box.min = box.max = s.world_matrix(root).transform_point({});
    return box;
}

namespace {
template <class Fn>
std::size_t transform_roots(Scene& s, std::vector<Entity> roots, const char* label, Fn&& fn,
                            UndoStack& undo, bool editing) {
    if (roots.empty()) return 0;
    std::vector<Uuid> ids;
    for (const Entity r : roots) ids.push_back(s.uuid(r));
    auto before = capture(s, ids);
    fn(roots);
    s.update_transforms();
    if (editing) undo.push({label, std::move(before), capture(s, ids)});
    return roots.size();
}
} // namespace

std::size_t Editor::move_selected_to_view() {
    Scene& s = active_scene();
    s.update_transforms();
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;
    const math::Vec3 focus = two_d ? math::Vec3{camera_.cam2d.position.x, camera_.cam2d.position.y, 0} : camera_.target;
    std::vector<Entity> roots = selected_roots();
    if (roots.empty()) return 0;
    // The primary lands on the focus point; the rest keep their offsets from it.
    const math::Vec3 anchor = s.world_matrix(roots.front()).transform_point({});
    math::Vec3 delta = focus - anchor;
    if (two_d) delta.z = 0; // 2D keeps the sorting depth
    const std::size_t n = transform_roots(s, roots, "Move to View", [&](std::vector<Entity>& rs) {
        for (const Entity r : rs) set_world_position(s, r, s.world_matrix(r).transform_point({}) + delta);
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

std::size_t Editor::align_selected_with_view() {
    Scene& s = active_scene();
    if (runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) return 0;
    s.update_transforms();
    const render::Camera3D cam = camera_.camera3d();
    math::Vec3 eye, scale;
    math::Quat rot;
    math::decompose(math::inverse(cam.view), eye, rot, scale);
    const std::size_t n = transform_roots(s, selected_roots(), "Align With View", [&](std::vector<Entity>& rs) {
        for (const Entity r : rs) {
            Transform* t = s.world().get<Transform>(r);
            if (!t) continue;
            const Entity p = s.parent(r);
            math::Vec3 wp, ws;
            math::Quat wr;
            math::decompose(s.world_matrix(r), wp, wr, ws);
            const math::Mat4 world = math::Mat4::trs(eye, rot, ws);
            math::Vec3 lp, ls;
            math::Quat lr;
            math::decompose(p.is_null() ? world : math::inverse(s.world_matrix(p)) * world, lp, lr, ls);
            t->position = lp;
            t->rotation = lr;
        }
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

std::size_t Editor::align_selected(int axis, AlignEdge edge) {
    if (axis < 0 || axis > 2) return 0;
    Scene& s = active_scene();
    s.update_transforms();
    std::vector<Entity> roots = selected_roots();
    if (roots.size() < 2) return 0;
    const auto key = [&](const math::Aabb& b) {
        return edge == AlignEdge::Min ? axis_of(b.min, axis)
               : edge == AlignEdge::Max ? axis_of(b.max, axis)
                                        : (axis_of(b.min, axis) + axis_of(b.max, axis)) * 0.5f;
    };
    const float target = key(subtree_world_bounds(roots.front())); // the primary stays put
    const std::size_t n = transform_roots(s, roots, "Align", [&](std::vector<Entity>& rs) {
        for (std::size_t i = 1; i < rs.size(); ++i) {
            const float d = target - key(subtree_world_bounds(rs[i]));
            math::Vec3 p = s.world_matrix(rs[i]).transform_point({});
            add_axis(p, axis, d);
            set_world_position(s, rs[i], p);
            s.update_transforms();
        }
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

std::size_t Editor::distribute_selected(int axis, bool equal_gaps) {
    if (axis < 0 || axis > 2) return 0;
    Scene& s = active_scene();
    s.update_transforms();
    std::vector<Entity> roots = selected_roots();
    if (roots.size() < 3) return 0;
    const auto centre = [&](Entity e) {
        const math::Aabb b = subtree_world_bounds(e);
        return (axis_of(b.min, axis) + axis_of(b.max, axis)) * 0.5f;
    };
    std::vector<std::pair<float, Entity>> order;
    for (const Entity r : roots) order.emplace_back(centre(r), r);
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const float lo = order.front().first, hi = order.back().first;
    const float step = (hi - lo) / static_cast<float>(order.size() - 1);
    // Equal gaps (ADR-1488): the outermost two keep their places, and the free space between
    // their bounds, less every object's size along the axis, is shared out evenly.
    std::vector<float> lo_edge, size;
    float gap = 0;
    if (equal_gaps) {
        float used = 0;
        for (const auto& [c, e] : order) {
            const math::Aabb b = subtree_world_bounds(e);
            lo_edge.push_back(axis_of(b.min, axis));
            size.push_back(axis_of(b.max, axis) - axis_of(b.min, axis));
            used += size.back();
        }
        const float span = lo_edge.back() + size.back() - lo_edge.front();
        gap = (span - used) / static_cast<float>(order.size() - 1);
    }
    const std::size_t n = transform_roots(s, roots, equal_gaps ? "Distribute Gaps" : "Distribute", [&](std::vector<Entity>&) {
        float edge = equal_gaps ? lo_edge.front() + size.front() + gap : 0.0f;
        for (std::size_t i = 1; i + 1 < order.size(); ++i) {
            float d = lo + step * static_cast<float>(i) - order[i].first;
            if (equal_gaps) {
                d = edge - lo_edge[i];
                edge += size[i] + gap;
            }
            math::Vec3 p = s.world_matrix(order[i].second).transform_point({});
            add_axis(p, axis, d);
            set_world_position(s, order[i].second, p);
            s.update_transforms();
        }
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

Editor::SelectionMeasure Editor::measure_selection() {
    SelectionMeasure m;
    const std::vector<Entity> roots = selected_roots();
    m.objects = roots.size();
    if (roots.empty() || roots.size() > kMeasureMaxRoots) return m;
    Scene& s = active_scene();
    math::Aabb all{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
    for (const Entity r : roots) {
        const math::Aabb b = subtree_world_bounds(r);
        all.min = math::min(all.min, b.min);
        all.max = math::max(all.max, b.max);
    }
    m.measured = true;
    m.size = all.max - all.min;
    if (roots.size() == 2) {
        m.pair = true;
        m.delta = s.world_matrix(roots[1]).transform_point({}) - s.world_matrix(roots[0]).transform_point({});
        m.distance = math::length(m.delta);
    }
    return m;
}

std::string Editor::selection_measure_label() {
    const SelectionMeasure m = measure_selection();
    if (!m.measured) return {};
    std::string out = std::format("{:.2f} x {:.2f} x {:.2f} m", m.size.x, m.size.y, m.size.z);
    if (m.pair) out += std::format(", {:.2f} m apart", m.distance);
    return out;
}

std::size_t Editor::snap_selected_to_grid() {
    const float step = gizmo_.steps.translate;
    if (!(step > 0.0f)) return 0;
    Scene& s = active_scene();
    s.update_transforms();
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;
    const auto snap = [step](float v) { return std::round(v / step) * step; };
    const std::size_t n = transform_roots(s, selected_roots(), "Snap to Grid", [&](std::vector<Entity>& rs) {
        for (const Entity r : rs) {
            const math::Vec3 p = s.world_matrix(r).transform_point({});
            set_world_position(s, r, {snap(p.x), snap(p.y), two_d ? p.z : snap(p.z)});
            s.update_transforms(); // a later root may sit under this one's moved parent chain
        }
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

std::size_t Editor::reset_selected_transform() {
    Scene& s = active_scene();
    const std::size_t n = transform_roots(s, selected_roots(), "Reset Transform", [&](std::vector<Entity>& rs) {
        for (const Entity r : rs)
            if (Transform* t = s.world().get<Transform>(r)) {
                t->position = {};
                t->rotation = math::Quat{};
                t->scale = {1, 1, 1};
            }
    }, undo_, play_state_ == PlayState::Editing);
    update_title();
    return n;
}

} // namespace gamut::editor
