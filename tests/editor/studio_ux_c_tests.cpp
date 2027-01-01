// SPDX-License-Identifier: Apache-2.0
// Gamut Studio UX driven headlessly on the GPU, concluded: split from studio_ux_tests.cpp
// so no translation unit is big enough to crash MSVC (ADR-1475).
#include "../render/gpu_fixture.hpp"
#include "../assets/skinned_model.hpp"
#include "gamut/core/cvar.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/controller_edit.hpp"
#include "gamut/core/log.hpp"
#include "gamut/editor/demo_script.hpp"
#include "gamut/editor/editor.hpp"
#include "renderdoc_app.h"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/script/script.hpp"
#include "gamut/core/zip.hpp"
#include "gamut/core/json.hpp"
#include "gamut/render/image.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/ui/style.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <optional>
#include <thread>
#include <fstream>
#include <filesystem>
#include <format>
#include <functional>

using namespace gamut;
using gamut::test::gpu;
namespace sfs = std::filesystem;
namespace tk = gamut::ui::tokens;

#include "studio_fixture.hpp"

using gamut::test::studio_fixture::Studio;

TEST_CASE("studio: game view sizes letterbox or render a fixed resolution") {
    using editor::fit_game_view, editor::kGameViewSizes;
    // Pure fitting: no GPU needed.
    const auto free = fit_game_view(kGameViewSizes[0], 800, 600);
    CHECK(free.render_w == 800);
    CHECK(free.render_h == 600);
    CHECK(free.x == 0);
    const editor::GameViewSize wide{"16:9", 16, 9, true}, portrait{"9:16", 9, 16, true}, hd{"HD", 1280, 720, false};
    const auto a = fit_game_view(wide, 800, 600); // bars above and below
    CHECK(a.render_w == 800);
    CHECK(a.render_h == 450);
    CHECK(a.y == doctest::Approx(75.0f));
    const auto p = fit_game_view(portrait, 800, 600); // bars left and right
    CHECK(p.render_h == 600);
    CHECK(p.render_w == 337);
    CHECK(p.x == doctest::Approx(231.0f));
    const auto f = fit_game_view(hd, 640, 480); // fixed pixels, shown smaller
    CHECK(f.render_w == 1280);
    CHECK(f.render_h == 720);
    CHECK(f.w == doctest::Approx(640.0f));
    CHECK(f.h == doctest::Approx(360.0f));
    CHECK(f.y == doctest::Approx(60.0f));

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sizes", "Sizes", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    std::size_t four_three = 0, hd_index = 0;
    for (std::size_t i = 0; i < std::size(kGameViewSizes); ++i) {
        if (std::string_view(kGameViewSizes[i].name).starts_with("4:3")) four_three = i;
        if (kGameViewSizes[i].width == 1280 && kGameViewSizes[i].height == 720) hd_index = i;
    }
    REQUIRE(four_three > 0);
    REQUIRE(hd_index > 0);

    // Edit mode ignores the choice; Play letterboxes the 320 x 180 test viewport to 4:3.
    ed.set_game_view_size(four_three);
    h.frames(2);
    CHECK_FALSE(ed.game_view_sized());
    CHECK(ed.viewport_texture_width() == 320);
    ed.play();
    h.frames(3);
    CHECK(ed.game_view_sized());
    CHECK(ed.viewport_texture_width() == 240);
    CHECK(ed.viewport_texture_height() == 180);
    // A fixed resolution renders exactly that many pixels.
    ed.set_game_view_size(hd_index);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1280);
    CHECK(ed.viewport_texture_height() == 720);
    CHECK(ed.render_stats().submitted > 0);
    ed.stop();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 320);
    CHECK(ed.viewport_texture_height() == 180);

    // Remembered with the preferences.
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("1280 x 720") != std::string::npos);
}

TEST_CASE("studio: device simulator renders device pixels, turns and passes safe insets to the game UI (ADR-1155)") {
    using editor::kDeviceProfiles, editor::kGameViewSizes;
    // Pure data first: every device entry points at a profile of the same size.
    std::size_t iphone = 0;
    for (std::size_t i = editor::kFirstDeviceGameViewSize; i < std::size(kGameViewSizes); ++i) {
        const auto& g = kGameViewSizes[i];
        REQUIRE(g.device >= 0);
        REQUIRE(static_cast<std::size_t>(g.device) < std::size(kDeviceProfiles));
        const auto& d = kDeviceProfiles[static_cast<std::size_t>(g.device)];
        CHECK(std::string_view(g.name) == d.name);
        CHECK(g.width == d.width);
        CHECK(g.height == d.height);
        CHECK(d.portrait.top + d.portrait.bottom < static_cast<float>(d.height));
        if (std::string_view(g.name) == "iPhone 15 Pro") iphone = i;
    }
    for (std::size_t i = 0; i < editor::kFirstDeviceGameViewSize; ++i) CHECK(kGameViewSizes[i].device < 0);
    REQUIRE(iphone > 0);
    const auto land = editor::oriented_game_view_size(kGameViewSizes[iphone], true);
    CHECK(land.width == 2556);
    CHECK(land.height == 1179);
    CHECK(editor::oriented_game_view_size(kGameViewSizes[9], true).width == 1920); // not a device: unchanged
    CHECK(editor::game_view_safe_insets(kGameViewSizes[iphone], false).top == doctest::Approx(177.0f));
    CHECK(editor::game_view_safe_insets(kGameViewSizes[iphone], true).left == doctest::Approx(177.0f));
    CHECK(editor::game_view_safe_insets(kGameViewSizes[9], false).top == 0.0f);

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Device", "Device", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_game_view_size(iphone);
    REQUIRE(ed.game_view_device());
    ed.play();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1179);
    CHECK(ed.viewport_texture_height() == 2556);
    auto& scene = ed.active_scene();
    CHECK(gameui::safe_insets(scene).top == doctest::Approx(177.0f));
    CHECK(gameui::safe_area(scene).h == doctest::Approx(2556.0f - 177.0f - 102.0f));
    ed.set_game_view_landscape(true);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 2556);
    CHECK(ed.viewport_texture_height() == 1179);
    CHECK(gameui::safe_insets(ed.active_scene()).left == doctest::Approx(177.0f));
    ed.set_device_frame_visible(false);
    h.frames(1);
    ed.stop();
    h.frames(3);
    CHECK(gameui::safe_insets(ed.active_scene()) == gameui::SafeInsets{}); // edit mode: no simulated device
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("iPhone 15 Pro") != std::string::npos);
    CHECK(text.value().find("game_view_landscape") != std::string::npos);
    CHECK(text.value().find("device_frame") != std::string::npos);
}

TEST_CASE("studio: Console command line runs commands and changes console variables") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cvars", "Cvars", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_panel_open(editor::Panel::Console, true);
    h.frames(1); // the Console draws with its command line

    auto r = ed.run_console_line("r.quality low");
    REQUIRE(r.ok());
    CHECK(r.value() == "r.quality = low");
    CHECK(ed.quality() == render::QualityTier::Low);
    CHECK(ed.run_console_line("game.time_scale 0.5").ok());
    CHECK(ed.play_time_scale() == doctest::Approx(0.5f));
    CHECK(ed.run_console_line("editor.ui_scale 1.15").ok());
    CHECK(ed.ui_scale() == doctest::Approx(1.15f));
    CHECK(ed.run_console_line("editor.redraw always; editor.experience expert").ok());
    CHECK(ed.redraw_mode() == editor::RedrawMode::Always);
    CHECK(ed.experience() == editor::Experience::Expert);

    // A menu change shows up in the variable (mirrors are refreshed before each line).
    ed.set_play_time_scale(2.0f);
    CHECK(ed.run_console_line("game.time_scale").value().starts_with("game.time_scale = 2"));
    CHECK_FALSE(ed.run_console_line("game.playing true").ok()); // read-only
    CHECK_FALSE(ed.run_console_line("r.quality insane").ok());
    CHECK(ed.quality() == render::QualityTier::Low);

    CHECK(ed.run_console_line("play").ok());
    h.frames(2);
    CHECK(ed.run_console_line("game.playing").value().starts_with("game.playing = true"));
    CHECK(ed.run_console_line("stats").value().find("draws") != std::string::npos);
    CHECK(ed.run_console_line("stop").ok());
    h.frames(1);
    CHECK(ed.run_console_line("game.playing").value().starts_with("game.playing = false"));

    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = s.create("Console Lamp");
    CHECK(ed.run_console_line("select console lamp").ok());
    CHECK(ed.selected() == lamp);
    const auto unknown = ed.run_console_line("r.qualty low");
    REQUIRE_FALSE(unknown.ok());
    CHECK(unknown.error().message.find("did you mean") != std::string::npos);
    CHECK(ed.run_console_line("help game.").value().find("game.time_scale") != std::string::npos);
    CHECK(ed.console_vars().complete("r.q").front() == "r.quality");

    h.frames(1);
    const std::string text = ed.console_text();
    CHECK(text.find("> r.quality low") != std::string::npos);
    CHECK(text.find("r.quality = low") != std::string::npos);
    CHECK(ed.run_console_line("clear").ok());
}

TEST_CASE("studio assets panel: multi-selection with bulk move, delete and import settings (ADR-0589)") {
    using editor::Editor;
    using Sel = Editor::AssetSelect;
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Multi", "Multi", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    for (const char* n : {"a", "b", "c", "d"}) std::ofstream(root / "assets" / "scripts" / (std::string(n) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    std::vector<Uuid> s;
    for (const char* n : {"a", "b", "c", "d"}) {
        const auto* rec = h.ed->assets()->find_path(std::string("scripts/") + n + ".luau");
        REQUIRE(rec);
        s.push_back(rec->uuid);
    }
    const std::vector<Uuid> rows = s; // the order the panel shows

    // A plain click selects one; Ctrl toggles; Shift selects a range from the last click.
    h.ed->select_asset(s[0], Sel::Replace);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0]});
    h.ed->select_asset(s[2], Sel::Toggle);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[2]});
    CHECK(h.ed->focused_asset() == s[2]);
    CHECK(h.ed->asset_selected(s[0]));
    CHECK_FALSE(h.ed->asset_selected(s[1]));
    h.ed->select_asset(s[0], Sel::Toggle); // off again; focus stays on a selected asset
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[2]});
    h.ed->select_asset(s[0], Sel::Replace);
    h.ed->select_asset(s[2], Sel::Range, rows);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[1], s[2]});
    h.ed->select_asset(s[1], Sel::Range, rows); // a new Shift+click replaces the previous range
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[1]});
    h.ed->select_asset(s[3], Sel::Toggle);      // Ctrl+click keeps the range
    CHECK(h.ed->selected_assets().size() == 3);
    h.ed->focus_asset(s[2]); // setting only the focus collapses the selection to it
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[2]});
    h.ed->select_all_assets(rows);
    CHECK(h.ed->selected_assets().size() == 4);
    h.frames(2); // the panel draws the selection

    // Bulk move keeps the group selected and their IDs.
    std::vector<std::string> errors;
    const std::vector<Uuid> two = {s[0], s[1]};
    h.ed->select_asset(s[0], Sel::Replace);
    h.ed->select_asset(s[1], Sel::Toggle);
    CHECK(h.ed->move_assets_to_folder(two, "logic", &errors) == 2);
    CHECK(errors.empty());
    CHECK(h.ed->assets()->find(s[0])->path == "logic/a.luau");
    CHECK(h.ed->assets()->find(s[1])->path == "logic/b.luau");
    CHECK(h.ed->selected_assets().size() == 2);

    // One confirmation for several; deleting them all clears the selection.
    h.ed->begin_delete_assets(two);
    CHECK(h.ed->pending_asset_deletes().size() == 2);
    h.frames(2); // the Delete Assets dialog draws
    CHECK(h.ed->delete_assets(two, &errors) == 2);
    CHECK(errors.empty());
    CHECK(h.ed->assets()->find(s[0]) == nullptr);
    CHECK(h.ed->selected_assets().empty());
    h.frames(2); // the dialog closes itself once its assets are gone
    CHECK(h.ed->pending_asset_deletes().empty());
    CHECK(h.ed->trash_entries().size() == 2);
    h.ed->begin_delete_assets(std::vector<Uuid>{s[2]}); // a single asset uses the one-asset dialog
    CHECK(h.ed->pending_asset_deletes().empty());

    // Import Settings for the selected models: the focused one opens, the others are ticked.
    const sfs::path ga = h.dir / "col_a.gltf", gb = h.dir / "col_b.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), ga).ok());
    REQUIRE(assets::export_gltf(test::make_skinned_column(), gb).ok());
    const auto imported = h.ed->import_files({ga, gb});
    REQUIRE(imported.added.size() == 2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const Uuid ma = h.ed->assets()->find_path(imported.added[0])->uuid;
    const Uuid mb = h.ed->assets()->find_path(imported.added[1])->uuid;
    h.ed->select_asset(s[3], Sel::Replace);
    CHECK_FALSE(h.ed->open_model_import_settings_for_selection()); // no model selected
    h.ed->select_asset(ma, Sel::Toggle);
    h.ed->select_asset(mb, Sel::Toggle);
    REQUIRE(h.ed->open_model_import_settings_for_selection());
    CHECK(h.ed->model_import_also() == std::vector<Uuid>{ma});
    h.frames(2);
}

TEST_CASE("assets panel query: l: terms and text (ADR-0591)") {
    const auto q = editor::parse_asset_query("  l:Enemy  boss   label:level-1 room l:bad/one");
    CHECK(q.labels == std::vector<std::string>{"enemy", "level-1"});
    CHECK(q.bad_labels == std::vector<std::string>{"bad/one"});
    CHECK(q.text == "boss room");
    assets::AssetRecord r;
    r.path = "enemies/boss room.prefab";
    r.labels = {"enemy", "level-1"};
    CHECK_FALSE(editor::asset_matches_query(r, q, "Prefab")); // the bad label matches nothing
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("l:enemy l:level-1 boss room"), "Prefab"));
    CHECK_FALSE(editor::asset_matches_query(r, editor::parse_asset_query("l:enemy l:hero"), "Prefab"));
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("level"), "Prefab"));   // text finds labels too
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("PREFAB"), "Prefab"));  // and the type
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query(""), "Prefab"));
}

TEST_CASE("studio assets panel: labels for the selection and saved searches (ADR-0591)") {
    using Sel = editor::Editor::AssetSelect;
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Labels", "Labels", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    for (const char* n : {"goblin", "orc", "door"}) std::ofstream(root / "assets" / "scripts" / (std::string(n) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const Uuid goblin = h.ed->assets()->find_path("scripts/goblin.luau")->uuid;
    const Uuid orc = h.ed->assets()->find_path("scripts/orc.luau")->uuid;
    const Uuid door = h.ed->assets()->find_path("scripts/door.luau")->uuid;

    // Label the selection in one go, from the Labels dialog's API.
    h.ed->select_asset(goblin, Sel::Replace);
    h.ed->select_asset(orc, Sel::Toggle);
    const auto sel = h.ed->selected_assets();
    h.ed->begin_edit_asset_labels(sel);
    CHECK(h.ed->asset_labels_targets().size() == 2);
    std::string err;
    CHECK(h.ed->add_asset_label(sel, "Enemy", &err) == 2);
    CHECK(err.empty());
    CHECK(h.ed->add_asset_label(sel, "enemy", &err) == 0); // already there
    CHECK(h.ed->add_asset_label(sel, "no/slash", &err) == 0);
    CHECK(err.find("not a label") != std::string::npos);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{door}, "level-1") == 1);
    h.frames(2); // the dialog and the #labels in the list draw
    using LabelCounts = std::vector<std::pair<std::string, std::size_t>>;
    CHECK(h.ed->asset_labels() == LabelCounts{{"enemy", 2}, {"level-1", 1}});
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    CHECK(h.ed->remove_asset_label(std::vector<Uuid>{orc}, "enemy") == 1);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{orc}, "enemy") == 1);

    // The search box filters by label.
    h.ed->set_asset_filter("l:enemy");
    CHECK(h.ed->asset_rows() == 2);
    h.ed->set_asset_filter("l:enemy orc");
    CHECK(h.ed->asset_rows() == 1);
    h.ed->set_asset_filter("l:nothing");
    CHECK(h.ed->asset_rows() == 0);
    h.frames(2);

    // Renaming a label changes it on every asset and in the search (ADR-1207).
    h.ed->set_asset_filter("l:enemy orc");
    CHECK(h.ed->rename_asset_label("enemy", "Foe", &err) == 2);
    CHECK(h.ed->asset_labels() == LabelCounts{{"foe", 2}, {"level-1", 1}});
    CHECK(h.ed->asset_filter() == "l:foe orc");
    CHECK(h.ed->asset_rows() == 1);
    CHECK(h.ed->rename_asset_label("level-1", "foe") == 1); // merges into an existing label
    CHECK(h.ed->asset_labels() == LabelCounts{{"foe", 3}});
    err.clear();
    CHECK(h.ed->rename_asset_label("foe", "bad/label", &err) == 0);
    CHECK(err.find("not a label") != std::string::npos);
    CHECK(h.ed->rename_asset_label("foe", "enemy") == 3);
    CHECK(h.ed->remove_asset_label(std::vector<Uuid>{door}, "enemy") == 1);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{door}, "level-1") == 1);
    CHECK(h.ed->asset_labels() == LabelCounts{{"enemy", 2}, {"level-1", 1}});

    // Saved searches keep the text, type and folder, per project on this computer.
    h.ed->set_asset_filter("l:enemy");
    h.ed->set_asset_kind_filter(assets::AssetKind::Script);
    REQUIRE(h.ed->save_asset_search("Enemies").ok());
    CHECK_FALSE(h.ed->save_asset_search("   ").ok());
    h.ed->set_asset_filter("");
    h.ed->set_asset_kind_filter(std::nullopt);
    CHECK_FALSE(h.ed->save_asset_search("Empty").ok()); // nothing to save
    REQUIRE(h.ed->saved_asset_searches().size() == 1);
    CHECK(h.ed->apply_saved_asset_search("Enemies"));
    CHECK(h.ed->asset_filter() == "l:enemy");
    CHECK(h.ed->asset_kind_filter() == assets::AssetKind::Script);
    CHECK(h.ed->asset_rows() == 2);
    CHECK(sfs::exists(root / ".gamut" / "asset_searches.json"));
    CHECK_FALSE(h.ed->apply_saved_asset_search("Nope"));
    // Renaming a label rewrites the saved searches that name it (ADR-1216).
    CHECK(h.ed->rename_asset_label("enemy", "monster") == 2);
    REQUIRE(h.ed->saved_asset_searches().size() == 1);
    CHECK(h.ed->saved_asset_searches().front().search == "l:monster");
    CHECK(h.ed->rename_asset_label("monster", "enemy") == 2);
    CHECK(h.ed->saved_asset_searches().front().search == "l:enemy");
    REQUIRE(h.ed->delete_saved_asset_search("Enemies").ok());
    CHECK(h.ed->saved_asset_searches().empty());

    // Labels are in the .meta, so they survive a rename and a reopen.
    REQUIRE(h.ed->rename_asset(goblin, "scripts/goblin_king.luau").ok());
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    h.ed->set_asset_filter("");
    h.ed->set_asset_kind_filter(std::nullopt);
    h.frames(2);
}

TEST_CASE("studio: Frame Selected frames a character's child meshes, and several selected entities together") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FrameChildren", "FrameChildren", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    // The template's Player draws nothing itself; its body is the child model.
    const scene::Entity player = s.find_by_name("Player");
    REQUIRE_FALSE(player.is_null());
    REQUIRE_FALSE(s.children(player).empty());
    ed.select(player, false);
    ed.frame_selected();
    const math::Vec3 at = s.world_matrix(player).transform_point({0, 0, 0});
    // Centred on the body (above the feet) and far enough back to show a ~1.8 m character.
    CHECK(ed.camera().target.y > at.y + 0.4f);
    CHECK(ed.camera().distance > 2.4f);

    // Two cubes 20 m apart: both framed, centred between them.
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {-10, 50, 0};
    s.world().get<scene::Transform>(b)->position = {10, 50, 0};
    s.update_transforms();
    ed.select(a, false);
    ed.select(b, true);
    ed.frame_selected();
    CHECK(std::abs(ed.camera().target.x) < 0.01f);
    CHECK(ed.camera().target.y == doctest::Approx(50.0f));
    CHECK(ed.camera().distance > 28.0f);
}

