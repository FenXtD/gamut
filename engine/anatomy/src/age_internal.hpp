// SPDX-License-Identifier: Apache-2.0
// MIMIC child proportions (ADR-2490), shared between mimic.cpp (generate) and mimic_age.cpp.
#pragma once
#include "gamut/anatomy/mimic.hpp"

namespace gamut::anatomy::detail {

// True for 0 < age < 18 (a child body).
[[nodiscard]] bool mimic_is_child(float age);
// Before the skin is built: clamps age_years to 4 .. 18 (0 for adults) and, for a child, forces the
// adult-only detail off and adds the child face and form offsets.
void mimic_child_params(mimic::Params& p);
// After the adult body is complete (eyes, mouth, lashes, brows, head size): retargets the rest
// skeleton and skin to the child's proportions and stature. No effect for adults.
void mimic_apply_age(Body& body, const mimic::Params& p);

} // namespace gamut::anatomy::detail
