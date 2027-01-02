// SPDX-License-Identifier: Apache-2.0
#pragma once
// MIMIC Human to strand groom in one call (ADR-1127): the scalp locks of a MIMIC hairstyle
// (anatomy::mimic::grow_hair_locks) become the guides of an engine groom layer whose style is
// read from the hairstyle's texture (curl type, wave flatness, clumps, frizz, colour), so a
// character made in MIMIC wears simulated, renderable strand hair without leaving the engine.

#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/result.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/groom.hpp"

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace gamut::groom {

struct MimicGroomOptions {
    float strands_per_cm2{150.0f};     // render strands per cm^2 of scalp (real scalps: 150-300 hairs)
    std::uint32_t max_strands{150000}; // cap on the render strands
    std::uint32_t min_segments{16};    // guide segments; curled locks get more (up to 128) to keep their curl
    float points_per_turn{6.0f};       // guide points per lock curl turn
    float root_width_mm{0.07f};        // fibre width at the root (millimetres)
    // ADR-2660: strands grow this far past the scalp mask's edge, thinning to nothing, as a real
    // hairline grades from dense hair to vellus over about a centimetre. 0 stops at the mask.
    float hairline_mm{12.0f};
    std::uint32_t seed{1};
};

struct MimicGroom {
    Groom groom;              // one Region::Scalp layer, "scalp"
    SurfaceSelection scalp;   // the head skin it is grown on (bind_layer it to follow the skin)
    std::size_t locks{0};     // MIMIC locks used as guides
    float scalp_area_cm2{0};  // scalp-mask weighted area
};

// Errors when `body` is not a MIMIC body, the style is None or no lock is usable.
[[nodiscard]] Result<MimicGroom> mimic_groom(const anatomy::Body& body, const anatomy::mimic::HairOptions& hair,
                                             const MimicGroomOptions& options = {});
// ADR-2629: a MIMIC character's scalp hair as strands, from its design and look in one call, for
// the Character studio's "Strands" hair. The body is generated without scalp hair (the saved model
// then carries no scalp cards), the look's hairstyle is grown on it as locks and turned into a
// scalp layer as mimic_groom does, named after `name`. ADR-2671: a look with a haircut
// (Look::haircut, a hairstyle_preset name) grows that haircut with grow_hairstyle instead, under the
// look's hairline and in the look's hair colour graded as the locks are (mimic_hair_style), and
// needs no card style. Errors when the look has neither, or for an unknown haircut.
struct MimicLookGroom {
    Groom groom;            // one Region::Scalp layer
    anatomy::Body body;     // the bald body the groom was grown on (save this model with it)
    std::size_t locks{0};
};
// `textures` (ADR-2660) also bakes the body's materials at look.texture_size with the hairstyle,
// so the scalp under the strands takes the hair-tinted tone and the painted hairline hairs the
// card hair gets (ADR-0622, ADR-1515), then drops the card parts: the returned body is ready to
// save. Without it the body has flat colours (fast, for tests and previews).
[[nodiscard]] Result<MimicLookGroom> mimic_look_groom(const anatomy::mimic::Design& design, const anatomy::mimic::Look& look,
                                                      std::string_view name = "hair", const MimicGroomOptions& options = {},
                                                      bool textures = false);
// The groom style mimic_groom uses for a hairstyle (lengths and segments set by the locks).
[[nodiscard]] Style mimic_hair_style(const anatomy::mimic::HairOptions& hair, float mm_per_head_mm);

// Face hair (ADR-1128): the MIMIC brow, lash and beard cards on a body ("eye_brows",
// "eye_lashes", "hair_beard" parts) become strand layers. Every brow hair and every lash is one
// guide with one strand on exactly the authored path; each beard card is a lock dealt
// `beard_strands_per_mm` strands per millimetre of card width. Each layer gets its own small
// skin surface around its roots for binding.
struct MimicFaceGroomOptions {
    bool brows{true}, lashes{true}, beard{true};
    float beard_strands_per_mm{3.0f};  // strands per mm of beard card width (cards are 1-4 mm wide)
    std::uint32_t max_beard_strands{40000};
    std::uint32_t min_segments{4};     // guide segments (brows have 3, lashes 4, beards 5-9 card rows)
    std::uint32_t seed{7};
};

struct MimicFaceLayer {
    Region region{Region::Custom};
    std::size_t cards{0};       // source cards (hairs for brows and lashes)
    SurfaceSelection surface;   // the skin around the roots
};

struct MimicFaceGroom {
    Groom groom;                        // one layer per region found, in brows, lashes, beard order
    std::vector<MimicFaceLayer> layers; // parallel to groom.layers
};

// A ribbon part's cards as curves (card centre line, one point per row) and widths (root row).
// Cards are the connected components of the part's triangles; rows are vertex pairs.
struct CardCurves {
    std::vector<math::Vec3> points;
    std::vector<std::uint32_t> first{0};
    std::vector<float> width;
    [[nodiscard]] std::size_t cards() const noexcept { return first.size() - 1; }
};
[[nodiscard]] CardCurves card_curves(const anatomy::Body& body, std::string_view part);

// Errors when the body has none of the requested parts.
[[nodiscard]] Result<MimicFaceGroom> mimic_face_groom(const anatomy::Body& body, const MimicFaceGroomOptions& options = {});

// Body hair and peach fuzz (ADR-1910): terminal hair on the arms, hands, legs, feet, chest,
// abdomen, back and under the arms, and vellus on the face, as strand layers on the body's own
// skin. Each tract is one layer grown on the skin skinned to its joints, with a density mask from
// the skeleton and a per-vertex flow (Surface::flow) after the hair-stream charts, so forearm hair
// points to the wrist and the little finger, shin hair down and out, chest hair toward the
// sternum, the trail under the navel up to it, and underarm hair radiates from the hollow.
enum class BodyHairTract : std::uint8_t { UpperArm, Forearm, Hand, Thigh, Shin, Foot, Chest, Abdomen, Back, Underarm, PeachFuzz };
[[nodiscard]] std::string_view body_hair_tract_name(BodyHairTract t) noexcept;

struct MimicBodyHairOptions {
    float amount{0.55f};   // 0 none .. 1 very hairy: density, length and coarseness of terminal hair
    // Per-tract multipliers (0 .. 2; 0 = shaved or none).
    float arms{1.0f}, hands{1.0f}, legs{1.0f}, feet{1.0f};
    float chest{1.0f}, abdomen{1.0f}, back{0.25f}, underarms{1.0f};
    float length{1.0f};    // length multiplier (0.1 .. 4)
    float density{1.0f};   // render strand multiplier (LOD budget, not the look)
    float peach_fuzz{1.0f};          // 0 .. 1 face vellus
    float peach_fuzz_density{60.0f}; // vellus render strands per cm^2 (real faces carry several hundred)
    std::array<float, 3> color{-1, -1, -1}; // linear RGB; negative = the body's brow colour
    std::uint32_t max_strands_per_layer{40000};
    std::uint32_t seed{11};
    // Defaults for a body's sex profile: terminal hair on a male trunk and limbs, light limb hair
    // and no trunk or underarm hair on the female profile.
    [[nodiscard]] static MimicBodyHairOptions for_body(const anatomy::Body& body);
};

struct MimicBodyHairLayer {
    BodyHairTract tract{BodyHairTract::Forearm};
    int side{2};              // 0 the body's left (+x), 1 its right, 2 both / centre
    float area_cm2{0};        // mask-weighted skin area
    SurfaceSelection surface; // the skin it grew on (bind_layer it to follow the skin)
};

struct MimicBodyHair {
    Groom groom;                           // one layer per tract and side, named "forearm.L", "chest", ...
    std::vector<MimicBodyHairLayer> layers; // parallel to groom.layers
};

// Errors when `body` is not a skinned MIMIC body or the options grow nothing.
[[nodiscard]] Result<MimicBodyHair> mimic_body_groom(const anatomy::Body& body, const MimicBodyHairOptions& options = {});

} // namespace gamut::groom
