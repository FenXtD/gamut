// SPDX-License-Identifier: Apache-2.0
// In-game UI: HUDs, menus and buttons built from scene entities.
//
// A `UiCanvas` entity is the root of a screen-space UI tree; its descendants with a `UiRect`
// are UI elements laid out relative to their parent element (anchors + pivot + offset + size,
// like a RectTransform). Visual components (`UiPanel`, `UiImage`, `UiText`) and the interactive
// `UiButton` sit on the same entities, and `UiLayout` stacks an element's children vertically
// or horizontally. Canvases scale from a reference resolution, so a HUD authored at 1280x720
// keeps its proportions on any screen.
//
// The module is headless: layout, pointer/keyboard interaction and click events run without a
// GPU (tests, servers), and `build_draw_list` produces renderer-independent draw items that the
// runtime rasterizes on top of the frame. Coordinates are in target pixels with the origin at
// the top-left and +Y down.
#pragma once
#include "gamut/core/hash.hpp"
#include "gamut/core/math.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::gameui {

enum class ScaleMode : std::uint8_t { ConstantPixelSize, ScaleWithScreen };
enum class TextAlign : std::uint8_t { Left, Center, Right };
enum class VerticalAlign : std::uint8_t { Top, Middle, Bottom };
// Paragraph base direction for the Unicode Bidirectional Algorithm (ADR-0224). Auto takes it from
// the first strong character, so Arabic or Hebrew text lays out right to left by itself.
enum class TextDirection : std::uint8_t { Auto, LeftToRight, RightToLeft };
// How a keyed UiText uses its `count` (ADR-0296): not at all, or to pick a cardinal ("3 coins")
// or ordinal ("3rd") plural form of the key and fill its {count} placeholder.
// How a keyed text picks its message (ADR-0296, ADR-1574): the plain key, a plural form for
// `count` (cardinal or ordinal), a plural-range form for `count`..`count_end` (CLDR plural
// ranges, filling {start} and {end}) or a select form for `choice` (`key.<choice>`, then
// `key.other`). New values are appended so saved scenes keep their meaning.
enum class TextCount : std::uint8_t { None, Cardinal, Ordinal, Range, Select };
enum class LayoutDirection : std::uint8_t { Vertical, Horizontal };
enum class LayoutAlign : std::uint8_t { Start, Center, End, Stretch };
// Which fixed-size axes of an element grow with the accessibility text scale (ADR-1584).
enum class TextScaleGrow : std::uint8_t { None, Height, Width, Both };

struct UiCanvasComponent {
    bool visible{true};
    ScaleMode scale_mode{ScaleMode::ScaleWithScreen};
    math::Vec2 reference_size{1280, 720}; // ScaleWithScreen: the resolution the UI is authored at
    float match{1.0f};                     // 0 = scale with width, 1 = with height (log blend between)
    std::int32_t sort_order{0};            // higher canvases draw on top and get input first
    bool keyboard_navigation{false};       // Up/Down (W/S) move focus, Enter/Space click
    bool blocks_input{false};              // modal: reports the pointer as over UI everywhere
    // Lays top-level elements out inside the safe area (ADR-1155): a notch, camera cutout,
    // rounded corners or home indicator then never covers them. The canvas still scales with
    // the whole screen, and backgrounds on other canvases can keep filling it.
    bool use_safe_area{false};
    // Style sheet (ADR-2513) under assets/ (e.g. "ui/menu.vstyle") that restyles every element
    // of the canvas; empty = the components' own colours and fonts.
    std::string style_sheet;
};

