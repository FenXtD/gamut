// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameui/plural.hpp"

#include <array>
#include <cmath>
#include <initializer_list>

namespace gamut::gameui {

namespace {

using C = PluralCategory;

// CLDR operands. `n` tests ("n = 1", "n % 10 = 2..9") only match integers, which is the same as
// testing i with v = 0, because a range in CLDR contains integers only.
struct Operands {
    std::uint64_t i{0}; // integer digits
    std::uint32_t v{0}; // number of visible fraction digits
    std::uint64_t f{0}; // visible fraction digits as an integer
    [[nodiscard]] bool integer() const noexcept { return v == 0; }
    [[nodiscard]] bool n_is(std::uint64_t x) const noexcept { return v == 0 && i == x; }
};

Operands operands(double x) noexcept {
    Operands o;
    const double n = std::fabs(x);
    if (n >= 1e12) { // beyond the precision of 6 fraction digits: treat as an integer
        o.i = n >= 1.8e19 ? UINT64_MAX : static_cast<std::uint64_t>(n);
        return o;
    }
    const auto scaled = static_cast<std::uint64_t>(std::llround(n * 1e6));
    o.i = scaled / 1000000u;
    std::uint64_t frac = scaled % 1000000u;
    if (frac == 0) return o;
    o.v = 6;
    while (frac % 10 == 0) {
        frac /= 10;
        --o.v;
    }
    o.f = frac;
    return o;
}

bool in(std::uint64_t x, std::uint64_t lo, std::uint64_t hi) noexcept { return x >= lo && x <= hi; }

// Language subtag, lower-cased (at most 8 letters, as in BCP 47), plus whether the locale is
// European Portuguese. Allocation-free so plural_category stays noexcept.
struct Language {
    std::array<char, 8> text{};
    std::size_t size{0};
    bool pt_pt{false};
    [[nodiscard]] std::string_view view() const noexcept { return {text.data(), size}; }
};

char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

Language language_of(std::string_view locale) noexcept {
    Language out;
    std::size_t k = 0;
    for (; k < locale.size() && locale[k] != '-' && locale[k] != '_'; ++k)
        if (out.size < out.text.size()) out.text[out.size++] = lower(locale[k]);
    if (k < locale.size() && out.view() == "pt") {
        const std::string_view region = locale.substr(k + 1, 2);
        out.pt_pt = region.size() == 2 && lower(region[0]) == 'p' && lower(region[1]) == 't' &&
                    (locale.size() == k + 3 || locale[k + 3] == '-' || locale[k + 3] == '_');
    }
    return out;
}

enum class Rule : std::uint8_t {
    Other,     // ja zh ko th vi id ms lo km my yo ...
    OneI1V0,   // en de nl sv fi et ur ... : one i = 1 and v = 0
    OneN1,     // el hu tr bg nb ta te ml sw ka ... : one n = 1
    Romance,   // es it ca pt-PT : one, many (multiples of a million)
    French,    // fr pt : one i = 0,1; many
    Hindi,     // hi bn gu kn fa am as zu : one i = 0 or n = 1
    EastSlavic, // ru uk be
    Serbian,   // sr hr bs sh
    Polish,
    Czech,     // cs sk
    Arabic,
    Hebrew,
    Lithuanian,
    Latvian,
    Romanian,
    Slovenian,
    Irish,
    Welsh,
    Filipino,  // fil tl
    Icelandic,
    Macedonian,
    Danish,
    Armenian,  // hy ff kab : one i = 0,1 (no "many", unlike French)
    Sinhala,   // si : one n = 0,1 or i = 0 and f = 1
    ZeroOne,   // pa ak ln mg ti wa : one n = 0..1
};

struct LangRule {
    std::string_view lang;
    Rule rule;
};

constexpr std::array kRules{
    LangRule{"af", Rule::OneN1},     LangRule{"am", Rule::Hindi},      LangRule{"ar", Rule::Arabic},
    LangRule{"as", Rule::Hindi},     LangRule{"az", Rule::OneN1},      LangRule{"be", Rule::EastSlavic},
    LangRule{"bg", Rule::OneN1},     LangRule{"bn", Rule::Hindi},      LangRule{"bs", Rule::Serbian},
    LangRule{"ca", Rule::Romance},   LangRule{"cs", Rule::Czech},      LangRule{"cy", Rule::Welsh},
    LangRule{"da", Rule::Danish},    LangRule{"de", Rule::OneI1V0},    LangRule{"el", Rule::OneN1},
    LangRule{"en", Rule::OneI1V0},   LangRule{"eo", Rule::OneN1},      LangRule{"es", Rule::Romance},
    LangRule{"et", Rule::OneI1V0},   LangRule{"eu", Rule::OneN1},      LangRule{"fa", Rule::Hindi},
    LangRule{"fi", Rule::OneI1V0},   LangRule{"fil", Rule::Filipino},  LangRule{"fr", Rule::French},
    LangRule{"fy", Rule::OneI1V0},   LangRule{"ga", Rule::Irish},      LangRule{"gl", Rule::OneI1V0},
    LangRule{"gu", Rule::Hindi},     LangRule{"he", Rule::Hebrew},     LangRule{"hi", Rule::Hindi},
    LangRule{"hr", Rule::Serbian},   LangRule{"hu", Rule::OneN1},      LangRule{"hy", Rule::Armenian},
    LangRule{"id", Rule::Other},     LangRule{"is", Rule::Icelandic},  LangRule{"it", Rule::Romance},
    LangRule{"iw", Rule::Hebrew},    LangRule{"ja", Rule::Other},      LangRule{"jv", Rule::Other},
    LangRule{"ka", Rule::OneN1},     LangRule{"kk", Rule::OneN1},      LangRule{"km", Rule::Other},
    LangRule{"kn", Rule::Hindi},     LangRule{"ko", Rule::Other},      LangRule{"ky", Rule::OneN1},
    LangRule{"lo", Rule::Other},     LangRule{"lt", Rule::Lithuanian}, LangRule{"lv", Rule::Latvian},
    LangRule{"mk", Rule::Macedonian}, LangRule{"ml", Rule::OneN1},     LangRule{"mn", Rule::OneN1},
    LangRule{"mr", Rule::OneN1},     LangRule{"ms", Rule::Other},      LangRule{"my", Rule::Other},
    LangRule{"nb", Rule::OneN1},     LangRule{"ne", Rule::OneN1},      LangRule{"nl", Rule::OneI1V0},
    LangRule{"nn", Rule::OneN1},     LangRule{"no", Rule::OneN1},      LangRule{"or", Rule::OneN1},
    LangRule{"pa", Rule::ZeroOne},     LangRule{"pl", Rule::Polish},     LangRule{"ps", Rule::OneN1},
    LangRule{"pt", Rule::French},    LangRule{"ro", Rule::Romanian},   LangRule{"ru", Rule::EastSlavic},
    LangRule{"sh", Rule::Serbian},   LangRule{"si", Rule::Sinhala},      LangRule{"sk", Rule::Czech},
    LangRule{"sl", Rule::Slovenian}, LangRule{"sq", Rule::OneN1},      LangRule{"sr", Rule::Serbian},
    LangRule{"sv", Rule::OneI1V0},   LangRule{"sw", Rule::OneI1V0},    LangRule{"ta", Rule::OneN1},
    LangRule{"te", Rule::OneN1},     LangRule{"th", Rule::Other},      LangRule{"tl", Rule::Filipino},
    LangRule{"tr", Rule::OneN1},     LangRule{"uk", Rule::EastSlavic}, LangRule{"ur", Rule::OneI1V0},
    LangRule{"uz", Rule::OneN1},     LangRule{"vi", Rule::Other},      LangRule{"yo", Rule::Other},
    LangRule{"yue", Rule::Other},    LangRule{"zh", Rule::Other},      LangRule{"zu", Rule::Hindi},
};

Rule rule_for(std::string_view locale) noexcept {
    const Language l = language_of(locale);
    if (l.pt_pt) return Rule::Romance;
    const std::string_view lang = l.view();
    for (const LangRule& r : kRules)
        if (r.lang == lang) return r.rule;
    return Rule::OneI1V0;
}

// "many" for e = 0 in es/fr/it/pt/ca: a non-zero exact multiple of a million.
bool million(const Operands& o) noexcept { return o.v == 0 && o.i != 0 && o.i % 1000000u == 0; }

PluralCategory apply(Rule rule, const Operands& o) noexcept {
    const std::uint64_t i10 = o.i % 10, i100 = o.i % 100;
    const std::uint64_t f10 = o.f % 10, f100 = o.f % 100;
    switch (rule) {
    case Rule::Other: return C::Other;
    case Rule::OneI1V0: return o.i == 1 && o.v == 0 ? C::One : C::Other;
    case Rule::OneN1: return o.n_is(1) ? C::One : C::Other;
    case Rule::Romance:
        if (o.i == 1 && o.v == 0) return C::One;
        return million(o) ? C::Many : C::Other;
    case Rule::French:
        if (o.i <= 1) return C::One;
        return million(o) ? C::Many : C::Other;
    case Rule::Hindi: return o.i == 0 || o.n_is(1) ? C::One : C::Other;
    case Rule::EastSlavic:
        if (!o.integer()) return C::Other;
        if (i10 == 1 && i100 != 11) return C::One;
        if (in(i10, 2, 4) && !in(i100, 12, 14)) return C::Few;
        return C::Many;
    case Rule::Serbian:
        if ((o.v == 0 && i10 == 1 && i100 != 11) || (f10 == 1 && f100 != 11)) return C::One;
        if ((o.v == 0 && in(i10, 2, 4) && !in(i100, 12, 14)) || (in(f10, 2, 4) && !in(f100, 12, 14))) return C::Few;
        return C::Other;
    case Rule::Polish:
        if (!o.integer()) return C::Other;
        if (o.i == 1) return C::One;
        if (in(i10, 2, 4) && !in(i100, 12, 14)) return C::Few;
        return C::Many;
    case Rule::Czech:
        if (!o.integer()) return C::Many;
        if (o.i == 1) return C::One;
        if (in(o.i, 2, 4)) return C::Few;
        return C::Other;
    case Rule::Arabic:
        if (!o.integer()) return C::Other;
        if (o.i == 0) return C::Zero;
        if (o.i == 1) return C::One;
        if (o.i == 2) return C::Two;
        if (in(i100, 3, 10)) return C::Few;
        if (in(i100, 11, 99)) return C::Many;
        return C::Other;
    case Rule::Hebrew:
        if ((o.i == 1 && o.v == 0) || (o.i == 0 && o.v != 0)) return C::One;
        if (o.i == 2 && o.v == 0) return C::Two;
        return C::Other;
    case Rule::Lithuanian:
        if (!o.integer()) return C::Many;
        if (i10 == 1 && !in(i100, 11, 19)) return C::One;
        if (in(i10, 2, 9) && !in(i100, 11, 19)) return C::Few;
        return C::Other;
    case Rule::Latvian:
        if ((o.integer() && (i10 == 0 || in(i100, 11, 19))) || (o.v == 2 && in(f100, 11, 19))) return C::Zero;
        if ((o.integer() && i10 == 1 && i100 != 11) || (o.v == 2 && f10 == 1 && f100 != 11) ||
            (o.v != 2 && f10 == 1))
            return C::One;
        return C::Other;
    case Rule::Romanian:
        if (o.i == 1 && o.v == 0) return C::One;
        // few: v != 0 or n = 0 or n != 1 and n % 100 = 1..19 (so 101 and 1001 are few).
        if (o.v != 0 || o.i == 0 || in(i100, 1, 19)) return C::Few;
        return C::Other;
    case Rule::Slovenian:
        if (o.v != 0) return C::Few;
        if (i100 == 1) return C::One;
        if (i100 == 2) return C::Two;
        if (in(i100, 3, 4)) return C::Few;
        return C::Other;
    case Rule::Irish:
        if (!o.integer()) return C::Other;
        if (o.i == 1) return C::One;
        if (o.i == 2) return C::Two;
        if (in(o.i, 3, 6)) return C::Few;
        if (in(o.i, 7, 10)) return C::Many;
        return C::Other;
    case Rule::Welsh:
        if (!o.integer()) return C::Other;
        switch (o.i) {
        case 0: return C::Zero;
        case 1: return C::One;
        case 2: return C::Two;
        case 3: return C::Few;
        case 6: return C::Many;
        default: return C::Other;
        }
    case Rule::Filipino: {
        const bool bad_i = i10 == 4 || i10 == 6 || i10 == 9;
        const bool bad_f = f10 == 4 || f10 == 6 || f10 == 9;
        if ((o.v == 0 && in(o.i, 1, 3)) || (o.v == 0 && !bad_i) || (o.v != 0 && !bad_f)) return C::One;
        return C::Other;
    }
    case Rule::Icelandic:
        // one: t = 0 and i % 10 = 1 and i % 100 != 11, or t % 10 = 1 and t % 100 != 11
        // (t: f without trailing zeros, which is f here).
        if ((o.f == 0 && i10 == 1 && i100 != 11) || (f10 == 1 && f100 != 11)) return C::One;
        return C::Other;
    case Rule::Macedonian:
        if ((o.v == 0 && i10 == 1 && i100 != 11) || (f10 == 1 && f100 != 11)) return C::One;
        return C::Other;
    case Rule::Danish:
        if (o.n_is(1) || (o.f != 0 && o.i <= 1)) return C::One;
        return C::Other;
    case Rule::Armenian: return o.i <= 1 ? C::One : C::Other;
    case Rule::ZeroOne: return o.n_is(0) || o.n_is(1) ? C::One : C::Other;
    case Rule::Sinhala: return o.n_is(0) || o.n_is(1) || (o.i == 0 && o.f == 1) ? C::One : C::Other;
    }
    return C::Other;
}

// CLDR 44 ordinal rules (ordinals.xml). Every other language has "other" only.
enum class Ordinal : std::uint8_t {
    English,     // en: 1st 2nd 3rd, 11th-13th
    OneN1,       // fr fil tl ga hy lo ms ro mo vi: one n = 1
    Hungarian,   // hu: one n = 1,5
    Italian,     // it sc scn: many n = 11,8,80,800
    Swedish,     // sv: one n % 10 = 1,2 and n % 100 != 11,12
    Catalan,     // ca: one 1,3; two 2; few 4
    Welsh,       // cy
    Georgian,    // ka
    Kazakh,      // kk
    Macedonian,  // mk
    Albanian,    // sq
    Azerbaijani, // az
    Belarusian,  // be
    Ukrainian,   // uk
    Turkmen,     // tk
    Hindi,       // hi gu
    Bengali,     // bn as
    Marathi,     // mr
    Nepali,      // ne
    Odia,        // or
    Gaelic,      // gd
};

struct LangOrdinal {
    std::string_view lang;
    Ordinal rule;
};

constexpr std::array kOrdinals{
    LangOrdinal{"as", Ordinal::Bengali},  LangOrdinal{"az", Ordinal::Azerbaijani}, LangOrdinal{"be", Ordinal::Belarusian},
    LangOrdinal{"bn", Ordinal::Bengali},  LangOrdinal{"ca", Ordinal::Catalan},     LangOrdinal{"cy", Ordinal::Welsh},
    LangOrdinal{"en", Ordinal::English},  LangOrdinal{"fil", Ordinal::OneN1},      LangOrdinal{"fr", Ordinal::OneN1},
    LangOrdinal{"ga", Ordinal::OneN1},    LangOrdinal{"gd", Ordinal::Gaelic},      LangOrdinal{"gu", Ordinal::Hindi},
    LangOrdinal{"hi", Ordinal::Hindi},    LangOrdinal{"hu", Ordinal::Hungarian},   LangOrdinal{"hy", Ordinal::OneN1},
    LangOrdinal{"it", Ordinal::Italian},  LangOrdinal{"ka", Ordinal::Georgian},    LangOrdinal{"kk", Ordinal::Kazakh},
    LangOrdinal{"lo", Ordinal::OneN1},    LangOrdinal{"mk", Ordinal::Macedonian},  LangOrdinal{"mo", Ordinal::OneN1},
    LangOrdinal{"mr", Ordinal::Marathi},  LangOrdinal{"ms", Ordinal::OneN1},       LangOrdinal{"ne", Ordinal::Nepali},
    LangOrdinal{"or", Ordinal::Odia},     LangOrdinal{"ro", Ordinal::OneN1},       LangOrdinal{"sc", Ordinal::Italian},
    LangOrdinal{"scn", Ordinal::Italian}, LangOrdinal{"sq", Ordinal::Albanian},    LangOrdinal{"sv", Ordinal::Swedish},
    LangOrdinal{"tk", Ordinal::Turkmen},  LangOrdinal{"tl", Ordinal::OneN1},       LangOrdinal{"uk", Ordinal::Ukrainian},
    LangOrdinal{"vi", Ordinal::OneN1},
};

bool any_of(std::uint64_t x, std::initializer_list<std::uint64_t> values) noexcept {
    for (const std::uint64_t v : values)
        if (x == v) return true;
    return false;
}

PluralCategory apply_ordinal(Ordinal rule, std::uint64_t n) noexcept {
    const std::uint64_t n10 = n % 10, n100 = n % 100;
    switch (rule) {
    case Ordinal::English:
        if (n10 == 1 && n100 != 11) return C::One;
        if (n10 == 2 && n100 != 12) return C::Two;
        if (n10 == 3 && n100 != 13) return C::Few;
        return C::Other;
    case Ordinal::OneN1: return n == 1 ? C::One : C::Other;
    case Ordinal::Hungarian: return n == 1 || n == 5 ? C::One : C::Other;
    case Ordinal::Italian: return any_of(n, {11, 8, 80, 800}) ? C::Many : C::Other;
    case Ordinal::Swedish: return (n10 == 1 || n10 == 2) && n100 != 11 && n100 != 12 ? C::One : C::Other;
    case Ordinal::Catalan:
        if (n == 1 || n == 3) return C::One;
        if (n == 2) return C::Two;
        if (n == 4) return C::Few;
        return C::Other;
    case Ordinal::Welsh:
        if (any_of(n, {0, 7, 8, 9})) return C::Zero;
        if (n == 1) return C::One;
        if (n == 2) return C::Two;
        if (n == 3 || n == 4) return C::Few;
        if (n == 5 || n == 6) return C::Many;
        return C::Other;
    case Ordinal::Georgian:
        if (n == 1) return C::One;
        if (n == 0 || in(n100, 2, 20) || any_of(n100, {40, 60, 80})) return C::Many;
        return C::Other;
    case Ordinal::Kazakh: return n10 == 6 || n10 == 9 || (n10 == 0 && n != 0) ? C::Many : C::Other;
    case Ordinal::Macedonian:
        if (n10 == 1 && n100 != 11) return C::One;
        if (n10 == 2 && n100 != 12) return C::Two;
        if ((n10 == 7 || n10 == 8) && n100 != 17 && n100 != 18) return C::Many;
        return C::Other;
    case Ordinal::Albanian:
        if (n == 1) return C::One;
        if (n10 == 4 && n100 != 14) return C::Many;
        return C::Other;
    case Ordinal::Azerbaijani:
        if (any_of(n10, {1, 2, 5, 7, 8}) || any_of(n100, {20, 50, 70, 80})) return C::One;
        if (n10 == 3 || n10 == 4 || any_of(n % 1000, {100, 200, 300, 400, 500, 600, 700, 800, 900})) return C::Few;
        if (n == 0 || n10 == 6 || any_of(n100, {40, 60, 90})) return C::Many;
        return C::Other;
    case Ordinal::Belarusian: return (n10 == 2 || n10 == 3) && n100 != 12 && n100 != 13 ? C::Few : C::Other;
    case Ordinal::Ukrainian: return n10 == 3 && n100 != 13 ? C::Few : C::Other;
    case Ordinal::Turkmen: return n10 == 6 || n10 == 9 || n == 10 ? C::Few : C::Other;
    case Ordinal::Hindi:
        if (n == 1) return C::One;
        if (n == 2 || n == 3) return C::Two;
        if (n == 4) return C::Few;
        if (n == 6) return C::Many;
        return C::Other;
    case Ordinal::Bengali:
        if (any_of(n, {1, 5, 7, 8, 9, 10})) return C::One;
        if (n == 2 || n == 3) return C::Two;
        if (n == 4) return C::Few;
        if (n == 6) return C::Many;
        return C::Other;
    case Ordinal::Marathi:
        if (n == 1) return C::One;
        if (n == 2 || n == 3) return C::Two;
        if (n == 4) return C::Few;
        return C::Other;
    case Ordinal::Nepali: return in(n, 1, 4) ? C::One : C::Other;
    case Ordinal::Odia:
        if (n == 1 || n == 5 || in(n, 7, 9)) return C::One;
        if (n == 2 || n == 3) return C::Two;
        if (n == 4) return C::Few;
        if (n == 6) return C::Many;
        return C::Other;
    case Ordinal::Gaelic:
        if (n == 1 || n == 11) return C::One;
        if (n == 2 || n == 12) return C::Two;
        if (n == 3 || n == 13) return C::Few;
        return C::Other;
    }
    return C::Other;
}

} // namespace

std::string_view plural_category_name(PluralCategory c) noexcept {
    switch (c) {
    case C::Zero: return "zero";
    case C::One: return "one";
    case C::Two: return "two";
    case C::Few: return "few";
    case C::Many: return "many";
    case C::Other: return "other";
    }
    return "other";
}

std::optional<PluralCategory> parse_plural_category(std::string_view name) noexcept {
    for (C c : {C::Zero, C::One, C::Two, C::Few, C::Many, C::Other})
        if (plural_category_name(c) == name) return c;
    return std::nullopt;
}

PluralCategory plural_category(std::string_view locale, double n) noexcept {
    if (!std::isfinite(n)) return C::Other;
    return apply(rule_for(locale), operands(n));
}

PluralCategory ordinal_category(std::string_view locale, double n) noexcept {
    if (!std::isfinite(n)) return C::Other;
    const Operands o = operands(n);
    if (!o.integer()) return C::Other;
    const Language l = language_of(locale); // .view() points into l: keep it alive for the loop
    const std::string_view lang = l.view();
    for (const LangOrdinal& r : kOrdinals)
        if (r.lang == lang) return apply_ordinal(r.rule, o.i);
    return C::Other;
}

PluralCategory plural_category(std::string_view locale, double n, PluralType type) noexcept {
    return type == PluralType::Ordinal ? ordinal_category(locale, n) : plural_category(locale, n);
}

namespace {

// CLDR 49 plural ranges (ADR-1194): per language a 6x6 table, start category by end category in
// the order zero one two few many other; a digit is the range's category, '-' means CLDR lists
// nothing (then the end category is used).
struct RangeRule {
    std::string_view lang;
    std::string_view table;
};

constexpr std::array kRanges{
    RangeRule{"af", "-----------5-------------------5---5"}, RangeRule{"ak", "-------5---5-------------------1---5"},
    RangeRule{"am", "-------1---5-----------------------5"}, RangeRule{"an", "-----------5-------------------5---5"},
    RangeRule{"ar", "-00345--5345---345---345---345-55345"}, RangeRule{"as", "-------1---5-----------------------5"},
    RangeRule{"az", "-----------5-------------------1---5"}, RangeRule{"be", "-------1-345-------1-345-1-345-1-345"},
    RangeRule{"bg", "-----------5-------------------5---5"}, RangeRule{"bn", "-------1---5-----------------------5"},
    RangeRule{"bs", "-------1-3-5-------1-3-5-------1-3-5"}, RangeRule{"ca", "-----------5-------------------5---5"},
    RangeRule{"cs", "---------345---------345-1-345-1-345"}, RangeRule{"cy", "-12345--2345---345----45-----5-12345"},
    RangeRule{"da", "-------1---5-------------------1---5"}, RangeRule{"de", "-----------5-------------------1---5"},
    RangeRule{"el", "-----------5-------------------1---5"}, RangeRule{"en", "-----------5-------------------5---5"},
    RangeRule{"es", "-----------5-------------------5---5"}, RangeRule{"et", "-----------5-------------------5---5"},
    RangeRule{"eu", "-----------5-------------------5---5"}, RangeRule{"fa", "-------5---5-------------------1---5"},
    RangeRule{"fi", "-----------5-------------------5---5"}, RangeRule{"fil", "-------1---5-------------------1---5"},
    RangeRule{"fr", "-------1---5-----------------------5"}, RangeRule{"ga", "--------2345---345---345----45-12345"},
    RangeRule{"gl", "-----------5-------------------1---5"}, RangeRule{"gsw", "-----------5-------------------1---5"},
    RangeRule{"gu", "-------1---5-----------------------5"}, RangeRule{"he", "--------5--5-----5-------------55--5"},
    RangeRule{"hi", "-------1---5-----------------------5"}, RangeRule{"hr", "-------1-3-5-------1-3-5-------1-3-5"},
    RangeRule{"hu", "-----------5-------------------1---5"}, RangeRule{"hy", "-------1---5-----------------------5"},
    RangeRule{"ia", "-----------5-------------------5---5"}, RangeRule{"id", "-----------------------------------5"},
    RangeRule{"io", "-----------5-------------------5---5"}, RangeRule{"is", "-------1---5-------------------1---5"},
    RangeRule{"it", "-----------5-------------------1---5"}, RangeRule{"ja", "-----------------------------------5"},
    RangeRule{"ka", "-----------1-------------------5---5"}, RangeRule{"kk", "-----------5-------------------1---5"},
    RangeRule{"km", "-----------------------------------5"}, RangeRule{"kn", "-------1---5-----------------------5"},
    RangeRule{"ko", "-----------------------------------5"}, RangeRule{"ky", "-----------5-------------------1---5"},
    RangeRule{"lij", "-----------5-------------------1---5"}, RangeRule{"lo", "-----------------------------------5"},
    RangeRule{"lt", "-------1-345-------1-345-1-345-1-345"}, RangeRule{"lv", "51---551---5------------------51---5"},
    RangeRule{"mk", "-------5---5-------------------5---5"}, RangeRule{"ml", "-----------5-------------------1---5"},
    RangeRule{"mn", "-----------5-------------------1---5"}, RangeRule{"mr", "-------1---5-----------------------5"},
    RangeRule{"ms", "-----------------------------------5"}, RangeRule{"my", "-----------------------------------5"},
    RangeRule{"nb", "-----------5-------------------5---5"}, RangeRule{"ne", "-----------5-------------------1---5"},
    RangeRule{"nl", "-----------5-------------------1---5"}, RangeRule{"no", "-----------5-------------------5---5"},
    RangeRule{"or", "-------5---5-------------------1---5"}, RangeRule{"pa", "-------1---5-------------------1---5"},
    RangeRule{"pcm", "-----------5-------------------5---5"}, RangeRule{"pl", "---------345---------345-1-345-1-345"},
    RangeRule{"ps", "-------1---5-----------------------5"}, RangeRule{"pt", "-------1---5-----------------------5"},
    RangeRule{"ro", "---------3-5-------3-3-5---------3-5"}, RangeRule{"ru", "-------1-345-------1-345-1-345-1-345"},
    RangeRule{"sc", "-----------5-------------------1---5"}, RangeRule{"scn", "-----------5-------------------1---5"},
    RangeRule{"sd", "-------5---5-------------------1---5"}, RangeRule{"si", "-------1---5-------------------5---5"},
    RangeRule{"sk", "---------345---------345-1-345-1-345"}, RangeRule{"sl", "-------323-5-323-5-323-5-------323-5"},
    RangeRule{"sq", "-----------5-------------------1---5"}, RangeRule{"sr", "-------1-3-5-------1-3-5-------1-3-5"},
    RangeRule{"sv", "-----------5-------------------5---5"}, RangeRule{"sw", "-----------5-------------------1---5"},
    RangeRule{"ta", "-----------5-------------------1---5"}, RangeRule{"te", "-----------5-------------------1---5"},
    RangeRule{"tg", "-------5---5-------------------1---5"}, RangeRule{"th", "-----------------------------------5"},
    RangeRule{"tk", "-----------5-------------------1---5"}, RangeRule{"tr", "-----------5-------------------1---5"},
    RangeRule{"ug", "-----------5-------------------1---5"}, RangeRule{"uk", "-------1-345-------1-345-1-345-1-345"},
    RangeRule{"ur", "-----------5-------------------5---5"}, RangeRule{"uz", "-----------5-------------------1---5"},
    RangeRule{"vi", "-----------5-------------------5---5"}, RangeRule{"yue", "-----------------------------------5"},
    RangeRule{"zh", "-----------------------------------5"}, RangeRule{"zu", "-------1---5-----------------------5"},
};

PluralCategory range_of(PluralCategory start, PluralCategory end, std::string_view lang) noexcept {
    if (lang == "iw") lang = "he";
    else if (lang == "tl") lang = "fil";
    else if (lang == "nn") lang = "nb";
    else if (lang == "sh") lang = "sr";
    for (const RangeRule& r : kRanges)
        if (r.lang == lang) {
            const char c = r.table[static_cast<std::size_t>(start) * 6 + static_cast<std::size_t>(end)];
            return c == '-' ? end : static_cast<PluralCategory>(c - '0');
        }
    return end;
}

} // namespace

PluralCategory plural_range_category(std::string_view locale, double start, double end) noexcept {
    const Language l = language_of(locale);
    return range_of(plural_category(locale, start), plural_category(locale, end), l.view());
}

std::vector<PluralCategory> plural_categories(std::string_view locale, PluralType type) {
    std::array<bool, 6> seen{};
    const auto mark = [&](double n) { seen[static_cast<std::size_t>(plural_category(locale, n, type))] = true; };
    for (int i = 0; i < 1100; ++i) mark(i);
    for (double p = 1e4; p <= 1e7; p *= 10.0) mark(p);
    for (int i = 1; i <= 120; ++i) mark(i / 10.0);
    for (int i = 1; i < 100; ++i) mark(1.0 + i / 100.0);
    std::vector<PluralCategory> out;
    for (std::size_t c = 0; c < seen.size(); ++c)
        if (seen[c] || c == static_cast<std::size_t>(PluralCategory::Other)) out.push_back(static_cast<PluralCategory>(c));
    return out;
}

} // namespace gamut::gameui

