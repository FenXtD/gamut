// SPDX-License-Identifier: Apache-2.0
// Studio guidance for people who have never used a game engine: the interface size setting,
// the Getting Started checklist (steps complete from real editor actions and each has a
// "Do it for me" button), built-in Help topics with search, the Undo History list and the
// Project Settings window. Preferences live in studio_preferences.json beside the recent list.
#include "gamut/assets/blend_import.hpp"
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/platform/platform.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

// ---- help topics --------------------------------------------------------------------------------

namespace {

// Preference keys for the grid plane (ADR-1208).
const char* grid_plane_key(Editor::GridSettings::Plane p) noexcept {
    using P = Editor::GridSettings::Plane;
    switch (p) {
    case P::Ground: return "ground";
    case P::Front: return "front";
    case P::Side: return "side";
    case P::Auto: break;
    }
    return "auto";
}

constexpr HelpTopic kTopics[] = {
    {"Start here", "What is on the screen",
     "The Studio is split into panels. You can drag any panel by its tab to move it, and Window > Reset Layout puts "
     "everything back.\n\n"
     "- Viewport (middle): your scene. Click an object to select it.\n"
     "- Hierarchy (left): every object in the scene as a list. Objects can sit inside other objects.\n"
     "- Inspector (right): the settings of the selected object, such as its position, colour or physics.\n"
     "- Assets (bottom): the files of your project: 3D models, images, sounds, scripts and scenes.\n"
     "- Console (bottom): messages from the engine and your game. Errors are red.\n\n"
     "The toolbar at the top has Save, Undo and Redo on the left and Play, Pause and Stop in the middle.",
     "panels layout screen interface overview tour"},
    {"Start here", "Make your first game in five minutes",
     "1. On the start screen pick a template (No-Code Platformer is the easiest, or 3D Game or 2D Game) and press "
     "Create. The template is already playable.\n\n"
     "2. Press the green Play button (or Ctrl+P). Click inside the viewport so the game gets the keyboard, then use "
     "WASD or the arrow keys to move and Space to jump.\n\n"
     "3. Press Stop. Anything you changed while playing is undone, so experimenting is safe.\n\n"
     "4. Add something: Entity > Cube, then drag the coloured arrows in the viewport to place it.\n\n"
     "5. Press Ctrl+S to save, and File > Export Game when you want a version other people can run.",
     "tutorial beginner first quick start new"},
    {"Start here", "Make the Studio bigger or smaller",
     "View > Interface Size changes the size of all text and buttons. Pick Large or Extra Large if the text is hard "
     "to read, or Compact on a small laptop screen.\n\n"
     "Shortcuts: Ctrl+= makes it bigger, Ctrl+- smaller, and Ctrl+0 returns to the default size. Your choice is "
     "remembered the next time you open the Studio.",
     "zoom scale font text size dpi accessibility readable large"},
    {"Scenes and objects", "Add, select and arrange objects",
     "Use the Entity menu or the + Add button at the top of the Hierarchy to add cubes, spheres, lights, cameras and "
     "more. Drag a model from the Assets panel into the viewport to place it.\n\n"
     "- Click an object in the viewport or the Hierarchy to select it. Ctrl+click adds to the selection.\n"
     "- W moves, E rotates, R scales. Drag the coloured handles in the viewport.\n"
     "- Ctrl+D duplicates, Delete removes, F frames the selection in the viewport.\n"
     "- Drag one object onto another in the Hierarchy to make it a child; children move with their parent.",
     "entity create cube select move rotate scale gizmo duplicate delete parent child hierarchy"},
    {"Scenes and objects", "Move the camera around the scene",
     "In a 3D scene: hold the right mouse button and move the mouse to look around. While holding it, W A S D move "
     "and Q E go down and up; hold Shift to go faster. The mouse wheel zooms. The middle mouse button (or "
     "Shift + right button) pans.\n\n"
     "In a 2D scene: drag with the right or middle mouse button to pan and use the mouse wheel to zoom.\n\n"
     "Press F to jump to the selected object.",
     "camera navigate orbit pan zoom fly look view"},
    {"Scenes and objects", "Change an object's settings",
     "Select the object and look at the Inspector. Each block (a component) adds one ability: Mesh Renderer draws a "
     "shape, Rigid Body makes it fall and collide, Light gives off light, Script runs game logic.\n\n"
     "Click Add Component at the bottom of the Inspector and search by name, for example \"rigid\" or \"sound\". "
     "Drag a number left or right to change it, or double-click to type a value.",
     "inspector component property add component settings"},
    {"Scenes and objects", "Undo anything",
     "Ctrl+Z undoes and Ctrl+Y redoes. Window > Undo History lists every change; click any line to go back to that "
     "moment. Edits made while playing are always thrown away when you press Stop.\n\n"
     "The Studio also saves a recovery copy of unsaved work every 30 seconds. If it closes unexpectedly you are "
     "offered that copy the next time you open the scene.",
     "undo redo history mistake recover autosave crash"},
    {"Playing and testing", "Play, pause and stop",
     "Press Play (Ctrl+P) to run the game inside the Studio. Click the viewport so the game receives the keyboard; "
     "the Studio keeps its own shortcuts out of the way while the game has focus.\n\n"
     "Pause freezes the game so you can inspect objects. Stop ends the game and restores the scene exactly as it "
     "was before you pressed Play.",
     "play test run pause stop game mode keyboard focus"},
    {"Playing and testing", "Physics and ragdolls",
     "Add a Rigid Body and a Collider (Inspector > Add Component) to make an object fall, bounce and collide. Static "
     "bodies never move, dynamic bodies are pushed around, kinematic bodies follow their animation.\n\n"
     "Characters can become ragdolls: select a character (for example Mannequin M, the player of the 3D template) and "
     "press Make Ragdoll in the Inspector. Its body then gets physical bones. Choose Floppy to let it fall like a "
     "rag doll, Powered to let motors hold the animated pose, or Animated to turn physics off again.\n\n"
     "Select an object to see its collision shape; View > Physics Colliders shows them all.",
     "physics rigid body collider gravity ragdoll fall bounce joint mannequin_m human pilot character"},
    {"Playing and testing", "Find and fix problems",
     "The Problems panel checks your scenes, scripts, materials and assets in the background and lists anything "
     "that would break the game, in plain words. Double-click a problem to jump to it.\n\n"
     "The status bar at the bottom counts errors and warnings; click the count to open the Console.",
     "problems errors warnings validate check console fix broken"},
    {"Making it look good", "Materials and colours",
     "Select an object with a Mesh Renderer and use Assets > New Material to give it its own material. The Material "
     "Editor lets you change colour, roughness (shiny or matte), metal and glow. Drop an image on a texture slot to "
     "paint the surface with it.",
     "material colour color texture shiny metal roughness emissive glow"},
    {"Making it look good", "Rendering quality",
     "View > Rendering Quality picks Low, Medium, High or Ultra. Lower tiers run faster on weak computers and "
     "phones; the choice is saved with the project and used by the exported game too.",
     "quality graphics performance fast slow fps low high ultra"},
    {"Logic without code", "Behaviour trees: smarter enemies",
     "A behaviour tree decides what an AI character does each moment: patrol, chase, attack, flee. Select the "
     "character, Add Component > BehaviorTree, then press New Tree in the Inspector (or Edit Tree if it already "
     "has one). Assets > New Behaviour Tree and double-clicking a .vbt file open the same Behaviour Tree Editor.\n\n"
     "Select a node, then click a node type in the palette on the left to add it underneath, or right-click a node for Add Child, Wrap In and Change To. "
     "Sequences run children in order until one fails; Selectors try children until one succeeds. Select a node "
     "to edit it on the right; Blackboard holds the values the tree reads and writes. Ctrl+S saves, Ctrl+Z undoes. "
     "Press Play with the character selected to watch each node light up green (succeeded), red (failed) or "
     "orange (running).",
     "behaviour behavior tree ai enemy npc decision sequence selector blackboard patrol chase vbt"},
    {"Logic without code", "Behaviours: gameplay without code",
     "Behaviours are ready-made abilities. Select an object, press Add Component and open the Behaviours group. "
     "Each one starts working the moment you press Play.\n\n"
     "Quickest start: select an object and press one of the Make it a... buttons in the Inspector (Player, Enemy, "
     "Coin, Hazard, Checkpoint, Goal, Moving Platform, Key, Door, Sign, Switch, Jump Pad, Talker). Each adds the right Behaviours in one step, plus Game Rules and a camera "
     "that follows the player if the scene has none. Ctrl+Z undoes it.\n\n"
     "- Platformer Movement or Top-Down Movement: the player runs and jumps with the keyboard or a gamepad.\n"
     "- Camera Follow: the camera keeps the player in view.\n"
     "- Patrol and Chase: enemies walk back and forth or follow the player. Patrols turn at walls and, with Turn "
     "At Ledges, at the edge of a platform.\n"
     "- Moving Platform: lifts and moving ledges that carry whoever stands on them; Spin turns saws and fans.\n"
     "- Trigger: something happens when the player touches it: a sign shows a message, a switch starts a lift, "
     "a door opens if the player carries a Key, a finish line wins. Tick Press To Use to wait for E; split the Message with | for a conversation.\n"
     "- Jump Pad: a spring that launches the player high; tilt Direction for a sideways launch.\n"
     "- Hazard: hurts what touches it. Tick Stompable so the player can jump on it.\n"
     "- Collectible: a coin, heart or extra life that disappears when picked up.\n"
     "- Health, Checkpoint, Goal, Spawner, Shooter, Projectile and Lifetime.\n"
     "- Game Rules: score, lives, a timer, the win and lose screens, pausing with Escape, an optional title screen (set Title) and a saved best score.\n\n"
     "The No-Code Platformer template is a whole level made only from behaviours. Click any object in it to see "
     "how it works.",
     "behaviour behavior no code platformer movement patrol chase hazard collectible coin enemy health checkpoint "
     "goal spawner shooter game rules score lives"},
    {"Logic without code", "Visual scripts",
     "Assets > New Visual Script creates a graph and opens the Graph Editor. Right-click the canvas to add nodes, "
     "then drag from an output pin to an input pin to connect them. Start from an event node such as On Start or On "
     "Key Pressed.\n\n"
     "Select an object and press Assign to Selected in the Graph Editor so the graph runs on that object when you "
     "play.",
     "visual script graph nodes no code blueprint logic event"},
    {"Logic without code", "Keys and controller buttons",
     "Edit > Input Actions lists the game's actions, such as Jump or Move. Click Bind and press a key or controller "
     "button to add it. Scripts ask for the action (\"jump\"), so you can change the keys later without touching "
     "the scripts.",
     "input keys keyboard gamepad controller bind action jump"},
    {"Sharing your game", "Export a game other people can play",
     "File > Export Game builds a folder with your game and everything it needs. It runs on its own without the "
     "Studio and needs no account. Zip the folder and send it to friends or upload it to a store.\n\n"
     "The Problems panel lists anything that would stop the export; fix those first.",
     "export build ship package release share distribute zip"},
    {"Sharing your game", "Report a problem with the Studio",
     "Help > Report a Problem makes a .zip with recent logs and crash reports, with your folder names hidden. Attach "
     "it to a bug report so the problem can be reproduced.",
     "bug crash report diagnostics support"},
};

// Rows of the Help shortcut list. Rows with actions show the user's current keys (ADR-1178);
// the others are fixed keys.
struct HelpShortcut {
    ShortcutAction actions[3];
    std::size_t count;
    const char* fixed;
    const char* what;
};
using SA = ShortcutAction;
const HelpShortcut kShortcuts[] = {
    {{SA::Save, SA::Count, SA::Count}, 1, nullptr, "Save the scene"},
    {{SA::Undo, SA::Redo, SA::Count}, 2, nullptr, "Undo / redo"},
    {{SA::PlayStop, SA::Count, SA::Count}, 1, nullptr, "Play or stop"},
    {{SA::StepFrame, SA::Count, SA::Count}, 1, nullptr, "Step one frame while paused"},
    {{SA::Duplicate, SA::Count, SA::Count}, 1, nullptr, "Duplicate the selection"},
    {{SA::Delete, SA::Count, SA::Count}, 1, nullptr, "Delete the selection"},
    {{SA::FrameSelected, SA::Count, SA::Count}, 1, nullptr, "Frame the selection in the viewport"},
    {{SA::GizmoMove, SA::GizmoRotate, SA::GizmoScale}, 3, nullptr, "Move / rotate / scale tool"},
    {{SA::GizmoSpace, SA::Count, SA::Count}, 1, nullptr, "Switch between world and local space"},
    {{SA::Count, SA::Count, SA::Count}, 0, "Right mouse + WASD", "Fly the 3D camera (Q/E down and up)"},
    {{SA::Count, SA::Count, SA::Count}, 0, "Mouse wheel", "Zoom the viewport"},
    {{SA::CommandPalette, SA::Count, SA::Count}, 1, nullptr, "Search every command"},
    {{SA::FindInFiles, SA::Count, SA::Count}, 1, nullptr, "Find text in project files"},
    {{SA::ZoomIn, SA::ZoomOut, SA::ZoomReset}, 3, nullptr, "Bigger / smaller / default interface size"},
    {{SA::Count, SA::Count, SA::Count}, 0, "F2 (Assets panel)", "Rename the clicked asset"},
    {{SA::Count, SA::Count, SA::Count}, 0, "Delete (Assets panel)", "Move the clicked asset to the Trash"},
    {{SA::Count, SA::Count, SA::Count}, 0, "Shift+Alt+F (Assets panel)", "Find what uses the clicked asset"},
    {{SA::Help, SA::Count, SA::Count}, 1, nullptr, "Help topics"},
    {{SA::Count, SA::Count, SA::Count}, 0, "Ctrl+1..9 / Ctrl+Shift+1..9", "Go to / store a camera bookmark"},
};

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// Body text with "- " bullet lines and numbered paragraphs drawn as wrapped text.
void draw_body(const char* body) {
    std::string_view rest(body);
    ImGui::PushTextWrapPos(0);
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (line.empty()) {
            ImGui::Dummy(ImVec2(0, tk::kSpace2));
        } else if (line.starts_with("- ")) {
            ImGui::Bullet();
            ImGui::TextUnformatted(line.data() + 2, line.data() + line.size());
        } else {
            ImGui::TextUnformatted(line.data(), line.data() + line.size());
        }
    }
    ImGui::PopTextWrapPos();
}