// Element rectangle relative to the parent element (the canvas for top-level elements), in
// canvas units. Anchors are fractions of the parent (0,0 top-left .. 1,1 bottom-right). Along
// an axis where anchor_min == anchor_max the element is `size` wide, positioned so its `pivot`
// sits at the anchor point plus `position`; where they differ it stretches between the anchor
// points, with `size` added to the span and `position` shifting it.
struct UiRectComponent {
    math::Vec2 anchor_min{0.5f, 0.5f};
    math::Vec2 anchor_max{0.5f, 0.5f};
    math::Vec2 pivot{0.5f, 0.5f};
    math::Vec2 position{0, 0};
    math::Vec2 size{200, 60};
    bool visible{true};   // false hides the element and its children
    float opacity{1.0f};  // multiplied down the tree
    bool clip_children{false};
    // Accessibility (ADR-1584): `size` along these axes is multiplied by the player's text scale
    // (AccessibilitySettings::text_scale), so a button or a row of a UiLayout list gets taller
    // with its text and the list moves the rows below down. Only fixed axes (anchor_min ==
    // anchor_max, or the main axis inside a UiLayout) grow; stretched axes follow their parent.
    TextScaleGrow grow_with_text{TextScaleGrow::None};
};

// Filled rounded rectangle with an optional border.
struct UiPanelComponent {
    math::Color color{0.06f, 0.07f, 0.1f, 0.75f};
    float corner_radius{10};
    math::Color border_color{1, 1, 1, 0.15f};
    float border_width{0};
};

struct UiImageComponent {
    Uuid texture;            // texture asset; nil draws a solid tint
    math::Color tint{1, 1, 1, 1};
    bool preserve_aspect{true};
    float corner_radius{0};
};

struct UiTextComponent {
    std::string text{"Text"};
    // Localization key (e.g. "menu.start"): when set and the scene's string tables have it, the
    // translation is shown instead of `text`, which stays the fallback shown in the editor.
    std::string key;
    // With a key and plural != None, the key's plural forms are chosen for `count` and `{count}`
    // is filled with it, as loc.plural / loc.ordinal do (ADR-0296).
    TextCount plural{TextCount::None};
    float count{0};
    float count_end{0};  // range mode: the end of the range, shown in {end} ({start} is `count`)
    std::string choice;  // select mode: the choice ("female", "male", "other", or any game word)
    // Named placeholders for keyed text (ADR-1574): `name=value` pairs separated by `;` (`\;`,
    // `\=` and `\\` escape), filled into the key's message in every mode. They do not
    // override {count}, {start} or {end}, which come from the numbers.
    std::string params;
    float font_size{28};             // canvas units
    math::Color color{1, 1, 1, 1};
    TextAlign align{TextAlign::Center};
    VerticalAlign vertical_align{VerticalAlign::Middle};
    bool wrap{false};
    bool bold{false};                // built-in font weight (Inter Medium / Bold)
    math::Color shadow_color{0, 0, 0, 0.45f}; // alpha 0 = no shadow
    math::Vec2 shadow_offset{0, 2};
    std::string font;                // project font asset (.ttf/.otf under assets/); empty = built-in
    // Inline markup: <b>bold</b>, <i>italic</i>, <u>underline</u>, <s>strikethrough</s>,
    // <color=#ff8800>colour</color> (#rrggbb, #rrggbbaa or a name such as red, green, blue, yellow,
    // orange, white, black, gray), nestable. Italic is a synthesized slant of the same font.
    // <link=id>text</link> (or <link="id">) makes a clickable span (ADR-1458): clicking it sends
    // `on_link_clicked(text, id)` to scripts on the text and its ancestors. Links are not styled
    // by themselves; wrap them in <u> or <color> to show them. Unknown tags stay literal.
    bool rich{false};
    // Fill drawn behind each line of the link under the pointer (ADR-1616), rounded and with
    // the text's opacity; alpha 0 = no hover look.
    math::Color link_hover{1, 1, 1, 0.18f};
    TextDirection direction{TextDirection::Auto};
};

