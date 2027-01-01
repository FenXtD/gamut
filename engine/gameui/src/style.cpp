// SPDX-License-Identifier: Apache-2.0
// UI style sheets (ADR-2513): parsing, selector matching, cascade and the asset loader.
#include "gamut/gameui/style.hpp"
#include "gamut/core/charconv.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <chrono>
#include <format>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace gamut::gameui {

using scene::Entity;
using scene::Scene;

namespace {

enum class ValueKind : std::uint8_t { Color, Number, Bool, TextAlign, VerticalAlign, Text };

struct PropertyInfo {
    std::string_view name;
    ValueKind kind;
};
constexpr std::array<PropertyInfo, kStylePropertyCount> kProperties{{
    {"background", ValueKind::Color},
    {"color", ValueKind::Color},
    {"border-color", ValueKind::Color},
    {"border-width", ValueKind::Number},
    {"corner-radius", ValueKind::Number},
    {"font-size", ValueKind::Number},
    {"font", ValueKind::Text},
    {"bold", ValueKind::Bool},
    {"text-align", ValueKind::TextAlign},
    {"vertical-align", ValueKind::VerticalAlign},
    {"wrap", ValueKind::Bool},
    {"shadow-color", ValueKind::Color},
    {"tint", ValueKind::Color},
    {"fill", ValueKind::Color},
    {"track", ValueKind::Color},
    {"handle", ValueKind::Color},
    {"placeholder-color", ValueKind::Color},
    {"selection-color", ValueKind::Color},
}};

constexpr std::string_view kTypes[] = {"Panel", "Button", "Text", "Image", "Slider", "Toggle", "TextInput",
                                       "ProgressBar", "Layout", "Scroll", "Canvas", "Element"};

std::string_view trim(std::string_view s) {
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    return s;
}

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; }

bool parse_float(std::string_view s, float& out) {
    s = trim(s);
    if (s.size() > 2 && s.substr(s.size() - 2) == "px") s.remove_suffix(2);
    if (!s.empty() && s.front() == '+') s.remove_prefix(1);
    const auto r = gamut::from_chars_float(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}

int hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

// Source line (1-based) of byte `offset`.
int line_at(std::string_view text, std::size_t offset) {
    return 1 + static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(std::min(offset, text.size())), '\n'));
}

// Comments become spaces (newlines kept) so offsets and line numbers still hold.
std::string strip_comments(std::string_view text) {
    std::string out(text);
    for (std::size_t i = 0; i + 1 < out.size(); ++i) {
        if (out[i] == '"' || out[i] == '\'') {
            const char q = out[i];
            for (++i; i < out.size() && out[i] != q && out[i] != '\n'; ++i) {}
            continue;
        }
        if (out[i] != '/' || out[i + 1] != '*') continue;
        std::size_t j = i + 2;
        while (j + 1 < out.size() && !(out[j] == '*' && out[j + 1] == '/')) ++j;
        const std::size_t end = j + 1 < out.size() ? j + 2 : out.size();
        for (std::size_t k = i; k < end; ++k)
            if (out[k] != '\n') out[k] = ' ';
        i = end - 1;
    }
    return out;
}

struct RawDeclaration {
    std::string name, value;
    int line;
};

// `name: value;` pairs of a rule body.
std::vector<RawDeclaration> split_declarations(std::string_view body, std::string_view all, std::size_t body_at,
                                               std::vector<StyleDiagnostic>& diags) {
    std::vector<RawDeclaration> out;
    std::size_t start = 0;
    while (start < body.size()) {
        std::size_t end = start;
        int depth = 0;
        char quote = 0;
        for (; end < body.size(); ++end) {
            const char ch = body[end];
            if (quote) {
                if (ch == quote) quote = 0;
            } else if (ch == '"' || ch == '\'') {
                quote = ch;
            } else if (ch == '(') {
                ++depth;
            } else if (ch == ')') {
                depth = std::max(0, depth - 1);
            } else if (ch == ';' && depth == 0) {
                break;
            }
        }
        const std::string_view decl = trim(body.substr(start, end - start));
        const std::size_t lead = body.substr(start, end - start).find_first_not_of(" \t\r\n\f");
        const int line = line_at(all, body_at + start + (lead == std::string_view::npos ? 0 : lead));
        if (!decl.empty()) {
            const std::size_t colon = decl.find(':');
            if (colon == std::string_view::npos || trim(decl.substr(0, colon)).empty())
                diags.push_back({line, std::format("expected 'property: value', got '{}'", decl)});
            else
                out.push_back({lower(trim(decl.substr(0, colon))).starts_with("--") ? std::string(trim(decl.substr(0, colon)))
                                                                                    : lower(trim(decl.substr(0, colon))),
                               std::string(trim(decl.substr(colon + 1))), line});
        }
        start = end + 1;
    }
    return out;
}

