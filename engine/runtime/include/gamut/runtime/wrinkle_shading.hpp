// SPDX-License-Identifier: Apache-2.0
// Expression wrinkle shading (ADR-1381): a built-in surface shader that blends the animated
// wrinkle maps of a MIMIC human (ADR-0696) over its skin as the face moves, the engine-side
// counterpart of mimic::compose_wrinkles. The importer reads the material's "gamut_wrinkles"
// extras (assets::ModelWrinkles); model upload packs WM1..3, CM1..3 and the four region masks
// into three texture arrays and gives the skin this shader; each draw turns the mesh's morph
// weights (clip, live capture, correctives) into the sixteen region weights.
//
// Per pixel, as compose_wrinkles does on the CPU: f[map] = sum over regions of weight x mask,
// then the base tangent-space normal is lerped toward WM1, WM2, WM3 by clamp(f[k], 0, 1) (and
// renormalised after each step) and the base colour texture toward CM1..3 in linear light. The
// material's colour factor, vertex colour and normal scale apply to the result as to the base.
// Not on OpenGL ES (no texture arrays in its surface shaders); a material asset assigned to the
// mesh renderer replaces the built-in wrinkle shading.
#pragma once
#include "gamut/assets/wrinkles.hpp"

#include <string_view>

namespace gamut::runtime {

using assets::kWrinkleSlots;
using assets::WrinkleSetup;
using assets::wrinkle_region_weights;
using assets::wrinkle_setup;
using assets::wrinkle_shader_params;

// GLSL of the built-in wrinkle surface shader: textures wrinkle_normals (WM1..3, linear),
// wrinkle_colors (CM1..3, sRGB) and wrinkle_masks (four RGBA masks, linear), all 2D arrays.
[[nodiscard]] std::string_view wrinkle_surface_code() noexcept;

} // namespace gamut::runtime
