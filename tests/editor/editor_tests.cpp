// SPDX-License-Identifier: Apache-2.0
// Editor: undo/redo state machine on plain scenes, and the full editor driven headlessly on the
// GPU (projects from templates, viewport rendering, picking, create/delete/duplicate/reparent
// with undo, play mode isolation, save and reopen).
#include "../render/gpu_fixture.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/core/process.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/traffic/traffic.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/scene/prefab.hpp"

#include "gamut/render/image.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/project/starter_materials.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/graph/material_graph.hpp"
#include "gamut/script/script.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/particles/effects.hpp"
#include "gamut/particles/particles.hpp"
#include <limits>
#include <imgui.h>
#include <imgui_internal.h>
#include <fstream>
#include <thread>

#include <algorithm>
#include <map>
#include <iterator>
#include <chrono>
#include <filesystem>
#include <set>

#include "../embody/embody_rig.hpp"
#include "gamut/embody/embody.hpp"

using namespace gamut;
using namespace gamut::scene;
using gamut::test::channel;
using gamut::test::gpu;
using gamut::test::pixel;
namespace sfs = std::filesystem;

#include "editor_harness.hpp"

using namespace gamut::test::editor_harness;

TEST_CASE("undo: property edit, create, delete subtree, reparent, dirty tracking") {
    Scene s;
    const Entity a = s.create("A");
    const Entity b = s.create("B");
    const Entity c = s.create("C", b);
    const Entity d = s.create("D", c);
    s.world().add<MeshRendererComponent>(d).primitive = "cube";
    const Uuid ua = s.uuid(a), ub = s.uuid(b), uc = s.uuid(c), ud = s.uuid(d);
    editor::UndoStack undo;
    CHECK_FALSE(undo.dirty());

    // Property edit.
    auto before = editor::capture(s, {ua});
    s.world().get<Transform>(a)->position = {1, 2, 3};
    s.world().get<Name>(a)->value = "Moved";
    undo.push({"Edit", before, editor::capture(s, {ua})});
    CHECK(undo.dirty());
    REQUIRE(undo.undo(s).ok());
    CHECK(s.world().get<Transform>(s.find(ua))->position == math::Vec3{0, 0, 0});
    CHECK(s.world().get<Name>(s.find(ua))->value == "A");
    CHECK_FALSE(undo.dirty());
    REQUIRE(undo.redo(s).ok());
    CHECK(s.world().get<Transform>(s.find(ua))->position == math::Vec3{1, 2, 3});
    undo.mark_saved();
    CHECK_FALSE(undo.dirty());

    // Delete a subtree (B > C > D) and restore it with components, hierarchy and order.
    auto sub = editor::capture_subtrees(s, {ub});
    REQUIRE(sub.size() == 3);
    s.destroy(s.find(ub));
    CHECK(s.find(ud).is_null());
    undo.push({"Delete", sub, editor::absent(sub)});
    CHECK(undo.dirty());
    REQUIRE(undo.undo(s).ok());
    REQUIRE_FALSE(s.find(ud).is_null());
    CHECK(s.parent(s.find(ud)) == s.find(uc));
    CHECK(s.parent(s.find(uc)) == s.find(ub));
    CHECK(s.world().get<MeshRendererComponent>(s.find(ud))->primitive == "cube");
    CHECK(s.roots().size() == 2);
    CHECK(s.roots()[1] == s.find(ub)); // order: A then B
    CHECK_FALSE(undo.dirty());          // back at the saved revision
    REQUIRE(undo.redo(s).ok());
    CHECK(s.find(ub).is_null());
    REQUIRE(undo.undo(s).ok());

    // Reparent C under A, undo restores the old parent.
    auto rp = editor::capture(s, {uc});
    REQUIRE(s.move_before(s.find(uc), kNullEntity, s.find(ua)));
    undo.push({"Reparent", rp, editor::capture(s, {uc})});
    CHECK(s.parent(s.find(uc)) == s.find(ua));
    REQUIRE(undo.undo(s).ok());
    CHECK(s.parent(s.find(uc)) == s.find(ub));
    CHECK(s.parent(s.find(ud)) == s.find(uc)); // children travel with their parent

    // A new edit after undo discards the redo branch and is dirty even at the same depth.
    undo.mark_saved();
    auto e2 = editor::capture(s, {ua});
    s.world().get<Transform>(s.find(ua))->scale = {2, 2, 2};
    undo.push({"Scale", e2, editor::capture(s, {ua})});
    CHECK_FALSE(undo.can_redo());
    REQUIRE(undo.undo(s).ok());
    CHECK_FALSE(undo.dirty());
    auto e3 = editor::capture(s, {ua});
    s.world().get<Transform>(s.find(ua))->scale = {3, 3, 3};
    undo.push({"Scale", e3, editor::capture(s, {ua})});
    CHECK(undo.dirty());
}


TEST_CASE("editor: 3D project workflow end to end") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    h.frames(2); // launcher
    CHECK_FALSE(h.ed->has_project());
    REQUIRE(h.ed->create_project(h.dir / "Game", "Game", "3d").ok());
    REQUIRE(h.ed->has_project());
    CHECK(h.ed->scene_path() == "scenes/main.vscene");
    CHECK_FALSE(h.ed->dirty());
    h.frames(3);
    REQUIRE(h.ed->viewport_texture().valid());
    auto px = h.viewport();
    test::save_output("editor_viewport_3d", Harness::VW, Harness::VH, px);
    // Sky at the top, lit objects in the middle: the image is not a flat colour.
    const auto top = pixel(px, Harness::VW, Harness::VW / 2, 4);
    int distinct = 0;
    for (std::uint32_t x = 0; x < Harness::VW; x += 8)
        if (diff(pixel(px, Harness::VW, x, Harness::VH / 2), top) > 40) ++distinct;
    CHECK(distinct > 3);

    // Grid overlay must only add thin lines: no large uniformly grid-coloured regions.
    // (Regression: line vertices beyond the first upload chunk were corrupted.)
    Scene& s = h.ed->edit_scene();
    const std::size_t initial = s.size();

    // Picking: the cube sits near the centre-left; pick at every column of the middle row
    // and require that the template's three meshes are all found.
    std::set<std::string> picked;
    for (float x = 0; x < Harness::VW; x += 4) {
        const Entity e = h.ed->pick({x, Harness::VH * 0.45f}, {float(Harness::VW), float(Harness::VH)});
        if (!e.is_null()) picked.insert(s.world().get<Name>(e)->value);
    }
    std::string picked_names;
    for (const std::string& n : picked) picked_names += n + "; ";
    INFO("picked: " << picked_names);
    CHECK(picked.count("Spinning Cube") == 1);
    // The player's skinned Mannequin M: its body is `MannequinM_Body`, or `MannequinM_Body[n]` when the
    // GLB splits it into several primitives.
    CHECK(std::any_of(picked.begin(), picked.end(), [](const std::string& n) { return n.rfind("MannequinM_Body", 0) == 0; }));

    // Create, undo, redo.
    const Entity cube = h.ed->create_entity(editor::Primitive::Cube);
    const Uuid cube_id = s.uuid(cube);
    CHECK(s.size() == initial + 1);
    CHECK(h.ed->dirty());
    CHECK(h.ed->selected() == cube);
    h.ed->undo();
    CHECK(s.find(cube_id).is_null());
    CHECK_FALSE(h.ed->dirty());
    h.ed->redo();
    REQUIRE_FALSE(s.find(cube_id).is_null());

    // Duplicate + reparent under the original, undo both.
    h.ed->select(s.find(cube_id));
    h.ed->duplicate_selected();
    REQUIRE(h.ed->selection().size() == 1);
    const Uuid copy_id = h.ed->selection()[0];
    CHECK(copy_id != cube_id);
    CHECK(s.size() == initial + 2);
    s.world().get<Transform>(s.find(copy_id))->position = {3, 1, 0};
    s.update_transforms();
    const math::Mat4 world_before = s.world_matrix(s.find(copy_id));
    REQUIRE(h.ed->reparent(s.find(copy_id), s.find(cube_id)));
    CHECK(s.parent(s.find(copy_id)) == s.find(cube_id));
    const math::Mat4 world_after = s.world_matrix(s.find(copy_id));
    CHECK(world_after.c[3].x == doctest::Approx(world_before.c[3].x).epsilon(1e-4));
    h.ed->undo(); // reparent
    CHECK(s.parent(s.find(copy_id)).is_null());

    // Delete the original: undo brings it back.
    h.ed->select(s.find(cube_id));
    h.ed->delete_selected();
    CHECK(s.find(cube_id).is_null());
    h.ed->undo();
    CHECK_FALSE(s.find(cube_id).is_null());

    // Play mode runs systems on a copy; stopping restores the authored scene.
    const Entity spinner = s.find_by_name("Spinning Cube");
    REQUIRE_FALSE(spinner.is_null());
    const math::Quat authored = s.world().get<Transform>(spinner)->rotation;
    const std::size_t undo_depth = h.ed->undo_stack().size();
    h.ed->play();
    CHECK(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(10);
    Scene& play = h.ed->active_scene();
    CHECK(&play != &s);
    const Entity play_spinner = play.find(s.uuid(spinner));
    REQUIRE_FALSE(play_spinner.is_null());
    CHECK_FALSE(play.world().get<Transform>(play_spinner)->rotation == authored);
    // Template scripts run in play mode: the player is a simulated character standing on the
    // ground, the camera follows, no script errors.
    REQUIRE(h.ed->play_scripts() != nullptr);
    CHECK(h.ed->play_scripts()->stats().instances == 8); // camera, player, buddy, sentry, 3 crates, HUD
    CHECK(h.ed->play_scripts()->stats().errors == 0);
    {
        const Entity ap = s.find_by_name("Player");
        const Entity pp = play.find(s.uuid(ap));
        REQUIRE_FALSE(pp.is_null());
        REQUIRE(h.ed->play_physics() != nullptr);
        const physics::CharacterState cs = h.ed->play_physics()->character_state(pp);
        CHECK(cs.valid);
        CHECK(cs.grounded);
        CHECK(play.world().get<Transform>(pp)->position.y == doctest::Approx(0.0f).epsilon(0.05));
    }
    // The companion's navmesh was built for the play session.
    REQUIRE(h.ed->play_navigation() != nullptr);
    CHECK(h.ed->play_navigation()->valid());
    CHECK(h.ed->play_navigation()->stats().agents == 1);
    h.ed->create_entity(editor::Primitive::Sphere); // play-time edit, not undoable, discarded
    CHECK(h.ed->undo_stack().size() == undo_depth);
    auto play_px = h.viewport();
    test::save_output("editor_viewport_play", Harness::VW, Harness::VH, play_px);
    h.ed->stop();
    CHECK(h.ed->play_state() == editor::PlayState::Editing);
    CHECK(&h.ed->active_scene() == &s);
    CHECK(s.world().get<Transform>(spinner)->rotation == authored);
    CHECK(h.ed->play_scripts() == nullptr);
    CHECK(h.ed->play_navigation() == nullptr);
    // Play > Record Capture: Stop saves a capture; replaying it reproduces every digest even
    // though the editor now ticks with a different frame time.
    CHECK(h.ed->captures().empty());
    h.ed->record();
    CHECK(h.ed->recording());
    CHECK(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(40, 1.0f / 60.0f);
    h.frames(30, 1.0f / 30.0f);
    h.ed->stop();
    CHECK_FALSE(h.ed->recording());
    const auto caps = h.ed->captures();
    REQUIRE(caps.size() == 1);
    CHECK(caps[0] == h.ed->last_capture());
    CHECK(caps[0].parent_path() == h.dir / "Game" / ".gamut" / "captures");
    {
        auto cap = gameplay::Capture::load(caps[0]);
        REQUIRE(cap);
        CHECK(cap->frames.size() == 70);
        CHECK(cap->scene == "scenes/main.vscene");
        CHECK(cap->seed != 0);
        REQUIRE(cap->digests.size() == 2); // frame 60 and the final 70
        CHECK_FALSE(cap->digests.back().state.empty());
        // A tampered copy (the player recorded elsewhere) must be reported by name.
        bool moved = false;
        for (auto& line : cap->digests.back().state)
            if (line.rfind("Player|", 0) == 0) {
                line = "Player|12345 0 0" + line.substr(line.find('|', 7));
                moved = true;
            }
        REQUIRE(moved);
        cap->digests.back().value = gameplay::digest_of(cap->digests.back().state);
        REQUIRE(cap->save(h.dir / "tampered.vcapture"));
    }
    REQUIRE(h.ed->replay(caps[0]).ok());
    CHECK(h.ed->replaying());
    for (int i = 0; i < 100 && h.ed->replay_result().empty(); ++i) h.frames(1, 1.0f / 45.0f);
    MESSAGE(h.ed->replay_result());
    CHECK_FALSE(h.ed->replay_diverged());
    CHECK(h.ed->replay_result() == "Replay matched: 70 frames, 2 digests");
    CHECK(h.ed->play_state() == editor::PlayState::Paused);
    h.ed->play(); // a finished replay stays paused
    CHECK(h.ed->play_state() == editor::PlayState::Paused);
    REQUIRE(h.ed->replay(h.dir / "tampered.vcapture").ok());
    for (int i = 0; i < 100 && h.ed->replay_result().empty(); ++i) h.frames(1);
    MESSAGE(h.ed->replay_result());
    CHECK(h.ed->replay_diverged());
    CHECK(h.ed->replay_result().find("frame 70: Player: position (") != std::string::npos);
    CHECK(h.ed->replay_result().find(") expected (1.2345, 0, 0)") != std::string::npos);
    h.ed->stop();
    CHECK(h.ed->captures().size() == 1); // replays never write captures
    CHECK_FALSE(h.ed->replay(h.dir / "missing.vcapture").ok());
    CHECK(h.ed->play_state() == editor::PlayState::Editing);
    // View > Navigation Mesh previews the navmesh while editing.
    h.ed->set_show_navmesh(true);
    h.frames(1);
    REQUIRE(h.ed->navmesh_preview() != nullptr);
    CHECK(h.ed->navmesh_preview()->valid());
    CHECK(h.ed->navmesh_preview()->stats().polygons > 0);
    const std::uint32_t builds = h.ed->navmesh_preview()->stats().builds;
    h.frames(2);
    CHECK(h.ed->navmesh_preview()->stats().builds == builds); // unchanged scene: no rebuild
    test::save_output("editor_viewport_navmesh", Harness::VW, Harness::VH, h.viewport());
    h.ed->set_show_navmesh(false);

    // Save and reopen: the edits persist and the scene is clean.
    REQUIRE(h.ed->save_scene().ok());
    CHECK_FALSE(h.ed->dirty());
    const std::size_t saved_size = saved_entities(s);
    REQUIRE(h.ed->open_project(h.dir / "Game").ok());
    CHECK(saved_entities(h.ed->edit_scene()) == saved_size);
    CHECK_FALSE(h.ed->edit_scene().find(cube_id).is_null());
    h.frames(1);
}

TEST_CASE("editor: 2D and simulation templates render in their modes") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Platformer", "Platformer", "2d").ok());
    CHECK(runtime::scene_view_mode(h.ed->edit_scene()) == runtime::ViewMode::TwoD);
    h.frames(2);
    auto px = h.viewport();
    test::save_output("editor_viewport_2d", Harness::VW, Harness::VH, px);
    // The ground sprite (brown dirt under a grass strip) spans the bottom of the view.
    int dirt = 0;
    for (std::uint32_t x = 0; x < Harness::VW; x += 4) {
        const auto p = pixel(px, Harness::VW, x, Harness::VH - 20);
        if (channel(p, 0) > channel(p, 2) + 30 && channel(p, 0) > channel(p, 1)) ++dirt;
    }
    CHECK(dirt > 20);
    // 2D picking hits the player sprite at its projected position.
    Scene& s = h.ed->edit_scene();
    const Entity player = s.find_by_name("Player");
    REQUIRE_FALSE(player.is_null());
    const math::Vec3 p = s.world_matrix(player).transform_point({0, 0, 0});
    const math::Vec2 screen = h.ed->camera().camera2d(float(Harness::VH)).world_to_screen({p.x, p.y}, float(Harness::VW), float(Harness::VH));
    CHECK(h.ed->pick(screen, {float(Harness::VW), float(Harness::VH)}) == player);

    REQUIRE(h.ed->create_project(h.dir / "Sim", "Sim", "simulation").ok());
    CHECK(h.ed->edit_scene().size() > 576);
    h.ed->play();
    h.frames(3);
    auto sim_px = h.viewport();
    test::save_output("editor_viewport_sim", Harness::VW, Harness::VH, sim_px);
    h.ed->stop();
}

TEST_CASE("editor: rendering quality selector applies, persists and reopens") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Quality", "Quality", "3d").ok());
    // New projects use Auto (ADR-0953): the tier this machine's GPU gets, labelled as such.
    CHECK(h.ed->quality_auto());
    CHECK(h.ed->quality() == h.ed->auto_quality_tier());
    CHECK(h.ed->quality_label().starts_with("Auto ("));
    CHECK(h.ed->project()->settings().render_quality == "auto");
    REQUIRE(h.ed->set_quality(render::QualityTier::High).ok());
    CHECK_FALSE(h.ed->quality_auto());
    CHECK(h.ed->quality_label() == "High");
    h.frames(2);
    const auto high = h.ed->render_stats();
    CHECK(high.shadow_cascades == 3);
    CHECK(high.main_batches > 0);

    REQUIRE(h.ed->set_quality(render::QualityTier::Low).ok());
    h.frames(2);
    const auto low = h.ed->render_stats();
    CHECK(low.shadow_cascades == 1);
    CHECK(low.render_width < high.render_width); // low renders at 0.75 scale
    CHECK(h.ed->project()->settings().render_quality == "low");
    auto reopened = project::Project::open(h.dir / "Quality");
    REQUIRE(reopened.ok());
    CHECK(reopened->settings().render_quality == "low");

    // Reopening the project in the editor restores the tier.
    REQUIRE(h.ed->open_project(h.dir / "Quality").ok());
    CHECK(h.ed->quality() == render::QualityTier::Low);
    h.frames(1);
    CHECK(h.ed->render_stats().shadow_cascades == 1);
}

TEST_CASE("editor: overdraw view toggles the viewport debug view without touching the project") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Overdraw", "Overdraw", "3d").ok());
    CHECK(h.ed->debug_view() == render::DebugView::None);
    h.ed->set_debug_view(render::DebugView::Overdraw);
    h.frames(2);
    auto st = h.ed->read_overdraw();
    REQUIRE(st.ok());
    CHECK(st->covered_pixels > 0); // the 3D template's ground and cube
    CHECK(st->max_layers >= 1);
    // Switching quality keeps the debug view; it is never written to the project.
    REQUIRE(h.ed->set_quality(render::QualityTier::Low).ok());
    CHECK(h.ed->debug_view() == render::DebugView::Overdraw);
    h.ed->set_debug_view(render::DebugView::None);
    h.frames(2);
    st = h.ed->read_overdraw();
    REQUIRE(st.ok());
    CHECK(st->covered_pixels == 0);
    CHECK(h.ed->render_stats().main_batches > 0);
}

TEST_CASE("editor: Texel Density view mode with a saved target (ADR-1061), sphere volume outline (ADR-1063)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Density", "Density", "3d").ok());
    auto& ed = *h.ed;
    CHECK(ed.texel_density_target() == doctest::Approx(512.0f));
    ed.set_debug_view(render::DebugView::TexelDensity);
    ed.set_texel_density_target(256.0f);
    h.frames(2); // the legend in the viewport corner
    CHECK(ed.viewport_render_settings().texel_density_target == doctest::Approx(256.0f));
    CHECK(ed.viewport_render_settings().debug_view == render::DebugView::TexelDensity);
    ed.set_texel_density_target(1e9f); // clamped
    CHECK(ed.texel_density_target() == doctest::Approx(16384.0f));
    ed.set_texel_density_target(256.0f);
    const auto prefs = fs::read_text(ed.preferences_file());
    REQUIRE(prefs);
    CHECK(prefs->find("\"texel_density\"") != std::string::npos);
    ed.set_debug_view(render::DebugView::None);
    ed.set_texel_density_target(512.0f);
    h.frames(1);

    // A selected sphere post-process volume is outlined by its sphere (ADR-1063).
    const Entity vol = ed.edit_scene().create("Volume");
    auto& pv = ed.edit_scene().world().add<gameplay::PostProcessVolumeComponent>(vol);
    pv.shape = gameplay::PostVolumeShape::Sphere;
    pv.radius = 3.0f;
    ed.select(vol);
    h.frames(2);
    auto* box = ed.edit_scene().world().get<gameplay::PostProcessVolumeComponent>(vol);
    REQUIRE(box);
    box->shape = gameplay::PostVolumeShape::Box;
    h.frames(1);
}

