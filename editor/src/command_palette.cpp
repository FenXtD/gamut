// SPDX-License-Identifier: Apache-2.0
// Command palette (Ctrl+Shift+P or F1): fuzzy search over menu actions, window toggles, scenes,
// assets and entities of the edited scene.
#include "gamut/gameui/localization.hpp"
#include "gamut/editor/editor.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/project/project.hpp"
#include "gamut/particles/effects.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <format>

namespace gamut::editor {

using namespace scene;

namespace {

char lower(char c) noexcept { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

bool word_start(std::string_view text, std::size_t i) noexcept {
    if (i == 0) return true;
    const char p = text[i - 1];
    const char c = text[i];
    return p == ' ' || p == ':' || p == '/' || p == '_' || p == '.' || p == '-' ||
           (std::islower(static_cast<unsigned char>(p)) && std::isupper(static_cast<unsigned char>(c)));
}

} // namespace

int fuzzy_match_score(std::string_view query, std::string_view text) noexcept {
    // Skip spaces in the query: "tog prof" matches "View: Toggle Profiler".
    int score = 0;
    std::size_t ti = 0;
    bool prev_match = false;
    for (char q : query) {
        if (q == ' ') {
            prev_match = false;
            continue;
        }
        const char lq = lower(q);
        bool found = false;
        while (ti < text.size()) {
            const bool hit = lower(text[ti]) == lq;
            if (hit) {
                score += 1;
                if (prev_match) score += 5;           // consecutive run
                if (word_start(text, ti)) score += 8; // start of a word
                if (text[ti] == q) score += 1;        // exact case
                prev_match = true;
                found = true;
                ++ti;
                break;
            }
            prev_match = false;
            ++ti;
        }
        if (!found) return -1;
    }
    // Shorter texts win ties; contiguous substring matches win outright.
    std::string lt(text);
    std::string lqs(query);
    std::transform(lt.begin(), lt.end(), lt.begin(), lower);
    std::transform(lqs.begin(), lqs.end(), lqs.begin(), lower);
    if (!lqs.empty() && lt.find(lqs) != std::string::npos) score += 20;
    return score * 4 - static_cast<int>(std::min<std::size_t>(text.size(), 200)) / 8;
}

std::vector<EditorCommand> Editor::commands() {
    std::vector<EditorCommand> out;
    const bool editing = play_state_ == PlayState::Editing;
    const bool has_db = db_ != nullptr;
    const auto add = [&](std::string name, std::string shortcut, bool enabled, std::function<void()> fn) {
        out.push_back({std::move(name), std::move(shortcut), enabled, std::move(fn)});
    };
    const auto toggle = [&](std::string label, bool* flag) {
        add("View: Toggle " + label, {}, true, [flag] { *flag = !*flag; });
    };

    // File
    add("File: New Scene", {}, editing && project_.has_value(), [this] { new_scene(); });
    add("File: Save Scene", shortcuts_.label(ShortcutAction::Save), editing && project_.has_value(), [this] {
        if (scene_path_.empty())
            show_save_as_ = true;
        else if (auto st = save_scene(); !st.ok())
            notify(st.error().message, true);
    });
    add("File: Save Scene As...", {}, editing && project_.has_value(), [this] { show_save_as_ = true; });
    add("File: Export Game...", {}, editing && project_.has_value() && !exporting(), [this] { open_export_dialog(); });
    add("Assets: Bake Lighting", {}, editing && project_.has_value() && !baking_lighting(), [this] {
        if (auto st = start_lighting_bake(); !st.ok()) notify("Bake Lighting: " + st.error().message, true);
    });
    add("Help: Report a Problem (Diagnostics Bundle)...", {}, !creating_bundle(), [this] { open_diagnostics_dialog(); });
    add("Help: About Gamut Studio", {}, true, [this] { open_about_dialog(); });
    add("File: Close Project", {}, editing && project_.has_value(), [this] { close_project(); });
    if (project_ && editing)
        for (const std::string& s : project_->scenes())
            add("Open Scene: " + s, {}, s != scene_path_, [this, s] {
                if (auto st = open_scene(s); !st.ok()) notify(st.error().message, true);
            });

    // Edit
    add("Edit: Undo", shortcuts_.label(ShortcutAction::Undo), undo_.can_undo(), [this] { undo(); });
    add("Edit: Redo", shortcuts_.label(ShortcutAction::Redo), undo_.can_redo(), [this] { redo(); });
    add("Edit: Duplicate Selected", shortcuts_.label(ShortcutAction::Duplicate), !selection_.empty(), [this] { duplicate_selected(); });
    add("Edit: Group Selected", shortcuts_.label(ShortcutAction::GroupSelected), !selection_.empty(), [this] { (void)group_selected(); });
    add("Edit: Delete Selected", shortcuts_.label(ShortcutAction::Delete), !selection_.empty(), [this] { delete_selected(); });
    add("Edit: Frame Selected", shortcuts_.label(ShortcutAction::FrameSelected), !selection_.empty(), [this] { frame_selected(); });
    add("Edit: Rename Selected...", shortcuts_.label(ShortcutAction::RenameSelected), !selection_.empty() && play_state_ == PlayState::Editing, [this] { rename_popup_ = true; });
        add("Edit: Drop to Floor", shortcuts_.label(ShortcutAction::DropToFloor), !selection_.empty() && play_state_ == PlayState::Editing, [this] { drop_to_floor(); });
        add("Edit: Drop with Physics", "", !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)drop_with_physics(); });
    for (int i = 1; i <= 9; ++i) {
        add("View: Go to Camera Bookmark " + std::to_string(i), "Ctrl+" + std::to_string(i), project_.has_value(),
            [this, i] { (void)recall_camera_bookmark(i); });
        add("View: Store Camera Bookmark " + std::to_string(i), "Ctrl+Shift+" + std::to_string(i), project_.has_value(),
            [this, i] { (void)store_camera_bookmark(i); });
        add("Edit: Select Selection Set " + std::to_string(i), "Alt+" + std::to_string(i),
            project_.has_value() && play_state_ == PlayState::Editing, [this, i] { (void)recall_selection_set(i); });
        add("Edit: Store Selection Set " + std::to_string(i), "Alt+Shift+" + std::to_string(i),
            project_.has_value() && play_state_ == PlayState::Editing, [this, i] { (void)store_selection_set(i); });
    }
    add("Edit: Clear Selection", {}, !selection_.empty(), [this] { clear_selection(); });
    add("Edit: Copy", shortcuts_.label(ShortcutAction::Copy), !selection_.empty(), [this] { (void)copy_selected(); });
    add("Edit: Cut", shortcuts_.label(ShortcutAction::Cut), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)cut_selected(); });
    add("Edit: Paste", shortcuts_.label(ShortcutAction::Paste), play_state_ == PlayState::Editing, [this] { (void)paste_entities(); });
    add("Edit: Move to View", shortcuts_.label(ShortcutAction::MoveToView), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)move_selected_to_view(); });
    add("Edit: Align With View", shortcuts_.label(ShortcutAction::AlignWithView), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)align_selected_with_view(); });
    add("View: Frame All", shortcuts_.label(ShortcutAction::FrameAll), true, [this] { (void)frame_all(); });
    add("Edit: Previous Selection", shortcuts_.label(ShortcutAction::SelectionBack), can_step_selection_history(false), [this] { (void)selection_history_step(false); });
    add("Edit: Next Selection", shortcuts_.label(ShortcutAction::SelectionForward), can_step_selection_history(true), [this] { (void)selection_history_step(true); });
    add("Assets: Show Selected Object's Asset", "", !selection_.empty() && !entity_source_asset(active_scene().find(selection_.back())).is_nil(),
        [this] { (void)show_asset_in_assets(entity_source_asset(active_scene().find(selection_.back()))); });
    add("Edit: Select Parent", shortcuts_.label(ShortcutAction::SelectParent), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)select_parent(); });
    add("Edit: Select Children", shortcuts_.label(ShortcutAction::SelectChildren), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)select_children(); });
    add("Edit: Select Whole Hierarchy", "", !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)select_children(true); });
    add("Edit: Snap to Grid", "", !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)snap_selected_to_grid(); });
    add("Edit: Reset Transform", shortcuts_.label(ShortcutAction::ResetTransform), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)reset_selected_transform(); });
    for (int a = 0; a < 3; ++a) {
        const std::string ax(1, static_cast<char>('X' + a));
        const bool many = selection_.size() >= 2 && play_state_ == PlayState::Editing;
        add("Edit: Align " + ax + " Min", {}, many, [this, a] { (void)align_selected(a, AlignEdge::Min); });
        add("Edit: Align " + ax + " Center", {}, many, [this, a] { (void)align_selected(a, AlignEdge::Center); });
        add("Edit: Align " + ax + " Max", {}, many, [this, a] { (void)align_selected(a, AlignEdge::Max); });
        add("Edit: Distribute " + ax, {}, selection_.size() >= 3 && play_state_ == PlayState::Editing, [this, a] { (void)distribute_selected(a); });
        add("Edit: Distribute Gaps " + ax, {}, selection_.size() >= 3 && play_state_ == PlayState::Editing, [this, a] { (void)distribute_selected(a, true); });
    }
    add("Edit: Select All", shortcuts_.label(ShortcutAction::SelectAll), play_state_ == PlayState::Editing, [this] { (void)select_all(); });
    add("Edit: Invert Selection", shortcuts_.label(ShortcutAction::InvertSelection), play_state_ == PlayState::Editing, [this] { (void)invert_selection(); });
    add("Edit: Select Similar", shortcuts_.label(ShortcutAction::SelectSimilar), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)select_similar(); });
    add("Edit: Input Actions...", {}, project_.has_value(), [this] { show_input_actions_ = true; });

    // Entity
    const std::pair<const char*, Primitive> prims[] = {{"Empty", Primitive::Empty},
                                                       {"Cube", Primitive::Cube},
                                                       {"Sphere", Primitive::Sphere},
                                                       {"Plane", Primitive::Plane},
                                                       {"Cylinder", Primitive::Cylinder},
                                                       {"Sprite", Primitive::Sprite},
                                                       {"Camera", Primitive::Camera},
                                                       {"Directional Light", Primitive::DirectionalLight},
                                                       {"Point Light", Primitive::PointLight},
                                                       {"Spot Light", Primitive::SpotLight},
                                                       {"Area Light", Primitive::AreaLight},
                                                       {"Decal", Primitive::Decal},
                                                       {"2D Light", Primitive::Light2D},
                                                       {"Fog Volume", Primitive::FogVolume}};
    for (const auto& [label, p] : prims)
        add(std::string("Entity: Create ") + label, {}, project_.has_value(),
            [this, kind = p] { (void)create_entity(kind); });

    add("Entity: Create Terrain", {}, has_db, [this] {
        if (auto t = create_terrain(); !t) notify("cannot create terrain: " + t.error().message, true);
    });

    add("Entity: Add Mannequin M (character)", {}, has_db && editing,
        [this] { (void)add_character("mannequin_m", {}, camera_.target); });
    add("Entity: Add Ragdoll Lab", {}, has_db && editing, [this] { (void)add_ragdoll_lab(); });
    for (const particles::EffectPreset& fx : particles::effect_presets()) // ADR-0348
        add(std::format("Entity: Add Effect: {}", fx.name), {}, project_.has_value() && editing,
            [this, id = fx.id] { (void)add_effect(id, {}, camera_.target); });
    add("Entity: Make Ragdoll", {}, !selection_.empty() && can_make_ragdoll(selected()),
        [this] { (void)make_ragdoll(selected()); });
    add("Entity: Add Foot Placement", {}, !selection_.empty() && can_make_ragdoll(selected()),
        [this] { (void)add_foot_placement(selected()); });
    add("Entity: Add IK Rig", {}, !selection_.empty() && can_make_ragdoll(selected()), [this] { (void)add_ik_rig(selected()); });
    {
        const auto* anim = selection_.empty() ? nullptr : active_scene().world().get<animation::AnimatorComponent>(selected());
        add("Animation: Edit Controller", {}, editing && anim && !anim->controller.empty(), [this] { show_animation_tab(true); });
        add("Animation: New Controller", {}, editing && anim && anim->controller.empty(), [this] {
            if (auto made = create_controller(selected()); !made) notify(made.error().message, true);
            else show_animation_tab(true);
        });
    }

    // Help
    add("Help: Getting Started", {}, project_.has_value(), [this] { show_panel(Panel::GettingStarted); });
    add("Help: Search Help", shortcuts_.label(ShortcutAction::Help), true, [this] { open_help(); });
    add("Help: Keyboard Shortcuts", {}, true, [this] { open_help("Keyboard shortcuts"); });
    add("View: Hide Selected in Studio", shortcuts_.label(ShortcutAction::HideSelected), !selection_.empty() && play_state_ == PlayState::Editing, [this] { toggle_hide_selected(); });
    add("View: Lock / Unlock Selected", shortcuts_.label(ShortcutAction::ToggleLockSelected), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)toggle_lock_selected(); });
    add("View: Hide Unselected (Isolate)", shortcuts_.label(ShortcutAction::HideUnselected), !selection_.empty() && play_state_ == PlayState::Editing, [this] { (void)hide_unselected(); });
    add("View: End Isolation", "", isolating() && play_state_ == PlayState::Editing, [this] { (void)end_isolation(); });
    add("View: Show All Hidden", shortcuts_.label(ShortcutAction::ShowAllHidden), play_state_ == PlayState::Editing, [this] { show_all_editor_hidden(); });
    add("View: Bigger Interface", shortcuts_.label(ShortcutAction::ZoomIn), true, [this] { step_ui_scale(1); });
    add("View: Smaller Interface", shortcuts_.label(ShortcutAction::ZoomOut), true, [this] { step_ui_scale(-1); });
    add("View: Normal Interface Size", shortcuts_.label(ShortcutAction::ZoomReset), true, [this] { step_ui_scale(0); });
    add(theme_ == Theme::HighContrast ? "View: Dark Theme" : "View: High Contrast Theme", {}, true,
        [this] { set_theme(theme_ == Theme::HighContrast ? Theme::Dark : Theme::HighContrast); });
    add("Edit: Undo History", {}, project_.has_value(), [this] { show_panel(Panel::History); });
    add("Edit: Project Settings", {}, project_.has_value(), [this] { show_panel(Panel::ProjectSettings); });
    add("Edit: Preferences", {}, true, [this] { open_preferences(); });

    // Assets
    add("Assets: Reimport All", {}, has_db, [this] { (void)reimport_assets(); });
    add("Assets: New Material", {}, has_db, [this] { new_material_for_selection(); });
    add("Assets: New Visual Script", {}, has_db, [this] {
        if (auto id = create_graph(); !id)
            notify("cannot create visual script: " + id.error().message, true);
        else if (auto st = open_graph_editor(*id); !st.ok())
            notify(st.error().message, true);
    });
    add("Assets: New Behaviour Tree", {}, has_db, [this] {
        if (auto id = create_behavior_tree(); !id) notify("cannot create behaviour tree: " + id.error().message, true);
    });
    add("Assets: New Material Graph", {}, has_db, [this] {
        if (auto id = create_material_graph(); !id)
            notify("cannot create material graph: " + id.error().message, true);
        else if (auto st = open_graph_editor(*id); !st.ok())
            notify(st.error().message, true);
    });
    add("Assets: New Procedural Graph", {}, has_db, [this] {
        if (auto id = create_procedural_graph(); !id)
            notify("cannot create procedural graph: " + id.error().message, true);
        else if (auto st = open_graph_editor(*id); !st.ok())
            notify(st.error().message, true);
    });
    add("Assets: New Particle Graph", {}, has_db, [this] {
        if (auto id = create_particle_graph(); !id)
            notify("cannot create particle graph: " + id.error().message, true);
        else if (auto st = open_graph_editor(*id); !st.ok())
            notify(st.error().message, true);
    });
    add("Assets: New Sound Graph", {}, has_db, [this] {
        if (auto id = create_sound_graph(); !id)
            notify("cannot create sound graph: " + id.error().message, true);
        else if (auto st = open_graph_editor(*id); !st.ok())
            notify(st.error().message, true);
    });
    add("Assets: New Style Sheet", {}, has_db, [this] {
        if (auto path = create_style_sheet(); !path) notify("cannot create style sheet: " + path.error().message, true);
        else if (auto st = open_in_code_editor(*path); !st.ok()) notify(st.error().message, true);
    });
    add("Assets: New Surface Shader", {}, has_db, [this] {
        if (auto id = create_surface_shader(); !id) notify("cannot create shader: " + id.error().message, true);
    });
    if (db_) {
        for (const auto& r : db_->records()) {
            if (r.path.ends_with(".vpcg"))
                add("Open Procedural Graph: " + r.path, {}, true, [this, id = r.uuid] {
                    if (auto st = open_graph_editor(id); !st.ok()) notify(st.error().message, true);
                });
            if (r.kind == assets::AssetKind::Script && r.path.ends_with(".vgraph"))
                add("Open Visual Script: " + r.path, {}, true, [this, id = r.uuid] {
                    if (auto st = open_graph_editor(id); !st.ok()) notify(st.error().message, true);
                });
            else if (r.kind == assets::AssetKind::Shader && r.path.ends_with(".vmatgraph"))
                add("Open Material Graph: " + r.path, {}, true, [this, id = r.uuid] {
                    if (auto st = open_graph_editor(id); !st.ok()) notify(st.error().message, true);
                });
            else if (r.kind == assets::AssetKind::Material)
                add("Open Material: " + r.path, {}, true, [this, id = r.uuid] { open_material_editor(id); });
            else if (r.kind == assets::AssetKind::Prefab)
                add("Instantiate Prefab: " + r.path, {}, true, [this, id = r.uuid] { (void)instantiate_prefab(id); });
            else if (r.kind == assets::AssetKind::Model)
                add("Instantiate Model: " + r.path, {}, true, [this, id = r.uuid] { (void)instantiate_asset(id); });
        }
    }

    // View
    toggle("Viewport Icons", &show_icons_);
    toggle("Physics Colliders", &show_colliders_);
    toggle("Navigation Mesh", &show_navmesh_);
    toggle("Traffic Lanes", &show_traffic_);
    toggle("Bounds", &show_bounds_);
    toggle("IK and Foot Placement", &show_ik_);
    toggle("Bones", &show_bones_);
    toggle("Skin Weights", &show_weights_);
    add("View: Toggle Profiler", {}, true, [this] { set_show_profiler(!show_profiler_); });
    add(grid_.visible ? "View: Hide Grid" : "View: Show Grid", {}, true, [this] {
        GridSettings g = grid_;
        g.visible = !g.visible;
        set_grid(g);
    });
    add("View: Snap Move to Grid", {}, true, [this] { match_snap_to_grid(); });
    add("View: Grid to Selection", {}, !selection_.empty(), [this] { grid_to_selection(); });
    add("View: Tilt Grid to Selection", {}, !selection_.empty(), [this] { (void)tilt_grid_to_selection(); }); // ADR-1639
    add("View: Level Grid", {}, grid_frame(grid_).has_value(), [this] { level_grid(); });
    add("View: Reset Grid Origin", {}, grid_.origin != math::Vec3{}, [this] {
        GridSettings g = grid_;
        g.origin = {};
        set_grid(g);
    });
    // Window
    for (int i = 0; i < static_cast<int>(Panel::Count); ++i) {
        const auto p = static_cast<Panel>(i);
        add(std::string("Window: Show ") + panel_title(p), {}, true, [this, p] { show_panel(p); });
    }
    // Engine glossary (Studio 3): "Details", "Outliner", "Content Browser"... open the Gamut tool.
    // Only tools with a command; listed under "Coming from" so an empty search hides them.
    for (const GlossaryEntry& g : glossary()) {
        if (!g.command) continue;
        const std::string target = g.command;
        for (int k = 1; k < static_cast<int>(OtherEngine::Count); ++k) {
            const auto oe = static_cast<OtherEngine>(k);
            const char* term = glossary_term(g, oe);
            if (!term || std::string_view(term) == g.gamut) continue;
            add(std::format("Coming from {}: {} is the {}", other_engine_name(oe), term, g.gamut), {}, true,
                [this, target] { (void)run_command(target); });
        }
    }
    for (int i = 0; i < static_cast<int>(Layout::Count); ++i) {
        const auto l = static_cast<Layout>(i);
        add(std::string("Window: Layout ") + layout_name(l), {}, true, [this, l] { apply_layout(l); });
    }
    add("Window: Reset Layout", {}, true, [this] { apply_layout(layout_); });
    // Studio commands of editor plugins (ADR-0192).
    if (editor_plugins_)
        for (const auto& c : editor_plugins_->commands())
            add("Plugin: " + c.label, {}, play_state_ == PlayState::Editing, [this, id = c.id] {
                if (auto st = run_plugin_command(id); !st.ok()) notify(st.error().message, true);
            });
    add("Plugins: Reload", {}, play_state_ == PlayState::Editing && project_ && !safe_mode_, [this] { reload_plugins(); });
    for (auto tier :
         {render::QualityTier::Low, render::QualityTier::Medium, render::QualityTier::High, render::QualityTier::Ultra})
        add("View: Rendering Quality " + std::string(render::quality_tier_label(tier)), {}, quality_ != tier,
            [this, tier] {
                if (auto st = set_quality(tier); !st.ok())
                    notify("could not save quality: " + st.error().message, true);
            });

    for (const char* mode : {"off", "desktop"})
        add(std::string("View: Texture Preview ") + (std::string_view(mode) == "off" ? "Cooked" : std::string("As Shipped (") + mode + ")"), {},
            project_.has_value() && texture_preview_ != mode, [this, mode] {
                if (auto st = set_texture_preview(mode); !st.ok()) notify("texture preview: " + st.error().message, true);
            });

    for (const render::DebugView v : {render::DebugView::None, render::DebugView::BaseColor, render::DebugView::Normals,
                                      render::DebugView::Roughness, render::DebugView::Metallic, render::DebugView::LightingOnly,
                                      render::DebugView::Wireframe, render::DebugView::Lod,
                                      render::DebugView::TexelDensity}) {
        std::string name(render::debug_view_name(v));
        name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        add("View Mode: " + name, {}, true, [this, v] {
            set_reference_view(false);
            set_debug_view(v);
        });
    }
    add("View Mode: Path Traced (Reference)", {}, true, [this] { set_reference_view(!reference_view_); });
    add("View: Toggle Overdraw View", {}, true, [this] {
        set_debug_view(debug_view_ == render::DebugView::Overdraw ? render::DebugView::None
                                                                  : render::DebugView::Overdraw);
    });

    // Play
    add("Play: Play", shortcuts_.label(ShortcutAction::PlayStop), project_.has_value() && play_state_ != PlayState::Playing, [this] { play(); });
    add("Play: Pause", {}, play_state_ == PlayState::Playing, [this] { pause(); });
    add("Play: Stop", shortcuts_.label(ShortcutAction::PlayStop), !editing, [this] { stop(); });
    add("Play: Step Frame", shortcuts_.label(ShortcutAction::StepFrame), can_step_frame(), [this] { (void)step_frame(); });
    for (const float k : {0.25f, 0.5f, 1.0f, 2.0f})
        add(std::format("Play: Time Scale {}x", k), {}, true, [this, k] { set_play_time_scale(k); });
    add("Play: Play as Host", {}, editing && project_.has_value(), [this] { play_host(); });
    if (project_) { // ADR-0561
        add("Play: Language Project Default", {}, true, [this] { (void)set_play_locale({}); });
        for (const auto& code : project_locales())
            add("Play: Language " + code, {}, true, [this, code] {
                if (!set_play_locale(code)) notify("the running game has no string table for '" + code + "'", true);
            });
        add("Play: Pseudo-Localization", {}, true, [this] {
            if (!set_play_locale(std::string(gameui::kPseudoLocale))) notify("pseudo-localization: no string tables to translate", true);
        });
    }

    // Entities of the scene shown in the panels: select and frame.
    if (project_) {
        Scene& s = active_scene();
        std::size_t n = 0;
        s.world().each<Name>([&](Entity e, const Name& name) {
            if (n++ >= 5000 || name.value.empty()) return;
            const Uuid id = s.uuid(e);
            add("Select: " + name.value, {}, true, [this, id] {
                const Entity found = active_scene().find(id);
                if (found.is_null()) return;
                select(found);
                frame_selected();
            });
        });
    }
    return out;
}

