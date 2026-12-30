// SPDX-License-Identifier: Apache-2.0
// The joint gizmo (ADR-1519): the math, and the Editor tool that draws it and drags its handles.
#include "gamut/editor/joint_gizmo.hpp"

#include "gamut/editor/editor.hpp"
#include "gamut/scene/prefab.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gamut::editor {
namespace joint_gizmo {
namespace {
using JT = physics::JointComponent::Type;
using J2 = physics::Joint2DComponent::Type;

math::Vec3 unit_or(math::Vec3 v, math::Vec3 fallback) { return math::length(v) > 1e-6f ? math::normalize(v) : fallback; }

// The perpendicular Jolt uses as the hinge's normal axis (jolt_world.cpp create_joint), so the
// arc's zero is the pose the hinge measures from.
math::Vec3 hinge_normal(math::Vec3 axis) {
    const math::Vec3 helper = std::abs(axis.y) < 0.9f ? math::Vec3{0, 1, 0} : math::Vec3{1, 0, 0};
    return math::normalize(math::cross(axis, helper));
}

void add_limit_handles(Shape& s) {
    if (s.limits_kind == Shape::Limits::None || !s.limits_on) return;
    s.handles.push_back({Part::MinLimit, limit_point(s, s.min_limit)});
    s.handles.push_back({Part::MaxLimit, limit_point(s, s.max_limit)});
}
} // namespace

Shape shape(const physics::JointComponent& j, const math::Mat4& world, const std::optional<math::Mat4>& connected_world, float handle) {
    Shape s;
    s.handle = handle;
    s.anchor = world.transform_point(j.anchor);
    if (connected_world) s.connected_origin = connected_world->transform_point({});
    s.handles.push_back({Part::Anchor, s.anchor});
    if (j.type == JT::Distance) {
        s.connected_anchor = connected_world ? connected_world->transform_point(j.connected_anchor) : j.connected_anchor;
        s.handles.push_back({Part::ConnectedAnchor, *s.connected_anchor});
        s.limits_on = j.limits;
        s.min_limit = std::max(0.0f, std::min(j.min_limit, j.max_limit));
        s.max_limit = std::max(s.min_limit, std::max(j.min_limit, j.max_limit));
        // ADR-1640: min and max distance handles along the link (the axis is not drawn).
        s.distance = true;
        s.axis = unit_or(*s.connected_anchor - s.anchor, unit_or(world.transform_vector({1, 0, 0}), {1, 0, 0}));
        s.normal = hinge_normal(s.axis);
        s.limits_kind = Shape::Limits::Linear;
        add_limit_handles(s);
    }
    if (j.type == JT::Hinge || j.type == JT::Slider) {
        s.has_axis = s.axis_editable = true;
        s.axis = unit_or(world.transform_vector(j.axis), {0, 1, 0});
        s.normal = hinge_normal(s.axis);
        s.handles.push_back({Part::Axis, s.anchor + s.axis * handle});
        s.limits_on = j.limits;
        if (j.type == JT::Hinge) { // as Jolt clamps them: min in [-180, 0], max in [0, 180]
            s.limits_kind = Shape::Limits::Angle;
            s.min_limit = std::clamp(std::min(j.min_limit, j.max_limit), -180.0f, 0.0f);
            s.max_limit = std::clamp(std::max(j.min_limit, j.max_limit), 0.0f, 180.0f);
        } else {
            s.limits_kind = Shape::Limits::Linear;
            s.min_limit = std::min(0.0f, std::min(j.min_limit, j.max_limit));
            s.max_limit = std::max(0.0f, std::max(j.min_limit, j.max_limit));
        }
        add_limit_handles(s);
    }
    return s;
}

Shape shape(const physics::Joint2DComponent& j, const math::Mat4& world, const std::optional<math::Mat4>& connected_world,
            float handle) {
    Shape s;
    s.two_d = true;
    s.handle = handle;
    s.anchor = world.transform_point({j.anchor.x, j.anchor.y, 0});
    s.anchor.z = 0;
    if (connected_world) s.connected_origin = connected_world->transform_point({});
    s.handles.push_back({Part::Anchor, s.anchor});
    if (j.type == J2::Distance) {
        const math::Vec3 l{j.connected_anchor.x, j.connected_anchor.y, 0};
        s.connected_anchor = connected_world ? connected_world->transform_point(l) : l;
        s.handles.push_back({Part::ConnectedAnchor, *s.connected_anchor});
        s.distance = true; // ADR-1640, as for 3D distance joints
        const math::Vec3 d = *s.connected_anchor - s.anchor;
        s.axis = unit_or({d.x, d.y, 0}, {1, 0, 0});
        s.normal = {-s.axis.y, s.axis.x, 0};
        s.limits_kind = Shape::Limits::Linear;
        s.limits_on = j.limits;
        s.min_limit = std::max(0.0f, std::min(j.min_limit, j.max_limit));
        s.max_limit = std::max(s.min_limit, std::max(j.min_limit, j.max_limit));
        add_limit_handles(s);
    }
    if (j.type == J2::Revolute) {
        s.has_axis = true;
        s.axis = {0, 0, 1};
        s.normal = unit_or(world.transform_vector({1, 0, 0}) * math::Vec3{1, 1, 0}, {1, 0, 0});
        s.limits_kind = Shape::Limits::Angle;
        s.limits_on = j.limits;
        s.min_limit = std::clamp(std::min(j.min_limit, j.max_limit), -180.0f, 180.0f);
        s.max_limit = std::clamp(std::max(j.min_limit, j.max_limit), -180.0f, 180.0f);
        add_limit_handles(s);
    }
    if (j.type == J2::Prismatic || j.type == J2::Wheel) {
        s.has_axis = s.axis_editable = true;
        const math::Vec3 a = world.transform_vector({j.axis.x, j.axis.y, 0});
        s.axis = unit_or({a.x, a.y, 0}, {1, 0, 0});
        s.normal = {-s.axis.y, s.axis.x, 0};
        s.handles.push_back({Part::Axis, s.anchor + s.axis * handle});
        s.limits_kind = Shape::Limits::Linear;
        s.limits_on = j.limits;
        s.min_limit = std::min(j.min_limit, j.max_limit);
        s.max_limit = std::max(j.min_limit, j.max_limit);
        add_limit_handles(s);
    }
    return s;
}

math::Vec3 limit_point(const Shape& s, float value) {
    if (s.limits_kind == Shape::Limits::Linear) return s.anchor + s.axis * value;
    const float a = math::radians(value);
    const math::Vec3 bi = math::cross(s.axis, s.normal); // positive angles turn normal towards bi
    return s.anchor + (s.normal * std::cos(a) + bi * std::sin(a)) * (s.handle * 0.7f);
}

Part pick(const gizmo::View& view, const Shape& s, math::Vec2 pixel, float pick_px) {
    Part best = Part::None;
    float best_px = pick_px, best_depth = 1e30f;
    for (const auto& h : s.handles) {
        const auto p = view.project(h.world);
        if (!p) continue;
        const float d = math::length(*p - pixel);
        if (d > pick_px) continue;
        const float depth = math::length(h.world - view.ray(pixel).origin);
        // Limits and the axis tip sit on top of the anchor's drag area, so the smaller handles
        // win ties: they are listed after the anchor.
        if (d < best_px - 2.0f || (d <= best_px + 2.0f && depth <= best_depth + 1e-4f)) {
            best = h.part;
            best_px = std::min(best_px, d);
            best_depth = depth;
        }
    }
    return best;
}

namespace {
// Limit value at world point `p`: the signed angle around the axis, or the distance along it.
float limit_value(const Shape& s, math::Vec3 p) {
    const math::Vec3 d = p - s.anchor;
    if (s.limits_kind == Shape::Limits::Linear) return math::dot(d, s.axis);
    const math::Vec3 bi = math::cross(s.axis, s.normal);
    return math::degrees(std::atan2(math::dot(d, bi), math::dot(d, s.normal)));
}
float round_to(float v, float step) { return step > 0 ? std::round(v / step) * step : v; }
} // namespace

bool apply(physics::JointComponent& j, Part part, math::Vec3 p, const Shape& s, const math::Mat4& world,
           const std::optional<math::Mat4>& connected_world) {
    const physics::JointComponent before = j;
    switch (part) {
    case Part::Anchor: j.anchor = math::inverse(world).transform_point(p); break;
    case Part::ConnectedAnchor: j.connected_anchor = connected_world ? math::inverse(*connected_world).transform_point(p) : p; break;
    case Part::Axis: {
        const math::Vec3 d = p - s.anchor;
        if (math::length(d) < 1e-4f) return false;
        j.axis = unit_or(math::inverse(world).transform_vector(math::normalize(d)), j.axis);
        break;
    }
    case Part::MinLimit:
    case Part::MaxLimit: {
        float v = limit_value(s, p);
        if (s.distance) { // ADR-1640: 0 <= min <= max
            v = std::max(0.0f, round_to(v, 0.005f));
            const float lo = std::max(0.0f, std::min(j.min_limit, j.max_limit)), hi = std::max(lo, std::max(j.min_limit, j.max_limit));
            if (part == Part::MinLimit) {
                j.min_limit = std::min(v, hi);
                j.max_limit = hi;
            } else {
                j.max_limit = std::max(v, lo);
                j.min_limit = lo;
            }
            break;
        }
        if (s.limits_kind == Shape::Limits::Angle) {
            v = round_to(v, 0.5f);
            v = part == Part::MinLimit ? std::clamp(v, -180.0f, 0.0f) : std::clamp(v, 0.0f, 180.0f);
        } else {
            v = round_to(v, 0.005f);
            v = part == Part::MinLimit ? std::min(v, 0.0f) : std::max(v, 0.0f);
        }
        (part == Part::MinLimit ? j.min_limit : j.max_limit) = v;
        break;
    }
    case Part::None: return false;
    }
    return !(j == before);
}

bool apply(physics::Joint2DComponent& j, Part part, math::Vec3 p, const Shape& s, const math::Mat4& world,
           const std::optional<math::Mat4>& connected_world) {
    const physics::Joint2DComponent before = j;
    p.z = 0;
    switch (part) {
    case Part::Anchor: {
        const math::Vec3 l = math::inverse(world).transform_point(p);
        j.anchor = {l.x, l.y};
        break;
    }
    case Part::ConnectedAnchor: {
        const math::Vec3 l = connected_world ? math::inverse(*connected_world).transform_point(p) : p;
        j.connected_anchor = {l.x, l.y};
        break;
    }
    case Part::Axis: {
        const math::Vec3 d = p - s.anchor;
        if (math::length(d) < 1e-4f) return false;
        const math::Vec3 l = math::inverse(world).transform_vector(math::normalize(d));
        if (math::length(math::Vec3{l.x, l.y, 0}) < 1e-6f) return false;
        const math::Vec3 n = math::normalize(math::Vec3{l.x, l.y, 0});
        j.axis = {n.x, n.y};
        break;
    }
    case Part::MinLimit:
    case Part::MaxLimit: {
        float v = limit_value(s, p);
        v = s.limits_kind == Shape::Limits::Angle ? round_to(v, 0.5f) : round_to(v, 0.005f);
        if (s.distance) v = std::max(0.0f, v); // ADR-1640
        if (part == Part::MinLimit) j.min_limit = std::min(v, std::max(j.min_limit, j.max_limit));
        else j.max_limit = std::max(v, std::min(j.min_limit, j.max_limit));
        break;
    }
    case Part::None: return false;
    }
    return !(j == before);
}

Shape shape(const navigation::NavLinkComponent& l, const math::Mat4& world, float handle) {
    Shape s;
    s.handle = handle;
    s.anchor = world.transform_point(l.start);
    s.connected_anchor = world.transform_point(l.end);
    s.handles.push_back({Part::Anchor, s.anchor});
    s.handles.push_back({Part::ConnectedAnchor, *s.connected_anchor});
    return s;
}

bool apply(navigation::NavLinkComponent& l, Part part, math::Vec3 p, const math::Mat4& world) {
    if (part != Part::Anchor && part != Part::ConnectedAnchor) return false;
    const math::Vec3 local = math::inverse(world).transform_point(p);
    if (!std::isfinite(local.x) || !std::isfinite(local.y) || !std::isfinite(local.z)) return false;
    const navigation::NavLinkComponent before = l;
    (part == Part::Anchor ? l.start : l.end) = local;
    return !(l == before);
}

DragPlane drag_plane(const gizmo::View& view, const Shape& s, Part part, bool vertical) {
    if (s.two_d) return {s.anchor, {0, 0, 1}};
    const math::Vec3 at = part == Part::ConnectedAnchor && s.connected_anchor ? *s.connected_anchor : s.anchor;
    const math::Vec3 dir = view.view_direction(at);
    if (part == Part::MinLimit || part == Part::MaxLimit) {
        if (s.limits_kind == Shape::Limits::Angle) return {s.anchor, s.axis}; // the arc's plane
        // Slide limits: the plane holding the axis that faces the camera most.
        math::Vec3 n = dir - s.axis * math::dot(dir, s.axis);
        return {s.anchor, unit_or(n, s.normal)};
    }
    if (part == Part::Axis) return {s.anchor + s.axis * s.handle, unit_or(dir, {0, 0, 1})}; // turns it like a trackball
    math::Vec3 n{0, 1, 0};
    if (vertical || std::abs(math::dot(dir, n)) < 0.2f) {
        const math::Vec3 flat = dir - n * math::dot(dir, n);
        n = unit_or(flat, dir);
    }
    return {at, n};
}

} // namespace joint_gizmo

