// SPDX-License-Identifier: Apache-2.0
// Gamut Studio UX driven headlessly on the GPU, continued: split from studio_ux_tests.cpp
// so no translation unit is big enough to crash MSVC (ADR-1475).
#include "../render/gpu_fixture.hpp"
#include "../assets/skinned_model.hpp"
#include "../timing_budget.hpp"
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
#include <random>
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

TEST_CASE("studio behaviour tree editor: open from Assets, edit, save, and live statuses during Play") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BT Game", "BT Game", "3d").ok());
    h.frames(2);
    CHECK(h.ed->behavior_tree_document() == nullptr);
    h.ed->show_panel(editor::Panel::BehaviorTreeEditor);
    h.frames(2); // the empty state draws

    auto id = h.ed->create_behavior_tree("ai/guard");
    REQUIRE(id.ok());
    const auto* rec = h.ed->assets()->find(*id);
    REQUIRE(rec);
    CHECK(rec->path == "ai/guard.vbt");
    CHECK_FALSE(h.ed->create_behavior_tree("ai/guard").ok()); // already exists
    // Inspector "New Tree" names the file after the object; taken names are numbered.
    CHECK(h.ed->suggested_behavior_tree_path("Guard 1 (blue)") == "ai/Guard1blue.vbt");
    CHECK(h.ed->suggested_behavior_tree_path("guard") == "ai/guard_2.vbt");
    CHECK(h.ed->suggested_behavior_tree_path("../..") == "");
    auto* doc = h.ed->behavior_tree_document();
    REQUIRE(doc);
    CHECK(doc->asset_path() == "ai/guard.vbt");
    h.frames(3);
    CHECK(ImGui::FindWindowByName("###BehaviourTree") != nullptr);

    // Build: selector { sequence { set done=true }, wait }.
    auto seq = doc->add_child(0, ai::NodeType::Sequence);
    REQUIRE(seq.ok());
    auto set = doc->add_child(*seq, ai::NodeType::Set);
    REQUIRE(set.ok());
    doc->begin_edit("key");
    doc->mutable_node(*set).key = "done";
    doc->end_edit();
    REQUIRE(doc->move(*seq, -1).ok());
    h.ed->select_behavior_tree_node(1);
    h.frames(3); // canvas, palette and details for a selected composite
    CHECK(doc->dirty());
    REQUIRE(h.ed->save_behavior_tree().ok());
    CHECK_FALSE(doc->dirty());
    auto text = fs::read_text(h.ed->assets()->source_path(*rec));
    REQUIRE(text.ok());
    CHECK(text->find("\"done\"") != std::string::npos);

    // Reopening from the asset gives the same tree.
    REQUIRE(h.ed->open_behavior_tree(*id).ok());
    doc = h.ed->behavior_tree_document();
    REQUIRE(doc->nodes().size() == 4);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK_FALSE(h.ed->open_behavior_tree_path("ai/missing.vbt").ok());

    // During Play the selected entity runs the tree; the editor shows its statuses.
    auto& s = h.ed->edit_scene();
    const auto e = s.create("Guard");
    s.world().add<ai::BehaviorTreeComponent>(e, ai::BehaviorTreeComponent{.tree = "ai/guard.vbt"});
    h.ed->select(e, false);
    h.frames(2); // the inspector draws the component with its Edit Tree button
    h.ed->play();
    h.frames(6);
    REQUIRE(h.ed->play_ai() != nullptr);
    h.ed->select(e, false);
    scene::Scene& play = h.ed->active_scene();
    const auto pe = play.find(s.uuid(e));
    REQUIRE_FALSE(pe.is_null());
    const auto live = h.ed->play_ai()->debug(play, pe);
    REQUIRE(live);
    CHECK(live->tree == "ai/guard.vbt");
    CHECK(live->nodes.size() == doc->nodes().size());
    h.frames(3); // live overlay draws
    // Saving during Play reloads the tree in the running session.
    doc->begin_edit("key");
    doc->mutable_node(2).key = "finished";
    doc->end_edit();
    REQUIRE(h.ed->save_behavior_tree().ok());
    h.frames(4);
    const auto* bb = h.ed->play_ai()->blackboard(play, pe);
    REQUIRE(bb);
    CHECK(bb->has("finished"));
    h.ed->stop();
    h.frames(2);
}

TEST_CASE("behaviour tree document: reparent moves subtrees, refuses loops and full parents, one undo step") {
    using ai::NodeType;
    editor::BehaviorTreeDocument doc; // selector { wait }
    auto seq = doc.add_child(0, NodeType::Sequence);
    REQUIRE(seq.ok());
    REQUIRE(doc.add_child(*seq, NodeType::Set).ok());
    auto inv = doc.add_child(0, NodeType::Inverter);
    REQUIRE(inv.ok());
    REQUIRE(doc.add_child(*inv, NodeType::Succeed).ok());
    // 0 selector, 1 wait, 2 sequence, 3 set, 4 invert, 5 succeed
    REQUIRE(doc.nodes().size() == 6);
    CHECK(doc.is_descendant(3, 2));
    CHECK_FALSE(doc.is_descendant(2, 3));

    // Refusals in plain words; nothing changes and no undo step is recorded.
    const auto steps_before = [&] {
        editor::BehaviorTreeDocument copy = doc;
        int n = 0;
        while (copy.undo()) ++n;
        return n;
    };
    const int base = steps_before();
    CHECK(doc.reparent_problem(0, 2) == "the root cannot be moved");
    CHECK(doc.reparent_problem(2, 3) == "a node cannot move inside itself");
    CHECK(doc.reparent_problem(2, 2) == "a node cannot move inside itself");
    CHECK(doc.reparent_problem(1, 3).find("cannot have children") != std::string::npos);
    CHECK(doc.reparent_problem(1, 4).find("already has its one child") != std::string::npos);
    CHECK_FALSE(doc.reparent(1, 4).ok());
    CHECK(doc.reparent_problem(5, 4).empty()); // staying under the same decorator is allowed
    auto same = doc.reparent(5, 4, 0);
    REQUIRE(same.ok());
    CHECK(*same == 5);
    CHECK(steps_before() == base); // a no-op move records nothing

    // Move the wait into the sequence, before the set.
    auto moved = doc.reparent(1, 2, 0);
    REQUIRE(moved.ok());
    // 0 selector, 1 sequence, 2 wait, 3 set, 4 invert, 5 succeed
    CHECK(*moved == 2);
    CHECK(doc.nodes()[2].type == NodeType::Wait);
    CHECK(doc.nodes()[2].depth == 2);
    CHECK(doc.parent_of(2) == 1);
    CHECK(doc.nodes()[3].type == NodeType::Set);
    CHECK(doc.validate().empty());
    CHECK(doc.dirty());
    CHECK(steps_before() == base + 1);
    // Reorder within one parent with an index past the end: appended.
    auto last = doc.reparent(2, 1, 99);
    REQUIRE(last.ok());
    CHECK(doc.nodes()[static_cast<std::size_t>(*last)].type == NodeType::Wait);
    CHECK(*last == 3);
    // Move a whole subtree: the sequence (with both children) goes under nothing else but
    // can move after the invert at the root.
    auto sub = doc.reparent(1, 0, -1);
    REQUIRE(sub.ok());
    CHECK(doc.nodes()[1].type == NodeType::Inverter);
    CHECK(doc.nodes()[static_cast<std::size_t>(*sub)].type == NodeType::Sequence);
    CHECK(doc.nodes()[static_cast<std::size_t>(*sub)].children.size() == 2);
    REQUIRE(doc.undo());
    REQUIRE(doc.undo());
    REQUIRE(doc.undo());
    CHECK(doc.nodes()[1].type == NodeType::Wait);
    CHECK(doc.parent_of(1) == 0);
    CHECK(doc.nodes()[2].type == NodeType::Sequence);
}

TEST_CASE("studio behaviour tree editor: dragging a node on the canvas reparents it") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BT Drag", "BT Drag", "3d").ok());
    h.frames(2);
    h.ed->show_panel(editor::Panel::BehaviorTreeEditor);
    REQUIRE(h.ed->create_behavior_tree("ai/drag").ok());
    auto* doc = h.ed->behavior_tree_document();
    REQUIRE(doc);
    auto seq = doc->add_child(0, ai::NodeType::Sequence);
    REQUIRE(seq.ok());
    REQUIRE(doc->add_child(*seq, ai::NodeType::Set).ok());
    // 0 selector, 1 wait, 2 sequence, 3 set
    h.frames(4);

    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](int node, int onto, float fx) {
        const auto a = h.ed->behavior_tree_node_screen(node);
        const auto b = h.ed->behavior_tree_node_screen(onto);
        REQUIRE(a);
        REQUIRE(b);
        const float sx = a->x + a->z * 0.5f, sy = a->y + a->w * 0.5f;
        const float tx = b->x + b->z * fx, ty = b->y + b->w * 0.5f;
        io.AddMousePosEvent(sx, sy);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 6; ++i) {
            const float t = static_cast<float>(i) / 6.0f;
            io.AddMousePosEvent(sx + (tx - sx) * t, sy + (ty - sy) * t);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    };
    const auto r0 = h.ed->behavior_tree_node_screen(0);
    REQUIRE(r0);
    CHECK(r0->z > 20.0f);

    // Drop the wait on the middle of the sequence: it becomes the sequence's last child.
    drag(1, 2, 0.5f);
    REQUIRE(doc->nodes().size() == 4);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK(doc->nodes()[3].type == ai::NodeType::Wait);
    CHECK(doc->parent_of(3) == 1);
    CHECK(h.ed->behavior_tree_selection() == 3);
    h.frames(2); // layout changes; the canvas redraws

    // Drop it on the left edge of the set: placed before it among the sequence's children.
    drag(3, 2, 0.1f);
    CHECK(doc->nodes()[2].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[3].type == ai::NodeType::Set);
    CHECK(doc->parent_of(2) == 1);
    h.frames(2);

    // A leaf refuses children: dropping the set onto the middle of the wait changes nothing.
    drag(3, 2, 0.5f);
    CHECK(doc->nodes()[2].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[3].type == ai::NodeType::Set);
    // Dragging the sequence into its own child is refused too.
    drag(1, 3, 0.5f);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK(doc->parent_of(1) == 0);

    // Each successful drop is one undo step.
    REQUIRE(doc->undo());
    REQUIRE(doc->undo());
    CHECK(doc->nodes()[1].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[2].type == ai::NodeType::Sequence);
}

TEST_CASE("studio import queue: reimport runs in the background, the panel lists results, cancel and retry") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Queue Game", "Queue Game", "3d").ok());
    auto* q = h.ed->import_queue();
    REQUIRE(q != nullptr);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2))); // the project's own assets, queued on open
    const sfs::path tex = h.ed->project()->root() / "assets" / "textures";
    sfs::create_directories(tex);
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(tex / "queued.png", *png).ok());
    REQUIRE(fs::write_text_atomic(tex / "broken.png", "not a png").ok());

    // Reimport returns at once; the work shows in the queue (and the status bar) while it runs.
    q->set_paused(true);
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(q->progress().queued >= 2);
    h.ed->show_panel(editor::Panel::ImportQueue);
    CHECK(h.ed->panel_open(editor::Panel::ImportQueue));
    h.frames(2);
    CHECK(ImGui::FindWindowByName("Import Queue") != nullptr);

    // Cancelled while paused, then retried.
    CHECK(q->cancel_all() >= 2);
    CHECK(q->progress().cancelled >= 2);
    CHECK_FALSE(q->progress().busy());
    CHECK(q->retry_failed() >= 2);
    q->set_paused(false);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto items = q->items();
    const auto find = [&](std::string_view path) {
        const auto it = std::find_if(items.begin(), items.end(), [&](const assets::ImportItem& i) { return i.path == path; });
        return it == items.end() ? nullptr : &*it;
    };
    const auto* good = find("textures/queued.png");
    const auto* bad = find("textures/broken.png");
    REQUIRE(good);
    REQUIRE(bad);
    // Imported here, or already current when the Assets panel's thumbnail cooked it on demand.
    CHECK((good->state == assets::ImportState::Imported || good->state == assets::ImportState::UpToDate));
    CHECK(bad->state == assets::ImportState::Failed);
    CHECK_FALSE(bad->error.empty());
    // The Studio's database sees the background result as current.
    const auto* rec = h.ed->assets()->find_path("textures/queued.png");
    REQUIRE(rec);
    auto fresh = h.ed->assets()->is_up_to_date(rec->uuid);
    REQUIRE(fresh.ok());
    CHECK(*fresh);
    h.frames(2); // the panel draws finished rows

    // Clear Finished empties the list; a second reimport finds everything but the broken file current.
    q->clear_finished();
    CHECK(q->items().empty());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto again = q->progress();
    CHECK(again.imported == 0);
    CHECK(again.failed == 1);
    CHECK(again.up_to_date + 1 == again.total);
    h.frames(1);
}

#ifdef GAMUT_TEST_PLUGIN_OK
TEST_CASE("studio plugins: editor plugins add undoable commands; Play loads player copies") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    const sfs::path root = h.dir / "Plugin Game";
    REQUIRE(h.ed->create_project(root, "Plugin Game", "3d").ok());
    CHECK(h.ed->plugin_manifests().empty());

    // A plugin folder like `gamut plugins new` makes, holding the test library.
    const sfs::path pdir = root / "plugins" / "tools";
    sfs::create_directories(pdir / "bin");
    const sfs::path lib(GAMUT_TEST_PLUGIN_OK);
    sfs::copy_file(lib, pdir / "bin" / lib.filename());
    std::ofstream(pdir / "tools.vplugin") << std::format(
        R"({{"name":"tools","version":"1.0.0","api":"1.1","libraries":{{"{}":"bin/{}"}}}})", plugin::platform_key(),
        lib.filename().string());
    h.ed->reload_plugins();
    REQUIRE(h.ed->plugin_manifests().size() == 1);
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);
    REQUIRE(h.ed->editor_plugins()->commands().size() == 5);
    h.ed->set_panel_open(editor::Panel::Plugins, true);
    h.frames(3);

    // A command edits the scene as one undo step.
    REQUIRE(h.ed->run_plugin_command("tools.spawn").ok());
    const auto cube = h.ed->active_scene().find_by_name("PluginCube");
    REQUIRE_FALSE(cube.is_null());
    CHECK_FALSE(h.ed->active_scene().find_by_name("PluginCubeChild").is_null());
    h.ed->undo();
    CHECK(h.ed->active_scene().find_by_name("PluginCube").is_null());
    CHECK(h.ed->active_scene().find_by_name("PluginCubeChild").is_null());
    h.ed->redo();
    CHECK_FALSE(h.ed->active_scene().find_by_name("PluginCube").is_null());
    const auto broken = h.ed->run_plugin_command("tools.broken");
    REQUIRE_FALSE(broken.ok());
    CHECK(broken.error().message == "broken failed: nothing selected");
    h.frames(2);

    // Studio extensions (gamut.editor.2, ADR-0966): a panel window drawn with gamut.ui.1, a
    // plugin component type in Add Component with an inspector and a gizmo, all undoable.
    const auto pcube = [&] { return h.ed->active_scene().find_by_name("PluginCube"); };
    const auto panels = h.ed->plugin_panels();
    REQUIRE(panels.size() == 1);
    CHECK(panels[0].title == "Spinner Stats");
    h.ed->set_plugin_panel_open("tools.stats", true);
    h.frames(2);
    CHECK(h.ed->plugin_panel_draws() >= 2);
    const auto report = json::parse(*h.ed->editor_plugins()->call("tools.editor2_report", "null"));
    REQUIRE(report);
    CHECK((*report)["ui"].as_bool()); // Studio serves gamut.ui.1
    CHECK((*report)["panel"].as_number() >= 2);
    CHECK((*report)["refused"].as_number() == (*report)["panel"].as_number()); // panels cannot edit

    const auto choices = h.ed->component_choices(pcube());
    const auto spinner = std::find_if(choices.begin(), choices.end(), [](const auto& c) { return c.id == "test.Spinner"; });
    REQUIRE(spinner != choices.end());
    CHECK(spinner->category == "Plugins");
    CHECK(spinner->name == "Spinner");
    CHECK_FALSE(spinner->present);
    REQUIRE(h.ed->add_component(pcube(), "test.Spinner"));
    CHECK_FALSE(h.ed->add_component(pcube(), "test.Spinner")); // once per entity
    const auto spinner_data = [&]() -> const json::Value* {
        const auto* u = h.ed->active_scene().world().get<scene::UnknownComponents>(pcube());
        if (!u) return nullptr;
        for (const auto& [k, v] : u->components)
            if (k == "test.Spinner") return &v;
        return nullptr;
    };
    REQUIRE(spinner_data());
    CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(1.5));
    h.ed->undo();
    CHECK(spinner_data() == nullptr);
    h.ed->redo();
    REQUIRE(spinner_data());
    json::Value edited = *spinner_data();
    edited.set("speed", 7.0);
    REQUIRE(h.ed->set_plugin_component(pcube(), "test.Spinner", edited).ok());
    CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(7.0));
    CHECK_FALSE(h.ed->set_plugin_component(pcube(), "test.Missing", edited).ok());

    // Selected, its inspector draws through the plugin and its gizmo reaches the viewport.
    h.ed->select(pcube());
    h.frames(3);
    const auto after = json::parse(*h.ed->editor_plugins()->call("tools.editor2_report", "null"));
    CHECK((*after)["inspector"].as_number() >= 1);
    CHECK(h.ed->plugin_gizmo_lines().size() == 33);
    // ADR-1071: the gizmo's handle_point shows a draggable handle; a drag writes the key live
    // and the release is one undo step.
    REQUIRE(h.ed->plugin_handles().size() == 1);
    {
        const auto& hd = h.ed->plugin_handles()[0];
        CHECK(hd.component == "test.Spinner");
        CHECK(hd.key == "target");
        const math::Vec2 vs{800, 600};
        const auto at = h.ed->gizmo_view(vs).project(hd.world);
        REQUIRE(at);
        CHECK_FALSE(h.ed->plugin_handle_press({at->x + 200, at->y + 200}, vs)); // nothing there
        REQUIRE(h.ed->plugin_handle_press(*at, vs));
        CHECK(h.ed->plugin_handle_dragging());
        h.ed->plugin_handle_drag({at->x + 40, at->y + 10}, vs);
        REQUIRE((*spinner_data())["target"].is_array());
        const float moved_x = (*spinner_data())["target"][std::size_t{0}].as_float();
        CHECK(moved_x != doctest::Approx(0.0f));
        CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(7.0)); // other keys kept
        REQUIRE(h.ed->plugin_handle_release());
        CHECK_FALSE(h.ed->plugin_handle_dragging());
        h.ed->undo();
        CHECK((*spinner_data())["target"].is_null());
        h.ed->redo();
        CHECK((*spinner_data())["target"][std::size_t{0}].as_float() == doctest::Approx(moved_x));
        // Cancel puts the handle back without an undo step.
        h.frames(1);
        const auto at2 = h.ed->gizmo_view(vs).project(h.ed->plugin_handles().at(0).world);
        REQUIRE(at2);
        REQUIRE(h.ed->plugin_handle_press(*at2, vs));
        h.ed->plugin_handle_drag({at2->x - 60, at2->y}, vs);
        h.ed->plugin_handle_cancel();
        CHECK((*spinner_data())["target"][std::size_t{0}].as_float() == doctest::Approx(moved_x));
        CHECK_FALSE(h.ed->plugin_handle_release()); // no drag left
    }
    REQUIRE(h.ed->remove_plugin_component(pcube(), "test.Spinner"));
    CHECK(spinner_data() == nullptr);
    h.ed->undo();
    CHECK(spinner_data() != nullptr);
    h.ed->set_plugin_panel_open("tools.stats", false);
    h.frames(1);

    // Play swaps the editor copy for a fresh player copy (no editor interface, no commands).
    h.ed->play();
    h.frames(2);
    CHECK(h.ed->editor_plugins() == nullptr);
    REQUIRE(h.ed->play_plugins() != nullptr);
    CHECK(h.ed->play_plugins()->loaded_count() == 1);
    CHECK(h.ed->play_plugins()->commands().empty());
    CHECK(*h.ed->play_plugins()->call("tools.has_editor", "null") == "false");
    CHECK_FALSE(h.ed->run_plugin_command("tools.spawn").ok());
    h.ed->stop();
    h.frames(2);
    CHECK(h.ed->play_plugins() == nullptr);
    REQUIRE(h.ed->play_plugin_statuses().size() == 1);
    CHECK(h.ed->play_plugin_statuses()[0].state == plugin::State::Loaded);
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);

    // Disabling writes the manifest and unloads; enabling brings it back.
    REQUIRE(h.ed->set_plugin_enabled("tools", false).ok());
    CHECK(h.ed->editor_plugins()->loaded_count() == 0);
    CHECK(h.ed->editor_plugins()->commands().empty());
    REQUIRE(h.ed->set_plugin_enabled("tools", true).ok());
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);

    // New Plugin scaffolds a folder; it shows as unbuilt until compiled.
    REQUIRE(h.ed->create_plugin("my_tool").ok());
    CHECK(sfs::exists(root / "plugins" / "my_tool" / "my_tool.vplugin"));
    CHECK(h.ed->plugin_manifests().size() == 2);
    CHECK_FALSE(h.ed->create_plugin("my_tool").ok());
    h.frames(3);

    // Automatic hot reload (ADR-0707): the loaded library is a shadow copy, so a rebuild can
    // overwrite the original; once the change settles the editor plugins reload by themselves.
    const sfs::path built = pdir / "bin" / lib.filename();
    const sfs::path shadow = root / ".gamut" / "cache" / "plugins";
    CHECK(sfs::is_directory(shadow));
    CHECK_FALSE(sfs::is_empty(shadow));
    CHECK(h.ed->editor_plugins()->status("tools")->library == built);
    // Compare load generations, not manager addresses: the replacement manager is allocated
    // right after the old one is freed and the allocator may return the same block (macOS did).
    const std::uint64_t before = h.ed->editor_plugin_generation();
    CHECK_FALSE(h.ed->check_plugin_changes(100.0)); // nothing changed
    const auto stamp = sfs::last_write_time(built);
    sfs::copy_file(lib, built, sfs::copy_options::overwrite_existing);
    sfs::last_write_time(built, stamp + std::chrono::seconds(5));
    CHECK_FALSE(h.ed->check_plugin_changes(101.0)); // seen, still settling
    CHECK(h.ed->check_plugin_changes(102.0));
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugin_generation() == before + 1);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);
    CHECK(h.ed->editor_plugins()->commands().size() == 5);
    CHECK_FALSE(h.ed->check_plugin_changes(103.0)); // reported once
    // Turned off, or unloaded on purpose, a change is left alone.
    h.ed->set_auto_reload_plugins(false);
    sfs::last_write_time(built, stamp + std::chrono::seconds(9));
    CHECK_FALSE(h.ed->check_plugin_changes(104.0));
    CHECK_FALSE(h.ed->check_plugin_changes(106.0));
    h.ed->set_auto_reload_plugins(true);
    h.frames(1);

    h.ed->unload_plugins();
    CHECK(h.ed->editor_plugins() == nullptr);
    CHECK_FALSE(h.ed->check_plugin_changes(108.0));
    CHECK_FALSE(h.ed->check_plugin_changes(110.0));
    CHECK(h.ed->editor_plugins() == nullptr);
    h.frames(1);
}
#endif

