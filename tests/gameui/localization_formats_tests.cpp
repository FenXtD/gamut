// SPDX-License-Identifier: Apache-2.0
// gettext PO and XLIFF exchange for string tables (ADR-1002).
#include "gamut/gameui/localization_exchange.hpp"

#include "doctest.h"

#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::gameui;

namespace {
StringTable table(std::string_view json) {
    auto t = StringTable::parse(json);
    REQUIRE(t);
    return std::move(*t);
}

StringsSheet sample() {
    static const StringTable en = table(R"({"name":"English","strings":{"menu":{"start":"Start","quit":"Quit \"now\""},
        "multi":"line one\nline two","amp":"Fish & <chips>","only_en":"Hello"}})");
    static const StringTable fr = table(R"({"strings":{"menu":{"start":"Démarrer"},"multi":"ligne un\nligne deux","amp":"Poisson & <frites>"}})");
    return sheet_from_tables({{"en", &en}, {"fr", &fr}});
}

std::optional<std::string> value(const StringsSheet& s, std::string_view key) {
    for (std::size_t i = 0; i < s.keys.size(); ++i)
        if (s.keys[i] == key) return s.cells[i][0];
    return std::nullopt;
}
} // namespace

TEST_CASE("strings po: export writes msgctxt keys, source text and translations, and reads back (ADR-1002)") {
    const StringsSheet sheet = sample();
    const std::string po = write_strings_po(sheet, "en", "fr");
    CHECK(po.find("\"Language: fr\\n\"") != std::string::npos);
    CHECK(po.find("\"Content-Type: text/plain; charset=UTF-8\\n\"") != std::string::npos);
    CHECK(po.find("msgctxt \"menu.start\"\nmsgid \"Start\"\nmsgstr \"Démarrer\"\n") != std::string::npos);
    CHECK(po.find("msgctxt \"menu.quit\"\nmsgid \"Quit \\\"now\\\"\"\nmsgstr \"\"\n") != std::string::npos);
    CHECK(po.find("msgid \"\"\n\"line one\\n\"\n\"line two\"\n") != std::string::npos);

    auto back = parse_strings_po(po);
    REQUIRE(back);
    REQUIRE(back->locales == std::vector<std::string>{"fr"});
    CHECK(back->keys == sheet.keys);
    CHECK(value(*back, "menu.start") == "Démarrer");
    CHECK(value(*back, "multi") == "ligne un\nligne deux");
    CHECK(value(*back, "amp") == "Poisson & <frites>");
    CHECK_FALSE(value(*back, "menu.quit").has_value()); // untranslated
    CHECK(back->skipped == 2);                           // menu.quit and only_en

    // A template (no target) has the key as msgid where the source lacks text.
    const std::string pot = write_strings_po(sheet, "fr", "");
    CHECK(pot.find("#. No fr text; the key is shown as the source.\nmsgctxt \"only_en\"\nmsgid \"only_en\"\nmsgstr \"\"") != std::string::npos);
    auto tmpl = parse_strings_po(pot, "de");
    REQUIRE(tmpl);
    CHECK(tmpl->locales == std::vector<std::string>{"de"});
    CHECK(tmpl->skipped == tmpl->keys.size());
    CHECK_FALSE(parse_strings_po(pot)); // no Language: and no locale given
}

