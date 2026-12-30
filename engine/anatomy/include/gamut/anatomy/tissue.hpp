// MIMIC soft tissue (ADR-0625): secondary motion of flesh on a skinned Gamut Anatomy body.
//
// Spring-decomposed skinning (after Akyuerek & Sahillioglu 2025): each tissue region places a
// few spring "handles" on the skin; every frame the handles chase their skinned positions as
// damped oscillators at a fixed internal rate, and their lag is spread over the region's vertices
// with smooth weights, scaled by how much soft tissue lies over the bone there. The cost depends
// on the handle count, not the mesh resolution, and the result is added after skinning, so it
// works with any animation, identity or LOD (LODs share vertices).
//
// Regions are data: which joints' skin they cover, a tissue-depth window, stiffness (frequency),
// damping, offset and compression limits and a handle count. Nothing here knows body-part names;
// the default profile is a text file like any other. Profiles are conservative and
// non-sexualised by default: every region uses the same modest response unless a profile
// author opts in to more.
#pragma once

#include "gamut/anatomy/anatomy.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::tissue {

enum class Quality : std::uint8_t { Off, Low, Medium, High };
[[nodiscard]] std::string_view quality_name(Quality q) noexcept;

struct Region {
    std::string name;                 // free text ("abdomen", "tail_base")
    std::vector<std::string> joints;  // skin weighted to these joints belongs to the region
    float min_weight{0.35f};          // summed weight of `joints` where the region starts (feathered to 1)
    float depth_min{0.02f};           // metres of tissue over the nearest bone where motion starts ...
    float depth_max{0.07f};           // ... and where it is full
    float frequency_hz{3.0f};         // spring stiffness as natural frequency, 0.5 .. 12
    float damping{0.35f};             // damping ratio, 0.05 .. 2 (1 = critical)
    float max_offset{0.015f};         // metres a handle may lag its skinned position
    float compression{0.35f};         // inward travel along the normal, as a fraction of max_offset
    float sag{0.0f};                  // metres the tissue hangs under gravity, 0 .. 0.05: posed so its
                                      // rest "down" turns away from gravity, it settles this far
                                      // toward the new down (the rest mesh already holds its sag)
    float mass{0.6f};                 // share of a bone speed change the tissue lags by, 0 .. 2
    // ADR-1751: piecewise stiffness (after a piecewise mass-spring-damper breast model, J. Biomech.
    // 2018, whose spring is about nine
    // times stiffer below its static equilibrium than above it): the natural frequency, in Hz, of
    // the part of the offset that hangs below the rest point along gravity. 0 = `frequency_hz`.
    float frequency_below{0.0f};
    std::uint32_t handles{6};         // springs at Medium quality (Low halves, High doubles)
    std::vector<std::string> collide; // Profile::colliders this region's tissue may not sink into
    // ADR-0742: authorable masks and enablement. `mask` names a Mask passed to the Simulator; its
    // per-vertex weight (0 .. 1) multiplies the region's coverage (a region whose mask is not
    // passed binds nothing). A region with `enabled` false is bound but starts faded out, so a
    // profile can ship opt-in regions that a character turns on with Simulator::set_region_enabled.
    std::string mask;
    bool enabled{true};
};

// A painted per-vertex weight on one body topology (vertex indices of the bound Body; MIMIC LODs
// share vertices, so one mask serves every LOD). Unlisted vertices weigh 0. Text form:
// "tissue_mask 1", "name <name>", then "v <index> <weight>" lines; '#' starts a comment.
struct Mask {
    std::string name;
    std::vector<std::uint32_t> vertices; // ascending, unique
    std::vector<float> weights;          // 0 .. 1, one per vertex
};
[[nodiscard]] std::string to_text(const Mask& mask);
struct MaskResult {
    std::optional<Mask> mask;
    std::string error;
};
[[nodiscard]] MaskResult parse_mask(std::string_view text);
// A mask from a rest-pose ball: weight 1 within `radius` of `centre`, easing to 0 over `feather`
// metres beyond it (skin vertices only; every vertex when the body has no "skin" part).
[[nodiscard]] Mask sphere_mask(const Body& body, std::string name, math::Vec3 centre, float radius, float feather);

