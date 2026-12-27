// SPDX-License-Identifier: Apache-2.0
// Building 2D texture arrays from separate textures on the GPU (ADR-1282), for surface shader
// sampler2DArray slots: terrain layer albedo and normal maps, for example.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/core/math.hpp"
#include "gamut/rhi/rhi.hpp"
#include <cstdint>
#include <span>
#include <string_view>

namespace gamut::render {
class GpuContext;

struct TextureArrayLayer {
    rhi::TextureHandle texture;        // any sampled 2D texture (compressed too); invalid = `fill`
    math::Color fill{1, 1, 1, 1};      // clear colour of a layer with no texture (linear, like any clear)
};

// A size x size array with one layer per entry and a full mip chain: each texture is drawn
// into its layer, filtered from its mip closest to `size`; mips are then generated. `srgb`
// stores RGBA8 sRGB (colour), otherwise RGBA8 linear (normal maps, masks). Not on GLES.
[[nodiscard]] Result<rhi::TextureHandle> build_texture_array(GpuContext& ctx, std::span<const TextureArrayLayer> layers,
                                                             std::uint32_t size, bool srgb, std::string_view name);
// Redraws one layer of an array made by build_texture_array (same format) and regenerates its mips.
[[nodiscard]] Status update_texture_array_layer(GpuContext& ctx, rhi::TextureHandle array, std::uint32_t layer,
                                                const TextureArrayLayer& source);
} // namespace gamut::render