std::vector<EditorCommand> Editor::find_commands(std::string_view query, std::size_t limit) {
    std::vector<EditorCommand> all = commands();
    std::vector<std::pair<int, std::size_t>> scored;
    const bool empty = std::all_of(query.begin(), query.end(), [](char c) { return c == ' '; });
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (!all[i].enabled) continue;
        if (empty) {
            // Without a query list actions, not every asset and entity.
            if (all[i].name.starts_with("Select: ") || all[i].name.starts_with("Open ") ||
                all[i].name.starts_with("Instantiate ") || all[i].name.starts_with("Coming from "))
                continue;
            scored.emplace_back(0, i);
            continue;
        }
        const int sc = fuzzy_match_score(query, all[i].name);
        if (sc >= 0) scored.emplace_back(sc, i);
    }
    std::stable_sort(scored.begin(), scored.end(), [&](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return all[a.second].name < all[b.second].name;
    });
    std::vector<EditorCommand> out;
    for (std::size_t k = 0; k < scored.size() && out.size() < limit; ++k)
        out.push_back(std::move(all[scored[k].second]));
    return out;
}

bool Editor::run_command(std::string_view name) {
    for (auto& c : commands()) {
        if (!c.enabled || c.name.size() != name.size()) continue;
        if (!std::equal(c.name.begin(), c.name.end(), name.begin(),
                        [](char a, char b) { return lower(a) == lower(b); }))
            continue;
        if (c.run) c.run();
        return true;
    }
    return false;
}