// Clickable element: draws its background in the state colour (keeping a UiPanel's radius and
// border) and sends `on_click(button, action)` to scripts on the button and its ancestors.
class Localization;
// The string a UiText shows: its key's translation (choosing the plural form for `count` and
// filling {count} when `plural` is set) or, without a key, a table or translation, its `text`.
[[nodiscard]] std::string shown_text(const UiTextComponent& t, const Localization* loc);
// Everything a keyed text needs to pick and fill its message (UiText and TextRender, ADR-1574).
struct KeyedText {
    std::string_view text;  // fallback shown without a key, tables or translation
    std::string_view key;
    TextCount mode{TextCount::None};
    float count{0};
    float count_end{0};
    std::string_view choice;
    std::string_view params; // `name=value; other=value`
};
[[nodiscard]] std::string shown_text(const KeyedText& k, const Localization* loc);
// What a TextRender shows, by the same rule (ADR-0426, ADR-1574).
[[nodiscard]] std::string shown_text(const gameplay::TextRenderComponent& t, const Localization* loc);
// The same rule for any keyed text (TextRender uses it too, ADR-0426).
[[nodiscard]] std::string shown_text(std::string_view text, std::string_view key, TextCount plural, float count,
                                     const Localization* loc);
// The `name=value` pairs of a keyed text's `params` (ADR-1574), in order. Names and values are
// trimmed of spaces; `\;`, `\=` and `\\` are a literal `;`, `=` and `\`; a pair without `=`
// or with an empty name is skipped. When a name repeats, the first pair wins at lookup.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> parse_text_params(std::string_view params);
// The `params` text for these pairs, escaping `;`, `=` and `\\` so parse_text_params reads them
// back (values keep no leading or trailing spaces, which parsing trims).
[[nodiscard]] std::string format_text_params(const std::vector<std::pair<std::string, std::string>>& params);
// `count` as shown in {count}: the shortest decimal that reads back as the same float ("3", "2.5").
[[nodiscard]] std::string format_count(float count);

struct UiButtonComponent {
    bool interactable{true};
    std::string action;
    math::Color normal{0.16f, 0.2f, 0.3f, 0.92f};
    math::Color hovered{0.24f, 0.32f, 0.5f, 0.95f};
    math::Color pressed{0.1f, 0.13f, 0.2f, 1.0f};
    math::Color disabled{0.2f, 0.2f, 0.22f, 0.5f};
};

// Horizontal (or vertical) slider: drag the handle or click the track; focused sliders step with
// Left/Right. Every change sends `on_value_changed(slider, action, value)` to scripts.
struct UiSliderComponent {
    float value{0.5f};
    float min_value{0.0f};
    float max_value{1.0f};
    float step{0.0f};         // snap increment; 0 = continuous (keyboard steps 1/20 of the range)
    bool vertical{false};     // bottom is min_value
    bool interactable{true};
    std::string action;
    math::Color track{1, 1, 1, 0.18f};
    math::Color fill{0.35f, 0.6f, 1.0f, 1.0f};
    math::Color handle{1, 1, 1, 1};
    float track_thickness{6};  // canvas units
    float handle_size{22};     // canvas units (diameter)
};

// On/off switch: a click flips it and sends `on_value_changed(toggle, action, on)`.
struct UiToggleComponent {
    bool on{false};
    bool interactable{true};
    std::string action;
    math::Color off_color{0.3f, 0.32f, 0.38f, 1.0f};
    math::Color on_color{0.3f, 0.65f, 1.0f, 1.0f};
    math::Color knob{1, 1, 1, 1};
};

