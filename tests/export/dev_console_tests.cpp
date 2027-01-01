// SPDX-License-Identifier: Apache-2.0
// In-game developer console (ADR-1001): line editing, history, completion, log capture, input
// read from a platform snapshot with key repeat, history files and drawing into an ImGui list.
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/player/dev_console.hpp"
#include "gamut/core/memory.hpp"
#include "gamut/text/text.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/project/project.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/net/net.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <ostream>

using namespace gamut;
using player::ConsoleInput;
using player::DevConsole;

namespace {
ConsoleInput typed(std::string text) {
    ConsoleInput in;
    in.text = std::move(text);
    return in;
}
ConsoleInput key(bool ConsoleInput::*field) {
    ConsoleInput in;
    in.*field = true;
    return in;
}
} // namespace

TEST_CASE("dev console: toggles, and ignores input while closed") {
    cvar::Registry reg;
    DevConsole c(reg);
    CHECK_FALSE(c.is_open());
    CHECK_FALSE(c.handle(typed("abc"))); // closed: the game keeps the input
    CHECK(c.line().empty());
    CHECK(c.handle(key(&ConsoleInput::toggle)));
    CHECK(c.is_open());
    // The toggle character typed with the key never reaches the line.
    CHECK(c.handle(typed("`a~")));
    CHECK(c.line() == "a");
    // Escape clears a line first, then closes.
    CHECK(c.handle(key(&ConsoleInput::escape)));
    CHECK(c.line().empty());
    CHECK(c.is_open());
    CHECK(c.handle(key(&ConsoleInput::escape)));
    CHECK_FALSE(c.is_open());
}

TEST_CASE("dev console: runs lines against the registry and shows replies and errors") {
    cvar::Registry reg;
    REQUIRE(reg.add_float("game.time_scale", 1.0, "speed", 0.0, 10.0));
    DevConsole c(reg);
    c.set_open(true);
    c.handle(typed("game.time_scale 0.5"));
    c.handle(key(&ConsoleInput::enter));
    CHECK(reg.find("game.time_scale")->get_float() == doctest::Approx(0.5f));
    CHECK(c.line().empty());
    REQUIRE(c.lines().size() >= 1);
    CHECK(c.lines().front().echo);
    CHECK(c.lines().front().text == "> game.time_scale 0.5");
    c.submit("no.such.thing 3");
    CHECK(c.lines().back().level == log::Level::Error);
    // help replies on several lines; each becomes its own console line.
    const std::size_t before = c.lines().size();
    c.submit("help");
    CHECK(c.lines().size() > before + 2);
    c.submit("clear");
    CHECK(c.lines().empty());
    // Blank lines run nothing and are not remembered.
    c.submit("   ");
    CHECK(c.history().size() == 4); // the three lines above and clear
}

TEST_CASE("dev console: caret editing is UTF-8 aware") {
    cvar::Registry reg;
    DevConsole c(reg);
    c.set_open(true);
    c.handle(typed("aé"));       // 'é' is two bytes
    CHECK(c.caret() == 3);
    c.handle(key(&ConsoleInput::left));
    CHECK(c.caret() == 1);       // jumped the whole character
    c.handle(typed("b"));
    CHECK(c.line() == "abé");
    c.handle(key(&ConsoleInput::del));
    CHECK(c.line() == "ab");
    c.handle(key(&ConsoleInput::home));
    c.handle(key(&ConsoleInput::del));
    CHECK(c.line() == "b");
    c.handle(key(&ConsoleInput::end));
    c.handle(key(&ConsoleInput::backspace));
    CHECK(c.line().empty());
    // Ctrl+Left/Right jump words; Ctrl+U deletes to the start.
    c.handle(typed("set r.quality low"));
    ConsoleInput w = key(&ConsoleInput::left);
    w.ctrl = true;
    c.handle(w);
    CHECK(c.caret() == 14);
    c.handle(w);
    CHECK(c.caret() == 4);
    ConsoleInput u;
    u.ctrl = true;
    u.key_u = true;
    c.handle(u);
    CHECK(c.line() == "r.quality low");
    CHECK(c.caret() == 0);
}

