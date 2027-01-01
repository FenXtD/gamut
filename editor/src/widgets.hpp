// SPDX-License-Identifier: Apache-2.0
// Gamut Studio widget kit: vector icons drawn with ImDrawList (crisp at any scale, no icon
// font or texture), plus a few composite widgets that every panel shares so the Studio looks
// and behaves the same everywhere. Colours come from gamut/ui/style.hpp only.
#pragma once

#include "gamut/assets/cooked.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <span>
#include <string>
#include <string_view>

namespace gamut::editor::kit {

enum class Icon {
    Play,
    Pause,
    Stop,
    Record,
    Step,
    Save,
    Undo,
    Redo,
    Search,
    Plus,
    Close,
    Check,
    Gear,
    Help,
    Export,
    Move,
    Rotate,
    Scale,
    Globe,
    Cube,
    Magnet,
    Focus,
    Folder,
    FolderOpen,
    File,
    Scene,
    Entity,
    Camera,
    Light,
    Mesh,
    Sprite,
    Texture,
    Model,
    Material,
    Shader,
    Script,
    Graph,
    Audio,
    Prefab,
    Animation,
    Terrain,
    Tileset,
    Sequence,
    Tree,
    Font,
    Particles,
    Physics,
    Ui,
    Info,
    Warning,
    Error,
    Eye,
    EyeOff,
    Lock,
    Network,
    Layout,
    Problems,
    Rocket,
    // Weather (Environment looks, ADR-0457).
    Moon,
    Cloud,
    Fog,
    Rain,
    Snow,
    Unlock, // open shackle (Hierarchy lock toggle)
};

/// Draws `icon` into the square [min, min + size) with colour `col`.
void draw_icon(ImDrawList* dl, Icon icon, ImVec2 min, float size, ImU32 col);

/// An icon sized to the current text line at the cursor (then advances like Text).
void icon(Icon icon, ImVec4 col = ui::tokens::kTextMuted);

/// A square, frame-height icon button. `selected` draws the accent highlight; disabled buttons
/// still show their tooltip so users learn why. Returns true when clicked.
bool icon_button(const char* id, Icon icon, const char* tooltip, bool selected = false, bool enabled = true,
                 ImVec4 tint = ui::tokens::kText);

/// A button with a leading icon and a text label. `primary` uses the accent fill.
bool icon_text_button(const char* label, Icon icon, bool primary = false, bool enabled = true, ImVec2 size = {0, 0});

/// Named screen rectangles of the controls a demo timeline presses (ADR-0400), so a recording
/// can show a pointer moving to them. mark_anchor() stores the last item's rectangle (or the one
/// given); find_anchor() returns the latest one under that name.
void mark_anchor(const char* name);
void mark_anchor(const char* name, ImVec2 min, ImVec2 max);
[[nodiscard]] bool find_anchor(std::string_view name, ImVec2& min, ImVec2& max);

/// printf format for an `n`-component drag field at the next item width: `decimals` places when
/// every value fits its box, fewer when the column is narrow, so "1.000" never shows as "1.0".
/// Dragging and Ctrl+click typing keep full precision; only the display rounds.
const char* fit_float_format(const float* v, int n, int decimals = 3);

/// Colour field that shows R G B (A) numbers when the column has room for them and only a
/// swatch when it does not (click it for the picker, hover for the values).
bool color_edit(const char* label, float* rgba, bool alpha);

/// printf format with as few decimals (1 to 3) as `v` needs at 3-decimal precision: 6 -> "6.0",
/// 7.5 -> "7.5", 0.125 -> "0.125". Unreal's Details panel trims numbers the same way.
[[nodiscard]] const char* value_float_format(float v) noexcept;

/// A 2-4 component vector field whose boxes carry an X/Y/Z/W colour stripe, like the Details
/// panel in Unreal or the Inspector in Godot. Same arguments and edit/undo semantics as
/// ImGui::DragFloatN (the boxes form one item group); negative zero is shown as 0. Without a
/// format the number of decimals is fitted to the box width (fit_float_format(v, n, 3)).
bool axis_drag(const char* label, float* v, int n, float speed, float min = 0.0f, float max = 0.0f,
               const char* format = nullptr);

/// Bold section heading (Inter Bold at `scale` x the base size) with optional muted subtitle.
void heading(std::string_view text, float scale = ui::tokens::kTypeHeading);
void subtitle(std::string_view text);

/// Small rounded label with a tone colour, e.g. "Playing", "3 errors".
void pill(std::string_view text, ui::Tone tone);

/// Centered empty-state block for panels with nothing to show: icon, title, body, and an
/// optional action button. Returns true when the action was clicked.
bool empty_state(Icon icon, std::string_view title, std::string_view body, const char* action = nullptr);

/// One row of a start list: something that already exists in the scene or project and that a
/// panel can open straight away (an animated character, a visual script, a sequence).
struct StartItem {
    Icon icon{Icon::Entity};
    std::string label;
    std::string hint; // muted text on the right, e.g. the asset folder or the component
};

/// Shown under an empty state instead of a dead end (Studio 3): a muted heading and up to
/// `max_rows` clickable rows, centered like the empty state. Returns the clicked index or -1.
/// When there are more items than rows, the last line says how many are left out.
int start_list(std::string_view heading, std::span<const StartItem> items, int max_rows = 8);

/// A search field with a magnifier inside it and a clear button while it holds text; Escape
/// clears it too. `width` <= 0 fills the remaining width. Returns true when the text changed.
bool search_input(const char* id, const char* hint, std::string& text, float width = -1.0f);

/// Turns code names into words for labels: "linear_damping" -> "Linear Damping",
/// "RigidBody2D" -> "Rigid Body 2D", "UiButton" -> "UI Button". Text that already has spaces or
/// starts with a capital and has no '_' is returned unchanged (authored labels win).
[[nodiscard]] std::string humanize(std::string_view code);

/// True if `needle` (empty matches) is in `hay`, ignoring ASCII case.
[[nodiscard]] bool contains_icase(std::string_view hay, std::string_view needle) noexcept;

/// Tooltip shown on hover (also when the item is disabled).
void tooltip(const char* text);

/// Fonts installed by `install_fonts` (null until then, or when loading failed).
[[nodiscard]] ImFont* body_font();
[[nodiscard]] ImFont* bold_font();
/// JetBrains Mono Regular (ADR-1160), for code, logs and tabular numbers. Push it with
/// `MonoFont` so the text keeps the current size.
[[nodiscard]] ImFont* mono_font();
/// Size of code text relative to the body text (ADR-1206), 0.8 to 1.6; MonoFont applies it.
void set_mono_font_scale(float scale) noexcept;
[[nodiscard]] float mono_font_scale() noexcept;
/// Pushes the monospace font for its lifetime (nothing when fonts are not installed).
class MonoFont {
public:
    MonoFont();
    ~MonoFont();
    MonoFont(const MonoFont&) = delete;
    MonoFont& operator=(const MonoFont&) = delete;

private:
    bool pushed_{false};
};

/// Adds Inter Medium (default), Inter Bold and JetBrains Mono, with Latin Extended, Cyrillic and
/// Greek merged in, to the current ImGui context. Returns false (keeping the built-in font) on failure.
bool install_fonts();

/// Icon and tint for an asset kind (Assets panel, pickers, hierarchy).
[[nodiscard]] Icon icon_for(assets::AssetKind kind) noexcept;
[[nodiscard]] ImVec4 tint_for(assets::AssetKind kind) noexcept;

// ---- Studio 2 design system (ADR-0450) -----------------------------------------------------------
// Label-left property rows, component cards, tiles, segmented controls and switches. Panels use
// these instead of ImGui's label-right defaults so every settings list reads the same way.

/// Opens a property list: until end_props(), prop() draws its label in a left column.
void begin_props();
void end_props();
[[nodiscard]] bool in_props() noexcept;

/// Inside begin_props()/end_props(): draws the visible part of `label` (text before "##") in
/// the left column, sizes the next item to fill the value column and returns a hidden label
/// with the same ID ("##..."). Outside a property list it returns `label` unchanged, so
/// `ImGui::DragFloat(kit::prop("Speed"), ...)` works everywhere.
[[nodiscard]] const char* prop(const char* label);

/// Icon and stripe colour for a component category ("Physics 3D", "Rendering", ...).
struct CategoryStyle {
    Icon icon;
    ImVec4 color;
};
[[nodiscard]] CategoryStyle category_style(std::string_view category) noexcept;

/// A component card header: category stripe, icon, bold title, optional badge and a remove
/// button when `keep` is given (set to false when pressed). Returns true while expanded.
bool component_card(const char* label, Icon icon, ImVec4 accent, bool* keep, std::string_view badge = {},
                    bool default_open = true);

/// A small uppercase-free section caption with a hairline under it.
void section_label(std::string_view text);

/// Width of a ghost_combo() showing `preview` (text, padding and the chevron).
[[nodiscard]] float ghost_combo_width(const char* preview);

/// A flat dropdown for tool bars (Unreal's viewport menus, Godot's editor bar): the current value
/// and a small chevron with no field behind them until hovered, sized to `preview` unless
/// `width` > 0. Same contract as ImGui::BeginCombo: call ImGui::EndCombo() when it returns true.
bool ghost_combo(const char* id, const char* preview, ImGuiComboFlags flags = 0, float width = 0.0f);

/// A flat tool-bar button in the same style as ghost_combo() (text, optional chevron).
bool ghost_button(const char* label, bool chevron = false, float width = 0.0f);

/// A row of mutually exclusive buttons; `value` indexes `items`. Returns true when changed.
bool segmented(const char* id, int* value, const char* const* items, int count, float width = 0.0f);

/// An iOS-style on/off switch with the label on its right (or none for "##id").
bool toggle(const char* label, bool* value);

/// A clickable tile: big icon, title and a muted caption (Place palette, Systems hub, launcher).
bool tile(const char* id, Icon icon, std::string_view title, std::string_view caption, ImVec2 size, ImVec4 accent,
          bool selected = false);

/// A coloured dot plus text, e.g. maturity "Stable" / "Preview".
void status_dot(std::string_view text, ImVec4 color);

} // namespace gamut::editor::kit
