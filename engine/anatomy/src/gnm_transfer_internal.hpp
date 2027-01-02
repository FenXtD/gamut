// SPDX-License-Identifier: Apache-2.0
// GNM head identity on MIMIC (ADR-1361): the correspondence that carries Google's GNM v4.0 head
// components onto MIMIC's head. mimic.cpp owns the MIMIC asset and builds one transfer per
// template variant; mimic_gnm.cpp builds and applies it.
#pragma once
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/math.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace gamut::anatomy::detail {

// Motion signature of a head point (ADR-1362): how far jawDrop, eyesClosed_L and eyesClosed_R move
// it, each over that shape's largest skin motion. The correspondence matches it as well as
// position, kMotionWeight metres per unit, so closed lips and lids bind upper to upper.
inline constexpr std::size_t kMotionFeatures = 3;
inline constexpr float kMotionWeight = 0.02f;

struct GnmTransfer {
    bool ok{false};
    // MIMIC positions the head blend reaches (head weight > 0), local index i -> position pos[i].
    std::vector<std::uint32_t> pos;
    std::vector<float> head;                       // head blend weight (0 at the neck .. 1)
    std::vector<std::array<std::uint32_t, 3>> src; // GNM source vertices of the closest skin triangle
    std::vector<std::array<float, 3>> bary;        // barycentric weights on it
    std::vector<float> conf;                       // how much the closest point is trusted (0 .. 1)
    std::vector<std::uint32_t> nb_start, nb;       // one-ring within `pos` (local indices, CSR)
    // GNM's frame -> MIMIC's rest frame: x_m = scale * Rx(pitch) * x_g + offset.
    float scale{1};
    float pitch{0}; // radians about +X
    math::Vec3 offset{};
    float eye_spacing{0}; // the template's eye spacing in metres (the scale is per this)
    mimic::GnmFit fit;
};

// rest: MIMIC template positions; head_w: per position head blend; tri: skin triangles as
// position indices; eye_l, eye_r: the template's eye joints; motion: per position motion signature
// (empty = match by position only).
[[nodiscard]] GnmTransfer build_gnm_transfer(std::span<const math::Vec3> rest, std::span<const float> head_w,
                                             std::span<const std::uint32_t> tri, math::Vec3 eye_l, math::Vec3 eye_r,
                                             std::span<const std::array<float, kMotionFeatures>> motion = {});

// Moves the head positions in P by the GNM identity offsets `coeffs` (gnm::identity_names()
// order) and the eye joints by GNM's eye-joint offsets, scaled to the body's current eye spacing.
// Returns false (and changes nothing) when every coefficient is 0 or the transfer is not ok.
bool apply_gnm_identity(const GnmTransfer& T, std::span<const float> coeffs, std::vector<math::Vec3>& P,
                        math::Vec3& eye_l, math::Vec3& eye_r);

// GNM's expression shapes carried onto MIMIC's head (ADR-1362): for each GNM expression
// (gnm::expression_names() order) at full weight, the offset of every transfer position in
// MIMIC's template frame and at the template's eye spacing, faded by the head weight. Callers
// scale by their face's eye spacing over GnmTransfer::eye_spacing. Empty when the transfer is not ok.
[[nodiscard]] std::vector<std::vector<math::Vec3>> gnm_expression_offsets(const GnmTransfer& T);

// MIMIC's nose registered onto GNM's mean nose (ADR-2635, mimic_nose.cpp): per moved template
// position, its displacement. P: template positions; tri: skin triangles as position indices;
// eye_l, eye_r: the template's eye joints; vestibule: per position how deep in a carved nostril
// it lies (0 outside; those are left out of the rigid alignment).
struct NoseGraft {
    bool ok{false};
    std::vector<std::pair<std::uint32_t, math::Vec3>> moved;
    std::uint32_t zone_vertices{0};
    float scale{1};              // GNM nose size on MIMIC relative to the eye-spacing scale
    float mean_residual_mm{0};   // distance to GNM's skin where the fit was asked to hold
    float max_residual_mm{0};
};
[[nodiscard]] NoseGraft graft_gnm_nose(std::span<const math::Vec3> P, std::span<const std::uint32_t> tri,
                                       math::Vec3 eye_l, math::Vec3 eye_r, std::span<const float> vestibule);

} // namespace gamut::anatomy::detail
