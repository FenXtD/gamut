// SPDX-License-Identifier: Apache-2.0
// The `loc` script API and keyed UiText through the script host (string tables on disk).
#include "gamut/core/hash.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <ostream>
#include <string>

using namespace gamut;
using scene::Entity;
using scene::Scene;

namespace {

struct LocDir {
    std::filesystem::path path;
    LocDir() {
        path = std::filesystem::temp_directory_path() / ("gamut_loc_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "localization");
    }
    ~LocDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = path / rel;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

std::unique_ptr<script::ScriptHost> host_for(const LocDir& d, std::string fallback = "en") {
    script::HostOptions o;
    o.assets_root = d.path;
    o.default_locale = std::move(fallback);
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

std::string eval_str(script::ScriptHost& h, const char* src, Scene* s = nullptr) {
    auto r = h.eval(src, s);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    return r->as_string_or("<not a string>");
}

} // namespace

TEST_CASE("script: loc API reads string tables, formats parameters and switches locale") {
    LocDir d;
    d.write("localization/en.vstrings", R"j({"name":"English","strings":{"menu":{"start":"Start","quit":"Quit"},"hud":{"score":"Score: {score} ({name})"}}})j");
    d.write("localization/fr.vstrings", R"j({"name":"Français","strings":{"menu":{"start":"Commencer"},"hud":{"score":"Score : {score} ({name})"}}})j");
    d.write("localization/broken.vstrings", R"({"strings":{"a":1}})"); // skipped with a warning
    d.write("localization/notes.txt", "not a table");
    auto host = host_for(d);
    CHECK(eval_str(*host, "return loc.locale()") == "en");
    CHECK(eval_str(*host, "return table.concat(loc.locales(), ',')") == "en,fr");
    CHECK(eval_str(*host, "return loc.text('menu.start')") == "Start");
    CHECK(eval_str(*host, "return loc.text('hud.score', {score = 12, name = 'Ada'})") == "Score: 12 (Ada)");
    CHECK(eval_str(*host, "return loc.text('hud.score', {score = 1.5})") == "Score: 1.5 ({name})");
    CHECK(eval_str(*host, "return loc.text('menu.missing')") == "menu.missing");
    CHECK(eval_str(*host, "return tostring(loc.has('menu.quit')) .. tostring(loc.has('nope'))") == "truefalse");
    CHECK(eval_str(*host, "return tostring(loc.set_locale('de')) .. loc.locale()") == "falseen");
    CHECK(eval_str(*host, "return tostring(loc.set_locale('fr')) .. loc.locale()") == "truefr");
    CHECK(eval_str(*host, "return loc.text('menu.start')") == "Commencer");
    CHECK(eval_str(*host, "return loc.text('menu.quit')") == "Quit"); // fallback locale
    CHECK(eval_str(*host, "return loc.name() .. '/' .. loc.name('en') .. '/' .. loc.name('xx')") == "Français/English/xx");
    CHECK_FALSE(host->eval("return loc.text('a', 5)").ok());

    // Keyed UiText in a scene the host runs follows the session locale.
    gameui::register_components();
    script::register_components();
    Scene s;
    const Entity c = s.create("Canvas");
    s.world().add<gameui::UiCanvasComponent>(c);
    const Entity label = s.create("Label", c);
    s.world().add<gameui::UiRectComponent>(label).size = {200, 40};
    auto& t = s.world().add<gameui::UiTextComponent>(label);
    t.text = "Start";
    t.key = "menu.start";
    gameplay::FrameTime ft;
    ft.dt = 1.0f / 60.0f;
    host->update(s, ft, nullptr);
    gameui::layout(s);
    std::vector<gameui::DrawItem> items;
    gameui::build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].text == "Commencer");

    // set_text replaces the key with literal text; set_text_key restores translation.
    REQUIRE(host->eval("scene.find('Label'):set_text('Literal')", &s).ok());
    gameui::build_draw_list(s, items);
    CHECK(items[0].text == "Literal");
    CHECK(s.world().get<gameui::UiTextComponent>(label)->key.empty());
    REQUIRE(host->eval("scene.find('Label'):set_text_key('menu.start')", &s).ok());
    gameui::build_draw_list(s, items);
    CHECK(items[0].text == "Commencer");

    // Hot reload keeps the chosen locale and picks up the new text.
    d.write("localization/fr.vstrings", R"({"strings":{"menu":{"start":"Jouer"}}})");
    CHECK(host->reload_localization() == 2);
    CHECK(eval_str(*host, "return loc.locale()") == "fr");
    gameui::build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].text == "Jouer");
}

TEST_CASE("script: loc starts at the first locale when the fallback has no table") {
    LocDir d;
    d.write("localization/fr.vstrings", R"({"strings":{"a":"b"}})");
    auto host = host_for(d, "en");
    CHECK(eval_str(*host, "return loc.locale()") == "fr");
    CHECK(eval_str(*host, "return loc.text('a')") == "b");
    LocDir empty;
    auto none = host_for(empty, "de");
    CHECK(eval_str(*none, "return loc.locale()") == "de");
    CHECK(eval_str(*none, "return loc.text('menu.start')") == "menu.start");
}

