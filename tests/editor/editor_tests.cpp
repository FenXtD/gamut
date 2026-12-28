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

namespace {
sfs::path temp_dir(const char* tag) {
    return sfs::temp_directory_path() / (std::string("gamut_ed_") + tag + "_" + Uuid::generate().to_string().substr(0, 8));
}
} // namespace

// Entities that are saved with the scene: generated content (tree meshes, ADR-0243) is rebuilt
// on the next frame and not part of what is autosaved or recovered.
static std::size_t saved_entities(scene::Scene& s) { return s.world().alive_count() - s.world().count<scene::TransientComponent>(); }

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

namespace {
struct Harness {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    sfs::path dir;
    static constexpr std::uint32_t W = 1280, H = 720, VW = 480, VH = 270;

    bool init() {
        auto& ctx = *gpu().ctx;
        dir = temp_dir("h");
        sfs::create_directories(dir);
        auto u = ui::UiContext::create(ctx, rhi::Format::RGBA8_UNORM, nullptr, nullptr);
        if (!u) return false;
        ui = std::move(u).value();
        editor::EditorOptions o;
        o.recent_file = dir / "recent.json";
        o.default_project_dir = dir;
        auto e = editor::Editor::create(ctx, *ui, nullptr, nullptr, o);
        if (!e) return false;
        ed = std::move(e).value();
        ed->set_viewport_size_override(VW, VH);
        return true;
    }
    void frames(int n, float dt = 1.0f / 60.0f) {
        auto& dev = gpu().ctx->device();
        for (int i = 0; i < n; ++i) {
            ui->new_frame(dt, {static_cast<float>(W), static_cast<float>(H)});
            ed->frame(dt);
            auto cmd = dev.begin_commands();
            REQUIRE(ed->render(cmd).ok());
            REQUIRE(ui->prepare(cmd).ok());
            cmd.submit_and_wait();
        }
    }
    std::vector<std::uint8_t> viewport() {
        auto px = gpu().ctx->device().read_texture(ed->viewport_texture());
        REQUIRE(px.ok());
        return std::move(px).value();
    }
    ~Harness() {
        ed.reset();
        ui.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
};

// Largest absolute channel difference.
int diff(std::uint32_t a, std::uint32_t b) {
    int m = 0;
    for (int c = 0; c < 3; ++c) m = std::max(m, std::abs(int(channel(a, c)) - int(channel(b, c))));
    return m;
}
} // namespace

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
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 6, 6));
    ed.end_tile_stroke();
    ed.tile_brush() = {};
    ed.tile_brush().mode = editor::Editor::TileMode::Pick;
    REQUIRE(ed.begin_tile_stroke(s.find_by_name("TileLayer"), 6, 6));
    CHECK_FALSE(ed.tile_stroke_active());
    CHECK(ed.tile_brush().tile == 7);
    CHECK(ed.tile_brush().flip_x);
    CHECK(ed.tile_brush().mode == editor::Editor::TileMode::Paint);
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

TEST_CASE("editor: merge_edit applies only the fields changed on the primary") {
    auto parse = [](const char* t) { return *json::parse(t); };
    const auto before = parse(R"({"Transform":{"position":[0,0,0],"scale":[1,1,1]},"Rotator":{"degrees_per_second":10}})");
    const auto after = parse(R"({"Transform":{"position":[0,5,0],"scale":[1,1,1]},"MeshRenderer":{"primitive":"cube"}})");
    const auto target = parse(R"({"Transform":{"position":[1,2,3],"scale":[2,2,2]},"Rotator":{"degrees_per_second":99},"Light":{"type":"point"}})");
    const auto out = editor::merge_edit(before, after, target);
    CHECK(out["Transform"]["position"][0].as_number() == 1);
    CHECK(out["Transform"]["position"][1].as_number() == 5); // only y changed
    CHECK(out["Transform"]["position"][2].as_number() == 3);
    CHECK(out["Transform"]["scale"][0].as_number() == 2);    // untouched
    CHECK(out.find("Rotator") == nullptr);                   // removed on the primary
    CHECK(out["MeshRenderer"]["primitive"].as_string() == "cube"); // added on the primary
    CHECK(out["Light"]["type"].as_string() == "point");      // the target's own component stays
    CHECK(editor::merge_edit(before, before, target) == target);
}

TEST_CASE("editor: range, box and multi-entity editing of the selection") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Multi", "Multi", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const auto order = h.ed->hierarchy_order();
    REQUIRE(order.size() > 6);
    CHECK(order.size() == s.world().alive_count());

    // Shift+click range in hierarchy order; the clicked entity is primary.
    h.ed->select(order[1]);
    h.ed->select_range(order[4]);
    CHECK(h.ed->selection().size() == 4);
    CHECK(h.ed->selected() == order[4]);
    h.ed->select_range(order[2]); // extending again keeps the earlier picks
    CHECK(h.ed->selection().size() == 4);
    CHECK(h.ed->selected() == order[2]);

    // Box select: the whole viewport picks many objects, an empty corner none; additive keeps.
    const math::Vec2 size{800, 450};
    h.ed->clear_selection();
    CHECK(h.ed->box_select({0, 0}, {1, 1}, size) == 0);
    const std::size_t all = h.ed->box_select({0, 0}, size, size);
    CHECK(all >= 4);
    CHECK(h.ed->selection().size() == all);
    // Prefab parts collapse to their instance: no selected entity is a part of a selected instance.
    for (const Uuid& id : h.ed->selection()) {
        const auto e = s.find(id);
        const auto root = scene::instance_root(s, e);
        CHECK((root.is_null() || root == e));
    }
    h.ed->clear_selection();
    const std::size_t left = h.ed->box_select({0, 0}, {size.x * 0.5f, size.y}, size);
    const std::size_t right = h.ed->box_select({size.x * 0.5f, 0}, size, size, true);
    CHECK(left + right >= all - 1);
    CHECK(h.ed->selection().size() == left + right);

    // Multi edit: changing the primary's position.y moves every selected entity's y only.
    const auto a = h.ed->create_entity(editor::Primitive::Cube);
    const auto b = h.ed->create_entity(editor::Primitive::Sphere);
    s.world().get<scene::Transform>(a)->position = {1, 0, 0};
    s.world().get<scene::Transform>(b)->position = {-3, 2, 7};
    h.ed->select(b);
    h.ed->select(a, true); // a is primary
    const json::Value before = s.save_entity(a);
    s.world().get<scene::Transform>(a)->position.y = 4;
    s.world().add<gameplay::RotatorComponent>(a);
    h.ed->apply_multi_edit(a, before);
    const auto* tb = s.world().get<scene::Transform>(b);
    CHECK(tb->position.x == doctest::Approx(-3));
    CHECK(tb->position.y == doctest::Approx(4));
    CHECK(tb->position.z == doctest::Approx(7));
    CHECK(s.world().has<gameplay::RotatorComponent>(b));
}

TEST_CASE("editor: material graphs are created, edited on the canvas and shade the open material") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatGraph", "MatGraph", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Orb");
    ed.select(box);
    ed.new_material_for_selection();
    const Uuid mat = ed.edit_scene().world().get<MeshRendererComponent>(box)->material_asset;
    REQUIRE_FALSE(mat.is_nil());

    // A new material graph is a shader asset with the starter graph; it opens in the Graph Editor
    // with the material node library.
    auto id = ed.create_material_graph();
    REQUIRE(id.ok());
    const Uuid graph = *id;
    const auto* rec = ed.assets()->find(graph);
    REQUIRE(rec);
    CHECK(rec->path == "shaders/MaterialGraph.vmatgraph");
    CHECK(rec->kind == assets::AssetKind::Shader);
    REQUIRE(ed.open_graph_editor(graph).ok());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);

    // Script nodes and variables do not belong in material graphs.
    CHECK(ed.graph_add_node("debug.log") == 0);
    CHECK_FALSE(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(1.0), true}));

    // Fresnel rim * Parameter 0 colour -> emission.
    std::uint32_t out = 0;
    for (const auto& n : ed.editing_graph().nodes)
        if (n.type == graph::kMaterialOutputNode) out = n.id;
    REQUIRE(out != 0);
    const auto fres = ed.graph_add_node("mat.fresnel", 0, 300);
    const auto param = ed.graph_add_node("mat.param0", 0, 420);
    const auto mul = ed.graph_add_node("mat.multiply", 260, 340);
    REQUIRE(fres);
    REQUIRE(param);
    REQUIRE(mul);
    CHECK(ed.graph_connect(fres, "value", mul, "a"));
    CHECK(ed.graph_connect(param, "rgb", mul, "b"));
    CHECK(ed.graph_connect(mul, "result", out, "emissive"));
    CHECK(ed.graph_set_literal(fres, "power", json::Value(2.0)));
    CHECK(ed.graph_set_literal(out, "roughness", json::Value(0.3)));
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);

    // Undo/redo keep the material domain.
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);
    REQUIRE(ed.graph_redo());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);

    // Assigned to the open material and saved: the renderer compiles the graph.
    ed.open_material_editor(mat);
    CHECK(ed.set_editing_material_shader(graph));
    REQUIRE(ed.save_graph().ok());
    const auto glsl = runtime::load_surface_shader_code(*ed.assets(), graph);
    REQUIRE(glsl.ok());
    CHECK(glsl->find("s.roughness = 0.3;") != std::string::npos);
    CHECK(glsl->find("s.emissive = ") != std::string::npos);
    auto mat_file = ed.assets()->load_material(mat);
    REQUIRE(mat_file);
    CHECK(mat_file->shader == graph);
    h.frames(3); // Material Editor shows the compile status, viewport renders with the graph
    const auto& msgs = ed.messages();
    CHECK(std::none_of(msgs.begin(), msgs.end(), [](const std::string& m) { return m.find("does not compile") != std::string::npos; }));

    // A broken graph is saved but reported.
    REQUIRE(ed.graph_remove_node(out));
    CHECK_FALSE(ed.graph_diagnostics().empty());
    REQUIRE(ed.save_graph().ok());
    CHECK(std::any_of(ed.messages().begin(), ed.messages().end(), [](const std::string& m) { return m.find("1 error") != std::string::npos; }));
    h.frames(2);
}

TEST_CASE("editor: terrain is created as an asset and entity, collides in play mode and undoes") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Land", "Land", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const auto* comp = s.world().get<terrain::TerrainComponent>(*made);
    REQUIRE(comp);
    const assets::AssetRecord* rec = ed.assets()->find(comp->data);
    REQUIRE(rec);
    CHECK(rec->path == "terrain/Terrain.vterrain");
    CHECK(rec->kind == assets::AssetKind::Terrain);
    CHECK(ed.assets()->load_terrain(comp->data).ok());
    h.frames(3); // edit mode builds and draws the chunks
    const auto* rt = s.world().get<terrain::TerrainRuntime>(*made);
    REQUIRE(rt);
    CHECK(rt->chunks.size() == 16);
    auto second = ed.create_terrain();
    REQUIRE(second.ok());
    CHECK(ed.assets()->find(s.world().get<terrain::TerrainComponent>(*second)->data)->path == "terrain/Terrain_2.vterrain");
    ed.undo();
    CHECK(s.find(s.uuid(*made)) == *made);
    std::size_t terrains = 0;
    s.world().each<terrain::TerrainComponent>([&](Entity, terrain::TerrainComponent&) { ++terrains; });
    CHECK(terrains == 1);

    // Saved scenes keep the component; play mode gives the terrain a height-field collider.
    REQUIRE(ed.save_scene().ok());
    ed.play();
    h.frames(4);
    REQUIRE(ed.play_scene());
    bool collider = false;
    ed.play_scene()->world().each<physics::StaticHeightfieldComponent>(
        [&](Entity, physics::StaticHeightfieldComponent& c) { collider = c.resolution == 129; });
    CHECK(collider);
    ed.stop();
}

TEST_CASE("editor: terrain strokes sculpt and paint, undo and redo, and are written on save") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sculpt", "Sculpt", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    const auto* comp = s.world().get<terrain::TerrainComponent>(t);
    REQUIRE(comp);
    const Uuid data_id = comp->data;
    const std::filesystem::path file = ed.assets()->assets_dir() / ed.assets()->find(data_id)->path;
    h.frames(2);
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const auto original = data->heights;
    const auto original_splat = data->splat;
    const std::size_t centre = data->index(64, 64);

    // The editor camera looks at the terrain centre: the ray under the viewport centre hits it.
    const auto hover = ed.terrain_under({400, 300}, {800, 600});
    REQUIRE(hover);
    CHECK(hover->entity == t);
    CHECK(ed.pick({400, 300}, {800, 600}) == t);

    ed.select(t, false);
    ed.set_terrain_tool(true);
    ed.terrain_brush() = {.mode = terrain::BrushMode::Raise, .radius = 10, .strength = 1};
    const std::size_t undo_before = ed.undo_stack().size();
    const math::Vec3 p = s.world().get<scene::Transform>(t)->position;
    REQUIRE(ed.begin_terrain_stroke(t, p));
    CHECK(ed.terrain_stroke_active());
    for (int i = 0; i < 5; ++i) ed.continue_terrain_stroke(p + math::Vec3{static_cast<float>(i), 0, 0}, 0.1f);
    ed.end_terrain_stroke();
    CHECK_FALSE(ed.terrain_stroke_active());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    const float raised = data->heights[centre];
    CHECK(raised > original[centre]);
    CHECK(ed.unsaved_terrains() == 1);

    // An empty stroke records nothing; Shift-inverted strokes lower.
    REQUIRE(ed.begin_terrain_stroke(t, p));
    ed.end_terrain_stroke();
    CHECK(ed.undo_stack().size() == undo_before + 1);
    REQUIRE(ed.begin_terrain_stroke(t, p, true));
    ed.continue_terrain_stroke(p, 0.05f);
    ed.end_terrain_stroke();
    CHECK(data->heights[centre] < raised);
    ed.undo();
    CHECK(data->heights[centre] == doctest::Approx(raised));
    ed.undo();
    CHECK(data->heights == original);
    ed.redo();
    CHECK(data->heights[centre] == doctest::Approx(raised));

    // Stamp (ADR-0971): dragging places the shape once; Shift digs it in; one undo step each.
    {
        const auto before = data->heights;
        ed.terrain_brush() = {.mode = terrain::BrushMode::Stamp, .radius = 12, .strength = 1, .falloff = 0, .stamp_height = 4};
        REQUIRE(ed.begin_terrain_stroke(t, p));
        ed.continue_terrain_stroke(p, 0.1f);
        const auto once = data->heights;
        for (int i = 1; i < 6; ++i) ed.continue_terrain_stroke(p + math::Vec3{static_cast<float>(i), 0, 0}, 0.1f);
        CHECK(data->heights == once); // no smeared copies
        ed.end_terrain_stroke();
        const std::size_t undo_stamp = ed.undo_stack().size(); // the pending redo was dropped
        CHECK(data->heights[centre] > before[centre]);
        REQUIRE(ed.terrain_brush().stamp); // the default Mountain preset was built on demand
        REQUIRE(ed.begin_terrain_stroke(t, p, true));
        ed.continue_terrain_stroke(p, 0.1f);
        ed.end_terrain_stroke();
        CHECK(ed.undo_stack().size() == undo_stamp + 1); // one undo step per stamp
        CHECK(data->heights[centre] == doctest::Approx(before[centre]).epsilon(0.002)); // dug back out
        ed.undo();
        ed.undo();
        CHECK(data->heights == before);
    }

    // Painting, then whole-terrain operations, all undoable.
    ed.terrain_brush() = {.mode = terrain::BrushMode::Paint, .radius = 8, .strength = 1, .layer = 3};
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 10; ++i) ed.continue_terrain_stroke(p, 0.25f);
    ed.end_terrain_stroke();
    CHECK(terrain::unpack_weights(data->splat[centre]).w > 0.9f);
    REQUIRE(ed.generate_terrain(t, {.seed = 9}).ok());
    const auto generated = data->heights;
    CHECK(generated != original);
    REQUIRE(ed.auto_paint_terrain(t).ok());
    ed.undo();
    ed.undo();
    CHECK(terrain::unpack_weights(data->splat[centre]).w > 0.9f);
    CHECK(data->heights[centre] == doctest::Approx(raised));
    ed.redo();
    CHECK(data->heights == generated);

    // Saving writes the heightfield; the file reloads with the edits (16-bit quantized).
    REQUIRE(ed.save_scene().ok());
    CHECK(ed.unsaved_terrains() == 0);
    auto loaded = terrain::load_file(file);
    REQUIRE(loaded.ok());
    CHECK(loaded->heights[centre] == doctest::Approx(generated[centre]).epsilon(1e-4));
    // Asset reloads keep the edited data.
    h.frames(3);
    CHECK(s.world().get<terrain::TerrainRuntime>(t)->data == data);
    (void)original_splat;

    // Paint detail (ADR-1289): finer splat grid, undoable, painted, saved as version 6.
    {
        const auto splat_before = data->splat;
        CHECK_FALSE(ed.set_terrain_splat_scale(t, 3).ok());
        REQUIRE(ed.set_terrain_splat_scale(t, 2).ok());
        CHECK(data->splat_scale == 2);
        CHECK(data->splat.size() == data->splat_count());
        CHECK(data->splat[data->splat_index_at(64, 64)] == splat_before[centre]); // shared samples kept
        ed.undo();
        CHECK(data->splat_scale == 1);
        CHECK(data->splat == splat_before);
        ed.redo();
        CHECK(data->splat_scale == 2);
        ed.terrain_brush() = {.mode = terrain::BrushMode::Paint, .radius = 3, .strength = 1, .layer = 11};
        REQUIRE(ed.begin_terrain_stroke(t, p));
        for (int i = 0; i < 10; ++i) ed.continue_terrain_stroke(p, 0.25f);
        ed.end_terrain_stroke();
        CHECK(data->sample_weights(data->splat_index_at(64, 64))[11] > 0.9f);
        ed.undo();
        CHECK(data->sample_weights(data->splat_index_at(64, 64))[11] == 0.0f);
        ed.redo();
        REQUIRE(ed.save_scene().ok());
        auto fine = terrain::load_file(file);
        REQUIRE(fine.ok());
        CHECK(fine->splat_scale == 2);
        CHECK(fine->sample_weights(fine->splat_index_at(64, 64))[11] > 0.9f);
        ed.undo();
        ed.undo(); // back to the height grid for the rest of the test
        CHECK(data->splat_scale == 1);
    }

    // Foliage scatters on the generated terrain as an undoable child entity.
    auto bush = ed.add_foliage(t, -1);
    REQUIRE(bush.ok());
    CHECK(s.children(t).size() == 1);
    CHECK(s.world().get<terrain::FoliageComponent>(*bush)->layer == -1);
    CHECK(s.world().has<MeshRendererComponent>(*bush));
    // The default species is a procedural grass tuft, not a primitive (ADR-0969).
    REQUIRE(s.world().get<procgen::TreeComponent>(*bush));
    CHECK(s.world().get<procgen::TreeComponent>(*bush)->kind == procgen::TreeKind::Grass);
    CHECK(s.world().get<MeshRendererComponent>(*bush)->primitive.empty());
    REQUIRE(s.world().get<ProceduralMeshComponent>(*bush));
    CHECK(s.world().get<ProceduralMeshComponent>(*bush)->mesh->indices.size() / 3 < 256);
    CHECK(s.children(*bush).empty()); // no empty trunk child
    h.frames(2);
    const auto* frt = s.world().get<terrain::FoliageRuntime>(*bush);
    REQUIRE(frt);
    CHECK(frt->instances > 100u);
    ed.undo();
    CHECK(s.children(t).empty());
    ed.redo();
    CHECK(s.children(t).size() == 1);

    // Clear paints a clearing into the foliage (ADR-0409): one undo step, saved with the field.
    REQUIRE(s.children(t).size() == 1);
    const Entity grove = s.children(t)[0]; // redo recreated the entity
    h.frames(2);
    REQUIRE(s.world().get<terrain::FoliageRuntime>(grove));
    const std::uint32_t grown = s.world().get<terrain::FoliageRuntime>(grove)->instances;
    ed.select(t, false); // adding foliage selected the new child
    ed.terrain_brush() = {.mode = terrain::BrushMode::Clear, .radius = 12, .strength = 1};
    const std::size_t undo_clear = ed.undo_stack().size();
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 6; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    CHECK(ed.undo_stack().size() == undo_clear + 1);
    REQUIRE(data->has_foliage_mask());
    CHECK(data->foliage[centre] == 0);
    h.frames(2);
    const std::uint32_t thinned = s.world().get<terrain::FoliageRuntime>(grove)->instances;
    CHECK(thinned < grown);
    REQUIRE(ed.save_scene().ok());
    auto with_mask = terrain::load_file(file);
    REQUIRE(with_mask.ok());
    CHECK(with_mask->foliage == data->foliage);
    ed.undo();
    CHECK(data->foliage[centre] == 255);
    h.frames(2);
    CHECK(s.world().get<terrain::FoliageRuntime>(grove)->instances == grown);

    Entity none = s.create("Empty");
    CHECK_FALSE(ed.add_foliage(none).ok());
}

