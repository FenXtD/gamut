// SPDX-License-Identifier: Apache-2.0
// A non-recursive backtracking regular-expression engine (ADR-1474). The pattern is parsed
// into a tree, compiled to a small instruction program and run by a loop with an explicit
// backtrack stack; only lookaround nesting (bounded by the pattern, not the subject) recurses.
#include "gamut/core/regex.hpp"

#include "gamut/core/unicode_category.hpp"

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <format>
#include <utility>

namespace gamut::regex {

namespace {

using Set = std::bitset<256>;

constexpr std::size_t kMaxProgram = 200000; // instructions, after counted repetition is expanded
constexpr int kMaxDepth = 250;               // group nesting
constexpr int kInfinite = -1;

enum class Op : std::uint8_t { Char, Class, Prop, Split, Jmp, Save, Bol, Eol, WordB, NotWordB, Backref, Look, LoopSet, LoopCheck, Match };

struct Inst {
    Op op{Op::Match};
    bool flag{false};   // Look: negative; Prop: negated (\P)
    bool flag2{false};  // Look: behind; Prop: any cased letter (icase \p{Lu}, \p{Ll}, \p{Lt})
    std::uint32_t a{0}; // Char: byte; Class: set; Split: first; Jmp: target; Save/LoopSet/LoopCheck: slot; Backref: group; Look: continue at
    std::uint32_t b{0}; // Split: second; Look behind: longest body match (kUnbounded when it has none)
};
constexpr std::uint32_t kUnbounded = 0xFFFFFFFFu;

Inst inst(Op op, std::uint32_t a = 0, std::uint32_t b = 0) {
    Inst i;
    i.op = op;
    i.a = a;
    i.b = b;
    return i;
}

// Prop values from here on are scripts (ADR-1491): kScriptProp + unicode::script_named(...).
constexpr int kScriptProp = 0x100;

enum class Kind : std::uint8_t { Empty, Byte, Class, Prop, Cat, Alt, Group, Repeat, Bol, Eol, WordB, Backref, Look };

struct Node {
    Kind kind{Kind::Empty};
    int a{0}, b{0};                 // Byte: byte; Class: set; Prop: unicode::Category; Group: capture (-1 none); Repeat: min, max; Backref: group
    bool f1{false}, f2{false};      // Repeat: greedy; WordB, Prop: negated; Look: negative, behind
    std::vector<int> kids;
};

bool is_word(unsigned char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
unsigned char fold(unsigned char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c; }
int hex(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The code point of the well-formed UTF-8 sequence at `pos` and its length in `len`; `len` is 0
// for a malformed or truncated sequence, an overlong form or a surrogate (ADR-1486).
char32_t decode_utf8(std::string_view s, std::size_t pos, std::size_t& len) noexcept {
    len = 0;
    const auto b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) return len = 1, b0;
    std::size_t need = 0;
    char32_t c = 0, min = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) need = 1, c = b0 & 0x1F, min = 0x80;
    else if (b0 >= 0xE0 && b0 <= 0xEF) need = 2, c = b0 & 0x0F, min = 0x800;
    else if (b0 >= 0xF0 && b0 <= 0xF4) need = 3, c = b0 & 0x07, min = 0x10000;
    else return 0;
    if (pos + need >= s.size()) return 0;
    for (std::size_t k = 1; k <= need; ++k) {
        const auto b = static_cast<unsigned char>(s[pos + k]);
        if ((b & 0xC0) != 0x80) return 0;
        c = (c << 6) | (b & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return 0;
    len = need + 1;
    return c;
}

Set digit_set() {
    Set s;
    for (int c = '0'; c <= '9'; ++c) s.set(static_cast<std::size_t>(c));
    return s;
}
Set word_set() {
    Set s;
    for (int c = 0; c < 256; ++c) s.set(static_cast<std::size_t>(c), is_word(static_cast<unsigned char>(c)));
    return s;
}
Set space_set() {
    Set s;
    for (const char c : {' ', '\t', '\n', '\v', '\f', '\r'}) s.set(static_cast<unsigned char>(c));
    return s;
}

} // namespace

struct Regex::Program {
    std::vector<Inst> code;
    std::vector<Set> sets;
    std::size_t groups{0}; // capturing groups, excluding group 0
    std::size_t loops{0};  // empty-iteration registers, stored after the capture slots
    bool icase{false};
    Set first;              // bytes a match can start with
    bool can_start_empty{false};
};

namespace {

class Parser {
public:
    Parser(std::string_view p, bool icase, std::vector<Node>& nodes, std::vector<Set>& sets)
        : p_(p), icase_(icase), nodes_(nodes), sets_(sets) {}

    Result<int> run() {
        total_groups_ = count_groups();
        const int root = disjunction(0);
        if (!error_.empty()) return make_error(ErrorCode::InvalidArgument, error_);
        if (i_ < p_.size()) {
            fail(p_[i_] == ')' ? "unmatched ')'" : "unexpected character");
            return make_error(ErrorCode::InvalidArgument, error_);
        }
        return root;
    }
    [[nodiscard]] int groups() const noexcept { return next_group_ - 1; }

private:
    std::string_view p_;
    std::size_t i_{0};
    bool icase_;
    std::vector<Node>& nodes_;
    std::vector<Set>& sets_;
    std::string error_;
    int next_group_{1};
    int total_groups_{0};

    bool bad(std::string_view what) {
        fail(what);
        return false;
    }
    int fail(std::string_view what) {
        if (error_.empty()) error_ = std::format("{} at offset {}", what, i_);
        return -1;
    }
    int add(Node n) {
        nodes_.push_back(std::move(n));
        return static_cast<int>(nodes_.size() - 1);
    }
    int add_set(const Set& s) {
        sets_.push_back(s);
        Node n;
        n.kind = Kind::Class;
        n.a = static_cast<int>(sets_.size() - 1);
        return add(std::move(n));
    }
    int add_byte(unsigned char c) {
        Node n;
        n.kind = Kind::Byte;
        n.a = c;
        return add(std::move(n));
    }
    [[nodiscard]] bool more() const noexcept { return i_ < p_.size(); }
    [[nodiscard]] char peek(std::size_t ahead = 0) const noexcept { return i_ + ahead < p_.size() ? p_[i_ + ahead] : '\0'; }

    // Capturing groups in the whole pattern, so a backreference may name a later group.
    int count_groups() const {
        int n = 0;
        bool in_class = false;
        for (std::size_t k = 0; k < p_.size(); ++k) {
            const char c = p_[k];
            if (c == '\\') {
                ++k;
            } else if (in_class) {
                if (c == ']') in_class = false;
            } else if (c == '[') {
                in_class = true;
                if (k + 1 < p_.size() && p_[k + 1] == '^') ++k;
                if (k + 1 < p_.size() && p_[k + 1] == ']') { // "[]" is empty; "[^]" is everything
                    ++k;
                    in_class = false;
                }
            } else if (c == '(' && (k + 1 >= p_.size() || p_[k + 1] != '?')) {
                ++n;
            }
        }
        return n;
    }

    int disjunction(int depth) {
        if (depth > kMaxDepth) return fail("groups nested too deeply");
        std::vector<int> alts{alternative(depth)};
        while (error_.empty() && more() && peek() == '|') {
            ++i_;
            alts.push_back(alternative(depth));
        }
        if (!error_.empty()) return -1;
        if (alts.size() == 1) return alts[0];
        Node n;
        n.kind = Kind::Alt;
        n.kids = std::move(alts);
        return add(std::move(n));
    }

    int alternative(int depth) {
        Node cat;
        cat.kind = Kind::Cat;
        while (error_.empty() && more() && peek() != '|' && peek() != ')') {
            const int t = term(depth);
            if (t < 0) return -1;
            cat.kids.push_back(t);
        }
        if (!error_.empty()) return -1;
        if (cat.kids.size() == 1) return cat.kids[0];
        if (cat.kids.empty()) return add(Node{});
        return add(std::move(cat));
    }

    // Reads "{n}", "{n,}" or "{n,m}" at i_; false (i_ unchanged) when it is a literal brace.
    bool braces(int& lo, int& hi) {
        std::size_t k = i_ + 1;
        auto number = [&](int& out) {
            const std::size_t s = k;
            long v = 0;
            while (k < p_.size() && p_[k] >= '0' && p_[k] <= '9') {
                v = std::min(v * 10 + (p_[k] - '0'), 1000000L);
                ++k;
            }
            out = static_cast<int>(v);
            return k > s;
        };
        if (!number(lo)) return false;
        hi = lo;
        if (k < p_.size() && p_[k] == ',') {
            ++k;
            if (!number(hi)) hi = kInfinite;
        }
        if (k >= p_.size() || p_[k] != '}') return false;
        i_ = k + 1;
        return true;
    }

    int term(int depth) {
        const char c = peek();
        bool assertion = false;
        int atom = -1;
        if (c == '^' || c == '$') {
            ++i_;
            Node n;
            n.kind = c == '^' ? Kind::Bol : Kind::Eol;
            atom = add(std::move(n));
            assertion = true;
        } else if (c == '\\' && (peek(1) == 'b' || peek(1) == 'B')) {
            Node n;
            n.kind = Kind::WordB;
            n.f1 = peek(1) == 'B';
            i_ += 2;
            atom = add(std::move(n));
            assertion = true;
        } else if (c == '(') {
            ++i_;
            Node n;
            if (peek() == '?') {
                const char k = peek(1);
                if (k == ':') {
                    i_ += 2;
                    n.kind = Kind::Group;
                    n.a = -1;
                } else if (k == '=' || k == '!') {
                    i_ += 2;
                    n.kind = Kind::Look;
                    n.f1 = k == '!';
                } else if (k == '<' && (peek(2) == '=' || peek(2) == '!')) {
                    n.kind = Kind::Look;
                    n.f1 = peek(2) == '!';
                    n.f2 = true;
                    i_ += 3;
                } else {
                    return fail("unknown group kind");
                }
            } else {
                n.kind = Kind::Group;
                n.a = next_group_++;
            }
            const int body = disjunction(depth + 1);
            if (body < 0) return -1;
            if (!more() || peek() != ')') return fail("missing ')'");
            ++i_;
            n.kids.push_back(body);
            assertion = n.kind == Kind::Look && n.f2; // a lookbehind cannot be repeated
            atom = add(std::move(n));
        } else if (c == '[') {
            atom = char_class();
        } else if (c == '.') {
            ++i_;
            Set s;
            s.set();
            s.reset('\n');
            s.reset('\r');
            atom = add_set(s);
        } else if (c == '\\') {
            atom = escape();
        } else if (c == '*' || c == '+' || c == '?') {
            return fail("nothing to repeat");
        } else if (c == '{') {
            int lo = 0, hi = 0;
            const std::size_t at = i_;
            if (braces(lo, hi)) {
                i_ = at;
                return fail("nothing to repeat");
            }
            ++i_;
            atom = add_byte('{');
        } else {
            ++i_;
            atom = add_byte(static_cast<unsigned char>(c));
        }
        if (atom < 0) return -1;

        int lo = 0, hi = 0;
        const char q = peek();
        if (q == '*' || q == '+' || q == '?') {
            lo = q == '+' ? 1 : 0;
            hi = q == '?' ? 1 : kInfinite;
            ++i_;
        } else if (q == '{' && braces(lo, hi)) {
            if (hi != kInfinite && hi < lo) return fail("repetition range is backwards");
        } else {
            return atom;
        }
        if (assertion) return fail("an assertion cannot be repeated");
        Node r;
        r.kind = Kind::Repeat;
        r.a = lo;
        r.b = hi;
        r.f1 = true;
        if (peek() == '?') {
            r.f1 = false;
            ++i_;
        }
        if (peek() == '*' || peek() == '+' || peek() == '?') return fail("nothing to repeat");
        if (peek() == '{') {
            int l2 = 0, h2 = 0;
            const std::size_t at = i_;
            if (braces(l2, h2)) {
                i_ = at;
                return fail("nothing to repeat");
            }
        }
        r.kids.push_back(atom);
        return add(std::move(r));
    }

    // One escape after '\\' in or out of a class: sets `out` to its bytes and returns true for
    // a class escape (\d \w \s and negations), else stores the single byte in `byte`. Returns
    // false with error_ set on a malformed escape. A \u escape above 0xFF outside a class is
    // written to `utf8` as its UTF-8 bytes.
    bool read_escape(bool in_class, Set& out, int& byte, bool& is_set, std::string* utf8) {
        ++i_; // the backslash
        if (!more()) return bad("trailing backslash");
        const char e = p_[i_++];
        is_set = false;
        switch (e) {
        case 'd': case 'D': out = digit_set(); break;
        case 'w': case 'W': out = word_set(); break;
        case 's': case 'S': out = space_set(); break;
        default: break;
        }
        if (e == 'D' || e == 'W' || e == 'S') out.flip();
        if (e == 'd' || e == 'w' || e == 's' || e == 'D' || e == 'W' || e == 'S') {
            is_set = true;
            return true;
        }
        if ((e == 'p' || e == 'P') && in_class) return bad("\\p{...} inside [...] is not supported; use (?:\\p{L}|[...])");
        switch (e) {
        case 't': byte = '\t'; return true;
        case 'n': byte = '\n'; return true;
        case 'r': byte = '\r'; return true;
        case 'v': byte = '\v'; return true;
        case 'f': byte = '\f'; return true;
        case 'b': byte = '\b'; return true; // only reached in a class: backspace
        case '0':
            if (more() && peek() >= '0' && peek() <= '9') return bad("invalid octal escape");
            byte = 0;
            return true;
        case 'c':
            if (more() && ((peek() >= 'a' && peek() <= 'z') || (peek() >= 'A' && peek() <= 'Z'))) {
                byte = p_[i_++] % 32;
                return true;
            }
            return bad("invalid control escape");
        case 'x': {
            const int h = hex(peek()), l = hex(peek(1));
            if (h < 0 || l < 0) return bad("invalid \\x escape");
            i_ += 2;
            byte = h * 16 + l;
            return true;
        }
        case 'u': {
            unsigned v = 0;
            for (int k = 0; k < 4; ++k) {
                const int d = hex(peek());
                if (d < 0) return bad("invalid \\u escape");
                v = v * 16 + static_cast<unsigned>(d);
                ++i_;
            }
            if (v <= 0xFF && (v < 0x80 || in_class)) {
                byte = static_cast<int>(v);
                return true;
            }
            if (in_class || !utf8) return bad("\\u escape above \\u00FF in a class");
            utf8->clear();
            if (v < 0x800) {
                *utf8 += static_cast<char>(0xC0 | (v >> 6));
            } else {
                *utf8 += static_cast<char>(0xE0 | (v >> 12));
                *utf8 += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
            }
            *utf8 += static_cast<char>(0x80 | (v & 0x3F));
            byte = -1;
            return true;
        }
        default:
            byte = static_cast<unsigned char>(e); // identity escape, as std::regex reads it
            return true;
        }
    }

    int escape() {
        if (peek(1) >= '1' && peek(1) <= '9') {
            ++i_;
            int g = 0;
            while (more() && peek() >= '0' && peek() <= '9') {
                g = std::min(g * 10 + (p_[i_] - '0'), 100000);
                ++i_;
            }
            if (g > total_groups_) return fail("back reference to a group that does not exist");
            Node n;
            n.kind = Kind::Backref;
            n.a = g;
            return add(std::move(n));
        }
        if (peek(1) == 'p' || peek(1) == 'P') { // ADR-1486: one whole code point of a category
            const bool negated = peek(1) == 'P';
            if (peek(2) != '{') return fail("\\p needs a {property}");
            const std::size_t close = p_.find('}', i_ + 3);
            if (close == std::string_view::npos) return fail("unterminated \\p{...}");
            const std::string_view name = p_.substr(i_ + 3, close - i_ - 3);
            const auto cat = unicode::category_named(name);
            const auto script = cat ? std::nullopt : unicode::script_named(name); // ADR-1491
            if (!cat && !script)
                return fail("unknown Unicode property (L, Lu, Ll, Lt, Nd and scripts such as Greek or sc=Latn are supported)");
            i_ = close + 1;
            Node n;
            n.kind = Kind::Prop;
            n.a = cat ? static_cast<int>(*cat) : kScriptProp + *script;
            n.f1 = negated;
            return add(std::move(n));
        }
        Set s;
        int byte = 0;
        bool is_set = false;
        std::string utf8;
        if (!read_escape(false, s, byte, is_set, &utf8)) return -1;
        if (is_set) return add_set(s);
        if (byte >= 0) return add_byte(static_cast<unsigned char>(byte));
        Node cat;
        cat.kind = Kind::Cat;
        for (const char b : utf8) cat.kids.push_back(add_byte(static_cast<unsigned char>(b)));
        return add(std::move(cat));
    }

    bool posix_class(std::string_view name, Set& s) {
        for (int c = 0; c < 256; ++c) {
            const auto u = static_cast<unsigned char>(c);
            const bool lower = u >= 'a' && u <= 'z', upper = u >= 'A' && u <= 'Z', dig = u >= '0' && u <= '9';
            const bool alpha = lower || upper, print = u >= 0x20 && u < 0x7F;
            bool in = false;
            if (name == "alpha") in = alpha;
            else if (name == "digit" || name == "d") in = dig;
            else if (name == "alnum") in = alpha || dig;
            else if (name == "lower") in = lower || (icase_ && upper);
            else if (name == "upper") in = upper || (icase_ && lower);
            else if (name == "space" || name == "s") in = u == ' ' || (u >= '\t' && u <= '\r');
            else if (name == "blank") in = u == ' ' || u == '\t';
            else if (name == "punct") in = print && !alpha && !dig && u != ' ';
            else if (name == "print") in = print;
            else if (name == "graph") in = print && u != ' ';
            else if (name == "cntrl") in = u < 0x20 || u == 0x7F;
            else if (name == "xdigit") in = hex(static_cast<char>(u)) >= 0;
            else if (name == "w") in = is_word(u);
            else return false;
            if (in) s.set(u);
        }
        return true;
    }

    int char_class() {
        ++i_; // '['
        bool negate = false;
        if (peek() == '^') {
            negate = true;
            ++i_;
        }
        Set s;
        // Reads one class atom: a byte (>= 0) or a set merged into `s` (-1); -2 on error.
        auto atom = [&]() -> int {
            const char c = peek();
            if (c == '[' && (peek(1) == ':' || peek(1) == '=' || peek(1) == '.')) {
                const char kind = peek(1);
                const std::size_t start = i_ + 2;
                const std::size_t close = p_.find(std::string{kind, ']'}, start);
                if (close == std::string_view::npos) return fail("unterminated class name") - 1;
                const std::string_view name = p_.substr(start, close - start);
                i_ = close + 2;
                if (kind == ':') {
                    Set named;
                    if (!posix_class(name, named)) return fail("unknown character class name") - 1;
                    s |= named;
                    return -1;
                }
                if (name.size() != 1) return fail("unsupported collating element") - 1;
                return static_cast<unsigned char>(name[0]);
            }
            if (c == '\\') {
                Set es;
                int byte = 0;
                bool is_set = false;
                if (!read_escape(true, es, byte, is_set, nullptr)) return -2;
                if (is_set) {
                    s |= es;
                    return -1;
                }
                return byte;
            }
            ++i_;
            return static_cast<unsigned char>(c);
        };
        for (;;) {
            if (!more()) return fail("missing ']'");
            if (peek() == ']') {
                ++i_;
                break;
            }
            const int lo = atom();
            if (lo == -2) return -1;
            if (peek() == '-' && peek(1) != ']' && i_ + 1 < p_.size()) {
                const std::size_t dash = i_;
                ++i_;
                const int hi = atom();
                if (hi == -2) return -1;
                if (lo < 0 || hi < 0) { // "\d-x": the dash is literal
                    if (lo >= 0) s.set(static_cast<std::size_t>(lo));
                    if (hi >= 0) s.set(static_cast<std::size_t>(hi));
                    s.set('-');
                    continue;
                }
                if (hi < lo) {
                    i_ = dash;
                    return fail("character range is backwards");
                }
                for (int b = lo; b <= hi; ++b) s.set(static_cast<std::size_t>(b));
                continue;
            }
            if (lo >= 0) s.set(static_cast<std::size_t>(lo));
        }
        if (icase_)
            for (int c = 'a'; c <= 'z'; ++c)
                if (s.test(static_cast<std::size_t>(c)) || s.test(static_cast<std::size_t>(c - 'a' + 'A'))) {
                    s.set(static_cast<std::size_t>(c));
                    s.set(static_cast<std::size_t>(c - 'a' + 'A'));
                }
        if (negate) s.flip();
        return add_set(s);
    }
};

class Compiler {
public:
    Compiler(const std::vector<Node>& nodes, Regex::Program& prog) : nodes_(nodes), prog_(prog) {}

    bool emit(int id) {
        if (prog_.code.size() > kMaxProgram) return false;
        const Node& n = nodes_[static_cast<std::size_t>(id)];
        auto& code = prog_.code;
        switch (n.kind) {
        case Kind::Empty: return true;
        case Kind::Byte: {
            const auto c = static_cast<unsigned char>(n.a);
            if (prog_.icase && fold(c) >= 'a' && fold(c) <= 'z') {
                Set s;
                s.set(fold(c));
                s.set(static_cast<std::size_t>(fold(c) - 'a' + 'A'));
                prog_.sets.push_back(s);
                code.push_back(inst(Op::Class, static_cast<std::uint32_t>(prog_.sets.size() - 1), 0));
            } else {
                code.push_back(inst(Op::Char, c, 0));
            }
            return true;
        }
        case Kind::Class: code.push_back(inst(Op::Class, static_cast<std::uint32_t>(n.a), 0)); return true;
        case Kind::Prop: {
            Inst p = inst(Op::Prop, static_cast<std::uint32_t>(n.a), 0);
            p.flag = n.f1;
            const auto cat = static_cast<unicode::Category>(n.a);
            p.flag2 = prog_.icase && n.a < kScriptProp && (cat == unicode::Category::UppercaseLetter || cat == unicode::Category::LowercaseLetter ||
                                      cat == unicode::Category::TitlecaseLetter);
            code.push_back(p);
            return true;
        }
        case Kind::Cat:
            for (const int k : n.kids)
                if (!emit(k)) return false;
            return true;
        case Kind::Alt: {
            std::vector<std::size_t> to_end;
            for (std::size_t k = 0; k < n.kids.size(); ++k) {
                std::size_t split = 0;
                const bool last = k + 1 == n.kids.size();
                if (!last) {
                    split = code.size();
                    code.push_back(inst(Op::Split, static_cast<std::uint32_t>(split + 1), 0));
                }
                if (!emit(n.kids[k])) return false;
                if (!last) {
                    to_end.push_back(code.size());
                    code.push_back(inst(Op::Jmp, 0, 0));
                    code[split].b = static_cast<std::uint32_t>(code.size());
                }
            }
            for (const std::size_t j : to_end) code[j].a = static_cast<std::uint32_t>(code.size());
            return true;
        }
        case Kind::Group:
            if (n.a >= 0) code.push_back(inst(Op::Save, static_cast<std::uint32_t>(2 * n.a), 0));
            if (!emit(n.kids[0])) return false;
            if (n.a >= 0) code.push_back(inst(Op::Save, static_cast<std::uint32_t>(2 * n.a + 1), 0));
            return true;
        case Kind::Bol: code.push_back(inst(Op::Bol)); return true;
        case Kind::Eol: code.push_back(inst(Op::Eol)); return true;
        case Kind::WordB: code.push_back(inst(n.f1 ? Op::NotWordB : Op::WordB)); return true;
        case Kind::Backref: code.push_back(inst(Op::Backref, static_cast<std::uint32_t>(n.a), 0)); return true;
        case Kind::Look: {
            const std::size_t at = code.size();
            Inst look = inst(Op::Look, 0, n.f2 ? longest(n.kids[0]) : 0);
            look.flag = n.f1;
            look.flag2 = n.f2;
            code.push_back(look);
            if (!emit(n.kids[0])) return false;
            code.push_back(inst(Op::Match));
            code[at].a = static_cast<std::uint32_t>(code.size());
            return true;
        }
        case Kind::Repeat: {
            for (int k = 0; k < n.a; ++k)
                if (!emit(n.kids[0])) return false;
            if (n.b == kInfinite) {
                const auto reg = static_cast<std::uint32_t>(2 * (prog_.groups + 1) + prog_.loops++);
                const std::size_t split = code.size();
                code.push_back(inst(Op::Split));
                const auto body = static_cast<std::uint32_t>(code.size());
                code.push_back(inst(Op::LoopSet, reg, 0));
                if (!emit(n.kids[0])) return false;
                code.push_back(inst(Op::LoopCheck, reg, 0));
                code.push_back(inst(Op::Jmp, static_cast<std::uint32_t>(split), 0));
                const auto done = static_cast<std::uint32_t>(code.size());
                code[split].a = n.f1 ? body : done;
                code[split].b = n.f1 ? done : body;
                return true;
            }
            std::vector<std::size_t> splits;
            for (int k = n.a; k < n.b; ++k) {
                splits.push_back(code.size());
                code.push_back(inst(Op::Split));
                if (!emit(n.kids[0])) return false;
            }
            const auto done = static_cast<std::uint32_t>(code.size());
            for (const std::size_t s : splits) {
                const auto body = static_cast<std::uint32_t>(s + 1);
                code[s].a = n.f1 ? body : done;
                code[s].b = n.f1 ? done : body;
            }
            return true;
        }
        }
        return true;
    }

private:
    const std::vector<Node>& nodes_;
    Regex::Program& prog_;

    // The most bytes node `id` can match, or kUnbounded; it bounds where a lookbehind starts.
    std::uint32_t longest(int id) const {
        const Node& n = nodes_[static_cast<std::size_t>(id)];
        auto sum = [](std::uint64_t x, std::uint64_t y) { return x + y >= kUnbounded ? std::uint64_t{kUnbounded} : x + y; };
        switch (n.kind) {
        case Kind::Byte:
        case Kind::Class: return 1;
        case Kind::Prop: return 4; // one UTF-8 code point
        case Kind::Cat: {
            std::uint64_t t = 0;
            for (const int k : n.kids) t = sum(t, longest(k));
            return static_cast<std::uint32_t>(t);
        }
        case Kind::Alt: {
            std::uint32_t t = 0;
            for (const int k : n.kids) t = std::max(t, longest(k));
            return t;
        }
        case Kind::Group: return longest(n.kids[0]);
        case Kind::Repeat: {
            if (n.b == kInfinite) return longest(n.kids[0]) == 0 ? 0 : kUnbounded;
            const std::uint64_t body = longest(n.kids[0]);
            if (body == kUnbounded) return kUnbounded;
            return static_cast<std::uint32_t>(std::min<std::uint64_t>(body * static_cast<std::uint64_t>(n.b), kUnbounded));
        }
        case Kind::Backref: return kUnbounded;
        default: return 0; // assertions and lookarounds consume nothing
        }
    }
};

// Bytes the program can consume first from pc (zero-width instructions are looked through).
void first_bytes(const Regex::Program& p, std::size_t pc, std::vector<bool>& seen, Set& out, bool& empty) {
    std::vector<std::size_t> todo{pc};
    while (!todo.empty()) {
        const std::size_t at = todo.back();
        todo.pop_back();
        if (at >= p.code.size() || seen[at]) continue;
        seen[at] = true;
        const Inst& in = p.code[at];
        switch (in.op) {
        case Op::Char: out.set(in.a); break;
        case Op::Class: out |= p.sets[in.a]; break;
        case Op::Prop: out.set(); break; // any lead byte (a negated one takes malformed bytes too)
        case Op::Split:
            todo.push_back(in.a);
            todo.push_back(in.b);
            break;
        case Op::Jmp: todo.push_back(in.a); break;
        case Op::Look: todo.push_back(in.a); break;
        case Op::Backref:
            out.set();
            empty = true;
            break;
        case Op::Match: empty = true; break;
        default: todo.push_back(at + 1); break;
        }
    }
}

struct Frame {
    std::uint32_t pc;    // a branch: where to resume; npos marks a slot restore
    std::size_t pos;     // branch: position; restore: slot index
    std::size_t old{0};  // restore: previous slot value
};
constexpr std::uint32_t kRestore = 0xFFFFFFFFu;

class Machine {
public:
    Machine(const Regex::Program& p, std::string_view s, std::size_t& budget) : p_(p), s_(s), budget_(budget) {}
    bool gave_up{false};

    // Runs the program from pc at pos; on success `slots` holds the captures and `end` the
    // position MATCH was reached at. required_end (lookbehind) and not_empty constrain MATCH.
    bool run(std::size_t pc0, std::size_t pos0, std::vector<std::size_t>& slots, std::size_t required_end, bool not_empty,
             std::size_t& end) {
        std::vector<Frame> stack;
        auto pc = static_cast<std::uint32_t>(pc0);
        std::size_t pos = pos0;
        const std::size_t n = s_.size();
        for (;;) {
            bool ok = true;
            if (budget_ == 0) {
                gave_up = true;
                return false;
            }
            --budget_;
            const Inst& in = p_.code[pc];
            switch (in.op) {
            case Op::Char:
                ok = pos < n && static_cast<unsigned char>(s_[pos]) == in.a;
                if (ok) {
                    ++pos;
                    ++pc;
                }
                break;
            case Op::Class:
                ok = pos < n && p_.sets[in.a].test(static_cast<unsigned char>(s_[pos]));
                if (ok) {
                    ++pos;
                    ++pc;
                }
                break;
            case Op::Prop: {
                std::size_t len = 0;
                const char32_t c = pos < n ? decode_utf8(s_, pos, len) : 0;
                bool in_cat = false;
                if (len > 0) {
                    using unicode::Category;
                    in_cat = static_cast<int>(in.a) >= kScriptProp ? static_cast<int>(unicode::script_of(c)) == static_cast<int>(in.a) - kScriptProp
                           : in.flag2 ? unicode::in_category(c, Category::UppercaseLetter) ||
                                            unicode::in_category(c, Category::LowercaseLetter) ||
                                            unicode::in_category(c, Category::TitlecaseLetter)
                                      : unicode::in_category(c, static_cast<Category>(in.a));
                }
                // \P takes a malformed byte as one code point, but never the inside of a letter:
                // a lone continuation byte is not matched, so a search cannot start mid-letter.
                if (in.flag && pos < n && len == 0 && (static_cast<unsigned char>(s_[pos]) & 0xC0) != 0x80) len = 1;
                ok = pos < n && len > 0 && in_cat != in.flag;
                if (ok) {
                    pos += len;
                    ++pc;
                }
                break;
            }
            case Op::Split:
                stack.push_back({in.b, pos, 0});
                pc = in.a;
                break;
            case Op::Jmp: pc = in.a; break;
            case Op::Save:
            case Op::LoopSet:
                stack.push_back({kRestore, in.a, slots[in.a]});
                slots[in.a] = pos;
                ++pc;
                break;
            case Op::LoopCheck:
                ok = slots[in.a] != pos; // an iteration that consumed nothing ends the loop
                if (ok) ++pc;
                break;
            case Op::Bol:
                ok = pos == 0;
                ++pc;
                break;
            case Op::Eol:
                ok = pos == n;
                ++pc;
                break;
            case Op::WordB:
            case Op::NotWordB: {
                const bool before = pos > 0 && is_word(static_cast<unsigned char>(s_[pos - 1]));
                const bool after = pos < n && is_word(static_cast<unsigned char>(s_[pos]));
                ok = (before != after) == (in.op == Op::WordB);
                ++pc;
                break;
            }
            case Op::Backref: {
                const std::size_t b = slots[2 * in.a], e = slots[2 * in.a + 1];
                if (b != npos && e != npos && e >= b) { // an unset group matches empty
                    const std::size_t len = e - b;
                    ok = pos + len <= n;
                    for (std::size_t k = 0; ok && k < len; ++k) {
                        const auto x = static_cast<unsigned char>(s_[b + k]), y = static_cast<unsigned char>(s_[pos + k]);
                        ok = p_.icase ? fold(x) == fold(y) : x == y;
                    }
                    if (ok) pos += len;
                }
                ++pc;
                break;
            }
            case Op::Look: {
                std::vector<std::size_t> sub = slots;
                std::size_t sub_end = 0;
                bool found = false;
                if (!in.flag2) {
                    found = run(pc + 1, pos, sub, npos, false, sub_end);
                } else {
                    // The farthest start first, so greedy groups in it take the most, as V8's
                    // backward matching gives them; a bounded body cannot start further back.
                    const std::size_t lowest = in.b == kUnbounded || in.b >= pos ? 0 : pos - in.b;
                    for (std::size_t start = lowest; start <= pos && !gave_up; ++start) {
                        sub = slots;
                        if (run(pc + 1, start, sub, pos, false, sub_end)) {
                            found = true;
                            break;
                        }
                    }
                }
                if (gave_up) return false;
                ok = found != in.flag;
                if (ok && found)
                    for (std::size_t k = 0; k < 2 * (p_.groups + 1); ++k)
                        if (sub[k] != slots[k]) {
                            stack.push_back({kRestore, k, slots[k]});
                            slots[k] = sub[k];
                        }
                pc = in.a;
                break;
            }
            case Op::Match:
                ok = (required_end == npos || pos == required_end) && !(not_empty && pos == pos0);
                if (ok) {
                    end = pos;
                    return true;
                }
                break;
            }
            if (ok) continue;
            for (;;) { // backtrack
                if (stack.empty()) return false;
                const Frame f = stack.back();
                stack.pop_back();
                if (f.pc == kRestore) {
                    slots[f.pos] = f.old;
                    continue;
                }
                pc = f.pc;
                pos = f.pos;
                break;
            }
        }
    }

private:
    const Regex::Program& p_;
    std::string_view s_;
    std::size_t& budget_;
};

} // namespace

Result<Regex> Regex::compile(std::string_view pattern, bool icase) {
    std::vector<Node> nodes;
    auto prog = std::make_shared<Program>();
    prog->icase = icase;
    Parser parser(pattern, icase, nodes, prog->sets);
    auto root = parser.run();
    if (!root) return std::move(root).error();
    prog->groups = static_cast<std::size_t>(parser.groups());
    prog->code.push_back(inst(Op::Save, 0, 0));
    Compiler c(nodes, *prog);
    if (!c.emit(*root) || prog->code.size() > kMaxProgram)
        return make_error(ErrorCode::InvalidArgument, "the regular expression is too large (lower the repetition counts)");
    prog->code.push_back(inst(Op::Save, 1, 0));
    prog->code.push_back(inst(Op::Match));
    std::vector<bool> seen(prog->code.size(), false);
    first_bytes(*prog, 1, seen, prog->first, prog->can_start_empty);
    return Regex(std::move(prog));
}

std::size_t Regex::group_count() const noexcept { return prog_->groups; }

Outcome Regex::search(std::string_view subject, Captures& out, const SearchOptions& options) const {
    const Program& p = *prog_;
    std::size_t own = options.step_limit ? options.step_limit : default_step_limit(subject.size());
    std::size_t& budget = options.budget ? *options.budget : own;
    Machine m(p, subject, budget);
    const std::size_t slots = 2 * (p.groups + 1) + p.loops;
    for (std::size_t start = options.from; start <= subject.size(); ++start) {
        if (!options.anchored) {
            if (!p.can_start_empty) { // skip to the next byte a match can begin with
                while (start < subject.size() && !p.first.test(static_cast<unsigned char>(subject[start]))) ++start;
                if (start >= subject.size()) break;
            }
        }
        out.slots.assign(slots, npos);
        std::size_t end = 0;
        if (m.run(0, start, out.slots, npos, options.not_empty, end)) {
            out.slots.resize(2 * (p.groups + 1));
            return Outcome::Match;
        }
        if (m.gave_up) {
            out.slots.clear();
            return Outcome::GaveUp;
        }
        if (options.anchored) break;
    }
    out.slots.clear();
    return Outcome::NoMatch;
}

std::string Regex::format(std::string_view r, std::string_view subject, const Captures& m, std::size_t prefix_from) const {
    std::string out;
    out.reserve(r.size());
    auto group = [&](std::size_t g) {
        if (m.matched(g)) out.append(subject.substr(m.position(g), m.length(g)));
    };
    for (std::size_t i = 0; i < r.size(); ++i) {
        if (r[i] != '$' || i + 1 >= r.size()) {
            out += r[i];
            continue;
        }
        const char c = r[i + 1];
        if (c == '$') {
            out += '$';
            ++i;
        } else if (c == '&') {
            group(0);
            ++i;
        } else if (c == '`') {
            const std::size_t from = std::min(prefix_from, m.position(0));
            out.append(subject.substr(from, m.position(0) - from));
            ++i;
        } else if (c == '\'') {
            out.append(subject.substr(m.end(0)));
            ++i;
        } else if (c >= '0' && c <= '9') {
            std::size_t g = static_cast<std::size_t>(c - '0');
            std::size_t used = 1;
            if (i + 2 < r.size() && r[i + 2] >= '0' && r[i + 2] <= '9') {
                const std::size_t two = g * 10 + static_cast<std::size_t>(r[i + 2] - '0');
                if (two <= prog_->groups) {
                    g = two;
                    used = 2;
                }
            }
            if (g <= prog_->groups) group(g); // "$0" is the whole match, as std::regex formats it
            i += used;
        } else {
            out += '$';
        }
    }
    return out;
}

} // namespace gamut::regex
