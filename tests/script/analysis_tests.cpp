// SPDX-License-Identifier: Apache-2.0
// Script analysis for the Studio Script Editor (ADR-0978): every syntax error with its line,
// Gamut-aware warnings, the outline and completions, against the live script API.
#include "gamut/project/project.hpp"
#include "gamut/script/analysis.hpp"
#include "gamut/script/api.hpp"

#include "doctest.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <ostream>

using namespace gamut;
using script::analyze_script;
using script::complete_script;
using script::DiagnosticSeverity;

namespace {
const std::set<std::string>& live_api() {
    static const std::set<std::string> api = [] {
        auto doc = script::describe_api();
        REQUIRE(doc);
        auto symbols = script::api_symbols(*doc);
        REQUIRE(symbols);
        return *symbols;
    }();
    return api;
}

bool has_message(const script::ScriptAnalysis& a, std::string_view needle, int line = 0) {
    return std::ranges::any_of(a.diagnostics, [&](const script::ScriptDiagnostic& d) {
        return d.message.find(needle) != std::string::npos && (line == 0 || d.line == line);
    });
}

bool offers(const std::vector<script::Completion>& c, std::string_view text) {
    return std::ranges::any_of(c, [&](const script::Completion& x) { return x.text == text; });
}

constexpr std::string_view kGood = R"lua(local Player = {}
Player.speed = 2

local function clamp01(x)
    return math.clamp(x, 0, 1)
end

function Player:start()
    self.hits = 0
end

function Player:update(dt)
    local e = scene.find("Enemy")
    if e then
        self.entity.position = e.position
    end
    print(clamp01(dt * Player.speed))
end

return Player
)lua";
} // namespace

TEST_CASE("a clean behaviour has no diagnostics and a full outline") {
    const auto a = analyze_script(kGood, live_api());
    for (const auto& d : a.diagnostics) MESSAGE(d.line, ": ", d.message);
    CHECK(a.diagnostics.empty());
    std::vector<std::string> names;
    for (const auto& s : a.symbols) names.push_back(s.name);
    CHECK(names == std::vector<std::string>{"Player.speed", "clamp01", "Player:start", "Player:update"});
    CHECK(a.symbols[1].line == 4);
    CHECK(a.symbols[3].function);
    CHECK_FALSE(a.symbols[0].function);
}

TEST_CASE("every syntax error is reported with its line, not only the first") {
    const std::string src = "local a = = 1\nlocal ok = 2\nfunction f(\n  print(ok)\nend\nlocal b = )\n";
    const auto a = analyze_script(src, live_api());
    REQUIRE(a.error_count() >= 2);
    CHECK(a.diagnostics.front().line == 1);
    CHECK(a.diagnostics.front().severity == DiagnosticSeverity::Error);
    CHECK(std::ranges::any_of(a.diagnostics, [](const auto& d) { return d.line >= 3; }));
    // A broken file still lists what it can and makes no lint noise.
    CHECK(a.warning_count() == 0);
}

TEST_CASE("misspelt globals, API members and callbacks are warnings with suggestions") {
    const std::string src = R"lua(local T = {}
function T:updtae(dt)
    pritn("hi")
    local e = scene.fnd("Enemy")
    local r = math.sqr(4)
    return e, r
end
return T
)lua";
    const auto a = analyze_script(src, live_api());
    for (const auto& d : a.diagnostics) MESSAGE(d.line, ": ", d.message);
    CHECK(a.error_count() == 0);
    CHECK(has_message(a, "did you mean 'update'", 2));
    CHECK(has_message(a, "did you mean 'print'", 3));
    CHECK(has_message(a, "did you mean scene.find", 4));
    CHECK(has_message(a, "did you mean math.sqrt", 5));
    const auto it = std::ranges::find_if(a.diagnostics, [](const auto& d) { return d.line == 4; });
    REQUIRE(it != a.diagnostics.end());
    CHECK(it->column == 21); // points at "fnd"
}

TEST_CASE("unused locals warn unless prefixed with an underscore; script globals are known") {
    const std::string src = "local unused = 1\nlocal _kept = 2\nCounter = 0\nCounter = Counter + 1\n";
    const auto a = analyze_script(src, live_api());
    CHECK(has_message(a, "'unused' is never used", 1));
    CHECK_FALSE(has_message(a, "_kept"));
    CHECK_FALSE(has_message(a, "Counter"));
    // Without an API only syntax and unused locals are checked.
    const auto b = analyze_script("pritn(1)\n", {});
    CHECK(b.diagnostics.empty());
}

TEST_CASE("completions follow the context of the caret") {
    const auto& api = live_api();
    const auto lib = complete_script(kGood, "    local e = scene.fi", api);
    CHECK(offers(lib, "find"));
    CHECK_FALSE(offers(lib, "function"));
    CHECK(std::ranges::all_of(lib, [](const auto& c) { return c.text.starts_with("fi") || c.text.starts_with("Fi"); }));

    const auto math = complete_script(kGood, "x = math.sq", api);
    CHECK(offers(math, "sqrt"));

    const auto method = complete_script(kGood, "self.entity:", api);
    CHECK(!method.empty());
    CHECK(std::ranges::any_of(method, [](const auto& c) { return c.kind == script::CompletionKind::Method; }));

    const auto cb = complete_script(kGood, "function Player:fix", api);
    CHECK(offers(cb, "fixed_update"));

    const auto word = complete_script(kGood, "    cla", api);
    CHECK(offers(word, "clamp01"));
    const auto kw = complete_script(kGood, "    ret", api);
    CHECK(offers(kw, "return"));
    const auto prop = complete_script(kGood, "self.entity.pos", api);
    CHECK(offers(prop, "position"));

    CHECK(complete_script(kGood, "-- scene.fi", api).empty());
    CHECK(complete_script(kGood, "print(\"scene.fi", api).empty());
    CHECK(complete_script(kGood, "x = 12", api).empty());
}

TEST_CASE("edit distance is capped and case-insensitive") {
    CHECK(script::edit_distance("update", "updtae") == 1); // a swap of neighbours
    CHECK(script::edit_distance("update", "upd") == 3);
    CHECK(script::edit_distance("Print", "print") == 0);
    CHECK(script::edit_distance("a", "abcdefgh", 3) == 4);
}

TEST_CASE("the template and editor scripts analyse without errors or false warnings") {
    namespace sfs = std::filesystem;
    int files = 0;
    const auto check = [&](const std::string& name, const std::string& text) {
        const auto a = analyze_script(text, live_api());
        for (const auto& d : a.diagnostics) MESSAGE(name, ":", d.line, ": ", d.message);
        CHECK(a.diagnostics.empty());
        ++files;
    };
    // The scripts every project template writes (the demo games live in gamut-demo-projects, ADR-1435).
    for (const project::TemplateInfo& t : project::all_templates())
        for (const project::TemplateFile& f : project::template_files(t.id))
            if (sfs::path(f.path).extension() == ".luau") check(t.id + "/" + f.path, f.content);
    const sfs::path root = sfs::path(GAMUT_SOURCE_DIR) / "editor/assets";
    std::error_code ec;
    if (sfs::exists(root, ec))
        for (const auto& entry : sfs::recursive_directory_iterator(root, ec)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".luau") continue;
            std::ifstream in(entry.path(), std::ios::binary);
            check(entry.path().filename().string(),
                  std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
        }
    CHECK(files > 5);
}
