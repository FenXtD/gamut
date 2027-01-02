// SPDX-License-Identifier: Apache-2.0
// Find and replace in files (ADR-1144).
#include "doctest.h"
#include "gamut/core/text_search.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <ostream>
#include <string>
#include <thread>

using namespace gamut;
namespace ts = gamut::text_search;

namespace {

struct Folder {
    fs::Path root;
    Folder() {
        root = std::filesystem::temp_directory_path() / ("gamut_text_search_" + std::to_string(std::hash<std::string>{}(
                                                                                     std::to_string(reinterpret_cast<std::uintptr_t>(this)))));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
    }
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    void put(const std::string& rel, std::string_view text) const {
        std::filesystem::create_directories((root / rel).parent_path());
        REQUIRE(fs::write_text_atomic(root / rel, text).ok());
    }
    [[nodiscard]] std::string get(const std::string& rel) const { return fs::read_text(root / rel).value(); }
};

ts::Options query(std::string q) {
    ts::Options o;
    o.query = std::move(q);
    return o;
}

} // namespace

TEST_CASE("text search: plain matches with lines, columns, case and whole words") {
    const std::string text = "local Health = 10\r\nfunction Player:heal(n)\n    self.health += n -- healthy\n";
    auto m = ts::find_in_text(text, query("health"), "player.luau");
    REQUIRE(m.ok());
    REQUIRE(m->size() == 3);
    CHECK((*m)[0].file == "player.luau");
    CHECK((*m)[0].line == 1);
    CHECK((*m)[0].column == 7);
    CHECK((*m)[0].length == 6);
    CHECK((*m)[0].text == "local Health = 10"); // the \r is not part of the line
    CHECK((*m)[1].line == 3);
    CHECK((*m)[1].column == 10);
    CHECK((*m)[2].column == 25);

    auto o = query("health");
    o.match_case = true;
    CHECK(ts::find_in_text(text, o).value().size() == 2);
    o.whole_word = true;
    auto w = ts::find_in_text(text, o).value();
    REQUIRE(w.size() == 1); // "healthy" is not the word
    CHECK(w[0].line == 3);
    CHECK(w[0].text_offset == 9);

    // Non-overlapping, left to right; no match on an empty query or a multi-line one.
    CHECK(ts::find_in_text("aaaa", query("aa")).value().size() == 2);
    CHECK_FALSE(ts::find_in_text("x", query("")).ok());
    CHECK_FALSE(ts::find_in_text("x", query("a\nb")).ok());
}

TEST_CASE("text search: regular expressions, invalid ones and long lines") {
    auto o = query(R"re(emit\("(\w+)")re");
    o.regex = true;
    auto m = ts::find_in_text("self:emit(\"died\")\nself:EMIT(\"won\")\n", o);
    REQUIRE(m.ok());
    CHECK(m->size() == 2); // case-insensitive by default
    o.match_case = true;
    CHECK(ts::find_in_text("self:emit(\"died\")\nself:EMIT(\"won\")\n", o).value().size() == 1);

    auto bad = query("(unclosed");
    bad.regex = true;
    const auto st = ts::validate(bad);
    REQUIRE_FALSE(st.ok());
    CHECK(st.error().message.find("invalid regular expression") != std::string::npos);

    auto empty = query("x*"); // empty matches are not reported
    empty.regex = true;
    CHECK(ts::find_in_text("abc", empty).value().empty());

    const std::string line = std::string(5000, 'a') + "needle" + std::string(5000, 'b');
    auto l = ts::find_in_text(line, query("needle")).value();
    REQUIRE(l.size() == 1);
    CHECK(l[0].column == 5001);
    CHECK(l[0].text.size() <= 410);
    CHECK(l[0].text.substr(l[0].text_offset, 6) == "needle");
}