TEST_CASE("studio UI editor: add elements, preview sizes, drag to move and resize, anchors, undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "UI Game", "UI Game", "2d").ok());
    h.frames(2);
    h.ed->new_scene(); // the 2D template's scene already has a HUD canvas
    h.ed->show_panel(editor::Panel::UiEditor);
    h.frames(2); // empty state: no canvas yet
    auto& s = h.ed->active_scene();
    auto& w = s.world();
    CHECK(h.ed->ui_editor_canvas().is_null());

    // Adding a button with no canvas creates both, as one undo step.
    const std::size_t undo_before = h.ed->undo_stack().position();
    const auto button = h.ed->create_ui_element(editor::UiElementKind::Button);
    REQUIRE_FALSE(button.is_null());
    const auto canvas = h.ed->ui_editor_canvas();
    REQUIRE_FALSE(canvas.is_null());
    CHECK(gameui::parent_element(s, button) == canvas);
    CHECK(w.has<gameui::UiButtonComponent>(button));
    CHECK(w.get<gameui::UiTextComponent>(button)->text == "Button");
    CHECK(h.ed->undo_stack().position() == undo_before + 1);
    REQUIRE(h.ed->selection().size() == 1);
    CHECK(h.ed->selection()[0] == s.uuid(button));
    h.frames(3);

    // The preview renders at the canvas reference size with the button drawn in its place.
    REQUIRE(h.ed->ui_editor_texture().valid());
    const auto* desc = gpu().ctx->device().describe(h.ed->ui_editor_texture());
    REQUIRE(desc);
    CHECK(desc->width == 1280);
    CHECK(desc->height == 720);
    const auto pr = h.ed->ui_editor_preview_rect(button);
    REQUIRE(pr);
    CHECK(pr->x == doctest::Approx(640 - 120));
    CHECK(pr->w == doctest::Approx(240));
    {
        auto px = gpu().ctx->device().read_texture(h.ed->ui_editor_texture());
        REQUIRE(px.ok());
        test::save_output("ui_editor_preview", 1280, 720, *px);
        const auto bg = test::pixel(*px, 1280, 20, 20);
        const auto on = test::pixel(*px, 1280, 640 - 100, 360 - 20); // inside the button, left of the label
        CHECK(test::channel(bg, 2) < 60);
        CHECK(test::channel(on, 2) > 65); // the button's blue-grey fill (0.30 blue)
    }

    // Undo removes the canvas and the button together; redo brings both back.
    const Uuid canvas_id = s.uuid(canvas);
    h.ed->undo();
    CHECK(s.find(canvas_id).is_null());
    h.ed->redo();
    const auto c2 = h.ed->ui_editor_canvas();
    REQUIRE_FALSE(c2.is_null());
    const auto btn = s.find_by_name("Button");
    REQUIRE_FALSE(btn.is_null());
    h.ed->select(btn);
    h.frames(3);

    // Drag the button with the mouse: one undo step, snapped to the 10-unit grid.
    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](float sx, float sy, float dx, float dy) {
        io.AddMousePosEvent(sx, sy);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 5; ++i) {
            io.AddMousePosEvent(sx + dx * static_cast<float>(i) / 5.0f, sy + dy * static_cast<float>(i) / 5.0f);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    };
    const auto before = h.ed->ui_element_rect(btn);
    REQUIRE(before);
    const auto scr = h.ed->ui_editor_element_screen(btn);
    REQUIRE(scr);
    const float z = h.ed->ui_editor_zoom();
    REQUIRE(z > 0.05f);
    const std::size_t pos0 = h.ed->undo_stack().position();
    drag(scr->x + scr->z * 0.3f, scr->y + scr->w * 0.5f, 100.0f * z, 50.0f * z); // 100 x 50 canvas units
    const auto moved = h.ed->ui_element_rect(btn);
    REQUIRE(moved);
    CHECK(moved->x == doctest::Approx(before->x + 100).epsilon(0.02));
    CHECK(moved->y == doctest::Approx(before->y + 50).epsilon(0.02));
    CHECK(std::fmod(moved->x, 10.0f) == doctest::Approx(0.0f));
    CHECK(moved->w == doctest::Approx(before->w));
    CHECK(h.ed->undo_stack().position() == pos0 + 1);

    // Drag the east handle: wider, left edge fixed.
    const auto scr2 = h.ed->ui_editor_element_screen(btn);
    REQUIRE(scr2);
    drag(scr2->x + scr2->z, scr2->y + scr2->w * 0.5f, 60.0f * z, 0.0f);
    const auto wider = h.ed->ui_element_rect(btn);
    REQUIRE(wider);
    CHECK(wider->x == doctest::Approx(moved->x));
    CHECK(wider->w == doctest::Approx(moved->w + 60).epsilon(0.02));
    CHECK(h.ed->undo_stack().position() == pos0 + 2);
    h.ed->undo();
    CHECK(h.ed->ui_element_rect(btn)->w == doctest::Approx(moved->w));
    h.ed->undo();
    CHECK(h.ed->ui_element_rect(btn)->x == doctest::Approx(before->x));

    // Clicking an empty spot selects the canvas.
    const auto cs = h.ed->ui_editor_element_screen(c2);
    REQUIRE(cs);
    io.AddMousePosEvent(cs->x + 8, cs->y + 8);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    REQUIRE(h.ed->selection().size() == 1);
    CHECK(h.ed->selection()[0] == s.uuid(c2));

    // Anchor presets keep the element in place; with Top Left it keeps its size on a wider screen.
    const auto keep = h.ed->ui_element_rect(btn);
    REQUIRE(h.ed->apply_ui_anchor_preset(btn, editor::UiAnchorPreset::TopLeft));
    const auto* rc = w.get<gameui::UiRectComponent>(btn);
    CHECK(rc->anchor_min.x == 0.0f);
    CHECK(rc->pivot.y == 0.0f);
    const auto same = h.ed->ui_element_rect(btn);
    CHECK(same->x == doctest::Approx(keep->x));
    CHECK(same->y == doctest::Approx(keep->y));
    REQUIRE(h.ed->apply_ui_anchor_preset(btn, editor::UiAnchorPreset::StretchAll));
    CHECK(w.get<gameui::UiRectComponent>(btn)->anchor_max.x == 1.0f);
    CHECK(h.ed->ui_element_rect(btn)->w == doctest::Approx(keep->w));

    // Phone portrait preview re-renders at that size; the stretched button follows the width.
    h.ed->set_ui_preview_size(1080, 2340);
    h.frames(3);
    desc = gpu().ctx->device().describe(h.ed->ui_editor_texture());
    REQUIRE(desc);
    CHECK(desc->width == 1080);
    CHECK(desc->height == 2340);
    REQUIRE(h.ed->ui_editor_preview_rect(btn));
    h.ed->set_ui_preview_size(0, 0);
    h.frames(2);

    // Elements in a layout group only resize.
    const auto list = h.ed->create_ui_element(editor::UiElementKind::VerticalLayout, c2);
    const auto text = h.ed->create_ui_element(editor::UiElementKind::Text, list);
    REQUIRE_FALSE(text.is_null());
    CHECK(gameui::placed_by_layout(s, text));
    CHECK_FALSE(h.ed->apply_ui_anchor_preset(text, editor::UiAnchorPreset::Center));
    REQUIRE(h.ed->set_ui_element_rect(text, {500, 500, 280, 48}));
    CHECK(w.get<gameui::UiRectComponent>(text)->size.y == doctest::Approx(48));
    CHECK(w.get<gameui::UiRectComponent>(text)->position.x == doctest::Approx(0));
    h.frames(2);

    // Several elements: align, distribute, match size and move together, each one undo step.
    {
        REQUIRE(h.ed->set_ui_element_rect(list, {900, 20, 320, 400})); // out of the way of the boxes below
        const auto pa = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        const auto pb = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        const auto pc = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        REQUIRE(h.ed->set_ui_element_rect(pa, {100, 500, 100, 40}));
        REQUIRE(h.ed->set_ui_element_rect(pb, {300, 560, 60, 60}));
        REQUIRE(h.ed->set_ui_element_rect(pc, {700, 520, 140, 30}));
        h.frames(2);
        const std::array<scene::Entity, 3> group{pa, pb, pc};
        const std::size_t u0 = h.ed->undo_stack().position();
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::Top));
        CHECK(h.ed->ui_element_rect(pb)->y == doctest::Approx(500));
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(500));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(700)); // the other axis stays
        CHECK(h.ed->undo_stack().position() == u0 + 1);
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::Right));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(740));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(780));
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(100));
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::CenterY));
        // Bounds 500..540 (pb is 60 high: 500..560): centre 530.
        CHECK(h.ed->ui_element_rect(pa)->y == doctest::Approx(510));
        CHECK(h.ed->ui_element_rect(pb)->y == doctest::Approx(500));
        // Distribute: the outer two stay, the gaps become equal ((840 - 100 - 300) / 2 = 220).
        REQUIRE(h.ed->distribute_ui_elements(group, editor::UiDistribute::Horizontal));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(100));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(420));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(700));
        CHECK_FALSE(h.ed->distribute_ui_elements(std::span(group).first(2), editor::UiDistribute::Horizontal));
        // Match size copies the first element's size; the top-left stays.
        REQUIRE(h.ed->match_ui_element_size(group, editor::UiMatchSize::Width));
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(100));
        CHECK(h.ed->ui_element_rect(pb)->h == doctest::Approx(60));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(420));
        REQUIRE(h.ed->match_ui_element_size(group, editor::UiMatchSize::Both));
        CHECK(h.ed->ui_element_rect(pc)->h == doctest::Approx(40));
        // One element aligns with its parent (the 1280 x 720 canvas).
        REQUIRE(h.ed->align_ui_elements(std::span(group).first(1), editor::UiAlign::Right));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(1180));
        REQUIRE(h.ed->align_ui_elements(std::span(group).first(1), editor::UiAlign::Left));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(0));
        // Layout-placed elements do not move; a group of only those is refused.
        const std::array<scene::Entity, 1> only_text{text};
        CHECK_FALSE(h.ed->align_ui_elements(only_text, editor::UiAlign::Left));
        CHECK_FALSE(h.ed->move_ui_elements(only_text, 5, 5));
        // A listed child moves with its listed parent, not twice.
        const auto child = h.ed->create_ui_element(editor::UiElementKind::Image, pb);
        REQUIRE_FALSE(child.is_null());
        REQUIRE(h.ed->set_ui_element_rect(child, {10, 10, 20, 20})); // inside pb
        h.frames(2);
        const float child_x = h.ed->ui_element_rect(child)->x;
        const float pb_x = h.ed->ui_element_rect(pb)->x;
        const std::array<scene::Entity, 2> parent_child{pb, child};
        const std::size_t u1 = h.ed->undo_stack().position();
        REQUIRE(h.ed->move_ui_elements(parent_child, 30, 0));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(pb_x + 30));
        CHECK(h.ed->ui_element_rect(child)->x == doctest::Approx(child_x));
        CHECK(h.ed->undo_stack().position() == u1 + 1);
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(pb_x));
        h.frames(2);

        // Mouse: Shift+click picks (Ctrl+left click is a right click on macOS) two elements, dragging one moves both as one undo step.
        h.ed->select(pa);
        h.frames(2);
        const auto sa = h.ed->ui_editor_element_screen(pa);
        const auto sc = h.ed->ui_editor_element_screen(pc);
        REQUIRE(sa);
        REQUIRE(sc);
        io.AddKeyEvent(ImGuiMod_Shift, true);
        io.AddMousePosEvent(sc->x + sc->z * 0.5f, sc->y + sc->w * 0.5f);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(1);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        h.frames(1);
        REQUIRE(h.ed->ui_editor_selection().size() == 2);
        const auto ra = *h.ed->ui_element_rect(pa);
        const auto rcx = *h.ed->ui_element_rect(pc);
        const std::size_t u2 = h.ed->undo_stack().position();
        drag(sa->x + sa->z * 0.5f, sa->y + sa->w * 0.5f, 0.0f, -100.0f * z);
        CHECK(h.ed->ui_element_rect(pa)->y == doctest::Approx(ra.y - 100).epsilon(0.02));
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(rcx.y - 100).epsilon(0.02));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rcx.x));
        CHECK(h.ed->undo_stack().position() == u2 + 1);
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(rcx.y));
        h.frames(2);

        // A box dragged from an empty spot selects what it touches (outermost elements only).
        const auto sb = h.ed->ui_editor_element_screen(pb);
        const auto sc2 = h.ed->ui_editor_element_screen(pc);
        REQUIRE(sb);
        REQUIRE(sc2);
        const float bx0 = sb->x - 6.0f, by0 = std::min(sb->y, sc2->y) - 6.0f;
        drag(bx0, by0, (sc2->x + 4.0f) - bx0, (std::max(sb->y + sb->w, sc2->y + sc2->w) + 4.0f) - by0);
        auto picked = h.ed->ui_editor_selection();
        CHECK(picked.size() == 2);
        CHECK(std::ranges::find(picked, pb) != picked.end());
        CHECK(std::ranges::find(picked, pc) != picked.end());
        CHECK(std::ranges::find(picked, child) == picked.end());

        // Several elements resize as one box and take anchors together (ADR-1221).
        const std::array<scene::Entity, 2> pair{pb, pc};
        const auto gb = h.ed->ui_elements_bounds(pair);
        REQUIRE(gb);
        const auto rb0 = *h.ed->ui_element_rect(pb), rc0 = *h.ed->ui_element_rect(pc);
        const std::size_t u3 = h.ed->undo_stack().position();
        REQUIRE(h.ed->resize_ui_elements(pair, {gb->x, gb->y, gb->w * 2, gb->h}));
        CHECK(h.ed->undo_stack().position() == u3 + 1);
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w * 2));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rc0.x + (rc0.x - std::min(rb0.x, rc0.x))));
        CHECK(h.ed->ui_element_rect(pc)->h == doctest::Approx(rc0.h));
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w));
        CHECK_FALSE(h.ed->resize_ui_elements(only_text, {0, 0, 10, 10}));
        h.frames(2);
        // The group's box has its own handles: dragging the bottom-right one widens both.
        const auto qb = h.ed->ui_editor_element_screen(pb), qc = h.ed->ui_editor_element_screen(pc);
        REQUIRE(qb);
        REQUIRE(qc);
        const float gx1 = std::max(qb->x + qb->z, qc->x + qc->z), gy1 = std::max(qb->y + qb->w, qc->y + qc->w);
        drag(gx1, gy1, 50.0f * z, 0.0f);
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w * (gb->w + 50) / gb->w).epsilon(0.05));
        CHECK(h.ed->ui_element_rect(pc)->w == doctest::Approx(rc0.w * (gb->w + 50) / gb->w).epsilon(0.05));
        CHECK(h.ed->undo_stack().position() == u3 + 1); // one step (the resize above was undone)
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pc)->w == doctest::Approx(rc0.w));
        REQUIRE(h.ed->apply_ui_anchor_preset(std::span<const scene::Entity>(pair), editor::UiAnchorPreset::TopLeft));
        CHECK(w.get<gameui::UiRectComponent>(pb)->anchor_max.x == 0.0f);
        CHECK(w.get<gameui::UiRectComponent>(pc)->anchor_max.x == 0.0f);
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rc0.x));
        h.frames(2);
    }

    // Every kind can be added and the window draws with it; Play makes the editor view-only.
    for (int k = static_cast<int>(editor::UiElementKind::Panel); k <= static_cast<int>(editor::UiElementKind::ScrollView); ++k)
        CHECK_FALSE(h.ed->create_ui_element(static_cast<editor::UiElementKind>(k), c2).is_null());
    h.frames(2);
    h.ed->play();
    h.frames(2);
    CHECK(h.ed->create_ui_element(editor::UiElementKind::Panel).is_null());
    h.ed->stop();
    h.frames(2);
}