// Replaces var(--name) and var(--name, fallback); false on an unknown variable or a cycle.
bool substitute(std::string& value, const std::unordered_map<std::string, std::string>& vars, std::string& error, int depth = 0) {
    if (depth > 16) {
        error = "variables refer to each other in a cycle";
        return false;
    }
    for (std::size_t at = value.find("var("); at != std::string::npos; at = value.find("var(", at)) {
        int nest = 0;
        std::size_t close = at + 4;
        for (; close < value.size(); ++close) {
            if (value[close] == '(') ++nest;
            else if (value[close] == ')' && nest-- == 0) break;
        }
        if (close >= value.size()) {
            error = "unclosed var(";
            return false;
        }
        const std::string_view inner = std::string_view(value).substr(at + 4, close - at - 4);
        const std::size_t comma = inner.find(',');
        const std::string name(trim(inner.substr(0, comma)));
        std::string replacement;
        if (const auto it = vars.find(name); it != vars.end()) {
            replacement = it->second;
        } else if (comma != std::string_view::npos) {
            replacement = std::string(trim(inner.substr(comma + 1)));
        } else {
            error = std::format("unknown variable '{}'", name);
            return false;
        }
        if (!substitute(replacement, vars, error, depth + 1)) return false;
        value.replace(at, close + 1 - at, replacement);
        at += replacement.size();
    }
    return true;
}

bool parse_value(ValueKind kind, std::string_view text, StyleValue& out) {
    text = trim(text);
    switch (kind) {
    case ValueKind::Color:
        return parse_style_color(text, out.color);
    case ValueKind::Number:
        return parse_float(text, out.number) && out.number >= 0;
    case ValueKind::Bool: {
        const std::string v = lower(text);
        if (v == "true" || v == "yes" || v == "on") out.flag = true;
        else if (v == "false" || v == "no" || v == "off") out.flag = false;
        else return false;
        return true;
    }
    case ValueKind::TextAlign: {
        const std::string v = lower(text);
        if (v == "left" || v == "start") out.number = static_cast<float>(TextAlign::Left);
        else if (v == "center" || v == "centre") out.number = static_cast<float>(TextAlign::Center);
        else if (v == "right" || v == "end") out.number = static_cast<float>(TextAlign::Right);
        else return false;
        return true;
    }
    case ValueKind::VerticalAlign: {
        const std::string v = lower(text);
        if (v == "top") out.number = static_cast<float>(VerticalAlign::Top);
        else if (v == "middle" || v == "center" || v == "centre") out.number = static_cast<float>(VerticalAlign::Middle);
        else if (v == "bottom") out.number = static_cast<float>(VerticalAlign::Bottom);
        else return false;
        return true;
    }
    case ValueKind::Text:
        if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front()) text = text.substr(1, text.size() - 2);
        out.text = std::string(text);
        return true;
    }
    return false;
}