// ---- the Editor tool ----------------------------------------------------------------------------

namespace {
constexpr float kAxisPixels = 70.0f;

std::optional<math::Vec3> on_plane(const gizmo::View& view, const joint_gizmo::DragPlane& pl, math::Vec2 pixel) {
    const gizmo::View::Ray r = view.ray(pixel);
    const float denom = math::dot(r.direction, pl.normal);
    if (std::abs(denom) < 1e-5f) return std::nullopt;
    const float t = math::dot(pl.point - r.origin, pl.normal) / denom;
    if (t < 0 || !std::isfinite(t)) return std::nullopt;
    return r.origin + r.direction * t;
}
} // namespace

std::optional<Editor::JointGizmoTarget> Editor::joint_gizmo_target(math::Vec2 size) {
    if (play_state_ != PlayState::Editing) return std::nullopt;
    const scene::Entity e = selected();
    if (e.is_null()) return std::nullopt;
    scene::Scene& s = active_scene();
    auto& w = s.world();
    auto* j3 = w.get<physics::JointComponent>(e);
    auto* j2 = j3 ? nullptr : w.get<physics::Joint2DComponent>(e);
    auto* nl = j3 || j2 ? nullptr : w.get<navigation::NavLinkComponent>(e);
    if (!j3 && !j2 && !nl) return std::nullopt;
    JointGizmoTarget t;
    t.entity = e;
    t.world = s.world_matrix(e);
    if (nl) { // ADR-1636: the link's two ends
        const gizmo::View view = gizmo_view(size);
        t.shape = joint_gizmo::shape(*nl, t.world, view.world_per_pixel(t.world.transform_point({})) * kAxisPixels);
        return t;
    }
    const Uuid connected = j3 ? j3->connected : j2->connected;
    if (!connected.is_nil())
        if (const scene::Entity o = s.find(connected); !o.is_null()) t.connected = s.world_matrix(o);
    const gizmo::View view = gizmo_view(size);
    const float handle = view.world_per_pixel(t.world.transform_point({})) * kAxisPixels;
    t.shape = j3 ? joint_gizmo::shape(*j3, t.world, t.connected, handle) : joint_gizmo::shape(*j2, t.world, t.connected, handle);
    return t;
}