constexpr std::array<const char*, static_cast<std::size_t>(GuideStep::Count)> kStepHow = {
    "Use Entity > Cube, the + Add button in the Hierarchy, or drag a model from Assets into the viewport.",
    "Select an object, then drag one of the coloured arrows in the viewport (W move, E rotate, R scale).",
    "Change any value in the Inspector, or press Add Component and pick one, e.g. Rigid Body.",
    "Press the green Play button (Ctrl+P), click the viewport, try the controls, then press Stop.",
    "Press Ctrl+S or the disk button in the toolbar.",
    "File > Export Game builds a folder anyone can run without Gamut.",
    "Behaviours make things act without code. Select an object, press Add Component > Behaviours and pick one, "
    "e.g. Patrol to make it walk back and forth.",
};
constexpr std::array<GuideStep, static_cast<std::size_t>(GuideStep::Count)> kStepOrder = {
    GuideStep::AddObject, GuideStep::MoveObject, GuideStep::EditSetting, GuideStep::AddBehaviour,
    GuideStep::Play,      GuideStep::Save,       GuideStep::Export,
};
constexpr std::array<const char*, static_cast<std::size_t>(GuideStep::Count)> kStepAction = {
    "Add a cube for me", "Lift it up for me", "Add physics to it", "Play now", "Save now", "Open Export",
    "Make it patrol",
};

} // namespace

std::span<const HelpTopic> help_topics() noexcept { return kTopics; }
std::span<const GuideStep> guide_step_order() noexcept { return kStepOrder; }

