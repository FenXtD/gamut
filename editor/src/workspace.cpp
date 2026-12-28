// SPDX-License-Identifier: Apache-2.0
// Studio workspace: the Window menu (every panel can be reopened from it), layout presets and
// the docking layouts behind them.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/log.hpp"
#include "gamut/project/project.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <format>
#include <initializer_list>

namespace gamut::editor {

namespace {

// ImGui window names. Titles that change at run time use a "###" id so docking still finds them.
const char* window_id(Panel p) noexcept {
    switch (p) {
    case Panel::Viewport:
        return "Viewport";
    case Panel::Hierarchy:
        return "Hierarchy";
    case Panel::Inspector:
        return "Inspector";
    case Panel::Assets:
        return "Assets";
    case Panel::Console:
        return "Console";
    case Panel::Problems:
        return "###Problems";
    case Panel::Animation:
        return "Animation";
    case Panel::Sequencer:
        return "Sequencer";
    case Panel::GraphEditor:
        return "###GraphEditor";
    case Panel::MaterialEditor:
        return "Material Editor";
    case Panel::TilePalette:
        return "Tile Palette";
    case Panel::TerrainTools:
        return "Terrain Tools";
    case Panel::AiDebugger:
        return "AI Debugger";
    case Panel::Network:
        return "Network";
    case Panel::Profiler:
        return "Profiler";
    case Panel::InputActions:
        return "Input Actions";
    case Panel::GettingStarted:
        return "Getting Started";
    case Panel::Help:
        return "Help";
    case Panel::ProjectSettings:
        return "Project Settings";
    case Panel::History:
        return "Undo History";
    case Panel::ScriptDebugger:
        return "Script Debugger";
    case Panel::AssetStore:
        return "Asset Store";
    case Panel::BehaviorTreeEditor:
        return "###BehaviourTree";
    case Panel::ImportQueue:
        return "Import Queue";
    case Panel::Plugins:
        return "Plugins";
    case Panel::UiEditor:
        return "UI Editor";
    case Panel::Place:
        return "Place";
    case Panel::Systems:
        return "Systems";
    case Panel::Environment:
        return "Environment";
    case Panel::CharacterCreator:
        return "Character Creator";
    case Panel::AudioMixer:
        return "Audio Mixer";
    case Panel::World:
        return "World";
    case Panel::StringTables:
        return "String Tables";
    case Panel::Hair:
        return "Hair";
    case Panel::Face:
        return "Face";
    case Panel::Navigation:
        return "Navigation";
    case Panel::Physics:
        return "Physics";
    case Panel::Gameplay:
        return "Gameplay";
    case Panel::VersionControl:
        return "Version Control";
    case Panel::FrameDebugger:
        return "Frame Debugger";
    case Panel::TestRunner:
        return "Test Runner";
    case Panel::ScriptEditor:
        return "Script Editor";
    case Panel::FindInFiles:
        return "Find in Files";
    case Panel::AssetAudit:
        return "Asset Audit";
    case Panel::ReferenceViewer:
        return "Reference Viewer";
    case Panel::DataTableEditor:
        return "Data Table Editor";
    case Panel::CurveEditor:
        return "Curve Editor";
    case Panel::Embodiment:
        return "Embodiment";
    case Panel::Count:
        break;
    }
    return "";
}

const char* panel_hint(Panel p) noexcept {
    switch (p) {
    case Panel::Viewport:
        return "The scene you are editing; also where Play runs";
    case Panel::Hierarchy:
        return "Every object in the scene, as a tree";
    case Panel::Inspector:
        return "Settings of the selected object";
    case Panel::Assets:
        return "Models, images, sounds, scripts and scenes in this project";
    case Panel::Console:
        return "Messages, warnings and errors";
    case Panel::Problems:
        return "Mistakes found in scenes, scripts and assets, with a way to jump to each";
    case Panel::Animation:
        return "Clips and state machine of the selected animated object";
    case Panel::Sequencer:
        return "Timeline for cutscenes and scripted moments";
    case Panel::GraphEditor:
        return "Visual scripts and material graphs, without code";
    case Panel::MaterialEditor:
        return "Colours and surface of the selected object's material";
    case Panel::TilePalette:
        return "Paint tiles on the selected tilemap";
    case Panel::TerrainTools:
        return "Sculpt and paint the selected terrain";
    case Panel::AiDebugger:
        return "What each AI character is thinking while playing";
    case Panel::Network:
        return "Multiplayer host and client settings";
    case Panel::Profiler:
        return "Frame time, slowest systems and memory";
    case Panel::InputActions:
        return "Keys and buttons mapped to game actions";
    case Panel::GettingStarted:
        return "Seven steps from an empty scene to an exported game";
    case Panel::Help:
        return "How-tos in plain words, with search";
    case Panel::ProjectSettings:
        return "Game name, first scene, window size and quality";
    case Panel::History:
        return "Every change to the scene; click one to go back to it";
    case Panel::ScriptDebugger:
        return "Breakpoints, stepping, call stack and variables of running scripts";
    case Panel::AssetStore:
        return "Free models, materials, skies and sounds from Poly Haven, ambientCG, Smithsonian, Sketchfab and more, with their licences";
    case Panel::BehaviorTreeEditor:
        return "Build AI decisions as a tree of nodes, and watch them run during Play";
    case Panel::ImportQueue:
        return "Background imports: progress, errors per file, cancel and retry";
    case Panel::Plugins:
        return "Native plugins in this project: load state, errors, Studio commands, enable and reload";
    case Panel::UiEditor:
        return "Lay out HUDs and menus: drag, resize, anchor and preview them on different screens";
    case Panel::Place:
        return "Everything you can put in a scene, as tiles: shapes, lights, characters, effects, terrain and ready-made game parts";
    case Panel::Systems:
        return "Every engine system, what it does, whether this scene uses it and where to set it up";
    case Panel::Environment:
        return "Sky, sun, fog, post-processing, graphics quality and lighting bakes for the whole scene";
    case Panel::CharacterCreator:
        return "Make a rigged human (MIMIC) with sliders, then place it as a playable character";
    case Panel::AudioMixer:
        return "Buses, volumes, mute and solo, and every sound source in the scene";
    case Panel::World:
        return "Large worlds: streaming sources, partition cells, cities and traffic";
    case Panel::FrameDebugger:
        return "Every render pass of the last frame, the textures it reads and writes, and what a pass drew";
    case Panel::VersionControl:
        return "Changed files, what changed in each scene, commit and pull (git), and scene merging";
    case Panel::ScriptEditor:
        return "Edit scripts and shaders inside Studio: errors while you type, autocomplete for the engine API, breakpoints and hot reload on save";
    case Panel::DataTableEditor:
        return "Edit data tables (.vtable) as a grid of typed cells that scripts read by key";
    case Panel::Embodiment:
        return "Balance of embodied characters during Play: how they stand, step and fall, the strength left in each joint, and pushes and injuries to try";
    case Panel::CurveEditor:
        return "Shape curve assets (.vcurve): drag keys and tangents, pick presets and wrap modes; scripts sample them with curve.eval";
    case Panel::ReferenceViewer:
        return "A graph of the files that use an asset and the assets it uses; double-click a file to centre on it";
    case Panel::AssetAudit:
        return "What every asset adds to the exported game, largest first, by kind, and which assets nothing uses";
    case Panel::FindInFiles:
        return "Search every script, scene, prefab and text file of the project, jump to a match, and replace in all of them";
    case Panel::TestRunner:
        return "Run the project's tests (Luau test cases and recorded sessions) and jump to failures";
    case Panel::Gameplay:
        return "Game rules (score, lives, time), tags and attributes such as health, with effects to try during Play";
    case Panel::Physics:
        return "What collides and falls: bodies, colliders, triggers and joints, one-click physics for the selection and problems";
    case Panel::Navigation:
        return "Where AI characters can walk: the navmesh, its agent size, test paths and every agent";
    case Panel::Face:
        return "Emotions, reactions, eyes and lip sync of the selected character, previewed live";
    case Panel::Hair:
        return "Strand hair, brows, lashes, beards and fur on the selected character: looks, colours, motion and cost";
    case Panel::StringTables:
        return "Every text of the game in every language, side by side: translate, add keys and languages, see what is missing";
    case Panel::Count:
        break;
    }
    return "";
}

const char* layout_hint(Layout l) noexcept {
    switch (l) {
    case Layout::Default:
        return "Scene, objects, settings and assets - the usual starting point";
    case Layout::LevelDesign:
        return "A large viewport for building levels";
    case Layout::Animation:
        return "Animation and Sequencer under the viewport";
    case Layout::Scripting:
        return "Graph Editor in the middle, Console below";
    case Layout::Debugging:
        return "Profiler, Console, Network and AI Debugger together";
    case Layout::Art:
        return "Materials, sky, lighting and assets around a large viewport";
    case Layout::Characters:
        return "Character Creator, Animation and the Inspector";
    case Layout::Audio:
        return "Audio Mixer and sound settings beside the scene";
    case Layout::Interface:
        return "UI Editor in the middle for HUDs and menus";
    case Layout::Count:
        break;
    }
    return "";
}

constexpr int kCoreCount = 6; // Viewport .. Problems: the panels every layout shows

} // namespace

const char* panel_title(Panel p) noexcept {
    switch (p) {
    case Panel::GraphEditor:
        return "Graph Editor";
    case Panel::BehaviorTreeEditor:
        return "Behaviour Tree Editor";
    case Panel::Problems:
        return "Problems";
    default:
        return window_id(p);
    }
}

const char* layout_name(Layout l) noexcept {
    switch (l) {
    case Layout::Default:
        return "Default";
    case Layout::LevelDesign:
        return "Level Design";
    case Layout::Animation:
        return "Animation";
    case Layout::Scripting:
        return "Scripting";
    case Layout::Debugging:
        return "Debugging";
    case Layout::Art:
        return "Art";
    case Layout::Characters:
        return "Characters";
    case Layout::Audio:
        return "Audio";
    case Layout::Interface:
        return "Interface";
    case Layout::Count:
        break;
    }
    return "";
}

bool* Editor::panel_flag(Panel p) noexcept {
    const int i = static_cast<int>(p);
    if (i < kCoreCount) return &core_open_[i];
    switch (p) {
    case Panel::Animation:
        return &show_animation_;
    case Panel::Sequencer:
        return &show_sequencer_;
    case Panel::GraphEditor:
        return &show_graph_editor_;
    case Panel::MaterialEditor:
        return &show_material_editor_;
    case Panel::TilePalette:
        return &show_tile_palette_;
    case Panel::TerrainTools:
        return &show_terrain_tools_;
    case Panel::AiDebugger:
        return &show_ai_;
    case Panel::Network:
        return &show_network_;
    case Panel::Profiler:
        return &show_profiler_;
    case Panel::InputActions:
        return &show_input_actions_;
    case Panel::GettingStarted:
        return &show_getting_started_;
    case Panel::Help:
        return &show_help_;
    case Panel::ProjectSettings:
        return &show_project_settings_;
    case Panel::History:
        return &show_history_;
    case Panel::ScriptDebugger:
        return &show_script_debugger_;
    case Panel::AssetStore:
        return &show_asset_store_;
    case Panel::BehaviorTreeEditor:
        return &show_bt_editor_;
    case Panel::ImportQueue:
        return &show_import_queue_;
    case Panel::Plugins:
        return &show_plugins_;
    case Panel::UiEditor:
        return &show_ui_editor_;
    case Panel::Place:
        return &show_place_;
    case Panel::Systems:
        return &show_systems_;
    case Panel::Environment:
        return &show_environment_;
    case Panel::CharacterCreator:
        return &show_character_creator_;
    case Panel::AudioMixer:
        return &show_audio_mixer_;
    case Panel::World:
        return &show_world_panel_;
    case Panel::StringTables:
        return &show_string_tables_;
    case Panel::Hair:
        return &show_hair_;
    case Panel::Face:
        return &show_face_;
    case Panel::Navigation:
        return &show_navigation_;
    case Panel::Physics:
        return &show_physics_;
    case Panel::Gameplay:
        return &show_gameplay_;
    case Panel::VersionControl:
        return &show_version_control_;
    case Panel::FrameDebugger:
        return &show_frame_debugger_;
    case Panel::TestRunner:
        return &show_test_runner_;
    case Panel::ScriptEditor:
        return &show_script_editor_;
    case Panel::FindInFiles:
        return &show_find_in_files_;
    case Panel::AssetAudit:
        return &show_asset_audit_;
    case Panel::ReferenceViewer:
        return &show_reference_viewer_;
    case Panel::DataTableEditor:
        return &show_data_table_;
    case Panel::CurveEditor:
        return &show_curve_editor_;
    case Panel::Embodiment:
        return &show_embodiment_;
    default:
        return nullptr;
    }
}

bool Editor::panel_open(Panel p) const noexcept {
    if (p == Panel::Viewport) return true; // the viewport cannot be closed
    const bool* flag = const_cast<Editor*>(this)->panel_flag(p);
    return flag && *flag;
}

void Editor::set_panel_open(Panel p, bool open) noexcept {
    if (p == Panel::Viewport) return;
    if (p == Panel::Profiler) {
        set_show_profiler(open);
        return;
    }
    if (bool* flag = panel_flag(p)) *flag = open;
}

std::uint64_t Editor::open_panels() const noexcept {
    std::uint64_t mask = 0;
    for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
        if (panel_open(static_cast<Panel>(i))) mask |= std::uint64_t{1} << i;
    return mask;
}

void Editor::set_open_panels(std::uint64_t mask) noexcept {
    for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
        set_panel_open(static_cast<Panel>(i), (mask >> i) & 1u);
}

// Panel visibility and the layout preset survive restarts; the dock positions themselves are in
// editor_layout.ini. Only a project workspace counts: the start screen shows no panels.
void Editor::save_workspace_if_changed() {
    if (!project_) return;
    const std::uint64_t mask = open_panels();
    if (mask == saved_panels_ && !recent_scenes_dirty_) return;
    const bool panels_changed = mask != saved_panels_;
    saved_panels_ = mask; // save_preferences writes saved_panels_, so update it first
    if (panels_changed) save_preferences();
    recent_scenes_dirty_ = false;
    save_project_workspace();
}

namespace {
fs::Path workspace_file(const project::Project& p) { return p.root() / ".gamut" / "workspace.json"; }
constexpr std::size_t kMaxRecentScenes = 10;
} // namespace

void Editor::save_project_workspace() const {
    if (!project_) return;
    json::Value doc = json::Value::object();
    doc.set("version", 1.0);
    doc.set("layout", layout_name(layout_));
    json::Value open = json::Value::array();
    const std::uint64_t mask = open_panels();
    for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
        if ((mask >> i) & 1u) open.push(json::Value(panel_title(static_cast<Panel>(i))));
    doc.set("panels", std::move(open));
    doc.set("ini", ui_.layout_snapshot());
    json::Value recent = json::Value::array();
    for (const std::string& s : recent_scenes_) recent.push(json::Value(s));
    doc.set("recent_scenes", std::move(recent));
    const fs::Path file = workspace_file(*project_);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (auto st = fs::write_text_atomic(file, json::stringify(doc) + "\n"); !st.ok())
        GAMUT_LOG_WARN("editor", "could not save the project workspace: {}", st.error().message);
}

bool Editor::load_project_workspace() {
    if (!project_) return false;
    auto text = fs::read_text(workspace_file(*project_));
    if (!text) return false;
    auto doc = json::parse(text.value());
    if (!doc || !doc->is_object()) return false;
    const json::Value& d = *doc;
    const std::string layout = d["layout"].as_string_or("");
    for (int i = 0; i < static_cast<int>(Layout::Count); ++i)
        if (layout == layout_name(static_cast<Layout>(i))) layout_ = static_cast<Layout>(i);
    const json::Value& open = d["panels"];
    if (open.is_array()) {
        std::uint64_t mask = 0;
        for (std::size_t k = 0; k < open.size(); ++k)
            for (int i = 0; i < static_cast<int>(Panel::Count); ++i)
                if (open[k].as_string_or("") == panel_title(static_cast<Panel>(i))) mask |= std::uint64_t{1} << i;
        set_open_panels(mask);
        saved_panels_ = mask;
    }
    if (const json::Value& recent = d["recent_scenes"]; recent.is_array()) {
        const std::string current = scene_path_; // the scene open_project already opened goes first
        recent_scenes_.clear();
        for (std::size_t k = 0; k < recent.size() && recent_scenes_.size() < kMaxRecentScenes; ++k)
            if (const std::string s = recent[k].as_string_or(""); !s.empty()) recent_scenes_.push_back(s);
        if (!current.empty()) note_recent_scene(current);
    }
    if (const std::string ini = d["ini"].as_string_or(""); !ini.empty()) {
        ui_.load_layout(ini);
        layout_built_ = true;
        layout_rebuild_ = false;
    }
    return true;
}

void Editor::note_recent_scene(const std::string& path) {
    if (path.empty() || !project_) return;
    if (!recent_scenes_.empty() && recent_scenes_.front() == path) return;
    std::erase(recent_scenes_, path);
    recent_scenes_.insert(recent_scenes_.begin(), path);
    if (recent_scenes_.size() > kMaxRecentScenes) recent_scenes_.resize(kMaxRecentScenes);
    recent_scenes_dirty_ = true;
}

bool Editor::save_custom_layout(std::string_view name) {
    std::string n{name};
    while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
    while (!n.empty() && std::isspace(static_cast<unsigned char>(n.front()))) n.erase(n.begin());
    if (n.empty()) return false;
    CustomLayout l{n, open_panels(), ui_.layout_snapshot()};
    auto it = std::find_if(custom_layouts_.begin(), custom_layouts_.end(), [&](const CustomLayout& c) { return c.name == n; });
    if (it != custom_layouts_.end()) *it = std::move(l);
    else custom_layouts_.push_back(std::move(l));
    active_custom_layout_ = n;
    save_preferences();
    notify(std::format("Saved layout \"{}\"", n));
    return true;
}

bool Editor::apply_custom_layout(std::string_view name) {
    auto it = std::find_if(custom_layouts_.begin(), custom_layouts_.end(), [&](const CustomLayout& c) { return c.name == name; });
    if (it == custom_layouts_.end()) return false;
    set_open_panels(it->panels);
    if (!it->ini.empty()) ui_.load_layout(it->ini);
    layout_rebuild_ = false;
    layout_built_ = true;
    focus_panel_ = -1;
    active_custom_layout_ = it->name;
    notify(std::format("Layout \"{}\"", it->name));
    return true;
}

bool Editor::delete_custom_layout(std::string_view name) {
    const auto before = custom_layouts_.size();
    std::erase_if(custom_layouts_, [&](const CustomLayout& c) { return c.name == name; });
    if (custom_layouts_.size() == before) return false;
    if (active_custom_layout_ == name) active_custom_layout_.clear();
    save_preferences();
    return true;
}

void Editor::show_panel(Panel p) noexcept {
    set_panel_open(p, true);
    focus_panel_ = static_cast<int>(p);
}

void Editor::apply_layout(Layout l) noexcept {
    layout_ = l;
    active_custom_layout_.clear();
    layout_rebuild_ = true;
    focus_panel_ = -1;
    for (bool& b : core_open_)
        b = true;
    for (int i = kCoreCount; i < static_cast<int>(Panel::Count); ++i)
        set_panel_open(static_cast<Panel>(i), false);
    // Studio 3 workspace focus: the Hierarchy shows what this workspace works on.
    switch (l) {
    case Layout::Animation:
        set_hierarchy_scope("t:animator", "animated objects");
        break;
    case Layout::Characters:
        set_hierarchy_scope("t:animator", "characters");
        break;
    case Layout::Audio:
        set_hierarchy_scope("t:audio", "sounds and listeners");
        break;
    case Layout::Interface: // every UI element type is Ui*; ancestors (the canvas) stay visible
        set_hierarchy_scope("t:ui", "UI elements");
        break;
    case Layout::Scripting:
        set_hierarchy_scope("t:script", "scripted objects");
        break;
    default:
        set_hierarchy_scope({}, {});
        break;
    }
    // ...and Assets opens on the kind of file it uses; "All types" is one click away.
    switch (l) {
    case Layout::Audio:
        set_asset_kind_filter(assets::AssetKind::Audio);
        break;
    case Layout::Scripting:
        set_asset_kind_filter(assets::AssetKind::Script);
        break;
    case Layout::Art:
        set_asset_kind_filter(assets::AssetKind::Material);
        break;
    default:
        set_asset_kind_filter(std::nullopt);
        break;
    }
    // Beginners keep their checklist until they finish or hide it.
    if (l == Layout::Default && !guide_dismissed_ && guide_done_count() < static_cast<std::size_t>(GuideStep::Count))
        show_getting_started_ = true;
    switch (l) {
    case Layout::Default:
        set_panel_open(Panel::TerrainTools, true); // shows only with a terrain selected
        set_panel_open(Panel::Place, true);
        break;
    case Layout::LevelDesign:
        set_panel_open(Panel::TerrainTools, true);
        set_panel_open(Panel::Place, true);
        set_panel_open(Panel::World, true);
        break;
    case Layout::Animation:
        set_panel_open(Panel::Animation, true);
        set_panel_open(Panel::Sequencer, true);
        // The Animation panel shares the bottom dock with Assets: show the workspace's tool first.
        focus_panel_ = static_cast<int>(Panel::Animation);
        break;
    case Layout::Scripting:
        set_panel_open(Panel::GraphEditor, true);
        set_panel_open(Panel::ScriptDebugger, true);
        // Both panels appear in the same frame; the last to appear would take focus, so put
        // the Graph Editor in front of the Viewport explicitly.
        focus_panel_ = static_cast<int>(Panel::GraphEditor);
        break;
    case Layout::Debugging:
        set_panel_open(Panel::Profiler, true);
        set_panel_open(Panel::Network, true);
        set_panel_open(Panel::AiDebugger, true);
        set_panel_open(Panel::ScriptDebugger, true);
        set_panel_open(Panel::Systems, true);
        break;
    case Layout::Art:
        set_panel_open(Panel::Environment, true);
        set_panel_open(Panel::MaterialEditor, true);
        set_panel_open(Panel::Place, true);
        // The workspace's main tool shares the right dock with the Inspector: show it first.
        focus_panel_ = static_cast<int>(Panel::Environment);
        break;
    case Layout::Characters:
        set_panel_open(Panel::CharacterCreator, true);
        set_panel_open(Panel::Hair, true);
        set_panel_open(Panel::Face, true);
        set_panel_open(Panel::Animation, true);
        focus_panel_ = static_cast<int>(Panel::CharacterCreator);
        break;
    case Layout::Audio:
        set_panel_open(Panel::AudioMixer, true);
        focus_panel_ = static_cast<int>(Panel::AudioMixer);
        break;
    case Layout::Interface:
        set_panel_open(Panel::UiEditor, true);
        focus_panel_ = static_cast<int>(Panel::UiEditor);
        break;
    case Layout::Count:
        break;
    }
}

void Editor::build_layout(unsigned int dockspace_id, Layout l) {
    ImGui::DockBuilderRemoveNode(dockspace_id);
    ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace_id, ImGui::GetMainViewport()->WorkSize);
    ImGuiID center = dockspace_id;
    const auto dock = [](Panel p, ImGuiID node) { ImGui::DockBuilderDockWindow(window_id(p), node); };
    const auto dock_all = [&](std::initializer_list<Panel> panels, ImGuiID node) {
        for (Panel p : panels)
            dock(p, node);
    };
    switch (l) {
    case Layout::Default:
    case Layout::Count: {
        // The viewport gets the most room it can at laptop sizes (1600x900 left it about a third
        // of the window): side columns of 18 % and 23 %, a bottom strip of 25 %.
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.18f, nullptr, &center);
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.23f, nullptr, &center);
        ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.25f, nullptr, &center);
        // Getting Started sits under the Hierarchy so the Inspector stays visible beside it.
        ImGuiID left_bottom = show_getting_started_ ? ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.40f, nullptr, &left) : right;
        dock(Panel::GettingStarted, left_bottom);
        dock_all({Panel::Hierarchy, Panel::Place}, left);
        dock_all({Panel::Inspector, Panel::TerrainTools, Panel::TilePalette, Panel::MaterialEditor, Panel::AiDebugger,
                  Panel::Navigation, Panel::Physics, Panel::Gameplay, Panel::InputActions},
                 right);
        dock_all({Panel::Assets, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::TestRunner, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer, Panel::Animation, Panel::Sequencer,
                  Panel::Profiler, Panel::Network, Panel::ScriptDebugger, Panel::AudioMixer, Panel::World, Panel::Systems, Panel::StringTables},
                 bottom);
        dock_all({Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::VersionControl, Panel::Environment, Panel::CharacterCreator, Panel::Hair, Panel::Face}, right);
        dock_all({Panel::Viewport, Panel::ScriptEditor, Panel::GraphEditor, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        break;
    }
    case Layout::LevelDesign: {
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.16f, nullptr, &center);
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.22f, nullptr, &center);
        ImGuiID left_bottom = ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.45f, nullptr, &left);
        dock_all({Panel::Hierarchy, Panel::World}, left);
        dock_all({Panel::Place, Panel::Assets, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer}, left_bottom);
        dock_all(
            {Panel::Inspector, Panel::TerrainTools, Panel::TilePalette, Panel::MaterialEditor, Panel::InputActions},
            right);
        dock_all({Panel::GettingStarted, Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::Environment, Panel::CharacterCreator}, right);
        dock_all({Panel::Viewport, Panel::ScriptEditor, Panel::GraphEditor, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        dock_all({Panel::Animation, Panel::Sequencer, Panel::Profiler, Panel::FrameDebugger, Panel::Network, Panel::AiDebugger, Panel::ScriptDebugger,
                  Panel::AudioMixer, Panel::Systems},
                 left_bottom);
        break;
    }
    case Layout::Animation: {
        // 45 %: the Animation panel's controller graph needs the height (ADR-0712).
        ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.45f, nullptr, &center);
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.18f, nullptr, &center);
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.26f, nullptr, &center);
        ImGuiID bottom_right = ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Right, 0.45f, nullptr, &bottom);
        dock(Panel::Hierarchy, left);
        dock_all(
            {Panel::Inspector, Panel::MaterialEditor, Panel::TerrainTools, Panel::TilePalette, Panel::InputActions},
            right);
        dock_all({Panel::Animation, Panel::Assets, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer}, bottom);
        dock_all({Panel::Sequencer, Panel::Profiler, Panel::FrameDebugger, Panel::Network, Panel::AiDebugger, Panel::ScriptDebugger, Panel::AudioMixer,
                  Panel::World, Panel::Systems},
                 bottom_right);
        dock(Panel::Place, left);
        dock_all({Panel::GettingStarted, Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::Environment, Panel::CharacterCreator}, right);
        dock_all({Panel::Viewport, Panel::ScriptEditor, Panel::GraphEditor, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        break;
    }
    case Layout::Scripting: {
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.18f, nullptr, &center);
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.24f, nullptr, &center);
        ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.28f, nullptr, &center);
        ImGuiID left_bottom = ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.5f, nullptr, &left);
        dock(Panel::Hierarchy, left);
        dock(Panel::Assets, left_bottom);
        dock_all(
            {Panel::Inspector, Panel::MaterialEditor, Panel::InputActions, Panel::TerrainTools, Panel::TilePalette},
            right);
        dock_all({Panel::ScriptDebugger, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::TestRunner, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer, Panel::Profiler, Panel::Animation,
                  Panel::Sequencer, Panel::Network, Panel::AiDebugger, Panel::AudioMixer, Panel::World, Panel::Systems},
                 bottom);
        dock(Panel::Place, left_bottom);
        dock_all({Panel::GettingStarted, Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::Environment, Panel::CharacterCreator}, right);
        dock_all({Panel::ScriptEditor, Panel::GraphEditor, Panel::Viewport, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        break;
    }
    case Layout::Debugging: {
        ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.36f, nullptr, &center);
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.18f, nullptr, &center);
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.28f, nullptr, &center);
        ImGuiID bottom_right = ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Right, 0.5f, nullptr, &bottom);
        dock(Panel::Hierarchy, left);
        dock_all({Panel::Inspector, Panel::AiDebugger, Panel::Network, Panel::MaterialEditor, Panel::InputActions,
                  Panel::TerrainTools, Panel::TilePalette},
                 right);
        dock_all({Panel::ScriptDebugger, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::TestRunner, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer, Panel::Assets, Panel::Animation,
                  Panel::Sequencer, Panel::AudioMixer, Panel::World},
                 bottom);
        dock_all({Panel::Profiler, Panel::Systems}, bottom_right);
        dock(Panel::Place, left);
        dock_all({Panel::GettingStarted, Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::Environment, Panel::CharacterCreator}, right);
        dock_all({Panel::Viewport, Panel::ScriptEditor, Panel::GraphEditor, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        break;
    }
    case Layout::Art:
    case Layout::Characters:
    case Layout::Audio:
    case Layout::Interface: {
        // Studio 2 workspaces (ADR-0450): the workspace's main tool on the right (Art,
        // Characters, Audio) or in the middle (Interface), the usual panels around it.
        ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.18f, nullptr, &center);
        // Characters gets a wider column: the Character Creator's sliders and Measure card were
        // cramped at 30 % and its tab title was truncated among the other tool tabs (Studio 3).
        ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right,
                                                    l == Layout::Interface ? 0.24f : l == Layout::Characters ? 0.36f : 0.30f, nullptr, &center);
        ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.28f, nullptr, &center);
        ImGuiID left_bottom = ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.5f, nullptr, &left);
        dock(Panel::Hierarchy, left);
        dock_all({Panel::Place, Panel::World}, left_bottom);
        const Panel main_tool = l == Layout::Art          ? Panel::Environment
                                : l == Layout::Characters ? Panel::CharacterCreator
                                : l == Layout::Audio      ? Panel::AudioMixer
                                                          : Panel::Inspector;
        ImGuiID right_bottom = 0;
        if (l == Layout::Characters) // the Inspector goes under the creator, not beside it
            right_bottom = ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.38f, nullptr, &right);
        dock(main_tool, right);
        dock_all({Panel::Inspector, Panel::MaterialEditor, Panel::Environment, Panel::CharacterCreator, Panel::Hair, Panel::Face, Panel::AudioMixer,
                  Panel::TerrainTools, Panel::TilePalette, Panel::InputActions, Panel::AiDebugger, Panel::Navigation, Panel::Physics, Panel::Gameplay},
                 right);
        dock_all({Panel::Assets, Panel::Animation, Panel::Sequencer, Panel::Console, Panel::Problems, Panel::FindInFiles, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer, Panel::Profiler,
                  Panel::Network, Panel::ScriptDebugger, Panel::Systems},
                 bottom);
        dock_all({Panel::GettingStarted, Panel::ProjectSettings, Panel::History, Panel::Plugins, Panel::VersionControl}, right);
        dock_all({Panel::Viewport, Panel::ScriptEditor, Panel::GraphEditor, Panel::AssetStore, Panel::BehaviorTreeEditor, Panel::UiEditor, Panel::DataTableEditor, Panel::CurveEditor}, center);
        if (right_bottom) dock(Panel::Inspector, right_bottom); // last dock wins
        break;
    }
    }
    ImGui::DockBuilderFinish(dockspace_id);
}

