// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/cvar.hpp"

#include <doctest.h>

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;

TEST_CASE("cvar: typed variables parse, clamp and refuse bad values") {
    cvar::Registry r;
    REQUIRE(r.add_bool("r.vsync", true, "Wait for the display").ok());
    REQUIRE(r.add_int("r.shadow_size", 2048, "Shadow map size", 256, 8192).ok());
    REQUIRE(r.add_float("game.time_scale", 1.0, "Game speed", 0.0, 10.0).ok());
    REQUIRE(r.add_string("r.quality", "high", "Quality tier", {"low", "medium", "high", "ultra"}).ok());

    CHECK(r.set("r.vsync", "off").ok());
    CHECK_FALSE(r.find("r.vsync")->get_bool());
    CHECK(r.set("r.vsync", "ON").ok());
    CHECK(r.find("r.vsync")->get_bool());
    CHECK_FALSE(r.set("r.vsync", "maybe").ok());

    CHECK(r.set("r.shadow_size", "99999").ok()); // clamped
    CHECK(r.find("r.shadow_size")->get_int() == 8192);
    CHECK(r.set("r.shadow_size", "1000.6").ok()); // ints round
    CHECK(r.find("r.shadow_size")->get_int() == 1001);
    CHECK_FALSE(r.set("r.shadow_size", "big").ok());
    CHECK_FALSE(r.set("r.shadow_size", "12abc").ok());

    CHECK(r.set("game.time_scale", "0.25").ok());
    CHECK(r.find("game.time_scale")->get_float() == doctest::Approx(0.25f));
    CHECK_FALSE(r.set("game.time_scale", "nan").ok());

    CHECK(r.set("r.quality", "ULTRA").ok()); // case-insensitive, stored as listed
    CHECK(r.find("r.quality")->get_string() == "ultra");
    const auto bad = r.set("r.quality", "insane");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("low, medium, high, ultra") != std::string::npos);

    CHECK_FALSE(r.set("no.such", "1").ok());
    // Registering again returns the same var and keeps its value; another type is refused.
    auto again = r.add_float("game.time_scale", 5.0, "x", 0, 10);
    REQUIRE(again.ok());
    CHECK(again.value()->get_float() == doctest::Approx(0.25f));
    CHECK_FALSE(r.add_bool("game.time_scale", true, "x").ok());
    CHECK_FALSE(r.add_bool("bad name", true, "x").ok());
}

TEST_CASE("cvar: console lines show, set, reset, toggle and run commands") {
    cvar::Registry r;
    REQUIRE(r.add_bool("debug.physics", false, "Draw colliders").ok());
    REQUIRE(r.add_string("player.name", "Ada", "Shown above the player").ok());
    REQUIRE(r.add_int("build", 7, "Build number", 0, 100, cvar::ReadOnly).ok());
    int calls = 0;
    std::string last;
    REQUIRE(r.add_command("echo", "Prints its arguments", [&](std::span<const std::string> args) -> Result<std::string> {
        ++calls;
        std::string out;
        for (const auto& a : args) out += (out.empty() ? "" : "|") + a;
        last = out;
        return out;
    }).ok());
    CHECK_FALSE(r.add_command("debug.physics", "clash", [](std::span<const std::string>) -> Result<std::string> { return std::string{}; }).ok());
    int changes = 0;
    CHECK(r.on_change("debug.physics", [&](const cvar::Var& v) { changes += v.get_bool() ? 1 : 0; }));

    auto shown = r.execute("debug.physics");
    REQUIRE(shown.ok());
    CHECK(shown.value().find("debug.physics = false") == 0);
    CHECK(r.execute("debug.physics 1").value() == "debug.physics = true");
    CHECK(changes == 1);
    CHECK(r.execute("debug.physics 1").ok()); // same value: no callback
    CHECK(changes == 1);
    CHECK(r.execute("toggle debug.physics").value() == "debug.physics = false");
    CHECK(r.execute("reset debug.physics").ok());

    CHECK(r.execute("player.name \"Grace Hopper\"").value() == "player.name = Grace Hopper");
    CHECK(r.execute("player.name Alan Turing").value() == "player.name = Alan Turing"); // rest of the line
    CHECK(r.execute("reset player.name").value() == "player.name = Ada");

    CHECK_FALSE(r.execute("build 9").ok()); // read-only from the console
    CHECK(r.set("build", "9", true).ok());  // code may still set it
    CHECK(r.find("build")->get_int() == 9);

    CHECK(r.execute("echo a \"b c\" d; echo x").value() == "a|b c|d\nx");
    CHECK(calls == 2);
    CHECK(r.execute("echo \"semi;colon\"").value() == "semi;colon");
    const auto unknown = r.execute("debug.phys 1");
    REQUIRE_FALSE(unknown.ok());
    CHECK(unknown.error().message.find("did you mean debug.physics") != std::string::npos);
    CHECK(r.execute("   ").value().empty());

    const auto help = r.execute("help debug");
    REQUIRE(help.ok());
    CHECK(help.value().find("debug.physics = false") != std::string::npos);
    CHECK(r.execute("find colliders").value().find("debug.physics") != std::string::npos);
    const auto names = r.complete("de");
    REQUIRE(names.size() == 1);
    CHECK(names[0] == "debug.physics");
    CHECK(r.complete("").size() == 4 + 4); // 3 vars + 1 command + 4 built-ins
}

