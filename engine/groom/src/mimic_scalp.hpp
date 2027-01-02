// SPDX-License-Identifier: Apache-2.0
#pragma once
// Internal: the MIMIC head skin a scalp groom grows on (mimic_groom, grow_hairstyle).

#include "gamut/anatomy/anatomy.hpp"
#include "gamut/core/result.hpp"
#include "gamut/groom/binding.hpp"

#include <vector>

namespace gamut::groom::detail {

struct MimicScalpSurface {
    SurfaceSelection sel;    // skin triangles above `lowest` less 2 cm
    double cm2{0};           // scalp-mask weighted area
    std::vector<float> mask; // per surface vertex: the scalp mask, graded hairline_mm past its edge
};
[[nodiscard]] Result<MimicScalpSurface> mimic_scalp_surface(const anatomy::Body& body, float lowest, float hairline_mm);

} // namespace gamut::groom::detail