TEST_CASE("localization: CLDR plural categories for representative languages") {
    using enum gameui::PluralCategory;
    const auto cat = [](const char* locale, double n) { return gameui::plural_category(locale, n); };
    // English and German: one only for exactly 1 without visible decimals.
    CHECK(cat("en", 1) == One);
    CHECK(cat("en", 0) == Other);
    CHECK(cat("en", 2) == Other);
    CHECK(cat("en", 1.5) == Other);
    CHECK(cat("en-GB", 1) == One);
    CHECK(cat("de", 1) == One);
    // French and Brazilian Portuguese: 0 and 1 (and 1.5) are one; millions are many.
    CHECK(cat("fr", 0) == One);
    CHECK(cat("fr", 1.5) == One);
    CHECK(cat("fr", 2) == Other);
    CHECK(cat("fr", 1000000) == Many);
    CHECK(cat("pt-BR", 0) == One);
    CHECK(cat("pt-PT", 0) == Other);
    CHECK(cat("pt_PT", 1) == One);
    CHECK(cat("es", 2000000) == Many);
    CHECK(cat("es", 1) == One);
    // Russian: one / few / many, decimals other.
    CHECK(cat("ru", 1) == One);
    CHECK(cat("ru", 21) == One);
    CHECK(cat("ru", 11) == Many);
    CHECK(cat("ru", 3) == Few);
    CHECK(cat("ru", 22) == Few);
    CHECK(cat("ru", 12) == Many);
    CHECK(cat("ru", 5) == Many);
    CHECK(cat("ru", 0) == Many);
    CHECK(cat("ru", 1.5) == Other);
    CHECK(cat("uk", 104) == Few);
    // Polish: 1 is one, 22 few, 12 and 25 many.
    CHECK(cat("pl", 1) == One);
    CHECK(cat("pl", 22) == Few);
    CHECK(cat("pl", 12) == Many);
    CHECK(cat("pl", 25) == Many);
    CHECK(cat("pl", 21) == Many);
    // Czech: decimals are many.
    CHECK(cat("cs", 3) == Few);
    CHECK(cat("cs", 5) == Other);
    CHECK(cat("cs", 0.5) == Many);
    // Arabic: all six.
    CHECK(cat("ar", 0) == Zero);
    CHECK(cat("ar", 1) == One);
    CHECK(cat("ar", 2) == Two);
    CHECK(cat("ar", 7) == Few);
    CHECK(cat("ar", 103) == Few);
    CHECK(cat("ar", 11) == Many);
    CHECK(cat("ar", 100) == Other);
    // Bengali and Hindi: 0 and 1 are one, as is any fraction below 1.
    CHECK(cat("bn", 0) == One);
    CHECK(cat("bn", 1) == One);
    CHECK(cat("bn", 0.5) == One);
    CHECK(cat("bn", 2) == Other);
    CHECK(cat("hi-IN", 1) == One);
    // Languages without plural forms.
    CHECK(cat("ja", 1) == Other);
    CHECK(cat("zh-Hans", 1) == Other);
    // Others with dual or larger systems.
    CHECK(cat("he", 2) == Two);
    CHECK(cat("sl", 102) == Two);
    CHECK(cat("sl", 3) == Few);
    CHECK(cat("ga", 7) == Many);
    CHECK(cat("cy", 6) == Many);
    CHECK(cat("lt", 11) == Other);
    CHECK(cat("lt", 2) == Few);
    CHECK(cat("lv", 0) == Zero);
    CHECK(cat("lv", 21) == One);
    CHECK(cat("ro", 15) == Few);
    CHECK(cat("ro", 20) == Other);
    // CLDR 44 samples corrected by ADR-1390.
    CHECK(cat("ro", 101) == Few);
    CHECK(cat("ro", 1001) == Few);
    CHECK(cat("ro", 120) == Other);
    CHECK(cat("is", 0.1) == One);
    CHECK(cat("is", 10.1) == One);
    CHECK(cat("is", 0.2) == Other);
    CHECK(cat("is", 1.8) == Other);
    CHECK(cat("hy", 1.5) == One);
    CHECK(cat("hy", 1000000) == Other);
    CHECK(cat("si", 0.1) == One);
    CHECK(cat("si", 0.5) == Other);
    CHECK(cat("pa", 0) == One);
    CHECK(cat("pa", 0.5) == Other);
    CHECK(cat("sr", 21) == One);
    CHECK(cat("hr", 3) == Few);
    // Unknown languages use the English rule; non-finite numbers are other; sign is ignored.
    CHECK(cat("xx", 1) == One);
    CHECK(cat("", 1) == One);
    CHECK(cat("en", -1) == One);
    CHECK(cat("en", std::numeric_limits<double>::infinity()) == Other);
    CHECK(cat("en", std::numeric_limits<double>::quiet_NaN()) == Other);
    CHECK(cat("ru", 1e18) == Many);
    CHECK(gameui::plural_category_name(Few) == "few");
    CHECK(gameui::parse_plural_category("many") == Many);
    CHECK_FALSE(gameui::parse_plural_category("lots").has_value());
}

TEST_CASE("localization: plural_categories lists the forms a language needs (ADR-1550)") {
    using gameui::PluralCategory;
    using gameui::plural_categories;
    using V = std::vector<PluralCategory>;
    CHECK(plural_categories("en") == V{PluralCategory::One, PluralCategory::Other});
    CHECK(plural_categories("ja") == V{PluralCategory::Other});
    CHECK(plural_categories("ru") == V{PluralCategory::One, PluralCategory::Few, PluralCategory::Many, PluralCategory::Other});
    CHECK(plural_categories("ar") == V{PluralCategory::Zero, PluralCategory::One, PluralCategory::Two, PluralCategory::Few,
                                       PluralCategory::Many, PluralCategory::Other});
    CHECK(plural_categories("pl") == V{PluralCategory::One, PluralCategory::Few, PluralCategory::Many, PluralCategory::Other});
    CHECK(plural_categories("fr") == V{PluralCategory::One, PluralCategory::Many, PluralCategory::Other}); // many: 1000000
    CHECK(plural_categories("en", gameui::PluralType::Ordinal) ==
          V{PluralCategory::One, PluralCategory::Two, PluralCategory::Few, PluralCategory::Other});
    CHECK(plural_categories("xx-unknown") == V{PluralCategory::One, PluralCategory::Other});
}