TEST_CASE("studio: orthographic views, camera speed and pilot behave like Unreal's viewport (ADR-0954)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Views", "Views", "3d").ok());
    h.ed->new_scene();
    h.frames(1);
    editor::EditorCamera& cam = h.ed->camera();
    // Orthographic views keep the focus point and remember the perspective orbit distance.
    cam.target = {3, 0, -2};
    cam.distance = 12.0f;
    h.ed->set_viewport_view(editor::ViewportView::Top);
    CHECK(cam.orthographic());
    const render::Camera3D top = cam.camera3d();
    CHECK(top.orthographic());
    const math::Vec3 fwd{-top.view.c[0].z, -top.view.c[1].z, -top.view.c[2].z};
    CHECK(fwd.y == doctest::Approx(-1.0f)); // looking straight down
    cam.distance = 40.0f;                   // zoom out the Top view
    h.ed->set_viewport_view(editor::ViewportView::Front);
    CHECK(cam.distance == doctest::Approx(40.0f)); // ortho zoom shared by the side views
    h.ed->set_viewport_view(editor::ViewportView::Perspective);
    CHECK_FALSE(cam.orthographic());
    CHECK(cam.distance == doctest::Approx(12.0f));
    CHECK(cam.target.x == doctest::Approx(3.0f));
    h.frames(2); // the ortho and perspective paths both render

    // Camera speed steps: 4 is 1x, each step doubles.
    cam.speed = 4;
    CHECK(cam.speed_scale() == doctest::Approx(1.0f));
    cam.speed = 5;
    CHECK(cam.speed_scale() > 1.5f);
    cam.speed = 1;
    CHECK(cam.speed_scale() < 0.5f);

    // Pilot: the viewport looks through the object, flying moves it, Eject restores the camera
    // and the whole session undoes in one step.
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity lamp = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(lamp)->position = {0, 2, 5};
    s.update_transforms();
    h.ed->select(lamp);
    cam.target = {9, 9, 9};
    cam.distance = 6.0f;
    h.ed->pilot(lamp);
    REQUIRE(h.ed->piloting());
    const render::Camera3D through = cam.camera3d();
    const math::Vec3 eye = math::inverse(through.view).transform_point({});
    CHECK(eye.x == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(eye.y == doctest::Approx(2.0f).epsilon(1e-3));
    CHECK(eye.z == doctest::Approx(5.0f).epsilon(1e-3));
    cam.target = cam.target + math::Vec3{1, 0, 0}; // fly one metre along +X
    h.frames(1);
    CHECK(s.world().get<scene::Transform>(lamp)->position.x == doctest::Approx(1.0f).epsilon(1e-3));
    cam.yaw += 0.5f; // then turn (this orbits the focus point, so the object moves too)
    h.frames(1);
    // The object faces where the camera looks.
    const math::Mat4 lw = s.world_matrix(lamp);
    const math::Vec3 lf = math::normalize(lw.transform_point({0, 0, -1}) - lw.transform_point({}));
    const render::Camera3D now = cam.camera3d();
    const math::Vec3 cf{-now.view.c[0].z, -now.view.c[1].z, -now.view.c[2].z};
    CHECK(math::dot(lf, cf) == doctest::Approx(1.0f).epsilon(1e-3));
    h.ed->eject_pilot();
    CHECK_FALSE(h.ed->piloting());
    CHECK(cam.target.x == doctest::Approx(9.0f)); // the editor camera is back
    h.ed->undo();
    CHECK(h.ed->edit_scene().world().get<scene::Transform>(h.ed->edit_scene().find(s.uuid(lamp)))->position.x ==
          doctest::Approx(0.0f));
}

TEST_CASE("studio scripts: the in-Studio Script Editor edits, checks, saves and hot-reloads (ADR-0978)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Edit";
    REQUIRE(h.ed->create_project(proj, "Edit", "3d").ok());
    h.frames(2);
    int external = 0;
    h.ed->set_code_editor_launcher([&](const std::vector<std::string>&, const fs::Path&) {
        ++external;
        return Status{};
    });
    CHECK(std::string_view(editor::panel_title(editor::Panel::ScriptEditor)) == "Script Editor");
    CHECK(editor::Editor::script_editor_supports("scripts/a.luau"));
    CHECK(editor::Editor::script_editor_supports("shaders/x.vshader"));
    CHECK_FALSE(editor::Editor::script_editor_supports("models/hero.glb"));

    auto made = h.ed->create_script("gameplay/door");
    REQUIRE(made);
    // A Console line opens in the Script Editor at its line (the default preference).
    REQUIRE(h.ed->studio_script_editor());
    CHECK(h.ed->open_source_location("[script] gameplay/door.luau:6: attempt to call a nil value"));
    CHECK(external == 0);
    REQUIRE(h.ed->open_scripts() == std::vector<std::string>{"gameplay/door.luau"});
    CHECK(h.ed->active_script() == "gameplay/door.luau");
    CHECK(h.ed->panel_open(editor::Panel::ScriptEditor));
    CHECK(h.ed->script_cursor("gameplay/door.luau").first == 6);
    CHECK_FALSE(h.ed->script_modified("gameplay/door.luau"));
    CHECK(h.ed->script_analysis("gameplay/door.luau").diagnostics.empty());
    h.frames(2); // draws the editor with its tab

    // Typing a mistake: errors and warnings appear before saving.
    const std::string broken = "local Door = {}\nfunction Door:updtae(dt)\n    local e = scene.fnd(\"Key\"\n    return e\nend\nreturn Door\n";
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", broken).ok());
    CHECK(h.ed->script_modified("gameplay/door.luau"));
    CHECK(h.ed->modified_script_count() == 1);
    auto a = h.ed->script_analysis("gameplay/door.luau");
    CHECK(a.error_count() >= 1);
    const std::string fixed = "local Door = {}\nfunction Door:updtae(dt)\n    local e = scene.fnd(\"Key\")\n    return e, dt\nend\nreturn Door\n";
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", fixed).ok());
    a = h.ed->script_analysis("gameplay/door.luau");
    CHECK(a.error_count() == 0);
    CHECK(a.warning_count() == 2); // updtae, scene.fnd
    h.frames(2);

    // Closing with edits is refused; saving writes the file and clears the mark.
    CHECK_FALSE(h.ed->close_script("gameplay/door.luau").ok());
    REQUIRE(h.ed->save_script("gameplay/door.luau").ok());
    CHECK_FALSE(h.ed->script_modified("gameplay/door.luau"));
    CHECK(*fs::read_text(proj / "assets/gameplay/door.luau") == fixed);

    // A change on disk follows into an unmodified tab; with edits, the tab asks.
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary | std::ios::trunc);
        f << "return {}\n";
    }
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    h.ed->poll_script_files();
    CHECK(h.ed->script_text("gameplay/door.luau") == "return {}\n");
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "return { mine = true }\n").ok());
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary | std::ios::trunc);
        f << "return { theirs = true }\n";
    }
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(4));
    h.ed->poll_script_files();
    CHECK(h.ed->script_changed_on_disk("gameplay/door.luau"));
    CHECK(h.ed->script_text("gameplay/door.luau") == "return { mine = true }\n");
    h.frames(1); // the reload bar
    REQUIRE(h.ed->revert_script("gameplay/door.luau").ok());
    CHECK(h.ed->script_text("gameplay/door.luau") == "return { theirs = true }\n");
    CHECK_FALSE(h.ed->script_changed_on_disk("gameplay/door.luau"));

    // Quit asks while a script has unsaved edits.
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "return 1\n").ok());
    CHECK_FALSE(h.ed->request_quit());
    REQUIRE(h.ed->save_all_scripts().ok());
    CHECK(h.ed->modified_script_count() == 0);

    // Shaders open too; binary files and files outside the project do not.
    CHECK_FALSE(h.ed->edit_in_studio("../../etc/passwd").ok());
    REQUIRE(h.ed->close_script("gameplay/door.luau").ok());
    CHECK(h.ed->open_scripts().empty());

    // With the preference off, scripts go to the external editor.
    h.ed->set_studio_script_editor(false);
    REQUIRE(h.ed->open_script("gameplay/door.luau", 2).ok());
    CHECK(external == 1);
    CHECK(h.ed->open_scripts().empty());
    h.ed->set_studio_script_editor(true);
}

namespace {
// A stand-in for RenderDoc's API table: records what Studio asks for (ADR-0979).
struct FakeRenderDoc {
    int triggers = 0;
    std::uint32_t multi = 0;
    std::string path_template;
    std::vector<std::string> files;
    std::string opened;
};
FakeRenderDoc g_rd;
void RENDERDOC_CC rd_version(int* a, int* b, int* c) { *a = 1, *b = 6, *c = 0; }
void RENDERDOC_CC rd_trigger() { ++g_rd.triggers; }
void RENDERDOC_CC rd_multi(uint32_t n) { g_rd.multi = n; }
void RENDERDOC_CC rd_set_template(const char* t) { g_rd.path_template = t; }
const char* RENDERDOC_CC rd_get_template() { return g_rd.path_template.c_str(); }
uint32_t RENDERDOC_CC rd_count() { return static_cast<uint32_t>(g_rd.files.size()); }
uint32_t RENDERDOC_CC rd_capture(uint32_t i, char* name, uint32_t* len, uint64_t* when) {
    if (i >= g_rd.files.size()) return 0;
    if (len) *len = static_cast<uint32_t>(g_rd.files[i].size() + 1);
    if (name) std::memcpy(name, g_rd.files[i].c_str(), g_rd.files[i].size() + 1);
    if (when) *when = 0;
    return 1;
}
uint32_t RENDERDOC_CC rd_connected() { return 0; }
uint32_t RENDERDOC_CC rd_launch(uint32_t, const char* cmd) {
    g_rd.opened = cmd ? cmd : "";
    return 1;
}
void RENDERDOC_CC rd_mask(uint32_t, uint32_t) {}
} // namespace

TEST_CASE("studio debugging: one-click RenderDoc capture from the Frame Debugger and the Console (ADR-0979)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Capture";
    REQUIRE(h.ed->create_project(proj, "Capture Test", "3d").ok());
    h.frames(2);

    // Without RenderDoc: the buttons and the command explain how to get it.
    h.ed->set_gpu_capture(nullptr);
    CHECK_FALSE(h.ed->gpu_capture_available());
    CHECK(h.ed->gpu_capture_status().find("Load RenderDoc") != std::string::npos);
    CHECK(h.ed->capture_gpu_frame().error().code == ErrorCode::Unsupported);
    CHECK_FALSE(h.ed->run_console_line("gpu_capture"));
    h.ed->show_panel(editor::Panel::FrameDebugger);
    h.frames(2);

    // The preference is saved and read back before an Editor exists (main.cpp does that).
    CHECK_FALSE(editor::Editor::renderdoc_preference(h.ed->preferences_file()));
    h.ed->set_load_renderdoc_at_startup(true);
    CHECK(editor::Editor::renderdoc_preference(h.ed->preferences_file()));
    h.ed->set_load_renderdoc_at_startup(false);
    CHECK_FALSE(editor::Editor::renderdoc_preference(h.ed->preferences_file()));

    g_rd = FakeRenderDoc{};
    RENDERDOC_API_1_6_0 table{};
    table.GetAPIVersion = rd_version;
    table.TriggerCapture = rd_trigger;
    table.TriggerMultiFrameCapture = rd_multi;
    table.SetCaptureFilePathTemplate = rd_set_template;
    table.GetCaptureFilePathTemplate = rd_get_template;
    table.GetNumCaptures = rd_count;
    table.GetCapture = rd_capture;
    table.IsTargetControlConnected = rd_connected;
    table.LaunchReplayUI = rd_launch;
    table.MaskOverlayBits = rd_mask;
    h.ed->set_gpu_capture(std::make_shared<platform::GpuCapture>(platform::GpuCapture::from_api_table(&table)));
    REQUIRE(h.ed->gpu_capture_available());
    CHECK(h.ed->open_gpu_capture().error().code == ErrorCode::NotFound);

    // Capture: files go to <project>/.gamut/captures/<project name>, and Studio keeps drawing
    // until RenderDoc reports the file.
    REQUIRE(h.ed->capture_gpu_frame());
    CHECK(g_rd.triggers == 1);
    CHECK(sfs::is_directory(proj / ".gamut" / "captures"));
    CHECK(g_rd.path_template == (proj / ".gamut" / "captures" / "Capture_Test").string());
    CHECK(std::string(h.ed->continuous_frame_reason() ? h.ed->continuous_frame_reason() : "") == "GPU capture");
    g_rd.files.push_back(g_rd.path_template + "_frame42.rdc");
    h.frames(2);
    {
        const char* why = h.ed->continuous_frame_reason(); // other work (an open panel) may keep drawing
        CHECK(std::string(why ? why : "") != "GPU capture");
    }
    REQUIRE(h.ed->gpu_captures().size() == 1);
    REQUIRE(h.ed->open_gpu_capture());
    CHECK(g_rd.opened == "\"" + g_rd.files[0] + "\"");

    // The Console command takes a frame count, or "open".
    auto r = h.ed->run_console_line("gpu_capture 3");
    REQUIRE(r);
    CHECK(g_rd.multi == 3u);
    CHECK(r->find("3 frames") != std::string::npos);
    CHECK_FALSE(h.ed->run_console_line("gpu_capture lots"));
    g_rd.opened.clear();
    REQUIRE(h.ed->run_console_line("gpu_capture open"));
    CHECK_FALSE(g_rd.opened.empty());
    h.frames(2); // the Frame Debugger draws its RenderDoc bar with a connected capture
    h.ed->set_gpu_capture(nullptr);
}

TEST_CASE("studio controller graph: copy, paste and duplicate states (ADR-0985)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "CtrlCopy", "CtrlCopy", "3d").ok());
    h.frames(2);
    const scene::Entity robot = h.ed->edit_scene().find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        auto a = animation::add_state(c, "Wave", "Idle");
        auto b = animation::add_state(c, "Bow", "Idle");
        if (!a || !b) return make_error(ErrorCode::InvalidArgument, "add_state");
        auto t = animation::add_transition(c, *a, *b, 0.3f);
        if (!t) return std::move(t).error();
        return Status{};
    }).ok());
    const animation::Controller* c = h.ed->edited_controller();
    const std::int32_t wave = c->find_state("Wave"), bow = c->find_state("Bow");
    const std::size_t states = c->states.size(), transitions = c->transitions.size();

    // Duplicate (Ctrl+D) copies both states and the transition between them, as one undo step.
    h.ed->set_controller_graph_selection({-1, wave, bow}); // Any State is not copied
    REQUIRE(h.ed->duplicate_controller_graph_selection().ok());
    c = h.ed->edited_controller();
    CHECK(c->states.size() == states + 2);
    CHECK(c->transitions.size() == transitions + 1);
    CHECK(c->find_state("Wave 2") >= 0);
    CHECK(c->find_state("Bow 2") >= 0);
    CHECK(h.ed->controller_graph_selection().size() == 2);
    const math::Vec2 w0 = animation::graph_position(*c, wave), w2 = animation::graph_position(*c, c->find_state("Wave 2"));
    CHECK(w2.x - w0.x == doctest::Approx(40.0f));
    REQUIRE(h.ed->undo_controller_edit());
    h.frames(1);
    CHECK(h.ed->edited_controller()->states.size() == states);

    // Copy, then Ctrl+V over the graph pastes at the mouse.
    h.ed->set_controller_graph_selection({wave});
    REQUIRE(h.ed->copy_controller_graph_selection().ok());
    CHECK(h.ed->controller_clipboard_states() == 1);
    h.frames(1);
    const auto node = h.ed->controller_graph_node_screen(wave);
    REQUIRE(node);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(node->x + node->z * 0.5f, node->y + node->w + 24.0f);
    h.frames(1);
    // With macOS behaviours ImGui swaps raw Ctrl and Cmd, so the shortcut's Ctrl is Cmd there.
    const ImGuiKey shortcut_mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    const ImGuiKey shortcut_key = io.ConfigMacOSXBehaviors ? ImGuiKey_LeftSuper : ImGuiKey_LeftCtrl;
    io.AddKeyEvent(shortcut_mod, true);
    io.AddKeyEvent(shortcut_key, true);
    h.frames(1);
    io.AddKeyEvent(ImGuiKey_V, true);
    h.frames(1);
    io.AddKeyEvent(ImGuiKey_V, false);
    io.AddKeyEvent(shortcut_key, false);
    io.AddKeyEvent(shortcut_mod, false);
    h.frames(1);
    CHECK(h.ed->edited_controller()->states.size() == states + 1);
    CHECK(h.ed->edited_controller()->find_state("Wave 2") >= 0);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio animation: Clip Keys adds bone key layers that a re-import bakes (ADR-1070)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ClipKeys", "ClipKeys", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    CHECK_FALSE(h.ed->clip_keys_view(scene::Entity{}).problem.empty());
    auto v = h.ed->clip_keys_view(robot);
    INFO(v.problem);
    REQUIRE(v.problem.empty());
    REQUIRE_FALSE(v.clips.empty());
    REQUIRE_FALSE(v.bones.empty());
    const std::string clip = v.clips[0], bone = v.bones[0];
    const float duration = v.durations[0];
    REQUIRE(duration > 0.0f);
    const std::size_t clips_before = v.clips.size();
    CHECK(h.ed->clip_layer(robot, clip, bone) == nullptr);
    // Bad keys are refused; good ones collect as pending changes.
    CHECK_FALSE(h.ed->set_clip_key(robot, clip, "NoSuchBone", {0.0f, {}, {}}).ok());
    CHECK_FALSE(h.ed->set_clip_key(robot, "NoSuchClip", bone, {0.0f, {}, {}}).ok());
    CHECK_FALSE(h.ed->set_clip_key(robot, clip, bone, {duration + 1.0f, {}, {}}).ok());
    REQUIRE(h.ed->set_clip_key(robot, clip, bone, {0.0f, {}, {}}).ok());
    REQUIRE(h.ed->set_clip_key(robot, clip, bone, {duration * 0.5f, {0.0f, 0.1f, 0.0f}, {0.0f, 30.0f, 0.0f}}).ok());
    CHECK(h.ed->clip_keys_dirty());
    const auto* layer = h.ed->clip_layer(robot, clip, bone);
    REQUIRE(layer != nullptr);
    CHECK(layer->keys.size() == 2);
    h.ed->set_show_animation(true);
    h.ed->select(robot);
    h.frames(2); // the section draws
    // Apply writes the clip list and re-imports with the layer baked in.
    REQUIRE(h.ed->apply_clip_keys().ok());
    CHECK_FALSE(h.ed->clip_keys_dirty());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    h.frames(2);
    const auto saved = assets::ModelImportSettings::from_json(h.ed->assets()->find(v.model)->settings);
    REQUIRE_FALSE(saved.clips.empty());
    bool found = false;
    for (const auto& c : saved.clips)
        if ((c.name.empty() ? c.source : c.name) == clip) found = !c.layers.empty() && c.layers[0].bone == bone;
    CHECK(found);
    v = h.ed->clip_keys_view(robot);
    CHECK(v.clips.size() == clips_before); // listing the clips kept every one of them
    CHECK(h.ed->clip_bone_key_times(robot, clip, bone).size() >= 2);
    layer = h.ed->clip_layer(robot, clip, bone);
    REQUIRE(layer != nullptr);
    CHECK(layer->keys.size() == 2);
    // Removing keys is pending until applied; Discard drops it.
    REQUIRE(h.ed->remove_clip_key(robot, clip, bone, 0.0f).ok());
    CHECK(h.ed->clip_layer(robot, clip, bone)->keys.size() == 1);
    CHECK_FALSE(h.ed->remove_clip_key(robot, clip, bone, 0.0f).ok());
    h.ed->discard_clip_keys();
    CHECK(h.ed->clip_layer(robot, clip, bone)->keys.size() == 2);
}

TEST_CASE("studio animation: the Retargeting section maps a clip source's bones with an undoable bone map (ADR-1067)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Retarget", "Retarget", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const Uuid model = s.world().get<animation::AnimatorComponent>(robot)->model;
    REQUIRE_FALSE(model.is_nil());
    CHECK_FALSE(h.ed->retarget_view(robot).problem.empty()); // no clip source yet
    CHECK_FALSE(h.ed->set_clip_source(robot, Uuid::generate()).ok()); // not a model asset

    // The robot borrowing its own clips maps every bone by name.
    REQUIRE(h.ed->set_clip_source(robot, model).ok());
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip_source == model);
    auto v = h.ed->retarget_view(robot);
    INFO(v.problem);
    REQUIRE(v.problem.empty());
    REQUIRE(v.target.size() >= 2);
    CHECK(v.mapped == v.target.size());
    CHECK(v.new_clips == 0);
    CHECK(std::ranges::none_of(v.fixed, [](std::uint8_t f) { return f != 0; }));

    // Unmap one bone, then drive a second from the first's source bone; each is one undo step.
    const std::string a = v.target[0], b = v.target[1];
    REQUIRE(h.ed->set_retarget_bone(robot, a, "-").ok());
    v = h.ed->retarget_view(robot);
    CHECK(v.mapped == v.target.size() - 1);
    CHECK(v.map[0] == -1);
    CHECK(v.fixed[0] == 1);
    REQUIRE(h.ed->set_retarget_bone(robot, b, a).ok());
    v = h.ed->retarget_view(robot);
    CHECK(v.source[static_cast<std::size_t>(v.map[1])] == a);
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map == a + "=-; " + b + "=" + a);
    CHECK_FALSE(h.ed->set_retarget_bone(robot, "x=y", "z").ok());
    h.ed->set_show_animation(true);
    h.ed->select(robot);
    h.frames(2); // the section draws
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map == a + "=-");
    REQUIRE(h.ed->clear_retarget_bone_map(robot).ok());
    CHECK(h.ed->retarget_view(robot).mapped == v.target.size());
    h.ed->undo();
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map.empty());
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip_source.is_nil());
}