TEST_CASE("strings po: fuzzy, obsolete, comments, escapes and errors (ADR-1002)") {
    const std::string po = "# translator comment\n"
                           "msgid \"\"\nmsgstr \"\"\n\"Language: pt_BR\\n\"\n\n"
                           "#: menu.lua:3\n#, fuzzy\nmsgctxt \"a\"\nmsgid \"A\"\nmsgstr \"Aa\"\n\n"
                           "msgctxt \"b\"\nmsgid \"B\"\nmsgstr \"tab\\there \\x41\\101\"\n"
                           "msgctxt \"c\"\nmsgid \"C\"\nmsgstr \"\"\n\"joined \"\n\"text\"\n\n"
                           "#~ msgctxt \"old\"\n#~ msgid \"Old\"\n#~ msgstr \"Velho\"\n";
    auto s = parse_strings_po(po);
    REQUIRE(s);
    CHECK(s->locales == std::vector<std::string>{"pt-BR"});
    CHECK(s->keys == std::vector<std::string>{"a", "b", "c"});
    CHECK_FALSE(value(*s, "a").has_value());
    CHECK(value(*s, "b") == "tab\there AA");
    CHECK(value(*s, "c") == "joined text");
    CHECK(s->skipped == 1);

    CHECK_FALSE(parse_strings_po("msgid \"x\"\nmsgstr \"y\"\n", "fr")); // no msgctxt key
    // Plural entries import as plural keys since ADR-1170 (French with no header: one, other).
    const auto pl = parse_strings_po("msgctxt \"k\"\nmsgid \"x\"\nmsgid_plural \"xs\"\nmsgstr[0] \"a\"\nmsgstr[1] \"b\"\n", "fr");
    REQUIRE(pl);
    CHECK(pl->keys == std::vector<std::string>{"k.one", "k.other"});
    CHECK_FALSE(parse_strings_po("msgctxt \"k\"\nmsgid \"x\"\nmsgstr \"a\"\nmsgctxt \"k\"\nmsgid \"x\"\nmsgstr \"b\"\n", "fr"));
    CHECK_FALSE(parse_strings_po("msgctxt \"k\"\nmsgid \"x\nmsgstr \"a\"\n", "fr"));
    CHECK_FALSE(parse_strings_po("bogus \"k\"\n", "fr"));
    const auto bad = parse_strings_po("msgctxt \"k\"\nmsgid \"x\"\nmsgstr \"\\q\"\n", "fr");
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("line 3") != std::string::npos);
}

TEST_CASE("strings xliff: 1.2 export reads back, states and escapes (ADR-1002)") {
    const StringsSheet sheet = sample();
    const std::string x = write_strings_xliff(sheet, "en", "fr");
    CHECK(x.find("source-language=\"en\" target-language=\"fr\"") != std::string::npos);
    CHECK(x.find("<source>Fish &amp; &lt;chips&gt;</source>") != std::string::npos);
    CHECK(x.find("<target state=\"needs-translation\"></target>") != std::string::npos);
    auto back = parse_strings_xliff(x);
    REQUIRE(back);
    CHECK(back->locales == std::vector<std::string>{"fr"});
    CHECK(back->keys == sheet.keys);
    CHECK(value(*back, "amp") == "Poisson & <frites>");
    CHECK(value(*back, "multi") == "ligne un\nligne deux");
    CHECK(value(*back, "menu.start") == "Démarrer");
    CHECK_FALSE(value(*back, "menu.quit").has_value());
    CHECK(back->skipped == 2);
}

TEST_CASE("strings xliff: tool-written 1.2 and 2.0 files, inline markup, groups and refusals (ADR-1002)") {
    const std::string v12 = "\xEF\xBB\xBF<?xml version='1.0'?>\n<!-- from a CAT tool -->\n"
                            "<xliff version='1.2'><file source-language='en' target-language='de' datatype='plaintext' original='x'>"
                            "<header><note>hi</note></header><body><group id='g'>"
                            "<trans-unit id='1' resname='hud.score'><source>Score</source><target state='final'>Punkte <g id='b'>jetzt</g><x id='p'/>!</target></trans-unit>"
                            "</group><trans-unit id='hud.lives'><source>Lives</source><target><![CDATA[Leben <3]]> &#x263A;&#65;</target></trans-unit>"
                            "<trans-unit id='hud.new'><source>New</source><target state='new'>Neu</target></trans-unit>"
                            "</body></file></xliff>";
    auto a = parse_strings_xliff(v12);
    REQUIRE(a);
    CHECK(a->locales == std::vector<std::string>{"de"});
    CHECK(a->keys == std::vector<std::string>{"hud.score", "hud.lives", "hud.new"});
    CHECK(value(*a, "hud.score") == "Punkte jetzt!");
    CHECK(value(*a, "hud.lives") == "Leben <3 \xE2\x98\xBA" "A");
    CHECK_FALSE(value(*a, "hud.new").has_value());

    const std::string v20 = "<xliff xmlns='urn:oasis:names:tc:xliff:document:2.0' version='2.0' srcLang='en' trgLang='ja'><file id='f'>"
                            "<unit id='greet'><segment state='translated'><source>Hello</source><target>こんにちは</target></segment></unit>"
                            "<group id='g'><unit id='bye'><segment state='initial'><source>Bye</source><target>x</target></segment></unit></group>"
                            "<unit id='two'><segment><source>A.</source><target>あ。</target></segment><ignorable><source> </source><target> </target></ignorable>"
                            "<segment><source>B.</source><target>い。</target></segment></unit>"
                            "</file></xliff>";
    auto b = parse_strings_xliff(v20, "ja-JP");
    REQUIRE(b);
    CHECK(b->locales == std::vector<std::string>{"ja-JP"});
    CHECK(value(*b, "greet") == "こんにちは");
    CHECK_FALSE(value(*b, "bye").has_value());
    CHECK(value(*b, "two") == "あ。 い。");

    CHECK_FALSE(parse_strings_xliff("<!DOCTYPE x [<!ENTITY a 'b'>]><xliff version='1.2'/>", "fr"));
    CHECK_FALSE(parse_strings_xliff("<xliff version='1.2'><file><body><trans-unit id='a'><target>&bogus;</target></trans-unit></body></file></xliff>", "fr"));
    CHECK_FALSE(parse_strings_xliff("<xliff version='1.2'><file><body></file></xliff>", "fr"));
    CHECK_FALSE(parse_strings_xliff("<root/>", "fr"));
    CHECK_FALSE(parse_strings_xliff("<xliff version='1.2'><file><body><trans-unit id='a'/><trans-unit id='a'/></body></file></xliff>", "fr"));
}