joint_gizmo::Part Editor::joint_gizmo_hover(math::Vec2 pixel, math::Vec2 size) {
    const auto t = joint_gizmo_target(size);
    return t ? joint_gizmo::pick(gizmo_view(size), t->shape, pixel) : joint_gizmo::Part::None;
}

bool Editor::joint_gizmo_press(math::Vec2 pixel, math::Vec2 size) {
    joint_gizmo_cancel();
    const auto t = joint_gizmo_target(size);
    if (!t) return false;
    const gizmo::View view = gizmo_view(size);
    const joint_gizmo::Part part = joint_gizmo::pick(view, t->shape, pixel);
    if (part == joint_gizmo::Part::None) return false;
    scene::Scene& s = active_scene();
    JointDrag d;
    d.entity = s.uuid(t->entity);
    d.part = part;
    std::vector<Uuid> ids{d.entity};
    if (const scene::Entity root = scene::instance_root(s, t->entity); !root.is_null() && root != t->entity) ids.push_back(s.uuid(root));
    d.before = capture(s, ids);
    if (const auto* j = s.world().get<physics::JointComponent>(t->entity)) d.original3 = *j;
    if (const auto* j = s.world().get<physics::Joint2DComponent>(t->entity)) d.original2 = *j;
    if (const auto* l = s.world().get<navigation::NavLinkComponent>(t->entity)) d.original_link = *l;
    d.shape = t->shape; // limits and the axis are measured against the joint as it was
    d.plane = joint_gizmo::drag_plane(view, t->shape, part, false);
    math::Vec3 at = t->shape.anchor;
    for (const auto& h : t->shape.handles)
        if (h.part == part) at = h.world;
    const auto grab = on_plane(view, d.plane, pixel);
    d.grab = grab && (part == joint_gizmo::Part::Anchor || part == joint_gizmo::Part::ConnectedAnchor) ? *grab - at : math::Vec3{};
    joint_drag_ = std::move(d);
    return true;
}