std::vector<const HelpTopic*> find_help_topics(std::string_view query) {
    std::vector<std::string> words;
    {
        const std::string q = lower(query);
        std::size_t i = 0;
        while (i < q.size()) {
            while (i < q.size() && q[i] == ' ') ++i;
            std::size_t j = i;
            while (j < q.size() && q[j] != ' ') ++j;
            if (j > i) words.push_back(q.substr(i, j - i));
            i = j;
        }
    }
    std::vector<std::pair<int, const HelpTopic*>> hits;
    for (const HelpTopic& t : kTopics) {
        const std::string title = lower(t.title);
        const std::string all = title + ' ' + lower(t.category) + ' ' + lower(t.body) + ' ' + lower(t.keywords);
        bool ok = true;
        int score = 0;
        for (const std::string& w : words) {
            if (all.find(w) == std::string::npos) {
                ok = false;
                break;
            }
            if (title.find(w) != std::string::npos) score += 2;
            if (std::string_view(t.keywords).find(w) != std::string_view::npos) score += 1;
        }
        if (ok) hits.emplace_back(score, &t);
    }
    std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<const HelpTopic*> out;
    out.reserve(hits.size());
    for (const auto& h : hits)
        out.push_back(h.second);
    return out;
}

const char* guide_step_title(GuideStep step) noexcept {
    switch (step) {
    case GuideStep::AddObject:
        return "Add an object to the scene";
    case GuideStep::MoveObject:
        return "Move, rotate or scale it";
    case GuideStep::EditSetting:
        return "Change a setting in the Inspector";
    case GuideStep::Play:
        return "Play your game";
    case GuideStep::Save:
        return "Save the scene";
    case GuideStep::Export:
        return "Export a game anyone can run";
    case GuideStep::AddBehaviour:
        return "Give it a behaviour";
    case GuideStep::Count:
        break;
    }
    return "";
}

// ---- preferences and interface size -------------------------------------------------------------

fs::Path Editor::preferences_file() const {
    if (!options_.preferences_file.empty()) return options_.preferences_file;
    return options_.recent_file.parent_path() / "studio_preferences.json";
}

void Editor::load_preferences() {
    ui_scale_ = std::clamp(options_.default_ui_scale, kMinUiScale, kMaxUiScale);
    code_font_scale_ = 1.0f;
    kit::set_mono_font_scale(code_font_scale_); // process-wide: a new Studio starts at the default
    auto text = fs::read_text(preferences_file(), 4u << 20);
    if (!text) return;
    auto doc = json::parse(*text);
    if (!doc || !doc->is_object()) return;
    ui_scale_ = std::clamp((*doc)["ui_scale"].as_float(ui_scale_), kMinUiScale, kMaxUiScale);
    theme_ = (*doc)["theme"].as_string_or("dark") == "high_contrast" ? Theme::HighContrast : Theme::Dark;
    code_font_scale_ = std::clamp((*doc)["code_font_scale"].as_float(1.0f), 0.8f, 1.6f);
    kit::set_mono_font_scale(code_font_scale_);
    const json::Value& guide = (*doc)["getting_started"];
    guide_done_ = static_cast<std::uint32_t>(guide["done"].as_int(0)) & ((1u << static_cast<unsigned>(GuideStep::Count)) - 1u);
    guide_dismissed_ = guide["dismissed"].as_bool(false);
    const std::string exp = (*doc)["experience"].as_string_or("");
    for (int i = 0; i < static_cast<int>(Experience::Count); ++i)
        if (exp == experience_name(static_cast<Experience>(i))) experience_ = static_cast<Experience>(i);
    if (const std::string r = (*doc)["redraw"].as_string_or(""); !r.empty()) (void)parse_redraw_mode(r.c_str(), redraw_mode_);
    if (const std::string oe = (*doc)["coming_from"].as_string_or(""); !oe.empty()) (void)parse_other_engine(oe, other_engine_);
    code_editor_command_ = (*doc)["code_editor"].as_string_or("");
    studio_script_editor_ = (*doc)["script_editor"].as_string_or("studio") != "external";
    load_renderdoc_ = (*doc)["renderdoc"].as_bool(false);
    blender_path_ = (*doc)["blender"].as_string_or("");
    assets::set_blender_path(blender_path_);
    shortcuts_.from_json((*doc)["shortcuts"]);
    custom_devices_.clear();
    if (const json::Value& cd = (*doc)["custom_devices"]; cd.is_array())
        for (std::size_t k = 0; k < cd.size() && custom_devices_.size() < kMaxCustomDevices; ++k) {
            const json::Value& v = cd[k];
            CustomDevice d;
            d.name = v["name"].as_string_or("");
            d.width = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["width"].as_int(0), 0, 16384));
            d.height = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["height"].as_int(0), 0, 16384));
            d.pixel_ratio = std::clamp(v["pixel_ratio"].as_float(3.0f), 0.5f, 8.0f);
            d.corner_radius = std::max(0.0f, v["corner_radius"].as_float(0.0f));
            const auto insets = [](const json::Value& a) {
                return DeviceInsets{a[0].as_float(0.0f), a[1].as_float(0.0f), a[2].as_float(0.0f), a[3].as_float(0.0f)};
            };
            d.portrait = insets(v["portrait"]);
            d.landscape = insets(v["landscape"]);
            if (const std::string c = v["cutout"].as_string_or(""); c == "pill" || c == "circle") { // ADR-1638
                d.cutout = c == "pill" ? CutoutShape::Pill : CutoutShape::Circle;
                const json::Value& r = v["cutout_rect"];
                d.cutout_x = r[0].as_float(0.0f);
                d.cutout_y = r[1].as_float(0.0f);
                d.cutout_w = r[2].as_float(0.0f);
                d.cutout_h = r[3].as_float(0.0f);
                sanitize_cutout(d);
            }
            if (!d.name.empty() && d.width > 0 && d.height > 0) custom_devices_.push_back(std::move(d));
        }
    rebuild_custom_profiles();
    if (const std::string gv = (*doc)["game_view"].as_string_or(""); !gv.empty())
        for (std::size_t i = 0; i < game_view_size_count(); ++i)
            if (gv == game_view_size_at(i).name) game_view_size_ = i;
    game_view_landscape_ = (*doc)["game_view_landscape"].as_bool(false);
    device_frame_visible_ = (*doc)["device_frame"].as_bool(true);
    if (const json::Value& cs = (*doc)["camera_speed"]; cs.is_number())
        camera_.speed = static_cast<int>(std::clamp<std::int64_t>(cs.as_int(4), 1, kCameraSpeedSteps));
    if (const json::Value& a = (*doc)["autosave_seconds"]; a.is_number()) {
        autosave_seconds_ = std::clamp(a.as_float(autosave_seconds_), 0.0f, 3600.0f);
        autosave_preference_set_ = true;
    }
    if (const json::Value& g = (*doc)["grid"]; g.is_object()) {
        GridSettings gs;
        gs.visible = g["visible"].as_bool(gs.visible);
        gs.spacing = g["spacing"].as_float(gs.spacing);
        gs.half_size = g["size"].as_float(gs.half_size);
        gs.follow_camera = g["follow_camera"].as_bool(gs.follow_camera);
        if (const json::Value& o = g["origin"]; o.is_array() && o.size() == 3)
            gs.origin = {o[0].as_float(0.0f), o[1].as_float(0.0f), o[2].as_float(0.0f)};
        if (const json::Value& q = g["rotation"]; q.is_array() && q.size() == 4) // ADR-1639
            gs.rotation = {q[0].as_float(0.0f), q[1].as_float(0.0f), q[2].as_float(0.0f), q[3].as_float(1.0f)};
        const std::string plane = g["plane"].as_string_or("auto");
        for (int i = 0; i < 4; ++i) {
            const auto p = static_cast<GridSettings::Plane>(i);
            if (plane == grid_plane_key(p)) gs.plane = p;
        }
        grid_ = clamp_grid(gs);
    }
    if (const json::Value& sn = (*doc)["snap"]; sn.is_object()) {
        gizmo_.snap = sn["enabled"].as_bool(gizmo_.snap);
        gizmo_.steps.translate = std::clamp(sn["move"].as_float(gizmo_.steps.translate), 0.001f, 1000.0f);
        gizmo_.steps.rotate_degrees = std::clamp(sn["rotate"].as_float(gizmo_.steps.rotate_degrees), 0.1f, 180.0f);
        gizmo_.steps.scale = std::clamp(sn["scale"].as_float(gizmo_.steps.scale), 0.001f, 10.0f);
        gizmo_.steps.absolute = sn["align_to_grid"].as_bool(gizmo_.steps.absolute); // ADR-1577
    }
    if (const json::Value& td = (*doc)["texel_density"]; td.is_number()) // ADR-1061
        texel_density_target_ = std::clamp(td.as_float(512.0f), 1.0f, 16384.0f);
    if (const json::Value& mp = (*doc)["material_preview"]; mp.is_object()) { // ADR-1060
        const int shape = static_cast<int>(mp["shape"].as_int(0)), light = static_cast<int>(mp["light"].as_int(0));
        if (shape >= 0 && shape < static_cast<int>(MaterialPreviewShape::Count))
            material_preview_shape_ = static_cast<MaterialPreviewShape>(shape);
        if (light >= 0 && light < static_cast<int>(MaterialPreviewLight::Count))
            material_preview_light_ = static_cast<MaterialPreviewLight>(light);
    }
    const json::Value& ws = (*doc)["workspace"];
    if (ws.is_object()) {
        const std::string layout = ws["layout"].as_string_or("");
        for (int i = 0; i < static_cast<int>(Layout::Count); ++i)
            if (layout == layout_name(static_cast<Layout>(i))) layout_ = static_cast<Layout>(i);
        const json::Value& open = ws["panels"];
        if (open.is_array()) {
            std::uint64_t mask = 0;
            for (std::size_t k = 0; k < open.size(); ++k)
                for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
                    if (open[k].as_string_or("") == panel_title(static_cast<Panel>(i))) mask |= std::uint64_t{1} << i;
            set_open_panels(mask);
            saved_panels_ = mask;
            panels_restored_ = true;
        }
        custom_layouts_.clear();
        const json::Value& mine = ws["custom_layouts"];
        for (std::size_t k = 0; mine.is_array() && k < mine.size(); ++k) {
            const json::Value& c = mine[k];
            CustomLayout l;
            l.name = c["name"].as_string_or("");
            l.ini = c["ini"].as_string_or("");
            const json::Value& ps = c["panels"];
            for (std::size_t j = 0; ps.is_array() && j < ps.size(); ++j)
                for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
                    if (ps[j].as_string_or("") == panel_title(static_cast<Panel>(i))) l.panels |= std::uint64_t{1} << i;
            if (!l.name.empty()) custom_layouts_.push_back(std::move(l));
        }
    }
}

