// SPDX-License-Identifier: Apache-2.0
#pragma once
// Unicode 16 simple case mapping (ADR-1479): one code point to one, from UnicodeData.txt's
// uppercase, lowercase and titlecase fields, packed by tools/unicode/case_mapping.py. Letters
// whose full mapping is several letters keep their simple mapping (ß stays ß in upper case, and
// İ lowers to plain i); there are no language-specific rules (Turkish, Lithuanian) and no
// final-sigma context. Malformed UTF-8 bytes are copied unchanged.
#include <string>
#include <string_view>

namespace gamut::unicode {

[[nodiscard]] char32_t to_upper(char32_t c) noexcept;
[[nodiscard]] char32_t to_lower(char32_t c) noexcept;
[[nodiscard]] char32_t to_title(char32_t c) noexcept; // Dž for dž, otherwise usually to_upper

// UTF-8 text with every letter mapped.
[[nodiscard]] std::string upper(std::string_view utf8);
[[nodiscard]] std::string lower(std::string_view utf8);
// The first letter after each separator in `separators` (and at the start) in title case, the
// others in lower case. Separators are ASCII.
[[nodiscard]] std::string title(std::string_view utf8, std::string_view separators = " _-.");

} // namespace gamut::unicode