TEST_CASE("studio area light: create from the command palette, edit in the Inspector, draw its outline, undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    const sfs::path root = h.dir / "Area Game";
    REQUIRE(h.ed->create_project(root, "Area Game", "3d").ok());
    auto& w = h.ed->edit_scene().world();
    const std::size_t before = (w.alive_count() - w.count<scene::TransientComponent>());
    CHECK(h.ed->run_command("Entity: Create Area Light"));
    CHECK((w.alive_count() - w.count<scene::TransientComponent>()) == before + 1);
    const scene::Entity panel = h.ed->selected(); // new entities are selected
    REQUIRE_FALSE(panel.is_null());
    const auto* l = w.get<scene::LightComponent>(panel);
    REQUIRE(l != nullptr);
    CHECK(l->type == scene::LightComponent::Type::Area);
    CHECK(l->width == doctest::Approx(2.0f));
    CHECK(l->height == doctest::Approx(1.0f));
    CHECK_FALSE(l->baked);
    CHECK(w.get<scene::Name>(panel)->value == "Area Light");
    // Selected: the Inspector shows its fields and the viewport draws its outline.
    h.ed->show_panel(editor::Panel::Inspector);
    h.frames(3);
    // As a spot light the Inspector also shows the Cookie texture field (ADR-0195); an unknown
    // cookie id is drawn without crashing and survives the frames.
    auto* spot = w.get<scene::LightComponent>(panel);
    spot->type = scene::LightComponent::Type::Spot;
    const Uuid cookie = Uuid::generate();
    spot->cookie = cookie;
    h.frames(3);
    CHECK(w.get<scene::LightComponent>(panel)->cookie == cookie);
    CHECK(h.ed->run_command("Edit: Undo"));
    CHECK((w.alive_count() - w.count<scene::TransientComponent>()) == before);
}

TEST_CASE("studio: graph canvas selection, clipboard, align, reroute, search and Switch cases (ADR-0360)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "GraphCanvas";
    REQUIRE(h.ed->create_project(root, "GraphCanvas", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Canvas.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t start = 1, log = 2; // the starter graph: On Start -> Log

    // Selection: select, select all, rectangle query; unknown ids are dropped.
    ed.graph_select({log, 9999});
    REQUIRE(ed.graph_selection().size() == 1);
    CHECK(ed.graph_selected_node() == log);
    ed.graph_select_all();
    CHECK(ed.graph_selection().size() == ed.editing_graph().nodes.size());
    const auto* ln = ed.editing_graph().node(log);
    const auto hit = ed.graph_nodes_in_rect(ln->x - 1, ln->y - 1, ln->x + 1, ln->y + 1);
    CHECK(std::ranges::find(hit, log) != hit.end());
    CHECK(ed.graph_nodes_in_rect(-90000, -90000, -89000, -89000).empty());

    // Copy + paste keeps the internal link and gets fresh ids; one undo removes the paste.
    ed.graph_select({start, log});
    const std::string clip = ed.graph_copy_selection();
    CHECK(clip.find("gamut_graph_clipboard") != std::string::npos);
    const std::size_t nodes_before = ed.editing_graph().nodes.size(), links_before = ed.editing_graph().links.size();
    const auto pasted = ed.graph_paste(clip, 400, 400);
    REQUIRE(pasted.size() == 2);
    CHECK(ed.editing_graph().nodes.size() == nodes_before + 2);
    CHECK(ed.editing_graph().links.size() == links_before + 1);
    CHECK(ed.graph_selection().size() == 2);
    CHECK(ed.graph_paste("not a graph", 0, 0).empty());
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().nodes.size() == nodes_before);
    // Duplicate and delete selection.
    ed.graph_select({log});
    const auto dup = ed.graph_duplicate_selection();
    REQUIRE(dup.size() == 1);
    CHECK(ed.editing_graph().node(dup[0])->type == "debug.log");
    REQUIRE(ed.graph_delete_selection());
    CHECK(ed.editing_graph().node(dup[0]) == nullptr);

    // Align left and distribute.
    const auto a = ed.graph_add_node("math.add", 100, 0);
    const auto b = ed.graph_add_node("math.add", 160, 200);
    const auto c = ed.graph_add_node("math.add", 220, 900);
    ed.graph_select({a, b, c});
    REQUIRE(ed.graph_align_selection(gamut::editor::Editor::GraphAlign::Left));
    CHECK(ed.editing_graph().node(b)->x == doctest::Approx(100));
    CHECK(ed.editing_graph().node(c)->x == doctest::Approx(100));
    REQUIRE(ed.graph_distribute_selection(false));
    const float gap1 = ed.editing_graph().node(b)->y - ed.editing_graph().node(a)->y;
    const float gap2 = ed.editing_graph().node(c)->y - ed.editing_graph().node(b)->y;
    CHECK(gap1 == doctest::Approx(gap2).epsilon(0.05));

    // Reroute knot on the exec wire On Start -> Log keeps the program the same.
    graph::GraphLink exec_link{};
    for (const auto& l : ed.editing_graph().links)
        if (l.from_node == start && l.to_node == log) exec_link = l;
    REQUIRE(exec_link.from_node == start);
    const auto knot = ed.graph_insert_reroute(exec_link, 200, 0);
    REQUIRE(knot != 0);
    CHECK(ed.editing_graph().node(knot)->type == "flow.reroute");
    CHECK(ed.graph_insert_reroute(exec_link, 0, 0) == 0); // that link is gone now
    CHECK(ed.graph_diagnostics().empty());
    REQUIRE(ed.graph_break_pin_links(knot, "out", true));
    CHECK(std::ranges::none_of(ed.editing_graph().links, [&](const graph::GraphLink& l) { return l.from_node == knot; }));

    // Search ranks title-prefix matches first.
    const auto found = ed.graph_search_nodes("switch");
    REQUIRE_FALSE(found.empty());
    CHECK(found.front()->title.starts_with("Switch"));
    CHECK(ed.graph_search_nodes("zzqqxx").empty());

    // Switch cases: removing a case prunes the link from its pin.
    const auto sw = ed.graph_add_node("flow.switch_int", 0, 600);
    REQUIRE(ed.graph_set_config(sw, "cases", json::Value(json::Array{json::Value(1.0), json::Value(2.0)})));
    const auto tag = ed.graph_add_node("tag.add", 300, 600);
    REQUIRE(ed.graph_connect(sw, "case_1", tag, "in"));
    REQUIRE(ed.graph_set_config(sw, "cases", json::Value(json::Array{json::Value(1.0)})));
    CHECK(std::ranges::none_of(ed.editing_graph().links, [&](const graph::GraphLink& l) { return l.from_node == sw && l.from_pin == "case_1"; }));

    // Variables: drop a Get/Set node; Promote to Variable from an input keeps its value.
    REQUIRE(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(3.0), true}));
    const auto getter = ed.graph_add_variable_node("speed", false, 0, 800);
    REQUIRE(getter != 0);
    CHECK(ed.editing_graph().node(getter)->type == "variable.get");
    CHECK(ed.graph_add_variable_node("nope", true, 0, 0) == 0);
    const auto mul = ed.graph_add_node("math.multiply", 400, 800);
    REQUIRE(ed.graph_set_literal(mul, "b", json::Value(4.0)));
    const auto promoted = ed.graph_promote_to_variable(mul, "b", false);
    REQUIRE(promoted != 0);
    const auto* pv = ed.editing_graph().variable("b");
    REQUIRE(pv != nullptr);
    CHECK(pv->type == graph::PinType::Number);
    CHECK(pv->default_value.as_number() == doctest::Approx(4.0));
    CHECK(std::ranges::any_of(ed.editing_graph().links, [&](const graph::GraphLink& l) {
        return l.from_node == promoted && l.to_node == mul && l.to_pin == "b";
    }));
    const auto setter = ed.graph_promote_to_variable(mul, "result", true);
    REQUIRE(setter != 0);
    CHECK(ed.editing_graph().node(setter)->type == "variable.set");
    CHECK(ed.editing_graph().variable("result") != nullptr);
    CHECK(ed.graph_promote_to_variable(log, "in", false) == 0); // exec pins cannot be promoted
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().variable("result") == nullptr);

    // A Math Expression's pins follow its formula, and a broken one is reported on the node.
    const auto ex = ed.graph_add_node("math.expression", 0, 1000);
    REQUIRE(ed.graph_set_config(ex, "expression", json::Value("speed * 2 + sin(t)")));
    CHECK(ed.editing_graph().input_pins(*ed.editing_graph().node(ex)).size() == 2);

    // Zoom clamps; framing works with and without a selection; the canvas draws.
    ed.set_graph_zoom(100.0f);
    CHECK(ed.graph_zoom() == doctest::Approx(2.5f));
    ed.set_graph_zoom(0.0f);
    CHECK(ed.graph_zoom() == doctest::Approx(0.2f));
    ed.graph_frame(true);
    ed.graph_select({sw});
    ed.graph_frame(false);
    h.frames(3);
    CHECK(ed.graph_zoom() >= 0.2f);
}

TEST_CASE("studio: Collapse to Function moves nodes into a function and keeps the program (ADR-0365)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Collapse";
    REQUIRE(h.ed->create_project(root, "Collapse", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Collapse.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t start = 1, log = 2; // the starter graph: On Start -> Log
    // On Start -> [Add Tag (tag = Join(text, "!"))] -> Log(message = Join.text)
    const auto join = ed.graph_add_node("string.concat", 200, 160);
    REQUIRE(join != 0);
    const auto tag = ed.graph_add_node("tag.add", 300, 0);
    const auto txt = ed.graph_add_node("const.string", 0, 160);
    REQUIRE(ed.graph_set_literal(txt, "value", json::Value("Hi")));
    REQUIRE(ed.graph_set_literal(join, "b", json::Value("!")));
    REQUIRE(ed.graph_connect(txt, "value", join, "a"));
    REQUIRE(ed.graph_connect(join, "text", tag, "tag"));
    REQUIRE(ed.graph_connect(start, "out", tag, "in"));
    REQUIRE(ed.graph_connect(tag, "out", log, "in"));
    REQUIRE(ed.graph_connect(join, "text", log, "message"));
    REQUIRE(ed.graph_diagnostics().empty());

    // Refusals explain themselves.
    std::string why;
    ed.graph_select({start});
    CHECK(ed.graph_collapse_to_function({}, &why) == 0);
    CHECK(why.find("event") != std::string::npos);
    ed.graph_select({join});
    CHECK(ed.graph_collapse_to_function({}, &why) == 0);
    CHECK(why.find("exec") != std::string::npos);

    const std::size_t links_before = ed.editing_graph().links.size();
    ed.graph_select({tag, join});
    const auto call = ed.graph_collapse_to_function("make_tag", &why);
    INFO(why);
    REQUIRE(call != 0);
    const auto* fn = ed.editing_graph().function("make_tag");
    REQUIRE(fn != nullptr);
    REQUIRE(fn->inputs.size() == 1);  // the text from outside
    REQUIRE(fn->outputs.size() == 1); // Join's text, used by Log
    CHECK(fn->inputs[0].type == graph::PinType::String);
    const auto& g = ed.editing_graph();
    const auto linked = [&](std::uint32_t a, std::string_view ap, std::uint32_t b, std::string_view bp) {
        return std::ranges::any_of(g.links, [&](const graph::GraphLink& l) { return l.from_node == a && l.from_pin == ap && l.to_node == b && l.to_pin == bp; });
    };
    CHECK(linked(start, "out", call, "in"));
    CHECK(linked(call, "out", log, "in"));
    CHECK(linked(call, fn->outputs[0].name, log, "message"));
    CHECK(linked(txt, "value", call, fn->inputs[0].name));
    CHECK(g.node(tag)->y > g.node(log)->y); // the body moved below the graph
    CHECK(ed.graph_diagnostics().empty());
    CHECK(ed.editing_graph().comments.size() == 1);
    // One undo restores the original wiring.
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().function("make_tag") == nullptr);
    CHECK(ed.editing_graph().links.size() == links_before);
    REQUIRE(ed.graph_redo());
    h.frames(2);
}

TEST_CASE("studio: graph find matches titles, values and comments in reading order") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Find";
    REQUIRE(h.ed->create_project(root, "Find", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Find.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t log = 2;
    REQUIRE(ed.graph_set_literal(log, "message", json::Value("Hello Door")));
    const auto low = ed.graph_add_node("string.concat", 100, 400);
    const auto high = ed.graph_add_node("string.concat", 100, -300);
    REQUIRE(ed.graph_set_literal(low, "a", json::Value("door")));
    REQUIRE(ed.graph_add_comment_around({high}));
    CHECK(ed.graph_find("").empty());
    CHECK(ed.graph_find("   ").empty());
    CHECK(ed.graph_find("no such thing").empty());
    const auto doors = ed.graph_find("DOOR");
    REQUIRE(doors.size() == 2);
    CHECK(doors[0].node == log); // y order: Log (starter row) before the low Join
    CHECK(doors[0].text.find("message") != std::string::npos);
    CHECK(doors[1].node == low);
    const auto joins = ed.graph_find("join");
    REQUIRE(joins.size() == 2);
    CHECK(joins[0].node == high);
    CHECK(ed.graph_find("on start").size() == 1);
    // A comment frame is found by its text and can be focused.
    std::string frame_text = ed.editing_graph().comments.at(0).text;
    REQUIRE(!frame_text.empty());
    const auto frames = ed.graph_find(frame_text);
    REQUIRE(!frames.empty());
    const auto frame_hit = std::ranges::find_if(frames, [](const auto& f) { return f.node == 0; });
    REQUIRE(frame_hit != frames.end());
    ed.graph_focus_hit(*frame_hit);
    ed.graph_focus_hit(doors[1]);
    CHECK(ed.graph_selection() == std::vector<std::uint32_t>{low});
    h.frames(2);
}

TEST_CASE("demo timelines parse actions and reject mistakes by line (ADR-0396)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script(
        "# tour\n0 lesson 2d\n1.5 step   # floor\n\n20 play\n21 key D down\n22.5 key D up\n23 tap Space\n24 select Main Camera\n"
        "25 notify Well done!\n30 stop\n31 save\n32 quit\n");
    REQUIRE(ok.ok());
    const auto& a = ok.value();
    REQUIRE(a.size() == 11);
    CHECK(a[0].kind == DemoAction::Kind::Lesson);
    CHECK(a[0].arg == "2d");
    CHECK(a[1].time == doctest::Approx(1.5));
    CHECK(a[1].kind == DemoAction::Kind::Step);
    CHECK(a[3].kind == DemoAction::Kind::Key);
    CHECK(a[3].arg == "D");
    CHECK(a[3].down);
    CHECK_FALSE(a[4].down);
    CHECK(a[5].kind == DemoAction::Kind::Tap);
    CHECK(a[6].arg == "Main Camera");
    CHECK(a[7].arg == "Well done!");
    CHECK(a[10].kind == DemoAction::Kind::Quit);
    for (const char* bad : {"x step\n", "1 step\n0 play\n", "1 dance\n", "1 lesson 4d\n", "1 key D sideways\n", "1 play now\n", "1 select\n"}) {
        auto r = gamut::editor::parse_demo_script(bad);
        CHECK_FALSE(r.ok());
        if (!r.ok()) CHECK(r.error().message.starts_with("demo line"));
    }
    CHECK(gamut::editor::parse_demo_script("1 step\n0 play\n").error().message.starts_with("demo line 2"));
}

TEST_CASE("demo pointer aims at the control each action presses (ADR-0400)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script("0 lesson 3d\n1 step\n2 play\n3 key W down\n4 key W up\n5 stop\n6 pointer off\n7 save\n8 quit\n");
    REQUIRE(ok.ok());
    CHECK(ok.value()[6].kind == DemoAction::Kind::Pointer);
    CHECK_FALSE(ok.value()[6].down);
    const gamut::editor::DemoDirector d(ok.value());
    CHECK(d.target(0).empty());
    CHECK(d.target(1) == "lesson.step");
    CHECK(d.target(2) == "toolbar.play");
    CHECK(d.target(3) == "viewport"); // first key after Play clicks into the game
    CHECK(d.target(4).empty());
    CHECK(d.target(5) == "toolbar.stop");
    CHECK(d.target(7) == "toolbar.save");
    CHECK_FALSE(gamut::editor::parse_demo_script("1 pointer maybe\n").ok());
}

TEST_CASE("demo authoring verbs parse, aim at real controls and reject mistakes (ADR-0490)") {
    using gamut::editor::DemoAction;
    using K = DemoAction::Kind;
    auto ok = gamut::editor::parse_demo_script(
        "0 scene 2d My Level\n1 create sprite Ground\n2 move 0 -3.5 0\n3 scale 2 1 1\n4 rotate 0 0 15\n"
        "5 add Collider2D\n6 set Sprite {\"size\": [18, 1]}\n7 role Player\n8 import art/player.png\n"
        "9 camera 0 0 0 12\n10 camera 0 1 0 14 35 -25\n11 panel assets\n12 chapter Part 1 | The ground\n"
        "13 caption Hold D to run\n14 code scripts/coin.luau\n15 spawn models/crate.glb\n16 delete\n17 rename Floor\n"
        "18 select Ground\n");
    REQUIRE(ok.ok());
    const auto& a = ok.value();
    REQUIRE(a.size() == 19);
    CHECK(a[0].kind == K::Scene);
    CHECK(a[0].arg == "2d");
    CHECK(a[0].arg2 == "My Level");
    CHECK(a[1].kind == K::Create);
    CHECK(a[1].arg == "sprite");
    CHECK(a[1].arg2 == "Ground");
    CHECK(a[2].nums == std::vector<float>{0, -3.5f, 0});
    CHECK(a[6].arg == "Sprite");
    CHECK(a[6].arg2 == "{\"size\": [18, 1]}");
    CHECK(a[10].nums.size() == 6);
    CHECK(a[12].arg == "Part 1 | The ground");
    const gamut::editor::DemoDirector d(a);
    CHECK(d.target(1) == "hierarchy.add");
    CHECK(d.label(1) == "Add > Sprite");
    CHECK(d.target(2) == "card.Transform");
    CHECK(d.target(5) == "inspector.add_component");
    CHECK(d.label(5) == "Add Component > Collider 2D");
    CHECK(d.target(6) == "card.Sprite");
    CHECK(d.target(7) == "role.Player");
    CHECK(d.label(7) == "Make it a... > Player");
    CHECK(d.target(8) == "panel.assets");
    CHECK(d.target(9).empty());
    CHECK(d.target(17) == "inspector.name");
    CHECK(d.target(18) == "entity.Ground");
    for (const char* bad : {"1 create dragon\n", "1 move 1 2\n", "1 scale a b c\n", "1 set Sprite [1]\n", "1 set Sprite\n",
                            "1 role Wizard\n", "1 camera 1 2\n", "1 panel nowhere\n", "1 scene 4d X\n", "1 import\n"}) {
        auto r = gamut::editor::parse_demo_script(bad);
        CHECK_FALSE(r.ok());
        if (!r.ok()) CHECK(r.error().message.starts_with("demo line"));
    }
}

TEST_CASE("demo authoring verbs build a playable level from an empty project (ADR-0490)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Empty", "Empty", "empty2d").ok());
    h.frames(2);
    auto ok = gamut::editor::parse_demo_script(
        "0 scene 2d Level One\n0.1 create sprite Ground\n0.2 move 0 -3.5 0\n0.3 set Sprite {\"size\": [18, 1], \"tint\": [0.3, 0.6, 0.3, 1]}\n"
        "0.4 add RigidBody2D\n0.5 set RigidBody2D {\"type\": \"static\"}\n0.6 set Collider2D {\"size\": [18, 1]}\n"
        "0.7 create sprite\n0.8 move -6 -2 0\n0.9 role Player\n1.0 create sprite\n1.1 move 6 -2.2 0\n1.2 role Goal\n"
        "1.3 chapter Done | it works\n1.4 caption Hello\n1.5 camera 0 -1 0 12\n");
    REQUIRE(ok.ok());
    gamut::editor::DemoDirector d(std::move(ok).value());
    for (int f = 0; f <= 240; ++f) { // 4 s: the camera glide that starts at 1.5 s has settled
        d.update(*h.ed, static_cast<float>(f) / 60.0f);
        h.frames(1);
        d.end_frame();
    }
    auto& s = h.ed->edit_scene();
    CHECK(s.name == "Level One");
    const auto ground = s.find_by_name("Ground");
    REQUIRE_FALSE(ground.is_null());
    CHECK(s.world().get<gamut::scene::Transform>(ground)->position.y == doctest::Approx(-3.5f));
    CHECK(s.world().get<gamut::scene::SpriteComponent>(ground)->size.x == doctest::Approx(18.0f));
    CHECK(s.world().has<gamut::physics::Collider2DComponent>(ground));
    CHECK(s.world().count<gamut::script::PlatformerMovementComponent>() == 1);
    CHECK(s.world().count<gamut::script::GoalComponent>() == 1);
    CHECK(h.ed->camera().view_height == doctest::Approx(12.0f));
    CHECK(std::filesystem::exists(h.dir / "Empty" / "scenes" / "level_one.vscene"));
}