void Editor::save_preferences() const {
    json::Value doc = json::Value::object();
    doc.set("ui_scale", static_cast<double>(ui_scale_));
    doc.set("theme", theme_ == Theme::HighContrast ? "high_contrast" : "dark");
    doc.set("code_font_scale", static_cast<double>(code_font_scale_));
    json::Value guide = json::Value::object();
    guide.set("done", static_cast<double>(guide_done_));
    guide.set("dismissed", guide_dismissed_);
    doc.set("getting_started", std::move(guide));
    doc.set("experience", experience_name(experience_));
    doc.set("redraw", redraw_mode_name(redraw_mode_));
    if (other_engine_ != OtherEngine::None) doc.set("coming_from", other_engine_name(other_engine_));
    if (!code_editor_command_.empty()) doc.set("code_editor", code_editor_command_);
    if (!studio_script_editor_) doc.set("script_editor", "external");
    if (load_renderdoc_) doc.set("renderdoc", true);
    if (!blender_path_.empty()) doc.set("blender", blender_path_);
    if (json::Value sc = shortcuts_.to_json(); sc.size() > 0) doc.set("shortcuts", std::move(sc));
    if (game_view_size_ != 0) doc.set("game_view", game_view_size_at(game_view_size_).name);
    if (!custom_devices_.empty()) {
        json::Value cd = json::Value::array();
        for (const CustomDevice& d : custom_devices_) {
            json::Value v = json::Value::object();
            v.set("name", d.name);
            v.set("width", static_cast<double>(d.width));
            v.set("height", static_cast<double>(d.height));
            v.set("pixel_ratio", static_cast<double>(d.pixel_ratio));
            v.set("corner_radius", static_cast<double>(d.corner_radius));
            const auto insets = [](const DeviceInsets& in) {
                json::Value a = json::Value::array();
                for (const float f : {in.left, in.top, in.right, in.bottom}) a.push(json::Value(static_cast<double>(f)));
                return a;
            };
            v.set("portrait", insets(d.portrait));
            v.set("landscape", insets(d.landscape));
            if (d.cutout != CutoutShape::None) {
                v.set("cutout", d.cutout == CutoutShape::Pill ? "pill" : "circle");
                json::Value r = json::Value::array();
                for (const float f : {d.cutout_x, d.cutout_y, d.cutout_w, d.cutout_h}) r.push(json::Value(static_cast<double>(f)));
                v.set("cutout_rect", std::move(r));
            }
            cd.push(std::move(v));
        }
        doc.set("custom_devices", std::move(cd));
    }
    if (game_view_landscape_) doc.set("game_view_landscape", true);
    if (!device_frame_visible_) doc.set("device_frame", false);
    if (autosave_preference_set_) doc.set("autosave_seconds", static_cast<double>(autosave_seconds_));
    if (camera_.speed != 4) doc.set("camera_speed", static_cast<double>(camera_.speed));
    {
        json::Value g = json::Value::object();
        g.set("visible", grid_.visible);
        g.set("spacing", static_cast<double>(grid_.spacing));
        g.set("size", static_cast<double>(grid_.half_size));
        g.set("follow_camera", grid_.follow_camera);
        if (grid_.origin != math::Vec3{}) {
            json::Value o = json::Value::array();
            for (const float f : {grid_.origin.x, grid_.origin.y, grid_.origin.z}) o.push(json::Value(static_cast<double>(f)));
            g.set("origin", std::move(o));
        }
        if (grid_frame(grid_)) {
            json::Value q = json::Value::array();
            for (const float f : {grid_.rotation.x, grid_.rotation.y, grid_.rotation.z, grid_.rotation.w}) q.push(json::Value(static_cast<double>(f)));
            g.set("rotation", std::move(q));
        }
        g.set("plane", std::string(grid_plane_key(grid_.plane)));
        doc.set("grid", std::move(g));
        json::Value sn = json::Value::object();
        sn.set("enabled", gizmo_.snap);
        sn.set("move", static_cast<double>(gizmo_.steps.translate));
        sn.set("rotate", static_cast<double>(gizmo_.steps.rotate_degrees));
        sn.set("scale", static_cast<double>(gizmo_.steps.scale));
        sn.set("align_to_grid", gizmo_.steps.absolute);
        doc.set("snap", std::move(sn));
    }
    if (texel_density_target_ != 512.0f) doc.set("texel_density", static_cast<double>(texel_density_target_));
    if (material_preview_shape_ != MaterialPreviewShape::Sphere || material_preview_light_ != MaterialPreviewLight::Studio) {
        json::Value mp = json::Value::object();
        mp.set("shape", static_cast<double>(material_preview_shape_));
        mp.set("light", static_cast<double>(material_preview_light_));
        doc.set("material_preview", std::move(mp));
    }
    json::Value ws = json::Value::object();
    ws.set("layout", layout_name(layout_));
    json::Value open = json::Value::array();
    for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
        if ((saved_panels_ >> i) & 1u) open.push(json::Value(panel_title(static_cast<Panel>(i))));
    if (panels_restored_ || saved_panels_ != 0) ws.set("panels", std::move(open));
    if (!custom_layouts_.empty()) {
        json::Value mine = json::Value::array();
        for (const CustomLayout& c : custom_layouts_) {
            json::Value l = json::Value::object();
            l.set("name", c.name);
            json::Value ps = json::Value::array();
            for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
                if ((c.panels >> i) & 1u) ps.push(json::Value(panel_title(static_cast<Panel>(i))));
            l.set("panels", std::move(ps));
            l.set("ini", c.ini);
            mine.push(std::move(l));
        }
        ws.set("custom_layouts", std::move(mine));
    }
    doc.set("workspace", std::move(ws));
    if (auto st = fs::write_text_atomic(preferences_file(), json::stringify(doc) + "\n"); !st.ok())
        GAMUT_LOG_WARN("editor", "could not save Studio preferences: {}", st.error().message);
}

