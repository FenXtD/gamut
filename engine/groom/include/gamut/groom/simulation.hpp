// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom guide simulation (ADR-0368): position-based guide dynamics with
// follow-the-leader length constraints, shape stiffness, gravity, wind, damping, sphere and
// capsule collisions and root attachment; head follow, grid hair friction and sag-free styling
// (ADR-0981). Render strands follow the guides (deform_strands).
#pragma once
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::groom {

struct DistanceField;
class RodSim;

struct Capsule {
    math::Vec3 a, b;
    float radius{0};
};

// Where the groom is attached this frame (usually the head bone in world space).
struct Attachment {
    math::Vec3 position;
    math::Quat rotation;
    float scale{1.0f};
};

// Substeps per second the per-substep amounts below are authored at (60 fps x 2 substeps). Other
// step lengths compound them so the motion does not depend on the frame rate (ADR-1000).
inline constexpr float kReferenceSubstepRate = 120.0f;

// Material and solver settings of the Cosserat rod solver (ADR-1911, rods.hpp).
struct RodSettings {
    math::Vec3 gravity{0, -9.81f, 0};
    math::Vec3 wind{0, 0, 0}; // m/s
    // Gusts and eddies as SimSettings' (ADR-1913): per-guide gusting 0..1, and eddies of RMS
    // `wind_eddy` x the wind speed up to `wind_eddy_scale` metres across (wind_at).
    float wind_turbulence{0.0f};
    float wind_eddy{0.0f};
    float wind_eddy_scale{0.35f};
    // Material. Human hair keratin: Young's modulus 2-5 GPa (Robbins, Chemical and Physical
    // Behavior of Human Hair, 5th ed.), shear modulus about 1 GPa, density 1.3 g/cm^3.
    float young_modulus{3.5e9f};  // Pa: stretch and bend
    float shear_modulus{1.3e9f};  // Pa: shear and twist
    float density{1300.0f};       // kg/m^3
    // Rod diameter. A guide stands for a wisp: its stiffness is the wisp's (Unreal's "strands
    // thickness" and thickness scale). 80 um is one terminal hair; a 224-guide scalp of 100 000
    // hairs is closer to 1.5-3 mm per guide (thickness_scale).
    float thickness{0.08e-3f};    // m at the root (GuideSim with solver Rods: 0 takes the layer's root width)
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

// Which solver GuideSim steps with (ADR-1911). Guides: DFTL and shape matching (default, fast).
// Rods: Cosserat rods in physical units (RodSim), with SimSettings::rods as the material; gravity,
// wind, drag, damping, collisions, friction and the speed limit come from SimSettings.
enum class Solver : std::uint8_t { Guides, Rods };

struct SimSettings {
    math::Vec3 gravity{0, -9.81f, 0};
    math::Vec3 wind{0, 0, 0};        // m/s
    float wind_turbulence{0.35f};    // 0..1 gusting
    // Eddies (ADR-1126): a divergence-free field of travelling vortices, RMS `wind_eddy` x the wind
    // speed, largest eddy `wind_eddy_scale` metres across, carried along with the wind (frozen
    // turbulence) and sampled at every point, so gusts ripple through the groom instead of
    // shaking each guide on its own. 0 = off.
    float wind_eddy{0.0f};
    float wind_eddy_scale{0.35f};
    float drag{2.0f};                // 1/s pull of the point velocity toward the wind
    float damping{2.5f};             // 1/s velocity loss
    float global_stiffness{0.02f};   // per reference substep pull toward the rest pose at the root (0..1)
    float global_tip{0.25f};         // global stiffness at the tip as a fraction of the root's
    float local_stiffness{0.3f};     // per reference substep pull of each segment toward its rest bend (0..1)
    float length_damping{0.9f};      // DFTL velocity correction (0 = plain FTL, 1 = full)
    float collision_margin{0.002f};  // metres kept between strands and colliders
    float friction{0.3f};            // tangential velocity lost on contact (0..1)
    float max_speed{10.0f};          // m/s clamp so a hitch cannot explode the groom
    float teleport_distance{0.5f};   // a root jump larger than this resets to rest
    // Velocity shock propagation (ADR-0981, after TressFX 5): each substep carries this fraction of
    // the root's rigid motion (rotation and translation) to the whole guide, so hair moves with the
    // head instead of trailing it as a rope. 0 = pure world-space inertia, 1 = glued to the head.
    float follow{0.25f};
    // Above these root speeds the follow ramps to 1 (reached at twice the threshold): a violent
    // turn or a dash keeps the groom on the head rather than lagging metres behind and stretching.
    float follow_angular{10.0f}; // rad/s
    float follow_linear{5.0f};   // m/s
    // Hair-hair friction on a voxel grid (ADR-0981, Petrovic 2005): each point's motion across its
    // strand is pulled toward the grid-averaged velocity, so neighbouring strands move together
    // instead of as independent ropes. Strong values move the groom as one mass.
    float hair_friction{0.05f};  // 0..1 per 1/60 s of simulated time
    float grid_cell{0.015f};     // metres (doubled until the grid spans at most 46 cells per axis)
    // Volume preservation (ADR-1129, after McAdams 2009): on the same grid, wherever the hair is
    // denser than it was at rest (by more than volume_tolerance), its points are pushed down the
    // density gradient, across their strands. Hair keeps its body when it is pressed against the
    // head, swung into itself or flattened by wind, instead of collapsing to a sheet.
    float volume{0.0f};          // 0..1 of the excess density removed per 1/60 s
    float volume_tolerance{0.05f}; // fraction above the rest density that is left alone
    // Guide self-collision (ADR-1497): every guide stands for a wisp of `self_radius` metres, and
    // segments of different guides closer than two radii are pushed apart, so hair blown, swung or
    // pressed into itself drapes over itself instead of passing through. Each pair is kept on the
    // side it was on at the last pass (a strand moving faster than a wisp's width per 1/60 s is
    // still caught), and never pushed further apart than in the styled pose, so the groom's own
    // shape stays an equilibrium. Runs once per 1/60 s of simulated time, after the substeps.
    float self_collision{0.0f}; // 0..1 of the overlap removed per pass (0 = off)
    float self_radius{0.003f};  // metres
    float self_friction{0.0f};  // 0..1 of the sliding velocity between touching wisps removed
    // Keep the self-collision candidate pairs between passes while the hair is calm (ADR-1499).
    // The contacts are the same either way (bit for bit); off searches the grid every pass.
    bool self_list{true};
    Solver solver{Solver::Guides};
    RodSettings rods{.thickness = 0.0f}; // thickness 0: each layer's root width
    std::uint32_t substeps{2};       // per 1/60 s, fixed length whatever the frame rate (ADR-1000)
    std::uint32_t iterations{2};
    bool kinematic{false};           // follow the rest pose exactly (cheap: lashes, brows, far LOD)
    // A kinematic step eases into the rest pose instead of snapping (ADR-0997): the offset from
    // it decays with this time constant in seconds while following the roots, so a groom that
    // switches to the Rest LOD settles rather than pops. 0 snaps.
    float rest_blend{0.15f};
};

struct SimStats {
    std::uint32_t guides{0}, points{0};
    // Self-collision (ADR-1497), from the last 1/60 s pass that ran: wisp pairs found touching,
    // and the deepest overlap left after it (metres below the target distance).
    std::uint32_t self_contacts{0};
    float self_overlap{0};
    // Grid searches for self-collision candidates since the sim was made (ADR-1499); the 1/60 s
    // passes between them reuse the cached list.
    std::uint32_t self_list_builds{0};
    float max_stretch{0};   // worst |length / rest - 1| after the last step
    float max_penetration{0}; // worst collider penetration after the last step (metres)
    bool reset{false};      // the last step teleported back to rest
};

// Wind velocity at world point `x` and time `t` (m/s): `settings.wind` plus its eddies (ADR-1126).
// The eddies are a sum of divergence-free Fourier modes with Kolmogorov amplitudes.
[[nodiscard]] math::Vec3 wind_at(const SimSettings& settings, math::Vec3 x, float t) noexcept;

// Owns GuideSim's optional rod solver state; copies deep-copy it.
struct RodHolder {
    std::unique_ptr<RodSim> p;
    RodHolder();
    ~RodHolder();
    RodHolder(const RodHolder&);
    RodHolder& operator=(const RodHolder&);
    RodHolder(RodHolder&&) noexcept;
    RodHolder& operator=(RodHolder&&) noexcept;
};

class GuideSim {
public:

    // Captures the rest pose of `layer` (in groom space) and places it at `at`.
    void reset(const Layer& layer, const Attachment& at);
    // Places every guide at its rest pose under `at`, with zero velocity.
    void snap(const Attachment& at);

    // Advances by `dt` seconds. Colliders are in world space. `jobs` (optional) runs guides in parallel.
    void step(float dt, const Attachment& at, const SimSettings& settings, std::span<const Sphere> spheres = {},
              std::span<const Capsule> capsules = {}, jobs::JobSystem* jobs = nullptr);

    // Per-guide attachments (ADR-0974): `roots` holds one Attachment per guide (bound_roots of a
    // skin binding), so each guide follows the skin under its root rather than one transform. A
    // single entry applies to every guide, as the overloads above.
    void reset(const Layer& layer, std::span<const Attachment> roots);
    void snap(std::span<const Attachment> roots);
    void step(float dt, std::span<const Attachment> roots, const SimSettings& settings, std::span<const Sphere> spheres = {},
              std::span<const Capsule> capsules = {}, jobs::JobSystem* jobs = nullptr);

    // Sag-free styling (ADR-0981, after Hsu et al. 2023): solves for the shape targets whose
    // equilibrium under `settings` (gravity in groom space, attachment at the identity) is the
    // authored rest pose, so a styled groom holds its shape under gravity yet still swings. Call
    // after reset; snap and reset keep the authored pose as the initial state. Returns the worst
    // remaining sag in groom-space metres.
    float settle_rest(const SimSettings& settings, std::uint32_t rounds = 6, jobs::JobSystem* jobs = nullptr);

    // Head distance field collider (ADR-0992): `field` (in its own space, kept alive by the caller)
    // is placed in the world by `to_world` for the next step; the step moves it from where the
    // previous step left it, as the roots. nullptr removes it. Call every frame the head moves.
    void set_field(const DistanceField* field, const Attachment& to_world = {}) noexcept {
        if (field != field_) field_has_from_ = false;
        field_ = field, field_to_ = to_world;
    }

    // Art-directed animation (ADR-1916, after Unreal 5.7's simulation/animation blend). `pose` is
    // the guides' animated shape this frame in groom space, guide-major with points_per_guide()
    // points per guide (pose_guides of a HairRig, keyframes or a baked cache). It replaces the rest
    // pose as the target the shape stiffness pulls toward, so the simulation adds secondary motion
    // on top of the animation, and the kinematic step and snap follow it. Each animated root is
    // moved onto its rest root (roots belong to the skin) and segments keep their rest lengths.
    // `weights` pins points to the animation: 0 simulates freely around it, 1 follows it exactly,
    // and values between are the fraction of the gap closed per 1/120 s (compounded for the
    // substep, so the result does not depend on the frame rate); velocities blend with positions,
    // so lowering a weight hands the motion over without a pop. Give one weight for all points,
    // one per guide or one per point; empty means 0. Substeps interpolate between this pose and
    // the previous call's. Call before each step; an empty pose turns the animation off.
    // Returns false (and changes nothing) when the sizes do not match the layer.
    bool set_animation(std::span<const math::Vec3> pose, std::span<const float> weights = {});
    void clear_animation() noexcept { anim_to_.clear(), anim_from_.clear(), anim_w_.clear(), anim_c_.clear(), anim_pin_ = false, anim_c_dirty_ = true; }
    [[nodiscard]] bool animated() const noexcept { return !anim_to_.empty(); }

    // World-space guide points at the time of the last step, guide-major (feed to deform_strands).
    [[nodiscard]] std::span<const math::Vec3> positions() const noexcept { return out_; }
    [[nodiscard]] std::uint32_t guide_count() const noexcept { return guides_; }
    [[nodiscard]] std::uint32_t points_per_guide() const noexcept { return per_; }
    [[nodiscard]] const SimStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool empty() const noexcept { return guides_ == 0; }
    // Substeps taken since reset (ADR-1000: 60 x substeps a second at any frame rate).
    [[nodiscard]] std::uint64_t substeps_run() const noexcept { return substeps_run_; }

private:
    void substep(float h, float alpha0, float alpha, float t, const SimSettings& s, std::span<const Sphere> spheres,
                 std::span<const Capsule> capsules, std::size_t g0, std::size_t g1);
    [[nodiscard]] const Attachment& from_of(std::size_t g) const noexcept { return from_[from_.size() == 1 ? 0 : g]; }
    [[nodiscard]] const Attachment& to_of(std::size_t g) const noexcept { return at_[at_.size() == 1 ? 0 : g]; }

    std::uint32_t guides_{0}, per_{0};
    std::vector<math::Vec3> rest_;   // groom space
    std::vector<math::Vec3> shape_;  // groom space shape targets (rest_ unless settle_rest ran)
    std::vector<float> rest_len_;    // per point (segment ending at the point), groom space
    std::vector<float> phase_;       // per guide wind phase
    std::vector<std::uint32_t> tie_; // per guide: points 0..tie held to the attachment (ADR-1116)
    std::uint32_t max_tie_{0};
    // Leader guides (ADR-1117): followers are held through the substeps (sim_tie_ = last point),
    // then every follower point past its tie is placed by its rest offset in its leader's frame.
    std::vector<std::uint32_t> sim_tie_;
    std::vector<std::uint32_t> leader_;
    std::vector<std::uint32_t> followers_; // guide indices that follow a leader
    struct Ride {
        std::uint32_t seg{0};
        float t{0};
        math::Vec3 off; // in the leader segment's frame (normal, binormal, tangent), groom units
    };
    std::vector<Ride> ride_;            // per point of a follower
    std::vector<math::Vec3> lead_n0_;   // per guide: rest normal of the first segment frame (groom space)
    std::vector<math::Vec3> frame_t_, frame_n_; // ride scratch, per segment of one leader
    void ride(std::vector<math::Vec3>& pts);
    std::vector<math::Vec3> pos_, prev_;
    std::vector<math::Vec3> fix_;    // per point length correction scratch (DFTL)
    std::vector<math::Vec3> out_;    // positions(): pos_ carried over the time the substeps trail the frame
    float behind_{0};                // seconds the last substep trails the last step (ADR-1000)
    std::uint64_t substeps_run_{0};
    void publish(float h, float length_damping);
    std::vector<Attachment> at_;   // current attachments (one, or one per guide)
    std::vector<Attachment> from_; // attachments at the start of the step being taken
    // Hair-hair friction on the voxel grid, once per step before the substeps.
    void interact(float dt, const SimSettings& s, jobs::JobSystem* jobs);
    std::vector<float> grid_;        // interact scratch, per node: weight, momentum xyz
    std::vector<std::uint32_t> cell_; // interact scratch, per point: base grid node
    std::vector<float> wts_;         // interact scratch, per point: 8 trilinear weights
    // Guide self-collision (ADR-1497), on the same 1/60 s cadence as interact.
    void collide_guides(const SimSettings& s, jobs::JobSystem* jobs);
    struct SegPair {
        std::uint32_t a, b; // segment end point indices (the segment is point-1 -> point)
        float target;       // separation it is pushed back to (metres)
        math::Vec3 n;       // the side b is kept on, from a
    };
    std::vector<math::Vec3> self_last_;     // positions after the last self-collision pass
    struct Seg {                            // per segment, packed for the pair tests (ADR-1499)
        math::Vec3 mid;                     // midpoint
        float half;                         // half its length
        math::Vec3 lo, hi;                  // its box
        float move;                         // motion since the last pass
        std::uint32_t g;                    // guide
        std::uint32_t pt;                   // end point index
        std::uint8_t mov;                   // can move
    };
    std::vector<Seg> seg_;
    std::vector<int> seg_cell_;             // per segment: its hash grid cell (x, y, z)
    std::vector<SegPair> pairs_;            // collide_guides scratch
    std::vector<std::vector<SegPair>> block_pairs_; // per search block
    // Self-collision candidate pairs, a Verlet list kept while no segment moved further than the
    // skin since it was built (ADR-1499).
    struct CandPair {
        std::uint32_t a, b; // segments, a < b
    };
    std::vector<CandPair> cand_;
    std::vector<std::vector<CandPair>> block_cand_; // per grid search block
    std::vector<math::Vec3> cand_ref_;              // positions when the list was built
    std::uint32_t cand_per_{0};
    std::vector<float> seg_margin_;  // per segment: cand_allow_ + cand_skin_
    std::vector<float> margin_sort_; // scratch
    std::vector<float> cand_skin_;   // per segment: how far its ends may stray from cand_ref_
    float cand_reach_{0};
    std::uint32_t cand_age_{0};     // passes the list has served
    std::uint32_t cand_hurry_{0};   // passes searched without a list in a row
    std::vector<float> cand_allow_; // per segment: the motion the list allows for
    std::uint32_t self_rebuilds_{0};
    std::vector<std::uint32_t> seg_key_, bucket_, seg_fill_;
    struct Slot { // a segment, with what the pair search reads, in hash bucket order
        int x, y, z;     // grid cell
        std::uint32_t q; // segment
        math::Vec3 mid;
        float half;
        std::uint32_t g;
        float allow, skin; // the Verlet list margins (ADR-1499)
        std::uint8_t wide; // searches its own wider neighbourhood
    };
    std::vector<Slot> slot_; // segments in hash bucket order // spatial hash scratch
    std::vector<math::Vec3> self_fix_;      // per point: accumulated correction
    std::vector<float> self_n_;             // per point: corrections accumulated
    std::vector<std::uint8_t> self_hit_;    // per point: pushed in this pass
    std::uint32_t self_contacts_{0};
    float self_overlap_{0};
    std::vector<float> rest_rho_;    // volume: rest-pose grid density per point (ADR-1129)
    float rest_rho_cell_{0};         // the cell size rest_rho_ was measured with
    std::vector<math::Vec3> push_;   // volume: low-passed push per point
    std::vector<math::Vec3> want_;   // volume scratch: this tick's push
    const DistanceField* field_{nullptr};
    // Per point: where (field space) and what the field was last sampled, so a point that cannot
    // have reached the margin since skips the sample. d starts at -inf (sample first).
    struct FieldCache {
        math::Vec3 at;
        float d{-1e30f};
    };
    std::vector<FieldCache> fcache_;
    const DistanceField* fcache_field_{nullptr};
    Attachment field_from_, field_to_;
    bool field_has_from_{false};
    float time_{0};
    bool has_at_{false};
    // Solver Rods (ADR-1911): the rod state, built on first use from the rest pose; `rods_live_` is
    // false after anything other than a rod step moved the guides (snap, kinematic ease), so the
    // next rod step restarts from them at rest.
    RodHolder rods_;
    bool rods_live_{false};
    bool rods_posed_{false}; // the rods' rest shape is the animation's (ADR-1917)
    float rod_clock_{0}; // simulated time since the rods' last hair-hair pass (ADR-1913)
    float rod_self_clock_{0}; // and since their last self-collision pass (ADR-1915)
    std::vector<math::Vec3> normal_; // per guide root normal, groom space
    float rod_width_{0}, rod_tip_{1};  // the layer's root width (m) and tip / root
    [[nodiscard]] RodSettings rod_settings(const SimSettings& s) const;
    void ensure_rods(const SimSettings& s);
    void step_rods(float dt, std::span<const Attachment> roots, const SimSettings& s, std::span<const Sphere> spheres,
                   std::span<const Capsule> capsules, jobs::JobSystem* jobs);
    SimStats stats_{};
    // Art-directed animation (ADR-1916): groom-space poses at the previous and this call, and the
    // per-point pin weights.
    std::vector<math::Vec3> anim_from_, anim_to_;
    std::vector<float> anim_w_;
    std::vector<float> anim_c_; // anim_w_ compounded for substeps of anim_c_h_ seconds
    float anim_c_h_{0};
    bool anim_c_dirty_{true};
    bool anim_pin_{false};
    [[nodiscard]] const math::Vec3& target_of(std::size_t i) const noexcept { return anim_to_.empty() ? rest_[i] : anim_to_[i]; }
};

} // namespace gamut::groom