// A body collider: the skin over the bone chain `from` -> `to` (joint names), as this frame's
// skinned surface (thinned samples with their normals), so it follows any pose, identity or
// animation without joint input. Tissue that moves may not end up deeper behind a collider's
// surface than its skinned position is (resting contact, such as thighs that touch, stays exactly
// as skinned). Needs normals in Simulator::step.
struct Collider {
    std::string name;
    std::string from, to;
    float radius_scale{1.0f}; // contact range x this, 0.5 .. 1.5 (the range is 2 cm)
};

struct Profile {
    std::string name{"custom"};
    Quality quality{Quality::Medium};
    float budget_ms{0.5f};          // per character and frame; see Simulator::over_budget
    std::uint32_t max_handles{128}; // hard cap across regions (memory and time)
    float teleport_distance{0.5f};  // a handle target jumping farther than this in one step resets
    math::Vec3 gravity{0, -1, 0};   // world down at 1 g (scale for low gravity; zero disables sag)
    // View policy (ADR-0743): the character's projected height in pixels (Simulator::set_view_pixels)
    // fades the response from full at view_full_px to nothing at view_off_px; below view_off_px it
    // stops simulating until the character is 15 % larger again. view_full_px 0 disables the policy.
    float view_off_px{0}, view_full_px{0};
    // Hard time budget (ADR-0743): after this many consecutive steps over budget_ms the simulator
    // fades out and stays off (Stats::budget_off) until set_quality() or reset_budget(). 0: report only.
    std::uint32_t budget_frames{0};
    std::vector<Region> regions;
    std::vector<Collider> colliders; // at most 32
};

// The conservative default for the starter layout (abdomen, gluteal, thighs, upper arms, chest,
// calves, cheeks), as text in `default_profile_text()`.
[[nodiscard]] Profile default_profile();
[[nodiscard]] std::string_view default_profile_text() noexcept;

// Text form: "tissue_profile 1", then "name", "quality", "budget_ms", "max_handles",
// "teleport_distance", "gravity", optional "view_pixels <off> <full>" and "budget_frames" lines and "region <name>" ... "end" blocks with one "key value..." per line
// (keys as in Region) and "collider <name>" ... "end" blocks ("bone <from> <to>", "radius_scale").
// A region's "collide a b" names colliders. '#' starts a comment.
[[nodiscard]] std::string to_text(const Profile& profile);
struct ProfileResult {
    std::optional<Profile> profile;
    std::string error; // "line 7: unknown key 'stifness'"
};
[[nodiscard]] ProfileResult parse_profile(std::string_view text);

// ---- A character's own tissue (ADR-1751) -------------------------------------------------------

// Per-character response controls. Breast and buttock size are measured from the body itself,
// so these are only about how the tissue behaves.
struct Physique {
    bool enabled{true};          // false: no secondary motion at all
    float amount{1.0f};          // 0 .. 2: every region's travel (1 = measured human response)
    float breast_firmness{0.0f}; // -1 soft .. +1 firm: frequency, damping, travel and sag
    float glute_firmness{0.0f};  // -1 soft .. +1 firm
    float body_firmness{0.0f};   // -1 soft .. +1 firm: belly, thighs, upper arms, calves
    float support{0.0f};         // 0 bare .. 1 a firm sports bra (garment support of the bust)
    [[nodiscard]] Physique clamped() const noexcept;
    [[nodiscard]] bool operator==(const Physique&) const noexcept = default;
};

// What character_tissue() measured and built.
struct CharacterTissue {
    Profile profile;           // the conservative regions plus breast_l/r and glute_l/r
    std::vector<Mask> masks;   // breast_l, breast_r, glute_l, glute_r, chest_wall, pelvis_rest
    float bust_projection{0};  // metres the nipples stand in front of the sternum
    float seat_projection{0};  // metres the buttocks stand behind the sacrum
    float bust{0}, seat{0};    // the 0 .. 1 size factors the regions were scaled by
    std::array<std::uint32_t, 2> nipple{~0u, ~0u}; // per side (0 = +x): breast apex vertices
    std::array<std::uint32_t, 2> buttock{~0u, ~0u}; // buttock apex vertices
};

// A tuned soft-tissue setup for `body` (any MIMIC identity, LOD or the mannequin): the default
// profile, with breast and buttock regions masked to each side's mound and scaled by its measured
// size (a flat chest gets a small, stiff pectoral response), the chest and pelvis regions masked
// off the mounds, and every region shaped by `physique`. Breasts follow published bare-breasted
// kinematics (see ADR-1751): soft above rest and stiff below it, lightly damped, colliding with
// the upper arms. Masks are rest-pose vertex sets, so rebuild after the body changes.
[[nodiscard]] CharacterTissue character_tissue(const Body& body, const Physique& physique = {});