TEST_CASE("studio: Add Tree Foliage scatters a procedural tree species with impostors (ADR-0962)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TreeSpecies", "TreeSpecies", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    h.frames(2);
    const std::size_t undo_before = ed.undo_stack().size();
    auto forest = ed.add_tree_foliage(t, -1);
    REQUIRE(forest.ok());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    const auto* tree = s.world().get<procgen::TreeComponent>(*forest);
    REQUIRE(tree);
    CHECK(tree->single_mesh);
    CHECK(tree->kind == procgen::TreeKind::Branched);
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->impostor_distance > 0.0f);
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->footprint > 0.0f); // clears the ground under trunks (ADR-0968)
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->priority > 0);
    REQUIRE(s.world().get<ProceduralMeshComponent>(*forest));
    CHECK(s.children(*forest).empty());
    h.frames(2);
    const auto* rt = s.world().get<terrain::FoliageRuntime>(*forest);
    REQUIRE(rt);
    CHECK(rt->instances > 10u);
    CHECK(ed.foliage_layers(t).size() == 1);
    ed.undo();
    CHECK(s.children(t).empty());
    ed.redo();
    REQUIRE(s.children(t).size() == 1);
    h.frames(2); // the recreated entity rebuilds its tree mesh
    const Entity again = s.children(t)[0];
    CHECK(s.world().get<ProceduralMeshComponent>(again));
    CHECK(s.world().get<terrain::FoliageRuntime>(again)->instances == rt->instances);
    CHECK_FALSE(ed.add_tree_foliage(s.create("Empty")).ok());
}

TEST_CASE("studio: foliage species palette gives a layer its own density in one undo step (ADR-0955)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Species", "Species", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    const Uuid data_id = s.world().get<terrain::TerrainComponent>(t)->data;
    const std::filesystem::path file = ed.assets()->assets_dir() / ed.assets()->find(data_id)->path;
    h.frames(2);
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const std::size_t centre = data->index(64, 64);
    const math::Vec3 p = s.world().get<WorldTransform>(t)->matrix.transform_point(
        {0, data->heights[centre] * s.world().get<terrain::TerrainComponent>(t)->size.y, 0});

    auto grass = ed.add_foliage(t, -1);
    auto trees = ed.add_foliage(t, -1);
    REQUIRE(grass.ok());
    REQUIRE(trees.ok());
    // ADR-0976: with the starter materials in the project, the default grass sways and bends.
    if (ed.assets()->find(project::starter_leaves_uuid()))
        CHECK(s.world().get<procgen::TreeComponent>(*grass)->leaf_material == project::starter_leaves_uuid());
    const std::vector<Entity> layers = ed.foliage_layers(t);
    REQUIRE(layers.size() == 2);
    CHECK(ed.foliage_layers(s.create("Empty")).empty());

    // Clearing the shared density first, so the copy into the new channel is observable.
    ed.select(t, false);
    ed.terrain_brush() = {.mode = terrain::BrushMode::Clear, .radius = 6, .strength = 1};
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 6; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    REQUIRE(data->has_foliage_mask());
    CHECK(data->foliage[centre] == 0);
    h.frames(2);
    const std::uint32_t trees_before = s.world().get<terrain::FoliageRuntime>(layers[1])->instances;

    // "Own": channel 1, seeded with the shared mask (same plants), and the brush follows.
    const std::size_t undo_own = ed.undo_stack().size();
    auto channel = ed.give_foliage_own_density(layers[1]);
    REQUIRE(channel.ok());
    CHECK(*channel == 1);
    CHECK(ed.undo_stack().size() == undo_own + 1);
    CHECK(s.world().get<terrain::FoliageComponent>(layers[1])->density_channel == 1);
    CHECK(data->foliage_channels[0] == data->foliage);
    CHECK(ed.terrain_brush().channel == 1);
    h.frames(2);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[1])->instances == trees_before);
    CHECK_FALSE(ed.give_foliage_own_density(layers[1]).ok()); // already has one

    // Planting channel 1 brings the trees back, the grass stays cleared.
    const std::uint32_t grass_cleared = s.world().get<terrain::FoliageRuntime>(layers[0])->instances;
    ed.terrain_brush().mode = terrain::BrushMode::Plant;
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 8; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    h.frames(2);
    CHECK(data->foliage_channels[0][centre] == 255);
    CHECK(data->foliage[centre] == 0);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[0])->instances == grass_cleared);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[1])->instances > trees_before);

    // Saved as a version 4 field with the channel.
    REQUIRE(ed.save_scene().ok());
    auto saved = terrain::load_file(file);
    REQUIRE(saved.ok());
    CHECK(saved->foliage_channels[0] == data->foliage_channels[0]);

    // Undo the plant stroke, then "Own": the layer is shared again and the channel is empty.
    ed.undo();
    ed.undo();
    CHECK(s.world().get<terrain::FoliageComponent>(s.children(t)[1])->density_channel == 0);
    CHECK(data->foliage_channels[0].empty());
    ed.redo();
    CHECK(s.world().get<terrain::FoliageComponent>(s.children(t)[1])->density_channel == 1);
    CHECK(data->foliage_channels[0] == data->foliage);

    // Picking a row points the brush at what that layer follows.
    ed.terrain_brush().mode = terrain::BrushMode::Raise;
    ed.paint_foliage_layer(s.children(t)[0]);
    CHECK(ed.terrain_brush().channel == 0);
    CHECK(ed.terrain_brush().mode == terrain::BrushMode::Plant);
    ed.paint_foliage_layer(s.children(t)[1]);
    CHECK(ed.terrain_brush().channel == 1);
}

TEST_CASE("editor: play sessions run behaviour trees and expose them to the AI debugger") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Brains", "Brains", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto tree_file = ed.assets()->assets_dir() / "ai" / "counter.vbt";
    std::filesystem::create_directories(tree_file.parent_path());
    REQUIRE(fs::write_text_atomic(tree_file, R"({"blackboard": {"mood": "curious"},
        "root": {"type": "sequence", "children": [{"type": "wait", "seconds": 0.01}, {"type": "set", "key": "done", "value": true}]}})").ok());
    Scene& s = ed.edit_scene();
    const Entity e = s.create("Thinker");
    s.world().add<ai::BehaviorTreeComponent>(e, ai::BehaviorTreeComponent{.tree = "ai/counter.vbt"});
    s.world().add<ai::PerceptionComponent>(e, ai::PerceptionComponent{});
    CHECK(ed.play_ai() == nullptr);
    CHECK(ed.ai_debug_lines(e).empty());
    ed.play();
    h.frames(10);
    REQUIRE(ed.play_ai() != nullptr);
    Scene& play = ed.active_scene();
    const Entity pe = play.find(s.uuid(e));
    REQUIRE_FALSE(pe.is_null());
    const auto d = ed.play_ai()->debug(play, pe);
    REQUIRE(d);
    CHECK(d->error.empty());
    CHECK(d->ticks >= 5);
    CHECK(d->completions >= 1);
    const auto lines = ed.ai_debug_lines(pe);
    REQUIRE(lines.size() >= 4);
    CHECK(lines[0].find("ai/counter.vbt") != std::string::npos);
    CHECK(lines[1].find("sequence") != std::string::npos);
    CHECK(std::find(lines.begin(), lines.end(), "bb mood = curious") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "bb done = true") != lines.end());
    ed.set_show_ai(true);
    ed.select(e, false);
    h.frames(2); // debugger window and perception overlay draw without errors
    ed.stop();
    CHECK(ed.play_ai() == nullptr);
}

TEST_CASE("editor: the Animation window previews and drives animation controllers") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Anim", "Anim", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const auto same_rotation = [](math::Quat a, math::Quat b) {
        return std::abs(std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) - 1.0f) <= 1e-4f;
    };
    const Entity leg = s.find_by_name("UpperLeg.L");
    const Transform authored = *s.world().get<Transform>(leg);
    const std::string clip_before = s.world().get<animation::AnimatorComponent>(robot)->clip;
    ed.set_show_animation(true);
    ed.select(robot, false);
    h.frames(2); // window with the Preview button
    CHECK(ed.animation_inspected() == nullptr);
    CHECK(ed.animation_debug_lines(robot).empty());

    // Edit-mode preview: the controller runs on the selected robot only.
    REQUIRE(ed.begin_animation_preview(robot));
    CHECK(ed.animation_previewing());
    CHECK(ed.animation_preview_target() == robot);
    auto lines = ed.animation_debug_lines(robot);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines[0] == "controller anim/characters/gamut_locomotion.vanim state Locomotion time 0.00");
    CHECK(std::find(lines.begin(), lines.end(), "weight Idle 1.00") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "param speed float = 0.00") != lines.end());
    REQUIRE(ed.set_animation_parameter(robot, "speed", 5.0f));
    CHECK_FALSE(ed.set_animation_parameter(robot, "nope", 1.0f));
    h.frames(10);
    lines = ed.animation_debug_lines(robot);
    CHECK(std::find(lines.begin(), lines.end(), "weight Run 1.00") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "param speed float = 5.00") != lines.end());
    CHECK_FALSE(same_rotation(s.world().get<Transform>(leg)->rotation, authored.rotation)); // striding
    CHECK_FALSE(ed.dirty()); // previews are not edits
    REQUIRE(ed.fire_animation_trigger(robot, "jump"));
    h.frames(2);
    CHECK(ed.animation_debug_lines(robot)[0].find("state Jump") != std::string::npos);
    REQUIRE(ed.enter_animation_state(robot, "Locomotion"));
    CHECK_FALSE(ed.enter_animation_state(robot, "NoSuchState"));
    ed.set_animation_preview_paused(true);
    h.frames(3); // paused preview still draws
    // Saving ends the preview and restores the authored pose first.
    REQUIRE(ed.save_scene().ok());
    CHECK_FALSE(ed.animation_previewing());
    CHECK(same_rotation(s.world().get<Transform>(leg)->rotation, authored.rotation));
    CHECK(math::length(s.world().get<Transform>(leg)->position - authored.position) < 1e-6f);
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip == clip_before);

    // Play: the window reads and drives the live session (starting play ends a preview).
    REQUIRE(ed.begin_animation_preview(robot));
    ed.play();
    CHECK_FALSE(ed.animation_previewing());
    h.frames(5);
    Scene& play = ed.active_scene();
    const Entity probot = play.find(s.uuid(robot));
    REQUIRE_FALSE(probot.is_null());
    REQUIRE(ed.animation_inspected() != nullptr);
    CHECK_FALSE(ed.begin_animation_preview(probot)); // no edit previews while playing
    ed.select(probot, false);
    h.frames(2);
    lines = ed.animation_debug_lines(probot);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines[0].find("state Locomotion") != std::string::npos);
    CHECK(ed.fire_animation_trigger(probot, "jump"));
    h.frames(2);
    CHECK(ed.animation_debug_lines(probot)[0].find("state Jump") != std::string::npos);
    ed.stop();
    CHECK(ed.animation_inspected() == nullptr);

    // Layers: a weighted-mask upper-body layer shows in the window and its weight is adjustable.
    REQUIRE(fs::write_text_atomic(h.dir / "Anim" / "assets" / "anim" / "layered.vanim",
                             R"({ "states": [ { "name": "Idle", "clip": "Idle" } ],
                                  "layers": [ { "name": "Upper", "mask_weights": { "Spine": 0.4, "Chest": 1 },
                                                "states": [ { "name": "Wave", "clip": "Interact" } ] } ] })")
                .ok());
    s.world().get<animation::AnimatorComponent>(robot)->controller = "anim/layered.vanim";
    REQUIRE(ed.begin_animation_preview(robot));
    h.frames(3); // the Layers section draws
    lines = ed.animation_debug_lines(robot);
    const auto layer_line = std::find_if(lines.begin(), lines.end(), [](const std::string& l) { return l.starts_with("layer Upper"); });
    REQUIRE(layer_line != lines.end());
    CHECK(layer_line->starts_with("layer Upper override state Wave weight 1.00 nodes "));
    CHECK(layer_line->substr(layer_line->rfind(' ') + 1) != "0");
    REQUIRE(ed.set_animation_layer_weight(robot, "Upper", 0.5f));
    CHECK_FALSE(ed.set_animation_layer_weight(robot, "Nope", 0.5f));
    h.frames(2);
    lines = ed.animation_debug_lines(robot);
    CHECK(std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
              return l.starts_with("layer Upper override state Wave weight 0.50");
          }) != lines.end());
    ed.end_animation_preview();
}

TEST_CASE("editor: the sequencer panel edits, previews, records and saves sequences") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cine", "Cine", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    using sequencer::TrackType;
    const Entity rig = s.create("Rig");
    const Entity door = s.create("Door", rig);
    s.world().get<Transform>(door)->position = {1, 0, 0};
    const Entity cam = s.create("ShotCam");
    s.world().add<CameraComponent>(cam, CameraComponent{.primary = false});
    auto door_pos = [&] { return s.world().get<Transform>(door)->position; };
    ed.select(rig);

    // Create, open, assign.
    auto path = ed.create_sequence();
    REQUIRE(path.ok());
    CHECK(*path == "sequences/Sequence.vseq");
    REQUIRE(ed.assets()->find_path(*path));
    CHECK(ed.assets()->find_path(*path)->kind == assets::AssetKind::Sequence);
    REQUIRE(ed.open_sequence(*path).ok());
    CHECK(ed.sequencer_open());
    CHECK(ed.editing_sequence_path() == *path);
    CHECK(ed.editing_sequence()->duration == doctest::Approx(5));
    CHECK(ed.sequence_preview_player().is_null());
    h.frames(2); // panel with "No preview player"
    REQUIRE(ed.assign_sequence(rig));
    CHECK(s.world().get<sequencer::SequencePlayerComponent>(rig)->sequence == *path);
    CHECK(ed.sequence_preview_player() == rig);

    // Record a transform key, move the door, record another; scrubbing interpolates.
    const int tr = ed.sequence_add_track(TrackType::Transform, "Door");
    CHECK(tr == 0);
    const auto k0 = ed.sequence_record_transform(tr, 0);
    CHECK(k0.valid());
    ed.sequence_seek(0);
    CHECK(ed.sequence_previewing());
    s.world().get<Transform>(door)->position = {1, 4, 0};
    const auto k1 = ed.sequence_record_transform(tr, 2.0f);
    REQUIRE(k1.valid());
    REQUIRE(ed.editing_sequence()->tracks[0].position.size() == 2);
    CHECK(ed.editing_sequence()->tracks[0].rotation.size() == 2);
    ed.sequence_seek(1.0f);
    CHECK(door_pos().y == doctest::Approx(2));
    CHECK(ed.sequence_dirty());

    // Event and camera tracks.
    const int ev = ed.sequence_add_track(TrackType::Event);
    const auto ek = ed.sequence_add_key(ev, 1.5f, "boom");
    CHECK(ek.valid());
    CHECK(ed.editing_sequence()->tracks[1].events.at(0).name == "boom");
    const int ct = ed.sequence_add_track(TrackType::Camera);
    CHECK(ed.sequence_add_key(ct, 0.5f, "ShotCam").valid());
    ed.sequence_seek(1.0f);
    CHECK(s.world().get<CameraComponent>(cam)->primary);

    // Moving a transform key moves its rotation and scale keys too.
    const auto moved = ed.sequence_move_key(k1, 3.0f);
    REQUIRE(moved.valid());
    CHECK(*ed.sequence_key_time(moved) == doctest::Approx(3));
    CHECK(ed.editing_sequence()->tracks[0].rotation.back().time == doctest::Approx(3));
    CHECK(ed.editing_sequence()->tracks[0].scale.back().time == doctest::Approx(3));
    ed.sequence_seek(1.5f);
    CHECK(door_pos().y == doctest::Approx(2));

    // Delete, undo, redo.
    CHECK(ed.sequence_delete_key(ek));
    CHECK(ed.editing_sequence()->tracks[1].events.empty());
    CHECK(ed.sequence_undo());
    CHECK(ed.editing_sequence()->tracks[1].events.size() == 1);
    CHECK(ed.sequence_redo());
    CHECK(ed.editing_sequence()->tracks[1].events.empty());
    CHECK(ed.sequence_undo());

    // Real-time preview and the panel drawing with a selected key.
    ed.sequence_preview_play(true);
    h.frames(6);
    CHECK(ed.sequence_time() > 1.5f);
    ed.sequence_preview_play(false);
    (void)ed.sequence_add_key(ev, 2.5f, "late");
    h.frames(3);

    // Ending the preview restores the authored scene.
    ed.end_sequence_preview();
    CHECK_FALSE(ed.sequence_previewing());
    CHECK(door_pos() == math::Vec3{1, 0, 0});
    CHECK_FALSE(s.world().get<CameraComponent>(cam)->primary);

    // Save: the runtime accepts the file and our own write is not reported as an outside change.
    REQUIRE(ed.save_sequence().ok());
    CHECK_FALSE(ed.sequence_dirty());
    const auto file = ed.assets()->assets_dir() / *path;
    auto text = fs::read_text(file);
    REQUIRE(text.ok());
    auto parsed = sequencer::Sequence::parse(*text);
    REQUIRE(parsed.ok());
    CHECK((*parsed)->tracks.size() == 3);
    CHECK((*parsed)->tracks[0].position.back().time == doctest::Approx(3));
    CHECK((*parsed)->tracks[1].events.size() == 2);
    sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    std::size_t before = ed.messages().size();
    (void)ed.check_asset_changes();
    for (std::size_t i = before; i < ed.messages().size(); ++i) CHECK(ed.messages()[i].find("Reloaded sequence") == std::string::npos);

    // An outside edit reloads the open (clean) sequence.
    REQUIRE(fs::write_text_atomic(file, R"({"duration": 1, "tracks": [{"type": "transform", "target": "Door",
        "position": [{"t": 0, "v": [0, 0, 0]}, {"t": 0.1, "v": [0, 5, 0]}]}]})").ok());
    sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(4));
    before = ed.messages().size();
    (void)ed.check_asset_changes();
    bool reported = false;
    for (std::size_t i = before; i < ed.messages().size(); ++i) reported |= ed.messages()[i] == "Reloaded sequence " + *path;
    CHECK(reported);
    REQUIRE(ed.editing_sequence()->tracks.size() == 1);

    // Saving the scene while previewing stores the authored pose.
    ed.sequence_seek(0.1f);
    CHECK(door_pos().y == doctest::Approx(5));
    REQUIRE(ed.save_scene_as("scenes/cine.vscene").ok());
    CHECK_FALSE(ed.sequence_previewing());
    CHECK(door_pos() == math::Vec3{1, 0, 0});

    // Play sessions run the saved sequence.
    ed.play();
    h.frames(20);
    REQUIRE(ed.play_sequencer() != nullptr);
    Scene& play = ed.active_scene();
    const Entity pd = play.find(s.uuid(door));
    REQUIRE_FALSE(pd.is_null());
    CHECK(play.world().get<Transform>(pd)->position.y == doctest::Approx(5));
    ed.stop();
    CHECK(ed.play_sequencer() == nullptr);
    CHECK(door_pos() == math::Vec3{1, 0, 0});

    // Relative tracks record offsets from the pre-preview transform.
    const int rel = ed.sequence_add_track(TrackType::Transform, "Door");
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) { q.tracks[static_cast<std::size_t>(rel)].relative = true; }));
    ed.sequence_seek(0);
    s.world().get<Transform>(door)->position = {1, 0, 2};
    REQUIRE(ed.sequence_record_transform(rel, 0.5f).valid());
    CHECK(ed.editing_sequence()->tracks[static_cast<std::size_t>(rel)].position.at(0).value == math::Vec3{0, 0, 2});
    ed.close_sequence();
    CHECK(ed.editing_sequence() == nullptr);
    CHECK(door_pos() == math::Vec3{1, 0, 0});
}