TEST_CASE("studio workspace: the Window menu lists every panel exactly once") {
    std::vector<int> seen(static_cast<std::size_t>(editor::Panel::Count), 0);
    for (const auto& g : editor::Editor::window_menu_groups())
        for (const editor::Panel p : g.panels) ++seen[static_cast<std::size_t>(p)];
    for (std::size_t i = 0; i < seen.size(); ++i) {
        INFO("panel " << editor::panel_title(static_cast<editor::Panel>(i)));
        CHECK(seen[i] == 1);
    }
}

TEST_CASE("studio find in files: search the project, open a match, replace in all files (ADR-1144)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Find";
    REQUIRE(h.ed->create_project(proj, "Find", "3d").ok());
    h.frames(2);
    CHECK(std::string_view(editor::panel_title(editor::Panel::FindInFiles)) == "Find in Files");
    sfs::create_directories(proj / "assets/gameplay");
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary);
        f << "local glide = 2\nlocal GLIDE_MAX = 9\nreturn { glide = glide }\n";
    }
    {
        std::ofstream f(proj / "assets/gameplay/lift.luau", std::ios::binary);
        f << "local glide = 4\n";
    }

    h.ed->open_find_in_files("glide");
    CHECK(h.ed->panel_open(editor::Panel::FindInFiles));
    auto& f = h.ed->find_in_files();
    f.include = "*.luau";
    REQUIRE(h.ed->run_find_in_files().ok());
    REQUIRE(f.report);
    CHECK(f.report->matches.size() == 5); // case folded: GLIDE_MAX too (a word the 3d template scripts never use)
    CHECK(f.report->files_matched == 2);
    h.frames(2); // the panel draws its results

    f.match_case = true;
    f.whole_word = true;
    REQUIRE(h.ed->run_find_in_files().ok());
    CHECK(f.report->matches.size() == 4);
    const auto& first = f.report->matches.front();
    CHECK(first.file == "assets/gameplay/door.luau");
    CHECK(first.line == 1);
    CHECK(first.column == 7);

    // Opening a script match lands in the Script Editor at its line.
    REQUIRE(h.ed->studio_script_editor());
    REQUIRE(h.ed->open_find_result(first).ok());
    CHECK(h.ed->script_cursor("gameplay/door.luau").first == 1);

    // A tab with unsaved edits is skipped; the other file is rewritten.
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "local glide = 3\n").ok());
    f.replacement = "velocity";
    std::vector<std::string> skipped;
    auto r = h.ed->replace_in_project(&skipped);
    REQUIRE(r);
    CHECK(r->replacements == 1);
    REQUIRE(skipped.size() == 1);
    CHECK(skipped.front() == "assets/gameplay/door.luau");
    CHECK(*fs::read_text(proj / "assets/gameplay/lift.luau") == "local velocity = 4\n");

    // Saved, the tab follows the rewritten file.
    REQUIRE(h.ed->revert_script("gameplay/door.luau").ok());
    r = h.ed->replace_in_project(&skipped);
    REQUIRE(r);
    CHECK(r->replacements == 3);
    CHECK(skipped.empty());
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    h.ed->poll_script_files();
    CHECK(h.ed->script_text("gameplay/door.luau") == "local velocity = 2\nlocal GLIDE_MAX = 9\nreturn { velocity = velocity }\n");
    CHECK(f.report->matches.empty());

    // An invalid pattern is an error shown in the panel, not a crash.
    f.regex = true;
    f.query = "(";
    CHECK_FALSE(h.ed->run_find_in_files().ok());
    CHECK_FALSE(f.error.empty());
    h.frames(1);

    // The panel searches on a worker thread (ADR-1307): the result arrives on a later frame,
    // a bad pattern still ends as the panel's error, and a cancelled search never lands.
    f.regex = false;
    f.match_case = false;
    f.whole_word = false;
    f.query = "velocity";
    REQUIRE(h.ed->run_find_in_files().ok());
    const std::size_t expect = f.report->matches.size();
    REQUIRE(expect > 0);
    f.report.reset();
    REQUIRE(h.ed->start_find_in_files().ok());
    CHECK(h.ed->find_in_files_running());
    h.frames(1); // the panel draws "Searching..."
    if (h.ed->find_in_files_running()) CHECK(h.ed->wait_for_find_in_files());
    CHECK_FALSE(h.ed->find_in_files_running());
    CHECK_FALSE(h.ed->wait_for_find_in_files());
    REQUIRE(f.report);
    CHECK(f.report->matches.size() == expect);
    CHECK(f.error.empty());
    f.query = "never_in_any_file_xyz";
    REQUIRE(h.ed->start_find_in_files().ok());
    h.ed->cancel_find_in_files();
    CHECK_FALSE(h.ed->find_in_files_running());
    h.frames(2);
    CHECK(f.report->matches.size() == expect); // the cancelled search did not replace the results
    // Cancel interrupts the walk (ADR-1355): with thousands of files the abandoned search ends
    // Cancelled instead of reading on to the end.
    for (int i = 0; i < 3000; ++i) {
        std::ofstream out(proj / "assets" / ("filler_" + std::to_string(i) + ".txt"));
        out << "filler text " << i << "\n";
    }
    (void)h.ed->wait_for_abandoned_finds(); // the search cancelled above, if it is still running
    REQUIRE(h.ed->start_find_in_files().ok());
    h.ed->cancel_find_in_files();
    // Usually 1. A preempted main thread can let the worker read all 3000 small files before
    // Cancel lands (seen once on a loaded macOS runner), so 0 is allowed here; the deterministic
    // cancel checks are the text_search tests (ADR-1355, ADR-1476).
    CHECK(h.ed->wait_for_abandoned_finds() <= 1);
    CHECK(h.ed->wait_for_abandoned_finds() == 0);
    for (int i = 0; i < 3000; ++i) sfs::remove(proj / "assets" / ("filler_" + std::to_string(i) + ".txt"));
    f.regex = true;
    f.query = "(";
    REQUIRE(h.ed->start_find_in_files().ok());
    (void)h.ed->wait_for_find_in_files();
    CHECK_FALSE(f.error.empty());
}

TEST_CASE("studio asset audit: sizes, unused assets and selecting them (ADR-1145)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Audit";
    REQUIRE(h.ed->create_project(proj, "Audit", "3d").ok());
    h.frames(2);
    CHECK(std::string_view(editor::panel_title(editor::Panel::AssetAudit)) == "Asset Audit");
    h.ed->show_panel(editor::Panel::AssetAudit);
    h.frames(2); // the panel builds the audit when it opens
    REQUIRE(h.ed->asset_audit());
    const auto& a = *h.ed->asset_audit();
    CHECK(a.assets.size() > 0);
    CHECK(a.packed_bytes > 0);
    for (std::size_t i = 1; i < a.assets.size(); ++i) CHECK(a.assets[i - 1].packed_bytes >= a.assets[i].packed_bytes);

    const std::size_t unused = a.unused;
    const std::size_t picked = h.ed->select_unused_assets();
    CHECK(picked == unused);
    if (unused > 0) CHECK(h.ed->selected_assets().size() == unused);
    h.frames(1);

    // Closing the panel drops the audit; it is measured again on the next open.
    h.ed->set_panel_open(editor::Panel::AssetAudit, false);
    h.frames(1);
    CHECK_FALSE(h.ed->asset_audit());
}

TEST_CASE("studio viewport icons: lights and cameras are drawn and clicked as icons (ADR-1146)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Icons", "Icons", "empty").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity lamp = h.ed->create_entity(editor::Primitive::PointLight);
    REQUIRE_FALSE(lamp.is_null());
    // Put the lamp between the editor camera and what it looks at: centred and nearest.
    h.ed->camera().target = {0.0f, 0.0f, 0.0f};
    const math::Vec3 eye = h.ed->camera().camera3d().position;
    s.world().get<scene::Transform>(lamp)->position = eye * 0.5f;
    s.update_transforms();
    const math::Vec2 size{640.0f, 360.0f};
    auto icons = h.ed->viewport_icons(size);
    const Uuid lamp_id = s.uuid(lamp);
    auto it = icons.begin();
    while (it != icons.end() && !(it->entity == lamp_id)) ++it;
    REQUIRE(it != icons.end());
    CHECK(it->kind == editor::Editor::ViewportIconKind::Light);
    CHECK(it->pixel.x == doctest::Approx(320.0f).epsilon(0.02));
    CHECK(it->size >= 14.0f);
    CHECK(it->size <= 26.0f);
    for (std::size_t i = 1; i < icons.size(); ++i) CHECK(icons[i - 1].distance >= icons[i].distance);

    // A click on the icon picks the lamp even though it has no mesh.
    CHECK(h.ed->pick(it->pixel, size) == lamp);
    h.ed->select(lamp, false);
    h.frames(2); // drawn, the selected one in the accent colour

    // ADR-1209: a fog volume (no mesh) gets an icon; a cube that is also a trigger does not,
    // since its mesh is already clickable.
    const scene::Entity fog = h.ed->create_entity(editor::Primitive::FogVolume);
    REQUIRE_FALSE(fog.is_null());
    const scene::Entity cube = h.ed->create_entity(editor::Primitive::Cube);
    s.world().add<script::TriggerComponent>(cube);
    s.update_transforms();
    const auto kind_of = [&](scene::Entity e) -> int {
        for (const auto& ic : h.ed->viewport_icons(size))
            if (ic.entity == s.uuid(e)) return static_cast<int>(ic.kind);
        return -1;
    };
    CHECK(kind_of(fog) == static_cast<int>(editor::Editor::ViewportIconKind::FogVolume));
    CHECK(kind_of(cube) == -1);
    s.world().remove<scene::MeshRendererComponent>(cube);
    CHECK(kind_of(cube) == static_cast<int>(editor::Editor::ViewportIconKind::Trigger));
    h.frames(1);

    // Show > Icons off hides them all.
    h.ed->set_show_viewport_icons(false);
    CHECK(h.ed->viewport_icons(size).empty());
    h.ed->set_show_viewport_icons(true);
    CHECK_FALSE(h.ed->viewport_icons(size).empty());
}

TEST_CASE("studio viewport icons: scripted objects and plugin components get icons, and a script picks its glyph (ADR-1628)") {
    using E = editor::Editor;
    CHECK(E::script_icon_directive("--!icon rocket\nreturn {}") == "rocket");
    CHECK(E::script_icon_directive("--!strict\n  --!icon: Camera\r\nreturn {}") == "camera");
    CHECK(E::script_icon_directive("--!icon = \"lock\"\n") == "lock");
    CHECK(E::script_icon_directive("--!icon spaceship\n").empty()); // not a known glyph
    CHECK(E::script_icon_directive("--!iconic rocket\n").empty());
    CHECK(E::script_icon_directive("local x = 1 --!icon rocket\n").empty());
    std::string late;
    for (int i = 0; i < 40; ++i) late += "-- filler\n";
    CHECK(E::script_icon_directive(late + "--!icon rocket\n").empty()); // only the first 30 lines
    CHECK(E::viewport_icon_glyphs().size() >= 20);

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ScriptIcons", "ScriptIcons", "empty").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const auto scripts = h.ed->assets()->assets_dir() / "scripts";
    std::filesystem::create_directories(scripts);
    REQUIRE(fs::write_text_atomic(scripts / "spawner.luau", "--!strict\n--!icon rocket\nreturn {}\n").ok());
    REQUIRE(fs::write_text_atomic(scripts / "plain.luau", "return {}\n").ok());
    h.ed->camera().target = {0.0f, 0.0f, 0.0f};
    const math::Vec3 eye = h.ed->camera().camera3d().position;
    const auto place = [&](const char* name, float dx) {
        const scene::Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->position = eye * 0.5f + math::Vec3{dx, 0, 0};
        return e;
    };
    const scene::Entity spawner = place("Spawner", -0.5f);
    s.world().add<script::ScriptComponent>(spawner).script = "scripts/spawner.luau";
    const scene::Entity plain = place("Plain", 0.0f);
    s.world().add<script::ScriptComponent>(plain).script = "scripts/plain.luau";
    const scene::Entity custom = place("Custom", 0.5f);
    s.world().add<scene::UnknownComponents>(custom).components.emplace_back("MyGame.Waypoint", json::Value::object());
    const scene::Entity empty = place("Empty", 0.25f);
    s.update_transforms();
    const math::Vec2 size{640.0f, 360.0f};
    const auto find = [&](scene::Entity e) -> std::optional<E::ViewportIcon> {
        for (const auto& ic : h.ed->viewport_icons(size))
            if (ic.entity == s.uuid(e)) return ic;
        return std::nullopt;
    };
    auto a = find(spawner);
    REQUIRE(a);
    CHECK(a->kind == E::ViewportIconKind::Script);
    CHECK(a->glyph == "rocket");
    auto b = find(plain);
    REQUIRE(b);
    CHECK(b->kind == E::ViewportIconKind::Script);
    CHECK(b->glyph.empty());
    auto c = find(custom);
    REQUIRE(c);
    CHECK(c->kind == E::ViewportIconKind::Plugin);
    CHECK_FALSE(find(empty));
    CHECK(h.ed->pick(a->pixel, size) == spawner);
    h.frames(2); // drawn

    // Editing the script's directive changes the icon on the next look.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(fs::write_text_atomic(scripts / "spawner.luau", "--!icon lock\nreturn {}\n").ok());
    std::filesystem::last_write_time(scripts / "spawner.luau", std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));
    a = find(spawner);
    REQUIRE(a);
    CHECK(a->glyph == "lock");
    // A mesh makes the object clickable, so the icon goes.
    (void)s.world().add<scene::MeshRendererComponent>(spawner);
    CHECK_FALSE(find(spawner));
}

TEST_CASE("studio viewport icons: an icon behind a mesh is faded and the mesh takes the click (ADR-1502)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "IconDepth", "IconDepth", "empty").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    h.ed->camera().target = {0.0f, 0.0f, 0.0f};
    const math::Vec3 eye = h.ed->camera().camera3d().position;
    const math::Vec3 toward = math::normalize(math::Vec3{0, 0, 0} - eye);
    const math::Vec2 size{640.0f, 360.0f};
    // A lamp straight ahead, 2 m past the origin, and a wall (a scaled cube) at the origin in between.
    const scene::Entity lamp = h.ed->create_entity(editor::Primitive::PointLight);
    REQUIRE_FALSE(lamp.is_null());
    s.world().get<scene::Transform>(lamp)->position = toward * 2.0f;
    const scene::Entity wall = h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(wall.is_null());
    s.world().get<scene::Transform>(wall)->position = {0, 0, 0};
    s.world().get<scene::Transform>(wall)->scale = {2, 2, 2};
    s.update_transforms();
    const auto icon_of = [&](scene::Entity e) -> std::optional<editor::Editor::ViewportIcon> {
        for (const auto& ic : h.ed->viewport_icons(size))
            if (ic.entity == s.uuid(e)) return ic;
        return std::nullopt;
    };
    auto ic = icon_of(lamp);
    REQUIRE(ic);
    CHECK(ic->occluded);
    CHECK(h.ed->pick(ic->pixel, size) == wall); // the visible wall, not the light behind it
    h.frames(1); // drawn faded

    // Moved in front of the wall it is clickable again.
    s.world().get<scene::Transform>(lamp)->position = eye * 0.5f;
    s.update_transforms();
    ic = icon_of(lamp);
    REQUIRE(ic);
    CHECK(h.ed->pick(ic->pixel, size) == lamp);
    CHECK_FALSE(h.ed->viewport_icon_occluded(*ic, size));
    CHECK_FALSE(icon_of(lamp)->occluded);

    // A bulb inside its own lamp-shade mesh (its parent) is not hidden by that mesh. The lamp
    // moves out of the way first: it sits on the same line of sight, in front of the shade.
    s.world().get<scene::Transform>(lamp)->position = {1000, 1000, 1000};
    const scene::Entity shade = h.ed->create_entity(editor::Primitive::Sphere);
    const scene::Entity bulb = h.ed->create_entity(editor::Primitive::PointLight);
    REQUIRE(s.set_parent(bulb, shade));
    s.world().get<scene::Transform>(shade)->position = eye * 0.4f;
    s.world().get<scene::Transform>(bulb)->position = {0, 0, 0};
    s.update_transforms();
    ic = icon_of(bulb);
    REQUIRE(ic);
    CHECK_FALSE(ic->occluded);
    CHECK(h.ed->pick(ic->pixel, size) == bulb);
}

TEST_CASE("studio background tasks: running jobs are listed with progress, shown and cancelled (ADR-1147, ADR-1202)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Tasks", "Tasks", "empty").ok());
    auto* q = h.ed->import_queue();
    REQUIRE(q != nullptr);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    using K = editor::Editor::BackgroundTaskKind;
    const auto has = [&](K kind) {
        for (const auto& t : h.ed->background_tasks())
            if (t.kind == kind) return true;
        return false;
    };
    CHECK_FALSE(has(K::Import));
    CHECK_FALSE(h.ed->cancel_background_task(K::Import).ok()); // nothing to cancel
    CHECK(h.ed->cancel_background_task(K::VcsPull).error().code == ErrorCode::Unsupported);
    // The project check can be cancelled; the Problems panel keeps what it had (ADR-1217).
    h.ed->check_project();
    REQUIRE(h.ed->checking_project());
    CHECK(h.ed->cancel_background_task(K::ProjectCheck).ok());
    CHECK_FALSE(h.ed->checking_project());
    CHECK_FALSE(h.ed->cancel_background_task(K::ProjectCheck).ok());
    h.ed->check_project(); // a new check can start while the cancelled one finishes unseen
    h.ed->wait_for_project_check();
    CHECK_FALSE(h.ed->checking_project());
    h.ed->clear_finished_background_tasks();

    const sfs::path tex = h.ed->project()->root() / "assets" / "textures";
    sfs::create_directories(tex);
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(tex / "a.png", *png).ok());
    REQUIRE(fs::write_atomic(tex / "b.png", *png).ok());
    q->set_paused(true);
    REQUIRE(h.ed->reimport_assets().ok());
    const auto tasks = h.ed->background_tasks();
    REQUIRE_FALSE(tasks.empty());
    const auto& imp = tasks.front();
    CHECK(imp.kind == K::Import);
    CHECK(imp.label == "Importing assets");
    CHECK(imp.fraction >= 0.0f);
    CHECK(imp.fraction < 1.0f);
    CHECK(imp.cancellable);
    CHECK(imp.detail.find(" of ") != std::string::npos);
    h.frames(2); // the status bar shows the task button

    h.ed->show_background_task(K::Import);
    CHECK(h.ed->panel_open(editor::Panel::ImportQueue));
    h.ed->clear_finished_background_tasks();
    CHECK(h.ed->cancel_background_task(K::Import).ok());
    CHECK_FALSE(q->progress().busy());
    CHECK_FALSE(has(K::Import));
    // The cancelled import is kept as recently finished, with its last detail (ADR-1202).
    REQUIRE(h.ed->finished_background_tasks().size() == 1);
    CHECK(h.ed->finished_background_tasks().front().kind == K::Import);
    CHECK(h.ed->finished_background_tasks().front().detail.find(" of ") != std::string::npos);
    CHECK(h.ed->finished_background_tasks().front().seconds >= 0.0);
    h.frames(2); // the status bar shows "Done: Importing assets"
    (void)h.ed->background_tasks();
    CHECK(h.ed->finished_background_tasks().size() == 1); // noted once, not every frame
    h.ed->clear_finished_background_tasks();
    CHECK(h.ed->finished_background_tasks().empty());
    q->set_paused(false);
    for (int k = 0; k < static_cast<int>(K::Count); ++k)
        CHECK(std::string(editor::Editor::background_task_name(static_cast<K>(k))).size() > 3);
}