TEST_CASE("dev console: history browses older lines and keeps the draft") {
    cvar::Registry reg;
    REQUIRE(reg.add_int("a", 0, "", 0, 9));
    DevConsole c(reg, 100, 3);
    c.set_open(true);
    for (const char* l : {"a 1", "a 2", "a 2", "a 3", "a 4"}) c.submit(l);
    // Repeats are kept once and only the newest three are remembered.
    REQUIRE(c.history().size() == 3);
    CHECK(c.history().front() == "a 2");
    c.handle(typed("draft"));
    c.handle(key(&ConsoleInput::up));
    CHECK(c.line() == "a 4");
    c.handle(key(&ConsoleInput::up));
    c.handle(key(&ConsoleInput::up));
    c.handle(key(&ConsoleInput::up)); // stops at the oldest
    CHECK(c.line() == "a 2");
    c.handle(key(&ConsoleInput::down));
    c.handle(key(&ConsoleInput::down));
    c.handle(key(&ConsoleInput::down));
    CHECK(c.line() == "draft");
}

TEST_CASE("dev console: Tab completes names and lists ambiguous matches") {
    cvar::Registry reg;
    REQUIRE(reg.add_string("r.quality", "high", "", {"low", "high"}));
    REQUIRE(reg.add_float("r.render_scale", 1.0, "", 0.25, 2.0));
    REQUIRE(reg.add_float("game.time_scale", 1.0, "", 0.0, 10.0));
    DevConsole c(reg);
    c.set_open(true);
    c.handle(typed("ga"));
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "game.time_scale ");
    CHECK(c.suggestions().empty());
    c.handle(key(&ConsoleInput::escape));
    c.handle(typed("r."));
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "r.");
    CHECK(c.suggestions().size() == 2);
    c.handle(typed("q"));
    CHECK(c.suggestions().empty()); // any edit hides the list
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "r.quality ");
    // Arguments are not names...
    c.handle(typed("ga"));
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "r.quality ga");
    // ...except after help, reset and toggle, and after ';' a new command starts.
    c.handle(key(&ConsoleInput::escape));
    c.handle(typed("reset r.re"));
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "reset r.render_scale ");
    c.handle(typed("; ga"));
    c.handle(key(&ConsoleInput::tab));
    CHECK(c.line() == "reset r.render_scale ; game.time_scale ");
}

TEST_CASE("dev console: shows log records from any thread above its level, bounded") {
    cvar::Registry reg;
    DevConsole c(reg, 5);
    player::ConsoleLogSink sink;
    log::Record r;
    r.category = "player";
    r.message = "hello\nworld";
    sink.write(r);
    r.level = log::Level::Debug;
    r.message = "hidden";
    sink.write(r);
    c.pump(sink);
    REQUIRE(c.lines().size() == 2);
    CHECK(c.lines()[0].text == "[player] hello");
    CHECK(c.lines()[1].text == "world");
    CHECK(sink.take().empty());
    for (int i = 0; i < 10; ++i) c.print(std::to_string(i));
    CHECK(c.lines().size() == 5);
    CHECK(c.lines().back().text == "9");
}

TEST_CASE("dev console: PageUp scrolls and new lines keep the scrolled view") {
    cvar::Registry reg;
    DevConsole c(reg);
    c.set_open(true);
    c.set_page_lines(3);
    for (int i = 0; i < 20; ++i) c.print(std::to_string(i));
    c.handle(key(&ConsoleInput::page_up));
    CHECK(c.scroll() == 3);
    c.print("new");
    CHECK(c.scroll() == 4);
    c.handle(key(&ConsoleInput::page_down));
    c.handle(key(&ConsoleInput::page_down));
    CHECK(c.scroll() == 0);
    // Running a line jumps back to the newest output.
    c.handle(key(&ConsoleInput::page_up));
    c.submit("help");
    CHECK(c.scroll() == 0);
}

TEST_CASE("dev console: reads platform keys with auto-repeat") {
    cvar::Registry reg;
    DevConsole c(reg);
    platform::InputState s;
    s.begin_frame();
    s.set_key(platform::Key::Grave, true);
    s.add_text("`");
    ConsoleInput in = c.read_input(s, 1.0f / 60.0f);
    CHECK(in.toggle);
    CHECK(c.handle(in));
    CHECK(c.is_open());
    s.begin_frame();
    s.set_key(platform::Key::Grave, false);
    s.add_text("abc");
    c.handle(c.read_input(s, 1.0f / 60.0f));
    CHECK(c.line() == "abc");
    // Backspace held: one delete on the press, none for 0.4 s, then repeats.
    s.begin_frame();
    s.set_key(platform::Key::Backspace, true);
    c.handle(c.read_input(s, 0.1f));
    CHECK(c.line() == "ab");
    s.begin_frame();
    c.handle(c.read_input(s, 0.2f));
    CHECK(c.line() == "ab");
    s.begin_frame();
    c.handle(c.read_input(s, 0.25f));
    CHECK(c.line() == "a");
    s.begin_frame();
    c.handle(c.read_input(s, 0.05f));
    CHECK(c.line().empty());
}