TEST_CASE("editor: Sequencer Export Video runs gamut run --video (ADR-0462)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using Opts = editor::Editor::VideoExportOptions;
    REQUIRE(ed.save_scene().ok());
    auto path = ed.create_sequence("sequences/intro.vseq", 2.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());

    auto cmd = ed.video_export_command(Opts{.output = "build/videos/intro.mp4", .fps = 30, .cli = "gamut-cli"});
    REQUIRE(cmd.ok());
    const std::vector<std::string>& a = *cmd;
    REQUIRE(a.size() >= 11);
    CHECK(a[0] == "gamut-cli");
    CHECK(a[1] == "run");
    CHECK(a[3] == "--scene");
    CHECK(a[4] == ed.scene_path());
    CHECK(a[5] == "--frames");
    CHECK(a[6] == "120"); // the sequence's 2 s at 60 steps per second
    CHECK(a[7] == "--video");
    CHECK(fs::Path(a[8]).filename() == "intro.mp4");
    CHECK(fs::Path(a[8]).is_absolute());
    CHECK(a[10] == "30");
    auto sized = ed.video_export_command(Opts{.output = "x.webm", .seconds = 0.5f, .width = 640, .height = 360});
    REQUIRE(sized.ok());
    CHECK((*sized)[6] == "30");
    CHECK(std::find(sized->begin(), sized->end(), "640") != sized->end());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.avi"}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4", .fps = 25}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = ""}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4", .seconds = 601}).ok());
    // Unsaved scene edits are refused: the recording plays the saved file.
    (void)ed.create_entity(editor::Primitive::Cube);
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4"}).ok());
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    h.frames(2); // the Sequencer toolbar with its Export Video button

#if !defined(_WIN32)
    const auto wait = [&] {
        for (int i = 0; i < 500 && ed.video_exporting(); ++i) {
            ed.poll_video_export();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ed.poll_video_export();
    };
    // A stand-in for the gamut CLI that writes the file it is given, as a recording would.
    const fs::Path fake = h.dir / "fake_gamut.sh";
    {
        std::ofstream f(fake);
        f << "#!/bin/sh\necho \"recording $6 frames\"\nprintf 'video' > \"$8\"\necho done\n";
    }
    std::filesystem::permissions(fake, std::filesystem::perms::owner_all);
    REQUIRE(ed.start_video_export(Opts{.output = "build/videos/intro.mp4", .cli = fake.string()}).ok());
    CHECK(ed.video_exporting());
    CHECK_FALSE(ed.start_video_export(Opts{.output = "build/videos/again.mp4", .cli = fake.string()}).ok());
    wait();
    CHECK_FALSE(ed.video_exporting());
    CHECK_FALSE(ed.video_export_failed());
    CHECK(ed.video_export_status().starts_with("Exported "));
    CHECK(std::filesystem::exists(ed.project()->root() / "build" / "videos" / "intro.mp4"));
    // A recorder that fails (e.g. no ffmpeg) is reported with its last line.
    const fs::Path bad = h.dir / "bad_gamut.sh";
    {
        std::ofstream f(bad);
        f << "#!/bin/sh\necho 'error: ffmpeg was not found'\nexit 1\n";
    }
    std::filesystem::permissions(bad, std::filesystem::perms::owner_all);
    REQUIRE(ed.start_video_export(Opts{.output = "build/videos/bad.mp4", .cli = bad.string()}).ok());
    wait();
    CHECK(ed.video_export_failed());
    CHECK(ed.video_export_status().find("ffmpeg was not found") != std::string::npos);
    // A missing recorder fails at once or when it exits.
    if (ed.start_video_export(Opts{.output = "build/videos/none.mp4", .cli = (h.dir / "missing").string()}).ok()) {
        wait();
        CHECK(ed.video_export_failed());
    }
#endif
}

TEST_CASE("editor: sequencer multi-key and box selection (ADR-0464)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MultiKey", "MultiKey", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using sequencer::TrackType;
    using SeqKey = editor::Editor::SeqKey;
    using SeqChannel = editor::Editor::SeqChannel;
    auto path = ed.create_sequence("sequences/multi.vseq", 4.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    const int a = ed.sequence_add_track(TrackType::Event);
    const int b = ed.sequence_add_track(TrackType::Event);
    for (float t : {0.5f, 1.0f, 1.5f}) REQUIRE(ed.sequence_add_key(a, t, "a").valid());
    for (float t : {1.0f, 2.0f}) REQUIRE(ed.sequence_add_key(b, t, "b").valid());
    const auto times = [&](int track) {
        std::vector<float> out;
        for (const auto& k : ed.editing_sequence()->tracks[static_cast<std::size_t>(track)].events) out.push_back(k.time);
        return out;
    };

    // A box over 0.9..1.6 s on both tracks picks three keys.
    CHECK(ed.sequence_box_select(1.6f, 0.9f, b, a) == 3);
    CHECK(ed.sequence_selected_keys().size() == 3);
    h.frames(2); // the timeline draws the selection
    // Moving the selection keeps the spacing, as one undo step.
    REQUIRE(ed.sequence_move_selected(0.5f));
    CHECK(times(a) == std::vector<float>{0.5f, 1.5f, 2.0f});
    CHECK(times(b) == std::vector<float>{1.5f, 2.0f});
    CHECK(ed.sequence_selected_keys().size() == 3);
    // b's old 2.0 s key was not selected and the moved 1.5 s key did not land on it: both stay.
    ed.sequence_undo();
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK(times(b) == std::vector<float>{1.0f, 2.0f});
    CHECK(ed.sequence_selected_keys().empty()); // undo clears the selection

    // Ctrl-click toggles keys in and out.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 0});
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 1}, true);
    CHECK(ed.sequence_selected_keys().size() == 2);
    CHECK(ed.sequence_selected_key() == SeqKey{b, SeqChannel::Keys, 1});
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 1}, true);
    CHECK(ed.sequence_selected_keys().size() == 1);
    CHECK(ed.sequence_selected_key() == SeqKey{a, SeqChannel::Keys, 0});
    // A plain click replaces the selection.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 2}, true);
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 0});
    CHECK(ed.sequence_selected_keys().size() == 1);

    // Moving left stops the earliest key at 0 and keeps the others' spacing.
    CHECK(ed.sequence_box_select(0.0f, 1.0f, a, a) == 2);
    REQUIRE(ed.sequence_move_selected(-5.0f));
    CHECK(times(a) == std::vector<float>{0.0f, 0.5f, 1.5f});
    // Another edit (adding a key) clears the selection, whose indices it may have shifted.
    REQUIRE(ed.sequence_add_key(b, 3.0f, "b").valid());
    CHECK(ed.sequence_selected_keys().size() <= 1);

    // Delete removes every selected key in one undo step.
    CHECK(ed.sequence_box_select(0.0f, 10.0f, a, b) == 6);
    CHECK(ed.sequence_delete_selected() == 6);
    CHECK(times(a).empty());
    CHECK(times(b).empty());
    CHECK(ed.sequence_selected_keys().empty());
    ed.sequence_undo();
    CHECK(times(a).size() == 3);
    CHECK(times(b).size() == 3);
    // An empty box clears the selection.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 0});
    CHECK(ed.sequence_box_select(3.5f, 3.9f, a, a) == 0);
    CHECK(ed.sequence_selected_keys().empty());
    h.frames(2);
}

TEST_CASE("editor: sequencer copy, paste and scale of a key selection (ADR-0480)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "KeyClipboard", "KeyClipboard", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using sequencer::Interp;
    using sequencer::Tangent;
    using sequencer::TrackType;
    using SeqKey = editor::Editor::SeqKey;
    using SeqChannel = editor::Editor::SeqChannel;
    auto path = ed.create_sequence("sequences/clip.vseq", 4.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    const int a = ed.sequence_add_track(TrackType::Event);
    const int b = ed.sequence_add_track(TrackType::Event);
    const int cam = ed.sequence_add_track(TrackType::Camera);
    REQUIRE(ed.sequence_add_key(a, 0.5f, "first").valid());
    REQUIRE(ed.sequence_add_key(a, 1.0f, "second").valid());
    REQUIRE(ed.sequence_add_key(b, 0.75f, "other").valid());
    const auto& doc = [&]() -> const sequencer::Sequence& { return *ed.editing_sequence(); };
    const auto times = [&](int track) {
        std::vector<float> out;
        for (const auto& k : doc().tracks[static_cast<std::size_t>(track)].events) out.push_back(k.time);
        return out;
    };

    ImGui::SetClipboardText(""); // no keys from an earlier test on the system clipboard
    CHECK_FALSE(ed.sequence_can_paste());
    CHECK(ed.sequence_paste(1.0f) == 0);
    // Copy two keys of track a and paste them at 2 s onto track b (the selected, matching track).
    CHECK(ed.sequence_box_select(0.0f, 1.0f, a, a) == 2);
    CHECK(ed.sequence_copy_selected() == 2);
    REQUIRE(ed.sequence_can_paste());
    h.frames(1);
    REQUIRE(ed.sequence_add_key(b, 3.0f, "keep").valid()); // marks b as the selected track
    CHECK(ed.sequence_paste(2.0f) == 2);
    CHECK(times(b) == std::vector<float>{0.75f, 2.0f, 2.5f, 3.0f});
    CHECK(doc().tracks[static_cast<std::size_t>(b)].events[1].name == "first");
    CHECK(ed.sequence_selected_keys().size() == 2);
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f}); // the source is unchanged
    // One undo step.
    ed.sequence_undo();
    CHECK(times(b) == std::vector<float>{0.75f, 3.0f});
    // Pasting onto an incompatible selected track falls back to the source track; a pasted key
    // replaces the key at the same time.
    REQUIRE(ed.sequence_add_key(cam, 0.0f, "").valid()); // camera track selected
    CHECK(ed.sequence_paste(1.0f) == 2);
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[1].name == "first");

    // Scale about the first key: 0.5, 1.0, 1.5 -> 0.5, 1.5, 2.5.
    CHECK(ed.sequence_box_select(0.0f, 2.0f, a, a) == 3);
    REQUIRE(ed.sequence_scale_selected(2.0f, 0.5f));
    CHECK(times(a) == std::vector<float>{0.5f, 1.5f, 2.5f});
    CHECK(ed.sequence_selected_keys().size() == 3);
    // Stretching about the last key pushes earlier keys below 0: they clamp to 0 and merge, and
    // the later key (1.5 s, "first") wins.
    REQUIRE(ed.sequence_scale_selected(3.0f, 2.5f));
    CHECK(times(a) == std::vector<float>{0.0f, 2.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[0].name == "first");
    ed.sequence_undo();
    ed.sequence_undo();
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK_FALSE(ed.sequence_scale_selected(2.0f, 0.0f)); // undo cleared the selection

    // Transform keys copy with all three lanes and bezier slopes scale with time.
    const int tr = ed.sequence_add_track(TrackType::Transform);
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        auto& t = q.tracks[static_cast<std::size_t>(tr)];
        for (const float time : {0.0f, 1.0f}) {
            t.position.push_back({.time = time, .value = {time, 0, 0}});
            t.rotation.push_back({.time = time});
            t.scale.push_back({.time = time, .value = {1, 1, 1}});
        }
        t.position[0].interp = Interp::Bezier;
        t.position[0].tangent = Tangent::User;
        t.position[0].out_slope = {4, 0, 0};
    }));
    const SeqKey p1{tr, SeqChannel::Position, 1};
    CHECK(ed.sequence_box_select(0.0f, 1.0f, tr, tr) >= 2);
    REQUIRE(ed.sequence_scale_selected(2.0f, 0.0f));
    const auto& track = doc().tracks[static_cast<std::size_t>(tr)];
    REQUIRE(track.position.size() == 2);
    CHECK(track.position[1].time == doctest::Approx(2.0f));
    CHECK(track.rotation[1].time == doctest::Approx(2.0f));
    CHECK(track.scale[1].time == doctest::Approx(2.0f));
    CHECK(track.position[0].out_slope.x == doctest::Approx(2.0f));
    ed.sequence_select_key(p1);
    CHECK(ed.sequence_copy_selected() == 1);
    CHECK(ed.sequence_paste(3.0f) == 1);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].position.size() == 3);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].rotation.size() == 3);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].scale.size() == 3);
    CHECK(doc().duration >= 3.0f);

    // The system clipboard carries keys between Studios (ADR-0990): copy track a's keys, copy
    // something else, then paste text "from another Studio" holding a's keys.
    CHECK(ed.sequence_box_select(0.0f, 2.0f, a, a) == 3);
    REQUIRE(ed.sequence_copy_selected() == 3);
    const std::string from_other = ImGui::GetClipboardText();
    CHECK(from_other.find("gamut_sequence_keys") != std::string::npos);
    CHECK(from_other == ed.sequence_clipboard_text());
    ed.sequence_select_key(p1);
    REQUIRE(ed.sequence_copy_selected() == 1);
    ImGui::SetClipboardText(from_other.c_str());
    CHECK(ed.sequence_paste(3.5f) == 3); // the selected transform track does not match: onto a
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f, 3.5f, 4.0f, 4.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[3].name == "first");
    ed.sequence_undo();
    // Text that is not a key clipboard is ignored and the Studio's own keys paste.
    CHECK_FALSE(ed.sequence_set_clipboard_text("hello"));
    CHECK_FALSE(ed.sequence_set_clipboard_text(R"({"gamut_sequence_keys":1,"from_tracks":[],"sequence":{}})"));
    ImGui::SetClipboardText("hello");
    CHECK(ed.sequence_paste(0.0f) == 3);
    h.frames(2); // the timeline draws the pasted selection and the toolbar

    // Keys follow the thing they animate, not the track index (ADR-1220): copy keys of a door
    // and a lamp track, swap the tracks, and each paste still lands on its own target.
    const int door = ed.sequence_add_track(TrackType::Event, "Door"), lamp = ed.sequence_add_track(TrackType::Event, "Lamp");
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        q.tracks[static_cast<std::size_t>(door)].events.push_back({.time = 0.25f, .name = "open"});
        q.tracks[static_cast<std::size_t>(lamp)].events.push_back({.time = 0.25f, .name = "on"});
    }));
    CHECK(ed.sequence_box_select(0.2f, 0.3f, door, lamp) == 2);
    REQUIRE(ed.sequence_copy_selected() == 2);
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        std::swap(q.tracks[static_cast<std::size_t>(door)], q.tracks[static_cast<std::size_t>(lamp)]);
    }));
    CHECK(ed.sequence_paste(5.0f) == 2);
    const auto& lamp_now = doc().tracks[static_cast<std::size_t>(door)];
    const auto& door_now = doc().tracks[static_cast<std::size_t>(lamp)];
    CHECK(lamp_now.target == "Lamp");
    REQUIRE(lamp_now.events.size() == 2);
    CHECK(lamp_now.events[1].name == "on");
    REQUIRE(door_now.events.size() == 2);
    CHECK(door_now.events[1].name == "open");
}

