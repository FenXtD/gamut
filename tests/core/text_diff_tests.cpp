// SPDX-License-Identifier: Apache-2.0
// In-memory line diff (ADR-1176).
#include "gamut/core/text_diff.hpp"

#include "doctest.h"

#include <ostream>
#include <string>

using namespace gamut;
using text_diff::Kind;

namespace {

std::string render(const text_diff::Diff& d) {
    std::string out;
    for (const auto& l : d.lines) {
        out += l.kind == Kind::Added ? "+" : l.kind == Kind::Removed ? "-" : l.kind == Kind::Hunk ? "" : " ";
        out += l.text + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("text_diff: equal, added, removed and changed lines (ADR-1176)") {
    CHECK(text_diff::diff_lines("a\nb\n", "a\nb\n").lines.empty());
    CHECK(text_diff::diff_lines("a\r\nb\r\n", "a\nb").lines.empty()); // endings and the final newline
    CHECK(text_diff::diff_lines("", "").lines.empty());

    auto add = text_diff::diff_lines("", "x\ny\n");
    CHECK(render(add) == "@@ -0,0 +1,2 @@\n+x\n+y\n");
    CHECK(add.added == 2);
    auto del = text_diff::diff_lines("x\ny\n", "");
    CHECK(render(del) == "@@ -1,2 +0,0 @@\n-x\n-y\n");
    CHECK(del.removed == 2);

    const std::string before = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n13\n14\n15\n16\n17\n18\n19\n20\n";
    const std::string after = "1\n2\n3\n4\nfive\n6\n7\n8\n9\n10\n11\n12\n13\n14\n15\n16\n17\n18\n19\n20\nnew\n";
    const auto d = text_diff::diff_lines(before, after);
    CHECK(render(d) == "@@ -2,7 +2,7 @@\n 2\n 3\n 4\n-5\n+five\n 6\n 7\n 8\n"
                       "@@ -18,3 +18,4 @@\n 18\n 19\n 20\n+new\n");
    CHECK(d.added == 2);
    CHECK(d.removed == 1);
    CHECK_FALSE(d.approximate);
    CHECK(d.lines[4].old_line == 5);
    CHECK(d.lines[5].new_line == 5);
    CHECK(d.lines.back().new_line == 21);

    // Changes up to 2 x context apart share a hunk.
    const auto near = text_diff::diff_lines("a\nb\nc\nd\ne\nf\ng\nh\n", "A\nb\nc\nd\ne\nf\ng\nH\n");
    CHECK(render(near) == "@@ -1,8 +1,8 @@\n-a\n+A\n b\n c\n d\n e\n f\n g\n-h\n+H\n");

    // An inserted block in the middle is aligned, not shown as everything changed.
    const auto mid = text_diff::diff_lines("{\n\"a\": 1,\n\"b\": 2,\n\"c\": 3\n}\n", "{\n\"a\": 1,\n\"x\": 9,\n\"b\": 2,\n\"c\": 4\n}\n", {.context = 0});
    CHECK(render(mid) == "@@ -2,0 +3,1 @@\n+\"x\": 9,\n@@ -4,1 +5,1 @@\n-\"c\": 3\n+\"c\": 4\n");
}

TEST_CASE("text_diff: limits (ADR-1176)") {
    std::string a, b;
    for (int i = 0; i < 300; ++i) {
        a += "line " + std::to_string(i) + "\n";
        b += "LINE " + std::to_string(i) + "\n";
    }
    const auto capped = text_diff::diff_lines(a, b, {.max_lines = 50});
    CHECK(capped.truncated);
    CHECK(capped.lines.size() == 50);
    CHECK(capped.added == 300);
    CHECK(capped.removed == 300);
    const auto rough = text_diff::diff_lines("k\n" + a + "k\n", "k\n" + b + "k\n", {.max_cells = 100});
    CHECK(rough.approximate);
    CHECK(rough.removed == 300);
    CHECK(rough.added == 300);
    CHECK(rough.lines[1].kind == Kind::Context);
    CHECK(rough.lines[2].kind == Kind::Removed);
}