void Editor::joint_gizmo_drag(math::Vec2 pixel, math::Vec2 size, bool invert_snap, bool vertical) {
    if (!joint_drag_) return;
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(joint_drag_->entity);
    auto* j3 = e.is_null() ? nullptr : s.world().get<physics::JointComponent>(e);
    auto* j2 = e.is_null() || j3 ? nullptr : s.world().get<physics::Joint2DComponent>(e);
    auto* nl = e.is_null() || j3 || j2 ? nullptr : s.world().get<navigation::NavLinkComponent>(e);
    if (!j3 && !j2 && !nl) {
        joint_drag_.reset();
        return;
    }
    const gizmo::View view = gizmo_view(size);
    using P = joint_gizmo::Part;
    if (vertical != joint_drag_->vertical && (joint_drag_->part == P::Anchor || joint_drag_->part == P::ConnectedAnchor) &&
        !joint_drag_->shape.two_d) {
        joint_drag_->vertical = vertical; // Shift lifts a point straight up, as for spline points
        joint_drag_->plane = joint_gizmo::drag_plane(view, joint_drag_->shape, joint_drag_->part, vertical);
        const auto cur = joint_gizmo_target(size);
        math::Vec3 now = joint_drag_->plane.point;
        if (cur)
            for (const auto& h : cur->shape.handles)
                if (h.part == joint_drag_->part) now = h.world;
        joint_drag_->plane.point = now;
        const auto g = on_plane(view, joint_drag_->plane, pixel);
        joint_drag_->grab = g ? *g - now : math::Vec3{};
    }
    const auto hit = on_plane(view, joint_drag_->plane, pixel);
    if (!hit) return;
    math::Vec3 p = *hit - joint_drag_->grab;
    const bool snap = gizmo_.snap != invert_snap;
    if (snap && gizmo_.steps.translate > 0 && (joint_drag_->part == P::Anchor || joint_drag_->part == P::ConnectedAnchor)) {
        const math::Vec3 start = joint_drag_->plane.point;
        const math::Vec3 d = p - start;
        const float st = gizmo_.steps.translate;
        p = start + math::Vec3{std::round(d.x / st) * st, std::round(d.y / st) * st, std::round(d.z / st) * st};
    }
    const math::Mat4 world = s.world_matrix(e);
    if (nl) {
        *nl = joint_drag_->original_link;
        (void)joint_gizmo::apply(*nl, joint_drag_->part, p, world);
        return;
    }
    std::optional<math::Mat4> connected;
    const Uuid cid = j3 ? j3->connected : j2->connected;
    if (!cid.is_nil())
        if (const scene::Entity o = s.find(cid); !o.is_null()) connected = s.world_matrix(o);
    if (j3) {
        *j3 = joint_drag_->original3;
        (void)joint_gizmo::apply(*j3, joint_drag_->part, p, joint_drag_->shape, world, connected);
    } else {
        *j2 = joint_drag_->original2;
        (void)joint_gizmo::apply(*j2, joint_drag_->part, p, joint_drag_->shape, world, connected);
    }
}