// ---- Soft tissue baked onto joints (ADR-1752) ----------------------------------------------------

// One jiggle joint per breast and buttock region of a CharacterTissue ("Breast.L", "Breast.R",
// "Glute.L", "Glute.R"; .L is the body's left, +x), parented to Chest or Hips at the mound's
// weighted centre with its parent's orientation.
struct JiggleRig {
    std::vector<std::uint32_t> joints;  // the added joints
    std::vector<std::string> regions;   // the region (and mask) each one carries
    std::vector<std::vector<std::uint32_t>> vertices; // per joint: the vertices it took weight from
    std::vector<std::vector<float>> share;            // matching share of each vertex's skin weight
};
// Adds the jiggle joints to `body` and moves each region's share of skin weight onto its joint
// (the mask weight times the tissue's mobility, so the joint moves the mound as the simulator
// does). The body deforms as before while the joints stay at rest. `tissue` must have been made
// from this body (same vertices). Call before build_lods(). Empty when there is nothing to rig
// (no breast or buttock regions, Physique::enabled off, or the joints already exist).
JiggleRig rig_jiggle(Body& body, const CharacterTissue& tissue);

struct JiggleBake {
    std::uint32_t frames{0};
    float travel_mm{0};    // largest simulated offset of a rigged vertex
    float fit_rms_mm{0};   // RMS between the simulated offsets and what the joints reproduce
};
// Runs the soft-tissue simulation over `clip` on the rigged `body` and writes each jiggle joint's
// motion into it (its rotations and `translations`, which grow to the body's joint count): the
// per-frame rigid motion of the joint that best reproduces the simulated offsets of its region.
// Clips that end where they start (walk and run cycles) are simulated once to settle first, so
// the baked loop has no start-up transient. Joints the clip lacks keep their rest.
JiggleBake bake_jiggle(const Body& body, const CharacterTissue& tissue, const JiggleRig& rig, MotionClip& clip);

struct Stats {
    std::uint32_t handles{0};     // simulated springs
    std::uint32_t vertices{0};    // vertices that can move
    std::uint32_t substeps{0};    // internal steps in the last step()
    std::size_t memory_bytes{0};  // simulator state and bindings
    double last_ms{0};            // wall time of the last step()
    std::uint32_t over_budget{0}; // consecutive steps above Profile::budget_ms
    std::uint32_t colliders{0};   // colliders fitted to this body
    std::uint32_t contacts{0};    // vertices a collider pushed back in the last step()
    std::uint32_t regions{0};     // profile regions bound to this body (some skin covered)
    std::uint32_t missing_masks{0}; // regions skipped because their mask was not passed
    bool reset{false};            // the last step() reset (first step, reset() or a teleport)
    bool budget_off{false};       // switched off by Profile::budget_frames (ADR-0743)
};

// Projected height in pixels of an object `height` metres tall at `distance` metres, for a
// perspective camera with vertical field of view `vertical_fov` (radians) on `viewport_height` pixels.
[[nodiscard]] float projected_pixels(float height, float distance, float vertical_fov,
                                     float viewport_height) noexcept;

class Simulator {
  public:
    // Binds `profile` to `body` (any identity; joints are matched by name, unknown names are
    // ignored). About a millisecond for a MIMIC body; rebuild when the body changes.
    Simulator(const Body& body, const Profile& profile);
    // With the masks the profile's regions name (looked up by Mask::name; copied).
    Simulator(const Body& body, const Profile& profile, std::span<const Mask> masks);
    // A character's own setup (character_tissue).
    Simulator(const Body& body, const CharacterTissue& tissue);