TEST_CASE("dev console: history file round trip") {
    const fs::Path dir = std::filesystem::temp_directory_path() / ("gamut_console_" + Uuid::generate().to_string().substr(0, 8));
    const fs::Path file = dir / "saves" / "console_history.txt";
    {
        cvar::Registry reg;
        DevConsole c(reg);
        CHECK(c.load_history(file).ok()); // missing is fine
        c.submit("help");
        c.submit("find r.");
        REQUIRE(c.save_history(file).ok());
    }
    {
        cvar::Registry reg;
        DevConsole c(reg);
        REQUIRE(c.load_history(file).ok());
        REQUIRE(c.history().size() == 2);
        CHECK(c.history().back() == "find r.");
        c.set_open(true);
        c.handle(key(&ConsoleInput::up));
        CHECK(c.line() == "find r.");
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("dev console: draws a panel, the scrollback and the input line") {
    cvar::Registry reg;
    DevConsole c(reg);
    c.set_open(true);
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {640, 360};
    io.DeltaTime = 1.0f / 60.0f;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures; // glyphs are baked on demand (ImGui 1.92+)
    auto vertices = [&] {
        ImGui::NewFrame();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        player::draw_dev_console(dl, c, 640, 360, 1.0f, 0.0);
        const int n = dl->VtxBuffer.Size;
        ImGui::EndFrame();
        return n;
    };
    const int empty = vertices();
    CHECK(empty > 0); // the panel and the prompt
    for (int i = 0; i < 40; ++i) c.print("line " + std::to_string(i));
    c.handle(typed("game.time"));
    const int full = vertices();
    CHECK(full > empty + 100); // scrollback and input glyphs
    c.set_open(false);
    CHECK(vertices() == 0);
    ImGui::DestroyContext(ctx);
}

TEST_CASE("dev console: enabled by the project setting, exports only with always") {
    CHECK(player::console_enabled("development", false));
    CHECK_FALSE(player::console_enabled("development", true));
    CHECK(player::console_enabled("always", true));
    CHECK_FALSE(player::console_enabled("off", false));

    const fs::Path dir = std::filesystem::temp_directory_path() / ("gamut_console_proj_" + Uuid::generate().to_string().substr(0, 8));
    auto proj = project::Project::create(dir, "Console", "empty");
    REQUIRE(proj);
    CHECK(proj->settings().developer_console == "development");
    proj->settings().developer_console = "always";
    REQUIRE(proj->save().ok());
    auto again = project::Project::open(dir);
    REQUIRE(again);
    CHECK(again->settings().developer_console == "always");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("dev console: screenshot names stay inside the screenshot folder") {
    const fs::Path dir = std::filesystem::temp_directory_path() / "gamut_screenshot_names";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto first = player::screenshot_path(dir, "");
    REQUIRE(first);
    CHECK(first->filename() == "screenshot_0001.png");
    { std::FILE* f = std::fopen(first->string().c_str(), "wb"); REQUIRE(f); std::fclose(f); }
    auto second = player::screenshot_path(dir, "");
    REQUIRE(second);
    CHECK(second->filename() == "screenshot_0002.png");
    auto named = player::screenshot_path(dir, "boss fight");
    REQUIRE(named);
    CHECK(*named == dir / "boss fight.png");
    auto jpg = player::screenshot_path(dir, "title.v2.png");
    REQUIRE(jpg);
    CHECK(jpg->filename() == "title.v2.png");
    for (const char* bad : {"../escape", "a/b", "a\\b", "..", "C:x", "tab\there"})
        CHECK_FALSE(player::screenshot_path(dir, bad));
    CHECK_FALSE(player::screenshot_path(dir, std::string(200, 'a')));
    std::filesystem::remove_all(dir);
}

TEST_CASE("dev console: the FPS overlay text and drawing") {
    CHECK(player::fps_overlay_text(59.6f, 16.74f) == "60 fps  16.7 ms");
    CHECK(player::fps_overlay_text(-1.0f, -2.0f) == "0 fps  0.0 ms");
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {640, 360};
    io.DeltaTime = 1.0f / 60.0f;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ImGui::NewFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    player::draw_fps_overlay(dl, 60.0f, 16.7f, 640, 1.0f);
    CHECK(dl->VtxBuffer.Size > 40); // the backing and the glyphs
    bool right = true;
    for (const auto& v : dl->VtxBuffer) right = right && v.pos.x > 400 && v.pos.x <= 640;
    CHECK(right); // in the top-right corner
    ImGui::EndFrame();
    ImGui::DestroyContext(ctx);
}

TEST_CASE("dev console: scene names resolve by path, bare name or a unique part (ADR-1054)") {
    const std::vector<std::string> scenes{"scenes/main.vscene", "scenes/forest.vscene", "scenes/levels/forest.vscene",
                                          "scenes/levels/cave.vscene"};
    CHECK(*player::resolve_scene_name(scenes, "scenes/main.vscene") == "scenes/main.vscene");
    CHECK(*player::resolve_scene_name(scenes, "scenes/main") == "scenes/main.vscene");
    CHECK(*player::resolve_scene_name(scenes, "MAIN") == "scenes/main.vscene");
    CHECK(*player::resolve_scene_name(scenes, "cave") == "scenes/levels/cave.vscene");
    const auto two = player::resolve_scene_name(scenes, "forest");
    REQUIRE_FALSE(two.ok());
    CHECK(two.error().message.find("matches 2 scenes") != std::string::npos);
    CHECK(*player::resolve_scene_name(scenes, "levels/forest") == "scenes/levels/forest.vscene");
    CHECK_FALSE(player::resolve_scene_name(scenes, "desert").ok());
    CHECK_FALSE(player::resolve_scene_name(scenes, "").ok());
}

TEST_CASE("dev console: game commands load scenes, pause, set gravity and print stats (ADR-1054)") {
    cvar::Registry reg;
    std::string running = "scenes/main.vscene";
    std::vector<std::string> loads;
    std::vector<json::Value> load_params;
    math::Vec3 gravity{0, -9.81f, 0};
    player::GameConsoleHooks hooks;
    hooks.current_scene = [&] { return running; };
    hooks.scenes = [] { return std::vector<std::string>{"scenes/main.vscene", "scenes/levels/cave.vscene"}; };
    hooks.load_scene = [&](std::string p, json::Value params) -> Status {
        loads.push_back(std::move(p));
        load_params.push_back(std::move(params));
        return {};
    };
    hooks.gravity = [&] { return gravity; };
    hooks.set_gravity = [&](math::Vec3 g) { gravity = g; };
    hooks.stats = [] { return std::string("60 fps, frame 10, 3 entities"); };
    const auto names = player::register_game_commands(reg, hooks);
    for (const char* n : {"scene.current", "scene.list", "scene.load", "scene.reload", "game.paused", "physics.gravity", "stats"})
        CHECK(std::find(names.begin(), names.end(), n) != names.end());

    CHECK(*reg.execute("scene.current") == "scenes/main.vscene");
    const auto list = reg.execute("scene.list");
    REQUIRE(list.ok());
    CHECK(list->find("scenes/main.vscene  (running)") != std::string::npos);
    CHECK(list->find("cave") != std::string::npos);
    CHECK(*reg.execute("scene.list cave") == "scenes/levels/cave.vscene");
    CHECK(*reg.execute("scene.load cave") == "loading scenes/levels/cave.vscene");
    CHECK_FALSE(reg.execute("scene.load").ok());
    CHECK_FALSE(reg.execute("scene.load desert").ok());
    REQUIRE(reg.execute("scene.reload").ok());
    REQUIRE(loads.size() == 2);
    CHECK(loads[0] == "scenes/levels/cave.vscene");
    CHECK(loads[1] == "scenes/main.vscene");

    REQUIRE(reg.find("game.paused"));
    CHECK_FALSE(reg.find("game.paused")->get_bool());
    REQUIRE(reg.execute("game.paused 1").ok());
    CHECK(reg.find("game.paused")->get_bool());

    CHECK(reg.execute("physics.gravity")->find("-9.81") != std::string::npos);
    REQUIRE(reg.execute("physics.gravity -3").ok());
    CHECK(gravity.y == doctest::Approx(-3.0f));
    REQUIRE(reg.execute("physics.gravity 1 -2 0.5").ok());
    CHECK(gravity.x == doctest::Approx(1.0f));
    CHECK(gravity.z == doctest::Approx(0.5f));
    CHECK_FALSE(reg.execute("physics.gravity 1 2").ok());
    CHECK_FALSE(reg.execute("physics.gravity down").ok());
    CHECK_FALSE(reg.execute("physics.gravity 1e9").ok());
    CHECK(*reg.execute("stats") == "60 fps, frame 10, 3 entities");

    // Empty hooks leave their commands out.
    cvar::Registry bare;
    const auto few = player::register_game_commands(bare, {});
    CHECK(few == std::vector<std::string>{"game.paused"});
    CHECK_FALSE(bare.has_command("scene.load"));
}

TEST_CASE("dev console: scene.load passes key=value params and physics.gravity2d sets 2D gravity (ADR-1062, ADR-1205)") {
    auto p = player::parse_scene_params(std::vector<std::string>{"spawn=door2", "lives=3", "hard=true", "seed=-1.5", "tag=0x10", "name="});
    REQUIRE(p.ok());
    REQUIRE(p->is_object());
    CHECK(p->find("spawn")->as_string() == "door2");
    CHECK(p->find("lives")->as_number() == doctest::Approx(3.0));
    CHECK(p->find("hard")->as_bool());
    CHECK(p->find("seed")->as_number() == doctest::Approx(-1.5));
    CHECK(p->find("tag")->as_string() == "0x10");
    CHECK(p->find("name")->as_string().empty());
    CHECK(player::parse_scene_params({})->is_null());
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"spawn"}).ok());
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"=3"}).ok());
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"a=1", "a=2"}).ok());
    // Dotted keys nest and JSON arrays or objects are values (ADR-1205).
    auto n = player::parse_scene_params(std::vector<std::string>{"spawn.x=3", "spawn.y=1", "path=[1,2,0]", "boss={\"hp\":3}"});
    REQUIRE(n.ok());
    REQUIRE(n->find("spawn") != nullptr);
    CHECK(n->find("spawn")->find("x")->as_number() == doctest::Approx(3.0));
    CHECK(n->find("spawn")->find("y")->as_number() == doctest::Approx(1.0));
    REQUIRE(n->find("path")->is_array());
    CHECK(n->find("path")->as_array().size() == 3);
    CHECK(n->find("boss")->find("hp")->as_number() == doctest::Approx(3.0));
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"a=1", "a.b=2"}).ok()); // a is a value
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"a.b=1", "a.b=2"}).ok());
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"a..b=1"}).ok());
    CHECK_FALSE(player::parse_scene_params(std::vector<std::string>{"a=[1,"}).ok());

    cvar::Registry reg;
    std::string running = "scenes/main.vscene";
    std::vector<std::pair<std::string, json::Value>> loads;
    json::Value running_params = json::Value{json::Object{{"spawn", json::Value{"start"}}}};
    math::Vec2 g2{0, -9.81f};
    player::GameConsoleHooks hooks;
    hooks.current_scene = [&] { return running; };
    hooks.scenes = [] { return std::vector<std::string>{"scenes/main.vscene", "scenes/levels/cave.vscene"}; };
    hooks.load_scene = [&](std::string path, json::Value params) -> Status {
        loads.emplace_back(std::move(path), std::move(params));
        return {};
    };
    hooks.scene_params = [&] { return running_params; };
    hooks.gravity_2d = [&] { return g2; };
    hooks.set_gravity_2d = [&](math::Vec2 g) { g2 = g; };
    const auto names = player::register_game_commands(reg, hooks);
    CHECK(std::find(names.begin(), names.end(), "physics.gravity2d") != names.end());
    CHECK_FALSE(reg.has_command("physics.gravity")); // no 3D hooks

    CHECK(*reg.execute("scene.load cave spawn=door2 lives=3") == "loading scenes/levels/cave.vscene with 2 params");
    CHECK_FALSE(reg.execute("scene.load cave spawn").ok());
    REQUIRE(reg.execute("scene.load cave").ok());
    REQUIRE(reg.execute("scene.reload").ok());
    REQUIRE(reg.execute("scene.reload spawn=boss").ok());
    REQUIRE(loads.size() == 4);
    CHECK(loads[0].second.find("spawn")->as_string() == "door2");
    CHECK(loads[0].second.find("lives")->as_number() == doctest::Approx(3.0));
    CHECK(loads[1].second.is_null());
    CHECK(loads[2].first == "scenes/main.vscene");
    CHECK(loads[2].second.find("spawn")->as_string() == "start"); // reload keeps the running params
    CHECK(loads[3].second.find("spawn")->as_string() == "boss");

    CHECK(reg.execute("physics.gravity2d")->find("-9.81") != std::string::npos);
    REQUIRE(reg.execute("physics.gravity2d -4").ok());
    CHECK(g2.x == doctest::Approx(0.0f));
    CHECK(g2.y == doctest::Approx(-4.0f));
    REQUIRE(reg.execute("physics.gravity2d 2 -1").ok());
    CHECK(g2.x == doctest::Approx(2.0f));
    CHECK_FALSE(reg.execute("physics.gravity2d 1 2 3").ok());
    CHECK_FALSE(reg.execute("physics.gravity2d sideways").ok());
}