std::optional<StyleCompound> parse_compound(std::string_view s, std::string& error) {
    StyleCompound c;
    std::size_t i = 0;
    const auto read_ident = [&]() {
        const std::size_t b = i;
        while (i < s.size() && ident_char(s[i])) ++i;
        return s.substr(b, i - b);
    };
    if (i < s.size() && s[i] == '*') {
        c.type = "*";
        ++i;
    } else if (i < s.size() && ident_char(s[i])) {
        c.type = std::string(read_ident());
        if (std::find(std::begin(kTypes), std::end(kTypes), c.type) == std::end(kTypes)) {
            error = std::format("unknown element type '{}' (use Panel, Button, Text, Image, Slider, Toggle, TextInput, "
                                "ProgressBar, Layout, Scroll, Canvas, Element or *)", c.type);
            return std::nullopt;
        }
    }
    while (i < s.size()) {
        const char sigil = s[i++];
        const std::string_view name = read_ident();
        if (name.empty()) {
            error = std::format("expected a name after '{}'", sigil);
            return std::nullopt;
        }
        if (sigil == '.') {
            c.classes.emplace_back(name);
        } else if (sigil == '#') {
            if (!c.id.empty()) {
                error = "a selector names one entity";
                return std::nullopt;
            }
            c.id = std::string(name);
        } else if (sigil == ':') {
            const std::string st = lower(name);
            if (st == "hover") c.states |= StyleHover;
            else if (st == "pressed" || st == "active") c.states |= StylePressed;
            else if (st == "focused" || st == "focus") c.states |= StyleFocused;
            else if (st == "disabled") c.states |= StyleDisabled;
            else if (st == "on" || st == "checked") c.states |= StyleOn;
            else if (st == "editing") c.states |= StyleEditing;
            else {
                error = std::format("unknown state ':{}' (use :hover, :pressed, :focused, :disabled, :on or :editing)", name);
                return std::nullopt;
            }
        } else {
            error = std::format("unexpected '{}' in a selector", sigil);
            return std::nullopt;
        }
    }
    if (c.type.empty() && c.id.empty() && c.classes.empty() && c.states == 0) {
        error = "empty selector";
        return std::nullopt;
    }
    return c;
}

std::optional<StyleSelector> parse_selector(std::string_view s, std::string& error) {
    StyleSelector sel;
    std::size_t i = 0;
    char pending = 0;
    while (true) {
        bool space = false;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) {
            ++i;
            space = true;
        }
        if (i >= s.size()) break;
        if (s[i] == '>') {
            if (sel.parts.empty() || pending == '>') {
                error = "'>' needs an element on each side";
                return std::nullopt;
            }
            pending = '>';
            ++i;
            continue;
        }
        if (!sel.parts.empty()) {
            if (pending == 0 && !space) {
                error = std::format("unexpected '{}' in a selector", s[i]);
                return std::nullopt;
            }
            sel.combinators.push_back(pending ? pending : ' ');
        }
        pending = 0;
        const std::size_t b = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r' && s[i] != '>') ++i;
        auto c = parse_compound(s.substr(b, i - b), error);
        if (!c) return std::nullopt;
        sel.parts.push_back(std::move(*c));
    }
    if (sel.parts.empty() || pending) {
        error = sel.parts.empty() ? "empty selector" : "'>' needs an element on each side";
        return std::nullopt;
    }
    std::uint32_t ids = 0, classes = 0, types = 0;
    for (const StyleCompound& c : sel.parts) {
        ids += c.id.empty() ? 0 : 1;
        classes += static_cast<std::uint32_t>(c.classes.size()) + static_cast<std::uint32_t>(std::popcount(c.states));
        types += !c.type.empty() && c.type != "*" ? 1 : 0;
    }
    sel.specificity = std::min(ids, 255u) << 16 | std::min(classes, 255u) << 8 | std::min(types, 255u);
    return sel;
}

bool class_listed(std::string_view classes, std::string_view name) {
    std::size_t i = 0;
    while (i < classes.size()) {
        while (i < classes.size() && (classes[i] == ' ' || classes[i] == '\t' || classes[i] == ',')) ++i;
        const std::size_t b = i;
        while (i < classes.size() && classes[i] != ' ' && classes[i] != '\t' && classes[i] != ',') ++i;
        if (classes.substr(b, i - b) == name) return true;
    }
    return false;
}

bool type_matches(const ecs::World& w, Entity e, std::string_view type) {
    if (type.empty() || type == "*") return true;
    if (type == "Panel") return w.has<UiPanelComponent>(e);
    if (type == "Button") return w.has<UiButtonComponent>(e);
    if (type == "Text") return w.has<UiTextComponent>(e);
    if (type == "Image") return w.has<UiImageComponent>(e);
    if (type == "Slider") return w.has<UiSliderComponent>(e);
    if (type == "Toggle") return w.has<UiToggleComponent>(e);
    if (type == "TextInput") return w.has<UiTextInputComponent>(e);
    if (type == "ProgressBar") return w.has<UiProgressBarComponent>(e);
    if (type == "Layout") return w.has<UiLayoutComponent>(e);
    if (type == "Scroll") return w.has<UiScrollComponent>(e);
    if (type == "Canvas") return w.has<UiCanvasComponent>(e);
    if (type == "Element") return w.has<UiRectComponent>(e);
    return false;
}

