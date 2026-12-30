// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/text_search.hpp"

#include "gamut/core/regex.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <unordered_map>
#include <system_error>
#include <utility>

namespace gamut::text_search {

namespace {

constexpr std::size_t kContext = 400; // bytes of a long line kept around a match
constexpr std::size_t kSniff = 8192;  // bytes checked for NUL to tell binary files
bool word_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u >= 0x80;
}

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Decodes one UTF-8 code point at `pos` (advancing it); a malformed byte decodes as itself so
// any byte string still matches byte for byte.
char32_t decode(std::string_view s, std::size_t& pos) noexcept {
    const auto b0 = static_cast<unsigned char>(s[pos]);
    const auto cont = [&](std::size_t i) { return i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80; };
    std::size_t n = b0 >= 0xF0 && b0 < 0xF8 ? 4 : b0 >= 0xE0 ? 3 : b0 >= 0xC2 && b0 < 0xE0 ? 2 : 1;
    if (b0 >= 0xF8) n = 1;
    for (std::size_t i = 1; i < n; ++i)
        if (!cont(pos + i)) n = 1;
    if (n == 1) {
        ++pos;
        return b0 < 0x80 ? char32_t(b0) : char32_t(0xDC00 + b0); // lone surrogate range: never a real letter
    }
    char32_t cp = b0 & (0xFF >> (n + 1));
    for (std::size_t i = 1; i < n; ++i) cp = (cp << 6) | (static_cast<unsigned char>(s[pos + i]) & 0x3F);
    pos += n;
    return cp;
}

// Simple case folding for every cased script (ADR-1443): the C and S mappings of Unicode 16's
// CaseFolding.txt packed into ranges by tools/unicode/case_folding.py. Every code point first,
// first + step, ... last folds to itself + delta. Sorted by first. (ADR-1201, ADR-1374 and ADR-1401
// covered Latin, Greek, Cyrillic, Armenian, Georgian and fullwidth Latin by hand; this adds Cherokee,
// Glagolitic, Coptic, Deseret, Osage, Adlam, the Latin Extended-C to -E letters, Greek Extended and
// the rest.)
struct FoldRange {
    char32_t first, last;
    std::int32_t delta;
    std::uint8_t step;
};
constexpr FoldRange kCaseFoldRanges[] = {
    {0x41, 0x5A, 32, 1}, {0xB5, 0xB5, 775, 1}, {0xC0, 0xD6, 32, 1}, {0xD8, 0xDE, 32, 1}, {0x100, 0x12E, 1, 2},
    {0x132, 0x136, 1, 2}, {0x139, 0x147, 1, 2}, {0x14A, 0x176, 1, 2}, {0x178, 0x178, -121, 1}, {0x179, 0x17D, 1, 2},
    {0x17F, 0x17F, -268, 1}, {0x181, 0x181, 210, 1}, {0x182, 0x184, 1, 2}, {0x186, 0x186, 206, 1}, {0x187, 0x187, 1, 1},
    {0x189, 0x18A, 205, 1}, {0x18B, 0x18B, 1, 1}, {0x18E, 0x18E, 79, 1}, {0x18F, 0x18F, 202, 1}, {0x190, 0x190, 203, 1},
    {0x191, 0x191, 1, 1}, {0x193, 0x193, 205, 1}, {0x194, 0x194, 207, 1}, {0x196, 0x196, 211, 1}, {0x197, 0x197, 209, 1},
    {0x198, 0x198, 1, 1}, {0x19C, 0x19C, 211, 1}, {0x19D, 0x19D, 213, 1}, {0x19F, 0x19F, 214, 1}, {0x1A0, 0x1A4, 1, 2},
    {0x1A6, 0x1A6, 218, 1}, {0x1A7, 0x1A7, 1, 1}, {0x1A9, 0x1A9, 218, 1}, {0x1AC, 0x1AC, 1, 1}, {0x1AE, 0x1AE, 218, 1},
    {0x1AF, 0x1AF, 1, 1}, {0x1B1, 0x1B2, 217, 1}, {0x1B3, 0x1B5, 1, 2}, {0x1B7, 0x1B7, 219, 1}, {0x1B8, 0x1B8, 1, 1},
    {0x1BC, 0x1BC, 1, 1}, {0x1C4, 0x1C4, 2, 1}, {0x1C5, 0x1C5, 1, 1}, {0x1C7, 0x1C7, 2, 1}, {0x1C8, 0x1C8, 1, 1},
    {0x1CA, 0x1CA, 2, 1}, {0x1CB, 0x1DB, 1, 2}, {0x1DE, 0x1EE, 1, 2}, {0x1F1, 0x1F1, 2, 1}, {0x1F2, 0x1F4, 1, 2},
    {0x1F6, 0x1F6, -97, 1}, {0x1F7, 0x1F7, -56, 1}, {0x1F8, 0x21E, 1, 2}, {0x220, 0x220, -130, 1}, {0x222, 0x232, 1, 2},
    {0x23A, 0x23A, 10795, 1}, {0x23B, 0x23B, 1, 1}, {0x23D, 0x23D, -163, 1}, {0x23E, 0x23E, 10792, 1}, {0x241, 0x241, 1, 1},
    {0x243, 0x243, -195, 1}, {0x244, 0x244, 69, 1}, {0x245, 0x245, 71, 1}, {0x246, 0x24E, 1, 2}, {0x345, 0x345, 116, 1},
    {0x370, 0x372, 1, 2}, {0x376, 0x376, 1, 1}, {0x37F, 0x37F, 116, 1}, {0x386, 0x386, 38, 1}, {0x388, 0x38A, 37, 1},
    {0x38C, 0x38C, 64, 1}, {0x38E, 0x38F, 63, 1}, {0x391, 0x3A1, 32, 1}, {0x3A3, 0x3AB, 32, 1}, {0x3C2, 0x3C2, 1, 1},
    {0x3CF, 0x3CF, 8, 1}, {0x3D0, 0x3D0, -30, 1}, {0x3D1, 0x3D1, -25, 1}, {0x3D5, 0x3D5, -15, 1}, {0x3D6, 0x3D6, -22, 1},
    {0x3D8, 0x3EE, 1, 2}, {0x3F0, 0x3F0, -54, 1}, {0x3F1, 0x3F1, -48, 1}, {0x3F4, 0x3F4, -60, 1}, {0x3F5, 0x3F5, -64, 1},
    {0x3F7, 0x3F7, 1, 1}, {0x3F9, 0x3F9, -7, 1}, {0x3FA, 0x3FA, 1, 1}, {0x3FD, 0x3FF, -130, 1}, {0x400, 0x40F, 80, 1},
    {0x410, 0x42F, 32, 1}, {0x460, 0x480, 1, 2}, {0x48A, 0x4BE, 1, 2}, {0x4C0, 0x4C0, 15, 1}, {0x4C1, 0x4CD, 1, 2},
    {0x4D0, 0x52E, 1, 2}, {0x531, 0x556, 48, 1}, {0x10A0, 0x10C5, 7264, 1}, {0x10C7, 0x10C7, 7264, 1}, {0x10CD, 0x10CD, 7264, 1},
    {0x13F8, 0x13FD, -8, 1}, {0x1C80, 0x1C80, -6222, 1}, {0x1C81, 0x1C81, -6221, 1}, {0x1C82, 0x1C82, -6212, 1},
    {0x1C83, 0x1C84, -6210, 1}, {0x1C85, 0x1C85, -6211, 1}, {0x1C86, 0x1C86, -6204, 1}, {0x1C87, 0x1C87, -6180, 1},
    {0x1C88, 0x1C88, 35267, 1}, {0x1C89, 0x1C89, 1, 1}, {0x1C90, 0x1CBA, -3008, 1}, {0x1CBD, 0x1CBF, -3008, 1},
    {0x1E00, 0x1E94, 1, 2}, {0x1E9B, 0x1E9B, -58, 1}, {0x1E9E, 0x1E9E, -7615, 1}, {0x1EA0, 0x1EFE, 1, 2}, {0x1F08, 0x1F0F, -8, 1},
    {0x1F18, 0x1F1D, -8, 1}, {0x1F28, 0x1F2F, -8, 1}, {0x1F38, 0x1F3F, -8, 1}, {0x1F48, 0x1F4D, -8, 1}, {0x1F59, 0x1F5F, -8, 2},
    {0x1F68, 0x1F6F, -8, 1}, {0x1F88, 0x1F8F, -8, 1}, {0x1F98, 0x1F9F, -8, 1}, {0x1FA8, 0x1FAF, -8, 1}, {0x1FB8, 0x1FB9, -8, 1},
    {0x1FBA, 0x1FBB, -74, 1}, {0x1FBC, 0x1FBC, -9, 1}, {0x1FBE, 0x1FBE, -7173, 1}, {0x1FC8, 0x1FCB, -86, 1},
    {0x1FCC, 0x1FCC, -9, 1}, {0x1FD3, 0x1FD3, -7235, 1}, {0x1FD8, 0x1FD9, -8, 1}, {0x1FDA, 0x1FDB, -100, 1},
    {0x1FE3, 0x1FE3, -7219, 1}, {0x1FE8, 0x1FE9, -8, 1}, {0x1FEA, 0x1FEB, -112, 1}, {0x1FEC, 0x1FEC, -7, 1},
    {0x1FF8, 0x1FF9, -128, 1}, {0x1FFA, 0x1FFB, -126, 1}, {0x1FFC, 0x1FFC, -9, 1}, {0x2126, 0x2126, -7517, 1},
    {0x212A, 0x212A, -8383, 1}, {0x212B, 0x212B, -8262, 1}, {0x2132, 0x2132, 28, 1}, {0x2160, 0x216F, 16, 1},
    {0x2183, 0x2183, 1, 1}, {0x24B6, 0x24CF, 26, 1}, {0x2C00, 0x2C2F, 48, 1}, {0x2C60, 0x2C60, 1, 1}, {0x2C62, 0x2C62, -10743, 1},
    {0x2C63, 0x2C63, -3814, 1}, {0x2C64, 0x2C64, -10727, 1}, {0x2C67, 0x2C6B, 1, 2}, {0x2C6D, 0x2C6D, -10780, 1},
    {0x2C6E, 0x2C6E, -10749, 1}, {0x2C6F, 0x2C6F, -10783, 1}, {0x2C70, 0x2C70, -10782, 1}, {0x2C72, 0x2C72, 1, 1},
    {0x2C75, 0x2C75, 1, 1}, {0x2C7E, 0x2C7F, -10815, 1}, {0x2C80, 0x2CE2, 1, 2}, {0x2CEB, 0x2CED, 1, 2}, {0x2CF2, 0x2CF2, 1, 1},
    {0xA640, 0xA66C, 1, 2}, {0xA680, 0xA69A, 1, 2}, {0xA722, 0xA72E, 1, 2}, {0xA732, 0xA76E, 1, 2}, {0xA779, 0xA77B, 1, 2},
    {0xA77D, 0xA77D, -35332, 1}, {0xA77E, 0xA786, 1, 2}, {0xA78B, 0xA78B, 1, 1}, {0xA78D, 0xA78D, -42280, 1},
    {0xA790, 0xA792, 1, 2}, {0xA796, 0xA7A8, 1, 2}, {0xA7AA, 0xA7AA, -42308, 1}, {0xA7AB, 0xA7AB, -42319, 1},
    {0xA7AC, 0xA7AC, -42315, 1}, {0xA7AD, 0xA7AD, -42305, 1}, {0xA7AE, 0xA7AE, -42308, 1}, {0xA7B0, 0xA7B0, -42258, 1},
    {0xA7B1, 0xA7B1, -42282, 1}, {0xA7B2, 0xA7B2, -42261, 1}, {0xA7B3, 0xA7B3, 928, 1}, {0xA7B4, 0xA7C2, 1, 2},
    {0xA7C4, 0xA7C4, -48, 1}, {0xA7C5, 0xA7C5, -42307, 1}, {0xA7C6, 0xA7C6, -35384, 1}, {0xA7C7, 0xA7C9, 1, 2},
    {0xA7CB, 0xA7CB, -42343, 1}, {0xA7CC, 0xA7CC, 1, 1}, {0xA7D0, 0xA7D0, 1, 1}, {0xA7D6, 0xA7DA, 1, 2},
    {0xA7DC, 0xA7DC, -42561, 1}, {0xA7F5, 0xA7F5, 1, 1}, {0xAB70, 0xABBF, -38864, 1}, {0xFB05, 0xFB05, 1, 1},
    {0xFF21, 0xFF3A, 32, 1}, {0x10400, 0x10427, 40, 1}, {0x104B0, 0x104D3, 40, 1}, {0x10570, 0x1057A, 39, 1},
    {0x1057C, 0x1058A, 39, 1}, {0x1058C, 0x10592, 39, 1}, {0x10594, 0x10595, 39, 1}, {0x10C80, 0x10CB2, 64, 1},
    {0x10D50, 0x10D65, 32, 1}, {0x118A0, 0x118BF, 32, 1}, {0x16E40, 0x16E5F, 32, 1}, {0x1E900, 0x1E921, 34, 1},
};

char32_t fold(char32_t c) noexcept {
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    // Turkish and Azerbaijani dotted capital I and dotless small i (ADR-1443) fold to plain i, so a
    // search for "istanbul" finds "İstanbul" and "IŞIK" finds "ışık" whatever language the text is
    // in. Unicode's default folding leaves ı alone and makes İ two letters (i and a combining dot).
    if (c == 0x130 || c == 0x131) return 'i';
    const auto* it = std::upper_bound(std::begin(kCaseFoldRanges), std::end(kCaseFoldRanges), c,
                                      [](char32_t x, const FoldRange& r) { return x < r.first; });
    if (it == std::begin(kCaseFoldRanges)) return c;
    --it;
    if (c > it->last || (c - it->first) % it->step != 0) return c;
    return static_cast<char32_t>(static_cast<std::int32_t>(c) + it->delta);
}

// Full case folding (ADR-1374): the letters whose folded form is more than one letter, so that
// "STRASSE" finds "Straße" and a search for "fi" finds the "ﬁ" ligature. Writes up to three code
// points and returns how many; other letters fold one to one with fold().
std::size_t fold_full(char32_t c, char32_t out[3]) noexcept {
    auto put = [&](std::initializer_list<char32_t> cps) {
        std::size_t n = 0;
        for (const char32_t x : cps) out[n++] = x;
        return n;
    };
    switch (c) {
    case 0xDF: // ß
    case 0x1E9E: return put({'s', 's'}); // ẞ
    case 0xFB00: return put({'f', 'f'});
    case 0xFB01: return put({'f', 'i'});
    case 0xFB02: return put({'f', 'l'});
    case 0xFB03: return put({'f', 'f', 'i'});
    case 0xFB04: return put({'f', 'f', 'l'});
    case 0xFB05:
    case 0xFB06: return put({'s', 't'});
    case 0x587: return put({0x565, 0x582}); // Armenian ech-yiwn ligature
    default: out[0] = fold(c); return 1;
    }
}

void append_utf8(std::string& out, char32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

// Every code point that folds like `c` (ADR-1447), `c` included, in code point order: for
// "é" that is É and é, for "k" k, K and the Kelvin sign. Built once from fold().
const std::vector<char32_t>& fold_class(char32_t c) {
    static const auto classes = [] {
        std::unordered_map<char32_t, std::vector<char32_t>> by_fold;
        for (char32_t x = 0; x < 0x1F000; ++x) {
            if (x >= 0xD800 && x < 0xE000) continue;
            const char32_t f = fold(x);
            if (f != x) by_fold[f].push_back(x);
        }
        for (auto& [f, members] : by_fold) {
            members.push_back(f);
            std::sort(members.begin(), members.end());
        }
        return by_fold;
    }();
    static const std::vector<char32_t> none;
    const auto it = classes.find(fold(c));
    return it == classes.end() ? none : it->second;
}

// "\xNN" for one byte of a gamut::regex pattern.
void append_byte(std::string& out, unsigned v) {
    static constexpr char kHex[] = "0123456789abcdef";
    out += "\\x";
    out += kHex[(v >> 4) & 15];
    out += kHex[v & 15];
}

// UTF-8 encoding of `c`, into `b`; returns the length.
int utf8_bytes(char32_t c, unsigned b[4]) {
    if (c < 0x80) return b[0] = c, 1;
    if (c < 0x800) return b[0] = 0xC0 | (c >> 6), b[1] = 0x80 | (c & 0x3F), 2;
    if (c < 0x10000) return b[0] = 0xE0 | (c >> 12), b[1] = 0x80 | ((c >> 6) & 0x3F), b[2] = 0x80 | (c & 0x3F), 3;
    b[0] = 0xF0 | (c >> 18), b[1] = 0x80 | ((c >> 12) & 0x3F), b[2] = 0x80 | ((c >> 6) & 0x3F), b[3] = 0x80 | (c & 0x3F);
    return 4;
}

// Byte-range alternatives matching exactly the UTF-8 encodings of [lo, hi] (ADR-1455), as RE2
// and Rust's regex do it: the range is split until each piece is one byte range per position.
void utf8_range(std::vector<std::string>& alts, char32_t lo, char32_t hi) {
    static constexpr char32_t kMax[] = {0x7F, 0x7FF, 0xFFFF};
    for (const char32_t m : kMax)
        if (lo <= m && hi > m) {
            utf8_range(alts, lo, m);
            utf8_range(alts, m + 1, hi);
            return;
        }
    unsigned a[4], b[4];
    const int n = utf8_bytes(lo, a);
    utf8_bytes(hi, b);
    for (int k = 1; k < n; ++k) {
        const char32_t mask = (char32_t{1} << (6 * k)) - 1;
        if ((lo & ~mask) != (hi & ~mask)) {
            if ((lo & mask) != 0) {
                utf8_range(alts, lo, lo | mask);
                utf8_range(alts, (lo | mask) + 1, hi);
                return;
            }
            if ((hi & mask) != mask) {
                utf8_range(alts, lo, (hi & ~mask) - 1);
                utf8_range(alts, hi & ~mask, hi);
                return;
            }
        }
    }
    std::string seq;
    for (int k = 0; k < n; ++k) {
        if (a[k] == b[k]) {
            append_byte(seq, a[k]);
        } else {
            seq += '[';
            append_byte(seq, a[k]);
            seq += '-';
            append_byte(seq, b[k]);
            seq += ']';
        }
    }
    alts.push_back(std::move(seq));
}

// `\xNN` or `\uNNNN` at pattern[at] (the backslash): the code point it names and the
// escape's length, or 0 (ADR-1455). ECMAScript means code points by them; gamut::regex on bytes
// would match a single byte, so they are rewritten like the letter itself.
std::size_t hex_escape(std::string_view pattern, std::size_t at, char32_t& c) {
    if (at + 1 >= pattern.size()) return 0;
    const std::size_t digits = pattern[at + 1] == 'x' ? 2 : pattern[at + 1] == 'u' ? 4 : 0;
    if (!digits || at + 2 + digits > pattern.size()) return 0;
    char32_t v = 0;
    for (std::size_t k = 0; k < digits; ++k) {
        const char h = pattern[at + 2 + k];
        const int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = v * 16 + static_cast<char32_t>(d);
    }
    if (v >= 0xD800 && v < 0xE000) return 0; // a lone surrogate: left to gamut::regex
    c = v;
    return 2 + digits;
}

// One whole code point of UTF-8 text, never a line break. A search never starts inside a
// letter: a lone continuation byte (malformed text) is not matched.
constexpr std::string_view kAnyCodePoint = "(?:[^\\n\\r\\x80-\\xff]|[\\xc0-\\xff][\\x80-\\xbf]*)";

// ECMAScript's \s beyond ASCII (ADR-1478): no-break space, ogham space mark, the U+2000 spaces,
// line and paragraph separators, narrow no-break space, medium mathematical space, ideographic
// space and the byte order mark. gamut::regex's own \s covers the ASCII ones.
constexpr std::pair<char32_t, char32_t> kWideSpaces[] = {{0x00A0, 0x00A0}, {0x1680, 0x1680}, {0x2000, 0x200A}, {0x2028, 0x2029},
                                                         {0x202F, 0x202F}, {0x205F, 0x205F}, {0x3000, 0x3000}, {0xFEFF, 0xFEFF}};

// Every code point at or above U+0080 that is not a space: what \S adds beyond ASCII.
void add_wide_non_spaces(std::vector<std::pair<char32_t, char32_t>>& wide) {
    char32_t from = 0x80;
    for (const auto& [lo, hi] : kWideSpaces) {
        if (lo > from) wide.emplace_back(from, lo - 1);
        from = hi + 1;
    }
    wide.emplace_back(from, 0x10FFFF);
}

// UTF-8 byte alternatives for the wide spaces, joined with '|'.
std::string wide_space_alternatives() {
    std::vector<std::string> alts;
    for (const auto& [lo, hi] : kWideSpaces) utf8_range(alts, lo, hi);
    std::string out;
    for (std::size_t k = 0; k < alts.size(); ++k) {
        if (k) out += '|';
        out += alts[k];
    }
    return out;
}

// Rewrites one [character class] starting at pattern[i] == '[' (ADR-1455). A class with no
// letter outside ASCII (and, folding, none whose case reaches outside ASCII) is copied as it
// is. Otherwise its ASCII part stays a class and its other code points, ranges and their case
// variants become UTF-8 byte sequences, so "[é]" and "[À-ÿ]" match whole letters; "[^é]"
// becomes "not one of those, then one whole code point".
void rewrite_class(std::string_view pattern, std::size_t& i, bool fold_case, std::string& out) {
    const std::size_t open = i++;
    bool negated = false;
    if (i < pattern.size() && pattern[i] == '^') negated = true, ++i;
    std::string ascii;                       // class body for the ASCII part, as written
    std::vector<std::pair<char32_t, char32_t>> wide; // ranges at or above U+0080
    std::vector<std::pair<char32_t, char32_t>> all;  // every literal range, for folding
    bool closed = false;
    bool bytes_beyond_ascii = false; // \S \W \D in the ASCII part also match lone bytes >= 0x80
    std::vector<std::string> props;  // \p{...} alternatives: Unicode categories (ADR-1486)
    // [:alpha:], [:alnum:], [:upper:] and [:lower:] beyond ASCII, by general category.
    auto posix_props = [&](std::string_view name) {
        const bool cased = fold_case && (name == "upper" || name == "lower");
        if (name == "alpha" || name == "alnum") props.emplace_back("\\p{L}");
        if (name == "alnum") props.emplace_back("\\p{Nd}");
        if (name == "upper" || cased) props.emplace_back("\\p{Lu}"), props.emplace_back("\\p{Lt}");
        if (name == "lower" || cased) props.emplace_back("\\p{Ll}");
    };
    auto literal = [&](std::size_t& at, bool& is_cp) -> char32_t {
        is_cp = true;
        if (pattern[at] == '\\') {
            if (at + 1 >= pattern.size()) return is_cp = false, 0;
            const unsigned char e = static_cast<unsigned char>(pattern[at + 1]);
            if (e >= 0x80) {
                ++at;
                return decode(pattern, at);
            }
            char32_t h = 0;
            if (const std::size_t len = hex_escape(pattern, at, h)) {
                at += len;
                return h;
            }
            if (e == 'p' || e == 'P') { // \p{L}: kept whole as an alternative
                const std::size_t close = pattern.find('}', at);
                if (close != std::string_view::npos && at + 2 < pattern.size() && pattern[at + 2] == '{') {
                    props.emplace_back(pattern.substr(at, close + 1 - at));
                    at = close + 1;
                    return is_cp = false, 1;
                }
            }
            if (e == 's') wide.insert(wide.end(), std::begin(kWideSpaces), std::end(kWideSpaces));
            if (e == 'S') add_wide_non_spaces(wide), bytes_beyond_ascii = true;
            if (e == 'W' || e == 'D') wide.emplace_back(0x80, 0x10FFFF), bytes_beyond_ascii = true;
            if (std::isalnum(e)) { // \d \w \s \xNN \uNNNN \cX ...: left to gamut::regex
                is_cp = false;
                return 0;
            }
            at += 2;
            return e;
        }
        return decode(pattern, at);
    };
    while (i < pattern.size()) {
        if (pattern[i] == ']') {
            closed = true;
            ++i;
            break;
        }
        if (pattern[i] == '[' && i + 1 < pattern.size() && (pattern[i + 1] == ':' || pattern[i + 1] == '=' || pattern[i + 1] == '.')) {
            const std::size_t end = pattern.find(std::string{pattern[i + 1], ']'}, i + 2);
            const std::size_t stop = end == std::string_view::npos ? pattern.size() : end + 2;
            ascii.append(pattern.substr(i, stop - i));
            if (pattern[i + 1] == ':' && end != std::string_view::npos) posix_props(pattern.substr(i + 2, end - i - 2));
            i = stop;
            continue;
        }
        const std::size_t start = i;
        bool is_cp = false;
        std::size_t at = i;
        const char32_t lo = literal(at, is_cp);
        if (!is_cp && lo == 1) { // a \p{...} already taken into props
            i = at;
            continue;
        }
        if (!is_cp) { // an escape gamut::regex reads: copied with its next character
            const std::size_t len = std::min<std::size_t>(2, pattern.size() - i);
            ascii.append(pattern.substr(i, len));
            i += len;
            continue;
        }
        char32_t hi = lo;
        if (at + 1 < pattern.size() && pattern[at] == '-' && pattern[at + 1] != ']') {
            std::size_t at2 = at + 1;
            bool is_cp2 = false;
            const char32_t h = literal(at2, is_cp2);
            if (is_cp2 && h >= lo) hi = h, at = at2;
        }
        i = at;
        all.emplace_back(lo, hi);
        if (hi < 0x80) {
            ascii.append(pattern.substr(start, at - start));
        } else {
            if (lo < 0x80) {
                append_byte(ascii, lo);
                ascii += '-';
                append_byte(ascii, 0x7F);
            }
            wide.emplace_back(std::max<char32_t>(lo, 0x80), hi);
        }
    }
    if (fold_case) {
        // Case variants of every letter in the class, the ASCII ones for gamut::regex's icase.
        for (const auto& [lo, hi] : all) {
            if (hi - lo > 0x30000) continue; // a whole-plane range already covers its cases
            for (char32_t c = lo; c <= hi; ++c) {
                if (c >= 0xD800 && c < 0xE000) continue;
                for (const char32_t v : fold_class(c)) {
                    if (v >= lo && v <= hi) continue;
                    if (v >= 0x80) wide.emplace_back(v, v);
                    else if (c >= 0x80) append_byte(ascii, v);
                }
            }
        }
    }
    if (!closed) { // unterminated: gamut::regex reports it
        out.append(pattern.substr(open, i - open));
        return;
    }
    if (wide.empty() && props.empty()) {
        if (!negated) out.append(pattern.substr(open, i - open)); // nothing outside ASCII
        else out += "(?:[^" + ascii + "\\x80-\\xff]|[\\xc0-\\xff][\\x80-\\xbf]*)"; // [^a] takes é whole
        return;
    }
    std::sort(wide.begin(), wide.end());
    std::vector<std::pair<char32_t, char32_t>> merged;
    for (const auto& r : wide) {
        if (!merged.empty() && r.first <= merged.back().second + 1) merged.back().second = std::max(merged.back().second, r.second);
        else merged.push_back(r);
    }
    if (!ascii.empty() && ascii[0] == '^') ascii.insert(0, 1, '\\'); // a literal ^, not a negation
    std::vector<std::string> alts;
    if (!ascii.empty()) alts.push_back(bytes_beyond_ascii ? "(?=[\\x00-\\x7f])[" + ascii + "]" : "[" + ascii + "]");
    alts.insert(alts.end(), props.begin(), props.end());
    for (const auto& [lo, hi] : merged) {
        if (lo <= 0xD7FF && hi >= 0xE000) { // UTF-8 has no surrogates
            utf8_range(alts, lo, 0xD7FF);
            utf8_range(alts, 0xE000, std::min<char32_t>(hi, 0x10FFFF));
        } else {
            utf8_range(alts, lo, std::min<char32_t>(hi, 0x10FFFF));
        }
    }
    std::string set = "(?:";
    for (std::size_t k = 0; k < alts.size(); ++k) {
        if (k) set += '|';
        set += alts[k];
    }
    set += ')';
    if (negated) out += "(?:(?!" + set + ")" + std::string{kAnyCodePoint} + ")";
    else out += set;
}

// A regular expression that reads UTF-8 by code point (ADR-1447, ADR-1455). gamut::regex works
// on bytes and its icase flag folds ASCII only. Outside a [character class], a letter outside
// ASCII becomes a group, so a following quantifier takes the whole letter, and with `fold_case`
// the group lists every spelling that folds like it, as a plain search does: "é" turns into
// "(?:É|é)", and "k", "s" and "i" reach the Kelvin sign, long s and Turkish i. "." matches one
// whole code point. A class that names letters outside ASCII is rewritten by rewrite_class.
// Escapes are copied unchanged and groups are non-capturing, so $1..$9 still name the user's
// groups.
std::string regex_pattern(std::string_view pattern, bool fold_case) {
    std::string out;
    out.reserve(pattern.size() * 2);
    for (std::size_t i = 0; i < pattern.size();) {
        const char b = pattern[i];
        char32_t esc = 0;
        if (const std::size_t len = b == '\\' ? hex_escape(pattern, i, esc) : 0; len && esc >= 0x80) {
            // \u00e9 is é: written out as the letter, folded and grouped like one.
            std::string letter;
            append_utf8(letter, esc);
            const std::string sub = regex_pattern(letter, fold_case);
            out += sub.front() == '(' ? sub : "(?:" + sub + ")";
            i += len;
            continue;
        }
        if (b == '\\' && i + 1 < pattern.size()) {
            // Whole code points for the escapes that reach beyond ASCII (ADR-1478).
            const char e = pattern[i + 1];
            if (e == 's' || e == 'S' || e == 'W' || e == 'D') {
                static const std::string spaces = wide_space_alternatives();
                if (e == 's') out += "(?:\\s|" + spaces + ")";
                else if (e == 'S') out += "(?:(?!\\s|" + spaces + ")(?:[^\\x80-\\xff]|[\\xc0-\\xff][\\x80-\\xbf]*))";
                else out += std::string{"(?:[^\\"} + (e == 'W' ? 'w' : 'd') + "\\x80-\\xff]|[\\xc0-\\xff][\\x80-\\xbf]*)";
                i += 2;
                continue;
            }
        }
        if (b == '\\') {
            out += b;
            ++i;
            if (i < pattern.size()) {
                const std::size_t start = i;
                decode(pattern, i);
                out.append(pattern.substr(start, i - start));
            }
            continue;
        }
        if (b == '[') {
            rewrite_class(pattern, i, fold_case, out);
            continue;
        }
        if (b == '.') {
            out += kAnyCodePoint;
            ++i;
            continue;
        }
        const std::size_t start = i;
        const char32_t c = decode(pattern, i);
        if (c >= 0xDC80 && c < 0xDD00) { // a malformed byte: copied as is
            out.append(pattern.substr(start, i - start));
            continue;
        }
        static const std::vector<char32_t> kNone;
        const std::vector<char32_t>& spellings = fold_case ? fold_class(c) : kNone;
        const bool wide = c >= 0x80 || std::any_of(spellings.begin(), spellings.end(), [](char32_t x) { return x >= 0x80; });
        if (!wide) {
            out.append(pattern.substr(start, i - start));
            continue;
        }
        out += "(?:";
        if (spellings.size() < 2) {
            out.append(pattern.substr(start, i - start));
        } else {
            for (std::size_t k = 0; k < spellings.size(); ++k) {
                if (k) out += '|';
                append_utf8(out, spellings[k]);
            }
        }
        out += ')';
    }
    return out;
}

// Folded code points of `text`, for a case-insensitive needle.
std::u32string folded(std::string_view text) {
    std::u32string out;
    char32_t buf[3];
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t n = fold_full(decode(text, i), buf);
        out.append(buf, n);
    }
    return out;
}

// Bytes of `line` from `pos` that match the folded needle, or 0. A letter that folds to several
// (ß to ss) must match whole: a needle never ends or starts inside one.
std::size_t folded_match(std::string_view line, std::size_t pos, const std::u32string& needle) noexcept {
    std::size_t i = pos;
    std::size_t k = 0;
    char32_t buf[3];
    while (k < needle.size()) {
        if (i >= line.size()) return 0;
        const std::size_t n = fold_full(decode(line, i), buf);
        if (k + n > needle.size()) return 0;
        for (std::size_t j = 0; j < n; ++j)
            if (buf[j] != needle[k + j]) return 0;
        k += n;
    }
    return i - pos;
}

bool at_word_edges(std::string_view line, std::size_t pos, std::size_t len) noexcept {
    if (pos > 0 && word_char(line[pos - 1]) && word_char(line[pos])) return false;
    const std::size_t end = pos + len;
    return !(end < line.size() && len > 0 && word_char(line[end - 1]) && word_char(line[end]));
}

// A compiled query: a regular expression or a (possibly lowercased) needle.
struct Matcher {
    std::optional<regex::Regex> re;
    std::string needle;
    std::u32string folded_needle; // when !match_case (ADR-1201)
    bool match_case{false};
    bool whole_word{false};
    bool empty_matches{false};
    mutable std::size_t lines_skipped{0}; // regular expression: lines too complex to match

