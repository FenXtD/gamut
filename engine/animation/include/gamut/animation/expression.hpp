// SPDX-License-Identifier: Apache-2.0
// Expression: emotions and reactions on a character's face, head and eyes (ADR-0364,
// docs/DIGITAL_HUMANS.md workstream 4).
//
// Put an `Expression` component on a character root (the Animator entity) and set `emotion` to a
// name ("happy", "sad", "angry", "surprised", "thinking", ...) or a mix ("happy 0.6, surprised
// 0.3"). Every frame, before Eyes and lip sync, it:
//
//   - eases the face toward the emotion's blend shapes (FACS-style action units on ARKit-named
//     shapes: brows, lids, cheeks, nose, mouth) over `blend_time`, with a little per-character
//     left/right `asymmetry` so faces are not mirror-perfect;
//   - biases the Eyes component: where the eyes rest (a sad character looks down, a thinking one
//     up and aside), lid droop, blink rate and how much the gaze wanders; and poses the head
//     (pitch, yaw, roll) through Eyes' head joint;
//   - keeps the face alive when `idle_motion` is on: breathing-linked brow and nostril motion and
//     a brief micro expression every few seconds;
//   - plays reactions over the emotion (`react`: nod, shake, brow_flash, think, hesitate, wince,
//     laugh, gasp, listen) with their own head motion.
//
// While the character speaks, lip sync owns the mouth; `speech_mouth` is the share of the
// emotion's mouth shape kept under speech (a smile through a sentence). All layers compose through
// the shared face channels (ADR-0363), so nothing compounds frame to frame. Distant characters
// (skeleton LOD) fade the layer out. Deterministic for a given `seed` and frame times.
#pragma once
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::animation {

class AnimationSystem;

struct ExpressionComponent {
    bool enabled{true};
    std::string emotion{"neutral"}; // a name or a mix: "happy 0.6, surprised 0.3"
    float intensity{1.0f};          // scales the whole emotion (0..2)
    float blend_time{0.35f};        // seconds to settle into a new emotion
    float asymmetry{0.1f};          // left/right difference, 0..1
    bool idle_motion{true};         // breathing and micro expressions
    float speech_mouth{0.5f};       // share of the emotion's mouth kept while speaking
    bool head{true};                // pose the head (needs Eyes and a head joint)
    bool gaze{true};                // bias the Eyes component
    float weight{1.0f};             // blend over the animated face
    std::uint32_t seed{0};          // 0 = derived from the entity
};

struct ExpressionStats {
    std::uint32_t characters{0}; // Expression components evaluated
    std::uint32_t weights{0};    // blend shape weights written
    std::uint32_t reactions{0};  // reactions playing
};

struct ExpressionStatus {
    bool active{false};
    std::string emotion;          // as set
    std::string dominant;         // strongest resolved emotion ("neutral" when none)
    float settle{0};              // 0..1 how far the face is into the current emotion
    std::string reaction;         // playing reaction ("" = none)
    std::uint32_t meshes{0};      // face meshes driven
};

// One resolved emotion of a mix.
struct EmotionWeight {
    std::string name; // canonical profile name
    float weight{1};
};

void register_expression_components();

// ---- models (pure, for tests and tools) ---------------------------------------------------------

// The emotions the layer knows (canonical names, synonyms excluded).
[[nodiscard]] const std::vector<std::string_view>& emotion_names();
// The canonical emotion for a name or synonym ("joy" -> "happy"); "" when unknown.
[[nodiscard]] std::string_view canonical_emotion(std::string_view name);
// Parses "happy", "happy 0.6, surprised 0.3", "angry+sad"; unknown names are dropped.
[[nodiscard]] std::vector<EmotionWeight> parse_emotion(std::string_view text);
// The reactions `react` accepts.
[[nodiscard]] const std::vector<std::string_view>& reaction_names();
// Weight of blend shape `shape` (an ARKit name such as "mouthSmile_L") in `emotion` at full
// intensity, before asymmetry; 0 when the emotion does not use it.
[[nodiscard]] float emotion_shape(std::string_view emotion, std::string_view shape);

// ---- performer (scene-free, ADR-2634) ----------------------------------------------------------

// The Expression layer's motion on its own: the emotion eased over blend_time, breathing and micro
// expressions, and reactions, stepped by the caller and read back as ARKit-named weights and a
// head pose. The Expression component runs exactly this per character; tools (the Studio's
// Creator preview) run it without a scene, so a preview moves as the game will.
struct ExpressionPerformerFrame {
    // Weights in the order of the names given to step() (0..1, asymmetry applied); names the layer
    // does not drive stay 0. Accepts ARKit names ("mouthSmileLeft") and _L/_R forms.
    std::vector<float> weights;
    float head_pitch{0}, head_yaw{0}, head_roll{0}; // degrees (+ up, + character's left, + left shoulder)
    float eye_pitch{0}, eye_yaw{0};                 // degrees added to the fixation
    float lid{0};                                   // extra upper-lid closure 0..1
    float blink_rate{1}, wander{1};                 // multipliers for the gaze layer
};

class ExpressionPerformer {
public:
    explicit ExpressionPerformer(std::uint32_t seed = 1);
    ~ExpressionPerformer();
    ExpressionPerformer(ExpressionPerformer&&) noexcept;
    ExpressionPerformer& operator=(ExpressionPerformer&&) noexcept;

    std::string emotion{"neutral"};
    float intensity{1.0f};
    float blend_time{0.35f};
    float asymmetry{0.1f};
    bool idle_motion{true};

    // Plays a reaction over the emotion (reaction_names()); false when the name is unknown.
    bool react(std::string_view reaction, float intensity = 1.0f, float duration = 0.0f);
    [[nodiscard]] std::string_view reaction() const noexcept; // "" when none plays
    // Advances by dt seconds and evaluates the face for `names` (e.g. anatomy::expression_names()).
    ExpressionPerformerFrame step(float dt, std::span<const std::string_view> names);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- runtime -----------------------------------------------------------------------------------

// Runs every Expression component (called by AnimationSystem::update with its face frame).
ExpressionStats apply_expressions(scene::Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame);

// Sets the emotion (name or mix) and, when >= 0, the intensity. False without an Expression.
bool set_emotion(scene::Scene& scene, scene::Entity e, std::string_view emotion, float intensity = -1.0f);
// Plays a reaction over the emotion; duration <= 0 uses the reaction's own. False when the name is
// unknown or there is no Expression.
bool react(scene::Scene& scene, scene::Entity e, std::string_view reaction, float intensity = 1.0f, float duration = 0.0f);
[[nodiscard]] ExpressionStatus expression_status(scene::Scene& scene, scene::Entity e);

} // namespace gamut::animation
