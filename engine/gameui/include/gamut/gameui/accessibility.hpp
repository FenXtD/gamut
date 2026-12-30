// SPDX-License-Identifier: Apache-2.0
// Game accessibility kit (ADR-0609): player-facing options that every game built on the
// in-game UI gets without extra work.
//
// - Text scale: every UiText and text field draws `text_scale` times larger (0.5..3); elements
//   with UiRect::grow_with_text grow with it (ADR-1584).
// - Subtitles: show_subtitle() queues a line (with an optional speaker and colour) that the UI
//   draws in a box at the bottom of the screen for its duration; size and background are options.
// - Colour vision: a filter applied to every game UI colour, either simulating protanopia,
//   deuteranopia, tritanopia or achromatopsia (so developers can check a HUD) or correcting for
//   them (daltonization: the lost contrast is moved to channels the player can see).
// - High contrast: panels become nearly opaque and text shadows solid.
// - Screen-reader names: `UiAccessible` gives an element a spoken name and description; when
//   keyboard focus moves, the focused element's name is queued as an announcement that hosts hand
//   to a text-to-speech or platform screen reader (take_announcements).
//
// Everything is headless (applied in build_draw_list and add_ui_systems), stored per scene and
// saved by the game where it likes (settings_to_json / settings_from_json).
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::gameui {

enum class ColorVision : std::uint8_t { None, Protanopia, Deuteranopia, Tritanopia, Achromatopsia };
enum class ColorFilterMode : std::uint8_t { Correct, Simulate };
[[nodiscard]] const char* to_string(ColorVision v) noexcept;
[[nodiscard]] bool parse_color_vision(std::string_view s, ColorVision& out) noexcept;

struct AccessibilitySettings {
    float text_scale{1.0f};             // 0.5..3, multiplies UiText and text field font sizes
    bool subtitles{true};               // show_subtitle lines are drawn
    float subtitle_size{30.0f};         // pixels at 720 lines, scaled with the screen height
    float subtitle_background{0.6f};    // box opacity 0..1
    bool subtitle_speaker{true};        // prefix "Name:" in the speaker's colour
    ColorVision color_vision{ColorVision::None};
    ColorFilterMode color_filter{ColorFilterMode::Correct};
    float color_strength{1.0f};         // 0..1 blend with the unfiltered colour
    bool high_contrast{false};
    bool announce_focus{true};          // queue the focused element's name on focus changes
};

[[nodiscard]] const AccessibilitySettings& accessibility(scene::Scene& scene);
// Clamps the values into range before storing.
void set_accessibility(scene::Scene& scene, const AccessibilitySettings& settings);
[[nodiscard]] json::Value settings_to_json(const AccessibilitySettings& s);
// Missing keys keep their defaults; values are clamped.
[[nodiscard]] AccessibilitySettings settings_from_json(const json::Value& v);

// The colour-vision filter for `mode` and `strength` as a 3x3 matrix on linear RGB (rows), and
// the filter applied to one sRGB colour (alpha kept).
[[nodiscard]] std::array<float, 9> color_vision_matrix(ColorVision v, float strength = 1.0f) noexcept;
[[nodiscard]] math::Color filter_color(math::Color srgb, ColorVision v, ColorFilterMode mode, float strength = 1.0f) noexcept;
// The scene's filter applied to `c` (unchanged when color_vision is None).
[[nodiscard]] math::Color filter_color(scene::Scene& scene, math::Color c);

// ---- subtitles ----
struct Subtitle {
    std::uint32_t id{0};
    std::string speaker;
    std::string text;
    math::Color speaker_color{1.0f, 0.85f, 0.35f, 1.0f};
    float remaining{0}; // seconds left
};
// Queues a line for `seconds` (<= 0: 1.5 s plus 60 ms per character, capped at 10 s). At most
// three lines show at once; the oldest is dropped. Returns its id.
std::uint32_t show_subtitle(scene::Scene& scene, std::string_view text, float seconds = 0.0f, std::string_view speaker = {},
                            math::Color speaker_color = {1.0f, 0.85f, 0.35f, 1.0f});
void clear_subtitles(scene::Scene& scene);
bool remove_subtitle(scene::Scene& scene, std::uint32_t id);
[[nodiscard]] const std::vector<Subtitle>& subtitles(scene::Scene& scene);

// ---- screen-reader names ----
struct UiAccessibleComponent {
    std::string name;        // spoken name ("Start game"); empty uses the element's UiText
    std::string description; // extra hint ("Begins a new game from the first level")
    bool hidden{false};      // decorative: never announced
    // Subtitles stay above this element while it is drawn in the lower part of the screen, so a
    // dialogue box or bottom HUD bar is never covered (ADR-1342).
    bool keep_clear{false};
};
// Spoken name of `e`: its UiAccessible name, else the first UiText on it or a descendant (the
// translation when localized), plus the widget's state (", on", ", 40 percent").
[[nodiscard]] std::string accessible_name(scene::Scene& scene, scene::Entity e);
// Queues `text` for the host's speech output.
void announce(scene::Scene& scene, std::string_view text);
// Announcements since the last call, oldest first.
[[nodiscard]] std::vector<std::string> take_announcements(scene::Scene& scene);

// Advances subtitles and announces focus changes. add_ui_systems installs it as
// "ui.accessibility" (Phase::PostUpdate); headless hosts call it themselves.
void update_accessibility(scene::Scene& scene, float dt);
// Applied by build_draw_list: text scale, high contrast, subtitles (above any drawn element whose
// UiAccessible has keep_clear), colour filter.
void apply_accessibility(scene::Scene& scene, std::vector<DrawItem>& items);

// Text metrics for subtitle boxes (ADR-1575). The renderer that draws the UI installs a measure
// that lays out a text DrawItem exactly as it will draw it (its font, size, markup, and the
// rect's width when `wrap` is set) and returns the widest line's width and the total height in
// pixels. Without one (headless runs, tests), boxes use a 0.52 em per character estimate.
// The measure is called from apply_accessibility only; clear it (pass {}) before what it
// captures goes away.
using TextMeasure = std::function<math::Vec2(const DrawItem& item)>;
void set_text_measure(scene::Scene& scene, TextMeasure measure);
[[nodiscard]] bool has_text_measure(scene::Scene& scene);
// Registers "UiAccessible" (inspector category "UI"); called by register_components.
void register_accessibility_components();

} // namespace gamut::gameui