TEST_CASE("studio background tasks: finished tasks keep how they ended (ADR-1635)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Outcomes", "Outcomes", "empty").ok());
    auto& ed = *h.ed;
    CHECK(ed.wait_for_imports(std::chrono::minutes(2)));
    using K = editor::Editor::BackgroundTaskKind;
    using O = editor::Editor::BackgroundTaskOutcome;
    (void)ed.background_tasks();
    ed.clear_finished_background_tasks();

    // A check that runs to the end is Done with its counts.
    ed.check_project();
    REQUIRE(ed.checking_project());
    (void)ed.background_tasks(); // listed while running
    ed.wait_for_project_check();
    (void)ed.background_tasks();
    REQUIRE(ed.finished_background_tasks().size() == 1);
    const auto& done = ed.finished_background_tasks().front();
    CHECK(done.kind == K::ProjectCheck);
    CHECK((done.outcome == O::Done || done.outcome == O::Failed));
    CHECK_FALSE(done.result.empty());
    REQUIRE(ed.problems());
    CHECK((done.outcome == O::Failed) == (ed.problems()->errors() > 0));

    // A cancelled one says so.
    ed.check_project();
    (void)ed.background_tasks();
    REQUIRE(ed.cancel_background_task(K::ProjectCheck).ok());
    (void)ed.background_tasks();
    REQUIRE(ed.finished_background_tasks().size() == 2);
    CHECK(ed.finished_background_tasks().front().outcome == O::Cancelled);
    CHECK(ed.finished_background_tasks().front().result.find("previous results") != std::string::npos);

    // An import batch reports its counts; a cancelled one is Cancelled.
    const sfs::path tex = ed.project()->root() / "assets" / "textures";
    sfs::create_directories(tex);
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(tex / "a.png", *png).ok());
    REQUIRE(fs::write_atomic(tex / "b.png", *png).ok());
    auto* q = ed.import_queue();
    REQUIRE(q);
    q->set_paused(true);
    REQUIRE(ed.reimport_assets().ok());
    (void)ed.background_tasks();
    REQUIRE(ed.cancel_background_task(K::Import).ok());
    (void)ed.background_tasks();
    REQUIRE(ed.finished_background_tasks().size() == 3);
    CHECK(ed.finished_background_tasks().front().kind == K::Import);
    CHECK(ed.finished_background_tasks().front().outcome == O::Cancelled);
    CHECK(ed.finished_background_tasks().front().result.find("cancelled") != std::string::npos);
    q->set_paused(false);

    // The popup draws every outcome; the names are distinct.
    h.frames(2);
    CHECK(std::string(editor::Editor::background_task_outcome_name(O::Done)) == "Done");
    CHECK(std::string(editor::Editor::background_task_outcome_name(O::Failed)) == "Failed");
    CHECK(std::string(editor::Editor::background_task_outcome_name(O::Cancelled)) == "Cancelled");
    CHECK(std::string(editor::Editor::background_task_outcome_name(O::Unknown)) == "Finished");
}

TEST_CASE("studio notification history is saved per project and comes back when it reopens (ADR-1522)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Kept", "Kept", "empty").ok());
    auto& ed = *h.ed;
    const auto file = h.dir / "Kept" / ".gamut" / "notifications.json";
    ed.clear_notifications();
    ed.save_notification_history();
    CHECK_FALSE(std::filesystem::exists(file)); // nothing to remember
    ed.notify("Baked lighting");
    ed.notify("Shader compile failed", true);
    ed.notify("Shader compile failed", true);
    ed.notify_file("Exported the game", h.dir / "Kept" / "build");
    ed.notify("Imported 3 models", "Open", [] {}); // a button that needs this session
    const auto stamp = ed.notifications()[0].at;
    // Saved two seconds after a change, without closing anything.
    for (int i = 0; i < 160 && !std::filesystem::exists(file); ++i) h.frames(1);
    REQUIRE(std::filesystem::exists(file));
    ed.close_project();
    CHECK(ed.notifications().empty()); // the next project starts from its own history

    REQUIRE(ed.open_project(h.dir / "Kept").ok());
    const auto& n = ed.notifications();
    std::size_t earlier = 0;
    const editor::Editor::Notification* baked = nullptr;
    const editor::Editor::Notification* shader = nullptr;
    const editor::Editor::Notification* exported = nullptr;
    const editor::Editor::Notification* imported = nullptr;
    for (const auto& r : n) {
        earlier += r.earlier ? 1 : 0;
        if (r.text == "Baked lighting") baked = &r;
        if (r.text == "Shader compile failed") shader = &r;
        if (r.text == "Exported the game") exported = &r;
        if (r.text == "Imported 3 models") imported = &r;
    }
    REQUIRE(baked);
    REQUIRE(shader);
    REQUIRE(exported);
    REQUIRE(imported);
    CHECK(earlier >= 4);
    CHECK(baked->earlier);
    CHECK(std::chrono::abs(baked->at - stamp) < std::chrono::milliseconds(2));
    CHECK(shader->error);
    CHECK(shader->count == 2);
    REQUIRE(exported->actions.size() == 1); // Show in Folder comes back
    CHECK(exported->actions[0].label == "Show in Folder");
    CHECK(exported->file == (h.dir / "Kept" / "build").string());
    CHECK(imported->actions.empty()); // its button needed the old session
    CHECK(n.back().text == "Opened project Kept"); // this session's rows stay newest
    CHECK_FALSE(n.back().earlier);
    // Earlier rows are not unread, and a repeat groups into its earlier row.
    CHECK(ed.unread_notification_errors() == 0);
    ed.notify("Baked lighting");
    CHECK(n.back().text == "Baked lighting");
    CHECK(n.back().count == 2);
    CHECK_FALSE(n.back().earlier);
    h.frames(2); // the popup's Earlier sessions part draws when open; the status bar draws now
    // Clear forgets it on disk too.
    ed.clear_notifications();
    ed.save_notification_history();
    CHECK_FALSE(std::filesystem::exists(file));
}

TEST_CASE("studio notification history: messages are kept with their time and unread counts (ADR-1148, ADR-1199)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Notes", "Notes", "empty").ok());
    h.ed->clear_notifications();
    CHECK(h.ed->notifications().empty());
    CHECK(h.ed->unread_notifications() == 0);
    const auto before = std::chrono::system_clock::now();
    h.ed->notify("Saved scene");
    h.ed->notify("Export failed: disk full", true);
    h.ed->notify(std::string(300, 'x') + "\nsecond line");
    REQUIRE(h.ed->notifications().size() == 3);
    CHECK(h.ed->notifications()[0].text == "Saved scene");
    CHECK_FALSE(h.ed->notifications()[0].error);
    CHECK(h.ed->notifications()[1].error);
    CHECK(h.ed->notifications()[1].at >= before);
    CHECK(h.ed->unread_notifications() == 3);
    CHECK(h.ed->unread_notification_errors() == 1);
    h.frames(2); // the status bar draws the latest one (long and multi-line) and the unread count
    h.ed->mark_notifications_read();
    CHECK(h.ed->unread_notifications() == 0);
    CHECK(h.ed->unread_notification_errors() == 0);
    CHECK(h.ed->notifications().size() == 3);
    for (int i = 0; i < 250; ++i) h.ed->notify(std::format("message {}", i));
    CHECK(h.ed->notifications().size() == 200); // oldest dropped
    CHECK(h.ed->notifications().back().text == "message 249");
    // Repeats of the latest message are grouped into one row (ADR-1199); a different message,
    // or the same text with another severity, starts a new row.
    h.ed->clear_notifications();
    for (int i = 0; i < 5; ++i) h.ed->notify("Shader compile failed", true);
    REQUIRE(h.ed->notifications().size() == 1);
    CHECK(h.ed->notifications().back().count == 5);
    CHECK(h.ed->unread_notifications() == 5);
    CHECK(h.ed->unread_notification_errors() == 5);
    h.ed->notify("Shader compile failed");
    h.ed->notify("Saved scene");
    // ADR-1446: a repeat of an earlier row groups into it too, and the row moves to the end.
    h.ed->notify("Shader compile failed", true);
    REQUIRE(h.ed->notifications().size() == 3);
    CHECK(h.ed->notifications().back().count == 6);
    CHECK(h.ed->notifications().back().error);
    CHECK(h.ed->notifications().back().first_at <= h.ed->notifications().back().at);
    CHECK(h.ed->notifications()[0].text == "Shader compile failed");
    CHECK_FALSE(h.ed->notifications()[0].error); // the info message keeps its own row
    CHECK(h.ed->notifications()[1].text == "Saved scene");
    h.ed->clear_notifications();
    for (int i = 0; i < 3; ++i) {
        h.ed->notify("A");
        h.ed->notify("B");
    }
    REQUIRE(h.ed->notifications().size() == 2); // A, B, A, B, A, B keeps two rows
    CHECK(h.ed->notifications()[0].text == "A");
    CHECK(h.ed->notifications()[0].count == 3);
    CHECK(h.ed->notifications()[1].text == "B");
    CHECK(h.ed->notifications()[1].count == 3);
    CHECK(h.ed->unread_notifications() == 6);
    h.frames(1); // the grouped row and the status bar's repeat count draw
    h.ed->clear_notifications();
    CHECK(h.ed->notifications().empty());
    h.frames(1);

    // ADR-1212: a notification can carry one button; it runs from the history and status bar.
    int runs = 0;
    h.ed->notify("Exported the game", "Show in Folder", [&runs] { ++runs; });
    REQUIRE(h.ed->notifications().back().actions.size() == 1);
    CHECK(h.ed->notifications().back().actions[0].label == "Show in Folder");
    CHECK(h.ed->run_notification_action(0));
    CHECK(runs == 1);
    h.ed->notify("plain message");
    CHECK_FALSE(h.ed->run_notification_action(0));
    CHECK(h.ed->run_notification_action(1)); // the earlier one still has its button
    CHECK(runs == 2);
    CHECK_FALSE(h.ed->run_notification_action(10000));
    // ADR-1446: several buttons, run by index; empty ones are dropped and at most three are kept.
    int opened = 0, shown = 0;
    h.ed->notify("Built the player", {{"Open", [&opened] { ++opened; }}, {"", [] {}}, {"Show in Folder", [&shown] { ++shown; }},
                                      {"Copy Path", [] {}}, {"Fourth", [] {}}});
    const auto& acts = h.ed->notifications().back().actions;
    REQUIRE(acts.size() == 3);
    CHECK(acts[0].label == "Open");
    CHECK(acts[1].label == "Show in Folder");
    CHECK(acts[2].label == "Copy Path");
    CHECK(h.ed->run_notification_action(0, 1));
    CHECK(shown == 1);
    CHECK(h.ed->run_notification_action(0, 0));
    CHECK(opened == 1);
    CHECK_FALSE(h.ed->run_notification_action(0, 3));
    // A plain repeat keeps the buttons; a repeat with buttons replaces them.
    h.ed->notify("Built the player");
    CHECK(h.ed->notifications().back().actions.size() == 3);
    h.ed->notify("Built the player", "Run", [] {});
    REQUIRE(h.ed->notifications().back().actions.size() == 1);
    CHECK(h.ed->notifications().back().actions[0].label == "Run");
    h.frames(1);
}

TEST_CASE("studio script navigation: go to definition, references and rename (ADR-1149)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Nav", "Nav", "empty").ok());
    const sfs::path proj = h.ed->project()->root();
    sfs::create_directories(proj / "assets/scripts/lib");
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/lib/util.luau", "local M = {}\nfunction M.clamp_speed(v)\n    return v\nend\nreturn M\n").ok());
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/enemy.luau", "local Enemy = {}\n\nfunction Enemy:chase(target)\n    return target\nend\n\nreturn Enemy\n").ok());
    const std::string mover = "local util = require(\"./lib/util\")\n"
                              "local speed = 2\n"
                              "local function step(dt)\n"
                              "    return util.clamp_speed(dt * speed)\n"
                              "end\n"
                              "function update(self, dt)\n"
                              "    self.enemy:chase(step(dt))\n"
                              "end\n";
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/mover.luau", mover).ok());
    REQUIRE(h.ed->edit_in_studio("scripts/mover.luau").ok());
    h.frames(1);

    // A local in the same script: the caret moves to its declaration.
    auto def = h.ed->go_to_definition("scripts/mover.luau", 4, 34);
    REQUIRE(def.ok());
    CHECK(*def == "scripts/mover.luau");
    h.frames(1);
    CHECK(h.ed->script_cursor("scripts/mover.luau") == std::pair(2, 7));

    // A member another script defines opens that script at the function.
    auto other = h.ed->go_to_definition("scripts/mover.luau", 7, 17);
    REQUIRE(other.ok());
    CHECK(*other == "scripts/enemy.luau");
    h.frames(1);
    CHECK(h.ed->script_cursor("scripts/enemy.luau").first == 3);

    // require("./lib/util") opens the module.
    auto mod = h.ed->go_to_definition("scripts/mover.luau", 1, 26);
    REQUIRE(mod.ok());
    CHECK(*mod == "scripts/lib/util.luau");
    CHECK_FALSE(h.ed->go_to_definition("scripts/mover.luau", 4, 5).ok()); // the `return` keyword

    // References and rename.
    auto refs = h.ed->script_symbol_at("scripts/mover.luau", 2, 8);
    REQUIRE(refs.ok());
    CHECK(refs->references.size() == 2);
    auto n = h.ed->rename_script_symbol("scripts/mover.luau", 2, 8, "top_speed");
    REQUIRE(n.ok());
    CHECK(*n == 2);
    CHECK(h.ed->script_text("scripts/mover.luau").find("dt * top_speed") != std::string::npos);
    CHECK(h.ed->script_modified("scripts/mover.luau"));
    CHECK_FALSE(h.ed->rename_script_symbol("scripts/mover.luau", 7, 17, "follow").ok()); // a member
    CHECK_FALSE(h.ed->rename_script_symbol("scripts/mover.luau", 2, 8, "local").ok());   // a keyword
    h.frames(2);
}

TEST_CASE("studio script hover documentation and signature help (ADR-1150)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Docs", "Docs", "empty").ok());
    const sfs::path proj = h.ed->project()->root();
    sfs::create_directories(proj / "assets/scripts");
    const std::string src = "local M = {}\n"
                            "function M:update(dt)\n"
                            "    local p = scene.find(\"Player\")\n"
                            "    self.entity:set(\"Light\", {intensity = 2}, \n"
                            "end\n"
                            "return M\n";
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/docs.luau", src).ok());
    REQUIRE(h.ed->edit_in_studio("scripts/docs.luau").ok());
    h.frames(1);

    const script::ApiDoc* d = h.ed->script_doc_at("scripts/docs.luau", 3, 22);
    REQUIRE(d != nullptr);
    CHECK(d->symbol == "scene.find");
    const script::ApiDoc* cb = h.ed->script_doc_at("scripts/docs.luau", 2, 13);
    REQUIRE(cb != nullptr);
    CHECK(cb->symbol == "M:update");
    CHECK(h.ed->script_doc_at("scripts/docs.luau", 1, 3) == nullptr); // `local`
    CHECK(h.ed->script_doc_at("missing.luau", 1, 1) == nullptr);

    // Inside the table argument of entity:set: the second parameter.
    REQUIRE(h.ed->set_script_cursor("scripts/docs.luau", 4, 31).ok());
    h.frames(1);
    script::SignatureHelp s = h.ed->script_signature_help("scripts/docs.luau");
    REQUIRE(s.doc != nullptr);
    CHECK(s.doc->symbol == "entity:set");
    CHECK(s.argument == 1);
    CHECK(s.parameter == "fields");
    REQUIRE(h.ed->set_script_cursor("scripts/docs.luau", 5, 1).ok());
    h.frames(1);
    CHECK(h.ed->script_signature_help("scripts/docs.luau").doc == nullptr);
    h.frames(2);
}

TEST_CASE("studio reference viewer: graph of users and dependencies (ADR-1152)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ref View", "Ref View", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    std::ofstream(root / "assets" / "scripts" / "spin.luau") << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const auto e = h.ed->create_entity(editor::Primitive::Empty);
    auto& w = h.ed->active_scene().world();
    w.add<script::ScriptComponent>(e);
    w.get<script::ScriptComponent>(e)->script = "scripts/spin.luau";
    REQUIRE(h.ed->save_scene().ok());

    CHECK(std::string_view(editor::panel_title(editor::Panel::ReferenceViewer)) == "Reference Viewer");
    CHECK_FALSE(h.ed->open_reference_viewer("").ok());
    REQUIRE(h.ed->open_reference_viewer("assets/scripts/spin.luau").ok());
    // The index is read on a worker thread (ADR-1536); Studio keeps drawing meanwhile.
    CHECK(h.ed->reference_viewer_busy());
    h.ed->wait_reference_viewer();
    CHECK_FALSE(h.ed->reference_viewer_busy());
    REQUIRE(h.ed->reference_viewer_graph());
    const auto& g = *h.ed->reference_viewer_graph();
    REQUIRE_FALSE(g.nodes.empty());
    CHECK(g.nodes[0].file == "assets/scripts/spin.luau");
    CHECK(g.find(h.ed->scene_path()) != std::string::npos);
    CHECK(g.min_depth() < 0);
    h.frames(2);

    // No user steps: only the script and what it uses remain.
    h.ed->set_reference_viewer_depths(0, 2);
    REQUIRE(h.ed->reference_viewer_graph());
    CHECK(h.ed->reference_viewer_graph()->find(h.ed->scene_path()) == std::string::npos);
    h.ed->refresh_reference_viewer();
    CHECK(h.ed->reference_viewer_busy());
    REQUIRE(h.ed->reference_viewer_graph()); // the old graph stays until the new index arrives
    h.frames(1);
    h.ed->wait_reference_viewer();
    REQUIRE(h.ed->reference_viewer_graph());
    CHECK(h.ed->reference_viewer_graph()->find(h.ed->scene_path()) == std::string::npos);
    // Opening another file reuses the index: no new read.
    REQUIRE(h.ed->open_reference_viewer(h.ed->scene_path()).ok());
    CHECK_FALSE(h.ed->reference_viewer_busy());
    REQUIRE(h.ed->reference_viewer_graph());
    h.ed->set_panel_open(editor::Panel::ReferenceViewer, false);
    h.frames(1);
}

TEST_CASE("studio reference viewer: the graph zooms, fits and pans (ADR-1642)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ref Zoom", "Ref Zoom", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    std::ofstream(root / "assets" / "scripts" / "spin.luau") << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const auto e = h.ed->create_entity(editor::Primitive::Empty);
    h.ed->active_scene().world().add<script::ScriptComponent>(e);
    h.ed->active_scene().world().get<script::ScriptComponent>(e)->script = "scripts/spin.luau";
    REQUIRE(h.ed->save_scene().ok());
    REQUIRE(h.ed->open_reference_viewer("assets/scripts/spin.luau").ok());
    h.ed->wait_reference_viewer();
    REQUIRE(h.ed->reference_viewer_graph());

    using E = editor::Editor;
    CHECK(h.ed->reference_viewer_zoom() == 1.0f);
    h.ed->set_reference_viewer_zoom(5.0f);
    CHECK(h.ed->reference_viewer_zoom() == 2.0f);
    h.frames(2); // draws at double size
    h.ed->set_reference_viewer_zoom(0.01f);
    CHECK(h.ed->reference_viewer_zoom() == 0.25f);
    h.frames(2); // a quarter size, names only
    h.ed->set_reference_viewer_zoom(std::numeric_limits<float>::quiet_NaN());
    CHECK(h.ed->reference_viewer_zoom() == 1.0f);

    // Fit: shrinks a wide graph to the canvas, never enlarges a small one, and is clamped.
    CHECK(E::reference_viewer_fit_zoom({2000, 400}, {1000, 800}) == doctest::Approx(0.5f));
    CHECK(E::reference_viewer_fit_zoom({400, 1600}, {1000, 800}) == doctest::Approx(0.5f));
    CHECK(E::reference_viewer_fit_zoom({100, 100}, {1000, 800}) == 1.0f);
    CHECK(E::reference_viewer_fit_zoom({100000, 100}, {1000, 800}) == 0.25f);
    CHECK(E::reference_viewer_fit_zoom({0, 100}, {1000, 800}) == 1.0f);
    h.ed->set_reference_viewer_zoom(0.3f);
    h.ed->fit_reference_viewer();
    h.frames(2); // zooms to whatever fits the docked panel, never past full size
    CHECK(h.ed->reference_viewer_zoom() > 0.3f);
    CHECK(h.ed->reference_viewer_zoom() <= 1.0f);
    h.ed->set_panel_open(editor::Panel::ReferenceViewer, false);
    h.frames(1);
}

