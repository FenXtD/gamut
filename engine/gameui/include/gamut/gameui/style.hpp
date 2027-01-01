// SPDX-License-Identifier: Apache-2.0
// UI style sheets (ADR-2513): a `.vstyle` file themes a whole canvas the way CSS themes a page.
//
//   :root { --accent: #3b82f6; }
//   Button { background: #1e293b; }
//   Button:hover, Button:focused { background: var(--accent); }
//   .menu > Text.title { font-size: 48; bold: true; color: white; }
//   #Quit:pressed { background: rgba(200, 40, 40, 0.9); }
//
// A canvas names its sheet in `UiCanvas.style_sheet`; elements take classes from
// `UiStyle.classes` ("title big"). Selectors match component types (Panel, Button, Text, Image,
// Slider, Toggle, TextInput, ProgressBar, Layout, Scroll, or *), `.class`, `#EntityName` and
// the states :hover, :pressed, :focused, :disabled, :on (toggles) and :editing (text fields),
// joined by descendant (space) or child (>) combinators. Later and more specific rules win, as in
// CSS. Sheets restyle how elements draw (colours, corners, borders, fonts, text alignment);
// layout stays with the components. A property a rule sets replaces the component's value while
// the rule matches, so a button needs `:hover` rules of its own once a sheet sets its
// background. Colours are #rgb, #rgba, #rrggbb, #rrggbbaa, rgb(r, g, b), rgba(r, g, b, a) with
// 0-255 channels and 0-1 alpha, or white, black, red, green, blue, yellow, orange, gray, cyan,
// magenta, transparent. `--name: value` defines a variable for `var(--name)` in any rule.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameui/gameui.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::gameui {

// Classes a style sheet can select, separated by spaces.
struct UiStyleComponent {
    std::string classes;
};

// Class list edits (scripts: entity:add_class / remove_class / has_class). Names are one word;
// add and remove return false when nothing changed.
[[nodiscard]] bool has_style_class(std::string_view classes, std::string_view name);
bool add_style_class(std::string& classes, std::string_view name);
bool remove_style_class(std::string& classes, std::string_view name);

enum class StyleProperty : std::uint8_t {
    Background,       // panel colour, button colour, text field / progress bar background, toggle track
    Color,            // text colour
    BorderColor,      // panel border, text field border
    BorderWidth,      // panel border
    CornerRadius,     // panel, image, text field, progress bar
    FontSize,         // text, text field
    Font,             // text, text field (font asset path under assets/)
    Bold,             // text
    TextAlign,        // text: left | center | right
    VerticalAlign,    // text: top | middle | bottom
    Wrap,             // text
    ShadowColor,      // text
    Tint,             // image
    Fill,             // slider fill, progress bar fill, toggle when on
    Track,            // slider track
    Handle,           // slider handle, toggle knob
    PlaceholderColor, // text field
    SelectionColor,   // text field
    Count_,
};
inline constexpr std::size_t kStylePropertyCount = static_cast<std::size_t>(StyleProperty::Count_);
// The sheet spelling ("corner-radius") of a property, and back.
[[nodiscard]] std::string_view style_property_name(StyleProperty p) noexcept;
[[nodiscard]] std::optional<StyleProperty> parse_style_property(std::string_view name) noexcept;

struct StyleValue {
    math::Color color;
    float number{0};
    bool flag{false};
    std::string text; // fonts
};

enum StyleState : std::uint8_t {
    StyleHover = 1, StylePressed = 2, StyleFocused = 4, StyleDisabled = 8, StyleOn = 16, StyleEditing = 32,
};

// One compound selector, e.g. `Button.primary:hover`.
struct StyleCompound {
    std::string type; // empty or "*" = any element
    std::string id;   // entity name
    std::vector<std::string> classes;
    std::uint8_t states{0}; // StyleState bits that must all hold
};
struct StyleSelector {
    std::vector<StyleCompound> parts; // left to right; the last one is the element itself
    std::vector<char> combinators;    // between parts: ' ' (descendant) or '>' (child)
    std::uint32_t specificity{0};     // ids << 16 | (classes + states) << 8 | types
};
struct StyleDeclaration {
    StyleProperty property{};
    StyleValue value;
};
struct StyleRule {
    std::vector<StyleSelector> selectors;
    std::vector<StyleDeclaration> declarations;
};
struct StyleDiagnostic {
    int line{0};
    std::string message;
};
struct StyleSheet {
    std::vector<StyleRule> rules;
    std::vector<StyleDiagnostic> diagnostics; // bad rules and declarations are skipped, not fatal
};

// Parses `.vstyle` text. Never fails: unreadable parts are reported and skipped, like CSS.
[[nodiscard]] StyleSheet parse_style_sheet(std::string_view text);
// #rgb, #rgba, #rrggbb, #rrggbbaa, rgb(), rgba() and the colour names listed above.
[[nodiscard]] bool parse_style_color(std::string_view text, math::Color& out);

// The properties the matching rules set for an element in its current state.
struct ResolvedStyle {
    std::array<std::optional<StyleValue>, kStylePropertyCount> values;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] const StyleValue* get(StyleProperty p) const noexcept { return values[static_cast<std::size_t>(p)] ? &*values[static_cast<std::size_t>(p)] : nullptr; }
};
// Resolves `e` against `sheet` using its UiState (hover, press, focus) from the last update.
[[nodiscard]] ResolvedStyle resolve_style(scene::Scene& scene, const StyleSheet& sheet, scene::Entity e);
// True when `selector` matches `e` now.
[[nodiscard]] bool style_matches(scene::Scene& scene, const StyleSelector& selector, scene::Entity e);

// Writes a resolved style into a copy of an element's component (build_draw_list draws copies).
void apply_style(UiPanelComponent& c, const ResolvedStyle& s);
void apply_style(UiButtonComponent& c, const ResolvedStyle& s);
void apply_style(UiTextComponent& c, const ResolvedStyle& s);
void apply_style(UiImageComponent& c, const ResolvedStyle& s);
void apply_style(UiSliderComponent& c, const ResolvedStyle& s);
void apply_style(UiToggleComponent& c, const ResolvedStyle& s);
void apply_style(UiTextInputComponent& c, const ResolvedStyle& s);
void apply_style(UiProgressBarComponent& c, const ResolvedStyle& s);

// Finds the sheet a canvas names. The player, Studio and the CLI install a directory loader for
// the project's assets; without one, canvases draw with their components' own values.
using StyleSheetLoader = std::function<Result<std::shared_ptr<const StyleSheet>>(std::string_view path)>;
// Process-wide, like the component registry: every scene (edit, play, in-editor clients) shares it.
void set_style_sheet_loader(StyleSheetLoader loader);
// Reads `<assets_root>/<path>`, parses it once and parses it again when the file changes (checked
// at most four times a second), so edits restyle a running game.
[[nodiscard]] StyleSheetLoader style_sheet_directory_loader(std::filesystem::path assets_root);
// The sheet `canvas` uses (nullptr when it names none or it cannot be loaded).
[[nodiscard]] std::shared_ptr<const StyleSheet> canvas_style_sheet(scene::Scene& scene, scene::Entity canvas);
// Why the sheet at `path` did not load, or its first diagnostic; empty when it loaded cleanly.
[[nodiscard]] std::string style_sheet_error(std::string_view path);

// The starter sheet Studio writes for "Assets: New Style Sheet".
[[nodiscard]] std::string starter_style_sheet();

void register_style_components();

} // namespace gamut::gameui
