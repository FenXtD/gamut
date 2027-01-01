// SPDX-License-Identifier: Apache-2.0
// Studio's code loop (ADR-0504): code-editor commands, file:line parsing, the New Script
// template and detached launches. GPU-free; the Studio actions are in studio_ux_tests.cpp.
#include "gamut/editor/code_editor.hpp"
#include "gamut/core/process.hpp"

#include "doctest.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <thread>

using namespace gamut;
using namespace gamut::editor;
namespace sfs = std::filesystem;

TEST_CASE("code editor: file:line locations in compiler and runtime messages") {
    SourceLocation loc;
    REQUIRE(parse_source_location("scripts/player.luau:12: attempt to index nil with 'x'", loc));
    CHECK(loc.file == "scripts/player.luau");
    CHECK(loc.line == 12);
    CHECK(loc.column == 0);
    REQUIRE(parse_source_location("error: [script] ai/sentry.luau:7:15: Expected ')'", loc));
    CHECK(loc.file == "ai/sentry.luau");
    CHECK(loc.line == 7);
    CHECK(loc.column == 15);
    REQUIRE(parse_source_location("C:/games/demo/assets/hud.lua:3: oops", loc));
    CHECK(loc.file == "C:/games/demo/assets/hud.lua");
    CHECK(loc.line == 3);
    CHECK_FALSE(parse_source_location("saved at 12:30", loc));
    CHECK_FALSE(parse_source_location("player.luau failed to load", loc));
    CHECK_FALSE(parse_source_location("player.luau:x", loc));
    CHECK_FALSE(parse_source_location(".luau:3", loc));
}

TEST_CASE("code editor: command lines and the editor found on PATH") {
    auto w = split_command_line(R"(  "C:/Program Files/Editor/ed.exe" --goto "{file}:{line}"  -n )");
    REQUIRE(w);
    REQUIRE(w->size() == 4);
    CHECK((*w)[0] == "C:/Program Files/Editor/ed.exe");
    CHECK((*w)[2] == "{file}:{line}");
    CHECK_FALSE(split_command_line("code \"unterminated").ok());

    const auto none = [](std::string_view) { return false; };
    const auto only = [](std::string_view want) { return [want](std::string_view n) { return n == want; }; };
    auto a = code_editor_argv("", "/p", "/p/assets/a.luau", 4, 2, only("code"));
    REQUIRE(a);
    CHECK(*a == std::vector<std::string>{"code", "/p", "-g", "/p/assets/a.luau:4:2"});
    a = code_editor_argv("", "/p", "/p/a.luau", 0, 0, only("subl"));
    REQUIRE(a);
    CHECK(*a == std::vector<std::string>{"subl", "/p", "/p/a.luau:1:1"}); // no line: the top
    a = code_editor_argv("   ", "/p", "/p/a.luau", 3, 0, none);
    REQUIRE(a);
    CHECK(a->empty()); // nothing installed: the system handler
    a = code_editor_argv("kate", "/p", "/p/my file.luau", 3, 0, none);
    REQUIRE(a);
    CHECK(*a == std::vector<std::string>{"kate", "/p/my file.luau"}); // {file} appended, spaces kept in one word
    a = code_editor_argv("nvim-qt +{line} {file}", "/p", "/p/a.luau", 9, 0, none);
    REQUIRE(a);
    CHECK(*a == std::vector<std::string>{"nvim-qt", "+9", "/p/a.luau"});
}

TEST_CASE("code editor: script class names and the New Script template") {
    CHECK(script_class_name("my enemy-ai") == "MyEnemyAi");
    CHECK(script_class_name("NewBehaviour2") == "NewBehaviour2");
    CHECK(script_class_name("3d_door") == "Script3dDoor");
    CHECK(script_class_name("---") == "Script");
    const std::string t = script_template("Door");
    CHECK(t.find("local Door = {}") != std::string::npos);
    CHECK(t.find("function Door:start()") != std::string::npos);
    CHECK(t.find("function Door:update(dt)") != std::string::npos);
    CHECK(t.find("return Door") != std::string::npos);
}

#if !defined(_WIN32)
TEST_CASE("code editor: launch_detached starts a program that outlives the call") {
    const sfs::path dir = sfs::temp_directory_path() / "gamut_detached_test";
    sfs::remove_all(dir);
    sfs::create_directories(dir);
    process::LaunchOptions o;
    o.args = {"sh", "-c", "sleep 0.2; echo done > out.txt"};
    o.working_directory = dir.string();
    REQUIRE(process::launch_detached(o).ok()); // returns at once, before the program finishes
    CHECK_FALSE(sfs::exists(dir / "out.txt"));
    for (int i = 0; i < 100 && !sfs::exists(dir / "out.txt"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(sfs::exists(dir / "out.txt"));
    o.args = {"gamut-no-such-program-xyz"};
    CHECK_FALSE(process::launch_detached(o).ok());
    sfs::remove_all(dir);
}
#endif
