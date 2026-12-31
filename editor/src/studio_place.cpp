// SPDX-License-Identifier: Apache-2.0
// Place panel (ADR-0452): everything that can go into a scene as one searchable grid of tiles,
// grouped by what it is for. Every tile runs an existing undoable Studio command
// (create_entity, add_character, add_effect, create_terrain, make_role, add_component), so
// nothing here bypasses undo or the scene format.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/particles/effects.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

namespace gamut::editor {

using namespace scene;

namespace {

enum class PlaceGroup : int { All, Shapes, Lights, Characters, Gameplay, TwoD, Effects, World, Interface, Count };

constexpr const char* kGroupNames[] = {"All", "Shapes", "Lights & Camera", "Characters", "Gameplay", "2D", "Effects", "World", "UI"};
static_assert(std::size(kGroupNames) == static_cast<std::size_t>(PlaceGroup::Count));

struct PlaceItem {
    PlaceGroup group;
    const char* title;
    const char* caption;
    kit::Icon icon;
    ImVec4 accent;
    std::function<void()> run;
    bool needs_project{false};
};

} // namespace

void Editor::draw_place_panel() {
    if (!show_place_) return;
    ImGui::SetNextWindowSize(ImVec2(360, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Place), &show_place_)) {
        ImGui::End();
        return;
    }
    namespace tk = ui::tokens;
    const bool editing = play_state_ == PlayState::Editing;
    const math::Vec3 at = camera_.target;
    ecs::World& w = active_scene().world();

    // Places a primitive, optionally turns it into a gameplay role, and selects it.
    const auto prim = [this](Primitive p) { return [this, p] { (void)create_entity(p); }; };
    const auto role = [this](Primitive p, Role r, math::Color tint) {
        return [this, p, r, tint] {
            const Entity e = create_entity(p);
            if (e.is_null()) return;
            if (auto* m = active_scene().world().get<MeshRendererComponent>(e)) m->base_color = tint;
            if (auto* sp = active_scene().world().get<SpriteComponent>(e)) sp->tint = tint;
            select(e);
            (void)make_role(e, r);
        };
    };
    // An empty object with one component (water, city, streaming source, UI canvas ...).
    const auto with_component = [this, &w](const char* name, const char* component) {
        return [this, &w, name, component] {
            const Entity e = create_entity(Primitive::Empty);
            if (e.is_null()) return;
            if (auto* n = w.get<Name>(e)) n->value = name;
            select(e);
            if (!add_component(e, component)) notify(std::string("Could not add ") + component, true);
        };
    };
    const ImVec4 c_shape = tk::kAccent, c_light = tk::kWarning, c_char = ImVec4(0.40f, 0.86f, 0.84f, 1.0f),
                 c_game = ImVec4(0.98f, 0.62f, 0.40f, 1.0f), c_2d = ImVec4(0.95f, 0.55f, 0.75f, 1.0f),
                 c_fx = ImVec4(0.98f, 0.62f, 0.40f, 1.0f), c_world = tk::kSuccess, c_ui = ImVec4(0.72f, 0.55f, 0.98f, 1.0f);
    const bool flat = place_category_ == static_cast<int>(PlaceGroup::TwoD);
    const Primitive body = flat ? Primitive::Sprite : Primitive::Cube;
    const Primitive ball = flat ? Primitive::Sprite : Primitive::Sphere;