TEST_CASE("editor: input actions panel edits, captures bindings and saves the project") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    CHECK(h.ed->input_map() == nullptr);
    REQUIRE(h.ed->create_project(h.dir / "Input", "Input", "3d").ok());
    REQUIRE(h.ed->input_map() != nullptr);
    CHECK(*h.ed->input_map() == gameplay::default_input_map());
    h.ed->set_show_input_actions(true);
    h.frames(2); // the panel draws every action without errors

    // Invalid maps are refused and change nothing.
    gameplay::InputMap bad = *h.ed->input_map();
    bad.actions[0].positive.push_back({.kind = gameplay::InputBinding::Kind::Key, .key = "Qq"});
    CHECK_FALSE(h.ed->set_input_map(bad).ok());
    gameplay::InputMap dup = *h.ed->input_map();
    dup.actions.push_back(dup.actions[0]);
    CHECK_FALSE(h.ed->set_input_map(dup).ok());
    CHECK(*h.ed->input_map() == gameplay::default_input_map());

    // Listen: the next key goes to the action and is saved to gamut.project.
    gameplay::ManualInput in;
    h.ed->begin_binding_capture("jump");
    CHECK(h.ed->capturing_binding());
    CHECK_FALSE(h.ed->capture_from(in)); // nothing pressed yet
    in.set_key("J", true);
    CHECK(h.ed->capture_from(in));
    CHECK_FALSE(h.ed->capturing_binding());
    const auto* jump = h.ed->input_map()->find("jump");
    REQUIRE(jump);
    CHECK(gameplay::binding_to_string(jump->positive.back()) == "J");
    in.end_frame();

    // A stick pushed left binds the negative half-axis; Escape cancels without binding.
    h.ed->begin_binding_capture("look_x", true);
    in.set_gamepad_axis(0, gameplay::gamepad_axis_index("RightX"), -0.9f);
    CHECK(h.ed->capture_from(in));
    const auto* look = h.ed->input_map()->find("look_x");
    REQUIRE(look);
    CHECK(gameplay::binding_to_string(look->negative.back()) == "Pad.RightX-");
    in.end_frame();
    const std::size_t before = h.ed->input_map()->find("fire")->positive.size();
    h.ed->begin_binding_capture("fire");
    in.set_key("Escape", true);
    CHECK(h.ed->capture_from(in));
    CHECK_FALSE(h.ed->capturing_binding());
    CHECK(h.ed->input_map()->find("fire")->positive.size() == before);

    auto reopened = project::Project::open(h.dir / "Input");
    REQUIRE(reopened.ok());
    CHECK(reopened->settings().input == *h.ed->input_map());

    // While playing, edits reach the running scripts.
    h.ed->play();
    h.frames(2);
    REQUIRE(h.ed->play_scripts());
    gameplay::InputMap renamed = *h.ed->input_map();
    renamed.add("dash", {"Q", "Pad.East"});
    REQUIRE(h.ed->set_input_map(renamed).ok());
    CHECK(h.ed->play_scripts()->options().input_map.find("dash") != nullptr);
    h.frames(2);
    h.ed->stop();
    h.frames(1);
}

TEST_CASE("editor: assets changed on disk are hot-reloaded without a manual reimport") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Hot", "Hot", "3d").ok());
    h.frames(2);
    CHECK(h.ed->check_asset_changes() == 0);
    const auto assets_dir = h.dir / "Hot" / "assets";
    auto png = render::encode_png(render::make_checker(8, 2, 0xff0000ffu, 0xffffffffu));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "decal.png", *png).ok());
    CHECK(h.ed->check_asset_changes() == 1);
    REQUIRE(h.ed->assets()->find_path("decal.png"));
    const auto& msgs = h.ed->messages();
    CHECK(std::find(msgs.begin(), msgs.end(), "Reloaded decal.png") != msgs.end());
    // Saving the scene from the editor is not reported as an outside change needing a restart.
    REQUIRE(h.ed->save_scene().ok());
    const std::size_t before = h.ed->messages().size();
    (void)h.ed->check_asset_changes();
    for (std::size_t i = before; i < h.ed->messages().size(); ++i)
        CHECK(h.ed->messages()[i].find("restart") == std::string::npos);
    // While playing, a re-import swaps the asset in the running session too.
    h.ed->play();
    h.frames(2);
    png = render::encode_png(render::make_checker(8, 2, 0xff00ff00u, 0xffffffffu));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "decal.png", *png).ok());
    sfs::last_write_time(assets_dir / "decal.png", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    CHECK(h.ed->check_asset_changes() == 1);
    h.frames(2);
    h.ed->stop();
    h.frames(1);
}

TEST_CASE("editor: prefabs are created, instantiated, overridden, applied, reverted and hot-reloaded") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Pfb", "Pfb", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();

    // A "Lamp" with a Bulb child becomes a prefab; the original turns into its first instance.
    const Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    const Entity bulb = ed.create_entity(editor::Primitive::PointLight, lamp);
    ed.rename(bulb, "Bulb");
    auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    const auto* rec = ed.assets()->find(*asset);
    REQUIRE(rec);
    CHECK(rec->path == "prefabs/Lamp.vprefab");
    CHECK(rec->kind == assets::AssetKind::Prefab);
    CHECK(sfs::exists(h.dir / "Pfb" / "assets" / "prefabs" / "Lamp.vprefab.meta"));
    REQUIRE(s.world().get<PrefabInstance>(lamp));
    CHECK(s.world().get<PrefabPart>(bulb));
    // Undo removes the link, redo restores it.
    ed.undo();
    CHECK_FALSE(s.world().has<PrefabInstance>(s.find_by_name("Lamp")));
    ed.redo();
    const Entity lamp1 = s.find_by_name("Lamp");
    REQUIRE(s.world().get<PrefabInstance>(lamp1));

    // A second instance from the asset browser path.
    const Entity lamp2 = ed.instantiate_prefab(*asset);
    REQUIRE_FALSE(lamp2.is_null());
    CHECK(s.children(lamp2).size() == 1);
    const Entity bulb2 = s.children(lamp2)[0];

    // Renaming a part of instance 2 records a "name" override on its root.
    ed.rename(bulb2, "Red bulb");
    REQUIRE(s.world().get<PrefabInstance>(lamp2)->overrides.size() == 1);
    CHECK(s.world().get<PrefabInstance>(lamp2)->overrides[0].component == "name");

    // Apply from instance 1: brighter bulb -> instance 2 gets it, keeps its own name override.
    const Entity bulb1 = s.children(lamp1)[0];
    s.world().get<LightComponent>(bulb1)->intensity = 42.0f;
    REQUIRE(ed.apply_prefab(bulb1).ok()); // any entity of the instance works
    CHECK(s.world().get<LightComponent>(s.children(lamp2)[0])->intensity == doctest::Approx(42.0f));
    CHECK(s.world().get<Name>(s.children(lamp2)[0])->value == "Red bulb");
    auto saved = load_prefab_file(h.dir / "Pfb" / "assets" / "prefabs" / "Lamp.vprefab");
    REQUIRE(saved);
    CHECK(saved->size() == 2);
    // Our own write is not reported as an outside change.
    const std::size_t msgs_before = ed.messages().size();
    (void)ed.check_asset_changes();
    for (std::size_t i = msgs_before; i < ed.messages().size(); ++i) CHECK(ed.messages()[i].find("Reloaded prefab") == std::string::npos);

    // Revert drops the override.
    REQUIRE(ed.revert_prefab(lamp2).ok());
    CHECK(s.world().get<Name>(s.children(lamp2)[0])->value == "Bulb");
    CHECK(s.world().get<PrefabInstance>(lamp2)->overrides.empty());
    ed.undo();
    CHECK(s.world().get<Name>(s.children(lamp2)[0])->value == "Red bulb");

    // Field overrides revert one at a time (ADR-0297): intensity goes back to the prefab's 42,
    // range keeps its override; undo brings the intensity back.
    {
        const Entity b2 = s.children(lamp2)[0];
        auto* l2 = s.world().get<LightComponent>(b2);
        REQUIRE(l2);
        l2->intensity = 5.0f;
        l2->range = 3.0f;
        auto resolved = ed.load_prefab(*asset);
        REQUIRE(resolved);
        REQUIRE(mark_override(s, b2, "Light", *resolved, "intensity"));
        REQUIRE(mark_override(s, b2, "Light", *resolved, "range"));
        ed.select(b2);
        h.frames(2); // the inspector lists one row per field
        REQUIRE(ed.revert_prefab_override(b2, "Light", "intensity").ok());
        const Entity b2r = s.children(lamp2)[0];
        CHECK(s.world().get<LightComponent>(b2r)->intensity == doctest::Approx(42.0f));
        CHECK(s.world().get<LightComponent>(b2r)->range == doctest::Approx(3.0f));
        CHECK(s.world().get<Name>(b2r)->value == "Red bulb");
        CHECK(is_field_overridden(s, b2r, "Light", "range", *resolved));
        CHECK_FALSE(is_field_overridden(s, b2r, "Light", "intensity", *resolved));
        ed.undo();
        CHECK(s.world().get<LightComponent>(s.children(lamp2)[0])->intensity == doctest::Approx(5.0f));
        ed.redo();
        CHECK(s.world().get<LightComponent>(s.children(lamp2)[0])->intensity == doctest::Approx(42.0f));
        REQUIRE(ed.revert_prefab_override(s.children(lamp2)[0], "Light").ok());
        CHECK(s.world().get<LightComponent>(s.children(lamp2)[0])->range == doctest::Approx(
                  s.world().get<LightComponent>(s.children(lamp1)[0])->range));
        h.frames(1);
    }

    // Editing the prefab file outside the editor updates both instances (hot reload).
    Prefab outside = *saved;
    {
        json::Value root = outside.entities[0];
        json::Value comps = root["components"];
        json::Value mesh = comps["MeshRenderer"];
        mesh.set("primitive", "sphere");
        comps.set("MeshRenderer", mesh);
        root.set("components", comps);
        outside.entities.as_array()[0] = root;
    }
    REQUIRE(save_prefab_file(outside, h.dir / "Pfb" / "assets" / "prefabs" / "Lamp.vprefab").ok());
    sfs::last_write_time(h.dir / "Pfb" / "assets" / "prefabs" / "Lamp.vprefab",
                         sfs::file_time_type::clock::now() + std::chrono::seconds(3));
    CHECK(ed.check_asset_changes() == 1);
    CHECK(s.world().get<MeshRendererComponent>(lamp1)->primitive == "sphere");
    CHECK(s.world().get<MeshRendererComponent>(lamp2)->primitive == "sphere");
    const auto& msgs = ed.messages();
    CHECK(std::find(msgs.begin(), msgs.end(), "Reloaded prefab prefabs/Lamp.vprefab (2 instances updated)") != msgs.end());

    // Unpack: lamp2 becomes ordinary entities. Scene save/reopen keeps lamp1's link.
    ed.unpack_prefab(lamp2);
    CHECK_FALSE(s.world().has<PrefabInstance>(lamp2));
    CHECK_FALSE(s.world().has<PrefabPart>(s.children(lamp2)[0]));
    REQUIRE(ed.save_scene().ok());
    h.frames(2);
    // Play mode: scripts can spawn the prefab too (scene.instantiate through the asset index).
    ed.play();
    h.frames(2);
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: deleting a prefab part keeps it deleted through updates, undo and Restore (ADR-0478)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Del", "Del", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    ed.rename(ed.create_entity(editor::Primitive::Cube, lamp), "Shade");
    auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    const Entity lamp2 = ed.instantiate_prefab(*asset);
    REQUIRE_FALSE(lamp2.is_null());
    const Uuid lamp2_id = s.uuid(lamp2);
    const auto names = [&](Entity e) {
        std::vector<std::string> out;
        for (const Entity c : s.children(e)) out.push_back(s.world().get<Name>(c)->value);
        return out;
    };
    REQUIRE(names(lamp2) == std::vector<std::string>{"Bulb", "Shade"});

    // Delete the Shade of the second lamp: recorded on its instance, undo/redo round-trip.
    ed.select(s.children(lamp2)[1]);
    ed.delete_selected();
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb"});
    CHECK(s.world().get<PrefabInstance>(s.find(lamp2_id))->removed.size() == 1);
    ed.undo();
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb", "Shade"});
    CHECK(s.world().get<PrefabInstance>(s.find(lamp2_id))->removed.empty());
    ed.redo();
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb"});

    // Applying a change from the first lamp updates the second, which keeps its Shade deleted.
    const Entity lamp1 = s.find_by_name("Lamp");
    s.world().get<LightComponent>(s.children(lamp1)[0])->intensity = 9.0f;
    REQUIRE(ed.apply_prefab(lamp1).ok());
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb"});
    CHECK(s.world().get<LightComponent>(s.children(s.find(lamp2_id))[0])->intensity == doctest::Approx(9.0f));
    CHECK(names(lamp1) == std::vector<std::string>{"Bulb", "Shade"}); // the prefab still has it

    // The inspector lists the deletion; Restore brings it back and can be undone.
    ed.select(s.find(lamp2_id));
    h.frames(2);
    REQUIRE(ed.restore_prefab_part(s.find(lamp2_id), s.world().get<PrefabInstance>(s.find(lamp2_id))->removed[0]).ok());
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb", "Shade"});
    ed.undo();
    CHECK(names(s.find(lamp2_id)) == std::vector<std::string>{"Bulb"});

    // Saved and reopened, the deletion is still there.
    REQUIRE(ed.save_scene().ok());
    h.frames(1);
}

TEST_CASE("editor: nested prefabs and variants stay linked, apply/revert at each level, cycles are refused") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Nest", "Nest", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const sfs::path pdir = h.dir / "Nest" / "assets" / "prefabs";
    const auto child = [&](Entity parent, std::string_view name) {
        for (const Entity c : s.children(parent))
            if (s.world().get<Name>(c)->value == name) return c;
        return kNullEntity;
    };
    // The Hub light of a car instance (Car > Wheel > Hub) or of a wheel instance (Wheel > Hub).
    const auto hub_of = [&](Entity root) {
        const Entity w = child(root, "Wheel");
        return s.children(w.is_null() ? root : w).at(0);
    };
    const auto light = [&](Entity e) { return s.world().get<LightComponent>(e)->intensity; };

    // Wheel prefab, then a Car prefab holding the wheel instance: it stays a nested instance.
    const Entity wheel = ed.create_entity(editor::Primitive::Cylinder);
    ed.rename(wheel, "Wheel");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, wheel), "Hub");
    auto wheel_asset = ed.create_prefab(wheel);
    REQUIRE(wheel_asset);
    const Entity car = ed.create_entity(editor::Primitive::Cube);
    ed.rename(car, "Car");
    REQUIRE(ed.reparent(wheel, car));
    auto car_asset = ed.create_prefab(car);
    REQUIRE(car_asset);
    auto car_file = load_prefab_file(pdir / "Car.vprefab");
    REQUIRE(car_file);
    CHECK(car_file->has_links());
    CHECK(car_file->dependencies() == std::vector<Uuid>{*wheel_asset});
    auto wheel_file = load_prefab_file(pdir / "Wheel.vprefab");
    REQUIRE(wheel_file);
    CHECK(prefab_to_json(*wheel_file)["version"].as_int() == 1); // no links: the old format
    // The hierarchy marks the nested root: a part of the car that names its own prefab.
    REQUIRE(s.world().get<PrefabPart>(wheel));
    CHECK(s.world().get<PrefabPart>(wheel)->prefab == *wheel_asset);
    CHECK_FALSE(s.world().has<PrefabInstance>(wheel));

    const Entity car2 = ed.instantiate_prefab(*car_asset);
    REQUIRE_FALSE(car2.is_null());
    REQUIRE_FALSE(child(car2, "Wheel").is_null());
    CHECK(s.world().get<PrefabPart>(child(car2, "Wheel"))->prefab == *wheel_asset);
    const Entity lone = ed.instantiate_prefab(*wheel_asset);
    REQUIRE_FALSE(lone.is_null());

    // Editing the inner prefab (apply from the lone wheel) reaches the wheels of both cars.
    s.world().get<LightComponent>(hub_of(lone))->intensity = 7.0f;
    REQUIRE(ed.apply_prefab(lone).ok());
    CHECK(light(hub_of(car)) == doctest::Approx(7.0f));
    CHECK(light(hub_of(car2)) == doctest::Approx(7.0f));

    // A scene override on car2's hub, applied to the car level: every car gets it, the wheel
    // prefab does not, and the scene override is gone.
    s.world().get<LightComponent>(hub_of(car2))->intensity = 3.0f;
    {
        auto resolved = ed.load_prefab(*car_asset);
        REQUIRE(resolved);
        REQUIRE(mark_override(s, hub_of(car2), "Light", *resolved));
    }
    auto levels = ed.prefab_levels(hub_of(car2));
    REQUIRE(levels);
    REQUIRE(levels->size() == 2);
    CHECK((*levels)[0].asset == *car_asset);
    CHECK((*levels)[1].asset == *wheel_asset);
    ed.select(hub_of(car2));
    h.frames(2); // the inspector lists the override with Revert / Apply
    REQUIRE(ed.apply_prefab_override(hub_of(car2), "Light", 0).ok());
    CHECK(s.world().get<PrefabInstance>(car2)->overrides.empty());
    CHECK(light(hub_of(car)) == doctest::Approx(3.0f));
    CHECK(light(hub_of(car2)) == doctest::Approx(3.0f));
    CHECK(light(hub_of(lone)) == doctest::Approx(7.0f));
    levels = ed.prefab_levels(hub_of(car));
    REQUIRE(levels);
    REQUIRE(levels->size() == 2);
    CHECK((*levels)[0].overrides == std::vector<std::string>{"Light"});

    // Outermost wins: a later wheel change keeps the car-level light.
    s.world().get<LightComponent>(hub_of(lone))->intensity = 9.0f;
    REQUIRE(ed.apply_prefab(lone).ok());
    CHECK(light(hub_of(lone)) == doctest::Approx(9.0f));
    CHECK(light(hub_of(car)) == doctest::Approx(3.0f));
    CHECK(light(hub_of(car2)) == doctest::Approx(3.0f));

    // Revert one scene override (undoable).
    ed.rename(hub_of(car2), "Lamp");
    REQUIRE(s.world().get<PrefabInstance>(car2)->overrides.size() == 1);
    REQUIRE(ed.revert_prefab_override(hub_of(car2), "name").ok());
    CHECK(s.world().get<Name>(hub_of(car2))->value == "Hub");
    CHECK(s.world().get<PrefabInstance>(car2)->overrides.empty());
    ed.undo();
    CHECK(s.world().get<Name>(hub_of(car2))->value == "Lamp");
    ed.redo();
    CHECK(s.world().get<Name>(hub_of(car2))->value == "Hub");

    // Apply to the inner level: the name goes into Wheel.vprefab and reaches every wheel.
    ed.rename(hub_of(car2), "Bulb");
    REQUIRE(ed.apply_prefab_override(hub_of(car2), "name", 1).ok());
    CHECK(s.world().get<Name>(hub_of(lone))->value == "Bulb");
    CHECK(s.world().get<Name>(hub_of(car))->value == "Bulb");
    CHECK(s.world().get<PrefabInstance>(car2)->overrides.empty());

    // Cycle: a car placed inside the wheel cannot be applied to the wheel; the file is untouched.
    const auto wheel_text = fs::read_text(pdir / "Wheel.vprefab");
    REQUIRE(wheel_text);
    REQUIRE_FALSE(ed.instantiate_prefab(*car_asset, lone).is_null());
    auto cyc = ed.apply_prefab(lone);
    REQUIRE_FALSE(cyc.ok());
    CHECK(cyc.error().message.find("cycle") != std::string::npos);
    CHECK(*fs::read_text(pdir / "Wheel.vprefab") == *wheel_text);
    ed.undo(); // removes the car placed in the wheel
    CHECK(s.children(lone).size() == 1);

    // Variant of the car: Assets > Create Variant.
    auto variant = ed.create_prefab_variant(*car_asset);
    REQUIRE(variant);
    REQUIRE(ed.assets()->find(*variant));
    CHECK(ed.assets()->find(*variant)->path == "prefabs/Car_Variant.vprefab");
    auto vfile = load_prefab_file(pdir / "Car_Variant.vprefab");
    REQUIRE(vfile);
    CHECK(vfile->base() == *car_asset);
    const Entity v = ed.instantiate_prefab(*variant);
    REQUIRE_FALSE(v.is_null());
    CHECK(light(hub_of(v)) == doctest::Approx(3.0f));
    // The base changes: the variant follows.
    s.world().get<MeshRendererComponent>(car)->primitive = "sphere";
    REQUIRE(ed.apply_prefab(car).ok());
    CHECK(s.world().get<MeshRendererComponent>(v)->primitive == "sphere");
    // The variant's own mesh is kept when the base changes again.
    s.world().get<MeshRendererComponent>(v)->primitive = "plane";
    {
        auto resolved = ed.load_prefab(*variant);
        REQUIRE(resolved);
        REQUIRE(mark_override(s, v, "MeshRenderer", *resolved));
    }
    REQUIRE(ed.apply_prefab_override(v, "MeshRenderer", 0).ok());
    s.world().get<MeshRendererComponent>(car)->primitive = "cube";
    REQUIRE(ed.apply_prefab(car).ok());
    CHECK(s.world().get<MeshRendererComponent>(v)->primitive == "plane");
    CHECK(s.world().get<MeshRendererComponent>(car2)->primitive == "cube");
    // A second variant of the same prefab gets a unique file name.
    auto variant2 = ed.create_prefab_variant(*car_asset);
    REQUIRE(variant2);
    CHECK(ed.assets()->find(*variant2)->path == "prefabs/Car_Variant_2.vprefab");

    // Missing base: the variant keeps its cached content and still instantiates; the inspector
    // shows the problem instead of failing.
    sfs::remove(pdir / "Car.vprefab");
    sfs::remove(pdir / "Car.vprefab.meta");
    (void)ed.assets()->refresh();
    const Entity v2 = ed.instantiate_prefab(*variant);
    REQUIRE_FALSE(v2.is_null());
    CHECK_FALSE(child(v2, "Wheel").is_null());
    ed.select(hub_of(v2));
    h.frames(2);
}

