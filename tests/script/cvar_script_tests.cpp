// SPDX-License-Identifier: Apache-2.0
// The `cvar` script API (ADR-0513): reading, setting, declaring and listing console variables.
#include "gamut/core/cvar.hpp"
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <ostream>
#include <string>

using namespace gamut;

namespace {

std::unique_ptr<script::ScriptHost> host_with(cvar::Registry& reg) {
    script::HostOptions o;
    o.cvars = &reg;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

json::Value eval(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src, nullptr);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    return *r;
}

} // namespace

TEST_CASE("script: cvar.get and cvar.set read and change typed variables") {
    cvar::Registry reg;
    REQUIRE(reg.add_float("game.time_scale", 1.0, "speed", 0.0, 10.0).ok());
    REQUIRE(reg.add_string("r.quality", "high", "tier", {"low", "medium", "high", "ultra"}).ok());
    REQUIRE(reg.add_bool("r.vsync", true, "vsync").ok());
    REQUIRE(reg.add_int("net.rate", 30, "rate", 1, 60, cvar::ReadOnly).ok());
    auto h = host_with(reg);
    CHECK(eval(*h, "return cvar.get('game.time_scale')").as_float() == doctest::Approx(1.0));
    CHECK(eval(*h, "return cvar.get('r.quality')").as_string_or("") == "high");
    CHECK(eval(*h, "return cvar.get('r.vsync') == true").as_bool(false));
    CHECK(eval(*h, "return cvar.get('nope') == nil").as_bool(false));

    CHECK(eval(*h, "return cvar.set('game.time_scale', 0.5)").as_bool(false));
    CHECK(reg.find("game.time_scale")->get_float() == doctest::Approx(0.5f));
    CHECK(eval(*h, "cvar.set('game.time_scale', 99); return cvar.get('game.time_scale')").as_float() ==
          doctest::Approx(10.0)); // clamped
    CHECK(eval(*h, "return cvar.set('r.vsync', false)").as_bool(false));
    CHECK_FALSE(reg.find("r.vsync")->get_bool());
    CHECK(eval(*h, "return cvar.set('r.quality', 'low')").as_bool(false));
    CHECK(reg.find("r.quality")->get_string() == "low");

    // Failures return nil and a message instead of raising.
    CHECK(eval(*h, "local ok, e = cvar.set('r.quality', 'potato'); return ok == nil and type(e) == 'string'").as_bool(false));
    CHECK(eval(*h, "local ok, e = cvar.set('net.rate', 5); return ok == nil and e:find('read') ~= nil").as_bool(false));
    CHECK(reg.find("net.rate")->get_int() == 30);
    CHECK(eval(*h, "local ok = cvar.set('missing', 1); return ok == nil").as_bool(false));
    CHECK_FALSE(h->eval("cvar.set('r.vsync', {})", nullptr).ok()); // a table is a script error
}

TEST_CASE("script: cvar.add declares game variables that keep earlier overrides") {
    cvar::Registry reg;
    auto h = host_with(reg);
    CHECK(eval(*h, "return cvar.add('g.enemy_speed', 3, 'enemy speed', {min = 0, max = 8})").as_float() == doctest::Approx(3.0));
    REQUIRE(reg.find("g.enemy_speed"));
    CHECK(reg.find("g.enemy_speed")->type() == cvar::Type::Float);
    CHECK(reg.find("g.enemy_speed")->help() == "enemy speed");
    CHECK(eval(*h, "cvar.set('g.enemy_speed', 20); return cvar.get('g.enemy_speed')").as_float() == doctest::Approx(8.0));
    CHECK(eval(*h, "return cvar.add('g.god', false)").as_bool(true) == false);
    CHECK(eval(*h, "return cvar.add('g.mode', 'easy', 'mode', {choices = {'easy', 'hard'}, saved = true})").as_string_or("") == "easy");
    CHECK((reg.find("g.mode")->flags() & cvar::Saved) != 0);
    CHECK_FALSE(reg.set("g.mode", "medium").ok());

    // A value given on the command line before the script declared the variable wins: the
    // var exists already, and add returns its current value.
    REQUIRE(reg.add_float("g.gravity", 9.8, "", 0, 100).ok());
    REQUIRE(reg.set("g.gravity", "4").ok());
    CHECK(eval(*h, "return cvar.add('g.gravity', 9.8)").as_float() == doctest::Approx(4.0));
    // A type clash is reported, not raised.
    CHECK(eval(*h, "local v, e = cvar.add('g.gravity', 'x'); return v == nil and type(e) == 'string'").as_bool(false));
}

TEST_CASE("script: cvar.exec runs console lines and cvar.list describes the registry") {
    cvar::Registry reg;
    REQUIRE(reg.add_float("game.time_scale", 1.0, "game speed", 0.0, 10.0).ok());
    int quits = 0;
    REQUIRE(reg.add_command("quit", "end the game", [&](std::span<const std::string>) -> Result<std::string> {
                   ++quits;
                   return std::string("bye");
               }).ok());
    auto h = host_with(reg);
    CHECK(eval(*h, "return cvar.exec('game.time_scale 2')").is_string());
    CHECK(reg.find("game.time_scale")->get_float() == doctest::Approx(2.0f));
    CHECK(eval(*h, "return cvar.exec('quit')").as_string_or("") == "bye");
    CHECK(quits == 1);
    CHECK(eval(*h, "local v, e = cvar.exec('no_such_thing'); return v == nil and type(e) == 'string'").as_bool(false));
    CHECK(eval(*h, R"(
        local found = {}
        for _, e in ipairs(cvar.list()) do found[e.name] = e end
        return found['game.time_scale'].value == 2 and found['game.time_scale'].help == 'game speed'
           and found['quit'] ~= nil and found['quit'].value == nil
    )").as_bool(false));
    CHECK(eval(*h, "local l = cvar.list('game.'); return #l == 1 and l[1].name == 'game.time_scale'").as_bool(false));
}

TEST_CASE("script: cvar uses the process-wide registry when the host names none") {
    auto& g = cvar::global();
    REQUIRE(g.add_int("test.script_global", 7, "", 0, 100).ok());
    auto h = script::ScriptHost::create({});
    REQUIRE(h.ok());
    auto r = (*h)->eval("return cvar.get('test.script_global')", nullptr);
    REQUIRE(r.ok());
    CHECK(r->as_float() == doctest::Approx(7.0));
    g.remove("test.script_global");
}
