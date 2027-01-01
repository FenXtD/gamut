// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameui/localization_exchange.hpp"

#include "doctest.h"

#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::gameui;

namespace {
StringTable table(std::string_view json) {
    auto t = StringTable::parse(json);
    REQUIRE(t);
    return std::move(*t);
}
} // namespace

TEST_CASE("strings csv: export writes every key of every locale, quoted where needed (ADR-0566)") {
    const StringTable en = table(R"({"name":"English","strings":{"menu":{"start":"Start","quit":"Quit, now"},
        "coins":{"one":"{n} coin","other":"{n} coins"},"quote":"Say \"hi\"","multi":"a\nb"}})");
    const StringTable de = table(R"({"strings":{"menu":{"start":"Starten"},"empty":""}})");
    const StringsSheet sheet = sheet_from_tables({{"en", &en}, {"de", &de}});
    REQUIRE(sheet.locales.size() == 2);
    CHECK(sheet.keys.front() == "coins.one");
    const std::string csv = write_strings_csv(sheet);
    CHECK(csv.starts_with("\xEF\xBB\xBFkey,en,de\r\n"));
    CHECK(csv.find("menu.quit,\"Quit, now\",\r\n") != std::string::npos);
    CHECK(csv.find("menu.start,Start,Starten\r\n") != std::string::npos);
    CHECK(csv.find("quote,\"Say \"\"hi\"\"\",\r\n") != std::string::npos);
    CHECK(csv.find("multi,\"a\nb\",\r\n") != std::string::npos);
    CHECK(csv.find("empty,,\"\"\r\n") != std::string::npos); // an empty translation is not a missing one

    // Round trip: the parsed sheet equals the exported one.
    auto back = parse_strings_csv(csv);
    REQUIRE(back);
    CHECK(back->locales == sheet.locales);
    CHECK(back->keys == sheet.keys);
    CHECK(back->cells == sheet.cells);
}

TEST_CASE("strings csv: import detects separators and reports bad sheets by line") {
    auto semi = parse_strings_csv("key;en;fr\nhello;Hello;Bonjour\nbye;Bye;\n");
    REQUIRE(semi);
    CHECK(semi->locales == std::vector<std::string>{"en", "fr"});
    REQUIRE(semi->keys.size() == 2);
    CHECK(semi->cells[0][1] == std::optional<std::string>("Bonjour"));
    CHECK_FALSE(semi->cells[1][1].has_value());
    auto tab = parse_strings_csv("Key\tbn\r\nhello\t\xE0\xA6\xB9\xE0\xA7\x8D\xE0\xA6\xAF\xE0\xA6\xBE\xE0\xA6\xB2\xE0\xA7\x8B\r\n\r\n");
    REQUIRE(tab);
    CHECK(tab->keys == std::vector<std::string>{"hello"});
    // Spreadsheets add trailing empty columns and notes rows with no key.
    auto extra = parse_strings_csv("key,en\na,A,,\n,just a note\n");
    REQUIRE(extra);
    CHECK(extra->keys == std::vector<std::string>{"a"});

    auto err = [](std::string_view csv) {
        auto r = parse_strings_csv(csv);
        return r ? std::string() : r.error().message;
    };
    CHECK(err("id,en\n").find("line 1") != std::string::npos);
    CHECK(err("key,en,en\n").find("twice") != std::string::npos);
    CHECK(err("key,e n\n").find("locale code") != std::string::npos);
    CHECK(err("key,en\na,1\nb,2\na,3\n").find("line 4") != std::string::npos);
    CHECK(err("key,en\na,1,2\n").find("line 2") != std::string::npos);
    CHECK(err("key,en\na,\"open\n").find("not closed") != std::string::npos);
    CHECK(err("key,en\n.bad,x\n").find("not a valid key") != std::string::npos);
    CHECK_FALSE(err("").empty());
}

TEST_CASE("strings csv: applying a column adds and changes strings, never deletes, keeps layout") {
    const std::string doc = "{\n  \"name\": \"Deutsch\",\n  \"strings\": {\n    \"menu\": {\"start\": \"Start\", \"quit\": \"Ende\"}\n  }\n}\n";
    auto sheet = parse_strings_csv("key,de,en\nmenu.start,Starten,Start\nmenu.quit,,Quit\nmenu.options,Optionen,Options\n");
    REQUIRE(sheet);
    SheetImport rep;
    auto out = apply_strings_sheet(doc, *sheet, "de", rep);
    REQUIRE(out);
    CHECK(rep.added == 1);
    CHECK(rep.changed == 1);
    CHECK(rep.unchanged == 0);
    const StringTable t = table(*out);
    CHECK(*t.find("menu.start") == "Starten");
    CHECK(*t.find("menu.quit") == "Ende"); // empty cell: kept
    CHECK(*t.find("menu.options") == "Optionen");
    CHECK(t.display_name() == "Deutsch");

    // Importing again changes nothing and returns the document unchanged.
    auto again = apply_strings_sheet(*out, *sheet, "de", rep);
    REQUIRE(again);
    CHECK(*again == *out);
    CHECK(rep.unchanged == 2);
    CHECK(rep.added + rep.changed == 0);

    // A new locale starts from an empty table; a missing column is an error.
    auto fresh = apply_strings_sheet("", *sheet, "en", rep);
    REQUIRE(fresh);
    CHECK(rep.added == 3);
    CHECK(table(*fresh).size() == 3);
    CHECK_FALSE(apply_strings_sheet(doc, *sheet, "fr", rep));
    CHECK_FALSE(apply_strings_sheet("[1]", *sheet, "de", rep));
}

TEST_CASE("strings csv: batched edits match single edits") {
    const std::string doc = R"({"strings":{"a":"1","b":{"c":"2"}}})";
    const std::vector<std::pair<std::string, std::optional<std::string>>> edits{
        {"a", "x"}, {"b.c", std::nullopt}, {"d.e", "y"}};
    auto batched = set_table_strings(doc, edits);
    REQUIRE(batched);
    std::string single = doc;
    for (const auto& [k, v] : edits) {
        auto r = set_table_string(single, k, v);
        REQUIRE(r);
        single = *r;
    }
    CHECK(*batched == single);
    const std::vector<std::pair<std::string, std::optional<std::string>>> bad{{"ok", "1"}, {"bad.", "2"}};
    CHECK_FALSE(set_table_strings(doc, bad));
}