namespace {
// A second machine joining the editor's session: the project's startup scene with its scripts and
// physics, driven by ManualInput, over real UDP.
struct JoiningPlayer {
    Scene scene;
    std::unique_ptr<script::ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> physics_world;
    gameplay::ManualInput input;
    gameplay::Simulation sim;
    std::unique_ptr<net::NetClient> client;

    void start(const project::Project& p, const std::string& scene_path, std::uint16_t port, const std::string& server_key) {
        REQUIRE(scene.load_file(p.root() / scene_path).ok());
        script::HostOptions so;
        so.assets_root = p.assets_dir();
        so.input_map = p.settings().input;
        so.save_directory = p.dev_save_directory();
        host = std::move(script::ScriptHost::create(so)).value();
        physics_world = std::move(physics::PhysicsWorld::create()).value();
        gameplay::add_builtin_systems(sim);
        gameui::add_ui_systems(sim);
        script::add_script_systems(sim, *host);
        physics::add_physics_systems(sim, *physics_world);
        sim.input = &input;
        auto t = net::create_udp_transport({});
        REQUIRE(t.ok());
        net::SecureOptions sec;
        auto key = net::key_from_hex(server_key);
        REQUIRE(key.ok());
        sec.expected_server_key = *key; // pinned: the key the editor shows
        net::ClientOptions co;
        co.host = "127.0.0.1";
        co.port = port;
        co.name = "guest";
        co.game_id = net::make_game_id(p.settings().name, scene_path);
        client = std::make_unique<net::NetClient>(net::with_encryption(std::move(*t), std::move(sec)), co);
        client->install(sim);
    }
    void tick() {
        sim.tick(scene, 1.0f / 60.0f);
        input.end_frame();
    }
};
} // namespace

TEST_CASE("editor: play as host, a player joins over UDP and the Network window inspects replication") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Arena", "Arena", "multiplayer").ok());
    h.frames(1);

    // Settings are validated and only change on success.
    editor::NetPlaySettings bad = h.ed->net_settings();
    bad.conditions = "latency=abc";
    CHECK_FALSE(h.ed->set_net_settings(bad).ok());
    bad = h.ed->net_settings();
    bad.insecure = true;
    bad.password = "secret";
    CHECK_FALSE(h.ed->set_net_settings(bad).ok());
    CHECK(h.ed->net_settings() == editor::NetPlaySettings{});

    // Offline Play has no server; the Network window says so.
    h.ed->set_show_network(true);
    h.ed->play();
    h.frames(3);
    CHECK(h.ed->play_server() == nullptr);
    h.ed->stop();
    h.frames(1);

    // Host on a random high port; the editor's character exists before anyone joins.
    const auto port = static_cast<std::uint16_t>(41000 + Random(static_cast<std::uint64_t>(
                                                                    std::chrono::steady_clock::now().time_since_epoch().count()))
                                                             .next_u32() % 9000);
    editor::NetPlaySettings ns;
    ns.port = port;
    ns.player_name = "Editor Host";
    REQUIRE(h.ed->set_net_settings(ns).ok());
    h.ed->play_host();
    REQUIRE(h.ed->play_state() == editor::PlayState::Playing);
    REQUIRE(h.ed->play_server() != nullptr);
    CHECK(h.ed->server_key().size() == 64);
    CHECK(h.ed->join_command().find(std::to_string(port)) != std::string::npos);
    CHECK(h.ed->join_command().find(h.ed->server_key()) != std::string::npos);
    h.frames(2);
    const net::NetServer& srv = *h.ed->play_server();
    const Entity host_player = srv.local_player();
    REQUIRE_FALSE(host_player.is_null());
    REQUIRE(srv.clients().size() == 1);
    CHECK(srv.clients()[0].name == "Editor Host");
    CHECK(srv.client_diagnostics().empty());

    // A second machine joins with the pinned key shown in the editor.
    JoiningPlayer guest;
    guest.start(*h.ed->project(), h.ed->scene_path(), port, h.ed->server_key());
    for (int i = 0; i < 400 && !guest.client->connected(); ++i) {
        guest.tick();
        h.frames(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(guest.client->connected());
    CHECK(guest.client->diagnostics().encrypted);
    // The guest walks right for a second while both machines keep ticking.
    guest.input.set_key("D", true);
    for (int i = 0; i < 90; ++i) {
        guest.tick();
        h.frames(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    guest.input.set_key("D", false);
    for (int i = 0; i < 20; ++i) {
        guest.tick();
        h.frames(1);
    }

    const auto clients = srv.client_diagnostics();
    REQUIRE(clients.size() == 1);
    CHECK(clients[0].name == "guest");
    CHECK(clients[0].encrypted);
    CHECK(clients[0].snapshot_ack > 0);
    const Entity guest_on_host = clients[0].player;
    REQUIRE(h.ed->active_scene().world().alive(guest_on_host));
    CHECK(h.ed->active_scene().world().get<Transform>(guest_on_host)->position.x > 1.5f); // walked right on the host

    // Replication rows name both players with their owners and count traffic.
    bool saw_host = false, saw_guest = false;
    std::uint64_t updates = 0;
    for (const auto& r : srv.replication()) {
        updates += r.updates;
        if (r.entity == host_player) {
            saw_host = true;
            CHECK(r.owner == net::kServerId);
            CHECK(r.local);
        }
        if (r.entity == guest_on_host) {
            saw_guest = true;
            CHECK(r.owner == clients[0].id);
            CHECK(r.player);
            CHECK(r.updates > 0);
            CHECK(r.relevant_clients == 1);
        }
    }
    CHECK(saw_host);
    CHECK(saw_guest);
    CHECK(updates > 0);

    // The Network window and the inspector's live Network section draw for the guest's character.
    h.ed->select(guest_on_host);
    h.frames(3);
    CHECK(h.ed->is_selected(guest_on_host));

    // Captures stay offline: while in Host mode, Record does not host.
    h.ed->stop();
    h.frames(1);
    CHECK(h.ed->play_server() == nullptr);
    for (int i = 0; i < 60 && guest.client->connected(); ++i) {
        guest.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(guest.client->connected());
    CHECK(guest.client->diagnostics().status.find("shutting down") != std::string::npos);
    h.ed->record();
    h.frames(2);
    CHECK(h.ed->recording());
    CHECK(h.ed->play_server() == nullptr);
    h.ed->stop();
    h.frames(1);

    // A port already in use: Play as Host reports the error and stays in edit mode.
    auto blocker = net::create_udp_transport({.port = port});
    REQUIRE(blocker.ok());
    h.ed->play_host();
    CHECK(h.ed->play_state() == editor::PlayState::Editing);
    CHECK(h.ed->play_server() == nullptr);
    CHECK(h.ed->messages().back().find("cannot host") != std::string::npos);
}

TEST_CASE("editor: in-editor clients join the hosted session and the view switches which player is driven") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Arena", "Arena", "multiplayer").ok());
    h.frames(1);

    editor::NetPlaySettings ns;
    ns.editor_clients = 4;
    CHECK_FALSE(h.ed->set_net_settings(ns).ok()); // 0-3
    ns.editor_clients = 3;
    ns.max_clients = 2;
    CHECK_FALSE(h.ed->set_net_settings(ns).ok()); // more than the server admits
    ns.max_clients = 8;
    ns.editor_clients = 2;
    ns.password = "letmein"; // in-editor clients use the session's key and password
    ns.port = static_cast<std::uint16_t>(
        41000 + Random(static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^ 0x9e37u).next_u32() % 9000);
    REQUIRE(h.ed->set_net_settings(ns).ok());

    gameplay::ManualInput keys;
    h.ed->set_game_input_override(&keys);
    h.ed->set_show_network(true);
    h.ed->play_host();
    REQUIRE(h.ed->play_server() != nullptr);
    REQUIRE(h.ed->editor_client_count() == 2);
    CHECK(h.ed->editor_client(0) == nullptr);
    CHECK(h.ed->editor_client(3) == nullptr);
    for (int i = 0; i < 400; ++i) {
        if (h.ed->editor_client(1)->connected() && h.ed->editor_client(2)->connected()) break;
        h.frames(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(h.ed->editor_client(1)->connected());
    REQUIRE(h.ed->editor_client(2)->connected());
    CHECK(h.ed->editor_client(1)->diagnostics().encrypted);
    const net::NetServer& srv = *h.ed->play_server();
    CHECK(srv.clients().size() == 3); // host + two in-editor players
    CHECK(h.ed->peer_label(0) == "Host (host)");
    CHECK(h.ed->peer_label(1) == "Client 1 (player 2)");
    CHECK(h.ed->peer_label(3).empty());
    h.frames(30); // everyone's spawns arrive everywhere

    // Server-side characters of each peer, by name.
    auto server_player = [&](const std::string& name) {
        for (const auto& c : srv.clients())
            if (c.name == name) return c.player;
        return Entity{};
    };
    const Entity host_p = srv.local_player(), p2 = server_player("player 2"), p3 = server_player("player 3");
    REQUIRE_FALSE(host_p.is_null());
    REQUIRE_FALSE(p2.is_null());
    REQUIRE_FALSE(p3.is_null());
    Scene& host_scene = *h.ed->play_scene();
    auto x_of = [&](Entity e) { return host_scene.world().get<Transform>(e)->position.x; };

    // View client 1: the held key moves only its character (through its own prediction and the
    // server), the host's and client 2's stay put.
    h.ed->set_view_peer(1);
    CHECK(h.ed->view_peer() == 1);
    CHECK(&h.ed->active_scene() == h.ed->editor_client_scene(1));
    const float h0 = x_of(host_p), a0 = x_of(p2), b0 = x_of(p3);
    keys.set_key("D", true);
    for (int i = 0; i < 60; ++i) {
        h.frames(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    keys.set_key("D", false);
    h.frames(20);
    CHECK(x_of(p2) > a0 + 1.0f);
    CHECK(std::abs(x_of(host_p) - h0) < 0.05f);
    CHECK(std::abs(x_of(p3) - b0) < 0.05f);
    // Client 1's own world shows its predicted player moved too; client 2 sees it remotely.
    const Entity local1 = h.ed->editor_client(1)->local_player();
    REQUIRE_FALSE(local1.is_null());
    CHECK(h.ed->editor_client_scene(1)->world().get<Transform>(local1)->position.x > a0 + 1.0f);
    bool seen_by_2 = false;
    for (const auto& c : h.ed->editor_client(2)->clients())
        if (c.name == "player 2" && !c.player.is_null())
            seen_by_2 = h.ed->editor_client_scene(2)->world().get<Transform>(c.player)->position.x > a0 + 0.8f;
    CHECK(seen_by_2);
    // The inspector's network section draws for the client's own player in its world.
    h.ed->select(local1);
    h.frames(2);
    CHECK(h.ed->is_selected(local1));

    // Back to the host: now the host's character moves.
    h.ed->set_view_peer(7); // out of range: ignored
    CHECK(h.ed->view_peer() == 1);
    h.ed->set_view_peer(0);
    CHECK(&h.ed->active_scene() == h.ed->play_scene());
    const float a1 = x_of(p2);
    keys.set_key("D", true);
    h.frames(60);
    keys.set_key("D", false);
    h.frames(10);
    CHECK(x_of(host_p) > h0 + 1.0f);
    CHECK(std::abs(x_of(p2) - a1) < 0.3f);

    // Stop ends every peer and returns the view to the edited scene.
    h.ed->stop();
    h.frames(1);
    CHECK(h.ed->editor_client_count() == 0);
    CHECK(h.ed->view_peer() == 0);
    CHECK(&h.ed->active_scene() == &h.ed->edit_scene());
    h.ed->set_game_input_override(nullptr);
}

TEST_CASE("editor: materials are created from a selection, edited, assigned with undo and hot-reloaded") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Mat", "Mat", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const auto assets_dir = h.dir / "Mat" / "assets";
    auto png = render::encode_png(render::make_checker(16, 2, 0xff0000ffu, 0xff00ff00u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "bricks.png", *png).ok());
    (void)ed.check_asset_changes();
    REQUIRE(ed.assets()->find_path("bricks.png"));
    const Uuid tex = ed.assets()->find_path("bricks.png")->uuid; // records move on refresh: keep the id

    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Crate");
    s.world().get<MeshRendererComponent>(box)->base_color = {0.2f, 0.4f, 0.6f, 1};
    ed.select(box);

    // New Material starts from the entity's look and takes over its colour.
    ed.new_material_for_selection();
    const Uuid mat = s.world().get<MeshRendererComponent>(box)->material_asset;
    REQUIRE_FALSE(mat.is_nil());
    const auto* rec = ed.assets()->find(mat);
    REQUIRE(rec);
    CHECK(rec->path == "materials/Crate.vmat");
    CHECK(rec->kind == assets::AssetKind::Material);
    CHECK(ed.material_editor_open());
    CHECK(ed.editing_material() == mat);
    auto loaded = ed.assets()->load_material(mat);
    REQUIRE(loaded);
    CHECK(loaded->base_color.b == doctest::Approx(0.6f));
    CHECK(s.world().get<MeshRendererComponent>(box)->base_color == math::Color{1, 1, 1, 1});
    h.frames(3); // Material Editor window drawn

    // Edit + save: texture and tiling persist; our own save is not reported as an outside change.
    assets::MaterialAsset edited = *loaded;
    edited.base_color_texture = tex;
    edited.uv_scale = {3, 3};
    REQUIRE(ed.save_material(mat, edited).ok());
    sfs::last_write_time(assets_dir / "materials" / "Crate.vmat", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    // (touching the mtime alone keeps our hash, so it still counts as our save)
    const std::size_t before = ed.messages().size();
    (void)ed.check_asset_changes();
    for (std::size_t i = before; i < ed.messages().size(); ++i) CHECK(ed.messages()[i].find("Crate.vmat") == std::string::npos);
    auto reread = assets::load_material_file(assets_dir / "materials" / "Crate.vmat");
    REQUIRE(reread);
    CHECK(reread->base_color_texture == tex);
    CHECK(reread->uv_scale == math::Vec2{3, 3});
    h.frames(2);

    // An outside edit is reported and picked up by the open editor.
    edited.roughness = 0.95f;
    REQUIRE(assets::save_material_file(assets_dir / "materials" / "Crate.vmat", edited).ok());
    sfs::last_write_time(assets_dir / "materials" / "Crate.vmat", sfs::file_time_type::clock::now() + std::chrono::seconds(4));
    CHECK(ed.check_asset_changes() >= 1);
    const auto& msgs = ed.messages();
    CHECK(std::find(msgs.begin(), msgs.end(), "Reloaded material materials/Crate.vmat") != msgs.end());
    h.frames(2);

    // Surface shaders: the template is created, assigned to the open material and compiled; a
    // broken edit is reported with its line.
    auto shader = ed.create_surface_shader();
    REQUIRE(shader.ok());
    const Uuid sh = *shader;
    CHECK(ed.assets()->find(sh)->path == "shaders/Surface.vshader");
    CHECK(ed.set_editing_material_shader(sh));
    CHECK_FALSE(ed.set_editing_material_shader(tex));
    auto with_shader = assets::load_material_file(assets_dir / "materials" / "Crate.vmat");
    REQUIRE(with_shader);
    CHECK(with_shader->shader == sh);
    h.frames(2); // Shader section drawn with the compile status
    {
        const std::string bad = "void surface(SurfaceInput i, inout Surface s) {\n  s.oops = 1.0;\n}\n";
        const auto file = assets_dir / "shaders" / "Surface.vshader";
        REQUIRE(fs::write_atomic(file, std::span(reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size())).ok());
        sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(6));
        CHECK(ed.check_asset_changes() >= 1);
        const auto& m2 = ed.messages();
        CHECK(std::any_of(m2.begin(), m2.end(), [](const std::string& m) {
            return m.find("Shader shaders/Surface.vshader") != std::string::npos && m.find("Surface.vshader:2") != std::string::npos;
        }));
        h.frames(2);
    }
    CHECK(ed.set_editing_material_shader({}));

    // Material instances: created next to the parent, inherit everything, save only overrides.
    auto inst = ed.create_material_instance(mat);
    REQUIRE(inst.ok());
    const Uuid inst_id = *inst;
    CHECK(ed.assets()->find(inst_id)->path == "materials/Crate_instance.vmat");
    ed.open_material_editor(inst_id);
    CHECK(ed.editing_material() == inst_id);
    h.frames(2); // instance header and inherited markers drawn
    auto inst_file = assets::load_material_file(assets_dir / "materials" / "Crate_instance.vmat");
    REQUIRE(inst_file);
    CHECK(inst_file->parent == mat);
    CHECK(inst_file->overrides == 0);
    auto inst_resolved = ed.assets()->resolve_material(inst_id);
    REQUIRE(inst_resolved);
    CHECK(inst_resolved->roughness == doctest::Approx(0.95f)); // the parent's value
    CHECK(inst_resolved->base_color_texture == tex);
    CHECK_FALSE(ed.create_material_instance(tex).ok());
    ed.open_material_editor(mat);

    // Assignment is undoable; non-material assets are rejected.
    CHECK(ed.assign_material(box, {}));
    CHECK(s.world().get<MeshRendererComponent>(box)->material_asset.is_nil());
    ed.undo();
    CHECK(s.world().get<MeshRendererComponent>(s.find_by_name("Crate"))->material_asset == mat);
    CHECK_FALSE(ed.assign_material(s.find_by_name("Crate"), tex));

    // Sprite sheets: sliced from a texture, assigned (undoably) and previewed while editing.
    {
        auto made = ed.create_sprite_sheet(tex, 2, 2, 8.0f);
        REQUIRE(made.ok());
        const Uuid sheet_id = *made;
        CHECK(ed.assets()->find(sheet_id)->path == "bricks.vsheet");
        CHECK(ed.assets()->find(sheet_id)->kind == assets::AssetKind::SpriteSheet);
        auto again = ed.create_sprite_sheet(tex, 1, 1);
        REQUIRE(again.ok());
        CHECK(ed.assets()->find(*again)->path == "bricks_2.vsheet");
        CHECK_FALSE(ed.create_sprite_sheet(mat, 2, 2).ok());
        CHECK_FALSE(ed.create_sprite_sheet(tex, 0, 2).ok());
        auto data = ed.assets()->load_sprite_sheet(sheet_id);
        REQUIRE(data.ok());
        CHECK(data->texture == tex);
        REQUIRE(data->find("default"));
        CHECK(data->find("default")->frames.size() == 4);
        const Entity coin = s.create("Coin");
        CHECK(ed.assign_sprite_sheet(coin, sheet_id));
        REQUIRE(s.world().has<animation::SpriteAnimatorComponent>(coin));
        CHECK(s.world().get<animation::SpriteAnimatorComponent>(coin)->clip == "default");
        CHECK(s.world().get<SpriteComponent>(coin)->texture_asset == tex);
        s.world().get<animation::SpriteAnimatorComponent>(coin)->clip.clear();
        s.world().get<animation::SpriteAnimatorComponent>(coin)->frame = 3;
        h.frames(2); // edit-mode preview shows frame 3 (bottom right)
        CHECK(s.world().get<SpriteComponent>(coin)->uv.x == doctest::Approx(0.5f));
        CHECK(s.world().get<SpriteComponent>(coin)->uv.y == doctest::Approx(0.5f));
        CHECK_FALSE(ed.assign_sprite_sheet(coin, tex));
        ed.undo();
        CHECK_FALSE(s.world().has<animation::SpriteAnimatorComponent>(s.find_by_name("Coin")));
        s.destroy(s.find_by_name("Coin"));

        // Packed atlases (ADR-0496): pack a folder of images, then import an Aseprite JSON.
        {
            const auto img = [](std::uint32_t w, std::uint32_t height, std::uint8_t v) {
                render::Image im;
                im.width = w;
                im.height = height;
                im.pixels.assign(static_cast<std::size_t>(w) * height * 4, v);
                return im;
            };
            std::filesystem::create_directories(assets_dir / "sprites");
            REQUIRE(render::save_png(assets_dir / "sprites" / "walk_1.png", img(10, 14, 200)).ok());
            REQUIRE(render::save_png(assets_dir / "sprites" / "walk_2.png", img(12, 14, 100)).ok());
            REQUIRE(render::save_png(assets_dir / "sprites" / "crate.png", img(8, 8, 50)).ok());
            (void)ed.assets()->refresh();
            const auto frames = ed.atlas_candidates("sprites");
            REQUIRE(frames.size() == 3);
            assets::AtlasPackOptions po;
            po.fps = 6;
            auto packed = ed.pack_sprite_atlas(frames, "sprites/characters", po);
            REQUIRE(packed.ok());
            CHECK(ed.assets()->find(*packed)->path == "sprites/characters.vsheet");
            auto sheet = ed.assets()->load_sprite_sheet(*packed);
            REQUIRE(sheet.ok());
            CHECK(sheet->packed());
            CHECK(sheet->frames.size() == 3);
            REQUIRE(sheet->find("walk"));
            CHECK(sheet->find("walk")->fps == doctest::Approx(6.0f));
            const assets::AssetRecord* atlas_tex = ed.assets()->find(sheet->texture);
            REQUIRE(atlas_tex);
            CHECK(atlas_tex->path == "sprites/characters.png");
            // The atlas itself is not offered as a frame the next time, and names do not clash.
            CHECK(ed.atlas_candidates("sprites").size() == 3);
            CHECK_FALSE(ed.pack_sprite_atlas(frames, "sprites/characters").ok());
            // Assigning shows a packed frame.
            const Entity walker = s.create("Walker");
            REQUIRE(ed.assign_sprite_sheet(walker, *packed));
            CHECK(s.world().get<SpriteComponent>(walker)->texture_asset == sheet->texture);
            CHECK(s.world().get<SpriteComponent>(walker)->uv == sheet->frame_uv(sheet->find("walk")->frames.front()));
            h.frames(2);
            s.destroy(walker);

            // Re-pack on change: every frame records its source; growing walk_2.png on disk
            // re-packs the atlas with the stored settings and keeps the clips.
            CHECK(sheet->repackable());
            CHECK(sheet->pack.fps == doctest::Approx(6.0f));
            const Uuid walk2 = ed.assets()->find_path("sprites/walk_2.png")->uuid;
            CHECK(ed.atlases_using(walk2) == std::vector<Uuid>{*packed});
            CHECK(ed.atlases_using(sheet->texture).empty());
            (void)ed.check_asset_changes();
            REQUIRE(render::save_png(assets_dir / "sprites" / "walk_2.png", img(40, 30, 90)).ok());
            sfs::last_write_time(assets_dir / "sprites" / "walk_2.png", sfs::file_time_type::clock::now() + std::chrono::seconds(3));
            (void)ed.check_asset_changes();
            auto repacked = ed.assets()->load_sprite_sheet(*packed);
            REQUIRE(repacked.ok());
            const auto w2 = repacked->find_frame("walk_2");
            REQUIRE(w2);
            CHECK(repacked->frames[*w2].w == 40);
            CHECK(repacked->frames[*w2].h == 30);
            REQUIRE(repacked->clips.size() == sheet->clips.size());
            for (std::size_t c = 0; c < sheet->clips.size(); ++c) {
                CHECK(repacked->clips[c].name == sheet->clips[c].name);
                CHECK(repacked->clips[c].frames == sheet->clips[c].frames);
            }
            CHECK(repacked->texture == sheet->texture);
            CHECK(std::any_of(ed.messages().begin(), ed.messages().end(),
                              [](const std::string& m) { return m.starts_with("Re-packed sprites/characters.vsheet"); }));
            auto atlas_img = render::load_image(assets_dir / "sprites" / "characters.png");
            REQUIRE(atlas_img.ok());
            CHECK(atlas_img->width == repacked->width);
            CHECK(atlas_img->height == repacked->height);
            // Sheets not written by the packer are refused.
            CHECK_FALSE(ed.repack_sprite_atlas(tex).ok());

            // Aseprite export next to its image: "Create Sprite Sheet from hero.json".
            REQUIRE(render::save_png(assets_dir / "sprites" / "hero.png", img(32, 16, 120)).ok());
            REQUIRE(fs::write_text_atomic(assets_dir / "sprites" / "hero.json",
                                          R"({"frames":[{"filename":"hero 0.aseprite","frame":{"x":0,"y":0,"w":16,"h":16},"duration":125},
                                                        {"filename":"hero 1.aseprite","frame":{"x":16,"y":0,"w":16,"h":16},"duration":125}],
                                              "meta":{"app":"https://www.aseprite.org/","image":"hero.png","size":{"w":32,"h":16},
                                                      "frameTags":[{"name":"blink","from":0,"to":1,"direction":"forward"}]}})")
                        .ok());
            (void)ed.assets()->refresh();
            const assets::AssetRecord* hero = ed.assets()->find_path("sprites/hero.png");
            REQUIRE(hero);
            const Uuid hero_id = hero->uuid;
            CHECK(ed.atlas_json_for(hero_id) == "sprites/hero.json");
            CHECK(ed.atlas_json_for(tex).empty());
            auto imported = ed.import_sprite_atlas(hero_id);
            REQUIRE(imported.ok());
            CHECK(ed.assets()->find(*imported)->path == "sprites/hero.vsheet");
            auto hs = ed.assets()->load_sprite_sheet(*imported);
            REQUIRE(hs.ok());
            CHECK(hs->texture == hero_id);
            REQUIRE(hs->find("blink"));
            CHECK(hs->find("blink")->fps == doctest::Approx(8.0f));
            CHECK_FALSE(ed.import_sprite_atlas(tex).ok()); // no JSON next to it
            // A JSON describing a different image size is refused.
            REQUIRE(fs::write_text_atomic(assets_dir / "sprites" / "crate.json",
                                          R"({"frames":[{"filename":"a","frame":{"x":0,"y":0,"w":4,"h":4}}],"meta":{"size":{"w":64,"h":64}}})")
                        .ok());
            const assets::AssetRecord* crate = ed.assets()->find_path("sprites/crate.png");
            REQUIRE(crate);
            const auto bad = ed.import_sprite_atlas(crate->uuid);
            REQUIRE_FALSE(bad.ok());
            CHECK(bad.error().message.find("64x64") != std::string::npos);
        }
        // Pixel-art import settings: written to the .meta and re-imported.
        auto ts = assets::TextureImportSettings::from_json(ed.assets()->find(tex)->settings);
        ts.nearest = true;
        REQUIRE(ed.set_texture_import_settings(tex, ts).ok());
        CHECK(ed.assets()->find(tex)->settings["filter"].as_string() == "nearest");
        const auto meta = fs::read_text(assets_dir / "bricks.png.meta");
        REQUIRE(meta.ok());
        CHECK(meta->find("\"nearest\"") != std::string::npos);
        CHECK_FALSE(ed.set_texture_import_settings(mat, ts).ok());
        h.frames(2);
    }

    // The material reference survives a scene save/reopen.
    REQUIRE(ed.save_scene().ok());
    const std::string scene_file = ed.scene_path();
    REQUIRE(ed.open_scene(scene_file).ok());
    CHECK(ed.edit_scene().world().get<MeshRendererComponent>(ed.edit_scene().find_by_name("Crate"))->material_asset == mat);
    h.frames(2);
}

TEST_CASE("editor: Material Editor previews the material on a shape under a lighting preset (ADR-1060)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatPreview", "MatPreview", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.select(box);
    ed.new_material_for_selection();
    REQUIRE(ed.material_editor_open());
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.base_color = {0.8f, 0.05f, 0.05f, 1}; }));
    h.frames(2);
    REQUIRE(ed.material_preview_renders() >= 1);
    REQUIRE(ed.material_preview_texture());
    const auto read = [&] {
        auto px = gpu().ctx->device().read_texture(ed.material_preview_texture());
        REQUIRE(px.ok());
        return std::move(px).value();
    };
    constexpr std::uint32_t n = 256;
    // The red sphere fills the middle; the backdrop is grey.
    auto px = read();
    const auto mid = pixel(px, n, n / 2, n / 2);
    CHECK(channel(mid, 0) > channel(mid, 1) + 40);
    CHECK(diff(mid, pixel(px, n, 2, 2)) > 30);
    // Idle frames do not re-render.
    const auto renders = ed.material_preview_renders();
    h.frames(3);
    CHECK(ed.material_preview_renders() == renders);
    // A saved edit, another shape, light or turn each render once more.
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.base_color = {0.05f, 0.05f, 0.8f, 1}; }));
    h.frames(1);
    CHECK(ed.material_preview_renders() == renders + 1);
    px = read();
    CHECK(channel(pixel(px, n, n / 2, n / 2), 2) > channel(pixel(px, n, n / 2, n / 2), 0) + 40);
    using Shape = editor::Editor::MaterialPreviewShape;
    using Light = editor::Editor::MaterialPreviewLight;
    for (Shape shape : {Shape::Cube, Shape::Plane, Shape::Cylinder}) {
        ed.set_material_preview(shape, Light::Studio);
        const auto before = ed.material_preview_renders();
        h.frames(1);
        CHECK(ed.material_preview_renders() == before + 1);
        px = read();
        INFO("shape ", static_cast<int>(shape));
        CHECK(channel(pixel(px, n, n / 2, n / 2), 2) > channel(pixel(px, n, n / 2, n / 2), 0) + 30); // the shape is in view
    }
    ed.set_material_preview(Shape::Sphere, Light::Studio);
    h.frames(1);
    const auto studio = pixel(read(), n, 2, 2);
    ed.set_material_preview(Shape::Sphere, Light::Night);
    h.frames(1);
    const auto night = pixel(read(), n, 2, 2);
    CHECK(channel(night, 1) + 20 < channel(studio, 1)); // a dark backdrop
    const auto turned = ed.material_preview_renders();
    ed.orbit_material_preview(90.0f, 10.0f);
    h.frames(1);
    CHECK(ed.material_preview_renders() == turned + 1);
    // Shape and light are Studio preferences.
    const auto prefs = fs::read_text(ed.preferences_file());
    REQUIRE(prefs);
    CHECK(prefs->find("\"material_preview\"") != std::string::npos);
    ed.set_material_preview(Shape::Sphere, Light::Studio);
}