// Single-line text field. Click (or Enter/Space when focused) to edit; typing, Backspace, Delete,
// Left/Right, Home/End edit at the caret; Enter submits (`on_submit(field, action, text)`), Escape
// or a click elsewhere stops editing. Every edit sends `on_value_changed(field, action, text)`.
// Shift with Left/Right/Home/End selects, Ctrl+A selects all, Ctrl (Cmd) with Left/Right and
// Backspace/Delete works a word at a time, typing replaces the selection, Ctrl+C/X/V use the
// system clipboard (never copying out of password fields) and held Backspace/Delete/Left/Right
// repeat (ADR-0274). Ctrl+Z undoes and Ctrl+Y or Ctrl+Shift+Z redoes, restoring the caret and
// selection; a run of typing (until a space or a caret move) or of Backspace/Delete is one step,
// up to 100 steps per field being edited. Changing `text` from outside clears the history (ADR-0287).
struct UiTextInputComponent {
    std::string text;
    std::string placeholder{"Type here"};
    std::uint32_t max_length{256};   // characters (UTF-8 code points)
    bool password{false};            // shows '*' per character
    bool interactable{true};
    std::string action;
    float font_size{24};
    std::string font;
    math::Color color{1, 1, 1, 1};
    math::Color placeholder_color{1, 1, 1, 0.4f};
    math::Color background{0.08f, 0.09f, 0.12f, 0.9f};
    math::Color border{1, 1, 1, 0.2f};
    math::Color focused_border{0.35f, 0.6f, 1.0f, 1.0f};
    math::Color selection_color{0.35f, 0.6f, 1.0f, 0.45f}; // highlight behind selected text
    float corner_radius{6};
    float padding{10};
    TextDirection direction{TextDirection::Auto}; // right-to-left fields align to the right
};

// Read-only bar filled to `value` (0..1): health, loading, cooldowns.
struct UiProgressBarComponent {
    float value{0.5f};
    bool vertical{false};  // fills bottom to top
    math::Color background{1, 1, 1, 0.15f};
    math::Color fill{0.35f, 0.6f, 1.0f, 1.0f};
    float corner_radius{6};
};

// Arranges the element's visible child elements in order along one axis, starting at the
// padding; their anchors and positions are ignored (their size along the axis is kept).
struct UiLayoutComponent {
    LayoutDirection direction{LayoutDirection::Vertical};
    float spacing{8};
    float padding{12};
    LayoutAlign align{LayoutAlign::Stretch}; // cross-axis placement
};

// Scroll view: the element's children are laid out in a content area that moves inside the
// element's rect, which always clips them. The content extent is the bounding box of the visible
// descendants (plus UiLayout padding), so the scroll range follows the content. The mouse wheel
// over the view, a drag that starts on it (touch or mouse) and keyboard focus moving to a button
// inside it scroll it; a drag past a few pixels cancels the button press it started on.
struct UiScrollComponent {
    bool vertical{true};
    bool horizontal{false};
    math::Vec2 offset{0, 0};   // canvas units scrolled from the top-left; layout clamps it to the range
    float wheel_step{60};      // canvas units per wheel notch
    bool drag_to_scroll{true};
};

struct Rect {
    float x{0}, y{0}, w{0}, h{0};
    [[nodiscard]] bool contains(math::Vec2 p) const noexcept { return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h; }
    [[nodiscard]] Rect intersect(const Rect& o) const noexcept;
    friend bool operator==(const Rect&, const Rect&) = default;
};

// Runtime state written by layout/update (not serialized).
struct UiStateComponent {
    Rect rect;             // target pixels
    Rect clip;             // visible area after ancestor clipping
    float scale{1};        // canvas units -> pixels
    float opacity{1};      // effective
    bool visible{false};   // effective (canvas and every ancestor visible)
    bool hovered{false};
    bool pressed{false};
    bool focused{false};
    std::uint32_t order{0}; // draw order (higher on top)
    scene::Entity canvas;   // owning canvas
    std::uint64_t clicks{0};
    math::Vec2 scroll_max{0, 0}; // scroll views: largest offset per axis (canvas units)
};

// Link (ADR-1458): a <link> span of a rich UiText was clicked; `action` is the link's id.
enum class UiEventKind : std::uint8_t { Click, Changed, Submitted, Link };

// UI event from a button click, a widget value change or a text field submit. `value` holds a
// slider's value or a toggle's state (0/1); `text` a text field's contents.
struct ClickEvent {
    scene::Entity button;   // the element (button, slider, toggle or text field)
    std::string action;
    UiEventKind kind{UiEventKind::Click};
    float value{0};
    std::string text;
};
using UiEvent = ClickEvent;