TEST_CASE("strings exchange: format from file name and import into a table (ADR-1002)") {
    CHECK(exchange_format_for("a/b/strings.CSV") == ExchangeFormat::Csv);
    CHECK(exchange_format_for("fr.po") == ExchangeFormat::Po);
    CHECK(exchange_format_for("game.pot") == ExchangeFormat::Po);
    CHECK(exchange_format_for("fr.xlf") == ExchangeFormat::Xliff);
    CHECK(exchange_format_for("fr.XLIFF") == ExchangeFormat::Xliff);
    CHECK_FALSE(exchange_format_for("fr.json").has_value());
    CHECK_FALSE(exchange_format_for("noext").has_value());

    auto sheet = parse_strings_exchange(ExchangeFormat::Po, write_strings_po(sample(), "en", "fr"));
    REQUIRE(sheet);
    SheetImport rep;
    auto doc = apply_strings_sheet(R"({"strings":{"menu":{"start":"Ancien"}}})", *sheet, "fr", rep);
    REQUIRE(doc);
    CHECK(rep.changed == 1);
    CHECK(rep.added == 2); // multi, amp
    auto t = StringTable::parse(*doc);
    REQUIRE(t);
    CHECK(*t->find("menu.start") == "Démarrer");
    CHECK(t->find("menu.quit") == nullptr); // untranslated entries never create strings
}

TEST_CASE("localization: unused_message_keys finds keys no source mentions (ADR-1169)") {
    const StringTable en = table(R"({"strings": {
        "menu": {"start": "Start", "quit": "Quit", "credits": "Credits"},
        "coins": {"one": "{count} coin", "other": "{count} coins"},
        "item": {"sword": "Sword", "shield": "Shield"},
        "gate": {"bye": "Bye"},
        "hud": {"saved": "Saved", "title": "Title"},
        "old": {"banner": "Gone"}}})");
    const std::vector<std::string> keys = en.message_keys();
    const std::string_view luau = R"lua(
        self.entity:set_text_key("menu.start")
        print(loc.plural('coins', 3), loc.text("item." .. id)) -- it's a prefix
        local s = "unterminated
    )lua";
    const std::string_view scene = R"({"UiText": {"key": "hud.title", "text": "Title"}})";
    const std::string_view dialogue = "Guard: Don't come back. #id=gate.bye\n";
    const std::vector<std::string_view> sources{luau, scene, dialogue};
    const std::vector<std::string> used{"hud.saved"};
    const auto unused = unused_message_keys(keys, sources, used);
    CHECK(unused == std::vector<std::string>{"menu.credits", "menu.quit", "old.banner"});
    // With nothing to look at, every key is unused; an empty table has none.
    CHECK(unused_message_keys(keys, {}).size() == keys.size());
    CHECK(unused_message_keys({}, sources).empty());
    // A prefix only counts with a trailing '.' or '_', and must be shorter than the key.
    const std::vector<std::string_view> partial{R"("menu")", R"("old.banner.")"};
    CHECK(unused_message_keys(keys, partial).size() == keys.size());
}