TEST_CASE("text search: files under a folder, skipping binaries, derived folders and big files") {
    Folder f;
    f.put("scripts/b.luau", "print('coin')\n");
    f.put("scripts/a.luau", "-- coin counter\nlocal coins = 0\n");
    f.put("scenes/level.vscene", "{\"name\": \"Coin\"}\n");
    f.put(".gamut/cache/x.json", "coin");      // derived data
    f.put("build/out.txt", "coin");            // the project's build output
    f.put("assets/build/notes.txt", "coin");   // a nested folder named build is content
    f.put("scripts/.a.luau.vbak1", "coin");    // save backups
    f.put("big.txt", std::string(2000, 'x') + "coin");
    std::string binary = "coin";
    binary.push_back('\0');
    f.put("image.png", binary);

    auto o = query("coin");
    o.max_file_bytes = 1000;
    auto r = ts::find_in_files(f.root, o);
    REQUIRE(r.ok());
    std::vector<std::string> files;
    for (const auto& m : r->matches) files.push_back(m.file);
    CHECK(files == std::vector<std::string>{"assets/build/notes.txt", "scenes/level.vscene", "scripts/a.luau", "scripts/a.luau",
                                            "scripts/b.luau"});
    CHECK(r->files_matched == 4);
    CHECK(r->files_skipped == 2); // big.txt, image.png
    CHECK_FALSE(r->truncated);

    o.include = {"*.luau"};
    CHECK(ts::find_in_files(f.root, o).value().matches.size() == 3);
    o.include = {"vscene", "LUAU"};
    CHECK(ts::find_in_files(f.root, o).value().matches.size() == 4);
    o.include.clear();
    o.max_matches = 2;
    auto t = ts::find_in_files(f.root, o).value();
    CHECK(t.matches.size() == 2);
    CHECK(t.truncated);

    std::atomic<bool> stop{true};
    auto c = ts::find_in_files(f.root, o, &stop);
    REQUIRE_FALSE(c.ok());
    CHECK(c.error().code == ErrorCode::Cancelled);
    CHECK_FALSE(ts::find_in_files(f.root / "missing", o).ok());
}

TEST_CASE("text search: replace in text and in files") {
    std::size_t n = 0;
    CHECK(ts::replace_in_text("Coin coin\r\ncoins\n", query("coin"), "gem", &n).value() == "gem gem\r\ngems\n");
    CHECK(n == 3);
    auto word = query("coin");
    word.whole_word = true;
    CHECK(ts::replace_in_text("coin coins", word, "gem").value() == "gem coins");
    auto re = query(R"re(emit\("(\w+)"\))re");
    re.regex = true;
    CHECK(ts::replace_in_text("emit(\"died\") emit(\"won\")", re, "send(\"on_$1\") $$").value() ==
          "send(\"on_died\") $ send(\"on_won\") $");

    Folder f;
    f.put("a.luau", "coin\n");
    f.put("b.luau", "coin coin\n");
    f.put("c.luau", "gem\n");
    auto r = ts::replace_in_files(f.root, query("coin"), "gem", {"b.luau", "c.luau"});
    REQUIRE(r.ok());
    CHECK(r->files == std::vector<std::string>{"b.luau"});
    CHECK(r->replacements == 2);
    CHECK(f.get("a.luau") == "coin\n"); // not in the list
    CHECK(f.get("b.luau") == "gem gem\n");
    r = ts::replace_in_files(f.root, query("coin"), "gem");
    REQUIRE(r.ok());
    CHECK(r->files == std::vector<std::string>{"a.luau"});
    CHECK(f.get("a.luau") == "gem\n");
}