void Editor::set_ui_scale(float scale) {
    const float s = std::clamp(scale, kMinUiScale, kMaxUiScale);
    if (std::abs(s - ui_scale_) < 1e-4f) return;
    ui_scale_ = s;
    save_preferences();
    notify(std::format("Interface size {:.0f} %", static_cast<double>(s) * 100.0));
}

void Editor::set_code_font_scale(float scale) {
    const float s = std::clamp(scale, 0.8f, 1.6f);
    if (std::abs(s - code_font_scale_) < 1e-4f) return;
    code_font_scale_ = s;
    kit::set_mono_font_scale(s);
    save_preferences();
}

void Editor::set_theme(Theme theme) {
    if (theme == theme_) return;
    theme_ = theme;
    save_preferences();
    notify(theme == Theme::HighContrast ? "High contrast theme" : "Dark theme");
}

void Editor::step_ui_scale(int direction) {
    if (direction == 0) {
        set_ui_scale(options_.default_ui_scale);
        return;
    }
    const std::size_t n = std::size(kUiScales);
    if (direction > 0) {
        for (std::size_t i = 0; i < n; ++i)
            if (kUiScales[i].scale > ui_scale_ + 1e-3f) return set_ui_scale(kUiScales[i].scale);
    } else {
        for (std::size_t i = n; i-- > 0;)
            if (kUiScales[i].scale < ui_scale_ - 1e-3f) return set_ui_scale(kUiScales[i].scale);
    }
}

// Rebuilds the style from the theme captured at start-up (already scaled for the display the
// window opened on) so repeated size changes never compound rounding. Also follows the operating
// system's display scale: moving the window to a monitor with another scale, or changing the
// system's scaling setting, rescales the Studio (sizes and fonts) on the next frame. Runs at the
// end of a frame; the next frame uses it.
void Editor::apply_ui_scale() {
    ImGuiStyle& style = ImGui::GetStyle();
    if (base_dpi_ <= 0.0f) base_dpi_ = base_style_.FontScaleDpi > 0.0f ? base_style_.FontScaleDpi : 1.0f;
    const float dpi = window_ ? std::max(window_->display_scale(), 1.0f) : style.FontScaleDpi;
    if (std::abs(applied_ui_scale_ - ui_scale_) < 1e-4f && std::abs(applied_dpi_ - dpi) < 1e-4f && applied_theme_ == theme_)
        return;
    style = base_style_;
    apply_theme_colors(style, theme_);
    style.ScaleAllSizes(ui_scale_ * dpi / base_dpi_);
    style.FontScaleMain = ui_scale_;
    style.FontScaleDpi = dpi;
    applied_ui_scale_ = ui_scale_;
    applied_dpi_ = dpi;
    applied_theme_ = theme_;
}

// ---- Getting Started -----------------------------------------------------------------------------

std::size_t Editor::guide_done_count() const noexcept {
    std::size_t n = 0;
    for (int i = 0; i < static_cast<int>(GuideStep::Count); ++i)
        n += guide_done(static_cast<GuideStep>(i)) ? 1 : 0;
    return n;
}

void Editor::complete_guide_step(GuideStep step) {
    if (step == GuideStep::Count || guide_done(step)) return;
    guide_done_ |= 1u << static_cast<unsigned>(step);
    save_preferences();
    if (guide_done_count() == static_cast<std::size_t>(GuideStep::Count))
        notify("Getting Started complete - you made, played, saved and exported a game");
}

void Editor::observe_guide() {
    if (!project_) return;
    if (play_state_ != PlayState::Editing) complete_guide_step(GuideStep::Play);
    const std::uint64_t rev = undo_.revision();
    if (rev == guide_seen_revision_) return;
    guide_seen_revision_ = rev;
    const SceneCommand* c = undo_.next_undo();
    if (!c) return;
    const std::string_view label = c->label;
    const bool creates = std::any_of(c->before.begin(), c->before.end(), [](const EntityState& s) { return !s.snapshot; });
    if (label == "Move" || label == "Rotate" || label == "Scale") complete_guide_step(GuideStep::MoveObject);
    else if (creates || label.starts_with("Create ") || label == "Duplicate") complete_guide_step(GuideStep::AddObject);
    else if (label == "Edit" || label == "Rename" || label.starts_with("Add ") || label.starts_with("Assign"))
        complete_guide_step(GuideStep::EditSetting);
}

void Editor::reset_guide() {
    guide_done_ = 0;
    guide_dismissed_ = false;
    save_preferences();
    show_panel(Panel::GettingStarted);
}

void Editor::dismiss_guide() {
    guide_dismissed_ = true;
    show_getting_started_ = false;
    save_preferences();
}

void Editor::run_guide_step(GuideStep step) {
    if (!project_) return;
    const bool editing = play_state_ == PlayState::Editing;
    // 2D scenes get a sprite, 3D scenes a cube: something the user can see in the current view.
    const Primitive starter =
        runtime::scene_view_mode(*scene_) == runtime::ViewMode::TwoD ? Primitive::Sprite : Primitive::Cube;
    switch (step) {
    case GuideStep::AddObject: {
        if (!editing) stop();
        const Entity e = create_entity(starter);
        if (!e.is_null()) {
            select(e);
            frame_selected();
        }
        break;
    }
    case GuideStep::MoveObject:
    case GuideStep::EditSetting: {
        if (!editing) stop();
        Entity e = selected();
        if (e.is_null() || !scene_->world().get<Transform>(e)) {
            e = create_entity(starter);
            if (e.is_null()) return;
            select(e);
        }
        if (step == GuideStep::MoveObject) {
            gizmo_.mode = gizmo::Mode::Translate;
            auto before = capture(*scene_, {scene_->uuid(e)});
            scene_->world().get<Transform>(e)->position.y += 1.0f;
            record_edit("Move", std::move(before));
            frame_selected();
            notify("Moved it up 1 m. Now drag the arrows in the viewport yourself");
        } else {
            const bool two_d = runtime::scene_view_mode(*scene_) == runtime::ViewMode::TwoD;
            const char* id = two_d ? "RigidBody2D" : "RigidBody";
            if (!add_component(e, id)) add_component(e, two_d ? "Collider2D" : "Collider");
            show_panel(Panel::Inspector);
            notify("Added physics in the Inspector. Press Play and watch it fall");
        }
        break;
    }
    case GuideStep::Play:
        if (play_state_ != PlayState::Playing) play();
        break;
    case GuideStep::Save:
        if (!editing) stop();
        if (scene_path_.empty()) show_save_as_ = true;
        else if (auto st = save_scene(); !st.ok()) notify(st.error().message, true);
        break;
    case GuideStep::Export:
        if (!editing) stop();
        open_export_dialog();
        break;
    case GuideStep::AddBehaviour: {
        if (!editing) stop();
        Entity e = selected();
        if (e.is_null() || !scene_->world().get<Transform>(e)) {
            e = create_entity(starter);
            if (e.is_null()) return;
            select(e);
        }
        if (add_component(e, "Patrol")) {
            show_panel(Panel::Inspector);
            notify("Added Patrol. Press Play and it walks back and forth; change Offset and Speed in the Inspector");
        } else {
            notify("It already has Patrol. Try another one from Add Component > Behaviours");
            complete_guide_step(GuideStep::AddBehaviour);
        }
        break;
    }
    case GuideStep::Count:
        break;
    }
}

