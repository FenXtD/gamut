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

// RodSettings is declared in simulation.hpp (SimSettings::rods selects and configures this solver).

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

    // Head distance field collider (ADR-0992 semantics): `field` (its own space, kept alive by the
    // caller) is placed in the world by `to_world` for the next steps. nullptr removes it.
    void set_field(const DistanceField* field, const Attachment& to_world = {}) noexcept { field_ = field, field_at_ = to_world; }

    // Sag-free styling for rods: sets every joint's rest curvature and twist so that the groomed
    // pose (reset's layer, attachment at the identity) is the static equilibrium under `settings`'
    // gravity (groom space). Closed form: each joint's bending moment is the gravity torque of the
    // rod beyond it, and the rest Darboux vector moves by that moment over the joint's stiffness,
    // so a styled quiff or a side part holds its shape and still swings. Returns the largest change
    // in curvature (1/m). Call after reset; the material follows `settings`.
    float settle_rest(const RodSettings& settings);

    // World-space guide points, guide-major (feed to deform_strands like GuideSim::positions).
    // Art-directed animation (ADR-1917): makes `pose` (groom space, guide-major, the rest layout)
    // the rods' rest shape, so their bend and twist stiffness pull toward it and held points sit on
    // it; the offsets settle_rest found are kept. An empty pose restores the groomed rest shape.
    // Returns false if the size does not match.
    bool set_pose(std::span<const math::Vec3> pose);

    [[nodiscard]] std::span<const math::Vec3> positions() const noexcept { return pos_; }
    // World-space material frame of every segment, guide-major, points_per_guide() - 1 per guide.
    // The frame's z axis is the segment; x and y twist with the rod.
    [[nodiscard]] std::span<const math::Quat> frames() const noexcept { return q_; }
    // World-space point velocities after the last step (m/s), guide-major.
    [[nodiscard]] std::span<const math::Vec3> velocities() const noexcept { return vel_; }
    // Replaces the free points' positions and velocities (world space, guide-major, as
    // positions()) with ones changed outside the rod, such as GuideSim's hair-hair friction and
    // volume (ADR-1913) and self-collision. Held points are kept. The frames are kept too and
    // realigned by the next solve, or with `turn_frames` each free segment's frame turns by the
    // shortest arc onto its moved edge, so the stiff stretch-shear constraint does not pull the
    // points back (ADR-1915). Spans of another size are ignored.
    void set_state(std::span<const math::Vec3> positions, std::span<const math::Vec3> velocities,
                   bool turn_frames = false) noexcept;
    [[nodiscard]] std::uint32_t guide_count() const noexcept { return guides_; }
    [[nodiscard]] std::uint32_t points_per_guide() const noexcept { return per_; }
    [[nodiscard]] const RodStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool empty() const noexcept { return guides_ == 0; }
    // Total kinetic energy (J) after the last step, for settling tests.
    [[nodiscard]] double kinetic_energy() const noexcept;

private:
    void substep(float h, float now, const RodSettings& s, float a0, float a1, std::span<const Sphere> spheres, std::span<const Capsule> capsules,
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
    std::vector<math::Quat> groomed_darboux_; // darboux_ as reset measured it (settle_rest starts from it)
    std::vector<math::Vec3> normal_;          // per guide root normal (groom space)
    // set_pose (ADR-1917): the groomed rest shape while a pose replaces it, and the settle offsets.
    std::vector<math::Vec3> groomed_rest_;
    std::vector<math::Quat> groomed_rest_q_, settled_darboux_;
    bool posed_{false};
    void frames_of(std::span<const math::Vec3> pts, std::vector<math::Quat>& q, std::vector<math::Quat>& d) const;
    const DistanceField* field_{nullptr};
    Attachment field_at_{};
    bool has_at_{false};
    float time_{0};                    // simulated seconds (the wind's gusts and eddies)
    std::vector<float> phase_;         // per guide gust phase, as GuideSim's
    RodStats stats_{};
};

} // namespace gamut::groom