TEST_CASE("localization: plural messages pick exact, category, other and fallback forms") {
    gameui::Localization loc("en");
    auto en = gameui::StringTable::parse(
        R"({"strings":{"coins":{"=0":"No coins","one":"{count} coin","other":"{count} coins"},"lives":"{count} lives",)"
        R"("only_en":{"one":"one thing","other":"things"}}})");
    REQUIRE(en.ok());
    auto ru = gameui::StringTable::parse(
        R"({"strings":{"coins":{"one":"{count} монета","few":"{count} монеты","many":"{count} монет","other":"{count} монеты"}}})");
    REQUIRE(ru.ok());
    loc.add("en", std::move(*en));
    loc.add("ru", std::move(*ru));
    REQUIRE(loc.find_plural("coins", 0));
    CHECK(*loc.find_plural("coins", 0) == "No coins");
    CHECK(*loc.find_plural("coins", 1) == "{count} coin");
    CHECK(*loc.find_plural("coins", 7) == "{count} coins");
    CHECK(*loc.find_plural("lives", 3) == "{count} lives"); // plain string serves every count
    CHECK(loc.find_plural("missing", 1) == nullptr);
    CHECK(loc.has("coins"));
    CHECK(loc.has("lives"));
    CHECK_FALSE(loc.has("missing"));
    REQUIRE(loc.set_locale("ru"));
    CHECK(*loc.find_plural("coins", 0) == "{count} монет"); // Russian has no =0 form; 0 is many
    CHECK(*loc.find_plural("coins", 21) == "{count} монета");
    CHECK(*loc.find_plural("coins", 3) == "{count} монеты");
    CHECK(*loc.find_plural("coins", 1.5) == "{count} монеты"); // other
    // Missing in Russian: the fallback locale answers with its own (English) rule.
    CHECK(*loc.find_plural("only_en", 21) == "things");
    CHECK(*loc.find_plural("only_en", 1) == "one thing");
}

TEST_CASE("script: loc.plural fills {count} and loc.plural_category reports the rule") {
    LocDir d;
    d.write("localization/en.vstrings",
            R"j({"strings":{"hud":{"coins":{"=0":"No coins","one":"{count} coin","other":"{count} coins of {who}"}}}})j");
    d.write("localization/pl.vstrings",
            R"j({"strings":{"hud":{"coins":{"one":"{count} moneta","few":"{count} monety","many":"{count} monet","other":"{count} monety"}}}})j");
    auto host = host_for(d);
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 0)") == "No coins");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 1)") == "1 coin");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 5, {who = 'Ada'})") == "5 coins of Ada");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 2.5, {who = 'Ada'})") == "2.5 coins of Ada");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 5, {count = 'five', who = 'Ada'})") == "five coins of Ada");
    CHECK(eval_str(*host, "return loc.plural('hud.none', 3)") == "hud.none");
    CHECK(eval_str(*host, "return tostring(loc.has('hud.coins'))") == "true");
    CHECK(eval_str(*host, "return loc.plural_category(1) .. ',' .. loc.plural_category(3, 'ru') .. ',' .. loc.plural_category(0, 'ar')") ==
          "one,few,zero");
    REQUIRE(eval_str(*host, "return tostring(loc.set_locale('pl'))") == "true");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 22)") == "22 monety");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 25)") == "25 monet");
    CHECK(eval_str(*host, "return loc.plural('hud.coins', 1)") == "1 moneta");
    CHECK(eval_str(*host, "return loc.plural_category(12)") == "many");
    CHECK_FALSE(host->eval("return loc.plural('hud.coins')").ok());
    CHECK_FALSE(host->eval("return loc.plural('hud.coins', 1, 5)").ok());
}

TEST_CASE("localization: CLDR ordinal categories (ADR-0294)") {
    using enum gameui::PluralCategory;
    const auto ord = [](const char* locale, double n) { return gameui::ordinal_category(locale, n); };
    // English: 1st 2nd 3rd 4th, 11th 12th 13th, 21st 22nd 23rd, 101st, 111th.
    CHECK(ord("en", 1) == One);
    CHECK(ord("en", 2) == Two);
    CHECK(ord("en", 3) == Few);
    CHECK(ord("en", 4) == Other);
    CHECK(ord("en-GB", 11) == Other);
    CHECK(ord("en", 12) == Other);
    CHECK(ord("en", 13) == Other);
    CHECK(ord("en", 21) == One);
    CHECK(ord("en", 22) == Two);
    CHECK(ord("en", 23) == Few);
    CHECK(ord("en", 101) == One);
    CHECK(ord("en", 111) == Other);
    CHECK(ord("en", 0) == Other);
    CHECK(ord("en", -2) == Two);
    CHECK(ord("en", 1.5) == Other); // only integers have ordinals
    CHECK(ord("en", std::numeric_limits<double>::infinity()) == Other);
    // Others.
    CHECK(ord("fr", 1) == One); // 1er
    CHECK(ord("fr", 2) == Other);
    CHECK(ord("it", 8) == Many); // l'8°
    CHECK(ord("it", 11) == Many);
    CHECK(ord("it", 9) == Other);
    CHECK(ord("sv", 2) == One);
    CHECK(ord("sv", 12) == Other);
    CHECK(ord("hu", 5) == One);
    CHECK(ord("ca", 3) == One);
    CHECK(ord("ca", 4) == Few);
    CHECK(ord("cy", 7) == Zero);
    CHECK(ord("cy", 5) == Many);
    CHECK(ord("hi", 3) == Two);
    CHECK(ord("bn", 10) == One);
    CHECK(ord("ka", 15) == Many);
    CHECK(ord("kk", 20) == Many);
    CHECK(ord("mk", 17) == Other);
    CHECK(ord("mk", 27) == Many);
    CHECK(ord("az", 300) == Few);
    CHECK(ord("uk", 23) == Few);
    CHECK(ord("uk", 13) == Other);
    // No ordinal forms: everything is other.
    for (const char* l : {"de", "ru", "ja", "es", "pl", "zz"})
        for (double n : {0.0, 1.0, 2.0, 3.0, 11.0, 21.0}) CHECK(ord(l, n) == Other);
    CHECK(gameui::plural_category("en", 2, gameui::PluralType::Ordinal) == Two);
    CHECK(gameui::plural_category("en", 2, gameui::PluralType::Cardinal) == Other);
}

TEST_CASE("script: loc.ordinal picks ordinal forms and loc.ordinal_category reports them (ADR-0294)") {
    LocDir d;
    d.write("localization/en.vstrings",
            R"j({"strings":{"race":{"place":{"one":"{count}st","two":"{count}nd","few":"{count}rd","other":"{count}th"}}}})j");
    d.write("localization/fr.vstrings", R"j({"strings":{"race":{"place":{"one":"{count}er","other":"{count}e"}}}})j");
    auto host = host_for(d);
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 1)") == "1st");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 2)") == "2nd");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 3)") == "3rd");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 11)") == "11th");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 22)") == "22nd");
    CHECK(eval_str(*host, "return loc.plural('race.place', 2)") == "2th"); // cardinal "other"
    CHECK(eval_str(*host, "return loc.ordinal_category(3) .. ',' .. loc.ordinal_category(8, 'it')") == "few,many");
    REQUIRE(eval_str(*host, "return tostring(loc.set_locale('fr'))") == "true");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 1)") == "1er");
    CHECK(eval_str(*host, "return loc.ordinal('race.place', 2)") == "2e");
    CHECK_FALSE(host->eval("return loc.ordinal('race.place')").ok());
}

