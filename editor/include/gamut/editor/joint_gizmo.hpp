// SPDX-License-Identifier: Apache-2.0
// The joint gizmo (ADR-1519): a selected Joint or Joint2D drawn in the viewport with handles for
// its anchor, the connected anchor of distance joints, the hinge/slide axis and the limits. Pure
// math over gizmo::View and the components, so tests need no GPU.
#pragma once
#include "gamut/editor/gizmo.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"

#include <optional>
#include <vector>

namespace gamut::editor::joint_gizmo {

enum class Part : std::uint8_t { None, Anchor, ConnectedAnchor, Axis, MinLimit, MaxLimit };

// What is drawn and dragged, in world space. `connected_world` is the connected body's world
// matrix, nullopt when attached to the world (a distance joint's connected anchor is then a
// world point). `handle` is the world length of the axis and the limit arc's radius.
struct Shape {
    bool two_d{false};
    math::Vec3 anchor;
    std::optional<math::Vec3> connected_anchor; // distance joints
    std::optional<math::Vec3> connected_origin; // the connected body, for the link line
    bool has_axis{false};                       // hinge, slider, prismatic, wheel: drawn
    bool axis_editable{false};                  // not for 2D revolute (always the Z axis)
    math::Vec3 axis{0, 1, 0};                   // unit, world
    math::Vec3 normal{1, 0, 0};                 // unit, perpendicular to `axis`: angle zero
    enum class Limits : std::uint8_t { None, Angle, Linear } limits_kind{Limits::None};
    bool limits_on{false};
    float min_limit{0}, max_limit{0}; // degrees or metres, clamped as physics uses them
    // ADR-1640: a distance joint's min and max distance, measured from the anchor along the line
    // to the connected anchor (`axis`), as Linear limits that stay at or above zero.
    bool distance{false};
    float handle{1.0f};
    struct Handle {
        Part part{Part::None};
        math::Vec3 world;
    };
    std::vector<Handle> handles;
};

[[nodiscard]] Shape shape(const physics::JointComponent& j, const math::Mat4& world, const std::optional<math::Mat4>& connected_world,
                          float handle);
[[nodiscard]] Shape shape(const physics::Joint2DComponent& j, const math::Mat4& world,
                          const std::optional<math::Mat4>& connected_world, float handle);

// A NavLink (ADR-1636) uses the same handles: its start as the Anchor, its end as the
// ConnectedAnchor, both in the link entity's local space; there is no axis or limit.
[[nodiscard]] Shape shape(const navigation::NavLinkComponent& l, const math::Mat4& world, float handle);
bool apply(navigation::NavLinkComponent& l, Part part, math::Vec3 p, const math::Mat4& world);

// World point on the limit arc or slide line for a limit value.
[[nodiscard]] math::Vec3 limit_point(const Shape& s, float value);

// The handle under `pixel` within `pick` pixels (nearest to the camera on ties).
[[nodiscard]] Part pick(const gizmo::View& view, const Shape& s, math::Vec2 pixel, float pick = 10.0f);

// Moves `part` to the world point `p` (on the drag plane): anchors move there, the axis points
// from the anchor to it, and limits take the angle or distance it is at. Returns whether the
// joint changed.
bool apply(physics::JointComponent& j, Part part, math::Vec3 p, const Shape& s, const math::Mat4& world,
           const std::optional<math::Mat4>& connected_world);
bool apply(physics::Joint2DComponent& j, Part part, math::Vec3 p, const Shape& s, const math::Mat4& world,
           const std::optional<math::Mat4>& connected_world);

// The plane a part is dragged on: limits and the 3D axis tip on the plane through the anchor
// across the axis (the arc's plane) or facing the camera; points on the ground-or-camera plane as
// spline points; 2D joints on the XY plane.
struct DragPlane {
    math::Vec3 point, normal;
};
[[nodiscard]] DragPlane drag_plane(const gizmo::View& view, const Shape& s, Part part, bool vertical);

} // namespace gamut::editor::joint_gizmo
