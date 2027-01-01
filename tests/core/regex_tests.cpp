// SPDX-License-Identifier: Apache-2.0
// The non-recursive regular-expression engine (ADR-1474).
#include "doctest.h"
#include "gamut/core/regex.hpp"

#include <ostream>
#include <string>
#include <vector>

using namespace gamut;

namespace {

// "pos:len" of every match, joined by spaces; "ERR" when the pattern does not compile.
std::string all(std::string_view pattern, std::string_view subject, bool icase = false) {
    auto re = regex::Regex::compile(pattern, icase);
    if (!re) return "ERR";
    std::string out;
    (void)re->each(subject, [&](const regex::Captures& m) {
        if (!out.empty()) out += ' ';
        out += std::to_string(m.position()) + ":" + std::to_string(m.length());
        return true;
    });
    return out;
}

// The groups of the first match, "-" for one that took no part.
std::vector<std::string> groups(std::string_view pattern, std::string_view subject) {
    auto re = regex::Regex::compile(pattern);
    REQUIRE(re.ok());
    regex::Captures m;
    std::vector<std::string> out;
    if (re->search(subject, m) != regex::Outcome::Match) return out;
    for (std::size_t g = 0; g < m.groups(); ++g) out.emplace_back(m.matched(g) ? std::string(subject.substr(m.position(g), m.length(g))) : "-");
    return out;
}

} // namespace

TEST_CASE("regex: ECMAScript matching order and quantifiers") {
    CHECK(all("a|ab", "xab") == "1:1"); // the first alternative wins, not the longest
    CHECK(groups("(a|ab)(c|bcd)(d*)", "abcd") == std::vector<std::string>{"abcd", "a", "bcd", ""});
    CHECK(all("a{2,3}", "aaaaaaa") == "0:3 3:3");
    CHECK(all("a{2,3}?", "aaaaaaa") == "0:2 2:2 4:2");
    CHECK(all("a+?b", "aaab") == "0:4");
    CHECK(all("x{2}y", "xxxy") == "1:3");
    CHECK(all("a{,3}", "a{,3}") == "0:5"); // not a quantifier: literal braces
    // Empty matches advance one byte, like std::regex_iterator.
    CHECK(all("x*", "ab") == "0:0 1:0 2:0");
    CHECK(all("\\d*", "12a34") == "0:2 2:0 3:2 5:0");
    // An iteration that matches empty ends a loop instead of spinning.
    CHECK(all("(a*)*b", "aaab") == "0:4");
    CHECK(groups("(a*)*b", "aaab") == std::vector<std::string>{"aaab", "aaa"});
    CHECK(groups("(?:(a)|b)+", "ab").at(1) == "a");
}

TEST_CASE("regex: classes, escapes and anchors") {
    CHECK(all("[a-c]+", "xxabcabd") == "2:5");
    CHECK(all("[^a-c]+", "xxabcabd") == "0:2 7:1");
    CHECK(all("[[:alpha:]]+", "ab12cd") == "0:2 4:2");
    CHECK(all("[[:digit:][:space:]]+", "ab1 2cd") == "2:3");
    CHECK(all("[\\x41-\\x43]+", "ABCD") == "0:3");
    CHECK(all("[\\d-z]+", "1-z2") == "0:4"); // a dash after a class escape is literal
    CHECK(all("[-a]+", "-a-") == "0:3");
    CHECK(all("[]a]", "a]") == ""); // "[]" is the empty class, as in ECMAScript
    CHECK(all("[^]", "ab") == "0:1 1:1");
    CHECK(all("\\x41\\u0042", "AB") == "0:2");
    CHECK(all("\\u00e9", "caf\xC3\xA9") == "3:2"); // \u above ASCII is its UTF-8 bytes
    CHECK(all("\\cJ\\t", "\n\t") == "0:2");
    CHECK(all("a.c", "abc a\nc") == "0:3");
    CHECK(all("\\bfoo\\b", "foo foobar foo") == "0:3 11:3");
    CHECK(all("\\B", "ab cd") == "1:0 4:0");
    CHECK(all("^a", "aaa") == "0:1");
    CHECK(all("a$", "aaa") == "2:1");
    CHECK(all("[\\w.]+@[\\w.]+", "mail me@x.org now") == "5:8");
    CHECK(all("HeLLo", "hello HELLO", true) == "0:5 6:5");
    CHECK(all("[a-z]+", "ABC def", true) == "0:3 4:3");
    CHECK(all("(\\w)\\1", "aA bb", true) == "0:2 3:2");
}

TEST_CASE("regex: groups, backreferences and lookaround") {
    CHECK(all("(\\d+)-\\1", "12-12 3-4 5-5") == "0:5 10:3");
    CHECK(groups("(a)|(b)", "b") == std::vector<std::string>{"b", "-", "b"});
    CHECK(all("a(?=b)", "ab ac ab") == "0:1 6:1");
    CHECK(all("a(?!b)", "ab ac ab") == "3:1");
    CHECK(groups("(?=(a+))a*b", "aaab").at(1) == "aaa");
    // Lookbehind, which std::regex has no syntax for.
    CHECK(all("(?<=\\$)\\d+", "cost $42 or 7") == "6:2");
    CHECK(all("(?<!\\$)\\b\\d+", "cost $42 or 7") == "12:1");
    CHECK(all("(?<=a.*)b", "xb ab") == "4:1"); // an unbounded lookbehind
    CHECK(groups("(?<=(\\w+) )x", "say x").at(1) == "say");
    // Later matches see the text before them: no "^" mid-line, \b and lookbehind look back.
    CHECK(all("^\\w", "ab") == "0:1");
    CHECK(all("(?<=a)a", "aaa") == "1:1 2:1");
}