TEST_CASE("start screen: a guided lesson makes its own project in one click (ADR-0401)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    using gamut::editor::Lesson;
    REQUIRE(h.ed->start_lesson_project(Lesson::First3D, h.dir).ok());
    CHECK(h.ed->has_project());
    CHECK(h.ed->lesson() == Lesson::First3D);
    CHECK(h.ed->lesson_step() == 0);
    CHECK(std::filesystem::is_directory(h.dir / "My First 3D Game"));
    h.frames(2);
    h.ed->close_project();
    // The name is taken now, so the next one is numbered instead of failing.
    REQUIRE(h.ed->start_lesson_project(Lesson::First3D, h.dir).ok());
    CHECK(std::filesystem::is_directory(h.dir / "My First 3D Game 2"));
    CHECK_FALSE(h.ed->start_lesson_project(Lesson::None, h.dir).ok());
    h.frames(2);
}

TEST_CASE("studio export: presets per target are saved, applied and shared with the CLI (ADR-0965)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Preset Game", "Preset Game", "2d").ok());
    h.ed->open_export_dialog();
    h.frames(2);
    CHECK(h.ed->export_presets().empty());
    CHECK_FALSE(h.ed->save_export_preset("  ").ok());

    // A web preset, stored relative to the project.
    h.ed->set_export_target("web");
    h.ed->export_settings().compression_level = 17;
    REQUIRE(h.ed->save_export_preset("Web").ok());
    // A desktop preset with a custom name and folder.
    h.ed->set_export_target("desktop");
    h.ed->export_settings().compression_level = 12;
    h.ed->export_settings().compress_textures = false;
    REQUIRE(h.ed->save_export_preset("Desktop fast").ok());
    REQUIRE(h.ed->export_presets().size() == 2);
    auto on_disk = player::load_export_presets(h.dir / "Preset Game");
    REQUIRE(on_disk);
    REQUIRE(on_disk->size() == 2);
    CHECK((*on_disk)[0].target == "web");
    CHECK((*on_disk)[0].output == "../Preset Game Export");
    CHECK_FALSE((*on_disk)[1].compress_textures);

    // Applying fills the dialog; drawing it with presets does not crash.
    REQUIRE(h.ed->apply_export_preset("Web").ok());
    CHECK(h.ed->export_target() == "web");
    CHECK(h.ed->export_settings().compression_level == 17);
    CHECK(h.ed->active_export_preset() == "Web");
    h.frames(2);
    CHECK_FALSE(h.ed->apply_export_preset("Missing").ok());

    // Saving over a name replaces it; deleting removes it from the file.
    h.ed->set_export_target("desktop");
    REQUIRE(h.ed->save_export_preset("Web").ok());
    CHECK(h.ed->export_presets().size() == 2);
    CHECK(h.ed->export_presets()[0].target == "desktop");
    REQUIRE(h.ed->delete_export_preset("Web").ok());
    on_disk = player::load_export_presets(h.dir / "Preset Game");
    REQUIRE(on_disk);
    CHECK(on_disk->size() == 1);
    CHECK(h.ed->active_export_preset().empty());
    h.ed->request_export_close();
    h.frames(2);
    h.ed->close_project();
}

TEST_CASE("demo timelines open the Export dialog, press Export and close it (ADR-0414)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script("1 export open\n2 export run\n3 export close\n");
    REQUIRE(ok.ok());
    CHECK(ok.value()[0].kind == DemoAction::Kind::Export);
    CHECK(ok.value()[1].arg == "run");
    const gamut::editor::DemoDirector d(ok.value());
    CHECK(d.target(0) == "toolbar.export");
    CHECK(d.target(1) == "export.run");
    CHECK(d.target(2) == "export.close");
    CHECK_FALSE(gamut::editor::parse_demo_script("1 export now\n").ok());

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->start_lesson_project(gamut::editor::Lesson::First2D, h.dir).ok());
    REQUIRE(h.ed->save_scene().ok());
    h.ed->open_export_dialog();
    h.frames(3);
    h.ed->request_export_run();
    for (int i = 0; i < 600 && !h.ed->exporting() && !h.ed->last_export().has_value() && h.ed->export_error().empty(); ++i) h.frames(1);
    INFO(h.ed->export_error());
    CHECK((h.ed->exporting() || h.ed->last_export().has_value()));
    h.ed->wait_for_export();
    h.frames(2);
    CHECK(h.ed->export_error().empty());
    REQUIRE(h.ed->last_export().has_value());
    CHECK(h.ed->last_export()->files > 0);
    h.ed->request_export_close();
    h.frames(2);
}

TEST_CASE("start screen: sample.json gives samples a beginner summary, tags and order (ADR-0405)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path samples =
        sfs::temp_directory_path() / ("gamut_samples_" + Uuid::generate().to_string().substr(0, 8));
    REQUIRE(project::Project::create(samples / "a_dev", "Alpha Checks", "2d").ok());
    REQUIRE(project::Project::create(samples / "b_game", "Beta Game", "2d").ok());
    REQUIRE(project::Project::create(samples / "c_game", "Gamma Game", "2d").ok());
    { std::ofstream(samples / "a_dev" / "sample.json") << R"({"audience": "developers", "order": 0})"; }
    { std::ofstream(samples / "b_game" / "sample.json") << R"({"order": 2, "tags": ["2D", "Platformer"]})"; }
    { std::ofstream(samples / "c_game" / "README.md") << "# Gamma\n\nWritten for contributors.\n"; }
    { std::ofstream(samples / "c_game" / "sample.json") << R"({"order": 1, "summary": "Collect the gems."})"; }
    Studio s;
    REQUIRE(s.init(samples));
    const auto& list = s.ed->samples();
    REQUIRE(list.size() == 3);
    CHECK(list[0].name == "Gamma Game"); // order 1
    CHECK(list[0].summary == "Collect the gems.");
    CHECK(list[1].name == "Beta Game");
    CHECK(list[1].tags == "2D - Platformer");
    CHECK(list[2].name == "Alpha Checks"); // developer samples go last whatever their order
    CHECK(list[2].for_developers);
    s.ed->set_launcher_page(editor::LauncherPage::Samples);
    s.frames(2);
    std::error_code ec;
    sfs::remove_all(samples, ec);
}

TEST_CASE("studio: Drop to Floor rests the selection on the surface below, as one undo step") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Drop", "Drop", "3d").ok());
    h.ed->new_scene();
    h.frames(1);
    scene::Scene& s = h.ed->edit_scene();
    // A 10x1x10 slab whose top is at y = 0.5, a cube high above it and a second cube above that.
    const scene::Entity floor = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(floor)->position = {0, 0, 0};
    s.world().get<scene::Transform>(floor)->scale = {10, 1, 10};
    const scene::Entity a = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {1, 6, 0};
    const scene::Entity child = h.ed->create_entity(editor::Primitive::Sphere, a);
    s.world().get<scene::Transform>(child)->position = {0, 2, 0};
    const scene::Entity b = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(b)->position = {1, 20, 0};
    s.update_transforms();

    // Nothing selected: nothing happens.
    h.ed->clear_selection();
    CHECK(h.ed->drop_to_floor() == 0);

    // The cube (and its child) settle onto the slab: the cube's bottom (y - 0.5) meets y = 0.5.
    h.ed->select(a);
    CHECK(h.ed->drop_to_floor() == 1);
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(1.0f).epsilon(1e-4));
    CHECK(s.world().get<scene::Transform>(child)->position.y == doctest::Approx(2.0f)); // local, unchanged
    CHECK(h.ed->drop_to_floor() == 0); // already resting

    // The upper cube lands on the child sphere (world y = 3, top at 3.5), the highest surface below it.
    h.ed->select(b);
    CHECK(h.ed->drop_to_floor() == 1);
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(4.0f).epsilon(1e-4));

    // One undo step each.
    h.ed->undo();
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(20.0f));
    h.ed->undo();
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(6.0f));
    h.ed->redo();
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(1.0f).epsilon(1e-4));

    // Nothing below (off the slab's edge, no terrain): stays put.
    s.world().get<scene::Transform>(b)->position = {50, 20, 0};
    s.update_transforms();
    CHECK(h.ed->drop_to_floor() == 0);
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(20.0f));
}

TEST_CASE("studio: camera bookmarks store and recall the view per scene and persist") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    CHECK_FALSE(h.ed->store_camera_bookmark(1)); // no project
    REQUIRE(h.ed->create_project(h.dir / "Marks", "Marks", "3d").ok());
    h.frames(1);
    editor::EditorCamera& cam = h.ed->camera();
    CHECK(h.ed->camera_bookmark_slots().empty());
    CHECK_FALSE(h.ed->recall_camera_bookmark(3));
    CHECK_FALSE(h.ed->store_camera_bookmark(0));
    CHECK_FALSE(h.ed->store_camera_bookmark(10));

    cam.target = {4, 1, -2};
    cam.distance = 7.5f;
    cam.yaw = 1.25f;
    cam.pitch = -0.3f;
    REQUIRE(h.ed->store_camera_bookmark(3));
    cam.target = {0, 0, 0};
    cam.distance = 30.0f;
    cam.yaw = 0.0f;
    REQUIRE(h.ed->store_camera_bookmark(7));
    CHECK(h.ed->camera_bookmark_slots() == std::vector<int>{3, 7});

    REQUIRE(h.ed->recall_camera_bookmark(3));
    CHECK(cam.target.x == doctest::Approx(4.0f));
    CHECK(cam.target.z == doctest::Approx(-2.0f));
    CHECK(cam.distance == doctest::Approx(7.5f));
    CHECK(cam.yaw == doctest::Approx(1.25f));
    CHECK(cam.pitch == doctest::Approx(-0.3f));
    REQUIRE(h.ed->recall_camera_bookmark(7));
    CHECK(cam.distance == doctest::Approx(30.0f));

    // Kept on disk in the project's .gamut folder.
    CHECK(sfs::exists(h.dir / "Marks" / ".gamut" / "camera_bookmarks.json"));
    // Another scene has its own slots.
    h.ed->new_scene();
    CHECK(h.ed->camera_bookmark_slots().empty());
    CHECK_FALSE(h.ed->recall_camera_bookmark(3));
}

TEST_CASE("studio startup: a failed start explains itself in plain language") {
    const Error e = make_error(ErrorCode::DeviceError, "no supported GPU backend");
    const std::string gpu = editor::startup_error_text("gpu", e);
    CHECK(gpu.find("graphics card") != std::string::npos);
    CHECK(gpu.find("no supported GPU backend") != std::string::npos); // the detail stays for reports
#if !defined(__APPLE__)
    CHECK(gpu.find("Vulkan") != std::string::npos);
#endif
    CHECK(editor::startup_error_text("swapchain", e).find("graphics card") != std::string::npos);
    CHECK(editor::startup_error_text("window", e).find("window") != std::string::npos);
    CHECK(editor::startup_error_text("open project", e).find("could not open the project") != std::string::npos);
    CHECK(editor::startup_error_text("editor", e).find("issue tracker") != std::string::npos);
}

TEST_CASE("studio controller editor: edit the robot's .vanim, undo, refuse invalid saves, save reloads the preview (ADR-0488)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlEdit", "CtrlEdit", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const std::string path = s.world().get<animation::AnimatorComponent>(robot)->controller;
    REQUIRE_FALSE(path.empty());
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3); // the Edit tab opens the controller
    CHECK(h.ed->animation_edit_tab_drawn());
    REQUIRE(h.ed->edited_controller() != nullptr);
    CHECK(h.ed->edited_controller_path() == path);
    CHECK_FALSE(h.ed->controller_dirty());
    CHECK(h.ed->controller_problem().empty());
    const std::size_t states = h.ed->edited_controller()->states.size();

    // Add a Wave state, a trigger and a transition into it; each is one undo step.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) { return animation::add_state(c, "Wave", "Idle").ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_state"); }).ok());
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_parameter(c, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_parameter");
    }).ok());
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        auto t = animation::add_transition(c, -1, c.find_state("Wave"));
        if (!t) return std::move(t).error();
        return animation::add_condition(c, *t, c.find_parameter("wave"));
    }).ok());
    CHECK(h.ed->controller_dirty());
    CHECK(h.ed->edited_controller()->states.size() == states + 1);
    h.frames(2); // draws the new state, transition and parameter
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions - 1);
    CHECK(h.ed->redo_controller_edit());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions);

    // A refused edit leaves the document as it was.
    const animation::Controller before = *h.ed->edited_controller();
    CHECK_FALSE(h.ed->edit_controller([](animation::Controller& c) { return animation::rename_state(c, 0, "Wave"); }).ok());
    CHECK(json::stringify(h.ed->edited_controller()->to_json(), false) == json::stringify(before.to_json(), false));

    // An invalid document is not saved (it would break the Animator).
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_transition(c, -1, 0).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_transition"); // any-state, no condition yet
    }).ok());
    CHECK_FALSE(h.ed->controller_problem().empty());
    h.frames(1);
    CHECK_FALSE(h.ed->save_controller().ok());
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->controller_problem().empty());

    // Save writes the file; the running preview picks the new state up.
    REQUIRE(h.ed->begin_animation_preview(robot));
    REQUIRE(h.ed->save_controller().ok());
    CHECK_FALSE(h.ed->controller_dirty());
    auto text = fs::read_text(h.dir / "CtrlEdit" / "assets" / path, 1u << 20);
    REQUIRE(text);
    auto reparsed = animation::Controller::parse(*text, path);
    REQUIRE(reparsed);
    CHECK((*reparsed)->find_state("Wave") >= 0);
    CHECK((*reparsed)->find_parameter("wave") >= 0);
    REQUIRE(h.ed->animation_previewing());
    REQUIRE(h.ed->fire_animation_trigger(robot, "wave"));
    h.frames(4);
    const auto lines = h.ed->animation_debug_lines(robot);
    REQUIRE_FALSE(lines.empty());
    INFO(lines[0]);
    CHECK(lines[0].find("state Wave") != std::string::npos);
    h.ed->end_animation_preview();
    CHECK_FALSE(h.ed->dirty()); // controller edits are asset edits, not scene edits

    // An Animator without a controller gets a new one from the editor (an undoable scene edit).
    s.world().get<animation::AnimatorComponent>(robot)->controller.clear();
    auto made = h.ed->create_controller(robot);
    REQUIRE(made);
    CHECK(made->starts_with("anim/"));
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->controller == *made);
    CHECK(h.ed->edited_controller_path() == *made);
    CHECK(sfs::exists(h.dir / "CtrlEdit" / "assets" / *made));
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->controller.empty());
}

TEST_CASE("studio animation: scrub one clip on the selected character and restore it (ADR-0607)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ClipScrub", "ClipScrub", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const animation::AnimatorComponent before = *s.world().get<animation::AnimatorComponent>(robot);
    REQUIRE_FALSE(before.controller.empty());
    h.ed->select(robot);
    h.ed->set_show_animation(true);
    CHECK_FALSE(h.ed->begin_clip_scrub(robot, "No Such Clip"));
    CHECK_FALSE(h.ed->animation_previewing());

    REQUIRE(h.ed->begin_clip_scrub(robot, "Walk"));
    CHECK(h.ed->clip_scrubbing());
    auto* live = s.world().get<animation::AnimatorComponent>(robot);
    CHECK(live->controller.empty());
    CHECK(live->clip == "Walk");
    h.frames(2); // the panel draws the scrub controls
    CHECK(live->time == doctest::Approx(0.0f)); // paused

    // Two different times give two different poses of some bone.
    auto pose = [&] {
        std::vector<math::Quat> out;
        s.world().each<scene::Transform>([&](ecs::Entity, const scene::Transform& t) { out.push_back(t.rotation); });
        return out;
    };
    REQUIRE(h.ed->scrub_clip("", 0.1f));
    const auto a0 = pose();
    REQUIRE(h.ed->scrub_clip("", 0.5f));
    const auto a1 = pose();
    CHECK(live->time == doctest::Approx(0.5f));
    REQUIRE(a0.size() == a1.size());
    bool moved = false;
    for (std::size_t i = 0; i < a0.size(); ++i)
        moved = moved || std::abs(a0[i].x - a1[i].x) + std::abs(a0[i].y - a1[i].y) + std::abs(a0[i].z - a1[i].z) > 1e-3f;
    CHECK(moved);
    REQUIRE(h.ed->scrub_clip("", 0.1f));
    const auto a2 = pose();
    bool same = true;
    for (std::size_t i = 0; i < a0.size(); ++i) same = same && std::abs(a0[i].x - a2[i].x) + std::abs(a0[i].w - a2[i].w) < 1e-4f;
    CHECK(same); // scrubbing back gives the same pose

    REQUIRE(h.ed->scrub_clip("", 1e6f)); // clamped to the clip's length
    CHECK(live->time > 0.5f);
    CHECK(live->time < 100.0f);
    CHECK(h.ed->scrub_clip("Idle", 0.0f)); // switch clips
    CHECK(live->clip == "Idle");
    CHECK_FALSE(h.ed->scrub_clip("No Such Clip", 0.0f));
    h.frames(2);

    h.ed->end_animation_preview();
    CHECK_FALSE(h.ed->clip_scrubbing());
    const auto* restored = s.world().get<animation::AnimatorComponent>(robot);
    CHECK(restored->controller == before.controller);
    CHECK(restored->clip == before.clip);
    CHECK_FALSE(h.ed->dirty());
}