struct DrawItem {
    enum class Kind : std::uint8_t { Rect, Image, Text };
    Kind kind{Kind::Rect};
    scene::Entity entity;
    Rect rect;
    Rect clip;
    math::Color color;
    float corner_radius{0};
    math::Color border_color;
    float border_width{0};
    Uuid texture;               // Image
    bool preserve_aspect{false};
    std::string text;           // Text
    std::string font;
    float font_size{0};         // pixels
    TextAlign align{TextAlign::Center};
    VerticalAlign vertical_align{VerticalAlign::Middle};
    bool wrap{false};
    bool bold{false};
    math::Color shadow_color;
    math::Vec2 shadow_offset;   // pixels
    bool rich{false};           // parse markup with parse_rich_text
    float markup_size{0};       // rich text: the font size in canvas units, the unit of <size=N>
    float opacity{1};           // element opacity (rich text multiplies explicit colours by it)
    int caret{-1};              // text fields being edited: caret byte offset into `text`, else -1
    bool caret_visible{false};  // the caret is in its blink-on phase (scrolling follows it either way)
    int selection_begin{-1};    // text fields: selected byte range [begin, end) of `text`, else -1
    int selection_end{-1};
    math::Color selection_color;
    // Text fields while an IME composes: the composed reading's byte range in `text` (drawn
    // underlined at the caret; not part of the field's text yet), else -1.
    int composition_begin{-1};
    int composition_end{-1};
    bool scroll_to_caret{false};// single-line field: shift left so the caret stays visible
    TextDirection direction{TextDirection::Auto};
};

// A run of rich text with one style.
struct TextRun {
    std::string text;
    math::Color color;
    bool bold{false};
    bool italic{false};    // <i>: drawn slanted (synthesized oblique)
    bool underline{false}; // <u>
    bool strike{false};    // <s>: a line through the middle of the text
    std::string link;      // <link=id> (ADR-1458): the innermost link's id, empty outside links
    float scale{1};        // <size>: the run's size over the text's own size
    std::string font;      // <font>: a project font's asset path, empty for the text's own font
};
// Splits UiText markup into runs (see UiTextComponent::rich). Explicit colours keep their own
// alpha multiplied by `opacity`; text outside tags uses `base`. `base_size` is the text's font
// size, which `<size=N>` pixel values are measured against.
[[nodiscard]] std::vector<TextRun> parse_rich_text(std::string_view text, math::Color base, bool bold, float opacity = 1.0f,
                                                   float base_size = 16.0f);

struct UiStats {
    std::uint32_t canvases{0}, elements{0}, visible{0}, buttons{0}, clicks{0};
    std::uint32_t widgets{0};  // visible sliders, toggles and text fields
};

// Registers "UiCanvas", "UiRect", "UiPanel", "UiImage", "UiText", "UiButton", "UiLayout"
// (inspector category "UI"). Idempotent.
void register_components();

// Size of the target the UI is laid out for (pixels). The renderer sets it every frame; headless
// hosts set it themselves. Defaults to 1280x720.
void set_screen_size(scene::Scene& scene, math::Vec2 size);
[[nodiscard]] math::Vec2 screen_size(scene::Scene& scene);

// Screen edges covered by a notch, cutout, rounded corners or system bars, in pixels of the
// screen size above (ADR-1155). The player sets them from the window's safe area every frame
// and the Studio from the simulated device; headless hosts set them themselves. Default: none.
struct SafeInsets {
    float left{0}, top{0}, right{0}, bottom{0};
    friend bool operator==(const SafeInsets&, const SafeInsets&) = default;
};
// Negative or non-finite values become 0.
void set_safe_insets(scene::Scene& scene, SafeInsets insets);
[[nodiscard]] SafeInsets safe_insets(scene::Scene& scene);
// The screen minus the insets (never smaller than 0 x 0; insets that meet split the screen
// where they meet). Canvases with use_safe_area lay their elements out in it.
[[nodiscard]] Rect safe_area(scene::Scene& scene);