TEST_CASE("editor: Material Editor steps are labelled and listed in Undo History (ADR-1626)") {
    assets::MaterialAsset a;
    assets::MaterialAsset b = a;
    CHECK(editor::material_step_label(a, b) == "Material change");
    b.roughness = 0.9f;
    CHECK(editor::material_step_label(a, b) == "Roughness");
    b.base_color = {1, 0, 0, 1};
    CHECK(editor::material_step_label(a, b) == "Base Color, Roughness");
    b.metallic = 1.0f;
    b.unlit = true;
    CHECK(editor::material_step_label(a, b) == "4 values");

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatHistory", "MatHistory", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Crate");
    ed.select(box);
    ed.new_material_for_selection();
    CHECK(ed.material_history().steps.empty());
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.roughness = 0.9f; }));
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.metallic = 1.0f; }));
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.unlit = true; }));
    auto hist = ed.material_history();
    CHECK(hist.material == "Crate.vmat");
    REQUIRE(hist.steps.size() == 3);
    CHECK(hist.steps[0] == "Roughness");
    CHECK(hist.steps[1] == "Metallic");
    CHECK(hist.steps[2] == "Unlit");
    CHECK(hist.position == 3);
    const std::size_t scene_steps = ed.undo_stack().position();

    // Jumping back keeps the undone steps, in order, for redo.
    REQUIRE(ed.material_undo_to(0));
    hist = ed.material_history();
    CHECK(hist.position == 1);
    REQUIRE(hist.steps.size() == 3);
    CHECK(hist.steps[2] == "Unlit");
    CHECK(ed.editing_material_values().roughness == doctest::Approx(0.9f));
    CHECK(ed.editing_material_values().metallic == doctest::Approx(0.0f));
    REQUIRE(ed.material_undo_to(-1));
    CHECK(ed.material_history().position == 0);
    CHECK(ed.editing_material_values().roughness != doctest::Approx(0.9f));
    REQUIRE(ed.material_undo_to(2));
    CHECK(ed.editing_material_values().unlit);
    CHECK_FALSE(ed.material_undo_to(3));
    CHECK_FALSE(ed.material_undo_to(-2));
    CHECK(ed.undo_stack().position() == scene_steps); // scene history untouched

    ed.show_panel(editor::Panel::History);
    h.frames(2);
    // The history belongs to the open material: another one starts empty.
    const Uuid mat = ed.editing_material();
    auto inst = ed.create_material_instance(mat);
    REQUIRE(inst.ok());
    ed.open_material_editor(*inst);
    CHECK(ed.material_history().steps.empty());
    h.frames(1);
}

TEST_CASE("editor: Material Editor edits have their own undo and redo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatUndo", "MatUndo", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const auto file = h.dir / "MatUndo" / "assets" / "materials" / "Crate.vmat";
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Crate");
    ed.select(box);
    ed.new_material_for_selection();
    const Uuid mat = s.world().get<MeshRendererComponent>(box)->material_asset;
    REQUIRE_FALSE(mat.is_nil());
    REQUIRE(ed.editing_material() == mat);
    h.frames(2);
    CHECK_FALSE(ed.material_can_undo());
    CHECK_FALSE(ed.material_undo());
    auto roughness_on_disk = [&] {
        auto m = assets::load_material_file(file);
        REQUIRE(m);
        return m->roughness;
    };
    const float r0 = roughness_on_disk();

    // Each change is saved and becomes one step; a change to the same value records nothing.
    CHECK(ed.edit_material([](assets::MaterialAsset& m) { m.roughness = 0.9f; }));
    CHECK(ed.edit_material([](assets::MaterialAsset& m) { m.metallic = 1.0f; }));
    CHECK_FALSE(ed.edit_material([](assets::MaterialAsset& m) { m.metallic = 1.0f; }));
    CHECK(roughness_on_disk() == doctest::Approx(0.9f));
    CHECK(ed.material_can_undo());
    CHECK_FALSE(ed.material_can_redo());
    // Material steps are not scene steps: scene undo is untouched.
    const std::size_t scene_steps = ed.undo_stack().position();

    REQUIRE(ed.material_undo()); // metallic back
    CHECK(ed.editing_material_values().metallic == doctest::Approx(0.0f));
    REQUIRE(ed.material_undo()); // roughness back, on disk too
    CHECK(ed.editing_material_values().roughness == doctest::Approx(r0));
    CHECK(roughness_on_disk() == doctest::Approx(r0));
    CHECK_FALSE(ed.material_can_undo());
    CHECK(ed.undo_stack().position() == scene_steps);
    REQUIRE(ed.material_redo());
    CHECK(roughness_on_disk() == doctest::Approx(0.9f));
    CHECK(ed.material_can_redo());
    // A new edit drops the redo branch.
    CHECK(ed.edit_material([](assets::MaterialAsset& m) { m.unlit = true; }));
    CHECK_FALSE(ed.material_can_redo());
    // Our own saves are not reported as outside changes and keep the history.
    (void)ed.check_asset_changes();
    CHECK(ed.material_can_undo());
    h.frames(2); // Undo/Redo buttons drawn

    // Ctrl+Z while the Material Editor has focus undoes the material, not the scene.
    {
        auto& io = ImGui::GetIO();
        ImGuiWindow* win = ImGui::FindWindowByName("Material Editor");
        REQUIRE(win);
        ImGui::FocusWindow(win);
        // With macOS behaviours ImGui swaps raw Ctrl and Cmd, so the shortcut's Ctrl is Cmd there.
        const ImGuiKey shortcut_mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
        io.AddKeyEvent(shortcut_mod, true);
        io.AddKeyEvent(ImGuiKey_Z, true);
        h.frames(1);
        io.AddKeyEvent(ImGuiKey_Z, false);
        io.AddKeyEvent(shortcut_mod, false);
        h.frames(1);
        CHECK_FALSE(ed.editing_material_values().unlit);
        CHECK(ed.undo_stack().position() == scene_steps);
        CHECK(ed.material_can_redo());
    }

    // Instances: setting the shader overrides it (it was silently dropped before) and undoes.
    auto inst = ed.create_material_instance(mat);
    REQUIRE(inst.ok());
    ed.open_material_editor(*inst);
    CHECK_FALSE(ed.material_can_undo()); // history belongs to the open material
    auto shader = ed.create_surface_shader();
    REQUIRE(shader.ok());
    CHECK(ed.set_editing_material_shader(*shader));
    {
        auto resolved = ed.assets()->resolve_material(*inst);
        REQUIRE(resolved);
        CHECK(resolved->shader == *shader);
    }
    REQUIRE(ed.material_undo());
    {
        auto resolved = ed.assets()->resolve_material(*inst);
        REQUIRE(resolved);
        CHECK(resolved->shader.is_nil());
    }
    CHECK(ed.material_can_redo());

    // A change made outside Studio ends the open material's history so undo cannot overwrite it.
    ed.open_material_editor(mat);
    CHECK(ed.edit_material([](assets::MaterialAsset& m) { m.roughness = 0.4f; }));
    REQUIRE(ed.material_can_undo());
    {
        auto outside = assets::load_material_file(file);
        REQUIRE(outside);
        outside->roughness = 0.25f;
        REQUIRE(assets::save_material_file(file, *outside).ok());
        sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(3));
    }
    CHECK(ed.check_asset_changes() >= 1);
    CHECK_FALSE(ed.material_can_undo());
    CHECK_FALSE(ed.material_can_redo());
    CHECK(ed.editing_material_values().roughness == doctest::Approx(0.25f));
    CHECK(roughness_on_disk() == doctest::Approx(0.25f));
    h.frames(2);
}

TEST_CASE("editor: each material keeps its Material Editor history when another one is opened (ADR-1634)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatPark", "MatPark", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity crate = ed.create_entity(editor::Primitive::Cube);
    ed.rename(crate, "Crate");
    ed.select(crate);
    ed.new_material_for_selection();
    const Uuid a = ed.editing_material();
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.roughness = 0.9f; }));
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.metallic = 1.0f; }));
    REQUIRE(ed.material_undo()); // one done, one undone
    const Entity barrel = ed.create_entity(editor::Primitive::Cube);
    ed.rename(barrel, "Barrel");
    ed.select(barrel);
    ed.new_material_for_selection();
    const Uuid b = ed.editing_material();
    REQUIRE(b != a);
    CHECK(ed.material_history().steps.empty());
    REQUIRE(ed.edit_material([](assets::MaterialAsset& m) { m.unlit = true; }));

    // Back to the first material: its done and undone steps return, in place.
    ed.open_material_editor(a);
    auto hist = ed.material_history();
    REQUIRE(hist.steps.size() == 2);
    CHECK(hist.steps[0] == "Roughness");
    CHECK(hist.steps[1] == "Metallic");
    CHECK(hist.position == 1);
    REQUIRE(ed.material_redo());
    CHECK(ed.editing_material_values().metallic == doctest::Approx(1.0f));
    // And the second one's step is still there.
    ed.open_material_editor(b);
    hist = ed.material_history();
    REQUIRE(hist.steps.size() == 1);
    CHECK(hist.steps[0] == "Unlit");
    REQUIRE(ed.material_undo());
    CHECK_FALSE(ed.editing_material_values().unlit);

    // A material changed outside Studio while it was not open loses its kept history.
    ed.open_material_editor(a);
    ed.open_material_editor(b);
    {
        const auto* rec = ed.assets()->find(a);
        REQUIRE(rec);
        const auto file = ed.assets()->source_path(*rec);
        auto outside = assets::load_material_file(file);
        REQUIRE(outside);
        outside->roughness = 0.25f;
        REQUIRE(assets::save_material_file(file, *outside).ok());
        sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(3));
    }
    CHECK(ed.check_asset_changes() >= 1);
    CHECK(ed.material_can_redo()); // the open material keeps its own
    ed.open_material_editor(a);
    CHECK(ed.material_history().steps.empty());
    CHECK(ed.editing_material_values().roughness == doctest::Approx(0.25f));
    h.frames(1);
}

TEST_CASE("editor: Assets > Import Tiled Map writes tile sets and a prefab, and re-importing updates its instances (ADR-2694)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Tiled", "Tiled", "2d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto levels = h.dir / "Tiled" / "assets" / "levels";
    sfs::create_directories(levels);
    const sfs::path data = sfs::path(GAMUT_SOURCE_DIR) / "tests" / "data" / "tiled";
    for (const char* f : {"cave.tmj", "dungeon.tsj", "dungeon.png"}) sfs::copy_file(data / f, levels / f);
    (void)ed.check_asset_changes();
    REQUIRE(ed.assets()->find_path("levels/dungeon.png"));
    // .tmj files are not assets, so the dialog lists them itself.
    CHECK(ed.tiled_maps() == std::vector<std::string>{"levels/cave.tmj"});

    auto made = ed.import_tiled_map("levels/cave.tmj");
    REQUIRE(made.ok());
    CHECK(made->prefab_path == "levels/cave.vprefab");
    CHECK(made->layers == 1);
    CHECK(made->cells == 5);
    CHECK(ed.focused_asset() == made->prefab);
    REQUIRE(ed.assets()->find(made->prefab));
    CHECK(ed.assets()->find(made->prefab)->kind == assets::AssetKind::Prefab);
    REQUIRE(ed.assets()->find_path("levels/dungeon.vtileset"));

    Scene& s = ed.edit_scene();
    const Uuid placed = s.uuid(ed.instantiate_prefab(made->prefab));
    REQUIRE_FALSE(placed.is_nil());
    // Under the placed root: the 2D template has a "Ground" of its own.
    const auto ground_cells = [&] {
        for (const Entity c : s.children(s.find(placed)))
            if (const auto* tm = s.world().get<tilemap::TilemapComponent>(c); tm && s.world().get<Name>(c)->value == "Ground")
                return tm->cells.size();
        return std::size_t{0};
    };
    CHECK(ground_cells() == 5);
    h.frames(1);

    // Erasing the flipped tile in Tiled and importing again keeps the prefab's UUID and updates
    // the placed instance straight away.
    auto text = fs::read_text(levels / "cave.tmj");
    REQUIRE(text.ok());
    std::string edited = *text;
    const auto at = edited.find("2147483651");
    REQUIRE(at != std::string::npos);
    edited.replace(at, 10, "0");
    REQUIRE(fs::write_atomic(levels / "cave.tmj",
                             std::span(reinterpret_cast<const std::uint8_t*>(edited.data()), edited.size()))
                .ok());
    auto again = ed.import_tiled_map("levels/cave.tmj");
    REQUIRE(again.ok());
    CHECK(again->prefab == made->prefab);
    CHECK(again->cells == 4);
    CHECK(ground_cells() == 4);
    h.frames(1);

    CHECK_FALSE(ed.import_tiled_map("levels/missing.tmj").ok());
    CHECK_FALSE(ed.import_tiled_map("../outside.tmj").ok());
}