std::uint8_t states_of(Scene& scene, Entity e) {
    const ecs::World& w = scene.world();
    std::uint8_t s = 0;
    if (const auto* st = w.get<UiStateComponent>(e)) {
        if (st->hovered) s |= StyleHover;
        if (st->pressed) s |= StylePressed;
        if (st->focused) s |= StyleFocused;
    }
    const auto* b = w.get<UiButtonComponent>(e);
    const auto* sl = w.get<UiSliderComponent>(e);
    const auto* tg = w.get<UiToggleComponent>(e);
    const auto* ti = w.get<UiTextInputComponent>(e);
    if ((b && !b->interactable) || (sl && !sl->interactable) || (tg && !tg->interactable) || (ti && !ti->interactable)) s |= StyleDisabled;
    if (tg && tg->on) s |= StyleOn;
    if (ti && editing(scene) == e) s |= StyleEditing;
    return s;
}

bool compound_matches(Scene& scene, const StyleCompound& c, Entity e) {
    const ecs::World& w = scene.world();
    if (!type_matches(w, e, c.type)) return false;
    if (!c.id.empty()) {
        const auto* n = w.get<scene::Name>(e);
        if (!n || n->value != c.id) return false;
    }
    if (!c.classes.empty()) {
        const auto* cls = w.get<UiStyleComponent>(e);
        if (!cls) return false;
        for (const std::string& k : c.classes)
            if (!class_listed(cls->classes, k)) return false;
    }
    return (states_of(scene, e) & c.states) == c.states;
}

// parts[0..i] match with parts[i] on `e`.
bool matches_from(Scene& scene, const StyleSelector& sel, std::size_t i, Entity e) {
    if (!compound_matches(scene, sel.parts[i], e)) return false;
    if (i == 0) return true;
    const char comb = sel.combinators[i - 1];
    for (Entity a = parent_element(scene, e); !a.is_null(); a = parent_element(scene, a)) {
        if (matches_from(scene, sel, i - 1, a)) return true;
        if (comb == '>') return false;
    }
    return false;
}

struct Registry {
    std::mutex m;
    StyleSheetLoader loader;
    std::unordered_map<std::string, std::string> errors;
};
Registry& registry() {
    static Registry r;
    return r;
}

} // namespace

bool has_style_class(std::string_view classes, std::string_view name) { return !name.empty() && class_listed(classes, name); }

bool add_style_class(std::string& classes, std::string_view name) {
    if (name.empty() || class_listed(classes, name)) return false;
    if (!trim(classes).empty() && classes.back() != ' ') classes += ' ';
    classes += name;
    return true;
}

bool remove_style_class(std::string& classes, std::string_view name) {
    if (name.empty() || !class_listed(classes, name)) return false;
    std::string out;
    std::size_t i = 0;
    while (i < classes.size()) {
        while (i < classes.size() && (classes[i] == ' ' || classes[i] == '\t' || classes[i] == ',')) ++i;
        const std::size_t b = i;
        while (i < classes.size() && classes[i] != ' ' && classes[i] != '\t' && classes[i] != ',') ++i;
        const std::string_view word = std::string_view(classes).substr(b, i - b);
        if (word.empty() || word == name) continue;
        if (!out.empty()) out += ' ';
        out += word;
    }
    classes = std::move(out);
    return true;
}

std::string_view style_property_name(StyleProperty p) noexcept {
    const auto i = static_cast<std::size_t>(p);
    return i < kProperties.size() ? kProperties[i].name : std::string_view{};
}

std::optional<StyleProperty> parse_style_property(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kProperties.size(); ++i)
        if (kProperties[i].name == name) return static_cast<StyleProperty>(i);
    return std::nullopt;
}