// Computes every element's UiState rect, scale, opacity, visibility and order.
void layout(scene::Scene& scene);
// layout() + pointer and keyboard interaction; replaces the click events of the previous update.
void update(scene::Scene& scene, const gameplay::InputSource* input);
// Installs "ui.update" (Phase::PreUpdate: click events reach scripts in the same frame).
void add_ui_systems(gameplay::Simulation& sim);

// Clicks since the last update: those it produced plus any made afterwards through click() that
// were not yet delivered. Each event is reported by exactly one update.
[[nodiscard]] const std::vector<ClickEvent>& events(scene::Scene& scene);
// Called by event consumers (the script host) after handling events(): those are not repeated.
void mark_events_delivered(scene::Scene& scene);
[[nodiscard]] const UiStats& stats(scene::Scene& scene);
// True when the pointer was over a visible panel, image or button (or a modal canvas) in the
// last update: games use it to ignore clicks meant for the UI.
[[nodiscard]] bool pointer_over_ui(scene::Scene& scene);
// Topmost visible element under `point` (pixels, last layout); `buttons_only` skips non-buttons.
[[nodiscard]] scene::Entity pick(scene::Scene& scene, math::Vec2 point, bool buttons_only = false);
[[nodiscard]] scene::Entity focused(scene::Scene& scene);
void focus(scene::Scene& scene, scene::Entity button);
// Activates a widget as if the user clicked it (keyboard activation, scripts, tests): buttons send
// a click, toggles flip, text fields start editing. False when it is not a visible, interactable
// button, toggle or text field.
bool click(scene::Scene& scene, scene::Entity button);

// Sets a slider's value (snapped and clamped) or a toggle's state and sends the change event when
// it changed. False when `widget` is neither.
bool set_value(scene::Scene& scene, scene::Entity widget, float value);
// Text field being edited (null when none). Hosts enable the platform text input (on-screen
// keyboard on phones) while this is set.
[[nodiscard]] scene::Entity editing(scene::Scene& scene);
// Starts or stops editing a text field (caret at the end; a field already being edited keeps its
// caret). False when `field` is not an interactable, visible text field.
bool begin_editing(scene::Scene& scene, scene::Entity field);
void end_editing(scene::Scene& scene);
// Caret and selection of the field being edited, as byte offsets into its text (`anchor == caret`
// when nothing is selected). set_text_selection clamps both to code point boundaries; it does
// nothing when no field is being edited.
struct TextSelection {
    std::size_t anchor{0};
    std::size_t caret{0};
};
[[nodiscard]] TextSelection text_selection(scene::Scene& scene);
void set_text_selection(scene::Scene& scene, std::size_t anchor, std::size_t caret);

// Where each caret position of a text field was drawn, so the pointer can place the caret, drag
// a selection, double-click a word and triple-click everything. `offset` is a byte offset into
// the drawn text (DrawItem::text: one '*' per code point for password fields), x is the caret's
// screen position and [y0, y1) its line. The game UI renderer reports every text field it draws
// each frame; a field it has not reported puts the caret at the end of its text.
struct CaretStop {
    std::uint32_t offset{0};
    float x{0}, y0{0}, y1{0};
};
void set_caret_stops(scene::Scene& scene, scene::Entity field, std::vector<CaretStop> stops);
// The byte offset into `field`'s text closest to screen point `p` (end of the text without stops).
[[nodiscard]] std::size_t caret_at_point(scene::Scene& scene, scene::Entity field, math::Vec2 p);

// Where the <link> spans of rich text were drawn (ADR-1458): one screen rectangle per line a link
// covers, already clipped. The game UI renderer reports every link it draws each frame, replacing
// the previous frame's; update() sends a Link event when the pointer presses and releases on the
// same link of the same text. Without a renderer (headless runs) no link can be clicked.
struct LinkSpan {
    scene::Entity text;
    std::string id;
    Rect rect;
};
void set_link_spans(scene::Scene& scene, std::vector<LinkSpan> spans);