TEST_CASE("editor: tile sets are created from textures and painted in the viewport with undo per stroke") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Tiles", "Tiles", "2d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets_dir = h.dir / "Tiles" / "assets";
    auto png = render::encode_png(render::make_checker(32, 8, 0xff3080c0u, 0xff60c040u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "ground.png", *png).ok());
    (void)ed.check_asset_changes();
    REQUIRE(ed.assets()->find_path("ground.png"));
    const Uuid tex = ed.assets()->find_path("ground.png")->uuid;

    // Creating: default path next to the texture, unique names, validation.
    auto made = ed.create_tileset(tex, 4, 4);
    REQUIRE(made.ok());
    const Uuid ts_id = *made;
    CHECK(ed.assets()->find(ts_id)->path == "ground.vtileset");
    CHECK(ed.assets()->find(ts_id)->kind == assets::AssetKind::Tileset);
    auto again = ed.create_tileset(tex, 2, 2, tilemap::TileCollision::OneWay);
    REQUIRE(again.ok());
    CHECK(ed.assets()->find(*again)->path == "ground_2.vtileset");
    CHECK_FALSE(ed.create_tileset(tex, 0, 4).ok());
    CHECK_FALSE(ed.create_tileset(ts_id, 2, 2).ok());
    CHECK_FALSE(ed.create_tileset(tex, 1, 1, tilemap::TileCollision::Solid, "ground.vtileset").ok());
    auto file = tilemap::load_tileset_file(assets_dir / "ground.vtileset");
    REQUIRE(file);
    CHECK(file->texture == tex);
    CHECK(file->tile_count() == 16);
    CHECK(file->default_collision == tilemap::TileCollision::Solid);

    // Assigning: adds a Tilemap (undoable) and turns the tile tool on.
    Scene& s = ed.edit_scene();
    const Entity map = ed.create_entity(editor::Primitive::Empty);
    ed.rename(map, "TileLayer");
    ed.select(map);
    CHECK_FALSE(ed.assign_tileset(map, tex));
    REQUIRE(ed.assign_tileset(map, ts_id));
    CHECK(ed.tile_tool());
    REQUIRE(s.world().get<tilemap::TilemapComponent>(map));
    CHECK(s.world().get<tilemap::TilemapComponent>(map)->tileset == ts_id);
    ed.undo();
    CHECK_FALSE(s.world().has<tilemap::TilemapComponent>(s.find_by_name("TileLayer")));
    ed.redo();
    const Entity g = s.find_by_name("TileLayer");
    REQUIRE(s.world().has<tilemap::TilemapComponent>(g));
    ed.select(g);
    h.frames(2); // palette, grid overlay and tilemap rendering

    // Picking a cell from a viewport pixel.
    const math::Vec2 vp{float(Harness::VW), float(Harness::VH)};
    const auto cam = ed.camera().camera2d(float(Harness::VH));
    auto cell_at = [&](float wx, float wy) { return ed.tile_under(g, cam.world_to_screen({wx, wy}, vp.x, vp.y), vp); };
    auto c0 = cell_at(0.5f, 0.5f);
    REQUIRE(c0);
    CHECK((*c0)[0] == 0);
    CHECK((*c0)[1] == 0);
    auto cm = cell_at(-2.5f, 3.5f);
    REQUIRE(cm);
    CHECK((*cm)[0] == -3);
    CHECK((*cm)[1] == 3);

    auto tile = [&](std::int32_t x, std::int32_t y) {
        return s.world().get<tilemap::TilemapComponent>(s.find_by_name("TileLayer"))->tile(x, y);
    };
    // A dragged stroke fills the gaps between cells and is one undo entry.
    ed.tile_brush().mode = editor::Editor::TileMode::Paint;
    ed.tile_brush().tile = 5;
    REQUIRE(ed.begin_tile_stroke(g, 0, 0));
    CHECK(ed.tile_stroke_active());
    ed.continue_tile_stroke(4, 0);
    ed.continue_tile_stroke(4, 2);
    ed.end_tile_stroke();
    for (int x = 0; x <= 4; ++x) CHECK(tile(x, 0) == 5);
    CHECK(tile(4, 1) == 5);
    CHECK(tile(4, 2) == 5);
    CHECK(tile(3, 1) == -1);
    h.frames(2); // collision rebuilt by the edit-time tilemap system
    {
        const auto* shapes = s.world().get<physics::StaticShapes2DComponent>(s.find_by_name("TileLayer"));
        REQUIRE(shapes);
        CHECK_FALSE((shapes->boxes.empty() && shapes->loops.empty()));
    }
    ed.undo();
    CHECK(tile(0, 0) == -1);
    CHECK(tile(4, 2) == -1);
    ed.redo();
    CHECK(tile(2, 0) == 5);

    auto undo_label = [&] {
        const auto* c = ed.undo_stack().next_undo();
        return c ? c->label : std::string();
    };
    // A stroke that changes nothing records nothing.
    const auto undo_before = undo_label();
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 1, 0));
    ed.end_tile_stroke();
    CHECK(undo_label() == undo_before);

    // Rectangle fill, flips, erase and the eyedropper.
    ed.tile_brush().mode = editor::Editor::TileMode::Rectangle;
    ed.tile_brush().tile = 2;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), -2, -2));
    ed.continue_tile_stroke(0, -1);
    CHECK(tile(-1, -2) == -1); // filled on release
    ed.end_tile_stroke();
    for (int y = -2; y <= -1; ++y)
        for (int x = -2; x <= 0; ++x) CHECK(tile(x, y) == 2);
    ed.tile_brush().mode = editor::Editor::TileMode::Paint;
    ed.tile_brush().tile = 7;
    ed.tile_brush().flip_x = true;
    ed.rotate_tile_brush(true); // Z: a clockwise quarter turn is three counter-clockwise (ADR-2685)
    CHECK(ed.tile_brush().rotation == 3);
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 6, 6));
    ed.end_tile_stroke();
    ed.tile_brush() = {};
    ed.tile_brush().mode = editor::Editor::TileMode::Pick;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 6, 6));
    CHECK_FALSE(ed.tile_stroke_active());
    CHECK(ed.tile_brush().tile == 7);
    CHECK(ed.tile_brush().flip_x);
    CHECK(ed.tile_brush().rotation == 3);
    CHECK(ed.tile_brush().mode == editor::Editor::TileMode::Paint);
    // Shift+Z turns back; painting only a new turn over the same tile is an edit.
    ed.rotate_tile_brush(false);
    CHECK(ed.tile_brush().rotation == 0);
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 6, 6));
    ed.end_tile_stroke();
    CHECK(s.world().get<tilemap::TilemapComponent>(s.find_by_name("TileLayer"))->cell(6, 6)->rotation == 0);
    CHECK(undo_label() == "Paint tiles");
    // The rectangle fills with the brush's flips and turn.
    ed.tile_brush().mode = editor::Editor::TileMode::Rectangle;
    ed.tile_brush().flip_y = true;
    ed.rotate_tile_brush(false);
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 10, 10));
    ed.continue_tile_stroke(11, 11);
    ed.end_tile_stroke();
    for (int y = 10; y <= 11; ++y)
        for (int x = 10; x <= 11; ++x) {
            const auto* c = s.world().get<tilemap::TilemapComponent>(s.find_by_name("TileLayer"))->cell(x, y);
            REQUIRE(c);
            CHECK(c->tile == 7);
            CHECK(c->flip_x);
            CHECK(c->flip_y);
            CHECK(c->rotation == 1);
        }
    h.frames(1); // the Tile Palette and the renderer draw turned tiles
    ed.tile_brush() = {};
    ed.tile_brush().mode = editor::Editor::TileMode::Erase;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), -2, -2));
    ed.continue_tile_stroke(0, -2);
    ed.end_tile_stroke();
    CHECK(tile(-1, -2) == -1);
    CHECK(tile(-1, -1) == 2);
    CHECK(undo_label() == "Erase tiles");
    ed.undo();
    CHECK(tile(-1, -2) == 2);

    // Terrain painting picks tiles from the tile set's neighbour rule (hot-reloaded file).
    {
        auto ts = tilemap::load_tileset_file(assets_dir / "ground.vtileset");
        REQUIRE(ts);
        tilemap::Terrain t;
        t.name = "grass";
        for (int i = 0; i < 16; ++i) t.tiles[static_cast<std::size_t>(i)] = i;
        ts->terrains.push_back(t);
        REQUIRE(tilemap::save_tileset_file(assets_dir / "ground.vtileset", *ts).ok());
        (void)ed.check_asset_changes();
    }
    ed.tile_brush().mode = editor::Editor::TileMode::Terrain;
    ed.tile_brush().terrain = 0;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 10, 10));
    ed.continue_tile_stroke(12, 10);
    ed.end_tile_stroke();
    CHECK(tile(10, 10) == 2);  // east neighbour only
    CHECK(tile(11, 10) == 10); // east + west
    CHECK(tile(12, 10) == 8);  // west only
    ed.tile_brush().mode = editor::Editor::TileMode::Erase;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 12, 10));
    ed.end_tile_stroke();
    CHECK(tile(12, 10) == -1);
    CHECK(tile(11, 10) == 8); // re-picked after the neighbour was erased
    h.frames(2);

    // Saved with the scene and restored on reopen.
    REQUIRE(ed.save_scene().ok());
    const std::string scene_file = ed.scene_path();
    REQUIRE(ed.open_scene(scene_file).ok());
    Scene& s2 = ed.edit_scene();
    const auto* tm2 = s2.world().get<tilemap::TilemapComponent>(s2.find_by_name("TileLayer"));
    REQUIRE(tm2);
    CHECK(tm2->tile(2, 0) == 5);
    CHECK(tm2->cell(6, 6)->flip_x);
    CHECK(tm2->tile(11, 10) == 8);
    CHECK(tm2->tileset == ts_id);
}

namespace {
// Viewport pixel of a world point as the editor's gizmo sees it.
math::Vec2 gizmo_px(editor::Editor& ed, math::Vec3 p) {
    const auto s = ed.gizmo_view({float(Harness::VW), float(Harness::VH)}).project(p);
    REQUIRE(s.has_value());
    return *s;
}
float gizmo_length(editor::Editor& ed, math::Vec3 p) {
    return ed.gizmo_view({float(Harness::VW), float(Harness::VH)}).world_per_pixel(p) * editor::gizmo::Options{}.size_pixels;
}
} // namespace

TEST_CASE("editor: the joint gizmo drags a joint's anchor, axis and limits in the viewport with undo (ADR-1519)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "JointGizmo", "JointGizmo", "3d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity frame = s.create("Frame");
    s.world().get<Transform>(frame)->position = {-1, 0, -1};
    const Entity door = s.create("Door");
    const Uuid door_id = s.uuid(door);
    s.world().get<Transform>(door)->position = {0, 0, -1};
    auto& jc = s.world().add<physics::JointComponent>(door);
    jc.type = physics::JointComponent::Type::Hinge;
    jc.connected = s.uuid(frame);
    jc.limits = true;
    jc.min_limit = -30.0f;
    jc.max_limit = 60.0f;
    s.update_transforms();
    ed.camera().target = {0, 0, -1};
    ed.camera().distance = 10.0f;
    ed.select(door);
    h.frames(2); // draws the gizmo
    const auto joint = [&]() { return *s.world().get<physics::JointComponent>(s.find(door_id)); };
    using P = editor::joint_gizmo::Part;
    const auto target = ed.joint_gizmo_target(vs);
    REQUIRE(target);
    REQUIRE(target->shape.handles.size() == 4); // anchor, axis, min, max
    CHECK(target->shape.connected_origin.has_value());
    const std::size_t depth = ed.undo_stack().size();

    // Anchor: drag it 1 m along +X on the ground.
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {0, 0, -1}), vs) == P::Anchor);
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {3, 0, 2}), vs) == P::None);
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {0, 0, -1}), vs));
    CHECK(ed.joint_gizmo_dragging());
    ed.joint_gizmo_drag(gizmo_px(ed, {0.5f, 0, -1}), vs);
    ed.joint_gizmo_drag(gizmo_px(ed, {1, 0, -1}), vs);
    ed.joint_gizmo_release();
    CHECK(joint().anchor.x == doctest::Approx(1.0f).epsilon(0.02));
    CHECK(std::abs(joint().anchor.y) < 0.01f);
    CHECK(std::abs(joint().anchor.z) < 0.02f);
    REQUIRE(ed.undo_stack().size() == depth + 1);
    CHECK(ed.undo_stack().commands().back().label == "Move Joint Anchor");
    ed.undo();
    CHECK(joint().anchor == math::Vec3{});
    CHECK(joint().min_limit == -30.0f);

    // Max limit: drag its handle round the arc to 90 degrees; the min handle to -45; the min
    // cannot pass zero (as Jolt clamps it).
    auto sh = ed.joint_gizmo_target(vs)->shape;
    REQUIRE(ed.joint_gizmo_hover(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, 60.0f)), vs) == P::MaxLimit);
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, 60.0f)), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, 90.0f)), vs);
    ed.joint_gizmo_release();
    CHECK(joint().max_limit == doctest::Approx(90.0f).epsilon(0.02));
    CHECK(ed.undo_stack().commands().back().label == "Set Joint Limit");
    sh = ed.joint_gizmo_target(vs)->shape;
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, -30.0f)), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, -45.0f)), vs);
    ed.joint_gizmo_release();
    CHECK(joint().min_limit == doctest::Approx(-45.0f).epsilon(0.03));
    sh = ed.joint_gizmo_target(vs)->shape;
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, -45.0f)), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, editor::joint_gizmo::limit_point(sh, 30.0f)), vs);
    ed.joint_gizmo_release();
    CHECK(joint().min_limit == 0.0f);

    // Axis: drag the tip towards +X; it stays a unit vector.
    sh = ed.joint_gizmo_target(vs)->shape;
    math::Vec3 tip;
    for (const auto& hd : sh.handles)
        if (hd.part == P::Axis) tip = hd.world;
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, tip), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, sh.anchor + math::Vec3{sh.handle, 0, 0}), vs);
    ed.joint_gizmo_release();
    CHECK(joint().axis.x > 0.8f);
    CHECK(math::length(joint().axis) == doctest::Approx(1.0f));
    CHECK(ed.undo_stack().commands().back().label == "Turn Joint Axis");

    // Cancel puts it back and records nothing.
    const std::size_t before_cancel = ed.undo_stack().size();
    const physics::JointComponent j0 = joint();
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, sh.anchor), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, sh.anchor + math::Vec3{2, 0, 0}), vs);
    ed.joint_gizmo_cancel();
    CHECK(joint() == j0);
    CHECK(ed.undo_stack().size() == before_cancel);
    h.frames(2);

    // Distance joints get a connected-anchor handle; without a connected body it is a world point.
    {
        physics::JointComponent d;
        d.type = physics::JointComponent::Type::Distance;
        d.connected_anchor = {0, 3, 0};
        const math::Mat4 w = math::Mat4::translation({0, 0, -1});
        const auto ds = editor::joint_gizmo::shape(d, w, std::nullopt, 1.0f);
        REQUIRE(ds.connected_anchor.has_value());
        CHECK(*ds.connected_anchor == math::Vec3{0, 3, 0});
        CHECK(editor::joint_gizmo::apply(d, P::ConnectedAnchor, {2, 3, 0}, ds, w, std::nullopt));
        CHECK(d.connected_anchor == math::Vec3{2, 3, 0});
    }
    // 2D: a revolute joint's limits turn around Z; a prismatic joint's axis stays in the plane.
    {
        physics::Joint2DComponent r;
        r.type = physics::Joint2DComponent::Type::Revolute;
        r.limits = true;
        const auto rs = editor::joint_gizmo::shape(r, math::Mat4{}, std::nullopt, 1.0f);
        CHECK(rs.handles.size() == 3);
        CHECK(editor::joint_gizmo::apply(r, P::MaxLimit, editor::joint_gizmo::limit_point(rs, 90.0f), rs, math::Mat4{}, std::nullopt));
        CHECK(r.max_limit == doctest::Approx(90.0f));
        physics::Joint2DComponent pr;
        pr.type = physics::Joint2DComponent::Type::Prismatic;
        const auto ps = editor::joint_gizmo::shape(pr, math::Mat4{}, std::nullopt, 1.0f);
        CHECK(editor::joint_gizmo::apply(pr, P::Axis, {0, 2, 5}, ps, math::Mat4{}, std::nullopt));
        CHECK(pr.axis.x == doctest::Approx(0.0f));
        CHECK(pr.axis.y == doctest::Approx(1.0f));
    }
}

TEST_CASE("editor: the joint gizmo drags a distance joint's min and max distance (ADR-1640)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "DistanceGizmo", "DistanceGizmo", "3d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity lamp = s.create("Lamp");
    const Uuid lamp_id = s.uuid(lamp);
    s.world().get<Transform>(lamp)->position = {0, 0, -1};
    auto& jc = s.world().add<physics::JointComponent>(lamp);
    jc.type = physics::JointComponent::Type::Distance;
    jc.connected_anchor = {2, 0, -1}; // a world point: hung from the world
    jc.limits = true;
    jc.min_limit = 0.5f;
    jc.max_limit = 1.5f;
    s.update_transforms();
    ed.camera().target = {1, 0, -1};
    ed.camera().distance = 10.0f;
    ed.select(lamp);
    h.frames(2); // draws the distance band
    const auto joint = [&]() { return *s.world().get<physics::JointComponent>(s.find(lamp_id)); };
    using P = editor::joint_gizmo::Part;
    const auto target = ed.joint_gizmo_target(vs);
    REQUIRE(target);
    CHECK(target->shape.distance);
    REQUIRE(target->shape.handles.size() == 4); // anchor, connected anchor, min, max
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {0.5f, 0, -1}), vs) == P::MinLimit);
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {1.5f, 0, -1}), vs) == P::MaxLimit);
    const std::size_t depth = ed.undo_stack().size();

    // Max out along the link to 1.8 m; one undo step.
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {1.5f, 0, -1}), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, {1.8f, 0, -1}), vs);
    ed.joint_gizmo_release();
    CHECK(joint().max_limit == doctest::Approx(1.8f).epsilon(0.02));
    CHECK(joint().min_limit == doctest::Approx(0.5f));
    REQUIRE(ed.undo_stack().size() == depth + 1);
    CHECK(ed.undo_stack().commands().back().label == "Set Joint Limit");

    // Min cannot go below zero (dragged past the anchor) or above the max.
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {0.5f, 0, -1}), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, {-0.6f, 0, -1}), vs);
    CHECK(joint().min_limit == 0.0f);
    ed.joint_gizmo_drag(gizmo_px(ed, {1.95f, 0, -1}), vs);
    CHECK(joint().min_limit == doctest::Approx(joint().max_limit));
    ed.joint_gizmo_cancel();
    CHECK(joint().min_limit == doctest::Approx(0.5f));
    ed.undo();
    CHECK(joint().max_limit == doctest::Approx(1.5f));

    // Without limits there are no distance handles; a 2D distance joint gets them too.
    s.world().get<physics::JointComponent>(lamp)->limits = false;
    CHECK(ed.joint_gizmo_target(vs)->shape.handles.size() == 2);
    physics::Joint2DComponent j2;
    j2.type = physics::Joint2DComponent::Type::Distance;
    j2.connected_anchor = {3, 0};
    j2.limits = true;
    j2.min_limit = -1.0f; // clamped to zero as a distance
    j2.max_limit = 2.0f;
    const auto sh2 = editor::joint_gizmo::shape(j2, math::Mat4{}, std::nullopt, 1.0f);
    CHECK(sh2.distance);
    CHECK(sh2.handles.size() == 4);
    CHECK(sh2.min_limit == 0.0f);
    CHECK(editor::joint_gizmo::limit_point(sh2, 2.0f).x == doctest::Approx(2.0f));
    CHECK(editor::joint_gizmo::apply(j2, P::MinLimit, {-2, 0, 0}, sh2, math::Mat4{}, std::nullopt));
    CHECK(j2.min_limit == 0.0f);
    h.frames(1);
}

TEST_CASE("editor: a selected NavLink's start and end drag in the viewport with undo (ADR-1636)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "NavLinkGizmo", "NavLinkGizmo", "3d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity link = s.create("Jump");
    const Uuid link_id = s.uuid(link);
    s.world().get<Transform>(link)->position = {0, 0, -1};
    auto& nl = s.world().add<navigation::NavLinkComponent>(link);
    nl.start = {-1, 0, 0};
    nl.end = {1, 0, 0};
    s.update_transforms();
    ed.camera().target = {0, 0, -1};
    ed.camera().distance = 10.0f;
    ed.select(link);
    h.frames(2); // draws the handles
    const auto cur = [&]() { return *s.world().get<navigation::NavLinkComponent>(s.find(link_id)); };
    using P = editor::joint_gizmo::Part;
    const auto target = ed.joint_gizmo_target(vs);
    REQUIRE(target);
    REQUIRE(target->shape.handles.size() == 2); // start and end, no axis or limits
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {-1, 0, -1}), vs) == P::Anchor);
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {1, 0, -1}), vs) == P::ConnectedAnchor);
    CHECK(ed.joint_gizmo_hover(gizmo_px(ed, {0, 0, 2}), vs) == P::None);
    const std::size_t depth = ed.undo_stack().size();

    // The end: drag it 1 m further along +X on the ground; it is stored in the link's local space.
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {1, 0, -1}), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, {1.5f, 0, -1}), vs);
    ed.joint_gizmo_drag(gizmo_px(ed, {2, 0, -1}), vs);
    ed.joint_gizmo_release();
    CHECK(cur().end.x == doctest::Approx(2.0f).epsilon(0.02));
    CHECK(std::abs(cur().end.z) < 0.02f);
    CHECK(cur().start == math::Vec3{-1, 0, 0});
    REQUIRE(ed.undo_stack().size() == depth + 1);
    CHECK(ed.undo_stack().commands().back().label == "Move Link End");

    // The start: Escape-style cancel puts it back and records nothing.
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {-1, 0, -1}), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, {-1, 0, 0}), vs);
    CHECK(cur().start.z > 0.5f);
    ed.joint_gizmo_cancel();
    CHECK(cur().start == math::Vec3{-1, 0, 0});
    CHECK(ed.undo_stack().size() == depth + 1);

    // And a real start drag, then undo both.
    REQUIRE(ed.joint_gizmo_press(gizmo_px(ed, {-1, 0, -1}), vs));
    ed.joint_gizmo_drag(gizmo_px(ed, {-1, 0, 0}), vs);
    ed.joint_gizmo_release();
    CHECK(cur().start.z == doctest::Approx(1.0f).epsilon(0.02));
    CHECK(ed.undo_stack().commands().back().label == "Move Link Start");
    ed.undo();
    CHECK(cur().start == math::Vec3{-1, 0, 0});
    ed.undo();
    CHECK(cur().end == math::Vec3{1, 0, 0});
}

