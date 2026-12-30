// SPDX-License-Identifier: Apache-2.0
// Garment drape solver (ADR-1700): an XPBD cloth solve over a garment's own triangle mesh, used by
// the MIMIC wardrobe (mimic_wardrobe.cpp) to let each fitted shell hang, sag and buckle into folds
// against the body before it is skinned.
#pragma once
#include "gamut/core/math.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace gamut::anatomy::detail {

struct DrapeProblem {
    std::vector<math::Vec3> x;                       // start positions in, draped positions out
    std::vector<std::array<std::uint32_t, 3>> tris;  // garment triangles
    std::vector<float> inv_mass;                     // per particle; 0 = fixed
    std::vector<math::Vec3> anchor;                  // per particle: where the fitted shell put it
    std::vector<float> tether;                       // max distance from the anchor (< 0: free)
    std::vector<math::Vec3> floor;                   // per particle: stay on this side of the anchor's plane (0: none)
    std::vector<math::Vec3> seed;                    // per particle: buckling direction (unit or zero)
    // Rest length of the pair (a, b) whose start distance is `len`: the garment's pattern, which
    // is longer than the shell where the garment has slack (it buckles there into folds).
    std::function<float(std::uint32_t a, std::uint32_t b, float len)> rest;
    // Signed distance of particle i at p outside everything it lies on (skin and garments worn
    // under it), with the push-out normal; large when nothing is near.
    std::function<float(std::uint32_t i, math::Vec3 p, math::Vec3& n)> distance;
};

struct DrapeParams {
    int steps{90};                   // simulated steps (dt each)
    int substeps{3};                 // XPBD substeps per step (one constraint pass each)
    float dt{1.0f / 60.0f};
    math::Vec3 gravity{0, -9.81f, 0};
    float damping{0.08f};            // share of the velocity removed per substep
    // XPBD compliances divided by the substep squared, for unit particle masses (0 = rigid):
    // edge lengths, and the bending pairs (the two vertices opposite each interior edge).
    float stretch_compliance{0.0f};
    float bend_compliance{4.0f};
    float clearance{0.001f};         // kept between the cloth and what it lies on
    float friction{0.6f};            // share of the tangential slide removed on contact
    float seed_mm{0.6f};             // initial push along `seed` that lets compressed cloth buckle out
    float max_speed{0.5f};           // m/s: the settle is slow, so faster motion is a solver artefact
    float max_push{0.003f};          // m per contact pass: a deeper reading is a bad nearest surface
    bool flat_bend{true};            // bending rest = the pair's distance unfolded flat (else: at start)
    int collide_every{1};            // substeps between collision passes
};

struct DrapeStats {
    std::uint32_t particles{0}, stretch{0}, bend{0};
    float max_move_mm{0};  // furthest any particle moved from its start
    float mean_move_mm{0};
    std::uint32_t contacts{0}; // particles in contact at the end
};

DrapeStats drape(DrapeProblem& p, const DrapeParams& params);

} // namespace gamut::anatomy::detail
