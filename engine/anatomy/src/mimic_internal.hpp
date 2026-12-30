// SPDX-License-Identifier: Apache-2.0
// Read-only views of the embedded MIMIC base model for other MIMIC sources (mimic.cpp owns it).
#pragma once
#include "nails_internal.hpp"
#include "toes_internal.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace gamut::anatomy {
struct Body;
}

namespace gamut::anatomy::detail {

// Scalp mask evaluated exactly at a point (ADR-1540): the scalp's skin triangles are about 15 mm
// across, so the per-vertex mask interpolated over them drew the hairline as blocky steps. `head`
// is 1 per skin render vertex weighted mostly to Head (0 elsewhere); the mask at a point p inside
// a skin triangle is at(p) times `head` interpolated there. Empty when the body has no MIMIC head.
struct ScalpSampler {
    std::vector<float> head;
    std::function<float(math::Vec3)> at;
    [[nodiscard]] bool ok() const { return bool(at) && !head.empty(); }
};
[[nodiscard]] ScalpSampler mimic_scalp_sampler(const Body& body);

struct MimicTopology {
    std::uint32_t positions{0};            // welded position vertices (MHR LOD 1 order)
    std::span<const std::uint32_t> map;    // render vertex -> position; render vertices come first in a body
    std::span<const std::uint32_t> tri;    // base skin triangles (render indices, incl. the mouth cover)
    // Forefoot refinement (ADR-0642): positions from base_positions on are edge midpoints of the
    // two positions in parents[i - base_positions] (parents always precede their midpoint).
    std::uint32_t base_positions{0};
    std::span<const std::array<std::uint32_t, 2>> parents;
};
// genitals: the ADR-0790 variant (a body's Body::genitals.ok).
[[nodiscard]] MimicTopology mimic_topology(bool genitals = false);

// Nails (ADR-0643): the twenty nail frames and each position's plate coordinates (render
// vertex v of a body's skin reads position[map[v]]).
struct MimicNails {
    std::span<const NailFrame> frames;
    std::span<const NailCoord> position;
    std::span<const std::uint32_t> map;
};
[[nodiscard]] MimicNails mimic_nails(bool genitals = false);

// Nostril vestibules (ADR-1528): each position's depth into the carved naris, 0..1 (render vertex
// v of a body's skin reads depth[map[v]]; empty if the template could not be carved).
struct MimicNostrils {
    std::span<const float> depth;
    std::span<const float> rim; // ADR-1534
    std::span<const std::uint32_t> map;
};
[[nodiscard]] MimicNostrils mimic_nostrils(bool genitals = false);

// MakeHuman forefoot transfer (ADR-0647): the rest template the bake reads, i.e. the refined,
// toe-sculpted position surface before the baked MakeHuman displacements are added (call
// mimic_skip_makehuman_feet() before the first MIMIC use for that state).
struct MimicRest {
    std::span<const math::Vec3> pos;             // rest positions
    std::span<const std::uint32_t> map;          // render vertex -> position
    std::span<const std::uint32_t> tri;          // base skin triangles (render indices)
    std::span<const ToeField> toes;              // left, right
    std::span<const math::Vec3> foot_joint;      // Foot.L, Foot.R rest joints
    bool makehuman_feet{false};                  // the baked displacements were applied
    std::span<const math::Vec3> makehuman_delta; // per position (empty if not applied)
};
[[nodiscard]] MimicRest mimic_rest();
void mimic_skip_makehuman_feet();

} // namespace gamut::anatomy::detail