bool parse_style_color(std::string_view text, math::Color& out) {
    text = trim(text);
    if (!text.empty() && text.front() == '#') {
        const std::string_view h = text.substr(1);
        float v[4]{0, 0, 0, 1};
        if (h.size() == 3 || h.size() == 4) {
            for (std::size_t i = 0; i < h.size(); ++i) {
                const int d = hex_digit(h[i]);
                if (d < 0) return false;
                v[i] = static_cast<float>(d * 17) / 255.0f;
            }
        } else if (h.size() == 6 || h.size() == 8) {
            for (std::size_t i = 0; i < h.size() / 2; ++i) {
                const int hi = hex_digit(h[2 * i]), lo = hex_digit(h[2 * i + 1]);
                if (hi < 0 || lo < 0) return false;
                v[i] = static_cast<float>(hi * 16 + lo) / 255.0f;
            }
        } else {
            return false;
        }
        out = {v[0], v[1], v[2], v[3]};
        return true;
    }
    const std::string l = lower(text);
    if (l.starts_with("rgb(") || l.starts_with("rgba(")) {
        const std::size_t open = l.find('(');
        if (l.back() != ')') return false;
        const std::string_view args = std::string_view(l).substr(open + 1, l.size() - open - 2);
        float v[4]{0, 0, 0, 1};
        std::size_t n = 0, b = 0;
        while (b <= args.size()) {
            const std::size_t comma = std::min(args.find(',', b), args.size());
            if (n >= 4 || !parse_float(args.substr(b, comma - b), v[n])) return false;
            ++n;
            b = comma + 1;
        }
        if (n != 3 && n != 4) return false;
        for (std::size_t i = 0; i < 3; ++i) v[i] = std::clamp(v[i], 0.0f, 255.0f) / 255.0f;
        v[3] = std::clamp(v[3], 0.0f, 1.0f);
        out = {v[0], v[1], v[2], v[3]};
        return true;
    }
    struct Named {
        std::string_view name;
        math::Color c;
    };
    static constexpr Named kNames[] = {
        {"white", {1, 1, 1, 1}},          {"black", {0, 0, 0, 1}},        {"red", {1, 0.23f, 0.19f, 1}},
        {"green", {0.2f, 0.84f, 0.29f, 1}}, {"blue", {0.25f, 0.5f, 1, 1}}, {"yellow", {1, 0.84f, 0.04f, 1}},
        {"orange", {1, 0.58f, 0, 1}},     {"gray", {0.56f, 0.56f, 0.58f, 1}}, {"grey", {0.56f, 0.56f, 0.58f, 1}},
        {"cyan", {0.39f, 0.82f, 1, 1}},   {"magenta", {0.75f, 0.35f, 0.95f, 1}}, {"transparent", {0, 0, 0, 0}},
    };
    for (const Named& k : kNames)
        if (k.name == l) {
            out = k.c;
            return true;
        }
    return false;
}