TEST_CASE("localization: PO plural entries map msgstr[i] to CLDR categories (ADR-1170)") {
    auto po = [](std::string_view lang, std::string_view forms, std::string_view body) {
        std::string out = "msgid \"\"\nmsgstr \"\"\n\"Language: " + std::string(lang) + "\\n\"\n";
        if (!forms.empty()) out += "\"Plural-Forms: " + std::string(forms) + "\\n\"\n";
        return out + "\n" + std::string(body);
    };
    // Russian: three gettext forms; CLDR's fourth category, "other" (fractions), takes the last.
    const auto ru = parse_strings_po(po("ru",
        "nplurals=3; plural=(n%10==1 && n%100!=11 ? 0 : n%10>=2 && n%10<=4 && (n%100<10 || n%100>=20) ? 1 : 2);",
        "msgctxt \"coins\"\nmsgid \"{count} coin\"\nmsgid_plural \"{count} coins\"\n"
        "msgstr[0] \"{count} монета\"\nmsgstr[1] \"{count} монеты\"\nmsgstr[2] \"{count} монет\"\n\n"
        "msgctxt \"menu.start\"\nmsgid \"Start\"\nmsgstr \"Начать\"\n"));
    REQUIRE(ru);
    CHECK(ru->locales == std::vector<std::string>{"ru"});
    CHECK(ru->keys == std::vector<std::string>{"coins.one", "coins.few", "coins.many", "coins.other", "menu.start"});
    CHECK(value(*ru, "coins.one") == "{count} монета");
    CHECK(value(*ru, "coins.few") == "{count} монеты");
    CHECK(value(*ru, "coins.many") == "{count} монет");
    CHECK(value(*ru, "coins.other") == "{count} монет");
    CHECK(value(*ru, "menu.start") == "Начать");

    // Arabic: six forms in gettext's usual order line up with zero, one, two, few, many, other.
    const auto ar = parse_strings_po(po("ar",
        "nplurals=6; plural=n==0 ? 0 : n==1 ? 1 : n==2 ? 2 : n%100>=3 && n%100<=10 ? 3 : n%100>=11 ? 4 : 5;",
        "msgctxt \"d\"\nmsgid \"day\"\nmsgid_plural \"days\"\nmsgstr[0] \"z\"\nmsgstr[1] \"o\"\nmsgstr[2] \"t\"\n"
        "msgstr[3] \"f\"\nmsgstr[4] \"m\"\nmsgstr[5] \"x\"\n"));
    REQUIRE(ar);
    CHECK(ar->keys == std::vector<std::string>{"d.zero", "d.one", "d.two", "d.few", "d.many", "d.other"});
    CHECK(value(*ar, "d.other") == "x");

    // The formula decides, not the order: a file that lists "other" first still maps correctly.
    const auto en = parse_strings_po(po("en", "nplurals=2; plural=(n != 1) ? 0 : 1;",
        "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[0] \"many\"\nmsgstr[1] \"single\"\n"));
    REQUIRE(en);
    CHECK(value(*en, "c.one") == "single");
    CHECK(value(*en, "c.other") == "many");

    // Japanese has one form, "other". Empty forms and fuzzy entries are skipped.
    const auto ja = parse_strings_po(po("ja", "nplurals=1; plural=0;",
        "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[0] \"{count}枚\"\n\n"
        "#, fuzzy\nmsgctxt \"f\"\nmsgid \"f\"\nmsgid_plural \"fs\"\nmsgstr[0] \"guess\"\n"));
    REQUIRE(ja);
    CHECK(ja->keys == std::vector<std::string>{"c.other", "f.other"});
    CHECK(value(*ja, "c.other") == "{count}枚");
    CHECK_FALSE(value(*ja, "f.other").has_value());
    CHECK(ja->skipped == 1);

    // A 100 000-term chain built a tree as deep as it was long, and evaluating it overflowed the
    // stack (ADR-1329). It is rejected; Arabic's formula above stays well inside the limit.
    std::string chain = "nplurals=2; plural=n";
    for (int i = 0; i < 100000; ++i) chain += "+n";
    chain += ";";
    const auto long_chain = parse_strings_po(po("en", chain, "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[0] \"a\"\nmsgstr[1] \"b\"\n"));
    REQUIRE_FALSE(long_chain);
    CHECK(long_chain.error().message.find("too long") != std::string::npos);
    const auto en_empty = parse_strings_po(po("en", "nplurals=2; plural=n != 1;",
        "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[0] \"\"\nmsgstr[1] \"cs\"\n"));
    REQUIRE(en_empty);
    CHECK_FALSE(value(*en_empty, "c.one").has_value());
    CHECK(en_empty->skipped == 1);

    // Errors: no target language, form count that does not fit without a header, a broken
    // formula, forms out of order, msgstr[] without msgid_plural and plain msgstr in a plural entry.
    const std::string_view entry = "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[0] \"a\"\nmsgstr[1] \"b\"\n";
    CHECK_FALSE(parse_strings_po(entry));
    CHECK_FALSE(parse_strings_po(po("ru", "", entry)));
    CHECK_FALSE(parse_strings_po(po("en", "nplurals=2; plural=(n != ;", entry)));
    CHECK_FALSE(parse_strings_po(po("en", "nplurals=2; plural=n != 1;",
        "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr[1] \"a\"\nmsgstr[0] \"b\"\n")));
    CHECK_FALSE(parse_strings_po(po("en", "", "msgctxt \"c\"\nmsgid \"c\"\nmsgstr[0] \"a\"\n")));
    CHECK_FALSE(parse_strings_po(po("en", "", "msgctxt \"c\"\nmsgid \"c\"\nmsgid_plural \"cs\"\nmsgstr \"a\"\n")));
    CHECK_FALSE(parse_strings_po(po("en", "nplurals=2; plural=((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((n))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))));", entry)));

    // Applied to a table, the plural keys become one plural message.
    REQUIRE(ru);
    SheetImport rep;
    const auto doc = apply_strings_sheet("", *ru, "ru", rep);
    REQUIRE(doc);
    const auto t = StringTable::parse(*doc);
    REQUIRE(t);
    CHECK(t->message_keys() == std::vector<std::string>{"coins", "menu.start"});
}

