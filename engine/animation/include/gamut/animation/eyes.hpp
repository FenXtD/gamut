// SPDX-License-Identifier: Apache-2.0
// Eyes: natural blinking, saccadic gaze, eyelids that follow the eyes and head-eye
// coordination for characters (ADR-0362, docs/DIGITAL_HUMANS.md workstream 3).
//
// Put an `Eyes` component on a character root (the Animator entity). Every frame, after the
// Animator, IK and foot placement and before spring bones and lip sync, it:
//
//   - blinks on an irregular schedule: log-normal intervals around `blink_rate`, varied
//     durations, partial and double blinks, and a blink with most large gaze shifts;
//   - picks a fixation: the `target` entity (its "Head" joint when it has one), the nearest
//     entity tagged `attend_tag` in front of the character, or idle glances around the view;
//   - moves the gaze with saccades (main-sequence duration, minimum-jerk profile), smooth
//     pursuit for slow targets and small fixation micro-saccades. The gaze point is held in
//     world space, so the eyes stay on a target while the head and body move (vestibulo-ocular
//     reflex);
//   - aims Eye.L and Eye.R independently at the gaze point (they converge on near targets),
//     within `eye_yaw_limit` / `eye_pitch_limit`;
//   - looks away from the person it attends to now and then (social gaze aversion: more while
//     speaking, down and to the side, up and aside when thinking) and comes back (ADR-0408);
//   - turns the neck and head toward the fixation by `head_follow`, more slowly than the eyes,
//     so the eyes lead and the head catches up;
//   - writes eyeBlink_L/R (plus lid droop when looking down) and eyeWide_L/R (looking up) on
//     every descendant face mesh with those blend shapes;
//   - with `look_shapes` (ADR-1366), aims the eyes through the eyeLook* blend shapes instead of the
//     eye joints, for rigs whose look shapes turn the eyeball and carry the lids with it (MIMIC):
//     each eye's yaw and pitch become eyeLookUp/Down/In/Out weights over the shapes' angles.
//
// Joint rotations and blend shape weights are blended over what the Animator wrote this frame
// by `weight`. Eye forward is the character's +Z in the model's rest pose. Deterministic for a
// given `seed` and frame times.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace gamut::animation {

class AnimationSystem;

struct EyesComponent {
    bool enabled{true};
    float weight{1.0f};            // blend over the animated eyes, head and lids
    // ---- blinking ----
    bool blink{true};
    float blink_rate{17.0f};       // mean blinks per minute (people: 15-20 at rest)
    float blink_duration{0.24f};   // seconds for a full close and reopen (varies +-25%)
    float partial_blinks{0.15f};   // fraction of blinks that close only part way
    float double_blinks{0.08f};    // fraction followed at once by a second blink
    float gaze_blinks{0.5f};       // chance of a blink with a gaze shift over 20 degrees
    bool own_blinks{true};         // replace animated eyeBlink weights (false: keep the larger)
    // ---- gaze ----
    bool look{true};
    Uuid target;                   // entity to look at (nil = attend_tag, then idle glances)
    std::string attend_tag;        // look at the nearest entity with this tag ("" = none)
    float attention_range{6.0f};   // metres for attend_tag
    float wander{12.0f};           // degrees of idle glances around straight ahead (0 = still)
    bool micro_saccades{true};     // small fixation jumps
    float eye_yaw_limit{32.0f};    // degrees left/right
    float eye_pitch_limit{24.0f};  // degrees up/down
    float head_follow{0.45f};      // share of the gaze turn taken by the neck and head
    float head_speed{0.28f};       // seconds for the head to settle (eyes take ~0.05)
    float lids_follow{0.6f};       // eyelids follow vertical gaze (0 = off)
    // ADR-1366: drive gaze through eyeLook* shapes (ARKit eyeLookUpLeft ... or _L/_R names) when the
    // face has them, leaving the eye joints alone; the shapes' own lid follow replaces lids_follow.
    // The angles are the eyeball turn at weight 1 (MIMIC: 22 up, 25 down, 28 in and out).
    bool look_shapes{false};
    float look_up_degrees{22.0f};
    float look_down_degrees{25.0f};
    float look_side_degrees{28.0f};
    // ---- social gaze (ADR-0408) ----
    // Share of time the eyes look away from a target or attended entity while listening (people
    // hold mutual gaze about 70-75 % of the time when listening and about 40 % when speaking).
    // 0 = stare. Expression emotions scale it (shy and thinking look away more, angry less).
    float gaze_aversion{0.25f};
    float speaking_aversion{0.55f}; // the same share while this character's LipSync is speaking
    std::string eye_left{"Eye.L"};
    std::string eye_right{"Eye.R"};
    std::string head_bone{"Head"};
    std::string neck_bone{"Neck"};
    std::uint32_t seed{0};         // 0 = derived from the entity
};

struct EyesStats {
    std::uint32_t characters{0}; // Eyes components evaluated
    std::uint32_t blinks{0};     // blinks started this frame
    std::uint32_t saccades{0};   // saccades started this frame
    std::uint32_t weights{0};    // blend shape weights written
};

struct EyesStatus {
    bool active{false};
    float blink{0};              // current lid closure from blinking, 0..1
    bool saccade{false};         // a saccade is in flight
    math::Vec3 gaze;             // world point the eyes are on
    float yaw{0}, pitch{0};      // gaze angles of the left eye, degrees (+yaw = character's left)
    std::uint32_t blinks{0};     // blinks since the component started
    std::uint32_t saccades{0};
    bool averted{false};         // looking away from the target (social gaze, ADR-0408)
    std::uint32_t aversions{0};  // look-aways since the component started
};

void register_eyes_components();