void Editor::draw_command_palette() {
    if (!palette_open_) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = std::min(640.0f, vp->WorkSize.x - 40.0f);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + (vp->WorkSize.x - width) * 0.5f, vp->WorkPos.y + 40),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, 0), ImGuiCond_Always);
    if (palette_focus_) ImGui::SetNextWindowFocus();
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize;
    if (!ImGui::Begin("##CommandPalette", nullptr, flags)) {
        ImGui::End();
        return;
    }
    if (palette_focus_) {
        ImGui::SetKeyboardFocusHere();
        palette_focus_ = false;
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##query", "Type a command, scene, asset or entity name...", &palette_query_))
        palette_index_ = 0;
    auto results = find_commands(palette_query_, 14);
    const int count = static_cast<int>(results.size());
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) palette_index_ = count ? (palette_index_ + 1) % count : 0;
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) palette_index_ = count ? (palette_index_ + count - 1) % count : 0;
    palette_index_ = std::clamp(palette_index_, 0, std::max(count - 1, 0));
    int run = -1;
    if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) run = palette_index_;
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape);
    ImGui::Separator();
    if (results.empty()) ImGui::TextDisabled("No matching commands");
    for (int i = 0; i < count; ++i) {
        ImGui::PushID(i);
        const auto& c = results[static_cast<std::size_t>(i)];
        if (ImGui::Selectable(c.name.c_str(), i == palette_index_, ImGuiSelectableFlags_AllowOverlap)) run = i;
        if (!c.shortcut.empty()) {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(c.shortcut.c_str()).x);
            ImGui::TextDisabled("%s", c.shortcut.c_str());
        }
        ImGui::PopID();
    }
    // The palette keeps keyboard focus while open (it is modal for the keyboard); clicking
    // outside closes it.
    const bool hovered =
        ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    if (!hovered && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
        close = true;
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) palette_focus_ = true;
    ImGui::End();
    if (run >= 0 && run < count) {
        palette_open_ = false;
        if (results[static_cast<std::size_t>(run)].run) results[static_cast<std::size_t>(run)].run();
    } else if (close) {
        palette_open_ = false;
    }
}

} // namespace gamut::editor