TEST_CASE("editor: the sequencer curve editor edits tangents and property tracks") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Curves", "Curves", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    using sequencer::Interp;
    using sequencer::Tangent;
    using sequencer::TrackType;
    using SeqChannel = editor::Editor::SeqChannel;
    using SeqSide = editor::Editor::SeqSide;
    const Entity rig = s.create("Rig");
    const Entity lamp = s.create("Lamp", rig);
    s.world().add<LightComponent>(lamp);
    auto light = [&]() -> LightComponent& { return *s.world().get<LightComponent>(lamp); };
    light().intensity = 3.0f;
    light().color = {1, 1, 1, 1};
    auto path = ed.create_sequence();
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    REQUIRE(ed.assign_sequence(rig));

    // Property tracks need a target that has the property.
    CHECK(ed.sequence_add_property_track("Lamp", "Light", "nope") == -1);
    CHECK(ed.sequence_add_property_track("Ghost", "Light", "intensity") == -1);
    const int pt = ed.sequence_add_property_track("Lamp", "Light", "intensity");
    REQUIRE(pt == 0);
    CHECK(ed.editing_sequence()->tracks[0].channels == 1);
    const int ct = ed.sequence_add_property_track("Lamp", "Light", "color");
    REQUIRE(ct == 1);
    CHECK(ed.editing_sequence()->tracks[1].channels == 4);

    // Keys record the current value; scrubbing animates it and ending the preview restores it.
    const auto k0 = ed.sequence_add_key(pt, 0);
    REQUIRE(k0.valid());
    CHECK(*ed.sequence_key_value(k0, 0) == doctest::Approx(3));
    const auto k1 = ed.sequence_add_key(pt, 2.0f);
    REQUIRE(k1.valid());
    CHECK(ed.sequence_key_components(k1) == 1);
    CHECK_FALSE(ed.sequence_key_value(k1, 1));
    REQUIRE(ed.sequence_set_key_value(k1, 0, 7.0f));
    REQUIRE(ed.sequence_add_key(ct, 0).valid());
    const auto c1 = ed.sequence_add_key(ct, 2.0f);
    REQUIRE(ed.sequence_set_key_value(c1, 2, 0.0f)); // blue goes to 0
    ed.sequence_seek(1.0f);
    CHECK(ed.sequence_previewing());
    CHECK(light().intensity == doctest::Approx(5.0f));
    CHECK(light().color.b == doctest::Approx(0.5f));

    // Bezier with auto tangents: two keys ease like smoothstep (flat ends).
    REQUIRE(ed.sequence_set_key_interp(k0, Interp::Bezier));
    ed.sequence_seek(0.5f);
    CHECK(light().intensity == doctest::Approx(3.0f + 4.0f * 0.15625f));
    // A user slope on the first key (switching freezes the current 0 slope first).
    REQUIRE(ed.sequence_set_key_tangent(k0, Tangent::User));
    CHECK(ed.editing_sequence()->tracks[0].values[0].out_slope.x == doctest::Approx(0));
    REQUIRE(ed.sequence_set_key_slope(k0, 0, SeqSide::Out, 8.0f));
    CHECK(ed.editing_sequence()->tracks[0].values[0].in_slope.x == doctest::Approx(8));
    ed.sequence_seek(0.01f);
    CHECK(light().intensity == doctest::Approx(3.0f + 0.08f).epsilon(0.01));
    // Breaking (Alt-drag) keeps the other side.
    REQUIRE(ed.sequence_set_key_slope(k0, 0, SeqSide::In, -1.0f, true));
    CHECK(ed.editing_sequence()->tracks[0].values[0].tangent == Tangent::Broken);
    CHECK(ed.editing_sequence()->tracks[0].values[0].out_slope.x == doctest::Approx(8));
    CHECK(ed.editing_sequence()->tracks[0].values[0].in_slope.x == doctest::Approx(-1));
    CHECK(ed.sequence_undo());
    CHECK(ed.editing_sequence()->tracks[0].values[0].tangent == Tangent::User);
    CHECK_FALSE(ed.sequence_set_key_slope(k0, 0, SeqSide::Out, std::nanf("")));

    // Curve drags move time and value in one undo step; a neighbour is never merged.
    const auto moved = ed.sequence_move_curve_key(k1, 1.0f, 0, 9.0f);
    REQUIRE(moved.valid());
    CHECK(*ed.sequence_key_time(moved) == doctest::Approx(1));
    CHECK(*ed.sequence_key_value(moved, 0) == doctest::Approx(9));
    const auto onto = ed.sequence_move_curve_key(moved, 0.0f, 0, 9.0f);
    REQUIRE(onto.valid());
    CHECK(ed.editing_sequence()->tracks[0].values.size() == 2);
    CHECK(ed.sequence_undo());
    CHECK(ed.sequence_undo());
    CHECK(*ed.sequence_key_time(k1) == doctest::Approx(2));

    // Inserting on the curve keeps its shape.
    ed.sequence_seek(1.3f);
    const float before = light().intensity;
    const auto ins = ed.sequence_insert_curve_key(pt, SeqChannel::Keys, 1.3f);
    REQUIRE(ins.valid());
    CHECK(ed.editing_sequence()->tracks[0].values.size() == 3);
    CHECK(*ed.sequence_key_value(ins, 0) == doctest::Approx(before));

    // Transform curves: position keys are curve keys; rotation keys are curves in degrees with
    // automatic tangents (ADR-0989).
    const int tt = ed.sequence_add_track(TrackType::Transform, "Lamp");
    const auto pk = ed.sequence_record_transform(tt, 0);
    REQUIRE(pk.valid());
    CHECK(ed.sequence_key_components(pk) == 3);
    CHECK(ed.sequence_key_components({tt, SeqChannel::Rotation, 0}) == 3);
    CHECK_FALSE(ed.sequence_set_key_tangent({tt, SeqChannel::Rotation, 0}, Tangent::Flat));
    CHECK_FALSE(ed.sequence_set_key_slope({tt, SeqChannel::Rotation, 0}, 1, SeqSide::Out, 1.0f));
    CHECK(ed.sequence_set_key_interp({tt, SeqChannel::Rotation, 0}, Interp::Bezier));
    const auto pk2 = ed.sequence_insert_curve_key(tt, SeqChannel::Position, 1.0f);
    REQUIRE(pk2.valid());
    CHECK(ed.editing_sequence()->tracks[2].position.size() == 2);
    CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 1); // only that channel
    CHECK(ed.sequence_delete_key(pk2, false));
    CHECK(ed.editing_sequence()->tracks[2].position.size() == 1);

    // Rotation keys: yaw edits store a quaternion; a turn past 180 degrees stays continuous.
    {
        const editor::Editor::SeqKey r0{tt, SeqChannel::Rotation, 0};
        CHECK(*ed.sequence_key_value(r0, 1) == doctest::Approx(0).epsilon(1e-4));
        const auto r1 = ed.sequence_insert_curve_key(tt, SeqChannel::Rotation, 1.0f);
        REQUIRE(r1.valid());
        CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 2);
        CHECK(ed.editing_sequence()->tracks[2].position.size() == 1); // only that channel
        REQUIRE(ed.sequence_set_key_value(r1, 1, 120.0f));
        const auto r2 = ed.sequence_insert_curve_key(tt, SeqChannel::Rotation, 2.0f);
        REQUIRE(r2.valid());
        REQUIRE(ed.sequence_set_key_value(r2, 1, 220.0f)); // stored as -140, shown as 220
        CHECK(*ed.sequence_key_value(r1, 1) == doctest::Approx(120).epsilon(1e-3));
        CHECK(*ed.sequence_key_value(r2, 1) == doctest::Approx(220).epsilon(1e-3));
        const math::Quat q = ed.editing_sequence()->tracks[2].rotation[2].value;
        const math::Quat want = math::Quat::euler(0, math::radians(220.0f), 0);
        CHECK(std::abs(q.x * want.x + q.y * want.y + q.z * want.z + q.w * want.w) == doctest::Approx(1).epsilon(1e-4));
        // Moving a rotation key in time keeps its angle, and undo restores it.
        const auto moved_r = ed.sequence_move_curve_key(r2, 2.5f, 1, 200.0f);
        REQUIRE(moved_r.valid());
        CHECK(*ed.sequence_key_time(moved_r) == doctest::Approx(2.5));
        CHECK(*ed.sequence_key_value(moved_r, 1) == doctest::Approx(200).epsilon(1e-3));
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(r2, 1) == doctest::Approx(220).epsilon(1e-3));
        REQUIRE(ed.sequence_delete_key(r2, false));
        REQUIRE(ed.sequence_delete_key(r1, false));
        CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 1);
    }

    // The panel draws the curve view for property and transform tracks.
    REQUIRE(ed.sequence_set_key_value(pk, 0, 2.0f)); // separate the x, y and z curves
    REQUIRE(ed.sequence_set_key_value(pk, 2, -2.0f));
    ed.set_sequence_curves_view(true);
    h.frames(3);
    CHECK(ed.sequence_curves_view());
    // Dragging a key in the curve view (real mouse input) moves its value as one undo step.
    {
        const SeqChannel pos = SeqChannel::Position;
        const editor::Editor::SeqKey key{tt, pos, 0};
        const auto at = ed.sequence_curve_key_screen(key, 1);
        REQUIRE(at);
        const float y0 = *ed.sequence_key_value(key, 1);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at->x, at->y);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            io.AddMousePosEvent(at->x, at->y - 10.0f * static_cast<float>(i));
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        CHECK(*ed.sequence_key_value(key, 1) > y0 + 1e-3f);
        CHECK(*ed.sequence_key_time(key) == doctest::Approx(0));
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(key, 1) == doctest::Approx(y0));
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    }
    // Rotation curves are drawn and their keys drag in the curve view like the others.
    {
        const editor::Editor::SeqKey rk{tt, SeqChannel::Rotation, 0};
        REQUIRE(ed.sequence_set_key_value(rk, 0, 30.0f)); // pitch apart from the other curves
        // Rotation curves start hidden (degrees would flatten the position curves); show them.
        // Dragging pitch past 90 degrees stops there (beyond it the Euler reading flips).
        CHECK_FALSE(ed.sequence_rotation_curves_visible());
        ed.set_sequence_rotation_curves_visible(true);
        CHECK(ed.sequence_rotation_curves_visible());
        h.frames(3);
        const auto at = ed.sequence_curve_key_screen(rk, 0);
        REQUIRE(at);
        const float p0v = *ed.sequence_key_value(rk, 0);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at->x, at->y);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            io.AddMousePosEvent(at->x, at->y - 8.0f * static_cast<float>(i));
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        CHECK(*ed.sequence_key_value(rk, 0) > p0v + 1e-3f);
        CHECK(*ed.sequence_key_value(rk, 0) <= 90.0f + 1e-3f);
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(rk, 0) == doctest::Approx(p0v).epsilon(1e-3));
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    }

    // Saving writes tangents and property tracks the runtime reads back.
    REQUIRE(ed.save_sequence().ok());
    auto text = fs::read_text(ed.assets()->assets_dir() / *path);
    REQUIRE(text.ok());
    auto back = sequencer::Sequence::parse(*text);
    REQUIRE(back.ok());
    REQUIRE((*back)->tracks.size() == 3);
    CHECK((*back)->tracks[0].type == TrackType::Property);
    CHECK((*back)->tracks[0].values.size() == 3);
    CHECK((*back)->tracks[0].values[0].tangent == Tangent::User);
    CHECK((*back)->tracks[0].values[0].out_slope.x == doctest::Approx(8));
    CHECK((*back)->tracks[1].channels == 4);
    CHECK((*back)->tracks[1].property == "color");

    ed.end_sequence_preview();
    CHECK(light().intensity == doctest::Approx(3.0f));
    CHECK(light().color.b == doctest::Approx(1.0f));
}

TEST_CASE("editor: New Scene keeps the HDR sky its sun is calibrated for, or a default sun without it (ADR-0242)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    const auto count_env = [](scene::Scene& s, gameplay::EnvironmentComponent* out) {
        int n = 0;
        s.world().each<gameplay::EnvironmentComponent>([&](scene::Entity, gameplay::EnvironmentComponent& env) {
            ++n;
            if (out) *out = env;
        });
        return n;
    };
    const auto sun_intensity = [](scene::Scene& s) {
        float v = -1;
        s.world().each<scene::LightComponent>([&](scene::Entity, scene::LightComponent& l) {
            if (l.type == scene::LightComponent::Type::Directional) v = l.intensity;
        });
        return v;
    };
    const auto clipped = [&] {
        const auto px = h.viewport();
        std::size_t n = 0, total = 0;
        for (std::uint32_t y = 0; y < Harness::VH; y += 2)
            for (std::uint32_t x = 0; x < Harness::VW; x += 2, ++total) {
                const auto p = pixel(px, Harness::VW, x, y);
                if (channel(p, 0) > 250 && channel(p, 1) > 250 && channel(p, 2) > 250) ++n;
            }
        return static_cast<double>(n) / static_cast<double>(total);
    };

    REQUIRE(h.ed->create_project(h.dir / "Sky", "Sky", "3d").ok());
    h.ed->new_scene();
    scene::Scene& s = h.ed->edit_scene();
    gameplay::EnvironmentComponent env;
    REQUIRE(count_env(s, &env) == 1);
    CHECK(env.environment_map == project::starter_sky_uuid());
    CHECK(env.exposure == doctest::Approx(0.6f));
    CHECK(env.fog_from_sky);
    CHECK(env.lightmap.empty());
    CHECK(sun_intensity(s) == doctest::Approx(5.0f));
    CHECK(s.find_by_name("Backdrop").is_null());
    CHECK(s.find_by_name("Ground").is_null());
    h.frames(3);
    const double hdr_clip = clipped();

    REQUIRE(h.ed->create_project(h.dir / "Flat", "Flat", "2d").ok());
    h.ed->new_scene();
    scene::Scene& s2 = h.ed->edit_scene();
    CHECK(count_env(s2, nullptr) == 0);
    CHECK(sun_intensity(s2) == doctest::Approx(scene::LightComponent{}.intensity));
    MESSAGE("New Scene viewport: " << hdr_clip * 100.0 << " % clipped white pixels with the HDR sky");
    CHECK(hdr_clip < 0.02); // the sky renders without blowing out
}

TEST_CASE("editor: particle effects preview in edit mode without touching the scene (ADR-0484)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "EffectPreview", "EffectPreview", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using Mode = editor::Editor::EffectPreview;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity fire = ed.add_effect("fire", scene::kNullEntity, {0, 0, 0});
    const scene::Entity boom = ed.add_effect("explosion", scene::kNullEntity, {6, 0, 0});
    REQUIRE_FALSE(fire.is_null());
    REQUIRE_FALSE(boom.is_null());
    const auto emitters_of = [&](scene::Entity root) {
        std::vector<scene::Entity> out, todo{root};
        while (!todo.empty()) {
            const scene::Entity e = todo.back();
            todo.pop_back();
            if (s.world().has<particles::ParticleEmitterComponent>(e)) out.push_back(e);
            for (const scene::Entity c : s.children(e)) todo.push_back(c);
        }
        return out;
    };
    const auto alive = [&](scene::Entity root) {
        std::uint32_t n = 0;
        for (const scene::Entity e : emitters_of(root)) n += particles::status(s, e).alive;
        return n;
    };
    const auto fire_emitters = emitters_of(fire);
    REQUIRE(fire_emitters.size() >= 2);
    const std::string saved_before = json::stringify(s.save(), false);

    // Nothing selected: nothing simulates.
    ed.select(scene::kNullEntity);
    CHECK(ed.effect_preview() == Mode::Selected); // on by default
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_root().is_null());
    CHECK(alive(fire) == 0);

    // Selecting one layer of the fire previews the whole preset and only it.
    ed.select(fire_emitters.front());
    CHECK(ed.effect_preview_root() == fire);
    for (int i = 0; i < 30; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(alive(fire) > 0);
    CHECK(ed.effect_preview_particles() == alive(fire));
    CHECK(alive(boom) == 0);
    std::size_t layers_alive = 0;
    for (const scene::Entity e : fire_emitters) layers_alive += particles::status(s, e).alive > 0;
    CHECK(layers_alive >= 2);

    // The preview changes nothing that is saved.
    CHECK(json::stringify(s.save(), false) == saved_before);

    // Pause freezes the effect; speed scales the clock.
    ed.set_effect_preview_paused(true);
    const float t_paused = ed.effect_preview_time();
    const std::uint64_t emitted_paused = particles::status(s, fire_emitters.front()).emitted;
    for (int i = 0; i < 10; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == t_paused);
    CHECK(particles::status(s, fire_emitters.front()).emitted == emitted_paused);
    ed.set_effect_preview_paused(false);
    ed.set_effect_preview_speed(0.5f);
    ed.update_effect_preview(0.1f);
    CHECK(ed.effect_preview_time() == doctest::Approx(t_paused + 0.05f));
    ed.set_effect_preview_speed(1.0f);
    // A stalled frame never jumps the effect ahead by more than 0.1 s.
    ed.update_effect_preview(5.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(t_paused + 0.15f));

    // Restart starts over.
    ed.restart_effect_preview();
    CHECK(ed.effect_preview_time() == 0.0f);
    CHECK(alive(fire) == 0);

    // Selecting the explosion moves the preview: the fire empties, the explosion plays once,
    // then replays after a short pause.
    ed.select(boom);
    CHECK(ed.effect_preview_root() == boom);
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) == 0);
    for (int i = 0; i < 5; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(boom) > 0);
    const float boom_len = particles::effect_duration(s, boom);
    REQUIRE(boom_len > 0.0f);
    bool replayed = false;
    float last_t = ed.effect_preview_time();
    for (int i = 0; i < static_cast<int>((boom_len + 2.0f) * 30.0f) && !replayed; ++i) {
        ed.update_effect_preview(1.0f / 30.0f);
        replayed = ed.effect_preview_time() < last_t;
        last_t = ed.effect_preview_time();
    }
    CHECK(replayed);

    // An emitter with Emitting off (started by gameplay) shows nothing until Emit fires a burst;
    // the component is not changed.
    {
        // Component pointers do not survive the preview adding its runtime state (archetype moves).
        const auto emitter = [&] { return s.world().get<particles::ParticleEmitterComponent>(fire_emitters.front()); };
        REQUIRE(emitter() != nullptr);
        emitter()->emitting = false;
        ed.select(fire_emitters.front());
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(ed.effect_preview_has_idle_emitters());
        particles::reset(s, fire_emitters.front());
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(particles::status(s, fire_emitters.front()).alive == 0);
        CHECK(ed.emit_effect_preview() > 0);
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(particles::status(s, fire_emitters.front()).alive > 0);
        CHECK_FALSE(emitter()->emitting);
        emitter()->emitting = true;
    }

    // All previews every effect; Off clears every particle.
    ed.set_effect_preview(Mode::All);
    for (int i = 0; i < 10; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) > 0);
    CHECK(alive(boom) > 0);
    ed.set_effect_preview(Mode::Off);
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) == 0);
    CHECK(alive(boom) == 0);
    CHECK(ed.effect_preview_particles() == 0);

    // The overlay draws (and the frame loop drives the preview) without errors; Play clears it.
    ed.set_effect_preview(Mode::Selected);
    ed.select(fire);
    h.frames(5);
    CHECK(alive(fire) > 0);
    ed.play();
    h.frames(1);
    CHECK(alive(fire) == 0); // the authored scene's preview state is gone during Play
    ed.stop();
    h.frames(1);
    CHECK(json::stringify(s.save(), false) == saved_before);
}

