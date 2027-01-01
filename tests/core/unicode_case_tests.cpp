// SPDX-License-Identifier: Apache-2.0
// Unicode simple case mapping (ADR-1479).
#include "doctest.h"
#include "gamut/core/unicode_case.hpp"

#include <ostream> // doctest prints std::string_view operands through operator<< (MSVC 14.52)
#include <string>
#include <string_view>

namespace u = gamut::unicode;

TEST_CASE("unicode case: letters of every cased script map one to one (ADR-1479)") {
    CHECK(u::to_upper(U'a') == U'A');
    CHECK(u::to_lower(U'Z') == U'z');
    CHECK(u::to_upper(U'é') == U'É');
    CHECK(u::to_upper(U'ÿ') == U'Ÿ');
    CHECK(u::to_upper(U'ω') == U'Ω');
    CHECK(u::to_upper(U'ς') == U'Σ');
    CHECK(u::to_lower(U'Σ') == U'σ');
    CHECK(u::to_upper(U'я') == U'Я');
    CHECK(u::to_upper(U'ա') == U'Ա');
    CHECK(u::to_lower(U'Ꭰ') == U'ꭰ');           // Cherokee
    CHECK(u::to_upper(U'𐐨') == U'𐐀');          // Deseret, outside the BMP
    CHECK(u::to_lower(U'\u212A') == U'k');      // Kelvin sign
    CHECK(u::to_lower(U'İ') == U'i');           // simple mapping
    CHECK(u::to_upper(U'ß') == U'ß');           // no single-letter capital in simple mapping
    CHECK(u::to_title(U'ǆ') == U'ǅ');
    CHECK(u::to_upper(U'ǆ') == U'Ǆ');
    CHECK(u::to_upper(U'日') == U'日');
    CHECK(u::to_upper(U'1') == U'1');
}

TEST_CASE("unicode case: UTF-8 strings, title case and malformed bytes (ADR-1479)") {
    CHECK(u::upper("café") == "CAFÉ");
    CHECK(u::lower("ÀÉÎÕÜ Straße") == "àéîõü straße");
    CHECK(u::upper("Привет, мир") == "ПРИВЕТ, МИР");
    CHECK(u::title("élan_vital-ÉTÉ.ωμέγα") == "Élan_Vital-Été.Ωμέγα");
    CHECK(u::title("old_TREE-trunk.big oak") == "Old_Tree-Trunk.Big Oak");
    CHECK(u::title("ǆungla") == "ǅungla");
    CHECK(u::upper("日本語 abc") == "日本語 ABC");
    // Bytes that are not UTF-8 are copied as they are.
    CHECK(u::upper(std::string_view("a\xff" "b\xc3", 4)) == std::string_view("A\xff" "B\xc3", 4));
    CHECK(u::upper(std::string_view("\xc0\xa1x", 3)) == std::string_view("\xc0\xa1X", 3)); // overlong
    CHECK(u::upper("") == "");
}
