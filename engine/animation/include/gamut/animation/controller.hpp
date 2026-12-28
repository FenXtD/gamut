// SPDX-License-Identifier: Apache-2.0
// Animation controllers: `.vanim` state machines whose states play a clip or a 1D/2D blend
// space of clips, switched by transitions with parameter conditions and cross-fades
// (ADR-0068, docs/ANIMATION.md).
//
//     { "version": 1,
//       "parameters": [ { "name": "speed", "type": "float" },
//                       { "name": "grounded", "type": "bool", "default": true },
//                       { "name": "jump", "type": "trigger" } ],
//       "default_state": "Locomotion",
//       "states": [
//         { "name": "Locomotion", "blend1d": { "parameter": "speed",
//             "points": [ { "clip": "Idle", "at": 0 }, { "clip": "Walk", "at": 1.5 }, { "clip": "Run", "at": 4 } ] } },
//         { "name": "Jump", "clip": "Jump", "loop": false } ],
//       "transitions": [
//         { "from": "Locomotion", "to": "Jump", "duration": 0.1, "conditions": [ { "parameter": "jump" } ] },
//         { "from": "Jump", "to": "Locomotion", "duration": 0.2, "exit_time": 0.8,
//           "conditions": [ { "parameter": "grounded", "op": "true" } ] } ] }
//
// The asset only names clips; they resolve against the Animator's model when it plays, so one
// controller can drive every model that has clips of those names.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::animation {

inline constexpr std::string_view kControllerExtension = ".vanim";
inline constexpr std::uint32_t kControllerVersion = 1;

enum class ParamType : std::uint8_t {
    Float,
    Int,     // stored as a float, rounded when set
    Bool,    // 0 or 1
    Trigger, // set until a transition that tests it fires (or it is reset)
};
[[nodiscard]] std::string_view param_type_name(ParamType t) noexcept;

struct ControllerParam {
    std::string name;
    ParamType type{ParamType::Float};
    float default_value{0};
    friend bool operator==(const ControllerParam&, const ControllerParam&) = default;
};

enum class MotionType : std::uint8_t { Clip, Blend1D, Blend2D };

// A clip placed in a blend space: `at.x` is the 1D threshold; 2D spaces use x and y.
struct BlendPoint {
    std::string clip;
    math::Vec2 at{};
    float speed{1.0f}; // per-clip playback rate inside the space
    friend bool operator==(const BlendPoint& a, const BlendPoint& b) {
        return a.clip == b.clip && a.at.x == b.at.x && a.at.y == b.at.y && a.speed == b.speed;
    }
};

// Which clips of a state report their markers as animation events. Leading: the clip with the
// largest blend weight speaks for the whole blend, so a walk/run blend steps once per foot. All:
// every clip with weight reports, scaled by that weight; a name two clips share still fires
// once per update (the heavier one). None: the state is silent.
enum class MarkerEvents : std::uint8_t { Leading, All, None };
[[nodiscard]] std::string_view marker_events_name(MarkerEvents m) noexcept;

struct ControllerState {
    std::string name;
    MotionType motion{MotionType::Clip};
    std::string clip;                // MotionType::Clip
    std::string param_x, param_y;    // blend parameters (Blend1D uses param_x)
    std::vector<BlendPoint> points;  // Blend1D: sorted by at.x
    float speed{1.0f};               // playback rate of the state
    std::string speed_parameter;     // optional float parameter multiplied into the rate
    bool loop{true};
    // The file says "loop": true (ADR-0588). A looping state without it takes its clip's import
    // flag (Clip::loop), so a clip imported as play-once plays once unless the state insists.
    bool loop_explicit{false};
    // Root motion: the root node's horizontal (XZ) travel and yaw are taken out of the pose and
    // moved onto the Animator's entity instead (or reported to scripts), see docs/ANIMATION.md.
    bool root_motion{false};
    // Sync markers (ADR-1456): a looping blend space lines its clips up by the markers they share
    // (foot_l, foot_r...) instead of by normalized phase, so a walk whose left foot lands at 0.0
    // and a run whose left foot lands at 0.3 still plant together while blending. Playback moves
    // from one shared marker to the next at the blend's weighted segment length, and each clip
    // samples its own time between those markers. Clips without a matching marker sequence fall
    // back to phase sync (with a warning). Ignored by single-clip, one-shot and ping-pong states.
    bool sync_markers{false};
    // Saved as "events": "all" or "none"; omitted for the default.
    MarkerEvents events{MarkerEvents::Leading};
    // Where Studio's controller graph draws the state (ADR-0492); editor layout only, ignored at
    // run time. Saved as "graph": [x, y]; unset states are laid out automatically.
    std::optional<math::Vec2> graph;
    friend bool operator==(const ControllerState&, const ControllerState&) = default;
};