TEST_CASE("regex: malformed patterns are rejected with a reason") {
    for (const char* bad : {"(", ")", "[a", "a**", "*a", "\\", "[z-a]", "a{3,1}", "(?<x)", "\\1", "\\xZ1", "^*", "[[:nope:]]"}) {
        CAPTURE(bad);
        auto re = regex::Regex::compile(bad);
        REQUIRE_FALSE(re.ok());
        CHECK(re.error().code == ErrorCode::InvalidArgument);
        CHECK(re.error().message.find("offset") != std::string::npos);
    }
    CHECK_FALSE(regex::Regex::compile("(?:a{1000}){1000}").ok()); // a million instructions: too large
}

TEST_CASE("regex: long subjects run without recursion and catastrophic ones give up") {
    // std::regex recursed per character and overflowed the stack near 16 KiB (ADR-1431).
    const std::string line = std::string(1'000'000, 'a') + "x";
    auto re = regex::Regex::compile("((a|b)|(c|(d|a)))*x");
    REQUIRE(re.ok());
    regex::Captures m;
    REQUIRE(re->search(line, m) == regex::Outcome::Match);
    CHECK(m.length() == line.size());
    // Exponential backtracking stops at the step budget instead of hanging.
    auto evil = regex::Regex::compile("(a*)*b");
    REQUIRE(evil.ok());
    CHECK(evil->search(std::string(5000, 'a'), m) == regex::Outcome::GaveUp);
    regex::SearchOptions small;
    small.step_limit = 1000;
    CHECK(re->search(line, m, small) == regex::Outcome::GaveUp);
}

TEST_CASE("regex: replacement formats") {
    auto re = regex::Regex::compile("(\\w+)@(\\w+)");
    REQUIRE(re.ok());
    const std::string s = "to: me@host!";
    regex::Captures m;
    REQUIRE(re->search(s, m) == regex::Outcome::Match);
    CHECK(re->format("$2 at $1", s, m) == "host at me");
    CHECK(re->format("[$&] $$ $3 $", s, m) == "[me@host] $  $");
    CHECK(re->format("<$`|$'>", s, m) == "<to: |!>");
    CHECK(re->format("<$`>", s, m, 2) == "<: >");
    CHECK(re->format("$0", s, m) == "me@host");
    CHECK(re->format("$12", s, m) == "me2"); // no group 12: group 1, then "2"
}

TEST_CASE("regex: \\p{...} and \\P{...} match one whole code point of a category (ADR-1486)") {
    CHECK(all("\\p{L}+", "12 Grüße!") == "3:7");
    CHECK(all("\\p{Lu}", "aÉb") == "1:2");
    CHECK(all("\\p{Lu}", "aéb", true) == "0:1 1:2 3:1"); // case-blind: any cased letter
    CHECK(all("\\p{Ll}", "AÉ") == "");
    CHECK(all("\\p{Nd}+", "x٣٤y") == "1:4");
    CHECK(all("\\p{gc=Letter}", "ж") == "0:2");
    CHECK(all("\\P{L}", "a€") == "1:3");
    CHECK(all("\\P{L}", "a\xff") == "1:1"); // a malformed byte is one code point that is no letter
    CHECK(all("\\p{L}", "\xc3") == "");      // a truncated letter is not one
    CHECK(all("\\P{L}", "\xa9") == "");      // nor the inside of one
    CHECK(all("(?<=\\p{L})1", "ж1 21") == "2:1");
    CHECK(all("\\p{Foo}", "x") == "ERR");
    CHECK(all("\\p{L", "x") == "ERR");
    CHECK(all("[\\p{L}]", "x") == "ERR"); // inside a class only through Find in Files' rewrite
}

TEST_CASE("regex: \\p{Greek}, \\p{sc=Latn} and other Unicode scripts (ADR-1491)") {
    CHECK(all("\\p{Greek}+", "abc αβγ ж") == "4:6");
    CHECK(all("\\p{sc=Grek}+", "Ωmega") == "0:2");
    CHECK(all("\\p{Script=Cyrillic}", "aж") == "1:2");
    CHECK(all("\\p{Latin}+", "Grüße, ж") == "0:7");
    CHECK(all("\\p{Han}+", "a一龥b") == "1:6");
    CHECK(all("\\p{Arabic}", "x٣") == "1:2"); // Arabic-Indic digits are Arabic script
    CHECK(all("\\p{Common}", "a1") == "1:1");
    CHECK(all("\\p{old italic}", "\xf0\x90\x8c\x80") == "0:4"); // loose names: U+10300
    CHECK(all("\\p{Unknown}", "\xf3\xb0\x80\x80") == "0:4");    // unassigned (plane 15 private use is Unknown)
    CHECK(all("\\P{Greek}", "αa") == "2:1");
    CHECK(all("\\p{Greek}", "ΑΒ", true) == "0:2 2:2");
    CHECK(all("\\p{Klingon}", "x") == "ERR");
}