StyleSheet parse_style_sheet(std::string_view source) {
    StyleSheet sheet;
    const std::string text = strip_comments(source);
    struct Block {
        std::string prelude;
        int prelude_line;
        std::vector<RawDeclaration> decls;
    };
    std::vector<Block> blocks;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t open = text.find_first_of("{}", i);
        if (open == std::string::npos) {
            if (!trim(std::string_view(text).substr(i)).empty())
                sheet.diagnostics.push_back({line_at(text, text.find_first_not_of(" \t\r\n\f", i)), "rule without a '{ ... }' body"});
            break;
        }
        const std::string_view prelude = trim(std::string_view(text).substr(i, open - i));
        const std::size_t lead = text.find_first_not_of(" \t\r\n\f", i);
        const int pline = line_at(text, lead == std::string::npos ? i : std::min(lead, open));
        if (text[open] == '}') {
            sheet.diagnostics.push_back({line_at(text, open), "'}' without a matching '{'"});
            i = open + 1;
            continue;
        }
        const std::size_t close = text.find('}', open + 1);
        const std::size_t nested = text.find('{', open + 1);
        if (close == std::string::npos) {
            sheet.diagnostics.push_back({pline, "rule is missing its closing '}'"});
            break;
        }
        if (nested < close) {
            sheet.diagnostics.push_back({line_at(text, nested), "nested rules are not supported"});
            i = text.find('}', close + 1) == std::string::npos ? text.size() : close + 1;
            continue;
        }
        Block b{std::string(prelude), pline, split_declarations(std::string_view(text).substr(open + 1, close - open - 1), text, open + 1, sheet.diagnostics)};
        blocks.push_back(std::move(b));
        i = close + 1;
    }
    // Variables are sheet-wide; a later definition replaces an earlier one.
    std::unordered_map<std::string, std::string> vars;
    for (const Block& b : blocks)
        for (const RawDeclaration& d : b.decls)
            if (d.name.starts_with("--")) vars[d.name] = d.value;
    for (const Block& b : blocks) {
        StyleRule rule;
        const bool root = b.prelude == ":root";
        if (!root) {
            std::size_t s = 0;
            bool bad = false;
            const std::string_view pre = b.prelude;
            while (s <= pre.size()) {
                const std::size_t comma = std::min(pre.find(',', s), pre.size());
                std::string error;
                if (auto sel = parse_selector(pre.substr(s, comma - s), error)) {
                    rule.selectors.push_back(std::move(*sel));
                } else {
                    sheet.diagnostics.push_back({b.prelude_line, std::format("'{}': {}", trim(pre.substr(s, comma - s)), error)});
                    bad = true;
                }
                s = comma + 1;
            }
            if (bad) rule.selectors.clear(); // like CSS, one bad selector drops the whole rule
        }
        for (const RawDeclaration& d : b.decls) {
            if (d.name.starts_with("--")) continue;
            if (root) {
                sheet.diagnostics.push_back({d.line, std::format("':root' holds only variables; move '{}' into a rule", d.name)});
                continue;
            }
            const auto prop = parse_style_property(d.name);
            if (!prop) {
                sheet.diagnostics.push_back({d.line, std::format("unknown property '{}'", d.name)});
                continue;
            }
            std::string value = d.value, error;
            if (!substitute(value, vars, error)) {
                sheet.diagnostics.push_back({d.line, std::format("{}: {}", d.name, error)});
                continue;
            }
            StyleDeclaration decl{*prop, {}};
            if (!parse_value(kProperties[static_cast<std::size_t>(*prop)].kind, value, decl.value)) {
                sheet.diagnostics.push_back({d.line, std::format("{}: cannot read '{}'", d.name, value)});
                continue;
            }
            rule.declarations.push_back(std::move(decl));
        }
        if (!rule.selectors.empty() && !rule.declarations.empty()) sheet.rules.push_back(std::move(rule));
    }
    return sheet;
}

bool ResolvedStyle::empty() const noexcept {
    return std::none_of(values.begin(), values.end(), [](const auto& v) { return v.has_value(); });
}

bool style_matches(Scene& scene, const StyleSelector& selector, Entity e) {
    if (selector.parts.empty() || e.is_null() || !scene.world().alive(e)) return false;
    return matches_from(scene, selector, selector.parts.size() - 1, e);
}

ResolvedStyle resolve_style(Scene& scene, const StyleSheet& sheet, Entity e) {
    ResolvedStyle out;
    std::array<std::uint64_t, kStylePropertyCount> best{}; // specificity << 32 | declaration order, +1
    std::uint32_t order = 0;
    for (const StyleRule& rule : sheet.rules) {
        std::optional<std::uint32_t> spec;
        for (const StyleSelector& sel : rule.selectors)
            if ((!spec || sel.specificity > *spec) && style_matches(scene, sel, e)) spec = sel.specificity;
        for (const StyleDeclaration& d : rule.declarations) {
            ++order;
            if (!spec) continue;
            const std::uint64_t rank = (static_cast<std::uint64_t>(*spec) << 32 | order) + 1;
            const auto p = static_cast<std::size_t>(d.property);
            if (rank > best[p]) {
                best[p] = rank;
                out.values[p] = d.value;
            }
        }
    }
    return out;
}

namespace {
template <typename F>
void with(const ResolvedStyle& s, StyleProperty p, F&& f) {
    if (const StyleValue* v = s.get(p)) f(*v);
}
} // namespace

void apply_style(UiPanelComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Background, [&](const StyleValue& v) { c.color = v.color; });
    with(s, StyleProperty::BorderColor, [&](const StyleValue& v) { c.border_color = v.color; });
    with(s, StyleProperty::BorderWidth, [&](const StyleValue& v) { c.border_width = v.number; });
    with(s, StyleProperty::CornerRadius, [&](const StyleValue& v) { c.corner_radius = v.number; });
}

