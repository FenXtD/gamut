// SPDX-License-Identifier: Apache-2.0
// The Gamut editor: project launcher, scene editing workspace (viewport, hierarchy, inspector,
// assets, console), undo/redo and isolated play mode. The class is UI-toolkit driven but every
// operation is also a plain method so tests and tools can drive the editor without input.
#pragma once
#include "gamut/core/cvar.hpp"
#include "gamut/core/text_search.hpp"
#include "gamut/core/text_diff.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/render/render_graph.hpp"
#include "gamut/editor/glossary.hpp"
#include "gamut/editor/shortcuts.hpp"
#include "gamut/core/memory_snapshot.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/edit.hpp"
#include "gamut/animation/ik.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/controller.hpp"
#include "gamut/animation/controller_edit.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/animation/eyes.hpp"
#include "gamut/animation/lipsync.hpp"
#include "gamut/animation/face_performance.hpp"
#include "gamut/anatomy/live_face.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/core/process.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/embody/embody.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/collab/session.hpp"
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/assets/correctives.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/import_queue.hpp"
#include "gamut/assets/tiled_import.hpp"
#include "gamut/assets/size_audit.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/assets/sprite_atlas.hpp"
#include "gamut/plugin/plugin.hpp"
#include <set>
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/gameui/localization_exchange.hpp"
#include "gamut/runtime/game_ui.hpp"
#include "gamut/core/log.hpp"
#include "gamut/editor/asset_store.hpp"
#include "gamut/editor/bt_document.hpp"
#include "gamut/editor/code_editor.hpp"
#include "gamut/platform/gpu_capture.hpp"
#include "gamut/assets/references.hpp"
#include "gamut/editor/gizmo.hpp"
#include "gamut/editor/joint_gizmo.hpp"
#include "gamut/editor/spline_edit.hpp"
#include "gamut/editor/redraw.hpp"
#include "gamut/editor/thumbnails.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/player/export.hpp"
#include "gamut/player/export_presets.hpp"
#include "gamut/player/validate.hpp"
#include "gamut/player/diagnostics.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/audio/mix.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/player/platform_input.hpp"
#include "gamut/project/project.hpp"
#include "gamut/project/tests.hpp"
#include "gamut/project/vcs.hpp"
#include "gamut/scene/merge.hpp"
#include "gamut/runtime/hot_reload.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/graph/graph.hpp"
#include "gamut/script/script.hpp"
#include "gamut/script/analysis.hpp"
#include "gamut/ui/ui.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <array>
#include <deque>
#include <chrono>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>

namespace gamut::traffic {
struct LaneGraph;
} // namespace gamut::traffic

namespace gamut::platform {
class Platform;
class Window;
} // namespace gamut::platform

namespace gamut::editor {

struct EditorOptions {
    fs::Path recent_file = project::RecentProjects::default_file();
    fs::Path default_project_dir;  // launcher default location; empty = <home>/Gamut Projects
    float autosave_seconds{30.0f}; // unsaved scene edits are autosaved this often; 0 disables
    fs::Path samples_dir;          // sample projects for the launcher's Samples page; empty = none
    fs::Path player_executable;    // what Export Game ships; empty = gamut_player next to the editor
    fs::Path diagnostics_dir;      // crash reports and session logs; empty = crash::default_directory()
    bool previous_session_crashed{false}; // show "closed unexpectedly last time" (crash::Session)
    // Studio preferences (interface size, Getting Started progress). Empty: studio_preferences.json
    // next to recent_file.
    fs::Path preferences_file;
    // Interface size used until the user picks one (View > Interface Size). The editor app passes
    // a larger size than the 100 % the tests use, so text and buttons are easy to read and hit.
    float default_ui_scale{1.0f};
    // Safe mode (ADR-0101): projects open without their startup scene, edit-time scripts, asset
    // import, thumbnails, the background check, autosave restore and play mode.
    bool safe_mode{false};             // for every project this run (gamut_editor --safe-mode)
    std::uint32_t safe_mode_after{2};  // unfinished openings of a project that switch it on; 0 = never
    std::uint32_t startup_frames{120}; // frames after opening a project that count as a finished start
};

// <project>/.gamut/editor_startup.json: how many times in a row the Studio started opening the
// project without reaching startup_frames (a crash, hang or kill). Missing or unreadable = 0.
[[nodiscard]] fs::Path startup_marker_path(const fs::Path& project_root);
[[nodiscard]] std::uint32_t unfinished_startups(const fs::Path& project_root);
// What safe mode skips, one plain sentence each (shown in the safe mode card and the guide).
[[nodiscard]] const std::vector<std::string>& safe_mode_skipped();

// Interface sizes offered in View > Interface Size (the scale is clamped to this range).
inline constexpr float kMinUiScale = 0.8f;
inline constexpr float kMaxUiScale = 2.0f;
// Game view sizes for Play (ADR-0511). Aspect presets letterbox the panel to that
// shape; fixed resolutions render exactly that many pixels and scale the image to fit.
struct GameViewSize {
    const char* name;
    std::uint32_t width, height; // 0, 0: fill the panel
    bool aspect_only;            // width:height is a ratio, not pixels
    std::int8_t device{-1};      // index into kDeviceProfiles: a simulated device (ADR-1155)
};
// Simulated devices for the game view (ADR-1155). Everything is in physical pixels, portrait.
// Screen sizes, pixel ratios, safe-area insets and cutouts follow the Chromium DevTools device
// list (front_end/models/emulation/EmulatedDevices.ts); corner radii are approximate, and 0
// where no public figure was found (the frame then draws square corners).
enum class CutoutShape : std::uint8_t { None, Pill, Circle };
struct DeviceInsets {
    float left{0}, top{0}, right{0}, bottom{0};
};
struct DeviceProfile {
    const char* name;
    std::uint32_t width, height; // portrait pixels
    float pixel_ratio;           // pixels per point (iOS)
    DeviceInsets portrait, landscape;
    float corner_radius;         // pixels
    CutoutShape cutout;
    float cutout_x, cutout_y, cutout_w, cutout_h; // portrait pixels, top-left based
};
inline constexpr DeviceProfile kDeviceProfiles[] = {
    {"iPhone SE", 750, 1334, 2, {0, 40, 0, 0}, {0, 0, 0, 0}, 0, CutoutShape::None, 0, 0, 0, 0},
    {"iPhone 14", 1170, 2532, 3, {0, 141, 0, 102}, {141, 0, 141, 63}, 142, CutoutShape::None, 0, 0, 0, 0},
    {"iPhone 15 Pro", 1179, 2556, 3, {0, 177, 0, 102}, {177, 0, 177, 63}, 165, CutoutShape::Pill, 402, 33, 375, 111},
    {"iPhone 16 Pro Max", 1320, 2868, 3, {0, 186, 0, 102}, {186, 0, 186, 63}, 186, CutoutShape::Pill, 474, 42, 375, 111},
    {"Pixel 8", 1080, 2400, 2.625f, {0, 131, 0, 0}, {0, 0, 131, 0}, 0, CutoutShape::Circle, 504, 29, 74, 74},
    {"Pixel 9 Pro", 1280, 2856, 3, {0, 204, 0, 0}, {0, 0, 204, 0}, 0, CutoutShape::Circle, 591, 54, 96, 96},
    {"iPad Pro 13-inch", 2064, 2752, 2, {0, 0, 0, 40}, {0, 0, 0, 40}, 60, CutoutShape::None, 0, 0, 0, 0},
};
inline constexpr GameViewSize kGameViewSizes[] = {
    {"Free (fill the panel)", 0, 0, false},
    {"16:9 landscape", 16, 9, true},
    {"16:10 landscape", 16, 10, true},
    {"4:3 landscape", 4, 3, true},
    {"21:9 ultrawide", 21, 9, true},
    {"9:16 phone portrait", 9, 16, true},
    {"9:19.5 tall phone portrait", 18, 39, true},
    {"3:4 tablet portrait", 3, 4, true},
    {"1280 x 720 (HD)", 1280, 720, false},
    {"1920 x 1080 (Full HD)", 1920, 1080, false},
    {"2560 x 1440 (QHD)", 2560, 1440, false},
    {"3840 x 2160 (4K)", 3840, 2160, false},
    {"1280 x 800 (Steam Deck)", 1280, 800, false},
    {"1080 x 2400 (phone portrait)", 1080, 2400, false},
    {"2400 x 1080 (phone landscape)", 2400, 1080, false},
    {"2048 x 1536 (tablet)", 2048, 1536, false},
    // Devices come last so saved indices of the sizes above stay valid.
    {"iPhone SE", 750, 1334, false, 0},
    {"iPhone 14", 1170, 2532, false, 1},
    {"iPhone 15 Pro", 1179, 2556, false, 2},
    {"iPhone 16 Pro Max", 1320, 2868, false, 3},
    {"Pixel 8", 1080, 2400, false, 4},
    {"Pixel 9 Pro", 1280, 2856, false, 5},
    {"iPad Pro 13-inch", 2064, 2752, false, 6},
};
inline constexpr std::size_t kFirstDeviceGameViewSize = 16;
// A device the user adds from the game view's size menu (ADR-1215), saved with the preferences.
// It is listed after the built-in sizes (index std::size(kGameViewSizes) + its position).
struct CustomDevice {
    std::string name;
    std::uint32_t width{1080}, height{2400}; // portrait pixels
    float pixel_ratio{3};
    DeviceInsets portrait, landscape;
    float corner_radius{0}; // pixels
    // ADR-1638: a notch (Pill) or camera hole (Circle), in portrait pixels from the top left.
    CutoutShape cutout{CutoutShape::None};
    float cutout_x{0}, cutout_y{0}, cutout_w{0}, cutout_h{0};
};
inline constexpr std::size_t kMaxCustomDevices = 64;
// Keeps a custom device's cutout inside its screen (a circle stays round); an empty or unknown
// cutout becomes None.
void sanitize_cutout(CustomDevice& d) noexcept;
// The size actually rendered: a device turned to landscape swaps width and height.
[[nodiscard]] GameViewSize oriented_game_view_size(const GameViewSize& size, bool landscape) noexcept;
// The simulated device's safe insets in its rendered pixels, for the orientation; all zero for
// sizes that are not devices.
[[nodiscard]] DeviceInsets game_view_safe_insets(const GameViewSize& size, bool landscape) noexcept;
// Where the game image goes inside a panel of avail_w x avail_h pixels: the texture size and
// the centred display rectangle (pixels, relative to the panel's top-left corner).
struct GameViewFit {
    std::uint32_t render_w{1}, render_h{1};
    float x{0}, y{0}, w{1}, h{1};
};
[[nodiscard]] GameViewFit fit_game_view(const GameViewSize& size, float avail_w, float avail_h) noexcept;

struct UiScaleChoice {
    const char* name;
    float scale;
};
inline constexpr UiScaleChoice kUiScales[] = {{"Compact", 0.9f},     {"Normal", 1.0f}, {"Large", 1.15f},
                                              {"Extra Large", 1.3f}, {"Huge", 1.5f},   {"Presentation", 1.75f}};

// Getting Started checklist steps (Help > Getting Started). Each completes from real editor
// actions, never from opening the panel.
// Values are bit positions in the saved preferences, so new steps go before Count; the checklist
// shows them in guide_step_order().
enum class GuideStep : std::uint8_t { AddObject, MoveObject, EditSetting, Play, Save, Export, AddBehaviour, Count };
[[nodiscard]] std::span<const GuideStep> guide_step_order() noexcept;
[[nodiscard]] const char* guide_step_title(GuideStep step) noexcept;

// One built-in Help topic (Help > Help Topics): a plain-language how-to.
struct HelpTopic {
    const char* category;
    const char* title;
    const char* body;     // paragraphs separated by blank lines; lines starting with "- " are bullets
    const char* keywords; // extra search words
};
[[nodiscard]] std::span<const HelpTopic> help_topics() noexcept;
// Topics whose title, body or keywords contain every word of `query` (any case), title matches first.
[[nodiscard]] std::vector<const HelpTopic*> find_help_topics(std::string_view query);

// Where the launcher's Samples page looks when no folder is given: `env` (GAMUT_SAMPLES_DIR) when
// set, else the release-archive layout beside the executable (`<exe_dir>/../samples`, then
// `<exe_dir>/samples`), else `source_dir` (the source tree the build came from). Returns the first
// candidate that is a directory, or an empty path.
[[nodiscard]] fs::Path find_samples_dir(const fs::Path& exe_dir, std::string_view env, const fs::Path& source_dir);

// The plain-language text of the dialog the Studio shows when it cannot start: what failed at
// `stage` ("platform", "window", "gpu", "swapchain", "renderer", "ui", "editor", "open project",
// "create project"), what the user can do about it, and the technical detail last.
[[nodiscard]] std::string startup_error_text(std::string_view stage, const Error& error);

// An earlier verified save of a scene, prefab or gamut.project (File > Previous Versions,
// ADR-0430, ADR-0461).
struct SceneVersion {
    std::uint32_t generation{0}; // 1 = the save before the current one
    std::int64_t modified_unix{0};
    std::uint64_t bytes{0};
    std::size_t entities{0};     // entities in the saved document (0 for gamut.project)
    bool valid{false};           // parses as JSON
};

// A file Previous Versions can restore: the open scene, a prefab asset or the project settings.
struct VersionedFile {
    std::string path;            // asset path, or "gamut.project" for the project settings
    std::string label;           // "Scene: levels/one.vscene", "Prefab: ...", "Project settings"
    std::size_t versions{0};
};

// A sample project the launcher offers (a folder under EditorOptions::samples_dir).
struct SampleInfo {
    fs::Path dir;
    std::string name;    // from gamut.project
    std::string summary; // sample.json "summary", else the first paragraph of its README.md
    std::string tags;    // sample.json "tags" joined with " - ", e.g. "2D - Top-down - Beginner"
    bool for_developers{false}; // sample.json "audience": "developers"; listed last and labelled
    int order{100};             // sample.json "order": lower first
};

// One entry of Inspector > Add Component.
struct ComponentChoice {
    std::string id;          // serialized name, e.g. "RigidBody"
    std::string name;        // shown, e.g. "Rigid Body"
    std::string category;    // e.g. "Physics 3D"
    std::string description; // one plain-language line; may be empty
    bool present{false};     // the entity already has it
};

enum class LauncherPage : std::uint8_t { New, Recent, Samples, Learn };

// Every dockable Studio panel. The Window menu lists them all, so a closed panel is never lost.
enum class Panel : std::uint8_t {
    Viewport,
    Hierarchy,
    Inspector,
    Assets,
    Console,
    Problems,
    Animation,
    Sequencer,
    GraphEditor,
    MaterialEditor,
    TilePalette,
    TerrainTools,
    AiDebugger,
    Network,
    Profiler,
    InputActions,
    GettingStarted,
    Help,
    ProjectSettings,
    History,
    ScriptDebugger,
    AssetStore,
    BehaviorTreeEditor,
    ImportQueue,
    Plugins,
    UiEditor,
    // Studio 2 (ADR-0450): one-click placement, the engine systems catalogue, sky and
    // lighting, the MIMIC character creator, the audio mixer and world streaming.
    Place,
    Systems,
    Environment,
    CharacterCreator,
    AudioMixer,
    World,
    StringTables, // ADR-0562
    Hair,         // ADR-0568
    Face,         // ADR-0569
    Navigation,   // ADR-0570
    Physics,      // ADR-0571
    Gameplay,     // ADR-0573
    VersionControl, // ADR-0580
    FrameDebugger,  // ADR-0581
    TestRunner,     // ADR-0850
    ScriptEditor,   // ADR-0978
    FindInFiles,    // ADR-1144
    AssetAudit,     // ADR-1145
    ReferenceViewer, // ADR-1152
    DataTableEditor, // ADR-1154
    CurveEditor,     // ADR-1159
    Embodiment,      // ADR-1444
    Count
};
static_assert(static_cast<int>(Panel::Count) <= 64, "open-panel masks are 64-bit");
[[nodiscard]] const char* panel_title(Panel panel) noexcept;

// Workspace presets: which panels are open and where they dock.
enum class Layout : std::uint8_t { Default, LevelDesign, Animation, Scripting, Debugging, Art, Characters, Audio, Interface, Count };

// How much the Studio shows at once (ADR-0451). Guided hides expert detail and offers
// suggestions; Creator is the everyday set; Expert shows every engine setting and statistic.
enum class Experience : std::uint8_t { Guided, Creator, Expert, Count };
[[nodiscard]] const char* experience_name(Experience e) noexcept;

// Ready-made hair looks for the Hair panel (ADR-0568).
enum class HairLook : std::uint8_t { Short, Long, Curly, Buzz, Bearded, BrowsAndLashes, Fur, Count };
[[nodiscard]] const char* hair_look_name(HairLook look) noexcept;
// Applies `look` to `hair`: regions, length, density, curl and stiffness. Colour, shading and
// wind are kept.
void apply_hair_look(groom::GroomComponent& hair, HairLook look) noexcept;
// Named hair colours (linear root and tip) for the swatches.
struct HairColor {
    const char* name;
    math::Color root, tip;
};
[[nodiscard]] std::span<const HairColor> hair_colors() noexcept;
// "a" alone when `mix` is 0 or `b` is empty, else "a <1-mix>, b <mix>" (Face panel, ADR-0569).
[[nodiscard]] std::string face_emotion_mix(std::string_view a, std::string_view b, float mix);
// Undo History label of a Material Editor step (ADR-1626): the changed fields by name, up to
// three ("Roughness", "Base Color, Metallic"), else "N values".
[[nodiscard]] std::string material_step_label(const assets::MaterialAsset& before, const assets::MaterialAsset& after);
// One line for the Hair panel's live LOD readout (ADR-1627), e.g. "Head 140 px tall: 45% of
// strands, 8 of 16 segments, simulation at half substeps".
[[nodiscard]] std::string hair_lod_text(const runtime::GroomLodReport& r);
// Agent sizes for the Navigation panel (ADR-0570): a NavMeshSurface tuned for that agent.
struct NavAgentPreset {
    const char* name;
    float radius, height, climb, slope;
};
[[nodiscard]] std::span<const NavAgentPreset> nav_agent_presets() noexcept;
// Kinds of NavLink and NavArea the Navigation panel places (ADR-1624). A link preset sets the tag
// animation reads, the arc of the crossing, whether it is one way and how many cross at once; an
// area preset sets the travel cost or cuts the navmesh out.
struct NavLinkPreset {
    const char* name;
    const char* tag;
    float arc_height;
    bool bidirectional;
    std::uint32_t capacity;
};
[[nodiscard]] std::span<const NavLinkPreset> nav_link_presets() noexcept;
struct NavAreaPreset {
    const char* name;
    float cost;
    bool walkable;
};
[[nodiscard]] std::span<const NavAreaPreset> nav_area_presets() noexcept;
// Gameplay panel helpers (ADR-0573): writes attributes back as an AttributeSet definition that
// gameplay::parse_attributes reads unchanged, and ready-made attribute sets.
[[nodiscard]] std::string format_attributes(std::span<const gameplay::Attribute> attributes);
struct AttributePreset {
    const char* name;
    const char* definition;
};
[[nodiscard]] std::span<const AttributePreset> attribute_presets() noexcept;

// The workspace tabs under the toolbar (ADR-0450): each opens a layout preset.
struct WorkspaceTab {
    const char* name;
    Layout layout;
    const char* hint;
};
[[nodiscard]] std::span<const WorkspaceTab> workspace_tabs() noexcept;
[[nodiscard]] const char* layout_name(Layout layout) noexcept;

enum class PlayState : std::uint8_t { Editing, Playing, Paused };

// How Play runs the scene. Host: the editor is a listen server on UDP `port` and plays the
// host's character; others join with `gamut run <project> --connect <ip>:<port>` (or the
// exported player). Settings live with the editor session, not in the project file.
struct NetPlaySettings {
    enum class Mode : std::uint8_t { Offline, Host };
    Mode mode{Mode::Offline};
    std::uint16_t port{net::kDefaultPort};
    std::uint16_t max_clients{8};
    std::string player_name{"host"};
    std::string password;        // required from clients when non-empty (needs encryption)
    bool insecure{false};        // plaintext session (no key, no password)
    std::string conditions;      // link emulation on the host's sends, e.g. "latency=80,loss=0.05"
    // Extra players simulated inside the editor (0-3): each is a full client (its own scene copy,
    // scripts and physics) joined over UDP loopback; View switches the viewport between them.
    std::uint16_t editor_clients{0};
    friend bool operator==(const NetPlaySettings&, const NetPlaySettings&) = default;
};

// The name Duplicate gives a copy (ADR-1260): a trailing number goes up keeping its width
// ("Crate_01" -> "Crate_02"), "Lamp (1)" -> "Lamp (2)", other names get " (1)"; the first
// candidate `taken` rejects is skipped.
[[nodiscard]] std::string next_copy_name(std::string_view name, const std::function<bool(std::string_view)>& taken);

enum class Primitive : std::uint8_t { Empty, Cube, Sphere, Plane, Cylinder, Camera, DirectionalLight, PointLight, SpotLight, Sprite, Decal, Light2D, FogVolume, AreaLight };

// UI Editor (ADR-0193): elements the toolbar's Add menu creates, and anchor presets.
enum class UiElementKind : std::uint8_t {
    Canvas, Panel, Image, Text, Button, Slider, Toggle, TextField, ProgressBar, VerticalLayout, HorizontalLayout, ScrollView
};
[[nodiscard]] const char* ui_element_label(UiElementKind kind) noexcept;
// Rows top/middle/bottom/stretch x columns left/centre/right/stretch, like a 4x4 anchor picker.
enum class UiAnchorPreset : std::uint8_t {
    TopLeft, Top, TopRight, TopStretch,
    Left, Center, Right, MiddleStretch,
    BottomLeft, Bottom, BottomRight, BottomStretch,
    StretchLeft, StretchCenter, StretchRight, StretchAll
};
[[nodiscard]] const char* ui_anchor_preset_label(UiAnchorPreset preset) noexcept;
// Anchor min/max and pivot of a preset.
void ui_anchor_preset_values(UiAnchorPreset preset, math::Vec2& anchor_min, math::Vec2& anchor_max, math::Vec2& pivot) noexcept;
// UI Editor arrange tools: edges or centres to line up, the axis to space evenly, sizes to copy.
enum class UiAlign : std::uint8_t { Left, CenterX, Right, Top, CenterY, Bottom };
enum class UiDistribute : std::uint8_t { Horizontal, Vertical };
enum class UiMatchSize : std::uint8_t { Width, Height, Both };
[[nodiscard]] const char* ui_align_label(UiAlign align) noexcept;
struct UiPreviewSize {
    const char* name;
    std::uint32_t width, height;
};
// Screen sizes the UI Editor previews (desktop, ultrawide, phones, tablet).
[[nodiscard]] const std::vector<UiPreviewSize>& ui_preview_sizes();

// Lessons: build a small game step by step in a new scene; steps watch the scene and tick off.
enum class Lesson : std::uint8_t { None, First2D, First3D };
[[nodiscard]] std::size_t lesson_step_count() noexcept;
[[nodiscard]] const char* lesson_step_title(std::size_t i) noexcept;

// Inspector > "Make it a...": ready-made roles built from Behaviours (Editor::make_role).
enum class Role : std::uint8_t {
    Player, Enemy, Coin, Hazard, Checkpoint, Goal, MovingPlatform, Key, Door, Sign, JumpPad, Switch, Talker,
    FirstPersonPlayer, Flashlight, FlickeringLight, Battery, Scare // ADR-0343
};
[[nodiscard]] const char* role_label(Role r) noexcept;

// Command palette entry (Ctrl+Shift+P): every menu action, window toggle, scene, asset and entity.
struct EditorCommand {
    std::string name;     // "View: Toggle Profiler", "Open Scene: scenes/main.vscene", "Select: Player"
    std::string shortcut; // display only
    bool enabled{true};
    std::function<void()> run;
};

// Fuzzy subsequence score of `query` in `text` (case-insensitive); -1 when it does not match.
// Higher is better: consecutive characters and word starts score more, shorter texts win ties.
[[nodiscard]] int fuzzy_match_score(std::string_view query, std::string_view text) noexcept;

// Multi-entity edits: applies the difference between `before` and `after` (component JSON) to
// `target`, field by field (vector elements individually); added/removed keys are added/removed.
[[nodiscard]] json::Value merge_edit(const json::Value& before, const json::Value& after, const json::Value& target);

struct EditorClient; // an in-editor player of a hosted session (editor_clients.cpp)

// The 3D viewport's projection (ADR-0954): the orbiting perspective camera or one of the six
// orthographic views along the world axes, as in Unreal's and Unity's viewport menus.
enum class ViewportView : std::uint8_t { Perspective, Top, Bottom, Front, Back, Left, Right, Count };
[[nodiscard]] const char* viewport_view_name(ViewportView v) noexcept;
// World direction the view looks along (Perspective: none, returns zero).
[[nodiscard]] math::Vec3 viewport_view_direction(ViewportView v) noexcept;
inline constexpr int kCameraSpeedSteps = 8; // Unreal's 1..8 camera speed scale

struct EditorCamera {
    math::Vec3 target{0, 0.5f, 0};
    float distance{10.0f};
    float yaw{0.6f};    // radians
    float pitch{-0.45f};
    // 2D: position/zoom/rotation; pixels_per_unit is derived from the viewport height so the
    // view always spans `view_height` world units at zoom 1 (matching orthographic cameras).
    render::Camera2D cam2d{{0, 0}, 1.0f, 0.0f, 1.0f};
    float view_height{10.0f};
    ViewportView view{ViewportView::Perspective};
    int speed{4}; // 1..kCameraSpeedSteps: fly speed multiplier 0.125x .. 16x (4 = 1x)
    [[nodiscard]] bool orthographic() const noexcept { return view != ViewportView::Perspective; }
    [[nodiscard]] float speed_scale() const noexcept;
    [[nodiscard]] render::Camera3D camera3d() const;
    [[nodiscard]] render::Camera2D camera2d(float viewport_height) const;
};

// Assets panel search (ADR-0591): `l:name` / `label:name` terms must all be labels of the asset;
// the remaining words, joined by single spaces, must appear in its path, type or one of its labels.
struct AssetQuery {
    std::vector<std::string> labels;     // normalised
    std::vector<std::string> bad_labels; // `l:` terms that are not valid labels (match nothing)
    std::string text;
};
[[nodiscard]] AssetQuery parse_asset_query(std::string_view text);
[[nodiscard]] bool asset_matches_query(const assets::AssetRecord& r, const AssetQuery& q, std::string_view kind_label);

// A saved Assets panel search: text, folder and type (kind -1 = all types).
struct SavedAssetSearch {
    std::string name, search, folder;
    int kind{-1};
};

// Where Editor::import_terrain_heightmap reads its image from (ADR-1278).
struct TerrainHeightmapSource {
    std::uint32_t raw_width{0}; // row length of a non-square raw file (0 = square)
    bool tile_set{false};       // join every tile next to the picked file (name_x0_y0 style names)
    bool shared_edges{true};    // tiles repeat their neighbour's edge row/column
};

struct CharacterSaveRequest; // character_save.hpp (ADR-2664)
struct CharacterSaveJob;

class Editor {
public:
    [[nodiscard]] static Result<std::unique_ptr<Editor>> create(render::GpuContext& gpu, ui::UiContext& ui,
                                                                platform::Platform* platform, platform::Window* window,
                                                                const EditorOptions& options = {});
    ~Editor();
    Editor(const Editor&) = delete;
    Editor& operator=(const Editor&) = delete;

    // ---- per-frame ----
    // Builds the UI (between UiContext::new_frame and prepare) and advances play mode.
    void frame(float dt);
    // Renders scene viewports into their textures. Call after frame(), outside render passes.
    [[nodiscard]] Status render(rhi::CommandBuffer& cmd);
    // Asks to close the editor (window close). Returns true when it may close now; otherwise a
    // save-changes prompt is shown and quit_confirmed() becomes true once resolved.
    bool request_quit();
    [[nodiscard]] bool quit_confirmed() const noexcept { return quit_confirmed_; }

    // ---- script debugger in play mode (ADR-0106) ----
    // A breakpoint stops the game inside the script call that hit it. The Studio keeps drawing
    // and presenting frames from inside that stop through the frame pump the application
    // installs: `suspend` ends the UI frame that was being built, `frame` runs one complete UI
    // frame (events, UI, render, present; false when the app must quit), and `resume` begins a
    // new UI frame for the rest of the interrupted one. While stopped, frame() does not advance
    // play mode. Without a pump (headless), a stop resumes at once.
    struct FramePump {
        std::function<void()> suspend;
        std::function<bool()> frame;
        std::function<void()> resume;
    };
    void set_frame_pump(FramePump pump) { frame_pump_ = std::move(pump); }
    // Breakpoints by script path (assets-relative, e.g. "scripts/player.luau"); kept in the
    // project's .gamut/breakpoints.json and applied to every play session, also while playing.
    void set_breakpoints(const std::string& path, std::vector<script::SourceBreakpoint> breakpoints);
    // Adds or removes the breakpoint at `line`; returns true when one is now set there.
    bool toggle_breakpoint(const std::string& path, int line);
    [[nodiscard]] const std::map<std::string, std::vector<script::SourceBreakpoint>>& breakpoints() const noexcept {
        return breakpoints_;
    }
    // Where a play-session breakpoint ended up (moved to a line with code once loaded).
    [[nodiscard]] std::vector<script::BreakpointState> breakpoint_states(const std::string& path) const;
    void set_break_on_error(bool enabled);
    [[nodiscard]] bool break_on_error() const noexcept { return break_on_error_; }
    // The current stop (null while running). Valid until the stop is resumed.
    [[nodiscard]] script::DebugStop* debug_stop() noexcept { return debug_stop_; }
    [[nodiscard]] bool debug_stopped() const noexcept { return debug_stop_ != nullptr; }
    // Resumes the current stop (the frame pump returns to the game after the frame).
    void debug_resume(script::StepAction action) noexcept;
    // Stops at the next script line that runs.
    void debug_pause();
    [[nodiscard]] std::uint64_t debug_stops() const noexcept { return debug_stop_count_; }
    // The source shown in the Script Debugger panel (follows stops).
    void show_script_source(const std::string& path, int line = 0);

    // ---- projects ----
    [[nodiscard]] Status open_project(const fs::Path& path);
    [[nodiscard]] Status create_project(const fs::Path& directory, std::string_view name, std::string_view template_id,
                                        const project::TemplateOptions& options = {});
    void close_project();
    [[nodiscard]] bool has_project() const noexcept { return project_.has_value(); }
    [[nodiscard]] project::Project* project() noexcept { return project_ ? &*project_ : nullptr; }
    [[nodiscard]] assets::AssetDatabase* assets() noexcept { return db_.get(); }
    // Re-reads the project's assets and queues every importable one on the background import
    // queue (ADR-0189); returns at once. Finished imports are swapped into the viewport as they
    // complete (see poll_imports) and listed in the Import Queue panel.
    [[nodiscard]] Status reimport_assets();
    // The background import queue of the open project (null without a project or in safe mode).
    [[nodiscard]] assets::ImportQueue* import_queue() noexcept { return imports_.get(); }
    // Blocks until the queue is idle (or the timeout passes), then applies the finished imports.
    // For tests and command-line flows; the Studio itself never waits. True when idle.
    bool wait_for_imports(std::chrono::milliseconds timeout = std::chrono::minutes(10));
    // Applies imports that finished since the last call: evicts stale GPU copies, thumbnails and
    // collider meshes, reports failures, and summarises a batch when the queue goes idle. Called
    // every frame; returns how many finished items were handled.
    std::size_t poll_imports();

    // ---- native plugins (ADR-0192, docs/PLUGINS.md) ----
    // Plugins whose manifest targets "editor" load when a project opens (not in safe mode) and can
    // add Studio commands; Play loads the "player" plugins fresh, like `gamut run`, and the
    // editor ones are unloaded for the duration (one copy of a library at a time). Rescans the
    // manifests and reloads the editor plugins (picks up rebuilt libraries); no-op while playing.
    void reload_plugins();
    void unload_plugins(); // unloads the editor plugins (e.g. so a rebuild can replace a locked .dll)
    // Automatic hot reload (ADR-0707): while editing, a settled change to a plugin manifest or
    // library under plugins/ reloads the editor plugins. Libraries load from shadow copies in
    // .gamut/cache/plugins, so rebuilding a loaded plugin is safe. Called from the editor's
    // once-a-second poll with a monotonic clock in seconds; returns true when it reloaded.
    bool check_plugin_changes(double now_seconds);
    void set_auto_reload_plugins(bool on) noexcept { auto_reload_plugins_ = on; }
    [[nodiscard]] bool auto_reload_plugins() const noexcept { return auto_reload_plugins_; }
    [[nodiscard]] plugin::PluginManager* editor_plugins() noexcept { return editor_plugins_.get(); }
    // How many times the editor plugins have been (re)loaded this session. Use this, not the
    // manager's address, to tell a reload happened: a new manager can reuse the freed block.
    [[nodiscard]] std::uint64_t editor_plugin_generation() const noexcept { return editor_plugin_generation_; }
    [[nodiscard]] plugin::PluginManager* play_plugins() noexcept { return play_plugins_.get(); }
    [[nodiscard]] const std::vector<plugin::Manifest>& plugin_manifests() const noexcept { return plugin_manifests_; }
    // Plugin states from the last Play session (kept after Stop for the Plugins panel).
    [[nodiscard]] const std::vector<plugin::PluginStatus>& play_plugin_statuses() const noexcept { return play_plugin_statuses_; }
    // Runs a Studio command ("<plugin>.<name>") on the open scene as one undo step (nothing is
    // recorded when it changes nothing). Refused during Play.
    Status run_plugin_command(std::string_view id);
    // ---- Studio extensions from plugins (gamut.editor.2, ADR-0966) ----
    // The gamut.ui.1 table Studio serves to editor plugins (nullptr for other names).
    [[nodiscard]] static const void* plugin_ui_interface(std::string_view name) noexcept;
    // Panels registered by loaded editor plugins; open ones draw as windows (Plugins menu).
    [[nodiscard]] std::vector<plugin::PanelInfo> plugin_panels() const;
    void set_plugin_panel_open(std::string_view id, bool open);
    [[nodiscard]] bool plugin_panel_open(std::string_view id) const;
    // Plugin panel windows drawn so far (tests).
    [[nodiscard]] std::size_t plugin_panel_draws() const noexcept { return plugin_panel_draws_; }
    // Replaces a plugin component's data on `e` as one undo step.
    Status set_plugin_component(scene::Entity e, std::string_view component, json::Value data);
    // Removes a plugin (or unknown) component from `e` as one undo step.
    bool remove_plugin_component(scene::Entity e, std::string_view component);
    // Fills the gizmo lines plugins draw for the selected entities; returns the line count.
    std::size_t collect_plugin_gizmo_lines(scene::Scene& s);
    [[nodiscard]] const std::vector<physics::DebugLine>& plugin_gizmo_lines() const noexcept { return plugin_gizmo_scratch_; }
    // Draggable plugin handles (ADR-1071): points that gamut.editor.2 gizmos expose with
    // handle_point, collected with the gizmo lines. `local` is the key's value in entity space.
    struct PluginHandle {
        Uuid entity;
        std::string component, key;
        math::Vec3 local, world;
        math::Vec4 color;
    };
    [[nodiscard]] const std::vector<PluginHandle>& plugin_handles() const noexcept { return plugin_handles_; }
    // Viewport pointer API (tests, tools): press picks the handle under `pixel` (viewport pixels)
    // and starts a drag on the horizontal plane through it (`vertical`: facing the camera); drag
    // moves it, writing the key live; release records one undo step when it moved; cancel puts
    // it back. press is false when no handle is under the pointer.
    bool plugin_handle_press(math::Vec2 pixel, math::Vec2 size, bool vertical = false);
    void plugin_handle_drag(math::Vec2 pixel, math::Vec2 size);
    bool plugin_handle_release();
    void plugin_handle_cancel();
    [[nodiscard]] bool plugin_handle_dragging() const noexcept { return plugin_handle_drag_.has_value(); }
    // Writes "enabled" into the plugin's manifest and reloads.
    Status set_plugin_enabled(std::string_view name, bool enabled);
    // Creates plugins/<name> from the C template (plugin::scaffold) and rescans.
    Status create_plugin(std::string_view name);
    // Copies files (or whole folders) from anywhere on disk into the project's assets and imports
    // them: what dropping files on the Studio window and Assets > Import do. Files go to the folder
    // selected in the Assets panel, else to a folder for their type (images -> textures/, models ->
    // models/, sounds -> audio/, scripts -> scripts/ ...); a glTF's .bin and textures come along;
    // names that exist get " 2", " 3"... Unknown types are skipped with a reason.
    struct ImportedFiles {
        std::vector<std::string> added;   // asset paths, e.g. "models/robot.glb"
        std::vector<std::string> skipped; // plain-language reasons, one per skipped item
    };
    ImportedFiles import_files(const std::vector<std::filesystem::path>& sources);
    void open_import_dialog(); // native multi-file picker, then import_files
    // Hot reload: re-imports textures/models changed on disk and swaps them in the viewport and
    // a running play session, reloads changed audio clips, and notifies about files that need a
    // restart. Polled about once a second from frame(); returns the number of assets reloaded.
    std::size_t check_asset_changes();
    // The frame loop's scan (ADR-2612): like check_asset_changes, but stale textures and models go
    // to the background import queue (when there is one) and are swapped in by poll_imports once
    // cooked, so an outside edit never cooks on the main thread. Returns the assets reloaded now.
    std::size_t poll_asset_changes();
    // Swaps re-imported assets into the viewport, previews and a running play session exactly as
    // a change on disk would (check_asset_changes calls it); returns the number of assets reloaded.
    std::size_t apply_asset_changes(const runtime::HotReloadReport& changes);
    // Viewport/play rendering quality. Changing it updates the project's `rendering.quality` and
    // saves the project file, so `gamut run` and exported games use the same tier.
    [[nodiscard]] render::QualityTier quality() const noexcept { return quality_; }
    [[nodiscard]] Status set_quality(render::QualityTier tier);
    // "Auto" quality (ADR-0953): the tier is picked from this machine's GPU and RAM, as the
    // player does; the project stores "auto" so each player machine picks its own.
    [[nodiscard]] Status set_quality_auto();
    // This session only, not saved to the project (gamut_editor --quality, screenshots).
    void override_quality(render::QualityTier tier) {
        quality_ = tier;
        quality_auto_ = false;
        apply_quality();
    }
    [[nodiscard]] bool quality_auto() const noexcept { return quality_auto_; }
    [[nodiscard]] std::string quality_label() const;
    [[nodiscard]] render::QualityTier auto_quality_tier() const;
    // Shipped-texture preview (rendering.preview_textures, ADR-0501): "off" or
    // "desktop". Anything else than off makes the viewport, thumbnails and play mode sample the
    // textures an export for that target ships (assets::ShippedTextures), so visuals and GPU
    // texture memory match the exported game. Saved in the project; textures reload.
    [[nodiscard]] const std::string& texture_preview() const noexcept { return texture_preview_; }
    [[nodiscard]] Status set_texture_preview(std::string_view target);
    // The active preview (null when off): its stats count the textures re-encoded or reused.
    [[nodiscard]] const assets::ShippedTextures* shipped_textures() const noexcept { return shipped_.get(); }
    // The viewport's GPU asset cache (tests read its load statistics).
    [[nodiscard]] runtime::GpuAssetCache* asset_cache() noexcept { return cache_.get(); }
    // Viewport debug view (View > Overdraw): editor-only, never saved to the project.
    [[nodiscard]] render::DebugView debug_view() const noexcept { return debug_view_; }
    void set_debug_view(render::DebugView view);
    // Path-traced reference view (ADR-2431): the 3D viewport shows the edited scene through the
    // GPU path tracer from the editor camera, refining over frames. Edit mode, perspective only;
    // no gizmos or overlays. Editor only, never saved.
    static constexpr std::uint32_t kReferenceMaxSamples = 1024;
    static constexpr std::uint32_t kReferenceSamplesPerFrame = 1;
    [[nodiscard]] bool reference_view() const noexcept { return reference_view_; }
    void set_reference_view(bool on);
    [[nodiscard]] std::uint32_t reference_view_samples() const noexcept;
    [[nodiscard]] const std::string& reference_view_status() const noexcept; // "" while tracing
    // Denoise the Path Traced view (ADR-2443, on by default): the variance-guided filter of
    // ADR-2433 over first-hit AOVs, refreshed at 4, 8 ... 64 samples and every 64 after;
    // below 4 samples (while the camera moves) the raw image is shown, so orbiting costs no CPU.
    [[nodiscard]] bool reference_view_denoise() const noexcept { return reference_denoise_; }
    void set_reference_view_denoise(bool on);
    // Samples of the image currently shown, and whether it was denoised.
    [[nodiscard]] std::uint32_t reference_view_shown_samples() const noexcept;
    [[nodiscard]] bool reference_view_shown_denoised() const noexcept;
    [[nodiscard]] static constexpr bool reference_denoise_due(std::uint32_t samples) noexcept {
        return samples >= 4 && (samples % 64 == 0 || (samples < 64 && (samples & (samples - 1)) == 0));
    }
    // Texels per metre the Texel Density view shows green (ADR-1061; 1..16384, a Studio preference).
    void set_texel_density_target(float texels_per_metre);
    [[nodiscard]] float texel_density_target() const noexcept { return texel_density_target_; }
    // The viewport renderer's current settings (quality tier, debug view, ...).
    [[nodiscard]] const render::RenderSettings& viewport_render_settings() const;
    // Perspective or an orthographic Top/Front/... view (ADR-0954). Editor only, never saved.
    void set_viewport_view(ViewportView view);
    [[nodiscard]] ViewportView viewport_view() const noexcept { return camera_.view; }
    // ---- extra viewports and Quad View (ADR-1065, extra_viewports.cpp) ----
    // Up to three more views of the scene, each with its own editor camera, shown as panels
    // "Viewport 2".."Viewport 4". Quad View opens all three as Top, Front and Right and docks
    // them around the main viewport. Remembered per project in .gamut/viewports.json.
    static constexpr int kExtraViewports = 3;
    void set_extra_viewport_open(int index, bool open);
    [[nodiscard]] bool extra_viewport_open(int index) const noexcept;
    [[nodiscard]] int extra_viewports_open() const noexcept;
    void set_extra_viewport_view(int index, ViewportView view);
    [[nodiscard]] ViewportView extra_viewport_view(int index) const noexcept;
    [[nodiscard]] const EditorCamera* extra_viewport_camera(int index) const noexcept;
    void set_extra_viewport_camera(int index, const EditorCamera& camera);
    void set_quad_view(bool on);
    [[nodiscard]] bool quad_view() const noexcept;
    // Points the view at the main camera's focus (perspective views also copy angle and zoom).
    void match_extra_viewport_to_main(int index);
    void frame_selected_in_extra_viewport(int index);
    // Entity under `pixel` (panel pixels from the top-left) of a `size` view seen by that camera.
    [[nodiscard]] scene::Entity pick_in_extra_viewport(int index, math::Vec2 pixel, math::Vec2 size);
    // Where a world point lands in extra view `index` (pixels from its image's top-left) and the
    // image's screen rectangle {x, y, w, h} from the last frame it was drawn (ADR-1514).
    [[nodiscard]] std::optional<math::Vec2> extra_viewport_project(int index, math::Vec3 world, math::Vec2 size);
    [[nodiscard]] std::optional<std::array<float, 4>> extra_viewport_screen_rect(int index) const noexcept;
    // Selects what lies inside the rectangle from `a` to `b` (pixels in a `size` view) as seen by
    // extra view `index`, as a left drag there does (ADR-1516). Returns how many were added.
    std::size_t box_select_in_extra_viewport(int index, math::Vec2 a, math::Vec2 b, math::Vec2 size, bool additive);
    // Fixes the render size (headless tests); 0 x 0 follows the panel again.
    void set_extra_viewport_size(int index, std::uint32_t w, std::uint32_t h);
    // The last rendered frame (null before the first render).
    [[nodiscard]] rhi::TextureHandle extra_viewport_texture(int index) const noexcept;
    [[nodiscard]] std::uint64_t extra_viewport_renders(int index) const noexcept;
    [[nodiscard]] const EditorCamera& editor_camera() const noexcept { return camera_; }
    // Layer counts of the last viewport frame drawn with the overdraw view (waits for the GPU).
    [[nodiscard]] Result<render::OverdrawStats> read_overdraw();
    [[nodiscard]] const render::SceneStats& render_stats() const;
    // Project input actions (Edit > Input Actions). set_input_map validates the map (syntax,
    // duplicate names, unknown keys), saves `gamut.project` and applies it to a running play
    // session; on error nothing changes.
    [[nodiscard]] const gameplay::InputMap* input_map() const noexcept;
    [[nodiscard]] Status set_input_map(gameplay::InputMap map);
    void set_show_input_actions(bool show) noexcept { show_input_actions_ = show; }
    [[nodiscard]] bool show_input_actions() const noexcept { return show_input_actions_; }
    // "Press a control to bind": the next key (except Escape, which cancels), right/middle mouse
    // button, gamepad button or stick/trigger push is added to `action` (its negative side when
    // `negative`). The editor polls its own input each frame; capture_from() feeds a source directly.
    void begin_binding_capture(std::string action, bool negative = false);
    void cancel_binding_capture() noexcept { capture_action_.clear(); }
    [[nodiscard]] bool capturing_binding() const noexcept { return !capture_action_.empty(); }
    // Returns true when a control was captured (or the capture was cancelled with Escape).
    bool capture_from(const gameplay::InputSource& input);

    // ---- scenes ----
    // Scenes opened or saved in this project, newest first, at most 10 (ADR-1214); kept in the
    // project's .gamut/workspace.json for File > Open Recent and the command search.
    [[nodiscard]] const std::vector<std::string>& recent_scenes() const noexcept { return recent_scenes_; }
    // Opens a scene from the menus: with unsaved scene edits it asks Save / Don't Save / Cancel
    // first (true when it is waiting for that answer).
    bool request_open_scene(std::string path);
    [[nodiscard]] bool open_scene_pending() const noexcept { return pending_action_ == Pending::OpenScene; }
    [[nodiscard]] Status open_scene(std::string_view relative_path);
    [[nodiscard]] Status save_scene();
    // ---- collaboration (ADR-2607): edit this scene together with others, live ----
    // Shares the open scene: the invite (collab_invite(), also copied to the clipboard) is all
    // a teammate needs. Every edit anyone makes from then on reaches everyone.
    [[nodiscard]] Status collab_share();
    // Joins a shared scene from an invite; the open scene is replaced by the host's (save it
    // first: joining refuses while it has unsaved changes unless `discard_unsaved`).
    [[nodiscard]] Status collab_join(std::string_view invite, bool discard_unsaved = false);
    // Stops sharing (everyone is told) or leaves; the scene stays open as it is.
    void collab_leave();
    [[nodiscard]] collab::Session* collab_session() noexcept { return collab_.get(); }
    [[nodiscard]] bool in_collab_session() const noexcept { return collab_ != nullptr; }
    [[nodiscard]] std::string collab_invite() const { return collab_ && collab_->is_host() ? collab_->invite() : std::string(); }
    // The name others see (defaults to the computer's user name).
    void set_collab_name(std::string name);
    [[nodiscard]] const std::string& collab_name() const noexcept { return collab_name_; }
    void set_show_collaboration(bool show) noexcept { show_collab_ = show; }
    [[nodiscard]] bool show_collaboration() const noexcept { return show_collab_; }
    // Sends and receives session traffic and applies others' edits; frame() calls it, headless
    // tests may call it between frames.
    void update_collab();
    // Recent session activity, newest last ("Ana: Move Crate", "Ben joined").
    [[nodiscard]] const std::vector<std::string>& collab_activity() const noexcept { return collab_log_; }
    [[nodiscard]] Status save_scene_as(std::string_view relative_path);
    void new_scene();
    [[nodiscard]] const std::string& scene_path() const noexcept { return scene_path_; }
    [[nodiscard]] bool dirty() const noexcept { return undo_.dirty(); }
    // Everything open with edits not on disk (ADR-1266), as labels for the Quit / Close Project
    // prompt: the scene or prefab being edited, the scene set aside while a prefab is open,
    // modified scripts, and the graph, sequence, data table, curve, controller and behaviour
    // tree editors. Empty when nothing would be lost.
    [[nodiscard]] std::vector<std::string> unsaved_documents() const;
    [[nodiscard]] bool has_unsaved_work() const { return !unsaved_documents().empty(); }
    // Saves every entry of unsaved_documents(). In prefab mode the prefab is saved and closed
    // so the scene set aside can be saved too. Stops at the first failure.
    Status save_unsaved_documents();
    // Scene being edited, or the play copy while playing.
    // Script host of the current play session (null while editing).
    [[nodiscard]] const script::ScriptHost* play_scripts() const noexcept { return play_scripts_.get(); }
    [[nodiscard]] const physics::PhysicsWorld* play_physics() const noexcept { return play_physics_.get(); }
    [[nodiscard]] const navigation::NavigationSystem* play_navigation() const noexcept { return play_navigation_.get(); }
    [[nodiscard]] ai::AiSystem* play_ai() noexcept { return play_ai_.get(); }
    [[nodiscard]] sequencer::SequencerSystem* play_sequencer() noexcept { return play_sequencer_.get(); }
    // View > AI Debug: perception cones and targets in the viewport and the AI Debugger window
    // (behaviour tree state and blackboard of the selected entity) during play.
    void set_show_ai(bool show) noexcept { show_ai_ = show; }
    [[nodiscard]] bool show_ai() const noexcept { return show_ai_; }
    // Text form of the AI Debugger for an entity of the play scene (tree header, one line per node
    // with its last status, then "bb key = value" lines); empty while editing.
    [[nodiscard]] std::vector<std::string> ai_debug_lines(scene::Entity e);
    // View > Animation: the selected Animator's controller — state, cross-fade, clip weights and
    // parameter controls. In play it reads and drives the live session; while editing, a preview
    // runs the controller on one character in place and restores its pose when it ends (also on
    // save, play, autosave skip and scene change).
    void set_show_animation(bool show) noexcept { show_animation_ = show; }
    [[nodiscard]] bool show_animation() const noexcept { return show_animation_; }
    // Particle effect preview in edit mode (ADR-0484), like Unity's Particle Effect overlay and
    // Godot's emitting preview: the selected effect simulates in the viewport without pressing
    // Play. The effect is the selection's subtree, widened to the highest ancestor whose other
    // descendants are all effect parts (emitters, force fields, lights), so selecting any layer of
    // a preset previews the whole preset. All previews every emitter in the scene. Preview state
    // is never saved (it is not a serialized component) and is cleared before Play.
    enum class EffectPreview : std::uint8_t { Off, Selected, All };
    void set_effect_preview(EffectPreview mode);
    [[nodiscard]] EffectPreview effect_preview() const noexcept { return effect_preview_mode_; }
    void set_effect_preview_paused(bool paused) noexcept { effect_preview_paused_ = paused; }
    [[nodiscard]] bool effect_preview_paused() const noexcept { return effect_preview_paused_; }
    void set_effect_preview_speed(float speed) noexcept;
    [[nodiscard]] float effect_preview_speed() const noexcept { return effect_preview_speed_; }
    // Kills the previewed particles and starts the effect over (one-shot effects replay).
    void restart_effect_preview();
    // Scrub the preview to `seconds` after its start (ADR-0485). Seeking forward simulates on from
    // the current frame; seeking back restarts from a fresh, deterministically seeded state, so the
    // same time always shows the same particles. Seeking pauses the preview.
    void seek_effect_preview(float seconds);
    // Length of the scrub range: the longest start delay + cycle + particle life of the previewed
    // emitters (endless emitters count 2 s of emission), clamped to [1, 60] seconds.
    [[nodiscard]] float effect_preview_span();
    // Root entity of the effect being previewed (null when the selection holds no emitter).
    [[nodiscard]] scene::Entity effect_preview_root();
    // Fires one burst from every previewed emitter (emitters with Emitting off are started by
    // gameplay, so they show nothing until then); returns the particles queued.
    std::uint32_t emit_effect_preview();
    [[nodiscard]] bool effect_preview_has_idle_emitters(); // a previewed emitter has Emitting off
    // Seconds since the preview (re)started, and live particles in the last preview update.
    [[nodiscard]] float effect_preview_time() const noexcept { return effect_preview_time_; }
    [[nodiscard]] std::uint32_t effect_preview_particles() const noexcept;
    // Advances the preview by `dt` real seconds (called every frame; public for tests).
    void update_effect_preview(float dt);
    bool begin_animation_preview(scene::Entity e); // false without an Animator or while playing
    void end_animation_preview();
    [[nodiscard]] bool animation_previewing() const noexcept { return anim_backup_.has_value(); }
    [[nodiscard]] scene::Entity animation_preview_target();
    void set_animation_preview_paused(bool paused) noexcept { anim_preview_paused_ = paused; }
    // Clip scrubbing (ADR-0607): an Animation preview that poses one clip outside the controller,
    // paused at `time` seconds. `clip` empty keeps the Animator's clip (else the first one). False
    // without clips, an Animator or while playing. The Animator and pose are restored when the
    // preview ends.
    bool begin_clip_scrub(scene::Entity e, std::string_view clip = {});
    bool scrub_clip(std::string_view clip, float time);
    [[nodiscard]] bool clip_scrubbing() const noexcept { return anim_backup_.has_value() && anim_backup_->target == clip_scrub_for_; }
    // The system the Animation window reads: the play session's, else the edit preview's (or null).
    [[nodiscard]] animation::AnimationSystem* animation_inspected();
    bool set_animation_parameter(scene::Entity e, std::string_view name, float value);
    bool fire_animation_trigger(scene::Entity e, std::string_view name);
    // Runtime weight of a controller layer (Animation window Layers slider); not an edit.
    bool set_animation_layer_weight(scene::Entity e, std::string_view layer, float weight);
    bool enter_animation_state(scene::Entity e, std::string_view state);
    // Text form of the Animation window: "controller <path> state <S> time <t>", "fade from ...",
    // "weight <clip> <w>" and "param <name> <type> = <value>" lines; empty when nothing is inspected.
    [[nodiscard]] std::vector<std::string> animation_debug_lines(scene::Entity e);
    // Controller editor (controller_editor.cpp, ADR-0488): the Animation window's Edit tab works on
    // a copy of a .vanim. edit_controller applies `fn` to a copy and keeps it only when it
    // succeeds (one undo step); save_controller refuses a controller that would not load, writes
    // the file and reloads it in the preview and the play session.
    Status open_controller(std::string_view asset_path);
    // Shows the Animation window on its Edit tab (Inspect when `edit` is false) next frame.
    void show_animation_tab(bool edit) {
        show_panel(Panel::Animation);
        anim_tab_request_ = edit ? 2 : 1;
    }
    [[nodiscard]] bool animation_edit_tab_drawn() const noexcept { return anim_edit_tab_drawn_; }
    // Clip markers the controller editor's Events section listed last frame (ADR-0579).
    [[nodiscard]] std::size_t controller_events_drawn() const noexcept { return ctrl_events_drawn_; }
    // Writes a new controller (one empty "Idle" state), points the Animator on `e` at it (an
    // undoable edit) and opens it. `relative_path` defaults to anim/<entity name>.vanim.
    Result<std::string> create_controller(scene::Entity e, std::string_view relative_path = {});
    // Retargeting (Animation window, ADR-1067): how the Animator's clip_source model's bones map
    // onto its model's bones (map_bones with the Animator's explicit bone_map). Morph-weight nodes
    // are left out. `problem` says why there is nothing to show (no model, no clip source, ...).
    struct RetargetView {
        std::string problem;
        std::string source_path;               // clip source model asset path
        std::vector<std::string> target, source; // bone names of the model and of the clip source
        std::vector<std::int32_t> map;         // per target bone: index into `source`, -1 unmapped
        std::vector<std::uint8_t> fixed;       // per target bone: set by the explicit bone map
        std::uint32_t mapped{0};
        std::uint32_t source_clips{0}, new_clips{0}; // clips of the source; of those, ones the model lacks
    };
    [[nodiscard]] RetargetView retarget_view(scene::Entity e);
    // Undoable Animator edits. A nil model clears the clip source. `source_bone` empty drops the
    // target bone's explicit entry (name matching applies again); a name the source lacks, such
    // as "-", leaves the target bone unmapped.
    Status set_clip_source(scene::Entity e, const Uuid& model);
    Status set_retarget_bone(scene::Entity e, std::string_view target_bone, std::string_view source_bone);
    Status clear_retarget_bone_map(scene::Entity e);
    // Clip keys (Animation window, ADR-1070): bone key layers on the clips of the Animator's clip
    // source (else its model), kept in that model's .meta clip list and baked on re-import. Edits
    // collect in a pending copy of the import settings until apply_clip_keys queues the re-import
    // (discard_clip_keys drops them). The view lists the model's imported clips and bones; `keys`
    // holds, per bone of `clip`, the times of the imported clip's own keys for the dopesheet.
    struct ClipKeysView {
        std::string problem;
        Uuid model;
        std::string model_path;
        std::vector<std::string> clips;
        std::vector<float> durations;
        std::vector<std::string> bones;
    };
    [[nodiscard]] ClipKeysView clip_keys_view(scene::Entity e);
    // Key times of `bone` in imported clip `clip` (translation and rotation channels, merged).
    [[nodiscard]] std::vector<float> clip_bone_key_times(scene::Entity e, std::string_view clip, std::string_view bone);
    Status set_clip_key(scene::Entity e, std::string_view clip, std::string_view bone, const assets::ClipLayerKey& key);
    Status remove_clip_key(scene::Entity e, std::string_view clip, std::string_view bone, float time);
    // The pending (else saved) layer of `bone` on `clip`; null when it has none.
    [[nodiscard]] const assets::ClipBoneLayer* clip_layer(scene::Entity e, std::string_view clip, std::string_view bone);
    [[nodiscard]] bool clip_keys_dirty() const noexcept { return clip_keys_edit_.has_value(); }
    Status apply_clip_keys();
    void discard_clip_keys() noexcept { clip_keys_edit_.reset(); }
    [[nodiscard]] animation::Controller* edited_controller() noexcept { return ctrl_doc_ ? &ctrl_doc_->c : nullptr; }
    [[nodiscard]] std::string edited_controller_path() const { return ctrl_doc_ ? ctrl_doc_->path : std::string(); }
    Status edit_controller(const std::function<Status(animation::Controller&)>& fn);
    bool undo_controller_edit();
    bool redo_controller_edit();
    // Which state machine the Edit tab shows: -1 the base layer, else a layer index.
    void select_controller_layer(std::int32_t layer) noexcept { ctrl_layer_ = layer; }
    [[nodiscard]] std::int32_t controller_layer() const noexcept { return ctrl_layer_; }
    [[nodiscard]] bool controller_dirty() const noexcept { return ctrl_doc_ && ctrl_doc_->dirty; }
    // The Edit tab's graph (ADR-0492): where a node was drawn last frame (state -1 = Any State),
    // whether a transition is being dragged out, and the link the graph makes (an any-state
    // transition starts with a condition on the first trigger or bool so it is valid).
    [[nodiscard]] std::optional<math::Vec4> controller_graph_node_screen(std::int32_t state) const {
        if (state < -1) return std::nullopt;
        const auto i = static_cast<std::size_t>(static_cast<std::int64_t>(state) + 1);
        if (i >= ctrl_graph_screen_.size()) return std::nullopt;
        return ctrl_graph_screen_[i];
    }
    [[nodiscard]] bool controller_graph_linking() const noexcept { return ctrl_link_from_ != -2; }
    void start_controller_link(std::int32_t from) noexcept { ctrl_link_from_ = from; }
    void frame_controller_graph() noexcept { ctrl_graph_fit_ = true; }
    [[nodiscard]] float controller_graph_zoom() const noexcept { return ctrl_graph_zoom_; }
    // Graph selection (ADR-0961): the states picked by click, Ctrl-click or a box drag on the
    // empty canvas (dragging any of them moves them all), and the transition picked by clicking
    // its line (-1 none). Delete removes the picked transition, else the picked states.
    // With snapping on, dropped nodes land on the 20-unit grid (holding Ctrl flips it).
    [[nodiscard]] const std::vector<std::int32_t>& controller_graph_selection() const noexcept { return ctrl_graph_sel_; }
    void set_controller_graph_selection(std::vector<std::int32_t> states);
    [[nodiscard]] std::int32_t controller_graph_selected_transition() const noexcept { return ctrl_graph_transition_; }
    void set_controller_graph_snap(bool on) noexcept { ctrl_graph_snap_ = on; }
    [[nodiscard]] bool controller_graph_snap() const noexcept { return ctrl_graph_snap_; }
    Status delete_controller_graph_selection();
    // Copy and paste of states (ADR-0985): Ctrl+C copies the picked states with the transitions
    // among them, Ctrl+V pastes them under the mouse (`at`, canvas units, is where the copied
    // group's top-left lands; none = 40 units right and down of the originals), Ctrl+D does both.
    // The clipboard lives in this Studio session and pastes into any controller or layer that has
    // the parameters the states use. The pasted states become the selection.
    Status copy_controller_graph_selection();
    Status paste_controller_states(std::optional<math::Vec2> at = std::nullopt);
    Status duplicate_controller_graph_selection();
    [[nodiscard]] std::size_t controller_clipboard_states() const noexcept { return ctrl_clipboard_.states.size(); }
    // The base-layer state the graph shows as playing ("" when nothing previews or plays it).
    [[nodiscard]] const std::string& controller_graph_live_state() const noexcept { return ctrl_live_state_; }
    Status link_controller_states(std::int32_t from, std::int32_t to);
    // Why the edited controller would not load ("" when it would).
    [[nodiscard]] std::string controller_problem() const;
    Status save_controller();
    void close_controller();
    // View > Navigation Mesh: draws the navmesh (built from static colliders) in the viewport.
    void set_show_navmesh(bool show) noexcept { show_navmesh_ = show; }
    // View > Traffic Lanes (ADR-1437): the lane graph of every TrafficNetwork, built from its
    // .vroads or grid while editing and the running graph (with live light colours) in Play.
    // traffic_overlay_lines() is what the viewport draws.
    void set_show_traffic(bool show) noexcept { show_traffic_ = show; }
    [[nodiscard]] bool show_traffic() const noexcept { return show_traffic_; }
    [[nodiscard]] const std::vector<navigation::DebugLine>& traffic_overlay_lines();
    // Show > Bounds (Unreal's Bounds show flag): the world-space box of every visible mesh, sprite
    // and tilemap. bounds_lines() is what the viewport draws (12 edges per object).
    void set_show_bounds(bool show) noexcept { show_bounds_ = show; }
    [[nodiscard]] bool show_bounds() const noexcept { return show_bounds_; }
    [[nodiscard]] std::size_t bounds_lines(std::vector<std::pair<math::Vec3, math::Vec3>>& out);
    // View > IK and Foot Placement: IK chains and targets, and (in play) foot probe rays, ground
    // points with normals and boxes around locked feet. The segments drawn this frame.
    void set_show_ik(bool show) noexcept { show_ik_ = show; }
    void set_show_bones(bool show) noexcept { show_bones_ = show; }
    void set_show_weights(bool show) noexcept { show_weights_ = show; }
    [[nodiscard]] std::vector<std::pair<math::Vec3, math::Vec3>> ik_overlay_lines();
    [[nodiscard]] const navigation::NavigationSystem* navmesh_preview() const noexcept { return edit_navigation_.get(); }
    // Audio engine for play sessions and clip preview (null if no engine could be created).
    audio::AudioEngine* audio();
    // Shared worker threads (physics), created on first use.
    jobs::JobSystem& workers();
    // The scene panels show and edit: the authored scene, or while playing the viewed peer's world.
    [[nodiscard]] scene::Scene& active_scene() noexcept;
    [[nodiscard]] scene::Scene& edit_scene() noexcept { return *scene_; }
    // The host's (or offline) play-mode world; null while editing.
    [[nodiscard]] scene::Scene* play_scene() noexcept { return play_scene_.get(); }

    // ---- editing (all undoable while editing; direct while playing) ----
    scene::Entity create_entity(Primitive kind, scene::Entity parent = scene::kNullEntity);
    // A road drawn as a spline (ADR-1710): an entity with a Spline and a TrafficRoad, 80 m long
    // and running away from the camera, below the selected TrafficNetwork (or the one the
    // selection is inside, or the scene's first), or a new one when there is none. One undo step.
    scene::Entity create_traffic_road();
    void delete_selected();
    // Ctrl+D. Repeat duplicate (ADR-1255): duplicating the copies the last Duplicate made, after
    // moving them all by one local offset, offsets the new copies by it too (rows and stairs).
    void duplicate_selected();
    // Edit > Group (ADR-1210), Unity's Create Empty Parent: puts the selected objects under a new
    // empty "Group" at their average position, keeping where they are in the world, in one undo
    // step, and selects the group. Selected descendants of selected objects move with them. The
    // group goes where the first selected object was when they share a parent, else at the root.
    scene::Entity group_selected();
    bool reparent(scene::Entity e, scene::Entity new_parent, scene::Entity before = scene::kNullEntity);
    void rename(scene::Entity e, std::string name);
    // Inline rename in the Hierarchy (ADR-1261): F2 with one object selected and the Hierarchy
    // focused turns its row into a text field (several selected: the batch Rename dialog). Enter
    // or clicking away commits as one "Rename" undo step; Escape cancels.
    void begin_inline_rename(scene::Entity e);
    [[nodiscard]] bool inline_renaming() const noexcept { return !inline_rename_id_.is_nil(); }
    [[nodiscard]] std::string& inline_rename_text() noexcept { return inline_rename_buf_; }
    void commit_inline_rename();
    void cancel_inline_rename() noexcept { inline_rename_id_ = {}; }
    // Batch rename (ADR-1242; Blender's Ctrl+F2, Unreal's Bulk Rename): renames every selected entity
    // in hierarchy order as one undo step. Each old name first has `find` replaced by `replace`
    // (every occurrence, case-sensitive; empty `find` skips it), then `pattern` builds the new name:
    // `{name}` is that result, a run of `#` is the counter padded to the run's length ("Crate_##"
    // gives Crate_01, Crate_02...), and `{n}` is the counter unpadded. The counter starts at `start`
    // and grows by `step`. Returns how many names changed.
    // Since ADR-1453 `regex` reads `find` as an ECMAScript regular expression (`replace` may use
    // $1..$9 and $&; an invalid expression leaves names unchanged and batch_rename_check says
    // why), `match_case` off finds letters in either case, and `letter_case` changes the case of
    // `{name}` after the replace: lower, UPPER or Title (each word's first letter up, the rest
    // down; words split at spaces, `_`, `-` and `.`). Case changes and case-blind finding cover
    // ASCII letters.
    enum class RenameCase : std::uint8_t { Keep, Lower, Upper, Title };
    struct BatchRename {
        std::string pattern{"{name}"};
        std::string find, replace;
        int start{1}, step{1};
        bool regex{false};
        bool match_case{true};
        RenameCase letter_case{RenameCase::Keep};
    };
    [[nodiscard]] static std::string batch_rename_name(const BatchRename& r, std::string_view old_name, int index);
    [[nodiscard]] static Status batch_rename_check(const BatchRename& r);
    std::size_t rename_selected(const BatchRename& r);
    // The names rename_selected would give, in the same order (for the dialog's preview).
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> preview_rename_selected(const BatchRename& r,
                                                                                         std::size_t limit = 8);
    // Adds a model asset (glTF) as a new entity tree.
    scene::Entity instantiate_asset(const Uuid& asset);
    // An asset dropped on a viewport (ADR-1516, ADR-1517): a model or prefab is added where the
    // pointer is (`pixel` in a `size` view; `view` -1 is the main viewport, 0..2 an extra view).
    // In 3D its bounds rest on the mesh or terrain under the pointer, or on the ground plane
    // (y = 0) when nothing is hit; in 2D it goes to the pointer's world point. Without a pixel,
    // or when the pointer looks at the sky, it lands on the view's focus point. One undo step;
    // other asset kinds are ignored.
    scene::Entity drop_asset_in_viewport(const Uuid& asset, int view = -1, std::optional<math::Vec2> pixel = std::nullopt,
                                         math::Vec2 size = {});
    // Replaces every top-level selected object with an instance of model or prefab `asset` at the
    // same parent, Hierarchy position and local transform (ADR-1244). One undo step; the new
    // objects become the selection. Parts of another prefab instance are skipped. Returns how many.
    std::size_t replace_selected(const Uuid& asset);
    // ---- prefabs (undoable while editing; the prefab files themselves are not part of undo) ----
    // Saves `e`'s subtree as a prefab asset (default "prefabs/<name>.vprefab", made unique) and
    // turns `e` into an instance of it. Returns the new asset's UUID.
    Result<Uuid> create_prefab(scene::Entity e, std::string_view relative_path = {});
    // Adds an instance of a prefab asset at the camera target (or under `parent`).
    scene::Entity instantiate_prefab(const Uuid& asset, scene::Entity parent = scene::kNullEntity);
    // Writes a variant of prefab `base` (default "<base folder>/<base>_Variant.vprefab", made
    // unique): a prefab based on it whose own changes are overrides (ADR-0270). Returns its UUID.
    Result<Uuid> create_prefab_variant(const Uuid& base, std::string_view relative_path = {});
    // ---- materials (.vmat assets; file edits are saved directly and are not scene undo) ----
    // Writes a new material (default "materials/Material.vmat", made unique). Returns its UUID.
    Result<Uuid> create_material(std::string_view relative_path = {}, const assets::MaterialAsset& material = {});
    // Overwrites a material file and refreshes every renderer that uses it.
    Status save_material(const Uuid& asset, const assets::MaterialAsset& material);
    // Sets (or clears, with a nil UUID) the material of `e`'s MeshRenderer. Undoable.
    bool assign_material(scene::Entity e, const Uuid& material);
    // Creates a material from the selected mesh renderer's look, assigns it and opens the editor.
    void new_material_for_selection();
    // Writes a material that inherits every field from `parent` (default "<parent>_instance.vmat"
    // next to it, made unique). Returns its UUID.
    Result<Uuid> create_material_instance(const Uuid& parent, std::string_view relative_path = {});
    // ---- sprite sheets (.vsheet) ----
    // Writes a sheet slicing `texture` into columns x rows frames with a looping "default" clip of
    // every frame at `fps` (default "<texture>.vsheet" next to it, made unique). Returns its UUID.
    Result<Uuid> create_sprite_sheet(const Uuid& texture, std::uint32_t columns, std::uint32_t rows, float fps = 10.0f,
                                     std::string_view relative_path = {});
    // Packed atlases (ADR-0496). Packs `textures` (their source images) into one PNG at
    // `relative_png` (".png" added when missing; must not exist) plus a packed .vsheet beside it
    // whose frames are named after the texture file stems. Returns the sheet's UUID.
    Result<Uuid> pack_sprite_atlas(std::span<const Uuid> textures, std::string_view relative_png,
                                   const assets::AtlasPackOptions& options = {});
    // Re-packs a sheet written by pack_sprite_atlas from its frames' source textures with the
    // settings it was packed with, overwriting its atlas PNG; frame order, names, pivots and clips
    // are kept. Runs automatically when a source texture changes on disk (check_asset_changes).
    Status repack_sprite_atlas(const Uuid& sheet);
    // Studio-packed sheets with a frame copied from `texture`.
    [[nodiscard]] std::vector<Uuid> atlases_using(const Uuid& texture) const;
    // Every texture in `folder` (not sub-folders), by path, except atlases this packer wrote.
    [[nodiscard]] std::vector<Uuid> atlas_candidates(std::string_view folder) const;
    // Turns the Aseprite/TexturePacker JSON next to `texture` (same stem, or `json_relative`) into
    // a packed .vsheet for that texture (default "<texture>.vsheet", made unique). Returns its UUID.
    Result<Uuid> import_sprite_atlas(const Uuid& texture, std::string_view json_relative = {},
                                     const animation::AtlasImportOptions& options = {});
    // The JSON file import_sprite_atlas would read for `texture`, or empty when there is none.
    [[nodiscard]] std::string atlas_json_for(const Uuid& texture) const;
    // Writes a texture's import settings (.meta), re-imports it and refreshes the GPU cache.
    Status set_texture_import_settings(const Uuid& texture, const assets::TextureImportSettings& settings);
    // The same on the background import queue (ADR-2523), as queue_model_import_settings does for
    // models: the .meta is written at once, the texture cooks on a worker (block compression and
    // mipmaps of a large texture take seconds) and poll_imports swaps it in, or puts the previous
    // settings back when the import fails or is cancelled. Without a queue it imports in place.
    Status queue_texture_import_settings(const Uuid& texture, const assets::TextureImportSettings& settings);
    // Whether a queued settings change of this asset (model or texture) is still importing.
    [[nodiscard]] bool import_settings_pending(const Uuid& asset) const { return pending_model_settings_.contains(asset); }
    // True when the background import queue will import the asset: a queued settings change, or an
    // item queued or running. The hot reloader leaves such assets to the queue (ADR-2608).
    [[nodiscard]] bool import_pending_in_queue(const Uuid& asset) const;
    // Model import settings (ADR-0499): writes the model's .meta, re-imports it and swaps the
    // result into every scene instance, preview and play session (apply_asset_changes). On a
    // failed import the .meta keeps the previous settings and the previous cooked model stays.
    Status set_model_import_settings(const Uuid& model, const assets::ModelImportSettings& settings);
    // The same on the background import queue (ADR-0575): writes the .meta and returns at once;
    // the re-import runs on a worker and poll_imports swaps the result in. A failed or cancelled
    // import puts the previous settings back. Without a queue (safe mode) it imports in place.
    // Settings equal to the current ones do nothing and leave no pending import.
    Status queue_model_import_settings(const Uuid& model, const assets::ModelImportSettings& settings);
    // How a queued settings change ended, once poll_imports has seen it: an empty error means it
    // imported. Taking it forgets it. Nothing while it is still queued or running.
    struct ModelSettingsResult {
        bool ok{false};
        std::string error;
    };
    [[nodiscard]] std::optional<ModelSettingsResult> take_model_settings_result(const Uuid& model);
    // Several models at once (ADR-0576): the fields that differ between `original` and `edited`
    // are copied onto `target`; every other field, and the per-model clip list, corrective shapes
    // and skeleton migrations, stay as they are. Returns how many fields were copied.
    static std::size_t copy_changed_model_settings(const assets::ModelImportSettings& original,
                                                   const assets::ModelImportSettings& edited,
                                                   assets::ModelImportSettings& target);
    // Applies the changes from `original` to `edited` to each model in `targets` (queued like
    // queue_model_import_settings). Returns how many models were queued; non-models are skipped
    // and the first error is reported through `error` when given.
    std::size_t queue_model_import_changes(std::span<const Uuid> targets, const assets::ModelImportSettings& original,
                                           const assets::ModelImportSettings& edited, std::string* error = nullptr);
    [[nodiscard]] bool model_settings_pending(const Uuid& model) const { return pending_model_settings_.contains(model); }
    // What the current import of a model produced, for the import dialog and tests.
    struct ModelImportSummary {
        std::size_t meshes{0}, triangles{0}, lod_levels{0}, nodes{0}, skins{0}, animations{0};
        std::size_t textures{0}, lights{0}, cameras{0};
        math::Vec3 size{};             // rest-pose bounding box of every mesh, in metres
        std::uintmax_t cooked_bytes{0}; // the cooked file in the project cache
        std::vector<std::string> clip_names; // the imported clips (after the clip list), with
        std::vector<float> clip_durations;   // their lengths in seconds
    };
    [[nodiscard]] Result<ModelImportSummary> model_import_summary(const Uuid& model);
    // The same from any database on the project (the import dialog runs it on a worker thread
    // with a private one, so loading a large model does not stall Studio's frame, ADR-2609).
    [[nodiscard]] static Result<ModelImportSummary> summarize_model(assets::AssetDatabase& db, const Uuid& model);
    // The dialog's summary job is running (tests wait on it).
    [[nodiscard]] bool model_import_summary_loading() const { return import_model_summary_job_.valid(); }
    [[nodiscard]] const std::optional<ModelImportSummary>& model_import_dialog_summary() const { return import_model_summary_; }
    // Clip list (ADR-0574). The clips the model file itself holds, worked out from what an import
    // with `applied` produced: clips the list does not name pass through, and the list names the
    // rest. duration < 0 when only cut ranges of a clip were imported, so its length is unknown.
    struct FileClip {
        std::string name;
        float duration{-1.0f};
    };
    [[nodiscard]] static std::vector<FileClip> model_file_clips(const ModelImportSummary& imported,
                                                                std::span<const assets::ClipImportSettings> applied);
    // What would make an import with `list` fail or surprise, one line each (empty when fine).
    [[nodiscard]] static std::vector<std::string> clip_list_problems(std::span<const assets::ClipImportSettings> list,
                                                                     std::span<const FileClip> file);
    // Splits entry `index` at the middle of its range into two entries (the second named
    // "<name> 2", made unique). False when the range end is unknown or the index is out of range.
    static bool split_clip_entry(std::vector<assets::ClipImportSettings>& list, std::size_t index,
                                 std::span<const FileClip> file);
    // Opens the Model Import Settings dialog (Assets context menu > Import Settings...).
    bool open_model_import_settings(const Uuid& model);
    [[nodiscard]] bool model_import_settings_open() const noexcept { return !import_model_.is_nil(); }
    // Gives `e` a SpriteAnimator playing `sheet`'s first clip (adding a Sprite when missing). Undoable.
    bool assign_sprite_sheet(scene::Entity e, const Uuid& sheet);
    // ---- tilemaps (.vtileset; painting is undoable, one entry per stroke) ----
    // Writes a tile set slicing `texture` into columns x rows tiles, all with `collision` (default
    // "<texture>.vtileset" next to it, made unique). Returns its UUID.
    Result<Uuid> create_tileset(const Uuid& texture, std::uint32_t columns, std::uint32_t rows,
                                tilemap::TileCollision collision = tilemap::TileCollision::Solid,
                                std::string_view relative_path = {});
    // Tiled maps (ADR-2694): every .tmj under the assets folder, relative to it and sorted. They are
    // not assets themselves, so the asset browser does not list them; Assets > Import Tiled Map does.
    [[nodiscard]] std::vector<std::string> tiled_maps() const;
    // Runs assets::import_tiled_project_map on `map_relative`, then updates the open scene's
    // instances of the prefab (when editing) and the tile set cache, and selects the prefab in the
    // asset browser. Importer warnings are shown as notifications.
    Result<assets::TiledProjectImport> import_tiled_map(std::string_view map_relative,
                                                        const assets::TiledProjectOptions& options = {});
    // Gives `e` a Tilemap using `tileset` (or sets its tile set) and selects the tile tool. Undoable.
    bool assign_tileset(scene::Entity e, const Uuid& tileset);
    enum class TileMode : std::uint8_t { Paint, Erase, Rectangle, Terrain, Pick };
    struct TileBrush {
        TileMode mode{TileMode::Paint};
        std::int32_t tile{0};
        std::int32_t terrain{0};
        bool flip_x{false}, flip_y{false};
        std::uint8_t rotation{0}; // quarter turns counter-clockwise after the flips (ADR-2685)
    };
    [[nodiscard]] TileBrush& tile_brush() noexcept { return tile_brush_; }
    // Z in the viewport (Shift+Z counter-clockwise), as in Tiled.
    void rotate_tile_brush(bool clockwise) noexcept {
        tile_brush_.rotation = static_cast<std::uint8_t>((tile_brush_.rotation + (clockwise ? 3u : 1u)) & 3u);
    }
    // While on (and the selected entity has a Tilemap in a 2D scene) left-dragging in the viewport
    // paints with the brush instead of selecting.
    void set_tile_tool(bool on) noexcept { tile_tool_ = on; }
    [[nodiscard]] bool tile_tool() const noexcept { return tile_tool_; }
    // The cell of `map` under a viewport pixel (2D view), or nullopt.
    [[nodiscard]] std::optional<std::array<std::int32_t, 2>> tile_under(scene::Entity map, math::Vec2 pixel,
                                                                        math::Vec2 viewport_size);
    // A brush stroke on `map`: begin, then continue over cells (gaps are filled with a line; the
    // rectangle mode fills from the first to the last cell on end), end records one undo entry.
    bool begin_tile_stroke(scene::Entity map, std::int32_t x, std::int32_t y);
    void continue_tile_stroke(std::int32_t x, std::int32_t y);
    void end_tile_stroke();
    [[nodiscard]] bool tile_stroke_active() const noexcept { return tile_stroke_.active; }
    // Writes a new generated heightfield (default "terrain/Terrain.vterrain", made unique; 129
    // samples per side) and creates an entity with a Terrain component using it (undoable).
    Result<scene::Entity> create_terrain(std::string_view relative_path = {}, std::uint32_t resolution = 129);
    // Adds a "Foliage" child to `terrain` with a Foliage scatter on `layer` (-1: everywhere) and a
    // green sphere mesh renderer (undoable); swap the mesh for real grass/tree models.
    // Uses a greyscale heightmap image (PNG or raw 16-bit) as the Stamp brush shape and selects
    // the Stamp brush (ADR-0971).
    Status load_terrain_stamp(const std::filesystem::path& image);
    Result<scene::Entity> add_foliage(scene::Entity terrain, std::int32_t layer = 0);
    // A Foliage layer whose species is a procedural tree built as one mesh (ADR-0962): branched
    // kind, sparse spacing and impostors past 60 m. One undo step.
    Result<scene::Entity> add_tree_foliage(scene::Entity terrain, std::int32_t layer = 0);
    // Foliage species palette (ADR-0955). The Foliage layers growing on `terrain` (on the entity
    // itself and its direct children), in hierarchy order.
    [[nodiscard]] std::vector<scene::Entity> foliage_layers(scene::Entity terrain);
    // Moves a Foliage layer off the shared density onto the lowest free species channel, seeded
    // with a copy of the shared mask so nothing visibly changes, and points the Plant/Clear brush
    // at it. One undo step. Fails when the layer already has a channel or all 8 are in use.
    Result<std::uint32_t> give_foliage_own_density(scene::Entity foliage);
    // Points Plant/Clear at the density `foliage` follows (its channel, or the shared mask).
    void paint_foliage_layer(scene::Entity foliage);
    // Terrain sculpting and painting. While the tool is on (and the selected entity has a Terrain
    // in a 3D scene) left-dragging in the viewport applies the brush instead of selecting; Shift
    // inverts Raise/Lower, Ctrl-click in Flatten picks the target height. Each stroke is one undo
    // entry; edited heightfields are written back to their .vterrain on save_scene().
    void set_terrain_tool(bool on) noexcept { terrain_tool_ = on; }
    [[nodiscard]] bool terrain_tool() const noexcept { return terrain_tool_; }
    [[nodiscard]] terrain::Brush& terrain_brush() noexcept { return terrain_brush_; }
    // The terrain surface under a viewport pixel (3D view), or nullopt.
    [[nodiscard]] std::optional<terrain::TerrainHit> terrain_under(math::Vec2 pixel, math::Vec2 viewport_size);
    // A stroke on `terrain` at world points: begin, continue with `amount` (seconds of brushing;
    // long moves are split into dabs), end records the undo entry when anything changed.
    bool begin_terrain_stroke(scene::Entity terrain, math::Vec3 world_point, bool invert = false);
    void continue_terrain_stroke(math::Vec3 world_point, float amount);
    void end_terrain_stroke();
    [[nodiscard]] bool terrain_stroke_active() const noexcept { return terrain_stroke_.active; }
    // Whole-terrain operations (undoable): regenerate the heights, repaint the splat map.
    Status generate_terrain(scene::Entity terrain, const terrain::GenerateSettings& settings);
    Status auto_paint_terrain(scene::Entity terrain, const terrain::AutoPaintSettings& settings = {});
    // Paint grid samples per height cell, 1, 2 or 4 (ADR-1289): resamples the paint, undoable.
    Status set_terrain_splat_scale(scene::Entity terrain, std::uint32_t scale);
    // Heightmap interchange (ADR-1278): import resamples any terrain::decode_heightmap file (PNG,
    // raw 16/32-bit, EXR, TIFF/GeoTIFF, PFM) or a whole tile set over the terrain's heights
    // (paint, foliage and holes kept; one undo step). Export writes the current heights in the
    // format of the path's extension; the float formats write metres (heights * the terrain's
    // height). An empty export path writes <project>/exports/heightmaps/<terrain entity name>
    // with `format`'s extension and returns the path used.
    Status import_terrain_heightmap(scene::Entity terrain, const std::filesystem::path& file,
                                    const terrain::HeightmapImport& settings = {}, const TerrainHeightmapSource& source = {});
    Result<std::filesystem::path> export_terrain_heightmap(scene::Entity terrain, std::filesystem::path file = {},
                                                           terrain::HeightmapFormat format = terrain::HeightmapFormat::Png);
    // Heightfields edited since the last save.
    [[nodiscard]] std::size_t unsaved_terrains() const noexcept { return dirty_terrains_.size(); }
    // Writes a new surface shader from the template (default "shaders/Surface.vshader", made
    // unique). Returns its UUID.
    Result<Uuid> create_surface_shader(std::string_view relative_path = {});
    // Writes a starter UI style sheet (ADR-2513; default "ui/Theme.vstyle", made unique) and
    // returns its path under assets/, for a canvas's UiCanvas.style_sheet.
    Result<std::string> create_style_sheet(std::string_view relative_path = {});
    // Sets (or clears) the surface shader of the material open in the Material Editor and saves it.
    bool set_editing_material_shader(const Uuid& shader);
    void open_material_editor(const Uuid& asset);
    [[nodiscard]] bool material_editor_open() const noexcept { return show_material_editor_; }
    [[nodiscard]] const Uuid& editing_material() const noexcept { return material_editing_; }
    // Material preview (ADR-1060): the Material Editor shows the open material on a
    // shape under a lighting preset in its own small view, re-rendered only when the material is
    // saved or the shape, light or orbit changes. Shape and light are Studio preferences.
    enum class MaterialPreviewShape : std::uint8_t { Sphere, Cube, Plane, Cylinder, Count };
    enum class MaterialPreviewLight : std::uint8_t { Studio, Daylight, Night, Count };
    void set_material_preview(MaterialPreviewShape shape, MaterialPreviewLight light);
    [[nodiscard]] MaterialPreviewShape material_preview_shape() const noexcept { return material_preview_shape_; }
    [[nodiscard]] MaterialPreviewLight material_preview_light() const noexcept { return material_preview_light_; }
    // Turns the preview camera by degrees (pitch is clamped to -80..80).
    void orbit_material_preview(float yaw_degrees, float pitch_degrees);
    // Renders so far, and the preview image (null until the first render).
    [[nodiscard]] std::uint64_t material_preview_renders() const noexcept;
    [[nodiscard]] rhi::TextureHandle material_preview_texture() const noexcept;
    // Material Editor undo (ADR-0514). The open material has its own history, like the
    // graph and sequencer editors: every save of a changed value is one step (a slider drag saves
    // once, on release). Undo and redo rewrite the .vmat file, so the viewport, thumbnails and
    // instances follow. The history belongs to the open material: opening another material, closing
    // the project, or the file changing outside Studio clears it (undo must not overwrite a pull
    // or a teammate's edit). Ctrl+Z / Ctrl+Y while the Material Editor has focus.
    // edit_material applies `edit` to the open material and saves it as one undo step; returns
    // false when no material is open, nothing changed, or the save failed.
    bool edit_material(const std::function<void(assets::MaterialAsset&)>& edit);
    [[nodiscard]] const assets::MaterialAsset& editing_material_values() const noexcept { return material_edit_; }
    bool material_undo();
    bool material_redo();
    [[nodiscard]] bool material_can_undo() const noexcept { return !material_undo_.empty(); }
    [[nodiscard]] bool material_can_redo() const noexcept { return !material_redo_.empty(); }
    // Material steps in Edit > Undo History (ADR-1626). Each step is labelled with what it
    // changed ("Roughness", "Base Color, Metallic", "4 values"); material_history lists the open
    // material's steps oldest first, done ones then undone ones, and material_history_position
    // is how many are done. material_undo_to(i) undoes or redoes until step i is the last one
    // done (-1 = as opened); false while playing, with no material open, or out of range.
    struct MaterialHistory {
        std::string material;            // file name of the open material
        std::vector<std::string> steps;  // labels, oldest first
        std::size_t position{0};         // steps[0..position) are done
    };
    [[nodiscard]] MaterialHistory material_history() const;
    bool material_undo_to(std::ptrdiff_t index);

    // ---- sequencer (.vseq timelines, docs/SEQUENCER.md; sequencer_panel.cpp) ----
    // The Sequencer panel edits one sequence file with its own undo history; edits are saved
    // explicitly. Scrubbing previews the sequence on a SequencePlayer entity of the edit scene; the
    // previewed transforms, camera flags and animators are put back when the preview ends (before
    // saving the scene, playing, switching scenes, or with end_sequence_preview()).
    enum class SeqChannel : std::uint8_t { Position, Rotation, Scale, Keys };
    struct SeqKey {
        int track{-1};
        SeqChannel channel{SeqChannel::Keys};
        int index{-1};
        [[nodiscard]] bool valid() const noexcept { return track >= 0 && index >= 0; }
        friend bool operator==(const SeqKey&, const SeqKey&) = default;
    };
    // Writes an empty sequence (default "sequences/Sequence.vseq", made unique) and returns its path.
    Result<std::string> create_sequence(std::string_view relative_path = {}, float duration = 5.0f);
    // Opens a sequence in the panel. `player` previews it (default: the selected entity when it
    // has a SequencePlayer, else the first SequencePlayer using `path`).
    Status open_sequence(std::string_view path, scene::Entity player = scene::kNullEntity);
    // Adds a SequencePlayer to `e` (or retargets its own) that plays the open sequence. Undoable.
    bool assign_sequence(scene::Entity e);
    void close_sequence();
    Status save_sequence();
    // Sequencer > Export Video (ADR-0462): runs `gamut run <project> --scene <scene> --frames N
    // --video <output>` (ADR-0436) as a child process next to the Studio, so the recording has
    // its own window and GPU device and the Studio stays responsive. The open scene must be saved;
    // the clip starts at the scene's beginning, so the sequence plays only through a
    // SequencePlayer with play_on_start. `cli` overrides the gamut executable (default: next to
    // the Studio, or GAMUT_CLI).
    struct VideoExportOptions {
        std::string output;     // project-relative or absolute; .mp4, .webm, .mov, .mkv or .gif
        std::uint32_t fps{30};  // a divisor of 60
        float seconds{0};       // 0 = the open sequence's duration
        int width{0}, height{0}; // 0 = project settings
        std::string cli;
    };
    [[nodiscard]] Result<std::vector<std::string>> video_export_command(const VideoExportOptions& o) const;
    Status start_video_export(const VideoExportOptions& o);
    // Drains the recorder's output and reports its exit (called every frame by the panel).
    void poll_video_export();
    void cancel_video_export();
    [[nodiscard]] bool video_exporting() const noexcept { return video_process_ != nullptr; }
    // The last line the recorder printed, or the result once it has finished.
    [[nodiscard]] const std::string& video_export_status() const noexcept { return video_status_; }
    [[nodiscard]] bool video_export_failed() const noexcept { return video_failed_; }
    [[nodiscard]] const sequencer::Sequence* editing_sequence() const noexcept { return seq_doc_ ? &*seq_doc_ : nullptr; }
    [[nodiscard]] const std::string& editing_sequence_path() const noexcept { return seq_path_; }
    [[nodiscard]] bool sequence_dirty() const noexcept { return seq_dirty_; }
    [[nodiscard]] bool sequencer_open() const noexcept { return show_sequencer_; }
    void set_show_sequencer(bool show) noexcept { show_sequencer_ = show; }
    // Applies `edit` to the open sequence as one undo step (keys are re-sorted, the duration grows
    // to the last key) and refreshes the preview. False without an open sequence.
    bool edit_sequence(const std::function<void(sequencer::Sequence&)>& edit);
    // Multi-key selection (ADR-0464). The primary key (sequence_selected_key) is what the key
    // inspector edits; the selection adds keys around it (Ctrl/Shift-click, box drag on empty lane
    // space). Moves and deletes act on all of them as one undo step; a transform key stands for its
    // position, rotation and scale keys at that time. Any other sequence edit clears the selection.
    [[nodiscard]] SeqKey sequence_selected_key() const noexcept { return seq_selected_; }
    [[nodiscard]] std::vector<SeqKey> sequence_selected_keys() const;
    void sequence_select_key(SeqKey key, bool add = false); // add = toggle into the selection
    // Selects every key with time in [t0, t1] on tracks track0..track1 (inclusive, any order).
    int sequence_box_select(float t0, float t1, int track0, int track1, bool add = false);
    void sequence_clear_selection();
    // Shifts every selected key by `delta` seconds (clamped at 0); returns false without a selection.
    bool sequence_move_selected(float delta);
    // Deletes every selected key; returns how many keys were removed.
    int sequence_delete_selected();
    // Key clipboard (ADR-0480). Copy keeps the selected keys (a transform key with its position,
    // rotation and scale keys) with times relative to the earliest one, for this Studio session.
    // Paste puts the earliest copied key at `time`: onto the selected track when the keys came from
    // one track and the selected track has the same type (and property channel count), otherwise
    // onto the tracks they came from when those still have that type. Pasted keys replace keys at
    // the same time, become the selection and are one undo step. Both return the number of keys.
    // Copy also puts the keys on the system clipboard as text (ADR-0990) and paste reads it first,
    // so keys move between Studios and sessions; a pasted clipboard maps onto tracks the same way.
    int sequence_copy_selected();
    [[nodiscard]] bool sequence_can_paste() const noexcept { return !seq_clipboard_.empty(); }
    int sequence_paste(float time);
    // The key clipboard as text, and loading it from text (false, and unchanged, unless the text
    // is a key clipboard).
    [[nodiscard]] std::string sequence_clipboard_text() const;
    bool sequence_set_clipboard_text(std::string_view text);
    // Scales the selected keys' times about `pivot` by `factor` (0.01-100), clamped at 0, as one
    // undo step. Bezier slopes of position, scale and property keys are divided by `factor` so the
    // curve keeps its shape. Unselected keys where a scaled key lands are replaced; selected keys
    // that land on the same millisecond keep the later one. False without a selection.
    bool sequence_scale_selected(float factor, float pivot);
    // Appends a track; returns its index (-1 without an open sequence or at the track limit).
    int sequence_add_track(sequencer::TrackType type, std::string target = {}, std::string name = {});
    bool sequence_remove_track(int track);
    // Keys position, rotation and scale of the transform track's target at `time` from its
    // current local transform (relative tracks store the offset from the preview start).
    SeqKey sequence_record_transform(int track, float time);
    // Adds a key to a non-transform track: `value` is the clip (animation/audio), event name or
    // camera target. A key at the same time is replaced.
    SeqKey sequence_add_key(int track, float time, std::string value = {});
    // Property tracks additionally key their target's current value of component.property.
    // Appends a property track for `component.property` on the track target (resolved like the
    // runtime does from the preview player). -1 when the target lacks that animatable property.
    int sequence_add_property_track(std::string target, std::string component, std::string property);
    // Moves a key to a new time (clamped to >= 0); returns its new position after re-sorting.
    SeqKey sequence_move_key(SeqKey key, float time);
    // Deletes a key. Transform keys remove the key at that time from all three channels unless
    // `all_channels` is false (curve editor).
    bool sequence_delete_key(SeqKey key, bool all_channels = true);
    [[nodiscard]] std::optional<float> sequence_key_time(SeqKey key) const;
    // ---- curve editing (ADR-0190): position/scale, rotation (ADR-0989) and property keys ----
    // Number of float components a curve key has (3 for position/scale, 3 for rotation as pitch,
    // yaw and roll in degrees, the property arity, 0 for keys without curves). Rotation values are
    // unwrapped in key order (a turn past 180 degrees continues to 190, not -170); rotation keys
    // have no tangent handles (quaternion slopes are automatic), so tangent and slope edits refuse them.
    [[nodiscard]] int sequence_key_components(SeqKey key) const;
    [[nodiscard]] std::optional<float> sequence_key_value(SeqKey key, int component) const;
    // Sets one component of a key's value (one undo step).
    bool sequence_set_key_value(SeqKey key, int component, float value);
    // Moves a key in time and sets one value component in a single undo step (curve drag).
    SeqKey sequence_move_curve_key(SeqKey key, float time, int component, float value);
    bool sequence_set_key_interp(SeqKey key, sequencer::Interp interp);
    // Switching to User/Broken freezes the current (auto) slopes so the curve does not jump.
    bool sequence_set_key_tangent(SeqKey key, sequencer::Tangent tangent);
    enum class SeqSide : std::uint8_t { In, Out };
    // Sets the slope (value units per second) of one side of a key's tangent for one component.
    // Auto/Flat keys become User (both sides move); Broken keys change only `side`.
    // `break_tangent` makes the key Broken first (Alt-dragging a handle).
    bool sequence_set_key_slope(SeqKey key, int component, SeqSide side, float slope, bool break_tangent = false);
    // Inserts a key on a curve channel at `time` holding the value the curve has there, so the
    // shape is kept. Returns the new key.
    SeqKey sequence_insert_curve_key(int track, SeqChannel channel, float time);
    [[nodiscard]] bool sequence_curves_view() const noexcept { return seq_curves_; }
    void set_sequence_curves_view(bool on) noexcept {
        if (on && !seq_curves_) seq_curve_frame_ = true;
        seq_curves_ = on;
    }
    // Rotation curves (degrees) start hidden: on a shared value axis they would flatten position
    // and scale curves (metres, factors). The curve view's Rotation.x/y/z toggles show them.
    [[nodiscard]] bool sequence_rotation_curves_visible() const noexcept { return (seq_curve_hidden_ & 0x70u) != 0x70u; }
    void set_sequence_rotation_curves_visible(bool on) noexcept {
        seq_curve_hidden_ = on ? seq_curve_hidden_ & ~0x70u : seq_curve_hidden_ | 0x70u;
        seq_curve_frame_ = true;
    }
    // Screen position of a curve key in the last drawn curve view (tests, tooling).
    [[nodiscard]] std::optional<math::Vec2> sequence_curve_key_screen(SeqKey key, int component) const;
    bool sequence_undo();
    bool sequence_redo();
    [[nodiscard]] bool sequence_can_undo() const noexcept { return !seq_undo_.empty(); }
    [[nodiscard]] bool sequence_can_redo() const noexcept { return !seq_redo_.empty(); }
    // Preview: moves the playhead and applies the sequence to the edit scene (no events or audio).
    void sequence_seek(float time);
    [[nodiscard]] float sequence_time() const noexcept { return seq_time_; }
    // Plays the preview in real time from frame() (loops at the end).
    void sequence_preview_play(bool playing);
    [[nodiscard]] bool sequence_previewing() const noexcept { return seq_backup_.has_value(); }
    [[nodiscard]] scene::Entity sequence_preview_player();
    // Restores the entities changed by the preview.
    void end_sequence_preview();

    // ---- visual script graphs (.vgraph assets, ADR-0058/ADR-0059; graph_panel.cpp) ----
    // The Graph Editor edits one graph file. Graph edits have their own undo history (the file is a
    // project asset, not scene data) and are saved explicitly; play mode hot-reloads saved graphs.
    // Writes a starter graph (On Start -> Log; default "scripts/Graph.vgraph", made unique).
    Result<Uuid> create_graph(std::string_view relative_path = {});
    // Writes a starter material graph (ADR-0062; default "shaders/MaterialGraph.vmatgraph"). A
    // .vmatgraph is a surface shader asset: materials use it like a .vshader. It opens in the
    // Graph Editor with the material node library.
    Result<Uuid> create_material_graph(std::string_view relative_path = {});
    // Writes a starter procedural graph (ADR-2501; default "world/ProceduralGraph.vpcg"). It opens
    // in the Graph Editor with the procedural node library.
    Result<Uuid> create_procedural_graph(std::string_view relative_path = {});
    // Writes a starter particle update graph (ADR-2511; default "fx/ParticleGraph.vpfx").
    Result<Uuid> create_particle_graph(std::string_view relative_path = {});
    // Writes a starter sound graph (ADR-2512; default "audio/SoundGraph.vsnd"), an audio clip
    // synthesised by the audio engine when opened.
    Result<Uuid> create_sound_graph(std::string_view relative_path = {});
    // Saves the sound graph open in the Graph Editor and plays it once on the UI bus.
    Status preview_sound_graph();
    // Evaluates the procedural graph open in the Graph Editor over the active scene's terrain and
    // spawns its points under a transient "Procedural: <path>" root (not saved, not undoable),
    // replacing the previous one. Returns the number of entities spawned.
    Result<std::uint32_t> generate_procedural_graph(std::uint32_t seed = 0);
    // Removes what generate_procedural_graph spawned.
    void clear_procedural_preview();
    // Loads a graph asset into the Graph Editor and shows it (unsaved edits of the previous graph
    // are discarded).
    Status open_graph_editor(const Uuid& asset);
    // Behaviour Tree Editor (ADR-0176): opens a .vbt asset (replacing the open tree, unsaved
    // edits included), creates a starter tree under assets/ai/ and opens it, and saves the open
    // tree (reloading it in a running Play session).
    Status open_behavior_tree(const Uuid& asset);
    Status open_behavior_tree_path(std::string_view asset_path);
    Result<Uuid> create_behavior_tree(std::string_view relative_path = {});
    // "ai/<name>.vbt" (letters, digits, '_' and '-' of the object name; numbered if taken), or empty.
    [[nodiscard]] std::string suggested_behavior_tree_path(std::string_view object_name) const;
    Status save_behavior_tree();
    [[nodiscard]] BehaviorTreeDocument* behavior_tree_document() noexcept { return bt_doc_ ? &*bt_doc_ : nullptr; }
    [[nodiscard]] int behavior_tree_selection() const noexcept { return bt_selected_; }
    void select_behavior_tree_node(int index) noexcept { bt_selected_ = index; }
    // Screen-space top-left and size of a node box in the last drawn canvas (tests, tooling).
    [[nodiscard]] std::optional<math::Vec4> behavior_tree_node_screen(int node) const {
        if (node < 0 || node >= static_cast<int>(bt_node_screen_.size())) return std::nullopt;
        return bt_node_screen_[static_cast<std::size_t>(node)];
    }
    // ---- UI Editor (ADR-0193, docs/USER_GUIDE.md) ----
    // The canvas being edited: the one set last, else the selection's canvas, else the first.
    [[nodiscard]] scene::Entity ui_editor_canvas();
    void set_ui_editor_canvas(scene::Entity canvas);
    // Preview screen size in pixels; 0 x 0 previews the canvas's reference size.
    void set_ui_preview_size(std::uint32_t width, std::uint32_t height) noexcept;
    [[nodiscard]] math::Vec2 ui_preview_size();
    // Creates an element under `parent` (null: the selected element or the edited canvas; a canvas
    // is created first when there is none) as one undo step and selects it. Null in Play mode.
    scene::Entity create_ui_element(UiElementKind kind, scene::Entity parent = {});
    // Sets an element's rectangle inside its parent (canvas units, from the parent's top-left)
    // keeping its anchors, as one undo step. Elements placed by a parent's UiLayout only resize.
    bool set_ui_element_rect(scene::Entity element, const gameui::Rect& local);
    [[nodiscard]] std::optional<gameui::Rect> ui_element_rect(scene::Entity element);
    // Applies an anchor preset without moving the element (one undo step).
    bool apply_ui_anchor_preset(scene::Entity element, UiAnchorPreset preset);
    // The same for several elements as one undo step (ADR-1221); layout-placed ones are skipped.
    bool apply_ui_anchor_preset(std::span<const scene::Entity> elements, UiAnchorPreset preset);
    // Combined canvas-space bounds of the elements that can move (not layout-placed, no listed
    // ancestor), and a resize of that box: every element keeps its share of the group (ADR-1221).
    // One undo step; false when nothing can move.
    [[nodiscard]] std::optional<gameui::Rect> ui_elements_bounds(std::span<const scene::Entity> elements);
    bool resize_ui_elements(std::span<const scene::Entity> elements, const gameui::Rect& bounds);
    // Selected elements of the edited canvas in selection order (the canvas itself excluded).
    [[nodiscard]] std::vector<scene::Entity> ui_editor_selection();
    // Moves elements by dx, dy canvas units as one undo step. Elements placed by a parent's
    // UiLayout and elements whose ancestor is also listed (they move with it) are skipped.
    bool move_ui_elements(std::span<const scene::Entity> elements, float dx, float dy);
    // Lines up edges or centres: two or more elements to their combined bounds, one element to its
    // parent. Layout-placed elements count for the bounds but do not move. One undo step; false
    // when nothing could move.
    bool align_ui_elements(std::span<const scene::Entity> elements, UiAlign align);
    // Three or more movable elements: keeps the first and last along the axis and makes the gaps
    // between neighbours equal. One undo step.
    bool distribute_ui_elements(std::span<const scene::Entity> elements, UiDistribute axis);
    // Gives every other element the width and/or height of the first one (top-left stays put).
    bool match_ui_element_size(std::span<const scene::Entity> elements, UiMatchSize what);
    // Last UI Editor render: the preview texture and each element's rect in preview pixels.
    [[nodiscard]] rhi::TextureHandle ui_editor_texture() const noexcept { return ui_tex_; }
    [[nodiscard]] std::optional<gameui::Rect> ui_editor_preview_rect(scene::Entity element) const;
    // Screen-space x, y, width, height of an element in the last drawn UI Editor canvas.
    [[nodiscard]] std::optional<math::Vec4> ui_editor_element_screen(scene::Entity element) const;
    [[nodiscard]] float ui_editor_zoom() const noexcept { return ui_zoom_shown_; }
    void set_ui_snap(bool snap, float grid = 10.0f) noexcept {
        ui_snap_ = snap;
        ui_grid_ = std::max(grid, 1.0f);
    }
    [[nodiscard]] bool graph_editor_open() const noexcept { return show_graph_editor_; }
    [[nodiscard]] const Uuid& editing_graph_asset() const noexcept { return graph_asset_; }
    [[nodiscard]] const graph::ScriptGraph& editing_graph() const noexcept { return graph_; }
    // Validation of the open graph, refreshed after every edit.
    [[nodiscard]] const std::vector<graph::GraphDiagnostic>& graph_diagnostics() const noexcept { return graph_diags_; }
    [[nodiscard]] bool graph_dirty() const noexcept { return graph_dirty_; }
    // Edits of the open graph; each is one undo step. 0 / false when rejected (unknown node type,
    // missing node or pin, incompatible pin types, duplicate variable name).
    std::uint32_t graph_add_node(std::string_view type, float x = 0.0f, float y = 0.0f);
    bool graph_remove_node(std::uint32_t id);
    bool graph_move_node(std::uint32_t id, float x, float y);
    bool graph_connect(std::uint32_t from, std::string_view from_pin, std::uint32_t to, std::string_view to_pin);
    bool graph_disconnect(std::uint32_t node, std::string_view input_pin);
    bool graph_set_literal(std::uint32_t node, std::string_view input_pin, json::Value value);
    bool graph_set_config(std::uint32_t node, std::string_view key, json::Value value);
    bool graph_add_variable(graph::GraphVariable variable);
    // Replaces a variable; a rename also retargets every Get/Set node that used the old name.
    bool graph_update_variable(std::string_view name, graph::GraphVariable variable);
    bool graph_remove_variable(std::string_view name);
    bool graph_undo();
    bool graph_redo();
    [[nodiscard]] bool graph_can_undo() const noexcept { return !graph_undo_.empty(); }
    [[nodiscard]] bool graph_can_redo() const noexcept { return !graph_redo_.empty(); }
    // Writes the open graph to its file and hot-reloads it (edit-time inspector and play mode).
    Status save_graph();
    // Points `e`'s Script component (added when missing) at the open graph. Undoable scene edit.
    bool assign_graph_to(scene::Entity e);
    // Graph debugging while playing (play mode traces graphs, ADR-0060): a node's highlight
    // (1 when it just ran, fading to 0), its run count this session, and the open graph's last
    // runtime error (kept after Stop until the next Play).
    [[nodiscard]] float graph_node_heat(std::uint32_t node) const;
    [[nodiscard]] std::uint64_t graph_node_runs(std::uint32_t node) const;
    [[nodiscard]] const std::optional<script::GraphRuntimeError>& graph_runtime_error() const noexcept { return graph_error_; }
    // User functions (ADR-0269). Adding one also places its Function Entry node; renaming
    // updates the Entry, Return and Call nodes that name it. Each is one undo step.
    bool graph_add_function(std::string_view name, float x = 0.0f, float y = 0.0f);
    bool graph_update_function(std::string_view name, graph::GraphFunction function);
    bool graph_remove_function(std::string_view name); // its nodes stay (and report errors)
    // Comment frames: editor-only boxes drawn behind nodes. Moving a frame by its header
    // also moves the nodes inside it. 0 / false when rejected.
    std::uint32_t graph_add_comment(std::string text, float x, float y, float width, float height);
    // A frame around the given nodes (the selection), with a margin. 0 when the list is empty.
    std::uint32_t graph_add_comment_around(const std::vector<std::uint32_t>& nodes, std::string text = "Comment");
    bool graph_update_comment(std::uint32_t id, const graph::GraphComment& comment);
    bool graph_remove_comment(std::uint32_t id);
    // Node breakpoints (saved in the graph). The play session stops before the node runs and
    // the Graph Editor shows the paused node and the values on its pins. Returns the new state.
    bool graph_toggle_breakpoint(std::uint32_t node);
    // While a script is stopped inside the open graph: the node it stopped at (0 otherwise)
    // and the values of the pins whose locals are in scope.
    struct GraphWatch {
        std::uint32_t node{0};
        std::string pin;
        std::string value;
        std::string type;
    };
    [[nodiscard]] std::uint32_t graph_paused_node() const;
    [[nodiscard]] std::vector<GraphWatch> graph_watches() const;
    // Blueprint-style canvas editing (ADR-0360). The selection is a set of nodes; the primary
    // node (graph_selected_node) is the one the details panel shows and is always part of it.
    [[nodiscard]] const std::vector<std::uint32_t>& graph_selection() const noexcept { return graph_selection_; }
    [[nodiscard]] std::uint32_t graph_selected_node() const noexcept { return graph_selected_; }
    // Replaces the selection (unknown ids are dropped); the first id becomes the primary node.
    void graph_select(std::vector<std::uint32_t> nodes);
    void graph_select_all();
    // Every node whose box touches the graph-space rectangle (x0, y0)-(x1, y1).
    [[nodiscard]] std::vector<std::uint32_t> graph_nodes_in_rect(float x0, float y0, float x1, float y1) const;
    // Selected nodes and the links between them as clipboard text (a .vgraph document holding only
    // them and the variables they use). Empty when nothing is selected.
    [[nodiscard]] std::string graph_copy_selection() const;
    // Adds the nodes of clipboard text with fresh ids, their top-left corner at graph position
    // (x, y), plus any variables they use that this graph lacks, as one undo step. The pasted
    // nodes become the selection. Empty when the text is not a graph of this domain.
    std::vector<std::uint32_t> graph_paste(std::string_view text, float x, float y);
    std::vector<std::uint32_t> graph_duplicate_selection(); // copy + paste, offset a little
    bool graph_delete_selection();                          // one undo step
    enum class GraphAlign : std::uint8_t { Left, Right, Top, Bottom, CenterX, CenterY };
    // Lines up two or more selected nodes (one undo step).
    bool graph_align_selection(GraphAlign align);
    // Equal gaps between three or more selected nodes along x or y (one undo step).
    bool graph_distribute_selection(bool horizontal);
    // Moves each selected node vertically so its first linked input lines up with the output
    // feeding it: straight wires (Blueprint's Straighten Connections). One undo step.
    bool graph_straighten_selection();
    // Splits a link with a Reroute knot at (x, y): exec links get flow.reroute, data links
    // value.reroute. Returns the knot, 0 when the link does not exist.
    std::uint32_t graph_insert_reroute(const graph::GraphLink& link, float x, float y);
    // Removes every link touching one pin of a node (input or output). One undo step.
    bool graph_break_pin_links(std::uint32_t node, std::string_view pin, bool output);
    // A Get (or Set) node for a graph variable or function local at (x, y), as dropped from the
    // side panel. 0 when there is no such variable.
    std::uint32_t graph_add_variable_node(std::string_view variable, bool set, float x, float y);
    // Blueprint's Promote to Variable: a new exposed variable typed after the data pin, with a Get
    // node wired into an input pin (keeping its value as the default) or a Set node fed by an
    // output pin. One undo step; returns the new Get/Set node, 0 for exec or unknown pins.
    std::uint32_t graph_promote_to_variable(std::uint32_t node, std::string_view pin, bool output);
    // Collapse to Function: moves the selected nodes into a new function `name` (empty: a free
    // new_functionN) below the graph, framed by a comment, and puts a Call node where they were.
    // Values flowing in become inputs, values used afterwards become outputs, the one exec entry
    // and exit go through the Call. One undo step; returns the Call node, or 0 with the reason in
    // `why` (events, Delay, several entries or exits, no exec nodes...).
    std::uint32_t graph_collapse_to_function(std::string_view name = {}, std::string* why = nullptr);
    // Canvas view: zoom (0.2..2.5) and the pan offset, in screen pixels.
    [[nodiscard]] float graph_zoom() const noexcept { return graph_zoom_; }
    void set_graph_zoom(float zoom) noexcept;
    // Zooms and pans so the selection (or every node, when nothing is selected or `all`) fits the
    // last drawn canvas.
    void graph_frame(bool all = false);
    // Centres the view on a node and selects it (diagnostics, runtime errors, search).
    void graph_focus_node(std::uint32_t node);
    // Find in graph (Ctrl+F): every node or comment frame whose title, type, comment, literal input
    // value or config (variable, function, event name, formula) contains `query`, case-insensitive,
    // in reading order (top to bottom, then left to right). `text` is the matching field.
    struct GraphFindHit {
        std::uint32_t node{0};    // 0 for a comment frame
        std::uint32_t comment{0}; // comment frame id when node == 0
        std::string title;        // node title or comment text
        std::string text;         // the field that matched, e.g. "message = \"Hello\""
    };
    [[nodiscard]] std::vector<GraphFindHit> graph_find(std::string_view query) const;
    // Centres the view on a find hit (and selects it when it is a node).
    void graph_focus_hit(const GraphFindHit& hit);
    // Palette search: node types of the open graph's library matching every word of `query`,
    // best first (title prefix, then title, then type, category and tooltip).
    [[nodiscard]] std::vector<const graph::NodeDesc*> graph_search_nodes(std::string_view query) const;
    // ---- prefab mode (ADR-0577) ----
    // Opens prefab `asset` on its own: the scene being edited is set aside (with its undo history,
    // selection and camera) and the Hierarchy, Inspector and Viewport show only the prefab, as an
    // instance at its own position. Edits are undoable as usual. Save (Ctrl+S) writes the prefab;
    // close_prefab brings the scene back and updates every instance of the prefab in it. Opening
    // a prefab while one is open (a nested prefab, or any other) goes one level deeper (ADR-1518):
    // the open prefab is set aside with its unsaved edits, undo history, selection and camera, and
    // close_prefab returns to it, updating its instances of what was saved. A prefab that is
    // already open further out is refused.
    Status open_prefab(const Uuid& asset);
    // Writes the open prefab (apply_instance, so nesting and variants keep working).
    Status save_prefab();
    // Leaves the open prefab for the level outside it (the prefab it was opened from, or the
    // scene). `save`: write the prefab first; otherwise its unsaved edits are discarded.
    Status close_prefab(bool save);
    // Prefabs open in prefab mode, outermost first (the last is the one being edited; ADR-1518).
    [[nodiscard]] std::vector<std::string> prefab_stage_path() const;
    // Whether a prefab set aside behind the open one has unsaved edits.
    [[nodiscard]] bool prefab_parents_dirty() const noexcept;
    [[nodiscard]] bool editing_prefab() const noexcept { return prefab_stage_.has_value(); }
    [[nodiscard]] Uuid edited_prefab() const noexcept { return prefab_stage_ ? prefab_stage_->asset : Uuid{}; }
    // The open prefab's root in the stage scene (null outside prefab mode).
    [[nodiscard]] scene::Entity prefab_stage_root();
    // Writes the instance's current content to its prefab and updates every instance in the scene.
    Status apply_prefab(scene::Entity instance);
    // Discards the instance's overrides and brings it back in line with its prefab.
    Status revert_prefab(scene::Entity instance);
    // Turns the instance into ordinary entities (no link to the prefab any more).
    void unpack_prefab(scene::Entity instance);
    // Updates every instance of `asset` in the edited scene from the prefab file, and every
    // instance of a prefab that nests it or is a variant of it; returns how many.
    Result<std::size_t> update_prefab_instances(const Uuid& asset);
    // The prefab of an asset UUID, with its nested instances and base resolved from the current
    // files (scene::resolve_prefab).
    [[nodiscard]] Result<scene::Prefab> load_prefab(const Uuid& asset) const;
    // Reads unresolved prefab files of the project by asset UUID.
    [[nodiscard]] scene::PrefabLoader prefab_loader() const;
    // The prefabs `e` comes from, outermost first (scene::prefab_levels).
    [[nodiscard]] Result<std::vector<scene::PrefabLevel>> prefab_levels(scene::Entity e);
    // Writes component `component` (serializer name or "name") of instance entity `e` to the prefab
    // at `level` of prefab_levels(e) (0 = the scene instance's prefab) and updates instances.
    // With `field`, only that field is written to the prefab (ADR-0299).
    Status apply_prefab_override(scene::Entity e, std::string_view component, std::size_t level, std::string_view field = {});
    // Drops the scene override of `component` on `e` and takes the value from the prefab again.
    // With `field`, only that field's override is dropped (ADR-0297); the component's other
    // overridden fields keep their values.
    Status revert_prefab_override(scene::Entity e, std::string_view component, std::string_view field = {});
    // Brings back a prefab part deleted from the instance rooted at `root` (ADR-0478), undoably.
    Status restore_prefab_part(scene::Entity root, const Uuid& part);
    // Records an edit made directly to `entity` (before = snapshot captured earlier).
    void record_edit(std::string label, std::vector<EntityState> before);
    [[nodiscard]] UndoStack& undo_stack() noexcept { return undo_; }
    void undo();
    void redo();

    // ---- selection ----
    void select(scene::Entity e, bool additive = false);
    void clear_selection() { selection_.clear(); }
    [[nodiscard]] scene::Entity selected() noexcept;
    [[nodiscard]] const std::vector<Uuid>& selection() const noexcept { return selection_; }
    // Inspector > Add Component: every component in display order, and adding one by id (one
    // undo step). False if the entity already has it or the id is unknown.
    [[nodiscard]] std::vector<ComponentChoice> component_choices(scene::Entity e) const;
    bool add_component(scene::Entity e, std::string_view id);
    // Adds the Behaviours for a role (and Game Rules / camera follow when the scene lacks them)
    // as one undoable edit; renames default-named objects. False when nothing had to change.
    bool make_role(scene::Entity e, Role role);
    // World-space lines that show what an entity's Behaviours will do: Patrol and Moving Platform
    // routes (with an outline where a platform ends up) and Chase ranges. `flat`: 2D (XY) view.
    // Drawn in the viewport for the selection.
    [[nodiscard]] std::vector<physics::DebugLine> behaviour_guides(scene::Entity e, bool flat);
    // Lessons (Getting Started panel). start_lesson saves the current scene when it can (refuses
    // when an unsaved, never-saved scene would be lost) and opens a new scene file for the lesson.
    bool start_lesson(Lesson l);
    // From the start screen: creates "My First 2D Game" / "My First 3D Game" (numbered when taken)
    // in `location` from the empty 2D or 3D template, opens it and starts the lesson (ADR-0401).
    [[nodiscard]] Status start_lesson_project(Lesson l, const fs::Path& location);
    void stop_lesson() noexcept;
    [[nodiscard]] Lesson lesson() const noexcept { return lesson_; }
    [[nodiscard]] std::size_t lesson_step() const noexcept { return lesson_step_; }
    [[nodiscard]] bool lesson_step_done(std::size_t i);
    void run_lesson_step(); // the current step's "do it for me"
    void update_lesson();   // every frame: advance past steps that are satisfied
    void open_add_component() noexcept { add_component_open_ = 4; } // after the workspace settles
    // Hierarchy search (case-insensitive): matches stay visible with their parents. Words match
    // the name; "t:Light" / "type:light" terms match a component name. All must match.
    void set_hierarchy_filter(std::string text) { hierarchy_filter_ = std::move(text); }
    [[nodiscard]] bool hierarchy_entity_matches(scene::Entity e) const;
    [[nodiscard]] bool entity_has_component_like(scene::Entity e, std::string_view term) const;
    // Opens the Hierarchy's "Add" menu once the workspace has settled (a few frames).
    void open_add_menu() noexcept { hierarchy_open_add_ = 4; }
    [[nodiscard]] const std::string& hierarchy_filter() const noexcept { return hierarchy_filter_; }
    // Workspace focus (Studio 3): a type term the workspace adds to the Hierarchy search
    // ("t:audio" in Audio, "t:animator" in Animate and Characters) so 200 level pieces do not
    // bury the few objects the workspace is about. Shown as a chip with "Show all"; empty = off.
    // Cleared when the scene has nothing that matches, so a workspace never shows an empty tree.
    void set_hierarchy_scope(std::string term, std::string label);
    [[nodiscard]] const std::string& hierarchy_scope() const noexcept { return hierarchy_scope_; }
    // Search text plus the workspace scope: what hierarchy_entity_matches() tests.
    [[nodiscard]] std::string hierarchy_query() const;
    // Selects every object the Hierarchy search matches (ADR-1251): the "Select N" button beside a
    // search, and Ctrl+A in the Hierarchy while searching. Replaces the selection unless
    // `additive`; locked objects are skipped. Returns how many match (0 without a search).
    std::size_t select_hierarchy_matches(bool additive = false);
    // Rows the Hierarchy drew last frame and, while filtering, how many entities matched.
    [[nodiscard]] std::size_t hierarchy_rows() const noexcept { return hierarchy_rows_; }
    // Rows the last Hierarchy frame built in full (ADR-1256). Rows scrolled out of view only
    // reserve their height and keep their open state, so huge scenes stay responsive.
    [[nodiscard]] std::size_t hierarchy_rows_drawn() const noexcept { return hierarchy_rows_drawn_; }
    [[nodiscard]] std::size_t hierarchy_matches() const noexcept { return hierarchy_matches_; }
    [[nodiscard]] bool is_selected(scene::Entity e) const;
    // Pilot (Unreal's "Pilot actor"): the viewport looks through `e` (3D, editing); flying the camera
    // moves and turns it. Eject restores the camera; the session is one undo step.
    void pilot(scene::Entity e);
    void eject_pilot();
    [[nodiscard]] bool piloting() const noexcept { return !pilot_.is_nil(); }
    [[nodiscard]] Uuid piloted() const noexcept { return pilot_; }
    void frame_selected();
    // Frames every visible pickable object (Home, ADR-1250) without changing the selection.
    // Returns false (camera untouched) when the scene shows nothing.
    bool frame_all();
    // Drop to Floor (End; Unreal's End key, ADR-0419): moves each selected object, with its children,
    // straight down until its bounds rest on the mesh or terrain below it. One undo step; returns how
    // many moved (objects with nothing below stay where they are).
    std::size_t drop_to_floor();
    // Viewport camera bookmarks (ADR-0420): slots 1..9 per scene, kept in .gamut/camera_bookmarks.json.
    // Ctrl+Shift+N stores, Ctrl+N recalls. Return false without a project, for a bad slot or an empty one.
    bool store_camera_bookmark(int slot);
    bool recall_camera_bookmark(int slot);
    // Editor-only hide and lock: Studio-only, per scene, in .gamut/scene_visibility.json.
    // Hidden entities and their children are not drawn in the edit-mode viewport and cannot be picked;
    // locked ones cannot be picked or box-selected in the viewport. Neither changes the scene or the game.
    void set_editor_hidden(scene::Entity e, bool hidden);
    void set_editor_locked(scene::Entity e, bool locked);
    [[nodiscard]] bool editor_hidden_self(scene::Entity e);
    [[nodiscard]] bool editor_locked_self(scene::Entity e);
    [[nodiscard]] bool is_editor_hidden(scene::Entity e); // self or an ancestor
    [[nodiscard]] bool is_editor_locked(scene::Entity e); // self or an ancestor
    void show_all_editor_hidden();
    // H in Studio: hides the selection, or shows it again when all of it is hidden already.
    void toggle_hide_selected();
    // Shift+H (Blender's Hide Unselected, ADR-1245): hides, in Studio only, everything that is not
    // selected, an ancestor of the selection or inside it, so the selection is worked on alone; the
    // selection is shown if it was hidden. Alt+H shows all again. Returns how many entities it hid.
    std::size_t hide_unselected();
    // End Isolation (ADR-1490): undoes Hide Unselected only, showing the objects it hid and hiding
    // again the ones it showed; objects hidden by hand before or after stay as they are. The
    // record is kept per scene with the hidden set. Returns how many objects it showed.
    std::size_t end_isolation();
    [[nodiscard]] bool isolating();
    void unlock_all_editor_locked();
    // Ctrl+L (ADR-1263): locks the selection in Studio so viewport clicks and box select pass
    // through it, or unlocks it when all of it is locked already. Returns how many changed.
    std::size_t toggle_lock_selected();
    [[nodiscard]] std::vector<int> camera_bookmark_slots() const;
    // Selection sets (ADR-1243): slots 1..9 per scene in .gamut/selection_sets.json, by UUID.
    // Alt+Shift+N stores (an empty selection clears the slot), Alt+N selects; recall returns how many
    // stored objects still exist (missing ones are skipped) and `additive` adds to the selection.
    bool store_selection_set(int slot);
    std::size_t recall_selection_set(int slot, bool additive = false);
    [[nodiscard]] std::vector<int> selection_set_slots() const;
    // Selection set names (ADR-1494): optional, per slot and scene, shown in the Edit menu and the
    // notifications. An empty name clears it; clearing the set clears its name. Names are trimmed
    // and at most 64 bytes. Returns false for a bad slot or no project.
    bool name_selection_set(int slot, std::string_view name);
    [[nodiscard]] std::string selection_set_name(int slot) const;
    // Selects from the primary selection to `to` in hierarchy order (Shift+click); `to` becomes primary.
    void select_range(scene::Entity to);
    // ADR-1246. Select All (Ctrl+A) selects every entity that can be picked (not hidden or locked
    // in Studio; a prefab instance counts as one object); Invert (Ctrl+I) selects the pickable
    // entities that are not selected. Select Similar (Shift+G, as in Blender; Unreal's "Select All
    // With Same Mesh") adds every pickable entity sharing the primary's prefab, mesh asset and
    // index (or primitive), sprite texture or light type. Each returns the new selection size.
    // Edit > Select Similar By (ADR-1483) picks the criterion instead: the same material asset
    // (mesh renderers; an empty slot matches meshes using their own material), every authored tag
    // of the primary, or the same set of component types.
    // Transform tools (ADR-1248), each one undo step on the top-level selected objects:
    // Move to View (Ctrl+Alt+F) puts the primary at the camera's focus point, the rest keeping
    // their offsets; Align With View gives them the viewport camera's position and rotation (3D;
    // aim a camera or light from where you look); Align moves each object's world bounds so its
    // min, centre or max on `axis` (0 = X, 1 = Y, 2 = Z) matches the primary's; Distribute spaces
    // three or more objects' centres evenly between the outermost two, or with `equal_gaps`
    // (ADR-1488) leaves the same space between neighbouring objects' bounds. Return how many were
    // handled.
    enum class AlignEdge : std::uint8_t { Min, Center, Max };
    std::size_t move_selected_to_view();
    std::size_t align_selected_with_view();
    std::size_t align_selected(int axis, AlignEdge edge);
    std::size_t distribute_selected(int axis, bool equal_gaps = false);
    // Hierarchy walking and reset (ADR-1249). Select Parent ([) replaces each selected object with
    // its parent (top-level objects stay); Select Children (]) replaces each with its direct
    // children, or every descendant when `whole_hierarchy` (Edit menu), keeping childless ones.
    // Reset Transform (Alt+R) sets the top-level selected objects' local position to 0, rotation to
    // identity and scale to 1 as one undo step. Each returns the selection size / objects reset.
    std::size_t select_parent();
    // Selection history (ADR-1253): Studio calls note_selection_history() every frame, recording
    // the previous selection whenever it changes (64 entries). selection_history_step() goes
    // back (Alt+Left) or forward (Alt+Right), skipping deleted objects; returns false at the end.
    void note_selection_history();
    bool selection_history_step(bool forward);
    [[nodiscard]] bool can_step_selection_history(bool forward) const noexcept;
    std::size_t select_children(bool whole_hierarchy = false);
    std::size_t reset_selected_transform();
    // Snap to Grid (ADR-1252): rounds each top-level selected object's world position to the
    // gizmo move step (Snap settings), keeping rotation and scale; 2D scenes keep their depth.
    // One undo step; returns how many objects were handled (0 when the step is not positive).
    std::size_t snap_selected_to_grid();
    // Selection measurements for the status bar (ADR-1259): the world bounds size of the
    // top-level selection (meshes and sprites under it), and for exactly two objects the distance
    // and offset between their pivots. Not computed past kMeasureMaxRoots objects (measured=false).
    struct SelectionMeasure {
        std::size_t objects{0};
        bool measured{false};
        math::Vec3 size{};
        bool pair{false};
        math::Vec3 delta{}; // second minus first pivot, world space
        float distance{0};
    };
    static constexpr std::size_t kMeasureMaxRoots = 256;
    [[nodiscard]] SelectionMeasure measure_selection();
    // "1.00 x 2.00 x 1.00 m" plus "4.50 m apart" for a pair; empty without a selection.
    [[nodiscard]] std::string selection_measure_label();
    std::size_t select_all();
    // Entity clipboard (ADR-1247): Ctrl+C / Ctrl+X / Ctrl+V. Copy puts the top-level selected
    // subtrees (with world placement) on the system clipboard as "gamut.entities" JSON and in
    // Studio; paste reads the system clipboard first, or `text` when given, and adds the objects
    // with new UUIDs (references among them remapped) next to the selection, keeping their world
    // transform, as one undo step. Cut is copy then delete. Each returns how many roots it handled.
    std::size_t copy_selected();
    std::size_t cut_selected();
    std::size_t paste_entities(std::string_view text = {});
    [[nodiscard]] std::string copy_selected_text();
    [[nodiscard]] bool can_paste_entities() const;
    std::size_t invert_selection();
    enum class SimilarBy : std::uint8_t { Kind, Material, Tags, Components };
    std::size_t select_similar(SimilarBy by = SimilarBy::Kind);
    // Selects pickable entities whose bounds centre projects inside the viewport-pixel rectangle
    // a..b (prefab parts select their instance). Returns how many were added.
    std::size_t box_select(math::Vec2 a, math::Vec2 b, math::Vec2 viewport_size, bool additive = false);
    // Applies the change made to `primary` since snapshot `before` (Scene::save_entity) to the
    // other selected entities, field by field (the inspector calls this while several are selected).
    void apply_multi_edit(scene::Entity primary, const json::Value& before);
    // Every entity in hierarchy (depth-first) order.
    [[nodiscard]] std::vector<scene::Entity> hierarchy_order();

    // ---- component clipboard (Inspector right-click on a component header) ----
    // `type` is the component's serialized name (e.g. "Light", "RigidBody"). Copy keeps the
    // values in Studio (and as JSON text on the system clipboard); Paste Values overwrites the
    // same component on `e`, or adds it when missing; Reset restores a freshly added
    // component's values. Paste and Reset are one undo step each and mark prefab overrides.
    bool copy_component(scene::Entity e, std::string_view type);
    [[nodiscard]] bool can_paste_component(scene::Entity e, std::string_view type = {});
    [[nodiscard]] Status paste_component(scene::Entity e);
    // Pastes the copied component onto every selected object (adding it where missing) as one
    // undo step, all or nothing (ADR-1254).
    [[nodiscard]] Status paste_component_to_selection();
    [[nodiscard]] Status reset_component(scene::Entity e, std::string_view type);
    [[nodiscard]] const std::string& component_clipboard_type() const noexcept { return component_clipboard_type_; }

    // ---- play mode ----
    void play();
    void pause();
    void stop();
    [[nodiscard]] PlayState play_state() const noexcept { return play_state_; }
    // Advances a paused game by one fixed step (1/60 s by default) and stays paused (Play > Step
    // Frame, F6). Not available while hosting a network session or stopped in the debugger.
    // Returns false when nothing was stepped.
    bool step_frame();
    [[nodiscard]] bool can_step_frame() const noexcept;
    // Play > Play From Here: starts Play with the player standing where the editor
    // camera looks (its orbit target, dropped onto the mesh or terrain below it, ADR-1204; 2D: the view centre). The
    // player is the entity with a CharacterController (3D) or CharacterController2D (2D) whose
    // name contains "player", else the first one, else an entity named "Player". Only the play
    // copy moves; the authored scene is unchanged. Returns false, and starts nothing, when not
    // editing or when the scene has no player.
    bool play_from_here();
    // The player entity play_from_here would move in `s` (null when there is none).
    [[nodiscard]] scene::Entity find_play_spawn_player(scene::Scene& s) const;
    // Game time multiplier for offline Play (0.05-4; Play > Time Scale). Recordings store the
    // scaled time, so replays match. Network play always runs at 1x (clients would fall out of sync).
    // Remembered per project with Play > Language (ADR-1059).
    void set_play_time_scale(float scale);
    [[nodiscard]] float play_time_scale() const noexcept { return play_time_scale_; }
    [[nodiscard]] float effective_play_time_scale() const noexcept;
    // Language Play starts in (Play > Language, ADR-0561): empty = the project's default_locale,
    // gameui::kPseudoLocale = pseudo-localized text. While playing, the change applies at once.
    // Remembered per project in .gamut/play_settings.json (ADR-1059), restored when the project
    // opens; the project's settings and its exports are unchanged.
    // False when playing and the running game has no table for `code`.
    bool set_play_locale(std::string code);
    [[nodiscard]] const std::string& play_locale() const noexcept { return play_locale_; }
    // Reads/writes .gamut/play_settings.json for the open project (ADR-1059); defaults remove it.
    void load_play_settings();
    void save_play_settings() const;
    // Locale codes with a string table in assets/localization (sorted), for the menu.
    [[nodiscard]] std::vector<std::string> project_locales() const;

    // String Tables window (ADR-0562): every key of every assets/localization table in
    // one grid. Edits rewrite the .vstrings file at once (layout kept, see
    // gameui::set_table_string), so Play picks them up through hot reload, and each edit is one
    // step of the window's own undo history. The history is cleared when a file changes outside
    // the window.
    struct StringTableColumn {
        std::string locale;
        std::string name;  // the table's "name"
        std::string error; // parse error; the column is read-only then
        gameui::StringTable table;
        std::size_t missing{0}; // keys of the grid this table lacks
    };
    // Re-reads the tables. Columns: the project's default locale first, then by code.
    void reload_string_tables();
    [[nodiscard]] const std::vector<StringTableColumn>& string_table_columns() const noexcept { return string_columns_; }
    // Union of every table's keys, sorted.
    [[nodiscard]] const std::vector<std::string>& string_table_keys() const noexcept { return string_keys_; }
    // Sets (nullopt: removes) one translation. Fails for an unknown locale, a table that does not
    // parse or an invalid key.
    Status set_translation(std::string_view locale, std::string_view key, const std::optional<std::string>& text);
    // Sets (nullopt or empty: removes) the translator note for `key` in the default locale's
    // table (ADR-1171); notes travel to CSV, PO and XLIFF exports. One undo step.
    Status set_string_note(std::string_view key, const std::optional<std::string>& note);
    // Adds `key` to the default locale's table with `text` (creating that table if needed).
    Status add_string_key(std::string_view key, std::string_view text);
    // The plural forms `locale`'s language uses (gameui::plural_categories) that `message` lacks in
    // its table ("few", "many" for a Russian table with only coins.one and coins.other; ADR-1550).
    [[nodiscard]] std::vector<std::string> missing_plural_forms(std::string_view locale, std::string_view message) const;
    // Adds those forms in one undo step, each starting as a copy of the message's "other" form.
    Status add_missing_plural_forms(std::string_view locale, std::string_view message);
    // Renames `from` to `to` in every table (plural forms and the note included), as one undo
    // step (ADR-1172), together with the files that use it (ADR-1482): literal keys passed to
    // loc.text / loc.plural / loc.ordinal / loc.plural_range / loc.select and :set_text_key in
    // .luau scripts, and UiText / TextRender keys in scenes and prefabs. The open scene (and, in
    // prefab mode, the prefab) is changed in memory as its own undo step instead; the scene behind
    // prefab mode is rewritten on disk and updated in memory.
    Status rename_string_key(std::string_view from, std::string_view to);
    // The open scene's UiText and TextRender keys `from` set to `to`, as one undo step; returns
    // how many objects changed.
    std::size_t rename_string_key_in_open_scene(std::string_view from, std::string_view to);
    // Removes `key` from every table, as one undo step.
    Status remove_string_key(std::string_view key);
    // Creates assets/localization/<code>.vstrings with display `name`; fails if it exists or the
    // code is not a locale code (letters, digits, '-' and '_').
    Status add_language(std::string_view code, std::string_view name);
    // CSV exchange for translators (ADR-0566): export every table as one key x locale sheet
    // (default `<project>/localization.csv`, outside assets/ so it is not imported), and import a
    // sheet back as one undo step. Empty cells never delete; new locale columns create tables.
    Result<fs::Path> export_string_sheet(const fs::Path& path = {});
    // Import also reads gettext .po and XLIFF .xlf / .xliff files (ADR-1002), one language each.
    Result<gameui::SheetImport> import_string_sheet(const fs::Path& path);
    // One language for a translation tool (ADR-1002): `format` Po or Xliff, the default locale as
    // the source text; default path `<project>/localization-<locale>.po` / `.xlf`.
    Result<fs::Path> export_string_translation(std::string_view locale, gameui::ExchangeFormat format, const fs::Path& path = {});
    // String Tables > Dialogue Strings (ADR-1191), the Studio form of `gamut strings
    // --assign-ids --write`: tags every dialogue line and choice without an `#id` in each
    // assets/**/*.vdlg, then adds the dialogue strings missing from the default locale's table.
    // Screenplays and table change as one undo step. Fails without writing when a screenplay
    // does not parse or a key would collide with an existing string.
    struct DialogueStringsReport {
        std::size_t files{0}, ids_assigned{0}, strings_added{0};
    };
    Result<DialogueStringsReport> update_dialogue_strings();
    bool string_tables_undo();
    bool string_tables_redo();
    [[nodiscard]] bool string_tables_can_undo() const noexcept { return !string_undo_.empty(); }
    [[nodiscard]] bool string_tables_can_redo() const noexcept { return !string_redo_.empty(); }
    // The project's saved mix (gamut.project "audio", ADR-0458): applied when the Studio's audio
    // starts, and the mixer survives Play.
    [[nodiscard]] audio::Mix project_audio_mix() const;
    // Writes the live mixer into gamut.project and saves it.
    [[nodiscard]] Status save_audio_mix_to_project();

    // Fixed-step interpolation in play mode (ADR-0432): smooth physics motion on displays whose
    // rate is not a multiple of the fixed rate. The Studio executable turns it on for interactive
    // runs; tests and --frames runs keep exact simulated poses. Ignored while recording,
    // replaying or hosting.
    void set_play_interpolation(bool on) noexcept { play_interpolation_ = on; }
    [[nodiscard]] bool play_interpolation() const noexcept { return play_interpolation_; }
    [[nodiscard]] const gameplay::Simulation& play_simulation() const noexcept { return sim_; }

    // ---- network play (Play > Play as Host, Window > Network) ----
    // Validated (link conditions parse, a password needs encryption); applies to the next Play.
    [[nodiscard]] Status set_net_settings(NetPlaySettings settings);
    [[nodiscard]] const NetPlaySettings& net_settings() const noexcept { return net_settings_; }
    // Starts play mode as a listen server (the settings' mode becomes Host).
    void play_host();
    // The running session's server (null when offline or editing).
    [[nodiscard]] const net::NetServer* play_server() const noexcept { return play_server_.get(); }
    // Public key players pin with --server-key (hex; empty for insecure or before hosting).
    [[nodiscard]] const std::string& server_key() const noexcept { return server_key_; }
    // Join command for other machines/terminals, e.g. "gamut run <project> --connect 127.0.0.1:27960 ...".
    [[nodiscard]] std::string join_command() const;
    // Window > Profiler (ADR-0061): rolling frame-time graph with p50/p95/p99, per-scope CPU
    // timings (systems, scripts, render passes), GPU wait, memory and GPU resource counters.
    void set_show_profiler(bool show) noexcept {
        show_profiler_ = show;
        profiler_focus_ = show;
    }
    [[nodiscard]] bool show_profiler() const noexcept { return show_profiler_; }
    [[nodiscard]] profiler::FrameReport profiler_report() const;
    void set_profiler_paused(bool paused) noexcept;
    [[nodiscard]] bool profiler_paused() const noexcept;
    // Keeps every zone of the next `frames` editor frames and writes them as a Chrome/Perfetto
    // trace to <project>/.gamut/profiles/trace-<time>.json; last_profile_trace() is its path.
    void record_profile_trace(std::size_t frames = 300);
    [[nodiscard]] bool recording_profile_trace() const noexcept;
    [[nodiscard]] const std::filesystem::path& last_profile_trace() const noexcept { return last_profile_trace_; }
    // Remote profiling (ADR-0964): watch a Player started with --profile-port. `address` is
    // host[:port] (default port net::kDefaultProfilePort); `transport` replaces UDP in tests.
    // The Profiler then shows the player's report (Target: Remote) until disconnected.
    Status connect_remote_profiler(std::string_view address, std::unique_ptr<net::Transport> transport = nullptr);
    void disconnect_remote_profiler() noexcept;
    // Remote inspector (ADR-1069): ask the connected Player for its scene tree or one entity's
    // component values; the answers land in remote_profiler()->scene() / entity(). False while
    // no Player is connected.
    bool request_remote_scene();
    bool request_remote_entity(const Uuid& id);
    [[nodiscard]] const Uuid& remote_inspected_entity() const noexcept { return remote_inspect_selected_; }
    [[nodiscard]] const net::ProfileClient* remote_profiler() const noexcept { return remote_profiler_.get(); }
    // Profiler > Memory (ADR-0565): what Studio holds now, by category (GPU textures and meshes by
    // asset, other GPU memory, decoded audio clips, ECS component storage per scene, script heaps)
    // with the largest items. take_memory_snapshot() keeps the last kMaxMemorySnapshots captures to
    // compare; save_memory_snapshot() writes one to <project>/.gamut/profiles/memory-<time>.json.
    static constexpr std::size_t kMaxMemorySnapshots = 8;
    [[nodiscard]] memory::MemorySnapshot capture_memory_snapshot(std::string label = {}) const;
    const memory::MemorySnapshot& take_memory_snapshot(std::string label = {});
    [[nodiscard]] const std::vector<memory::MemorySnapshot>& memory_snapshots() const noexcept { return memory_snapshots_; }
    void clear_memory_snapshots() noexcept { memory_snapshots_.clear(); }
    Result<std::filesystem::path> save_memory_snapshot(std::size_t index);
    // ---- autosave & crash recovery ----
    // Unsaved edits of the open scene are written every autosave_interval() seconds to
    // <project>/.gamut/autosave/; saving or discarding removes the copy. Opening a scene whose
    // autosave is newer than the file offers recovery (a crash or kill left it behind).
    void set_autosave_interval(float seconds) noexcept { autosave_seconds_ = std::max(seconds, 0.0f); }
    [[nodiscard]] float autosave_interval() const noexcept { return autosave_seconds_; }
    [[nodiscard]] Status autosave_now();
    [[nodiscard]] fs::Path autosave_path(std::string_view scene_path) const;
    [[nodiscard]] bool recovery_available() const noexcept { return recovery_.has_value(); }
    [[nodiscard]] std::string recovery_scene() const { return recovery_ ? recovery_->scene : std::string(); }
    // Replaces the open scene with the autosaved copy (left unsaved so the user can review it).
    [[nodiscard]] Status recover_autosave();
    void discard_autosave();
    // Fatal error (e.g. the GPU device was lost): writes unsaved scene edits to the autosave slot
    // so the next session offers to recover them, logs `reason`, and returns a one-line summary
    // of what was kept for the error message.
    [[nodiscard]] std::string save_for_fatal_error(std::string_view reason);
    // Prefab mode (ADR-1428): unsaved edits of the open prefab are autosaved on the same interval
    // to <project>/.gamut/autosave/prefabs/; Save prefab and Discard remove the copy. Opening a
    // prefab whose copy is newer than the prefab file offers to recover it, and opening a project
    // names the prefabs that have one.
    [[nodiscard]] fs::Path prefab_autosave_path(std::string_view prefab_path) const;
    [[nodiscard]] Status autosave_prefab_now();
    [[nodiscard]] bool prefab_recovery_available() const noexcept { return prefab_recovery_.has_value(); }
    [[nodiscard]] std::string prefab_recovery_path() const { return prefab_recovery_ ? prefab_recovery_->scene : std::string(); }
    // Replaces the open prefab stage with the autosaved copy, left unsaved for review.
    [[nodiscard]] Status recover_prefab_autosave();
    void discard_prefab_autosave();
    // Prefab asset paths that have an autosaved copy waiting, sorted.
    [[nodiscard]] std::vector<std::string> prefab_autosaves() const;

    // ---- Studio preferences, interface size and guidance (guide.cpp) ----
    // Interface size as a multiple of 100 % (on top of the display scale). Applied from the next
    // frame and saved to the preferences file. Ctrl+= / Ctrl+- / Ctrl+0 step through kUiScales.
    void set_ui_scale(float scale);
    // Edit > Preferences (ADR-0510): interface size, experience, redraw, autosave and
    // code editor in one window. set_autosave_preference() is the saved autosave interval (it
    // overrides EditorOptions::autosave_seconds on later starts); reset_preferences() restores
    // every one of them to the defaults.
    void open_preferences();
    // Console variables and commands (ADR-0512). The Console's input line runs
    // run_console_line(): "help", "stats", "r.quality high", "play"... Output goes to the Console.
    [[nodiscard]] cvar::Registry& console_vars() noexcept { return cvars_; }
    Result<std::string> run_console_line(std::string_view line);
    // Game view size used while playing (index into kGameViewSizes; saved with the preferences).
    void set_game_view_size(std::size_t index);
    [[nodiscard]] std::size_t game_view_size() const noexcept { return game_view_size_; }
    // Device simulator (ADR-1155): turn a simulated device to landscape, and show its frame
    // (rounded corners, notch or camera cutout, safe-area outline) over the game image. Both
    // are saved with the preferences. While playing on a device the scene's UI gets its safe
    // insets, so canvases with use_safe_area and ui.safe_area() behave as on the phone.
    void set_game_view_landscape(bool landscape);
    [[nodiscard]] bool game_view_landscape() const noexcept { return game_view_landscape_; }
    void set_device_frame_visible(bool visible);
    [[nodiscard]] bool device_frame_visible() const noexcept { return device_frame_visible_; }
    // The current size with the device orientation applied.
    [[nodiscard]] GameViewSize current_game_view_size() const noexcept;
    [[nodiscard]] const DeviceProfile* game_view_device() const noexcept;
    // The current device's safe insets for its orientation (zero without a device).
    [[nodiscard]] DeviceInsets game_view_device_insets() const noexcept;
    // Built-in sizes followed by the user's devices (ADR-1215).
    [[nodiscard]] std::size_t game_view_size_count() const noexcept { return std::size(kGameViewSizes) + custom_devices_.size(); }
    [[nodiscard]] GameViewSize game_view_size_at(std::size_t index) const noexcept;
    [[nodiscard]] const DeviceProfile* device_profile(int device) const noexcept;
    // Adds or replaces (same name) a device of your own; returns its game view size index, or
    // nothing when the name is empty, the size is zero or there are kMaxCustomDevices already.
    std::optional<std::size_t> add_custom_device(CustomDevice device);
    bool remove_custom_device(std::size_t position);
    [[nodiscard]] const std::vector<CustomDevice>& custom_devices() const noexcept { return custom_devices_; }
    // True while playing with a size other than Free: the viewport texture follows that size.
    [[nodiscard]] bool game_view_sized() const noexcept {
        return play_state_ != PlayState::Editing && game_view_size_ != 0 && game_view_size_ < game_view_size_count();
    }
    [[nodiscard]] std::uint32_t viewport_texture_width() const noexcept { return viewport_w_; }
    [[nodiscard]] std::uint32_t viewport_texture_height() const noexcept { return viewport_h_; }
    [[nodiscard]] bool preferences_open() const noexcept { return show_preferences_; }
    void set_autosave_preference(float seconds);
    void reset_preferences();
    // Keyboard shortcuts (ADR-0582): Edit > Preferences > Keyboard Shortcuts rebinds
    // them; changes are saved to the preferences file at once. Menus and the command search show
    // the current chord. shortcut_pressed() is true on the frame the chord goes down.
    [[nodiscard]] const ShortcutMap& shortcuts() const noexcept { return shortcuts_; }
    void set_shortcut(ShortcutAction action, std::size_t slot, KeyChord chord);
    void reset_shortcut(ShortcutAction action);
    void reset_shortcuts();
    [[nodiscard]] bool shortcut_pressed(ShortcutAction action) const;
    // Recording a new chord for (action, slot) from the next key press; Escape cancels and
    // Backspace clears. Studio shortcuts are off while recording.
    void begin_shortcut_capture(ShortcutAction action, std::size_t slot);
    // Binds the chord and removes it from the commands that had it (ADR-1180); one save.
    std::vector<ShortcutAction> move_shortcut(ShortcutAction action, std::size_t slot, const KeyChord& chord);
    void cancel_shortcut_capture() noexcept { shortcut_capture_.reset(); }
    [[nodiscard]] bool shortcut_capturing() const noexcept { return shortcut_capture_.has_value(); }
    // Keymaps (ADR-1177): presets (Blender, Unity, Unreal, Godot) replace every binding; keymap
    // files hold every action, so a team can share one. Import returns the entries it skipped.
    bool apply_keymap_preset(std::string_view id);
    Status export_keymap(const fs::Path& path, std::string_view name) const;
    Result<std::vector<std::string>> import_keymap(const fs::Path& path);
    [[nodiscard]] fs::Path default_keymap_file() const;
    // Ragdolls (Inspector card): one undoable step each. make_ragdoll returns the body parts
    // configured (0 when no humanoid skeleton is found under `root`).
    [[nodiscard]] bool can_make_ragdoll(scene::Entity root) const;
    [[nodiscard]] std::size_t ragdoll_bone_count(scene::Entity root) const;
    std::size_t make_ragdoll(scene::Entity root);
    bool set_ragdoll_mode(scene::Entity root, physics::RagdollComponent::Mode mode);
    std::size_t remove_ragdoll(scene::Entity root);
    // Play mode only: stands a fallen passive/powered ragdoll back up (ADR-0158), blending from the
    // lying pose to the animation. Not an edit (no undo step); false with a notice when it cannot.
    bool ragdoll_get_up(scene::Entity root);
    // Foot placement (Inspector "Feet on the ground" card, ADR-0163): one undoable step each.
    // add_foot_placement returns the feet configured (0 with a notice when none are found).
    std::size_t add_foot_placement(scene::Entity root);
    std::size_t remove_foot_placement(scene::Entity root);
    bool set_foot_locking(scene::Entity root, bool on);
    [[nodiscard]] std::size_t foot_contact_count(scene::Entity root) const;
    // IK rig (Inspector "IK rig" card, ADR-0487). add_ik_rig builds hand/foot targets with poles
    // and a head look-at (animation::make_humanoid_ik_rig) as one undo step; remove_ik_rig undoes
    // it as another. While the selection is one of a character's IK targets or poles (or the
    // character itself, once it has a rig), Studio solves its IK every frame in edit mode, so
    // dragging a target poses the limb; the pose is a preview and returns to the authored pose
    // when the selection leaves the character, on save and on Play. keep_ik_pose writes the
    // solved pose into the bones as one undo step (for posing stills and sequencer keys).
    animation::IkRigReport add_ik_rig(scene::Entity root, const animation::IkRigOptions& options = {});
    std::size_t remove_ik_rig(scene::Entity root);
    [[nodiscard]] bool has_ik_rig(scene::Entity root);
    void set_ik_posing_enabled(bool on);
    [[nodiscard]] bool ik_posing_enabled() const noexcept { return ik_posing_enabled_; }
    [[nodiscard]] scene::Entity ik_posing_root(); // character being posed, or null
    bool keep_ik_pose();
    void update_ik_posing();
    // Skeleton and skinning (Inspector "Skeleton and skinning" card, ADR-0206).
    // skinned_model_of: the model asset of the first skinned mesh in `root`'s subtree (nil when none).
    [[nodiscard]] Uuid skinned_model_of(scene::Entity root);
    // Every SkinnedMesh in the subtree switches to `mode` in one undoable step; returns the count.
    std::size_t set_skinning_method(scene::Entity root, animation::SkinningMode mode);
    // Writes `edits` as the model's next skeleton migration (`<model>.rigN.vrig` next to it, tied
    // to the current skeleton layout), lists it in the model's import settings and re-imports.
    // Edits are tried on a copy first, so an unsafe edit changes nothing. Returns the new file's
    // path relative to assets/.
    Result<std::string> add_skeleton_migration(const Uuid& model, std::span<const assets::BoneEdit> edits,
                                               std::string description = {});
    // Bakes (or binds) a corrective shape driven by one joint's angle (ADR-0220): tried on a copy
    // of the imported model first, then listed in the model's import settings and re-imported.
    // Returns the full-angle shape's name.
    Result<assets::CorrectiveReport> add_corrective(const Uuid& model, const assets::CorrectiveSettings& corrective);
    // LBS against DQS collapsed-triangle counts of `model` with `bone` rolled and bent (degrees).
    struct DeformationCheck {
        std::string bone;
        std::size_t collapsed_linear{0}, collapsed_dual_quaternion{0}, triangles{0};
    };
    [[nodiscard]] Result<DeformationCheck> check_deformation(const Uuid& model, std::string_view bone, float roll_degrees,
                                                             float bend_degrees);
    // Viewport skeleton tools (ADR-0208). Lines from every bone of the skinned character under
    // `root` to its parent bone, in the current scene pose, coloured by role (sockets yellow, IK
    // targets and poles cyan, mechanical orange, face pink, secondary green, others grey); the
    // `highlight` bone is drawn white.
    struct OverlayLine {
        math::Vec3 a, b;
        math::Color color;
    };
    [[nodiscard]] std::vector<OverlayLine> skeleton_overlay_lines(scene::Entity root, std::string_view highlight = {});
    // Skinned vertices of `root`'s meshes in the current scene pose (CPU-skinned with the scene's
    // joint transforms), coloured by `bone`'s weight (blue 0 .. red 1), or by dominant joint when
    // `bone` is empty. Evenly subsampled to at most `max_points`.
    struct WeightPoint {
        math::Vec3 position;
        float weight{0};
        math::Color color;
    };
    [[nodiscard]] std::vector<WeightPoint> weight_overlay_points(scene::Entity root, std::string_view bone, std::size_t max_points = 4000);
    // Pose editing on the scene's joint entities, one undo step each: pose_bone sets a bone's
    // local rotation; reset_skeleton_pose restores every bone's rest transform from the model.
    bool pose_bone(scene::Entity root, std::string_view bone, math::Quat local_rotation);
    std::size_t reset_skeleton_pose(scene::Entity root);
    // Socket editing: writes the socket's (or IK target's, or helper's) local transform as it is
    // in the scene into a skeleton migration (BoneEdit::Op::Move), so the model keeps it on
    // re-import. Deforming joints are refused.
    Result<std::string> save_socket_transform(scene::Entity root, std::string_view socket);
    // Vehicles (Inspector "Drivable vehicle" card, ADR-0166). make_vehicle runs
    // physics::make_vehicle in one undoable step (wheels it creates are removed by undo) and
    // returns the wheel count; set_vehicle_player_input toggles keyboard/gamepad driving.
    std::size_t make_vehicle(scene::Entity chassis);
    bool set_vehicle_player_input(scene::Entity chassis, bool on);
    // Hair panel (ADR-0568): strand hair (groom::GroomComponent) without typing region lists.
    // hair_target is where new hair goes: the head joint of a character (a descendant named
    // "head"), else `e` itself. add_hair adds a Groom with `look` there as one undo step and
    // returns that entity (null when `e` is not alive); an object that already has hair keeps it.
    // set_hair replaces the component as one undo step (false if `e` has no Groom).
    [[nodiscard]] scene::Entity hair_target(scene::Entity e);
    scene::Entity add_hair(scene::Entity e, HairLook look = HairLook::Short);
    bool set_hair(scene::Entity e, const groom::GroomComponent& hair, std::string label);
    // What the hair costs and what may be wrong with it, from the grown groom (cached until the
    // component changes).
    struct HairRegionRow {
        std::string region;
        std::uint32_t guides{0}, strands{0}, points{0};
    };
    struct HairReport {
        std::vector<HairRegionRow> regions;
        groom::GroomStats total;
        std::size_t bytes{0};    // CPU groom data plus the per-frame strand buffer at full LOD
        double build_ms{0};      // growing time on this machine
        std::vector<std::string> warnings;
    };
    [[nodiscard]] const HairReport& hair_report(scene::Entity e);
    // ADR-1930: writes `e`'s grown hair to `path` (relative to assets/, ".vgroom" added when
    // missing) and points the component at it (`asset`) as one undo step; the Groom then draws
    // the file, and edits to the file reload live. Returns the asset path. Hair on a character
    // mesh (surface Mesh, ADR-1934) saves the groom the viewport grew on the skinned surface, in
    // mesh space, so it fails until the viewport has drawn that hair.
    Result<std::string> save_hair_groom(scene::Entity e, std::string path);
    // ADR-2629: puts a Groom drawing `asset` (a .vgroom in the character's mesh space) on the first
    // skinned mesh under `root`, growing on that mesh; one undo step. Returns the entity, or null
    // when `root` has no skinned mesh.
    scene::Entity attach_groom_file(scene::Entity root, const std::string& asset);
    // ADR-1936: converts the Alembic groom `abc` (a file path, or a path inside the project's
    // assets folder) to the .vgroom `path` (relative to assets/, ".vgroom" added; empty uses
    // "hair/<file stem>.vgroom") and points `e`'s Groom at it as one undo step. `scale` turns file
    // units into metres (0.01 for centimetres). On surface Head the roots' fitted sphere is moved to
    // the procedural head (and head_radius set to it); on surface Mesh the roots stay in the file's
    // space, which must be the mesh's.
    Result<std::string> import_hair_alembic(scene::Entity e, std::string abc, std::string path = {}, float scale = 0.01f);
    // ADR-1933: keyframing the hair rig stored in the groom file `e` draws. Each edit rewrites
    // the .vgroom (which reloads live) as one undo step; undo writes the file back as it was.
    // `layer` indexes the file's layers. hair_file_rig lists every layer's joints and clips.
    struct HairRigClipInfo {
        std::string name;
        float duration{0};
        bool loop{true};
        std::vector<float> keys; // key times, ascending
    };
    struct HairRigLayerInfo {
        std::string layer;
        std::uint32_t joints{0};
        std::vector<std::uint32_t> roots; // joints without a parent (one per chain)
        std::vector<HairRigClipInfo> clips;
    };
    [[nodiscard]] Result<std::vector<HairRigLayerInfo>> hair_file_rig(scene::Entity e);
    // Builds auto chains through `layer`'s guides (groom::make_layer_rig) and stores them as the
    // layer's rig, replacing any rig and clips it had; the component plays the file's rig.
    Status add_hair_file_rig(scene::Entity e, std::size_t layer, std::uint32_t chains = 12, std::uint32_t joints_per_chain = 6);
    // Sets `joint`'s rotation (relative to its bind pose) in `clip`'s key at `time` seconds
    // (groom::set_rig_key: a missing clip or key is created from the pose the clip has there).
    // The component then plays the file's rig and that clip.
    Status key_hair_joint(scene::Entity e, std::size_t layer, std::string_view clip, float time, std::uint32_t joint, math::Quat rotation);
    Status delete_hair_key(scene::Entity e, std::size_t layer, std::string_view clip, float time);
    // The rotations `clip` gives every joint of `layer` at `time` (the bind pose without keys).
    [[nodiscard]] Result<std::vector<math::Quat>> hair_rig_pose(scene::Entity e, std::size_t layer, std::string_view clip, float time);
    // Live LOD readout (ADR-1627): what strand level of detail chose for `e`'s hair the last time
    // the viewport drew it (nullopt before that, or when `e` has no Groom).
    [[nodiscard]] std::optional<runtime::GroomLodReport> hair_lod(scene::Entity e);
    // ADR-2313: the viewport hair brush. With the tool on, dragging over the hair of the selected
    // Groom (one that draws a groom file, `asset`) sculpts the file's guides with groom::apply_stroke
    // along the drag, one undo step per stroke, and the hair reloads live. Shift inverts Length
    // (grows instead of shortening). Radius and value are in metres, in the entity's space.
    struct HairBrushSettings {
        groom::BrushOp op{groom::BrushOp::Comb};
        float radius{0.025f};
        float strength{0.5f};
        float value{0.05f}; // Cut: kept length; Curl: radius
        bool mirror_x{false};
        bool affect_tips{false};
    };
    [[nodiscard]] HairBrushSettings& hair_brush() noexcept { return hair_brush_; }
    void set_hair_brush_tool(bool on) noexcept { hair_brush_tool_ = on; }
    [[nodiscard]] bool hair_brush_tool() const noexcept { return hair_brush_tool_; }
    // The Groom the brush works on: the selection's (or its hair target's) when it draws a file.
    [[nodiscard]] scene::Entity hair_brush_target();
    // ADR-2314: the Hair panel preview of the Groom it shows, on a neutral head in its own view.
    // Renders made, strands drawn in the last one, and the texture (null before the first).
    [[nodiscard]] std::uint64_t hair_preview_renders() const noexcept;
    [[nodiscard]] std::uint32_t hair_preview_strands() const noexcept;
    [[nodiscard]] rhi::TextureHandle hair_preview_texture() const noexcept;
    void orbit_hair_preview(float yaw_degrees, float pitch_degrees);
    // Points the preview at `e` (the Hair panel does this every frame it draws it).
    void set_hair_preview_entity(scene::Entity e);
    // The first point of `e`'s groom file guides within the brush radius of the world-space ray
    // (nullopt when it misses), in world space.
    [[nodiscard]] std::optional<math::Vec3> hair_brush_hit(scene::Entity e, math::Vec3 ray_origin, math::Vec3 ray_direction);
    // One stroke along `world_path` on every layer of `e`'s groom file, as one undo step. Authored
    // strands move with their guides; guide caches are offsets and keep playing. Fails when the
    // brush touches no guide.
    Status brush_hair(scene::Entity e, std::span<const math::Vec3> world_path, bool invert = false, groom::EditStats* stats = nullptr);
    // Face panel (ADR-0569): emotions, reactions, eyes and lip sync of a character's face
    // (animation::ExpressionComponent, EyesComponent, LipSyncComponent). face_root is the
    // character the selection belongs to: the nearest of `e` and its ancestors with one of those
    // components or an Animator. add_face adds the missing three there as one undo step and
    // returns it. set_face_emotion edits Expression.emotion (a name or a mix such as
    // "happy 0.6, surprised 0.3") and, when >= 0, its intensity, as one undo step; during Play it
    // changes the running face instead. Previewing runs the face live while editing (through the
    // Animation preview, so the character needs an Animator); face_react and face_say act on the
    // previewed or playing face and return false otherwise. Ending the preview puts the LipSync
    // component back as it was, so nothing a preview does is saved.
    [[nodiscard]] scene::Entity face_root(scene::Entity e);
    scene::Entity add_face(scene::Entity e);
    bool set_face_emotion(scene::Entity root, std::string emotion, float intensity = -1.0f);
    bool begin_face_preview(scene::Entity root);
    void end_face_preview();
    [[nodiscard]] bool face_previewing() noexcept;
    bool face_react(scene::Entity root, std::string_view reaction);
    bool face_say(scene::Entity root, std::string_view line);
    // Voice clips for Speech (ADR-1625). face_voice_clips lists the project's audio assets
    // (assets-relative paths, sorted). face_say_voice says `line` (empty: from the recording
    // alone) aligned to `clip`'s loudness, like entity:speak{voice = clip}, and plays the clip at
    // the character on the Voice bus when an audio engine is running. The clip is decoded and
    // analysed once per path (face_forget_voices drops the cache, e.g. after the file changed).
    // Fails with a message when nothing is previewed or playing, or the clip cannot be read.
    [[nodiscard]] std::vector<std::string> face_voice_clips();
    Status face_say_voice(scene::Entity root, std::string_view line, const std::string& clip);
    void face_forget_voices() noexcept { face_voices_.clear(); }
    // Blend shapes (ADR-1637): every morph target of the meshes under `root` with the weight it
    // has this frame, meshes in hierarchy order and targets in mesh order. Empty unless the face
    // is previewed or playing (targets are resolved by the running animation system).
    struct FaceBlendShape {
        std::string mesh;  // the mesh entity's name
        std::string shape; // the target's name, or "#<index>" when unnamed
        float weight{0};
    };
    [[nodiscard]] std::vector<FaceBlendShape> face_blend_shapes(scene::Entity root);
    // Live face (ADR-1387): connect_live_face opens a Live Link Face receiver (ADR-1162) on `port`
    // (0 = any free port) and drives `root`'s face performance (ADR-1165) from it, with the
    // stream's newest tracked frame each Studio frame (One Euro smoothing when `smooth`). While
    // editing it starts the face preview, so the FacePerformance component it adds is removed
    // again when the preview ends; ending the preview, closing the Face panel or losing the
    // character disconnects. pump_live_face reads and applies waiting packets (the Face panel calls
    // it every frame) and returns the frames applied.
    struct LiveFaceLink {
        bool connected{false};
        Uuid root;
        std::uint16_t port{0};
        std::uint64_t received{0}, rejected{0}, applied{0}, untracked{0};
        std::string subject, error;
        bool smooth{true};
    };
    bool connect_live_face(scene::Entity root, std::uint16_t port = anatomy::capture::kLiveLinkFacePort, bool smooth = true);
    void disconnect_live_face();
    std::size_t pump_live_face();
    [[nodiscard]] const LiveFaceLink& live_face_link() const noexcept { return live_face_; }
    // Navigation panel (ADR-0570). navigation_tools() is the navmesh the panel reads: the play
    // session's while playing, else the edit-mode preview, built now if it is missing or stale
    // (null only when the build failed; the error goes to the console). nav_surface finds the
    // scene's NavMeshSurface; ensure_nav_surface adds a "Navigation" object with one (one undo
    // step) when there is none. set_nav_surface replaces its settings as one undo step.
    // rebuild_navmesh builds again now. test_nav_path finds a path between two points, keeps it
    // for the viewport overlay and reports it; nav_problems lists what stops agents walking.
    [[nodiscard]] navigation::NavigationSystem* navigation_tools();
    [[nodiscard]] scene::Entity nav_surface();
    scene::Entity ensure_nav_surface();
    bool set_nav_surface(const navigation::NavMeshSurfaceComponent& surface, std::string label);
    Status rebuild_navmesh();
    struct NavPathTest {
        bool found{false}, partial{false};
        std::vector<math::Vec3> points;
        float length{0};
        math::Vec3 from, to;
    };
    const NavPathTest& test_nav_path(math::Vec3 from, math::Vec3 to);
    [[nodiscard]] const NavPathTest& nav_path_test() const noexcept { return nav_path_; }
    void clear_nav_path_test() noexcept { nav_path_ = {}; }
    [[nodiscard]] std::vector<std::string> nav_problems();
    // NavLinks and NavArea volumes from the panel (ADR-1624). add_nav_link creates a "Nav Link"
    // object at `from` whose link runs to `to` (world positions; each end moves onto the navmesh
    // when the navmesh has a point within 1 m across and 2 m up or down), with the named preset
    // (unknown names use the first). add_nav_area creates a "Nav Area" box of `size` centred on
    // `centre`. Both are one undo step and return the new object. nav_links reports every link
    // with its world ends and whether each end reaches the navmesh within the link's radius.
    scene::Entity add_nav_link(math::Vec3 from, math::Vec3 to, std::string_view preset = {});
    scene::Entity add_nav_area(math::Vec3 centre, math::Vec3 size, std::string_view preset = {});
    struct NavLinkReport {
        scene::Entity entity;
        std::string name, tag;
        math::Vec3 start, end;
        float length{0};
        bool start_on_navmesh{false}, end_on_navmesh{false}, bidirectional{true}, enabled{true};
    };
    [[nodiscard]] std::vector<NavLinkReport> nav_links();

    // Embodiment panel (ADR-1444): the Embodied characters of the scene and, during Play, the
    // live balance of one: its strategy, stability margin and the strength left in each joint
    // (injury and fatigue), with a push, an injury and healing to try. The calls fail with a
    // message when the entity has no running controller (it needs Embodied and a Ragdoll, in Play).
    struct EmbodyBone {
        scene::Entity bone;
        std::string name;
        float injury{0}, capacity{1}, strength{1};
    };
    struct EmbodyStatus {
        bool embodied{false}; // has an Embodied component
        bool running{false};  // its controller is built and stepping (Play)
        std::string strategy; // embody::strategy_name: "ankle", "hip", "step", "fall", "down", ...
        int steps{0}, total_steps{0};
        std::uint32_t falls{0}, contacts{0}, get_ups{0};
        float margin{0}, tilt{0}; // m from the support edge (negative = outside), rad from upright
        std::vector<EmbodyBone> bones;
    };
    [[nodiscard]] std::vector<scene::Entity> embodied_entities();
    [[nodiscard]] EmbodyStatus embody_status(scene::Entity e);
    // A push of `strength` N s on the upper trunk, in the body's frame: `direction` x is to its
    // left, z to its front (normalized; the vertical part is dropped).
    Status embody_push(scene::Entity e, math::Vec3 direction, float strength);
    Status embody_injure(scene::Entity e, std::size_t bone, float amount);
    Status embody_heal(scene::Entity e);
    Status embody_reset(scene::Entity e);
    // Physics panel (ADR-0571). make_physical gives an object a collider fitted to its mesh and,
    // for props and platforms, a body, as one undo step (Solid: a static collider; Prop: a
    // dynamic body; Trigger: an overlap-only zone; Platform: a kinematic body scripts move).
    // physics_report counts the scene's physics objects and lists what will not behave.
    enum class PhysicsPreset : std::uint8_t { Solid, Prop, Trigger, Platform };
    [[nodiscard]] static const char* physics_preset_name(PhysicsPreset p) noexcept;
    bool make_physical(scene::Entity e, PhysicsPreset preset);
    // Drop with Physics (ADR-1503): settles the selected objects onto the scene the way Play would,
    // without entering Play. A copy of the scene is simulated headlessly: the selection (each root
    // with its children) becomes one dynamic body per root (its own collider, or one fitted to its
    // mesh or to its children's bounds), every other visible mesh without a collider gets a static
    // one fitted to it, other bodies are frozen and terrain collides. The copy steps at 60 Hz until
    // the selection sleeps or `max_seconds` passes, and the resting poses are written back as one
    // undo step. Objects that fell off the world stay where they were.
    struct PhysicsDropResult {
        std::size_t moved{0};      // roots written back
        std::size_t fell_off{0};   // roots that fell below everything and were left alone
        float seconds{0};          // simulated time
        bool settled{false};       // the selection fell asleep before max_seconds
    };
    PhysicsDropResult drop_with_physics(float max_seconds = 10.0f);
    // Mass, centre of mass and inertia of `e`'s body as the solver will see it (ADR-1507): during
    // Play from the running world, in edit mode measured by a one-body headless world and cached
    // until the collider, body, mesh or scale changes (moving or turning the object reuses it).
    // nullopt without a Collider, for triggers and for 2D. The Physics panel shows it and the
    // viewport marks the centre of mass of selected dynamic bodies.
    [[nodiscard]] std::optional<physics::BodyMassProperties> body_mass_properties(scene::Entity e);
    struct PhysicsReport {
        std::uint32_t dynamic{0}, kinematic{0}, static_bodies{0}, static_colliders{0}, triggers{0};
        std::uint32_t joints{0}, characters{0}, vehicles{0}, cloths{0};
        std::uint32_t bodies_2d{0}, colliders_2d{0}, characters_2d{0};
        struct Body {
            Uuid id;
            std::string name;
            physics::BodyType type{physics::BodyType::Dynamic};
            float mass{0};
            bool two_d{false};
        };
        std::vector<Body> bodies; // dynamic and kinematic bodies, 3D then 2D
        struct Problem {
            Uuid id;
            std::string text;
        };
        std::vector<Problem> problems;
    };
    [[nodiscard]] PhysicsReport physics_report();
    // Gameplay panel (ADR-0573). game_rules finds the scene's GameRules object and
    // ensure_game_rules adds one ("Game Rules", one undo step). set_tags replaces an object's
    // tags (invalid names are dropped) and set_attributes its AttributeSet definition, after
    // checking that it parses; both are one undo step. scene_tags counts every tag in the scene.
    [[nodiscard]] scene::Entity game_rules();
    scene::Entity ensure_game_rules();
    bool set_tags(scene::Entity e, const std::vector<std::string>& tags);
    Status set_attributes(scene::Entity e, std::string definition);
    // Authored start state (ADR-1598): the timers an object starts with (nullopt or none removes
    // the component), its starting inventory (nullopt removes it; counts of 0 and empty item
    // names are dropped, slots beyond the capacity too) and its Simulation LOD settings (nullopt
    // removes it). Each is one undo step and does nothing when the value is unchanged.
    bool set_starting_timers(scene::Entity e, std::optional<std::vector<gameplay::Timer>> timers);
    bool set_starting_inventory(scene::Entity e, std::optional<gameplay::InventoryComponent> inventory);
    bool set_simulation_lod(scene::Entity e, std::optional<float> bias, bool always_full = false);
    // Scene-wide Simulation LOD settings (ADR-1623): tier distances, intervals, hysteresis and the
    // camera fallback, kept in a SimulationLodSettings component on its own "Simulation LOD"
    // object (the first such object drives the scene). A value adds or replaces it (normalised
    // as the runtime reads it); nullopt removes the component (the object stays). One undo step; unchanged is a no-op.
    bool set_scene_simulation_lod(std::optional<gameplay::SimulationLodSettingsComponent> settings);
    [[nodiscard]] std::vector<std::pair<std::string, std::uint32_t>> scene_tags();
    // Version Control panel (ADR-0580): git status of the project, a structural change summary of
    // scenes and assets against the last commit, commit, fast-forward pull and discard. Runs the
    // `git` program; nothing here handles credentials. vcs_refresh re-reads the status (also done
    // when the panel opens and every few seconds while it is shown). Paths are repository-relative
    // as git reports them. vcs_commit saves an unsaved scene first; begin_vcs_pull refuses while
    // the scene has unsaved changes and runs in the background (poll with vcs_pull_finished),
    // reopening the scene when the pull changed its file; vcs_discard reopens it too.
    Status vcs_refresh();
    // The panel's periodic refresh (ADR-1189): reads the status on a worker thread and applies
    // it when vcs_background_refresh_finished sees it done; history, branch and stash lists are
    // kept unless a ref moved. vcs_refresh stays synchronous for refreshes after an action.
    void begin_vcs_background_refresh();
    bool vcs_background_refresh_finished(int wait_ms = 0);
    [[nodiscard]] bool vcs_refreshing() const noexcept { return vcs_refresh_job_.valid(); }
    [[nodiscard]] const std::optional<project::VcsStatus>& vcs() const noexcept { return vcs_; }
    [[nodiscard]] Result<scene::DocumentDiff> vcs_file_diff(std::string_view repo_path);
    Result<std::string> vcs_commit(std::string_view message, const std::vector<std::string>& repo_paths = {});
    Status begin_vcs_pull();
    // True once the pull started by begin_vcs_pull has finished (waits up to `wait_ms`); its
    // result is in vcs_message() / vcs_error().
    bool vcs_pull_finished(int wait_ms = 0);
    [[nodiscard]] bool vcs_pulling() const noexcept { return vcs_pull_job_.valid(); }
    Status vcs_discard(const std::vector<std::string>& repo_paths);
    Status vcs_start();               // git init + merge driver
    Status vcs_install_merge_driver(); // `gamut merge install` for this clone
    // ADR-1050: push (background, never forced; the first push of a branch sets its upstream),
    // branches (create and switch, refused with unsaved scene edits or uncommitted tracked
    // changes; the open scene reopens from the new branch), history of the project or of one
    // file, restoring a file's version from a commit (an ordinary change to review and commit;
    // the open scene reopens when it is that file) and line diffs of text files.
    Status begin_vcs_push();
    bool vcs_push_finished(int wait_ms = 0);
    [[nodiscard]] bool vcs_pushing() const noexcept { return vcs_push_job_.valid(); }
    Status vcs_create_branch(std::string_view name);
    Status vcs_switch_branch(std::string_view name);
    // ADR-1100: merge another local branch into the current one (refused with unsaved scene edits
    // or uncommitted tracked changes; the open scene reopens when the merge changed it), list the
    // conflicts a merge left, abort it, and delete local branches (unmerged ones only when forced).
    Result<project::VcsMergeResult> vcs_merge_branch(std::string_view name);
    Status vcs_abort_merge();
    // ADR-1064: resolve one conflicted file of the merge (keep mine, take theirs, or mark the
    // hand-edited file resolved); the open scene reopens when it was that file.
    Status vcs_resolve_conflict(std::string_view repo_path, project::VcsResolve how);
    [[nodiscard]] bool vcs_merging() const noexcept { return vcs_merging_; }
    [[nodiscard]] const std::vector<std::string>& vcs_merge_conflicts() const noexcept { return vcs_merge_conflicts_; }
    Status vcs_delete_branch(std::string_view name, bool force = false);
    // ADR-1182: rename a local branch, and stash changes away / apply / pop / drop them (stash and
    // apply are refused with unsaved scene edits or during Play; the open scene reopens).
    Status vcs_rename_branch(std::string_view from, std::string_view to);
    // ADR-1184: remote branches without a local one, and checking one out as a tracking branch
    // (refused like vcs_switch_branch; the open scene reopens).
    [[nodiscard]] const std::vector<std::string>& vcs_remote_only_branches();
    Status vcs_checkout_remote_branch(std::string_view remote_branch);
    // ADR-1183: files a commit changed (or that differ from `base`) and one file's line changes;
    // cached until the next refresh.
    [[nodiscard]] Result<std::vector<project::VcsCommitFile>> vcs_commit_files(std::string_view commit, std::string_view base = {});
    [[nodiscard]] Result<project::LineDiff> vcs_commit_diff(std::string_view commit, std::string_view repo_path, std::string_view base = {});
    [[nodiscard]] const std::vector<project::VcsStash>& vcs_stashes();
    Status vcs_stash(std::string_view message, bool include_untracked = true);
    Result<project::VcsStashApply> vcs_stash_apply(std::size_t index, bool pop);
    Status vcs_stash_drop(std::size_t index);
    [[nodiscard]] const std::vector<project::VcsBranch>& vcs_branches();
    // Newest commits first; `repo_path` empty for the whole project. Cached until the next refresh.
    [[nodiscard]] Result<std::vector<project::VcsCommit>> vcs_history(std::string_view repo_path = {});
    Status vcs_restore_version(std::string_view commit, std::string_view repo_path);
    [[nodiscard]] Result<project::LineDiff> vcs_line_diff(std::string_view repo_path);
    // ADR-1151: the conflict blocks of a conflicted file, picking a side of one block (writes the
    // file; mark it resolved once none are left; the open scene reopens when it was that file),
    // and who last changed each line of a tracked file (cached until the next refresh).
    [[nodiscard]] Result<std::vector<project::ConflictBlock>> vcs_conflict_blocks(std::string_view repo_path);
    Result<std::size_t> vcs_pick_conflict(std::string_view repo_path, std::size_t index, project::ConflictPick pick);
    [[nodiscard]] Result<std::vector<project::BlameLine>> vcs_blame(std::string_view repo_path);
    [[nodiscard]] const std::string& vcs_message() const noexcept { return vcs_message_; }
    // Frame Debugger (ADR-0581): the viewport's last render graph (or the frozen copy), and the
    // pass whose colour target `resource` (empty: its first) is copied after it each frame.
    // An empty pass stops capturing. frame_debug_texture() is null until a copy happened.
    [[nodiscard]] const render::CompiledGraphInfo& frame_graph() const;
    void frame_debug_select(std::string pass, std::string resource = {});
    [[nodiscard]] const std::string& frame_debug_pass() const noexcept { return frame_debug_pass_; }
    void set_frame_debug_frozen(bool frozen);
    [[nodiscard]] bool frame_debug_captured() const;
    [[nodiscard]] rhi::TextureHandle frame_debug_texture() const;
    // Per-draw Frame Debugger (ADR-1156). While the panel is open every viewport draw is
    // recorded (frozen with the pass list). Selecting a draw of the selected pass steps through
    // it: later draws of that pass are skipped, so the pass's captured target, and the viewport,
    // show the frame up to and including that draw. nullopt draws the whole pass again.
    [[nodiscard]] const rhi::DrawCapture& frame_draws() const noexcept { return frame_draws_; }
    [[nodiscard]] std::vector<const rhi::DrawRecord*> frame_pass_draws(std::string_view pass) const;
    void frame_debug_select_draw(std::optional<std::uint32_t> index);
    [[nodiscard]] std::optional<std::uint32_t> frame_debug_draw() const noexcept { return frame_debug_draw_; }
    // Moves the selected draw by `delta` within the selected pass (clamped; selects the first or
    // last draw when none is selected).
    void frame_debug_step(int delta);
    [[nodiscard]] bool vcs_error() const noexcept { return vcs_message_is_error_; }
    // The open scene's file as a repository path ("" without a scene or repository).
    [[nodiscard]] std::string vcs_scene_path() const;
    // Test Runner (ADR-0850): the project's tests (tests/**/*.test.luau cases and *.vcapture
    // replays) run by `gamut test <project> --json` in a child process, so a crashing or hanging
    // game never takes Studio down; results stream in one JSON line at a time. Tests run the
    // saved files: start_tests saves an unsaved scene first. poll_tests (called every frame)
    // reads finished results; tests_finished waits for the run (tests, tools).
    struct TestRunRequest {
        std::string filter;              // only cases whose file::name contains this
        std::vector<std::string> files;  // project-relative test files (empty: all)
        bool stop_on_failure{false};
        std::string cli;                 // the gamut program (empty: next to Studio, else PATH)
    };
    [[nodiscard]] Result<std::vector<std::string>> test_run_command(const TestRunRequest& request) const;
    Status start_tests(const TestRunRequest& request);
    Status start_tests(); // every test
    void poll_tests();
    bool tests_finished(int wait_ms = 0);
    void stop_tests();
    [[nodiscard]] bool tests_running() const noexcept { return test_process_ != nullptr; }
    [[nodiscard]] const std::vector<project::TestCaseResult>& test_results() const noexcept { return test_results_; }
    // "Running 3 of 12..." while running, then the summary or why the run could not finish.
    [[nodiscard]] const std::string& tests_status() const noexcept { return test_status_; }
    // True when the last run had failures or errors, or could not run.
    [[nodiscard]] bool tests_failed() const noexcept { return test_failed_; }
    // Lines `gamut test` printed that were not results (errors before the run started).
    [[nodiscard]] const std::vector<std::string>& test_output() const noexcept { return test_output_; }
    // The project's test files, as `gamut test` finds them.
    [[nodiscard]] std::vector<project::TestFile> test_files() const;
    // Opens a result's failing line (else its test file) in the code editor.
    Status open_test_result(const project::TestCaseResult& result);
    // Failing and erroring cases as Problems (ADR-1057): each result that arrives replaces the
    // previous one of the same case, so a passing re-run (Run Failed, one file) clears it.
    void record_test_result(project::TestCaseResult result);
    [[nodiscard]] const std::vector<project::TestCaseResult>& test_problems() const noexcept { return test_problems_; }
    // Writes tests/<name>.test.luau with an example case (numbered when taken) and returns its
    // project-relative path.
    Result<std::string> create_test_file(std::string_view name = "gameplay");
    // Starter character (Mannequin M "mannequin_m"): copies the model into the project
    // when missing and adds it, optionally as a ragdoll in `mode`. One undo step when `record`.
    Result<Uuid> ensure_starter_character(std::string_view id);
    // Adds a ready-made particle effect (particles::create_effect, ADR-0348) as one undo step.
    scene::Entity add_effect(std::string_view id, scene::Entity parent, math::Vec3 position);
    scene::Entity add_character(std::string_view id, scene::Entity parent, math::Vec3 position, bool ragdoll = false,
                                physics::RagdollComponent::Mode mode = physics::RagdollComponent::Mode::Passive,
                                bool record = true);
    // Two Mannequin M ragdolls on a floor at the camera focus: "Limp Mannequin" floppy, "Powered Mannequin" powered. One undo step.
    scene::Entity add_ragdoll_lab();

    [[nodiscard]] float ui_scale() const noexcept { return ui_scale_; }
    // Studio colour theme (ADR-1066), View > Theme; saved with the preferences.
    // HighContrast: black panels, white text and outlines, yellow focus and selection, every
    // text/background pair at least 7:1 (WCAG AAA). Applies on the next frame.
    enum class Theme : std::uint8_t { Dark, HighContrast };
    void set_theme(Theme theme);
    [[nodiscard]] Theme theme() const noexcept { return theme_; }
    // Code text size (ADR-1206): Script Editor, Console, logs and tables drawn in JetBrains Mono,
    // relative to the interface text, 0.8 to 1.6 (clamped); saved with the preferences.
    void set_code_font_scale(float scale);
    [[nodiscard]] float code_font_scale() const noexcept { return code_font_scale_; }
    // The ImGui colours `theme` puts on top of the Gamut style (tests check their contrast).
    static void apply_theme_colors(ImGuiStyle& style, Theme theme);
    // Redraw policy (ADR-0503), View > Redraw; saved with the preferences. WhenNeeded lets the
    // main loop sleep while nothing changes (remote desktop, laptops on battery).
    [[nodiscard]] RedrawMode redraw_mode() const noexcept { return redraw_mode_; }
    void set_redraw_mode(RedrawMode mode);
    // Project Settings > Physics (ADR-0505): layer names and the collision matrix. True when
    // `settings` changed (the caller saves the project).
    bool draw_physics_layer_settings(project::ProjectSettings& settings);
    bool draw_network_settings(project::ProjectSettings& settings); // "Multiplayer" (ADR-0506)
    // True while the picture changes without input, so the main loop must keep drawing: Play,
    // in-editor players, effect/animation/sequence previews, imports, bakes, exports, store
    // installs, video export, recording or replay, a live profiler, startup frames, gizmo
    // drags, brush strokes and held mouse buttons or keys.
    [[nodiscard]] // Why the loop cannot sleep right now (nullptr when it can); shown in the profiler.
    [[nodiscard]] const char* continuous_frame_reason() const;
    bool wants_continuous_frames() const;
    void step_ui_scale(int direction); // +1 larger, -1 smaller, 0 back to the default size
    [[nodiscard]] fs::Path preferences_file() const;
    // Getting Started: which steps are done (kept across sessions and projects).
    [[nodiscard]] bool guide_done(GuideStep step) const noexcept {
        return (guide_done_ >> static_cast<unsigned>(step)) & 1u;
    }
    [[nodiscard]] std::size_t guide_done_count() const noexcept;
    void complete_guide_step(GuideStep step);
    // Runs a step's "Do it for me" action (adds a cube, nudges it, plays, saves, opens Export...).
    void run_guide_step(GuideStep step);
    void reset_guide(); // Help > Restart Getting Started: clears progress and shows the checklist
    [[nodiscard]] bool guide_dismissed() const noexcept { return guide_dismissed_; }
    void dismiss_guide();
    // Help panel: shows `topic` (by title; empty: the topic list) with the search text `query`.
    void open_help(std::string_view topic = {}, std::string_view query = {});
    [[nodiscard]] const std::string& help_topic() const noexcept { return help_topic_; }
    // Undo History panel: jumps the scene to just after command `index` (0-based; -1 = before
    // every recorded edit) by undoing or redoing. False while playing or out of range.
    bool undo_to(std::ptrdiff_t index);

    // ---- launcher ----
    // Why a project named `name` cannot be created in `location` (empty when it can): empty or
    // unsafe names, names reserved on Windows, a target folder that is not empty or is already a project.
    [[nodiscard]] static std::string new_project_problem(const fs::Path& location, std::string_view name);
    // Sample projects in EditorOptions::samples_dir, sorted by name (read once).
    [[nodiscard]] const std::vector<SampleInfo>& samples() const;
    // Copies a sample into `location` (folder named after it, made unique) and opens the copy,
    // so the original stays untouched.
    Status open_sample_copy(const fs::Path& sample, const fs::Path& location);
    // Which launcher page shows: Recent when there are recent projects, else New, until set.
    [[nodiscard]] LauncherPage launcher_page() const;
    void set_launcher_page(LauncherPage page) noexcept {
        launcher_page_ = page;
        launcher_page_set_ = true;
    }
    // The logo reveal over the start screen (about 1.6 s; any key or click skips it). Studio plays
    // it when a person starts it, never in --frames or --screenshot runs unless --intro asks.
    void play_intro() noexcept { intro_time_ = 0.0f; }
    // The template picked on the New Project page, and its filter (0 all, 1 2D, 2 3D, 3 First
    // person, 4 No code).
    [[nodiscard]] const std::string& new_project_template() const noexcept { return new_template_; }
    void set_new_project_template(std::string id) { new_template_ = std::move(id); }

    // ---- workspace ----
    // Experience level (ADR-0451); saved with the preferences.
    [[nodiscard]] Experience experience() const noexcept { return experience_; }
    void set_experience(Experience e);
    // The engine the user knows (Preferences > "Coming from"). Tooltips add its word for each
    // tool ("called Details in Unreal"); the command search finds every engine's words anyway.
    void set_other_engine(OtherEngine e);
    [[nodiscard]] OtherEngine other_engine() const noexcept { return other_engine_; }
    // panel_hint() plus the other engine's name for the panel, for tooltips.
    [[nodiscard]] std::string panel_hint_for_user(Panel p) const;
    // Inspector property filter (ADR-0450): empty shows everything.
    void set_inspector_filter(std::string text) { inspector_filter_ = std::move(text); }
    [[nodiscard]] const std::string& inspector_filter() const noexcept { return inspector_filter_; }
    [[nodiscard]] bool panel_open(Panel panel) const noexcept;
    void set_panel_open(Panel panel, bool open) noexcept;
    // Window menu sections in order; together they list every Panel.
    struct WindowMenuGroup {
        const char* label;
        std::vector<Panel> panels;
    };
    [[nodiscard]] static std::span<const WindowMenuGroup> window_menu_groups();
    // Opens the panel and brings it to the front.
    void show_panel(Panel panel) noexcept;
    // Opens the preset's panels and re-docks every panel on the next frame.
    void apply_layout(Layout layout) noexcept;
    [[nodiscard]] Layout layout() const noexcept { return layout_; }
    // Named layouts saved by the user: open panels and where every panel is docked.
    struct CustomLayout {
        std::string name;
        std::uint64_t panels{0};
        std::string ini; // ImGui window and docking settings
    };
    [[nodiscard]] const std::vector<CustomLayout>& custom_layouts() const noexcept { return custom_layouts_; }
    // Saves the current workspace under `name` (replacing a layout with the same name).
    bool save_custom_layout(std::string_view name);
    // Restores a saved layout; the dock positions apply from the next frame.
    bool apply_custom_layout(std::string_view name);
    bool delete_custom_layout(std::string_view name);

    // ---- problems (project validation, the same checks as `gamut check`) ----
    // Starts checking the saved project files on a worker thread (again after the current check
    // if one is running). Runs by itself when a project opens and after each scene save.
    void check_project();
    [[nodiscard]] bool checking_project() const noexcept { return check_future_.valid(); }
    // Blocks until a running check is done and its result is applied (tests, tools).
    void wait_for_project_check();
    // The latest finished check; empty before the first one.
    [[nodiscard]] const std::optional<player::ValidationReport>& problems() const noexcept { return problems_; }
    // Why the latest check could not run (the project failed to open), else empty.
    [[nodiscard]] const std::string& problems_error() const noexcept { return problems_error_; }
    // Jumps to what a problem is about: selects the entity (opening its scene if the current
    // one is saved), opens a material, graph or sequence, or copies the path. False if nothing
    // could be shown.
    bool go_to_problem(const player::Diagnostic& d);

    // ---- Assets > Bake Lighting (the same bake as `gamut bake-lighting`, ADR-0125) ----
    // Gathers the Static Lighting meshes now and traces them on a worker thread; the result is
    // written next to the scene and referenced from its Environment (one undo step).
    Status start_lighting_bake(const render::LightmapSettings& settings = {});
    [[nodiscard]] bool baking_lighting() const noexcept { return bake_future_.valid(); }
    // Character Creator Save off the UI thread (ADR-2664): builds and writes the character on a
    // worker, then imports it (and places it, if asked) on the UI thread in poll_character_save(),
    // which runs every frame. One save at a time; a request made meanwhile waits, the newest only.
    Status start_character_save(CharacterSaveRequest request);
    [[nodiscard]] bool saving_character() const noexcept;
    [[nodiscard]] std::string character_save_detail() const; // "Hero: building LODs"
    [[nodiscard]] std::uint64_t character_saves_completed() const noexcept;
    [[nodiscard]] const std::string& last_character_saved() const noexcept; // "characters/Hero"
    void poll_character_save();
    void wait_for_character_save(); // tests: finish the running and waiting saves
    void wait_for_lighting_bake();
    [[nodiscard]] const std::optional<runtime::SceneLightmapBake>& last_lighting_bake() const noexcept { return last_bake_; }
    [[nodiscard]] const std::string& lighting_bake_error() const noexcept { return bake_error_; }

    // ---- export (File > Export Game, the same as `gamut export`) ----
    void open_export_dialog();
    // Press the Export dialog's Export or Close button on its next frame, as a click would (demo
    // timelines, ADR-0414). Close waits for a running export to finish.
    void request_export_run() { export_run_request_ = true; }
    void request_export_close() { export_close_request_ = true; }
    // Export for web browsers (a folder for any web host) instead of this computer (ADR-0902).
    void set_export_web(bool web) noexcept { export_target_ = web ? "web" : "desktop"; }
    [[nodiscard]] bool export_web() const noexcept { return export_target_ == "web"; }
    // Export target (ADR-0965): "desktop" (this OS), or "web". Unknown names are
    // ignored.
    void set_export_target(std::string_view target);
    [[nodiscard]] const std::string& export_target() const noexcept { return export_target_; }
    // Export settings beyond the folder and name (the dialog's Advanced section).
    struct ExportSettings {
        bool compress_textures{true};
        int compression_level{12};
        std::string signing_key; // key file path, empty = unsigned
        bool allow_over_texture_budget{false}; // over rendering.texture_budget_mb: warn instead of failing (ADR-2499)
    };
    [[nodiscard]] ExportSettings& export_settings() noexcept { return export_settings_; }
    // Export presets (ADR-0965): named settings in <project>/export_presets.json, shared with
    // `gamut export --preset NAME`. apply_ fills the dialog from one; save_ stores the dialog's
    // current settings under `name` (replacing a preset of that name), with the folder relative
    // to the project when it is near it; delete_ removes one. All re-read the file first.
    [[nodiscard]] const std::vector<player::ExportPreset>& export_presets() const noexcept { return export_presets_; }
    Status reload_export_presets();
    Status apply_export_preset(std::string_view name);
    Status save_export_preset(std::string name);
    Status delete_export_preset(std::string_view name);
    [[nodiscard]] const std::string& active_export_preset() const noexcept { return export_preset_; }
    // Whether the web player (bin/web/gamut_web.*) ships beside Studio.
    [[nodiscard]] static bool web_player_available();
    // <project>/build/<GameName>: where Export Game writes unless the user picks a folder.
    [[nodiscard]] fs::Path default_export_dir() const;
    // Starts exporting on a worker thread; fails at once on an obviously wrong folder or while
    // playing. The result lands in last_export()/export_error().
    Status start_export(const fs::Path& output, std::string executable_name);
    [[nodiscard]] bool exporting() const noexcept { return export_future_.valid(); }
    // ADR-1629: the running export's stage and progress (null when none), and a cancel that
    // stops it before anything is written (false once it is writing, or when none runs).
    [[nodiscard]] const player::ExportProgress* export_progress() const noexcept {
        return export_future_.valid() ? export_progress_.get() : nullptr;
    }
    bool cancel_export();
    void wait_for_export();
    [[nodiscard]] const std::optional<player::ExportReport>& last_export() const noexcept { return export_report_; }
    [[nodiscard]] const std::string& export_error() const noexcept { return export_error_; }

    // ---- diagnostics (Help > Create Diagnostics Bundle, the same as `gamut diagnose`) ----
    void open_diagnostics_dialog();
    // A new .zip on the Desktop (else the home folder) named gamut-diagnostics-<time>.zip.
    [[nodiscard]] fs::Path default_bundle_path() const;
    [[nodiscard]] fs::Path diagnostics_dir() const;
    // Builds the bundle on a worker thread: crash reports, recent logs, system facts, the open
    // project's settings and check, plus Studio and GPU facts. Paths are redacted unless
    // `keep_paths`. The result lands in last_bundle()/bundle_error().
    Status start_diagnostics_bundle(const fs::Path& output, bool keep_paths = false);
    [[nodiscard]] bool creating_bundle() const noexcept { return bundle_future_.valid(); }
    void wait_for_bundle();
    [[nodiscard]] const std::optional<player::BundleResult>& last_bundle() const noexcept { return bundle_result_; }
    [[nodiscard]] const std::string& bundle_error() const noexcept { return bundle_error_; }
    // The "closed unexpectedly last time" card; dismissed once per run.
    [[nodiscard]] bool crash_notice_visible() const noexcept { return crash_notice_; }
    void set_crash_notice(bool visible) noexcept { crash_notice_ = visible; }
    void open_about_dialog() noexcept { show_about_ = true; }

    // ---- safe mode (ADR-0101) ----
    // On after EditorOptions::safe_mode_after unfinished openings of the open project, with
    // EditorOptions::safe_mode, or through open_project_safe(). Ends when the project closes.
    [[nodiscard]] bool safe_mode() const noexcept { return safe_mode_; }
    [[nodiscard]] const std::string& safe_mode_reason() const noexcept { return safe_mode_reason_; }
    Status open_project_safe(const fs::Path& path);
    // Leaves safe mode: closes the project and opens it again with everything on.
    Status reopen_normally();
    // True until startup_frames frames have run since the project opened; the marker is then removed.
    [[nodiscard]] bool startup_pending() const noexcept { return startup_frames_left_ > 0; }
    [[nodiscard]] bool safe_mode_card_visible() const noexcept { return safe_mode_ && !safe_mode_card_hidden_; }

    // ---- console ----
    // Records currently held by the Console (the newest 4096), by severity.
    struct ConsoleCounts {
        std::size_t info{0}, warnings{0}, errors{0};
    };
    [[nodiscard]] ConsoleCounts console_counts() const;
    void clear_console();
    // Brings the Console panel to the front (the status bar's error/warning counts call this).
    void focus_console() noexcept { focus_console_ = 3; }
    // What the Console shows: severity toggles (messages = info and below), a case-insensitive
    // search over category and message, and repeats of the same line merged into one row.
    void set_console_filter(std::string text) { console_search_ = std::move(text); }
    void set_console_levels(bool messages, bool warnings, bool errors) noexcept {
        console_show_[0] = messages;
        console_show_[1] = warnings;
        console_show_[2] = errors;
    }
    void set_console_collapse(bool on) noexcept { console_collapse_ = on; }
    // Rows the Console draws with the current filters (after merging repeats).
    [[nodiscard]] std::size_t console_rows() const;
    // The visible rows as plain text, one per line (what Copy puts on the clipboard).
    [[nodiscard]] std::string console_text() const;

    // ---- command palette ----
    [[nodiscard]] std::vector<EditorCommand> commands();
    // Enabled commands matching `query`, best first (all of them, alphabetically, for an empty query).
    [[nodiscard]] std::vector<EditorCommand> find_commands(std::string_view query, std::size_t limit = 50);
    // Runs the best-matching enabled command whose name equals `name` (case-insensitive).
    bool run_command(std::string_view name);
    void open_command_palette() noexcept {
        palette_open_ = true;
        palette_focus_ = true;
        palette_query_.clear();
        palette_index_ = 0;
    }
    [[nodiscard]] bool command_palette_open() const noexcept { return palette_open_; }
    void set_show_network(bool show) noexcept { show_network_ = show; }
    [[nodiscard]] bool show_network() const noexcept { return show_network_; }
    // In-editor clients of the hosted session (NetPlaySettings::editor_clients), 1-based.
    [[nodiscard]] std::size_t editor_client_count() const noexcept;
    [[nodiscard]] const net::NetClient* editor_client(std::size_t index) const noexcept;
    [[nodiscard]] scene::Scene* editor_client_scene(std::size_t index) noexcept;
    // Which peer the viewport, hierarchy and inspector show and the keyboard drives: 0 = host,
    // 1..n = in-editor client. Out-of-range values are ignored.
    void set_view_peer(std::size_t peer);
    [[nodiscard]] std::size_t view_peer() const noexcept { return view_peer_; }
    [[nodiscard]] std::string peer_label(std::size_t peer) const;
    // Game input for automation and tests: replaces the platform keyboard/gamepad as the input
    // of the viewed peer (null restores the platform input). Not owned.
    void set_game_input_override(gameplay::InputSource* input);

    // ---- regression captures (Play > Record / Replay) ----
    // Starts play mode while recording input, frame times and state digests with a fresh script
    // seed. Stop saves the capture to <project>/.gamut/captures/<scene>-<time>.vcapture.
    void record();
    [[nodiscard]] bool recording() const noexcept { return recording_ != nullptr; }
    // Starts play mode driven by a capture: its seed, frame times and input replace live ones.
    // The session pauses when the capture ends or the first digest differs; replay_result()
    // then reports "N digests match" or the frame and entities that diverged.
    [[nodiscard]] Status replay(const std::filesystem::path& capture);
    [[nodiscard]] bool replaying() const noexcept { return replay_ != nullptr && !replay_->done() && !replay_->diverged(); }
    [[nodiscard]] const std::string& replay_result() const noexcept { return replay_result_; }
    [[nodiscard]] bool replay_diverged() const noexcept { return replay_diverged_; }
    // Captures saved for the open project, newest first.
    [[nodiscard]] std::vector<std::filesystem::path> captures() const;
    [[nodiscard]] const std::filesystem::path& last_capture() const noexcept { return last_capture_; }

    // ---- viewport ----
    [[nodiscard]] EditorCamera& camera() noexcept { return camera_; }
    // Ray pick in viewport pixel coordinates (origin top-left). Returns the closest entity.
    [[nodiscard]] scene::Entity pick(math::Vec2 pixel, math::Vec2 viewport_size);
    [[nodiscard]] rhi::TextureHandle viewport_texture() const noexcept { return viewport_tex_; }
    // Forces the viewport size (headless tests); 0 = follow the panel.
    void set_viewport_size_override(std::uint32_t w, std::uint32_t h) { forced_w_ = w; forced_h_ = h; }

    // ---- transform gizmo (viewport; W/E/R pick move/rotate/scale, T toggles world/local) ----
    // The gizmo sits on the active (last selected) entity and moves every selected entity whose
    // ancestors are not selected too; rotate and scale pivot about the active entity. A drag is
    // one undo entry ("Move", "Rotate" or "Scale") and marks prefab overrides. Snapping rounds
    // the drag to the steps; holding Ctrl while dragging inverts the snap toggle.
    struct GizmoSettings {
        gizmo::Mode mode{gizmo::Mode::Translate};
        gizmo::Space space{gizmo::Space::World};
        bool snap{false};
        gizmo::Snap steps;
        bool visible{true};
    };
    [[nodiscard]] GizmoSettings& gizmo_settings() noexcept { return gizmo_; }
    // Gizmo snap on/off and steps are Studio preferences (ADR-0563): call after changing them
    // through gizmo_settings() so the next session starts with the same steps.
    void save_snap_preferences() const { save_preferences(); }

    // ---- viewport ground grid (ADR-0563) ----
    // Lines every `spacing` metres out to `half_size` metres on y = 0. `follow_camera` centres the
    // grid on the camera's orbit target (rounded to whole cells) so it never runs out under the
    // view. At most kMaxGridCells cells per side are drawn: half_size shrinks to fit. Saved in the
    // Studio preferences.
    struct GridSettings {
        bool visible{true};
        float spacing{1.0f};
        float half_size{20.0f};
        bool follow_camera{true};
        // Which plane the grid lies on (ADR-1208). Auto: the ground, except in the Front/Back
        // orthographic views (the z = 0 plane) and Left/Right (the x = 0 plane), where a ground
        // grid would be seen edge-on, as in Blender's and Unreal's orthographic views.
        enum class Plane : std::uint8_t { Auto, Ground, Front, Side };
        Plane plane{Plane::Auto};
        // A point the grid passes through (ADR-1543): its lines cross here and the plane sits at
        // its height (ground), depth (front) or x (side), e.g. an upper floor or a shifted layout.
        math::Vec3 origin{};
        // ADR-1639: the grid's tilt about its origin (identity: level). Tilt to Selection takes
        // the selected object's rotation; the plane is then that object's local XZ, XY or YZ.
        math::Quat rotation{};
    };
    static constexpr float kMaxGridCells = 200.0f;
    // The tilted grid's frame (origin and rotation), nullopt while the grid is level.
    [[nodiscard]] static std::optional<math::Mat4> grid_frame(const GridSettings& g) noexcept;
    [[nodiscard]] static const char* grid_plane_name(GridSettings::Plane p) noexcept;
    // The plane actually drawn for setting `p` in viewport view `view`.
    [[nodiscard]] static render::SceneRenderer::GridPlane resolve_grid_plane(GridSettings::Plane p,
                                                                             ViewportView view) noexcept;
    // Where a grid on `plane` is centred for camera target `target`: in-plane components rounded
    // to whole cells from the grid origin, the third component the origin's.
    [[nodiscard]] static math::Vec3 grid_center(const GridSettings& g, math::Vec3 target,
                                                render::SceneRenderer::GridPlane plane) noexcept;
    // Clamps spacing to [0.01, 100] m and half_size to [spacing, 5000] m within kMaxGridCells;
    // the origin to +-1e6 m (non-finite parts 0).
    [[nodiscard]] static GridSettings clamp_grid(GridSettings g) noexcept;
    // The ground grid's centre for camera target `target` (x/z on whole cells, y the origin's).
    [[nodiscard]] static math::Vec3 grid_center(const GridSettings& g, math::Vec3 target) noexcept;
    [[nodiscard]] const GridSettings& grid_settings() const noexcept { return grid_; }
    // Moves the grid origin to the last selected object's pivot and saves it (ADR-1543); false
    // with nothing selected.
    bool grid_to_selection();
    // ADR-1639: lays the grid on the selected object's local axes through its pivot (false
    // without a selection); level_grid puts it back on the world axes, keeping the origin.
    bool tilt_grid_to_selection();
    void level_grid();
    // Applies (clamped) and saves the preferences.
    void set_grid(GridSettings g);
    // Sets the gizmo Move snap step to the grid spacing, so moved objects land on grid lines.
    void match_snap_to_grid();

    // ---- asset thumbnails (Assets panel) ----
    // nullptr while no project is open (or when the preview renderer could not be created).
    [[nodiscard]] ThumbnailCache* thumbnails() noexcept { return thumbnails_.get(); }
    // Thumbnail of an asset for UI code; queues a preview render when needed.
    [[nodiscard]] std::optional<Thumbnail> asset_thumbnail(const Uuid& asset);
    // Assets panel layout: list rows with small thumbnails, or a grid of `size`-pixel tiles.
    void set_asset_view(bool grid, float size) noexcept;
    [[nodiscard]] bool asset_grid() const noexcept { return asset_grid_; }
    // Asset tiles or rows the last Assets frame built (ADR-1257): only those in view.
    [[nodiscard]] std::size_t asset_items_drawn() const noexcept { return asset_items_drawn_; }
    [[nodiscard]] float asset_tile_size() const noexcept { return asset_tile_size_; }
    // Assets panel filters: search text (file name or folder, any case), one asset kind (nullopt: all)
    // and a folder ("" = every folder, "models" = models/ and below).
    void set_asset_filter(std::string text) { asset_search_ = std::move(text); }
    void set_asset_kind_filter(std::optional<assets::AssetKind> kind) noexcept { asset_kind_filter_ = kind; }
    void set_asset_folder(std::string folder) { asset_folder_ = std::move(folder); }
    [[nodiscard]] const std::string& asset_folder() const noexcept { return asset_folder_; }
    // ---- asset references (ADR-0175) ----
    // Project files that use `asset` (by ID or by path) and the assets it uses.
    [[nodiscard]] std::vector<assets::AssetReference> asset_users(const Uuid& asset) const;
    [[nodiscard]] std::vector<assets::AssetReference> asset_dependencies(const Uuid& asset) const;
    // Moves/renames an asset, keeping its ID and updating files that name it by path; the open
    // scene and the open asset documents (graph, sequence, data table, curve, controller,
    // behaviour tree) are saved first, then follow the move and reload when they changed on disk
    // (ADR-1279).
    [[nodiscard]] Result<assets::RenameReport> rename_asset(const Uuid& asset, std::string new_relative);
    // Renames or moves a whole folder under assets/ (every asset keeps its ID; path references
    // are rewritten), saving and reloading the open scene like rename_asset.
    [[nodiscard]] Result<assets::FolderRenameReport> rename_asset_folder(std::string from, std::string to);
    // Moves an asset into `folder` (empty: the assets root), keeping its file name.
    [[nodiscard]] Status move_asset_to_folder(const Uuid& asset, std::string_view folder);
    void begin_rename_folder(std::string folder); // the Rename Folder dialog
    // Creates assets/<relative> (an empty folder shows in the folder list) and selects it.
    [[nodiscard]] Status create_asset_folder(std::string_view relative);
    // Removes a folder. An empty one (only empty sub-folders) is removed outright; one holding files
    // moves to the Trash as a single entry with every asset, .meta and companion file in it, so
    // Restore brings it all back with the same IDs (ADR-1051). Refuses while the open scene lives
    // inside it or during play mode.
    [[nodiscard]] Status delete_asset_folder(std::string_view relative);
    // Opens the Delete Folder confirmation: how many assets go and which other files still use them.
    void begin_delete_folder(std::string folder);
    [[nodiscard]] const std::string& pending_folder_delete() const noexcept { return delete_folder_; }
    [[nodiscard]] const std::vector<assets::AssetReference>& pending_folder_delete_users() const noexcept {
        return delete_folder_users_;
    }
    void begin_new_folder(std::string parent); // the New Folder dialog (inside `parent`)

    // ---- scripts and the code editor (ADR-0504) ----
    // Writes a Luau behaviour from script_template() to assets/<relative> (".luau" added;
    // empty or ending in '/': NewBehaviour.luau in that folder, else the current folder or
    // scripts/, numbered when taken), registers it
    // and selects it. With `attach_to` set, also attaches it there (one undo step).
    Result<Uuid> create_script(std::string_view relative_path = {}, scene::Entity attach_to = scene::kNullEntity);
    // Opens a project file (assets-relative, project-relative or absolute) in the user's code
    // editor at `line`/`column`: the "code_editor" preference, else VS Code, VSCodium, Zed or
    // Sublime Text when found on PATH, else the system handler for the file type.
    Status open_in_code_editor(std::string_view file, int line = 0, int column = 0);
    // Opens a "file.luau:12" location found in a Console or Problems message.
    bool open_source_location(std::string_view message);
    // ---- Studio Script Editor (ADR-0978) ----
    // Scripts and other text files edited inside Studio: tabs, syntax colouring (Luau, GLSL,
    // JSON, Markdown), every syntax error and Gamut-aware warnings while typing
    // (script::analyze_script), autocomplete from the live script API, find and replace,
    // go to line or symbol, and saving that hot-reloads the script, also during Play.
    // Opens `file` (assets-relative, project-relative or absolute) in a tab at `line`/`column`
    // (1-based, 0 = keep). NotFound outside the project, InvalidArgument for binary files.
    Status edit_in_studio(std::string_view file, int line = 0, int column = 0);

    // Blender executable for .blend import (ADR-1157; Preferences, saved as "blender"). Empty:
    // GAMUT_BLENDER, PATH, then the usual install folders. check_blender() runs the search and
    // returns what it found ("Blender 4.2.1 at ...") or why it failed.
    void set_blender_path(std::string path);
    [[nodiscard]] const std::string& blender_path() const noexcept { return blender_path_; }
    std::string check_blender();

    // ---- GPU frame capture through RenderDoc (ADR-0979) -------------------------------------
    // main.cpp connects RenderDoc before the GPU device exists and hands it over; tests pass a
    // GpuCapture over a fake API table. Null or unavailable: the buttons explain why.
    void set_gpu_capture(std::shared_ptr<platform::GpuCapture> capture);
    [[nodiscard]] const platform::GpuCapture* gpu_capture() const noexcept { return gpu_capture_.get(); }
    [[nodiscard]] bool gpu_capture_available() const noexcept { return gpu_capture_ && gpu_capture_->available(); }
    [[nodiscard]] std::string gpu_capture_status() const;
    // Captures the next `frames` frames into gpu_capture_dir(); the Console reports each file.
    Status capture_gpu_frame(std::uint32_t frames = 1);
    [[nodiscard]] std::vector<platform::GpuCaptureFile> gpu_captures() const;
    // Opens a capture (default: the newest) in RenderDoc's replay UI.
    Status open_gpu_capture(const std::string& path = {});
    // <project>/.gamut/captures, or the user data folder with no project.
    [[nodiscard]] fs::Path gpu_capture_dir() const;
    // "Load RenderDoc when Studio starts": takes effect on the next start (RenderDoc must hook
    // the GPU device as it is created). Saved in the Studio preferences as "renderdoc".
    [[nodiscard]] bool load_renderdoc_at_startup() const noexcept { return load_renderdoc_; }
    void set_load_renderdoc_at_startup(bool on);
    // Reads that preference from a preferences file before any Editor exists.
    [[nodiscard]] static bool renderdoc_preference(const fs::Path& preferences_file);
    // What Studio does with "open this script" (Console, Problems, Test Runner, Assets): the
    // Script Editor when the preference is on and the file is text, else open_in_code_editor.
    Status open_script(std::string_view file, int line = 0, int column = 0);
    [[nodiscard]] bool studio_script_editor() const noexcept { return studio_script_editor_; }
    void set_studio_script_editor(bool on); // saved with the preferences ("script_editor")
    // True for files the Script Editor can edit (text formats such as .luau, .glsl, .json, .md).
    [[nodiscard]] static bool script_editor_supports(std::string_view file) noexcept;
    // Open tabs in tab order: assets-relative for files under assets/ ("scripts/player.luau",
    // the key breakpoints use), else project-relative. The other calls take these keys.
    [[nodiscard]] std::vector<std::string> open_scripts() const;
    [[nodiscard]] std::string active_script() const;
    [[nodiscard]] bool script_modified(std::string_view file) const;
    // Symbol navigation (ADR-1149) in an open tab; 1-based line and UTF-8 byte column.
    Status set_script_cursor(std::string_view file, int line, int column);
    [[nodiscard]] Result<script::SymbolInfo> script_symbol_at(std::string_view file, int line, int column) const;
    // F12: moves to the definition in the same script, opens the module a require("...") names,
    // or opens the project script that defines a function or field of that name. Returns the
    // tab key it went to.
    Result<std::string> go_to_definition(std::string_view file, int line, int column);
    // F2: renames a local, or a global the script defines, everywhere in the open tab as one
    // undo step (save to apply). Returns how many occurrences changed.
    Result<std::size_t> rename_script_symbol(std::string_view file, int line, int column, std::string_view new_name);
    // Hover documentation and signature help (ADR-1150): the reference entry for the name at
    // `line`/`column` (1-based, UTF-8 bytes) of an open Luau script, and the engine call the
    // caret is inside (doc is null when there is none).
    [[nodiscard]] const script::ApiDoc* script_doc_at(std::string_view file, int line, int column) const;
    [[nodiscard]] script::SignatureHelp script_signature_help(std::string_view file) const;
    // Find in Files (ADR-1144): search every text file of the project, open a result, replace in all.
    struct FindInFilesState {
        std::string query, replacement, include;
        bool match_case{false}, whole_word{false}, regex{false};
        std::optional<text_search::Report> report; // last search; nullopt before the first one
        std::string error;                          // invalid pattern, no project
        std::string summary;                        // last replace result
        bool focus_query{false};
        bool confirm_replace{false};
    };
    // Shows the panel and focuses the query box; a non-empty `query` replaces the current one.
    void open_find_in_files(std::string_view query = {});
    [[nodiscard]] FindInFilesState& find_in_files() noexcept { return find_; }
    // Runs the search with the panel's options. Errors for an invalid pattern or no project.
    Status run_find_in_files();
    // The same search on a worker thread (ADR-1307); the panel takes the result when it is done.
    // A new search, or cancel_find_in_files, abandons a running one: its cancel flag is set, so it
    // stops at the next file (ADR-1355) and its result is dropped. wait_for_find_in_files blocks
    // until a running search is in; false when none was running. wait_for_abandoned_finds blocks
    // until every abandoned search has stopped and returns how many ended cancelled.
    Status start_find_in_files();
    void cancel_find_in_files();
    std::size_t wait_for_abandoned_finds();
    [[nodiscard]] bool find_in_files_running() const noexcept { return find_future_.valid(); }
    bool wait_for_find_in_files();
    // Replaces every match of the panel's query with its replacement and searches again. Skips
    // the open scene while it has unsaved changes and scripts with unsaved edits in the Script
    // Editor (listed in `skipped`); open scripts without edits follow the file.
    Result<text_search::ReplaceReport> replace_in_project(std::vector<std::string>* skipped = nullptr);
    // Viewport icons (ADR-1146): lights, cameras, sound sources, particle emitters and reflection
    // probes drawn as clickable icons in the 3D edit viewport, smaller with distance (Show > Icons).
    // ADR-1209: triggers, decals, fog volumes and splines too, when the entity has no mesh or
    // sprite of its own to click.
    enum class ViewportIconKind : std::uint8_t {
        Light, Camera, Audio, Particles, ReflectionProbe, Trigger, Decal, FogVolume, Spline,
        Script, // ADR-1628: a scripted object with nothing else to click; `--!icon <name>` picks the glyph
        Plugin  // ADR-1628: a plugin (custom) component with nothing else to click
    };
    struct ViewportIcon {
        Uuid entity;
        ViewportIconKind kind{ViewportIconKind::Light};
        math::Vec2 pixel;     // centre, viewport pixels
        float size{0};        // pixels
        float distance{0};    // from the editor camera
        math::Vec3 position;  // world position of the entity
        // ADR-1502: a visible mesh or terrain lies between the camera and the entity. Drawn
        // faded and never picked, so a click on it selects the mesh in front instead.
        bool occluded{false};
        // ADR-1628: the glyph a script asked for with `--!icon <name>` (viewport_icon_glyphs()),
        // empty for the kind's own glyph.
        std::string glyph;
    };
    // Glyph names a script may give in a `--!icon <name>` line (ADR-1628).
    [[nodiscard]] static std::span<const std::string_view> viewport_icon_glyphs() noexcept;
    // The `--!icon <name>` directive among the first 30 lines of a script's source, lower-cased;
    // empty when there is none or the name is not one of viewport_icon_glyphs().
    [[nodiscard]] static std::string script_icon_directive(std::string_view source);
    // Icons of the active scene for a viewport of `size` pixels, farthest first (the draw order);
    // empty in 2D scenes, while playing or with Show > Icons off. Hidden entities have none.
    // Occlusion (ADR-1502) is refreshed for at most kIconOcclusionRaysPerCall icons per call
    // (round robin), so a scene with many icons settles over a few frames; pick() tests exactly.
    static constexpr std::size_t kIconOcclusionRaysPerCall = 24;
    [[nodiscard]] std::vector<ViewportIcon> viewport_icons(math::Vec2 size);
    // Whether a visible mesh or terrain hides the icon's entity from the editor camera (ADR-1502).
    // Meshes on the entity, its children and its parents never count (a bulb in its own lamp).
    [[nodiscard]] bool viewport_icon_occluded(const ViewportIcon& icon, math::Vec2 size);
    struct ScriptIconCache {
        std::filesystem::file_time_type stamp{};
        std::string glyph;
    };
    std::unordered_map<std::string, ScriptIconCache> script_icons_; // script path -> its --!icon (ADR-1628)
    [[nodiscard]] const std::string& script_icon(const std::string& script);
    [[nodiscard]] bool show_viewport_icons() const noexcept { return show_icons_; }
    void set_show_viewport_icons(bool on) noexcept { show_icons_ = on; }
    // Background Tasks (ADR-1147): every job Studio runs off the main thread or in a child
    // process (imports, the project check, the lighting bake, exports, diagnostics bundles,
    // tests, VCS pull and push), for the status bar's task button and
    // popup. Built from the jobs' own state, so nothing has to register.
    enum class BackgroundTaskKind : std::uint8_t {
        Import, ProjectCheck, LightingBake, Export, DiagnosticsBundle, Tests, VcsPull, VcsPush, CharacterSave, Count
    };
    struct BackgroundTask {
        BackgroundTaskKind kind{BackgroundTaskKind::Import};
        std::string label;    // "Importing assets"
        std::string detail;   // "3 of 10: textures/rock.png", a phase or a status line
        float fraction{-1.0f}; // 0..1, negative when unknown
        double seconds{0.0};  // how long it has been running
        bool cancellable{false};
    };
    [[nodiscard]] static const char* background_task_name(BackgroundTaskKind kind) noexcept;
    // Running tasks, in BackgroundTaskKind order. Also notes when each one started.
    [[nodiscard]] std::vector<BackgroundTask> background_tasks();
    // Recently finished tasks (ADR-1202), newest first, at most 8: noted by background_tasks()
    // when a task it listed stops running. Kept for the session; the popup lists them under the
    // running ones and the status bar shows the latest for a few seconds.
    // How a finished task ended (ADR-1635), reported by the job itself when it completes or is
    // cancelled; Unknown for a job that reports nothing.
    enum class BackgroundTaskOutcome : std::uint8_t { Unknown, Done, Failed, Cancelled };
    struct FinishedBackgroundTask {
        BackgroundTaskKind kind{BackgroundTaskKind::Import};
        std::string label;
        std::string detail;
        double seconds{0.0}; // how long it ran
        std::chrono::system_clock::time_point at{};
        BackgroundTaskOutcome outcome{BackgroundTaskOutcome::Unknown};
        std::string result; // "Exported to ...", "3 passed, 1 failed", the error message, ...
    };
    [[nodiscard]] static const char* background_task_outcome_name(BackgroundTaskOutcome o) noexcept;
    [[nodiscard]] const std::deque<FinishedBackgroundTask>& finished_background_tasks() const noexcept { return finished_tasks_; }
    void clear_finished_background_tasks() noexcept { finished_tasks_.clear(); }
    // Stops imports (cancel_all), tests, the project check and a lighting bake (ADR-1217: the
    // check and the bake are dropped, nothing is written); the others cannot be stopped.
    Status cancel_background_task(BackgroundTaskKind kind);
    // Opens the panel or dialog that shows the task.
    void show_background_task(BackgroundTaskKind kind);
    // Asset Audit (ADR-1145): what each asset adds to an export and which assets nothing uses.
    // refresh_asset_audit rebuilds it (the panel does on open and from its Refresh button).
    void refresh_asset_audit();
    [[nodiscard]] const std::optional<assets::SizeAudit>& asset_audit() const noexcept { return audit_; }
    // Selects every unused asset in the Assets panel (to review, move or delete); returns how many.
    std::size_t select_unused_assets();
    // Reference Viewer (ADR-1152): the graph of files using `project_file` ("assets/x.vmat",
    // "scenes/main.vscene") and the assets it uses, a few steps each way. Opens the panel.
    Status open_reference_viewer(std::string_view project_file);
    void refresh_reference_viewer();
    void set_reference_viewer_depths(int users, int dependencies); // 0..6 each
    [[nodiscard]] const std::optional<assets::ReferenceGraph>& reference_viewer_graph() const noexcept { return ref_view_graph_; }
    [[nodiscard]] const std::string& reference_viewer_centre() const noexcept { return ref_view_centre_; }
    // True while the project's files are being read for the viewer (ADR-1536); the panel shows the
    // previous graph, or a note, until the new index arrives. wait_reference_viewer blocks until then.
    [[nodiscard]] bool reference_viewer_busy() const noexcept { return ref_view_job_.valid(); }
    void wait_reference_viewer();
    // ADR-1642: the graph's zoom (0.25..2, 1 = full size). Ctrl+wheel zooms around the pointer,
    // dragging empty canvas (or the middle button anywhere) pans; Fit sizes the whole graph to the
    // panel on the next frame it is drawn.
    [[nodiscard]] float reference_viewer_zoom() const noexcept { return ref_view_zoom_; }
    void set_reference_viewer_zoom(float zoom);
    void fit_reference_viewer() noexcept { ref_view_fit_ = true; }
    [[nodiscard]] static float reference_viewer_fit_zoom(math::Vec2 content_at_full_size, math::Vec2 canvas) noexcept;

    // ---- Data Table Editor (ADR-1154) ----
    // `.vtable` data tables (ADR-1153) as an editable grid. open_data_table loads an
    // assets-relative table (InvalidArgument when it does not parse; the panel then shows the
    // error and offers Edit as Text; also refused while another table has unsaved changes).
    Status open_data_table(std::string_view path);
    // Writes a starter table (data/Table.vtable, numbered when taken) and opens it.
    Result<Uuid> create_data_table(std::string_view relative_path = {});
    // Refused while any cell, key or column name is invalid (the message names the first).
    Status save_data_table();
    void revert_data_table();
    [[nodiscard]] const gameplay::DataTable* data_table() const noexcept;
    [[nodiscard]] const std::string& data_table_path() const noexcept { return dt_path_; }
    [[nodiscard]] bool data_table_dirty() const noexcept { return dt_dirty_; }
    // Edits; each is one undo step. set_data_table_cell stores the text and returns the cell's
    // problem, if any (invalid cells are kept and shown in red).
    Status set_data_table_cell(std::size_t row, std::size_t column, std::string text);
    std::size_t add_data_table_row(std::size_t at = static_cast<std::size_t>(-1)); // returns its index
    Status duplicate_data_table_row(std::size_t row);
    Status remove_data_table_row(std::size_t row);
    Status move_data_table_row(std::size_t row, int delta);
    Status add_data_table_column(std::string name, gameplay::DataType type, std::size_t at = static_cast<std::size_t>(-1));
    Status remove_data_table_column(std::size_t column); // not the key column
    Status set_data_table_column(std::size_t column, std::string name, gameplay::DataType type);
    Status sort_data_table(std::size_t column, bool descending = false);
    // Rectangular cell ranges (ADR-1219), inclusive, in table rows and columns. While the row
    // filter is set a range covers only the rows that pass it. Copy gives tab-separated text (what
    // spreadsheets put on the clipboard) and paste reads it, so ranges go to and from a spreadsheet.
    struct DataRange {
        std::size_t row0{0}, column0{0}, row1{0}, column1{0};
        bool operator==(const DataRange&) const = default;
    };
    void set_data_table_range(std::optional<DataRange> range);
    [[nodiscard]] std::optional<DataRange> data_table_range() const noexcept { return dt_range_; }
    [[nodiscard]] std::string copy_data_table_range(const DataRange& range) const;
    // Writes tab-separated text from the range's top-left cell as one undo step, adding rows at
    // the end when it runs past the last one; a single copied cell fills the whole range. Refused
    // when it is wider than the columns from there to the right. Returns the cells written.
    Result<DataRange> paste_data_table(const DataRange& at, std::string_view text);
    Status clear_data_table_range(const DataRange& range); // keys are kept
    void set_data_table_filter(std::string filter) { dt_filter_ = std::move(filter); }
    bool undo_data_table();
    bool redo_data_table();

    // ---- Curve Editor (ADR-1159) ----
    // `.vcurve` curve assets (ADR-1158) as a graph. Channels are numbered from 0; every edit is
    // one undo step of the editor's own history. open_curve refuses a curve that does not parse
    // (the panel shows the error and offers Edit as Text) and, while another curve has unsaved
    // changes, a different one.
    enum class CurvePreset : std::uint8_t { Linear, EaseIn, EaseOut, EaseInOut, Bell, Step };
    Status open_curve(std::string_view path);
    // Writes a starter curve (curves/Curve.vcurve, numbered when taken) and opens it.
    Result<Uuid> create_curve(std::string_view relative_path = {});
    Status save_curve(); // refused while Curve::problems() is not empty
    void revert_curve();
    [[nodiscard]] const gameplay::Curve* curve() const noexcept { return cv_curve_ ? &*cv_curve_ : nullptr; }
    [[nodiscard]] const std::string& curve_path() const noexcept { return cv_path_; }
    [[nodiscard]] bool curve_dirty() const noexcept { return cv_dirty_; }
    // Adds a key at `time`; without a value it lies on the curve (so the shape does not change).
    // A key already at that time is replaced. Returns its index, or nullopt for a bad channel.
    std::optional<std::size_t> curve_add_key(std::size_t channel, float time, std::optional<float> value = std::nullopt);
    // Replaces key `index`; keys are re-sorted and the key's new index returned. Refused when the
    // new time lands on another key.
    Result<std::size_t> curve_set_key(std::size_t channel, std::size_t index, const gameplay::CurveKey& key);
    Status curve_remove_key(std::size_t channel, std::size_t index);
    // Makes key `index` a Points segment (ADR-1440) from the argument list of a CSS linear() easing
    // ("0, 0.25 75%, 1", with or without `linear(...)`), as one undo step. Refused on bad syntax.
    Status curve_set_key_css_linear(std::size_t channel, std::size_t index, std::string_view css);
    Status curve_set_wrap(std::size_t channel, gameplay::CurveWrap pre, gameplay::CurveWrap post);
    Result<std::size_t> curve_add_channel(std::string name); // a copy of the shape of channel 0 when there is one
    Status curve_remove_channel(std::size_t channel);        // not the last one
    Status curve_rename_channel(std::size_t channel, std::string name);
    // Replaces a channel's keys with a preset shape from (0, 0) to (1, 1) (Bell returns to 0).
    Status curve_apply_preset(std::size_t channel, CurvePreset preset);
    bool undo_curve();
    bool redo_curve();
    [[nodiscard]] std::size_t curve_active_channel() const noexcept { return cv_channel_; }
    void set_curve_active_channel(std::size_t channel) noexcept;
    // Multi-key selection on the active channel (ADR-1218). The primary key (the one the key
    // fields edit) is always part of the selection; indices are sorted.
    void curve_select_keys(std::vector<std::size_t> keys);
    [[nodiscard]] const std::vector<std::size_t>& curve_selected_keys() const noexcept { return cv_sel_; }
    // Moves keys by (dt, dv) as one undo step. Refused when a key would pass an unselected key or
    // a number would stop being finite.
    Status curve_move_keys(std::size_t channel, const std::vector<std::size_t>& keys, float dt, float dv);
    Status curve_remove_keys(std::size_t channel, const std::vector<std::size_t>& keys); // one undo step
    // Copies the selected keys (times relative to the first); returns how many.
    std::size_t curve_copy_keys();
    // Pastes the copied keys with the first at `time`, replacing keys at the same times, as one undo
    // step, and selects them. Refused when nothing was copied or the channel would be too big.
    Result<std::vector<std::size_t>> curve_paste_keys(std::size_t channel, float time);
    [[nodiscard]] bool curve_snap() const noexcept { return cv_snap_; }
    void set_curve_snap(bool on) noexcept { cv_snap_ = on; }
    // Snap steps (ADR-1308); 0 snaps to the grid lines drawn at the current zoom. Negative or
    // non-finite steps count as 0.
    [[nodiscard]] std::pair<float, float> curve_snap_step() const noexcept { return {cv_snap_time_, cv_snap_value_}; }
    void set_curve_snap_step(float time, float value) noexcept;
    // Sets the segment mode or tangent of several keys as one undo step (ADR-1308). Tangent
    // changes keep each key's current slopes, as the key field does.
    Status curve_set_keys_interp(std::size_t channel, const std::vector<std::size_t>& keys, gameplay::CurveInterp interp);
    Status curve_set_keys_tangent(std::size_t channel, const std::vector<std::size_t>& keys, gameplay::CurveTangent tangent);
    // Sets the in and/or out slope of several keys (ADR-1450); a side left nullopt keeps each
    // key's current slope. Keys whose two slopes end up equal and that were User stay User; the
    // others become Broken so each side keeps its number. One undo step, or with `merge` part of
    // the field edit in progress (a drag of the key bar). Refused for non-finite slopes.
    Status curve_set_keys_slopes(std::size_t channel, const std::vector<std::size_t>& keys, std::optional<float> in, std::optional<float> out,
                                 bool merge = false);
    // Sets the in and/or out handle weight of several keys (ADR-1587) through
    // gameplay::set_curve_key_weights: only cubic sides change, weights clamp to [0.01, 1]. Undo
    // and `merge` as for slopes. Refused for non-finite weights.
    Status curve_set_keys_weights(std::size_t channel, const std::vector<std::size_t>& keys, std::optional<float> in,
                                  std::optional<float> out, bool merge = false);
    // Opens a result: scripts and shaders in the Script Editor (or code editor) at the match,
    // assets in the Assets panel.
    Status open_find_result(const text_search::Match& m);
    [[nodiscard]] std::size_t modified_script_count() const;
    [[nodiscard]] std::string script_text(std::string_view file) const;
    // Replaces the text of an open tab as an undoable edit (tests and tools; typing does the same).
    Status set_script_text(std::string_view file, std::string_view text);
    // Writes the tab to disk (empty: the active tab); the asset database refreshes, so a
    // running game hot-reloads it.
    Status save_script(std::string_view file = {});
    Status save_all_scripts();
    // Closes a tab; InvalidArgument when it has unsaved edits unless `discard`.
    Status close_script(std::string_view file, bool discard = false);
    // Throws away edits and reads the file again.
    Status revert_script(std::string_view file);
    // Diagnostics and outline of an open tab, as of its current text.
    [[nodiscard]] script::ScriptAnalysis script_analysis(std::string_view file) const;
    // 1-based caret line and column (UTF-8 bytes, as the Luau parser counts) of an open tab
    // ({0, 0} when not open).
    [[nodiscard]] std::pair<int, int> script_cursor(std::string_view file) const;
    // True when the file on disk changed since the tab read or saved it. Unmodified tabs
    // reload by themselves; modified ones show a bar offering Reload or Keep Mine.
    [[nodiscard]] bool script_changed_on_disk(std::string_view file) const;
    // Checks open tabs against the disk now (Studio does this about once a second).
    void poll_script_files();
    // Opens the folder holding `file` (or the folder itself) in the system file manager.
    Status show_in_file_manager(std::string_view file);
    // Absolute path of a project file given relative to the project, to assets/ or absolute;
    // empty when no such file exists.
    [[nodiscard]] fs::Path resolve_project_file(std::string_view file) const;
    [[nodiscard]] const std::string& code_editor_command() const noexcept { return code_editor_command_; }
    void set_code_editor_command(std::string command); // saved with the preferences
    // Tests: receives each command instead of starting a program (argv; empty argv = the
    // system handler with the file in `path`).
    using CodeEditorLauncher = std::function<Status(const std::vector<std::string>& argv, const fs::Path& path)>;
    void set_code_editor_launcher(CodeEditorLauncher launcher) { code_editor_launcher_ = std::move(launcher); }
    // Moves the asset to the project trash (ADR-0177); restore_trashed brings it back with the
    // same ID. Trash entries are newest first.
    [[nodiscard]] Status delete_asset(const Uuid& asset);
    [[nodiscard]] std::vector<assets::TrashEntry> trash_entries() const;
    [[nodiscard]] Status restore_trashed(std::string_view id);
    [[nodiscard]] Status purge_trashed(std::string_view id = {}); // empty id: empty the trash
    void open_trash() noexcept { show_trash_ = true; }
    // Earlier saves of the open scene, version 1 (the previous save) first, and restoring one
    // (ADR-0430). Restore refuses while playing or with unsaved edits, checks that the version
    // loads, makes it the current file (the replaced save becomes version 1) and reopens it.
    [[nodiscard]] std::vector<SceneVersion> scene_versions() const;
    [[nodiscard]] Status restore_scene_version(std::uint32_t generation);
    // Every file with earlier saves (ADR-0461): the open scene first, then gamut.project and prefabs.
    [[nodiscard]] std::vector<VersionedFile> versioned_files() const;
    [[nodiscard]] std::vector<SceneVersion> file_versions(std::string_view file) const;
    [[nodiscard]] Status restore_file_version(std::string_view file, std::uint32_t generation);
    // Line changes from saved version `generation` of `file` to the file as saved now (ADR-1176),
    // for Previous Versions' Compare. Unsaved edits in the open scene are not included.
    [[nodiscard]] Result<text_diff::Diff> file_version_diff(std::string_view file, std::uint32_t generation) const;
    // Opens Previous Versions on `file` (empty: the open scene).
    void open_file_versions(std::string file) {
        versions_file_ = std::move(file);
        show_scene_versions_ = true;
    }
    void open_scene_versions() noexcept { show_scene_versions_ = true; }
    [[nodiscard]] bool scene_versions_open() const noexcept { return show_scene_versions_; }
    [[nodiscard]] bool trash_open() const noexcept { return show_trash_; }
    // The asset last clicked in the Assets panel (F2 renames it, Delete trashes it).
    [[nodiscard]] const Uuid& focused_asset() const noexcept { return asset_focus_; }
    void focus_asset(const Uuid& asset) noexcept { asset_focus_ = asset; }
    // Show Asset in Assets (ADR-1262): opens the Assets panel, clears a search, type or folder
    // filter that hides the asset, selects it and scrolls it into view. False when unknown.
    bool show_asset_in_assets(const Uuid& asset);
    // The asset an object is made from, for Show Asset: its prefab, mesh model, sprite texture,
    // script or sound, in that order. Nil when it has none.
    [[nodiscard]] Uuid entity_source_asset(scene::Entity e);
    // Multi-selection in the Assets panel (ADR-0589). Replace = plain click, Toggle = Ctrl/Cmd+click,
    // Range = Shift+click from the last plainly clicked or toggled asset through `asset`, in
    // `visible` order (the panel passes the rows it shows). The focused asset is always selected.
    enum class AssetSelect : std::uint8_t { Replace, Toggle, Range };
    void select_asset(const Uuid& asset, AssetSelect mode, std::span<const Uuid> visible = {});
    void select_all_assets(std::span<const Uuid> visible); // Ctrl+A in the panel
    // Selected assets that still exist, focused one included, in selection order. Setting the
    // focus alone (focus_asset) collapses the selection to it.
    [[nodiscard]] std::vector<Uuid> selected_assets() const;
    [[nodiscard]] bool asset_selected(const Uuid& asset) const;
    // Bulk actions on several assets; each returns how many succeeded and appends failures to `errors`.
    std::size_t move_assets_to_folder(std::span<const Uuid> assets, std::string_view folder, std::vector<std::string>* errors = nullptr);
    std::size_t delete_assets(std::span<const Uuid> assets, std::vector<std::string>* errors = nullptr);
    void begin_delete_assets(std::span<const Uuid> assets); // one confirmation for all of them
    [[nodiscard]] const std::vector<Uuid>& pending_asset_deletes() const noexcept { return delete_many_; }
    // Model Import Settings on the focused (or first) selected model with the other selected models
    // already ticked under "Also apply to other models" (ADR-0576). False without a model.
    bool open_model_import_settings_for_selection();
    // Asset labels and saved searches (ADR-0591). Labels are stored in each asset's .meta.
    [[nodiscard]] std::vector<std::pair<std::string, std::size_t>> asset_labels() const;
    [[nodiscard]] Status set_asset_labels(const Uuid& asset, const std::vector<std::string>& labels);
    std::size_t add_asset_label(std::span<const Uuid> assets, std::string_view label, std::string* error = nullptr);
    std::size_t remove_asset_label(std::span<const Uuid> assets, std::string_view label);
    // Renames a label on every asset that has it (ADR-1207); assets that already carry `to` keep
    // one copy. The Assets search's `l:from` terms follow. Returns how many assets changed;
    // 0 with `error` set when `to` is not a valid label.
    std::size_t rename_asset_label(std::string_view from, std::string_view to, std::string* error = nullptr);
    void begin_edit_asset_labels(std::span<const Uuid> assets); // the Labels dialog
    [[nodiscard]] const std::vector<Uuid>& asset_labels_targets() const noexcept { return labels_targets_; }
    [[nodiscard]] std::vector<SavedAssetSearch> saved_asset_searches() const;
    [[nodiscard]] Status save_asset_search(std::string_view name); // the current text, type and folder
    bool apply_saved_asset_search(std::string_view name);
    [[nodiscard]] Status delete_saved_asset_search(std::string_view name);
    [[nodiscard]] const std::string& asset_filter() const noexcept { return asset_search_; }
    [[nodiscard]] std::optional<assets::AssetKind> asset_kind_filter() const noexcept { return asset_kind_filter_; }
    [[nodiscard]] const std::vector<Uuid>& model_import_also() const noexcept { return import_model_also_; }
    void open_asset_references(const Uuid& asset); // the References window
    void begin_rename_asset(const Uuid& asset);    // the Rename Asset dialog
    void begin_delete_asset(const Uuid& asset);    // the Delete Asset confirmation
    [[nodiscard]] bool asset_references_open() const noexcept { return show_asset_refs_; }
    [[nodiscard]] std::size_t asset_rows() const;              // assets shown with the current filters
    [[nodiscard]] std::vector<std::string> asset_folders() const; // every folder holding assets, sorted
    // Plain name for an asset kind: Texture -> "Image", Model -> "3D Model", SpriteSheet -> "Sprite Sheet".
    [[nodiscard]] static const char* asset_kind_label(assets::AssetKind kind) noexcept;
    // Preview renders allowed per editor frame (0 pauses thumbnail rendering).
    void set_thumbnail_budget(std::uint32_t per_frame) noexcept { thumbnail_budget_ = per_frame; }
    // Frame of the gizmo for the current selection (nullopt: nothing selected or not editing).
    [[nodiscard]] std::optional<gizmo::Frame> gizmo_frame();
    // The camera of the viewport as the gizmo sees it (editor camera, 2D or 3D).
    [[nodiscard]] gizmo::View gizmo_view(math::Vec2 viewport_size);
    // Pointer API in viewport pixels (origin top-left). press() starts a drag when a handle is
    // under the pointer and returns true; drag() applies the transform live; release() records
    // the undo entry; cancel() restores the transforms from before the drag.
    [[nodiscard]] gizmo::Handle gizmo_hover(math::Vec2 pixel, math::Vec2 viewport_size);
    bool gizmo_press(math::Vec2 pixel, math::Vec2 viewport_size);
    void gizmo_drag(math::Vec2 pixel, math::Vec2 viewport_size, bool invert_snap = false);
    void gizmo_release();
    void gizmo_cancel();
    [[nodiscard]] bool gizmo_dragging() const noexcept { return gizmo_active_.has_value(); }
    // Vertex snapping (Unreal's V): while a Move drag runs with it held, the pivot jumps to the
    // mesh vertex of another object nearest the pointer, within kVertexSnapPixels. The viewport
    // holds it while V is down; tests and tools set it directly.
    static constexpr float kVertexSnapPixels = 18.0f;
    void set_vertex_snap(bool held) noexcept { vertex_snap_held_ = held; }
    [[nodiscard]] bool vertex_snap_held() const noexcept { return vertex_snap_held_; }
    // Mesh vertex (world space) of an unselected object nearest `pixel`, if one is within
    // `radius` pixels; nearer the camera wins a tie. With no vertex in reach, the nearest edge
    // midpoint or face centre (ADR-1542, ADR-1578), then the nearest point along an edge (ADR-1579).
    struct SnapPoints {
        std::vector<math::Vec3> vertices, midpoints;
        std::vector<std::array<math::Vec3, 2>> edges; // unique triangle edges, for points along them (ADR-1579)
    };
    [[nodiscard]] std::optional<math::Vec3> vertex_snap_target(math::Vec2 pixel, math::Vec2 viewport_size,
                                                               float radius = kVertexSnapPixels);
    // Surface snapping (ADR-0960, Unity's Ctrl+Shift drag): while a Move drag runs with it held,
    // the selection follows the triangle or terrain under the pointer and rests against it
    // (its world box touches the surface along the hit normal). The viewport holds it while
    // Ctrl+Shift is down; tests and tools set it directly.
    void set_surface_snap(bool held) noexcept { surface_snap_held_ = held; }
    [[nodiscard]] bool surface_snap_held() const noexcept { return surface_snap_held_; }
    struct SurfaceSnapHit {
        math::Vec3 point, normal; // world space; the normal faces the camera
        scene::Entity entity;
    };
    // Nearest triangle of an unselected visible mesh, or terrain, under `pixel`.
    [[nodiscard]] std::optional<SurfaceSnapHit> surface_snap_target(math::Vec2 pixel, math::Vec2 viewport_size);
    // Nearest triangle of a visible mesh, or terrain, along a world ray (direction normalised)
    // within `max_distance` of `origin`, in the active scene; entities for which `skip` returns
    // true (and their children) are ignored. Shared by surface snapping and Play From Here.
    [[nodiscard]] std::optional<SurfaceSnapHit> raycast_surfaces(math::Vec3 origin, math::Vec3 direction, float max_distance,
                                                                 const std::function<bool(scene::Entity)>& skip = {});
    // Where the last drag snapped (drawn as a marker), or nullopt.
    [[nodiscard]] std::optional<math::Vec3> vertex_snap_point() const noexcept { return vertex_snap_point_; }
    // Spline control points of the selected entity in the viewport (spline_edit.cpp, ADR-0598).
    // hover() returns the point under the pointer or -1. press() with Move starts dragging that
    // point on a horizontal plane (vertical = a camera-facing upright plane), Insert adds a point
    // where the curve is under the pointer and drags it, Delete removes the point; each is one
    // undo step. drag() follows the pointer (snapping as the gizmo does); release() records the
    // undo entry; cancel() puts the point back.
    enum class SplinePointClick : std::uint8_t { Move, Insert, Delete };
    [[nodiscard]] int spline_point_hover(math::Vec2 pixel, math::Vec2 viewport_size);
    bool spline_point_press(math::Vec2 pixel, math::Vec2 viewport_size, SplinePointClick click = SplinePointClick::Move);
    void spline_point_drag(math::Vec2 pixel, math::Vec2 viewport_size, bool invert_snap = false, bool vertical = false);
    void spline_point_release();
    void spline_point_cancel();
    [[nodiscard]] bool spline_point_dragging() const noexcept { return spline_drag_.has_value(); }
    [[nodiscard]] int spline_point_selected() const noexcept { return spline_point_selected_; }
    // The joint gizmo (joint_gizmo.cpp, ADR-1519): the selected Joint or Joint2D in the viewport,
    // with handles for its anchor, a distance joint's connected anchor, the axis and the limits.
    // Pixels are viewport pixels for a viewport of `viewport_size`, as for spline points.
    [[nodiscard]] joint_gizmo::Part joint_gizmo_hover(math::Vec2 pixel, math::Vec2 viewport_size);
    bool joint_gizmo_press(math::Vec2 pixel, math::Vec2 viewport_size);
    void joint_gizmo_drag(math::Vec2 pixel, math::Vec2 viewport_size, bool invert_snap = false, bool vertical = false);
    void joint_gizmo_release();
    void joint_gizmo_cancel();
    [[nodiscard]] bool joint_gizmo_dragging() const noexcept { return joint_drag_.has_value(); }
    struct JointGizmoTarget {
        scene::Entity entity;
        math::Mat4 world;
        std::optional<math::Mat4> connected;
        joint_gizmo::Shape shape;
    };
    [[nodiscard]] std::optional<JointGizmoTarget> joint_gizmo_target(math::Vec2 viewport_size);

    [[nodiscard]] const std::vector<std::string>& messages() const noexcept { return status_messages_; }
    void notify(std::string message, bool error = false);
    // A notification with one button (ADR-1212), such as Show in Folder after an export: the
    // button sits beside the message in the status bar while it is fresh and in the history.
    void notify(std::string message, std::string action_label, std::function<void()> action, bool error = false);
    // A notification with up to kMaxNotificationActions buttons in order (ADR-1446), such as
    // Open and Show in Folder; extra buttons and buttons without a label or action are dropped.
    struct NotificationAction {
        std::string label;
        std::function<void()> run;
    };
    static constexpr std::size_t kMaxNotificationActions = 3;
    void notify(std::string message, std::vector<NotificationAction> actions, bool error = false);
    // Shows `file` in the system file manager from the notification (the common action).
    void notify_file(std::string message, const fs::Path& file);
    // Runs button `button` (0 = the first) of the notification `from_newest` rows back (0 =
    // newest); false when there is no such row or button.
    bool run_notification_action(std::size_t from_newest = 0, std::size_t button = 0);
    // Notification history (ADR-1148): the last 200 notify() messages with their time, newest
    // last, for the status bar's Notifications popup. Unread counts what arrived since the
    // popup was last opened (mark_notifications_read). A message that repeats any row of the
    // history (same text and severity) is grouped into it (ADR-1199; since ADR-1446 not only
    // the latest row): its count goes up, its time moves to the newest repeat and the row moves
    // to the end, so A, B, A, B keeps two rows. A repeat with buttons replaces the row's
    // buttons; a repeat without keeps them.
    struct Notification {
        std::string text;
        bool error{false};
        std::chrono::system_clock::time_point at{};
        std::uint32_t count{1};
        std::vector<NotificationAction> actions; // empty: no buttons (ADR-1212, ADR-1446)
        std::chrono::system_clock::time_point first_at{}; // the first of the grouped repeats
        std::string file;     // notify_file's file, so Show in Folder comes back after a restart
        bool earlier{false};  // restored from an earlier session of this project (ADR-1522)
    };
    [[nodiscard]] const std::deque<Notification>& notifications() const noexcept { return notifications_; }
    [[nodiscard]] std::size_t unread_notifications() const noexcept { return unread_notifications_; }
    [[nodiscard]] std::size_t unread_notification_errors() const noexcept { return unread_notification_errors_; }
    void mark_notifications_read() noexcept { unread_notifications_ = unread_notification_errors_ = 0; }
    void clear_notifications() noexcept;
    // The history is kept per project on this computer in .gamut/notifications.json (ADR-1522):
    // written two seconds after it changes and when the project closes, read back when it opens
    // (rows marked `earlier`; Show in Folder buttons come back, other buttons do not).
    void save_notification_history();
    void load_notification_history();

    // ---- Asset Store (asset_store.cpp, ADR-0174) ----
    // The store behind Window > Asset Store, created on first use with the network transport.
    [[nodiscard]] AssetStore& asset_store();
    // Tests (and embedders) replace it, e.g. with a fixture HTTP client.
    void set_asset_store(std::unique_ptr<AssetStore> store);
    // Moves a staged store download into the project, imports it and reveals it in the Assets
    // panel (main thread). Called by the store; the staging folder is consumed either way.
    [[nodiscard]] Result<library::InstallResult> commit_store_install(library::StagedInstall staged);
    // Native "open file" picker (asynchronous; `done` gets the paths, empty when cancelled or
    // when there is no window).
    void pick_files(std::function<void(std::vector<std::string>)> done);
    // Opens a web page in the user's browser; false when the platform cannot.
    bool open_url(const std::string& url);
    [[nodiscard]] render::GpuContext& gpu() noexcept { return gpu_; }

private:
    // Asset moves (ADR-1279): save the open asset documents, then point them at their new paths
    // and reload those whose file moved or was rewritten. `moved` maps an assets-relative path to
    // its new one (unchanged when it did not move); `rewritten` is project-relative.
    Status save_documents_before_move();
    void follow_moved_documents(const std::function<std::string(const std::string&)>& moved,
                                const std::vector<std::string>& rewritten);
    // ---- Studio 2 shell and panels (ADR-0450..0455; studio_shell.cpp, studio_*.cpp) ----
    void draw_workspace_bar(); // inside the main menu bar (ADR-2619)
    void draw_session_controls(float right); // quality and experience level, right end of the toolbar
    bool draw_inspector_header(scene::Entity e);
    void draw_place_panel();
    void draw_systems_panel();
    void draw_environment_panel();
    void draw_character_creator();
    void draw_audio_mixer();
    void draw_world_panel();
    // Undo for Studio 2 panels that edit an entity outside the Inspector: one step per drag or
    // typed value, like the Inspector, but with its own pending state so both can be open.
    struct PanelEdit {
        Uuid entity;
        std::vector<EntityState> before;
        bool dirty{false};
    };
    void panel_edit_begin(PanelEdit& edit, scene::Entity e);
    void panel_edit_end(PanelEdit& edit, bool changed, const char* label);
    // Draws the reflected fields of `schema` on `e` whose names pass `keep` (all when null).
    bool edit_schema_fields(scene::Entity e, const scene::ComponentSchema& schema, bool (*keep)(std::string_view) = nullptr);
    PanelEdit environment_edit_, audio_edit_, world_edit_;
    Experience experience_{Experience::Creator};
    OtherEngine other_engine_{OtherEngine::None};
    std::string inspector_filter_;
    std::string place_filter_;
    int place_category_{0};
    std::string systems_filter_;
    int systems_category_{0};
    bool show_place_{false};
    bool show_systems_{false};
    bool show_environment_{false};
    bool show_character_creator_{false};
    bool show_audio_mixer_{false};
    bool show_world_panel_{false};
    Editor(render::GpuContext& gpu, ui::UiContext& ui, platform::Platform* platform, platform::Window* window);

    // UI (panels.cpp / launcher.cpp)
    void draw_launcher();
    void draw_intro(); // the logo reveal over the launcher (launcher.cpp)
    void draw_workspace(float dt);
    void draw_menu_bar();
    void draw_toolbar();
    void draw_hierarchy();
    void draw_hierarchy_node(scene::Entity e, int depth = 0);
    // The categorised "+ Add" / Entity menu / Create Child items; `parent` null = scene root.
    void draw_create_entity_items(scene::Entity parent);
    // Entities to draw while filtering: matches plus their ancestors.
    void collect_hierarchy_matches(scene::Entity e, std::unordered_set<Uuid, UuidHash>& keep, bool& any);
    std::string hierarchy_filter_, add_component_filter_;
    std::string hierarchy_scope_, hierarchy_scope_label_;
    bool draw_add_component(scene::Entity e);       // the Inspector button and its picker
    void draw_roles(scene::Entity e);               // the Inspector "Make it a..." buttons
    std::optional<Role> pending_role_;
    void draw_lesson();
    void draw_lesson_picker();
    Lesson lesson_{Lesson::None};
    std::size_t lesson_step_{0};
    std::size_t lesson_scrolled_{static_cast<std::size_t>(-1)}; // step last scrolled into view
    bool lesson_won_{false};
    bool add_component_raw(scene::Entity e, std::string_view id); // no undo (inside an inspector edit)
    bool add_plugin_component_raw(scene::Entity e, std::string_view component); // ADR-0966
    bool draw_plugin_components(scene::Entity e);                               // inspector sections
    void draw_plugin_panels();
    void run_requested_plugin_commands();
    std::set<std::string, std::less<>> open_plugin_panels_;
    std::size_t plugin_panel_draws_{0};
    std::vector<physics::DebugLine> plugin_gizmo_scratch_;
    std::unordered_set<Uuid, UuidHash> hierarchy_keep_, hierarchy_reveal_;
    Uuid hierarchy_revealed_for_{};
    bool hierarchy_scroll_{false};
    int hierarchy_open_add_{0}, add_component_open_{0};
    std::size_t hierarchy_rows_{0}, hierarchy_matches_{0};
    Uuid inline_rename_id_;          // ADR-1261
    std::string inline_rename_buf_;
    int inline_rename_frames_{0};
    std::size_t hierarchy_rows_drawn_{0}; // ADR-1256: rows built in full (the rest are scrolled away)
    float hierarchy_row_h_{0};            // measured row height, 0 until the first row is drawn
    void draw_inspector();
    void draw_assets();
    void draw_console();
    void draw_viewport();
    void draw_status_bar();
    void draw_modals();
    void handle_shortcuts();
    void viewport_input(math::Vec2 size, bool hovered);
    void build_layout(unsigned int dockspace_id, Layout layout);
    void draw_window_menu();
    bool* panel_flag(Panel panel) noexcept;
    // Which panels are open, one bit per Panel; saved with the preferences when it changes.
    [[nodiscard]] std::uint64_t open_panels() const noexcept;
    void set_open_panels(std::uint64_t mask) noexcept;
    void save_workspace_if_changed();
    std::uint64_t saved_panels_{0};
    bool panels_restored_{false}; // the preferences named the open panels
    std::vector<CustomLayout> custom_layouts_;
    std::string active_custom_layout_; // shown ticked in Window > Layout
    char layout_name_buf_[64]{};
    // Inspector helpers
    bool inspect_components(scene::Entity e);
    void begin_inspector_frame(scene::Entity e);
    void end_inspector_frame(scene::Entity e, bool changed);

    void set_scene(std::unique_ptr<scene::Scene> scene, std::string path);
    void update_title();
    [[nodiscard]] Status ensure_viewport(std::uint32_t w, std::uint32_t h);
    [[nodiscard]] math::Aabb entity_bounds(scene::Entity e, bool* has_mesh);
    // World bounds of the drawable parts of `root`'s subtree (its origin when nothing draws).
    [[nodiscard]] math::Aabb subtree_world_bounds(scene::Entity root);
    // Selected entities without a selected ancestor, in selection order.
    [[nodiscard]] std::vector<scene::Entity> selected_roots();
    void draw_overlays_3d(render::SceneRenderer& r);
    void draw_overlays_2d(render::SpriteBatch& b);
    void prune_selection();
    void reset_simulation();
    bool inspect_script(script::ScriptComponent& c);

    render::GpuContext& gpu_;
    ui::UiContext& ui_;
    platform::Platform* platform_;
    platform::Window* window_;
    bool game_mouse_captured_{false}; // Play locked the cursor for mouse look (ADR-0343)
    bool game_mouse_released_{false}; // Escape gave the cursor back until the viewport is clicked
    EditorOptions options_;

    std::optional<project::Project> project_;
    std::unique_ptr<assets::AssetDatabase> db_;
    std::unique_ptr<runtime::GpuAssetCache> cache_;
    std::unique_ptr<ThumbnailCache> thumbnails_; // destroyed before cache_ (borrows its textures)
    // Character Creator's live preview (studio_character.cpp): a private scene, view and target.
    struct CharacterPreview;
    struct CharacterPreviewDeleter {
        void operator()(CharacterPreview* p) const noexcept;
    };
    std::unique_ptr<CharacterPreview, CharacterPreviewDeleter> character_preview_; // before cache_ and thumbnails_
    [[nodiscard]] Status render_character_preview(rhi::CommandBuffer& cmd);
    // Material Editor preview (material_preview.cpp, ADR-1060).
    struct MaterialPreview;
    struct MaterialPreviewDeleter {
        void operator()(MaterialPreview* p) const noexcept;
    };
    std::unique_ptr<MaterialPreview, MaterialPreviewDeleter> material_preview_; // before cache_
    // Extra viewports (extra_viewports.cpp, ADR-1065).
    struct ExtraViewports;
    struct ExtraViewportsDeleter {
        void operator()(ExtraViewports* p) const noexcept;
    };
    std::unique_ptr<ExtraViewports, ExtraViewportsDeleter> extra_viewports_; // before cache_
    std::uint64_t render_settings_revision_{0}; // bumped by apply_quality; extra views copy the settings
    ExtraViewports& extra_viewports();
    template <typename Fn> decltype(auto) with_extra_camera(int index, Fn&& fn);
    [[nodiscard]] Status render_extra_viewports(rhi::CommandBuffer& cmd);
    void draw_extra_viewports();
    void draw_extra_viewport_menu();
    void apply_quad_view_dock();
    void load_extra_viewports();
    // Per-project workspace (ADR-1211): open panels, the layout preset and dock positions in the
    // project's .gamut/workspace.json, written when panels change and when the project closes,
    // and restored when it opens (projects without one keep the Studio-wide workspace).
    void save_project_workspace() const;
    bool load_project_workspace();
    void note_recent_scene(const std::string& path);
    std::vector<std::string> recent_scenes_;
    bool recent_scenes_dirty_{false};
    void save_extra_viewports() const;
    MaterialPreviewShape material_preview_shape_{MaterialPreviewShape::Sphere};
    MaterialPreviewLight material_preview_light_{MaterialPreviewLight::Studio};
    std::uint64_t material_revision_{0}; // bumped by save_material: the preview re-renders
    [[nodiscard]] Status render_material_preview(rhi::CommandBuffer& cmd);
    void draw_material_preview();
    // Hair panel preview (hair_preview.cpp, ADR-2314).
    struct HairPreview;
    struct HairPreviewDeleter {
        void operator()(HairPreview* p) const noexcept;
    };
    std::unique_ptr<HairPreview, HairPreviewDeleter> hair_preview_; // before cache_
    // Path-traced reference view (reference_view.cpp, ADR-2431).
    struct ReferenceView;
    struct ReferenceViewDeleter {
        void operator()(ReferenceView* p) const noexcept;
    };
    std::unique_ptr<ReferenceView, ReferenceViewDeleter> reference_;
    bool reference_view_{false};
    bool reference_denoise_{true};
    [[nodiscard]] bool reference_view_active() const;
    [[nodiscard]] Status render_reference_view(rhi::CommandBuffer& cmd, scene::Scene& s, std::uint32_t w, std::uint32_t h);
    Uuid hair_preview_entity_{};
    [[nodiscard]] Status render_hair_preview(rhi::CommandBuffer& cmd);
    void draw_hair_preview(scene::Entity e);
    std::size_t asset_items_drawn_{0}; // ADR-1257
    bool asset_grid_{true}; // thumbnail tiles by default, like Unreal's Content Browser
    std::string asset_search_, asset_folder_;
    std::optional<assets::AssetKind> asset_kind_filter_;
    [[nodiscard]] bool asset_visible(const assets::AssetRecord& r) const;
    void draw_asset_folders(const std::vector<std::string>& folders);
    float asset_tile_size_{88.0f};
    std::uint32_t thumbnail_budget_{2};
    void draw_asset_item(const assets::AssetRecord& r); // context menu, drag source, double-click, tooltip
    std::unique_ptr<runtime::AssetHotReloader> hot_reload_; // watches assets/ while a project is open
    std::unique_ptr<assets::ImportQueue> imports_;          // background imports (ADR-0189)
    std::unique_ptr<plugin::PluginManager> editor_plugins_; // "editor" target, while editing
    std::uint64_t editor_plugin_generation_ = 0;             // bumped by every reload_plugins() load
    std::unique_ptr<plugin::PluginManager> play_plugins_;   // "player" target, during Play
    std::vector<plugin::Manifest> plugin_manifests_;
    std::vector<plugin::DiscoveryIssue> plugin_issues_;
    std::unique_ptr<plugin::PluginWatcher> plugin_watcher_; // ADR-0707, while editing a project
    bool auto_reload_plugins_{true};
    std::vector<plugin::PluginStatus> play_plugin_statuses_;
    bool plugins_suspended_{false}; // editor plugins unloaded for Play; reload on Stop
    bool show_plugins_{false};
    std::string plugin_new_name_;
    void draw_plugins_panel();
    void draw_plugin_menu_items();
    struct ImportBatch {
        std::size_t imported{0}, up_to_date{0}, failed{0}, cancelled{0};
        bool reported{true};
    } import_batch_;
    float import_poll_{0.0f};
    std::unique_ptr<runtime::SceneView> view_;
    std::unique_ptr<scene::Scene> scene_;
    std::unique_ptr<scene::Scene> play_scene_;
    std::string scene_path_;
    UndoStack undo_;
    // Collaboration (ADR-2607). Declared after scene_ so the session goes first.
    std::unique_ptr<collab::Session> collab_;
    scene::Scene* collab_scene_{nullptr}; // the shared document (scene_ unless in prefab mode)
    std::string collab_name_;
    std::string collab_join_text_;
    std::string collab_error_;
    std::vector<std::string> collab_log_;
    bool show_collab_{false};
    bool collab_view_only_told_{false};
    double collab_held_since_{-1.0};
    std::chrono::steady_clock::time_point collab_epoch_{std::chrono::steady_clock::now()};
    void collab_observe(const std::string& label, const std::vector<EntityState>& from, const std::vector<EntityState>& to);
    void collab_note(std::string line);
    void draw_collaboration();
    void draw_collab_toolbar();
    // Prefab mode (ADR-0577): the scene set aside while a prefab is open on its own.
    struct PrefabStage {
        Uuid asset;
        std::string path;  // the prefab's asset path
        Uuid root;         // instance root uuid in the stage scene
        std::unique_ptr<scene::Scene> scene;
        std::string scene_path;
        UndoStack undo;
        std::vector<Uuid> selection;
        EditorCamera camera;
        // Prefabs opened from inside a prefab (ADR-1518): the levels set aside, outermost first,
        // each with its stage scene, undo history, selection and camera.
        struct Level {
            Uuid asset;
            std::string path;
            Uuid root;
            std::unique_ptr<scene::Scene> scene;
            UndoStack undo;
            std::vector<Uuid> selection;
            EditorCamera camera;
        };
        std::vector<Level> parents;
        std::vector<Uuid> saved; // prefabs saved in this visit, whose instances follow on the way back
    };
    std::optional<PrefabStage> prefab_stage_;
    bool prefab_close_prompt_{false}; // "Save changes to the prefab?" on Back with unsaved edits
    void draw_prefab_stage_bar();
    std::unique_ptr<jobs::JobSystem> jobs_; // created on first use; outlives play_physics_
    gameplay::Simulation sim_;
    std::unique_ptr<script::ScriptHost> play_scripts_; // fresh per play session, hot reloads files
    // Script debugger (ADR-0106; editor/src/script_debugger.cpp).
    script::StepAction on_debug_stop(script::DebugStop& stop);
    void apply_debugger_to_play();
    void load_breakpoints();
    void save_breakpoints() const;
    void draw_script_debugger();
    FramePump frame_pump_;
    std::map<std::string, std::vector<script::SourceBreakpoint>> breakpoints_;
    bool break_on_error_{true};
    script::DebugStop* debug_stop_{nullptr};
    std::optional<script::StepAction> debug_action_;
    bool debug_stop_after_resume_{false}; // Stop pressed while stopped: end play once the call returns
    std::uint64_t debug_stop_count_{0};
    std::size_t debug_frame_{0};       // selected call-stack frame
    std::string debug_source_path_;    // shown in the panel
    std::vector<std::string> debug_source_lines_;
    int debug_source_line_{0};         // highlighted (the stop line), 0 = none
    bool debug_source_scroll_{false};
    std::vector<std::string> debug_watches_;
    std::string debug_edit_text_;  // Variables tab "Set" popup (ADR-1188)
    std::string debug_edit_error_;
    std::string debug_watch_input_, debug_eval_input_, debug_eval_result_;
    std::unique_ptr<physics::PhysicsWorld> play_physics_; // fresh per play session
    std::unique_ptr<animation::AnimationSystem> play_animation_; // fresh per play session
    std::unique_ptr<animation::AnimationSystem> edit_sprites_;   // previews SpriteAnimator frames while editing
    std::unique_ptr<tilemap::TilemapSystem> tilemaps_;           // tile sets + tile colliders (edit and play)
    std::unique_ptr<terrain::TerrainSystem> terrains_;           // terrain chunks + colliders (edit and play)
    std::unique_ptr<procgen::ProceduralGraphSystem> procedural_graphs_; // ProceduralGraph points (edit and play, ADR-2501)
    [[nodiscard]] procgen::ProceduralGraphSettings procedural_graph_settings() const;
    // "Create Sprite Sheet" popup of the asset table.
    Uuid sheet_texture_;
    bool rename_popup_{false}; // Edit > Rename Selected... (ADR-1242)
    BatchRename rename_dialog_;
    Uuid import_texture_; // "Texture Import Settings" popup target
    assets::TextureImportSettings import_edit_;
    void draw_model_import_settings();
    Uuid import_model_; // "Model Import Settings" popup target
    assets::ModelImportSettings import_model_edit_;
    std::optional<ModelImportSummary> import_model_summary_;
    std::future<Result<ModelImportSummary>> import_model_summary_job_; // summarize_model off the main thread
    std::vector<std::future<Result<ModelImportSummary>>> retired_summary_jobs_; // dialog closed while running
    void poll_model_import_summary();
    std::vector<FileClip> import_model_file_clips_;
    bool import_model_waiting_{false};
    std::string import_model_error_; // why the last Apply failed, shown in the dialog
    assets::ModelImportSettings import_model_original_; // as opened, to find what the edit changed
    std::vector<Uuid> import_model_also_;              // "Also apply to" models (ADR-0576)
    std::string import_model_also_filter_; // the dialog applied and waits for the background import
    // Queued settings changes (ADR-0575): the .meta to put back if the import fails.
    struct PendingModelSettings {
        json::Value previous;
        std::string path;
        bool requeue{false}; // the settings changed while an import with older ones was running
    };
    std::unordered_map<Uuid, PendingModelSettings, UuidHash> pending_model_settings_;
    std::unordered_map<Uuid, ModelSettingsResult, UuidHash> model_settings_results_;
    // Stale sources the asset watcher handed to the import queue (ADR-2612); poll_imports applies
    // them as a hot reload once the queue finishes them.
    std::unordered_map<Uuid, std::string, UuidHash> watcher_imports_;
    bool watch_through_queue_{false}; // set while poll_asset_changes scans
    // Writes `next` to the .meta and queues the re-import, remembering `current` to put back.
    Status queue_settings_reimport(const Uuid& asset, const std::string& path, const json::Value& current,
                                   const json::Value& next);
    int sheet_columns_{4}, sheet_rows_{1};
    float sheet_fps_{10.0f};
    // "Pack Folder into Atlas" popup: the folder and the packer settings.
    std::string atlas_folder_;
    bool atlas_popup_{false};
    char atlas_name_[128]{"atlas"};
    int atlas_padding_{2}, atlas_max_size_{4096};
    float atlas_ppu_{0}, atlas_fps_{10.0f};
    std::unique_ptr<particles::ParticleSystem> play_particles_;  // fresh per play session
    // IK posing (ik_tools.cpp, ADR-0487)
    bool ik_posing_enabled_{true};
    Uuid ik_pose_root_;
    std::vector<std::pair<Uuid, scene::Transform>> ik_pose_backup_; // bones of the posed character
    void end_ik_posing(bool restore = true);
    void draw_ik_rig_section(scene::Entity e);
    // effect preview (effect_preview.cpp, ADR-0484)
    std::unique_ptr<particles::ParticleSystem> effect_preview_system_;
    EffectPreview effect_preview_mode_{EffectPreview::Selected};
    bool effect_preview_paused_{false};
    float effect_preview_speed_{1};
    float effect_preview_time_{0};
    float effect_preview_idle_{0}; // seconds every previewed one-shot emitter has been finished
    Uuid effect_preview_uuid_;     // root of the last previewed effect (restart when it changes)
    std::vector<scene::Entity> effect_preview_emitters_;
    void stop_effect_preview();
    void draw_effect_preview_overlay(math::Vec2 origin, math::Vec2 size);
    std::unique_ptr<navigation::NavigationSystem> play_navigation_; // fresh per play session
    std::unique_ptr<embody::Embodiment> play_embodiment_;          // fresh per play session (ADR-1321)
    std::unique_ptr<ai::AiSystem> play_ai_;                         // fresh per play session
    std::unique_ptr<sequencer::SequencerSystem> play_sequencer_;    // fresh per play session
    bool show_ai_{false};
    std::vector<ai::DebugLine> ai_scratch_;
    std::unique_ptr<audio::AudioEngine> audio_;           // opened on first use, kept across sessions
    bool audio_failed_{false};
    audio::Mix pre_play_mix_{}; // the mixer as it was when Play started (ADR-0458)
    // Variables the scripts declare while the inspector runs them (ADR-1707): kept apart from
    // the process-wide registry and from Studio's, and declared before the host that points at it.
    cvar::Registry edit_cvars_;
    std::unique_ptr<script::ScriptHost> edit_scripts_; // inspector property discovery
    std::unique_ptr<player::PlatformInput> input_;     // game input, enabled while the viewport has focus
    float script_poll_{0};
    bool show_colliders_{false}; // ADR-0901: selected colliders are always drawn
    bool show_icons_{true};      // ADR-1146: viewport icons for lights, cameras, sounds...
    std::unordered_map<Uuid, bool, UuidHash> icon_occlusion_; // ADR-1502: last result per icon
    std::size_t icon_occlusion_cursor_{0};                     // next icon to re-test
    // The icon under `pixel` (nearest to the camera), or null.
    [[nodiscard]] scene::Entity pick_viewport_icon(math::Vec2 pixel, math::Vec2 size);
    void draw_viewport_icons(math::Vec2 origin, math::Vec2 size);
    bool show_navmesh_{false};
    bool show_bounds_{false};
    std::vector<std::pair<math::Vec3, math::Vec3>> bounds_scratch_;
    std::vector<std::pair<math::Vec3, math::Vec3>> outline_scratch_; // post-process volume shapes (ADR-1063)
    bool show_ik_{false};
    bool show_bones_{false};   // selected characters' bones (ADR-0208)
    bool show_weights_{false}; // weights of the Skeleton card's selected bone
    std::unique_ptr<navigation::NavigationSystem> edit_navigation_; // navmesh preview while editing
    std::vector<navigation::DebugLine> nav_scratch_;
    bool show_traffic_{false};
    std::vector<navigation::DebugLine> traffic_scratch_;
    // Edit-mode lane graphs of the scene's TrafficNetwork entities, rebuilt when the component's
    // fields or the .vroads text change (the file is re-read about once a second).
    struct TrafficPreview {
        Uuid entity;
        std::string fields;  // serialized component settings
        std::string network; // .vroads text last built from
        std::shared_ptr<const traffic::LaneGraph> graph;
        std::string error;
        int frames{0};
    };
    std::vector<TrafficPreview> traffic_previews_;
    render::QualityTier quality_{render::QualityTier::High};
    bool quality_auto_{false};
    std::string texture_preview_{"off"};
    std::shared_ptr<assets::ShippedTextures> shipped_;
    // Points the database at the preview of texture_preview_ (or the cooked data).
    [[nodiscard]] Status apply_texture_preview();
    render::DebugView debug_view_{render::DebugView::None};
    float texel_density_target_{512.0f}; // ADR-1061
    void apply_quality();
    void collect_collider_lines(scene::Scene& s); // ADR-0901
    void add_center_of_mass_marks(scene::Scene& s); // ADR-1507
    std::vector<physics::DebugLine> collider_scratch_;
    struct MassProbe { // ADR-1507: the last edit-mode measurement
        Uuid entity;
        physics::ColliderComponent collider;
        std::optional<physics::RigidBodyComponent> body;
        Uuid mesh_asset;
        std::string primitive;
        const void* procedural{nullptr};
        math::Vec3 scale;
        std::optional<physics::BodyMassProperties> local; // measured at the origin, unrotated
        bool valid{false};
    };
    MassProbe mass_probe_;
    physics::CollisionMeshCache collider_meshes_; // edit-mode overlay of convex/mesh colliders
    const void* collider_meshes_db_{nullptr};     // database the cache's provider reads
    [[nodiscard]] physics::CollisionMeshCache* collider_meshes();
    bool focus_viewport_{false};
    PlayState play_state_{PlayState::Editing};
    std::string component_clipboard_type_;
    json::Value component_clipboard_;
    std::vector<std::function<void()>> pending_component_ops_;
    void component_card_menu(scene::Entity e, std::string_view type);
    void run_pending_component_ops();
    float play_time_scale_{1.0f};
    std::optional<math::Vec3> play_spawn_; // set by play_from_here for the next start_play
    bool play_spawn_applied_{false};
    std::string play_locale_; // Play > Language (ADR-0561); empty = project default
    // String Tables window (ADR-0562).
    struct StringTableEdit {
        struct File {
            fs::Path path;
            std::optional<std::string> before, after; // nullopt: the file did not exist
        };
        std::vector<File> files;
    };
    std::vector<StringTableColumn> string_columns_;
    std::vector<std::string> string_keys_;
    std::vector<StringTableEdit> string_undo_, string_redo_;
    bool show_string_tables_{false};
    bool string_tables_loaded_{false};
    std::string string_filter_, string_new_key_, string_new_text_, string_new_code_, string_new_name_;
    bool string_missing_only_{false};
    std::string string_edit_key_, string_edit_locale_, string_edit_buf_;
    std::string string_note_key_, string_note_buf_; // key whose note popup is open (ADR-1171)
    std::string string_rename_key_, string_rename_buf_; // row whose rename popup is open (ADR-1172)
    std::string string_rename_from_;                    // key or plural message being renamed
    bool string_edit_focus_{false};
    bool string_tables_focused_{false}; // the window has its own Ctrl+Z / Ctrl+Y
    Status write_string_tables(StringTableEdit edit);
    bool apply_string_edit(const StringTableEdit& edit, bool undo);
    void draw_string_tables();
    bool show_hair_{false};
    void draw_hair_panel();
    void draw_hair_keying(scene::Entity e, groom::GroomComponent& c); // ADR-1933
    struct HairCache {
        Uuid id;
        groom::GroomComponent key;
        HairReport report;
        bool valid{false};
    };
    HairCache hair_cache_;
    std::string hair_save_path_; // Hair panel: where "Save groom" writes (ADR-1930)
    std::string hair_abc_path_;  // Hair panel: the Alembic file "Import" converts (ADR-1936)
    bool hair_abc_metres_{false}; // Hair panel: the Alembic file is in metres, not centimetres
    // Hair panel keyframing (ADR-1933): the layer, clip, time and joint being keyed.
    struct HairKeying {
        int layer{0};
        std::string clip{"flick"};
        float time{0.0f};
        int joint{0};
        math::Vec3 euler{}; // degrees, the joint's rotation at `time` as last read or set
        bool synced{false}; // euler holds the clip's pose at `time`
        std::string cached_asset; // the file the rig summary was read from, and when it changed
        std::filesystem::file_time_type cached_stamp{};
        std::optional<Result<std::vector<HairRigLayerInfo>>> cached;
    } hair_key_;
    // Reads, edits and rewrites the bound groom file as one undo step (ADR-1933).
    Status edit_hair_file(scene::Entity e, std::string label, const std::function<Status(groom::Groom&)>& edit,
                          const std::function<void(groom::GroomComponent&)>& component = {});
    Result<groom::Groom> read_hair_file(scene::Entity e, std::string* path = nullptr);
    std::vector<EntityState> hair_drag_before_; // slider drag in progress: state before it
    bool show_face_{false};
    void draw_face_panel();
    struct FacePreview {
        Uuid root;
        std::optional<animation::LipSyncComponent> lipsync; // as before the preview
        bool had_lipsync{false};
        bool had_performance{false}; // FacePerformance before the preview (live face, ADR-1387)
    };
    std::optional<FacePreview> face_preview_;
    std::unique_ptr<anatomy::capture::LiveFaceReceiver> live_face_rx_;
    std::optional<anatomy::capture::LiveFaceSmoother> live_face_smoother_;
    LiveFaceLink live_face_;
    int live_face_port_{anatomy::capture::kLiveLinkFacePort};
    std::vector<EntityState> face_drag_before_;
    std::string face_line_{"Hello there. Is anyone home?"};
    std::string face_voice_clip_; // Speech voice clip (ADR-1625); empty = typed line only
    std::unordered_map<std::string, std::shared_ptr<const animation::VoiceEnvelope>> face_voices_;
    std::string face_mix_with_;
    float face_mix_{0.0f};
    bool show_navigation_{false};
    void draw_navigation_panel();
    NavPathTest nav_path_;
    math::Vec3 nav_from_{0, 0, 0}, nav_to_{5, 0, 5};
    std::vector<EntityState> nav_drag_before_;
    int nav_link_preset_{0};
    int nav_area_preset_{0};
    bool show_physics_{false};
    void draw_physics_panel();
    bool show_gameplay_{false};
    void draw_gameplay_panel();
    bool show_version_control_{false};
    void draw_version_control_panel();
    void draw_conflict_blocks(const std::string& repo_path); // ADR-1151
    void draw_blame(const std::string& repo_path);           // ADR-1151
    bool show_frame_debugger_{false};
    bool show_test_runner_{false};
    bool show_find_in_files_{false};
    bool show_asset_audit_{false};
    bool show_reference_viewer_{false};
    std::optional<assets::ReferenceIndex> ref_view_index_;
    std::optional<assets::ReferenceGraph> ref_view_graph_;
    std::string ref_view_centre_, ref_view_selected_;
    int ref_view_user_depth_{2}, ref_view_dependency_depth_{2};
    float ref_view_zoom_{1.0f};
    bool ref_view_fit_{false};
    // The index is read on a worker thread (ADR-1536) from a copy of the asset records; the result
    // is applied on the UI thread, and dropped when it belongs to another project.
    std::future<assets::ReferenceIndex> ref_view_job_;
    fs::Path ref_view_job_root_;
    bool ref_view_rescan_{false};
    void start_reference_scan();
    void apply_reference_scan(bool wait);
    void draw_reference_viewer();
    bool show_data_table_{false};
    std::string dt_path_, dt_error_, dt_filter_, dt_new_column_, dt_rename_;
    std::optional<gameplay::DataTable> dt_table_;
    std::vector<gameplay::DataTable> dt_undo_, dt_redo_;
    bool dt_dirty_{false}, dt_editing_{false};
    int dt_new_type_{0}, dt_retype_{0};
    std::size_t dt_select_row_{static_cast<std::size_t>(-1)};
    std::optional<DataRange> dt_range_;
    std::optional<std::pair<std::size_t, std::size_t>> dt_anchor_; // last cell clicked: row, column
    [[nodiscard]] std::vector<std::size_t> dt_range_rows(std::size_t row0, std::size_t row1) const;
    void dt_checkpoint();
    void draw_data_table_editor();
    bool show_curve_editor_{false};
    bool show_embodiment_{false};
    void draw_embodiment_panel();
    float embody_push_strength_{60.0f};
    std::vector<EntityState> embody_drag_before_;
    std::string cv_path_, cv_error_, cv_new_channel_;
    std::string cv_points_text_, cv_points_error_; // the key bar's CSS linear() field while it is edited (ADR-1440)
    bool cv_points_editing_{false};
    std::optional<gameplay::Curve> cv_curve_;
    std::vector<gameplay::Curve> cv_undo_, cv_redo_;
    bool cv_dirty_{false}, cv_frame_{true}, cv_field_edit_{false};
    std::size_t cv_channel_{0};
    std::optional<std::size_t> cv_key_; // selected key of the active channel
    std::uint32_t cv_hidden_{0};        // channel visibility bits
    float cv_t0_{0}, cv_t1_{1}, cv_lo_{0}, cv_hi_{1}, cv_probe_{0};
    struct CurveDrag {
        std::size_t key{0};
        int handle{0}; // 0 key, 1 in, 2 out
        bool started{false};
    };
    std::optional<CurveDrag> cv_drag_;
    std::vector<std::size_t> cv_sel_;            // selected keys of the active channel, sorted
    std::vector<gameplay::CurveKey> cv_clip_;    // copied keys, times relative to the first
    std::vector<gameplay::CurveKey> cv_drag_from_; // the channel's keys when a group drag began
    std::optional<math::Vec2> cv_box_;           // box selection start (screen) while dragging
    bool cv_snap_{false}, cv_toggle_on_release_{false};
    float cv_snap_time_{0}, cv_snap_value_{0}; // 0: the visible grid (ADR-1308)
    std::optional<float> cv_hover_t_;            // curve time under the mouse last frame
    void cv_checkpoint();
    void draw_curve_editor();
    std::array<double, static_cast<std::size_t>(BackgroundTaskKind::Count)> task_started_{}; // steady seconds, 0 = idle
    std::array<std::string, static_cast<std::size_t>(BackgroundTaskKind::Count)> task_detail_{}; // last detail while running
    std::deque<FinishedBackgroundTask> finished_tasks_;
    double last_task_finish_{0.0}; // steady seconds
    // ADR-1635: each kind's outcome as its job reported it, taken by background_tasks() when it
    // notes the task finished; cleared when the kind starts running again.
    std::array<std::pair<BackgroundTaskOutcome, std::string>, static_cast<std::size_t>(BackgroundTaskKind::Count)> task_outcome_{};
    void set_task_outcome(BackgroundTaskKind kind, BackgroundTaskOutcome outcome, std::string result);
    void draw_background_tasks_button(const std::vector<BackgroundTask>& tasks);
    std::optional<assets::SizeAudit> audit_;
    bool audit_unused_only_{false};
    std::string audit_filter_;
    void draw_asset_audit();
    FindInFilesState find_;
    void draw_find_in_files();
    std::future<Result<text_search::Report>> find_future_;
    std::vector<std::future<Result<text_search::Report>>> abandoned_finds_;
    std::shared_ptr<std::atomic<bool>> find_cancel_; // the running search's flag (ADR-1355)
    std::chrono::steady_clock::time_point find_started_{};
    void poll_find_in_files();
    bool show_script_editor_{false};
    std::shared_ptr<platform::GpuCapture> gpu_capture_;
    bool load_renderdoc_{false};
    std::size_t gpu_captures_reported_{0};
    std::uint32_t gpu_capture_wait_{0}; // frames left to wait for a requested capture
    void poll_gpu_captures();
    void draw_gpu_capture_bar();
    std::string blender_path_, blender_status_;
    void draw_frame_debugger();
    void draw_frame_debug_draws(const std::vector<const rhi::DrawRecord*>& draws);
    std::string frame_debug_pass_, frame_debug_resource_, frame_debug_filter_;
    std::optional<render::CompiledGraphInfo> frame_debug_frozen_;
    bool frame_debug_show_culled_{false};
    rhi::DrawCapture frame_draws_;
    std::optional<std::uint32_t> frame_debug_draw_;
    bool frame_draws_frozen_{false};
    std::optional<project::VcsStatus> vcs_;
    std::chrono::steady_clock::time_point vcs_refreshed_{};
    std::string vcs_message_, vcs_commit_message_, vcs_selected_;
    bool vcs_message_is_error_{false};
    std::unordered_set<std::string> vcs_unchecked_; // files left out of the next commit
    std::map<std::string, scene::DocumentDiff> vcs_diffs_; // per path, cleared on refresh
    std::future<Result<std::string>> vcs_pull_job_;
    std::string vcs_pull_scene_before_; // HEAD text of the scene file when the pull started
    std::future<Result<project::VcsPushResult>> vcs_push_job_;
    struct VcsRefreshResult {
        fs::Path root;
        Result<project::VcsStatus> status{project::VcsStatus{}};
        bool merging{false};
        std::string refs;
        std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()}; // when git was asked
    };
    std::future<VcsRefreshResult> vcs_refresh_job_;
    std::chrono::steady_clock::time_point vcs_status_read_{}; // start of the newest applied status
    std::string vcs_refs_; // HEAD and every ref at the last refresh
    Status vcs_apply_refresh(VcsRefreshResult r, bool everything);
    void vcs_refresh_caches(bool everything);
    std::vector<project::VcsBranch> vcs_branches_;
    bool vcs_branches_loaded_{false};
    std::vector<project::VcsStash> vcs_stashes_;
    std::vector<std::string> vcs_remote_branches_;
    std::optional<std::size_t> vcs_stash_open_; // ADR-1185: the stash whose changes are shown
    std::string vcs_stash_file_;
    std::map<std::size_t, std::vector<std::string>> vcs_stash_new_files_;
    bool vcs_stashes_loaded_{false};
    std::map<std::string, std::vector<project::VcsCommitFile>> vcs_commit_files_;
    std::map<std::string, project::LineDiff> vcs_commit_diffs_;
    std::string vcs_commit_open_, vcs_commit_file_, vcs_compare_base_;
    std::string vcs_rename_buf_, vcs_stash_message_;
    bool vcs_stash_untracked_{true};
    void vcs_reopen_scene(std::string_view where);
    std::map<std::string, std::vector<project::VcsCommit>> vcs_history_; // per path ("" = project), cleared on refresh
    std::map<std::string, project::LineDiff> vcs_line_diffs_;
    std::map<std::string, std::vector<project::BlameLine>> vcs_blames_; // ADR-1151, cleared on refresh
    std::set<std::string> vcs_conflicts_shown_;                         // files whose blocks are expanded
    std::map<std::string, std::vector<project::ConflictBlock>> vcs_conflict_cache_; // read once per refresh or pick
    std::string vcs_new_branch_, vcs_history_path_;
    bool vcs_merging_{false};                     // a merge waits for its conflicts (ADR-1100)
    std::vector<std::string> vcs_merge_conflicts_;
    bool vcs_history_file_only_{false};
    std::string gameplay_new_tag_, gameplay_error_;
    std::vector<EntityState> gameplay_drag_before_;
    void draw_gameplay_start_state(scene::Entity sel);
    void start_play(std::uint64_t seed, bool networked = false);
    [[nodiscard]] Status start_hosting();
    void draw_network();
    void draw_profiler();
    void draw_remote_inspector();
    void draw_command_palette();
    void update_autosave(float dt);
    void check_recovery();
    void remove_autosave(std::string_view scene_path);
    void draw_recovery_modal();
    void update_profiler();
    void draw_network_section(scene::Entity e);
    NetPlaySettings net_settings_;
    std::unique_ptr<net::NetServer> play_server_; // listen server of a hosted play session
    bool play_interpolation_{false};
    std::vector<std::unique_ptr<EditorClient>> play_clients_; // in-editor players (editor_clients.cpp)
    std::size_t view_peer_{0};
    gameplay::InputSource* game_input_override_{nullptr};
    gameplay::ManualInput host_idle_input_; // the host's input while a client is viewed
    void start_editor_clients();
    void tick_editor_clients(float dt);
    void stop_editor_clients();
    void route_input();
    std::string server_key_;
    bool show_network_{false};
    bool show_profiler_{false};
    struct Recovery {
        std::string scene; // "" = untitled
        fs::Path file;
        std::int64_t age_s{0};
    };
    std::optional<Recovery> recovery_;
    std::optional<Recovery> prefab_recovery_; // `scene` holds the prefab's asset path (ADR-1428)
    float prefab_autosave_timer_{0.0f};
    std::uint64_t prefab_autosaved_revision_{0};
    std::string prefab_autosave_written_; // the prefab path this session autosaved, "" = none
    void update_prefab_autosave(float dt);
    void remove_prefab_autosave(std::string_view prefab_path);
    void check_prefab_recovery();
    void draw_prefab_recovery_modal();
    float autosave_seconds_{30.0f};
    float autosave_timer_{0.0f};
    std::uint64_t autosaved_revision_{0};
    bool autosave_written_{false}; // this session wrote the autosave of the open scene
    std::string autosave_scene_;   // the scene path that autosave was written for
    bool box_selecting_{false};
    bool palette_open_{false};
    bool palette_focus_{false};
    std::string palette_query_;
    int palette_index_{0};
    bool profiler_focus_{false};
    std::unique_ptr<profiler::FrameProfiler> frame_profiler_;
    std::filesystem::path last_profile_trace_;
    std::unique_ptr<net::ProfileClient> remote_profiler_;
    std::string remote_profiler_address_{"127.0.0.1"};
    bool profiler_remote_{false};  // Target: Remote selected
    Uuid remote_inspect_selected_{};
    bool remote_inspect_auto_{false};
    double remote_inspect_last_{0.0};
    void draw_memory_snapshots();
    std::vector<memory::MemorySnapshot> memory_snapshots_;
    int memory_view_{-1}, memory_baseline_{-1}; // profiler UI: shown snapshot and compare target
    std::uint64_t memory_snapshot_serial_{0};
    std::string net_filter_;
    std::string net_error_;
    float net_sample_{0};
    std::vector<float> net_send_history_, net_receive_history_; // kbps, 4 samples per second
    void tick_play(float dt);
    std::unique_ptr<gameplay::Capture> recording_;        // while recording
    std::unique_ptr<gameplay::Capture> replay_capture_;   // while replaying
    std::unique_ptr<gameplay::CaptureReplay> replay_;
    gameplay::ReplayInput captured_input_;
    std::string replay_result_;
    bool replay_diverged_{false};
    std::filesystem::path last_capture_;
    std::vector<Uuid> selection_;
    std::vector<Uuid> selection_seen_;                                  // ADR-1253
    std::vector<Uuid> dup_sources_, dup_copies_;                        // ADR-1255
    std::vector<std::vector<Uuid>> selection_back_, selection_forward_; // ADR-1253
    EditorCamera camera_;
    [[nodiscard]] std::string camera_bookmark_scene_key() const;
    void camera_bookmark_shortcuts();
    void selection_set_shortcuts();
    void sync_scene_visibility();
    void save_scene_visibility();
    [[nodiscard]] bool is_editor_unpickable(scene::Entity e);
    struct HiddenDrawables {
        std::vector<bool*> flags;
        HiddenDrawables() = default;
        HiddenDrawables(const HiddenDrawables&) = delete;
        HiddenDrawables& operator=(const HiddenDrawables&) = delete;
        ~HiddenDrawables();
    };
    void hide_editor_hidden(HiddenDrawables& out);
    std::unordered_set<Uuid, UuidHash> editor_hidden_, editor_locked_;
    std::unordered_set<Uuid, UuidHash> isolation_hid_, isolation_showed_; // ADR-1490
    std::array<std::string, 9> selection_set_name_edit_; // Edit > Selection Sets > Name Sets (ADR-1494)
    std::string visibility_project_; // root folder of the project the sets belong to
    std::string visibility_key_;
    render::Camera2D last_cam2d_;
    std::unique_ptr<project::RecentProjects> recent_;
    std::shared_ptr<log::RingSink> log_sink_;
    mutable ConsoleCounts console_counts_;
    mutable std::uint64_t console_counted_{~std::uint64_t{0}}; // RingSink::total_written() the counts match
    int focus_console_{0};
    std::string console_search_;
    bool console_show_[3]{true, true, true}; // messages, warnings, errors
    bool console_collapse_{true}, console_follow_{true};
    std::size_t console_last_rows_{0};
    long long console_selected_{-1}; // RingSink total index of the selected row's first record
    struct ConsoleRow {
        std::size_t record;  // index into the snapshot
        std::size_t repeats; // 1 when the line did not repeat
    };
    [[nodiscard]] std::vector<ConsoleRow> console_filtered(const std::vector<log::Record>& records) const;

    // viewport
    rhi::TextureHandle viewport_tex_;
    std::uint32_t viewport_w_{0}, viewport_h_{0}, forced_w_{0}, forced_h_{0};
    bool viewport_focused_{false};
    std::string entity_clipboard_; // ADR-1247
    bool hierarchy_focused_{false}; // Ctrl+A / Ctrl+I select entities only from here or the viewport
    bool game_text_input_{false}; // platform text input started for a game text field in play mode
    std::optional<gameui::TextInputArea> game_ime_area_; // last IME area given to the window for it
    math::Vec2 drag_origin_;
    bool lmb_dragged_{false};

    // inspector edit tracking
    std::vector<EntityState> pending_before_;
    Uuid pending_entity_;
    bool pending_dirty_{false};
    struct EulerCache {
        Uuid entity;
        math::Quat rotation;
        math::Vec3 degrees;
    } euler_cache_;

    // launcher state
    std::string new_name_{"My Game"};
    std::string new_location_;
    std::string new_template_{"empty"};
    std::string new_character_{project::kDefaultCharacter}; // starter character for templates with one
    std::string open_path_;
    std::string launcher_error_;
    LauncherPage launcher_page_{LauncherPage::New};
    bool launcher_page_set_{false};
    float intro_time_{-1.0f}; // seconds into the logo reveal; negative when it is not playing
    mutable std::optional<std::vector<SampleInfo>> samples_;
    struct TemplatePreview {
        rhi::TextureHandle texture;
        std::uint32_t width{0}, height{0};
        bool failed{false};
    };
    std::map<std::string, TemplatePreview, std::less<>> template_previews_; // by template id
    const TemplatePreview* template_preview(const std::string& id);
    void release_template_previews();
    void draw_launcher_template_details(const project::TemplateInfo& t);
    void draw_launcher_new();
    void draw_launcher_recent();
    void draw_launcher_samples();
    void draw_launcher_learn();

    // modals
    enum class Pending : std::uint8_t { None, Quit, CloseProject, OpenRecent, OpenScene };
    Pending pending_action_{Pending::None};
    fs::Path pending_path_;
    std::string pending_scene_; // Pending::OpenScene
    bool quit_confirmed_{false};
    bool show_save_as_{false};
    std::string save_as_path_;
    bool layout_built_{false};
    bool layout_rebuild_{false}; // force re-docking (Reset Layout, presets)
    Layout layout_{Layout::Default};
    bool core_open_[6]{true, true, true, true, true, true}; // Viewport, Hierarchy, Inspector, Assets, Console, Problems
    // guide.cpp: preferences, interface size, Getting Started, Help, Undo History.
    void load_preferences();
    void save_preferences() const;
    void apply_ui_scale();
    void draw_getting_started();
    void draw_help();
    void draw_history();
    void draw_project_settings();
    void draw_preferences();
    bool show_preferences_{false};
    ShortcutMap shortcuts_;
    std::optional<std::pair<ShortcutAction, std::size_t>> shortcut_capture_;
    int shortcut_recorded_frame_{-1}; // the key that was just recorded does not also run its command
    [[nodiscard]] bool shortcuts_blocked() const;
    std::string shortcut_filter_;
    std::string keymap_path_;
    // A just-recorded chord that another command also uses (ADR-1180): Move Here or Keep Both.
    struct ShortcutClash {
        ShortcutAction action;
        std::size_t slot;
        KeyChord chord;
    };
    std::optional<ShortcutClash> shortcut_clash_;
    std::string keymap_message_;
    bool keymap_message_error_{false};
    void draw_shortcut_preferences();
    void poll_shortcut_capture();
    cvar::Registry cvars_;
    // ADR-1564: the game's console variables during Play. Scripts declare and set them through
    // `cvar.*` as they would in the player; the Studio console reaches them by name. A separate
    // registry keeps Studio commands (stop, play, save) out of scripts' reach and drops what the
    // game declared when Play stops.
    std::unique_ptr<cvar::Registry> play_cvars_;
    void make_play_cvars();
    std::string console_line_;
    std::vector<std::string> console_history_;
    int console_history_pos_{-1};
    void register_console_vars();
    void sync_console_vars();
    void draw_console_command_line();
    std::size_t game_view_size_{0};
    std::vector<CustomDevice> custom_devices_;     // ADR-1215
    std::vector<DeviceProfile> custom_profiles_;   // their profiles; names point into custom_devices_
    CustomDevice new_device_;                      // the Add Device form
    void rebuild_custom_profiles();
    void draw_add_device_popup();
    bool game_view_landscape_{false};
    bool device_frame_visible_{true};
    void draw_game_view_size_picker(float x, float y);
    void draw_device_frame(math::Vec2 image_min, math::Vec2 image_size);
    [[nodiscard]] float game_view_picker_width() const;
    bool autosave_preference_set_{false}; // the user picked an interval in Preferences
    void draw_help_menu_items();
    void observe_guide(); // ticks Getting Started steps off from undo entries, play and export
    std::uint64_t guide_seen_revision_{0};
    float ui_scale_{1.0f}, applied_ui_scale_{0.0f};
    Theme theme_{Theme::Dark}, applied_theme_{Theme::Dark};
    float code_font_scale_{1.0f};
    RedrawMode redraw_mode_{RedrawMode::WhenNeeded};
    std::string code_editor_command_, code_editor_edit_;
    bool show_code_editor_pref_{false};
    std::vector<std::string> layer_name_edit_; // Project Settings > Physics text fields
    bool layer_matrix_all_{false};
    CodeEditorLauncher code_editor_launcher_;
    float base_dpi_{0.0f}, applied_dpi_{0.0f}; // display scale base_style_ was made for, and the one applied
    ImGuiStyle base_style_{};
    std::uint32_t guide_done_{0};
    bool guide_dismissed_{false}, guide_auto_opened_{false};
    bool show_getting_started_{false}, show_help_{false}, show_project_settings_{false}, show_history_{false};
    bool show_asset_store_{false};
    std::unique_ptr<AssetStore> asset_store_;
    // Asset references / rename / delete (asset_refs.cpp).
    void draw_asset_dialogs();
    void draw_asset_context_items(const assets::AssetRecord& r);
    bool show_asset_refs_{false};
    bool show_trash_{false};
    bool show_scene_versions_{false};
    std::string versions_file_; // the file Previous Versions shows (empty: the open scene)
    std::string versions_compare_file_; // Compare in Previous Versions (ADR-1176): file and version shown
    std::uint32_t versions_compare_{0};
    std::optional<Result<text_diff::Diff>> versions_diff_; // cached for the pair above
    void draw_scene_versions();
    bool confirm_empty_trash_{false};
    Uuid asset_focus_;
    std::vector<Uuid> asset_selection_; // ADR-0589; ignored unless it contains asset_focus_
    Uuid asset_scroll_to_;              // ADR-1262: scrolled into view on the next Assets frame
    Uuid asset_anchor_;                 // start of Shift+click ranges
    std::vector<Uuid> asset_range_;     // what the last Shift+click added (replaced by the next one)
    void draw_delete_assets_dialog();
    void draw_delete_folder_dialog();
    bool draw_test_problems(); // failing tests in the Problems panel (ADR-1057)
    std::vector<Uuid> labels_targets_; // the Labels dialog's assets (ADR-0591)
    std::string label_rename_from_;    // the label being renamed in the labels menu (ADR-1207)
    std::array<char, 65> label_rename_buf_{};
    std::string labels_input_, labels_error_;
    void draw_asset_labels_dialog();
    void draw_asset_labels_button();
    std::vector<Uuid> asset_visible_;   // rows the Assets panel showed last frame, in order
    std::vector<Uuid> delete_many_;     // Delete N Assets confirmation
    std::string delete_folder_;                             // Delete Folder confirmation (ADR-1051)
    std::size_t delete_folder_assets_{0};
    std::vector<assets::AssetReference> delete_folder_users_; // files outside the folder that use it
    void click_asset(const assets::AssetRecord& r, bool right);
    void draw_asset_selection_items(const assets::AssetRecord& r);
    void draw_trash();
    void handle_asset_shortcuts();
    bool refs_stale_{true};
    Uuid refs_asset_, refs_cache_asset_, rename_target_, delete_target_;
    std::vector<assets::AssetReference> refs_users_, refs_deps_, rename_users_;
    std::string rename_text_, rename_error_;
    std::string folder_rename_from_, folder_rename_text_, folder_rename_error_;
    std::optional<std::string> new_folder_parent_;
    std::string new_folder_text_, new_folder_error_;
    // Folders on disk under assets/ (including empty ones), rescanned every few seconds.
    mutable std::vector<std::string> disk_folders_;
    mutable double disk_folders_time_{-1.0};
    void draw_asset_store();
    void draw_import_queue();
    void draw_behavior_tree_editor();
    void draw_bt_palette();
    void draw_bt_canvas(const std::optional<ai::TreeDebug>& live);
    void draw_bt_details(const std::optional<ai::TreeDebug>& live);
    void draw_bt_node_menu(int index);
    void bt_apply(Result<int> r);
    bool show_bt_editor_{false};
    bool show_import_queue_{false};
    std::optional<BehaviorTreeDocument> bt_doc_;
    int bt_selected_{0};
    bool bt_frame_{true};
    float bt_zoom_{1.0f};
    float bt_pan_x_{0.0f};
    float bt_pan_y_{0.0f};
    std::string bt_message_;
    std::string bt_edit_gesture_;
    std::string bt_new_key_;
    int bt_drag_node_{-1}; // node pressed on the canvas (dragging it reparents on release)
    std::vector<math::Vec4> bt_node_screen_; // x, y, width, height per node, last frame
    // UI Editor (ui_editor.cpp).
    bool show_ui_editor_{false};
    bool ui_visible_{false}; // drawn (not collapsed) last frame: render the preview
    Uuid ui_canvas_;
    std::uint32_t ui_preview_w_{0}, ui_preview_h_{0};
    rhi::TextureHandle ui_tex_;
    std::uint32_t ui_tex_w_{0}, ui_tex_h_{0};
    std::unique_ptr<runtime::GameUiRenderer> ui_renderer_;
    struct UiEditRect {
        Uuid uuid;
        gameui::Rect rect; // preview pixels
        float scale{1};
        std::uint32_t order{0};
        bool visible{false};
    };
    std::vector<UiEditRect> ui_rects_;                         // canvas first, then elements, last render
    std::vector<std::pair<Uuid, math::Vec4>> ui_screen_;       // last drawn canvas
    math::Vec2 ui_rendered_size_{0, 0};
    float ui_zoom_{0};        // 0 = fit
    float ui_zoom_shown_{1};
    float ui_pan_x_{0}, ui_pan_y_{0};
    bool ui_snap_{true};
    float ui_grid_{10};
    int ui_drag_mode_{-1};    // -1 none, 0 move, 1..8 handles (N, NE, E, SE, S, SW, W, NW)
    struct UiDragItem {
        Uuid uuid;
        gameui::Rect start{}; // local rect, canvas units
        gameui::Rect abs{};   // canvas-space rect at the start (group resize)
    };
    bool ui_drag_resize_group_{false}; // handles of several selected elements' combined bounds
    gameui::Rect ui_drag_bounds_{};    // those bounds when the drag began, canvas units
    std::vector<UiDragItem> ui_drag_group_; // move mode: every selected movable element
    bool ui_marquee_{false};
    bool ui_marquee_additive_{false};
    math::Vec2 ui_marquee_from_{0, 0};
    bool ui_drag_live_{false};
    Uuid ui_drag_target_;
    gameui::Rect ui_drag_start_{};
    math::Vec2 ui_drag_parent_{0, 0};
    math::Vec2 ui_drag_start_size_{0, 0};
    float ui_drag_scale_{1};
    std::vector<EntityState> ui_drag_before_;
    Status render_ui_editor(rhi::CommandBuffer& cmd);
    Status ensure_ui_texture(std::uint32_t w, std::uint32_t h);
    void draw_ui_editor();
    ai::Blackboard* live_bb_{nullptr};
    bool show_script_debugger_{false};
    std::string help_topic_, help_query_;
    int help_focus_{0};
    int focus_panel_{-1};
    // Problems panel
    std::future<Result<player::ValidationReport>> check_future_;
    bool check_again_{false};
    std::optional<player::ValidationReport> problems_;
    std::string problems_error_;
    double problems_checked_at_{0}; // steady-clock seconds of the last result
    bool problems_show_errors_{true}, problems_show_warnings_{true};
    std::string problems_filter_;
    void poll_project_check();
    // Bake Lighting
    std::future<Result<runtime::SceneLightmapBake>> bake_future_;
    std::unique_ptr<CharacterSaveJob> character_save_; // ADR-2664
    // Cancelled checks and bakes (ADR-1217) finish on their thread; their results are dropped.
    std::vector<std::future<Result<player::ValidationReport>>> abandoned_checks_;
    std::vector<std::future<Result<runtime::SceneLightmapBake>>> abandoned_bakes_;
    void reap_abandoned_tasks();
    std::optional<runtime::SceneLightmapBake> last_bake_;
    std::string bake_target_, bake_error_, bake_scene_;
    fs::Path bake_target_path_;
    std::chrono::steady_clock::time_point bake_started_at_{};
    void poll_lighting_bake();
    // Export Game
    std::future<Result<player::ExportReport>> export_future_;
    std::shared_ptr<player::ExportProgress> export_progress_; // ADR-1629, shared with the export thread
    std::optional<player::ExportReport> export_report_;
    std::string export_error_, export_output_, export_name_;
    bool export_run_request_{false}, export_close_request_{false};
    double export_started_at_{0};
    bool show_export_{false};
    std::string export_target_{"desktop"}; // ADR-0902 web
    ExportSettings export_settings_;
    std::vector<player::ExportPreset> export_presets_;
    std::string export_preset_;        // the preset the dialog was filled from, "" = none
    std::string export_preset_name_;   // the Save Preset name field
    std::future<Result<player::BundleResult>> bundle_future_;
    std::optional<player::BundleResult> bundle_result_;
    std::string bundle_error_, bundle_output_;
    bool bundle_keep_paths_{false}, show_bundle_{false}, crash_notice_{false}, show_about_{false};
    void poll_bundle();
    void draw_diagnostics_dialog();
    void draw_crash_notice();
    bool safe_mode_{false}, safe_request_{false}, safe_mode_card_hidden_{false};
    std::string safe_mode_reason_;
    std::uint32_t startup_frames_left_{0};
    fs::Path startup_marker_;
    void begin_startup(const fs::Path& root);
    void finish_startup();
    void update_startup();
    void draw_safe_mode_card();
    void draw_about_dialog();
    void poll_export();
    void draw_export_dialog();
    void draw_problems();
    int focus_attempts_{0};
    bool show_demo_{false};
    bool show_input_actions_{false};
    std::string capture_action_;
    bool capture_negative_{false};
    std::string input_error_;
    std::unordered_map<std::string, std::string> binding_text_; // typed bindings per action side
    void draw_input_actions();
    void draw_prefab_section(scene::Entity e);
    void draw_ragdoll_section(scene::Entity e);
    void draw_foot_section(scene::Entity e);
    void draw_skeleton_section(scene::Entity e);
    struct SkeletonCardState {
        Uuid model;
        std::uint64_t stamp{0};
        assets::SkeletonInfo info;
        std::string error;
        int selected{-1};
        char new_bone[64]{};
        float offset[3]{0, 0.05f, 0};
        bool deform{true};
        float weight_share{0.0f};
        float roll{150.0f}, bend{110.0f};
        std::optional<DeformationCheck> check;
        float pose_euler[3]{0, 0, 0};
        int corrective_axis{1}; // X, Y (along the bone: twist), Z
        float corrective_degrees{150.0f}, corrective_start{0.0f};
        int corrective_steps{3};
        std::optional<assets::CorrectiveReport> corrective;
    };
    SkeletonCardState skeleton_card_;
    // Geometry of the model the viewport overlays read (shared; reloaded when the model changes).
    struct OverlayGeometry {
        Uuid model;
        std::uint64_t generation{0};
        std::shared_ptr<const assets::CookedModel> geometry;
    } overlay_geometry_;
    std::uint64_t skeleton_generation_{1}; // bumped by migrations
    [[nodiscard]] const assets::CookedModel* overlay_model(const Uuid& model);
    // Name -> entity map of the skeleton under the skinned mesh in `root`'s subtree.
    struct SkeletonBinding {
        Uuid model;
        scene::Entity skeleton_root;
        std::vector<scene::Entity> node_entity; // per model node (null when absent)
    };
    [[nodiscard]] std::optional<SkeletonBinding> bind_skeleton(scene::Entity root);
    void draw_vehicle_section(scene::Entity e);
    int help_place_{0};
    bool help_was_open_{false};
    // Marks components of `e` that differ from `before` as prefab overrides (instance parts only).
    void mark_prefab_overrides(scene::Entity e, const std::vector<EntityState>& before);
    std::unordered_map<std::string, std::uint64_t> written_prefabs_; // path -> hash of our last write
    // Writes a prefab asset's file (keeps written_prefabs_ and thumbnails in step).
    Status write_prefab_asset(const Uuid& asset, const scene::Prefab& prefab);
    // Inspector: the prefab levels of the selected entity, refreshed at most twice a second.
    struct PrefabLevelsCache {
        Uuid entity;
        double time{-1.0};
        std::vector<scene::PrefabLevel> levels;
        std::string error;
        std::vector<scene::RemovedPart> removed; // deleted parts of the instance (ADR-0478)
    } prefab_levels_cache_;
    // Inspector: a field-level "Revert to prefab" chosen this frame, {component, field} (ADR-0297).
    std::optional<std::pair<std::string, std::string>> pending_field_revert_;
    void draw_material_editor();
    void draw_tile_palette();
    void draw_tile_overlay(render::SpriteBatch& b, float px);
    // `view`: -1 for the main viewport or an extra viewport's index (ADR-1521).
    void tile_viewport_input(math::Vec2 origin, math::Vec2 size, bool hovered, int view = -1);
    [[nodiscard]] scene::Entity tile_target();
    void apply_tile_brush(std::int32_t x, std::int32_t y);
    struct TileStroke {
        bool active{false};
        Uuid map;
        std::int32_t x0{0}, y0{0}, x{0}, y{0};
        std::vector<EntityState> before;
        std::uint64_t revision{0};
    };
    void draw_terrain_tools();
    void draw_foliage_palette(scene::Entity terrain);
    void draw_ai_debugger();
    void terrain_viewport_input(math::Vec2 origin, math::Vec2 size, bool hovered, int view = -1);
    // The view whose pointer shows the brush and the one painting the current stroke (ADR-1521).
    int brush_hover_view_{-1};
    int brush_stroke_view_{-1};
    void draw_terrain_overlay(render::SceneRenderer& r);
    // ADR-2313: the hair brush in the viewport.
    bool hair_brush_tool_{false};
    HairBrushSettings hair_brush_;
    std::vector<math::Vec3> hair_stroke_; // world points of the drag in progress
    int hair_stroke_view_{-1};
    bool hair_stroke_invert_{false};
    std::optional<math::Vec3> hair_hover_;
    math::Vec3 hair_hover_eye_{}; // the camera the hover ring faces
    struct HairBrushFile {
        std::string asset;
        std::filesystem::file_time_type stamp{};
        std::vector<math::Vec3> points; // every guide point, groom space
    } hair_brush_file_;
    void hair_viewport_input(math::Vec2 origin, math::Vec2 size, bool hovered, int view = -1);
    void draw_hair_brush_overlay(render::SceneRenderer& r);
    [[nodiscard]] scene::Entity terrain_target();
    // Shared data of a terrain entity, promoted so asset reloads cannot drop unsaved edits.
    [[nodiscard]] std::shared_ptr<terrain::Heightfield> editable_terrain(scene::Entity terrain, Uuid* id = nullptr);
    void push_terrain_edit(std::string label, const Uuid& data, terrain::HeightfieldRegion before,
                           terrain::HeightfieldRegion after);
    Status save_terrains();
    struct TerrainStroke {
        bool active{false};
        Uuid data;
        terrain::Brush brush;
        math::Mat4 to_local;
        math::Vec3 last{0, 0, 0}; // local
        terrain::SampleRect changed;
        terrain::Heightfield original; // heights and splat at the start of the stroke
        bool stamped{false};           // Stamp places its shape once per click (ADR-0971)
    };
    terrain::Brush terrain_brush_;
    // Stamp brush source (ADR-0971): a built-in preset, or an image when stamp_image_ is set.
    int terrain_stamp_preset_{0};
    std::uint32_t terrain_stamp_seed_{1};
    std::string terrain_stamp_image_;
    void ensure_terrain_stamp();
    TerrainStroke terrain_stroke_;
    bool terrain_tool_{false};
    bool show_terrain_tools_{true};
    std::optional<terrain::TerrainHit> terrain_hover_;
    terrain::GenerateSettings terrain_generate_;
    terrain::HeightmapImport terrain_heightmap_import_;
    TerrainHeightmapSource terrain_heightmap_source_;
    int terrain_heightmap_float_range_{0}; // 0 = the file's own range, 1 = metres, 2 = custom
    int terrain_heightmap_export_format_{0}; // index into the export format list
    std::unordered_set<Uuid, UuidHash> dirty_terrains_;
    TileBrush tile_brush_;
    TileStroke tile_stroke_;
    bool tile_tool_{false};
    // Opens by itself when a tilemap becomes selected (and from Window > Tile Palette).
    bool show_tile_palette_{false};
    bool tile_palette_had_target_{false};
    std::optional<std::array<std::int32_t, 2>> tile_hover_;
    Uuid tileset_texture_; // "Create Tileset" popup target
    int tileset_columns_{8}, tileset_rows_{8}, tileset_collision_{1};
    bool tiled_popup_{false};      // Assets > Import Tiled Map... (ADR-2694)
    float tiled_ppu_{0};
    std::vector<std::string> tiled_map_list_;
    bool show_material_editor_{false};
    bool material_dirty_{false};
    Uuid material_editing_;
    assets::MaterialAsset material_edit_;
    assets::MaterialAsset material_saved_; // last state written (or loaded) for material_editing_
    struct MaterialStep {
        assets::MaterialAsset state; // the material before (undo) or after (redo) the step
        std::string label;
    };
    std::vector<MaterialStep> material_undo_, material_redo_;
    // ADR-1634: the history of materials opened earlier in this session, kept when another one
    // opens and given back when it is reopened, as long as the file still holds the state it was
    // left in. `stamp` orders them so the oldest is dropped past kMaterialParkLimit.
    struct ParkedMaterialHistory {
        assets::MaterialAsset saved;
        std::vector<MaterialStep> undo, redo;
        std::uint64_t stamp{0};
    };
    std::unordered_map<Uuid, ParkedMaterialHistory, UuidHash> material_parked_;
    std::uint64_t material_park_stamp_{0};
    void park_material_history();
    void forget_parked_material(const std::string& path);
    bool material_focused_{false};
    bool character_creator_focused_{false}; // the Character Creator keeps its own undo (ADR-2662)
    // Saves material_edit_ when it differs from material_saved_ and records one undo step.
    Status commit_material_edit();
    void clear_material_history() noexcept;
    std::unordered_map<std::string, std::uint64_t> written_materials_; // path -> hash of our last write
    // sequencer panel (sequencer_panel.cpp)
    void draw_sequencer();
    void refresh_sequence_preview();
    void update_sequence_preview(float dt);
    void sequence_changed_on_disk(const std::string& path);
    bool show_sequencer_{false};
    std::string seq_path_;
    std::unique_ptr<process::ChildProcess> video_process_;
    // Test Runner (test_runner_panel.cpp)
    void draw_test_runner();
    // Script Editor (script_editor_panel.cpp, ADR-0978). The state holds ImGuiColorTextEdit
    // instances, so it stays out of this header.
    void draw_script_editor();
    struct ScriptEditorState;
    ScriptEditorState& script_editor_state() const;
    mutable std::shared_ptr<ScriptEditorState> script_editor_;
    bool studio_script_editor_{true};
    bool script_editor_focused_{false};
    std::unique_ptr<process::ChildProcess> test_process_;
    std::vector<project::TestCaseResult> test_results_;
    std::vector<project::TestCaseResult> test_problems_; // failing cases shown in Problems (ADR-1057)
    std::vector<std::string> test_output_;
    std::string test_status_, test_filter_;
    bool test_failed_{false}, test_stop_on_failure_{false};
    std::size_t test_selected_{static_cast<std::size_t>(-1)};
    std::string video_status_, video_output_;
    std::vector<std::string> video_log_;
    bool video_failed_{false}, show_video_export_{false};
    VideoExportOptions video_options_;
    void draw_video_export_popup();
    std::optional<sequencer::Sequence> seq_doc_;
    std::vector<sequencer::Sequence> seq_undo_, seq_redo_;
    bool seq_dirty_{false};
    float seq_time_{0};
    bool seq_playing_{false};
    float seq_zoom_{80.0f}; // pixels per second
    Uuid seq_player_;
    SeqKey seq_selected_;
    std::vector<SeqKey> seq_multi_; // with seq_selected_; ignored when it does not contain it
    std::vector<std::pair<int, sequencer::Track>> seq_clipboard_; // source track, copied keys (relative times)
    std::string seq_clipboard_text_;                              // what copy last put on the system clipboard
    float seq_scale_factor_{1.0f};
    int seq_track_selected_{-1};
    struct SeqBox {
        float t0{0}, t1{0};
        int track0{0}, track1{0};
        bool add{false};
    };
    std::optional<SeqBox> seq_box_;
    bool seq_click_collapse_{false}; // a click on a selected key: collapse to it unless it drags
    struct SeqDrag {
        SeqKey key;
        float time{0};
        bool moved{false};
    };
    std::optional<SeqDrag> seq_drag_;
    // curve editor view
    bool seq_curves_{false};
    float seq_curve_lo_{-1.0f}, seq_curve_hi_{1.0f}; // visible value range
    float seq_curve_t0_{0.0f};                        // time at the left edge
    std::uint32_t seq_curve_hidden_{0x70u};           // bit per curve (channel * 4 + component); rotation hidden
    math::Vec4 seq_curve_canvas_{0, 0, 0, 0};          // last canvas: x, y, width, height
    bool seq_curve_frame_{true};                      // frame the selected track on the next draw
    int seq_curve_component_{0};                      // component of seq_selected_ being edited
    struct SeqCurveDrag {
        SeqKey key;
        int component{0};
        int handle{0}; // 0 key, 1 in-tangent, 2 out-tangent
        float time{0}, value{0}, slope{0};
        bool moved{false};
    };
    std::optional<SeqCurveDrag> seq_curve_drag_;
    void draw_sequence_curves(float height);
    sequencer::Track seq_scratch_; // key inspector edits (committed when an edit finishes)
    SeqKey seq_scratch_for_;
    char seq_target_buf_[128]{};
    std::unique_ptr<sequencer::SequencerSystem> edit_sequencer_;
    struct SeqBackup {
        struct Item {
            Uuid uuid;
            scene::Transform transform;
            std::optional<bool> camera_primary;
            std::optional<animation::AnimatorComponent> animator;
        };
        std::vector<Item> items;
        struct Property { // values property tracks change, captured when first previewed
            Uuid uuid;
            std::string component, property;
            math::Vec4 value;
        };
        std::vector<Property> properties;
    };
    std::optional<SeqBackup> seq_backup_;
    // animation window (animation_panel.cpp)
    void draw_animation_panel();
    void update_animation_preview(float dt);
    struct AnimBackup {
        Uuid target;
        animation::AnimatorComponent animator;
        std::vector<std::pair<Uuid, scene::Transform>> transforms; // target and its descendants
    };
    std::optional<AnimBackup> anim_backup_;
    std::unique_ptr<animation::AnimationSystem> edit_animation_; // edit-mode preview of one Animator
    bool anim_preview_paused_{false};
    Uuid clip_scrub_for_; // the Animator being scrubbed (ADR-0607)
    bool show_animation_{false};
    void draw_controller_editor(scene::Entity e, const std::string& path);
    void draw_animation_inspect(scene::Entity e);
    // Bodies of the Animation window's Retargeting and Clip Keys tabs (sections without a controller).
    void draw_retarget_section(scene::Entity e); // retarget_panel.cpp (ADR-1067)
    void draw_clip_keys_section(scene::Entity e); // clip_keys_panel.cpp (ADR-1070)
    void controller_live_edit(const std::function<void(animation::Controller&)>& fn); // drag = one undo step
    void draw_controller_events(const animation::Controller& whole, const animation::ControllerState& st);
    void draw_controller_layer(scene::Entity e, const animation::Controller& whole, std::int32_t layer);
    void draw_controller_graph(const animation::Controller& c, std::int32_t layer, bool fill);
    struct ControllerDoc {
        std::string path;
        animation::Controller c;
        std::vector<animation::Controller> undo, redo;
        bool dirty{false};
        std::vector<std::string> clips; // clips the Animator's model offers (for the pickers)
    };
    std::optional<ControllerDoc> ctrl_doc_;
    std::int32_t ctrl_state_{0};   // selected state in the Edit tab
    std::int32_t ctrl_layer_{-1};  // machine shown: -1 base, else a layer index
    std::string ctrl_mask_filter_;
    std::string ctrl_message_;     // last refused edit
    std::string ctrl_new_param_;
    int ctrl_new_param_type_{0};
    int anim_tab_request_{0}; // 1 Inspect, 2 Edit (selected next frame)
    std::string retarget_key_; // model, clip source and bone map retarget_cache_ was built for
    RetargetView retarget_cache_;
    std::string clip_keys_key_;
    ClipKeysView clip_keys_cache_;
    std::shared_ptr<const animation::AnimationSet> clip_keys_set_;
    Uuid clip_keys_model_{};                                  // the model clip_keys_edit_ belongs to
    std::optional<assets::ModelImportSettings> clip_keys_edit_; // pending, not yet re-imported
    std::string clip_keys_clip_, clip_keys_bone_, clip_keys_filter_;
    float clip_keys_time_{0.0f};
    assets::ClipLayerKey clip_keys_value_{};
    std::string retarget_filter_; // Retargeting section bone filter
    bool anim_edit_tab_drawn_{false};
    std::optional<animation::Controller> ctrl_drag_before_; // document before the held drag
    std::size_t ctrl_events_drawn_{0}; // clip markers listed in the Events section last frame (ADR-0579)
    // controller graph (ADR-0492)
    math::Vec2 ctrl_graph_pan_{0.0f, 0.0f};
    float ctrl_graph_zoom_{1.0f};
    std::string ctrl_live_state_, ctrl_live_previous_; // what the preview or game plays (base layer)
    float ctrl_live_time_{0.0f};
    bool ctrl_graph_fit_{true};          // frame all nodes on the next draw
    std::int32_t ctrl_graph_layer_{-2};  // machine the view was framed for
    std::int32_t ctrl_graph_drag_{-2};  // node being moved (-1 Any State), -2 none
    std::int32_t ctrl_link_from_{-2};   // node a new transition starts at, -2 when not linking
    std::int32_t ctrl_graph_menu_{-2};  // node the context menu is for, -3 the empty canvas
    math::Vec2 ctrl_graph_menu_at_{0.0f, 0.0f};
    std::vector<math::Vec4> ctrl_graph_screen_; // [0] Any State, [i + 1] state i: x, y, w, h
    std::vector<std::int32_t> ctrl_graph_sel_;  // picked states, sorted (ADR-0961)
    animation::StateClipboard ctrl_clipboard_; // copied states (ADR-0985)
    std::int32_t ctrl_graph_transition_{-1};    // picked transition, -1 none
    bool ctrl_graph_snap_{false};
    bool ctrl_graph_boxing_{false};             // a box selection is being dragged
    math::Vec2 ctrl_graph_box_from_{0.0f, 0.0f}; // its screen-space start
    std::unordered_map<std::string, std::uint64_t> written_sequences_; // path -> hash of our last write
    // visual script graph editor (graph_panel.cpp)
    void draw_graph_editor();
    void draw_graph_side_panel();
    void draw_graph_canvas();
    // Reloads the open graph when its file changed on disk and there are no unsaved edits.
    void sync_graph_from_disk();
    // Follows the play session's graph trace: highlights and the last runtime error.
    void update_graph_debug(float dt);
    // Pushes the graph's node breakpoints (as generated Luau lines, merged with any line
    // breakpoints of the file) to the play session.
    void sync_graph_breakpoints(const std::string& path, const graph::ScriptGraph& graph);
    void sync_all_graph_breakpoints();
    std::optional<std::uint32_t> graph_comment_drag_; // frame being moved by its header
    std::optional<std::uint32_t> graph_comment_resize_; // frame being resized by its corner
    std::uint32_t graph_comment_selected_{0};
    std::vector<std::uint32_t> graph_comment_drag_nodes_; // nodes inside the frame being moved
    bool graph_comment_moved_{false};
    std::unordered_map<std::uint32_t, float> graph_heat_;
    std::unordered_map<std::uint32_t, std::uint64_t> graph_hits_seen_;
    std::optional<script::GraphRuntimeError> graph_error_;
    bool graph_live_{false};
    bool graph_show_code_{false}; // material graphs: show the generated GLSL
    Result<Uuid> create_graph_file(std::string_view relative_path, graph::GraphDomain domain);
    // Pushes an undo snapshot; consecutive edits with the same non-empty key share one step.
    void graph_begin_edit(std::string_view coalesce_key = {});
    void graph_end_edit();
    bool show_graph_editor_{false};
    bool graph_dirty_{false};
    bool graph_focused_{false};
    bool curve_focused_{false};      // Curve Editor has focus (owns Ctrl+S/Z/Y, Delete; ADR-1267)
    bool data_table_focused_{false}; // Data Table Editor has focus (owns Ctrl+S/Z/Y, Delete)
    bool sequencer_focused_{false};  // Sequencer has focus: Ctrl+S/Z/Y go to the sequence
    bool bt_focused_{false};     // Behaviour Tree Editor has focus (owns Ctrl+S/Z/Y, Delete)
    bool assets_focused_{false}; // Assets panel has focus with an asset clicked (owns F2, Delete)
    Uuid graph_asset_;
    std::string graph_path_;
    Uuid procedural_preview_; // root entity of the last Generate (ADR-2501)
    std::uint64_t graph_disk_hash_{0};
    graph::ScriptGraph graph_;
    std::vector<graph::GraphDiagnostic> graph_diags_;
    std::vector<std::string> graph_undo_, graph_redo_;
    std::string graph_edit_key_;
    std::uint32_t graph_selected_{0};
    std::vector<std::uint32_t> graph_selection_; // includes graph_selected_ when it is set
    math::Vec2 graph_scroll_{40.0f, 40.0f};
    float graph_zoom_{1.0f};
    math::Vec2 graph_canvas_size_{800.0f, 500.0f};   // last drawn canvas, for framing
    math::Vec2 graph_canvas_origin_{};              // its screen top-left
    int graph_frame_pending_{0};                    // canvas draws left that frame the whole graph
    std::string graph_drop_variable_;               // variable dropped on the canvas, for the Get/Set menu
    std::uint32_t graph_menu_pin_node_{0};          // pin right-clicked for the pin menu
    std::string graph_menu_pin_;
    bool graph_menu_pin_output_{false};
    std::optional<math::Vec2> graph_box_start_;     // marquee selection anchor (graph space)
    bool graph_box_additive_{false};
    std::vector<std::uint32_t> graph_box_base_;     // selection before an additive marquee
    int graph_palette_index_{0};                    // keyboard-highlighted palette result
    graph::GraphLink graph_menu_link_;              // link the wire context menu acts on
    bool graph_show_minimap_{true};
    void graph_set_primary(std::uint32_t node);     // selects one node only (0 clears)
    void graph_prune_selection();
    void graph_prune_dangling_links(std::uint32_t node);
    struct GraphPinDrag {
        std::uint32_t node{0};
        std::string pin;
        bool output{false};
    };
    std::optional<GraphPinDrag> graph_link_drag_;
    std::optional<GraphPinDrag> graph_palette_link_; // link to complete with the node picked from the palette
    bool graph_node_drag_{false};
    bool graph_node_moved_{false};
    math::Vec2 graph_palette_pos_{};
    std::string graph_palette_search_;
    std::string graph_find_query_;                  // Ctrl+F find bar text
    int graph_find_index_{-1};                      // current hit, -1 before the first jump
    bool graph_find_focus_{false};                  // give the find field keyboard focus next draw
    std::string rename_buffer_;
    Uuid renaming_;

    // transform gizmo (gizmo_tool.cpp)
    struct GizmoTarget {
        Uuid id;
        scene::Transform local;  // local transform when the drag began
        math::Vec3 position;     // world TRS when the drag began
        math::Quat rotation;
        math::Vec3 scale;
    };
    GizmoSettings gizmo_;
    GridSettings grid_;
    std::optional<gizmo::Drag> gizmo_active_;
    std::vector<GizmoTarget> gizmo_targets_;
    void update_pilot();
    Uuid pilot_{};
    std::vector<EntityState> pilot_before_;
    EditorCamera pilot_saved_camera_;
    bool pilot_moved_{false};
    std::vector<EntityState> gizmo_before_;
    gizmo::Handle gizmo_hot_{gizmo::Handle::None};
    bool gizmo_consumed_click_{false}; // the current left click started a gizmo drag
    bool vertex_snap_held_{false};
    std::optional<math::Vec3> vertex_snap_point_;
    // Unique local-space vertex positions and edge midpoints (ADR-1542) per mesh ("prim:cube",
    // "<uuid>#<mesh>"), loaded on the first vertex snap against it; empty for meshes that could
    // not be read.
    std::unordered_map<std::string, SnapPoints> snap_vertices_;
    const SnapPoints& snap_vertices(scene::Entity e);
    bool surface_snap_held_{false};
    struct SnapTriangles {
        std::vector<math::Vec3> positions;
        std::vector<std::uint32_t> indices;
    };
    std::unordered_map<std::string, SnapTriangles> snap_triangles_;
    const SnapTriangles& snap_triangles(scene::Entity e);
    math::Vec3 surface_snap_pivot(const SurfaceSnapHit& hit, math::Vec3 pivot);
    gizmo::DrawList gizmo_draw_;
    void apply_gizmo_delta(const gizmo::Delta& d);
    void gizmo_viewport(math::Vec2 origin, math::Vec2 size, bool hovered, bool painting, int view = -1);
    // Which viewport's click started the current gizmo drag (-1 main, 0..2 extra, ADR-1514).
    static constexpr int kNoGizmoView = -2;
    int gizmo_click_view_{kNoGizmoView};
    gizmo::Handle extra_gizmo_hot_[kExtraViewports]{};
    struct SplineDrag {
        Uuid entity;
        int index{0};
        math::Vec3 original; // the point in entity space when the drag began
        math::Vec3 grab;     // world offset from the point to where the plane was grabbed
        spline_edit::Plane plane;
        bool vertical{false};
        bool inserted{false};
        std::vector<EntityState> before;
    };
    std::optional<SplineDrag> spline_drag_;
    struct JointDrag {
        Uuid entity;
        joint_gizmo::Part part{joint_gizmo::Part::None};
        physics::JointComponent original3;
        physics::Joint2DComponent original2;
        navigation::NavLinkComponent original_link; // ADR-1636: a NavLink's ends use the same drag
        joint_gizmo::Shape shape;
        joint_gizmo::DragPlane plane;
        math::Vec3 grab;
        bool vertical{false};
        std::vector<EntityState> before;
    };
    std::optional<JointDrag> joint_drag_;
    bool joint_gizmo_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view = -1);
    struct PluginHandleDrag {
        Uuid entity;
        std::string component, key;
        math::Vec3 original, grab;
        spline_edit::Plane plane;
        std::vector<EntityState> before;
    };
    std::optional<PluginHandleDrag> plugin_handle_drag_;
    std::vector<PluginHandle> plugin_handles_;
    bool plugin_handle_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view = -1);
    int spline_point_selected_{-1};
    // Handles the viewport pointer for spline points; true when it took the click.
    bool spline_point_viewport(math::Vec2 origin, math::Vec2 size, bool usable, int view = -1);
    // The view (-1 main, else an extra viewport) whose click started the spline-point, joint or
    // plugin handle drag (ADR-1520); only that view drives it.
    int handle_drag_view_{-1};
    // Height of the tool bar above the viewport image and width of its gizmo strip (ADR-0402).
    float viewport_bar_height() const;
    float gizmo_strip_width() const;
    float view_mode_menu_width() const;
    [[nodiscard]] float show_menu_width() const;
    float speed_chip_width() const;
    float projection_menu_width() const; // Perspective / Top / Front ... (3D only, ADR-0954)
    bool strip_three_d_{true};
    float ortho_saved_distance_{0.0f}; // the other projection's zoom (set_viewport_view)           // the gizmo strip shows the 3D-only controls this frame
    void draw_gizmo_toolbar(math::Vec2 origin, math::Vec2 size);
    void gizmo_shortcuts();

    std::vector<std::string> status_messages_;
    std::deque<Notification> notifications_;
    std::size_t unread_notifications_{0}, unread_notification_errors_{0};
    bool notifications_dirty_{false};
    float notifications_save_in_{0.0f};
    void draw_notifications_button();
    std::string status_line_;
    double status_time_{0};
    float fps_{0};
    // Wall-clock time of the previous frame (Studio 3): the status bar's fps is measured, not
    // derived from the `dt` the host passes in (fixed 1/60 s in --screenshot runs, where the
    // Profiler then showed 1 fps next to a status bar claiming 60).
    std::chrono::steady_clock::time_point fps_last_{};
    runtime::SceneViewStats last_view_stats_;
};

} // namespace gamut::editor
