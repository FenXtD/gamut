// SPDX-License-Identifier: Apache-2.0
// Systems panel (ADR-0453): a catalogue of every engine system with what it does, how mature it
// is (docs/ENGINE_COMPONENT_MATRIX.md), how many objects in the open scene use it, and buttons
// that open the Studio tool for it or add its components. Engine systems that have no panel of
// their own are still reachable from here, so nothing the engine can do is hidden.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <string>
#include <vector>

namespace gamut::editor {

namespace {

enum class Maturity : std::uint8_t { Usable, Experimental };

struct SystemInfo {
    const char* group;
    const char* name;
    const char* module; // engine/<module>
    const char* summary;
    Maturity maturity;
    std::array<const char*, 6> components; // reflected component names it owns (nullptr ends)
    Panel panel;                            // Studio tool; Panel::Count = none
    const char* panel_label;
};

constexpr Panel kNone = Panel::Count;

// One row per engine system. Maturity follows docs/ENGINE_COMPONENT_MATRIX.md.
constexpr SystemInfo kSystems[] = {
    {"Rendering", "Renderer", "render", "Physically based forward+ renderer: shadows, GI probes, SSR, SSAO, volumetric fog, decals, mirrors, post-processing and quality tiers", Maturity::Usable,
     {"Environment", "PostProcessVolume", "FogVolume", "ReflectionProbe", "IrradianceVolume", "Decal"}, Panel::Environment, "Environment"},
    {"Rendering", "Materials & Shaders", "render", "PBR materials, material instances, node-based material graphs and surface shaders", Maturity::Usable,
     {"MaterialOverrides", nullptr}, Panel::MaterialEditor, "Material Editor"},
    {"Rendering", "Lightmaps & Probes", "render", "Baked lightmaps and light probes traced on the CPU (Bake Lighting)", Maturity::Usable,
     {"IrradianceVolume", "ReflectionProbe", nullptr}, Panel::Environment, "Bake Lighting"},
    {"Rendering", "2D Rendering", "render", "Sprites, normal-mapped 2D lights, 2D shadow casters, text and lines", Maturity::Usable,
     {"Light2D", "ShadowCaster2D", "TextRender", "LineRenderer", nullptr}, Panel::Place, "Place 2D"},
    {"Physics", "Physics 3D", "physics", "Jolt rigid bodies, colliders, joints, character controllers, vehicles, cloth, ragdolls and destruction", Maturity::Usable,
     {"RigidBody", "Collider", "Joint", "CharacterController", "Vehicle", "Cloth"}, Panel::Physics, "Physics"},
    {"Physics", "Physics 2D", "physics", "Box2D bodies, colliders, joints and 2D character controllers", Maturity::Usable,
     {"RigidBody2D", "Collider2D", "Joint2D", "CharacterController2D", nullptr}, Panel::Physics, "Physics"},
    {"Physics", "Ragdolls & Destruction", "physics", "Passive and powered ragdolls, breakable objects with fragments", Maturity::Usable,
     {"Ragdoll", "RagdollBone", "Destructible", "DestructibleFragment", nullptr}, Panel::Place, "Ragdoll Lab"},
    {"Animation & Characters", "Animation", "animation", "Clips, state machines, blend spaces, IK, foot placement, retargeting, spring bones and crowds", Maturity::Usable,
     {"Animator", "IKConstraint", "FootPlacement", "SpringBone", "SpriteAnimator", "CrowdAgent"}, Panel::Animation, "Animation"},
    {"Animation & Characters", "Motion Matching", "animation", "Picks animation frames from a database to match the desired motion", Maturity::Experimental,
     {"MotionMatching", nullptr}, Panel::Animation, "Animation"},
    {"Animation & Characters", "Faces", "animation", "Expressions, eyes that look at targets, and lip sync from audio", Maturity::Usable,
     {"Expression", "Eyes", "LipSync", nullptr}, Panel::Face, "Face"},
    {"Animation & Characters", "MIMIC Humans", "human", "Parametric humans from sliders (body, face, proportions), rigged to the Gamut Humanoid", Maturity::Experimental,
     {"BodyShape", nullptr}, Panel::CharacterCreator, "Character Creator"},
    {"Animation & Characters", "Strand Hair", "groom", "Strand-based hair and fur with guide simulation and LOD", Maturity::Experimental,
     {"Groom", nullptr}, Panel::Hair, "Hair"},
    {"Gameplay & Logic", "Behaviours", "script", "Ready-made parts: movement for platformers, top-down and first-person, health, collectibles, spawners, patrols, triggers", Maturity::Usable,
     {"PlatformerMovement", "TopDownMovement", "FirstPersonMovement", "Health", "Collectible", "Trigger"}, Panel::Place, "Place Gameplay"},
    {"Gameplay & Logic", "Visual Scripting", "graph", "Node graphs for game logic without code; compiled to the same runtime as Luau", Maturity::Usable,
     {nullptr}, Panel::GraphEditor, "Graph Editor"},
    {"Gameplay & Logic", "Luau Scripting", "script", "Typed Lua scripting with hot reload, public fields in the Inspector and a debugger", Maturity::Usable,
     {nullptr}, Panel::ScriptDebugger, "Script Debugger"},
    {"Gameplay & Logic", "Gameplay Framework", "gameplay", "Attributes and effects, inventory, timers, tags, simulation LOD and game rules", Maturity::Usable,
     {"AttributeSet", "Tags", "SimulationLod", "GameRules", nullptr}, Panel::Gameplay, "Gameplay"},
    {"Gameplay & Logic", "Data Tables", "gameplay", "Rows of typed values in CSV files, edited as a grid and read by key from scripts", Maturity::Usable,
     {nullptr}, Panel::DataTableEditor, "Data Table Editor"},
    {"Gameplay & Logic", "Curves", "gameplay", "Keyed curves (falloffs, level tables, colour ramps) shaped in a graph and sampled by scripts", Maturity::Usable,
     {nullptr}, Panel::CurveEditor, "Curve Editor"},
    {"Gameplay & Logic", "Input Actions", "platform", "Named actions bound to keys, mouse and gamepads, remappable by players", Maturity::Usable,
     {nullptr}, Panel::InputActions, "Input Actions"},
    {"Gameplay & Logic", "Cinematics", "sequencer", "Timelines with camera cuts, animation, audio, events and property tracks", Maturity::Experimental,
     {"SequencePlayer", nullptr}, Panel::Sequencer, "Sequencer"},
    {"AI & Navigation", "Behaviour Trees", "ai", "AI decisions as trees of nodes, watched live during Play", Maturity::Usable,
     {"BehaviorTree", nullptr}, Panel::BehaviorTreeEditor, "Behaviour Tree Editor"},
    {"AI & Navigation", "Perception", "ai", "Sight and hearing for AI characters", Maturity::Usable, {"Perception", "Perceptible", nullptr}, Panel::AiDebugger,
     "AI Debugger"},
    {"AI & Navigation", "Navigation", "navigation", "Recast nav meshes, agents with avoidance, off-mesh links", Maturity::Usable,
     {"NavMeshSurface", "NavAgent", "NavLink", nullptr}, Panel::Navigation, "Navigation"},
    {"AI & Navigation", "Embodiment", "embody", "Powered ragdolls that balance, step and fall with protective reactions", Maturity::Experimental,
     {"Embodied", nullptr}, Panel::Embodiment, "Embodiment"},
    {"World", "Terrain", "terrain", "Heightfield terrain with sculpting, painting, holes and foliage scatter", Maturity::Experimental,
     {nullptr}, Panel::TerrainTools, "Terrain Tools"},
    {"World", "Tilemaps", "tilemap", "Square-grid tilemaps painted from tilesets, with collision", Maturity::Usable, {nullptr}, Panel::TilePalette, "Tile Palette"},
    {"World", "World Streaming", "world", "Partitions large worlds into cells loaded around streaming sources", Maturity::Experimental,
     {"WorldStreaming", "StreamingSource", nullptr}, Panel::World, "World"},
    {"World", "Procedural Cities & Trees", "procgen", "Generated road networks, lots, buildings, pedestrians and trees", Maturity::Experimental,
     {"City", "Tree", "Pedestrian", nullptr}, Panel::World, "World"},
    {"World", "Traffic", "traffic", "Lane graphs, cars with car-following and lane changes, traffic signals", Maturity::Experimental,
     {"TrafficNetwork", "TrafficRoad", "TrafficAgent", "TrafficObstacle", nullptr}, Panel::World, "World"},
    {"World", "Water", "gameplay", "Lakes, rivers and oceans with waves and buoyancy", Maturity::Usable, {"Water", nullptr}, Panel::Place, "Place World"},
    {"Audio", "Audio", "audio", "3D sound sources, listener, buses, reverb zones and acoustic materials", Maturity::Usable,
     {"AudioSource", "AudioListener", "ReverbZone", "AcousticMaterial", nullptr}, Panel::AudioMixer, "Audio Mixer"},
    {"Interface", "Game UI", "gameui", "Canvases, buttons, text, sliders, toggles, layouts and scroll views with localisation", Maturity::Usable,
     {"UiCanvas", "UiButton", "UiText", "UiSlider", "UiLayout", nullptr}, Panel::UiEditor, "UI Editor"},
    {"Effects", "Particles", "particles", "CPU and GPU particles, trails, collisions, sub-emitters, force fields and 20 presets", Maturity::Experimental,
     {"ParticleEmitter", "ParticleForceField", nullptr}, Panel::Place, "Place Effects"},
    {"Networking", "Multiplayer", "net", "Authoritative server with prediction, interpolation, delta snapshots and lag compensation", Maturity::Experimental,
     {"NetworkIdentity", nullptr}, Panel::Network, "Network"},
    {"Platform & Tools", "Asset Pipeline", "assets", "glTF/FBX/OBJ import, cooking, compression and background import queue", Maturity::Usable, {nullptr},
     Panel::ImportQueue, "Import Queue"},
    {"Platform & Tools", "Asset Store", "library", "Free models, materials, skies and sounds with licences", Maturity::Usable, {nullptr}, Panel::AssetStore, "Asset Store"},
    {"Platform & Tools", "Profiler", "core", "Frame timing, slowest systems and memory", Maturity::Usable, {nullptr}, Panel::Profiler, "Profiler"},
    {"Platform & Tools", "Frame Debugger", "render", "Render passes of a frame and what each one drew", Maturity::Usable, {nullptr}, Panel::FrameDebugger, "Frame Debugger"},
    {"Platform & Tools", "Script Editor", "script", "Edit Luau scripts and shaders in Studio: every syntax error and API typo while typing, autocomplete, breakpoints, hot reload on save", Maturity::Usable, {nullptr}, Panel::ScriptEditor, "Script Editor"},
    {"Platform & Tools", "Reference Viewer", "assets", "A graph of the files that use an asset and the assets it uses, a few steps each way", Maturity::Usable, {nullptr}, Panel::ReferenceViewer, "Reference Viewer"},
    {"Platform & Tools", "Asset Audit", "assets", "Export size per asset and kind, largest first, and the assets no scene reaches", Maturity::Usable, {nullptr}, Panel::AssetAudit, "Asset Audit"},
    {"Platform & Tools", "Find in Files", "core", "Search and replace across every script, scene and text file of the project, with match case, whole word and regular expressions", Maturity::Usable, {nullptr}, Panel::FindInFiles, "Find in Files"},
    {"Platform & Tools", "Test Runner", "project", "Luau test cases and recorded sessions run headless, with failures at their line", Maturity::Usable, {nullptr}, Panel::TestRunner, "Test Runner"},
    {"Platform & Tools", "Plugins", "plugin", "Native plugins with Studio commands", Maturity::Usable, {nullptr}, Panel::Plugins, "Plugins"},
};

constexpr const char* kGroups[] = {"All", "Rendering", "Physics", "Animation & Characters", "Gameplay & Logic", "AI & Navigation", "World",
                                   "Audio", "Interface", "Effects", "Networking", "Platform & Tools"};

} // namespace

void Editor::draw_systems_panel() {
    if (!show_systems_) return;
    ImGui::SetNextWindowSize(ImVec2(720, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Systems), &show_systems_)) {
        ImGui::End();
        return;
    }
    namespace tk = ui::tokens;
    // Objects per component in the open scene, from the ECS archetype table (cheap).
    std::map<std::string, std::size_t, std::less<>> used;
    {
        ecs::World& w = active_scene().world();
        std::map<ecs::ComponentId, std::size_t> by_id;
        for (const auto& a : w.archetypes())
            if (a->size() > 0)
                for (const ecs::ComponentId id : a->ids()) by_id[id] += a->size();
        for (const scene::ComponentSchema* s : scene::schemas())
            if (const auto it = by_id.find(s->id); it != by_id.end()) used[s->name] = it->second;
    }
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(tk::kTextMuted, "Every system in the engine. Open its tool, or select an object and add its parts from here.");
    ImGui::PopTextWrapPos();
    ImGui::SetNextItemWidth(220);
    (void)kit::search_input("##systems_search", "Search systems", systems_filter_, 220);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200);
    if (ImGui::BeginCombo("##systems_group", kGroups[systems_category_])) {
        for (int i = 0; i < static_cast<int>(std::size(kGroups)); ++i)
            if (ImGui::Selectable(kGroups[i], i == systems_category_)) systems_category_ = i;
        ImGui::EndCombo();
    }
    const scene::Entity sel = selected();
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                               ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##systems", experience_ == Experience::Expert ? 5 : 4, tf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("System", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("What it does", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("In this scene", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        if (experience_ == Experience::Expert) ImGui::TableSetupColumn("Module", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Open", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableHeadersRow();
        int row = 0;
        for (const SystemInfo& s : kSystems) {
            if (systems_category_ > 0 && std::string_view(s.group) != kGroups[systems_category_]) continue;
            if (!systems_filter_.empty() && !kit::contains_icase(s.name, systems_filter_) && !kit::contains_icase(s.summary, systems_filter_) &&
                !kit::contains_icase(s.group, systems_filter_))
                continue;
            ImGui::PushID(row++);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const kit::CategoryStyle cs = kit::category_style(s.group);
            kit::icon(cs.icon, cs.color);
            ImGui::SameLine();
            ImGui::TextUnformatted(s.name);
            kit::status_dot(s.maturity == Maturity::Usable ? "Usable" : "Experimental",
                            s.maturity == Maturity::Usable ? tk::kSuccess : tk::kWarning);
            kit::tooltip(s.maturity == Maturity::Usable ? "Tested and ready to use; see docs/KNOWN_LIMITATIONS.md for gaps"
                                                        : "Works, but expect missing features and changes (docs/ENGINE_COMPONENT_MATRIX.md)");
            ImGui::TableNextColumn();
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(tk::kTextMuted, "%s", s.summary);
            ImGui::PopTextWrapPos();
            ImGui::TableNextColumn();
            std::size_t n = 0;
            std::string detail;
            for (const char* c : s.components) {
                if (!c) break;
                if (const auto it = used.find(c); it != used.end()) {
                    n += it->second;
                    detail += std::format("{}: {}\n", kit::humanize(c), it->second);
                }
            }
            if (n > 0) {
                kit::pill(std::format("{} objects", n), ui::Tone::Success);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", detail.c_str());
            } else {
                ImGui::TextDisabled("-");
            }
            if (experience_ == Experience::Expert) {
                ImGui::TableNextColumn();
                ImGui::TextDisabled("engine/%s", s.module);
            }
            ImGui::TableNextColumn();
            if (s.panel != kNone && kit::icon_text_button(s.panel_label, kit::Icon::Layout)) show_panel(s.panel);
            // Add one of its components to the selection.
            if (s.components[0] && !sel.is_null()) {
                if (s.panel != kNone) ImGui::SameLine();
                if (ImGui::SmallButton("Add to selected...")) ImGui::OpenPopup("##addsys");
                if (ImGui::BeginPopup("##addsys")) {
                    for (const char* c : s.components) {
                        if (!c) break;
                        const bool has = [&] {
                            const scene::ComponentSchema* sc = scene::find_schema(c);
                            return sc && active_scene().world().get_raw(sel, sc->id) != nullptr;
                        }();
                        if (ImGui::MenuItem(kit::humanize(c).c_str(), nullptr, has, !has && play_state_ == PlayState::Editing))
                            if (!add_component(sel, c)) notify(std::string("Could not add ") + c, true);
                    }
                    ImGui::EndPopup();
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

} // namespace gamut::editor