TEST_CASE("dev console: physics.debug_draw gathers collider wireframes (ADR-1545)") {
    scene::Scene s;
    std::vector<physics::DebugLine> lines;
    CHECK(player::debug_draw_lines(s, true, true, lines) == 0u); // nothing to draw, no navmesh
    const auto box = s.create("Crate");
    s.world().add<physics::ColliderComponent>(box, physics::ColliderComponent{});
    s.update_transforms();
    CHECK(player::debug_draw_lines(s, false, false, lines) == 0u);
    CHECK(lines.empty());
    const std::size_t n = player::debug_draw_lines(s, true, false, lines);
    CHECK(n >= 12u); // a box's twelve edges
    CHECK(lines.size() == n);
    // Appends after what is already there.
    CHECK(player::debug_draw_lines(s, true, false, lines) == n);
    CHECK(lines.size() == 2 * n);
}

TEST_CASE("runtime: an orthographic camera with ortho_3d keeps the 3D view (ADR-1553)") {
    gamut::scene::Scene s;
    const auto cam = s.create("Camera");
    auto& c = s.world().add<gamut::scene::CameraComponent>(cam);
    CHECK(gamut::runtime::scene_view_mode(s) == gamut::runtime::ViewMode::ThreeD);
    c.projection = gamut::scene::CameraComponent::Projection::Orthographic;
    CHECK(gamut::runtime::scene_view_mode(s) == gamut::runtime::ViewMode::TwoD);
    CHECK(gamut::runtime::scene_camera_2d(s, 720.0f).has_value());
    c.ortho_3d = true;
    CHECK(gamut::runtime::scene_view_mode(s) == gamut::runtime::ViewMode::ThreeD);
    CHECK_FALSE(gamut::runtime::scene_camera_2d(s, 720.0f).has_value());
}