TEST_CASE("studio controller editor: the Events section adds, moves and deletes clip markers and saves them (ADR-0579)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlEvents", "CtrlEvents", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const std::string path = s.world().get<animation::AnimatorComponent>(robot)->controller;
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    const animation::Controller& c0 = *h.ed->edited_controller();
    // The default state's clip (or its first blend point's) gets two events.
    const animation::ControllerState& st = c0.states[static_cast<std::size_t>(c0.default_state)];
    const std::string clip = st.motion == animation::MotionType::Clip ? st.clip : st.points.front().clip;
    REQUIRE_FALSE(clip.empty());
    const std::size_t before = c0.markers.size();
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::add_marker(c, clip, animation::unique_marker_name(c, clip, "Footstep"), 0.25f).ok() ? Status{}
                                                                                                             : make_error(ErrorCode::InvalidArgument, "add_marker");
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::add_marker(c, clip, animation::unique_marker_name(c, clip, "Footstep"), 0.75f).ok() ? Status{}
                                                                                                             : make_error(ErrorCode::InvalidArgument, "add_marker");
    }).ok());
    h.frames(2); // draws the Events strip and list
    CHECK(h.ed->controller_events_drawn() == animation::clip_markers(*h.ed->edited_controller(), clip).size());
    CHECK(h.ed->controller_events_drawn() >= 2);
    CHECK(h.ed->controller_problem().empty());

    // Moving, renaming and deleting are undoable controller edits.
    const std::size_t second = h.ed->edited_controller()->markers.size() - 1;
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        animation::ControllerMarker m = c.markers[second];
        m.name = "Land";
        m.at = 0.9f;
        return animation::set_marker(c, second, m);
    }).ok());
    CHECK(h.ed->edited_controller()->markers[second].name == "Land");
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->markers[second].name == "Footstep 2");
    CHECK(h.ed->redo_controller_edit());
    CHECK_FALSE(h.ed->edit_controller([&](animation::Controller& c) { return animation::remove_marker(c, 999); }).ok());

    REQUIRE(h.ed->save_controller().ok());
    auto text = fs::read_text(h.dir / "CtrlEvents" / "assets" / path, 1u << 20);
    REQUIRE(text);
    auto reparsed = animation::Controller::parse(*text, path);
    REQUIRE(reparsed);
    REQUIRE((*reparsed)->markers.size() == before + 2);
    bool land = false;
    for (const auto& m : (*reparsed)->markers) land = land || (m.clip == clip && m.name == "Land" && std::abs(m.at - 0.9f) < 1e-4f);
    CHECK(land);
    h.frames(1);
}

TEST_CASE("studio controller editor: layers, the bone-mask picker and layer states (ADR-0489)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlLayers", "CtrlLayers", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    const std::size_t layers = h.ed->edited_controller()->layers.size();

    std::int32_t wave = -1;
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) -> Status {
        auto r = animation::add_layer(c, "Wave");
        if (!r) return std::move(r).error();
        wave = *r;
        return {};
    }).ok());
    REQUIRE(wave == static_cast<std::int32_t>(layers));
    h.ed->select_controller_layer(wave);
    h.frames(2); // layer settings, the layer's states
    CHECK(h.ed->controller_layer() == wave);
    // Mask the right arm, weight the chest, through the same calls the bone rows make.
    const scene::Entity arm = s.find_by_name("UpperArm.R");
    REQUIRE_FALSE(arm.is_null());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::set_layer_mask(c, wave, "UpperArm.R", animation::MaskMode::Include);
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::set_layer_mask(c, wave, "Chest", animation::MaskMode::Weight, 0.4f);
    }).ok());
    // A state with the Wave clip on the layer, entered by a new trigger.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_parameter(c, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "param");
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::edit_machine(c, wave, [](animation::Controller& m) -> Status {
            auto st = animation::add_state(m, "Waving", "Interact");
            if (!st) return st.error();
            auto t = animation::add_transition(m, -1, *st);
            if (!t) return t.error();
            return animation::add_condition(m, *t, m.find_parameter("wave"));
        });
    }).ok());
    h.frames(2);
    CHECK(h.ed->controller_problem().empty());
    REQUIRE(h.ed->save_controller().ok());

    // The saved layer runs: firing the trigger plays Waving on the layer.
    REQUIRE(h.ed->begin_animation_preview(robot));
    REQUIRE(h.ed->fire_animation_trigger(robot, "wave"));
    h.frames(3);
    animation::AnimationSystem* sys = h.ed->animation_inspected();
    REQUIRE(sys != nullptr);
    const animation::ControllerStatus st = sys->controller_status(s, robot);
    REQUIRE(st.valid);
    REQUIRE(st.layers.size() == layers + 1);
    CHECK(st.layers.back().name == "Wave");
    CHECK(st.layers.back().state == "Waving");
    CHECK(st.layers.back().affected_nodes > 0);
    h.ed->end_animation_preview();

    // Undo walks back through the layer edits; removing the layer returns the picker to Base.
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->layers.back().machine->find_state("Waving") < 0);
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) { return animation::remove_layer(c, wave); }).ok());
    h.frames(2);
    CHECK(h.ed->controller_layer() == -1);
    CHECK(h.ed->edited_controller()->layers.size() == layers);
}

TEST_CASE("studio controller graph: drag states, link them with the mouse, positions save (ADR-0492)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlGraph", "CtrlGraph", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    // A second state to link to.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_state(c, "Wave", "Idle").ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_state");
    }).ok());
    h.ed->frame_controller_graph(); // Frame All: every node in view
    h.frames(3);
    const auto* c = h.ed->edited_controller();
    const std::int32_t wave = c->find_state("Wave");
    REQUIRE(wave >= 0);
    const auto any = h.ed->controller_graph_node_screen(-1);
    const auto n0 = h.ed->controller_graph_node_screen(0);
    const auto nw = h.ed->controller_graph_node_screen(wave);
    REQUIRE(any);
    REQUIRE(n0);
    REQUIRE(nw);
    CHECK(n0->z == doctest::Approx(animation::kGraphNodeSize.x * h.ed->controller_graph_zoom()));
    CHECK(h.ed->controller_graph_zoom() <= 1.0f);
    CHECK(n0->x != doctest::Approx(nw->x).epsilon(0.001)); // auto layout keeps them apart
    REQUIRE(n0->y + n0->w < 900.0f);                       // on screen

    ImGuiIO& io = ImGui::GetIO();
    const auto click = [&](math::Vec4 r) {
        io.AddMousePosEvent(r.x + r.z * 0.5f, r.y + r.w * 0.5f);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
    };

    // Drag state 0 by (60, 30): it moves and the move is one undo step.
    CHECK_FALSE(c->states[0].graph.has_value());
    const float sx = n0->x + 20.0f, sy = n0->y + 10.0f;
    io.AddMousePosEvent(sx, sy);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    for (int i = 1; i <= 6; ++i) {
        io.AddMousePosEvent(sx + 10.0f * static_cast<float>(i), sy + 5.0f * static_cast<float>(i));
        h.frames(1);
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(2);
    c = h.ed->edited_controller();
    REQUIRE(c->states[0].graph.has_value());
    const auto moved = h.ed->controller_graph_node_screen(0);
    REQUIRE(moved);
    CHECK(moved->x - n0->x == doctest::Approx(60.0f).epsilon(0.05));
    CHECK(moved->y - n0->y == doctest::Approx(30.0f).epsilon(0.05));
    CHECK(h.ed->controller_dirty());
    REQUIRE(h.ed->undo_controller_edit());
    CHECK_FALSE(h.ed->edited_controller()->states[0].graph.has_value());
    REQUIRE(h.ed->redo_controller_edit());
    h.frames(2);

    // Link Idle -> Wave: start the link (the context menu's item) and click Wave.
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    h.ed->start_controller_link(0);
    CHECK(h.ed->controller_graph_linking());
    h.frames(1);
    click(*h.ed->controller_graph_node_screen(wave));
    CHECK_FALSE(h.ed->controller_graph_linking());
    c = h.ed->edited_controller();
    REQUIRE(c->transitions.size() == transitions + 1);
    CHECK(c->transitions.back().from == 0);
    CHECK(c->transitions.back().to == wave);
    CHECK(h.ed->controller_problem().empty());

    // Clicking Any State as a target is refused and makes nothing.
    h.ed->start_controller_link(wave);
    h.frames(1);
    click(*h.ed->controller_graph_node_screen(-1));
    CHECK(h.ed->edited_controller()->transitions.size() == transitions + 1);
    CHECK_FALSE(h.ed->controller_graph_linking());

    // Any State -> Wave starts with a condition so the controller stays loadable.
    REQUIRE(h.ed->edit_controller([](animation::Controller& x) {
        return animation::add_parameter(x, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "p");
    }).ok());
    REQUIRE(h.ed->link_controller_states(-1, wave).ok());
    c = h.ed->edited_controller();
    CHECK(c->transitions.back().from == -1);
    CHECK_FALSE(c->transitions.back().conditions.empty());
    CHECK(h.ed->controller_problem().empty());
    CHECK_FALSE(h.ed->link_controller_states(0, -1).ok());

    // Save: the positions are written and read back.
    REQUIRE(h.ed->save_controller().ok());
    const std::string path = h.ed->edited_controller_path();
    auto text = fs::read_text(h.dir / "CtrlGraph" / "assets" / path, 1u << 20);
    REQUIRE(text);
    CHECK(text->find("\"graph\"") != std::string::npos);
    auto parsed = animation::Controller::parse(*text, path);
    REQUIRE(parsed);
    CHECK((*parsed)->states[0].graph == h.ed->edited_controller()->states[0].graph);
    // The preview's state is shown as playing in the graph; none without a preview.
    CHECK(h.ed->controller_graph_live_state().empty());
    REQUIRE(h.ed->begin_animation_preview(robot));
    h.frames(3);
    const auto& saved = *h.ed->edited_controller();
    // (Any State -> Wave tests the first trigger or bool, so the preview may already be in Wave.)
    CHECK(saved.find_state(h.ed->controller_graph_live_state()) >= 0);
    h.ed->end_animation_preview();
    h.frames(1);
    CHECK(h.ed->controller_graph_live_state().empty());
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio controller graph: box select moves states together, edges pick and delete, grid snap (ADR-0961)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlBox", "CtrlBox", "3d").ok());
    h.frames(2);
    const scene::Entity robot = h.ed->edit_scene().find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        if (!animation::add_state(c, "Wave", "Idle").ok() || !animation::add_state(c, "Run", "Idle").ok())
            return make_error(ErrorCode::InvalidArgument, "add_state");
        return Status{};
    }).ok());
    const std::int32_t n = static_cast<std::int32_t>(h.ed->edited_controller()->states.size());
    REQUIRE(n >= 3);
    REQUIRE(h.ed->link_controller_states(0, 1).ok());
    h.ed->frame_controller_graph();
    h.frames(3);

    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](float x0, float y0, float x1, float y1) {
        io.AddMousePosEvent(x0, y0);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            const float u = static_cast<float>(i) / 4.0f;
            io.AddMousePosEvent(x0 + (x1 - x0) * u, y0 + (y1 - y0) * u);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
    };

    // A box from the empty canvas around every node picks them all, Any State included.
    float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
    for (std::int32_t i = -1; i < n; ++i) {
        const auto r = h.ed->controller_graph_node_screen(i);
        REQUIRE(r);
        lx = std::min(lx, r->x);
        ly = std::min(ly, r->y);
        hx = std::max(hx, r->x + r->z);
        hy = std::max(hy, r->y + r->w);
    }
    drag(lx - 6.0f, ly - 6.0f, hx + 6.0f, hy + 6.0f);
    CHECK(h.ed->controller_graph_selection().size() == static_cast<std::size_t>(n) + 1);

    // Dragging one picked node moves them all by the same amount, as one undo step.
    const auto before0 = *h.ed->controller_graph_node_screen(0), before2 = *h.ed->controller_graph_node_screen(2);
    const auto beforeany = *h.ed->controller_graph_node_screen(-1);
    drag(before2.x + 10.0f, before2.y + 10.0f, before2.x + 50.0f, before2.y + 30.0f);
    const auto after0 = *h.ed->controller_graph_node_screen(0), after2 = *h.ed->controller_graph_node_screen(2);
    const auto afterany = *h.ed->controller_graph_node_screen(-1);
    CHECK(after2.x - before2.x == doctest::Approx(40.0f).epsilon(0.05));
    CHECK(after0.x - before0.x == doctest::Approx(after2.x - before2.x).epsilon(0.01));
    CHECK(after0.y - before0.y == doctest::Approx(after2.y - before2.y).epsilon(0.01));
    CHECK(afterany.x - beforeany.x == doctest::Approx(after2.x - before2.x).epsilon(0.01));
    REQUIRE(h.ed->undo_controller_edit());
    h.frames(2);
    CHECK(h.ed->controller_graph_node_screen(0)->x == doctest::Approx(before0.x));
    CHECK(h.ed->controller_graph_node_screen(2)->x == doctest::Approx(before2.x));

    // A plain click on the empty canvas clears the selection; clicking the Idle -> Wave line picks it.
    drag(lx - 6.0f, ly - 6.0f, lx - 6.0f, ly - 6.0f);
    CHECK(h.ed->controller_graph_selection().empty());
    const auto a = *h.ed->controller_graph_node_screen(0), b = *h.ed->controller_graph_node_screen(1);
    const float ax = a.x + a.z * 0.5f, ay = a.y + a.w * 0.5f, bx = b.x + b.z * 0.5f, by = b.y + b.w * 0.5f;
    const float dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy);
    REQUIRE(len > 1.0f);
    const float mx = (ax + bx) * 0.5f - dy / len * 5.0f, my = (ay + by) * 0.5f + dx / len * 5.0f;
    drag(mx, my, mx, my);
    const std::int32_t picked = h.ed->controller_graph_selected_transition();
    REQUIRE(picked >= 0);
    const auto& tr = h.ed->edited_controller()->transitions[static_cast<std::size_t>(picked)];
    CHECK(tr.from == 0);
    CHECK(tr.to == 1);
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    REQUIRE(h.ed->delete_controller_graph_selection().ok());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions - 1);
    CHECK(h.ed->controller_graph_selected_transition() == -1);

    // Snapping: a dropped node lands on the 20-unit grid.
    h.ed->set_controller_graph_snap(true);
    h.frames(1);
    const auto r1 = *h.ed->controller_graph_node_screen(1);
    drag(r1.x + 8.0f, r1.y + 8.0f, r1.x + 21.0f, r1.y + 15.0f);
    const math::Vec2 p1 = animation::graph_position(*h.ed->edited_controller(), 1);
    CHECK(std::fmod(std::abs(p1.x), 20.0f) == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(std::fmod(std::abs(p1.y), 20.0f) == doctest::Approx(0.0f).epsilon(0.001));
    h.ed->set_controller_graph_snap(false);

    // Deleting a multi-selection removes those states (Any State is skipped); all of them is refused.
    const std::string first = h.ed->edited_controller()->states[0].name;
    h.ed->set_controller_graph_selection({-1, 1, 2});
    REQUIRE(h.ed->delete_controller_graph_selection().ok());
    CHECK(static_cast<std::int32_t>(h.ed->edited_controller()->states.size()) == n - 2);
    CHECK(h.ed->edited_controller()->find_state(first) == 0);
    std::vector<std::int32_t> all;
    for (std::int32_t i = 0; i < n - 2; ++i) all.push_back(i);
    h.ed->set_controller_graph_selection(all);
    CHECK_FALSE(h.ed->delete_controller_graph_selection().ok());
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio model import settings: scale, LODs and compression re-import the model in place (ADR-0499)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Models", "Models", "3d").ok());
    h.frames(2);
    const sfs::path fbx = sfs::path(GAMUT_SOURCE_DIR) / "tests" / "data" / "fbx" / "maya_cube_7500_ascii.fbx";
    const auto r = h.ed->import_files({fbx});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const assets::AssetRecord* rec = h.ed->assets()->find_path(r.added[0]);
    REQUIRE(rec);
    const Uuid model = rec->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    CHECK(before->meshes >= 1);
    CHECK(before->triangles >= 12);
    CHECK(before->cooked_bytes > 0);
    const float edge = std::max({before->size.x, before->size.y, before->size.z});
    REQUIRE(edge > 0.0f);
    MESSAGE("maya cube: " << before->size.x << " x " << before->size.y << " x " << before->size.z << " m, "
                          << before->triangles << " triangles, " << before->lod_levels << " LODs");

    // An instance in the scene keeps drawing across the re-import.
    const auto e = h.ed->instantiate_asset(model);
    CHECK_FALSE(e.is_null());
    h.frames(2);

    // The dialog opens on models only and draws its summary.
    CHECK_FALSE(h.ed->open_model_import_settings(Uuid::generate()));
    REQUIRE(h.ed->open_model_import_settings(model));
    CHECK(h.ed->model_import_settings_open());
    h.frames(2);

    auto s = assets::ModelImportSettings::from_json(rec->settings);
    s.scale *= 0.5f;
    s.lods = 0;
    s.import_lights = false;
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    CHECK(std::max({after->size.x, after->size.y, after->size.z}) == doctest::Approx(edge * 0.5f).epsilon(0.01));
    CHECK(after->lod_levels == 0);
    CHECK(after->lights == 0);
    {
        const auto meta = fs::read_text(h.ed->project()->assets_dir() / (r.added[0] + ".meta"));
        REQUIRE(meta.ok());
        CHECK(meta->find("\"import_lights\"") != std::string::npos);
        CHECK(meta->find("\"lods\"") != std::string::npos);
    }
    h.frames(2);
    (void)e;

    // Values the importer would clamp are stored clamped; the same settings again change nothing.
    s.max_texture_size = 1u << 30;
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    CHECK(h.ed->assets()->find(model)->settings["max_texture_size"].as_int() == 16384);
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());

    // A failing import leaves the .meta at the settings the cooked model was built with.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.skeleton_migrations = {"missing.rig2.vrig"};
    CHECK_FALSE(h.ed->set_model_import_settings(model, broken).ok());
    CHECK(h.ed->assets()->find(model)->settings == good);
    const auto kept = h.ed->model_import_summary(model);
    REQUIRE(kept.ok());
    CHECK(kept->size.x == doctest::Approx(after->size.x));

    // Not a model: refused.
    const assets::AssetRecord* other = nullptr;
    for (const auto& a : h.ed->assets()->records())
        if (a.kind != assets::AssetKind::Model) other = &a;
    if (other) CHECK_FALSE(h.ed->set_model_import_settings(other->uuid, s).ok());
    h.frames(2);
}

