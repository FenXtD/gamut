// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom head distance field (ADR-0992): a signed distance field of the head mesh the
// groom collides with, built once at load. Replaces the single fitted head sphere, which lets hair
// sink into the brow and ears and float above a flat back of the skull.
#pragma once
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <vector>

namespace gamut::jobs {
class JobSystem;
} // namespace gamut::jobs

namespace gamut::groom {

// A signed distance field on a regular grid (negative inside the surface), sampled trilinearly.
// Outside the grid the distance continues as the distance to the grid box plus the clamped sample,
// so points far from the head read as far outside and cost one box test.
struct DistanceField {
    math::Vec3 origin;     // centre of node (0, 0, 0)
    float cell{0};         // node spacing
    int nx{0}, ny{0}, nz{0};
    std::vector<float> d;  // nx * ny * nz, x fastest

    [[nodiscard]] bool empty() const noexcept { return d.empty(); }
    // Signed distance at `p`; when `gradient` is given it receives the (unnormalised) gradient of
    // the trilinear interpolant, which points away from the surface.
    [[nodiscard]] float sample(math::Vec3 p, math::Vec3* gradient = nullptr) const noexcept;
    [[nodiscard]] math::Vec3 lo() const noexcept { return origin; }
    [[nodiscard]] math::Vec3 hi() const noexcept {
        return origin + math::Vec3{static_cast<float>(nx - 1), static_cast<float>(ny - 1), static_cast<float>(nz - 1)} * cell;
    }
};

struct FieldSettings {
    int resolution{48};   // nodes along the longest axis of the surface bounds
    float padding{0.03f}; // metres added around the surface bounds (hair reaches out this far)
};

// Builds the field of a triangle surface. Distances within two cells of a triangle are exact;
// the rest propagate the nearest triangle across the grid (fast sweeping, as in Batty's SDFGen).
// The sign comes from the angle-weighted pseudo-normal of the nearest feature (Baerentzen and
// Aanaes 2005), so it is exact for closed surfaces and stays sensible near an open selection's
// boundary (a head cut at the neck). Faces are oriented by the surface's vertex normals when it
// has them, by counter-clockwise winding otherwise. Returns an empty field for an empty surface.
[[nodiscard]] DistanceField build_distance_field(const Surface& surface, const FieldSettings& settings = {});

// The field of make_head_surface(1) (ADR-1912), shared by every procedural head: placed with an
// attachment whose scale is the head radius it is that head's field (the head is an ellipsoid,
// 0.9 x 1 x 1.08 radii, which no sphere fits: a sphere of the radius embeds the sides of the
// scalp). Built once per process, on a background job when `jobs` is given (about 50 ms);
// returns nullptr until it is ready.
[[nodiscard]] const DistanceField* unit_head_field(jobs::JobSystem* jobs = nullptr);

} // namespace gamut::groom