TEST_CASE("studio data table editor: ranges copy, paste, fill and clear like a spreadsheet (ADR-1219)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ranges", "Ranges", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_data_table("data/fruit"));
    using R = editor::Editor::DataRange;
    const auto cell = [&](std::size_t r, std::size_t c) { return h.ed->data_table()->rows[r].cells[c]; };
    h.frames(2);

    // Tab-separated text with spreadsheet quoting; rows past the end are added.
    const std::string text = "a\tApple\t2\nb\t\"Big \"\"B\"\"\"\tx\n";
    const auto wrote = h.ed->paste_data_table(R{0, 0, 0, 0}, text);
    REQUIRE(wrote);
    CHECK(*wrote == R{0, 0, 1, 2});
    REQUIRE(h.ed->data_table()->rows.size() == 2);
    CHECK(cell(0, 0) == "a");
    CHECK(cell(1, 1) == "Big \"B\"");
    CHECK(cell(1, 2) == "x"); // kept and shown red, like a typed cell
    CHECK(h.ed->data_table()->row("b") == 1);
    REQUIRE(h.ed->undo_data_table()); // one undo step
    CHECK(h.ed->data_table()->rows.size() == 1);
    CHECK(cell(0, 0) == "first");
    REQUIRE(h.ed->redo_data_table());
    CHECK(h.ed->copy_data_table_range(R{0, 0, 1, 2}) == text);

    // Too wide for the columns to the right is refused; one cell fills a range.
    CHECK_FALSE(h.ed->paste_data_table(R{0, 2, 0, 2}, "1\t2").ok());
    const auto filled = h.ed->paste_data_table(R{0, 2, 1, 2}, "7");
    REQUIRE(filled);
    CHECK(*filled == R{0, 2, 1, 2});
    CHECK(cell(0, 2) == "7");
    CHECK(cell(1, 2) == "7");
    CHECK_FALSE(h.ed->paste_data_table(R{0, 0, 0, 0}, "").ok());

    // Ranges are ordered and clamped; with a filter they cover only matching rows.
    h.ed->set_data_table_range(R{9, 2, 0, 0});
    REQUIRE(h.ed->data_table_range());
    CHECK(*h.ed->data_table_range() == R{0, 0, 1, 2});
    h.frames(2); // drawn highlighted
    h.ed->set_data_table_filter("apple");
    CHECK(h.ed->copy_data_table_range(R{0, 0, 1, 2}) == "a\tApple\t7\n");
    REQUIRE(h.ed->clear_data_table_range(R{0, 1, 1, 2}).ok());
    CHECK(cell(0, 1).empty());
    CHECK(cell(1, 1) == "Big \"B\""); // hidden by the filter, left alone
    h.ed->set_data_table_filter("");
    CHECK_FALSE(h.ed->clear_data_table_range(R{0, 0, 1, 0}).ok()); // keys are kept
    CHECK(cell(0, 0) == "a");
    h.ed->set_data_table_range(std::nullopt);
    CHECK_FALSE(h.ed->data_table_range());
    h.frames(2);
}

TEST_CASE("studio data table editor: edit, validate, undo and save (ADR-1154)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Tables", "Tables", "3d").ok());
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::DataTableEditor)) == "Data Table Editor");
    const auto id = h.ed->create_data_table("data/items");
    REQUIRE(id);
    CHECK(h.ed->data_table_path() == "data/items.vtable");
    REQUIRE(h.ed->data_table());
    CHECK(h.ed->data_table()->columns.size() == 3);
    h.frames(2);

    REQUIRE(h.ed->add_data_table_column("damage", gameplay::DataType::Int).ok());
    CHECK_FALSE(h.ed->add_data_table_column("damage", gameplay::DataType::Int).ok());
    CHECK_FALSE(h.ed->add_data_table_column("2x", gameplay::DataType::Int).ok());
    const std::size_t row = h.ed->add_data_table_row();
    CHECK(row == 1);
    REQUIRE(h.ed->set_data_table_cell(row, 0, "sword").ok());
    CHECK_FALSE(h.ed->set_data_table_cell(row, 3, "lots").ok()); // kept, shown red
    CHECK(h.ed->data_table_dirty());
    CHECK_FALSE(h.ed->save_data_table().ok());                  // refused while invalid
    REQUIRE(h.ed->set_data_table_cell(row, 3, "12").ok());
    h.frames(2);

    CHECK(h.ed->undo_data_table());
    CHECK(h.ed->data_table()->rows[row].cells[3] == "lots");
    CHECK(h.ed->redo_data_table());
    CHECK(h.ed->data_table()->rows[row].cells[3] == "12");
    REQUIRE(h.ed->sort_data_table(0).ok());
    CHECK(h.ed->data_table()->rows[0].key() == "first");
    REQUIRE(h.ed->move_data_table_row(1, -1).ok());
    CHECK(h.ed->data_table()->rows[0].key() == "sword");
    REQUIRE(h.ed->duplicate_data_table_row(0).ok());
    CHECK(h.ed->data_table()->rows[1].key() == "sword_2");
    REQUIRE(h.ed->remove_data_table_row(1).ok());
    CHECK_FALSE(h.ed->remove_data_table_column(0).ok());
    CHECK_FALSE(h.ed->set_data_table_column(0, "id", gameplay::DataType::Int).ok());
    REQUIRE(h.ed->set_data_table_column(2, "weight", gameplay::DataType::Number).ok());

    REQUIRE(h.ed->save_data_table().ok());
    CHECK_FALSE(h.ed->data_table_dirty());
    auto text = fs::read_text(h.ed->project()->root() / "assets" / "data" / "items.vtable");
    REQUIRE(text);
    auto back = gameplay::parse_data_table(*text);
    REQUIRE(back);
    CHECK(*back == *h.ed->data_table());
    CHECK(back->find("sword")->cells[3] == "12");
    CHECK(back->columns[2].name == "weight");

    // Another table cannot open over unsaved edits; a broken file opens with its error shown.
    REQUIRE(h.ed->set_data_table_cell(0, 1, "Sword").ok());
    REQUIRE(fs::write_text_atomic(h.ed->project()->root() / "assets" / "data" / "bad.vtable", "id,n:int\na,x\n").ok());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK_FALSE(h.ed->open_data_table("data/bad.vtable").ok());
    CHECK(h.ed->data_table_path() == "data/items.vtable");
    h.ed->revert_data_table();
    CHECK(h.ed->open_data_table("data/bad.vtable").error().message.find("bad.vtable:2") != std::string::npos);
    CHECK_FALSE(h.ed->data_table());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::DataTableEditor, false);
    h.frames(1);
}

TEST_CASE("studio curve editor: keys, channels, presets, undo and save (ADR-1159)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Curves", "Curves", "3d").ok());
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::CurveEditor)) == "Curve Editor");
    const auto id = h.ed->create_curve("curves/falloff");
    REQUIRE(id);
    CHECK(h.ed->curve_path() == "curves/falloff.vcurve");
    REQUIRE(h.ed->curve());
    REQUIRE(h.ed->curve()->channels.size() == 1);
    CHECK(h.ed->curve()->channels[0].keys.size() == 2);
    h.frames(2);

    // A key added without a value lies on the curve.
    const float before = h.ed->curve()->evaluate(0.25f);
    const auto k = h.ed->curve_add_key(0, 0.25f);
    REQUIRE(k);
    CHECK(*k == 1);
    CHECK(h.ed->curve()->channels[0].keys[1].value == doctest::Approx(before));
    CHECK(h.ed->curve_dirty());
    gameplay::CurveKey moved = h.ed->curve()->channels[0].keys[1];
    moved.time = 2;
    moved.value = 5;
    moved.interp = gameplay::CurveInterp::Linear;
    const auto at = h.ed->curve_set_key(0, 1, moved);
    REQUIRE(at);
    CHECK(*at == 2); // re-sorted after the key at t = 1
    moved.time = 1;
    CHECK_FALSE(h.ed->curve_set_key(0, 2, moved).ok()); // lands on another key
    gameplay::CurveKey heavy = h.ed->curve()->channels[0].keys[2];
    heavy.out_weight = 0; // ADR-1373: handle weights are above 0 and at most 1
    CHECK_FALSE(h.ed->curve_set_key(0, 2, heavy).ok());
    heavy.out_weight = 0.8f;
    REQUIRE(h.ed->curve_set_key(0, 2, heavy).ok());
    CHECK(h.ed->curve()->channels[0].keys[2].out_weight == doctest::Approx(0.8f));
    REQUIRE(h.ed->curve_set_wrap(0, gameplay::CurveWrap::Clamp, gameplay::CurveWrap::Loop).ok());
    h.frames(2);

    CHECK(h.ed->undo_curve());
    CHECK(h.ed->curve()->channels[0].post == gameplay::CurveWrap::Clamp);
    CHECK(h.ed->redo_curve());
    CHECK(h.ed->curve()->channels[0].post == gameplay::CurveWrap::Loop);

    // Channels.
    CHECK_FALSE(h.ed->curve_add_channel("2x").ok());
    CHECK_FALSE(h.ed->curve_add_channel("value").ok());
    const auto g = h.ed->curve_add_channel("glow");
    REQUIRE(g);
    CHECK(*g == 1);
    CHECK(h.ed->curve_active_channel() == 1);
    CHECK(h.ed->curve()->channels[1].keys == h.ed->curve()->channels[0].keys);
    REQUIRE(h.ed->curve_apply_preset(1, editor::Editor::CurvePreset::EaseIn).ok());
    CHECK(h.ed->curve()->channels[1].evaluate(0.5f) == doctest::Approx(0.25f)); // s^2
    REQUIRE(h.ed->curve_apply_preset(1, editor::Editor::CurvePreset::Bell).ok());
    CHECK(h.ed->curve()->channels[1].evaluate(1.0f) == doctest::Approx(0.0f));
    REQUIRE(h.ed->curve_rename_channel(1, "pulse").ok());
    CHECK_FALSE(h.ed->curve_rename_channel(1, "value").ok());
    REQUIRE(h.ed->curve_remove_key(1, 1).ok());
    h.frames(2);

    REQUIRE(h.ed->save_curve().ok());
    CHECK_FALSE(h.ed->curve_dirty());
    auto text = fs::read_text(h.ed->project()->root() / "assets" / "curves" / "falloff.vcurve");
    REQUIRE(text);
    auto back = gameplay::parse_curve(*text);
    REQUIRE(back);
    CHECK(*back == *h.ed->curve());
    CHECK(back->channel("pulse") == 1);
    REQUIRE(h.ed->curve_remove_channel(1).ok());
    CHECK_FALSE(h.ed->curve_remove_channel(0).ok()); // the last channel stays

    // Another curve cannot open over unsaved edits; a broken file opens with its error shown.
    REQUIRE(fs::write_text_atomic(h.ed->project()->root() / "assets" / "curves" / "bad.vcurve", "{\"channels\": []}\n").ok());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK_FALSE(h.ed->open_curve("curves/bad.vcurve").ok());
    CHECK(h.ed->curve_path() == "curves/falloff.vcurve");
    h.ed->revert_curve();
    CHECK(h.ed->curve()->channels.size() == 2);
    CHECK(h.ed->open_curve("curves/bad.vcurve").error().message.find("at least one channel") != std::string::npos);
    CHECK_FALSE(h.ed->curve());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::CurveEditor, false);
    h.frames(1);
}

TEST_CASE("studio curve editor: several keys are selected, moved, deleted and pasted together (ADR-1218)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "MultiKey", "MultiKey", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_curve("curves/wave"));
    for (float t : {0.25f, 0.5f, 0.75f}) REQUIRE(h.ed->curve_add_key(0, t, t * 2));
    const auto keys = [&] { return h.ed->curve()->channels[0].keys; };
    REQUIRE(keys().size() == 5);
    h.frames(2);

    // Selection is sorted, de-duplicated and keeps the primary key in it.
    h.ed->curve_select_keys({3, 1, 3, 2, 99});
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});
    h.frames(1); // the panel keeps a valid selection as it is
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});

    // A group move is one undo step and cannot pass an unselected key.
    CHECK_FALSE(h.ed->curve_move_keys(0, {1, 2}, 0.5f, 0).ok()); // key 2 would pass key 3
    CHECK_FALSE(h.ed->curve_move_keys(0, {1}, -0.3f, 0).ok());   // key 1 would pass key 0
    REQUIRE(h.ed->curve_move_keys(0, {1, 2, 3}, 0.1f, 1.0f).ok());
    CHECK(keys()[1].time == doctest::Approx(0.35f));
    CHECK(keys()[3].time == doctest::Approx(0.85f));
    CHECK(keys()[2].value == doctest::Approx(2.0f));
    CHECK(keys()[0].time == doctest::Approx(0.0f));
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].time == doctest::Approx(0.25f));
    CHECK(keys()[3].value == doctest::Approx(1.5f));
    REQUIRE(h.ed->redo_curve());

    // Copy keeps times relative to the first key; paste replaces keys at the same times.
    h.ed->curve_select_keys({1, 2});
    CHECK(h.ed->curve_copy_keys() == 2);
    const auto pasted = h.ed->curve_paste_keys(0, 0.0f);
    REQUIRE(pasted);
    CHECK(*pasted == std::vector<std::size_t>{0, 1}); // the key at t = 0 was replaced
    CHECK(keys().size() == 6);
    CHECK(keys()[0].value == doctest::Approx(1.5f));
    CHECK(keys()[1].time == doctest::Approx(0.25f));
    CHECK(h.ed->curve_selected_keys() == *pasted);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 5);
    REQUIRE(h.ed->redo_curve());

    // The system clipboard carries keys between Studio windows (ADR-1222); other text there
    // leaves the keys copied here.
    const std::string two = ImGui::GetClipboardText();
    CHECK(two.find("gamut_curve_keys") != std::string::npos);
    h.ed->curve_select_keys({5});
    REQUIRE(h.ed->curve_copy_keys() == 1);
    ImGui::SetClipboardText(two.c_str()); // "from another window"
    auto from_other = h.ed->curve_paste_keys(0, 3.0f);
    REQUIRE(from_other);
    CHECK(from_other->size() == 2);
    CHECK(keys().back().time == doctest::Approx(3.25f));
    REQUIRE(h.ed->undo_curve());
    ImGui::SetClipboardText("hello");
    from_other = h.ed->curve_paste_keys(0, 3.0f);
    REQUIRE(from_other);
    CHECK(from_other->size() == 2); // the two keys taken from the clipboard above are kept
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 6);

    // Deleting the selection is one undo step.
    REQUIRE(h.ed->curve_remove_keys(0, {0, 1, 2}).ok());
    CHECK(keys().size() == 3);
    CHECK(h.ed->curve_selected_keys().empty());
    CHECK_FALSE(h.ed->curve_remove_keys(0, {7}).ok());
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 6);

    // A bad channel is refused, and snap is a plain toggle.
    CHECK_FALSE(h.ed->curve_paste_keys(5, 0.0f).ok());
    CHECK_FALSE(h.ed->curve_snap());
    h.ed->set_curve_snap(true);
    CHECK(h.ed->curve_snap());
    h.frames(2);

    // Snap steps of your own (ADR-1308); nonsense falls back to the grid.
    CHECK(h.ed->curve_snap_step() == std::pair{0.0f, 0.0f});
    h.ed->set_curve_snap_step(0.125f, 0.5f);
    CHECK(h.ed->curve_snap_step() == std::pair{0.125f, 0.5f});
    h.frames(1); // the step fields draw
    h.ed->set_curve_snap_step(-1.0f, std::numeric_limits<float>::infinity());
    CHECK(h.ed->curve_snap_step() == std::pair{0.0f, 0.0f});

    // Modes for several keys at once, one undo step each.
    REQUIRE(keys().size() == 6);
    REQUIRE(h.ed->curve_set_keys_interp(0, {1, 2, 3}, gameplay::CurveInterp::Constant).ok());
    for (std::size_t i : {1, 2, 3}) CHECK(keys()[i].interp == gameplay::CurveInterp::Constant);
    CHECK(keys()[0].interp != gameplay::CurveInterp::Constant);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[2].interp != gameplay::CurveInterp::Constant);
    REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2}, gameplay::CurveTangent::Broken).ok());
    CHECK(keys()[1].tangent == gameplay::CurveTangent::Broken);
    CHECK(keys()[2].tangent == gameplay::CurveTangent::Broken);
    CHECK(std::isfinite(keys()[1].in_slope));
    CHECK_FALSE(h.ed->curve_set_keys_tangent(0, {}, gameplay::CurveTangent::Flat).ok());
    CHECK_FALSE(h.ed->curve_set_keys_interp(9, {0}, gameplay::CurveInterp::Linear).ok());
    // Slopes for several keys at once (ADR-1450): one undo step, Broken unless a User key keeps
    // equal sides, and the unchanged side keeps each key's own slope.
    {
        const float keep2 = keys()[2].out_slope;
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, 0.75f, std::nullopt).ok());
        CHECK(keys()[1].in_slope == 0.75f);
        CHECK(keys()[2].in_slope == 0.75f);
        CHECK(keys()[2].out_slope == keep2);
        CHECK(keys()[1].tangent == gameplay::CurveTangent::Broken);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].in_slope != 0.75f);
        REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2, 3}, gameplay::CurveTangent::User).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2, 3}, -2.0f, -2.0f).ok());
        for (std::size_t i : {1, 2, 3}) {
            CHECK(keys()[i].tangent == gameplay::CurveTangent::User);
            CHECK(keys()[i].in_slope == -2.0f);
            CHECK(keys()[i].out_slope == -2.0f);
        }
        // An Auto key given one side becomes Broken with its other side kept as it was drawn.
        REQUIRE(h.ed->curve_set_keys_tangent(0, {4}, gameplay::CurveTangent::Flat).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {3, 4}, std::nullopt, 1.0f).ok());
        CHECK(keys()[3].tangent == gameplay::CurveTangent::Broken);
        CHECK(keys()[3].in_slope == -2.0f);
        CHECK(keys()[4].tangent == gameplay::CurveTangent::Broken);
        CHECK(keys()[4].in_slope == 0.0f);
        CHECK(keys()[4].out_slope == 1.0f);
        // Merged edits (a field drag) are one undo step together.
        const float before = keys()[1].out_slope;
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, std::nullopt, 3.0f, true).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, std::nullopt, 4.0f, true).ok());
        CHECK(keys()[1].out_slope == 4.0f);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].out_slope == before);
        CHECK_FALSE(h.ed->curve_set_keys_slopes(0, {1}, std::numeric_limits<float>::quiet_NaN(), std::nullopt).ok());
        CHECK_FALSE(h.ed->curve_set_keys_slopes(0, {}, 1.0f, std::nullopt).ok());
        CHECK_FALSE(h.ed->curve_set_keys_slopes(9, {0}, 1.0f, std::nullopt).ok());
        // Handle weights for several keys (ADR-1587): cubic sides only, one undo step.
        REQUIRE(h.ed->curve_set_keys_interp(0, {1, 2, 3}, gameplay::CurveInterp::Cubic).ok());
        REQUIRE(h.ed->curve_set_keys_weights(0, {2, 3}, 0.6f, 0.2f).ok());
        CHECK(keys()[2].in_weight == 0.6f);
        CHECK(keys()[3].in_weight == 0.6f);
        CHECK(keys()[2].out_weight == 0.2f);
        CHECK(keys()[3].out_weight == 0.2f);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[2].in_weight == gameplay::kCurveDefaultWeight);
        h.frames(1); // ends the merged slope edit above
        REQUIRE(h.ed->curve_set_keys_weights(0, {2, 3}, std::nullopt, 0.5f, true).ok());
        REQUIRE(h.ed->curve_set_keys_weights(0, {2, 3}, std::nullopt, 0.7f, true).ok());
        CHECK(keys()[3].out_weight == 0.7f);
        h.ed->curve_select_keys({2, 3});
        h.frames(1); // the shared weight fields and Unweight draw
        h.ed->curve_select_keys({});
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[3].out_weight == gameplay::kCurveDefaultWeight);
        CHECK_FALSE(h.ed->curve_set_keys_weights(0, {2}, std::numeric_limits<float>::infinity(), std::nullopt).ok());
        CHECK_FALSE(h.ed->curve_set_keys_weights(0, {}, 0.5f, std::nullopt).ok());
        REQUIRE(h.ed->undo_curve()); // the Cubic segments
        // The key bar draws the shared fields for a mixed and an all-User selection.
        h.ed->curve_select_keys({1, 2, 3});
        h.frames(1);
        REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2, 3}, gameplay::CurveTangent::User).ok());
        h.frames(1);
        h.ed->curve_select_keys({});
    }
    // Easing segments (ADR-1391) are set like the others; values past the last mode are refused.
    REQUIRE(h.ed->curve_set_keys_interp(0, {1, 2}, gameplay::CurveInterp::EaseOutBounce).ok());
    CHECK(keys()[1].interp == gameplay::CurveInterp::EaseOutBounce);
    CHECK(keys()[2].interp == gameplay::CurveInterp::EaseOutBounce);
    CHECK_FALSE(h.ed->curve_set_keys_interp(0, {1}, static_cast<gameplay::CurveInterp>(gameplay::kCurveInterpCount)).ok());
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].interp != gameplay::CurveInterp::EaseOutBounce);
    // CSS steps() and cubic-bezier() segments (ADR-1417): set like the others, and a key that uses
    // one draws its parameter fields (Steps and Jump; the four Bezier numbers and Preset).
    for (const auto mode : {gameplay::CurveInterp::Steps, gameplay::CurveInterp::CubicBezier}) {
        REQUIRE(h.ed->curve_set_keys_interp(0, {1}, mode).ok());
        CHECK(keys()[1].interp == mode);
        h.ed->curve_select_keys({1});
        h.frames(2);
        CHECK(keys()[1].steps == 1u); // the defaults: one jump-end step, CSS ease
        CHECK(keys()[1].bezier == gameplay::kCurveDefaultBezier);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].interp != mode);
    }
    // CSS linear() points and springs (ADR-1440): set like the others and draw their fields; a
    // pasted CSS linear() argument list becomes the key's points as one undo step.
    for (const auto mode : {gameplay::CurveInterp::Points, gameplay::CurveInterp::Spring}) {
        REQUIRE(h.ed->curve_set_keys_interp(0, {1}, mode).ok());
        h.ed->curve_select_keys({1});
        h.frames(2);
        CHECK(keys()[1].points.size() == 2); // linear(0, 1)
        CHECK(keys()[1].spring == gameplay::kCurveDefaultSpring);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].interp != mode);
    }
    REQUIRE(h.ed->curve_set_key_css_linear(0, 1, "linear(0, 0.25 75%, 1)").ok());
    CHECK(keys()[1].interp == gameplay::CurveInterp::Points);
    CHECK(keys()[1].points == std::vector<gameplay::CurvePoint>{{0, 0}, {0.75f, 0.25f}, {1, 1}});
    h.ed->curve_select_keys({1});
    h.frames(2);
    CHECK_FALSE(h.ed->curve_set_key_css_linear(0, 1, "0, banana").ok());
    CHECK_FALSE(h.ed->curve_set_key_css_linear(0, 99, "0, 1").ok());
    CHECK(keys()[1].points.size() == 3);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].interp != gameplay::CurveInterp::Points);
    h.ed->curve_select_keys({1, 2, 3});
    h.frames(2); // the several-key fields draw
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});
}