TEST_CASE("studio model import clip list: file clips, problems and split (ADR-0574)") {
    using editor::Editor;
    Editor::ModelImportSummary imported;
    imported.clip_names = {"Bend", "Lift"};
    imported.clip_durations = {1.0f, 2.0f};
    // No list: the imported clips are the file's.
    auto file = Editor::model_file_clips(imported, {});
    REQUIRE(file.size() == 2);
    CHECK(file[1].name == "Lift");
    CHECK(file[1].duration == doctest::Approx(2.0f));
    // A list renamed Lift whole and cut Bend: Lift's length is known, Bend's is not.
    std::vector<assets::ClipImportSettings> applied = {{"Lift", "Rise", 0.0f, -1.0f, false}, {"Bend", "Half", 0.0f, 0.5f, false}};
    Editor::ModelImportSummary after;
    after.clip_names = {"Rise", "Half"};
    after.clip_durations = {2.0f, 0.5f};
    file = Editor::model_file_clips(after, applied);
    REQUIRE(file.size() == 2);
    CHECK(file[0].name == "Lift");
    CHECK(file[0].duration == doctest::Approx(2.0f));
    CHECK(file[1].name == "Bend");
    CHECK(file[1].duration < 0.0f);

    file = Editor::model_file_clips(imported, {});
    CHECK(Editor::clip_list_problems(applied, file).empty());
    auto bad = applied;
    bad.push_back({"Walk", "", 0.0f, -1.0f, false});            // not in the file
    bad.push_back({"Lift", "Half", 0.0f, 1.0f, false});         // duplicate name
    bad.push_back({"Lift", "Late", 3.0f, -1.0f, false});        // starts after the clip ends
    bad.push_back({"Bend", "Backwards", 0.8f, 0.2f, false});    // inverted
    CHECK(Editor::clip_list_problems(bad, file).size() == 4);

    // Split cuts at the middle and names the second half uniquely.
    std::vector<assets::ClipImportSettings> list = {{"Lift", "Lift", 0.0f, -1.0f, false}};
    REQUIRE(Editor::split_clip_entry(list, 0, file));
    REQUIRE(list.size() == 2);
    CHECK(list[0].end == doctest::Approx(1.0f));
    CHECK(list[1].start == doctest::Approx(1.0f));
    CHECK(list[1].end < 0.0f);
    CHECK(list[1].name == "Lift 2");
    CHECK(Editor::clip_list_problems(list, file).empty());
    CHECK_FALSE(Editor::split_clip_entry(list, 5, file));
    std::vector<assets::ClipImportSettings> unknown = {{"Walk", "", 0.0f, -1.0f, false}};
    CHECK_FALSE(Editor::split_clip_entry(unknown, 0, file)); // its length is not known
}

TEST_CASE("studio asset references: open asset documents follow a rename or folder move (ADR-1279)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Follow", "Follow", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets_dir = ed.project()->root() / "assets";

    // A data table with unsaved edits is saved, then reopened at its new path.
    const auto table = ed.create_data_table("data/loot");
    REQUIRE(table);
    const std::string old_table = ed.data_table_path();
    const std::size_t row = ed.add_data_table_row();
    REQUIRE(ed.set_data_table_cell(row, 0, "gem").ok());
    REQUIRE(ed.data_table_dirty());
    REQUIRE(ed.rename_asset(*table, "tables/loot.vtable"));
    CHECK(ed.data_table_path() == "tables/loot.vtable");
    CHECK_FALSE(ed.data_table_dirty());
    REQUIRE(ed.data_table());
    CHECK(ed.data_table()->find("gem"));
    REQUIRE(ed.set_data_table_cell(row, 0, "ruby").ok());
    REQUIRE(ed.save_data_table().ok()); // used to fail: the old path was no longer in the project
    CHECK_FALSE(std::filesystem::exists(assets_dir / old_table));
    CHECK(fs::read_text(assets_dir / "tables" / "loot.vtable")->find("ruby") != std::string::npos);

    // A sequence saves to its new file instead of recreating the old one.
    const auto seq = ed.create_sequence("sequences/intro");
    REQUIRE(seq);
    REQUIRE(ed.open_sequence(*seq).ok());
    const auto* rec = ed.assets()->find_path(*seq);
    REQUIRE(rec);
    REQUIRE(ed.rename_asset(rec->uuid, "cinematics/intro.vseq"));
    CHECK(ed.editing_sequence_path() == "cinematics/intro.vseq");
    (void)ed.sequence_add_track(sequencer::TrackType::Event, {}, "Cue");
    REQUIRE(ed.sequence_dirty());
    REQUIRE(ed.save_sequence().ok());
    CHECK_FALSE(std::filesystem::exists(assets_dir / *seq));
    CHECK(std::filesystem::exists(assets_dir / "cinematics" / "intro.vseq"));

    // A curve inside a moved folder follows the folder.
    REQUIRE(ed.create_curve("curves/speed"));
    const std::string old_curve = ed.curve_path();
    REQUIRE(ed.curve_add_key(0, 0.5f));
    REQUIRE(ed.curve_dirty());
    REQUIRE(ed.rename_asset_folder("curves", "tuning/curves"));
    CHECK(ed.curve_path() == "tuning/" + old_curve);
    CHECK_FALSE(ed.curve_dirty());
    REQUIRE(ed.curve_add_key(0, 0.75f));
    REQUIRE(ed.save_curve().ok());
    CHECK_FALSE(std::filesystem::exists(assets_dir / old_curve));
    CHECK(std::filesystem::exists(assets_dir / ("tuning/" + old_curve)));
}

TEST_CASE("studio model import clip list: the dialog applies a split and rename (ADR-0574)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Clips", "Clips", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const assets::AssetRecord* rec = h.ed->assets()->find_path(r.added[0]);
    REQUIRE(rec);
    const Uuid model = rec->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    REQUIRE(before->clip_names.size() == 2);

    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(2); // draws the Clips section with no list

    auto s = assets::ModelImportSettings::from_json(rec->settings);
    const auto file = editor::Editor::model_file_clips(*before, s.clips);
    s.clips = {{"Lift", "Rise", 0.0f, -1.0f, false}, {"Bend", "", 0.0f, -1.0f, true}};
    REQUIRE(editor::Editor::split_clip_entry(s.clips, 0, file));
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    REQUIRE(after->clip_names.size() == 2);
    CHECK(after->clip_names[0] == "Rise");
    CHECK(after->clip_names[1] == "Rise 2");
    CHECK(after->clip_durations[0] == doctest::Approx(1.0f));
    CHECK(after->clip_durations[1] == doctest::Approx(1.0f));
    // The file's clips are still known from the applied list.
    const auto again = editor::Editor::model_file_clips(*after, s.clips);
    CHECK(again.size() == 2);
    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(2); // draws the list rows

    // A list naming a missing clip fails and keeps the applied settings.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.clips.push_back({"Walk", "", 0.0f, -1.0f, false});
    CHECK_FALSE(h.ed->set_model_import_settings(model, broken).ok());
    CHECK(h.ed->assets()->find(model)->settings == good);
    h.frames(2);
}

TEST_CASE("studio model import settings: re-import on the background queue, with failures rolled back (ADR-0575)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Queued", "Queued", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    REQUIRE(h.ed->import_queue());
    const Uuid model = h.ed->assets()->find_path(r.added[0])->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    const float height = before->size.y;
    REQUIRE(height > 0.0f);
    const auto placed = h.ed->instantiate_asset(model);
    CHECK_FALSE(placed.is_null());

    // Unchanged settings queue nothing.
    auto s = assets::ModelImportSettings::from_json(h.ed->assets()->find(model)->settings);
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK_FALSE(h.ed->model_settings_pending(model));

    // A change returns at once with the .meta written; the dialog waits and closes on success.
    REQUIRE(h.ed->open_model_import_settings(model));
    s.scale = 2.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK(h.ed->assets()->find(model)->settings["scale"].as_number() == doctest::Approx(2.0));
    // Changed again before the first import ends: the newest settings win.
    s.scale = 3.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK(h.ed->model_settings_pending(model));
    REQUIRE(h.ed->open_model_import_settings(model)); // reopened: shows the wait
    h.frames(2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && h.ed->model_settings_pending(model); ++i) REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    CHECK_FALSE(h.ed->model_settings_pending(model));
    h.frames(2); // the dialog takes the result and closes
    CHECK_FALSE(h.ed->model_import_settings_open());
    CHECK_FALSE(h.ed->take_model_settings_result(model)); // taken by the dialog
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    CHECK(after->size.y == doctest::Approx(height * 3.0f).epsilon(0.01));

    // A failing import puts the previous .meta back and reports why.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.clips = {{"Walk", "", 0.0f, -1.0f, false}}; // the file has no such clip
    REQUIRE(h.ed->queue_model_import_settings(model, broken).ok());
    CHECK(h.ed->model_settings_pending(model));
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto failed = h.ed->take_model_settings_result(model);
    REQUIRE(failed);
    CHECK_FALSE(failed->ok);
    CHECK(failed->error.find("Walk") != std::string::npos);
    CHECK(h.ed->assets()->find(model)->settings == good);
    const auto kept = h.ed->model_import_summary(model);
    REQUIRE(kept.ok());
    CHECK(kept->size.y == doctest::Approx(after->size.y));
    h.frames(2);
}

TEST_CASE("studio texture import settings: re-import on the background queue, not the main thread (ADR-2523)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "QueuedTexture", "QueuedTexture", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "bricks.png";
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(src, *png).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    auto* q = h.ed->import_queue();
    REQUIRE(q);
    const Uuid tex = h.ed->assets()->find_path(r.added[0])->uuid;
    const auto cooked = h.ed->assets()->cooked_path(tex);
    const auto cooked_before = fs::read_binary(cooked);
    REQUIRE(cooked_before.ok());

    // Unchanged settings queue nothing.
    auto s = assets::TextureImportSettings::from_json(h.ed->assets()->find(tex)->settings);
    REQUIRE(h.ed->queue_texture_import_settings(tex, s).ok());
    CHECK_FALSE(h.ed->import_settings_pending(tex));

    // With the queue paused nothing cooks, so the call cannot have imported on this thread: the
    // .meta has the new settings and the cooked file is untouched until a worker runs.
    q->set_paused(true);
    s.mipmaps = false;
    REQUIRE(h.ed->queue_texture_import_settings(tex, s).ok());
    CHECK(h.ed->import_settings_pending(tex));
    CHECK_FALSE(h.ed->assets()->find(tex)->settings["mipmaps"].as_bool(true));
    h.frames(2);
    CHECK(fs::read_binary(cooked).value() == *cooked_before);
    q->set_paused(false);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && h.ed->import_settings_pending(tex); ++i) REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    CHECK_FALSE(h.ed->import_settings_pending(tex));
    const auto ok = h.ed->take_model_settings_result(tex);
    REQUIRE(ok);
    CHECK(ok->ok);
    const auto cooked_after = fs::read_binary(cooked);
    REQUIRE(cooked_after.ok());
    CHECK(cooked_after->size() < cooked_before->size()); // one level instead of a mip chain

    // A failing import puts the previous .meta back.
    const json::Value good = h.ed->assets()->find(tex)->settings;
    REQUIRE(fs::write_text_atomic(h.ed->project()->assets_dir() / r.added[0], "not a png").ok());
    s.nearest = true;
    REQUIRE(h.ed->queue_texture_import_settings(tex, s).ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto failed = h.ed->take_model_settings_result(tex);
    REQUIRE(failed);
    CHECK_FALSE(failed->ok);
    CHECK(h.ed->assets()->find(tex)->settings == good);
    CHECK_FALSE(h.ed->queue_texture_import_settings(Uuid{}, s).ok());
    h.frames(2);
}

TEST_CASE("studio imports: frames keep running while a batch of BC7 textures cooks (X3, ADR-2608)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "ImportFrames", "ImportFrames", "3d").ok());
    h.frames(2);

    // Noise, so the block encoder cannot take a shortcut on flat or two-colour blocks, seeded per
    // run: the shared cooked cache (GAMUT_SHARED_CACHE) would otherwise hand back the previous
    // run's encodes and the batch would finish before a second frame.
    // Optimised builds encode about 15 times faster; a larger batch keeps it long enough there to
    // span many frames (4 x 256^2 took 2 s over 3 contended frames in Release CI).
#ifdef NDEBUG
    constexpr int kTextures = 8, kSide = 512;
#else
    constexpr int kTextures = 4, kSide = 256;
#endif
    std::vector<sfs::path> srcs;
    std::uint32_t seed = std::random_device{}();
    for (int i = 0; i < kTextures; ++i) {
        render::Image img;
        img.width = img.height = kSide;
        img.pixels.resize(std::size_t{kSide} * kSide * 4);
        for (auto& p : img.pixels) {
            seed = seed * 1664525u + 1013904223u;
            p = static_cast<std::uint8_t>(seed >> 24);
        }
        auto png = render::encode_png(img);
        REQUIRE(png.ok());
        srcs.push_back(h.dir / std::format("noise_{}.png", i));
        REQUIRE(fs::write_atomic(srcs.back(), *png).ok());
    }
    const auto r = h.ed->import_files(srcs);
    REQUIRE(r.added.size() == kTextures);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    auto* q = h.ed->import_queue();
    REQUIRE(q);

    // Queue a thorough BC7 + ASTC re-encode of every texture with the queue paused, then time each
    // Studio frame while the workers cook. If any frame did the cooking itself, that frame would
    // take most of the batch's time; frame times are compared with the batch, not with a fixed
    // budget, so the test holds on a slow CI machine and in Debug builds.
    q->set_paused(true);
    std::vector<Uuid> ids;
    for (const auto& path : r.added) {
        const Uuid id = h.ed->assets()->find_path(path)->uuid;
        auto s = assets::TextureImportSettings::from_json(h.ed->assets()->find(id)->settings);
        s.compression = "auto";
        s.compression_thorough = true;
        REQUIRE(h.ed->queue_texture_import_settings(id, s).ok());
        ids.push_back(id);
    }
    h.frames(1);
    using clock = std::chrono::steady_clock;
    const auto pending = [&] {
        return q->progress().busy() ||
               std::any_of(ids.begin(), ids.end(), [&](const Uuid& id) { return h.ed->import_settings_pending(id); });
    };
    q->set_paused(false);
    const auto start = clock::now();
    double worst = 0.0;
    int frames = 0;
    while (pending() && clock::now() - start < std::chrono::minutes(5)) {
        const auto f = clock::now();
        h.frames(1);
        worst = std::max(worst, std::chrono::duration<double>(clock::now() - f).count());
        ++frames;
    }
    const double total = std::chrono::duration<double>(clock::now() - start).count();
    REQUIRE_FALSE(pending());
    MESSAGE(std::format("{} BC7/ASTC re-imports: {:.2f} s over {} frames, worst frame {:.1f} ms", kTextures, total,
                        frames, worst * 1000.0));
    for (const auto& id : ids) {
        const auto res = h.ed->take_model_settings_result(id);
        REQUIRE(res);
        CHECK(res->ok);
    }
    CHECK(frames >= 8);
    GAMUT_CHECK_BUDGET(worst, total / 4.0); // ADR-2677
}

TEST_CASE("studio model import settings: the dialog reads its summary on a worker, after a queued import (ADR-2609)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "SummaryJob", "SummaryJob", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    auto* q = h.ed->import_queue();
    REQUIRE(q);
    const Uuid model = h.ed->assets()->find_path(r.added[0])->uuid;

    const auto settle = [&] {
        for (int i = 0; i < 600 && (h.ed->model_import_summary_loading() || !h.ed->model_import_dialog_summary()); ++i) {
            h.frames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    // Opened on an up-to-date model: the summary comes from the worker and the dialog shows it.
    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(1);
    CHECK_FALSE(h.ed->model_import_dialog_summary()); // not read on the frame that opened it
    settle();
    REQUIRE(h.ed->model_import_dialog_summary());
    CHECK(h.ed->model_import_dialog_summary()->meshes >= 1);
    const float height = h.ed->model_import_dialog_summary()->size.y;
    REQUIRE(height > 0.0f);

    // A queued re-import: while it waits, the dialog starts no read (it would cook the model a
    // second time on another thread), and the summary after it shows the new scale.
    q->set_paused(true);
    auto s = assets::ModelImportSettings::from_json(h.ed->assets()->find(model)->settings);
    s.scale = 2.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(3);
    CHECK_FALSE(h.ed->model_import_summary_loading());
    CHECK_FALSE(h.ed->model_import_dialog_summary());
    CHECK(h.ed->assets()->is_up_to_date(model).ok());
    CHECK_FALSE(*h.ed->assets()->is_up_to_date(model)); // nothing cooked it behind the paused queue
    q->set_paused(false);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && h.ed->model_settings_pending(model); ++i) REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    h.frames(2); // the dialog takes the result and closes
    CHECK_FALSE(h.ed->model_import_settings_open());
    REQUIRE(h.ed->open_model_import_settings(model));
    settle();
    REQUIRE(h.ed->model_import_dialog_summary());
    CHECK(h.ed->model_import_dialog_summary()->size.y == doctest::Approx(height * 2.0f).epsilon(0.01));

    // Closing the project while a read runs neither blocks nor applies its result to the next dialog.
    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(1);
    REQUIRE(h.ed->create_project(h.dir / "SummaryJob2", "SummaryJob2", "3d").ok());
    h.frames(2);
    CHECK_FALSE(h.ed->model_import_settings_open());
    CHECK_FALSE(h.ed->model_import_dialog_summary());
}

TEST_CASE("studio viewport: a stale asset waiting on the import queue draws when the queue finishes it (ADR-2611)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Gate", "Gate", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    auto* q = h.ed->import_queue();
    auto* cache = h.ed->asset_cache();
    REQUIRE(q);
    REQUIRE(cache);
    const Uuid model = h.ed->assets()->find_path(r.added[0])->uuid;
    REQUIRE_FALSE(h.ed->instantiate_asset(model).is_null());
    h.frames(2);
    REQUIRE(cache->model(model).ok());

    // A settings change waits behind the paused queue; the model leaves the GPU (as a budget
    // eviction would). The frames that need it again answer "importing" and cook nothing.
    q->set_paused(true);
    auto s = assets::ModelImportSettings::from_json(h.ed->assets()->find(model)->settings);
    s.scale = 2.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    cache->evict(model);
    const std::uint32_t gated = cache->gated_loads();
    h.frames(3);
    CHECK(cache->gated_loads() > gated);
    CHECK_FALSE(*h.ed->assets()->is_up_to_date(model));
    const auto waiting = cache->model(model);
    REQUIRE_FALSE(waiting.ok());
    CHECK(waiting.error().code == ErrorCode::Pending);

    // Once the queue has cooked it, the next frame loads it.
    q->set_paused(false);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && h.ed->model_settings_pending(model); ++i) REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    h.frames(2);
    CHECK(*h.ed->assets()->is_up_to_date(model));
    CHECK(cache->model(model).ok());
    // Placing a model needs it at once, so it bypasses the gate.
    CHECK_FALSE(h.ed->instantiate_asset(model).is_null());
}

TEST_CASE("studio hot reload: a texture edited outside Studio is cooked by the import queue (X3, ADR-2612)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Outside", "Outside", "3d").ok());
    h.frames(2);
    auto* q = h.ed->import_queue();
    REQUIRE(q);
    const auto assets_dir = h.dir / "Outside" / "assets";
    auto png = render::encode_png(render::make_checker(8, 2, 0xff0000ffu, 0xffffffffu));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "decal.png", *png).ok());
    CHECK(h.ed->check_asset_changes() == 1); // the explicit scan still imports at once
    const Uuid tex = h.ed->assets()->find_path("decal.png")->uuid;
    REQUIRE(*h.ed->assets()->is_up_to_date(tex));

    // With the queue paused, the frame loop's scan hands the edit over and cooks nothing itself.
    q->set_paused(true);
    png = render::encode_png(render::make_checker(8, 2, 0xff00ff00u, 0xffffffffu));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(assets_dir / "decal.png", *png).ok());
    sfs::last_write_time(assets_dir / "decal.png", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    CHECK(h.ed->poll_asset_changes() == 0);
    CHECK(q->pending(tex));
    CHECK_FALSE(*h.ed->assets()->is_up_to_date(tex));
    h.frames(2);
    CHECK_FALSE(*h.ed->assets()->is_up_to_date(tex));

    // The queue cooks it and the finished import is reported and swapped in as a hot reload.
    const std::size_t before = h.ed->messages().size();
    q->set_paused(false);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    CHECK(*h.ed->assets()->is_up_to_date(tex));
    const auto& msgs = h.ed->messages();
    CHECK(std::find(msgs.begin() + static_cast<std::ptrdiff_t>(before), msgs.end(), std::string("Reloaded decal.png")) !=
          msgs.end());
    h.frames(2);
    CHECK(h.ed->asset_cache()->texture(tex).ok());
}