std::string Editor::panel_hint_for_user(Panel p) const {
    std::string out = panel_hint(p);
    if (const char* other = glossary_term(panel_title(p), other_engine_); other && std::string_view(other) != panel_title(p))
        out += std::format(" (called {} in {})", other, other_engine_name(other_engine_));
    return out;
}

std::span<const Editor::WindowMenuGroup> Editor::window_menu_groups() {
    // Every panel is here, so any panel is two clicks away (Window, then the panel).
    static const WindowMenuGroup groups[] = {
        {"Panels", {Panel::Viewport, Panel::Hierarchy, Panel::Inspector, Panel::Assets, Panel::Console, Panel::Problems, Panel::FindInFiles}},
        {"Content", {Panel::Place, Panel::AssetStore, Panel::ImportQueue, Panel::AssetAudit, Panel::ReferenceViewer}},
        {"Tools",
         {Panel::ScriptEditor, Panel::Environment, Panel::CharacterCreator, Panel::Hair, Panel::Face, Panel::AudioMixer, Panel::World,
          Panel::Animation, Panel::Sequencer, Panel::GraphEditor, Panel::BehaviorTreeEditor, Panel::DataTableEditor, Panel::CurveEditor, Panel::UiEditor, Panel::MaterialEditor,
          Panel::TilePalette, Panel::TerrainTools, Panel::InputActions, Panel::Gameplay, Panel::StringTables, Panel::Plugins,
          Panel::ProjectSettings, Panel::History, Panel::VersionControl}},
        {"Debug",
         {Panel::Systems, Panel::TestRunner, Panel::Profiler, Panel::FrameDebugger, Panel::ScriptDebugger,
          Panel::Network, Panel::AiDebugger, Panel::Navigation, Panel::Physics, Panel::Embodiment}},
        {"Learn", {Panel::GettingStarted, Panel::Help}},
    };
    return groups;
}