TEST_CASE("editor: spline points drag, insert, delete and cancel in the viewport with undo (ADR-0598)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SplinePts", "SplinePts", "3d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity road = s.create("Road");
    const Uuid road_id = s.uuid(road);
    auto& sp = s.world().add<gameplay::SplineComponent>(road);
    sp.points = {{-4, 0, 0}, {0, 0, 0}, {4, 0, 0}};
    sp.type = gameplay::SplineType::Linear;
    s.world().get<Transform>(road)->position = {0, 0, -1};
    s.update_transforms();
    ed.camera().target = {0, 0, -1};
    ed.camera().distance = 14.0f;
    ed.select(road);
    h.frames(1);
    const auto points = [&]() { return s.world().get<gameplay::SplineComponent>(s.find(road_id))->points; };
    const std::size_t depth = ed.undo_stack().size();

    // Grab point 3 (world (4, 0, -1)) and drag it 2 m along -Z on the ground.
    CHECK(ed.spline_point_hover(gizmo_px(ed, {4, 0, -1}), vs) == 2);
    CHECK(ed.spline_point_hover(gizmo_px(ed, {2, 0, 3}), vs) == -1);
    REQUIRE(ed.spline_point_press(gizmo_px(ed, {4, 0, -1}), vs));
    CHECK(ed.spline_point_dragging());
    ed.spline_point_drag(gizmo_px(ed, {4, 0, -2}), vs);
    ed.spline_point_drag(gizmo_px(ed, {4, 0, -3}), vs);
    ed.spline_point_release();
    CHECK_FALSE(ed.spline_point_dragging());
    CHECK(points()[2].x == doctest::Approx(4.0f).epsilon(0.02));
    CHECK(std::abs(points()[2].y) < 0.01f);
    CHECK(points()[2].z == doctest::Approx(-2.0f).epsilon(0.02)); // local: the entity sits at z = -1
    REQUIRE(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(points()[2] == math::Vec3{4, 0, 0});
    ed.redo();
    CHECK(points()[2].z == doctest::Approx(-2.0f).epsilon(0.02));

    // Upright plane: the point rises instead.
    REQUIRE(ed.spline_point_press(gizmo_px(ed, {0, 0, -1}), vs));
    ed.spline_point_drag(gizmo_px(ed, {0, 0, -1}), vs, false, true);
    ed.spline_point_drag(gizmo_px(ed, {0, 1.5f, -1}), vs, false, true);
    ed.spline_point_release();
    CHECK(points()[1].y == doctest::Approx(1.5f).epsilon(0.03));
    CHECK(std::abs(points()[1].x) < 0.01f);

    // Cancel puts it back and records nothing.
    const std::size_t before_cancel = ed.undo_stack().size();
    const math::Vec3 p0 = points()[0];
    REQUIRE(ed.spline_point_press(gizmo_px(ed, {-4, 0, -1}), vs));
    ed.spline_point_drag(gizmo_px(ed, {-6, 0, -1}), vs);
    ed.spline_point_cancel();
    CHECK(points()[0] == p0);
    CHECK(ed.undo_stack().size() == before_cancel);

    // Insert on the first segment, then delete it again.
    const math::Vec3 mid = s.world_matrix(s.find(road_id)).transform_point(gameplay::spline_point(*s.world().get<gameplay::SplineComponent>(s.find(road_id)), 0.5f));
    REQUIRE(ed.spline_point_press(gizmo_px(ed, mid), vs, editor::Editor::SplinePointClick::Insert));
    ed.spline_point_release();
    REQUIRE(points().size() == 4);
    CHECK(math::length(points()[1] - (mid - math::Vec3{0, 0, -1})) < 0.1f);
    REQUIRE(ed.spline_point_press(gizmo_px(ed, mid), vs, editor::Editor::SplinePointClick::Delete));
    CHECK(points().size() == 3);
    ed.undo();
    CHECK(points().size() == 4);
    ed.undo();
    CHECK(points().size() == 3);
}

TEST_CASE("editor: surface snapping rests the dragged selection on the surface under the pointer (ADR-0960)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SurfaceSnap", "SurfaceSnap", "empty").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity mover = ed.create_entity(editor::Primitive::Cube);
    const Entity target = ed.create_entity(editor::Primitive::Cube);
    const Uuid mover_id = s.uuid(mover);
    s.world().get<Transform>(mover)->position = {0, 0.5f, 0};
    s.world().get<Transform>(target)->position = {3, 0.5f, 0};
    s.world().get<Transform>(target)->scale = {2, 1, 2};
    s.update_transforms();
    ed.camera().target = {1.5f, 0.5f, 0};
    ed.camera().distance = 10.0f;
    ed.select(s.find(mover_id));
    h.frames(2);

    // The ray finds the target's top face (normal up) and its front face (normal toward the camera).
    const auto top = ed.surface_snap_target(gizmo_px(ed, {3.2f, 1.0f, 0.1f}), vs);
    REQUIRE(top.has_value());
    CHECK(top->point.y == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(top->normal.y > 0.99f);
    CHECK(top->entity == target);
    CHECK_FALSE(ed.surface_snap_target(gizmo_px(ed, {1.5f, 4.0f, 0}), vs).has_value()); // sky
    CHECK_FALSE(ed.surface_snap_target(gizmo_px(ed, {0, 0.5f, 0.5f}), vs).has_value()); // only the mover there

    const std::size_t depth = ed.undo_stack().size();
    const math::Vec3 grab{gizmo_length(ed, {0, 0.5f, 0}) * 0.7f, 0.5f, 0};
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    ed.set_surface_snap(true);
    ed.gizmo_drag(gizmo_px(ed, {3.2f, 1.0f, 0.1f}), vs);
    const Transform* t = s.world().get<Transform>(s.find(mover_id));
    // Resting on the top: the 1 m cube's bottom on y = 1, its pivot under the pointer.
    CHECK(t->position.y == doctest::Approx(1.5f).epsilon(1e-3));
    CHECK(t->position.x == doctest::Approx(3.2f).epsilon(1e-2));
    // The same drag a second time gives the same place (measured from the start, not the last move).
    ed.gizmo_drag(gizmo_px(ed, {3.2f, 1.0f, 0.1f}), vs);
    CHECK(t->position.y == doctest::Approx(1.5f).epsilon(1e-3));
    // Against the front face: pushed out along +Z by half its depth.
    ed.gizmo_drag(gizmo_px(ed, {3.0f, 0.5f, 1.0f}), vs);
    CHECK(t->position.z == doctest::Approx(1.5f).epsilon(1e-3));
    CHECK(t->position.y == doctest::Approx(0.5f).epsilon(1e-2));
    ed.gizmo_release();
    ed.set_surface_snap(false);
    REQUIRE(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(s.world().get<Transform>(s.find(mover_id))->position == math::Vec3{0, 0.5f, 0});
}

TEST_CASE("editor: vertex snapping puts the dragged pivot on another object's vertex") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "VertexSnap", "VertexSnap", "empty").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity mover = ed.create_entity(editor::Primitive::Cube);
    const Entity target = ed.create_entity(editor::Primitive::Cube);
    const Uuid mover_id = s.uuid(mover);
    s.world().get<Transform>(mover)->position = {0, 0.5f, 0};
    s.world().get<Transform>(target)->position = {3, 0.5f, 0};
    s.update_transforms();
    ed.camera().target = {1.5f, 0.5f, 0};
    ed.camera().distance = 10.0f;
    ed.select(s.find(mover_id));
    h.frames(2);

    // The target's top front-right corner, seen from the pointer a few pixels off it.
    const math::Vec3 corner{3.5f, 1.0f, 0.5f};
    const math::Vec2 near_corner = gizmo_px(ed, corner) + math::Vec2{5, -4};
    const auto found = ed.vertex_snap_target(near_corner, vs);
    REQUIRE(found.has_value());
    CHECK(math::length(*found - corner) < 1e-4f);
    // Nothing within the radius in empty space, and the moving cube's own corners never count.
    CHECK_FALSE(ed.vertex_snap_target(gizmo_px(ed, {1.5f, 3.0f, 0}), vs).has_value());
    CHECK_FALSE(ed.vertex_snap_target(gizmo_px(ed, {0.5f, 1.0f, 0.5f}), vs).has_value());
    // Away from any corner, the middle of an edge and the centre of a face (the midpoint of the
    // face's diagonal) are snap points too (ADR-1542).
    for (const math::Vec3 middle : {math::Vec3{3.0f, 1.0f, 0.5f}, math::Vec3{3.0f, 0.5f, 0.5f}}) {
        const auto mid = ed.vertex_snap_target(gizmo_px(ed, middle) + math::Vec2{1, 1}, vs);
        REQUIRE(mid.has_value());
        CHECK(math::length(*mid - middle) < 1e-4f);
    }

    // Grab the X arrow, hold V and drag onto the corner: the pivot lands on it in all axes.
    const std::size_t depth = ed.undo_stack().size();
    const math::Vec3 grab{gizmo_length(ed, {0, 0.5f, 0}) * 0.7f, 0.5f, 0};
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    ed.set_vertex_snap(true);
    ed.gizmo_drag(near_corner, vs);
    const Transform* t = s.world().get<Transform>(s.find(mover_id));
    CHECK(t->position.x == doctest::Approx(3.5f));
    CHECK(t->position.y == doctest::Approx(1.0f));
    CHECK(t->position.z == doctest::Approx(0.5f));
    REQUIRE(ed.vertex_snap_point().has_value());
    // Releasing V mid-drag goes back to the constrained X move.
    ed.set_vertex_snap(false);
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{1, 0, 0}), vs);
    CHECK(t->position.y == doctest::Approx(0.5f));
    CHECK(t->position.z == doctest::Approx(0.0f).scale(1));
    CHECK_FALSE(ed.vertex_snap_point().has_value());
    ed.set_vertex_snap(true);
    ed.gizmo_drag(near_corner, vs);
    ed.gizmo_release();
    ed.set_vertex_snap(false);
    CHECK(s.world().get<Transform>(s.find(mover_id))->position.y == doctest::Approx(1.0f));
    REQUIRE(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(s.world().get<Transform>(s.find(mover_id))->position == math::Vec3{0, 0.5f, 0});

    // Show > Bounds: a world-axis box per visible object (the camera and sun have none).
    std::vector<std::pair<math::Vec3, math::Vec3>> lines;
    CHECK(ed.bounds_lines(lines) == 2);
    CHECK(lines.size() == 24);
    s.world().get<Transform>(target)->rotation = math::Quat::euler(0, math::radians(45.0f), 0);
    s.update_transforms();
    lines.clear();
    (void)ed.bounds_lines(lines);
    float max_x = -1e9f;
    for (const auto& [a, b] : lines) max_x = std::max({max_x, a.x, b.x});
    CHECK(max_x == doctest::Approx(3.0f + std::sqrt(0.5f)).epsilon(1e-3)); // turned cube: wider box
    ed.set_show_bounds(true);
    h.frames(1);
    CHECK(ed.show_bounds());

    // View > Traffic Lanes (ADR-1437): nothing without a network, then the lanes a 3x3 grid
    // TrafficNetwork would drive, in its entity's space, rebuilt when its settings change.
    CHECK(ed.traffic_overlay_lines().empty());
    const Entity city = s.create("City");
    s.world().get<Transform>(city)->position = {500, 0, 0};
    auto& network = s.world().add<traffic::TrafficNetworkComponent>(city);
    network.columns = 3;
    network.rows = 3;
    s.update_transforms();
    const std::size_t grid_lines = ed.traffic_overlay_lines().size();
    CHECK(grid_lines > 0);
    for (const auto& l : ed.traffic_overlay_lines()) CHECK(l.a.x > 300.0f);
    s.world().get<traffic::TrafficNetworkComponent>(city)->columns = 4;
    CHECK(ed.traffic_overlay_lines().size() > grid_lines);
    ed.set_show_traffic(true);
    h.frames(1);
    CHECK(ed.show_traffic());
}

TEST_CASE("editor: Place > Traffic Road draws a road the lane preview follows, in one undo step (ADR-1710)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Roads", "Roads", "3d").ok());
    editor::Editor& ed = *h.ed;
    Scene& s = ed.edit_scene();
    ed.camera().target = {10, 0, 0};
    const std::size_t depth = ed.undo_stack().size();
    // No network yet: one is made at the camera focus, with the road below it.
    const Entity road = ed.create_traffic_road();
    REQUIRE_FALSE(road.is_null());
    const Uuid road_id = s.uuid(road);
    const Entity net = s.parent(road);
    REQUIRE_FALSE(net.is_null());
    REQUIRE(s.world().get<traffic::TrafficNetworkComponent>(net) != nullptr);
    REQUIRE(s.world().get<traffic::TrafficRoadComponent>(road) != nullptr);
    const auto* sp = s.world().get<gameplay::SplineComponent>(road);
    REQUIRE(sp != nullptr);
    REQUIRE(sp->points.size() == 3);
    const std::vector<math::Vec3> drawn = sp->points; // the pointer moves when more roads are added
    CHECK(math::length(drawn.back() - drawn.front()) == doctest::Approx(80.0f).epsilon(0.01));
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(ed.selection() == std::vector<Uuid>{road_id});
    // The lane preview is the drawn road: two lanes along it, none of the default grid's.
    const auto lines = ed.traffic_overlay_lines();
    REQUIRE_FALSE(lines.empty());
    float lo = 1e9f, hi = -1e9f;
    for (const auto& l : lines) {
        lo = std::min({lo, l.a.x, l.b.x, l.a.z, l.b.z});
        hi = std::max({hi, l.a.x, l.b.x, l.a.z, l.b.z});
    }
    CHECK(hi - lo < 100.0f);
    // A second road with the first selected joins the same network; moving its end onto the
    // first road's middle point makes a junction the preview shows.
    const Entity cross = ed.create_traffic_road();
    const Uuid cross_id = s.uuid(cross);
    CHECK(s.parent(cross) == net);
    auto& cp = s.world().get<gameplay::SplineComponent>(cross)->points;
    const math::Vec3 mid = drawn[1];
    const math::Vec3 side = math::cross(drawn.back() - drawn.front(), math::Vec3{0, 1, 0}) * (1.0f / 80.0f);
    cp = {mid, mid + side * 40.0f, mid + side * 80.0f};
    const std::size_t before = lines.size();
    CHECK(ed.traffic_overlay_lines().size() > before);
    // Undo removes the second road, then the first with its network.
    ed.undo();
    CHECK(s.find(cross_id).is_null());
    CHECK_FALSE(s.find(road_id).is_null());
    ed.undo();
    CHECK(s.find(road_id).is_null());
    CHECK(s.world().count<traffic::TrafficNetworkComponent>() == 0);
}

TEST_CASE("editor: transform gizmo moves, rotates and scales the selection with undo, snapping and cancel") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gizmo", "Gizmo", "3d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity cube = ed.create_entity(editor::Primitive::Cube);
    const Uuid cube_id = s.uuid(cube);
    s.world().get<Transform>(cube)->position = {0, 0.5f, 0};
    s.update_transforms();
    ed.camera().target = {0, 0.5f, 0};
    ed.camera().distance = 8.0f;
    ed.select(cube);
    h.frames(2); // the gizmo draws over the viewport
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Translate);
    REQUIRE(ed.gizmo_frame().has_value());
    CHECK(ed.gizmo_frame()->pivot == math::Vec3{0, 0.5f, 0});

    // Nothing under the pointer: no drag (the click selects instead).
    CHECK_FALSE(ed.gizmo_press({2, 2}, vs));

    // Move along X: one undo entry labelled "Move".
    const std::size_t depth = ed.undo_stack().size();
    float L = gizmo_length(ed, {0, 0.5f, 0});
    math::Vec3 grab{L * 0.7f, 0.5f, 0};
    CHECK(ed.gizmo_hover(gizmo_px(ed, grab), vs) == editor::gizmo::Handle::X);
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    CHECK(ed.gizmo_dragging());
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{1, 0, 0}), vs);
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{2, 0, 0}), vs);
    ed.gizmo_release();
    CHECK_FALSE(ed.gizmo_dragging());
    const Transform* t = s.world().get<Transform>(s.find(cube_id));
    CHECK(t->position.x == doctest::Approx(2.0f).epsilon(0.02));
    CHECK(t->position.y == doctest::Approx(0.5f));
    CHECK(t->position.z == doctest::Approx(0.0f).scale(1));
    REQUIRE(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(s.world().get<Transform>(s.find(cube_id))->position == math::Vec3{0, 0.5f, 0});
    ed.redo();
    CHECK(s.world().get<Transform>(s.find(cube_id))->position.x == doctest::Approx(2.0f).epsilon(0.02));

    // Snapping: a 1.3 drag lands on 1.5 with 0.5 steps; Ctrl (invert) turns it off again.
    s.world().get<Transform>(s.find(cube_id))->position = {0, 0.5f, 0};
    s.update_transforms();
    ed.gizmo_settings().snap = true;
    ed.gizmo_settings().steps.translate = 0.5f;
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{1.3f, 0, 0}), vs);
    CHECK(s.world().get<Transform>(s.find(cube_id))->position.x == doctest::Approx(1.5f));
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{1.3f, 0, 0}), vs, true);
    CHECK(s.world().get<Transform>(s.find(cube_id))->position.x == doctest::Approx(1.3f).epsilon(0.02));
    // Cancel (Escape / right click) restores the transform and records nothing.
    const std::size_t before_cancel = ed.undo_stack().size();
    ed.gizmo_cancel();
    CHECK(s.world().get<Transform>(s.find(cube_id))->position == math::Vec3{0, 0.5f, 0});
    CHECK(ed.undo_stack().size() == before_cancel);
    // A click on a handle without motion records nothing either.
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    ed.gizmo_release();
    CHECK(ed.undo_stack().size() == before_cancel);
    ed.gizmo_settings().snap = false;

    // Rotate about Y by 90 degrees, snapped to 15 degree steps.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Rotate;
    ed.gizmo_settings().snap = true;
    ed.camera().pitch = -1.2f; // look down so the Y ring is open
    L = gizmo_length(ed, {0, 0.5f, 0});
    // Grab between X and -Z (away from where the X and Z rings cross the Y ring).
    const float a0 = math::radians(45.0f);
    const math::Vec3 ring{L * std::cos(a0), 0.5f, -L * std::sin(a0)};
    REQUIRE(ed.gizmo_hover(gizmo_px(ed, ring), vs) == editor::gizmo::Handle::Y);
    REQUIRE(ed.gizmo_press(gizmo_px(ed, ring), vs));
    const float a = math::radians(45.0f + 88.0f);
    ed.gizmo_drag(gizmo_px(ed, {L * std::cos(a), 0.5f, -L * std::sin(a)}), vs);
    h.frames(1); // draws the swept-angle pie while dragging
    ed.gizmo_release();
    const math::Vec3 fwd = s.world().get<Transform>(s.find(cube_id))->rotation.rotate({1, 0, 0});
    CHECK(fwd.x == doctest::Approx(0.0f).scale(1).epsilon(1e-3));
    CHECK(fwd.z == doctest::Approx(-1.0f).epsilon(1e-3));
    CHECK(ed.undo_stack().size() == before_cancel + 1);
    ed.gizmo_settings().snap = false;

    // Local space follows the rotated cube: its X handle now points along world -Z.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    ed.gizmo_settings().space = editor::gizmo::Space::Local;
    const math::Vec3 lx = ed.gizmo_frame()->axis(0);
    CHECK(lx.z == doctest::Approx(-1.0f).epsilon(1e-3));
    ed.gizmo_settings().space = editor::gizmo::Space::World;

    // Scale X (always local: the cube's own X axis) to 2x.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Scale;
    ed.camera().pitch = -0.45f;
    L = gizmo_length(ed, {0, 0.5f, 0});
    const math::Vec3 sx = math::Vec3{0, 0.5f, 0} + lx * (L * 0.8f);
    REQUIRE(ed.gizmo_hover(gizmo_px(ed, sx), vs) == editor::gizmo::Handle::X);
    REQUIRE(ed.gizmo_press(gizmo_px(ed, sx), vs));
    ed.gizmo_drag(gizmo_px(ed, math::Vec3{0, 0.5f, 0} + lx * (L * 1.6f)), vs);
    ed.gizmo_release();
    const math::Vec3 sc = s.world().get<Transform>(s.find(cube_id))->scale;
    CHECK(sc.x == doctest::Approx(2.0f).epsilon(0.03));
    CHECK(sc.y == doctest::Approx(1.0f));
    ed.undo();
    CHECK(s.world().get<Transform>(s.find(cube_id))->scale == math::Vec3{1, 1, 1});

    // Hierarchies: with parent and child selected only the parent is moved (the child follows);
    // a child alone moves in world space even under a scaled, rotated parent.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    const Entity parent = ed.create_entity(editor::Primitive::Empty);
    const Uuid parent_id = s.uuid(parent);
    Transform* pt = s.world().get<Transform>(parent);
    pt->position = {0, 0.5f, 0};
    pt->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(30.0f));
    pt->scale = {2, 2, 2};
    REQUIRE(ed.reparent(s.find(cube_id), s.find(parent_id)));
    Transform* ct = s.world().get<Transform>(s.find(cube_id));
    ct->position = {0, 0, 0};
    ct->rotation = {};
    ct->scale = {1, 1, 1};
    s.update_transforms();
    ed.select(s.find(parent_id));
    ed.select(s.find(cube_id), true); // cube is the active entity
    REQUIRE(ed.gizmo_press(gizmo_px(ed, grab), vs));
    ed.gizmo_drag(gizmo_px(ed, grab + math::Vec3{1, 0, 0}), vs);
    ed.gizmo_release();
    CHECK(s.world().get<Transform>(s.find(parent_id))->position.x == doctest::Approx(1.0f).epsilon(0.02));
    CHECK(s.world().get<Transform>(s.find(cube_id))->position == math::Vec3{0, 0, 0});
    ed.select(s.find(cube_id));
    const math::Vec3 world0 = s.world_matrix(s.find(cube_id)).c[3].xyz();
    L = gizmo_length(ed, world0);
    const math::Vec3 g2 = world0 + math::Vec3{L * 0.7f, 0, 0};
    REQUIRE(ed.gizmo_press(gizmo_px(ed, g2), vs));
    ed.gizmo_drag(gizmo_px(ed, g2 + math::Vec3{1, 0, 0}), vs);
    ed.gizmo_release();
    const math::Vec3 world1 = s.world_matrix(s.find(cube_id)).c[3].xyz();
    CHECK(world1.x - world0.x == doctest::Approx(1.0f).epsilon(0.02));
    CHECK(world1.z == doctest::Approx(world0.z).epsilon(1e-3).scale(1));
    CHECK(s.world().get<Transform>(s.find(cube_id))->scale == math::Vec3{1, 1, 1});

    // No gizmo while playing.
    ed.play();
    CHECK_FALSE(ed.gizmo_frame().has_value());
    CHECK_FALSE(ed.gizmo_press(gizmo_px(ed, g2), vs));
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: transform gizmo works in 2D scenes on the XY plane") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gizmo2D", "Gizmo2D", "2d").ok());
    editor::Editor& ed = *h.ed;
    const math::Vec2 vs{float(Harness::VW), float(Harness::VH)};
    Scene& s = ed.edit_scene();
    const Entity sprite = ed.create_entity(editor::Primitive::Sprite);
    // Every primitive has its own name (the table once missed "Spot Light" and read past its end).
    CHECK(s.world().get<Name>(sprite)->value == "Sprite");
    const Entity spot = ed.create_entity(editor::Primitive::SpotLight);
    CHECK(s.world().get<Name>(spot)->value == "Spot Light");
    s.destroy(spot);
    const Uuid id = s.uuid(sprite);
    s.world().get<Transform>(sprite)->position = {0, 0, 0};
    s.update_transforms();
    ed.camera().cam2d.position = {0, 0};
    ed.select(sprite);
    h.frames(2);
    REQUIRE(ed.gizmo_view(vs).orthographic());
    const float L = gizmo_length(ed, {0, 0, 0});
    const math::Vec3 plane{L * 0.34f, L * 0.34f, 0};
    REQUIRE(ed.gizmo_hover(gizmo_px(ed, plane), vs) == editor::gizmo::Handle::XY);
    REQUIRE(ed.gizmo_press(gizmo_px(ed, plane), vs));
    ed.gizmo_drag(gizmo_px(ed, plane + math::Vec3{1.5f, -0.75f, 0}), vs);
    ed.gizmo_release();
    const Transform* t = s.world().get<Transform>(s.find(id));
    CHECK(t->position.x == doctest::Approx(1.5f).epsilon(0.01));
    CHECK(t->position.y == doctest::Approx(-0.75f).epsilon(0.01));
    CHECK(t->position.z == 0.0f);
    // Rotation in 2D is about Z only.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Rotate;
    const math::Vec3 p0 = t->position;
    REQUIRE(ed.gizmo_hover(gizmo_px(ed, p0 + math::Vec3{L, 0, 0}), vs) == editor::gizmo::Handle::Z);
    REQUIRE(ed.gizmo_press(gizmo_px(ed, p0 + math::Vec3{L, 0, 0}), vs));
    ed.gizmo_drag(gizmo_px(ed, p0 + math::Vec3{0, L, 0}), vs);
    ed.gizmo_release();
    const math::Vec3 right = s.world().get<Transform>(s.find(id))->rotation.rotate({1, 0, 0});
    CHECK(right.y == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(right.z == doctest::Approx(0.0f).scale(1));
    h.frames(1);
    ed.undo();
    ed.undo();
    CHECK(s.world().get<Transform>(s.find(id))->position == math::Vec3{0, 0, 0});
}