    // Calls fn(pos, len, regex match or nullptr, start of its "$`") for each match in `line`, left to right, not
    // overlapping. Stops when fn returns false.
    template <typename Fn> bool each(std::string_view line, Fn&& fn) const {
        if (re) {
            // The matches are found before any is reported, so a line the engine gives up on
            // (its step budget ran out, ADR-1474) reports none rather than some.
            std::vector<regex::Captures> found;
            const auto r = re->each(line, [&](const regex::Captures& c) {
                found.push_back(c);
                return true;
            });
            if (r == regex::Outcome::GaveUp) {
                ++lines_skipped;
                return true;
            }
            for (std::size_t k = 0; k < found.size(); ++k) {
                const std::size_t pos = found[k].position(), len = found[k].length();
                if (len == 0 && !empty_matches) continue; // empty matches ("x*") would flood the results
                if (whole_word && !at_word_edges(line, pos, len)) continue;
                const std::size_t prefix_from = k > 0 ? found[k - 1].end() : 0; // "$`" as std::regex_iterator gives it
                if (!fn(pos, len, &found[k], prefix_from)) return false;
            }
            return true;
        }
        if (!match_case) {
            for (std::size_t pos = 0; pos < line.size();) {
                const std::size_t n = folded_match(line, pos, folded_needle);
                if (n > 0 && (!whole_word || at_word_edges(line, pos, n))) {
                    if (!fn(pos, n, nullptr, 0)) return false;
                    pos += n;
                } else {
                    decode(line, pos); // next character, not next byte
                }
            }
            return true;
        }
        const std::size_t n = needle.size();
        for (std::size_t pos = 0; pos + n <= line.size();) {
            bool hit = true;
            for (std::size_t i = 0; i < n && hit; ++i) hit = line[pos + i] == needle[i];
            if (hit && (!whole_word || at_word_edges(line, pos, n))) {
                if (!fn(pos, n, nullptr, 0)) return false;
                pos += n;
            } else {
                ++pos;
            }
        }
        return true;
    }
};

Result<Matcher> compile(const Options& o) {
    if (o.query.empty()) return make_error(ErrorCode::InvalidArgument, "the search text is empty");
    if (o.query.find('\n') != std::string::npos) return make_error(ErrorCode::InvalidArgument, "the search text spans lines; search one line at a time");
    Matcher m;
    m.match_case = o.match_case;
    m.whole_word = o.whole_word;
    m.empty_matches = o.empty_matches;
    if (o.regex) {
        auto re = regex::Regex::compile(regex_pattern(o.query, !o.match_case), !o.match_case);
        if (!re) return make_error(ErrorCode::InvalidArgument, std::format("invalid regular expression: {}", re.error().message));
        m.re.emplace(std::move(*re));
    } else {
        m.needle = o.query;
        if (!o.match_case) m.folded_needle = folded(o.query);
    }
    return m;
}

// Calls fn(line_number, line_offset, line) for each line, without its '\n' or "\r\n".
template <typename Fn> void each_line(std::string_view text, Fn&& fn) {
    std::uint32_t number = 1;
    for (std::size_t start = 0; start <= text.size(); ++number) {
        std::size_t end = text.find('\n', start);
        const bool last = end == std::string_view::npos;
        if (last) end = text.size();
        std::string_view line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (last && line.empty() && start == text.size() && number > 1) return; // trailing newline
        if (!fn(number, start, line)) return;
        if (last) return;
        start = end + 1;
    }
}

std::size_t utf8_back(std::string_view s, std::size_t i) noexcept {
    while (i > 0 && i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    return i;
}

Match make_match(std::string_view file, std::uint32_t line_no, std::string_view line, std::size_t pos, std::size_t len) {
    Match m;
    m.file = std::string(file);
    m.line = line_no;
    m.column = static_cast<std::uint32_t>(pos + 1);
    std::uint32_t chars = 0;
    for (std::size_t i = 0; i < pos && i < line.size(); ++i)
        if ((static_cast<unsigned char>(line[i]) & 0xC0) != 0x80) ++chars;
    m.character = chars + 1;
    m.length = static_cast<std::uint32_t>(len);
    if (line.size() <= kContext) {
        m.text = std::string(line);
        m.text_offset = static_cast<std::uint32_t>(pos);
    } else {
        const std::size_t from = utf8_back(line, pos > kContext / 4 ? pos - kContext / 4 : 0);
        const std::size_t to = utf8_back(line, std::min(line.size(), from + kContext));
        m.text = std::string(line.substr(from, std::max(to, std::min(line.size(), pos + len)) - from));
        m.text_offset = static_cast<std::uint32_t>(pos - from);
    }
    return m;
}

bool matches_include(const std::filesystem::path& p, const std::vector<std::string>& include) {
    if (include.empty()) return true;
    const std::string name = p.filename().string();
    std::string lname = name;
    for (char& c : lname) c = lower(c);
    for (std::string pat : include) {
        for (char& c : pat) c = lower(c);
        if (pat.starts_with("*")) pat.erase(0, 1);
        if (!pat.empty() && pat.front() != '.') pat.insert(pat.begin(), '.');
        if (pat.empty() || lname.ends_with(pat)) return true;
    }
    return false;
}

bool skipped_dir(const std::filesystem::path& rel) {
    const std::string name = rel.filename().string();
    if (name.starts_with(".")) return true;              // .gamut (derived data), .git, .vscode...
    return rel.has_parent_path() ? false : name == "build"; // the project's own build output
}

// The searchable files under root, sorted by relative path.
Result<std::vector<std::pair<std::string, std::filesystem::path>>> list_text_candidates(const fs::Path& root, const Options& o,
                                                                                         const std::atomic<bool>* cancel) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return make_error(ErrorCode::NotFound, std::format("{} is not a folder", root.string()));
    std::vector<std::pair<std::string, std::filesystem::path>> files;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot list {}: {}", root.string(), ec.message()));
    for (const std::filesystem::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        if (cancel && cancel->load(std::memory_order_relaxed)) return make_error(ErrorCode::Cancelled, "search cancelled");
        const std::filesystem::path rel = it->path().lexically_relative(root);
        std::error_code tec;
        if (it->is_directory(tec)) {
            if (skipped_dir(rel) || it->is_symlink(tec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(tec)) continue;
        if (rel.filename().string().starts_with(".")) continue; // backups (.x.vbak1), temporaries, dotfiles
        if (!matches_include(rel, o.include)) continue;
        files.emplace_back(rel.generic_string(), it->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

// The file's text, or nullopt when it is binary or too large.
Result<std::optional<std::string>> read_searchable(const std::filesystem::path& path, std::uint64_t max_bytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot read {}: {}", path.string(), ec.message()));
    if (size > max_bytes) return std::optional<std::string>{};
    auto text = fs::read_text(path, max_bytes);
    if (!text) return std::move(text).error();
    if (std::string_view(*text).substr(0, kSniff).find('\0') != std::string_view::npos) return std::optional<std::string>{};
    return std::optional<std::string>(std::move(*text));
}

// `text` with every match of `m` replaced; `count` receives the number of replacements.
std::string replace_with(const Matcher& m, std::string_view text, std::string_view replacement, std::size_t& count) {
    std::string out;
    out.reserve(text.size());
    std::size_t copied = 0;
    count = 0;
    each_line(text, [&](std::uint32_t, std::size_t offset, std::string_view line) {
        return m.each(line, [&](std::size_t pos, std::size_t len, const regex::Captures* rm, std::size_t prefix_from) {
            out.append(text.substr(copied, offset + pos - copied));
            if (rm) out += m.re->format(replacement, line, *rm, prefix_from);
            else out.append(replacement);
            copied = offset + pos + len;
            ++count;
            return true;
        });
    });
    out.append(text.substr(copied));
    return out;
}

} // namespace

Status validate(const Options& options) {
    auto m = compile(options);
    if (!m) return std::move(m).error();
    return {};
}

Result<std::vector<Match>> find_in_text(std::string_view text, const Options& options, std::string_view file) {
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    std::vector<Match> out;
    each_line(text, [&](std::uint32_t n, std::size_t, std::string_view line) {
        return matcher->each(line, [&](std::size_t pos, std::size_t len, const regex::Captures*, std::size_t) {
            out.push_back(make_match(file, n, line, pos, len));
            return out.size() < options.max_matches;
        });
    });
    return out;
}

Result<Report> find_in_files(const fs::Path& root, const Options& options, const std::atomic<bool>* cancel) {
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    auto files = list_text_candidates(root, options, cancel);
    if (!files) return std::move(files).error();
    Report report;
    for (const auto& [rel, path] : *files) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return make_error(ErrorCode::Cancelled, "search cancelled");
        auto text = read_searchable(path, options.max_file_bytes);
        if (!text || !*text) {
            ++report.files_skipped;
            continue;
        }
        ++report.files_searched;
        const std::size_t before = report.matches.size();
        bool cancelled = false;
        each_line(**text, [&](std::uint32_t n, std::size_t, std::string_view line) {
            // Cancel also stops inside a big file, between lines (ADR-1476).
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                cancelled = true;
                return false;
            }
            return matcher->each(line, [&](std::size_t pos, std::size_t len, const regex::Captures*, std::size_t) {
                if (report.matches.size() >= options.max_matches) {
                    report.truncated = true;
                    return false;
                }
                report.matches.push_back(make_match(rel, n, line, pos, len));
                return true;
            });
        });
        if (cancelled) return make_error(ErrorCode::Cancelled, "search cancelled");
        if (report.matches.size() > before) ++report.files_matched;
        if (report.truncated) break;
    }
    report.lines_skipped = matcher->lines_skipped;
    return report;
}

Result<std::string> replace_in_text(std::string_view text, const Options& options, std::string_view replacement, std::size_t* count) {
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    std::size_t n = 0;
    std::string out = replace_with(*matcher, text, replacement, n);
    if (count) *count = n;
    return out;
}

Result<ReplaceReport> replace_in_files(const fs::Path& root, const Options& options, std::string_view replacement,
                                       const std::vector<std::string>& only) {
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    auto files = list_text_candidates(root, options, nullptr);
    if (!files) return std::move(files).error();
    ReplaceReport report;
    for (const auto& [rel, path] : *files) {
        if (!only.empty() && std::find(only.begin(), only.end(), rel) == only.end()) continue;
        auto text = read_searchable(path, options.max_file_bytes);
        if (!text || !*text) continue;
        std::size_t n = 0;
        const std::string replaced = replace_with(*matcher, **text, replacement, n);
        if (n == 0 || replaced == **text) continue;
        if (auto st = fs::write_text_atomic(path, replaced); !st) {
            report.errors.push_back(std::format("{}: {}", rel, st.error().message));
            continue;
        }
        report.files.push_back(rel);
        report.replacements += n;
    }
    report.lines_skipped = matcher->lines_skipped;
    return report;
}

} // namespace gamut::text_search