TEST_CASE("localization: translator notes travel through tables, CSV, PO and XLIFF (ADR-1171)") {
    const StringTable en = table(R"({"strings": {"menu": {"start": "Start", "quit": "Quit"},
        "coins": {"one": "{count} coin", "other": "{count} coins"}},
        "notes": {"menu.start": "Title screen button.\nAbout 10 letters.", "coins": "HUD counter, \"count\" is a number"}})");
    REQUIRE(en.note("menu.start"));
    CHECK(*en.note("menu.start") == "Title screen button.\nAbout 10 letters.");
    REQUIRE(en.note("coins.one")); // a plural form uses its message's note
    CHECK(*en.note("coins.other") == "HUD counter, \"count\" is a number");
    CHECK_FALSE(en.note("menu.quit"));
    CHECK(en.note("menu.start.other")); // read as a plural form of "menu.start"
    CHECK_FALSE(en.note("menu.start.label"));
    CHECK(en.note_count() == 2);
    CHECK_FALSE(StringTable::parse(R"({"strings": {}, "notes": []})"));
    CHECK_FALSE(StringTable::parse(R"({"strings": {}, "notes": {"a": 1}})"));

    const StringTable fr = table(R"({"strings": {"menu": {"start": "Jouer"}}, "notes": {"menu.quit": "French-only note"}})");
    const StringsSheet sheet = sheet_from_tables({{"en", &en}, {"fr", &fr}});
    REQUIRE(sheet.notes.size() == sheet.keys.size());
    CHECK(sheet.keys == std::vector<std::string>{"coins.one", "coins.other", "menu.quit", "menu.start"});
    CHECK(sheet_note(sheet, 0) == "HUD counter, \"count\" is a number");
    CHECK(sheet_note(sheet, 2) == "French-only note"); // the first table with a note
    CHECK(sheet_note(sheet, 3) == "Title screen button.\nAbout 10 letters.");
    CHECK(sheet_from_tables({{"fr", &fr}}).notes.empty()); // its note is on a key it lacks
    const StringTable plain = table(R"({"strings": {"a": "b"}})");
    CHECK(sheet_from_tables({{"en", &plain}}).notes.empty());

    // CSV: a "note" column after "key"; it is read back and is not a locale.
    const std::string csv = write_strings_csv(sheet);
    CHECK(csv.find("key,note,en,fr\r\n") != std::string::npos);
    CHECK(write_strings_csv(sheet_from_tables({{"en", &plain}})).find("note") == std::string::npos);
    auto c = parse_strings_csv(csv);
    REQUIRE(c);
    CHECK(c->locales == std::vector<std::string>{"en", "fr"});
    CHECK(c->notes == sheet.notes);
    CHECK(value(*c, "menu.start") == "Start");
    // The note column may sit anywhere and be called "Note".
    auto moved = parse_strings_csv("key,fr,Note\nmenu.start,Jouer,Button\nmenu.quit,,\n");
    REQUIRE(moved);
    CHECK(moved->locales == std::vector<std::string>{"fr"});
    CHECK(moved->notes == std::vector<std::string>{"Button", ""});

    // PO: one "#." line per note line, read back; Gamut's no-source marker is not a note.
    const std::string po = write_strings_po(sheet, "en", "fr");
    CHECK(po.find("#. Title screen button.\n#. About 10 letters.\nmsgctxt \"menu.start\"") != std::string::npos);
    auto p = parse_strings_po(po);
    REQUIRE(p);
    CHECK(p->notes == sheet.notes);
    const StringTable nosrc = table(R"({"strings": {"only": "Seul"}})");
    auto p2 = parse_strings_po(write_strings_po(sheet_from_tables({{"en", &plain}, {"fr", &nosrc}}), "en", "fr"));
    REQUIRE(p2);
    CHECK(p2->notes.empty());

    // XLIFF 1.2 writes <note>; 1.2 and 2.0 notes are read.
    const std::string xlf = write_strings_xliff(sheet, "en", "fr");
    CHECK(xlf.find("<note>HUD counter, \"count\" is a number</note>") != std::string::npos);
    auto x = parse_strings_xliff(xlf);
    REQUIRE(x);
    CHECK(x->notes == sheet.notes);
    auto x2 = parse_strings_xliff(R"(<xliff version="2.0" srcLang="en" trgLang="de"><file id="f">
        <unit id="a"><notes><note>first</note><note>second</note></notes><segment><source>A</source><target>Ah</target></segment></unit>
        <unit id="b"><segment><source>B</source><target>Bh</target></segment></unit></file></xliff>)");
    REQUIRE(x2);
    CHECK(x2->notes == std::vector<std::string>{"first\nsecond", ""});

    // Importing a sheet never touches notes; set_table_note edits them.
    SheetImport rep;
    auto applied = apply_strings_sheet(R"({"strings": {}, "notes": {"menu.start": "keep"}})", *c, "fr", rep);
    REQUIRE(applied);
    auto t = StringTable::parse(*applied);
    REQUIRE(t);
    REQUIRE(t->note("menu.start"));
    CHECK(*t->note("menu.start") == "keep");
    auto edited = set_table_note(R"({"name": "English", "strings": {"a": "A"}})", "a", std::string("Shown on the map"));
    REQUIRE(edited);
    auto te = StringTable::parse(*edited);
    REQUIRE(te);
    CHECK(te->display_name() == "English");
    REQUIRE(te->note("a"));
    CHECK(*te->note("a") == "Shown on the map");
    auto cleared = set_table_note(*edited, "a", std::nullopt);
    REQUIRE(cleared);
    CHECK(cleared->find("notes") == std::string::npos);
    CHECK_FALSE(set_table_note("[]", "a", std::string("x")));
    CHECK_FALSE(set_table_note("{}", "", std::string("x")));
}

