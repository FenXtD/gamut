// SPDX-License-Identifier: Apache-2.0
#pragma once
// Procedural hairstyles (ADR-2663): any haircut as a handful of barber's parameters, grown as a
// strand groom on a MIMIC head. A hairstyle is described the way a stylist describes one (where the
// parting is, how long the hair is at the crown, the fringe, the sides and the nape, where it is cut,
// how it is combed, whether it is gathered into a ponytail, a bun or pigtails, its curl pattern) and
// is grown by tracing one guide per root through a flow field over the real head:
//
//   * Roots: the MIMIC scalp's roots (hair_scalp, a few millimetres apart) with its graded hairline.
//   * Flow: each root's comb direction on the scalp is a blend of the natural fall away from the
//     crown whorl (with its swirl), the parting (hair combed away from the part line on each side),
//     a slick-back sweep, a fringe combed forward over the forehead, side sweep, tucking behind the
//     ears, a mohawk strip standing up, and, for gathered styles, the pull toward the band.
//   * Growth: the guide is integrated in millimetre steps with a bending stiffness, gravity and
//     collision against the head and the shoulders (signed distance fields). Hair lies on the skull
//     in a shell whose height grows with the distance travelled, so hair from higher roots lies over
//     hair from lower ones and the style has volume instead of hugging the scalp; past the skull it
//     hangs under gravity and drapes over the shoulders.
//   * Cut: the length field (crown, fringe, sides, nape, layering) and an optional blunt cut plane
//     (level, A-line or inverted) end each guide; an undercut clips the sides and back short.
//   * Gathers: hair combed tightly over the head to a band at the tie point, then a tail that leaves
//     the band with its strands in order, spreads, arcs and falls under gravity (ponytail, pigtails,
//     half-up), or winds into a bun around the tie.
//   * Texture: the strands take the curl type (I .. VIII, ADR-1124), clumping and frizz; strand curls
//     are phased per clump (ADR-2663) so curly hair forms ringlets instead of cancelling out.
//
// Sides of a parting, an undercut and each pigtail are separate interpolation groups
// (Guide::group), so render strands never blend guides combed in different directions.

#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/result.hpp"
#include "gamut/groom/behaviour.hpp"
#include "gamut/groom/mimic.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace gamut::groom {

enum class Parting : std::uint8_t { None, Center, Side, Zigzag };
enum class Gather : std::uint8_t { None, Ponytail, Pigtails, Bun, HalfUp };
// Sectioned styles (ADR-2674): the scalp is parted into sections and each section's hair is
// worked into one rope. Locs are matted ropes (LocSpec), box braids hang as three-strand plaits
// from square-ish sections, and cornrows are underhand (Dutch) plaits laid along the scalp from
// the front hairline to the nape in rows, picking up the row's hair as they go (BraidSpec feed).
enum class Sections : std::uint8_t { None, Locs, Braids, Cornrows };