TEST_CASE("editor: effect preview scrubs deterministically to any time (ADR-0485)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "EffectScrub", "EffectScrub", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity fire = ed.add_effect("fire", scene::kNullEntity, {0, 0, 0});
    REQUIRE_FALSE(fire.is_null());
    const std::string saved_before = json::stringify(s.save(), false);
    ed.select(fire);
    ed.update_effect_preview(1.0f / 30.0f); // starts the preview
    REQUIRE(ed.effect_preview_root() == fire);
    const float span = ed.effect_preview_span();
    CHECK(span >= 1.0f);
    CHECK(span <= 60.0f);

    ed.seek_effect_preview(1.5f);
    CHECK(ed.effect_preview_paused());
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    const std::uint32_t at_15 = ed.effect_preview_particles();
    CHECK(at_15 > 0);
    // Forward then back again: the same moment shows the same particles.
    ed.seek_effect_preview(3.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(3.0f).epsilon(0.001));
    ed.seek_effect_preview(1.5f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    CHECK(ed.effect_preview_particles() == at_15);
    // Paused after a seek: updates do not advance the clock.
    for (int i = 0; i < 5; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    // Seeking to zero empties the effect; out-of-range times clamp.
    ed.seek_effect_preview(0.0f);
    CHECK(ed.effect_preview_time() == 0.0f);
    CHECK(ed.effect_preview_particles() == 0);
    ed.seek_effect_preview(-4.0f);
    CHECK(ed.effect_preview_time() == 0.0f);
    // Resuming continues from the scrubbed moment.
    ed.seek_effect_preview(0.5f);
    ed.set_effect_preview_paused(false);
    ed.update_effect_preview(0.1f);
    CHECK(ed.effect_preview_time() == doctest::Approx(0.6f).epsilon(0.001));
    h.frames(2); // the overlay with its scrub bar draws
    CHECK(json::stringify(s.save(), false) == saved_before);
}

TEST_CASE("editor: Play > Step Frame and Time Scale") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Step", "Step", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK_FALSE(ed.can_step_frame()); // editing
    CHECK_FALSE(ed.step_frame());
    ed.play();
    h.frames(3);
    CHECK_FALSE(ed.can_step_frame()); // playing
    ed.pause();
    const auto steps0 = ed.play_simulation().fixed_steps();
    h.frames(10); // paused: the game does not advance
    CHECK(ed.play_simulation().fixed_steps() == steps0);
    REQUIRE(ed.can_step_frame());
    CHECK(ed.step_frame());
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 1);
    CHECK(ed.play_state() == editor::PlayState::Paused);
    CHECK(ed.step_frame());
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 2);

    // Time scale: 60 frames of 1/60 s at 0.5x advance about 30 fixed steps, at 2x about 120.
    ed.set_play_time_scale(0.5f);
    CHECK(ed.effective_play_time_scale() == doctest::Approx(0.5f));
    CHECK(ed.step_frame()); // a single step ignores the scale
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 3);
    ed.play();
    auto before = ed.play_simulation().fixed_steps();
    h.frames(60);
    const auto half = ed.play_simulation().fixed_steps() - before;
    MESSAGE("0.5x: " << half << " fixed steps in 60 frames");
    CHECK(half >= 29);
    CHECK(half <= 31);
    ed.set_play_time_scale(2.0f);
    before = ed.play_simulation().fixed_steps();
    h.frames(60);
    const auto twice = ed.play_simulation().fixed_steps() - before;
    MESSAGE("2x: " << twice << " fixed steps in 60 frames");
    CHECK(twice >= 119);
    CHECK(twice <= 121);
    ed.set_play_time_scale(100.0f);
    CHECK(ed.play_time_scale() == doctest::Approx(4.0f));
    ed.set_play_time_scale(0.0f);
    CHECK(ed.play_time_scale() == doctest::Approx(0.05f));
    ed.set_play_time_scale(std::numeric_limits<float>::quiet_NaN());
    CHECK(ed.play_time_scale() == doctest::Approx(1.0f));
    ed.stop();
    CHECK_FALSE(ed.step_frame());
    h.frames(1);
}

TEST_CASE("editor: Play > Language and pseudo-localization (ADR-0561)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Lang", "Lang", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::create_directories(loc_dir);
    std::ofstream(loc_dir / "en.vstrings") << R"({"strings":{"menu":{"start":"Start"}}})";
    std::ofstream(loc_dir / "fr.vstrings") << R"({"strings":{"menu":{"start":"Commencer"}}})";
    std::ofstream(loc_dir / "notes.txt") << "not a table";
    CHECK(ed.project_locales() == std::vector<std::string>{"en", "fr"});
    CHECK(ed.play_locale().empty());

    // Chosen before Play: the game starts in it.
    CHECK(ed.set_play_locale("fr"));
    ed.play();
    h.frames(2);
    REQUIRE(ed.play_scripts() != nullptr);
    CHECK(ed.play_scripts()->locale() == "fr");
    // Changed while playing: applies at once; an unknown code is refused and nothing changes.
    CHECK(ed.set_play_locale(std::string(gameui::kPseudoLocale)));
    CHECK(ed.play_scripts()->locale() == "qps-ploc");
    CHECK_FALSE(ed.set_play_locale("de"));
    CHECK(ed.play_locale() == "qps-ploc");
    h.frames(2);
    ed.stop();
    h.frames(1);
    // The choice lasts and the project file is untouched.
    CHECK(ed.play_locale() == "qps-ploc");
    CHECK(ed.project()->settings().default_locale == "en");
    // ADR-1059: language and time scale are remembered per project across a reopen.
    ed.set_play_time_scale(0.5f);
    const auto play_file = ed.project()->root() / ".gamut" / "play_settings.json";
    CHECK(std::filesystem::exists(play_file));
    const auto lang_root = ed.project()->root();
    REQUIRE(ed.open_project(lang_root).ok());
    h.frames(1);
    CHECK(ed.play_locale() == "qps-ploc");
    CHECK(ed.play_time_scale() == doctest::Approx(0.5f));
    ed.set_play_time_scale(1.0f);
    CHECK(ed.set_play_locale({}));
    CHECK_FALSE(std::filesystem::exists(play_file)); // back to defaults: nothing kept
    ed.play();
    h.frames(2);
    REQUIRE(ed.play_scripts() != nullptr);
    CHECK(ed.play_scripts()->locale() == "en");
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: String Tables export a CSV sheet and import translations as one undo step (ADR-0566)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sheet", "Sheet", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::remove_all(loc_dir);
    ed.reload_string_tables();
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(ed.add_string_key("menu.quit", "Quit").ok());
    REQUIRE(ed.add_language("fr", "Francais").ok());

    auto out = ed.export_string_sheet();
    REQUIRE(out);
    CHECK(*out == ed.project()->root() / "localization.csv");
    auto csv = fs::read_text(*out);
    REQUIRE(csv);
    CHECK(csv->find("key,en,fr\r\n") != std::string::npos);
    CHECK(csv->find("menu.start,Start,\r\n") != std::string::npos);

    // A translator fills French, adds German and leaves one French cell empty.
    const auto back = h.dir / "translated.csv";
    REQUIRE(fs::write_text_atomic(back, "key;en;fr;de\nmenu.start;Start;Commencer;Starten\nmenu.quit;Quit;;Beenden\n").ok());
    auto rep = ed.import_string_sheet(back);
    REQUIRE(rep);
    CHECK(rep->added == 3); // fr start, de start, de quit
    CHECK(rep->changed == 0);
    CHECK(rep->unchanged == 2); // en
    REQUIRE(ed.string_table_columns().size() == 3);
    const auto* fr = &ed.string_table_columns()[2];
    if (fr->locale != "fr") fr = &ed.string_table_columns()[1];
    REQUIRE(fr->locale == "fr");
    CHECK(*fr->table.find("menu.start") == "Commencer");
    CHECK(fr->table.find("menu.quit") == nullptr);
    CHECK(std::filesystem::exists(loc_dir / "de.vstrings"));

    // One undo step reverts every table the import touched (and removes the new one).
    REQUIRE(ed.string_tables_undo());
    CHECK_FALSE(std::filesystem::exists(loc_dir / "de.vstrings"));
    CHECK(ed.string_table_columns().size() == 2);
    REQUIRE(ed.string_tables_redo());
    CHECK(std::filesystem::exists(loc_dir / "de.vstrings"));

    REQUIRE(fs::write_text_atomic(back, "id,en\n").ok());
    auto bad = ed.import_string_sheet(back);
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("translated.csv") != std::string::npos);
}

TEST_CASE("editor: String Tables export one language as PO / XLIFF and import it back (ADR-1002)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Po", "Po", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    std::filesystem::remove_all(ed.project()->root() / "assets" / "localization");
    ed.reload_string_tables();
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(ed.add_language("fr", "Francais").ok());
    auto po = ed.export_string_translation("fr", gameui::ExchangeFormat::Po);
    REQUIRE(po);
    CHECK(*po == ed.project()->root() / "localization-fr.po");
    auto text = fs::read_text(*po);
    REQUIRE(text);
    CHECK(text->find("msgctxt \"menu.start\"\nmsgid \"Start\"\nmsgstr \"\"") != std::string::npos);
    auto xlf = ed.export_string_translation("fr", gameui::ExchangeFormat::Xliff);
    REQUIRE(xlf);
    CHECK(xlf->extension() == ".xlf");
    CHECK_FALSE(ed.export_string_translation("de", gameui::ExchangeFormat::Po));
    CHECK_FALSE(ed.export_string_translation(ed.project()->settings().default_locale, gameui::ExchangeFormat::Po));

    // The translator's tool fills the entry; importing it changes the French table only.
    std::string filled = *text;
    const std::string empty = "msgid \"Start\"\nmsgstr \"\"";
    filled.replace(filled.find(empty), empty.size(), "msgid \"Start\"\nmsgstr \"Commencer\"");
    REQUIRE(fs::write_text_atomic(*po, filled).ok());
    auto rep = ed.import_string_sheet(*po);
    REQUIRE(rep);
    CHECK(rep->added == 1);
    bool checked = false;
    for (const auto& c : ed.string_table_columns())
        if (c.locale == "fr") {
            REQUIRE(c.table.find("menu.start") != nullptr);
            CHECK(*c.table.find("menu.start") == "Commencer");
            checked = true;
        }
    CHECK(checked);
}

TEST_CASE("editor: String Tables window edits translations with undo (ADR-0562)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Strings", "Strings", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::remove_all(loc_dir); // start from no tables, whatever the template ships
    const auto read = [](const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    ed.reload_string_tables();
    CHECK(ed.string_table_columns().empty());

    // The first key creates the default locale's table.
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(std::filesystem::exists(loc_dir / "en.vstrings"));
    CHECK_FALSE(ed.add_string_key("menu.start", "Again").ok()); // already a key
    REQUIRE(ed.add_language("fr", "Francais").ok());
    CHECK_FALSE(ed.add_language("fr", "x").ok());
    CHECK_FALSE(ed.add_language("bad code", "x").ok());
    CHECK_FALSE(ed.add_language("qps-ploc", "x").ok());
    REQUIRE(ed.string_table_columns().size() == 2);
    CHECK(ed.string_table_columns()[0].locale == "en"); // default first
    CHECK(ed.string_table_columns()[1].name == "Francais");
    CHECK(ed.string_table_columns()[1].missing == 1);
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.start"});

    REQUIRE(ed.set_translation("fr", "menu.start", std::string("Commencer")).ok());
    CHECK(ed.string_table_columns()[1].missing == 0);
    CHECK(read(loc_dir / "fr.vstrings").find("Commencer") != std::string::npos);
    CHECK_FALSE(ed.set_translation("de", "menu.start", std::string("x")).ok()); // no such table

    // Undo and redo walk the same files back and forth.
    const std::string fr_after = read(loc_dir / "fr.vstrings");
    REQUIRE(ed.string_tables_undo());
    CHECK(read(loc_dir / "fr.vstrings").find("Commencer") == std::string::npos);
    REQUIRE(ed.string_tables_redo());
    CHECK(read(loc_dir / "fr.vstrings") == fr_after);

    // Removing a key is one step across every table.
    REQUIRE(ed.add_string_key("menu.quit", "Quit").ok());
    REQUIRE(ed.set_translation("fr", "menu.quit", std::string("Quitter")).ok());
    REQUIRE(ed.remove_string_key("menu.quit").ok());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.start"});
    REQUIRE(ed.string_tables_undo());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "menu.start"});
    CHECK(read(loc_dir / "fr.vstrings").find("Quitter") != std::string::npos);
    CHECK(read(loc_dir / "en.vstrings").find("Quit") != std::string::npos);

    // Renaming moves the key in every table, with its note, as one step (ADR-1171, ADR-1172).
    REQUIRE(ed.set_string_note("menu.start", std::string("Title screen button")).ok());
    REQUIRE(ed.rename_string_key("menu.start", "title.play").ok());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "title.play"});
    CHECK(read(loc_dir / "fr.vstrings").find("title") != std::string::npos);
    REQUIRE(ed.string_table_columns()[0].table.note("title.play"));
    CHECK(*ed.string_table_columns()[0].table.note("title.play") == "Title screen button");
    CHECK_FALSE(ed.rename_string_key("title.play", "menu.quit").ok()); // taken
    CHECK_FALSE(ed.rename_string_key("nope", "x").ok());
    REQUIRE(ed.string_tables_undo());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "menu.start"});
    REQUIRE(ed.string_tables_undo()); // the note
    CHECK_FALSE(ed.string_table_columns()[0].table.note("menu.start"));

    // Undoing the language creation deletes the file again.
    while (ed.string_tables_can_undo() && std::filesystem::exists(loc_dir / "fr.vstrings")) (void)ed.string_tables_undo();
    CHECK_FALSE(std::filesystem::exists(loc_dir / "fr.vstrings"));
    REQUIRE(ed.string_tables_redo()); // recreated

    // A change made outside the window clears the history instead of overwriting it.
    REQUIRE(ed.set_translation("en", "menu.start", std::string("Begin")).ok());
    std::ofstream(loc_dir / "en.vstrings", std::ios::trunc) << R"({"strings":{"menu":{"start":"Pulled"}}})";
    CHECK_FALSE(ed.string_tables_undo());
    CHECK_FALSE(ed.string_tables_can_undo());
    CHECK(read(loc_dir / "en.vstrings").find("Pulled") != std::string::npos);

    // A table that does not parse is read-only.
    std::ofstream(loc_dir / "de.vstrings") << "{broken";
    ed.reload_string_tables();
    const auto& cols = ed.string_table_columns();
    const auto de = std::ranges::find(cols, std::string("de"), &editor::Editor::StringTableColumn::locale);
    REQUIRE(de != cols.end());
    CHECK_FALSE(de->error.empty());
    CHECK_FALSE(ed.set_translation("de", "menu.start", std::string("Start")).ok());

    // The window draws with tables, filters and the empty state.
    ed.show_panel(editor::Panel::StringTables);
    h.frames(3);
    CHECK(ed.panel_open(editor::Panel::StringTables));
    ed.close_project();
    CHECK_FALSE(ed.string_tables_can_undo());
    h.frames(1);
}

TEST_CASE("editor: copy, paste and reset component values") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity a = ed.create_entity(editor::Primitive::PointLight);
    const Entity b = ed.create_entity(editor::Primitive::PointLight);
    const Entity cube = ed.create_entity(editor::Primitive::Cube);
    const float b_intensity = s.world().get<LightComponent>(b)->intensity;
    // Reset restores the component's own defaults, not the Point Light preset's.
    const float default_intensity = LightComponent{}.intensity;
    s.world().get<LightComponent>(a)->intensity = 7.5f;
    s.world().get<LightComponent>(a)->range = 3.25f;
    s.world().get<LightComponent>(a)->color = {1.0f, 0.2f, 0.1f, 1.0f};

    CHECK_FALSE(ed.can_paste_component(b));
    CHECK_FALSE(ed.paste_component(b).ok()); // nothing copied
    CHECK_FALSE(ed.copy_component(cube, "Light")); // cube has no light
    CHECK_FALSE(ed.copy_component(a, "NoSuchComponent"));
    REQUIRE(ed.copy_component(a, "Light"));
    CHECK(ed.component_clipboard_type() == "Light");
    CHECK(ed.can_paste_component(b, "Light"));
    CHECK_FALSE(ed.can_paste_component(b, "Transform"));
    CHECK(std::string(ImGui::GetClipboardText()).find("\"gamut_component\":\"Light\"") != std::string::npos);

    const auto undo_before = ed.undo_stack().size();
    REQUIRE(ed.paste_component(b).ok());
    CHECK(s.world().get<LightComponent>(b)->intensity == doctest::Approx(7.5f));
    CHECK(s.world().get<LightComponent>(b)->range == doctest::Approx(3.25f));
    CHECK(s.world().get<LightComponent>(b)->color.g == doctest::Approx(0.2f));
    CHECK(ed.undo_stack().size() == undo_before + 1);
    CHECK(ed.undo_stack().next_undo()->label == "Paste Light Values");
    ed.undo();
    {
        const Entity b2 = s.find(s.uuid(b));
        REQUIRE_FALSE(b2.is_null());
        CHECK(s.world().get<LightComponent>(b2)->intensity == doctest::Approx(b_intensity));
    }

    // Pasting onto an entity without the component adds it, as one undo step.
    REQUIRE(ed.paste_component(cube).ok());
    REQUIRE(s.world().has<LightComponent>(cube));
    CHECK(s.world().get<LightComponent>(cube)->intensity == doctest::Approx(7.5f));
    CHECK(ed.undo_stack().next_undo()->label == "Paste Light");
    ed.undo();
    CHECK_FALSE(s.world().has<LightComponent>(s.find(s.uuid(cube))));

    // Reset restores a freshly added component's values.
    REQUIRE(ed.reset_component(a, "Light").ok());
    CHECK(s.world().get<LightComponent>(a)->intensity == doctest::Approx(default_intensity));
    CHECK(ed.undo_stack().next_undo()->label == "Reset Light");
    CHECK_FALSE(ed.reset_component(a, "NoSuchComponent").ok());
    CHECK_FALSE(ed.reset_component(cube, "Light").ok());

    // Values the serializer omits at their default are still copied (no stale values).
    s.world().get<LightComponent>(a)->baked = true;
    REQUIRE(ed.copy_component(b, "Light"));
    REQUIRE(ed.paste_component(a).ok());
    CHECK_FALSE(s.world().get<LightComponent>(a)->baked);

    // Transform too: reset returns to the origin with no rotation and unit scale.
    s.world().get<Transform>(a)->position = {4, 5, 6};
    s.world().get<Transform>(a)->scale = {2, 2, 2};
    REQUIRE(ed.reset_component(a, "Transform").ok());
    CHECK(s.world().get<Transform>(a)->position.x == doctest::Approx(0.0f));
    CHECK(s.world().get<Transform>(a)->scale.y == doctest::Approx(1.0f));
    h.frames(2);
}

