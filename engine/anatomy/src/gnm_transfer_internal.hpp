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
#include <vector>

namespace gamut::anatomy::detail {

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
// position indices; eye_l, eye_r: the template's eye joints.
[[nodiscard]] GnmTransfer build_gnm_transfer(std::span<const math::Vec3> rest, std::span<const float> head_w,
                                             std::span<const std::uint32_t> tri, math::Vec3 eye_l, math::Vec3 eye_r);

// Moves the head positions in P by the GNM identity offsets `coeffs` (gnm::identity_names()
// order) and the eye joints by GNM's eye-joint offsets, scaled to the body's current eye spacing.
// Returns false (and changes nothing) when every coefficient is 0 or the transfer is not ok.
bool apply_gnm_identity(const GnmTransfer& T, std::span<const float> coeffs, std::vector<math::Vec3>& P,
                        math::Vec3& eye_l, math::Vec3& eye_r);

} // namespace gamut::anatomy::detail