TEST_CASE("localization: rename_table_key moves a key, its plural forms and its note (ADR-1172)") {
    const std::string doc = R"({"name": "English", "strings": {"menu": {"start": "Start", "quit": "Quit"},
        "coins": {"one": "{count} coin", "other": "{count} coins"}, "coinsx": "not a form"},
        "notes": {"coins": "HUD counter", "menu.start": "Button"}})";
    auto r = rename_table_key(doc, "menu.start", "title.play");
    REQUIRE(r);
    StringTable t = table(*r);
    CHECK(t.display_name() == "English");
    CHECK_FALSE(t.find("menu.start"));
    REQUIRE(t.find("title.play"));
    CHECK(*t.find("title.play") == "Start");
    CHECK(*t.find("menu.quit") == "Quit");
    REQUIRE(t.note("title.play"));
    CHECK(*t.note("title.play") == "Button");
    CHECK_FALSE(t.note("menu.start"));

    auto p = rename_table_key(doc, "coins", "loot");
    REQUIRE(p);
    t = table(*p);
    CHECK(*t.find("loot.one") == "{count} coin");
    CHECK(*t.find("loot.other") == "{count} coins");
    CHECK(*t.find("coinsx") == "not a form"); // a longer key with the same start stays
    CHECK_FALSE(t.has_message("coins"));
    REQUIRE(t.note("loot.one"));
    CHECK(*t.note("loot.one") == "HUD counter");

    // One form alone: the message's note stays with the message.
    auto one = rename_table_key(doc, "coins.one", "coins.few");
    REQUIRE(one);
    t = table(*one);
    CHECK(*t.find("coins.few") == "{count} coin");
    CHECK_FALSE(t.find("coins.one"));
    CHECK(*t.note("coins.other") == "HUD counter");

    // Missing key: unchanged. Clashes and bad names: errors.
    auto none = rename_table_key(doc, "nope", "x");
    REQUIRE(none);
    CHECK(*none == doc);
    CHECK_FALSE(rename_table_key(doc, "menu.start", "menu.quit"));
    CHECK_FALSE(rename_table_key(doc, "menu.start", "coins"));        // a plural message
    CHECK_FALSE(rename_table_key(doc, "menu.start", "menu.start"));
    CHECK_FALSE(rename_table_key(doc, "menu.start", ""));
    CHECK_FALSE(rename_table_key(doc, "menu.start", "menu."));
    CHECK_FALSE(rename_table_key("[]", "a", "b"));
    auto blank = rename_table_key("", "a", "b");
    REQUIRE(blank);
    CHECK(blank->empty());
}

