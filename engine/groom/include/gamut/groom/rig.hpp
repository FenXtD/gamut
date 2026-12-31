// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair rigs (ADR-1916): joint chains that deform guides for art-directed hair
// animation, after Unreal 5.7's joint-based groom deformation. A rig is built from the groom
// (`auto_rig`: chains through clusters of guides) or authored (`bind_rig` on any joint chains),
// posed by forward kinematics and skinned onto the guides with `pose_guides`. The posed guides go
// to `GuideSim::set_animation`, which blends simulation with them.
#pragma once
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace gamut::groom {

// kNoJoint, HairJoint, RigClip and LayerRig live in groom.hpp (a .vgroom layer stores its rig).

// A joint's posed transform, groom space.
struct JointPose {
    math::Vec3 position;
    math::Quat rotation;
};

// Up to four joints moving one guide point, weights summing to 1.
struct JointInfluence {
    std::uint32_t joint[4]{0, 0, 0, 0};
    float weight[4]{0, 0, 0, 0};
};

struct HairRig {
    std::vector<HairJoint> joints;
    // Root-to-leaf joint paths (every leaf's path to its root), found by bind_rig.
    std::vector<std::vector<std::uint32_t>> chains;
    std::uint32_t guides{0}, points_per_guide{0};
    std::vector<JointInfluence> influences; // per guide point, guide-major
};

struct RigSpec {
    std::uint32_t chains{12};          // auto_rig: chains (clusters of guides), at most the guide count
    std::uint32_t joints_per_chain{6}; // joints along each chain (at least 2)
    std::uint32_t chains_per_guide{2}; // chains blended per guide (1 or 2)
    // Chain blend sharpness: each of a guide's chains is weighted by 1 / distance^(2 x falloff),
    // distance being the mean gap between the guide and the chain at equal arc-length fractions.
    float falloff{1.0f};
    std::uint32_t iterations{6};       // auto_rig: k-means refinements of the clusters
};

// Builds `spec.chains` joint chains through the layer's guides: guides are clustered by their
// shape (farthest-point seeds, then k-means on the arc-length-matched polyline distance), each
// chain runs along its cluster's mean guide, and the rig is bound with bind_rig. Deterministic.
[[nodiscard]] Result<HairRig> auto_rig(const Layer& layer, const RigSpec& spec = {});

// Binds `rig.joints` (any chains or tree, parents first) to the layer's guides: each guide takes
// its `chains_per_guide` nearest root-to-leaf paths, and each point is shared by the two joints
// either side of its arc-length fraction along each path, so the guide bends smoothly with the
// chain. Fills rig.chains, rig.influences and the counts.
[[nodiscard]] Result<void> bind_rig(HairRig& rig, const Layer& layer, const RigSpec& spec = {});

// Poses every joint from rotations relative to its bind pose, each in its parent's posed frame
// (identity rotations give the bind pose). `local` may be shorter than the joint count; missing
// joints keep their bind rotation. `root` places the roots of the hierarchy (identity: as bound).
[[nodiscard]] std::vector<JointPose> forward_kinematics(const HairRig& rig, std::span<const math::Quat> local,
                                                        const JointPose& root = {});

// Samples `clip` at `time` seconds into `local` (one rotation per joint, relative to the bind
// pose, as forward_kinematics takes them): looping clips wrap, others hold their ends; between
// keys each joint is slerped. False when the clip has no keys or a key's size is not `joints`.
bool sample_rig_clip(const RigClip& clip, float time, std::size_t joints, std::vector<math::Quat>& local);

// The clip named `name` in `rig` (empty: the first), or null.
[[nodiscard]] const RigClip* find_rig_clip(const LayerRig& rig, std::string_view name) noexcept;

// ADR-1933: key editing for Studio and tools. Two keys closer than this are the same key.
inline constexpr float kRigKeyEpsilon = 1e-4f;

// Sets joint `joint` of the key at `time` (seconds, >= 0) in the clip `clip` to `local` (relative
// to the bind pose, normalised). A missing clip is created (looping, at least 1 s long) and a
// missing key is inserted with the pose the clip has at that time (the bind pose in an empty
// clip), so keying one joint leaves the others where they were. A key past the clip's end
// lengthens the clip. Fails for a missing joint, an empty clip name, a non-finite time or a
// rotation of zero length.
[[nodiscard]] Result<void> set_rig_key(LayerRig& rig, std::string_view clip, float time, std::uint32_t joint, math::Quat local);

// Removes the key at `time` from `clip`; false when there is none. The clip stays (empty).
bool remove_rig_key(LayerRig& rig, std::string_view clip, float time);

// The joints of auto_rig (chains through clusters of guides), ready to store in a .vgroom
// layer with no clips. Fails as auto_rig does.
[[nodiscard]] Result<LayerRig> make_layer_rig(const Layer& layer, const RigSpec& spec = {});

// Writes the guides deformed by the posed joints into `out` (groom space, guide-major, the
// layer's points per guide): linear blend skinning from the bind pose, each guide then moved so its
// root stays where it grows (roots follow the skin, not the rig). With `keep_lengths` the
// points are then walked from the root so every segment keeps its rest length (hair does not
// stretch, and skinning across a bent joint would shorten it). Returns false if the rig was not
// bound to this layout or `pose` is too short.
bool pose_guides(const HairRig& rig, const Layer& layer, std::span<const JointPose> pose, std::span<math::Vec3> out,
                 bool keep_lengths = true);

// Per-point pin weights for GuideSim::set_animation that run from `root` at the root to `tip` at
// the tip (by arc length), raised to `curve` (1 linear): animation holds near the scalp and the
// simulation swings the ends, or the reverse.
[[nodiscard]] std::vector<float> ramp_weights(const Layer& layer, float root, float tip, float curve = 1.0f);

} // namespace gamut::groom