TEST_CASE("text search: case folding beyond ASCII (ADR-1201)") {
    // Latin-1, Latin Extended-A, Greek and Cyrillic letters match their other case.
    const std::string text = "title = \"CAFÉ Ünder\"\nname = \"Łódź\"\ngreeting = \"ΣΟΦΙΑ\"\nhero = \"ПРИВЕТ мир\"\n";
    auto m = ts::find_in_text(text, query("café"));
    REQUIRE(m.value().size() == 1);
    CHECK(m.value()[0].column == 10);
    CHECK(m.value()[0].length == 5); // bytes: É is two
    CHECK(ts::find_in_text(text, query("ünder")).value().size() == 1);
    CHECK(ts::find_in_text(text, query("ŁÓDŹ")).value().size() == 1);
    CHECK(ts::find_in_text(text, query("σοφια")).value().size() == 1);
    CHECK(ts::find_in_text(text, query("привет")).value().size() == 1);
    CHECK(ts::find_in_text(text, query("МИР")).value().size() == 1);
    // Match Case still compares exactly; whole words treat these letters as word characters.
    auto exact = query("café");
    exact.match_case = true;
    CHECK(ts::find_in_text(text, exact).value().empty());
    auto word = query("caf");
    word.whole_word = true;
    CHECK(ts::find_in_text(text, word).value().empty());
    // Matches advance by characters, so a needle never starts inside a multi-byte letter.
    CHECK(ts::find_in_text("éé", query("É")).value().size() == 2);
    // Invalid UTF-8 still matches byte for byte.
    CHECK(ts::find_in_text(std::string("a\xff" "b"), query(std::string("\xff" "B"))).value().size() == 1);
}

TEST_CASE("text search: full case folding and more scripts (ADR-1374)") {
    // ß and ẞ fold to ss, both ways, and only whole: half of ß never matches.
    const std::string text = "street = \"Straße\"\nshout = \"STRASSE\"\ncap = \"GROẞ\"\n";
    CHECK(ts::find_in_text(text, query("strasse")).value().size() == 2);
    CHECK(ts::find_in_text(text, query("STRAßE")).value().size() == 2);
    CHECK(ts::find_in_text(text, query("groß")).value().size() == 1);
    CHECK(ts::find_in_text(text, query("grass")).value().empty());
    auto m = ts::find_in_text("Maß", query("mass"));
    REQUIRE(m.value().size() == 1);
    CHECK(m.value()[0].column == 1);
    CHECK(m.value()[0].length == 4); // M, a and the two bytes of ß
    CHECK(ts::find_in_text("Maß", query("mas")).value().empty()); // would end inside ß
    CHECK(ts::find_in_text("ß", query("s")).value().empty());
    // Ligatures fold to their letters.
    CHECK(ts::find_in_text("the \xEF\xAC\x81rst ofﬂine", query("first")).value().size() == 1);
    CHECK(ts::find_in_text("offline", query("oﬄine")).value().size() == 1);
    // Vietnamese (Latin Extended Additional), Latin Extended-B, Cyrillic Supplement, Armenian,
    // Georgian and fullwidth letters match their other case.
    CHECK(ts::find_in_text("Tiếng Việt", query("TIẾNG VIỆT")).value().size() == 1);
    CHECK(ts::find_in_text("ǍǞȘ", query("ǎǟș")).value().size() == 1);
    CHECK(ts::find_in_text("ԀҐӘ", query("ԁґә")).value().size() == 1);
    CHECK(ts::find_in_text("ՀԱՅԵՐԵՆ", query("հայերեն")).value().size() == 1);
    CHECK(ts::find_in_text("ᲥᲐᲠᲗᲣᲚᲘ", query("ქართული")).value().size() == 1);
    CHECK(ts::find_in_text("ＧＡＭＵＴ", query("ｇａｍｕｔ")).value().size() == 1);
    CHECK(ts::find_in_text("10 µs", query("ΜS")).value().size() == 1); // micro sign is mu
    // The irregular pairs (ADR-1401): Vietnamese Ơ and Ư, Azerbaijani Ə, Ɓ, Ƞ, and Greek Ϲ and Ϻ.
    CHECK(ts::find_in_text("Ưu tiên Ở Đây Ơi", query("ưu tiên ở đây ơi")).value().size() == 1);
    CHECK(ts::find_in_text("ƏLİFBA Ɓ Ƞ", query("əlİfba ɓ ƞ")).value().size() == 1);
    CHECK(ts::find_in_text("ϹϺ", query("ϲϻ")).value().size() == 1);
    // Match Case still compares exactly.
    auto exact = query("strasse");
    exact.match_case = true;
    CHECK(ts::find_in_text(text, exact).value().empty());
    // Replace keeps the original text around a folded match.
    std::size_t count = 0;
    const auto replaced = ts::replace_in_text("Straße Ende", query("STRASSE"), "Weg", &count);
    REQUIRE(replaced.ok());
    CHECK(*replaced == "Weg Ende");
    CHECK(count == 1);
}

