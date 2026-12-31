// SPDX-License-Identifier: Apache-2.0
// Groom fitting (ADR-2305): one groom on several heads. A groom authored on a source head mesh is
// carried onto a target head by a smooth deformation of space fitted to the two meshes, the way
// Unreal Engine's groom binding asset transfers a groom between skeletal meshes with radial
// basis functions. Roots land exactly on the target surface, every strand keeps its length, and
// the hair's volume follows the change of head shape.
//
// Correspondences: heads with the same topology (vertex and triangle lists of equal size, same
// triangles, as MetaHuman or MIMIC heads with different shapes) pair vertex with vertex; heads
// with different topology need landmark pairs (eye corners, ears, nose tip, chin, crown...).
// The deformation is a biharmonic radial basis function interpolation (kernel |r|) with an
// affine part, through up to `samples` correspondences picked by farthest-point sampling.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace gamut::groom {

struct FitOptions {
    std::uint32_t samples{256};                 // RBF centres, at most (4..2048)
    float smoothing{0.0f};                      // regularisation; 0 interpolates the centres exactly
    std::span<const math::Vec3> source_landmarks; // for heads of different topology: source points...
    std::span<const math::Vec3> target_landmarks; // ...and where each lands on the target
    bool keep_length{true};                     // restore every segment's rest length after deforming
};

struct FitReport {
    bool same_topology{false};
    std::uint32_t centres{0};      // RBF centres used
    float max_centre_error{0.0f};  // largest miss at a centre (m)
    float max_root_offset{0.0f};   // largest distance from a deformed root to the target surface (m)
    std::uint32_t guides{0};
    std::uint32_t authored_strands{0};
};

// ADR-2310: landmark pairs for heads of different topology, from a JSON document
// {"source": [[x, y, z]...], "target": [[x, y, z]...]} (equal lengths, finite numbers), each
// point multiplied by `scale`.
struct LandmarkPairs {
    std::vector<math::Vec3> source, target;
};
[[nodiscard]] Result<LandmarkPairs> parse_landmarks(std::string_view text, float scale = 1.0f);

// A fitted smooth map of space from the source head to the target head.
class SpaceFit {
public:
    [[nodiscard]] static Result<SpaceFit> fit(std::span<const math::Vec3> from, std::span<const math::Vec3> to,
                                              std::uint32_t samples, float smoothing);
    [[nodiscard]] math::Vec3 apply(math::Vec3 p) const noexcept;
    // The map's Jacobian at p (columns: d/dx, d/dy, d/dz).
    void jacobian(math::Vec3 p, math::Vec3& dx, math::Vec3& dy, math::Vec3& dz) const noexcept;
    // The rotation nearest the Jacobian at p (polar decomposition).
    [[nodiscard]] math::Quat rotation(math::Vec3 p) const noexcept;
    [[nodiscard]] std::size_t centres() const noexcept { return centre_.size(); }
    [[nodiscard]] float max_error() const noexcept { return max_error_; }

private:
    std::vector<math::Vec3> centre_, weight_;
    math::Vec3 a0_{}, ax_{}, ay_{}, az_{}; // affine: a0 + ax x + ay y + az z
    float max_error_{0.0f};
};

// Fits `groom` (authored on `source`) to `target`: guides, authored strands (ADR-2304) and rig
// joints are deformed, roots are snapped to the nearest point of the target surface (the same
// triangle and barycentric point when the topology matches), segment lengths are kept and the
// strand bindings are rebuilt. Errors name the problem (no triangles, too few landmarks...).
[[nodiscard]] Result<Groom> fit_groom(const Groom& groom, const Surface& source, const Surface& target,
                                      const FitOptions& options = {}, FitReport* report = nullptr);

} // namespace gamut::groom