void Editor::draw_getting_started() {
    if (!show_getting_started_) return;
    ImGui::SetNextWindowSize(ImVec2(380, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Getting Started", &show_getting_started_)) {
        ImGui::End();
        return;
    }
    if (lesson_ != Lesson::None) {
        draw_lesson();
        ImGui::End();
        return;
    }
    const std::size_t total = static_cast<std::size_t>(GuideStep::Count);
    const std::size_t done = guide_done_count();
    kit::heading("Your first game", tk::kTypeTitle);
    kit::subtitle("Seven small steps. Each one ticks itself off when you do it, or press the button to let the "
                  "Studio do it for you.");
    ImGui::Dummy(ImVec2(0, tk::kSpace2));
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, done == total ? tk::kSuccess : tk::kAccent);
    ImGui::ProgressBar(static_cast<float>(done) / static_cast<float>(total), ImVec2(-1, 0),
                       std::format("{} of {} done", done, total).c_str());
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    draw_lesson_picker();

    bool next_marked = false;
    for (std::size_t i = 0; i < total; ++i) {
        const GuideStep step = kStepOrder[i];
        const auto idx = static_cast<std::size_t>(step);
        const bool ok = guide_done(step);
        const bool next = !ok && !next_marked;
        if (next) next_marked = true;
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float line = ImGui::GetTextLineHeight();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::BeginGroup();
        ImGui::Dummy(ImVec2(0, tk::kSpace2));
        ImGui::Indent(tk::kSpace3);
        // Number or tick in a circle.
        const ImVec2 c(ImGui::GetCursorScreenPos().x + line * 0.6f, ImGui::GetCursorScreenPos().y + line * 0.5f);
        if (ok) {
            dl->AddCircleFilled(c, line * 0.6f, ImGui::GetColorU32(tk::kSuccess));
            kit::draw_icon(dl, kit::Icon::Check, ImVec2(c.x - line * 0.4f, c.y - line * 0.4f), line * 0.8f,
                           ImGui::GetColorU32(tk::kSurfaceBase));
        } else {
            dl->AddCircle(c, line * 0.6f, ImGui::GetColorU32(next ? tk::kAccent : tk::kTextDisabled), 0, 1.5f);
            const std::string n = std::to_string(i + 1);
            const ImVec2 ts = ImGui::CalcTextSize(n.c_str());
            dl->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f),
                        ImGui::GetColorU32(next ? tk::kAccent : tk::kTextMuted), n.c_str());
        }
        ImGui::Dummy(ImVec2(line * 1.2f, line));
        ImGui::SameLine(0, tk::kSpace3);
        ImGui::BeginGroup();
        ImGui::PushFont(kit::bold_font(), 0.0f);
        ImGui::TextColored(ok ? tk::kTextMuted : tk::kText, "%s", guide_step_title(step));
        ImGui::PopFont();
        if (!ok) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w - line * 2.4f - tk::kSpace5);
            const bool two_d = scene_ && runtime::scene_view_mode(*scene_) == runtime::ViewMode::TwoD;
            const char* how = kStepHow[idx];
            const char* action = kStepAction[idx];
            if (two_d && step == GuideStep::AddObject) {
                how = "Use Entity > Sprite, the + Add button in the Hierarchy, or drag an image from Assets into the viewport.";
                action = "Add a sprite for me";
            }
            ImGui::TextColored(tk::kTextMuted, "%s", with_current_keys(how, shortcuts_).c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, tk::kSpace1));
            if (kit::icon_text_button(action, kit::Icon::Rocket, next, project_.has_value())) run_guide_step(step);
        } else {
            ImGui::TextColored(tk::kSuccess, "Done");
        }
        ImGui::EndGroup();
        ImGui::Unindent(tk::kSpace3);
        ImGui::Dummy(ImVec2(0, tk::kSpace2));
        ImGui::EndGroup();
        const ImVec2 q(p.x + w, ImGui::GetItemRectMax().y);
        dl->AddRect(p, q, ImGui::GetColorU32(next ? tk::kAccentSoft : tk::kBorder), tk::kRadiusLarge, next ? 1.5f : 1.0f);
        ImGui::Dummy(ImVec2(0, tk::kSpace2));
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    if (kit::icon_text_button("Open Help", kit::Icon::Help)) open_help();
    ImGui::SameLine();
    if (ImGui::Button(done == total ? "Close checklist" : "Hide checklist")) dismiss_guide();
    kit::tooltip("Bring it back any time with Help > Getting Started");
    ImGui::End();
}

// ---- Help ------------------------------------------------------------------------------------------

void Editor::open_help(std::string_view topic, std::string_view query) {
    help_topic_ = std::string(topic);
    help_query_ = std::string(query);
    help_focus_ = 2;
    help_place_ = 3; // a centred floating window: readable however narrow the docked columns are
    show_panel(Panel::Help);
}