TEST_CASE("text search: regular expressions match lines of any length (ADR-1431, ADR-1474)") {
    // std::regex recursed once per character: a 12,000-character line needed more than the
    // 8 MiB main-thread stack and crashed Find in Files, and lines over 16 KiB were skipped.
    // gamut::regex backtracks on the heap, so this 200,000-character line just matches.
    auto o = query("((a|b)|(c|(d|a)))*x");
    o.regex = true;
    const std::string line = std::string(200000, 'a') + "x";
    auto m = ts::find_in_text("first\n" + line + "\nlast", o);
    REQUIRE(m.ok());
    REQUIRE(m->size() == 1);
    CHECK((*m)[0].line == 2);
    CHECK((*m)[0].length == line.size());

    // ECMAScript semantics are kept: the first alternative wins, not the longest.
    auto alt = query("a|ab");
    alt.regex = true;
    alt.match_case = true;
    CHECK(ts::find_in_text("xab", alt).value().at(0).length == 1);

    // Long minified lines are searched and replaced like short ones.
    Folder f;
    const std::string huge = std::string(20000, 'a') + "needle";
    f.put("min.json", "needle\n" + huge + "\n");
    auto re = query("need+le");
    re.regex = true;
    auto r = ts::find_in_files(f.root, re);
    REQUIRE(r.ok());
    CHECK(r->matches.size() == 2);
    CHECK(r->lines_skipped == 0);
    auto rep = ts::replace_in_files(f.root, re, "pin");
    REQUIRE(rep.ok());
    CHECK(rep->replacements == 2);
    CHECK(rep->lines_skipped == 0);
    CHECK(f.get("min.json") == "pin\n" + std::string(20000, 'a') + "pin\n");

    // A line whose backtracking explodes is given up on, reported and left unchanged.
    f.put("min.json", "aaab\n" + std::string(5000, 'a') + "\n");
    auto evil = query("(a*)*b");
    evil.regex = true;
    auto e = ts::find_in_files(f.root, evil);
    REQUIRE(e.ok());
    CHECK(e->matches.size() == 1);
    CHECK(e->lines_skipped == 1);
    auto erep = ts::replace_in_files(f.root, evil, "z");
    REQUIRE(erep.ok());
    CHECK(erep->replacements == 1);
    CHECK(erep->lines_skipped == 1);
    CHECK(f.get("min.json") == "z\n" + std::string(5000, 'a') + "\n");
}

TEST_CASE("text search: Cancel stops inside a big file (ADR-1476)") {
    // Every line exhausts the regular expression's step budget, so the file alone would take
    // far longer than the cancel deadline below if Cancel were only checked between files.
    Folder f;
    std::string text;
    for (int i = 0; i < 4000; ++i) text += std::string(40, 'a') + "\n";
    f.put("slow.txt", text);
    auto o = query("(a*)*b");
    o.regex = true;
    std::atomic<bool> stop{false};
    const auto start = std::chrono::steady_clock::now();
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400)); // reading has started
        stop = true;
    });
    auto r = ts::find_in_files(f.root, o, &stop);
    canceller.join();
    const auto took = std::chrono::steady_clock::now() - start;
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == ErrorCode::Cancelled);
    CHECK(took < std::chrono::seconds(20)); // termination bound: the search stops when cancelled
}

