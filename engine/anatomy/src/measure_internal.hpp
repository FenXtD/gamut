// SPDX-License-Identifier: Apache-2.0
// Internal tape measurement entry point for solvers that evaluate many bodies of one topology.
#pragma once
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <cstdint>
#include <span>

namespace gamut::anatomy::detail {

// Bit i selects row i of Measurements::rows() (0 height, 1 chest, ... 13 torso length).
inline constexpr std::uint32_t kAllMeasurements = (1u << 14) - 1;

// measure() restricted to the rows in `mask` (the others stay 0). `weld` maps each vertex to a
// representative of the vertices at the same position (as UV seams split them); empty = derive
// it from positions as measure() does. Rows in the mask equal measure()'s when the weld matches.
[[nodiscard]] Measurements measure_rows(const Body& body, std::uint32_t mask, std::span<const std::uint32_t> weld = {});

// MIMIC's render-vertex -> welded-position map (exact, from the asset).
[[nodiscard]] std::span<const std::uint32_t> mimic_weld();
// The number of welded positions (the length of Params::residual, ADR-2403).
[[nodiscard]] std::size_t mimic_position_count();

// mimic::generate() without the eyes (ADR-0611): the skin alone, as the tape solver measures it.
[[nodiscard]] Body mimic_generate_skin(const mimic::Params& params);

} // namespace gamut::anatomy::detail