TEST_CASE("cvar: saved variables round-trip; +set applies command-line values") {
    cvar::Registry r;
    REQUIRE(r.add_float("audio.volume", 0.8, "Master volume", 0, 1, cvar::Saved).ok());
    REQUIRE(r.add_bool("hud.fps", false, "Show frame rate", cvar::Saved).ok());
    REQUIRE(r.add_bool("cheat.god", false, "Invulnerable").ok());
    CHECK(r.save_saved().as_object().empty()); // defaults are not written
    REQUIRE(r.set("audio.volume", "0.5").ok());
    REQUIRE(r.set("hud.fps", "true").ok());
    REQUIRE(r.set("cheat.god", "true").ok());
    const json::Value saved = r.save_saved();
    CHECK(saved.as_object().size() == 2); // not the unsaved cheat

    cvar::Registry fresh;
    REQUIRE(fresh.add_float("audio.volume", 0.8, "Master volume", 0, 1, cvar::Saved).ok());
    REQUIRE(fresh.add_bool("hud.fps", false, "Show frame rate", cvar::Saved).ok());
    json::Value with_junk = saved;
    with_junk.set("gone.var", "1");
    const auto problems = fresh.load(with_junk);
    CHECK(problems.size() == 1);
    CHECK(fresh.find("audio.volume")->get_float() == doctest::Approx(0.5f));
    CHECK(fresh.find("hud.fps")->get_bool());

    const std::vector<std::string> args = {"--project", "x", "+set", "audio.volume", "0.25", "+set", "nope", "1", "+set", "hud.fps"};
    const auto p = fresh.apply_args(args);
    CHECK(fresh.find("audio.volume")->get_float() == doctest::Approx(0.25f));
    CHECK(p.size() == 1); // the incomplete +set; the unknown name waits to be registered
    CHECK(fresh.pending() == std::vector<std::string>{"nope"});
    // Registering it later picks the launch value up (a game declares its tunables after launch).
    REQUIRE(fresh.add_int("nope", 0, "", 0, 10).ok());
    CHECK(fresh.find("nope")->get_int() == 1);
    CHECK_FALSE(fresh.find("nope")->is_default());
    CHECK(fresh.pending().empty());
    // An invalid pending value leaves the default.
    (void)fresh.apply_args(std::vector<std::string>{"+set", "later.mode", "potato"});
    REQUIRE(fresh.add_string("later.mode", "easy", "", {"easy", "hard"}).ok());
    CHECK(fresh.find("later.mode")->get_string() == "easy");
    // A bad name is reported, not kept.
    CHECK(fresh.apply_args(std::vector<std::string>{"+set", "bad;name", "1"}).size() == 1);
    CHECK(fresh.pending().empty());
    CHECK(cvar::split_words(R"(a "b \"c\"" d)") == std::vector<std::string>{"a", "b \"c\"", "d"});
    CHECK(&cvar::global() == &cvar::global());
}