TEST_CASE("studio code font: JetBrains Mono installs and is monospace (ADR-1160)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    ImFont* mono = nullptr;
    ImFont* body = nullptr;
    for (ImFont* f : ImGui::GetIO().Fonts->Fonts) {
        if (std::string_view(f->GetDebugName()) == "JetBrains Mono") mono = f;
        if (std::string_view(f->GetDebugName()) == "Inter Medium") body = f;
    }
    REQUIRE(mono);
    REQUIRE(body);
    CHECK(ImGui::GetIO().FontDefault == body); // the body font stays the default
    // Every glyph the Script Editor draws advances by the same width, which TextEditor relies on.
    const float size = 15.0f;
    const float w_i = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "iiiiiiii").x;
    const float w_m = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "MMMMMMMM").x;
    const float w_c = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96").x; // Cyrillic Zhe
    CHECK(w_i == doctest::Approx(w_m).epsilon(0.001));
    CHECK(w_c == doctest::Approx(w_m).epsilon(0.001));
    CHECK(body->CalcTextSizeA(size, FLT_MAX, 0.0f, "iiiiiiii").x < body->CalcTextSizeA(size, FLT_MAX, 0.0f, "MMMMMMMM").x);
    // Studio draws code with it: open a script and run frames with the Script Editor and Console open.
    REQUIRE(h.ed->create_project(h.dir / "Mono", "Mono", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_script("gameplay/mono"));
    REQUIRE(h.ed->open_script("gameplay/mono.luau", 1).ok());
    h.ed->set_panel_open(editor::Panel::Console, true);
    h.frames(3);
    CHECK(h.ed->panel_open(editor::Panel::ScriptEditor));
}

TEST_CASE("studio: Group puts the selection under a new parent in one undo step (ADR-1210)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Group", "Group", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Sphere);
    const scene::Entity child = ed.create_entity(editor::Primitive::Cube, a);
    s.world().get<scene::Transform>(a)->position = {2, 0, 0};
    s.world().get<scene::Transform>(b)->position = {0, 0, 4};
    s.update_transforms();
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(child);
    ed.select(a, false);
    ed.select(b, true);
    ed.select(child, true); // moves with its selected parent
    const std::size_t undo_depth = ed.undo_stack().size();
    const scene::Entity g = ed.group_selected();
    REQUIRE_FALSE(g.is_null());
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    CHECK(s.world().get<scene::Name>(g)->value == "Group");
    CHECK(s.parent(s.find(ia)) == g);
    CHECK(s.parent(s.find(ib)) == g);
    CHECK(s.parent(s.find(ic)) == s.find(ia));
    const math::Vec3 gp = s.world_matrix(g).transform_point({});
    CHECK(gp.x == doctest::Approx(1.0f));
    CHECK(gp.z == doctest::Approx(2.0f));
    const math::Vec3 ap = s.world_matrix(s.find(ia)).transform_point({});
    CHECK(ap.x == doctest::Approx(2.0f));
    CHECK(ap.z == doctest::Approx(0.0f));
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.selection().front() == s.uuid(g));
    h.frames(1);

    const Uuid ig = s.uuid(g);
    ed.undo();
    CHECK(s.find(ig).is_null());
    CHECK(s.parent(s.find(ia)).is_null());
    CHECK(s.parent(s.find(ib)).is_null());
    CHECK(s.world_matrix(s.find(ib)).transform_point({}).z == doctest::Approx(4.0f));
    ed.redo();
    REQUIRE_FALSE(s.find(ig).is_null());
    CHECK(s.parent(s.find(ib)) == s.find(ig));
    CHECK(s.world_matrix(s.find(ib)).transform_point({}).z == doctest::Approx(4.0f));
}

TEST_CASE("studio: batch rename numbers and rewrites the selection in one undo step (ADR-1242)") {
    using R = editor::Editor::BatchRename;
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_##"}, "Cube", 0) == "Crate_01");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_##"}, "Cube", 11) == "Crate_12");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_#"}, "Cube", 120) == "Crate_121"); // grows past the run
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "{name} ({n})", .start = 0, .step = 10}, "Lamp", 2) == "Lamp (20)");
    CHECK(editor::Editor::batch_rename_name(R{.find = "Cube", .replace = "Box"}, "Cube.001 Cube", 0) == "Box.001 Box");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = ""}, "Same", 3) == "Same");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "T_###", .start = -1}, "x", 0) == "T_-001");
    // Regular expressions, case-blind finding and case changes (ADR-1453).
    using RC = editor::Editor::RenameCase;
    CHECK(editor::Editor::batch_rename_name(R{.find = "^(\\w+)\\.(\\d+)$", .replace = "$1_$2", .regex = true}, "Cube.001", 0) == "Cube_001");
    CHECK(editor::Editor::batch_rename_name(R{.find = "\\d+", .replace = "", .regex = true}, "Rock12 B3", 0) == "Rock B");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .regex = true, .match_case = false}, "CUBE cube", 0) == "Box Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .regex = true}, "CUBE cube", 0) == "CUBE Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .match_case = false}, "Cube.001 CUBE", 0) == "Box.001 Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "(", .replace = "x", .regex = true}, "a(b", 0) == "a(b"); // invalid: unchanged
    CHECK_FALSE(editor::Editor::batch_rename_check(R{.find = "(", .regex = true}).ok());
    CHECK(editor::Editor::batch_rename_check(R{.find = "(", .regex = false}).ok());
    CHECK(editor::Editor::batch_rename_check(R{.find = "a+", .regex = true}).ok());
    // gamut::regex (ADR-1477): lookbehind, and empty matches such as "^" still insert text.
    CHECK(editor::Editor::batch_rename_name(R{.find = "(?<=_)\\d+", .replace = "LOD", .regex = true}, "Rock_2 v3", 0) == "Rock_LOD v3");
    CHECK(editor::Editor::batch_rename_name(R{.find = "^", .replace = "SM_", .regex = true}, "Crate", 0) == "SM_Crate");
    CHECK_FALSE(editor::Editor::batch_rename_check(R{.find = "a**", .regex = true}).ok());
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Lower}, "Big ROCK", 0) == "big rock");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Upper}, "Big rock", 0) == "BIG ROCK");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Title}, "old_TREE-trunk.big oak", 0) == "Old_Tree-Trunk.Big Oak");
    // The case change applies to {name} only, before the pattern adds its text and number.
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "SM_{name}_##", .letter_case = RC::Lower}, "Crate", 0) == "SM_crate_01");
    // Letters beyond ASCII change case and fold too (ADR-1479).
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Upper}, "café", 0) == "CAFÉ");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Title}, "élan_ÉTÉ", 0) == "Élan_Été");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Lower}, "ДОМ_01", 0) == "дом_01");
    CHECK(editor::Editor::batch_rename_name(R{.find = "é", .replace = "e", .match_case = false}, "CAFÉ_é", 0) == "CAFe_e");
    CHECK(editor::Editor::batch_rename_name(R{.find = "дом", .replace = "Home", .regex = true, .match_case = false}, "ДОМ_1", 0) == "Home_1");
    CHECK(editor::Editor::batch_rename_name(R{.find = "x*", .replace = "-", .regex = true}, "ab", 0) == "-a-b-");

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Rename", "Rename", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Sphere);
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c);
    const std::string old_a = s.world().get<scene::Name>(a)->value, old_c = s.world().get<scene::Name>(c)->value;
    // Selected out of order: numbering still follows the Hierarchy.
    ed.select(c, false);
    ed.select(a, true);
    ed.select(b, true);
    const R r{.pattern = "Prop_##"};
    const auto preview = ed.preview_rename_selected(r);
    REQUIRE(preview.size() == 3);
    CHECK(preview[0].second == "Prop_01");
    CHECK(preview[2].first == old_c);
    const std::size_t undo_depth = ed.undo_stack().size();
    CHECK(ed.rename_selected(r) == 3);
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    CHECK(s.world().get<scene::Name>(s.find(ia))->value == "Prop_01");
    CHECK(s.world().get<scene::Name>(s.find(ib))->value == "Prop_02");
    CHECK(s.world().get<scene::Name>(s.find(ic))->value == "Prop_03");
    CHECK(ed.rename_selected(r) == 0); // nothing changes, nothing recorded
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    h.frames(1);
    ed.undo();
    CHECK(s.world().get<scene::Name>(s.find(ia))->value == old_a);
    CHECK(s.world().get<scene::Name>(s.find(ic))->value == old_c);
    ed.redo();
    CHECK(s.world().get<scene::Name>(s.find(ib))->value == "Prop_02");
}

TEST_CASE("studio: selection sets store and recall the selection per scene (ADR-1243)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelSets", "SelSets", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Sphere);
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c);
    CHECK(ed.selection_set_slots().empty());
    CHECK(ed.recall_selection_set(2) == 0);
    ed.select(b, false);
    ed.select(a, true);
    REQUIRE(ed.store_selection_set(2));
    ed.select(c, false);
    REQUIRE(ed.store_selection_set(5));
    CHECK(ed.selection_set_slots() == std::vector<int>{2, 5});
    CHECK(sfs::exists(h.dir / "SelSets" / ".gamut" / "selection_sets.json"));

    CHECK(ed.recall_selection_set(2) == 2);
    REQUIRE(ed.selection().size() == 2);
    CHECK(ed.selection()[0] == ib); // primary first, as stored
    CHECK(ed.selection()[1] == ia);
    CHECK(ed.recall_selection_set(5, true) == 1);
    CHECK(ed.selection().size() == 3);
    CHECK(ed.recall_selection_set(2, true) == 2); // already selected: no duplicates
    CHECK(ed.selection().size() == 3);

    // Deleted objects are skipped, not resurrected.
    ed.select(s.find(ia), false);
    ed.delete_selected();
    CHECK(ed.recall_selection_set(2) == 1);
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.selection()[0] == ib);
    ed.undo();
    CHECK(ed.recall_selection_set(2) == 2);

    // Storing an empty selection clears the slot; out-of-range slots are refused.
    ed.clear_selection();
    REQUIRE(ed.store_selection_set(5));
    CHECK(ed.selection_set_slots() == std::vector<int>{2});
    CHECK_FALSE(ed.store_selection_set(0));
    CHECK_FALSE(ed.store_selection_set(10));
    CHECK(ed.recall_selection_set(10) == 0);

    // Names (ADR-1494): trimmed, per slot, cleared with the set.
    CHECK(ed.selection_set_name(2).empty());
    REQUIRE(ed.name_selection_set(2, "  Street lights "));
    CHECK(ed.selection_set_name(2) == "Street lights");
    CHECK(ed.selection_set_slots() == std::vector<int>{2}); // a name is not a set
    CHECK(ed.recall_selection_set(2) == 2);
    REQUIRE(ed.name_selection_set(2, std::string(70, 'x')));
    CHECK(ed.selection_set_name(2).size() == 64);
    REQUIRE(ed.name_selection_set(2, std::string(63, 'x') + "ж")); // not cut inside a letter
    CHECK(ed.selection_set_name(2) == std::string(63, 'x'));
    REQUIRE(ed.name_selection_set(2, ""));
    CHECK(ed.selection_set_name(2).empty());
    REQUIRE(ed.name_selection_set(2, "Lights"));
    ed.clear_selection();
    REQUIRE(ed.store_selection_set(2)); // clearing the set drops its name
    CHECK(ed.selection_set_name(2).empty());
    CHECK_FALSE(ed.name_selection_set(0, "x"));
    (void)ic;
}

TEST_CASE("studio: Replace Selected swaps objects for a prefab in place, in one undo step (ADR-1244)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Replace", "Replace", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);

    const scene::Entity shelf = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube, shelf);
    const scene::Entity b = ed.create_entity(editor::Primitive::Sphere, shelf);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube, shelf);
    const scene::Entity under_b = ed.create_entity(editor::Primitive::Cube, b);
    s.world().get<scene::Transform>(b)->position = {1, 2, 3};
    s.world().get<scene::Transform>(b)->scale = {2, 2, 2};
    s.world().get<scene::Transform>(c)->position = {-4, 0, 0};
    s.world().get<scene::Transform>(c)->rotation = math::Quat::axis_angle({0, 1, 0}, 1.0f);
    s.update_transforms();
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c), iu = s.uuid(under_b), ishelf = s.uuid(shelf);
    ed.select(b, false);
    ed.select(c, true);
    ed.select(under_b, true); // inside b: goes with it
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.replace_selected(*asset) == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(s.find(ib).is_null());
    CHECK(s.find(ic).is_null());
    CHECK(s.find(iu).is_null());
    const auto kids = s.children(s.find(ishelf));
    REQUIRE(kids.size() == 3);
    CHECK(s.uuid(kids[0]) == ia);
    REQUIRE(ed.selection().size() == 2);
    CHECK(s.uuid(kids[1]) == ed.selection()[0]); // same Hierarchy slot as the object it replaced
    for (std::size_t i = 1; i < 3; ++i) {
        CHECK(s.world().get<scene::Name>(kids[i])->value == "Lamp");
        CHECK(s.world().has<scene::PrefabInstance>(kids[i]));
        CHECK(s.children(kids[i]).size() == 1); // the Bulb came along
    }
    const scene::Transform* t1 = s.world().get<scene::Transform>(kids[1]);
    CHECK(t1->position.y == doctest::Approx(2.0f));
    CHECK(t1->scale.x == doctest::Approx(2.0f));
    const scene::Transform* t2 = s.world().get<scene::Transform>(kids[2]);
    CHECK(t2->position.x == doctest::Approx(-4.0f));
    CHECK(t2->rotation.y == doctest::Approx(math::Quat::axis_angle({0, 1, 0}, 1.0f).y));
    const Uuid lamp1 = s.uuid(kids[1]);

    h.frames(1);
    ed.undo();
    CHECK_FALSE(s.find(ib).is_null());
    CHECK_FALSE(s.find(ic).is_null());
    CHECK_FALSE(s.find(iu).is_null());
    CHECK(s.find(lamp1).is_null());
    CHECK(s.children(s.find(ishelf)).size() == 3);
    ed.redo();
    CHECK(s.find(ib).is_null());
    CHECK_FALSE(s.find(lamp1).is_null());

    // Only models and prefabs can replace; nothing selected replaces nothing.
    ed.clear_selection();
    CHECK(ed.replace_selected(*asset) == 0);
    ed.select(s.find(ia), false);
    CHECK(ed.replace_selected(Uuid{}) == 0);
}

TEST_CASE("studio: Hide Unselected isolates the selection in Studio only (ADR-1245)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Isolate", "Isolate", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity room = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube, room);
    const scene::Entity bulb = ed.create_entity(editor::Primitive::PointLight, lamp);
    const scene::Entity chair = ed.create_entity(editor::Primitive::Cube, room);
    const scene::Entity other = ed.create_entity(editor::Primitive::Sphere);
    ed.set_editor_hidden(lamp, true); // hidden before: isolating it shows it again
    const bool dirty = ed.dirty();
    const std::size_t depth = ed.undo_stack().size();
    ed.select(lamp, false);
    CHECK(ed.hide_unselected() >= 2);
    CHECK_FALSE(ed.is_editor_hidden(lamp));
    CHECK_FALSE(ed.is_editor_hidden(bulb)); // inside the selection
    CHECK_FALSE(ed.is_editor_hidden(room)); // an ancestor: hiding it would hide the lamp
    CHECK(ed.editor_hidden_self(chair));
    CHECK(ed.editor_hidden_self(other));
    CHECK_FALSE(ed.editor_hidden_self(room));
    CHECK(ed.hide_unselected() == 0); // already isolated
    CHECK(ed.undo_stack().size() == depth); // Studio-only: not a scene edit
    CHECK(ed.dirty() == dirty);
    // End Isolation (ADR-1490): back to the state before, so the lamp is hidden again, and an
    // object hidden by hand during the isolation stays hidden.
    CHECK(ed.isolating());
    const scene::Entity rug = ed.create_entity(editor::Primitive::Cube, room);
    ed.set_editor_hidden(rug, true);
    ed.set_editor_hidden(chair, true); // already hidden by isolating: now by hand, so it stays
    CHECK(ed.end_isolation() >= 1);
    CHECK_FALSE(ed.isolating());
    CHECK_FALSE(ed.is_editor_hidden(other));
    CHECK(ed.editor_hidden_self(lamp));
    CHECK(ed.editor_hidden_self(rug));
    CHECK(ed.end_isolation() == 0);
    ed.set_editor_hidden(chair, false);
    ed.set_editor_hidden(lamp, false);
    ed.select(lamp, false);
    CHECK(ed.hide_unselected() >= 2);
    ed.show_all_editor_hidden();
    CHECK_FALSE(ed.isolating());
    CHECK_FALSE(ed.is_editor_hidden(chair));
    CHECK_FALSE(ed.is_editor_hidden(other));
    ed.clear_selection();
    CHECK(ed.hide_unselected() == 0);
    (void)s;
}

