// SPDX-License-Identifier: Apache-2.0
// Expression wrinkle region weights (ADR-1381): which morph targets of a mesh drive each region
// of a material's wrinkle maps (assets::ModelWrinkles, imported from MIMIC's "gamut_wrinkles"
// extras), and the per-draw parameters of the runtime's built-in wrinkle shader
// (runtime/wrinkle_shading.hpp).
#pragma once
#include "gamut/core/math.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace gamut::render {
struct MorphTarget;
}

namespace gamut::assets {
struct ModelWrinkles;

inline constexpr std::size_t kWrinkleSlots = 16; // four RGBA masks, one region per channel

struct WrinkleSetup {
    // Per mask channel (mask x 4 + channel): the map (0..2) its region blends toward; -1 = unused.
    std::array<std::int8_t, kWrinkleSlots> map{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    // Per mask channel: the mesh morph targets driving its region and their gains.
    std::array<std::vector<std::pair<std::uint32_t, float>>, kWrinkleSlots> drivers;
};

// The setup of a mesh with these morph targets; nullopt when the material has no complete
// wrinkle data, two regions share a mask channel or no region has a driver on this mesh.
[[nodiscard]] std::optional<WrinkleSetup> wrinkle_setup(const assets::ModelWrinkles& wrinkles,
                                                        std::span<const render::MorphTarget> morphs);

// Region weight of each mask channel: clamp(sum gain x max(morph weight, 0), 0, 1), as
// mimic::wrinkle_weights computes from the expression weights. Unused channels are 0.
[[nodiscard]] std::array<float, kWrinkleSlots> wrinkle_region_weights(const WrinkleSetup& setup,
                                                                    std::span<const float> morph_weights) noexcept;

// The shader's four parameter rows: channel c of row t is mask t channel c, packed as
// 2 x map + weight for a weight in (0, 1], 0 when the region is at rest or unused.
[[nodiscard]] std::array<math::Vec4, 4> wrinkle_shader_params(const WrinkleSetup& setup,
                                                              std::span<const float> morph_weights) noexcept;

} // namespace gamut::assets