TEST_CASE("dev console: ai.debug_draw gathers perception sight cones (ADR-1555)") {
    scene::Scene s;
    gamut::ai::AiSystem ai;
    gamut::ai::bind(s, &ai);
    std::vector<physics::DebugLine> lines;
    CHECK(player::debug_draw_lines(s, false, false, lines, nullptr, true) == 0u); // no perceivers
    const auto guard = s.create("Guard");
    s.world().add<gamut::ai::PerceptionComponent>(guard);
    s.update_transforms();
    CHECK(player::debug_draw_lines(s, false, false, lines, nullptr, false) == 0u); // ai off
    const std::size_t n = player::debug_draw_lines(s, false, false, lines, nullptr, true);
    CHECK(n >= 17u); // the cone's arc and its two edges
    gamut::ai::bind(s, nullptr);
}

TEST_CASE("dev console: screenshot options noui and xN (ADR-1557)") {
    const std::vector<std::string> none;
    auto r = player::parse_screenshot_args(none);
    REQUIRE(r);
    CHECK(r->name.empty());
    CHECK(r->ui);
    CHECK(r->scale == 1u);
    const std::vector<std::string> all{"x3", "boss", "noui"};
    r = player::parse_screenshot_args(all);
    REQUIRE(r);
    CHECK(r->name == "boss");
    CHECK_FALSE(r->ui);
    CHECK(r->scale == 3u);
    CHECK_FALSE(player::parse_screenshot_args(std::vector<std::string>{"a", "b"}));
    CHECK_FALSE(player::parse_screenshot_args(std::vector<std::string>{"x2", "x4"}));
    // x5 is not a scale, so it is the name.
    r = player::parse_screenshot_args(std::vector<std::string>{"x5"});
    REQUIRE(r);
    CHECK(r->name == "x5");
    CHECK(player::screenshot_scale(4, 1920, 1080) == 4u);
    CHECK(player::screenshot_scale(4, 3840, 2160) == 2u);
    CHECK(player::screenshot_scale(2, 9000, 100) == 1u);
    CHECK(player::screenshot_scale(0, 640, 480) == 1u);
}