TEST_CASE("studio: Select All, Invert Selection and Select Similar respect hidden, locked and prefabs (ADR-1246)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelAll", "SelAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    for (const scene::Entity e : s.roots()) ed.set_editor_hidden(e, true); // template camera and sun
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto prefab = ed.create_prefab(lamp);
    REQUIRE(prefab);
    const scene::Entity lamp2 = ed.instantiate_prefab(*prefab);
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity cube_child = ed.create_entity(editor::Primitive::Cube, cube);
    const scene::Entity sphere = ed.create_entity(editor::Primitive::Sphere);
    const scene::Entity hidden_cube = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity locked_cube = ed.create_entity(editor::Primitive::Cube);
    ed.set_editor_hidden(hidden_cube, true);
    ed.set_editor_locked(locked_cube, true);
    const auto id = [&](scene::Entity e) { return s.uuid(e); };
    const auto has = [&](scene::Entity e) { return std::ranges::find(ed.selection(), id(e)) != ed.selection().end(); };

    // Prefab instances select as one object; hidden and locked ones are left out.
    CHECK(ed.select_all() == 5);
    CHECK(has(lamp));
    CHECK(has(lamp2));
    CHECK(has(cube));
    CHECK(has(cube_child));
    CHECK(has(sphere));
    CHECK_FALSE(has(hidden_cube));
    CHECK_FALSE(has(locked_cube));

    ed.select(sphere, false);
    CHECK(ed.invert_selection() == 4);
    CHECK_FALSE(has(sphere));
    CHECK(has(cube));

    ed.select(cube, false); // a cube primitive: every pickable cube (the lamps are cubes too)
    CHECK(ed.select_similar() == 4);
    CHECK(ed.selection().front() == id(cube)); // the primary stays primary
    CHECK(has(cube_child));
    CHECK(has(lamp));
    CHECK_FALSE(has(sphere));
    CHECK_FALSE(has(hidden_cube));
    CHECK_FALSE(has(locked_cube));

    ed.select(lamp2, false); // a prefab instance: every instance of that prefab
    CHECK(ed.select_similar() == 2);
    CHECK(has(lamp));

    // Select Similar By (ADR-1483): material, tags, component types.
    const Uuid mat = Uuid::generate();
    s.world().get<scene::MeshRendererComponent>(cube)->material_asset = mat;
    s.world().get<scene::MeshRendererComponent>(sphere)->material_asset = mat;
    ed.select(cube, false);
    CHECK(ed.select_similar(editor::Editor::SimilarBy::Material) == 2);
    CHECK(has(sphere));
    CHECK_FALSE(has(cube_child));
    // Sprites match by texture and normal map, never a mesh (ADR-1489).
    const Uuid tex = Uuid::generate();
    const scene::Entity spr1 = s.create("Spr1"), spr2 = s.create("Spr2"), spr3 = s.create("Spr3");
    s.world().add<scene::SpriteComponent>(spr1).texture_asset = tex;
    s.world().add<scene::SpriteComponent>(spr2).texture_asset = tex;
    s.world().add<scene::SpriteComponent>(spr3).texture_asset = Uuid::generate();
    ed.select(spr1, false);
    CHECK(ed.select_similar(editor::Editor::SimilarBy::Material) == 2);
    CHECK(has(spr2));
    CHECK_FALSE(has(spr3));
    CHECK_FALSE(has(cube));
    s.destroy(spr1);
    s.destroy(spr2);
    s.destroy(spr3);
    s.world().add<gameplay::TagsComponent>(sphere).tags = "Enemy Boss";
    s.world().add<gameplay::TagsComponent>(cube_child).tags = "Enemy";
    s.world().add<gameplay::TagsComponent>(cube).tags = "Enemy Boss Loud";
    ed.select(sphere, false);
    CHECK(ed.select_similar(editor::Editor::SimilarBy::Tags) == 2); // cube has both; cube_child lacks Boss
    CHECK(has(cube));
    CHECK_FALSE(has(cube_child));
    ed.select(lamp2, false); // its parts aside, a prefab root has no tags
    CHECK(ed.select_similar(editor::Editor::SimilarBy::Tags) == 1);
    ed.select(cube_child, false); // mesh + tags, like the cube and the sphere (values do not matter)
    CHECK(ed.select_similar(editor::Editor::SimilarBy::Components) == 3);
    CHECK(has(sphere));
    s.world().remove<gameplay::TagsComponent>(cube_child);
    ed.select(cube_child, false); // without tags it no longer matches the tagged ones
    (void)ed.select_similar(editor::Editor::SimilarBy::Components);
    CHECK_FALSE(has(sphere));
    CHECK_FALSE(has(cube));

    // Nothing is a scene edit.
    CHECK_FALSE(ed.undo_stack().next_undo() == nullptr);
    const std::size_t depth = ed.undo_stack().size();
    (void)ed.select_all();
    (void)ed.invert_selection();
    CHECK(ed.undo_stack().size() == depth);
}

TEST_CASE("studio: copy, cut and paste objects keep world placement and get new ids (ADR-1247)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity shelf = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Transform>(shelf)->position = {10, 0, 0};
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube, shelf);
    ed.rename(lamp, "Lamp");
    s.world().get<scene::Transform>(lamp)->position = {1, 2, 0};
    const scene::Entity bulb = ed.create_entity(editor::Primitive::PointLight, lamp);
    ed.rename(bulb, "Bulb");
    const scene::Entity floor = ed.create_entity(editor::Primitive::Plane);
    s.update_transforms();
    const Uuid lamp_id = s.uuid(lamp);

    ed.select(lamp, false);
    ed.select(bulb, true); // inside the lamp: copied with it, not twice
    const std::string text = ed.copy_selected_text();
    REQUIRE_FALSE(text.empty());
    CHECK(text.find("gamut.entities") != std::string::npos);
    CHECK(ed.copy_selected() == 1);
    CHECK(ed.can_paste_entities());

    // Paste next to the floor (scene root): same world place, new ids, children along.
    ed.select(floor, false);
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.paste_entities(text) == 1);
    CHECK(ed.undo_stack().size() == depth + 1);
    REQUIRE(ed.selection().size() == 1);
    const scene::Entity pasted = s.find(ed.selection()[0]);
    REQUIRE_FALSE(pasted.is_null());
    CHECK(s.uuid(pasted) != lamp_id);
    CHECK(s.parent(pasted).is_null());
    CHECK(s.world().get<scene::Name>(pasted)->value == "Lamp");
    CHECK(s.world_matrix(pasted).transform_point({}).x == doctest::Approx(11.0f));
    CHECK(s.world_matrix(pasted).transform_point({}).y == doctest::Approx(2.0f));
    const auto kids = s.children(pasted);
    REQUIRE(kids.size() == 1);
    CHECK(s.world().get<scene::Name>(kids[0])->value == "Bulb");
    CHECK(s.uuid(kids[0]) != s.uuid(bulb));
    CHECK(s.world().get<scene::Name>(s.find(lamp_id))->value == "Lamp"); // the original is untouched
    // Pasting again gives yet another copy.
    const Uuid first_copy = s.uuid(pasted);
    REQUIRE(ed.paste_entities(text) == 1);
    const Uuid second_copy = ed.selection()[0];
    CHECK(second_copy != first_copy);
    ed.undo();
    ed.undo();
    CHECK(s.find(first_copy).is_null());
    CHECK(s.find(second_copy).is_null());

    // Cut removes it in one undo step; paste puts it back under the shelf's parent (root).
    ed.select(s.find(lamp_id), false);
    CHECK(ed.cut_selected() == 1);
    CHECK(s.find(lamp_id).is_null());
    ed.clear_selection();
    REQUIRE(ed.paste_entities(text) == 1);
    const scene::Entity back = s.find(ed.selection()[0]);
    CHECK(s.world_matrix(back).transform_point({}).x == doctest::Approx(11.0f));
    ed.undo(); // paste
    ed.undo(); // cut
    CHECK_FALSE(s.find(lamp_id).is_null());

    // A part copied out of a prefab instance pastes as an ordinary object; a whole instance stays linked.
    const auto prefab = ed.create_prefab(s.find(lamp_id));
    REQUIRE(prefab);
    const scene::Entity part = s.children(s.find(lamp_id)).front();
    REQUIRE(s.world().has<scene::PrefabPart>(part));
    ed.select(part, false);
    const std::string part_text = ed.copy_selected_text();
    ed.select(floor, false);
    REQUIRE(ed.paste_entities(part_text) == 1);
    const scene::Entity loose = s.find(ed.selection()[0]);
    CHECK_FALSE(s.world().has<scene::PrefabPart>(loose));
    CHECK(scene::instance_root(s, loose).is_null());
    ed.select(s.find(lamp_id), false);
    const std::string inst_text = ed.copy_selected_text();
    ed.select(floor, false);
    REQUIRE(ed.paste_entities(inst_text) == 1);
    const scene::Entity linked = s.find(ed.selection()[0]);
    REQUIRE(s.world().has<scene::PrefabInstance>(linked));
    CHECK(s.world().get<scene::PrefabInstance>(linked)->prefab == *prefab);
    CHECK(s.world().has<scene::PrefabPart>(s.children(linked).front()));

    // Not a clipboard: nothing happens.
    CHECK(ed.paste_entities("{\"format\":\"something.else\"}") == 0);
    CHECK(ed.paste_entities("not json") == 0);
}

TEST_CASE("studio: Move to View, Align With View, Align and Distribute move the selection in one step (ADR-1248)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Align", "Align", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto place = [&](scene::Entity e, math::Vec3 p, float scale) {
        s.world().get<scene::Transform>(e)->position = p;
        s.world().get<scene::Transform>(e)->scale = {scale, scale, scale};
    };
    const auto pos = [&](scene::Entity e) { return s.world_matrix(e).transform_point({}); };
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity parent = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity d = ed.create_entity(editor::Primitive::Cube, parent);
    place(a, {0, 0, 0}, 1);
    place(b, {3, 1, 0}, 2); // bounds x 2..4, y 0..2
    place(c, {10, 0, 0}, 1);
    place(parent, {0, 5, 0}, 1);
    place(d, {1, 0, 0}, 1); // world (1, 5, 0)
    s.update_transforms();
    using E = editor::Editor::AlignEdge;

    // Align lines the bounds up with the primary (a: -0.5..0.5); the primary stays put.
    ed.select(a, false);
    ed.select(b, true);
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.align_selected(0, E::Min) == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(pos(b).x == doctest::Approx(0.5f));
    CHECK(pos(a).x == doctest::Approx(0.0f));
    CHECK(ed.align_selected(1, E::Max) == 2);
    CHECK(pos(b).y == doctest::Approx(-0.5f));
    CHECK(ed.align_selected(2, E::Center) == 2);
    CHECK(pos(b).z == doctest::Approx(0.0f));
    ed.undo();
    ed.undo();
    ed.undo();
    CHECK(pos(b).x == doctest::Approx(3.0f));
    CHECK(pos(b).y == doctest::Approx(1.0f));
    ed.select(a, false);
    CHECK(ed.align_selected(0, E::Min) == 0); // one object: nothing to align with

    // Distribute: centres 0, 3 and 10 become 0, 5 and 10; a child of a parent works in world space.
    ed.select(a, false);
    ed.select(b, true);
    ed.select(c, true);
    CHECK(ed.distribute_selected(0) == 3);
    CHECK(pos(b).x == doctest::Approx(5.0f));
    CHECK(pos(c).x == doctest::Approx(10.0f));
    // Equal gaps (ADR-1488): with c three wide (8.5..11.5) the free 6 m of -0.5..11.5 leave 3 m
    // gaps, so b (2 wide) spans 3.5..5.5; by centres it would sit at 5.
    ed.undo();
    CHECK(pos(b).x == doctest::Approx(3.0f));
    place(c, {10, 0, 0}, 3);
    s.update_transforms();
    CHECK(ed.distribute_selected(0, true) == 3);
    CHECK(pos(b).x == doctest::Approx(4.5f));
    CHECK(pos(a).x == doctest::Approx(0.0f));
    CHECK(pos(c).x == doctest::Approx(10.0f));
    CHECK(ed.undo_stack().next_undo() != nullptr);
    ed.undo();
    place(c, {10, 0, 0}, 1);
    s.update_transforms();
    CHECK(ed.distribute_selected(0) == 3); // back to where the steps below expect b
    CHECK(pos(b).x == doctest::Approx(5.0f));
    ed.select(a, false);
    ed.select(d, true);
    CHECK(ed.align_selected(1, E::Center) == 2);
    CHECK(pos(d).y == doctest::Approx(0.0f));
    CHECK(s.world().get<scene::Transform>(d)->position.y == doctest::Approx(-5.0f)); // local under the parent

    // Move to View: the primary goes to the focus point, the rest keep their offsets.
    ed.camera().target = {7, 8, 9};
    ed.select(a, false);
    ed.select(c, true);
    const math::Vec3 off = pos(c) - pos(a);
    CHECK(ed.move_selected_to_view() == 2);
    CHECK(pos(a).x == doctest::Approx(7.0f));
    CHECK(pos(a).y == doctest::Approx(8.0f));
    CHECK(pos(a).z == doctest::Approx(9.0f));
    CHECK((pos(c) - pos(a)).x == doctest::Approx(off.x));

    // Align With View: position and facing of the viewport camera, scale kept.
    ed.select(b, false);
    const render::Camera3D cam = ed.editor_camera().camera3d();
    CHECK(ed.align_selected_with_view() == 1);
    const math::Mat4 eye = math::inverse(cam.view);
    CHECK(pos(b).x == doctest::Approx(eye.transform_point({}).x).epsilon(1e-3));
    CHECK(pos(b).z == doctest::Approx(eye.transform_point({}).z).epsilon(1e-3));
    const math::Vec3 fwd_b = s.world_matrix(b).transform_point({0, 0, -1}) - pos(b);
    const math::Vec3 fwd_cam = eye.transform_point({0, 0, -1}) - eye.transform_point({});
    CHECK(fwd_b.x / 2.0f == doctest::Approx(fwd_cam.x).epsilon(1e-3)); // b is scaled 2
    CHECK(fwd_b.y / 2.0f == doctest::Approx(fwd_cam.y).epsilon(1e-3));
    CHECK(s.world().get<scene::Transform>(b)->scale.x == doctest::Approx(2.0f));
}

TEST_CASE("studio: Select Parent / Children walk the hierarchy and Reset Transform is one undo step (ADR-1249)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Walk", "Walk", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity root = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity c1 = ed.create_entity(editor::Primitive::Cube, root);
    const scene::Entity c2 = ed.create_entity(editor::Primitive::Cube, root);
    const scene::Entity g = ed.create_entity(editor::Primitive::Cube, c1);
    const scene::Entity lone = ed.create_entity(editor::Primitive::Cube);
    const auto selected = [&](scene::Entity e) { return ed.is_selected(e); };

    // Both children step up to one shared parent; a top-level object stays.
    ed.select(c1, false);
    ed.select(c2, true);
    ed.select(lone, true);
    CHECK(ed.select_parent() == 2);
    CHECK(selected(root));
    CHECK(selected(lone));
    CHECK_FALSE(selected(c1));
    // Down one level: direct children only; a childless object stays selected.
    CHECK(ed.select_children() == 3);
    CHECK(selected(c1));
    CHECK(selected(c2));
    CHECK(selected(lone));
    CHECK_FALSE(selected(g));
    CHECK_FALSE(selected(root));
    // Whole hierarchy picks up the grandchild too.
    ed.select(root, false);
    CHECK(ed.select_children(true) == 3);
    CHECK(selected(g));
    CHECK_FALSE(selected(root));

    // Reset Transform: local identity for the top-level selection, one undo step, undoable.
    auto* t = s.world().get<scene::Transform>(c1);
    t->position = {1, 2, 3};
    t->rotation = math::Quat::axis_angle({0, 1, 0}, 1.0f);
    t->scale = {2, 2, 2};
    s.world().get<scene::Transform>(g)->position = {4, 0, 0};
    const Uuid c1_id = s.uuid(c1);
    ed.select(c1, false);
    ed.select(g, true); // nested under c1: not reset itself
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.reset_selected_transform() == 1);
    CHECK(ed.undo_stack().size() == depth + 1);
    t = s.world().get<scene::Transform>(c1);
    CHECK(t->position.x == doctest::Approx(0.0f));
    CHECK(t->rotation.w == doctest::Approx(1.0f));
    CHECK(t->scale.y == doctest::Approx(1.0f));
    CHECK(s.world().get<scene::Transform>(g)->position.x == doctest::Approx(4.0f));
    ed.undo();
    CHECK(s.world().get<scene::Transform>(s.find(c1_id))->position.x == doctest::Approx(1.0f));
}

TEST_CASE("studio: Frame All frames every visible object and keeps the selection (ADR-1250)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FrameAll", "FrameAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    for (const scene::Entity e : s.roots()) s.destroy(e);
    CHECK_FALSE(ed.frame_all()); // an empty scene leaves the camera alone
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity far = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {-10, 0, 0};
    s.world().get<scene::Transform>(b)->position = {10, 0, 0};
    s.world().get<scene::Transform>(far)->position = {500, 0, 0};
    s.update_transforms();
    ed.set_editor_hidden(far, true); // hidden objects do not count
    ed.select(a, false);
    REQUIRE(ed.frame_all());
    CHECK(ed.camera().target.x == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(ed.camera().distance > 20.0f);
    CHECK(ed.camera().distance < 100.0f);
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.is_selected(a));
}

TEST_CASE("studio: Select N selects what the Hierarchy search matches (ADR-1251)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelMatch", "SelMatch", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto named = [&](editor::Primitive p, const char* n, scene::Entity parent = scene::kNullEntity) {
        const scene::Entity e = ed.create_entity(p, parent);
        s.world().get<scene::Name>(e)->value = n;
        return e;
    };
    const scene::Entity room = named(editor::Primitive::Empty, "Room");
    const scene::Entity l1 = named(editor::Primitive::PointLight, "Lamp A", room);
    const scene::Entity l2 = named(editor::Primitive::PointLight, "Lamp B");
    const scene::Entity locked = named(editor::Primitive::PointLight, "Lamp C");
    const scene::Entity crate = named(editor::Primitive::Cube, "Crate");
    ed.set_editor_locked(locked, true);

    ed.set_hierarchy_filter("");
    CHECK(ed.select_hierarchy_matches() == 0); // no search: nothing happens
    ed.select(crate, false);
    ed.set_hierarchy_filter("t:light lamp");
    CHECK(ed.select_hierarchy_matches() == 2); // nested and top-level; the locked one is skipped
    CHECK(ed.is_selected(l1));
    CHECK(ed.is_selected(l2));
    CHECK_FALSE(ed.is_selected(locked));
    CHECK_FALSE(ed.is_selected(crate));
    CHECK_FALSE(ed.is_selected(room));
    ed.set_hierarchy_filter("crate");
    CHECK(ed.select_hierarchy_matches(true) == 1);
    CHECK(ed.selection().size() == 3);
    ed.set_hierarchy_filter("");
}

TEST_CASE("studio: Snap to Grid rounds world positions to the move step in one undo step (ADR-1252)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SnapGrid", "SnapGrid", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity parent = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity child = ed.create_entity(editor::Primitive::Cube, parent);
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(parent)->position = {0.3f, 0, 0};
    s.world().get<scene::Transform>(child)->position = {1.1f, 0.26f, -0.74f}; // world (1.4, .26, -.74)
    s.world().get<scene::Transform>(box)->position = {2.2f, 0, 0};
    s.world().get<scene::Transform>(box)->rotation = math::Quat::axis_angle({0, 1, 0}, 0.3f);
    s.update_transforms();
    ed.gizmo_settings().steps.translate = 0.5f;
    ed.select(child, false);
    ed.select(box, true);
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.snap_selected_to_grid() == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    const math::Vec3 cw = s.world_matrix(child).transform_point({});
    CHECK(cw.x == doctest::Approx(1.5f));
    CHECK(cw.y == doctest::Approx(0.5f));
    CHECK(cw.z == doctest::Approx(-0.5f));
    CHECK(s.world().get<scene::Transform>(child)->position.x == doctest::Approx(1.2f)); // local under 0.3
    CHECK(s.world().get<scene::Transform>(box)->position.x == doctest::Approx(2.0f));
    CHECK(s.world().get<scene::Transform>(box)->rotation.y != doctest::Approx(0.0f)); // rotation kept
    ed.gizmo_settings().steps.translate = 0.0f;
    CHECK(ed.snap_selected_to_grid() == 0);
    ed.gizmo_settings().steps.translate = 0.5f;
}

TEST_CASE("studio: Alt+Left / Alt+Right step through earlier selections (ADR-1253)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelHist", "SelHist", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube);
    const auto only = [&](scene::Entity e) { return ed.selection().size() == 1 && ed.is_selected(e); };
    ed.select(a, false);
    ed.note_selection_history();
    ed.select(b, false);
    ed.select(c, true); // {b, c} in the same frame is one entry
    ed.note_selection_history();
    ed.select(c, false);
    h.frames(1); // Studio notes the change itself
    CHECK_FALSE(ed.can_step_selection_history(true));

    REQUIRE(ed.selection_history_step(false));
    CHECK(ed.selection().size() == 2);
    REQUIRE(ed.selection_history_step(false));
    CHECK(only(a));
    CHECK_FALSE(ed.selection_history_step(false)); // the start of the history
    h.frames(1); // stepping is not itself recorded
    REQUIRE(ed.selection_history_step(true));
    CHECK(ed.selection().size() == 2);
    REQUIRE(ed.selection_history_step(true));
    CHECK(only(c));
    CHECK_FALSE(ed.selection_history_step(true));

    // A new selection ends the forward branch; deleted objects drop out of old entries.
    REQUIRE(ed.selection_history_step(false)); // {b, c}
    ed.select(a, false);
    ed.note_selection_history();
    CHECK_FALSE(ed.can_step_selection_history(true));
    ed.select(b, false);
    ed.delete_selected();
    ed.note_selection_history();
    ed.select(a, false);
    ed.note_selection_history();
    // Back: {b} is gone, so the step lands on {b, c} minus b.
    while (ed.selection_history_step(false))
        if (only(c)) break;
    CHECK(only(c));
}