// The caret line of the field being edited, in the renderer's pixels, so hosts can tell the
// platform where to open the IME candidate list (Window::set_text_input_area). `cursor` is the
// caret's x offset inside `rect`. The game UI renderer reports it each frame it draws the field;
// it is empty when nothing is edited or nothing has been drawn.
struct TextInputArea {
    Rect rect;
    float cursor{0};
    friend bool operator==(const TextInputArea&, const TextInputArea&) = default;
};
void set_text_input_area(scene::Scene& scene, std::optional<TextInputArea> area);
[[nodiscard]] std::optional<TextInputArea> text_input_area(scene::Scene& scene);
// The link under screen point `p` (topmost text first), or nullptr.
[[nodiscard]] const LinkSpan* link_at(scene::Scene& scene, math::Vec2 p);
// A link of a rich text by its text entity and id (ADR-1461); a null `text` means none.
struct LinkRef {
    scene::Entity text;
    std::string id;
    friend bool operator==(const LinkRef&, const LinkRef&) = default;
};
// Keyboard and gamepad navigation (canvases with keyboard_navigation) stops on every drawn link
// as well as on widgets, in draw order and, within a text, in reading order; Enter or Space sends
// its Link event. A focused link has no widget focus (focused() is null) and is drawn with a
// focus ring in the text's colour. Hovering a link on a navigable canvas focuses it, as hovering
// a button does.
[[nodiscard]] LinkRef focused_link(scene::Scene& scene);
// The link under the pointer in the last update (not behind a widget drawn above it).
[[nodiscard]] LinkRef hovered_link(scene::Scene& scene);
// Focuses a drawn link of `text`, clearing widget focus; false (and nothing changes) when the
// renderer did not draw that link in the last frame. A null `text` clears link focus.
bool focus_link(scene::Scene& scene, scene::Entity text, std::string_view id);

// Draw items for every visible element in draw order (requires a current layout()).
void build_draw_list(scene::Scene& scene, std::vector<DrawItem>& out);

// Sets a scroll view's offset (canvas units, clamped at the next layout) and lays out again.
// False when `view` has no UiScroll.
bool scroll_to(scene::Scene& scene, scene::Entity view, math::Vec2 offset);

// ---- authoring helpers (Studio UI Editor, ADR-0193) ----
// The rectangle UiRect placement gives the element inside a parent of `parent_size` canvas units,
// relative to the parent's top-left, in canvas units (layout groups are not applied).
[[nodiscard]] Rect local_rect(const UiRectComponent& r, math::Vec2 parent_size) noexcept;
// Sets position and size so that local_rect(r, parent_size) == rect; anchors and pivot are kept.
// Width and height are clamped to >= 0.
void set_local_rect(UiRectComponent& r, math::Vec2 parent_size, const Rect& rect) noexcept;
// Changes anchors and pivot without moving the element (position and size are recomputed).
void set_anchors(UiRectComponent& r, math::Vec2 parent_size, math::Vec2 anchor_min, math::Vec2 anchor_max,
                 math::Vec2 pivot) noexcept;
// The canvas `e` belongs to (itself for a canvas); null when it is not under one.
[[nodiscard]] scene::Entity canvas_of(const scene::Scene& scene, scene::Entity e);
// The nearest ancestor that is a UI element or a canvas (entities without UiRect are skipped).
[[nodiscard]] scene::Entity parent_element(const scene::Scene& scene, scene::Entity e);
// True when the parent element's UiLayout positions `e` (its anchors and position are ignored).
[[nodiscard]] bool placed_by_layout(const scene::Scene& scene, scene::Entity e);
// The parent element's size in canvas units from the last layout(); nullopt before one.
[[nodiscard]] std::optional<math::Vec2> parent_size(scene::Scene& scene, scene::Entity e);

} // namespace gamut::gameui