void apply_style(UiButtonComponent& c, const ResolvedStyle& s) {
    // The rules already matched the button's current state, so every state colour takes the value.
    with(s, StyleProperty::Background, [&](const StyleValue& v) { c.normal = c.hovered = c.pressed = c.disabled = v.color; });
}

void apply_style(UiTextComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Color, [&](const StyleValue& v) { c.color = v.color; });
    with(s, StyleProperty::FontSize, [&](const StyleValue& v) { c.font_size = std::max(1.0f, v.number); });
    with(s, StyleProperty::Font, [&](const StyleValue& v) { c.font = v.text; });
    with(s, StyleProperty::Bold, [&](const StyleValue& v) { c.bold = v.flag; });
    with(s, StyleProperty::TextAlign, [&](const StyleValue& v) { c.align = static_cast<TextAlign>(static_cast<int>(v.number)); });
    with(s, StyleProperty::VerticalAlign, [&](const StyleValue& v) { c.vertical_align = static_cast<VerticalAlign>(static_cast<int>(v.number)); });
    with(s, StyleProperty::Wrap, [&](const StyleValue& v) { c.wrap = v.flag; });
    with(s, StyleProperty::ShadowColor, [&](const StyleValue& v) { c.shadow_color = v.color; });
}

void apply_style(UiImageComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Tint, [&](const StyleValue& v) { c.tint = v.color; });
    with(s, StyleProperty::CornerRadius, [&](const StyleValue& v) { c.corner_radius = v.number; });
}

void apply_style(UiSliderComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Track, [&](const StyleValue& v) { c.track = v.color; });
    with(s, StyleProperty::Fill, [&](const StyleValue& v) { c.fill = v.color; });
    with(s, StyleProperty::Handle, [&](const StyleValue& v) { c.handle = v.color; });
}

void apply_style(UiToggleComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Background, [&](const StyleValue& v) { c.off_color = c.on_color = v.color; });
    with(s, StyleProperty::Fill, [&](const StyleValue& v) { c.on_color = v.color; });
    with(s, StyleProperty::Handle, [&](const StyleValue& v) { c.knob = v.color; });
}

void apply_style(UiTextInputComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Background, [&](const StyleValue& v) { c.background = v.color; });
    with(s, StyleProperty::BorderColor, [&](const StyleValue& v) { c.border = c.focused_border = v.color; });
    with(s, StyleProperty::Color, [&](const StyleValue& v) { c.color = v.color; });
    with(s, StyleProperty::FontSize, [&](const StyleValue& v) { c.font_size = std::max(1.0f, v.number); });
    with(s, StyleProperty::Font, [&](const StyleValue& v) { c.font = v.text; });
    with(s, StyleProperty::CornerRadius, [&](const StyleValue& v) { c.corner_radius = v.number; });
    with(s, StyleProperty::PlaceholderColor, [&](const StyleValue& v) { c.placeholder_color = v.color; });
    with(s, StyleProperty::SelectionColor, [&](const StyleValue& v) { c.selection_color = v.color; });
}

void apply_style(UiProgressBarComponent& c, const ResolvedStyle& s) {
    with(s, StyleProperty::Background, [&](const StyleValue& v) { c.background = v.color; });
    with(s, StyleProperty::Fill, [&](const StyleValue& v) { c.fill = v.color; });
    with(s, StyleProperty::CornerRadius, [&](const StyleValue& v) { c.corner_radius = v.number; });
}

void set_style_sheet_loader(StyleSheetLoader loader) {
    Registry& r = registry();
    const std::lock_guard lock(r.m);
    r.loader = std::move(loader);
    r.errors.clear();
}

