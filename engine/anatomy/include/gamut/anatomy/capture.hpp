// SPDX-License-Identifier: Apache-2.0
// MIMIC Capture (ADR-0623): recorded performances onto a generated body.
//
// Video and phone capture tools hand motion over in two plain formats: BVH for the body
// (RGB MoCap, Rokoko, Mixamo, CMU, Blender ...) and per-frame ARKit-52 coefficients for the face
// (Live Link Face CSV, RGB MoCap's `rgbmocap_face_v1` TXT, or any CSV with a time column and
// ARKit names). This module reads both, retargets the body onto the 60-joint starter layout that
// every anatomy::Body shares, and resamples the face onto the same timeline, giving a Clip that
// write_glb() exports as an ordinary glTF animation (joint rotations, root translation and the
// expression morph weights). It works for MIMIC and mannequin bodies alike.
//
// Retargeting is original Gamut code. Spine, neck and head copy the source's rotation away from
// its rest pose onto the body's own rest (so the body keeps its posture); limbs, hands, fingers
// and feet copy the source's bone directions, so a T-pose source drives the A-pose body correctly.
// The root moves by the source hip motion scaled by the ratio of leg lengths, then the clip is
// grounded so the lowest foot rests where the body's feet rest. The formats were checked against
// RGB MoCap's writers (MIT, github.com/toyxyz/toyxyz_RGBMocap); no code was copied.
#pragma once
#include "gamut/anatomy/anatomy.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::capture {

// ---- BVH ------------------------------------------------------------------------------------

enum class Channel : std::uint8_t { XPosition, YPosition, ZPosition, XRotation, YRotation, ZRotation };

struct BvhJoint {
    std::string name;   // as written ("mixamorig:LeftArm")
    int parent{-1};     // index into Bvh::joints; parents come first
    math::Vec3 offset;  // from the parent, file units
    std::vector<Channel> channels;
    std::uint32_t first_channel{0}; // column of channels[0] in a frame row
    math::Vec3 end_site;            // End Site offset (0 if absent)
    bool has_end_site{false};
};

struct Bvh {
    std::vector<BvhJoint> joints;
    std::uint32_t channel_count{0};
    std::uint32_t frames{0};
    double frame_time{0};       // seconds
    std::vector<float> values;  // frames * channel_count, degrees and file units
};

struct BvhResult {
    std::optional<Bvh> bvh;
    std::string error; // set when bvh is empty: what was wrong and on which token
};
[[nodiscard]] BvhResult parse_bvh(std::string_view text);

// Local rotation and translation of every joint at `frame` (rest offsets for joints without
// position channels). Rotations apply in the order the channels are listed, as in BVH.
void evaluate_bvh(const Bvh& bvh, std::uint32_t frame, std::vector<math::Quat>& rotation,
                  std::vector<math::Vec3>& translation);

// ---- FBX (ADR-1140) -------------------------------------------------------------------------

// FBX takes (Mixamo, Rokoko, Blender, Maya, MotionBuilder ...) read with ufbx into a Bvh, so the
// same retarget() and options apply. Every bone and its ancestors become joints with position
// and ZXY rotation channels; the file's static pose is the rest pose; units become metres and
// axes +Y up, +Z front.
struct FbxOptions {
    std::string take; // animation stack name; empty = the first take with a time range
    float fps{0};     // sample rate; 0 = the file's frame rate (30 if it has none)
};
[[nodiscard]] BvhResult parse_fbx(std::span<const std::uint8_t> bytes, const FbxOptions& options = {});

struct FbxTakes {
    std::vector<std::string> names;
    std::vector<float> seconds;
    std::string error;
};
[[nodiscard]] FbxTakes list_fbx_takes(std::span<const std::uint8_t> bytes);

// (a, b, c) degrees with q = Rz(a) * Rx(b) * Ry(c), the composition of BVH "Zrotation Xrotation
// Yrotation" channels in evaluate_bvh.
[[nodiscard]] math::Vec3 zxy_degrees(math::Quat q) noexcept;

// ---- Face tracks ----------------------------------------------------------------------------