    std::vector<PlaceItem> items = {
        {PlaceGroup::Shapes, "Empty", "A folder for grouping, or a spot to attach components", kit::Icon::Entity, c_shape, prim(Primitive::Empty)},
        {PlaceGroup::Shapes, "Cube", "A 1 m box", kit::Icon::Cube, c_shape, prim(Primitive::Cube)},
        {PlaceGroup::Shapes, "Sphere", "A 1 m ball", kit::Icon::Mesh, c_shape, prim(Primitive::Sphere)},
        {PlaceGroup::Shapes, "Plane", "A flat 10 m floor", kit::Icon::Mesh, c_shape, prim(Primitive::Plane)},
        {PlaceGroup::Shapes, "Cylinder", "A 1 m pillar", kit::Icon::Mesh, c_shape, prim(Primitive::Cylinder)},
        {PlaceGroup::Lights, "Sun", "Directional light for the whole scene, with shadows", kit::Icon::Light, c_light, prim(Primitive::DirectionalLight)},
        {PlaceGroup::Lights, "Point Light", "A bulb that lights everything around it", kit::Icon::Light, c_light, prim(Primitive::PointLight)},
        {PlaceGroup::Lights, "Spot Light", "A cone of light: torch, stage light, headlight", kit::Icon::Light, c_light, prim(Primitive::SpotLight)},
        {PlaceGroup::Lights, "Area Light", "A glowing rectangle: window, screen, softbox", kit::Icon::Light, c_light, prim(Primitive::AreaLight)},
        {PlaceGroup::Lights, "Camera", "What the player sees when the game runs", kit::Icon::Camera, c_light, prim(Primitive::Camera)},
        {PlaceGroup::Lights, "Reflection Probe", "Captures surroundings for shiny surfaces", kit::Icon::Globe, c_light,
         with_component("Reflection Probe", "ReflectionProbe")},
        {PlaceGroup::Lights, "Light Probe Volume", "Baked bounce light for moving objects (Bake Lighting)", kit::Icon::Light, c_light,
         with_component("Irradiance Volume", "IrradianceVolume")},
        {PlaceGroup::Lights, "Post-Process Volume", "Exposure, bloom, colour grading and more inside a box", kit::Icon::Layout, c_light,
         with_component("Post-Process Volume", "PostProcessVolume")},
        {PlaceGroup::Characters, "Mannequin M", "Blockout mannequin with the same rig and clips", kit::Icon::Model, c_char,
         [this, at] { (void)add_character("mannequin_m", kNullEntity, at); }, true},
        {PlaceGroup::Characters, "Ragdoll Lab", "Two ragdolls on a floor: press Play to watch them fall", kit::Icon::Physics, c_char,
         [this] { (void)add_ragdoll_lab(); }, true},
        {PlaceGroup::Characters, "Create a Human...", "Open the Character Creator: sliders for body, face and proportions", kit::Icon::Model,
         c_char, [this] { show_panel(Panel::CharacterCreator); }},
        {PlaceGroup::Gameplay, "Player", "Moves with keys or a gamepad, has health; the camera follows", kit::Icon::Rocket, c_game,
         role(body, Role::Player, {0.25f, 0.5f, 0.95f, 1})},
        {PlaceGroup::Gameplay, "First-Person Player", "WASD + mouse look, sprint, crouch; camera at eye height", kit::Icon::Camera, c_game,
         role(Primitive::Cylinder, Role::FirstPersonPlayer, {0.25f, 0.5f, 0.95f, 1})},
        {PlaceGroup::Gameplay, "Enemy", "Patrols and hurts the player; jump on it to defeat it", kit::Icon::Warning, c_game,
         role(body, Role::Enemy, {0.9f, 0.25f, 0.25f, 1})},
        {PlaceGroup::Gameplay, "Coin", "Adds 1 to the score when touched", kit::Icon::Plus, c_game, role(ball, Role::Coin, {1.0f, 0.82f, 0.15f, 1})},
        {PlaceGroup::Gameplay, "Hazard", "Spikes or lava: hurts on touch", kit::Icon::Error, c_game, role(body, Role::Hazard, {0.95f, 0.35f, 0.1f, 1})},
        {PlaceGroup::Gameplay, "Checkpoint", "The player respawns here", kit::Icon::Check, c_game, role(body, Role::Checkpoint, {0.3f, 0.9f, 0.5f, 1})},
        {PlaceGroup::Gameplay, "Goal", "Reaching it wins the game", kit::Icon::Check, c_game, role(body, Role::Goal, {0.95f, 0.85f, 0.2f, 1})},
        {PlaceGroup::Gameplay, "Moving Platform", "Travels back and forth, carrying riders", kit::Icon::Move, c_game,
         role(body, Role::MovingPlatform, {0.6f, 0.6f, 0.65f, 1})},
        {PlaceGroup::Gameplay, "Jump Pad", "Bounces the player high", kit::Icon::Rocket, c_game, role(body, Role::JumpPad, {0.4f, 0.95f, 0.6f, 1})},
        {PlaceGroup::Gameplay, "Key", "Picked up and carried; opens a Door", kit::Icon::Lock, c_game, role(ball, Role::Key, {1.0f, 0.75f, 0.2f, 1})},
        {PlaceGroup::Gameplay, "Door", "Opens for a player carrying a Key", kit::Icon::Lock, c_game, role(body, Role::Door, {0.55f, 0.35f, 0.2f, 1})},
        {PlaceGroup::Gameplay, "Sign", "Shows a message nearby", kit::Icon::Info, c_game, role(body, Role::Sign, {0.7f, 0.55f, 0.35f, 1})},
        {PlaceGroup::Gameplay, "Switch", "Press E to start a Moving Platform", kit::Icon::Check, c_game, role(body, Role::Switch, {0.4f, 0.6f, 0.9f, 1})},
        {PlaceGroup::Gameplay, "Talker", "A character the player talks to with E", kit::Icon::Help, c_game, role(body, Role::Talker, {0.6f, 0.4f, 0.9f, 1})},
        {PlaceGroup::Gameplay, "Flashlight", "A torch switched with F", kit::Icon::Light, c_game, role(Primitive::SpotLight, Role::Flashlight, {1, 1, 1, 1})},
        {PlaceGroup::Gameplay, "Flickering Light", "A failing light that stutters", kit::Icon::Light, c_game,
         role(Primitive::PointLight, Role::FlickeringLight, {1, 1, 1, 1})},
        {PlaceGroup::Gameplay, "Battery", "Recharges the Flashlight", kit::Icon::Plus, c_game, role(ball, Role::Battery, {0.3f, 0.9f, 0.4f, 1})},
        {PlaceGroup::Gameplay, "Scare Zone", "Reveals a hidden object when the player walks in", kit::Icon::Eye, c_game,
         role(body, Role::Scare, {0.2f, 0.2f, 0.2f, 1})},
        {PlaceGroup::TwoD, "Sprite", "A 2D image; drop a texture on it", kit::Icon::Sprite, c_2d, prim(Primitive::Sprite)},
        {PlaceGroup::TwoD, "2D Light", "Lights sprites in a 2D scene", kit::Icon::Light, c_2d, prim(Primitive::Light2D)},
        {PlaceGroup::TwoD, "Tile Palette", "Paint levels from a tileset (select a Tilemap first)", kit::Icon::Tileset, c_2d,
         [this] { show_panel(Panel::TilePalette); }},
        {PlaceGroup::Effects, "Decal", "Projects a texture onto surfaces", kit::Icon::Texture, c_fx, prim(Primitive::Decal)},
        {PlaceGroup::Effects, "Fog Volume", "A box of extra volumetric fog", kit::Icon::Particles, c_fx, prim(Primitive::FogVolume)},
        {PlaceGroup::Effects, "Force Field", "Pushes, pulls or swirls particles", kit::Icon::Particles, c_fx,
         with_component("Force Field", "ParticleForceField")},
        {PlaceGroup::Effects, "Line", "A ribbon or laser along points", kit::Icon::Graph, c_fx, with_component("Line", "LineRenderer")},
        {PlaceGroup::Effects, "Trail", "A ribbon left behind as it moves", kit::Icon::Graph, c_fx, with_component("Trail", "TrailRenderer")},
        {PlaceGroup::Effects, "Mirror", "A planar reflection surface", kit::Icon::Globe, c_fx, with_component("Mirror", "Mirror")},
        {PlaceGroup::World, "Terrain", "A large ground you sculpt and paint", kit::Icon::Terrain, c_world,
         [this] {
             if (auto t = create_terrain(); !t) notify("cannot create terrain: " + t.error().message, true);
         },
         true},
        {PlaceGroup::World, "Water", "Lakes, rivers and oceans with waves", kit::Icon::Globe, c_world, with_component("Water", "Water")},
        {PlaceGroup::World, "Tree", "A procedural tree", kit::Icon::Tree, c_world, with_component("Tree", "Tree")},
        {PlaceGroup::World, "City", "A procedural city block layout", kit::Icon::Cube, c_world, with_component("City", "City")},
        {PlaceGroup::World, "Traffic Network", "Roads and lanes that traffic drives along", kit::Icon::Graph, c_world,
         with_component("Traffic Network", "TrafficNetwork")},
        {PlaceGroup::World, "Traffic Road", "A road you draw by moving its spline points; ends that meet make junctions", kit::Icon::Graph,
         c_world, [this] { (void)create_traffic_road(); }},
        {PlaceGroup::World, "Nav Mesh Surface", "Where AI characters can walk", kit::Icon::Tree, c_world,
         with_component("Nav Mesh", "NavMeshSurface")},
        {PlaceGroup::World, "Streaming Source", "Loads world cells around this object", kit::Icon::Network, c_world,
         with_component("Streaming Source", "StreamingSource")},
        {PlaceGroup::World, "Reverb Zone", "Echo and room sound inside a box", kit::Icon::Audio, c_world,
         with_component("Reverb Zone", "ReverbZone")},
        {PlaceGroup::World, "Sound", "A sound source; drop an audio clip on it", kit::Icon::Audio, c_world, with_component("Sound", "AudioSource")},
        {PlaceGroup::Interface, "UI Canvas", "A screen layer for HUDs and menus", kit::Icon::Ui, c_ui,
         [this] { select(create_ui_element(UiElementKind::Canvas)); }},
        {PlaceGroup::Interface, "Button", "A clickable button (needs a Canvas)", kit::Icon::Ui, c_ui,
         [this] { select(create_ui_element(UiElementKind::Button)); }},
        {PlaceGroup::Interface, "Text", "A label or score counter", kit::Icon::Font, c_ui, [this] { select(create_ui_element(UiElementKind::Text)); }},
        {PlaceGroup::Interface, "Image", "A picture on screen", kit::Icon::Texture, c_ui, [this] { select(create_ui_element(UiElementKind::Image)); }},
        {PlaceGroup::Interface, "Progress Bar", "Health, stamina or loading bar", kit::Icon::Ui, c_ui,
         [this] { select(create_ui_element(UiElementKind::ProgressBar)); }},
        {PlaceGroup::Interface, "Slider", "Volume or settings slider", kit::Icon::Ui, c_ui, [this] { select(create_ui_element(UiElementKind::Slider)); }},
        {PlaceGroup::Interface, "Open UI Editor", "Lay out HUDs and menus visually", kit::Icon::Layout, c_ui, [this] { show_panel(Panel::UiEditor); }},
    };
    // Every ready-made particle effect (ADR-0348) as its own tile.
    for (const particles::EffectPreset& p : particles::effect_presets()) {
        PlaceItem it{PlaceGroup::Effects, nullptr, nullptr, kit::Icon::Particles, c_fx, {}};
        const std::string id(p.id);
        it.run = [this, id, at] { (void)add_effect(id, kNullEntity, at); };
        items.push_back(std::move(it));
    }
    std::vector<std::string> effect_titles, effect_captions; // stable storage for the preset tiles
    for (const particles::EffectPreset& p : particles::effect_presets()) {
        effect_titles.emplace_back(p.name);
        effect_captions.emplace_back(p.description);
    }
    {
        std::size_t k = 0;
        for (PlaceItem& it : items)
            if (!it.title) {
                it.title = effect_titles[k].c_str();
                it.caption = effect_captions[k].c_str();
                ++k;
            }
    }