TEST_CASE("localization: CLDR plural ranges (ADR-1194)") {
    using gameui::PluralCategory;
    const auto range = [](const char* l, double a, double b) { return gameui::plural_range_category(l, a, b); };
    CHECK(range("en", 1, 2) == PluralCategory::Other);
    CHECK(range("ru", 1, 2) == PluralCategory::Few);
    CHECK(range("ru", 1, 5) == PluralCategory::Many);
    CHECK(range("ru-RU", 2, 21) == PluralCategory::One);
    CHECK(range("fr", 0, 1) == PluralCategory::One);
    CHECK(range("ar", 1, 2) == PluralCategory::Other); // not the end's "two"
    CHECK(range("af", 0.5, 1) == PluralCategory::Other); // CLDR: other-one is other
    CHECK(range("de", 0.5, 1) == PluralCategory::One);  // not listed: the end's category
    CHECK(range("zz", 1, 1) == PluralCategory::One);    // unknown language: English rule, end category

    gameui::Localization loc("en");
    auto ru = gameui::StringTable::parse(R"j({"strings":{"days":{"one":"{start}-{end} den'","few":"{start}-{end} dnya","many":"{start}-{end} dney","other":"{start}-{end} dnya*"}}})j");
    REQUIRE(ru.ok());
    loc.add("ru", std::move(*ru));
    REQUIRE(loc.set_locale("ru"));
    REQUIRE(loc.find_plural_range("days", 1, 5));
    CHECK(*loc.find_plural_range("days", 1, 5) == "{start}-{end} dney");
    CHECK(*loc.find_plural_range("days", 1, 3) == "{start}-{end} dnya");
    CHECK(loc.find_plural_range("nothing", 1, 3) == nullptr);
}

TEST_CASE("script: loc.plural_range fills start and end (ADR-1194)") {
    LocDir d;
    d.write("localization/en.vstrings", R"j({"strings":{"trip":{"days":{"one":"{start}-{end} day","other":"{start}-{end} days in {city}"}}}})j");
    d.write("localization/ru.vstrings", R"j({"strings":{"trip":{"days":{"few":"{start}-{end} dnya","many":"{start}-{end} dney","other":"?"}}}})j");
    auto host = host_for(d);
    CHECK(eval_str(*host, "return loc.plural_range('trip.days', 1, 3, {city = 'Dhaka'})") == "1-3 days in Dhaka");
    CHECK(eval_str(*host, "return loc.plural_range('trip.days', 1, 3, {start = 'one'})") == "one-3 days in {city}");
    CHECK(eval_str(*host, "return loc.plural_range_category(1, 2, 'ru')") == "few");
    REQUIRE(eval_str(*host, "return tostring(loc.set_locale('ru'))") == "true");
    CHECK(eval_str(*host, "return loc.plural_range('trip.days', 2, 4)") == "2-4 dnya");
    CHECK(eval_str(*host, "return loc.plural_range('trip.days', 1, 5)") == "1-5 dney");
    CHECK(eval_str(*host, "return loc.plural_range_category(1, 5)") == "many");
    CHECK_FALSE(host->eval("return loc.plural_range('trip.days', 1)").ok());
}

TEST_CASE("script: loc.select picks a form by choice, for grammatical gender (ADR-1196)") {
    LocDir d;
    d.write("localization/en.vstrings", R"j({"strings":{"invite":{"female":"{name} invited you to her party","male":"{name} invited you to his party","other":"{name} invited you to their party"},"title":"Plain","only":{"female":"F"}}})j");
    d.write("localization/fr.vstrings", R"j({"strings":{"invite":{"female":"{name} vous a invitée"}}})j");
    auto host = host_for(d);
    CHECK(eval_str(*host, "return loc.select('invite', 'female', {name = 'Ana'})") == "Ana invited you to her party");
    CHECK(eval_str(*host, "return loc.select('invite', 'male', {name = 'Bo'})") == "Bo invited you to his party");
    CHECK(eval_str(*host, "return loc.select('invite', 'robot', {name = 'R2'})") == "R2 invited you to their party");
    CHECK(eval_str(*host, "return loc.select('title', 'female')") == "Plain");
    CHECK(eval_str(*host, "return loc.select('only', 'male')") == "only"); // no form, no other: the key
    REQUIRE(eval_str(*host, "return tostring(loc.set_locale('fr'))") == "true");
    CHECK(eval_str(*host, "return loc.select('invite', 'female', {name = 'Ana'})") == "Ana vous a invitée");
    CHECK(eval_str(*host, "return loc.select('invite', 'male', {name = 'Bo'})") == "Bo invited you to his party"); // the fallback locale's form
    CHECK_FALSE(host->eval("return loc.select('invite')").ok());
    const auto refs = script::localization_references("local t = loc.select(\"invite\", g)");
    CHECK(std::ranges::find(refs, std::string("invite")) != refs.end());
}

TEST_CASE("localization: keyed UiText picks plural forms for its count (ADR-0296)") {
    gameui::Localization loc("en");
    auto en = gameui::StringTable::parse(R"j({"strings":{"coins":{"=0":"No coins","one":"{count} coin","other":"{count} coins"},
        "place":{"one":"{count}st","two":"{count}nd","few":"{count}rd","other":"{count}th"},"title":"Hi {count}"}})j");
    REQUIRE(en.ok());
    loc.add("en", std::move(*en));
    gameui::UiTextComponent t;
    t.text = "fallback";
    CHECK(gameui::shown_text(t, &loc) == "fallback");
    t.key = "coins";
    CHECK(gameui::shown_text(t, &loc) == "fallback"); // plural keys need a plural mode
    t.plural = gameui::TextCount::Cardinal;
    CHECK(gameui::shown_text(t, &loc) == "No coins");
    t.count = 1;
    CHECK(gameui::shown_text(t, &loc) == "1 coin");
    t.count = 2.5f;
    CHECK(gameui::shown_text(t, &loc) == "2.5 coins");
    t.count = 1000000;
    CHECK(gameui::shown_text(t, &loc) == "1000000 coins");
    t.key = "place";
    t.plural = gameui::TextCount::Ordinal;
    t.count = 23;
    CHECK(gameui::shown_text(t, &loc) == "23rd");
    t.count = 12;
    CHECK(gameui::shown_text(t, &loc) == "12th");
    t.key = "title"; // a plain string: count still fills {count}
    CHECK(gameui::shown_text(t, &loc) == "Hi 12");
    t.plural = gameui::TextCount::None;
    CHECK(gameui::shown_text(t, &loc) == "Hi {count}");
    t.key = "missing";
    t.plural = gameui::TextCount::Cardinal;
    CHECK(gameui::shown_text(t, &loc) == "fallback");
    CHECK(gameui::shown_text(t, nullptr) == "fallback");
    CHECK(gameui::format_count(-0.0f) == "0");
    CHECK(gameui::format_count(0.1f) == "0.1");
    CHECK(gameui::format_count(-7) == "-7");
    CHECK(gameui::format_count(1e7f) == "10000000");
}