void Editor::joint_gizmo_release() {
    if (!joint_drag_) return;
    JointDrag d = std::move(*joint_drag_);
    joint_drag_.reset();
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(d.entity);
    if (e.is_null()) return;
    bool moved = false;
    if (const auto* j = s.world().get<physics::JointComponent>(e)) moved = !(*j == d.original3);
    else if (const auto* j2 = s.world().get<physics::Joint2DComponent>(e)) moved = !(*j2 == d.original2);
    else if (const auto* l = s.world().get<navigation::NavLinkComponent>(e)) {
        if (!(*l == d.original_link)) {
            mark_prefab_overrides(e, d.before);
            record_edit(d.part == joint_gizmo::Part::Anchor ? "Move Link Start" : "Move Link End", std::move(d.before));
        }
        return;
    }
    if (!moved) return;
    static constexpr const char* kLabels[] = {"", "Move Joint Anchor", "Move Connected Anchor", "Turn Joint Axis", "Set Joint Limit",
                                              "Set Joint Limit"};
    mark_prefab_overrides(e, d.before);
    record_edit(kLabels[static_cast<int>(d.part)], std::move(d.before));
}

void Editor::joint_gizmo_cancel() {
    if (!joint_drag_) return;
    JointDrag d = std::move(*joint_drag_);
    joint_drag_.reset();
    scene::Scene& s = active_scene();
    const scene::Entity e = s.find(d.entity);
    if (e.is_null()) return;
    if (auto* j = s.world().get<physics::JointComponent>(e)) *j = d.original3;
    else if (auto* j2 = s.world().get<physics::Joint2DComponent>(e)) *j2 = d.original2;
    else if (auto* l = s.world().get<navigation::NavLinkComponent>(e)) *l = d.original_link;
}