TEST_CASE("text search: regular expressions support lookbehind (ADR-1474)") {
    auto o = query("(?<=\\$)\\d+");
    o.regex = true;
    auto m = ts::find_in_text("cost $42 or 7", o);
    REQUIRE(m.ok());
    REQUIRE(m->size() == 1);
    CHECK((*m)[0].column == 7);
    auto neg = query("(?<!v)\\d");
    neg.regex = true;
    std::size_t count = 0;
    auto rep = ts::replace_in_text("v1 2 v3 4", neg, "#", &count);
    REQUIRE(rep.ok());
    CHECK(*rep == "v1 # v3 #");
    CHECK(count == 2);
    // "$`" is the text since the previous match, as std::regex_replace gives it.
    auto pre = query("\\d");
    pre.regex = true;
    CHECK(ts::replace_in_text("a1b2", pre, "[$`]").value() == "a[a]b[b]");
}

TEST_CASE("text search: Turkish i, Cherokee and every other cased script fold (ADR-1443)") {
    // Dotted capital İ and dotless ı fold to plain i, so either spelling finds the other.
    CHECK(ts::find_in_text("city = \"İstanbul\"", query("istanbul")).value().size() == 1);
    CHECK(ts::find_in_text("city = \"istanbul\"", query("İSTANBUL")).value().size() == 1);
    CHECK(ts::find_in_text("light = \"ışık\"", query("IŞIK")).value().size() == 1);
    CHECK(ts::find_in_text("LIGHT = \"IŞIK\"", query("ışık")).value().size() == 1);
    auto m = ts::find_in_text("Kadıköy", query("KADIKÖY"));
    REQUIRE(m.value().size() == 1);
    CHECK(m.value()[0].length == 9); // ı and ö are two bytes each
    // Cherokee small letters fold to the capitals (Unicode folds Cherokee upward).
    CHECK(ts::find_in_text("ᏣᎳᎩ", query("ꮳꮃꭹ")).value().size() == 1);
    CHECK(ts::find_in_text("ꮳꮃꭹ", query("ᏣᎳᎩ")).value().size() == 1);
    CHECK(ts::find_in_text("Ᏸ", query("ᏸ")).value().size() == 1);
    // Glagolitic, Coptic, Greek Extended, Latin Extended-D, circled letters and Roman numerals.
    CHECK(ts::find_in_text("ⰀⰁⰂ", query("ⰰⰱⰲ")).value().size() == 1);
    CHECK(ts::find_in_text("ⲀⲂⲄ", query("ⲁⲃⲅ")).value().size() == 1);
    CHECK(ts::find_in_text("ἈἘἨ", query("ἀἐἠ")).value().size() == 1);
    CHECK(ts::find_in_text("ꜲꝎ", query("ꜳꝏ")).value().size() == 1);
    CHECK(ts::find_in_text("ⒶⒷ", query("ⓐⓑ")).value().size() == 1);
    CHECK(ts::find_in_text("Ⅻ", query("ⅻ")).value().size() == 1);
    CHECK(ts::find_in_text("\u2126 \u212B \u212A", query("ω å k")).value().size() == 1); // ohm, angstrom and kelvin signs
    // Scripts outside the Basic Multilingual Plane: Deseret, Osage, Adlam, Warang Citi.
    CHECK(ts::find_in_text("\U00010400\U00010401", query("\U00010428\U00010429")).value().size() == 1);
    CHECK(ts::find_in_text("\U000104B0", query("\U000104D8")).value().size() == 1);
    CHECK(ts::find_in_text("\U0001E900\U0001E901", query("\U0001E922\U0001E923")).value().size() == 1);
    CHECK(ts::find_in_text("\U000118A0", query("\U000118C0")).value().size() == 1);
    // Letters without case still compare exactly, and Match Case keeps İ and i apart.
    CHECK(ts::find_in_text("日本語", query("日本語")).value().size() == 1);
    CHECK(ts::find_in_text("ꭰ", query("ꭱ")).value().empty());
    auto exact = query("istanbul");
    exact.match_case = true;
    CHECK(ts::find_in_text("İstanbul", exact).value().empty());
}