TEST_CASE("studio model import settings: changes apply to several models, each keeping its clips (ADR-0576)") {
    using editor::Editor;
    assets::ModelImportSettings original, edited, target;
    edited.scale = 0.01f;
    edited.lods = 1;
    target.scale = 5.0f;           // changed: overwritten
    target.import_lights = false;  // not changed in the edit: kept
    target.clips = {{"Bend", "Wave", 0.0f, -1.0f, false}};
    edited.clips = {{"Lift", "", 0.0f, -1.0f, true}}; // per model: never copied
    CHECK(Editor::copy_changed_model_settings(original, edited, target) == 2);
    CHECK(target.scale == doctest::Approx(0.01f));
    CHECK(target.lods == 1);
    CHECK_FALSE(target.import_lights);
    REQUIRE(target.clips.size() == 1);
    CHECK(target.clips[0].name == "Wave");
    CHECK(Editor::copy_changed_model_settings(original, original, target) == 0);

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Many", "Many", "3d").ok());
    h.frames(2);
    const sfs::path a = h.dir / "column_a.gltf", b = h.dir / "column_b.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), a).ok());
    REQUIRE(assets::export_gltf(test::make_skinned_column(), b).ok());
    const auto r = h.ed->import_files({a, b});
    REQUIRE(r.added.size() == 2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const Uuid ma = h.ed->assets()->find_path(r.added[0])->uuid;
    const Uuid mb = h.ed->assets()->find_path(r.added[1])->uuid;
    // B has its own clip list.
    auto sb = assets::ModelImportSettings::from_json(h.ed->assets()->find(mb)->settings);
    sb.clips = {{"Bend", "Wave", 0.0f, -1.0f, false}};
    REQUIRE(h.ed->queue_model_import_settings(mb, sb).ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const float height = h.ed->model_import_summary(mb)->size.y;

    // The dialog on A draws the "Also apply to" list.
    REQUIRE(h.ed->open_model_import_settings(ma));
    h.frames(2);
    const auto sa = assets::ModelImportSettings::from_json(h.ed->assets()->find(ma)->settings);
    auto ea = sa;
    ea.scale = 2.0f;
    const std::vector<Uuid> also = {mb, Uuid::generate()}; // an unknown id is skipped
    std::string err;
    CHECK(h.ed->queue_model_import_changes(also, sa, ea, &err) == 1);
    CHECK(err.empty());
    REQUIRE(h.ed->queue_model_import_settings(ma, ea).ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && (h.ed->model_settings_pending(ma) || h.ed->model_settings_pending(mb)); ++i)
        REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto after_b = h.ed->model_import_summary(mb);
    REQUIRE(after_b.ok());
    CHECK(after_b->size.y == doctest::Approx(height * 2.0f).epsilon(0.01));
    REQUIRE(after_b->clip_names.size() == 2);
    CHECK(std::find(after_b->clip_names.begin(), after_b->clip_names.end(), "Wave") != after_b->clip_names.end());
    CHECK(h.ed->model_import_summary(ma)->size.y == doctest::Approx(after_b->size.y).epsilon(0.01));
    h.frames(2);
}

TEST_CASE("studio prefab mode: a prefab opened from inside a prefab goes a level deeper (ADR-1518)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Nested", "Nested", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene* outer = &ed.edit_scene();
    // B: a bulb. A: a lamp holding an instance of B.
    const scene::Entity bulb = ed.create_entity(editor::Primitive::Sphere);
    ed.rename(bulb, "Bulb");
    const auto b = ed.create_prefab(bulb);
    REQUIRE(b);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    REQUIRE_FALSE(ed.instantiate_prefab(*b, lamp).is_null());
    const auto a = ed.create_prefab(lamp);
    REQUIRE(a);
    REQUIRE_FALSE(ed.instantiate_prefab(*a).is_null());

    // Open A and make an unsaved edit there.
    REQUIRE(ed.open_prefab(*a).ok());
    scene::Scene* stage_a = &ed.edit_scene();
    const scene::Entity a_root = ed.prefab_stage_root();
    ed.rename(a_root, "Lamp edited");
    const std::size_t a_undo = ed.undo_stack().size();
    REQUIRE(a_undo > 0);
    REQUIRE(ed.dirty());

    // Open B from inside A: A waits with its edits instead of being refused.
    REQUIRE(ed.open_prefab(*b).ok());
    CHECK(ed.edited_prefab() == *b);
    CHECK(&ed.edit_scene() != stage_a);
    CHECK(ed.undo_stack().size() == 0);
    CHECK_FALSE(ed.dirty());
    CHECK(ed.prefab_parents_dirty());
    REQUIRE(ed.prefab_stage_path().size() == 2);
    CHECK(ed.edit_scene().world().get<scene::Name>(ed.prefab_stage_root())->value == "Bulb");
    // A prefab already open further out is refused; the open one is a no-op.
    CHECK_FALSE(ed.open_prefab(*a).ok());
    CHECK(ed.open_prefab(*b).ok());
    CHECK(ed.unsaved_documents().size() >= 1);
    h.frames(2); // the breadcrumb and "Back to Lamp" draw

    // Edit and save B, then go Back: A is there with B updated and its own history intact.
    ed.rename(ed.create_entity(editor::Primitive::PointLight, ed.prefab_stage_root()), "Glow");
    REQUIRE(ed.save_prefab().ok());
    REQUIRE(ed.close_prefab(false).ok());
    CHECK(ed.editing_prefab());
    CHECK(ed.edited_prefab() == *a);
    CHECK(&ed.edit_scene() == stage_a);
    CHECK(ed.prefab_stage_path().size() == 1);
    CHECK(ed.edit_scene().world().get<scene::Name>(a_root)->value == "Lamp edited");
    CHECK(ed.undo_stack().size() == a_undo + 1); // plus the instance update
    {
        // The nested bulb in A's stage now has the Glow.
        std::size_t stage_glows = 0;
        stage_a->world().each<scene::Name>([&](scene::Entity, scene::Name& n) { stage_glows += n.value == "Glow" ? 1 : 0; });
        CHECK(stage_glows == 1);
    }
    // Back to the scene, saving A (instance roots keep their own names): its instances get the nested Glow.
    REQUIRE(ed.close_prefab(true).ok());
    CHECK_FALSE(ed.editing_prefab());
    CHECK(&ed.edit_scene() == outer);
    {
        const auto pa0 = ed.load_prefab(*a);
        REQUIRE(pa0.ok());
        CHECK(pa0->entities[0]["name"].as_string() == "Lamp edited");
    }
    std::size_t glows = 0;
    outer->world().each<scene::Name>([&](scene::Entity, scene::Name& n) { glows += n.value == "Glow" ? 1 : 0; });
    CHECK(glows >= 2); // the bulb in the original lamp and in the placed lamp

    // Save All backs out through dirty levels.
    REQUIRE(ed.open_prefab(*a).ok());
    ed.rename(ed.prefab_stage_root(), "Lamp again");
    REQUIRE(ed.open_prefab(*b).ok());
    REQUIRE(ed.save_unsaved_documents().ok());
    CHECK_FALSE(ed.editing_prefab());
    const auto pa = ed.load_prefab(*a);
    REQUIRE(pa.ok());
    CHECK(pa->entities[0]["name"].as_string() == "Lamp again");
}

TEST_CASE("studio prefab mode: open a prefab on its own, save it, and go back to updated instances (ADR-0577)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Stage", "Stage", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene* outer = &ed.edit_scene();
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    const scene::Entity lamp2 = ed.instantiate_prefab(*asset);
    REQUIRE_FALSE(lamp2.is_null());
    const Uuid lamp2_id = outer->uuid(lamp2);
    const std::size_t outer_undo = ed.undo_stack().size();
    REQUIRE(ed.dirty()); // the scene has unsaved edits that prefab mode must keep
    const std::size_t outer_entities = outer->size();

    // Opening shows only the prefab (plus the scene's camera and sun for context).
    REQUIRE(ed.open_prefab(*asset).ok());
    CHECK(ed.editing_prefab());
    CHECK(ed.edited_prefab() == *asset);
    scene::Scene& stage = ed.edit_scene();
    CHECK(&stage != outer);
    const scene::Entity root = ed.prefab_stage_root();
    REQUIRE_FALSE(root.is_null());
    CHECK(stage.world().get<scene::Name>(root)->value == "Lamp");
    CHECK(stage.find(lamp2_id).is_null());
    CHECK(ed.selection() == std::vector<Uuid>{stage.uuid(root)});
    CHECK_FALSE(ed.dirty());
    CHECK(ed.undo_stack().size() == 0);
    h.frames(2); // the stage bar draws

    // Playing, opening another scene and Save As are refused while the prefab is open.
    ed.play();
    CHECK(ed.play_state() == editor::PlayState::Editing);
    CHECK_FALSE(ed.open_scene("scenes/main.vscene").ok());
    CHECK_FALSE(ed.save_scene_as("scenes/other").ok());

    // Edit: add a part under the root (undoable), then Ctrl+S saves the prefab.
    ed.rename(ed.create_entity(editor::Primitive::Sphere, root), "Shade");
    CHECK(ed.dirty());
    ed.undo(); // the rename
    ed.undo(); // the new part
    CHECK(stage.children(root).size() == 1);
    ed.redo();
    ed.redo();
    CHECK(stage.children(root).size() == 2);
    REQUIRE(ed.save_scene().ok()); // saves the prefab in prefab mode
    CHECK_FALSE(ed.dirty());
    {
        const auto prefab = ed.load_prefab(*asset);
        REQUIRE(prefab.ok());
        bool shade = false;
        for (const auto& n : prefab->entities.as_array()) shade = shade || n["name"].as_string() == "Shade";
        CHECK(shade);
    }

    // The root's own Transform is saved too: new instances start from it.
    stage.world().get<scene::Transform>(ed.prefab_stage_root())->scale = {2.0f, 2.0f, 2.0f};
    REQUIRE(ed.save_prefab().ok());
    {
        const auto prefab = ed.load_prefab(*asset);
        REQUIRE(prefab.ok());
        const json::Value& scale = prefab->entities[0]["components"]["Transform"]["scale"];
        REQUIRE(scale.size() == 3);
        CHECK(scale[0].as_number() == doctest::Approx(2.0));
    }

    // An unsaved edit is discarded by Back without saving.
    ed.rename(ed.prefab_stage_root(), "Renamed");
    REQUIRE(ed.close_prefab(false).ok());
    CHECK_FALSE(ed.editing_prefab());
    CHECK(&ed.edit_scene() == outer);
    // The scene's history is back, plus one undoable step that updated its instances.
    REQUIRE(ed.undo_stack().size() == outer_undo + 1);
    CHECK(ed.undo_stack().commands().back().label == "Update prefab instances");
    CHECK(ed.dirty());
    // Both instances now have the Shade; the discarded rename never reached them.
    for (const scene::Entity inst : scene::find_instances(*outer, *asset)) {
        CHECK(outer->children(inst).size() == 2);
        CHECK(outer->world().get<scene::Name>(inst)->value != "Renamed");
    }
    CHECK(outer->size() == outer_entities + 2);
    // A placed instance keeps its own placement when the prefab root's Transform changes.
    REQUIRE_FALSE(outer->find(lamp2_id).is_null());
    CHECK(outer->world().get<scene::Transform>(outer->find(lamp2_id))->scale.x == doctest::Approx(1.0f));
    h.frames(2);

    // Not a prefab: refused; reopening and closing with save works.
    CHECK_FALSE(ed.open_prefab(Uuid::generate()).ok());
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.close_prefab(true).ok());
    CHECK_FALSE(ed.editing_prefab());
}

TEST_CASE("studio prefab mode: autosave keeps protecting the scene set aside for the prefab (ADR-1277)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "StageAuto", "StageAuto", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_autosave_interval(0.5f);
    const std::string scene = ed.scene_path();
    const auto copy = ed.autosave_path(scene);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    REQUIRE(ed.dirty());
    h.frames(3, 0.25f);
    REQUIRE(std::filesystem::exists(copy)); // the scene's edits are autosaved

    // The prefab has no edits: the scene's copy must stay (it used to be deleted as "stale").
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE_FALSE(ed.dirty());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    const auto data = fs::read_text(copy);
    REQUIRE(data);
    CHECK(data->find("Lamp") != std::string::npos);

    // Prefab edits do not replace the scene's copy with the prefab stage.
    (void)ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    REQUIRE(ed.dirty());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    CHECK_FALSE(std::filesystem::exists(ed.autosave_path(ed.scene_path())));

    // Back in the scene, the copy still matches it and is kept until the scene is saved.
    REQUIRE(ed.close_prefab(false).ok());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    REQUIRE(ed.save_scene().ok());
    h.frames(1);
    CHECK_FALSE(std::filesystem::exists(copy));
}

TEST_CASE("studio prefab mode: unsaved prefab edits are autosaved and recovered after a crash (ADR-1428)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "PrefabAuto", "PrefabAuto", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_autosave_interval(0.5f);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.open_prefab(*asset).ok());
    const std::string prefab = ed.scene_path();
    const auto copy = ed.prefab_autosave_path(prefab);
    CHECK(copy.string().find("prefabs") != std::string::npos);
    // "a/b" and "a~b" are different prefabs with different copies (ADR-1430).
    CHECK(ed.prefab_autosave_path("prefabs/a~b.vprefab") != ed.prefab_autosave_path("prefabs/a/b.vprefab"));
    CHECK(ed.prefab_autosave_path("prefabs/a:b.vprefab") != ed.prefab_autosave_path("prefabs/a/b.vprefab"));
    CHECK_FALSE(ed.prefab_recovery_available());

    // No edits: nothing is written.
    h.frames(3, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    // An edit is autosaved; undoing every edit removes the stale copy.
    (void)ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    h.frames(3, 0.25f);
    REQUIRE(std::filesystem::exists(copy));
    CHECK(ed.prefab_autosaves() == std::vector<std::string>{prefab});
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    h.frames(2, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    CHECK(ed.prefab_autosaves().empty());

    // A fatal error writes the copy at once, as a crash would leave it.
    const scene::Entity shade = ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    ed.rename(shade, "Shade");
    const std::string summary = ed.save_for_fatal_error("test");
    CHECK(summary.find(prefab) != std::string::npos);
    REQUIRE(std::filesystem::exists(copy));
    const auto saved = fs::read_text(copy);
    REQUIRE(saved);
    // Simulate the crash: leave prefab mode without touching the copy, then reopen the prefab.
    REQUIRE(fs::write_text_atomic(h.dir / "keep.vscene", *saved).ok());
    REQUIRE(ed.close_prefab(false).ok());
    CHECK_FALSE(std::filesystem::exists(copy)); // Discard drops it
    std::filesystem::create_directories(copy.parent_path());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.prefab_recovery_available());
    CHECK(ed.prefab_recovery_path() == prefab);
    h.frames(2); // the Recover Prefab Changes modal draws
    REQUIRE(ed.recover_prefab_autosave().ok());
    CHECK(ed.editing_prefab());
    CHECK(ed.dirty());
    REQUIRE_FALSE(ed.prefab_stage_root().is_null());
    bool found = false;
    for (const scene::Entity c : ed.edit_scene().children(ed.prefab_stage_root()))
        if (const auto* n = ed.edit_scene().world().get<scene::Name>(c); n && n->value == "Shade") found = true;
    CHECK(found);
    CHECK(std::filesystem::exists(copy)); // kept until the prefab is saved
    REQUIRE(ed.save_prefab().ok());
    CHECK_FALSE(std::filesystem::exists(copy));
    REQUIRE(ed.close_prefab(false).ok());

    // A copy older than the prefab file is stale and is removed instead of offered.
    std::filesystem::create_directories(copy.parent_path());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    REQUIRE(ed.open_prefab(*asset).ok());
    CHECK_FALSE(ed.prefab_recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));
    // Discard from the offer deletes the copy.
    REQUIRE(ed.close_prefab(false).ok());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.prefab_recovery_available());
    ed.discard_prefab_autosave();
    CHECK_FALSE(ed.prefab_recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));
    REQUIRE(ed.close_prefab(false).ok());
}

TEST_CASE("studio: quit asks about every unsaved document, including the scene set aside for a prefab (ADR-1266)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Unsaved", "Unsaved", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    if (ed.dirty()) REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.unsaved_documents().empty());
    CHECK(ed.request_quit());

    // An asset editor with edits counts, though the scene is clean.
    REQUIRE(ed.create_data_table("data/loot"));
    const std::size_t row = ed.add_data_table_row();
    REQUIRE(ed.set_data_table_cell(row, 0, "gem").ok());
    REQUIRE(ed.data_table_dirty());
    REQUIRE_FALSE(ed.dirty());
    auto unsaved = ed.unsaved_documents();
    REQUIRE(unsaved.size() == 1);
    CHECK(unsaved.front() == "data table data/loot.vtable");
    CHECK_FALSE(ed.request_quit());

    // Scene edits held aside while a clean prefab is open still count.
    const scene::Entity crate = ed.create_entity(editor::Primitive::Cube);
    const auto asset = ed.create_prefab(crate);
    REQUIRE(asset);
    REQUIRE(ed.dirty());
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE_FALSE(ed.dirty()); // the prefab itself is clean
    unsaved = ed.unsaved_documents();
    REQUIRE(unsaved.size() == 2);
    CHECK(unsaved[0].find("set aside while editing the prefab") != std::string::npos);
    CHECK_FALSE(ed.request_quit());
    h.frames(2); // the prompt lists both

    // Save in the prompt writes all of them.
    REQUIRE(ed.save_unsaved_documents().ok());
    CHECK_FALSE(ed.editing_prefab());
    CHECK_FALSE(ed.dirty());
    CHECK_FALSE(ed.data_table_dirty());
    CHECK(ed.unsaved_documents().empty());
    CHECK(ed.request_quit());
}

