// SPDX-License-Identifier: Apache-2.0
// Inverse kinematics (ADR-0073): analytic two-bone, FABRIK chains and look-at/aim constraints
// that post-process the animated pose. Solvers work on world-space joint positions; the result
// is written back as local rotations of the bound entities, blended with the animated pose by
// `weight`. Bone lengths and translations are never changed, so skinning stays rigid.
//
// The `IKConstraint` component sits on the end of a chain (a hand, a foot, a head) and names
// how many ancestors the solver may rotate. Targets are entities or a world position, so
// scripts drive foot placement by raycasting and writing `target_position`.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/ecs/world.hpp"

#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace gamut::scene {
class Scene;
}

namespace gamut::animation {

// ---- pure solvers (world space, no scene) ---------------------------------------------------

// Shortest rotation taking direction `from` onto `to` (both non-zero). Opposite vectors turn
// half a revolution about an axis perpendicular to `from`.
[[nodiscard]] math::Quat rotation_between(math::Vec3 from, math::Vec3 to) noexcept;

struct TwoBoneResult {
    math::Vec3 mid, tip; // solved joint positions (root does not move)
    bool reached{true};  // false when the target was out of reach or too close (clamped)
};
// Analytic two-bone solve by the law of cosines. The bend plane contains root, target and
// `bend_hint` (the pole position, or the current middle joint to keep the animated knee/elbow
// direction). `max_extension` (0..1] keeps the chain from locking straight (1 = may straighten).
[[nodiscard]] TwoBoneResult solve_two_bone(math::Vec3 root, math::Vec3 mid, math::Vec3 tip, math::Vec3 target,
                                           math::Vec3 bend_hint, float max_extension = 1.0f) noexcept;

struct FabrikResult {
    std::uint32_t iterations{0};
    float error{0};     // distance from the solved end to the target
    bool reached{false}; // error <= tolerance
};
// FABRIK (Aristidou & Lasenby 2011) on `points` (root first, end last) in place. The root stays
// fixed and bone lengths are kept exactly. An out-of-reach target straightens the chain toward it.
// `max_bend` (radians, ADR-0161) limits every joint to a cone: each bone stays within that angle of
// the bone before it, and the first bone within that angle of its input direction. pi = no limit.
// With a limit the target may be missed; the result reports the remaining error.
FabrikResult solve_fabrik(std::span<math::Vec3> points, math::Vec3 target, std::uint32_t max_iterations = 10,
                          float tolerance = 1e-3f, float max_bend = 3.14159265f) noexcept;

// Options for the full FABRIK solve (ADR-0479).
struct FabrikOptions {
    std::uint32_t max_iterations{10};
    float tolerance{1e-3f};
    float max_bend{3.14159265f}; // radians; cone limit for every joint without its own entry
    // Per-joint cone limits in radians, one per bone (index 0 = the bone leaving the root, limited
    // against its input direction). Missing entries use `max_bend`; values >= pi are free.
    std::span<const float> joint_max_bend{};
    // Pole: before solving, the chain is turned about the root-to-target axis so that its bend
    // faces `pole` (a straight chain gets a slight bend toward it first), so FABRIK settles on
    // the pole's side. The solve itself keeps lengths and limits exactly as without a pole.
    bool has_pole{false};
    math::Vec3 pole{};
};
FabrikResult solve_fabrik(std::span<math::Vec3> points, math::Vec3 target, const FabrikOptions& options) noexcept;

// World rotations that carry a chain from `before` to `after` joint positions (same count):
// joint i turns by the shortest rotation taking its old bone direction (as already rotated by
// its ancestors) onto the new one. `rotations` holds world rotations and is updated in place;
// the last joint (the end) inherits its parent's turn.
void rotations_from_positions(std::span<const math::Vec3> before, std::span<const math::Vec3> after,
                              std::span<math::Quat> rotations) noexcept;

// Rotation about `pivot` that turns `aim` (a world direction) toward `target`, with the angle
// clamped to `max_angle` radians. Identity when the target coincides with the pivot.
[[nodiscard]] math::Quat aim_rotation(math::Vec3 pivot, math::Vec3 aim, math::Vec3 target, float max_angle) noexcept;

// ---- component -------------------------------------------------------------------------------

// ---- full-body IK (ADR-0975) -----------------------------------------------------------------

// A limb for `solve_body_offset`: the joint it hangs from (shoulder or hip), its target and its
// reach (bone lengths times max_extension). `weight` 0 ignores it.
struct BodyLimb {
    math::Vec3 root;
    math::Vec3 target;
    float reach{1.0f};
    float min_reach{0.0f};
    float weight{1.0f};
};
struct BodyOffsetOptions {
    float max_offset{0.35f};      // metres the body may move
    std::uint32_t iterations{8};  // alternate reaching and support passes
};
// How far to move the body (every limb root rigidly) so `reach` limbs get their targets in reach
// while each `support` limb (a planted foot) keeps its target within reach. Reaching limbs ask for
// the distance they fall short, averaged by weight; supports then pull the body back onto the
// sphere they can reach (supports win). Zero when everything is already in reach.
[[nodiscard]] math::Vec3 solve_body_offset(std::span<const BodyLimb> reach, std::span<const BodyLimb> support,
                                           const BodyOffsetOptions& options = {}) noexcept;

// Balance (ADR-2500): the horizontal move that brings a centre of mass `com` back over its support,
// the convex hull of the planted feet `support` seen along `up`, grown by `margin` metres (about
// half a foot's length; one foot is a disc, two a capsule). Zero when the mass is already over the
// support or there are no supports. The result is perpendicular to `up`.
[[nodiscard]] math::Vec3 balance_offset(math::Vec3 com, std::span<const math::Vec3> support, float margin = 0.08f,
                                        math::Vec3 up = {0, 1, 0}) noexcept;

// On the pelvis (hips) joint of a character with TwoBone IKConstraints on its hands and feet. Before
// the limbs solve, the pelvis moves (and the spine leans) so a hand target out of reach can be
// reached, the way Unity's Final IK body effector and Unreal's full-body IK let the hips help.
// Limbs whose top joint is a direct child of the pelvis are legs: with `pin_feet` their targets
// stay reachable, so the body crouches or leans instead of lifting a planted foot. Other limbs
// under the pelvis are arms; the spine bends from the pelvis's child that holds them.
struct FullBodyIkComponent {
    bool enabled{true};
    float weight{1.0f};          // 0 = no body motion
    float hips_weight{1.0f};     // share of an arm's shortfall the hips move to close
    float max_hips_offset{0.35f};// metres
    float spine_weight{0.6f};    // share of the remaining shortfall the spine lean closes
    float max_spine_angle{35.0f};// degrees, the whole spine
    bool pin_feet{true};
    // ADR-2500: hips, spine and balance are solved together over this many passes. Each pass
    // measures the shoulders where the last spine lean put them, so the hips and the spine share
    // the reach instead of the spine only getting what one hips move left. 1 = the single pass of
    // ADR-0975.
    std::uint32_t iterations{4};
    // Share (0..1) of the centre of mass's overhang past the planted feet that the hips move back:
    // reaching far forward pushes the hips back and the spine leans further, as a person balances.
    // The mass is estimated from the bone lengths under the pelvis, with reaching arms taken as
    // pointing at their targets. Needs leg IK targets (pin_feet on). 0 = off.
    float balance{0.0f};
    float balance_margin{0.08f}; // metres the mass may pass the feet's outline
    // Stepping (ADR-2508): feet stay planted where they are in the world and step, one at a
    // time along an arc, when their leg target moves more than `step_trigger` metres from where
    // the foot was planted (the character walked or turned), or when the centre of mass (with
    // reaching arms) still passes the planted feet by more than `step_trigger` after the hips and
    // spine moved (a far reach: a foot steps to catch it, at most `max_step` metres). Needs pin_feet and a frame time (the
    // animation system's update); with no frame time the feet follow their targets as before.
    bool stepping{false};
    float step_trigger{0.15f};  // metres
    float step_duration{0.3f};  // seconds a step takes
    float step_height{0.08f};   // metres the foot lifts at the middle of a step
    float max_step{0.5f};       // metres, the longest balance step
};

// One foot's step (ADR-2508): where it is at `t` in 0..1 of a step from `from` to `to`, lifted
// by `height` along `up` at the middle (a smoothstep along the ground and a parabola up).
[[nodiscard]] math::Vec3 step_arc(math::Vec3 from, math::Vec3 to, float t, float height, math::Vec3 up = {0, 1, 0}) noexcept;
// Which planted foot to step, and where, to bring `com` back over the feet (ADR-2508): each foot
// is tried moved across the overhang by up to `max_step` metres, and the one that leaves the
// least overhang wins. Returns the foot index, or -1 when no step leaves less overhang than
// standing still; `to` receives the foot's new position.
[[nodiscard]] int plan_balance_step(math::Vec3 com, std::span<const math::Vec3> feet, float margin, float max_step,
                                    math::Vec3& to, math::Vec3 up = {0, 1, 0}) noexcept;

enum class IkSolver : std::uint8_t { TwoBone, Chain, LookAt };

// On the end joint of a chain. TwoBone moves the parent and grandparent (thigh-shin-foot,
// upper arm-forearm-hand); Chain moves `chain_length` ancestors with FABRIK (tails, tentacles,
// spines); LookAt turns this joint and `chain_length` ancestors so `aim_axis` points at the
// target, sharing the turn evenly (head + neck + chest).
struct IkConstraintComponent {
    IkSolver solver{IkSolver::TwoBone};
    bool enabled{true};
    float weight{1.0f};            // 0 = animated pose, 1 = fully solved
    Uuid target;                   // entity to reach or look at; nil = target_position
    math::Vec3 target_position{};  // world-space target used when `target` is nil
    Uuid pole;                     // TwoBone/Chain: entity the knee/elbow (chain: the bend) points toward; nil = animated bend
    bool match_rotation{false};    // TwoBone/Chain: the end joint takes the target entity's world rotation
    std::uint32_t chain_length{2}; // joints above this one the solver may rotate (TwoBone always uses 2)
    std::uint32_t iterations{10};  // Chain: FABRIK iteration cap
    float tolerance{0.001f};       // Chain: stop when the end is this close (metres)
    float max_extension{0.999f};   // TwoBone: fraction of full reach (avoids a locked, popping knee)
    math::Vec3 aim_axis{0, 0, 1};  // LookAt: local axis of this joint that should point at the target
    float max_angle{90.0f};        // LookAt: largest turn away from the animated direction, degrees
    float max_bend{180.0f};        // Chain: largest bend at each joint, degrees (cone limit; 180 = free)
    // Chain: per-joint limits (ADR-0479) as (joint, degrees) keys, joint 0 = the top of the chain;
    // joints between keys interpolate linearly, before the first and after the last key hold.
    // Empty = `max_bend` everywhere. Example: {{0, 10}, {4, 60}} keeps a spine stiff at the base.
    std::vector<math::Vec2> joint_limits;
    // TwoBone with match_rotation (ADR-0975): the end joint's twist about its bone, relative to the
    // solved limb, is limited to `max_twist` degrees (180 = free), and `twist_share` of it is given
    // to the middle bone (forearm, shin) so the wrist does not candy-wrap. Chain with match_rotation
    // (ADR-1463): the same limit about the last bone; the bone above the end takes `twist_share`
    // and each higher bone a linearly smaller part, down to none at the top of the chain.
    float max_twist{180.0f};
    float twist_share{0.0f};
    // Per-joint caps on that shared twist, as (joint, degrees) keys counted from the top of the
    // chain like joint_limits and interpolated the same way. A joint above the end never takes
    // more than its cap, so a stiff upper arm or neck can sit beside a forearm that turns freely;
    // what a capped joint does not take stays with the end joint. Empty = no caps.
    std::vector<math::Vec2> twist_limits;
};

struct IkStats {
    std::uint32_t constraints{0}; // enabled constraints evaluated
    std::uint32_t solved{0};      // ...that changed the pose
    std::uint32_t unreachable{0}; // TwoBone/Chain targets out of reach (clamped)
    std::uint32_t invalid{0};     // missing target, chain longer than the hierarchy, zero-length bones
    std::uint32_t bodies{0};      // FullBodyIK pelvises that moved
    std::uint32_t steps{0};       // FullBodyIK steps started this update (ADR-2508)
};

// Registers IKConstraint (reflection: serialization, inspector, scripts). Idempotent; also
// called by animation::register_components().
void register_ik_components();

// Solves every enabled IKConstraint in the scene, parents' chains before children's, and writes
// local rotations. Call after the animated pose is written (AnimationSystem::update does).
// A chain whose joints nothing re-animates (procedural rigs) solves from the pose it had before
// IK first touched it, so weights below 1 do not drift toward the solution frame after frame.
// `dt` (seconds since the last update) drives FullBodyIK stepping; 0 leaves feet on their targets.
IkStats apply_ik(scene::Scene& scene, float dt = 0.0f);

// ---- humanoid IK rig (ADR-0487) ------------------------------------------------------------

// One-step IK rig for a humanoid under `root`, as Unity's Animation Rigging "Two Bone IK" setup
// or Unreal's Control Rig basic IK: every hand and foot gets a TwoBone IKConstraint whose target
// is a new entity at the joint (match_rotation on, so turning the target turns the hand) and whose
// pole is a new entity in front of the knee or behind the elbow; the head gets a LookAt (head +
// neck) at a target in front of the face. The targets live under a child of `root` named
// "IK Rig", so they move with the character and are animatable like any entity. Bones are found by
// name (hand/wrist, foot/ankle, head; fingers, toes and *End leaves excluded). Joints that already
// have an IKConstraint are left alone. Weight starts at `weight`.
struct IkRigOptions {
    bool hands{true}, feet{true}, head{true};
    bool poles{true};
    bool full_body{true}; // FullBodyIK on the joint the arms and legs share (the hips), ADR-0975
    float weight{1.0f};
};
struct IkRigReport {
    std::uint32_t constraints{0}; // IKConstraints added
    std::uint32_t targets{0};     // target and pole entities created
    std::uint32_t skipped{0};     // joints found that already had an IKConstraint
    bool full_body{false};        // a FullBodyIK was added to the hips
};
inline constexpr std::string_view kIkRigGroupName = "IK Rig";
IkRigReport make_humanoid_ik_rig(scene::Scene& scene, ecs::Entity root, const IkRigOptions& options = {});
// The "IK Rig" child of `root`, or null.
[[nodiscard]] ecs::Entity ik_rig_group(const scene::Scene& scene, ecs::Entity root);
// Removes the rig: every IKConstraint under `root` whose target or pole is inside the group,
// then the group, and any FullBodyIK under `root`. Constraints added by hand or by foot placement
// stay. Returns constraints removed.
std::size_t remove_ik_rig(scene::Scene& scene, ecs::Entity root);

// Debug lines for every enabled constraint: chain bones and a cross at the target.
void ik_lines(scene::Scene& scene, const std::function<void(math::Vec3, math::Vec3)>& emit);

} // namespace gamut::animation
