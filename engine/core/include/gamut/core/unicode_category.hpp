// SPDX-License-Identifier: Apache-2.0
#pragma once
// Unicode 16 general categories for letters and decimal digits (ADR-1486), from
// UnicodeData.txt by tools/unicode/letter_ranges.py. Backs gamut::regex's \p{L}, \p{Lu}, \p{Ll},
// \p{Lt} and \p{Nd} and Find in Files' [[:alpha:]] and related classes beyond ASCII.
#include <cstdint>
#include <optional>
#include <string_view>

namespace gamut::unicode {

enum class Category : std::uint8_t {
    Letter,          // L: Lu, Ll, Lt, Lm and Lo
    UppercaseLetter, // Lu
    LowercaseLetter, // Ll
    TitlecaseLetter, // Lt
    DecimalNumber,   // Nd
};

[[nodiscard]] bool in_category(char32_t c, Category category) noexcept;

// The category a Unicode property name names: the short or long general category alias
// ("L", "Letter", "Lu", "Uppercase_Letter", "Ll", "Lowercase_Letter", "Lt", "Titlecase_Letter",
// "Nd", "Decimal_Number", "digit"), optionally as "gc=..." or "General_Category=...".
[[nodiscard]] std::optional<Category> category_named(std::string_view name) noexcept;

// Unicode 16 Script property (ADR-1491), from Scripts.txt by tools/unicode/script_ranges.py.
// Scripts are numbered by their four-letter short name (Adlm = 0 ... Zzzz, Unknown, last);
// script_of gives the script of a code point (Unknown when unassigned) and script_named the
// script a name names: the short or long alias ("Grek", "Greek", "Old_Italic"), matched loosely
// (case, spaces, '-' and '_' ignored), optionally as "sc=..." or "Script=...".
[[nodiscard]] std::uint16_t script_of(char32_t c) noexcept;
[[nodiscard]] std::optional<std::uint16_t> script_named(std::string_view name) noexcept;
[[nodiscard]] std::string_view script_name(std::uint16_t script) noexcept; // long name, "" if out of range

} // namespace gamut::unicode