TEST_CASE("text search: regular expressions fold letters beyond ASCII (ADR-1447)") {
    auto re = [](std::string q) {
        auto o = query(std::move(q));
        o.regex = true;
        return o;
    };
    // Letters outside ASCII fold like a plain search.
    CHECK(ts::find_in_text("name = \"ÉCOLE\"", re("école")).value().size() == 1);
    CHECK(ts::find_in_text("ΣΟΦΊΑ", re("σοφία")).value().size() == 1);
    CHECK(ts::find_in_text("final ς and σ", re("Σ")).value().size() == 2);
    CHECK(ts::find_in_text("Straße STRAẞE", re("straße")).value().size() == 2);
    // ASCII letters reach the Kelvin sign, long s and the Turkish i, as in plain search.
    CHECK(ts::find_in_text("273 \u212A", re("\\d+ k")).value().size() == 1);
    CHECK(ts::find_in_text("İstanbul ıstanbul", re("istanbul")).value().size() == 2);
    // A quantifier after a letter applies to the whole letter, not its last byte.
    auto m = ts::find_in_text("ÉÉé!", re("é+!"));
    REQUIRE(m.value().size() == 1);
    CHECK(m.value()[0].column == 1);
    CHECK(m.value()[0].length == 7);
    CHECK(ts::find_in_text("ÖÖ", re("^ö{2}$")).value().size() == 1);
    // Escapes, classes and the user's groups are kept.
    auto g = re("(ü)(ber)");
    std::size_t n = 0;
    CHECK(ts::replace_in_text("ÜBER", g, "$2-$1", &n).value() == "BER-Ü");
    CHECK(n == 1);
    CHECK(ts::find_in_text("a.b", re("a\\.b")).value().size() == 1);
    CHECK(ts::find_in_text("axb", re("a\\.b")).value().empty());
    CHECK(ts::find_in_text("x1", re("[a-z]\\d")).value().size() == 1);
    CHECK(ts::find_in_text("SKY", re("\\bsky\\b")).value().size() == 1);
    // Match Case keeps letters' case.
    auto exact = re("école");
    exact.match_case = true;
    CHECK(ts::find_in_text("ÉCOLE", exact).value().empty());
    CHECK(ts::find_in_text("école", exact).value().size() == 1);
    // Letters without a case still match and still take a quantifier.
    CHECK(ts::find_in_text("→→", re("^→+$")).value().size() == 1);
}

