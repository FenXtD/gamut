// SPDX-License-Identifier: Apache-2.0
// MIMIC eyelashes (ADR-0614), shared between mimic.cpp (eye rig) and mimic_lashes.cpp (geometry).
#pragma once
#include "gamut/anatomy/anatomy.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace gamut::anatomy::detail {

// What the lashes are grown from: each eye's lid-opening rim (ordered render vertices, one loop)
// and its eyeball centre and radius on this body.
struct LashRig {
    std::array<std::vector<std::uint32_t>, 2> rim;
    std::array<math::Vec3, 2> centre;
    std::array<float, 2> radius{};
    // Pushes a point out of the eye (every sampled gaze) to its surface + gap; returns whether it
    // moved. Used to lay the tear line and caruncle on the eye (ADR-0615).
    std::array<std::function<bool(math::Vec3&, float)>, 2> clear;
};

// The rig of a MIMIC body with eyes (empty rims otherwise); the skin painter's liner follows the
// rims (ADR-0671).
[[nodiscard]] LashRig mimic_lash_rig(const Body& body);

// Appends the "eye_lashes" part (tapered ribbons, double-sided) after the existing parts.
void mimic_add_lashes(Body& body, const LashRig& rig);
// Adds lash rows to expressions that move a lid rim: lashes are regrown from the moved rim, so
// they turn with the lid. Rows are appended (lash vertices come last, so rows stay sorted).
void mimic_lash_expressions(const Body& body, const LashRig& rig, std::vector<Expression>& out);
// Mascara (ADR-0671) on one lash of kLashVerts positions, as apply_mascara coats it (ADR-1386).
void coat_lash(math::Vec3* lash, float amount);

// ADR-0615: appends "eye_tearline" (a wet translucent strip around each lid margin, laid from the
// rim onto the eye) and "eye_caruncle" (the pink mound in the inner corner), both double-sided.
void mimic_add_eye_adnexa(Body& body, const LashRig& rig);
// Regrows the tear line from moved rims (call after mimic_lash_expressions; rows stay sorted).
void mimic_adnexa_expressions(const Body& body, const LashRig& rig, std::vector<Expression>& out);

// ADR-0616: appends "eye_brows" (hair strands planted on the skin, double-sided) last, in
// body.brows's shape (ADR-0630; set it before calling).
void mimic_add_brows(Body& body);
// The brow arc shared with the skin painter, in eye-local mm at t in [0, 1] (medial head to tail):
// the spine's height above the eye centre and the half-thickness across it.
[[nodiscard]] float brow_spine(float t, const BrowShape& shape);
[[nodiscard]] float brow_half_thickness(float t, const BrowShape& shape);
// The arc's medial head and tail end in eye-local lateral mm (ADR-1365: inner and outer move them).
[[nodiscard]] float brow_head_mm(const BrowShape& shape);
[[nodiscard]] float brow_tail_mm(const BrowShape& shape);
// Moves the brow hairs with their root skin triangles (call last; rows stay sorted).
void mimic_brow_expressions(const Body& body, std::vector<Expression>& out);

} // namespace gamut::anatomy::detail