bool Editor::joint_gizmo_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view) {
    ImGuiIO& io = ImGui::GetIO();
    const math::Vec2 mouse{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
    if (play_state_ != PlayState::Editing) {
        joint_gizmo_cancel();
        return false;
    }
    bool consumed = false;
    if (joint_drag_ && handle_drag_view_ == view) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) joint_gizmo_cancel();
        else if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) joint_gizmo_drag(mouse, size, io.KeyCtrl, io.KeyShift);
        else joint_gizmo_release();
        consumed = true;
    } else if (!joint_drag_ && usable && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        consumed = joint_gizmo_press(mouse, size);
        if (consumed) handle_drag_view_ = view;
    }
    const auto t = joint_gizmo_target(size);
    if (!t) return consumed;
    const joint_gizmo::Shape& sh = t->shape;
    const gizmo::View gv = gizmo_view(size);
    using P = joint_gizmo::Part;
    const P hot = joint_drag_ ? (handle_drag_view_ == view ? joint_drag_->part : P::None) : usable ? joint_gizmo::pick(gv, sh, mouse) : P::None;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(origin.x, origin.y), ImVec2(origin.x + size.x, origin.y + size.y), true);
    const auto px = [&](math::Vec3 w) -> std::optional<ImVec2> {
        const auto p = gv.project(w);
        if (!p) return std::nullopt;
        return ImVec2(origin.x + p->x, origin.y + p->y);
    };
    const ImU32 link = IM_COL32(120, 200, 255, 200), arc = IM_COL32(255, 200, 80, 150), axis = IM_COL32(255, 120, 200, 230);
    const auto line = [&](math::Vec3 a, math::Vec3 b, ImU32 c, float th) {
        if (const auto pa = px(a), pb = px(b); pa && pb) dl->AddLine(*pa, *pb, c, th);
    };
    // Link to what the joint holds on to.
    if (sh.connected_anchor) line(sh.anchor, *sh.connected_anchor, link, 2.0f);
    else if (sh.connected_origin) line(sh.anchor, *sh.connected_origin, link, 1.5f);
    if (sh.has_axis && sh.axis_editable) line(sh.anchor - sh.axis * (sh.handle * 0.3f), sh.anchor + sh.axis * sh.handle, axis, 2.0f);
    if (sh.limits_kind == joint_gizmo::Shape::Limits::Angle) {
        // The allowed swing as an arc (a full faint circle when limits are off).
        const float lo = sh.limits_on ? sh.min_limit : -180.0f, hi = sh.limits_on ? sh.max_limit : 180.0f;
        const int steps = std::max(4, static_cast<int>((hi - lo) / 6.0f));
        std::optional<ImVec2> prev;
        for (int i = 0; i <= steps; ++i) {
            const auto p = px(joint_gizmo::limit_point(sh, lo + (hi - lo) * static_cast<float>(i) / static_cast<float>(steps)));
            if (p && prev) dl->AddLine(*prev, *p, sh.limits_on ? arc : IM_COL32(255, 200, 80, 70), 2.0f);
            prev = p;
        }
        if (sh.limits_on) {
            line(sh.anchor, joint_gizmo::limit_point(sh, lo), arc, 1.0f);
            line(sh.anchor, joint_gizmo::limit_point(sh, hi), arc, 1.0f);
        }
        line(sh.anchor, joint_gizmo::limit_point(sh, 0.0f), IM_COL32(255, 255, 255, 120), 1.0f); // zero
    } else if (sh.limits_kind == joint_gizmo::Shape::Limits::Linear && sh.limits_on) {
        line(joint_gizmo::limit_point(sh, sh.min_limit), joint_gizmo::limit_point(sh, sh.max_limit), arc, 4.0f);
    }
    for (const auto& h : sh.handles) {
        const auto c = px(h.world);
        if (!c) continue;
        const bool is_hot = h.part == hot;
        const float r = (h.part == P::Anchor || h.part == P::ConnectedAnchor ? 5.5f : 4.5f) + (is_hot ? 2.0f : 0.0f);
        const ImU32 fill = is_hot ? IM_COL32(255, 240, 180, 255)
                           : h.part == P::Anchor || h.part == P::ConnectedAnchor ? IM_COL32(120, 200, 255, 255)
                           : h.part == P::Axis                                  ? axis
                                                                                : IM_COL32(255, 200, 80, 255);
        if (h.part == P::Anchor || h.part == P::ConnectedAnchor) dl->AddCircleFilled(*c, r, fill);
        else dl->AddQuadFilled(ImVec2(c->x, c->y - r), ImVec2(c->x + r, c->y), ImVec2(c->x, c->y + r), ImVec2(c->x - r, c->y), fill);
        dl->AddCircle(*c, r, IM_COL32(20, 20, 24, 220), 0, 1.5f);
    }
    if (hot != P::None) {
        char text[128] = {};
        bool hot_text_done = false;
        const auto* j3 = active_scene().world().get<physics::JointComponent>(t->entity);
        const auto* j2 = active_scene().world().get<physics::Joint2DComponent>(t->entity);
        const auto* nl = j3 || j2 ? nullptr : active_scene().world().get<navigation::NavLinkComponent>(t->entity);
        const bool angle = sh.limits_kind == joint_gizmo::Shape::Limits::Angle;
        const float mn = j3 ? j3->min_limit : j2 ? j2->min_limit : 0.0f, mx = j3 ? j3->max_limit : j2 ? j2->max_limit : 0.0f;
        if (nl) { // ADR-1636
            const math::Vec3 a = hot == P::Anchor ? nl->start : nl->end;
            std::snprintf(text, sizeof text, "Link %s  (%.2f, %.2f, %.2f)  %.2f m long%s", hot == P::Anchor ? "start" : "end", double(a.x),
                          double(a.y), double(a.z), double(math::length(nl->end - nl->start)),
                          joint_drag_ && joint_drag_->vertical ? "  vertical" : "");
            hot_text_done = true;
        }
        if (!hot_text_done) switch (hot) {
        case P::Anchor: {
            const math::Vec3 a = j3 ? j3->anchor : math::Vec3{j2->anchor.x, j2->anchor.y, 0};
            std::snprintf(text, sizeof text, "Anchor  (%.2f, %.2f, %.2f)%s", double(a.x), double(a.y), double(a.z),
                          joint_drag_ && joint_drag_->vertical ? "  vertical" : "");
            break;
        }
        case P::ConnectedAnchor: {
            const math::Vec3 a = j3 ? j3->connected_anchor : math::Vec3{j2->connected_anchor.x, j2->connected_anchor.y, 0};
            std::snprintf(text, sizeof text, "Connected anchor  (%.2f, %.2f, %.2f)  %.2f m apart", double(a.x), double(a.y), double(a.z),
                          double(sh.connected_anchor ? math::length(*sh.connected_anchor - sh.anchor) : 0.0f));
            break;
        }
        case P::Axis: {
            const math::Vec3 a = j3 ? j3->axis : math::Vec3{j2->axis.x, j2->axis.y, 0};
            std::snprintf(text, sizeof text, "Axis  (%.2f, %.2f, %.2f)", double(a.x), double(a.y), double(a.z));
            break;
        }
        case P::MinLimit:
        case P::MaxLimit:
            if (sh.distance) // ADR-1640
                std::snprintf(text, sizeof text, "%s distance  %.3f m  (now %.3f m apart)", hot == P::MinLimit ? "Min" : "Max",
                              double(hot == P::MinLimit ? mn : mx),
                              double(sh.connected_anchor ? math::length(*sh.connected_anchor - sh.anchor) : 0.0f));
            else
                std::snprintf(text, sizeof text, angle ? "%s limit  %.1f deg  (range %.1f to %.1f)" : "%s limit  %.3f m  (range %.3f to %.3f)",
                              hot == P::MinLimit ? "Min" : "Max", double(hot == P::MinLimit ? mn : mx), double(mn), double(mx));
            break;
        case P::None: break;
        }
        const ImVec2 at(io.MousePos.x + 16, io.MousePos.y + 12);
        const ImVec2 ts = ImGui::CalcTextSize(text);
        dl->AddRectFilled(ImVec2(at.x - 4, at.y - 2), ImVec2(at.x + ts.x + 4, at.y + ts.y + 2), IM_COL32(20, 20, 24, 210), 3.0f);
        dl->AddText(at, IM_COL32(255, 240, 180, 255), text);
    }
    dl->PopClipRect();
    return consumed;
}

} // namespace gamut::editor