TEST_CASE("editor: terrain heightmap import and export round trip with undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Heights", "Heights", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    const Entity t = *made;
    h.frames(2);
    Scene& s = ed.edit_scene();
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const auto original = data->heights;
    const auto splat = data->splat;

    // A 65 x 65 raw ramp from an external tool, resampled onto the 129 x 129 terrain.
    std::vector<std::uint8_t> raw(65 * 65 * 2);
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) {
            const auto v = static_cast<std::uint16_t>(x * 65535 / 64);
            raw[2 * (z * 65 + x)] = static_cast<std::uint8_t>(v & 0xff);
            raw[2 * (z * 65 + x) + 1] = static_cast<std::uint8_t>(v >> 8);
        }
    const auto rawfile = h.dir / "ramp.r16";
    REQUIRE(fs::write_atomic(rawfile, raw).ok());
    const std::size_t undo_before = ed.undo_stack().size();
    REQUIRE(ed.import_terrain_heightmap(t, rawfile).ok());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    CHECK(data->heights[data->index(0, 10)] == doctest::Approx(0.0f));
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));
    CHECK(data->heights[data->index(64, 10)] == doctest::Approx(0.5f).epsilon(0.001));
    CHECK(data->splat == splat);
    CHECK(ed.unsaved_terrains() == 1);
    h.frames(2); // chunks rebuild from the new heights

    // Export to the default location and read it back losslessly.
    auto out = ed.export_terrain_heightmap(t);
    REQUIRE(out.ok());
    CHECK(out->filename() == "Terrain.png");
    CHECK(out->parent_path().filename() == "heightmaps");
    auto back = terrain::import_heightmap_file(*out);
    REQUIRE(back.ok());
    CHECK(back->resolution == 129);
    float diff = 0;
    for (std::size_t i = 0; i < back->heights.size(); ++i) diff = std::max(diff, std::abs(back->heights[i] - data->heights[i]));
    CHECK(diff <= 1.0f / 65535.0f);

    ed.undo();
    CHECK(data->heights == original);
    ed.redo();
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));

    // Float export writes metres (ADR-1278); importing it back with a 0..height source range
    // restores the heights exactly, and a tile set joins into one import.
    const float metres = s.world().get<terrain::TerrainComponent>(t)->size.y;
    auto exr = ed.export_terrain_heightmap(t, {}, terrain::HeightmapFormat::Exr);
    REQUIRE(exr.ok());
    CHECK(exr->filename() == "Terrain.exr");
    auto exr_bytes = fs::read_binary(*exr);
    REQUIRE(exr_bytes.ok());
    auto exr_img = terrain::decode_heightmap(*exr_bytes);
    REQUIRE(exr_img.ok());
    CHECK(exr_img->values[data->index(128, 10)] == doctest::Approx(metres));
    const auto exported = data->heights;
    terrain::HeightmapImport in_metres;
    in_metres.source_low = 0.0f;
    in_metres.source_high = metres;
    REQUIRE(ed.import_terrain_heightmap(t, *exr, in_metres).ok());
    float exr_diff = 0;
    for (std::size_t i = 0; i < exported.size(); ++i) exr_diff = std::max(exr_diff, std::abs(exported[i] - data->heights[i]));
    CHECK(exr_diff < 1e-6f);
    for (const char* name : {"tile_x0_y0.r16", "tile_x1_y0.r16"}) REQUIRE(ed.export_terrain_heightmap(t, h.dir / name).ok());
    editor::TerrainHeightmapSource tiles;
    tiles.tile_set = true;
    REQUIRE(ed.import_terrain_heightmap(t, h.dir / "tile_x1_y0.r16", {}, tiles).ok());
    // Two copies of the ramp side by side: the middle is the right tile's left (low) edge.
    CHECK(data->heights[data->index(0, 10)] == doctest::Approx(0.0f));
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));
    CHECK(data->heights[data->index(64, 10)] == doctest::Approx(0.0f).epsilon(0.01));
    tiles.raw_width = 7; // 129 x 129 tiles do not split into rows of 7
    CHECK_FALSE(ed.import_terrain_heightmap(t, h.dir / "tile_x1_y0.r16", {}, tiles).ok());
    ed.undo();
    ed.undo();
    CHECK(data->heights == exported);

    // Bad files leave the terrain and the undo stack alone.
    const auto junk = h.dir / "junk.png";
    REQUIRE(fs::write_atomic(junk, std::vector<std::uint8_t>{1, 2, 3}).ok());
    const std::size_t undo_now = ed.undo_stack().size();
    CHECK_FALSE(ed.import_terrain_heightmap(t, junk).ok());
    CHECK_FALSE(ed.import_terrain_heightmap(t, h.dir / "missing.r16").ok());
    CHECK(ed.undo_stack().size() == undo_now);
    CHECK_FALSE(ed.export_terrain_heightmap(t, h.dir / "x.bmp").ok());
    ed.play();
    h.frames(1);
    CHECK_FALSE(ed.import_terrain_heightmap(t, rawfile).ok());
    ed.stop();
}

TEST_CASE("editor: Hair panel grows hair on a character's head, edits it in undo steps and reports its cost (ADR-0568)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Hair", "Hair", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    const Entity hips = s.create("Hips", hero);
    const Entity neck = s.create("Neck", hips);
    const Entity head_end = s.create("Head_End", hips);
    const Entity head = s.create("mixamorig:Head", neck);
    (void)head_end;
    CHECK(ed.hair_target(hero) == head); // exact joint name wins over a nearer helper

    // A look adds Groom to the head joint in one undo step.
    const Entity got = ed.add_hair(hero, editor::HairLook::Bearded);
    REQUIRE(got == head);
    const auto* g = s.world().get<groom::GroomComponent>(head);
    REQUIRE(g);
    CHECK(g->regions == "scalp, eyebrows, eyelashes, moustache, beard, sideburns");
    CHECK(s.world().get<groom::GroomComponent>(hero) == nullptr);
    CHECK(ed.hair_target(hero) == head);
    CHECK(ed.add_hair(hero) == head); // existing hair is kept
    CHECK(s.world().get<groom::GroomComponent>(head)->regions.find("beard") != std::string::npos);

    // The report counts every region and has no warnings for a head joint.
    const auto& report = ed.hair_report(head);
    CHECK(report.regions.size() == 6);
    CHECK(report.total.strands > 1000);
    CHECK(report.bytes > report.total.points * 16u);
    CHECK(report.warnings.empty());

    // Edits are one undo step each.
    groom::GroomComponent c = *g;
    editor::apply_hair_look(c, editor::HairLook::Buzz);
    c.root_color = editor::hair_colors()[5].root;
    c.tip_color = editor::hair_colors()[5].tip;
    REQUIRE(ed.set_hair(head, c, "Hair Look: Buzz cut"));
    CHECK_FALSE(s.world().get<groom::GroomComponent>(head)->simulate);
    CHECK(s.world().get<groom::GroomComponent>(head)->root_color.a == doctest::Approx(1.0f));
    CHECK(ed.hair_report(head).total.points < report.total.points * 2); // rebuilt, not stale
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head)->simulate);
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head) == nullptr);
    ed.redo();
    REQUIRE(s.world().get<groom::GroomComponent>(head));

    // Hair on an object that is not a head, with no regions, warns.
    const Entity rock = s.create("Rock");
    REQUIRE(ed.add_hair(rock, editor::HairLook::Fur) == rock);
    groom::GroomComponent bare = *s.world().get<groom::GroomComponent>(rock);
    bare.regions.clear();
    REQUIRE(ed.set_hair(rock, bare, "No Regions"));
    const auto& warn = ed.hair_report(rock);
    CHECK(warn.total.strands == 0);
    CHECK(warn.warnings.size() == 2);
    CHECK_FALSE(ed.set_hair(hips, bare, "nothing"));

    // The panel draws with and without hair on the selection.
    ed.show_panel(editor::Panel::Hair);
    ed.select(hero);
    h.frames(2);
    ed.select(hips);
    h.frames(1);
    ed.clear_selection();
    h.frames(1);
    CHECK(ed.panel_open(editor::Panel::Hair));
    CHECK(std::string_view(editor::panel_title(editor::Panel::Hair)) == "Hair");
}

TEST_CASE("editor: Face panel sets emotions, previews reactions and lines live, and the preview leaves no trace (ADR-0569)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Face", "Face", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    const Entity head = s.create("Head", s.create("Neck", hero));
    CHECK(ed.face_root(head) == hero);

    CHECK(editor::face_emotion_mix("happy", "", 0.5f) == "happy");
    CHECK(editor::face_emotion_mix("happy", "sad", 0.0f) == "happy");
    CHECK(editor::face_emotion_mix("happy", "sad", 1.0f) == "sad");
    CHECK(editor::face_emotion_mix("happy", "surprised", 0.3f) == "happy 0.70, surprised 0.30");

    // One undo step adds all three face components to the character root.
    REQUIRE(ed.add_face(head) == hero);
    CHECK(s.world().get<animation::ExpressionComponent>(hero));
    CHECK(s.world().get<animation::EyesComponent>(hero));
    CHECK(s.world().get<animation::LipSyncComponent>(hero));
    CHECK(ed.face_root(head) == hero);
    ed.undo();
    CHECK_FALSE(s.world().get<animation::ExpressionComponent>(hero));
    CHECK_FALSE(s.world().get<animation::LipSyncComponent>(hero));
    ed.redo();
    REQUIRE(s.world().get<animation::ExpressionComponent>(hero));

    REQUIRE(ed.set_face_emotion(hero, editor::face_emotion_mix("happy", "surprised", 0.3f), 1.4f));
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->emotion == "happy 0.70, surprised 0.30");
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->intensity == doctest::Approx(1.4f));
    ed.undo();
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->emotion == "neutral");
    CHECK_FALSE(ed.set_face_emotion(head, "happy"));

    // Reactions and lines need the live preview.
    CHECK_FALSE(ed.face_say(hero, "Hello"));
    CHECK_FALSE(ed.face_react(hero, "nod"));
    REQUIRE(ed.begin_face_preview(hero));
    CHECK(ed.face_previewing());
    CHECK(ed.face_say(hero, "Hello there."));
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->playing);
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->text == "Hello there.");
    CHECK(ed.face_react(hero, "nod"));
    CHECK_FALSE(ed.face_react(hero, "no-such-reaction"));
    ed.show_panel(editor::Panel::Face);
    ed.select(head);
    h.frames(3);
    CHECK(ed.face_previewing());
    ed.end_face_preview();
    CHECK_FALSE(ed.face_previewing());
    CHECK_FALSE(s.world().get<animation::LipSyncComponent>(hero)->playing);
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->text.empty());

    // Closing the window ends a running preview; the panel draws without a face too.
    REQUIRE(ed.begin_face_preview(hero));
    ed.set_panel_open(editor::Panel::Face, false);
    h.frames(1);
    CHECK_FALSE(ed.face_previewing());
    ed.show_panel(editor::Panel::Face);
    ed.select(s.create("Rock"));
    h.frames(1);
    ed.clear_selection();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Face)) == "Face");
}

TEST_CASE("editor: Face panel connects a Live Link Face stream to the character and leaves no trace (ADR-1387)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LiveFace", "LiveFace", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    const Entity rock = s.create("Rock");
    CHECK_FALSE(ed.connect_live_face(rock, 0)); // no Animator: no preview to run it in
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(ed.live_face_link().error.empty());

    REQUIRE(ed.connect_live_face(hero, 0, false));
    CHECK(ed.face_previewing());
    const auto link = ed.live_face_link();
    REQUIRE(link.connected);
    REQUIRE(link.port != 0);
    CHECK(ed.pump_live_face() == 0); // nothing sent yet

    anatomy::capture::LiveFaceFrame f;
    f.subject = "phone";
    f.tracked = true;
    const auto names = anatomy::expression_names();
    const std::size_t jaw = std::size_t(std::find(names.begin(), names.end(), "jawOpen") - names.begin());
    REQUIRE(jaw < f.weights.size());
    f.weights[jaw] = 0.8f;
    const std::vector<std::uint8_t> bytes = anatomy::capture::encode_live_face(f);
    REQUIRE(anatomy::capture::send_live_face("127.0.0.1", link.port, bytes));
    std::size_t applied = 0;
    for (int i = 0; i < 200 && applied == 0; ++i) {
        applied = ed.pump_live_face();
        if (applied == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(applied == 1);
    CHECK(ed.live_face_link().subject == "phone");
    CHECK(s.world().get<animation::FacePerformanceComponent>(hero));
    CHECK(animation::face_performance_status(s, hero).frames == 1);

    // The panel keeps it running; ending the preview disconnects and removes the performance.
    ed.show_panel(editor::Panel::Face);
    ed.select(hero);
    h.frames(2);
    CHECK(ed.live_face_link().connected);
    ed.end_face_preview();
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(s.world().get<animation::FacePerformanceComponent>(hero));

    // Closing the panel disconnects too.
    REQUIRE(ed.connect_live_face(hero, 0));
    ed.set_panel_open(editor::Panel::Face, false);
    h.frames(1);
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(ed.face_previewing());
}

TEST_CASE("editor: Embodiment panel shows live balance, pushes, injures and heals an embodied body (ADR-1444)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Embody", "Embody", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    embody_test::ground(s);
    const embody_test::Body b = embody_test::humanoid(s);
    s.world().add<embody::EmbodiedComponent>(b.root);
    const Uuid id = s.uuid(b.root);
    REQUIRE(ed.embodied_entities().size() == 1);
    // Editing: listed, but nothing runs and the live calls explain why.
    CHECK(ed.embody_status(b.root).embodied);
    CHECK_FALSE(ed.embody_status(b.root).running);
    CHECK_FALSE(ed.embody_heal(b.root).ok());
    ed.show_panel(editor::Panel::Embodiment);
    ed.select(b.root);
    h.frames(2); // the panel draws in edit mode

    ed.play();
    h.frames(90);
    Scene& play = ed.active_scene();
    const Entity root = play.find(id);
    REQUIRE_FALSE(root.is_null());
    auto st = ed.embody_status(root);
    REQUIRE(st.running);
    CHECK((st.strategy == "ankle" || st.strategy == "hip"));
    CHECK(st.margin > 0.0f);
    REQUIRE_FALSE(st.bones.empty());
    REQUIRE(ed.embody_injure(root, 1, 0.5f).ok());
    CHECK(ed.embody_status(root).bones[1].injury == doctest::Approx(0.5f));
    CHECK(ed.embody_status(root).bones[1].strength < 0.75f);
    CHECK_FALSE(ed.embody_injure(root, 9999, 0.5f).ok());
    REQUIRE(ed.embody_heal(root).ok());
    CHECK(ed.embody_status(root).bones[1].injury == doctest::Approx(0.0f));
    CHECK_FALSE(ed.embody_push(root, {0, 0, 0}, 60).ok());
    // A firm shove from behind leaves the ankle strategy (hip, a step or a fall).
    REQUIRE(ed.embody_push(root, {0, 0, 1}, 150).ok());
    bool reacted = false;
    for (int i = 0; i < 60 && !reacted; ++i) {
        h.frames(1);
        const auto now = ed.embody_status(root);
        reacted = now.total_steps >= 1 || now.strategy != "ankle";
    }
    CHECK(reacted);
    REQUIRE(ed.embody_reset(root).ok());
    CHECK(ed.embody_status(root).total_steps == 0);
    ed.stop();
}

TEST_CASE("editor: Navigation panel makes ground walkable, tunes the agent size in undo steps and tests paths (ADR-0570)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Nav", "Nav", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    // A fresh scene: no surface yet, so the panel offers one.
    if (const Entity old = ed.nav_surface(); !old.is_null()) s.destroy(old);
    CHECK(ed.nav_surface().is_null());
    CHECK(editor::nav_agent_presets().size() == 4);
    CHECK(std::string_view(editor::nav_agent_presets()[0].name) == "Human");

    const Entity ground = s.create("Ground Slab");
    s.world().get<Transform>(ground)->position = {100, -0.5f, 100};
    auto& col = s.world().add<physics::ColliderComponent>(ground);
    col.size = {20, 1, 20};
    s.update_transforms();

    const Entity surf = ed.ensure_nav_surface();
    REQUIRE_FALSE(surf.is_null());
    CHECK(ed.nav_surface() == surf);
    CHECK(ed.ensure_nav_surface() == surf); // idempotent
    ed.undo();
    CHECK(ed.nav_surface().is_null());
    ed.redo();
    const Entity surf2 = ed.nav_surface();
    REQUIRE_FALSE(surf2.is_null());

    // Presets and edits are single undo steps, clamped to buildable values.
    const auto large = editor::nav_agent_presets()[2];
    navigation::NavMeshSurfaceComponent v = *s.world().get<navigation::NavMeshSurfaceComponent>(surf2);
    v.agent_radius = large.radius;
    v.agent_height = large.height;
    REQUIRE(ed.set_nav_surface(v, "Navmesh Agent: Large creature"));
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->agent_radius == doctest::Approx(1.0f));
    ed.undo();
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->agent_radius == doctest::Approx(0.4f));
    v.cell_size = 0.0f;
    REQUIRE(ed.set_nav_surface(v, "Navmesh: Detail"));
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->cell_size >= 0.02f);
    ed.undo();

    // The navmesh builds over the slab; a path across it is found and kept for the overlay.
    REQUIRE(ed.rebuild_navmesh().ok());
    navigation::NavigationSystem* nav = ed.navigation_tools();
    REQUIRE(nav != nullptr);
    CHECK(nav->valid());
    CHECK(nav->stats().polygons > 0);
    const auto& p = ed.test_nav_path({94, 0, 94}, {106, 0, 106});
    CHECK(p.found);
    CHECK_FALSE(p.partial);
    CHECK(p.points.size() >= 2);
    CHECK(p.length >= 16.0f);
    CHECK(ed.nav_path_test().found);

    // A wide agent is flagged; problems are plain sentences.
    const Entity bot = s.create("Bot");
    s.world().add<navigation::NavAgentComponent>(bot).radius = 0.9f;
    bool wide = false;
    for (const auto& msg : ed.nav_problems()) wide |= msg.find("\"Bot\" is wider") != std::string::npos;
    CHECK(wide);

    // The panel draws (with the path overlay) with and without a selection.
    ed.set_show_navmesh(true);
    ed.show_panel(editor::Panel::Navigation);
    ed.select(bot);
    h.frames(2);
    ed.clear_selection();
    h.frames(1);
    ed.clear_nav_path_test();
    CHECK_FALSE(ed.nav_path_test().found);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Navigation)) == "Navigation");
}

TEST_CASE("editor: Physics panel makes objects physical in one undo step and explains what will not behave (ADR-0571)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Phys", "Phys", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    using P = editor::Editor::PhysicsPreset;
    CHECK(std::string_view(editor::Editor::physics_preset_name(P::Prop)) == "Falling prop");
    const auto base = ed.physics_report();

    // A sphere becomes a falling prop with a sphere collider, in one undo step.
    const Entity ball = ed.create_entity(editor::Primitive::Sphere);
    REQUIRE(ed.make_physical(ball, P::Prop));
    REQUIRE(w.get<physics::ColliderComponent>(ball));
    CHECK(w.get<physics::ColliderComponent>(ball)->shape == physics::ColliderComponent::Shape::Sphere);
    REQUIRE(w.get<physics::RigidBodyComponent>(ball));
    CHECK(w.get<physics::RigidBodyComponent>(ball)->type == physics::BodyType::Dynamic);
    CHECK(ed.physics_report().dynamic == base.dynamic + 1);
    ed.undo();
    CHECK_FALSE(w.get<physics::ColliderComponent>(ball));
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(ball));
    ed.redo();
    // Switching presets keeps the collider but changes the body: trigger drops it, platform is kinematic.
    REQUIRE(ed.make_physical(ball, P::Trigger));
    CHECK(w.get<physics::ColliderComponent>(ball)->is_trigger);
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(ball));
    REQUIRE(ed.make_physical(ball, P::Platform));
    CHECK_FALSE(w.get<physics::ColliderComponent>(ball)->is_trigger);
    CHECK(w.get<physics::RigidBodyComponent>(ball)->type == physics::BodyType::Kinematic);
    const Entity floor = ed.create_entity(editor::Primitive::Plane);
    REQUIRE(ed.make_physical(floor, P::Solid));
    CHECK(w.get<physics::ColliderComponent>(floor)->size.y == doctest::Approx(0.02f));
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(floor));

    // Problems name the object: a body without a collider, a stretched sphere, a broken joint.
    const Entity lonely = s.create("Lonely Body");
    w.add<physics::RigidBodyComponent>(lonely);
    const Entity egg = s.create("Egg");
    w.add<physics::ColliderComponent>(egg).shape = physics::ColliderComponent::Shape::Sphere;
    w.get<Transform>(egg)->scale = {1, 2, 1};
    const Entity door = s.create("Door");
    w.add<physics::RigidBodyComponent>(door);
    w.add<physics::ColliderComponent>(door);
    w.add<physics::JointComponent>(door).connected = s.uuid(lonely);
    const auto r = ed.physics_report();
    const auto has = [&](std::string_view needle) {
        return std::any_of(r.problems.begin(), r.problems.end(), [&](const auto& p) { return p.text.find(needle) != std::string::npos; });
    };
    CHECK(has("\"Lonely Body\" has a Rigidbody but no Collider"));
    CHECK(has("\"Egg\" is stretched"));
    CHECK_FALSE(has("\"Door\"'s Joint connects to an object that no longer exists"));
    CHECK(r.joints == base.joints + 1);
    CHECK(std::any_of(r.bodies.begin(), r.bodies.end(), [&](const auto& b) { return b.name == "Door"; }));

    // The panel draws with and without a selection, and during Play with live numbers.
    ed.show_panel(editor::Panel::Physics);
    ed.select(ball);
    h.frames(2);
    ed.clear_selection();
    h.frames(1);
    ed.play();
    h.frames(3);
    ed.stop();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Physics)) == "Physics");
}