TEST_CASE("studio: a copied component pastes onto every selected object in one undo step (ADR-1254)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PasteAll", "PasteAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity src = ed.create_entity(editor::Primitive::PointLight);
    const scene::Entity l2 = ed.create_entity(editor::Primitive::PointLight);
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube); // no light yet: gets one
    s.world().get<scene::LightComponent>(src)->intensity = 7.5f;
    REQUIRE(ed.copy_component(src, "Light"));
    ed.select(l2, false);
    ed.select(cube, true);
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.paste_component_to_selection().ok());
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(s.world().get<scene::LightComponent>(l2)->intensity == doctest::Approx(7.5f));
    REQUIRE(s.world().has<scene::LightComponent>(cube));
    CHECK(s.world().get<scene::LightComponent>(cube)->intensity == doctest::Approx(7.5f));
    ed.undo();
    CHECK(s.world().get<scene::LightComponent>(s.find(ed.selection()[0]))->intensity != doctest::Approx(7.5f));
    ed.clear_selection();
    CHECK_FALSE(ed.paste_component_to_selection().ok());
}

TEST_CASE("studio: duplicating moved copies repeats the offset (ADR-1255)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "RepeatDup", "RepeatDup", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto x_of = [&](std::size_t i) { return s.world().get<scene::Transform>(s.find(ed.selection()[i]))->position.x; };
    const scene::Entity post = ed.create_entity(editor::Primitive::Cube);
    ed.select(post, false);
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(0.0f)); // a plain duplicate sits on the original
    CHECK(s.world().get<scene::Name>(s.find(ed.selection()[0]))->value != s.world().get<scene::Name>(post)->value);
    s.world().get<scene::Transform>(s.find(ed.selection()[0]))->position.x = 2.0f; // the user moves it
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(4.0f));
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(6.0f));
    // Selecting something else breaks the chain: back to a plain duplicate.
    ed.select(post, false);
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(0.0f));
    // Undo removes one copy at a time.
    const std::size_t before = s.roots().size();
    ed.undo();
    CHECK(s.roots().size() == before - 1);
}

TEST_CASE("studio hierarchy: rows scrolled out of view are not built (ADR-1256)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BigTree", "BigTree", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity folder = s.create("Folder");
    scene::Entity last;
    for (int i = 0; i < 2000; ++i) last = s.create("Crate " + std::to_string(i), i % 2 ? folder : scene::kNullEntity);
    h.frames(2);
    const std::size_t rows = ed.hierarchy_rows();
    CHECK(rows >= 1000); // top-level rows (and the open folder's) are all counted
    CHECK(ed.hierarchy_rows_drawn() > 0);
    CHECK(ed.hierarchy_rows_drawn() < 200); // only what fits in the panel is built
    // Selecting the last object scrolls to it: it is built, and the rest stay cheap.
    ed.select(last, false);
    h.frames(3);
    CHECK(ed.hierarchy_rows() == rows);
    CHECK(ed.hierarchy_rows_drawn() < 200);
}

TEST_CASE("studio: the Assets panel builds only the tiles and rows in view (ADR-1257)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ManyAssets", "ManyAssets", "empty").ok());
    const sfs::path dir = h.dir / "ManyAssets" / "assets" / "scripts";
    sfs::create_directories(dir);
    for (int i = 0; i < 600; ++i) std::ofstream(dir / ("s" + std::to_string(i) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    REQUIRE(h.ed->wait_for_imports());
    REQUIRE(h.ed->assets()->records().size() >= 600);
    h.ed->show_panel(editor::Panel::Assets);
    h.frames(3);
    CHECK(h.ed->asset_items_drawn() > 0);
    CHECK(h.ed->asset_items_drawn() < 300);
}

TEST_CASE("studio: tag: in the Hierarchy search finds and selects tagged objects (ADR-1258)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TagSearch", "TagSearch", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity orc = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity imp = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(orc)->value = "Orc";
    s.world().get<scene::Name>(imp)->value = "Imp";
    s.world().add<gameplay::TagsComponent>(orc, gameplay::TagsComponent{"Enemy Status.Burning"});
    s.world().add<gameplay::TagsComponent>(imp, gameplay::TagsComponent{"enemy"});
    s.world().add<gameplay::TagsComponent>(box, gameplay::TagsComponent{"EnemySpawner"});
    ed.set_hierarchy_filter("tag:Enemy");
    CHECK(ed.select_hierarchy_matches() == 2); // case-insensitive; EnemySpawner is another tag
    CHECK(ed.is_selected(orc));
    CHECK(ed.is_selected(imp));
    CHECK_FALSE(ed.is_selected(box));
    ed.set_hierarchy_filter("tag:status"); // hierarchical: Status.Burning
    CHECK(ed.select_hierarchy_matches() == 1);
    CHECK(ed.is_selected(orc));
    ed.set_hierarchy_filter("tag:enemy imp"); // combined with a name
    CHECK(ed.select_hierarchy_matches() == 1);
    CHECK(ed.is_selected(imp));
    ed.set_hierarchy_filter("tag:");
    CHECK(ed.select_hierarchy_matches() == 3); // anything tagged
    ed.set_hierarchy_filter("");
}

TEST_CASE("studio: the status bar measures the selection's size and a pair's distance (ADR-1259)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Measure", "Measure", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {0, 0, 0};
    s.world().get<scene::Transform>(b)->position = {3, 4, 0};
    s.world().get<scene::Transform>(b)->scale = {2, 2, 2};
    s.update_transforms();
    ed.clear_selection();
    CHECK(ed.selection_measure_label().empty());
    ed.select(b, false);
    auto m = ed.measure_selection();
    REQUIRE(m.measured);
    CHECK(m.size.x == doctest::Approx(2.0f));
    CHECK_FALSE(m.pair);
    CHECK(ed.selection_measure_label() == "2.00 x 2.00 x 2.00 m");
    ed.select(a, false);
    ed.select(b, true);
    m = ed.measure_selection();
    REQUIRE(m.pair);
    CHECK(m.distance == doctest::Approx(5.0f));
    CHECK(m.size.x == doctest::Approx(4.5f)); // -0.5 .. 4
    CHECK(ed.selection_measure_label().find("5.00 m apart") != std::string::npos);
    h.frames(1); // drawn in the status bar
}

TEST_CASE("editor: duplicate names count up and stay unique among siblings (ADR-1260)") {
    std::vector<std::string> names;
    const auto taken = [&](std::string_view n) { return std::ranges::find(names, n) != names.end(); };
    CHECK(editor::next_copy_name("Crate_01", taken) == "Crate_02");
    CHECK(editor::next_copy_name("Crate_09", taken) == "Crate_10");
    CHECK(editor::next_copy_name("Wall7", taken) == "Wall8");
    CHECK(editor::next_copy_name("Lamp", taken) == "Lamp (1)");
    CHECK(editor::next_copy_name("Lamp (1)", taken) == "Lamp (2)");
    CHECK(editor::next_copy_name("", taken) == " (1)");
    names = {"Crate_02", "Crate_03"};
    CHECK(editor::next_copy_name("Crate_01", taken) == "Crate_04");
    names = {"Lamp (1)"};
    CHECK(editor::next_copy_name("Lamp", taken) == "Lamp (2)");
}

TEST_CASE("studio: inline rename in the Hierarchy commits one undo step (ADR-1261)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "InlineRename", "InlineRename", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity e = ed.create_entity(editor::Primitive::Cube);
    const std::string old = s.world().get<scene::Name>(e)->value;
    ed.select(e, false);
    ed.begin_inline_rename(e);
    REQUIRE(ed.inline_renaming());
    CHECK(ed.inline_rename_text() == old);
    h.frames(2); // the row draws a text field
    ed.inline_rename_text() = "  Door  ";
    const std::size_t depth = ed.undo_stack().size();
    ed.commit_inline_rename();
    CHECK_FALSE(ed.inline_renaming());
    CHECK(s.world().get<scene::Name>(e)->value == "Door"); // trimmed
    CHECK(ed.undo_stack().size() == depth + 1);
    // Escape cancels; an empty name changes nothing.
    ed.begin_inline_rename(e);
    ed.inline_rename_text() = "Nope";
    ed.cancel_inline_rename();
    CHECK(s.world().get<scene::Name>(e)->value == "Door");
    ed.begin_inline_rename(e);
    ed.inline_rename_text() = "   ";
    ed.commit_inline_rename();
    CHECK(s.world().get<scene::Name>(e)->value == "Door");
    CHECK(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(s.world().get<scene::Name>(s.find(ed.selection()[0]))->value == old);
}

TEST_CASE("studio: Show Asset in Assets finds an object's asset through filters (ADR-1262)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ShowAsset", "ShowAsset", "empty").ok());
    const sfs::path dir = h.dir / "ShowAsset" / "assets" / "scripts" / "ai";
    sfs::create_directories(dir);
    for (int i = 0; i < 300; ++i) std::ofstream(dir / ("b" + std::to_string(i) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    REQUIRE(h.ed->wait_for_imports());
    auto& ed = *h.ed;
    const assets::AssetRecord* rec = ed.assets()->find_path("scripts/ai/b299.luau");
    REQUIRE(rec);
    const Uuid want = rec->uuid;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity e = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity bare = ed.create_entity(editor::Primitive::Empty);
    s.world().add<script::ScriptComponent>(e, script::ScriptComponent{"scripts/ai/b299.luau"});
    CHECK(ed.entity_source_asset(bare).is_nil());
    CHECK(ed.entity_source_asset(e).is_nil() == false); // the cube's built-in mesh has no asset: the script wins
    CHECK(ed.entity_source_asset(e) == want);
    ed.set_asset_folder("textures");
    ed.show_panel(editor::Panel::Assets);
    h.frames(2);
    REQUIRE(ed.show_asset_in_assets(want));
    CHECK(ed.asset_folder() == "scripts/ai");
    CHECK(ed.focused_asset() == want);
    CHECK(ed.asset_selected(want));
    h.frames(3); // scrolled to and drawn
    CHECK_FALSE(ed.show_asset_in_assets(Uuid::generate()));
}

TEST_CASE("studio: Ctrl+L locks and unlocks the selection in Studio (ADR-1263)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LockSel", "LockSel", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    ed.clear_selection(); // new objects are selected
    CHECK(ed.toggle_lock_selected() == 0);
    ed.select(a);
    CHECK(ed.toggle_lock_selected() == 1);
    CHECK(ed.editor_locked_self(a));
    ed.select(a);
    ed.select(b, true);
    CHECK(ed.toggle_lock_selected() == 1); // not all locked: locks b too
    CHECK(ed.editor_locked_self(b));
    CHECK(ed.toggle_lock_selected() == 2); // all locked: unlocks both
    CHECK_FALSE(ed.editor_locked_self(a));
    CHECK_FALSE(ed.editor_locked_self(b));
    CHECK(ed.shortcuts().label(editor::ShortcutAction::ToggleLockSelected) == "Ctrl+L");
}

TEST_CASE("studio: pasted copies get a unique name next to their siblings (ADR-1264)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PasteName", "PasteName", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(a)->value = "Crate_01";
    ed.select(a);
    const std::string clip = ed.copy_selected_text();
    REQUIRE(ed.paste_entities(clip) == 1);
    const scene::Entity p1 = s.find(ed.selection().front());
    CHECK(s.world().get<scene::Name>(p1)->value == "Crate_02");
    REQUIRE(ed.paste_entities(clip) == 1);
    CHECK(s.world().get<scene::Name>(s.find(ed.selection().front()))->value == "Crate_03");
    s.world().get<scene::Name>(a)->value = "Unique";
    ed.select(a);
    const std::string clip2 = ed.copy_selected_text();
    s.destroy(a);
    REQUIRE(ed.paste_entities(clip2) == 1);
    CHECK(s.world().get<scene::Name>(s.find(ed.selection().front()))->value == "Unique"); // no clash: kept
}

TEST_CASE("studio: each project remembers its own panels and docking (ADR-1211)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LayoutA", "LayoutA", "empty").ok());
    h.frames(2);
    REQUIRE(h.ed->panel_open(editor::Panel::Console));
    h.ed->set_panel_open(editor::Panel::Console, false);
    h.frames(2);
    h.ed->close_project();
    const auto file = h.dir / "LayoutA" / ".gamut" / "workspace.json";
    REQUIRE(sfs::exists(file));
    {
        auto text = fs::read_text(file);
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK_FALSE(doc.value()["ini"].as_string_or("").empty());
        bool console = false;
        const json::Value& ps = doc.value()["panels"];
        for (std::size_t i = 0; i < ps.size(); ++i) console |= ps[i].as_string_or("") == "Console";
        CHECK_FALSE(console);
    }

    // Another project keeps its own panels; reopening the first brings its workspace back.
    REQUIRE(h.ed->create_project(h.dir / "LayoutB", "LayoutB", "empty").ok());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::Console, true);
    h.frames(1);
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "LayoutA").ok());
    h.frames(2);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Console));
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "LayoutB").ok());
    h.frames(2);
    CHECK(h.ed->panel_open(editor::Panel::Console));
}

TEST_CASE("studio: File > Open Recent lists this project's scenes and asks before dropping edits (ADR-1214)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Recent", "Recent", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const std::string first = ed.scene_path();
    REQUIRE_FALSE(first.empty());
    REQUIRE(ed.save_scene_as("scenes/second").ok());
    REQUIRE(ed.recent_scenes().size() >= 1);
    CHECK(ed.recent_scenes().front() == "scenes/second.vscene");

    // Opening the first scene again moves it to the top without a duplicate.
    CHECK_FALSE(ed.request_open_scene(first));
    CHECK(ed.scene_path() == first);
    REQUIRE(ed.recent_scenes().size() == 2);
    CHECK(ed.recent_scenes()[0] == first);
    CHECK(ed.recent_scenes()[1] == "scenes/second.vscene");

    // With unsaved edits the menus ask first instead of dropping them.
    (void)ed.create_entity(editor::Primitive::Cube);
    REQUIRE(ed.dirty());
    CHECK(ed.request_open_scene("scenes/second.vscene"));
    CHECK(ed.open_scene_pending());
    CHECK(ed.scene_path() == first);
    h.frames(2); // the Unsaved Changes prompt draws

    // The list belongs to the project and survives closing and reopening it.
    ed.undo();
    h.frames(1);
    ed.close_project();
    REQUIRE(ed.open_project(h.dir / "Recent").ok());
    h.frames(2);
    REQUIRE(ed.recent_scenes().size() == 2);
    CHECK(ed.recent_scenes()[1] == "scenes/second.vscene");
}

TEST_CASE("studio device simulator: devices of your own play with their size and safe area (ADR-1215)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MyDevice", "MyDevice", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const std::size_t builtin = std::size(editor::kGameViewSizes);
    CHECK(ed.game_view_size_count() == builtin);
    CHECK_FALSE(ed.add_custom_device({}));          // no name
    editor::CustomDevice d;
    d.name = "  Fold Inner  ";
    d.width = 1812;
    d.height = 2176;
    d.pixel_ratio = 2.5f;
    d.portrait = {0, 90, 0, 40};
    d.landscape = {90, 0, 0, 40};
    d.corner_radius = 60;
    const auto index = ed.add_custom_device(d);
    REQUIRE(index);
    CHECK(*index == builtin);
    CHECK(ed.custom_devices().front().name == "Fold Inner"); // trimmed
    CHECK(ed.game_view_size_count() == builtin + 1);

    ed.set_game_view_size(*index);
    REQUIRE(ed.game_view_device());
    CHECK(std::string(ed.game_view_device()->name) == "Fold Inner");
    ed.play();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1812);
    CHECK(ed.viewport_texture_height() == 2176);
    CHECK(gameui::safe_insets(ed.active_scene()).top == doctest::Approx(90.0f));
    ed.set_game_view_landscape(true);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 2176);
    CHECK(gameui::safe_insets(ed.active_scene()).left == doctest::Approx(90.0f));
    ed.stop();
    ed.set_game_view_landscape(false);
    h.frames(2);

    // Saving under the same name replaces it; the device and the selection are in the preferences.
    d.name = "Fold Inner";
    d.width = 1800;
    REQUIRE(ed.add_custom_device(d) == std::optional<std::size_t>(builtin));
    CHECK(ed.custom_devices().size() == 1);
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("custom_devices") != std::string::npos);
    CHECK(text.value().find("Fold Inner") != std::string::npos);

    // Removing the selected device falls back to the free size.
    CHECK(ed.remove_custom_device(0));
    CHECK(ed.game_view_size() == 0);
    CHECK(ed.game_view_size_count() == builtin);
    CHECK_FALSE(ed.remove_custom_device(0));
}

TEST_CASE("studio device simulator: devices of your own get a notch or camera hole (ADR-1638)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MyCutout", "MyCutout", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const std::size_t builtin = std::size(editor::kGameViewSizes);

    // Kept inside the screen; a circle stays round; an empty cutout is dropped.
    editor::CustomDevice c;
    c.width = 1000;
    c.height = 2000;
    c.cutout = editor::CutoutShape::Pill;
    c.cutout_x = 900;
    c.cutout_y = -5;
    c.cutout_w = 300;
    c.cutout_h = 90;
    editor::sanitize_cutout(c);
    CHECK(c.cutout_x == 700.0f);
    CHECK(c.cutout_y == 0.0f);
    c.cutout = editor::CutoutShape::Circle;
    c.cutout_w = 80;
    c.cutout_h = 30;
    editor::sanitize_cutout(c);
    CHECK(c.cutout_w == 80.0f);
    CHECK(c.cutout_h == 80.0f);
    c.cutout_w = 0;
    editor::sanitize_cutout(c);
    CHECK(c.cutout == editor::CutoutShape::None);
    c.cutout = static_cast<editor::CutoutShape>(9);
    c.cutout_w = c.cutout_h = 10;
    editor::sanitize_cutout(c);
    CHECK(c.cutout == editor::CutoutShape::None);

    editor::CustomDevice d;
    d.name = "Punch Hole";
    d.width = 1080;
    d.height = 2400;
    d.portrait = {0, 120, 0, 0};
    d.cutout = editor::CutoutShape::Circle;
    d.cutout_x = 500;
    d.cutout_y = 30;
    d.cutout_w = 80;
    d.cutout_h = 80;
    const auto index = ed.add_custom_device(d);
    REQUIRE(index == std::optional<std::size_t>(builtin));
    ed.set_game_view_size(*index);
    const editor::DeviceProfile* p = ed.game_view_device();
    REQUIRE(p);
    CHECK(p->cutout == editor::CutoutShape::Circle);
    CHECK(p->cutout_x == 500.0f);
    CHECK(p->cutout_w == 80.0f);
    ed.set_device_frame_visible(true);
    ed.play();
    h.frames(3); // the frame draws the hole, upright and turned
    ed.set_game_view_landscape(true);
    h.frames(2);
    ed.stop();
    ed.set_game_view_landscape(false);
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("\"cutout\"") != std::string::npos);
    CHECK(text.value().find("circle") != std::string::npos);
    CHECK(text.value().find("cutout_rect") != std::string::npos);
    CHECK(ed.remove_custom_device(0));
}

TEST_CASE("studio console: the playing game's variables, dropped on Stop (ADR-1564)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PlayVars", "PlayVars", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    std::ofstream(root / "assets" / "scripts" / "tune.luau")
        << "cvar.add(\"g.enemy_speed\", 3, \"enemy speed\")\n"
           "assert(cvar.get(\"stop\") == nil)\n" // Studio commands are not the game's
           "assert(cvar.exec(\"stop\") == nil)\n"
           "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    REQUIRE(h.ed->wait_for_imports());
    auto& ed = *h.ed;
    const auto e = ed.create_entity(editor::Primitive::Empty);
    ed.active_scene().world().add<script::ScriptComponent>(e, script::ScriptComponent{"scripts/tune.luau"});
    REQUIRE(ed.save_scene().ok());
    CHECK_FALSE(ed.run_console_line("g.enemy_speed").ok());
    ed.play();
    h.frames(3);
    CHECK(ed.run_console_line("game.playing").value().starts_with("game.playing = true")); // still playing
    CHECK(ed.run_console_line("g.enemy_speed").value().starts_with("g.enemy_speed = 3"));
    CHECK(ed.run_console_line("g.enemy_speed 6").ok());
    CHECK(ed.run_console_line("g.enemy_speed").value().starts_with("g.enemy_speed = 6"));
    ed.stop();
    h.frames(1);
    CHECK_FALSE(ed.run_console_line("g.enemy_speed").ok());
    CHECK(cvar::global().find("g.enemy_speed") == nullptr); // nothing leaked into the process-wide registry
}