struct FaceTrack {
    std::vector<float> times;   // seconds from the first row, ascending
    std::vector<float> weights; // times.size() * expression_names().size(); missing samples hold
    std::vector<bool> present;  // per expression_names() entry: the file had this column
    std::string format;         // "live_link_csv", "rgbmocap_face_v1", "csv", "gnm_capture"
    std::uint32_t matched{0};   // columns mapped to ARKit names
};

struct FaceResult {
    std::optional<FaceTrack> track;
    std::string error;
};
// Detects the format from the header: Live Link Face CSV, RGB MoCap face TXT, a plain CSV of
// ARKit columns, or a GNM capture track (gnm_capture.hpp, solved with its default options).
// Names match expression_names() case-insensitively
// (Live Link writes "EyeBlinkLeft"). Empty cells take the previous row's value (the first
// tracked value before any).
[[nodiscard]] FaceResult parse_face(std::string_view text);

// ---- Clips ----------------------------------------------------------------------------------

// A sampled animation on an anatomy::Body (anatomy.hpp: MotionClip).
using Clip = MotionClip;

struct RetargetOptions {
    float unit_scale{0};       // file units to metres; 0 = guess (cm when the legs are > 3 units long)
    float yaw_degrees{0};      // turn the source about +Y before retargeting (source facing other than +Z)
    bool ground{true};         // shift the clip so its lowest foot joint rests at the body's rest foot height
    bool in_place{false};      // remove the root's horizontal travel
    float fps{0};              // resample to this rate (0 = the file's)
};

struct RetargetReport {
    std::vector<std::string> mapped;   // "UpperArm.L <- LeftArm"
    std::vector<std::string> unmapped; // body joints that kept their rest rotation
    std::vector<std::string> unused;   // source joints no body joint took (their motion still reaches
                                       // children through world rotations, e.g. a middle spine)
    float unit_scale{0}, root_scale{0}; // used values
    std::string warning;               // non-fatal problems ("no hips joint: the root stays")
};

// Source joints are matched to body joints by name, in priority order per body joint: Mixamo
// ("mixamorig:LeftForeArm"), RGB MoCap ("LeftForeArm"), SMPL / SMPL-X ("left_elbow", "spine3"),
// Unreal ("lowerarm_l", "spine_05") and the starter names themselves ("LowerArm.L").
[[nodiscard]] Clip retarget(const Body& body, const Bvh& bvh, const RetargetOptions& options = {},
                            RetargetReport* report = nullptr);

// Adds (or, without joints, makes) the face channels: the track resampled onto clip.times with
// `offset_seconds` added to the clip's time. A clip with no times takes the track's timeline.
void add_face(Clip& clip, const FaceTrack& face, float offset_seconds = 0);

// The clip's pose at `frame` (world positions included), ready for skin().
// With a trajectory (ADR-1161) the root joint's rotation and translation include it.
[[nodiscard]] Pose pose_at(const Body& body, const Clip& clip, std::size_t frame);

// Weights of expression_names() at `frame` (zeros without face channels).
[[nodiscard]] std::vector<float> face_at(const Clip& clip, std::size_t frame);

// ---- Foot contacts (ADR-1142) ---------------------------------------------------------------

// Captured feet slide: the source actor's proportions differ from the body's, video estimators
// jitter, and retargeting is rotation-only. Contact cleanup finds the frames where a foot is
// planted and pins it there with two-bone leg IK, so the clip is clean wherever it plays
// (Sequencer, crowds, motion matching), not only under the runtime foot lock (ADR-0163).
//
// A foot is planted while its ankle (Foot.L / Foot.R) is within `height` of that foot's lowest
// point in the clip and moves slower than `speed` horizontally. It lifts once it passes
// `release` times either limit, so noise near a threshold does not flicker the contact.
struct ContactOptions {
    float height{0.04f};            // metres above the foot's lowest ankle height in the clip
    float speed{0.30f};             // metres per second, horizontal ankle speed
    float release{1.5f};            // hysteresis factor (>= 1) for lifting a planted foot
    std::uint32_t min_frames{3};    // shorter contacts are ignored
    float blend_seconds{0.10f};     // ease into and out of each pin
    bool adjust_hips{true};         // lower the hips where a pin is out of the leg's reach
    bool toes{true};                // also pin the balls of the feet (Toe.L/R) while they are planted
};