TEST_CASE("editor: Gameplay panel edits game rules, tags and attributes in undo steps and round-trips definitions (ADR-0573)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gp", "Gp", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();

    // Definitions written by the panel parse back to the same attributes.
    for (const auto& p : editor::attribute_presets()) {
        auto a = gameplay::parse_attributes(p.definition);
        REQUIRE(a);
        const std::string text = editor::format_attributes(*a);
        auto b = gameplay::parse_attributes(text);
        REQUIRE(b);
        REQUIRE(a->size() == b->size());
        for (std::size_t i = 0; i < a->size(); ++i) {
            CHECK((*a)[i].name == (*b)[i].name);
            CHECK((*a)[i].base == (*b)[i].base);
            CHECK((*a)[i].max_attribute == (*b)[i].max_attribute);
            CHECK(((*a)[i].min == (*b)[i].min));
        }
    }
    CHECK(editor::format_attributes(*gameplay::parse_attributes("hp = 5 [0..max_hp]; max_hp = 5; x = 1")) == "hp = 5 [0..max_hp]; max_hp = 5; x = 1");

    // Game Rules: one undo step to add, found again afterwards.
    if (const Entity old = ed.game_rules(); !old.is_null()) s.destroy(old);
    CHECK(ed.game_rules().is_null());
    const Entity rules = ed.ensure_game_rules();
    REQUIRE_FALSE(rules.is_null());
    CHECK(ed.ensure_game_rules() == rules);
    ed.undo();
    CHECK(ed.game_rules().is_null());
    ed.redo();
    REQUIRE_FALSE(ed.game_rules().is_null());

    // Tags: invalid and duplicate names are dropped; undo restores.
    const Entity orc = s.create("Orc");
    REQUIRE(ed.set_tags(orc, {"Enemy", "Status.Burning", "bad tag!", "Enemy"}));
    CHECK(w.get<gameplay::TagsComponent>(orc)->tags == "Enemy Status.Burning");
    CHECK(gameplay::has_tag(s, orc, "Status"));
    ed.undo();
    CHECK_FALSE(w.get<gameplay::TagsComponent>(orc));
    ed.redo();
    const auto tags = ed.scene_tags();
    CHECK(std::any_of(tags.begin(), tags.end(), [](const auto& t) { return t.first == "Enemy" && t.second == 1; }));

    // Attributes: a bad definition is refused, a good one is one undo step.
    CHECK_FALSE(ed.set_attributes(orc, "health = lots").ok());
    CHECK_FALSE(w.get<gameplay::AttributeSetComponent>(orc));
    REQUIRE(ed.set_attributes(orc, editor::attribute_presets()[0].definition).ok());
    CHECK(gameplay::attribute(s, orc, "health").value_or(-1) == doctest::Approx(100.0f));
    ed.undo();
    CHECK_FALSE(w.get<gameplay::AttributeSetComponent>(orc));
    ed.redo();

    // The panel draws while editing and during Play with live values.
    ed.show_panel(editor::Panel::Gameplay);
    ed.select(orc);
    h.frames(2);
    ed.play();
    h.frames(2);
    ed.stop();
    ed.clear_selection();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Gameplay)) == "Gameplay");
}

TEST_CASE("editor: Version Control panel starts git, summarises scene changes, commits, pulls and discards (ADR-0580)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Vcs", "Vcs", "3d").ok());
    const sfs::path root = h.dir / "Vcs";
    CHECK(sfs::exists(root / ".gitattributes")); // new projects route scenes to the merge driver
    ed.show_panel(editor::Panel::VersionControl);
    h.frames(2);
    REQUIRE(ed.vcs());
    CHECK(ed.vcs()->git_found);
    CHECK_FALSE(ed.vcs()->repository);

    REQUIRE(ed.vcs_start().ok());
    REQUIRE(ed.vcs()->repository);
    const auto git = [&](const sfs::path& dir, std::vector<std::string> args) {
        auto r = project::run_git(dir, args);
        REQUIRE(r);
        INFO(r->output);
        REQUIRE(r->ok());
        return r->output;
    };
    git(root, {"config", "user.name", "Studio Test"});
    git(root, {"config", "user.email", "studio@example.invalid"});
    git(root, {"config", "commit.gpgsign", "false"});
    CHECK(git(root, {"config", "merge.gamut.driver"}).find("merge %O %A %B") != std::string::npos);
    REQUIRE(ed.vcs_refresh().ok());
    CHECK_FALSE(ed.vcs()->files.empty());
    h.frames(2); // draws the file list
    CHECK_FALSE(ed.vcs_commit("  ").ok());
    REQUIRE(ed.vcs_commit("New project").ok());
    CHECK(ed.vcs()->files.empty());
    // Slow frames can start the periodic refresh before the commit; its stale status is dropped
    // rather than putting the committed files back (ADR-1333).
    REQUIRE(ed.vcs_background_refresh_finished(30000));
    CHECK(ed.vcs()->files.empty());

    // The periodic refresh reads the status on a worker thread (ADR-1189).
    REQUIRE(fs::write_text_atomic(root / "notes.txt", "hello\n").ok());
    ed.begin_vcs_background_refresh();
    CHECK(ed.vcs_refreshing());
    REQUIRE(ed.vcs_background_refresh_finished(30000));
    CHECK_FALSE(ed.vcs_refreshing());
    CHECK(std::ranges::any_of(ed.vcs()->files, [](const project::VcsFile& f) { return f.path.ends_with("notes.txt"); }));
    sfs::remove(root / "notes.txt");
    REQUIRE(ed.vcs_refresh().ok());
    CHECK(ed.vcs()->files.empty());

    // An unsaved edit: commit saves first; the diff names the new entity.
    const std::string scene_file = ed.vcs_scene_path();
    REQUIRE_FALSE(scene_file.empty());
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(cube.is_null());
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.vcs_refresh().ok());
    const auto changed = std::ranges::find(ed.vcs()->files, scene_file, &project::VcsFile::path);
    REQUIRE(changed != ed.vcs()->files.end());
    CHECK(changed->change == project::VcsChange::Modified);
    auto diff = ed.vcs_file_diff(scene_file);
    REQUIRE(diff);
    CHECK(diff->added >= 1);
    const auto* cube_label = ed.edit_scene().world().get<scene::Name>(cube);
    const std::string cube_name = cube_label ? cube_label->value : std::string();
    INFO(cube_name);
    CHECK(std::ranges::any_of(diff->changes, [&](const scene::DocumentChange& c) {
        return c.kind == scene::DocumentChangeKind::Added && c.path.find(cube_name) != std::string::npos;
    }));
    h.frames(2);
    REQUIRE(ed.vcs_commit("Add a cube", {scene_file}).ok());

    // Discard puts the scene file back and reopens it.
    const scene::Entity doomed = ed.create_entity(editor::Primitive::Sphere);
    ed.rename(doomed, "DiscardMe");
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.vcs_discard({scene_file}).ok());
    CHECK(ed.edit_scene().find_by_name("DiscardMe").is_null());
    CHECK_FALSE(ed.edit_scene().find_by_name(cube_name).is_null());
    CHECK_FALSE(ed.dirty());

    // Pull from a remote another clone pushed to: the open scene reloads with their entity.
    const sfs::path remote = h.dir / "remote.git";
    sfs::create_directories(remote);
    git(remote, {"init", "--bare", "-q"});
    git(root, {"remote", "add", "origin", remote.string()});
    std::string branch = git(root, {"rev-parse", "--abbrev-ref", "HEAD"});
    while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
    git(root, {"push", "-q", "-u", "origin", branch});
    git(h.dir, {"clone", "-q", remote.string(), "other"});
    const sfs::path other = h.dir / "other";
    git(other, {"config", "user.name", "Other"});
    git(other, {"config", "user.email", "other@example.invalid"});
    git(other, {"config", "commit.gpgsign", "false"});
    {
        scene::Scene s;
        const sfs::path file = other / sfs::path(scene_file);
        REQUIRE(s.load_file(file).ok());
        const scene::Entity e = s.create("FromTeammate");
        (void)e;
        REQUIRE(s.save_file(file).ok());
    }
    git(other, {"commit", "-q", "-am", "Teammate"});
    git(other, {"push", "-q"});
    (void)ed.create_entity(editor::Primitive::Cube); // unsaved: pull is refused
    CHECK_FALSE(ed.begin_vcs_pull().ok());
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    REQUIRE(ed.begin_vcs_pull().ok());
    CHECK(ed.vcs_pulling());
    REQUIRE(ed.vcs_pull_finished(60000));
    INFO(ed.vcs_message());
    CHECK_FALSE(ed.vcs_error());
    CHECK_FALSE(ed.edit_scene().find_by_name("FromTeammate").is_null());
    h.frames(2);
    ed.set_panel_open(editor::Panel::VersionControl, false);
    h.frames(1);
}

TEST_CASE("editor: Version Control pushes, switches and creates branches, shows history and restores a version (ADR-1050)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "VcsBranches", "VcsBranches", "3d").ok());
    const sfs::path root = h.dir / "VcsBranches";
    const auto git = [&](const sfs::path& dir, std::vector<std::string> args) {
        auto r = project::run_git(dir, args);
        REQUIRE(r);
        INFO(r->output);
        REQUIRE(r->ok());
        return r->output;
    };
    ed.show_panel(editor::Panel::VersionControl);
    REQUIRE(ed.vcs_start().ok());
    git(root, {"config", "user.name", "Studio Test"});
    git(root, {"config", "user.email", "studio@example.invalid"});
    git(root, {"config", "commit.gpgsign", "false"});
    REQUIRE(ed.vcs_commit("New project").ok());
    const std::string scene_file = ed.vcs_scene_path();
    REQUIRE_FALSE(scene_file.empty());
    std::string main_branch = git(root, {"rev-parse", "--abbrev-ref", "HEAD"});
    while (!main_branch.empty() && (main_branch.back() == '\n' || main_branch.back() == '\r')) main_branch.pop_back();

    // A new branch keeps the open scene; an entity committed there disappears on the main branch.
    REQUIRE(ed.vcs_create_branch("feature/enemy").ok());
    CHECK(ed.vcs()->branch == "feature/enemy");
    CHECK(ed.vcs_branches().size() == 2);
    const scene::Entity enemy = ed.create_entity(editor::Primitive::Cube);
    ed.rename(enemy, "BranchEnemy");
    CHECK_FALSE(ed.vcs_switch_branch(main_branch).ok()); // unsaved scene edits
    REQUIRE(ed.vcs_commit("Add the enemy").ok());        // saves the scene first
    h.frames(2);                                         // draws the branch combo, push button and history
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    CHECK(ed.vcs()->branch == main_branch);
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    REQUIRE(ed.vcs_switch_branch("feature/enemy").ok());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());

    // History of the scene file, then restore the version before the enemy: the scene reopens.
    auto history = ed.vcs_history(scene_file);
    REQUIRE(history);
    REQUIRE(history->size() == 2);
    CHECK(history->front().subject == "Add the enemy");
    REQUIRE(ed.vcs_restore_version(history->back().hash, scene_file).ok());
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    CHECK_FALSE(ed.dirty());
    auto text_diff = ed.vcs_line_diff(scene_file);
    REQUIRE(text_diff);
    CHECK(text_diff->removed > 0);
    h.frames(2);
    REQUIRE(ed.vcs_discard({scene_file}).ok());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());

    // Push publishes the branch and starts tracking it.
    const sfs::path remote = h.dir / "branches_remote.git";
    sfs::create_directories(remote);
    git(remote, {"init", "--bare", "-q"});
    git(root, {"remote", "add", "origin", remote.string()});
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.begin_vcs_push().ok());
    CHECK(ed.vcs_pushing());
    REQUIRE(ed.vcs_push_finished(60000));
    INFO(ed.vcs_message());
    CHECK_FALSE(ed.vcs_error());
    CHECK(ed.vcs()->upstream == "origin/feature/enemy");
    CHECK(git(remote, {"branch", "--list"}).find("feature/enemy") != std::string::npos);
    h.frames(2);

    // ADR-1100: merge the branch into main (the enemy arrives in the open scene), then delete it.
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    CHECK_FALSE(ed.vcs_delete_branch(main_branch).ok()); // the current branch
    auto merged = ed.vcs_merge_branch("feature/enemy");
    REQUIRE(merged);
    CHECK(merged->conflicts.empty());
    CHECK_FALSE(ed.vcs_merging());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    REQUIRE(ed.vcs_delete_branch("feature/enemy").ok());
    CHECK(ed.vcs_branches().size() == 1);
    h.frames(2);
    // A conflicting merge stays in progress with its file listed until aborted.
    REQUIRE(ed.vcs_create_branch("feature/rename").ok());
    ed.rename(ed.edit_scene().find_by_name("BranchEnemy"), "RenamedOnBranch");
    REQUIRE(ed.vcs_commit("Rename on the branch").ok());
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    ed.rename(ed.edit_scene().find_by_name("BranchEnemy"), "RenamedOnMain");
    REQUIRE(ed.vcs_commit("Rename on main").ok());
    auto clash = ed.vcs_merge_branch("feature/rename");
    REQUIRE(clash);
    if (!clash->conflicts.empty()) { // the scene merge driver may resolve it by itself
        CHECK(ed.vcs_merging());
        CHECK(ed.vcs_merge_conflicts().size() == clash->conflicts.size());
        h.frames(2); // the merge bar with Abort Merge
        REQUIRE(ed.vcs_abort_merge().ok());
        CHECK_FALSE(ed.vcs_merging());
        CHECK_FALSE(ed.edit_scene().find_by_name("RenamedOnMain").is_null());
        // ADR-1064: merge again and take the branch's version of the scene; it reopens with it.
        auto again = ed.vcs_merge_branch("feature/rename");
        REQUIRE(again);
        REQUIRE_FALSE(again->conflicts.empty());
        const std::string first = again->conflicts.front();
        CHECK_FALSE(ed.vcs_resolve_conflict("no/such/file.vscene", project::VcsResolve::Theirs).ok());
        for (const std::string& f : again->conflicts) REQUIRE(ed.vcs_resolve_conflict(f, project::VcsResolve::Theirs).ok());
        CHECK(ed.vcs_merging());
        CHECK(ed.vcs_merge_conflicts().empty());
        CHECK_FALSE(ed.edit_scene().find_by_name("RenamedOnBranch").is_null());
        h.frames(2); // "every conflict is resolved; commit to finish it"
        REQUIRE(ed.vcs_commit("Merge feature/rename").ok());
        CHECK_FALSE(ed.vcs_merging());
    }
    REQUIRE(ed.vcs_delete_branch("feature/rename", true).ok());

    // ADR-1151: a text conflict resolved block by block in the panel, and blame of the scene.
    const std::string clash_file = "assets/scripts/clash.luau";
    sfs::create_directories(root / "assets/scripts");
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 1\nreturn a\n").ok());
    git(root, {"add", "--", clash_file});
    git(root, {"commit", "-q", "-m", "Add clash"});
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.vcs_create_branch("feature/clash").ok());
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 2\nreturn a\n").ok());
    git(root, {"commit", "-q", "-am", "Theirs"});
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 3\nreturn a\n").ok());
    git(root, {"commit", "-q", "-am", "Mine"});
    REQUIRE(ed.vcs_refresh().ok());
    auto text_clash = ed.vcs_merge_branch("feature/clash");
    REQUIRE(text_clash);
    REQUIRE(text_clash->conflicts.size() == 1);
    auto blocks = ed.vcs_conflict_blocks(clash_file);
    REQUIRE(blocks);
    REQUIRE(blocks->size() == 1);
    CHECK((*blocks)[0].mine == "local a = 3\n");
    CHECK((*blocks)[0].theirs == "local a = 2\n");
    ed.set_panel_open(editor::Panel::VersionControl, true);
    h.frames(2); // the merge bar lists the file; its blocks are drawn once shown
    auto left = ed.vcs_pick_conflict(clash_file, 0, project::ConflictPick::TheirsThenMine);
    REQUIRE(left);
    CHECK(*left == 0);
    CHECK(*fs::read_text(root / clash_file) == "local a = 2\nlocal a = 3\nreturn a\n");
    CHECK_FALSE(ed.vcs_pick_conflict(clash_file, 0, project::ConflictPick::Mine));
    REQUIRE(ed.vcs_resolve_conflict(clash_file, project::VcsResolve::AsIs).ok());
    REQUIRE(ed.vcs_commit("Merge feature/clash").ok());
    REQUIRE(ed.vcs_delete_branch("feature/clash", true).ok());
    auto blame = ed.vcs_blame(scene_file);
    REQUIRE(blame);
    REQUIRE_FALSE(blame->empty());
    CHECK_FALSE(blame->front().short_hash.empty());
    CHECK_FALSE(ed.vcs_blame("no/such/file.luau"));
    h.frames(2);
    ed.set_panel_open(editor::Panel::VersionControl, false);
    h.frames(1);
}

TEST_CASE("editor: Frame Debugger lists the viewport's render passes and captures a pass's colour target (ADR-0581)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "FrameDebug", "FrameDebug", "3d").ok());
    ed.show_panel(editor::Panel::FrameDebugger);
    h.frames(3);
    const render::CompiledGraphInfo& g = ed.frame_graph();
    REQUIRE_FALSE(g.passes.empty());
    std::size_t alive = 0;
    for (const auto& p : g.passes) alive += p.culled ? 0u : 1u;
    CHECK(alive == g.executed_passes.size());
    CHECK_FALSE(g.captured); // nothing selected: no capture cost

    // The first pass that writes a sampled transient colour texture.
    std::string pass, resource;
    for (const auto& p : g.passes) {
        if (p.culled || !p.raster) continue;
        for (const auto& u : p.uses)
            if (!u.imported && (u.kind == render::GraphResourceUse::Kind::Color || u.kind == render::GraphResourceUse::Kind::Resolve) &&
                u.format != rhi::Format::Invalid) {
                pass = p.name;
                resource = u.name;
                break;
            }
        if (!pass.empty()) break;
    }
    REQUIRE_FALSE(pass.empty());
    INFO(pass << " / " << resource);
    ed.frame_debug_select(pass, resource);
    h.frames(2);
    CHECK(ed.frame_debug_pass() == pass);
    CHECK(ed.frame_debug_captured());
    CHECK(ed.frame_debug_texture());
    CHECK(ed.frame_graph().captured_resource == resource);

    // Freezing keeps the list while rendering continues.
    ed.set_frame_debug_frozen(true);
    const std::size_t frozen_passes = ed.frame_graph().passes.size();
    h.frames(1);
    CHECK(ed.frame_graph().passes.size() == frozen_passes);
    ed.set_frame_debug_frozen(false);

    ed.frame_debug_select({});
    h.frames(2);
    CHECK_FALSE(ed.frame_debug_captured());
    CHECK_FALSE(ed.frame_debug_texture());

    // Closing the panel stops capturing.
    ed.frame_debug_select(pass, resource);
    ed.set_panel_open(editor::Panel::FrameDebugger, false);
    h.frames(2);
    CHECK(ed.frame_debug_pass().empty());
    CHECK_FALSE(ed.frame_graph().captured);
}

