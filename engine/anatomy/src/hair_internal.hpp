// SPDX-License-Identifier: Apache-2.0
// MIMIC hair internals shared by the scalp groom (mimic_hair.cpp), facial hair (mimic_beard.cpp)
// and the skin painter (mimic_skin.cpp), ADR-0638.
#pragma once
#include "gamut/anatomy/anatomy.hpp"

#include <cstdint>
#include <vector>

namespace gamut::anatomy::detail {

// Face landmarks measured on a MIMIC body (metres, body frame), as the skin painter finds them.
struct FacePoints {
    math::Vec3 eyes;      // midpoint of the two eyes
    math::Vec3 nose_tip;  // most forward midline point between eyes and mouth
    math::Vec3 mouth_mid; // centre of the lip line
    float mouth_half{0.025f};
    float ear_z{0};       // mean z of the two ears
    float ear_x{0.07f};   // mean |x - midline| of the two ears
    float mm{0.001f};     // head millimetre (63 mm interpupillary distance)
};
[[nodiscard]] bool mimic_face_points(const Body& body, FacePoints& out);

// RGBA strand atlas (8 variants side by side, v root -> tip) with per-strand colour, as the
// scalp hair uses it; the beard bakes its own with its colour and grey.
struct StrandLook {
    math::Vec3 color{0.09f, 0.06f, 0.045f}; // linear
    float grey{0}, roots{0}, tips{0}, wave{0}, frizz{0};
};
[[nodiscard]] std::vector<std::uint8_t> mimic_strand_atlas(std::uint32_t size, std::uint32_t seed, const StrandLook& look);
inline constexpr int kStrandVariants = 8;

// Follicle cover (0..1) of the body's recorded beard (Body::beard_style) at a rest skin point,
// for the skin painter's under-tone; 0 everywhere without a beard.
[[nodiscard]] float mimic_beard_cover(const Body& body, const FacePoints& P, math::Vec3 p, math::Vec3 n);

// Adds the beard's rows to expressions that move its root skin: each card is rigid in its root
// triangle's frame, so it follows the jaw and lips. Rows are appended (beard vertices are last).
void mimic_beard_expressions(const Body& body, std::vector<Expression>& out);
// Adds scalp hair (hair_scalp cards, hair_strands ribbons) to the rows that move the skin under
// it: each vertex takes its nearest skin vertex's delta, faded out from 5 to 30 mm (ADR-1384).
void mimic_scalp_hair_expressions(const Body& body, std::vector<Expression>& out);

} // namespace gamut::anatomy::detail