struct FootContact {
    int foot{0};                    // 0 = left (Foot.L), 1 = right (Foot.R)
    std::size_t first{0}, last{0};  // frames, inclusive
    math::Vec3 pin;                 // ankle position held during the contact (clip space, metres)
};

// Planted spans of both feet, ordered by foot then frame. Empty when the body has no legs.
[[nodiscard]] std::vector<FootContact> detect_foot_contacts(const Body& body, const Clip& clip,
                                                            const ContactOptions& options = {});
// The same for the balls of the feet (ADR-1164): the Toe.L/R joints, measured against their own
// lowest height in the clip; `pin` is the ball's position. A heel lifting off ends the ankle's
// contact while the ball's goes on. Empty when the body has no toe joints under its feet.
[[nodiscard]] std::vector<FootContact> detect_toe_contacts(const Body& body, const Clip& clip,
                                                           const ContactOptions& options = {});

struct ContactReport {
    std::size_t contacts{0};
    float slide_before{0};  // largest horizontal ankle travel inside one contact, metres
    float slide_after{0};
    float hips_drop{0};     // largest hips lowering applied, metres
    float reach_miss{0};    // largest distance left between a fully pinned ankle and its target
    std::size_t toe_contacts{0};
    float toe_slide_before{0}; // the same as slide_* for the balls of the feet
    float toe_slide_after{0};
};

// Detects contacts and pins them: each ankle eases onto its pin over `blend_seconds`, the hips
// drop where a pin needs a longer leg, and thigh and shin turn (keeping the knee in its bend
// plane) so the ankle reaches the target while the foot keeps its animated world rotation. With
// `toes`, a planted ball of the foot takes over the target: the ankle goes where the ball stays on
// its pin, so heel-off pivots about the ball (a flat foot is held either way). Only the hips
// height and the UpperLeg, LowerLeg and Foot rotations change. Returns what it did.
ContactReport fix_foot_contacts(const Body& body, Clip& clip, const ContactOptions& options = {});

// ---- Root motion (ADR-1161) ------------------------------------------------------------------

// Captured clips move the hips: a walk carries the travel, the side-to-side sway and the turns of
// the pelvis on one joint, so a `root_motion` state that takes its travel from the hips makes the
// whole character wobble. extract_root_motion() splits that motion in two: a trajectory on the
// floor (the hips projected to y = 0, smoothed) with a smoothed heading, and the hips relative to
// it. The world pose of every joint is unchanged; only where the motion lives moves.
struct RootMotionOptions {
    float smooth_seconds{0.30f}; // standard deviation of the Gaussian smoothing travel and heading
    bool heading{true};          // the trajectory turns with the hips (off: it only translates)
};

struct RootMotionReport {
    bool extracted{false};
    float distance{0};    // floor distance the trajectory covers, metres
    float travel{0};      // straight-line distance from its first to its last frame, metres
    float turn{0};        // heading change from first to last frame, radians (unwrapped)
    float sway{0};        // largest horizontal distance of the hips from the trajectory, metres
    std::string warning;  // why nothing was extracted, or a non-fatal problem
};

// Computes the trajectory and re-expresses the root joint relative to it. A clip that already
// has a trajectory is baked first, so running it again with other options replaces it. Needs
// joint rotations and a root joint; frames where the hips face straight up or down keep the
// previous heading.
RootMotionReport extract_root_motion(const Body& body, Clip& clip, const RootMotionOptions& options = {});

// Folds the trajectory back into the root joint and clears it (the inverse of
// extract_root_motion: world poses stay the same).
void bake_root_motion(const Body& body, Clip& clip);

// World placement of the root joint at `frame`: its rotation and position with the trajectory
// applied (the root joint's own values when the clip has none).
void root_world(const Body& body, const Clip& clip, std::size_t frame, math::Quat& rotation,
                math::Vec3& position);

} // namespace gamut::anatomy::capture