TEST_CASE("dev console: audio.volume variables follow script changes (ADR-1558)") {
    CHECK_FALSE(player::volume_var_stale(1.0f, 1.0f));
    CHECK_FALSE(player::volume_var_stale(0.5f, 0.50001f));
    CHECK(player::volume_var_stale(1.0f, 0.25f));
    // The player writes the engine value back through the registry, which round-trips floats.
    cvar::Registry r;
    REQUIRE(r.add_float("audio.volume.music", 1.0, "", 0.0, 4.0));
    REQUIRE(r.set("audio.volume.music", std::format("{}", 0.3f), true));
    CHECK_FALSE(player::volume_var_stale(r.find("audio.volume.music")->get_float(), 0.3f));
}

TEST_CASE("dev console: stats GPU frame times (ADR-1559)") {
    player::GpuFrameTimes g;
    CHECK_FALSE(g.has_frame());
    CHECK(g.summary() == "GPU timing pending");
    const std::vector<rhi::GpuPassTiming> f1{{"opaque", 2.0, 5}, {"shadows", 1.0, 5}, {"opaque", 0.5, 5}};
    g.add(f1);
    CHECK_FALSE(g.has_frame()); // frame 5 may still be arriving
    const std::vector<rhi::GpuPassTiming> f2{{"bloom", 0.25, 6}, {"opaque", 9.0, 4}};
    g.add(f2);
    REQUIRE(g.has_frame());
    CHECK(g.total_ms() == doctest::Approx(3.5)); // the frame-4 straggler is ignored
    CHECK(g.summary(2) == "GPU 3.5 ms (opaque 2.5, shadows 1.0)");
    CHECK(g.summary(0) == "GPU 3.5 ms");
}