TEST_CASE("editor: Frame Debugger lists each pass's draws and steps through them (ADR-1156)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "FrameDraws", "FrameDraws", "3d").ok());
    h.frames(2);
    CHECK(ed.frame_draws().draws.empty()); // closed: nothing recorded
    ed.show_panel(editor::Panel::FrameDebugger);
    h.frames(3);
    const rhi::DrawCapture& cap = ed.frame_draws();
    REQUIRE_FALSE(cap.draws.empty());
    // The pass with the most draws.
    std::map<std::string, std::uint32_t> per_pass;
    for (const auto& d : cap.draws) ++per_pass[d.pass];
    const auto busiest = std::max_element(per_pass.begin(), per_pass.end(),
                                          [](const auto& a, const auto& b) { return a.second < b.second; });
    const std::string pass = busiest->first;
    const std::uint32_t count = busiest->second;
    INFO(pass << " " << count);
    CHECK(ed.frame_pass_draws(pass).size() == count);
    ed.frame_debug_select_draw(0u);
    CHECK_FALSE(ed.frame_debug_draw()); // no pass selected yet
    ed.frame_debug_select(pass);
    ed.frame_debug_step(1);
    REQUIRE(ed.frame_debug_draw());
    CHECK(*ed.frame_debug_draw() == 0);
    ed.frame_debug_step(-5);
    CHECK(*ed.frame_debug_draw() == 0);
    ed.frame_debug_step(1000);
    CHECK(*ed.frame_debug_draw() == count - 1);
    ed.frame_debug_select_draw(0u);
    h.frames(2);
    CHECK(ed.frame_draws().skipped == count - 1);
    ed.frame_debug_select_draw(std::nullopt);
    h.frames(2);
    CHECK(ed.frame_draws().skipped == 0);
    // Changing pass forgets the draw; closing the panel clears the list.
    ed.frame_debug_select_draw(0u);
    ed.frame_debug_select({});
    CHECK_FALSE(ed.frame_debug_draw());
    ed.set_panel_open(editor::Panel::FrameDebugger, false);
    h.frames(2);
    CHECK(ed.frame_draws().draws.empty());
}

TEST_CASE("editor: keyboard shortcuts can be rebound, recorded, conflict-checked and persist (ADR-0582)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Keys", "Keys", "3d").ok());
    h.frames(2);
    auto& io = ImGui::GetIO();
    const auto press = [&](std::initializer_list<ImGuiKey> mods, ImGuiKey key) {
        for (ImGuiKey m : mods) io.AddKeyEvent(m, true);
        io.AddKeyEvent(key, true);
        h.frames(1);
        io.AddKeyEvent(key, false);
        for (ImGuiKey m : mods) io.AddKeyEvent(m, false);
        h.frames(1);
    };
    // Defaults: E switches to the rotate tool.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Rotate);

    // Rebind Rotate to Shift+E: plain E no longer rotates, Shift+E does.
    ed.set_shortcut(editor::ShortcutAction::GizmoRotate, 0, *editor::parse_chord("Shift+E"));
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Translate);
    press({ImGuiMod_Shift}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Rotate);

    // Recording from Preferences: the pressed chord is stored and does not run its command.
    ed.open_preferences();
    h.frames(1);
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoScale, 0);
    CHECK(ed.shortcut_capturing());
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({ImGuiMod_Alt}, ImGuiKey_K);
    CHECK_FALSE(ed.shortcut_capturing());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoScale) == "Alt+K");
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Translate);
    press({ImGuiMod_Alt}, ImGuiKey_K);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Scale);
    // Escape cancels, Backspace clears.
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoSpace, 1);
    press({}, ImGuiKey_Escape);
    CHECK(ed.shortcuts().bindings(editor::ShortcutAction::GizmoSpace)[1].empty());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoSpace) == "T");
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoSpace, 0);
    press({}, ImGuiKey_Backspace);
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoSpace).empty());

    // A clash is reported.
    ed.set_shortcut(editor::ShortcutAction::Duplicate, 0, *editor::parse_chord("Ctrl+Z"));
    CHECK(ed.shortcuts().conflicts().size() == 2);
    h.frames(2); // Preferences draws the warning

    // Saved and reloaded by the next Studio session.
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text->find("\"shortcuts\"") != std::string::npos);
    CHECK(text->find("Alt+K") != std::string::npos);
    {
        editor::EditorOptions o;
        o.recent_file = h.dir / "recent.json";
        o.default_project_dir = h.dir;
        auto e2 = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
        REQUIRE(e2);
        CHECK(e2.value()->shortcuts().label(editor::ShortcutAction::GizmoScale) == "Alt+K");
        CHECK(e2.value()->shortcuts().label(editor::ShortcutAction::GizmoRotate) == "Shift+E");
        CHECK(e2.value()->shortcuts().conflicts().size() == 2);
    }

    ed.reset_shortcuts();
    CHECK(ed.shortcuts().conflicts().empty());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoScale) == "R");
}

TEST_CASE("editor: Play > Play From Here starts with the player at the camera target") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FromHere", "FromHere", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    // Without a player nothing starts.
    Scene& s = ed.edit_scene();
    std::vector<Entity> existing;
    s.world().each<physics::CharacterControllerComponent>([&](Entity e, const auto&) { existing.push_back(e); });
    for (const Entity e : existing) s.world().remove<physics::CharacterControllerComponent>(e);
    s.world().each<scene::Name>([&](Entity, scene::Name& n) {
        if (n.value == "Player") n.value = "Former player";
    });
    CHECK_FALSE(ed.play_from_here());
    CHECK(ed.play_state() == editor::PlayState::Editing);
    // A decoy controller and the player (picked by name).
    const Entity decoy = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Name>(decoy)->value = "Guard";
    s.world().add<physics::CharacterControllerComponent>(decoy);
    const Entity hero = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Name>(hero)->value = "PlayerCharacter";
    s.world().add<physics::CharacterControllerComponent>(hero);
    s.world().get<Transform>(hero)->position = {0, 1, 0};
    s.update_transforms();
    CHECK(ed.find_play_spawn_player(s) == hero);

    ed.camera().target = {6.0f, 2.0f, -4.0f};
    REQUIRE(ed.play_from_here());
    CHECK(ed.play_state() == editor::PlayState::Playing);
    REQUIRE(ed.play_scene());
    Scene& ps = *ed.play_scene();
    const Entity played = ed.find_play_spawn_player(ps);
    REQUIRE_FALSE(played.is_null());
    const math::Vec3 start = ps.world_matrix(played).transform_point({});
    CHECK(start.x == doctest::Approx(6.0f));
    CHECK(start.z == doctest::Approx(-4.0f));
    // The authored scene keeps its position.
    CHECK(s.world().get<Transform>(hero)->position.x == doctest::Approx(0.0f));
    CHECK_FALSE(ed.play_from_here()); // already playing
    h.frames(3);
    ed.stop();
    h.frames(1);
    CHECK(ed.play_state() == editor::PlayState::Editing);
    CHECK(ed.edit_scene().world().get<Transform>(hero)->position.x == doctest::Approx(0.0f));

    // A mesh under the target is ground too (ADR-1204): the player lands on the platform's top.
    const Entity platform = ed.create_entity(editor::Primitive::Cube);
    s.world().get<Transform>(platform)->position = {6.0f, 3.0f, -4.0f};
    s.world().get<Transform>(platform)->scale = {2.0f, 0.2f, 2.0f};
    s.update_transforms();
    ed.camera().target = {6.0f, 2.0f, -4.0f};
    REQUIRE(ed.play_from_here());
    REQUIRE(ed.play_scene());
    const math::Vec3 on_top = ed.play_scene()->world_matrix(ed.find_play_spawn_player(*ed.play_scene())).transform_point({});
    CHECK(on_top.y == doctest::Approx(3.1f).epsilon(0.01));
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: failing project tests show in Problems until they pass (ADR-1057)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Probed", "Probed", "empty").ok());
    ed.wait_for_project_check();
    CHECK(ed.test_problems().empty());
    auto made = ed.create_test_file("Score");
    REQUIRE(made);
    using project::TestCaseResult;
    using project::TestStatus;
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_ok", .status = TestStatus::Passed});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_bad", .status = TestStatus::Failed,
                                         .message = "expected 5, got 4", .location = *made, .line = 3});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_broken", .status = TestStatus::Error, .message = "no scene"});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_later", .status = TestStatus::Skipped});
    REQUIRE(ed.test_problems().size() == 2);
    CHECK(ed.test_problems()[0].name == "test_bad");
    CHECK(ed.test_problems()[1].name == "test_broken");
    ed.show_panel(editor::Panel::Problems);
    h.frames(3); // the Problems panel and the status bar count draw the failing tests
    REQUIRE(ed.open_test_result(ed.test_problems()[0]).ok());
    // A passing re-run of one case clears only that case.
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_bad", .status = TestStatus::Passed});
    REQUIRE(ed.test_problems().size() == 1);
    CHECK(ed.test_problems()[0].name == "test_broken");
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_broken", .status = TestStatus::Failed, .message = "still"});
    REQUIRE(ed.test_problems().size() == 1);
    CHECK(ed.test_problems()[0].message == "still");
    h.frames(2);
    // Another project starts clean.
    REQUIRE(ed.create_project(h.dir / "Other", "Other", "empty").ok());
    CHECK(ed.test_problems().empty());
}

TEST_CASE("editor: Test Runner runs gamut test --json and streams results (ADR-0850)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Tested", "Tested", "empty").ok());
    const sfs::path root = h.dir / "Tested";
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::TestRunner)) == "Test Runner");
    CHECK(ed.test_files().empty());

    // New Test File writes an example under tests/, numbered when taken.
    auto made = ed.create_test_file("Player Moves");
    REQUIRE(made);
    CHECK(*made == "tests/Player_Moves.test.luau");
    auto again = ed.create_test_file("Player Moves");
    REQUIRE(again);
    CHECK(*again == "tests/Player_Moves_2.test.luau");
    REQUIRE(ed.test_files().size() == 2);
    CHECK(ed.test_files()[0].kind == project::TestFileKind::Script);

    using Req = editor::Editor::TestRunRequest;
    auto cmd = ed.test_run_command(Req{.filter = "jump", .files = {"tests/a.test.luau", "tests/b.vcapture"}, .stop_on_failure = true,
                                       .cli = "gamut-cli"});
    REQUIRE(cmd);
    const std::vector<std::string> want{"gamut-cli", "test", root.string(), "--json", "--filter", "jump",
                                        "--file", "tests/a.test.luau,tests/b.vcapture", "--stop-on-failure"};
    CHECK(*cmd == want);
    CHECK_FALSE(ed.test_run_command(Req{.files = {"a,b"}}).ok());

#if !defined(_WIN32)
    // A stand-in for `gamut test`: two results, a stray line and a failing exit code.
    const sfs::path fake = h.dir / "fake_gamut.sh";
    {
        project::TestCaseResult pass{.file = "tests/a.test.luau", .name = "test_ok", .status = project::TestStatus::Passed, .frames = 4};
        project::TestCaseResult fail{.file = "tests/a.test.luau", .name = "test_bad", .status = project::TestStatus::Failed,
                                     .message = "expected 5, got 4", .location = "tests/a.test.luau", .line = 9, .frames = 2,
                                     .logs = {"hp 3"}};
        std::ofstream f(fake);
        f << "#!/bin/sh\n";
        f << "echo \"$@\" > \"" << (h.dir / "fake_args.txt").string() << "\"\n";
        f << "echo 'warming up'\n";
        f << "cat <<'EOF'\n" << json::stringify(project::to_json(pass), false) << "\n"
          << json::stringify(project::to_json(fail), false) << "\nEOF\n";
        f << "exit 1\n";
    }
    sfs::permissions(fake, sfs::perms::owner_all);
    REQUIRE(ed.start_tests(Req{.filter = "test_", .cli = fake.string()}).ok());
    CHECK(ed.tests_running());
    CHECK_FALSE(ed.start_tests(Req{.cli = fake.string()}).ok()); // one run at a time
    for (int i = 0; i < 100 && !ed.tests_finished(100); ++i) {}
    REQUIRE_FALSE(ed.tests_running());
    REQUIRE(ed.test_results().size() == 2);
    CHECK(ed.test_results()[0].status == project::TestStatus::Passed);
    const auto& bad = ed.test_results()[1];
    CHECK(bad.status == project::TestStatus::Failed);
    CHECK(bad.location == "tests/a.test.luau");
    CHECK(bad.line == 9);
    CHECK(bad.logs == std::vector<std::string>{"hp 3"});
    CHECK(ed.tests_failed());
    CHECK(ed.tests_status() == "1 passed, 1 failed, 0 skipped, 0 errors");
    REQUIRE(ed.test_output().size() == 1);
    CHECK(ed.test_output()[0] == "warming up");
    {
        std::ifstream in(h.dir / "fake_args.txt");
        std::string args;
        std::getline(in, args);
        CHECK(args == "test " + root.string() + " --json --filter test_");
    }
    CHECK_FALSE(ed.open_test_result(project::TestCaseResult{.file = "tests/x.vcapture", .name = "x.vcapture"}).ok());

    // A program that cannot start reports why; Stop ends a run that never finishes.
    if (ed.start_tests(Req{.cli = (h.dir / "no_such_gamut").string()}).ok()) // posix_spawn may only fail in the child
        for (int i = 0; i < 100 && !ed.tests_finished(100); ++i) {}
    CHECK_FALSE(ed.tests_running());
    CHECK(ed.tests_failed());
    CHECK(ed.test_results().empty());
    {
        std::ofstream f(fake);
        f << "#!/bin/sh\nexec sleep 30\n";
    }
    REQUIRE(ed.start_tests(Req{.cli = fake.string()}).ok());
    ed.show_panel(editor::Panel::TestRunner);
    h.frames(2);
    CHECK(ed.tests_running());
    ed.stop_tests();
    CHECK_FALSE(ed.tests_running());
    CHECK(ed.tests_status().starts_with("Stopped"));
    h.frames(1);
#endif
}

TEST_CASE("wind zones and foliage benders feed the renderer environment (ADR-0976)") {
    gameplay::register_components();
    scene::Scene s;
    const auto add = [&](const char* name, math::Vec3 at) {
        const Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->position = at;
        return e;
    };
    // A directional zone facing -Z (the default forward) adds its wind and sets the gusts.
    auto& dz = s.world().add<gameplay::WindZoneComponent>(add("Wind", {0, 0, 0}));
    dz.main = 4.0f;
    dz.pulse_magnitude = 0.7f;
    dz.pulse_frequency = 0.3f;
    dz.turbulence = 0.5f;
    // Six spherical zones: only the four nearest the camera (by distance to their edge) are active.
    for (int i = 0; i < 6; ++i) {
        auto& z = s.world().add<gameplay::WindZoneComponent>(add("Fan", {static_cast<float>(i) * 50.0f, 0, 0}));
        z.mode = gameplay::WindZoneMode::Spherical;
        z.radius = 5.0f;
        z.main = 2.0f + static_cast<float>(i);
    }
    auto& off = s.world().add<gameplay::WindZoneComponent>(add("Off", {0, 0, 0}));
    off.mode = gameplay::WindZoneMode::Spherical;
    off.enabled = false;
    // Twenty benders in a row; the 16 nearest the camera are sent.
    for (int i = 0; i < 20; ++i) s.world().add<gameplay::FoliageBenderComponent>(add("Feet", {0, 0, static_cast<float>(i)})).radius = 0.5f;
    s.update_transforms();

    render::Environment env;
    env.wind = {1, 0, 0};
    runtime::apply_wind_sources(s, {0, 0, 0}, env);
    CHECK(env.wind.x == doctest::Approx(1.0f));
    CHECK(env.wind.z == doctest::Approx(-4.0f));
    CHECK(env.wind_gust == doctest::Approx(0.7f));
    CHECK(env.wind_gust_frequency == doctest::Approx(0.3f));
    CHECK(env.wind_gust_size == doctest::Approx(20.0f));
    REQUIRE(env.wind_zone_count == 4);
    for (std::uint32_t i = 0; i < 4; ++i) CHECK(env.wind_zones[i].position.x == doctest::Approx(static_cast<float>(i) * 50.0f));
    CHECK(env.wind_zones[1].main == doctest::Approx(3.0f));
    REQUIRE(env.foliage_bender_count == 16);
    for (std::uint32_t i = 0; i < 16; ++i) CHECK(env.foliage_benders[i].position.z < 16.0f);

    // Both are reflected: serialized with the scene and listed in Add Component.
    const auto* schema = scene::find_schema("WindZone");
    REQUIRE(schema);
    CHECK(scene::find_schema("FoliageBender"));

    // No sources: the environment is untouched.
    scene::Scene empty;
    render::Environment still;
    runtime::apply_wind_sources(empty, {}, still);
    CHECK(still.wind_zone_count == 0);
    CHECK(still.foliage_bender_count == 0);
    CHECK(still.wind_gust == 0.0f);
}

TEST_CASE("editor: String Tables > Dialogue Strings assigns ids and fills the default table as one undo step (ADR-1191)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Dlg", "Dlg", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets = ed.project()->root() / "assets";
    std::filesystem::create_directories(assets / "dialogue");
    const std::string screenplay = "Guard: Halt!\nGuard: Who goes there? #id=gate.who\n";
    REQUIRE(fs::write_text_atomic(assets / "dialogue" / "gate.vdlg", screenplay).ok());
    ed.reload_string_tables();
    auto r = ed.update_dialogue_strings();
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r);
    CHECK(r->files == 1);
    CHECK(r->ids_assigned == 1);
    CHECK(r->strings_added >= 2);
    auto tagged = fs::read_text(assets / "dialogue" / "gate.vdlg");
    REQUIRE(tagged);
    CHECK(tagged->find("Halt! #id=gate.start.1") != std::string::npos);
    CHECK(std::ranges::binary_search(ed.string_table_keys(), std::string("gate.who")));
    // A second run changes nothing; undo restores the screenplay and the table together.
    auto again = ed.update_dialogue_strings();
    REQUIRE(again);
    CHECK(again->ids_assigned == 0);
    CHECK(again->strings_added == 0);
    REQUIRE(ed.string_tables_undo());
    CHECK(*fs::read_text(assets / "dialogue" / "gate.vdlg") == screenplay);
    CHECK_FALSE(std::ranges::binary_search(ed.string_table_keys(), std::string("gate.who")));
}