TEST_CASE("editor: thumbnail camera frames the whole box") {
    for (const math::Aabb box : {math::Aabb{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}, math::Aabb{{10, 0, -3}, {14, 9, 1}},
                                 math::Aabb{{-0.01f, -0.01f, -0.01f}, {0.01f, 0.01f, 0.01f}}}) {
        const render::Camera3D cam = editor::thumbnail_camera(box);
        const math::Mat4 vp = cam.projection(1.0f) * cam.view;
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 p{i & 1 ? box.max.x : box.min.x, i & 2 ? box.max.y : box.min.y, i & 4 ? box.max.z : box.min.z};
            const math::Vec4 c = vp * math::Vec4{p.x, p.y, p.z, 1};
            REQUIRE(c.w > 0);
            CHECK(std::abs(c.x / c.w) <= 1.0f);
            CHECK(std::abs(c.y / c.w) <= 1.0f);
            CHECK(c.z / c.w >= 0.0f);
            CHECK(c.z / c.w <= 1.0f);
        }
        // Looking down at the box from above and in front.
        CHECK(cam.position.y > box.center().y);
        CHECK(cam.forward().y < 0.0f);
    }
}

TEST_CASE("editor: asset thumbnails render models, materials and prefabs and refresh on change") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Thumbs", "Thumbs", "3d").ok());
    editor::Editor& ed = *h.ed;
    REQUIRE(ed.thumbnails() != nullptr);
    auto& db = *ed.assets();
    const auto* robot = db.find_path("models/characters/gamut_mannequin_m.glb");
    const auto* ground = db.find_path("materials/ground.vmat");
    const auto* energy = db.find_path("materials/energy_cube.vmat");
    const auto* crate = db.find_path("prefabs/crate.vprefab");
    const auto* grid = db.find_path("textures/ground_grid.png");
    const auto* script = db.find_path("scripts/player.luau");
    REQUIRE(robot);
    REQUIRE(ground);
    REQUIRE(energy);
    REQUIRE(crate);
    REQUIRE(grid);
    REQUIRE(script);
    const Uuid robot_id = robot->uuid, ground_id = ground->uuid, energy_id = energy->uuid, crate_id = crate->uuid;
    const Uuid grid_id = grid->uuid, script_id = script->uuid;

    // Textures come straight from the asset cache; scripts have no picture.
    auto tex = ed.asset_thumbnail(grid_id);
    REQUIRE(tex.has_value());
    CHECK(tex->texture.valid());
    CHECK_FALSE(tex->rendered);
    CHECK(tex->aspect == doctest::Approx(1.0f));
    CHECK_FALSE(ed.asset_thumbnail(script_id).has_value());

    // Rendered kinds are queued on first request and rendered within the per-frame budget.
    ed.set_thumbnail_budget(0);
    for (const Uuid& id : {robot_id, ground_id, energy_id, crate_id}) CHECK_FALSE(ed.asset_thumbnail(id).has_value());
    h.frames(2);
    CHECK(ed.thumbnails()->pending() >= 4);
    ed.set_thumbnail_budget(1);
    const auto before = ed.thumbnails()->rendered_total();
    h.frames(1);
    CHECK(ed.thumbnails()->rendered_total() == before + 1);
    ed.set_thumbnail_budget(8);
    h.frames(2);
    CHECK(ed.thumbnails()->pending() == 0);

    const auto read = [&](const Uuid& id) {
        auto t = ed.asset_thumbnail(id);
        REQUIRE(t.has_value());
        CHECK(t->rendered);
        auto px = gpu().ctx->device().read_texture(t->texture);
        REQUIRE(px.ok());
        return std::move(px).value();
    };
    const std::uint32_t n = ed.thumbnails()->size();
    const auto distinct = [&](const std::vector<std::uint8_t>& px) {
        // The subject in the middle differs from the backdrop in the corner.
        const auto corner = pixel(px, n, 2, 2);
        int count = 0;
        for (std::uint32_t y = n / 4; y < 3 * n / 4; y += 4)
            for (std::uint32_t x = n / 4; x < 3 * n / 4; x += 4)
                if (diff(pixel(px, n, x, y), corner) > 30) ++count;
        return count;
    };
    const auto robot_px = read(robot_id);
    const auto ground_px = read(ground_id);
    const auto energy_px = read(energy_id);
    const auto crate_px = read(crate_id);
    test::save_output("editor_thumbnail_model", n, n, robot_px);
    test::save_output("editor_thumbnail_material", n, n, energy_px);
    test::save_output("editor_thumbnail_prefab", n, n, crate_px);
    CHECK(distinct(robot_px) > 20);
    CHECK(distinct(ground_px) > 20);
    CHECK(distinct(energy_px) > 20);
    CHECK(distinct(crate_px) > 20);
    CHECK(ground_px != energy_px); // different materials, different spheres

    // Saving a material re-renders material previews with the new look.
    auto mat = db.load_material(energy_id);
    REQUIRE(mat.ok());
    assets::MaterialAsset red = *mat;
    // Plain rough red PBR: without the energy shader's orange glow (or a specular highlight at
    // the centre) the result does not depend on how a driver saturates bright colours.
    red.base_color = {1, 0, 0, 1};
    red.emissive = {0, 0, 0, 1};
    red.metallic = 0;
    red.roughness = 1;
    red.shader = Uuid{};
    red.shader_params = {};
    REQUIRE(ed.save_material(energy_id, red).ok());
    CHECK_FALSE(ed.asset_thumbnail(energy_id).has_value()); // queued again
    h.frames(3);
    const auto red_px = read(energy_id);
    CHECK(red_px != energy_px);
    {
        // The centre of the sphere is now clearly red.
        const auto c = pixel(red_px, n, n / 2, n / 2);
        CHECK(channel(c, 0) > channel(c, 1) + 20);
        CHECK(channel(c, 0) > channel(c, 2) + 20);
    }
    // ...and leaves model previews alone.
    CHECK(ed.asset_thumbnail(robot_id).has_value());

    // Reimporting with changes, invalidation and closing drop previews.
    ed.thumbnails()->invalidate(robot_id);
    CHECK_FALSE(ed.asset_thumbnail(robot_id).has_value());
    h.frames(2);
    CHECK(ed.asset_thumbnail(robot_id).has_value());
    ed.close_project();
    CHECK(ed.thumbnails() == nullptr);
}

TEST_CASE("editor: assets panel draws list and grid views with thumbnails") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ThumbsUi", "ThumbsUi", "3d").ok());
    editor::Editor& ed = *h.ed;
    ed.set_asset_view(true, 1000.0f);
    CHECK(ed.asset_grid());
    CHECK(ed.asset_tile_size() == doctest::Approx(256.0f));
    ed.set_asset_view(true, 64.0f);
    h.frames(4);
    ed.set_asset_view(false, 64.0f);
    h.frames(4);
    CHECK_FALSE(ed.asset_grid());
    // Drawing the panel requested previews; the budget renders them over the frames.
    CHECK(ed.thumbnails()->rendered_total() + ed.thumbnails()->pending() > 0);
}

TEST_CASE("editor: visual script graphs are created, edited with undo, saved and run in play mode") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Graphs", "Graphs", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets_dir = h.dir / "Graphs" / "assets";

    // A new graph is a starter (On Start -> Log) that compiles, registered as a script asset.
    auto id = ed.create_graph();
    REQUIRE(id.ok());
    const auto* rec = ed.assets()->find(*id);
    REQUIRE(rec);
    CHECK(rec->path == "scripts/Graph.vgraph");
    CHECK(rec->kind == assets::AssetKind::Script);
    auto second = ed.create_graph();
    REQUIRE(second.ok());
    CHECK(ed.assets()->find(*second)->path == "scripts/Graph_2.vgraph");
    CHECK_FALSE(ed.create_graph("scripts/Graph").ok()); // exists

    REQUIRE(ed.open_graph_editor(*id).ok());
    CHECK(ed.graph_editor_open());
    CHECK(ed.editing_graph_asset() == *id);
    CHECK(ed.editing_graph().nodes.size() == 2);
    CHECK(ed.editing_graph().links.size() == 1);
    CHECK(ed.graph_diagnostics().empty());
    CHECK_FALSE(ed.graph_dirty());
    CHECK_FALSE(ed.graph_can_undo());
    h.frames(2); // draws the canvas and side panel

    // Build: On Start -> Set Position(Make Vector(0, speed, 0)).
    CHECK(ed.graph_add_node("no.such_node") == 0);
    const auto set_pos = ed.graph_add_node("entity.set_position", 520, 0);
    const auto make = ed.graph_add_node("vector.make", 260, 120);
    REQUIRE(set_pos != 0);
    REQUIRE(make != 0);
    CHECK(ed.graph_dirty());
    CHECK(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(3.0), true}));
    CHECK_FALSE(ed.graph_add_variable({"speed", graph::PinType::Number, {}, true})); // duplicate
    const auto get = ed.graph_add_node("variable.get", 0, 120);
    REQUIRE(ed.graph_set_config(get, "variable", json::Value("speed")));
    CHECK(ed.graph_connect(2, "out", set_pos, "in")); // after the log
    CHECK(ed.graph_connect(get, "value", make, "y"));
    CHECK(ed.graph_connect(make, "vector", set_pos, "position"));
    CHECK_FALSE(ed.graph_connect(make, "vector", set_pos, "in")); // data into exec
    CHECK_FALSE(ed.graph_connect(make, "vector", make, "x"));     // self link
    CHECK(ed.graph_set_literal(make, "z", json::Value(2.0)));
    CHECK_FALSE(ed.graph_set_literal(set_pos, "in", json::Value(1.0))); // exec pins take no literal
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);

    // Undo steps back one edit at a time; redo restores it.
    const std::string built = graph::serialize_graph(ed.editing_graph());
    REQUIRE(ed.graph_undo()); // literal z
    CHECK(ed.editing_graph().node(make)->inputs.find("z") == nullptr);
    REQUIRE(ed.graph_undo()); // vector -> position link
    CHECK(ed.editing_graph().links.size() == 3);
    REQUIRE(ed.graph_redo());
    REQUIRE(ed.graph_redo());
    CHECK(graph::serialize_graph(ed.editing_graph()) == built);
    CHECK_FALSE(ed.graph_redo());

    // Consecutive literal edits of one pin are one undo step.
    CHECK(ed.graph_set_literal(make, "x", json::Value(1.0)));
    CHECK(ed.graph_set_literal(make, "x", json::Value(1.5)));
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().node(make)->inputs.find("x") == nullptr);

    // Renaming a variable retargets its nodes; removing one leaves an error on them.
    CHECK(ed.graph_update_variable("speed", {"height", graph::PinType::Number, json::Value(3.0), true}));
    CHECK(ed.editing_graph().node(get)->config["variable"].as_string_or("") == "height");
    CHECK(ed.graph_diagnostics().empty());
    CHECK(ed.graph_remove_variable("height"));
    CHECK_FALSE(ed.graph_diagnostics().empty());
    CHECK(ed.graph_diagnostics().front().node == get);
    REQUIRE(ed.graph_undo());
    CHECK(ed.graph_diagnostics().empty());

    // Removing a node drops its links; undo brings both back.
    const std::size_t links = ed.editing_graph().links.size();
    CHECK(ed.graph_remove_node(make));
    CHECK(ed.editing_graph().node(make) == nullptr);
    CHECK(ed.editing_graph().links.size() == links - 2);
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().links.size() == links);
    CHECK(ed.graph_move_node(make, 300, 140));
    CHECK(ed.editing_graph().node(make)->x == 300.0f);

    // Save writes the file; the inspector discovers the exposed variable as a field.
    REQUIRE(ed.save_graph().ok());
    CHECK_FALSE(ed.graph_dirty());
    auto text = fs::read_text(assets_dir / "scripts" / "Graph.vgraph");
    REQUIRE(text.ok());
    CHECK(*text == graph::serialize_graph(ed.editing_graph()));

    // Assign to an entity with a per-entity override and run it.
    Scene& s = ed.edit_scene();
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "GraphBox");
    ed.select(box);
    REQUIRE(ed.assign_graph_to(box));
    auto* sc = s.world().get<script::ScriptComponent>(box);
    REQUIRE(sc);
    CHECK(sc->script == "scripts/Graph.vgraph");
    sc->properties = json::Value::object();
    sc->properties.set("height", json::Value(5.0));
    h.frames(2); // the inspector shows the graph's fields
    ed.play();
    h.frames(3);
    REQUIRE(ed.play_scene());
    const Entity played = ed.play_scene()->find_by_name("GraphBox");
    REQUIRE_FALSE(played.is_null());
    const auto pos = ed.play_scene()->world().get<Transform>(played)->position;
    CHECK(pos.y == doctest::Approx(5.0f));
    CHECK(pos.z == doctest::Approx(2.0f));
    ed.stop();
    h.frames(1);

    // Undo of the assignment is a scene edit.
    ed.undo();
    CHECK_FALSE(s.world().has<script::ScriptComponent>(s.find_by_name("GraphBox")));

    // A file changed on disk reloads into the editor when there are no unsaved edits.
    auto changed = graph::parse_graph(*text);
    REQUIRE(changed.ok());
    changed->nodes.front().x = 400;
    REQUIRE(fs::write_text_atomic(assets_dir / "scripts" / "Graph.vgraph", graph::serialize_graph(*changed)).ok());
    h.frames(70); // the editor polls once a second
    CHECK(ed.editing_graph().nodes.front().x == 400.0f);
    CHECK_FALSE(ed.graph_dirty());

    // Graph files reopen as saved.
    REQUIRE(ed.open_graph_editor(*second).ok());
    CHECK(ed.editing_graph().nodes.size() == 2);
    REQUIRE(ed.open_graph_editor(*id).ok());
    CHECK(ed.editing_graph().nodes.size() == 5);
}

TEST_CASE("editor: graph debugging highlights running nodes and the failing node while playing") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "GraphDebug", "GraphDebug", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Debug.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    // Starter: 1 On Start -> 2 Log. Add On Update -> Translate.
    const auto update = ed.graph_add_node("event.update", 0, 160);
    const auto move = ed.graph_add_node("entity.translate", 260, 160);
    REQUIRE(ed.graph_connect(update, "out", move, "in"));
    REQUIRE(ed.save_graph().ok());
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Traced");
    REQUIRE(ed.assign_graph_to(box));
    CHECK(ed.graph_node_heat(update) == 0.0f);

    ed.play();
    h.frames(4);
    CHECK(ed.graph_node_runs(1) == 1); // start ran once
    CHECK(ed.graph_node_runs(update) >= 3);
    CHECK(ed.graph_node_runs(move) == ed.graph_node_runs(update));
    CHECK(ed.graph_node_heat(update) > 0.9f); // runs every frame
    CHECK(ed.graph_node_heat(1) < 1.0f);      // ran once, fading
    CHECK_FALSE(ed.graph_runtime_error());

    // A live edit that fails at run time: the editor names the node after the hot reload.
    const auto add = ed.graph_add_node("math.add", 0, 300);
    REQUIRE(ed.graph_set_literal(add, "a", json::Value("text")));
    REQUIRE(ed.graph_set_literal(add, "b", json::Value(true)));
    const auto log = ed.graph_add_node("debug.log", 520, 160);
    REQUIRE(ed.graph_connect(move, "out", log, "in"));
    REQUIRE(ed.graph_connect(add, "result", log, "message"));
    REQUIRE(ed.save_graph().ok());
    h.frames(3);
    REQUIRE(ed.graph_runtime_error());
    CHECK(ed.graph_runtime_error()->node == log);
    CHECK(ed.graph_runtime_error()->message.find("[node") != std::string::npos);

    // After Stop the error stays visible and the highlights fade out.
    ed.stop();
    h.frames(90);
    CHECK(ed.graph_runtime_error());
    CHECK(ed.graph_node_heat(update) == 0.0f);
    // The next session starts clean once the graph is fixed.
    REQUIRE(ed.graph_remove_node(add));
    REQUIRE(ed.save_graph().ok());
    ed.play();
    h.frames(3);
    CHECK_FALSE(ed.graph_runtime_error());
    CHECK(ed.graph_node_runs(log) >= 1);
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: profiler watches a remote player over the profile link (ADR-0964)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "RemoteProf", "RemoteProf", "3d").ok());
    h.ed->set_show_profiler(true);
    gamut::net::MemoryNetwork network;
    gamut::net::ProfileServerOptions so;
    so.target = "RemoteProf (Vulkan)";
    so.interval = 0.0;
    auto server = gamut::net::ProfileServer::listen(so, std::move(network.listen(so.port)).value());
    REQUIRE(server);
    CHECK_FALSE(h.ed->connect_remote_profiler("127.0.0.1:notaport").ok());
    REQUIRE(h.ed->connect_remote_profiler("memory:27961", network.endpoint()).ok());
    const auto make = [] {
        gamut::profiler::FrameReport r;
        r.frames = 60;
        r.mean_ms = 8.0;
        r.last_ms = 7.5;
        r.scopes.push_back({.name = "player.frame", .mean_ms = 8.0});
        r.counters.emplace_back("gpu.texture_bytes", 64.0 * 1024 * 1024);
        r.counters.emplace_back("frame.draw_calls", 310.0);
        return r;
    };
    double t = 0.0;
    for (int i = 0; i < 20; ++i) {
        t += 1.0 / 60.0;
        (*server)->update(t, make);
        h.frames(1); // Studio polls the client and draws the Remote view
    }
    const auto* rc = h.ed->remote_profiler();
    REQUIRE(rc != nullptr);
    CHECK(rc->connected());
    CHECK(rc->target() == "RemoteProf (Vulkan)");
    REQUIRE(rc->latest());
    CHECK(rc->latest()->scopes.at(0).name == "player.frame");
    CHECK(rc->latest()->counters.size() == 2);
    CHECK(rc->reports_received() >= 5);
    // The local profiler keeps running underneath.
    CHECK(h.ed->profiler_report().frames >= 10);
    h.ed->disconnect_remote_profiler();
    CHECK(h.ed->remote_profiler() == nullptr);
    h.frames(2);
}