    (void)kit::search_input("##place_search", "Search everything you can place", place_filter_);
    ImGui::Spacing();
    // Category chips wrap to the panel width.
    {
        const float avail = ImGui::GetContentRegionAvail().x;
        float x = 0;
        for (int i = 0; i < static_cast<int>(PlaceGroup::Count); ++i) {
            const float wch = ImGui::CalcTextSize(kGroupNames[i]).x + ImGui::GetStyle().FramePadding.x * 2;
            if (i > 0) {
                if (x + wch + tk::kSpace2 < avail) ImGui::SameLine(0, tk::kSpace2);
                else x = 0;
            }
            const bool on = place_category_ == i;
            ImGui::PushStyleColor(ImGuiCol_Button, on ? tk::kAccentSubtle : tk::kSurfaceRaised);
            ImGui::PushStyleColor(ImGuiCol_Text, on ? tk::kText : tk::kTextMuted);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 999.0f);
            if (ImGui::Button(kGroupNames[i])) place_category_ = i;
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
            x += wch + tk::kSpace2;
        }
    }
    if (flat) ImGui::TextDisabled("Gameplay tiles here make sprites instead of cubes.");
    ImGui::Separator();
    ImGui::BeginChild("##place_grid");
    if (!editing) {
        ImGui::TextColored(tk::kWarning, "Stop Play to place things.");
    }
    ImGui::BeginDisabled(!editing);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float tile_w = experience_ == Experience::Expert ? 92.0f : 112.0f;
    const int cols = std::max(1, static_cast<int>((avail + tk::kSpace3) / (tile_w + tk::kSpace3)));
    const float w_each = std::floor((avail - tk::kSpace3 * static_cast<float>(cols - 1)) / static_cast<float>(cols));
    const ImVec2 size(w_each, experience_ == Experience::Expert ? 84.0f : 104.0f);
    int col = 0, shown = 0;
    PlaceGroup last = PlaceGroup::Count;
    const auto group = static_cast<PlaceGroup>(place_category_);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const PlaceItem& it = items[i];
        const bool in_group = group == PlaceGroup::All || it.group == group || (group == PlaceGroup::TwoD && it.group == PlaceGroup::Gameplay);
        if (!in_group) continue;
        if (!place_filter_.empty() && !kit::contains_icase(it.title, place_filter_) && !kit::contains_icase(it.caption, place_filter_)) continue;
        if (it.needs_project && !project_) continue;
        if (group == PlaceGroup::All && place_filter_.empty() && it.group != last) {
            if (col != 0) col = 0;
            kit::section_label(kGroupNames[static_cast<int>(it.group)]);
            last = it.group;
        }
        if (col > 0) ImGui::SameLine(0, tk::kSpace3);
        ImGui::PushID(static_cast<int>(i));
        if (kit::tile("##tile", it.icon, it.title, experience_ == Experience::Expert ? std::string_view{} : std::string_view(it.caption), size,
                      it.accent)) {
            it.run();
        }
        if (experience_ == Experience::Expert && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", it.caption);
        ImGui::PopID();
        ++shown;
        if (++col >= cols) col = 0;
    }
    ImGui::EndDisabled();
    if (shown == 0) kit::empty_state(kit::Icon::Search, "Nothing matches", "Try another word, or pick All.");
    ImGui::EndChild();
    ImGui::End();
}

} // namespace gamut::editor