TEST_CASE("text search: character classes and . read whole letters beyond ASCII (ADR-1455)") {
    auto re = [](std::string q, bool match_case = false) {
        auto o = query(std::move(q));
        o.regex = true;
        o.match_case = match_case;
        return o;
    };
    auto first = [](std::string_view text, const ts::Options& o) {
        auto m = ts::find_in_text(text, o).value();
        return m.empty() ? std::string{"-"} : std::string{text.substr(m[0].column - 1, m[0].length)};
    };
    // A letter in a class is one letter, folded like a plain search unless Match Case is on.
    CHECK(first("cafe café", re("caf[é]")) == "café");
    CHECK(first("CAFÉ", re("caf[é]")) == "CAFÉ");
    CHECK(first("CAFÉ", re("CAF[é]", true)) == "-");
    CHECK(first("CAFÉ", re("CAF[É]", true)) == "CAFÉ");
    CHECK(first("x é", re("[éa]")) == "é");
    // Ranges cover the code points between, of any length, and take a quantifier whole.
    CHECK(first("Grüße, Welt", re("[À-ÿ]+", true)) == "üß");
    CHECK(first("price: 5€", re("[€-₿]")) == "€");
    CHECK(first("Δx = 1", re("[α-ω]")) == "Δ"); // folded: Greek capitals too
    CHECK(first("Δx = 1", re("[α-ω]", true)) == "-");
    CHECK(first("日本語のテキスト", re("[\u4e00-\u9fff]+", true)) == "日本語");
    CHECK(first("a😀b", re("[\U0001F600-\U0001F64F]", true)) == "😀");
    CHECK(first("-azé", re("[a-é]+", true)) == "azé"); // a range from ASCII past it
    // ASCII parts of the class still work next to them.
    CHECK(first("x9é", re("[\\dé]+", true)) == "9é");
    CHECK(first("a^é", re("[é^]+", true)) == "^é");
    CHECK(first("a]é", re("[\\]é]+", true)) == "]é");
    // A negated class takes one whole letter that is not in it.
    CHECK(first("ééü", re("[^é]", true)) == "ü");
    CHECK(first("éa", re("^[^a]a$", true)) == "éa");
    // . is one whole letter, so "^.{4}$" fits four letters of any length.
    CHECK(first("Ωµé→", re("^.{4}$", true)) == "Ωµé→");
    CHECK(first("née", re("n.e", true)) == "née");
    // Case-blind [a-z] also reaches the Kelvin sign, as a plain search does.
    CHECK(first("\u212A", re("^[a-z]$")) == "\u212A");
    // \xNN and \uNNNN name code points, as in ECMAScript, not bytes.
    CHECK(first("CAFÉ", re("caf\\u00e9")) == "CAFÉ");
    CHECK(first("café", re("caf\\xe9", true)) == "café");
    CHECK(first("Grüße", re("[\\u00c0-\\u00ff]+", true)) == "üß");
    CHECK(first("a\u20ac", re("\\u20ac+$", true)) == "\u20ac");
    CHECK(first("x-a", re("\\x2da", true)) == "-a");
    // A broken class is still reported.
    CHECK_FALSE(ts::find_in_text("x", re("[é")).ok());
}

TEST_CASE("text search: \\s, \\S, \\W and \\D read whole letters beyond ASCII (ADR-1478)") {
    auto re = [](std::string q) {
        auto o = query(std::move(q));
        o.regex = true;
        o.match_case = true;
        return o;
    };
    auto first = [](std::string_view text, const ts::Options& o) {
        auto m = ts::find_in_text(text, o).value();
        return m.empty() ? std::string{"-"} : std::string{text.substr(m[0].column - 1, m[0].length)};
    };
    // \s knows ECMAScript's spaces: no-break, ideographic, thin and the others.
    CHECK(first("a\u00a0b", re("a\\sb")) == "a\u00a0b");
    CHECK(first("日本\u3000語", re("\\s")) == "\u3000");
    CHECK(first("1\u2009000", re("\\d\\s\\d")) == "1\u20090");
    CHECK(first("a\u00a0b", re("a[\\s]b")) == "a\u00a0b");
    CHECK(first("x\u00a0y", re("[^\\s]+$")) == "y");
    // \S, \W and \D take a whole letter, never part of one.
    CHECK(first("é", re("^\\S$")) == "é");
    CHECK(first("x\u3000y", re("x\\Sy")) == "-");
    CHECK(first("ab日本", re("\\W+")) == "日本");
    CHECK(first("日", re("^\\W$")) == "日");
    CHECK(first("12€3", re("\\D")) == "€");
    CHECK(first("é", re("^[\\W]$")) == "é");
    CHECK(first("é", re("^[\\S]$")) == "é");
    CHECK(first("\u3000", re("^[\\S]$")) == "-");
    CHECK(first("a\u3000", re("[^\\S]")) == "\u3000");
    CHECK(first("é_a", re("[^\\W]+")) == "_a");
    // \w, \d and \b stay ASCII, as in ECMAScript.
    CHECK(first("café", re("\\w+$")) == "-");
    CHECK(first("x\\sy", re("\\\\s")) == "\\s"); // an escaped backslash is not \s
}