TEST_CASE("localization: keyed UiText fills params and has range and select modes (ADR-1574)") {
    gameui::Localization loc("en");
    auto en = gameui::StringTable::parse(R"j({"strings":{
        "greet":"Hello, {name}! {{literal}}",
        "days":{"one":"{start}-{end} day","other":"{start}-{end} days"},
        "invite":{"female":"{name} invited you to her party","male":"{name} invited you to his party","other":"{name} invited you to their party"},
        "coins":{"one":"{who} has {count} coin","other":"{who} has {count} coins"}}})j");
    REQUIRE(en.ok());
    loc.add("en", std::move(*en));
    gameui::UiTextComponent t;
    t.text = "fallback";
    t.key = "greet";
    CHECK(gameui::shown_text(t, &loc) == "Hello, {name}! {{literal}}"); // no params: exactly as written
    t.params = " name = Ana ";
    CHECK(gameui::shown_text(t, &loc) == "Hello, Ana! {literal}");
    // Range mode: CLDR plural ranges (English 1-3 is "other") with {start} and {end}.
    t.key = "days";
    t.plural = gameui::TextCount::Range;
    t.count = 1;
    t.count_end = 3;
    CHECK(gameui::shown_text(t, &loc) == "1-3 days");
    t.count_end = 2.5f;
    CHECK(gameui::shown_text(t, &loc) == "1-2.5 days");
    t.params = "start=ignored";
    CHECK(gameui::shown_text(t, &loc) == "1-2.5 days"); // the numbers win over params
    // Select mode: key.<choice>, then key.other; params fill the rest.
    t.key = "invite";
    t.plural = gameui::TextCount::Select;
    t.choice = "female";
    t.params = "name=Ana";
    CHECK(gameui::shown_text(t, &loc) == "Ana invited you to her party");
    t.choice = "robot";
    CHECK(gameui::shown_text(t, &loc) == "Ana invited you to their party");
    t.choice.clear();
    CHECK(gameui::shown_text(t, &loc) == "Ana invited you to their party");
    // Plural modes fill params besides {count}; a params count does not override the number.
    t.key = "coins";
    t.plural = gameui::TextCount::Cardinal;
    t.count = 1;
    t.params = "who=Bo; count=99";
    CHECK(gameui::shown_text(t, &loc) == "Bo has 1 coin");
    t.key = "missing";
    CHECK(gameui::shown_text(t, &loc) == "fallback");
    // TextRender shares the rule.
    gameplay::TextRenderComponent tr;
    tr.key = "invite";
    tr.plural = gameplay::TextRenderComponent::Count::Select;
    tr.choice = "male";
    tr.params = "name=Bo";
    CHECK(gameui::shown_text(tr, &loc) == "Bo invited you to his party");
}

TEST_CASE("localization: text params parse with escapes and round-trip (ADR-1574)") {
    using P = std::vector<std::pair<std::string, std::string>>;
    CHECK(gameui::parse_text_params("").empty());
    CHECK(gameui::parse_text_params(" ; ;") == P{});
    CHECK(gameui::parse_text_params("a=1;b = two words ; c=") == P{{"a", "1"}, {"b", "two words"}, {"c", ""}});
    CHECK(gameui::parse_text_params("novalue; =x; k=v") == P{{"k", "v"}}); // no '=' or no name: skipped
    CHECK(gameui::parse_text_params("eq=a=b") == P{{"eq", "a=b"}});       // only the first '=' splits
    CHECK(gameui::parse_text_params(R"(semi=a\;b; slash=c\\d; n\=m=1; odd=\x)") ==
          P{{"semi", "a;b"}, {"slash", "c\\d"}, {"n=m", "1"}, {"odd", "\\x"}});
    const P pairs{{"name", "Ana; the=great"}, {"path", "C:\\games"}, {"empty", ""}};
    const std::string text = gameui::format_text_params(pairs);
    CHECK(text == R"(name=Ana\; the\=great; path=C:\\games; empty=)");
    CHECK(gameui::parse_text_params(text) == pairs);
}

