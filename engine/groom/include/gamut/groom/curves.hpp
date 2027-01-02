// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom from authored curves (ADR-1110): a layer whose guides are given curves (the
// lock spines of a MIMIC Human's grown hair, an imported Alembic or XGen guide set, a hand-drawn
// fringe) instead of grown from a Style. Each curve is resampled to the style's segment count and
// its root is bound to the nearest surface triangle, so the layer simulates (GuideSim), binds to
// the skin, takes the editing brushes and renders like any grown layer.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <string>

namespace gamut::groom {

struct CurveSet {
    std::span<const math::Vec3> points;   // every curve's points, root first
    std::span<const std::uint32_t> first; // curve c is points[first[c], first[c + 1])
    // Optional per-curve root normal (the scalp normal); the surface normal at the root otherwise.
    std::span<const math::Vec3> normals;
    // Optional per-curve width in metres (a MIMIC lock's card width, ADR-1113). When given, each
    // curve gets render strands in proportion to its width, spread across a disc of that width
    // around its root and following it alone: the curves act as locks, and the thin hairline
    // locks of a MIMIC groom stay thin instead of taking an even share of the surface.
    std::span<const float> widths;
    // Optional per-curve tie (ADR-1116): the arc fraction 0..1 from the root that is held to the
    // head (a ponytail's band, a French braid woven to the scalp); sets Guide::tie.
    std::span<const float> ties;
    // Optional per-curve leader (ADR-1117): the index of the curve this one rides, or kNoLeader;
    // sets Guide::leader. A leader must not follow another curve.
    std::span<const std::uint32_t> leaders;
    // ADR-2660: with widths, also root strands over the surface's mask wherever no lock's disc
    // reaches (a groom's hairline, temples and nape, which card locks cover by their width but
    // whose roots sit further in), each following its nearest lock. The fill has the locks'
    // average density. Off: only the lock discs grow strands.
    bool fill{false};
    // Optional per-curve interpolation group (ADR-2663); sets Guide::group.
    std::span<const std::uint32_t> groups;
};

// Builds the guides from `curves` on `surface` (roots are snapped onto their nearest triangle;
// curves shorter than 1 mm or with fewer than 2 points are skipped) and cooks the render strands
// with `style` (its length is replaced by each guide's own; segments sets the point count).
// Errors when the surface has no triangle, the index list is malformed or no curve is usable.
[[nodiscard]] Result<Layer> layer_from_curves(const Surface& surface, const CurveSet& curves, const Style& style,
                                              std::uint32_t seed, std::string name = {});

// Resamples a polyline to `count` points evenly spaced by arc length (count >= 2).
[[nodiscard]] std::vector<math::Vec3> resample_curve(std::span<const math::Vec3> curve, std::uint32_t count);

} // namespace gamut::groom