void Editor::draw_help() {
    if (!show_help_) {
        help_was_open_ = false;
        return;
    }
    if (!help_was_open_) help_place_ = 3; // opened from any menu: centre it (held while docking settles)
    help_was_open_ = true;
    if (help_place_ > 0) {
        --help_place_;
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const ImVec2 size(std::min(860.0f * ui_scale_, vp->WorkSize.x * 0.85f),
                          std::min(600.0f * ui_scale_, vp->WorkSize.y * 0.85f));
        ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowFocus();
    }
    if (!ImGui::Begin("Help", &show_help_)) {
        ImGui::End();
        return;
    }
    // Side by side when there is room, otherwise the topic list sits above the text.
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool stacked = avail.x < 560.0f * ui_scale_;
    const float list_w = stacked ? 0.0f : std::max(220.0f * ui_scale_, avail.x * 0.34f);
    ImGui::BeginChild("##helplist", ImVec2(list_w, stacked ? avail.y * 0.4f : 0.0f), ImGuiChildFlags_Borders);
    if (help_focus_ > 0) {
        --help_focus_;
        if (help_focus_ == 0) ImGui::SetKeyboardFocusHere();
    }
    kit::search_input("##helpsearch", "Search help", help_query_);
    ImGui::Dummy(ImVec2(0, tk::kSpace2));
    const auto hits = find_help_topics(help_query_);
    if (hits.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(tk::kTextMuted, "No topic matches \"%s\". Try fewer words, or search the commands with %s.",
                           help_query_.c_str(), shortcut_keys_text(shortcuts_, std::array{ShortcutAction::CommandPalette}).c_str());
        ImGui::PopTextWrapPos();
    }
    std::string_view category;
    for (const HelpTopic* t : hits) {
        if (help_query_.empty() && category != t->category) {
            category = t->category;
            ImGui::Dummy(ImVec2(0, tk::kSpace1));
            ImGui::TextColored(tk::kTextDisabled, "%s", t->category);
        }
        if (ImGui::Selectable(t->title, help_topic_ == t->title)) help_topic_ = t->title;
    }
    ImGui::Dummy(ImVec2(0, tk::kSpace2));
    ImGui::TextColored(tk::kTextDisabled, "Reference");
    if (ImGui::Selectable("Keyboard shortcuts", help_topic_ == "Keyboard shortcuts")) help_topic_ = "Keyboard shortcuts";
    ImGui::EndChild();
    if (!stacked) ImGui::SameLine();
    ImGui::BeginChild("##helpbody", ImVec2(0, 0), ImGuiChildFlags_None);
    const HelpTopic* shown = nullptr;
    for (const HelpTopic& t : kTopics)
        if (help_topic_ == t.title) shown = &t;
    if (!shown && help_topic_ != "Keyboard shortcuts") shown = hits.empty() ? &kTopics[0] : hits.front();
    if (shown) {
        ImGui::TextColored(tk::kTextMuted, "%s", shown->category);
        kit::heading(shown->title, tk::kTypeTitle);
        ImGui::Dummy(ImVec2(0, tk::kSpace3));
        draw_body(with_current_keys(shown->body, shortcuts_).c_str());
    } else {
        kit::heading("Keyboard shortcuts", tk::kTypeTitle);
        ImGui::Dummy(ImVec2(0, tk::kSpace3));
        if (ImGui::BeginTable("##keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
            ImGui::TableSetupColumn("Keys", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 13.0f);
            ImGui::TableSetupColumn("Action");
            for (const HelpShortcut& k : kShortcuts) {
                const std::string keys = k.fixed ? std::string(k.fixed)
                                                 : shortcut_keys_text(shortcuts_, std::span(k.actions, k.count));
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(tk::kAccent, "%s", keys.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(k.what);
            }
            ImGui::EndTable();
        }
    }
    ImGui::Dummy(ImVec2(0, tk::kSpace5));
    ImGui::Separator();
    ImGui::TextColored(tk::kTextMuted, "More: docs/USER_GUIDE.md in the Gamut folder covers every system in depth.");
    ImGui::EndChild();
    ImGui::End();
}

void Editor::draw_help_menu_items() {
    if (ImGui::MenuItem("Getting Started", nullptr, show_getting_started_)) show_panel(Panel::GettingStarted);
    kit::tooltip("A seven-step checklist from an empty scene to an exported game");
    if (ImGui::MenuItem("Help Topics", shortcuts_.label(ShortcutAction::Help).c_str())) open_help();
    if (ImGui::MenuItem("Keyboard Shortcuts")) open_help("Keyboard shortcuts");
    if (ImGui::MenuItem("Restart Getting Started", nullptr, false, guide_done_ != 0 || guide_dismissed_)) reset_guide();
}

// ---- Undo History ----------------------------------------------------------------------------------

bool Editor::undo_to(std::ptrdiff_t index) {
    if (play_state_ != PlayState::Editing) return false;
    const auto size = static_cast<std::ptrdiff_t>(undo_.size());
    if (index < -1 || index >= size) return false;
    const auto target = static_cast<std::size_t>(index + 1);
    while (undo_.position() > target && undo_.can_undo()) undo();
    while (undo_.position() < target && undo_.can_redo()) redo();
    return undo_.position() == target;
}

void Editor::draw_history() {
    if (!show_history_) return;
    ImGui::SetNextWindowSize(ImVec2(320, 420), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Undo History", &show_history_)) {
        ImGui::End();
        return;
    }
    const bool editing = play_state_ == PlayState::Editing;
    if (!editing) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(tk::kWarning, "Playing: changes made now are thrown away on Stop, so they are not listed.");
        ImGui::PopTextWrapPos();
    }
    // The open material's own history (ADR-1626), above the scene's.
    if (const MaterialHistory mh = material_history(); !mh.steps.empty()) {
        kit::heading(("Material Editor: " + mh.material).c_str());
        ImGui::TextColored(tk::kTextMuted, "Ctrl+Z in the Material Editor steps through these.");
        const float rows = static_cast<float>(std::min<std::size_t>(mh.steps.size() + 1, 8));
        ImGui::BeginChild("##mat_history", ImVec2(0, rows * ImGui::GetTextLineHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y * 2),
                          ImGuiChildFlags_Borders);
        if (ImGui::Selectable("Opened material", mh.position == 0, editing ? 0 : ImGuiSelectableFlags_Disabled)) (void)material_undo_to(-1);
        for (std::size_t i = 0; i < mh.steps.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const bool undone = i >= mh.position;
            if (undone) ImGui::PushStyleColor(ImGuiCol_Text, tk::kTextDisabled);
            if (ImGui::Selectable(mh.steps[i].c_str(), mh.position == i + 1, editing ? 0 : ImGuiSelectableFlags_Disabled))
                (void)material_undo_to(static_cast<std::ptrdiff_t>(i));
            if (undone) {
                ImGui::PopStyleColor();
                kit::tooltip("Undone - click to redo up to here");
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0, tk::kSpace2));
        kit::heading("Scene");
    }
    if (undo_.size() == 0) {
        kit::empty_state(kit::Icon::Undo, "No changes yet", "Every change you make to the scene shows up here. Click a "
                                                             "line to go back to that moment.");
        ImGui::End();
        return;
    }
    ImGui::TextColored(tk::kTextMuted, "Click a line to go back to that moment.");
    ImGui::BeginChild("##history", ImVec2(0, 0), ImGuiChildFlags_Borders);
    const std::size_t pos = undo_.position();
    if (ImGui::Selectable("Opened scene", pos == 0, editing ? 0 : ImGuiSelectableFlags_Disabled)) (void)undo_to(-1);
    const auto& cmds = undo_.commands();
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const bool undone = i >= pos;
        if (undone) ImGui::PushStyleColor(ImGuiCol_Text, tk::kTextDisabled);
        if (ImGui::Selectable(cmds[i].label.c_str(), pos == i + 1, editing ? 0 : ImGuiSelectableFlags_Disabled))
            (void)undo_to(static_cast<std::ptrdiff_t>(i));
        if (undone) {
            ImGui::PopStyleColor();
            kit::tooltip("Undone - click to redo up to here");
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- Project Settings ------------------------------------------------------------------------------

void Editor::draw_project_settings() {
    if (!show_project_settings_ || !project_) return;
    ImGui::SetNextWindowSize(ImVec2(460, 440), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Project Settings", &show_project_settings_)) {
        ImGui::End();
        return;
    }
    project::ProjectSettings& s = project_->settings();
    bool changed = false;
    const float label_w = ImGui::GetFontSize() * 9.0f;
    const auto row = [&](const char* label, const char* hint) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        if (hint) kit::tooltip(hint);
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1);
    };
    kit::heading("Game");
    row("Name", "Shown in the window title and used for the exported game");
    ImGui::InputText("##name", &s.name);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    row("First scene", "The scene the game starts in");
    if (ImGui::BeginCombo("##startup", s.startup_scene.c_str())) {
        for (const std::string& sc : project_->scenes())
            if (ImGui::Selectable(sc.c_str(), sc == s.startup_scene)) {
                s.startup_scene = sc;
                changed = true;
            }
        ImGui::EndCombo();
    }
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    kit::heading("Window");
    row("Width", "Window width of the game in pixels");
    ImGui::InputInt("##w", &s.window_width, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    row("Height", "Window height of the game in pixels");
    ImGui::InputInt("##h", &s.window_height, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    s.window_width = std::clamp(s.window_width, 320, 7680);
    s.window_height = std::clamp(s.window_height, 240, 4320);
    row("Vertical sync", "Limits the frame rate to the screen's refresh rate (no tearing)");
    changed |= ImGui::Checkbox("##vsync", &s.vsync);
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    kit::heading("Performance");
    row("Quality", "Low runs on weak computers and phones, Ultra looks best");
    static constexpr render::QualityTier kTiers[] = {render::QualityTier::Low, render::QualityTier::Medium,
                                                     render::QualityTier::High, render::QualityTier::Ultra};
    const std::string current = quality_label();
    if (ImGui::BeginCombo("##quality", current.c_str())) {
        if (ImGui::Selectable("Auto", quality_auto_) && !quality_auto_)
            if (auto st = set_quality_auto(); !st.ok()) notify("could not save quality: " + st.error().message, true);
        for (auto t : kTiers) {
            const std::string n(render::quality_tier_label(t));
            if (ImGui::Selectable(n.c_str(), !quality_auto_ && t == quality_))
                if (auto st = set_quality(t); !st.ok()) notify("could not save quality: " + st.error().message, true);
        }
        ImGui::EndCombo();
    }
    row("Target frame rate", "0 = off. Otherwise the game lowers its resolution to hold this frame rate");
    ImGui::InputInt("##fps", &s.target_fps, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    s.target_fps = std::clamp(s.target_fps, 0, 360);
    row("Phone frame rate", "Frame-rate target on phones and tablets");
    ImGui::InputInt("##mfps", &s.mobile_target_fps, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    s.mobile_target_fps = std::clamp(s.mobile_target_fps, 15, 240);
    row("Background frame rate", "0 = off. Frame-rate cap while the game window is not focused; a minimised window stops drawing");
    ImGui::InputInt("##bfps", &s.background_fps, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    s.background_fps = std::clamp(s.background_fps, 0, 240);
    row("Texture budget (MB)", "0 = none. An export that ships more cooked textures and models than this stops and lists the largest (ADR-2499)");
    ImGui::InputDouble("##texbudget", &s.texture_budget_mb, 0.0, 0.0, "%.1f");
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    if (!(s.texture_budget_mb >= 0.0)) s.texture_budget_mb = 0.0; // also catches NaN
    s.texture_budget_mb = std::min(s.texture_budget_mb, 1048576.0);
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    kit::heading("Physics");
    changed |= draw_physics_layer_settings(s);
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    kit::heading("Multiplayer");
    changed |= draw_network_settings(s);
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    kit::heading("Controls");
    if (kit::icon_text_button("Edit keys and buttons...", kit::Icon::Gear)) show_panel(Panel::InputActions);
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    ImGui::TextColored(tk::kTextMuted, "Changes are saved to gamut.project right away.");
    if (changed) {
        if (s.name.empty()) s.name = "Untitled";
        if (auto st = project_->save(); !st.ok()) notify("could not save project settings: " + st.error().message, true);
        else notify("Project settings saved");
        update_title();
    }
    ImGui::End();
}


void Editor::set_redraw_mode(RedrawMode mode) {
    if (mode == RedrawMode::Count || mode == redraw_mode_) return;
    redraw_mode_ = mode;
    save_preferences();
}

const char* Editor::continuous_frame_reason() const {
    if (play_state_ == PlayState::Playing || !play_clients_.empty()) return "playing";
    if (effect_preview_system_ && !effect_preview_emitters_.empty() && !effect_preview_paused_) return "effect preview";
    if (anim_backup_.has_value() && !anim_preview_paused_) return "animation preview";
    if (seq_playing_) return "sequencer";
    if (gpu_capture_wait_ > 0) return "GPU capture"; // RenderDoc records a presented frame (ADR-0979)
    if (imports_ && imports_->progress().busy()) return "importing";
    if (checking_project() || baking_lighting() || exporting() || creating_bundle() || video_exporting()) return "background task";
    if (reference_viewer_busy()) return "reading references"; // ADR-1536
    if (asset_store_ && asset_store_->installing()) return "asset store install";
    if (recording() || replaying()) return "input recording";
    if (show_profiler_ && !profiler_paused()) return "profiler";
    if (startup_frames_left_ > 0) return "startup";
    if (gizmo_active_.has_value() || tile_stroke_.active || terrain_stroke_.active) return "gizmo or brush";
    if (ImGui::GetCurrentContext()) {
        const ImGuiIO& io = ImGui::GetIO();
        for (const bool down : io.MouseDown)
            if (down) return "mouse button held";
        // A held key (flying the camera with WASD) sends no events between OS key repeats.
        for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k)
            if (ImGui::IsKeyDown(static_cast<ImGuiKey>(k))) return ImGui::GetKeyName(static_cast<ImGuiKey>(k));
    }
    return nullptr;
}

bool Editor::wants_continuous_frames() const { return continuous_frame_reason() != nullptr; }

bool Editor::draw_network_settings(project::ProjectSettings& s) {
    // Replication settings (ADR-0506), used by Play as host, `gamut serve` and exported hosts.
    bool changed = false;
    auto& n = s.network;
    const float label_w = ImGui::GetFontSize() * 9.0f;
    const auto row = [&](const char* label, const char* hint) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        kit::tooltip(hint);
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1);
    };
    row("Snapshot rate", "Position updates per second sent to each player (1-120). Higher is smoother and costs more bandwidth");
    ImGui::DragFloat("##snaprate", &n.snapshot_rate, 0.5f, 1.0f, 120.0f, "%.0f per second", ImGuiSliderFlags_AlwaysClamp);
    changed |= ImGui::IsItemDeactivatedAfterEdit();
    row("Snapshot size", "Largest position update packet in bytes (200-60000). Entities that do not fit wait for the next one, most important first");
    ImGui::DragInt("##snapbudget", &n.snapshot_budget, 10.0f, 200, 60000, "%d bytes", ImGuiSliderFlags_AlwaysClamp);
    changed |= ImGui::IsItemDeactivatedAfterEdit();
    row("Bandwidth per player", "Most the server sends each player, in kilobits per second. 0 = no cap. 64-256 suits phones and slow links");
    ImGui::DragFloat("##kbps", &n.client_bandwidth_kbps, 1.0f, 0.0f, 100000.0f, n.client_bandwidth_kbps > 0 ? "%.0f kbit/s" : "unlimited",
                     ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        if (n.client_bandwidth_kbps > 0 && n.client_bandwidth_kbps < 8) n.client_bandwidth_kbps = 8;
        changed = true;
    }
    row("Priority distance", "0 = off. Otherwise objects this many metres from a player get half the updates of objects next to it");
    ImGui::DragFloat("##prio", &n.priority_distance, 0.5f, 0.0f, 100000.0f, n.priority_distance > 0 ? "%.1f m" : "off", ImGuiSliderFlags_AlwaysClamp);
    changed |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::TextColored(tk::kTextMuted, "Relevancy radius and priority per object are on each Network Identity.");
    return changed;
}

bool Editor::draw_physics_layer_settings(project::ProjectSettings& s) {
    bool changed = false;
    if (ImGui::TreeNode("Collision layers")) {
        kit::tooltip("Give layers names so colliders pick \"Enemies\" instead of a number");
        if (layer_name_edit_.size() != project::kPhysicsLayers)
            layer_name_edit_.assign(s.physics_layer_names.begin(), s.physics_layer_names.end());
        for (int i = 0; i < project::kPhysicsLayers; ++i) {
            ImGui::PushID(i);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%2d", i);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-1);
            auto& buf = layer_name_edit_[static_cast<std::size_t>(i)];
            ImGui::InputTextWithHint("##name", "(unnamed)", &buf);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                if (auto st = project::validate_physics_layer_name(s, i, buf); !st) {
                    notify("Layer " + std::to_string(i) + ": " + st.error().message, true);
                    buf = s.physics_layer_names[static_cast<std::size_t>(i)];
                } else if (buf != s.physics_layer_names[static_cast<std::size_t>(i)]) {
                    s.physics_layer_names[static_cast<std::size_t>(i)] = buf;
                    changed = true;
                }
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    if (ImGui::TreeNode("Collision matrix")) {
        kit::tooltip("Which layers touch each other. Applies on top of each collider's own mask, in 3D and 2D");
        // Only named layers (and layer 0) are listed, like Unity's matrix; "Show all" lists 16.
        ImGui::Checkbox("Show unnamed layers", &layer_matrix_all_);
        std::vector<int> rows;
        for (int i = 0; i < project::kPhysicsLayers; ++i)
            if (layer_matrix_all_ || i == 0 || !s.physics_layer_names[static_cast<std::size_t>(i)].empty()) rows.push_back(i);
        const int n = static_cast<int>(rows.size());
        if (ImGui::BeginTable("##matrix", n + 1, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX)) {
            ImGui::TableSetupColumn("##rows");
            for (int c = 0; c < n; ++c) ImGui::TableSetupColumn(std::to_string(rows[static_cast<std::size_t>(c)]).c_str());
            ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
            ImGui::TableNextColumn();
            for (int c = 0; c < n; ++c) {
                ImGui::TableNextColumn();
                const int layer = rows[static_cast<std::size_t>(c)];
                ImGui::TextUnformatted(std::to_string(layer).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", project::physics_layer_label(s, layer).c_str());
            }
            // Upper triangle only: the matrix is symmetric.
            for (int r = 0; r < n; ++r) {
                const int a = rows[static_cast<std::size_t>(r)];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(project::physics_layer_label(s, a).c_str());
                for (int c = 0; c < n; ++c) {
                    ImGui::TableNextColumn();
                    const int b = rows[static_cast<std::size_t>(c)];
                    if (c < r) continue;
                    bool on = project::physics_layers_collide(s, a, b);
                    ImGui::PushID(a * project::kPhysicsLayers + b);
                    if (ImGui::Checkbox("##c", &on)) {
                        project::set_physics_layers_collide(s, a, b, on);
                        changed = true;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s and %s %s", project::physics_layer_label(s, a).c_str(),
                                          project::physics_layer_label(s, b).c_str(), on ? "collide" : "pass through each other");
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        ImGui::TextColored(tk::kTextMuted, "Takes effect the next time you press Play.");
        ImGui::TreePop();
    }
    if (changed) layer_name_edit_.clear();
    return changed;
}

} // namespace gamut::editor
