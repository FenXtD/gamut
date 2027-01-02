// SPDX-License-Identifier: Apache-2.0
// Sectioned hairstyles (ADR-2674): the bridge from grow_hairstyle to the structure generators
// (structure.hpp), which cannot share a translation unit with hairstyle.hpp (each declares its
// own Gather).
#pragma once
#include "gamut/groom/curves.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace gamut::groom::detail {

enum class RopeKind : std::uint8_t { Locs, Braids, Cornrows };

struct Rope {
    std::vector<math::Vec3> path; // locs and box braids: the core, root first; cornrows: the part past the nape
    math::Vec3 from{}, to{};      // cornrows: the row's front and back roots (the plait is laid between them)
    math::Vec3 normal{};          // scalp normal at the root
    float catchment{0};           // cornrows: how far beside the row the hair is picked up (metres)
    std::uint32_t seed{1};
};

struct RopeHead {
    math::Vec3 centre{}, up{0, 1, 0}, forward{0, 0, 1};
    float radius{0.09f};
    std::function<float(math::Vec3)> skin;
};

// Owning curves with the CurveSet extras a structure carries.
struct RopeCurves {
    std::vector<math::Vec3> points;
    std::vector<std::uint32_t> first{0};
    std::vector<math::Vec3> normals;
    std::vector<float> widths, ties;
    std::vector<std::uint32_t> leaders;
    float longest{0}; // the longest core (metres)
    [[nodiscard]] CurveSet view() const noexcept { return {points, first, normals, widths, ties, leaders}; }
};

// The fibres and cores of every rope: locs (LocSpec with the given cores), hanging box braids
// or Dutch cornrows laid over the scalp and fed along the row (BraidSpec).
[[nodiscard]] RopeCurves build_ropes(RopeKind kind, const RopeHead& head, const std::vector<Rope>& ropes, float rope_radius,
                                     float pitch, float frizz, std::uint32_t seed);

} // namespace gamut::groom::detail
