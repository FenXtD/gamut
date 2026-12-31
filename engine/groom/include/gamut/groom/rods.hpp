// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom Cosserat rod simulation (ADR-1911): guides as elastic rods in physical units.
//
// Each guide is a discrete Cosserat rod (Kugelstadt and Schoemer 2016, "Position and Orientation
// Based Cosserat Rods"): points carry position and mass, segments carry a material frame (a unit
// quaternion) and rotational inertia. Stretch-shear constraints tie each frame's third axis to its
// segment; bend-twist constraints hold the relative rotation of neighbouring frames (the discrete
// Darboux vector) to its rest value, so curls, kinks and twist are part of the rod's rest state.
// Constraints are XPBD (Macklin et al. 2016) with every compliance from the fibre's material, as
// in Unreal's groom rods, so a 1 cm brow hair stands up, a 30 cm lock hangs, and a thick wisp is
// stiffer than a fine one, with no tuning:
//   stretch: 1 / (E A l)   shear: 1 / (G A l)   bend: 1 / (E I l)   twist: 1 / (G J l)
// with A = pi r^2, I = pi r^4 / 4 and J = 2 I for the rod's radius r at that segment. Each
// substep solves the whole strand's XPBD system directly (block tridiagonal, one 6-row block per
// segment; Deul, Kugelstadt and Bender 2018), because Gauss-Seidel does not converge for GPa hair.
// GuideSim (simulation.hpp) remains the default; RodSim is the physical solver for close-up and
// cinematic hair and the reference the faster solver is measured against.
#pragma once
#include "gamut/groom/simulation.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace gamut::groom {

struct RodSettings {
    math::Vec3 gravity{0, -9.81f, 0};
    math::Vec3 wind{0, 0, 0}; // m/s
    // Material. Human hair keratin: Young's modulus 2-5 GPa (Robbins, Chemical and Physical
    // Behavior of Human Hair, 5th ed.), shear modulus about 1 GPa, density 1.3 g/cm^3.
    float young_modulus{3.5e9f};  // Pa: stretch and bend
    float shear_modulus{1.3e9f};  // Pa: shear and twist
    float density{1300.0f};       // kg/m^3
    // Rod diameter. A guide stands for a wisp: its stiffness is the wisp's (Unreal's "strands
    // thickness" and thickness scale). 80 um is one terminal hair; a 224-guide scalp of 100 000
    // hairs is closer to 1.5-3 mm per guide (thickness_scale).
    float thickness{0.08e-3f};    // m at the root
    float tip_thickness{0.6f};    // tip diameter as a fraction of the root's
    float thickness_scale{1.0f};  // multiplies both (stiffness grows with its fourth power)
    // Air: velocity relaxes toward the wind with this rate (1/s), and loses this much (1/s) to
    // internal friction. Bend damping removes this fraction of the relative angular velocity per
    // 1/60 s (0..1).
    float drag{1.5f};
    float damping{0.5f};
    float bend_damping{0.05f};
    float collision_margin{0.002f}; // metres kept between rods and colliders
    float friction{0.3f};           // tangential velocity lost on contact (0..1)
    float max_speed{10.0f};         // m/s clamp so a hitch cannot explode the groom
    float teleport_distance{0.5f};  // a root jump larger than this resets to rest
    std::uint32_t substeps{2};      // per 1/60 s
    std::uint32_t iterations{1};    // direct (block-tridiagonal) Newton solves per substep
};

struct RodStats {
    std::uint32_t guides{0}, points{0};
    std::uint32_t substeps{0};      // in the last step
    float max_stretch{0};           // worst |length / rest - 1| after the last step
    float max_penetration{0};       // worst collider penetration after the last step (metres)
    float max_bend_error{0};        // worst |Darboux - rest Darboux| (radians, about) after the last step
    bool reset{false};
};

