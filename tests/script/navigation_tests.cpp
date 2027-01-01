// SPDX-License-Identifier: Apache-2.0
// Script symbol navigation (ADR-1149): go to definition, references and rename in one script.
#include "gamut/script/analysis.hpp"

#include <doctest.h>

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;
using namespace gamut::script;

namespace {

constexpr std::string_view kSource = R"(local speed = 4
local Player = {}

local function clamp_speed(v)
    return math.min(v, speed)
end

function Player:update(dt)
    local speed = clamp_speed(dt * 2) -- shadows the outer speed
    self.entity.position = self.entity.position + speed
end

function spawn_enemy()
    Player:update(0)
    print(speed)
end

local util = require("./util")
spawn_enemy()
)";

} // namespace

TEST_CASE("script navigation: locals resolve to their declaration and respect shadowing") {
    // `speed` on line 5 (inside clamp_speed) is the outer local from line 1.
    SymbolInfo s = symbol_at(kSource, 5, 24);
    CHECK(s.name == "speed");
    CHECK(s.scope == SymbolScope::Local);
    REQUIRE(s.definition);
    CHECK(*s.definition == SourceRange{1, 7, 12});
    // Line 1, line 5 and line 15 use it; the shadowing local on lines 9-10 is a different symbol.
    REQUIRE(s.references.size() == 3);
    CHECK(s.references[1] == SourceRange{5, 24, 29});
    CHECK(s.references[2].line == 15);

    SymbolInfo inner = symbol_at(kSource, 10, 52);
    CHECK(inner.name == "speed");
    REQUIRE(inner.definition);
    CHECK(inner.definition->line == 9);
    CHECK(inner.references.size() == 2);

    // A caret just past the end of a name still finds it; parameters are locals too.
    SymbolInfo v = symbol_at(kSource, 4, 29);
    CHECK(v.name == "v");
    CHECK(v.references.size() == 2);
    SymbolInfo fn = symbol_at(kSource, 9, 19);
    CHECK(fn.name == "clamp_speed");
    REQUIRE(fn.definition);
    CHECK(fn.definition->line == 4);
}

TEST_CASE("script navigation: globals, members and require") {
    SymbolInfo g = symbol_at(kSource, 19, 3);
    CHECK(g.scope == SymbolScope::Global);
    CHECK(g.name == "spawn_enemy");
    REQUIRE(g.definition);
    CHECK(g.definition->line == 13);
    CHECK(g.references.size() == 2);

    SymbolInfo m = symbol_at(kSource, 14, 13);
    CHECK(m.scope == SymbolScope::Member);
    CHECK(m.name == "update");
    REQUIRE(m.definition);
    CHECK(*m.definition == SourceRange{8, 17, 23});

    SymbolInfo engine = symbol_at(kSource, 15, 6);
    CHECK(engine.name == "print");
    CHECK_FALSE(engine.definition); // an engine global

    SymbolInfo req = symbol_at(kSource, 18, 25);
    CHECK(req.require_path == "./util");

    CHECK(symbol_at(kSource, 9, 40).scope == SymbolScope::None); // in a comment
    CHECK(symbol_at(kSource, 99, 1).scope == SymbolScope::None);
    CHECK(symbol_at("local x = (", 1, 7).name == "x"); // syntax errors still navigable
}

TEST_CASE("script navigation: rename changes one symbol and refuses unsafe renames") {
    auto r = rename_symbol(kSource, 1, 8, "max_speed");
    REQUIRE(r.ok());
    CHECK(r->find("local max_speed = 4") != std::string::npos);
    CHECK(r->find("math.min(v, max_speed)") != std::string::npos);
    CHECK(r->find("print(max_speed)") != std::string::npos);
    CHECK(r->find("local speed = clamp_speed") != std::string::npos); // the shadowing local stays
    CHECK(r->find("position + speed") != std::string::npos);

    auto g = rename_symbol(kSource, 13, 12, "spawn_boss");
    REQUIRE(g.ok());
    CHECK(g->find("function spawn_boss()") != std::string::npos);
    CHECK(g->find("\nspawn_boss()") != std::string::npos);

    CHECK(rename_symbol(kSource, 1, 8, "end").error().code == ErrorCode::InvalidArgument);
    CHECK(rename_symbol(kSource, 1, 8, "2fast").error().code == ErrorCode::InvalidArgument);
    CHECK(rename_symbol(kSource, 14, 13, "tick").error().code == ErrorCode::Unsupported);  // member
    CHECK(rename_symbol(kSource, 15, 6, "say").error().code == ErrorCode::Unsupported);    // engine global
    CHECK(rename_symbol(kSource, 9, 40, "x").error().code == ErrorCode::NotFound);         // comment
    CHECK(*rename_symbol(kSource, 1, 8, "speed") == kSource);
}
