// SPDX-License-Identifier: Apache-2.0
// Body shape: a runtime character creator for humanoid rigs (ADR-0352).
//
// A `BodyShape` component on an Animator entity reshapes the character it animates: overall
// height, head, hand and foot size, neck, torso, arm and leg length, shoulder and hip width,
// chest and waist girth, and MakeHuman-style muscle and weight macros. It works on any rig whose
// joints use the Gamut humanoid names (Hips, Spine, Chest, Neck, Head, Shoulder/UpperArm/
// LowerArm/Hand.<L|R>, UpperLeg/LowerLeg/Foot/Toe.<L|R>, the twist joints and the fingers;
// docs/CHARACTERS.md#skeleton), so Mannequin M and imported Mixamo-style characters retargeted
// to that layout all take it, and every clip, layer, hand pose and IK target keeps working.
//
// Two things change per joint, both after the controller, layers and hand poses and before
// skeleton LOD and IK:
// - Lengths: each joint's local translation is stretched along its parent's bone (so a longer
//   upper arm moves the elbow out) and its sideways offset by the parent's width factor
//   (shoulders, hips); inside the head, hands and feet the offsets scale uniformly.
// - Girth: a skin-only scale per joint, in the joint's bind frame (along the bone = length,
//   across it = girth), that the renderer multiplies into the skinning palette
//   (`BodySkinComponent`). It is not inherited by child joints, so a thicker thigh does not
//   inflate the foot and attachments under sockets keep their size.
//
// Face shaping (ADR-0410) works the same way on the head's own joints: face width and length
// scale the Head joint's skin across and up the face (the eyes, jaw and sockets under Head move
// with it, so they stay in their sockets), jaw width and chin length scale the skin the Jaw joint
// carries (the lower face of the bare heads), and eye size scales the eyeballs.
//
// The pelvis height follows leg length and height, so feet stay on the ground. Cost: one pass
// over the skeleton per animator per frame (60 joints: well under a microsecond), nothing when
// the component is absent or every value is neutral.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/ecs/world.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace gamut::animation {

struct AnimationSet;
struct NodePose;

struct BodyShapeComponent {
    bool enabled{true};
    float height{1};    // overall scale (0.5 .. 1.5); 1 = the model as authored
    float head{1};      // head size, with eyes, jaw and everything under Head
    float neck{1};      // neck length
    float torso{1};     // spine and chest length
    float shoulders{1}; // shoulder width (collarbone length)
    float chest{1};     // chest girth
    float waist{1};     // waist girth
    float hips{1};      // hip width and girth
    float arms{1};      // upper and lower arm length
    float legs{1};      // thigh and shin length (the pelvis rises with it)
    float hands{1};     // hand and finger size
    float feet{1};      // foot and toe size
    float muscle{0.5f}; // 0 = slight ... 0.5 = average ... 1 = heavily muscled
    float weight{0.5f}; // 0 = lean ... 0.5 = average ... 1 = heavy
    // ---- face (ADR-0410), each 1 = as authored; clamped to 0.75 .. 1.25 (eyes 0.85 .. 1.15) ----
    float face_width{1};  // cheekbone-to-cheekbone width of the head
    float face_length{1}; // height of the head and face
    float jaw{1};         // jaw width
    float chin{1};        // chin length (forward and down)
    float eyes{1};        // eyeball size
};

// Named presets: "average", "athletic", "heroic", "slender", "heavy", "stocky", "child",
// "elder", "giant". False for unknown names (the component is left unchanged).
bool apply_body_preset(BodyShapeComponent& c, std::string_view name) noexcept;
[[nodiscard]] std::span<const char* const> body_preset_names() noexcept;

// True when every value is neutral (the component would change nothing).
[[nodiscard]] bool body_is_neutral(const BodyShapeComponent& c) noexcept;

// Skinning scale per joint written by the Animator for the renderer (runtime state, not
// serialized). Indexed by AnimationSet node; `joints[i]` is the entity bound to node i and
// `skin[i]` the scale applied in that joint's bind frame (identity for untouched nodes).
struct BodySkinComponent {
    std::vector<ecs::Entity> joints;
    std::vector<math::Mat4> skin;
    // Scale across each joint's bone (girth x group scale x height; 1 for untouched nodes), for
    // ragdoll bones that follow the shape (ADR-1601).
    std::vector<float> girth;
};

enum class BodyPart : std::uint8_t {
    None, Hips, Spine, Chest, Neck, Head, Shoulder, UpperArm, LowerArm, Hand, UpperLeg, LowerLeg, Foot,
};

// Body-part classification and bone axes of one rig, built once per AnimationSet.
enum class FacePart : std::uint8_t { None, Head, Jaw, Eye };

struct BodyRig {
    struct Joint {
        FacePart face{FacePart::None}; // Head, Jaw or Eye joint (face shaping, ADR-0410)
        // Model axes (left +X, up +Y, forward +Z) in the joint's bind frame.
        math::Vec3 side{1, 0, 0}, up{0, 1, 0}, fwd{0, 0, 1};
        BodyPart part{BodyPart::None}; // own segment (twist joints take their limb's part)
        BodyPart group{BodyPart::None}; // Head, Hand or Foot for joints at or under them
        bool body{false};      // Hips or a descendant: reshaped
        bool pelvis{false};    // the Hips joint itself
        bool has_axis{false};
        math::Vec3 axis{0, 1, 0}; // bone direction in the joint's local frame
    };
    std::vector<Joint> joints; // by node
    bool valid{false};         // a Hips joint was found
};

[[nodiscard]] BodyRig build_body_rig(const AnimationSet& set);

// Per-joint factors for one component: length along the bone, girth across it, the sideways
// scale of child offsets and the uniform group scale (head, hands, feet).
struct BodyFactors {
    float length{1}, girth{1}, width{1}, uniform{1};
};
[[nodiscard]] BodyFactors body_factors(const BodyShapeComponent& c, BodyPart part, BodyPart group) noexcept;

// Reshapes `pose` (local translations of body joints) and fills `skin` (one matrix per node).
// `animated`, when given, is set for every node written; `girth`, when given, gets one scale
// across the bone per node (ADR-1601). Returns the joints reshaped.
std::uint32_t apply_body_shape(const BodyRig& rig, const AnimationSet& set, const BodyShapeComponent& c,
                               std::span<NodePose> pose, std::vector<math::Mat4>& skin,
                               std::vector<std::uint8_t>* animated = nullptr, std::vector<float>* girth = nullptr);

// Registers BodyShape (reflection: serialization, inspector, scripts). Idempotent; also called
// by animation::register_components().
void register_body_shape_components();

} // namespace gamut::animation