StyleSheetLoader style_sheet_directory_loader(std::filesystem::path assets_root) {
    struct Entry {
        std::shared_ptr<const StyleSheet> sheet;
        std::filesystem::file_time_type stamp{};
        std::chrono::steady_clock::time_point checked{};
        Error error;
        bool failed{false};
    };
    struct Cache {
        std::mutex m;
        std::unordered_map<std::string, Entry> entries;
    };
    auto cache = std::make_shared<Cache>();
    return [root = std::move(assets_root), cache](std::string_view path) -> Result<std::shared_ptr<const StyleSheet>> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        const auto now = std::chrono::steady_clock::now();
        const std::lock_guard lock(cache->m);
        auto [it, fresh] = cache->entries.try_emplace(*clean);
        Entry& entry = it->second;
        if (!fresh && now - entry.checked < std::chrono::milliseconds(250)) {
            if (entry.failed) return entry.error;
            return entry.sheet;
        }
        entry.checked = now;
        const std::filesystem::path file = root / *clean;
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(file, ec);
        if (!fresh && !ec && stamp == entry.stamp && (entry.sheet || entry.failed)) {
            if (entry.failed) return entry.error;
            return entry.sheet;
        }
        auto text = fs::read_text(file, 1u << 20);
        if (!text) {
            entry.failed = true;
            entry.sheet.reset();
            entry.error = make_error(text.error().code, std::format("{}: {}", *clean, text.error().message));
            entry.stamp = ec ? std::filesystem::file_time_type{} : stamp;
            return entry.error;
        }
        entry.failed = false;
        entry.stamp = ec ? std::filesystem::file_time_type{} : stamp;
        entry.sheet = std::make_shared<const StyleSheet>(parse_style_sheet(*text));
        return entry.sheet;
    };
}

std::shared_ptr<const StyleSheet> canvas_style_sheet(Scene& scene, Entity canvas) {
    const auto* c = scene.world().get<UiCanvasComponent>(canvas);
    if (!c || c->style_sheet.empty()) return nullptr;
    Registry& r = registry();
    StyleSheetLoader loader;
    {
        const std::lock_guard lock(r.m);
        loader = r.loader;
    }
    if (!loader) return nullptr;
    auto sheet = loader(c->style_sheet);
    std::string error;
    std::shared_ptr<const StyleSheet> out;
    if (!sheet) {
        error = sheet.error().message;
    } else {
        out = std::move(*sheet);
        if (out && !out->diagnostics.empty())
            error = std::format("{}:{}: {}", c->style_sheet, out->diagnostics.front().line, out->diagnostics.front().message);
    }
    const std::lock_guard lock(r.m);
    if (error.empty()) r.errors.erase(c->style_sheet);
    else r.errors[c->style_sheet] = std::move(error);
    return out;
}

std::string style_sheet_error(std::string_view path) {
    Registry& r = registry();
    const std::lock_guard lock(r.m);
    const auto it = r.errors.find(std::string(path));
    return it == r.errors.end() ? std::string() : it->second;
}

std::string starter_style_sheet() {
    return R"(/* UI style sheet (ADR-2513). Name it in a canvas's UiCanvas.style_sheet; give elements
   classes in UiStyle.classes. Rules pick elements by type (Panel, Button, Text, Image, Slider,
   Toggle, TextInput, ProgressBar, Layout, Scroll, Canvas, Element), .class, #EntityName and
   :hover, :pressed, :focused, :disabled, :on, :editing. Later and more specific rules win. */

:root {
    --surface: #0f172a;
    --raised: #1e293b;
    --accent: #3b82f6;
    --text: #e2e8f0;
}

Panel { background: rgba(15, 23, 42, 0.85); corner-radius: 12; border-color: #334155; border-width: 1; }
Text { color: var(--text); }

Button { background: var(--raised); }
Button:hover, Button:focused { background: var(--accent); }
Button:pressed { background: #1d4ed8; }
Button:disabled { background: rgba(51, 65, 85, 0.5); }

Slider { track: #334155; fill: var(--accent); handle: white; }
Toggle { background: #334155; fill: var(--accent); handle: white; }
TextInput { background: var(--surface); border-color: #334155; color: var(--text); }
TextInput:focused, TextInput:editing { border-color: var(--accent); }
ProgressBar { background: #334155; fill: var(--accent); }

.title { font-size: 48; bold: true; text-align: center; }
)";
}

void register_style_components() {
    scene::Schema<UiStyleComponent>("UiStyle", "UI")
        .field(&UiStyleComponent::classes, "classes", {.tooltip = "Style sheet classes, separated by spaces (e.g. \"primary big\")"})
        .commit();
}

} // namespace gamut::gameui