// ---- models (pure, for tests and tools) ---------------------------------------------------------

// Lid closure 0..1 at `u` (0..1) through one blink: a fast close, a brief hold, a slower open.
[[nodiscard]] float blink_profile(float u) noexcept;
// Saccade duration in seconds for an amplitude in degrees (main sequence: 21 ms + 2.2 ms/deg).
[[nodiscard]] float saccade_duration(float amplitude_degrees) noexcept;
// Minimum-jerk position 0..1 at `u` 0..1.
[[nodiscard]] float minimum_jerk(float u) noexcept;

// The blink schedule on its own.
struct BlinkTimer {
    std::uint32_t rng{0x9E3779B9u};
    float wait{-1};       // seconds to the next blink (< 0: not scheduled yet)
    float phase{-1};      // seconds into the current blink (< 0: none)
    float duration{0.24f};
    float amount{1};
    bool again{false};    // a double blink follows
    bool chained{false};  // this blink is the second of a double
    std::uint32_t count{0};
};
// Advances the schedule; returns the lid closure. `force` starts a blink now (gaze shift, script);
// `rate_scale` multiplies blink_rate (emotion).
float step_blink(BlinkTimer& t, const EyesComponent& c, float dt, bool force = false, float rate_scale = 1.0f) noexcept;

// How an emotion steers the eyes this frame (Expression, ADR-0363).
struct EyeBias {
    float pitch{0}, yaw{0};  // degrees added to the fixation (+ up, + character's left)
    float lid{0};            // extra upper-lid closure 0..1 (tired, sad)
    float blink_rate{1};     // blink-rate multiplier
    float wander{1};         // idle-glance multiplier (0 = holds the gaze)
    float aversion{1};       // gaze-aversion multiplier (0 = stares, ADR-0408)
    // Head pose on top of the gaze follow, degrees: + pitch up, + yaw to the character's left,
    // + roll toward its left shoulder (nods, shakes, a curious tilt). Needs a head joint.
    float head_pitch{0}, head_yaw{0}, head_roll{0};
};

// ---- gaze performer (scene-free, ADR-2634) -----------------------------------------------------

// The Eyes layer's timing on its own, in the head's angle space rather than the world: the same
// blink schedule (step_blink), idle glances and fixation micro-saccades (same log-normal waits and
// ranges), main-sequence saccades with a minimum-jerk profile, blinks with large gaze shifts,
// smooth pursuit of slow targets and a head that follows the gaze more slowly than the eyes. It
// has no world, so no convergence, vestibulo-ocular reflex or social gaze aversion: tools (the
// Creator preview) use it to bring a character to life without a scene.
struct GazePerformerFrame {
    float yaw{0}, pitch{0};            // eye gaze relative to the head, degrees (+ character's left, + up)
    float head_yaw{0}, head_pitch{0};  // the head's share of the turn, degrees
    float blink{0};                    // lid closure from blinking, 0..1
    float lid{0}, wide{0};             // lids with vertical gaze (upper-lid droop looking down, widen up)
    // ARKit eyeLook weights for the gaze (eyeLookDownLeft, InLeft, OutLeft, UpLeft, then Right),
    // over the look_*_degrees turns, for rigs whose look shapes turn the eyeball (MIMIC).
    std::array<float, 8> look{};
    bool saccade{false};               // a saccade is in flight
};

class GazePerformer {
public:
    explicit GazePerformer(std::uint32_t seed = 1);
    EyesComponent settings;            // blink, wander, limits, head_follow, head_speed, lids_follow
    // Fixates a direction (degrees relative to the body's forward) until clear_target(); idle
    // glances pause while a target is held.
    void look_at(float yaw_degrees, float pitch_degrees) noexcept;
    void clear_target() noexcept;
    [[nodiscard]] bool has_target() const noexcept { return has_target_; }
    void blink_now() noexcept { force_blink_ = true; }
    // Advances by dt; `bias` is the Expression layer's steer (ExpressionPerformerFrame maps onto it).
    GazePerformerFrame step(float dt, const EyeBias& bias = {});
    [[nodiscard]] std::uint32_t blinks() const noexcept { return blink_.count; }
    [[nodiscard]] std::uint32_t saccades() const noexcept { return saccades_; }

private:
    std::uint32_t rng_{1};
    BlinkTimer blink_;
    bool force_blink_{false}, force_saccade_{false}, has_target_{false}, started_{false};
    float target_yaw_{0}, target_pitch_{0};
    float glance_wait_{0}, micro_wait_{0};
    float glance_yaw_{0}, glance_pitch_{0}, micro_yaw_{0}, micro_pitch_{0};
    float yaw_{0}, pitch_{0};          // current gaze (degrees, body frame)
    bool in_saccade_{false};
    float sac_time_{0}, sac_duration_{0}, sac_from_yaw_{0}, sac_from_pitch_{0}, sac_to_yaw_{0}, sac_to_pitch_{0};
    float head_yaw_{0}, head_pitch_{0};
    std::uint32_t saccades_{0};
};

// ---- runtime -----------------------------------------------------------------------------------

// Runs every Eyes component (called by AnimationSystem::update with its face frame).
EyesStats apply_eyes(scene::Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame);
// Sets the bias for face frame `frame` (later frames without a call have none).
void set_eye_bias(scene::Scene& scene, scene::Entity e, const EyeBias& bias, std::uint32_t frame);
// Looks at an entity (nil = back to attend_tag / idle glances). False without an Eyes component.
bool look_at(scene::Scene& scene, scene::Entity e, Uuid target);
// Blinks now.
bool blink_now(scene::Scene& scene, scene::Entity e);
[[nodiscard]] EyesStatus eyes_status(scene::Scene& scene, scene::Entity e);

} // namespace gamut::animation