TEST_CASE("studio: Ctrl+Z and Delete in the Curve, Data Table and Sequencer editors leave the scene alone (ADR-1267)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Focus", "Focus", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    auto& io = ImGui::GetIO();
    // With macOS behaviours ImGui swaps raw Ctrl and Cmd, so the shortcut's Ctrl is Cmd there.
    const ImGuiKey shortcut_mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    const auto press = [&](ImGuiKey key, bool chord) {
        if (chord) io.AddKeyEvent(shortcut_mod, true);
        io.AddKeyEvent(key, true);
        h.frames(1);
        io.AddKeyEvent(key, false);
        if (chord) io.AddKeyEvent(shortcut_mod, false);
        h.frames(1);
    };
    const auto focus = [&](const char* window) {
        ImGuiWindow* win = ImGui::FindWindowByName(window);
        REQUIRE(win);
        ImGui::FocusWindow(win);
        h.frames(1);
    };
    const scene::Entity crate = ed.create_entity(editor::Primitive::Cube);
    const Uuid crate_id = ed.edit_scene().uuid(crate);
    const auto crate_alive = [&] { return !ed.edit_scene().find(crate_id).is_null(); };

    // Data Table: Ctrl+Z undoes the table edit only; Delete does not delete the selected entity.
    REQUIRE(ed.create_data_table("data/focus"));
    const std::size_t rows = ed.data_table()->rows.size();
    (void)ed.add_data_table_row();
    REQUIRE(ed.data_table()->rows.size() == rows + 1);
    h.frames(2);
    ed.select(crate);
    std::size_t scene_steps = ed.undo_stack().position();
    focus("Data Table Editor");
    press(ImGuiKey_Z, true);
    CHECK(ed.data_table()->rows.size() == rows);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // Curve Editor: the same.
    REQUIRE(ed.create_curve("curves/focus"));
    const std::size_t keys = ed.curve()->channels[0].keys.size();
    REQUIRE(ed.curve_add_key(0, 0.5f));
    h.frames(2);
    ed.select(crate);
    scene_steps = ed.undo_stack().position();
    focus("Curve Editor");
    press(ImGuiKey_Z, true);
    CHECK(ed.curve()->channels[0].keys.size() == keys);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // Sequencer: Ctrl+Z goes to the sequence's own history, never the scene's.
    const auto seq = ed.create_sequence("sequences/focus");
    REQUIRE(seq);
    REQUIRE(ed.open_sequence(*seq).ok());
    h.frames(2);
    ed.select(crate);
    scene_steps = ed.undo_stack().position();
    focus("Sequencer");
    press(ImGuiKey_Z, true);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // From the viewport the global shortcuts still act on the scene.
    focus("Viewport");
    ed.select(crate);
    press(ImGuiKey_Delete, false);
    CHECK_FALSE(crate_alive());
}

TEST_CASE("studio: editor-only hide and lock change the viewport, not the scene") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HideLock", "HideLock", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();

    // A cube in front of the camera: picked at the viewport centre.
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(cube.is_null());
    // Well away from the template's own objects, so nothing else is under the ray.
    s.world().get<scene::Transform>(cube)->position = {0, 60, 0};
    s.update_transforms();
    ed.select(cube, false);
    ed.frame_selected();
    h.frames(2);
    const math::Vec2 size{800, 600}, centre{400, 300};
    REQUIRE(ed.pick(centre, size) == cube);
    const std::uint32_t drawn = ed.render_stats().submitted;

    // Hide: not drawn, not picked; the component itself is untouched afterwards.
    ed.set_editor_hidden(cube, true);
    CHECK(ed.is_editor_hidden(cube));
    CHECK(ed.editor_hidden_self(cube));
    h.frames(2);
    CHECK(ed.render_stats().submitted < drawn);
    CHECK(s.world().get<scene::MeshRendererComponent>(cube)->visible);
    CHECK(ed.pick(centre, size) != cube);

    // Children inherit the parent's state.
    const scene::Entity child = s.create("Child", cube);
    CHECK(ed.is_editor_hidden(child));
    CHECK_FALSE(ed.editor_hidden_self(child));
    // ADR-1554: lights, particles, terrain and tilemaps under a hidden entity are hidden for the
    // frame too, and their own flags are restored afterwards.
    auto& lamp = s.world().add<scene::LightComponent>(child);
    lamp.type = scene::LightComponent::Type::Point;
    s.world().add<particles::ParticleEmitterComponent>(child);
    h.frames(2);
    CHECK(s.world().get<scene::LightComponent>(child)->enabled);
    CHECK(s.world().get<particles::ParticleEmitterComponent>(child)->visible);
    s.world().remove<particles::ParticleEmitterComponent>(child);
    s.world().remove<scene::LightComponent>(child);

    // Show again, then lock: drawn but not pickable or box-selectable.
    ed.select(cube, false);
    ed.toggle_hide_selected(); // all selected are hidden: shows them
    CHECK_FALSE(ed.is_editor_hidden(cube));
    h.frames(2);
    CHECK(ed.render_stats().submitted == drawn);
    CHECK(ed.pick(centre, size) == cube);
    ed.set_editor_locked(cube, true);
    CHECK(ed.pick(centre, size) != cube);
    (void)ed.box_select({0, 0}, size, size);
    for (const Uuid& id : ed.selection()) CHECK(id != s.uuid(cube));

    // Stored per user in .gamut, never in the scene; the scene is no dirtier than the edit made it.
    const auto file = h.dir / "HideLock" / ".gamut" / "scene_visibility.json";
    REQUIRE(sfs::exists(file));
    CHECK(fs::read_text(file).value_or("").find(s.uuid(cube).to_string()) != std::string::npos);
    ed.unlock_all_editor_locked();
    CHECK(ed.pick(centre, size) == cube);
    CHECK(fs::read_text(file).value_or("").find(s.uuid(cube).to_string()) == std::string::npos);

    // Play shows and picks everything as the game does.
    ed.set_editor_hidden(cube, true);
    ed.play();
    h.frames(1);
    CHECK_FALSE(s.world().get<scene::MeshRendererComponent>(cube) == nullptr);
    ed.stop();
    h.frames(1);
    ed.show_all_editor_hidden();
    CHECK_FALSE(ed.is_editor_hidden(cube));
}

TEST_CASE("studio: Preferences window changes and remembers every Studio setting") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Prefs", "Prefs", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK_FALSE(ed.preferences_open());
    ed.open_preferences();
    h.frames(2); // the window draws with every row
    CHECK(ed.preferences_open());

    ed.set_ui_scale(1.3f);
    ed.set_experience(editor::Experience::Expert);
    ed.set_redraw_mode(editor::RedrawMode::Always);
    ed.set_code_editor_command("kate {file}");
    ed.set_autosave_preference(120.0f);
    CHECK(ed.autosave_interval() == doctest::Approx(120.0f));
    h.frames(1);
    {
        auto text = fs::read_text(ed.preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK(doc.value()["autosave_seconds"].as_float(0) == doctest::Approx(120.0f));
        CHECK(doc.value()["code_editor"].as_string_or("") == "kate {file}");
    }

    // A later session starts with them, even though its options ask for another interval.
    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    o.autosave_seconds = 30.0f;
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    CHECK(h.ed->ui_scale() == doctest::Approx(1.3f));
    CHECK(h.ed->experience() == editor::Experience::Expert);
    CHECK(h.ed->redraw_mode() == editor::RedrawMode::Always);
    CHECK(h.ed->code_editor_command() == "kate {file}");
    CHECK(h.ed->autosave_interval() == doctest::Approx(120.0f));

    // Reset puts every one back and drops the saved interval.
    h.ed->reset_preferences();
    CHECK(h.ed->ui_scale() == doctest::Approx(1.0f));
    CHECK(h.ed->experience() == editor::Experience::Creator);
    CHECK(h.ed->redraw_mode() == editor::RedrawMode::WhenNeeded);
    CHECK(h.ed->code_editor_command().empty());
    CHECK(h.ed->autosave_interval() == doctest::Approx(30.0f));
    auto text = fs::read_text(h.ed->preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("autosave_seconds") == std::string::npos);
}

TEST_CASE("studio: grid size, spacing and snap steps are settings that persist (ADR-0563)") {
    using G = editor::Editor::GridSettings;
    // Clamping: spacing in [0.01, 100], at most kMaxGridCells cells per side, NaN falls back.
    G g = editor::Editor::clamp_grid(G{true, 0.0f, 1e9f, true});
    CHECK(g.spacing == doctest::Approx(0.01f));
    CHECK(g.half_size == doctest::Approx(0.01f * editor::Editor::kMaxGridCells * 0.5f));
    g = editor::Editor::clamp_grid(G{true, std::nanf(""), std::nanf(""), false});
    CHECK(g.spacing == doctest::Approx(1.0f));
    CHECK(g.half_size == doctest::Approx(20.0f));
    g = editor::Editor::clamp_grid(G{true, 5.0f, 1.0f, false});
    CHECK(g.half_size == doctest::Approx(5.0f)); // never smaller than one cell
    // Follow camera: centred on the target rounded to whole cells, on the ground.
    const math::Vec3 c = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f});
    CHECK(c.x == doctest::Approx(4.0f));
    CHECK(c.y == doctest::Approx(0.0f));
    CHECK(c.z == doctest::Approx(-4.0f));
    // Grid planes (ADR-1208): Auto stands the grid up in the front and side orthographic views.
    using GP = render::SceneRenderer::GridPlane;
    using V = editor::ViewportView;
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Perspective) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Top) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Front) == GP::XY);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Back) == GP::XY);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Left) == GP::YZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Right) == GP::YZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Ground, V::Front) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Side, V::Perspective) == GP::YZ);
    const math::Vec3 cf = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f}, GP::XY);
    CHECK(cf.x == doctest::Approx(4.0f));
    CHECK(cf.y == doctest::Approx(8.0f));
    CHECK(cf.z == doctest::Approx(0.0f));
    const math::Vec3 cs = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f}, GP::YZ);
    CHECK(cs.x == doctest::Approx(0.0f));
    CHECK(cs.y == doctest::Approx(8.0f));
    CHECK(cs.z == doctest::Approx(-4.0f));
    // A grid origin (ADR-1543): lines cross at it and the plane sits at its height.
    G shifted{true, 2.0f, 20.0f, true};
    shifted.origin = {0.5f, 3.0f, -0.25f};
    const math::Vec3 co = editor::Editor::grid_center(shifted, {3.1f, 7.0f, -4.9f});
    CHECK(co.x == doctest::Approx(2.5f));
    CHECK(co.y == doctest::Approx(3.0f));
    CHECK(co.z == doctest::Approx(-4.25f));
    const math::Vec3 cfo = editor::Editor::grid_center(shifted, {3.1f, 7.0f, -4.9f}, GP::XY);
    CHECK(cfo.y == doctest::Approx(7.0f));
    CHECK(cfo.z == doctest::Approx(-0.25f));
    shifted.origin = {std::nanf(""), 2e7f, -1.0f};
    shifted = editor::Editor::clamp_grid(shifted);
    CHECK(shifted.origin == math::Vec3{0.0f, 1e6f, -1.0f});

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Grid", "Grid", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK(ed.grid_settings().visible);
    CHECK(ed.grid_settings().spacing == doctest::Approx(1.0f));
    CHECK(ed.grid_settings().half_size == doctest::Approx(20.0f));

    ed.set_grid(G{true, 0.25f, 10.0f, true});
    ed.match_snap_to_grid();
    CHECK(ed.gizmo_settings().steps.translate == doctest::Approx(0.25f));
    ed.gizmo_settings().snap = true;
    ed.gizmo_settings().steps.rotate_degrees = 45.0f;
    ed.save_snap_preferences();
    ed.camera().target = {50.0f, 0.0f, -30.0f};
    h.frames(2); // the grid draws around the camera at the new spacing
    ed.camera().view = editor::ViewportView::Front;
    h.frames(1); // Auto: upright on the front plane
    // Grid to Selection puts the origin on the selected object's pivot (ADR-1543).
    ed.clear_selection();
    CHECK_FALSE(ed.grid_to_selection());
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.edit_scene().world().get<scene::Transform>(box)->position = {1.0f, 4.0f, 2.0f};
    ed.edit_scene().update_transforms();
    ed.select(box);
    REQUIRE(ed.grid_to_selection());
    CHECK(ed.grid_settings().origin == math::Vec3{1.0f, 4.0f, 2.0f});
    h.frames(1);
    ed.camera().view = editor::ViewportView::Perspective;
    G side{false, 0.25f, 10.0f, true};
    side.plane = G::Plane::Side;
    side.origin = {0.0f, 2.0f, 0.0f};
    ed.set_grid(side);
    h.frames(1); // and not at all when hidden
    {
        auto text = fs::read_text(ed.preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK_FALSE(doc.value()["grid"]["visible"].as_bool(true));
        CHECK(doc.value()["grid"]["spacing"].as_float(0) == doctest::Approx(0.25f));
        CHECK(doc.value()["grid"]["plane"].as_string_or("") == "side");
        REQUIRE(doc.value()["grid"]["origin"].is_array());
        CHECK(doc.value()["grid"]["origin"][1].as_float(0) == doctest::Approx(2.0f));
        CHECK(doc.value()["snap"]["enabled"].as_bool(false));
    }

    // A later session starts with the same grid and snap steps.
    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    CHECK_FALSE(h.ed->grid_settings().visible);
    CHECK(h.ed->grid_settings().spacing == doctest::Approx(0.25f));
    CHECK(h.ed->grid_settings().half_size == doctest::Approx(10.0f));
    CHECK(h.ed->grid_settings().plane == G::Plane::Side);
    CHECK(h.ed->grid_settings().origin == math::Vec3{0.0f, 2.0f, 0.0f});
    CHECK(h.ed->gizmo_settings().snap);
    CHECK(h.ed->gizmo_settings().steps.translate == doctest::Approx(0.25f));
    CHECK(h.ed->gizmo_settings().steps.rotate_degrees == doctest::Approx(45.0f));

    // Reset Preferences puts the default grid and snap back.
    h.ed->reset_preferences();
    CHECK(h.ed->grid_settings().visible);
    CHECK(h.ed->grid_settings().spacing == doctest::Approx(1.0f));
    CHECK_FALSE(h.ed->gizmo_settings().snap);
    CHECK(h.ed->gizmo_settings().steps.translate == doctest::Approx(0.5f));
}

TEST_CASE("studio: the grid tilts to the selected object's axes and sits at its origin's height (ADR-1639)") {
    using G = editor::Editor::GridSettings;
    using GP = render::SceneRenderer::GridPlane;
    using R = render::SceneRenderer;
    // The plane passes through the centre's off-plane component (it used to stay at 0).
    CHECK(R::grid_point(GP::XZ, {9, 3, 9}, nullptr, 1, 2) == math::Vec3{1, 3, 2});
    CHECK(R::grid_point(GP::XY, {9, 9, -4}, nullptr, 1, 2) == math::Vec3{1, 2, -4});
    CHECK(R::grid_point(GP::YZ, {5, 9, 9}, nullptr, 1, 2) == math::Vec3{5, 2, 1});
    // Level grids have no frame; a turned one is laid out in its own frame.
    CHECK_FALSE(editor::Editor::grid_frame(G{}));
    G tilted;
    tilted.origin = {2, 1, 0};
    tilted.rotation = math::Quat::axis_angle({0, 0, 1}, math::radians(30.0f));
    const auto frame = editor::Editor::grid_frame(tilted);
    REQUIRE(frame);
    const math::Vec3 p = R::grid_point(GP::XZ, {}, &*frame, 1, 0); // 1 m along the tilted X
    CHECK(p.x == doctest::Approx(2.0f + std::cos(math::radians(30.0f))));
    CHECK(p.y == doctest::Approx(1.0f + std::sin(math::radians(30.0f))));
    CHECK(R::grid_point(GP::XZ, {}, &*frame, 0, 0).x == doctest::Approx(2.0f));
    G bad;
    bad.rotation = {0, 0, 0, 0};
    CHECK_FALSE(editor::Editor::grid_frame(editor::Editor::clamp_grid(bad)));
    bad.rotation = {0, 0, 2, 0};
    CHECK(editor::Editor::clamp_grid(bad).rotation.z == doctest::Approx(1.0f));

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TiltGrid", "TiltGrid", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.clear_selection();
    CHECK_FALSE(ed.tilt_grid_to_selection());
    const scene::Entity ramp = ed.create_entity(editor::Primitive::Cube);
    auto* tr = ed.edit_scene().world().get<scene::Transform>(ramp);
    tr->position = {3, 1, -2};
    tr->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(20.0f));
    tr->scale = {2, 0.5f, 4}; // scale is not part of the grid
    ed.edit_scene().update_transforms();
    ed.select(ramp);
    REQUIRE(ed.tilt_grid_to_selection());
    const G g = ed.grid_settings();
    CHECK(g.origin.x == doctest::Approx(3.0f));
    CHECK(g.origin.y == doctest::Approx(1.0f));
    CHECK(g.origin.z == doctest::Approx(-2.0f));
    REQUIRE(editor::Editor::grid_frame(g));
    const math::Mat4 tilt_frame = *editor::Editor::grid_frame(g);
    const math::Vec3 ahead = R::grid_point(GP::XZ, {}, &tilt_frame, 0, 1); // 1 m along the ramp
    CHECK(math::length(ahead - g.origin) == doctest::Approx(1.0f));
    CHECK(ahead.y < g.origin.y); // the ramp's +Z dips with a +X turn
    h.frames(2); // draws the tilted grid, following the camera
    G still = ed.grid_settings();
    still.follow_camera = false;
    ed.set_grid(still);
    h.frames(1);
    {
        auto text = fs::read_text(ed.preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        REQUIRE(doc.value()["grid"]["rotation"].is_array());
        CHECK(std::abs(doc.value()["grid"]["rotation"][0].as_float(0)) == doctest::Approx(std::sin(math::radians(10.0f))));
    }
    ed.level_grid();
    CHECK_FALSE(editor::Editor::grid_frame(ed.grid_settings()));
    CHECK(ed.grid_settings().origin.y == doctest::Approx(1.0f)); // Level keeps the origin
    h.frames(1);
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("rotation") == std::string::npos);
}

TEST_CASE("studio: Hierarchy search finds objects by component type") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TypeSearch", "TypeSearch", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = s.create("Desk Lamp");
    s.world().add<scene::LightComponent>(lamp, scene::LightComponent{});
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(box)->value = "Desk";
    h.frames(1);

    CHECK(ed.entity_has_component_like(lamp, "light"));
    CHECK_FALSE(ed.entity_has_component_like(box, "light"));
    CHECK(ed.entity_has_component_like(box, "mesh renderer")); // spaced, like the Inspector shows it
    CHECK(ed.entity_has_component_like(box, "MeshRend"));

    ed.set_hierarchy_filter("t:light");
    CHECK(ed.hierarchy_entity_matches(lamp));
    CHECK_FALSE(ed.hierarchy_entity_matches(box));
    h.frames(2);
    const std::size_t lights = ed.hierarchy_matches();
    CHECK(lights >= 1);
    std::size_t expected = 0;
    s.world().each<scene::LightComponent>([&](scene::Entity, const scene::LightComponent&) { ++expected; });
    CHECK(lights == expected); // every light in the scene, nothing else

    ed.set_hierarchy_filter("desk t:light"); // name and type together
    h.frames(2);
    CHECK(ed.hierarchy_matches() == 1);
    ed.set_hierarchy_filter("TYPE:MeshRenderer desk");
    CHECK(ed.hierarchy_entity_matches(box));
    CHECK_FALSE(ed.hierarchy_entity_matches(lamp));
    ed.set_hierarchy_filter("Desk Lamp"); // without a type term the phrase is matched whole
    CHECK(ed.hierarchy_entity_matches(lamp));
    CHECK_FALSE(ed.hierarchy_entity_matches(box));
    ed.set_hierarchy_filter("t:nosuchcomponent");
    h.frames(2);
    CHECK(ed.hierarchy_matches() == 0);
    ed.set_hierarchy_filter("");
}