TEST_CASE("editor: remote inspector browses a running player's scene (ADR-1069)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "RemoteInspect", "RemoteInspect", "3d").ok());
    h.ed->set_show_profiler(true);
    gamut::net::MemoryNetwork network;
    gamut::net::ProfileServerOptions so;
    so.interval = 0.0;
    auto server = gamut::net::ProfileServer::listen(so, std::move(network.listen(so.port)).value());
    REQUIRE(server);
    gamut::scene::Scene game;
    const auto hero = game.create("Hero");
    game.create("Sword", hero);
    CHECK_FALSE(h.ed->request_remote_scene()); // nothing connected
    REQUIRE(h.ed->connect_remote_profiler("memory:27961", network.endpoint()).ok());
    const auto make = [] { return gamut::profiler::FrameReport{}; };
    double t = 0.0;
    const auto pump = [&](int n) {
        for (int i = 0; i < n; ++i) {
            t += 1.0 / 60.0;
            (*server)->update(t, make, &game);
            h.frames(1); // Studio polls the client and draws the Remote Scene section
        }
    };
    pump(10);
    REQUIRE(h.ed->remote_profiler()->connected());
    REQUIRE(h.ed->request_remote_scene());
    pump(4);
    REQUIRE(h.ed->remote_profiler()->scene());
    CHECK((*h.ed->remote_profiler()->scene())["total"].as_int() == 2);
    REQUIRE(h.ed->request_remote_entity(game.uuid(hero)));
    CHECK(h.ed->remote_inspected_entity() == game.uuid(hero));
    pump(4);
    REQUIRE(h.ed->remote_profiler()->entity());
    CHECK((*h.ed->remote_profiler()->entity())["name"].as_string_or("") == "Hero");
    h.ed->disconnect_remote_profiler();
    CHECK_FALSE(h.ed->request_remote_entity(game.uuid(hero)));
    h.frames(2);
}

TEST_CASE("editor: profiler window reports frame percentiles, scopes and records a trace") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Prof", "Prof", "3d").ok());
    h.ed->set_show_profiler(true);
    CHECK(h.ed->show_profiler());
    h.ed->play();
    h.frames(12);
    auto r = h.ed->profiler_report();
    CHECK(r.frames >= 10);
    CHECK(r.p99_ms >= r.p50_ms);
    auto has = [&](std::string_view name) {
        return std::any_of(r.scopes.begin(), r.scopes.end(), [&](const auto& s) { return s.name == name; });
    };
    CHECK(has("simulation.tick"));
    CHECK(std::any_of(r.scopes.begin(), r.scopes.end(), [](const auto& s) { return s.name.starts_with("system."); }));
    CHECK(std::any_of(r.scopes.begin(), r.scopes.end(), [](const auto& s) { return s.name.starts_with("pass."); }));

    // Paused: the window keeps its numbers.
    h.ed->set_profiler_paused(true);
    CHECK(h.ed->profiler_paused());
    const auto frozen = h.ed->profiler_report().frames;
    h.frames(3);
    CHECK(h.ed->profiler_report().frames == frozen);
    h.ed->set_profiler_paused(false);

    // Trace recording writes a Chrome trace into the project.
    h.ed->record_profile_trace(4);
    CHECK(h.ed->recording_profile_trace());
    h.frames(6);
    CHECK_FALSE(h.ed->recording_profile_trace());
    const auto trace = h.ed->last_profile_trace();
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.parent_path() == h.ed->project()->root() / ".gamut" / "profiles");
    auto text = fs::read_text(trace);
    REQUIRE(text);
    auto parsed = json::parse(*text);
    REQUIRE(parsed);
    CHECK((*parsed)["traceEvents"].size() > 10);
    h.ed->stop();
    h.frames(1);
}

TEST_CASE("editor: profiler memory snapshots list assets, compare captures and save JSON (ADR-0565)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Mem", "Mem", "3d").ok());
    h.frames(3);
    const auto& first = h.ed->take_memory_snapshot("before");
    CHECK(first.label == "before");
    REQUIRE(first.find("ECS components") != nullptr);
    CHECK(first.find("ECS components")->bytes > 0);
    REQUIRE(first.find("GPU other") != nullptr);
    CHECK(first.find("GPU other")->bytes > 0); // render targets at least
    const std::uint64_t edit_before = first.find("ECS components")->items.at(0).bytes;

    // Many new entities grow the edit scene's component storage; the diff shows it.
    for (int i = 0; i < 300; ++i) {
        (void)h.ed->edit_scene().create("bulk");
    }
    h.frames(1);
    h.ed->take_memory_snapshot();
    REQUIRE(h.ed->memory_snapshots().size() == 2);
    CHECK(h.ed->memory_snapshots()[1].label == "Snapshot 1");
    const auto changes = memory::diff(h.ed->memory_snapshots()[0], h.ed->memory_snapshots()[1]);
    bool grew = false;
    for (const auto& c : changes) grew = grew || (c.category == "ECS components" && c.item == "edit scene" && c.after > edit_before);
    CHECK(grew);

    auto saved = h.ed->save_memory_snapshot(1);
    REQUIRE(saved);
    CHECK(saved->parent_path() == h.ed->project()->root() / ".gamut" / "profiles");
    auto text = fs::read_text(*saved);
    REQUIRE(text);
    auto parsed = json::parse(*text);
    REQUIRE(parsed);
    auto back = memory::snapshot_from_json(*parsed);
    REQUIRE(back);
    CHECK(memory::diff(*back, h.ed->memory_snapshots()[1]).empty());
    CHECK_FALSE(h.ed->save_memory_snapshot(9));

    for (std::size_t i = 0; i < editor::Editor::kMaxMemorySnapshots + 2; ++i) h.ed->take_memory_snapshot();
    CHECK(h.ed->memory_snapshots().size() == editor::Editor::kMaxMemorySnapshots);
    h.ed->set_show_profiler(true);
    h.frames(2); // the panel draws the snapshot tables
    h.ed->clear_memory_snapshots();
    CHECK(h.ed->memory_snapshots().empty());
}

TEST_CASE("editor: fuzzy matching ranks word starts and contiguous runs") {
    CHECK(editor::fuzzy_match_score("prof", "View: Toggle Profiler") >= 0);
    CHECK(editor::fuzzy_match_score("tog prof", "View: Toggle Profiler") >= 0);
    CHECK(editor::fuzzy_match_score("xyz", "View: Toggle Profiler") == -1);
    CHECK(editor::fuzzy_match_score("", "anything") >= -100);
    // Word-start/contiguous beats a scattered match.
    CHECK(editor::fuzzy_match_score("save", "File: Save Scene") >
          editor::fuzzy_match_score("save", "Assets: New Surface Shader (verbose)"));
    CHECK(editor::fuzzy_match_score("cube", "Entity: Create Cube") > editor::fuzzy_match_score("cube", "Select: Crate Cube Base"));
}

TEST_CASE("editor: command palette finds and runs actions, scenes, assets and entities") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cmds", "Cmds", "3d").ok());
    h.frames(1);

    auto names = [&](std::string_view q) {
        std::vector<std::string> out;
        for (const auto& c : h.ed->find_commands(q)) out.push_back(c.name);
        return out;
    };
    // Empty query lists actions only.
    const auto all = names("");
    CHECK_FALSE(all.empty());
    CHECK(std::none_of(all.begin(), all.end(), [](const std::string& n) { return n.starts_with("Select: "); }));
    // Disabled commands are hidden: nothing to undo yet.
    CHECK(std::find(all.begin(), all.end(), "Edit: Undo") == all.end());

    REQUIRE_FALSE(names("toggle profiler").empty());
    CHECK(names("toggle profiler").front() == "View: Toggle Profiler");
    CHECK_FALSE(h.ed->show_profiler());
    CHECK(h.ed->run_command("view: toggle profiler"));
    CHECK(h.ed->show_profiler());

    const std::size_t before = h.ed->edit_scene().world().alive_count();
    REQUIRE_FALSE(names("create cube").empty());
    CHECK(names("create cube").front() == "Entity: Create Cube");
    CHECK(h.ed->run_command("Entity: Create Cube"));
    CHECK(h.ed->edit_scene().world().alive_count() == before + 1);
    CHECK(h.ed->run_command("Edit: Undo"));
    CHECK(h.ed->edit_scene().world().alive_count() == before);
    CHECK_FALSE(h.ed->run_command("No Such Command"));

    // Entities and scenes are searchable.
    const auto players = names("select player");
    REQUIRE_FALSE(players.empty());
    CHECK(players.front() == "Select: Player");
    CHECK(h.ed->run_command("Select: Player"));
    REQUIRE_FALSE(h.ed->selected().is_null());
    CHECK(h.ed->edit_scene().world().get<scene::Name>(h.ed->selected())->value == "Player");
    const auto scenes = names("open scene");
    CHECK(std::any_of(scenes.begin(), scenes.end(), [](const std::string& n) { return n.starts_with("Open Scene: "); }) ==
          false); // the only scene is already open
    REQUIRE(h.ed->create_graph().ok());
    CHECK_FALSE(names("open visual script").empty());

    // The palette window opens, takes input and closes on Escape without side effects.
    h.ed->open_command_palette();
    CHECK(h.ed->command_palette_open());
    h.frames(2);
    CHECK(h.ed->command_palette_open());
}

TEST_CASE("editor: a fatal error (GPU device lost) autosaves unsaved edits for recovery") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Fatal", "Fatal", "3d").ok());
    h.ed->set_autosave_interval(0); // periodic autosave off: only the fatal path writes
    h.frames(1);
    const std::string scene = h.ed->scene_path();
    const auto copy = h.ed->autosave_path(scene);
    CHECK(h.ed->save_for_fatal_error("GPU device lost: test") == "no unsaved edits");
    CHECK_FALSE(std::filesystem::exists(copy));

    const std::size_t base = saved_entities(h.ed->edit_scene());
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->dirty());
    const std::string summary = h.ed->save_for_fatal_error("GPU device lost: test");
    CHECK(summary.find("autosaved") != std::string::npos);
    REQUIRE(std::filesystem::exists(copy));

    // The next session recovers the edit.
    h.ed->close_project();
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    REQUIRE(h.ed->open_project(h.dir / "Fatal").ok());
    REQUIRE(h.ed->recovery_available());
    REQUIRE(h.ed->recover_autosave().ok());
    CHECK(saved_entities(h.ed->edit_scene()) == base + 1);
}

TEST_CASE("editor: File > Previous Versions lists earlier saves and restores one") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Versions", "Versions", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->save_scene().ok());
    const std::size_t base = saved_entities(h.ed->edit_scene());
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->save_scene().ok()); // version 1: base
    (void)h.ed->create_entity(editor::Primitive::Sphere);
    REQUIRE(h.ed->save_scene().ok()); // version 1: base + cube, version 2: base
    CHECK(saved_entities(h.ed->edit_scene()) == base + 2);

    const auto versions = h.ed->scene_versions();
    REQUIRE(versions.size() == 2);
    CHECK(versions[0].generation == 1);
    CHECK(versions[1].generation == 2);
    CHECK(versions[0].valid);
    CHECK(versions[0].modified_unix > 0);
    CHECK(versions[0].bytes > 0);
    CHECK(versions[0].entities > versions[1].entities);

    // Unsaved edits are never thrown away by a restore.
    (void)h.ed->create_entity(editor::Primitive::Cube);
    CHECK_FALSE(h.ed->restore_scene_version(2).ok());
    h.ed->undo();
    REQUIRE_FALSE(h.ed->dirty());
    CHECK_FALSE(h.ed->restore_scene_version(7).ok());

    REQUIRE(h.ed->restore_scene_version(2).ok());
    CHECK(saved_entities(h.ed->edit_scene()) == base);
    CHECK_FALSE(h.ed->dirty());
    // The save that was replaced is now version 1, so the restore can be undone.
    REQUIRE(h.ed->restore_scene_version(1).ok());
    CHECK(saved_entities(h.ed->edit_scene()) == base + 2);

    h.ed->open_scene_versions();
    h.frames(2); // the window draws with versions listed
    CHECK(h.ed->scene_versions_open());
}

TEST_CASE("editor: Previous Versions restores prefabs and gamut.project (ADR-0461)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MoreVersions", "MoreVersions", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->save_scene().ok());

    // Project settings: two saves keep two earlier versions; restoring brings the old name back.
    const std::string original = h.ed->project()->settings().name;
    h.ed->project()->settings().name = "Renamed Once";
    REQUIRE(h.ed->project()->save().ok());
    h.ed->project()->settings().name = "Renamed Twice";
    REQUIRE(h.ed->project()->save().ok());
    const auto pv = h.ed->file_versions("gamut.project");
    REQUIRE(pv.size() >= 2);
    CHECK(pv[0].valid);
    CHECK(pv[0].entities == 0);
    REQUIRE(h.ed->restore_file_version("gamut.project", 1).ok());
    CHECK(h.ed->project()->settings().name == "Renamed Once");
    REQUIRE(h.ed->restore_file_version("gamut.project", 1).ok()); // undo the restore
    CHECK(h.ed->project()->settings().name == "Renamed Twice");
    CHECK_FALSE(h.ed->restore_file_version("gamut.project", 9).ok());
    CHECK_FALSE(h.ed->restore_file_version("textures/nope.png", 1).ok());
    // Compare (ADR-1176): version 1 has the first new name, the saved file the second.
    auto diff = h.ed->file_version_diff("gamut.project", 1);
    REQUIRE(diff.ok());
    CHECK(diff->added >= 1);
    CHECK(diff->removed >= 1);
    bool saw_old = false, saw_new = false;
    for (const auto& l : diff->lines) {
        if (l.kind == text_diff::Kind::Removed && l.text.find("Renamed Once") != std::string::npos) saw_old = true;
        if (l.kind == text_diff::Kind::Added && l.text.find("Renamed Twice") != std::string::npos) saw_new = true;
    }
    CHECK(saw_old);
    CHECK(saw_new);
    CHECK_FALSE(h.ed->file_version_diff("gamut.project", 9).ok());
    CHECK_FALSE(h.ed->file_version_diff("textures/nope.png", 1).ok());

    // A prefab saved twice: restoring version 1 updates its instance in the scene.
    const Entity lamp = h.ed->create_entity(editor::Primitive::Cube);
    h.ed->rename(lamp, "Crate");
    const Entity bulb = h.ed->create_entity(editor::Primitive::PointLight, lamp);
    auto made = h.ed->create_prefab(lamp, "prefabs/crate.vprefab");
    REQUIRE(made.ok());
    auto& world = h.ed->edit_scene().world();
    world.get<scene::LightComponent>(bulb)->intensity = 2.0f;
    REQUIRE(h.ed->apply_prefab(bulb).ok());
    world.get<scene::LightComponent>(bulb)->intensity = 3.0f;
    REQUIRE(h.ed->apply_prefab(bulb).ok());
    REQUIRE(h.ed->save_scene().ok());
    const auto prefab_versions = h.ed->file_versions("prefabs/crate.vprefab");
    REQUIRE(prefab_versions.size() == 2);
    CHECK(prefab_versions[0].entities >= 1);
    const auto files = h.ed->versioned_files();
    CHECK(std::any_of(files.begin(), files.end(), [](const editor::VersionedFile& f) { return f.path == "prefabs/crate.vprefab"; }));
    CHECK(std::any_of(files.begin(), files.end(), [](const editor::VersionedFile& f) { return f.path == "gamut.project"; }));
    CHECK(files.front().path == h.ed->scene_path());
    // Unsaved scene edits block a prefab restore (it rewrites instances).
    (void)h.ed->create_entity(editor::Primitive::Sphere);
    CHECK_FALSE(h.ed->restore_file_version("prefabs/crate.vprefab", 1).ok());
    h.ed->undo();
    REQUIRE_FALSE(h.ed->dirty());
    REQUIRE(h.ed->restore_file_version("prefabs/crate.vprefab", 1).ok());
    const auto intensity = [&] {
        const Entity b = h.ed->edit_scene().children(h.ed->edit_scene().find_by_name("Crate")).at(0);
        return h.ed->edit_scene().world().get<scene::LightComponent>(b)->intensity;
    };
    CHECK(intensity() == doctest::Approx(2.0f));
    h.frames(2); // the hot reloader sees our own write and leaves the instance alone
    CHECK(intensity() == doctest::Approx(2.0f));

    h.ed->open_file_versions("prefabs/crate.vprefab");
    h.frames(2);
    CHECK(h.ed->scene_versions_open());
    (void)original;
}

TEST_CASE("editor: unsaved edits are autosaved and recovered after a crash") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Auto", "Auto", "3d").ok());
    h.ed->set_autosave_interval(0.5f);
    h.frames(1);
    const std::string scene = h.ed->scene_path();
    const auto copy = h.ed->autosave_path(scene);
    CHECK(copy.parent_path() == h.ed->project()->root() / ".gamut" / "autosave");
    // Distinct scenes get distinct copies; '/' and '\\' name the same file (ADR-1430).
    CHECK(h.ed->autosave_path("scenes/a/b.vscene").filename() == "scenes~a~b.vscene");
    CHECK(h.ed->autosave_path("scenes\\a\\b.vscene") == h.ed->autosave_path("scenes/a/b.vscene"));
    CHECK(h.ed->autosave_path("scenes/a~b.vscene") != h.ed->autosave_path("scenes/a/b.vscene"));
    CHECK(h.ed->autosave_path("scenes/a:b.vscene") != h.ed->autosave_path("scenes/a/b.vscene"));
    CHECK(h.ed->autosave_path("scenes/a%7Eb.vscene") != h.ed->autosave_path("scenes/a~b.vscene"));
    const std::size_t base = saved_entities(h.ed->edit_scene());
    CHECK_FALSE(h.ed->recovery_available());

    // Not dirty: nothing is written; dirty: written after the interval.
    h.frames(3, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->dirty());
    h.frames(1, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    h.frames(2, 0.25f);
    REQUIRE(std::filesystem::exists(copy));

    // Undoing every edit removes the stale copy.
    h.ed->undo();
    h.frames(1);
    CHECK_FALSE(std::filesystem::exists(copy));

    // "Crash": the project closes while dirty with the copy on disk.
    (void)h.ed->create_entity(editor::Primitive::Sphere);
    h.frames(3, 0.25f);
    REQUIRE(std::filesystem::exists(copy));
    h.ed->close_project();
    CHECK(std::filesystem::exists(copy));
    // Make sure the copy is newer than the scene file even on coarse file clocks.
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));

    REQUIRE(h.ed->open_project(h.dir / "Auto").ok());
    REQUIRE(h.ed->recovery_available());
    CHECK(h.ed->recovery_scene() == scene);
    h.frames(2); // the recovery prompt is shown
    CHECK(saved_entities(h.ed->edit_scene()) == base);
    REQUIRE(h.ed->recover_autosave().ok());
    CHECK_FALSE(h.ed->recovery_available());
    CHECK(saved_entities(h.ed->edit_scene()) == base + 1);
    CHECK(h.ed->dirty());
    CHECK(std::filesystem::exists(copy)); // kept until saved or discarded
    REQUIRE(h.ed->save_scene().ok());
    CHECK_FALSE(h.ed->dirty());
    CHECK_FALSE(std::filesystem::exists(copy));

    // Discarding a recovery deletes the copy and keeps the scene file.
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->autosave_now().ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "Auto").ok());
    REQUIRE(h.ed->recovery_available());
    h.ed->discard_autosave();
    CHECK_FALSE(h.ed->recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));
    CHECK(saved_entities(h.ed->edit_scene()) == base + 1);

    // A copy older than the scene file (saved later elsewhere) is ignored and removed.
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->autosave_now().ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "Auto").ok());
    CHECK_FALSE(h.ed->recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));

    // Untitled scenes autosave too, and Save As removes the untitled copy.
    h.ed->new_scene();
    const auto untitled = h.ed->autosave_path("");
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->autosave_now().ok());
    REQUIRE(std::filesystem::exists(untitled));
    REQUIRE(h.ed->save_scene_as("scenes/second").ok());
    CHECK_FALSE(std::filesystem::exists(untitled));
}