void Editor::draw_window_menu() {
    if (!ImGui::BeginMenu("Window")) return;
    const auto item = [this](Panel p, const char* shortcut = nullptr) {
        const bool open = panel_open(p);
        // Picking a panel always shows it (opens it if closed, else brings it to the front);
        // panels close with the x on their tab.
        if (ImGui::MenuItem(panel_title(p), shortcut, open)) show_panel(p);
        kit::tooltip(panel_hint_for_user(p).c_str());
    };
    bool first = true;
    for (const WindowMenuGroup& g : window_menu_groups()) {
        if (!first) ImGui::Separator();
        first = false;
        ImGui::TextDisabled("%s", g.label);
        for (const Panel p : g.panels) item(p);
        if (g.label == std::string_view("Panels")) draw_extra_viewport_menu(); // Quad View, Viewport 2-4 (ADR-1065)
        if (g.label == std::string_view("Debug")) {
            if (ImGui::MenuItem("Capture GPU Frame (RenderDoc)", nullptr, false, gpu_capture_available()))
                if (auto st = capture_gpu_frame(); !st) notify("GPU capture: " + st.error().message, true);
            kit::tooltip(gpu_capture_available() ? "Record the next frame with RenderDoc (ADR-0979)" : gpu_capture_status().c_str());
        }
    }
    ImGui::Separator();
    if (ImGui::BeginMenu("Layout")) {
        for (int i = 0; i < static_cast<int>(Layout::Count); ++i) {
            const auto l = static_cast<Layout>(i);
            if (ImGui::MenuItem(layout_name(l), nullptr, active_custom_layout_.empty() && layout_ == l)) apply_layout(l);
            kit::tooltip(layout_hint(l));
        }
        if (!custom_layouts_.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("Yours");
            std::string pick;
            for (const CustomLayout& c : custom_layouts_)
                if (ImGui::MenuItem(c.name.c_str(), nullptr, active_custom_layout_ == c.name)) pick = c.name;
            if (!pick.empty()) apply_custom_layout(pick);
        }
        ImGui::Separator();
        if (ImGui::BeginMenu("Save Layout As")) {
            ImGui::TextDisabled("Keeps the open panels and where they are docked");
            if (ImGui::IsWindowAppearing()) {
                const std::string def = active_custom_layout_.empty() ? std::string("My Layout") : active_custom_layout_;
                std::snprintf(layout_name_buf_, sizeof layout_name_buf_, "%s", def.c_str());
                ImGui::SetKeyboardFocusHere();
            }
            ImGui::SetNextItemWidth(220);
            const bool enter = ImGui::InputText("##layout_name", layout_name_buf_, sizeof layout_name_buf_,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if ((ImGui::Button("Save") || enter) && save_custom_layout(layout_name_buf_)) ImGui::CloseCurrentPopup();
            ImGui::EndMenu();
        }
        if (!custom_layouts_.empty() && ImGui::BeginMenu("Delete Layout")) {
            std::string gone;
            for (const CustomLayout& c : custom_layouts_)
                if (ImGui::MenuItem(c.name.c_str())) gone = c.name;
            if (!gone.empty()) delete_custom_layout(gone);
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    if (ImGui::MenuItem("Reset Layout")) apply_layout(layout_);
    kit::tooltip("Put every panel of the current layout back in its place");
    ImGui::EndMenu();
}

} // namespace gamut::editor