TEST_CASE("strings xliff: inline codes that stand for placeholders are kept (ADR-1173)") {
    auto v12 = parse_strings_xliff(
        R"(<xliff version="1.2"><file source-language="en" target-language="de"><body>
        <trans-unit id="a"><source>x</source><target><x id="1" equiv-text="{count}"/> Münzen</target></trans-unit>
        <trans-unit id="b"><source>x</source><target>Hallo <ph id="1">{name}</ph><ph id="2">&lt;br/&gt;</ph>!</target></trans-unit>
        <trans-unit id="c"><source>x</source><target><bpt id="1">&lt;b&gt;</bpt>fett<ept id="1">&lt;/b&gt;</ept> <x id="2"/>%s</target></trans-unit>
        <trans-unit id="d"><source>x</source><target><ph id="1">{a}{b}</ph>.</target></trans-unit>
        </body></file></xliff>)");
    REQUIRE(v12);
    CHECK(value(*v12, "a") == "{count} Münzen");
    CHECK(value(*v12, "b") == "Hallo {name}!");          // the <br/> code is dropped
    CHECK(value(*v12, "c") == "fett %s");                // markup and a bare <x/> are dropped
    CHECK(value(*v12, "d") == ".");                      // not one placeholder
    auto v20 = parse_strings_xliff(
        R"(<xliff version="2.0" srcLang="en" trgLang="fr"><file id="f">
        <unit id="a"><segment><source>x</source><target><ph id="1" equiv="{count}" disp="{count}"/> pièces</target></segment></unit>
        <unit id="b"><segment><source>x</source><target><ph id="1" disp="{who}"/> <pc id="2">gagne</pc></target></segment></unit>
        </file></xliff>)");
    REQUIRE(v20);
    CHECK(value(*v20, "a") == "{count} pièces");
    CHECK(value(*v20, "b") == "{who} gagne");
}

TEST_CASE("localization: placeholder_mismatches compares {name} placeholders with the source (ADR-1174)") {
    CHECK(text_placeholders("Hi {name}, {count} new {{not}} {name}") == std::vector<std::string>{"count", "name"});
    CHECK(text_placeholders("{{}} and { open").empty());
    CHECK(text_placeholders("{}") == std::vector<std::string>{""});
    const StringTable en = table(R"({"strings": {"hi": "Hi {name}", "ok": "OK {a}{b}", "same": "{x}", "only": "{y}",
        "coins": {"one": "a coin", "other": "{count} coins"}, "lives": {"one": "{count} life", "other": "{count} lives"}}})");
    const StringTable de = table(R"({"strings": {"hi": "Hallo {nmae}", "ok": "OK {b}", "same": "{x} {x}",
        "coins": {"one": "{count} Münze", "other": "{count} Münzen"}, "lives": {"one": "ein Leben", "other": "Leben"}, "extra": "{z}"}})");
    const auto bad = placeholder_mismatches(en, de);
    REQUIRE(bad.size() == 3);
    CHECK(bad[0].key == "hi");
    CHECK(bad[0].missing == std::vector<std::string>{"name"});
    CHECK(bad[0].extra == std::vector<std::string>{"nmae"});
    CHECK(bad[1].key == "lives"); // no form of the translation has {count}
    CHECK(bad[1].missing == std::vector<std::string>{"count"});
    CHECK(bad[1].extra.empty());
    CHECK(bad[2].key == "ok");
    CHECK(bad[2].missing == std::vector<std::string>{"a"});
    CHECK(placeholder_mismatches(en, en).empty());
}