TEST_CASE("text search: [[:alpha:]], [[:upper:]] and \\p{L} know every script (ADR-1486)") {
    auto re = [](std::string q, bool match_case = true) {
        auto o = query(std::move(q));
        o.regex = true;
        o.match_case = match_case;
        return o;
    };
    auto first = [](std::string_view text, const ts::Options& o) {
        auto m = ts::find_in_text(text, o).value();
        return m.empty() ? std::string{"-"} : std::string{text.substr(m[0].column - 1, m[0].length)};
    };
    CHECK(first("1 Grüße!", re("[[:alpha:]]+")) == "Grüße");
    CHECK(first("— Ελλάδα", re("[[:alpha:]]+")) == "Ελλάδα");
    CHECK(first("x: 日本語。", re("[[:alpha:]]{3}")) == "日本語");
    CHECK(first("№ ٣٤ x", re("[[:alnum:]]+")) == "٣٤"); // Arabic-Indic digits are Nd
    CHECK(first("été Été", re("[[:upper:]][[:lower:]]+")) == "Été");
    CHECK(first("ÉTÉ", re("^[[:lower:]]+$", false)) == "ÉTÉ"); // case-blind: lower takes upper too
    CHECK(first("été!", re("[^[:alpha:]]")) == "!");
    CHECK(first("a1ж", re("[\\p{L}0-9]+$")) == "a1ж");
    CHECK(first("Straße 12", re("\\p{L}+")) == "Straße");
    CHECK(first("abc αβγ", re("[\\p{Greek} ]+$")) == " αβγ"); // scripts too (ADR-1491)
    CHECK(first("Straße 12", re("\\P{L}+")) == " 12");
    CHECK(first("ǅemal", re("\\p{Lt}")) == "ǅ");
    CHECK_FALSE(ts::find_in_text("x", re("\\p{Klingon}")).ok()); // not a property
}

TEST_CASE("text search: character columns count code points, byte columns bytes (ADR-1531)") {
    const std::string text = "-- caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC health\n\theal \xF0\x9F\x98\x80 heal\nheal\n";
    auto m = ts::find_in_text(text, query("heal"), "s.luau");
    REQUIRE(m.ok());
    REQUIRE(m->size() == 4);
    // "-- café 日本 " is 11 characters and 3 + 5 + 1 + 6 + 1 = 16 bytes.
    CHECK((*m)[0].column == 17);
    CHECK((*m)[0].character == 12);
    // A tab is one character; the emoji is one character and four bytes.
    CHECK((*m)[1].column == 2);
    CHECK((*m)[1].character == 2);
    CHECK((*m)[2].column == 12);
    CHECK((*m)[2].character == 9);
    CHECK(text.substr(text.find('\n') + 1 + (*m)[2].column - 1, 4) == "heal");
    CHECK((*m)[3].column == 1);
    CHECK((*m)[3].character == 1);
    // Regular expressions report the same columns.
    auto o = query("h[e]al");
    o.regex = true;
    auto r = ts::find_in_text(text, o, "s.luau");
    REQUIRE(r.ok());
    REQUIRE(r->size() == 4);
    CHECK((*r)[0].character == 12);
    CHECK((*r)[2].character == 9);
    // Invalid UTF-8 bytes count one character each.
    auto bad = ts::find_in_text(std::string("\xFF\xFEheal"), query("heal"));
    REQUIRE(bad.ok());
    REQUIRE(bad->size() == 1);
    CHECK(bad->front().column == 3);
    CHECK(bad->front().character == 3);
}