TEST_CASE("net: live link conditions change at once (ADR-1560)") {
    using namespace gamut::net;
    MemoryNetwork network;
    auto server = std::move(network.listen(1)).value();
    auto live = std::make_shared<LinkConditions>();
    auto client = with_conditions(network.endpoint(), std::shared_ptr<const LinkConditions>(live));
    const PeerId sp = client->connect("memory", 1).value();
    std::vector<TransportEvent> ev, cev;
    double now = 0;
    for (int i = 0; i < 10; ++i, now += 0.01) {
        client->poll(now, cev);
        server->poll(now, ev);
    }
    ev.clear();
    const auto received = [&] {
        std::size_t n = 0;
        for (const auto& e : ev) n += e.type == TransportEvent::Type::Received;
        ev.clear();
        return n;
    };
    const std::uint8_t b = 7;
    // Inactive: the packet goes straight through, no frame of delay.
    client->send(sp, Channel::Reliable, std::span(&b, 1));
    server->poll(now, ev);
    CHECK(received() == 1u);
    // 100 ms one way from now on.
    live->latency_ms = 100;
    client->send(sp, Channel::Reliable, std::span(&b, 1));
    for (int i = 0; i < 5; ++i, now += 0.01) {
        client->poll(now, cev);
        server->poll(now, ev);
    }
    CHECK(received() == 0u);
    for (int i = 0; i < 10; ++i, now += 0.01) {
        client->poll(now, cev);
        server->poll(now, ev);
    }
    CHECK(received() == 1u);
}

TEST_CASE("dev console: net.status text (ADR-1560)") {
    gamut::net::NetDiagnostics d;
    d.role = gamut::net::Role::Client;
    d.connected = true;
    d.status = "connected";
    d.rtt_ms = 48;
    d.send_kbps = 96;
    d.receive_kbps = 244;
    d.entities = 24;
    d.tick = 1200;
    d.encrypted = true;
    CHECK(player::format_net_status(d) == "client connected, 48 ms round trip, 12.0 kB/s up, 30.5 kB/s down, 24 entities, tick 1200, encrypted");
    d.role = gamut::net::Role::Server;
    d.clients = 1;
    d.encrypted = false;
    CHECK(player::format_net_status(d) == "server connected, 1 client, 12.0 kB/s up, 30.5 kB/s down, 24 entities, tick 1200, unencrypted");
}