TEST_CASE("localization: PO export writes plural messages as gettext plural entries (ADR-1181)") {
    StringsSheet sheet;
    sheet.locales = {"en", "ru"};
    sheet.keys = {"coins.few", "coins.many", "coins.one", "coins.other", "menu.other", "menu.start"};
    sheet.cells = {{std::nullopt, std::string("{count} монеты")},
                   {std::nullopt, std::string("{count} монет")},
                   {std::string("{count} coin"), std::string("{count} монета")},
                   {std::string("{count} coins"), std::string("{count} монет")},
                   {std::string("Other"), std::string("Другое")},
                   {std::string("Start"), std::nullopt}};
    sheet.notes = {"", "", "Shown in the shop", "", "", ""};
    const std::string po = write_strings_po(sheet, "en", "ru");
    CHECK(po.find("Plural-Forms: nplurals=3;") != std::string::npos);
    CHECK(po.find("#. Shown in the shop\nmsgctxt \"coins\"\nmsgid \"{count} coin\"\nmsgid_plural \"{count} coins\"\n"
                  "msgstr[0] \"{count} монета\"\nmsgstr[1] \"{count} монеты\"\nmsgstr[2] \"{count} монет\"\n") != std::string::npos);
    CHECK(po.find("msgctxt \"coins.one\"") == std::string::npos);
    CHECK(po.find("msgctxt \"menu.other\"") != std::string::npos); // one category is not a plural message
    // Reading it back gives the same keys and texts.
    auto back = parse_strings_po(po);
    REQUIRE(back);
    CHECK(value(*back, "coins.one") == "{count} монета");
    CHECK(value(*back, "coins.few") == "{count} монеты");
    CHECK(value(*back, "coins.many") == "{count} монет");
    CHECK(value(*back, "coins.other") == "{count} монет");
    CHECK(value(*back, "menu.other") == "Другое");
    CHECK(back->notes.size() == back->keys.size());

    // A Russian "other" (fractions) that differs from "many" cannot share msgstr[2]: separate entries.
    StringsSheet frac = sheet;
    frac.cells[3][1] = std::string("{count} монеты (дробь)");
    const std::string po2 = write_strings_po(frac, "en", "ru");
    CHECK(po2.find("msgid_plural") == std::string::npos);
    CHECK(po2.find("msgctxt \"coins.other\"") != std::string::npos);

    // Japanese: one form, filled from "other".
    StringsSheet ja;
    ja.locales = {"en", "ja"};
    ja.keys = {"coins.one", "coins.other"};
    ja.cells = {{std::string("{count} coin"), std::nullopt}, {std::string("{count} coins"), std::string("コイン{count}枚")}};
    const std::string po3 = write_strings_po(ja, "en", "ja");
    CHECK(po3.find("Plural-Forms: nplurals=1; plural=0;") != std::string::npos);
    CHECK(po3.find("msgid_plural \"{count} coins\"\nmsgstr[0] \"コイン{count}枚\"\n") != std::string::npos);
    auto ja_back = parse_strings_po(po3);
    REQUIRE(ja_back);
    CHECK(value(*ja_back, "coins.other") == "コイン{count}枚");

    // Untranslated plural entries and templates.
    StringsSheet empty = sheet;
    for (auto& row : empty.cells) row[1].reset();
    const std::string po4 = write_strings_po(empty, "en", "ru");
    CHECK(po4.find("msgstr[0] \"\"\nmsgstr[1] \"\"\nmsgstr[2] \"\"\n") != std::string::npos);
    CHECK(write_strings_po(sheet, "en", "").find("msgid_plural") == std::string::npos); // .pot keeps separate keys
    // A language without a table entry keeps separate entries.
    StringsSheet cy = ja;
    cy.locales = {"en", "cy"};
    CHECK(write_strings_po(cy, "en", "cy").find("msgid_plural") == std::string::npos);
}