enum class ConditionOp : std::uint8_t {
    True,    // bool parameter set (default for bool parameters)
    False,   // bool parameter clear
    Trigger, // trigger set (default and only operator for triggers); consumed when the transition fires
    Greater,
    GreaterEqual,
    Less,
    LessEqual,
    Equal,
    NotEqual,
};
[[nodiscard]] std::string_view condition_op_name(ConditionOp op) noexcept;

struct Condition {
    std::string parameter;
    ConditionOp op{ConditionOp::True};
    float value{0};
    std::int32_t index{-1}; // parameter index (resolved by parse)
    friend bool operator==(const Condition&, const Condition&) = default;
};

struct ControllerTransition {
    std::int32_t from{-1}; // state index, -1 = any state ("*")
    std::int32_t to{0};
    float duration{0.2f};  // cross-fade seconds (0 = cut)
    // Normalized time of the source state (1 = one full cycle) before the transition may fire;
    // < 0 = no exit time. On looping states an exit time below 1 is checked every cycle, on the
    // frame that point of the cycle is crossed; otherwise it holds once reached (conditions may
    // become true later).
    float exit_time{-1.0f};
    float offset{0.0f};    // normalized start time in the destination state
    bool allow_self{false}; // any-state transitions only: may restart the state it is already in
    // Inertialization (ADR-0262): instead of sampling and blending both states for `duration`,
    // only the destination is sampled and the difference from the last output pose (and its
    // velocity) decays to zero with a critically damped spring. Base layer only.
    bool inertial{false};
    std::vector<Condition> conditions; // all must hold
    friend bool operator==(const ControllerTransition&, const ControllerTransition&) = default;
};

// A marker the controller adds to a clip by name (ADR-0321), on top of the clip's own markers:
//     "markers": [ { "clip": "Walk", "name": "foot_l", "at": 0.0 },
//                  { "clip": "Walk", "name": "foot_r", "time": 0.4 } ]
// `at` is normalized (0..1 of the clip), `time` in seconds (clamped to the clip); exactly one is set.
// Layers use the controller's markers.
struct ControllerMarker {
    std::string clip, name;
    float at{-1};   // normalized position, or < 0
    float time{-1}; // seconds, or < 0
    friend bool operator==(const ControllerMarker&, const ControllerMarker&) = default;
};

class Controller;

// How a layer combines with the layers below it (ADR-0074).
enum class LayerBlend : std::uint8_t {
    Override, // replaces the masked nodes the layer's clips animate, by the layer weight
    Additive, // adds the difference between the layer pose and its reference pose
};
enum class AdditiveReference : std::uint8_t {
    FirstFrame, // each state's pose at normalized time 0 (Unity's additive layers)
    Rest,       // the model's rest pose
};
[[nodiscard]] std::string_view layer_blend_name(LayerBlend b) noexcept;

// An extra state machine on top of the base one (the controller's own states). Layers share the
// controller's parameters and are applied in order after the base layer, before IK.
struct ControllerLayer {
    std::string name;
    float weight{1.0f};             // 0..1; scripts can change it at run time
    std::string weight_parameter;   // optional float parameter (clamped 0..1) multiplied in
    LayerBlend blend{LayerBlend::Override};
    AdditiveReference reference{AdditiveReference::FirstFrame};
    std::vector<std::string> mask;    // node names whose subtrees the layer affects (empty: all)
    std::vector<std::string> exclude; // node names whose subtrees it never affects
    // Weighted mask entries (ADR-0159): node name -> 0..1 influence of its subtree, e.g. Spine 0.3,
    // Chest 0.6, Neck 1 for an aim layer that turns the upper body gradually. The nearest listed
    // ancestor among mask (1), exclude (0) and mask_weights decides; a name may appear in only one
    // list. With an empty `mask`, the weighted names act as the mask.
    std::vector<std::pair<std::string, float>> mask_weights;
    // Sync (ADR-0160): the layer's looping states take the base layer's normalized time instead of
    // advancing on their own, so a limp or carry upper-body cycle stays in step with locomotion
    // whatever the speed. One-shot (non-looping) layer states still play on their own clock.
    bool sync{false};
    // States, transitions and default state. Its `parameters` mirror the controller's; it has no
    // layers or root motion. A state with no clip and no blend space is empty (no influence).
    std::shared_ptr<const Controller> machine;
};