    // Advances by `dt` seconds. `positions` (and `normals`, for the compression limit) are the
    // body's skinned vertices for this frame; tissue offsets are added to `positions` in place.
    // Internal steps run at a fixed rate with the skinned targets interpolated across the frame,
    // so the motion does not depend on the frame rate. The first step after construction or
    // reset() only records the targets.
    void step(float dt, std::span<math::Vec3> positions, std::span<const math::Vec3> normals = {});
    // Forget all motion (cuts, teleports, respawns); the next step starts at rest.
    void reset() noexcept;
    // Distance and significance throttling: 0 fades the tissue out over a quarter second and then
    // stops simulating; 1 is full. Values in between scale the response.
    void set_significance(float s) noexcept;
    // Sets the tier and rebinds (clears budget_off, even when the tier is unchanged).
    void set_quality(Quality q);
    // View policy (Profile::view_off_px / view_full_px): the character's projected height this frame.
    void set_view_pixels(float pixels) noexcept;
    [[nodiscard]] float view_significance() const noexcept { return view_sig_; }
    // Lets a character switched off by the hard time budget simulate again.
    void reset_budget() noexcept;
    // Per-character enablement: turns a region (Region::name) on or off at run time; it fades over
    // a quarter second like significance, and a region that has faded out is not simulated.
    // Returns false when the profile has no bound region of that name.
    bool set_region_enabled(std::string_view region, bool on) noexcept;
    [[nodiscard]] bool region_enabled(std::string_view region) const noexcept;

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] const Profile& profile() const noexcept { return profile_; }
    // Tissue amount (0 .. 1) per vertex, for masks in tools and tests.
    [[nodiscard]] std::vector<float> mobility() const;
    // The offset each vertex received in the last step (zero outside the regions).
    [[nodiscard]] const std::vector<math::Vec3>& offsets() const noexcept { return offset_; }

  private:
    struct Handle {
        std::uint32_t anchor; // vertex whose skinned position is the target
        std::uint32_t region;
        math::Vec3 x, v;                // offset from the target and its velocity (world space)
        std::uint32_t frame_a, frame_b; // two skin neighbours: with the anchor, its surface frame
        math::Vec3 rest_down;           // gravity in that frame at rest
    };
    struct RegionState {
        float omega, zeta, max_offset, compression, mass, sag;
        float omega_below; // ADR-1751: below the rest point along gravity (= omega when unset)
        std::uint32_t colliders; // bit mask over colliders_
        std::uint32_t profile_index; // into profile_.regions
        bool on;                     // enabled now
        float gain;                  // faded enablement, 0 .. 1
    };
    // A collider is the other limb's own skinned surface: skin vertices on its bone chain,
    // thinned to about one per 1.5 cm, hashed into a grid every step.
    struct ColliderState {
        std::vector<std::uint32_t> samples;
        float range{0.02f}; // contact search radius and grid cell
        math::Vec3 lo, hi;  // posed bounds this step (grown by the contact range)
    };
    struct Grid {
        std::vector<std::uint32_t> head, next, item; // chained buckets over all colliders' samples
    };
    void build();
    // Where gravity holds a handle's offset in this frame (zero at rest).
    [[nodiscard]] math::Vec3 sag_target(const Handle& h, std::span<const math::Vec3> positions) const noexcept;

    const Body* body_;
    Profile profile_;
    std::vector<Mask> masks_;
    Quality quality_;
    std::vector<RegionState> regions_;
    std::vector<Handle> handles_;
    std::vector<math::Vec3> prev_target_, prev_velocity_;
    // Per moving vertex: CSR over (handle, weight), and its region-limited compression.
    std::vector<std::uint32_t> vertex_, start_, handle_of_;
    std::vector<float> weight_of_, vertex_mobility_, vertex_compression_;
    std::vector<float> mobility_all_;
    std::vector<ColliderState> colliders_;
    std::vector<std::uint32_t> vertex_colliders_;     // per moving vertex: bit mask over colliders_
    std::vector<Grid> grids_;                         // per collider
    std::vector<std::uint32_t> adj_start_, adj_;      // skin neighbours of each moving vertex (local)
    std::vector<math::Vec3> smooth_;                  // contact smoothing scratch (local)
    std::vector<std::uint8_t> in_patch_;              // contact patch membership (local)
    std::vector<std::uint32_t> contact_list_, patch_; // pushed vertices and their patch (local)
    std::vector<math::Vec3> offset_;
    float accumulator_{0};
    float significance_{1}, fade_{1};
    float view_sig_{1};
    bool view_off_{false}, budget_off_{false};
    bool fresh_{true}; // no step yet: start at the view level instead of fading from full
    bool primed_{false}, have_velocity_{false};
    Stats stats_;
};

} // namespace gamut::anatomy::tissue
