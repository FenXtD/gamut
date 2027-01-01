// SPDX-License-Identifier: Apache-2.0
// Hover documentation and signature help from the embedded script reference (ADR-1150).
#include "gamut/script/analysis.hpp"
#include "gamut/script/api.hpp"

#include <doctest.h>

#include <ostream>
#include <string>

using namespace gamut::script;

TEST_CASE("the embedded script reference documents the engine API") {
    CHECK(script_reference_markdown().starts_with("# Luau script reference"));
    REQUIRE(api_docs().size() > 100);
    const ApiDoc* find = find_api_doc("scene.find");
    REQUIRE(find != nullptr);
    CHECK(find->signature == "scene.find(name) -> Entity?");
    CHECK(find->text.find("first entity") != std::string::npos);
    CHECK(find_api_doc("entity:get") != nullptr);
    CHECK(find_api_doc("entity.position") != nullptr);
    CHECK(find_api_doc("M:update") != nullptr);
    CHECK(find_api_doc("require") != nullptr);
    CHECK(find_api_doc("scene.nope") == nullptr);
    // Nothing of the test harness leaks into the game API.
    for (const ApiDoc& d : api_docs()) {
        CHECK_FALSE(d.symbol.starts_with("T."));
        CHECK_FALSE(d.symbol.starts_with("t:"));
    }
}

TEST_CASE("hover resolves libraries, Entity members and callbacks") {
    const std::string line = "local e = scene.find(\"Player\")";
    const ApiDoc* d = api_doc_at(line, static_cast<int>(line.find("find")) + 2);
    REQUIRE(d != nullptr);
    CHECK(d->symbol == "scene.find");
    // A caret just past the name still counts; on the library itself there is no entry.
    CHECK(api_doc_at(line, static_cast<int>(line.find("find")) + 5) == d);
    CHECK(api_doc_at(line, static_cast<int>(line.find("scene")) + 1) == nullptr);
    // Inside the string literal nothing resolves.
    CHECK(api_doc_at(line, static_cast<int>(line.find("Player")) + 2) == nullptr);

    const std::string method = "    local light = self.entity:get(\"Light\")";
    const ApiDoc* get = api_doc_at(method, static_cast<int>(method.find("get")) + 1);
    REQUIRE(get != nullptr);
    CHECK(get->symbol == "entity:get");
    const std::string prop = "    self.entity.position = vector.create(0, 1, 0)";
    const ApiDoc* pos = api_doc_at(prop, static_cast<int>(prop.find("position")) + 1);
    REQUIRE(pos != nullptr);
    CHECK(pos->symbol == "entity.position");
    const std::string callback = "function M:update(dt)";
    const ApiDoc* upd = api_doc_at(callback, static_cast<int>(callback.find("update")) + 1);
    REQUIRE(upd != nullptr);
    CHECK(upd->symbol == "M:update");
    const std::string req = "local util = require(\"scripts/util\")";
    const ApiDoc* r = api_doc_at(req, static_cast<int>(req.find("require")) + 1);
    REQUIRE(r != nullptr);
    CHECK(r->symbol == "require");
    // A library member that does not exist is not mistaken for an Entity property.
    const std::string bad = "scene.position";
    CHECK(api_doc_at(bad, static_cast<int>(bad.find("position")) + 1) == nullptr);
    // Comments do not resolve.
    const std::string comment = "-- scene.find is slow";
    CHECK(api_doc_at(comment, static_cast<int>(comment.find("find")) + 1) == nullptr);
    CHECK(api_doc_at("", 1) == nullptr);
    CHECK(api_doc_at("x", 0) == nullptr);
    CHECK(api_doc_at("x", 99) == nullptr);
}

TEST_CASE("signature help tracks the call and the active argument") {
    const std::string line = "scene.spawn(\"Enemy\", ";
    SignatureHelp h = signature_help_at(line, static_cast<int>(line.size()) + 1);
    REQUIRE(h.doc != nullptr);
    CHECK(h.doc->symbol == "scene.spawn");
    CHECK(h.argument == 1);
    CHECK(h.parameter == "parent");
    h = signature_help_at(line, static_cast<int>(line.find('(')) + 2);
    REQUIRE(h.doc != nullptr);
    CHECK(h.argument == 0);
    CHECK(h.parameter == "name");
    // Commas inside a table or string argument do not advance the argument.
    const std::string table = "self.entity:set(\"Light\", {a = 1, b = \"x, y\", ";
    h = signature_help_at(table, static_cast<int>(table.size()) + 1);
    REQUIRE(h.doc != nullptr);
    CHECK(h.doc->symbol == "entity:set");
    CHECK(h.argument == 1);
    CHECK(h.parameter == "fields");
    // The innermost engine call wins; closed calls end their help.
    const std::string nested = "self.entity:set(\"Light\", scene.find(";
    h = signature_help_at(nested, static_cast<int>(nested.size()) + 1);
    REQUIRE(h.doc != nullptr);
    CHECK(h.doc->symbol == "scene.find");
    const std::string closed = "scene.find(\"a\") ";
    CHECK(signature_help_at(closed, static_cast<int>(closed.size()) + 1).doc == nullptr);
    const std::string user = "my_function(1, ";
    CHECK(signature_help_at(user, static_cast<int>(user.size()) + 1).doc == nullptr);
    CHECK(signature_help_at("(1 + 2", 7).doc == nullptr);
    CHECK(signature_help_at("-- scene.find(", 15).doc == nullptr);
}

TEST_CASE("every symbol of the live API has hover documentation") {
    // The same mapping check_docs applies to the newest snapshot, here against describe_api().
    auto api = describe_api();
    REQUIRE(api);
    auto symbols = api_symbols(*api);
    REQUIRE(symbols);
    const gamut::json::Value& globals = (*api)["globals"];
    int checked = 0;
    for (const std::string& s : *symbols) {
        std::string key;
        if (s.ends_with("=")) continue;
        if (s.starts_with("Entity")) {
            key = "entity" + s.substr(6);
        } else if (s.starts_with("Bridge")) {
            key = "bridge" + s.substr(6);
        } else if (s.starts_with("callback:")) {
            key = "M:" + s.substr(9);
        } else if (const std::size_t sep = s.find_first_of(".:"); sep != std::string::npos) {
            if (globals.find(s.substr(0, sep)) == nullptr) continue; // another type
            key = s;
        } else if (const gamut::json::Value* g = globals.find(s); g != nullptr && !g->is_object()) {
            key = s;
        } else {
            continue; // a library table
        }
        INFO(key);
        CHECK(find_api_doc(key) != nullptr);
        ++checked;
    }
    CHECK(checked > 100);
}