// Twist driver (ADR-0182): after the layers, `joint` takes `weight` of the twist of `source` about
// the joint's bone axis (its rest offset from its parent). `source` is the joint's parent (the
// twist of that segment relative to its own rest; negative weights counter-rotate, as an upper-arm
// twist bone does against the shoulder roll) or a sibling (the twist the sibling's rotation adds
// in the shared parent's space, as a forearm twist bone shares the wrist's roll). Keeps volume in
// skin weighted across twist bones when clips roll the wrist or the upper arm.
struct ControllerTwist {
    std::string joint;
    std::string source;
    float weight{0.5f}; // -1..1
    friend bool operator==(const ControllerTwist&, const ControllerTwist&) = default;
};

class Controller {
  public:
    static constexpr std::size_t kMaxStates = 256;
    static constexpr std::size_t kMaxParameters = 256;
    static constexpr std::size_t kMaxTransitions = 4096;
    static constexpr std::size_t kMaxPointsPerState = 64;
    static constexpr std::size_t kMaxConditions = 32;
    static constexpr std::size_t kMaxLayers = 16;
    static constexpr std::size_t kMaxMaskNodes = 256;
    static constexpr std::size_t kMaxTwists = 64;
    static constexpr std::size_t kMaxMarkers = 4096;

    // Validates names, references and values. Errors name the offending element.
    [[nodiscard]] static Result<std::shared_ptr<const Controller>> parse(std::string_view text, std::string name = {});
    [[nodiscard]] static Result<std::shared_ptr<const Controller>> from_json(const json::Value& doc, std::string name = {});
    // Deterministic document; from_json(to_json()) round-trips.
    [[nodiscard]] json::Value to_json() const;

    [[nodiscard]] std::int32_t find_state(std::string_view name) const noexcept;
    // True when any base-layer transition uses inertial blending (ADR-0262).
    [[nodiscard]] bool has_inertial_transitions() const noexcept {
        for (const ControllerTransition& t : transitions)
            if (t.inertial) return true;
        return false;
    }
    [[nodiscard]] std::int32_t find_parameter(std::string_view name) const noexcept;
    [[nodiscard]] std::int32_t find_layer(std::string_view name) const noexcept;
    // Every distinct clip name the controller (and its layers) references, in first-use order.
    [[nodiscard]] std::vector<std::string> clip_names() const;

    std::string name; // asset path (diagnostics)
    std::vector<ControllerParam> parameters;
    std::vector<ControllerState> states;
    std::vector<ControllerTransition> transitions;
    std::int32_t default_state{0};
    // Studio graph position of the Any State node (ADR-0492; "any_state_graph": [x, y]).
    std::optional<math::Vec2> any_state_graph;
    // Node whose motion root-motion states extract; empty = the model's first root node.
    std::string root_node;
    std::vector<ControllerLayer> layers; // applied in order after the base layer
    std::vector<ControllerTwist> twists; // applied after the layers, before IK
    std::vector<ControllerMarker> markers; // clip markers added by name (ADR-0321); layers use these
};

// 1D blend weights: linear between the two thresholds around x, clamped at the ends.
// `thresholds` must be sorted ascending; `weights` receives one value per threshold (sum 1).
void blend_weights_1d(std::span<const float> thresholds, float x, std::span<float> weights) noexcept;
// 2D Cartesian gradient-band weights (Johansen 2009, sec. 6.3; Unity's "Freeform Cartesian"):
// exact (weight 1) at each point, smooth in between, sum 1. Coincident points split evenly.
void blend_weights_2d(std::span<const math::Vec2> points, math::Vec2 p, std::span<float> weights) noexcept;

} // namespace gamut::animation