TEST_CASE("script: set_text_range, set_text_choice and set_text_params drive keyed text (ADR-1574)") {
    LocDir d;
    d.write("localization/en.vstrings", R"j({"strings":{"hud":{
        "wave":{"one":"Waves {start}-{end}","other":"Waves {start}-{end}"},
        "hello":"Hi {name}, you have {gold} gold ({rich})",
        "pron":{"female":"She is {mood}","male":"He is {mood}","other":"They are {mood}"}}}})j");
    auto host = host_for(d);
    gameui::register_components();
    gameplay::register_components();
    script::register_components();
    Scene s;
    const Entity c = s.create("Canvas");
    s.world().add<gameui::UiCanvasComponent>(c);
    const Entity label = s.create("Label", c);
    s.world().add<gameui::UiRectComponent>(label).size = {200, 40};
    s.world().add<gameui::UiTextComponent>(label).key = "hud.wave";
    const Entity sign = s.create("Sign");
    s.world().add<gameplay::TextRenderComponent>(sign).key = "hud.pron";
    gameplay::FrameTime ft;
    ft.dt = 1.0f / 60.0f;
    host->update(s, ft, nullptr);
    REQUIRE(host->eval("scene.find('Label'):set_text_range(2, 5)", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Label'):shown_text()", &s) == "Waves 2-5");
    const auto* t = s.world().get<gameui::UiTextComponent>(label);
    CHECK(t->plural == gameui::TextCount::Range);
    CHECK(t->count == 2);
    CHECK(t->count_end == 5);
    REQUIRE(host->eval("local e = scene.find('Label') e:set_text_key('hud.hello') e:set_text_count(0, 'none') "
                       "e:set_text_params({name = 'Ana', gold = 12, rich = false, skip = {}})",
                       &s).ok());
    CHECK(t->params == "gold=12; name=Ana; rich=false"); // sorted, tables skipped
    gameui::layout(s);
    std::vector<gameui::DrawItem> items;
    gameui::build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].text == "Hi Ana, you have 12 gold (false)");
    REQUIRE(host->eval("scene.find('Label'):set_text_params({name = 'a;b=c'})", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Label'):shown_text()", &s) == "Hi a;b=c, you have {gold} gold ({rich})");
    REQUIRE(host->eval("scene.find('Label'):set_text_params(nil)", &s).ok());
    CHECK(t->params.empty());
    REQUIRE(host->eval("local e = scene.find('Sign') e:set_text_choice('female') e:set_text_params({mood = 'happy'})", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "She is happy");
    REQUIRE(host->eval("scene.find('Sign'):set_text_choice('cat')", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "They are happy");
    REQUIRE(host->eval("scene.find('Sign'):set_text_choice(nil)", &s).ok());
    CHECK(s.world().get<gameplay::TextRenderComponent>(sign)->plural == gameplay::TextRenderComponent::Count::None);
    CHECK_FALSE(host->eval("scene.find('Canvas'):set_text_range(1, 2)", &s).ok());
    CHECK_FALSE(host->eval("scene.find('Canvas'):set_text_choice('x')", &s).ok());
    CHECK_FALSE(host->eval("scene.find('Sign'):set_text_params(5)", &s).ok());
    CHECK_FALSE(host->eval("scene.find('Sign'):set_text_range(1)", &s).ok());
}

TEST_CASE("localization: UiText range, select and params survive a scene save and load (ADR-1574)") {
    gameui::register_components();
    gameplay::register_components();
    Scene s;
    auto& t = s.world().add<gameui::UiTextComponent>(s.create("Label"));
    t.key = "k";
    t.plural = gameui::TextCount::Range;
    t.count = 1;
    t.count_end = 4;
    t.choice = "female";
    t.params = R"(name=a\;b)";
    auto& tr = s.world().add<gameplay::TextRenderComponent>(s.create("Sign"));
    tr.plural = gameplay::TextRenderComponent::Count::Select;
    tr.count_end = 7;
    tr.choice = "male";
    tr.params = "who=Bo";
    const json::Value doc = s.save();
    Scene back;
    REQUIRE(back.load(doc).ok());
    const auto* t2 = back.world().get<gameui::UiTextComponent>(back.find_by_name("Label"));
    REQUIRE(t2);
    CHECK(t2->plural == gameui::TextCount::Range);
    CHECK(t2->count_end == 4);
    CHECK(t2->choice == "female");
    CHECK(t2->params == t.params);
    const auto* tr2 = back.world().get<gameplay::TextRenderComponent>(back.find_by_name("Sign"));
    REQUIRE(tr2);
    CHECK(tr2->plural == gameplay::TextRenderComponent::Count::Select);
    CHECK(tr2->count_end == 7);
    CHECK(tr2->choice == "male");
    CHECK(tr2->params == "who=Bo");
}

TEST_CASE("script: entity:set_text_count drives a keyed UiText's plural form (ADR-0296)") {
    LocDir d;
    d.write("localization/en.vstrings",
            R"j({"strings":{"hud":{"coins":{"one":"{count} coin","other":"{count} coins"},"rank":{"one":"{count}st","two":"{count}nd","few":"{count}rd","other":"{count}th"}}}})j");
    auto host = host_for(d);
    gameui::register_components();
    script::register_components();
    Scene s;
    const Entity c = s.create("Canvas");
    s.world().add<gameui::UiCanvasComponent>(c);
    const Entity label = s.create("Coins", c);
    s.world().add<gameui::UiRectComponent>(label).size = {200, 40};
    auto& t = s.world().add<gameui::UiTextComponent>(label);
    t.key = "hud.coins";
    gameplay::FrameTime ft;
    ft.dt = 1.0f / 60.0f;
    host->update(s, ft, nullptr);
    REQUIRE(host->eval("scene.find('Coins'):set_text_count(3)", &s).ok());
    gameui::layout(s);
    std::vector<gameui::DrawItem> items;
    gameui::build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].text == "3 coins");
    CHECK(s.world().get<gameui::UiTextComponent>(label)->plural == gameui::TextCount::Cardinal);
    REQUIRE(host->eval("scene.find('Coins'):set_text_count(1)", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Coins'):shown_text()", &s) == "1 coin");
    REQUIRE(host->eval("local e = scene.find('Coins') e:set_text_key('hud.rank') e:set_text_count(22, 'ordinal')", &s).ok());
    gameui::build_draw_list(s, items);
    CHECK(items[0].text == "22nd");
    REQUIRE(host->eval("scene.find('Coins'):set_text_count(4)", &s).ok()); // keeps ordinal
    CHECK(eval_str(*host, "return scene.find('Coins'):shown_text()", &s) == "4th");
    CHECK_FALSE(host->eval("scene.find('Coins'):set_text_count(1, 'dual')", &s).ok());
    CHECK_FALSE(host->eval("scene.find('Canvas'):set_text_count(1)", &s).ok());
}

TEST_CASE("script: TextRender follows its key, plural count and the text functions (ADR-0426)") {
    LocDir d;
    d.write("localization/en.vstrings", R"j({"strings":{"sign":{"exit":"Exit","coins":{"one":"{count} coin","other":"{count} coins"}}}})j");
    d.write("localization/fr.vstrings", R"j({"strings":{"sign":{"exit":"Sortie"}}})j");
    auto host = host_for(d);
    gameplay::register_components();
    script::register_components();
    Scene s;
    const Entity sign = s.create("Sign");
    auto& tr = s.world().add<gameplay::TextRenderComponent>(sign);
    tr.text = "EXIT";
    tr.key = "sign.exit";
    gameplay::FrameTime ft;
    ft.dt = 1.0f / 60.0f;
    host->update(s, ft, nullptr);
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "Exit");
    CHECK(gameui::shown_text(tr.text, tr.key, gameui::TextCount::None, 0, gameui::localization_of(s)) == "Exit");
    REQUIRE(host->eval("loc.set_locale('fr')", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "Sortie");
    // set_text shows literal text and drops the key; set_text_key brings it back.
    REQUIRE(host->eval("scene.find('Sign'):set_text('Open')", &s).ok());
    CHECK(s.world().get<gameplay::TextRenderComponent>(sign)->key.empty());
    CHECK(eval_str(*host, "return scene.find('Sign'):text() .. '/' .. scene.find('Sign'):shown_text()", &s) == "Open/Open");
    REQUIRE(host->eval("local e = scene.find('Sign') e:set_text_key('sign.coins') e:set_text_count(5)", &s).ok());
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "5 coins"); // fr falls back to en
    CHECK(s.world().get<gameplay::TextRenderComponent>(sign)->plural == gameplay::TextRenderComponent::Count::Cardinal);
    REQUIRE(host->eval("scene.find('Sign'):set_visible(false)", &s).ok());
    CHECK_FALSE(s.world().get<gameplay::TextRenderComponent>(sign)->visible);
    CHECK(eval_str(*host, "return tostring(scene.find('Sign'):visible())", &s) == "false");
    // Unknown key: the text is the fallback.
    REQUIRE(host->eval("scene.find('Sign'):set_text_key('sign.none')", &s).ok());
    s.world().get<gameplay::TextRenderComponent>(sign)->plural = gameplay::TextRenderComponent::Count::None;
    CHECK(eval_str(*host, "return scene.find('Sign'):shown_text()", &s) == "Open");
}

TEST_CASE("localization: pseudo_localize accents letters, keeps placeholders and pads by about 30% (ADR-0561)") {
    using gameui::pseudo_localize;
    CHECK(pseudo_localize("").empty());
    // "Start": S t a r t -> accented, 5 visible -> 2 pad characters.
    CHECK(pseudo_localize("Start") == "[\xc5\xa0\xc5\xa3\xc3\xa5\xc5\x95\xc5\xa3~~]");
    // Placeholders and brace escapes are copied verbatim; digits and punctuation too.
    const std::string score = pseudo_localize("Score: {score} {{x}}");
    CHECK(score.find("{score}") != std::string::npos);
    CHECK(score.find("{{x}}") != std::string::npos);
    CHECK(score.find("Score") == std::string::npos);
    CHECK(score.front() == '[');
    CHECK(score.back() == ']');
    // format_text still fills the placeholder afterwards, and the escapes still unescape.
    const std::string filled = gameui::format_text(score, [](std::string_view n) -> std::optional<std::string> {
        return n == "score" ? std::optional<std::string>("12") : std::nullopt;
    });
    CHECK(filled.find("12") != std::string::npos);
    CHECK(filled.find("{x}") != std::string::npos);
    // Non-ASCII text (Bengali) is copied byte for byte and counted per code point.
    const std::string bn = "\xe0\xa6\x96\xe0\xa7\x87\xe0\xa6\xb2\xe0\xa6\xbe"; // 4 code points
    CHECK(pseudo_localize(bn) == "[" + bn + "~~]");
    // An unclosed brace is ordinary text.
    CHECK(pseudo_localize("a{b").find("{") != std::string::npos);
    // Every output byte sequence is valid UTF-8 for all ASCII input.
    std::string ascii;
    for (int c = 32; c < 127; ++c) ascii.push_back(static_cast<char>(c));
    const std::string all = pseudo_localize(ascii);
    for (std::size_t i = 0; i < all.size();) {
        const auto b = static_cast<unsigned char>(all[i]);
        const std::size_t len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : 0;
        REQUIRE(len != 0); // only 1- and 2-byte sequences (Latin-1 / Latin Extended-A)
        if (len == 2) CHECK((static_cast<unsigned char>(all[i + 1]) & 0xC0) == 0x80);
        i += len;
    }
}

TEST_CASE("localization: the pseudo locale mirrors the fallback table, with its plural rules (ADR-0561)") {
    LocDir d;
    d.write("localization/en.vstrings",
            R"({"name":"English","strings":{"menu":{"start":"Start"},"coins":{"one":"{count} coin","other":"{count} coins"}}})");
    d.write("localization/fr.vstrings", R"({"strings":{"menu":{"start":"Commencer"}}})");
    auto loc = gameui::Localization::load(d.path, "en");
    REQUIRE(loc->add_pseudo_locale());
    REQUIRE(loc->table(gameui::kPseudoLocale) != nullptr);
    CHECK(loc->table(gameui::kPseudoLocale)->display_name() == "Pseudo (English)");
    REQUIRE(loc->set_locale(gameui::kPseudoLocale));
    REQUIRE(loc->find("menu.start") != nullptr);
    CHECK(*loc->find("menu.start") == gameui::pseudo_localize("Start"));
    // qps-ploc has no CLDR rule of its own; it counts like English, so 1 picks "one".
    REQUIRE(loc->find_plural("coins", 1) != nullptr);
    CHECK(*loc->find_plural("coins", 1) == gameui::pseudo_localize("{count} coin"));
    CHECK(*loc->find_plural("coins", 3) == gameui::pseudo_localize("{count} coins"));
    gameui::Localization empty("en");
    CHECK_FALSE(empty.add_pseudo_locale());
}

TEST_CASE("script: HostOptions::start_locale and ScriptHost::set_locale choose the session language (ADR-0561)") {
    LocDir d;
    d.write("localization/en.vstrings", R"({"strings":{"menu":{"start":"Start"}}})");
    d.write("localization/fr.vstrings", R"({"strings":{"menu":{"start":"Commencer"}}})");
    {
        script::HostOptions o;
        o.assets_root = d.path;
        o.start_locale = "fr";
        auto h = script::ScriptHost::create(o);
        REQUIRE(h.ok());
        CHECK(eval_str(**h, "return loc.text('menu.start')") == "Commencer");
        CHECK((*h)->locale() == "fr");
        CHECK((*h)->set_locale(""));
        CHECK(eval_str(**h, "return loc.text('menu.start')") == "Start");
        CHECK_FALSE((*h)->set_locale("de"));
        CHECK((*h)->locale() == "en");
        // Switching to the pseudo locale mid-session builds it; hot reload keeps it.
        REQUIRE((*h)->set_locale(gameui::kPseudoLocale));
        CHECK(eval_str(**h, "return loc.text('menu.start')") == gameui::pseudo_localize("Start"));
        CHECK((*h)->reload_localization() == 3);
        CHECK((*h)->locale() == gameui::kPseudoLocale);
        CHECK(eval_str(**h, "return loc.text('menu.start')") == gameui::pseudo_localize("Start"));
    }
    {
        script::HostOptions o;
        o.assets_root = d.path;
        o.start_locale = std::string(gameui::kPseudoLocale);
        auto h = script::ScriptHost::create(o);
        REQUIRE(h.ok());
        CHECK(eval_str(**h, "return loc.locale()") == "qps-ploc");
        CHECK(eval_str(**h, "return loc.text('menu.start')") == gameui::pseudo_localize("Start"));
        // Scripts can still leave it.
        CHECK(eval_str(**h, "return tostring(loc.set_locale('fr'))") == "true");
    }
    {
        script::HostOptions o;
        o.assets_root = d.path;
        o.start_locale = "de"; // no table: logged, the fallback is used
        auto h = script::ScriptHost::create(o);
        REQUIRE(h.ok());
        CHECK(eval_str(**h, "return loc.locale()") == "en");
    }
}

TEST_CASE("localization: set_table_string edits .vstrings documents and keeps their layout (ADR-0562)") {
    const std::string doc = R"({"name":"English","strings":{"menu":{"start":"Start","quit":"Quit"},"hud.score":"Score: {score}","title":"Game"}})";
    const auto parse = [](const std::string& text) {
        auto t = gameui::StringTable::parse(text);
        REQUIRE_MESSAGE(t.ok(), (t.ok() ? "" : t.error().message));
        return std::move(*t);
    };
    // Replace a nested key and a dotted key in place; order and name stay.
    auto a = gameui::set_table_string(doc, "menu.start", std::string("Play"));
    REQUIRE(a.ok());
    CHECK(*parse(*a).find("menu.start") == "Play");
    CHECK(parse(*a).display_name() == "English");
    CHECK(a->find("\"start\"") < a->find("\"quit\""));
    CHECK(a->find("\"menu.start\"") == std::string::npos); // still nested
    auto b = gameui::set_table_string(*a, "hud.score", std::string("Points: {score}"));
    REQUIRE(b.ok());
    CHECK(*parse(*b).find("hud.score") == "Points: {score}");
    CHECK(b->find("\"hud.score\"") != std::string::npos); // still dotted
    // New keys join the existing object on their path or nest.
    auto c = gameui::set_table_string(*b, "menu.options", std::string("Options"));
    REQUIRE(c.ok());
    CHECK(c->find("\"menu.options\"") == std::string::npos);
    CHECK(*parse(*c).find("menu.options") == "Options");
    auto d = gameui::set_table_string(*c, "dialog.intro.line1", std::string("Hello"));
    REQUIRE(d.ok());
    CHECK(*parse(*d).find("dialog.intro.line1") == "Hello");
    // Part of the path is already a string: the rest stays dotted at that level.
    auto e = gameui::set_table_string(*d, "title.sub", std::string("Subtitle"));
    REQUIRE(e.ok());
    CHECK(*parse(*e).find("title") == "Game");
    CHECK(*parse(*e).find("title.sub") == "Subtitle");
    // Removing the last member of an object removes the empty object too.
    auto f = gameui::set_table_string(*e, "dialog.intro.line1", std::nullopt);
    REQUIRE(f.ok());
    CHECK(f->find("dialog") == std::string::npos);
    CHECK(parse(*f).find("dialog.intro.line1") == nullptr);
    auto g = gameui::set_table_string(*f, "menu.quit", std::nullopt);
    REQUIRE(g.ok());
    CHECK(parse(*g).find("menu.quit") == nullptr);
    CHECK(*parse(*g).find("menu.start") == "Play");
    // Removing a missing key changes nothing.
    auto h = gameui::set_table_string(*g, "nope", std::nullopt);
    REQUIRE(h.ok());
    CHECK(parse(*h).size() == parse(*g).size());
    // An empty document becomes a table; bad keys and bad documents are refused.
    auto n = gameui::set_table_string("", "a.b", std::string("c"));
    REQUIRE(n.ok());
    CHECK(*parse(*n).find("a.b") == "c");
    CHECK_FALSE(gameui::set_table_string(doc, "", std::string("x")).ok());
    CHECK_FALSE(gameui::set_table_string(doc, "menu.", std::string("x")).ok());
    CHECK_FALSE(gameui::set_table_string("[1]", "a", std::string("x")).ok());
    CHECK_FALSE(gameui::set_table_string(R"({"strings":3})", "a", std::string("x")).ok());
    CHECK_FALSE(gameui::set_table_string("{oops", "a", std::string("x")).ok());
    // A new table document parses and has its name.
    CHECK(parse(gameui::new_table_document("Français")).display_name() == "Français");
    CHECK(parse(gameui::new_table_document("")).size() == 0);
    // keys() lists plural forms individually.
    auto p = parse(R"({"strings":{"coins":{"one":"{count} coin","other":"{count} coins"},"a":"b"}})");
    CHECK(p.keys() == std::vector<std::string>{"a", "coins.one", "coins.other"});
}
