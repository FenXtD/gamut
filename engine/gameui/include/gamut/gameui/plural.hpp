// SPDX-License-Identifier: Apache-2.0
// Gamut plural rules (ADR-0286): CLDR cardinal plural categories for the languages games ship in,
// and ordinal categories (ADR-0294).
// - plural_category("ru", 3) == PluralCategory::Few, plural_category("en", 1) == One, ...
// - The locale is matched on its language subtag ("pt-BR" -> "pt", "sr_Latn" -> "sr"); "pt-PT"
//   has its own rule. Unknown languages use the English rule (one for exactly 1, else other).
// - Numbers follow CLDR's operands: n is the absolute value, i its integer part, v the number of
//   visible fraction digits (up to 6, trailing zeros dropped), f those digits as an integer. So
//   1.5 is "other" in English, and in Russian 1.5 is "other" rather than "one".
// - Rules follow CLDR 44 (Unicode plural rules), integers and plain decimals only: compact
//   exponents ("1.2c6") are not modelled, so French and Spanish "many" applies to exact
//   multiples of a million.
#pragma once
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace gamut::gameui {

enum class PluralCategory : std::uint8_t { Zero, One, Two, Few, Many, Other };

// "zero", "one", "two", "few", "many", "other".
[[nodiscard]] std::string_view plural_category_name(PluralCategory c) noexcept;
[[nodiscard]] std::optional<PluralCategory> parse_plural_category(std::string_view name) noexcept;

// Cardinal numbers count things ("3 apples"); ordinal numbers rank them ("3rd place", ADR-0294).
enum class PluralType : std::uint8_t { Cardinal, Ordinal };

// The category of `n` in `locale`. Non-finite numbers are "other".
[[nodiscard]] PluralCategory plural_category(std::string_view locale, double n) noexcept;
// The CLDR ordinal category of `n` (English: 1st "one", 2nd "two", 3rd "few", 4th "other"; 11th,
// 12th and 13th "other"). Only integers have ordinal forms: fractions and non-finite numbers are
// "other". Languages without ordinal rules (most, such as German, Russian or Japanese) and
// unknown languages use "other" for every number.
[[nodiscard]] PluralCategory ordinal_category(std::string_view locale, double n) noexcept;
[[nodiscard]] PluralCategory plural_category(std::string_view locale, double n, PluralType type) noexcept;

// The categories `locale` uses (ADR-1550), in zero..other order, always ending with Other: what a
// plural message needs to cover in that language ("ru": one, few, many, other; "ja": other).
// Found by evaluating the rules over integers 0-1099, powers of ten up to 10^7 and decimals with
// one and two fraction digits, which reaches every category of the CLDR rules Gamut implements.
[[nodiscard]] std::vector<PluralCategory> plural_categories(std::string_view locale, PluralType type = PluralType::Cardinal);

// The category of the range "start-end" ("1-3 days", ADR-1194): CLDR plural ranges combine the
// categories of both ends (in Russian 1-2 is "few", 1-5 "many"; in English every range with an
// end above 1 is "other"). Languages CLDR has no range data for use the end's category.
[[nodiscard]] PluralCategory plural_range_category(std::string_view locale, double start, double end) noexcept;

} // namespace gamut::gameui