// Bending stiffness E I (N m^2) and the static tip sag of a horizontal clamped rod of `length`
// under its own weight (Euler-Bernoulli, small deflection: w L^4 / (8 E I)), for `settings`'
// root thickness, no taper. Used by tests and tools to state what the solver should reproduce.
[[nodiscard]] double rod_bending_stiffness(const RodSettings& settings) noexcept;
[[nodiscard]] double rod_cantilever_sag(const RodSettings& settings, double length) noexcept;

class RodSim {
public:
    // Captures the rest pose of `layer` (groom space) and places it at `at` / per-guide `roots`.
    void reset(const Layer& layer, const Attachment& at);
    void reset(const Layer& layer, std::span<const Attachment> roots);
    void snap(const Attachment& at);
    void snap(std::span<const Attachment> roots);

    // Advances by `dt` seconds. Colliders are in world space; `jobs` runs guides in parallel.
    void step(float dt, const Attachment& at, const RodSettings& settings, std::span<const Sphere> spheres = {},
              std::span<const Capsule> capsules = {}, jobs::JobSystem* jobs = nullptr);
    void step(float dt, std::span<const Attachment> roots, const RodSettings& settings, std::span<const Sphere> spheres = {},
              std::span<const Capsule> capsules = {}, jobs::JobSystem* jobs = nullptr);

    // World-space guide points, guide-major (feed to deform_strands like GuideSim::positions).
    [[nodiscard]] std::span<const math::Vec3> positions() const noexcept { return pos_; }
    // World-space material frame of every segment, guide-major, points_per_guide() - 1 per guide.
    // The frame's z axis is the segment; x and y twist with the rod.
    [[nodiscard]] std::span<const math::Quat> frames() const noexcept { return q_; }
    [[nodiscard]] std::uint32_t guide_count() const noexcept { return guides_; }
    [[nodiscard]] std::uint32_t points_per_guide() const noexcept { return per_; }
    [[nodiscard]] const RodStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool empty() const noexcept { return guides_ == 0; }
    // Total kinetic energy (J) after the last step, for settling tests.
    [[nodiscard]] double kinetic_energy() const noexcept;

private:
    void substep(float h, const RodSettings& s, float a0, float a1, std::span<const Sphere> spheres, std::span<const Capsule> capsules,
                 std::size_t g0, std::size_t g1);
    [[nodiscard]] const Attachment& from_of(std::size_t g) const noexcept { return from_[from_.size() == 1 ? 0 : g]; }
    [[nodiscard]] const Attachment& to_of(std::size_t g) const noexcept { return at_[at_.size() == 1 ? 0 : g]; }

    std::uint32_t guides_{0}, per_{0};
    std::vector<math::Vec3> rest_;     // groom space points
    std::vector<math::Quat> rest_q_;   // groom space segment frames
    std::vector<math::Quat> darboux_;  // rest Darboux per joint (segment i-1 to i; index i, 0 unused)
    std::vector<float> rest_len_;      // per segment
    std::vector<std::uint32_t> tie_;   // per guide: points 0..tie held
    std::vector<math::Vec3> pos_, prev_, vel_;
    std::vector<math::Quat> q_, qprev_;
    std::vector<math::Vec3> omega_;    // per segment angular velocity (world)
    std::vector<float> lambda_s_;      // XPBD multipliers: 3 per segment (stretch-shear)
    std::vector<float> lambda_b_;      // 3 per joint (bend-twist)
    std::vector<Attachment> at_, from_;
    float material_key_{-1.0f};        // settings the per-segment material below was built for
    std::vector<float> w_;             // per point inverse mass (unpinned)
    std::vector<float> wq_, wqa_;      // per segment inverse rotational inertia about d1/d2 and d3
    std::vector<float> alpha_stretch_, alpha_shear_; // per segment compliance
    std::vector<float> alpha_bend_, alpha_twist_;    // per joint compliance
    void build_material(const RodSettings& s);
    bool has_at_{false};
    RodStats stats_{};
};

} // namespace gamut::groom