// Lengths are metres of hair; positions on the head are in head radii (the fitted scalp sphere)
// measured from its centre: x to the head's left, y up, z forward.
struct Hairstyle {
    std::string name{"custom"};
    // ---- Length and cut
    float length{0.30f};        // at the crown
    float fringe_length{-1.0f}; // at the front hairline (< 0: length)
    float side_length{-1.0f};   // over the ears (< 0: length)
    float nape_length{-1.0f};   // at the nape (< 0: length)
    float layering{0.0f};       // 0 one length .. 1 layered: hair from higher roots is cut shorter
    float cut_height{-9.0f};    // blunt cut plane, head radii below the centre (< -8: no cut)
    float cut_angle{0.0f};      // + the cut falls lower toward the face (A-line), - toward the back
    float undercut{-9.0f};      // roots below this height (head radii) are clipped (< -8: none)
    float undercut_length{0.004f};
    float strip{0.0f};          // > 0: only a centre strip this wide (head radii) keeps its length (mohawk)
    float length_variation{0.12f};
    // ---- Parting and flow
    Parting parting{Parting::None};
    float part_x{0.0f};         // the parting's side offset (head radii, + head's left)
    float part_depth{0.75f};    // how far back the parting runs (0 hairline .. 1 the crown)
    float sweep_back{0.0f};     // 0 falls naturally .. 1 combed straight back
    float fringe{0.0f};         // 0 none .. 1 a full fringe combed forward over the forehead
    float fringe_side{0.0f};    // the fringe swept to a side (-1 .. 1)
    float tuck{0.0f};           // 0 .. 1 the sides combed back behind the ears
    float swirl{0.25f};         // the crown whorl's turn
    float lift{0.2f};           // root lift off the scalp (0 flat .. 1 standing)
    float volume{0.5f};         // how far hair stands off the head as it piles up
    float stiffness{0.25f};     // 0 falls straight away .. 1 holds its direction (spikes, mohawk)
    float gravity{1.0f};
    // ---- Gathered styles
    Gather gather{Gather::None};
    float tie_height{0.35f};    // 0 nape .. 1 top of the head
    float tie_side{0.55f};      // pigtails: how far round to the side the two ties sit (0 .. 1)
    float tail_lift{0.35f};     // how far the tail leaves the band outward before it falls
    float tail_spread{0.5f};    // how much the tail fans out
    float band_radius{0.011f};  // metres
    float bun_radius{0.035f};   // metres
    float loose{0.0f};          // face-framing pieces left out of the gather (0 .. 1)
    float half_up{0.55f};       // half-up: roots above this height (head radii) are gathered
    // ---- Sectioned styles (ADR-2674): the gather, parting, fringe and curl settings are not used;
    // the length field, the comb (for locs and box braids) and the colour are.
    Sections sections{Sections::None};
    float section_size{0.022f}; // metres between section centres (cornrows: between rows)
    float rope_radius{0.005f};  // metres: a loc's or a braid's radius
    float braid_pitch{0.02f};   // metres of braid per full crossing cycle (locs: per fibre coil turn)
    // ---- Texture and colour
    bool curly{false};
    CurlType curl{CurlType::I};
    float curl_scale{1.0f};     // curl diameter relative to the type's
    float clump{0.35f};
    float sub_clump{0.3f};
    float frizz{0.02f};
    float edge_length{0.02f}; // hairline baby hairs: length of the strands at the graded edge (ADR-2667)
    // Pigment (ADR-2665): eumelanin (black 8, dark brown 2, brown 1.1, light brown 0.6, blond
    // 0.25, platinum 0.05) and pheomelanin (auburn and red 0.5 .. 2). The fibre colours follow from
    // the melanin absorption (d'Eon 2011, Chiang 2016), which keeps the depth and warmth real hair
    // has; the ends carry `tip_lighten` less eumelanin (sun and wear). A negative eumelanin uses
    // root_color and tip_color as they are (multiple-scattered fibre colours, linear).
    float eumelanin{1.1f};
    float pheomelanin{0.1f};
    float tip_lighten{0.2f};
    math::Vec3 root_color{0.03f, 0.021f, 0.015f};
    math::Vec3 tip_color{0.055f, 0.038f, 0.026f};
};

// The preset hairstyles by name ("long_straight", "center_part", "side_part", "bob", "a_line_bob",
// "pixie", "buzz", "crew_cut", "undercut", "slick_back", "bangs", "curtain_bangs", "shag",
// "wavy", "curly", "coily", "afro", "ponytail", "high_ponytail", "pigtails", "bun", "half_up",
// "mohawk", "mullet", "locs", "box_braids", "cornrows").
[[nodiscard]] std::span<const std::string_view> hairstyle_names() noexcept;
// Errors for an unknown name.
[[nodiscard]] Result<Hairstyle> hairstyle_preset(std::string_view name);

struct HairstyleOptions {
    float root_spacing_mm{4.5f};        // guide spacing on the scalp (head millimetres)
    float step_mm{2.5f};                // tracing step
    std::uint32_t segments{48};         // guide segments
    MimicGroomOptions strands;          // render strand density, widths, hairline grading, seed
};

// The hairstyle grown on a MIMIC body (which should have no scalp hair of its own), as one
// Region::Scalp layer bound to the head skin. `hair` gives the hairline (HairOptions::shape:
// hairline height, recession, crown, temples); its style and lengths are ignored. Errors for
// non-MIMIC bodies or when no root is usable.
[[nodiscard]] Result<MimicGroom> grow_hairstyle(const anatomy::Body& body, const Hairstyle& style,
                                                const anatomy::mimic::HairOptions& hair = {},
                                                const HairstyleOptions& options = {});

} // namespace gamut::groom