TEST_CASE("dev console: a three-finger hold toggles it on touch screens (ADR-1561)") {
    cvar::Registry reg;
    player::DevConsole c(reg);
    platform::InputState in;
    in.touches_mut() = {{1, {0.2f, 0.5f}, 1}, {2, {0.5f, 0.5f}, 1}};
    CHECK_FALSE(c.read_input(in, 1.0f).toggle); // two fingers: the game's
    in.touches_mut().push_back({3, {0.8f, 0.5f}, 1});
    CHECK_FALSE(c.read_input(in, 0.25f).toggle);
    CHECK_FALSE(c.read_input(in, 0.25f).toggle);
    CHECK(c.read_input(in, 0.25f).toggle); // 0.75 s held
    CHECK_FALSE(c.read_input(in, 0.25f).toggle); // once per hold
    in.touches_mut().clear();
    CHECK_FALSE(c.read_input(in, 0.1f).toggle);
    in.touches_mut() = {{4, {}, 1}, {5, {}, 1}, {6, {}, 1}, {7, {}, 1}};
    CHECK_FALSE(c.read_input(in, 0.5f).toggle); // frame steps are capped at 0.25 s
    CHECK_FALSE(c.read_input(in, 0.25f).toggle);
    CHECK(c.read_input(in, 0.25f).toggle);
}

TEST_CASE("physics: mesh collider wireframes draw each shared edge once (ADR-1563)") {
    // Two triangles sharing the 1-2 edge: five unique edges, not six lines.
    const std::vector<std::uint32_t> quad{0, 1, 2, 2, 1, 3};
    const auto e = physics::unique_edges(quad, 4096);
    CHECK(e.size() == 10u);
    CHECK(physics::unique_edges(quad, 1).size() == 6u);  // the first triangle only
    CHECK(physics::unique_edges(std::vector<std::uint32_t>{0, 0, 1}, 8).size() == 2u); // 0-0 dropped, 0-1 once
    auto mesh = physics::make_collision_mesh({{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}}, quad);
    REQUIRE(mesh);
    physics::CollisionMeshCache cache;
    const auto& w = cache.wire_edges(*mesh, 4096);
    CHECK(w.size() == 10u);
    CHECK(&cache.wire_edges(*mesh, 4096) == &w); // cached
}


TEST_CASE("stats: CPU memory per system, the rest as other (ADR-1565)") {
    player::CpuMemoryParts m;
    m.resident = 100ull << 20;
    m.scripts = 2ull << 20;
    m.components = 1ull << 20;
    m.entities = 1ull << 19;
    m.audio = 4ull << 20;
    const std::string s = player::format_cpu_memory(m);
    CHECK(s.starts_with("CPU: scripts "));
    CHECK(s.find(", components ") != std::string::npos);
    CHECK(s.find(", audio ") != std::string::npos);
    CHECK(s.find("other " + memory::format_megabytes((100ull << 20) - (2ull << 20) - (1ull << 20) - (1ull << 19) - (4ull << 20))) != std::string::npos);
    m.resident = 1; // the systems' counts exceed what the OS reports: other is 0, never negative
    CHECK(player::format_cpu_memory(m).ends_with("other " + memory::format_megabytes(0)));
}

TEST_CASE("dev console: non-ASCII lines are shaped into the font atlas (ADR-1566)") {
    CHECK_FALSE(player::console_needs_shaping("r.quality low"));
    CHECK(player::console_needs_shaping("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82")); // Привет
    const auto fonts = player::console_font_stack();
    REQUIRE(fonts);
    CHECK(fonts->covers(U'\u041F')); // Cyrillic from the built-in Inter faces
    CHECK(fonts->covers(U'\u03A9'));  // Greek
    text::LayoutOptions lo;
    lo.size = 15;
    const text::TextBitmap bmp = text::rasterize_text(*fonts, "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", lo);
    CHECK_FALSE(bmp.empty());
    CHECK(bmp.missing == 0);

    cvar::Registry reg;
    DevConsole c(reg);
    c.set_open(true);
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {640, 360};
    io.DeltaTime = 1.0f / 60.0f;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    auto vertices = [&] {
        ImGui::NewFrame();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        player::draw_dev_console(dl, c, 640, 360, 1.0f, 0.0);
        const int n = dl->VtxBuffer.Size;
        ImGui::EndFrame();
        return n;
    };
    const int empty = vertices();
    c.print("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xD0\xBC\xD0\xB8\xD1\x80"); // "Привет мир": one image quad
    const int shaped = vertices();
    CHECK(shaped == empty + 4);
    CHECK(vertices() == shaped); // cached: same quad next frame
    c.clear();
    c.print("Privet mir"); // ASCII keeps Dear ImGui's font, one quad per glyph
    CHECK(vertices() >= empty + 4 * 9);
    ImGui::DestroyContext(ctx);
}
