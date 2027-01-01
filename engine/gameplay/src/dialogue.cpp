// SPDX-License-Identifier: Apache-2.0
// Dialogue screenplay compiler, expression evaluator and runner (ADR-0350).
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <format>
#include <iterator>
#include <map>
#include <set>

namespace gamut::gameplay {
namespace {

// String tables load at most this many nested levels (gameui's flatten), so a longer key could
// never be translated; dialogue rejects it instead of writing an unloadable table (ADR-1330).
constexpr std::size_t kMaxKeyParts = 16;
bool dialogue_key_too_deep(std::string_view key) {
    return static_cast<std::size_t>(std::count(key.begin(), key.end(), '.')) >= kMaxKeyParts;
}

using Vars = std::map<std::string, DialogueValue, std::less<>>;
using Op = DialogueInstruction::Op;

[[nodiscard]] bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r'; }
[[nodiscard]] bool is_ident_start(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
[[nodiscard]] bool is_ident(char c) noexcept { return is_ident_start(c) || (c >= '0' && c <= '9') || c == '.'; }

[[nodiscard]] std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

[[nodiscard]] bool valid_name(std::string_view s) noexcept {
    if (s.empty() || !is_ident_start(s.front())) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return is_ident(c) || c == '-'; });
}

// Removes a `//` comment that is not inside quotes.
[[nodiscard]] std::string_view strip_comment(std::string_view s) noexcept {
    char quote = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            if (c == '\\') ++i;
            else if (c == quote) quote = 0;
        } else if (c == '"') {
            quote = c;
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/' && (i == 0 || s[i - 1] != ':')) {
            return s.substr(0, i); // `:` guard keeps URLs such as https:// in text
        }
    }
    return s;
}

// ---------------------------------------------------------------- expressions

// Expressions are compiled once into a small tree (ADR-1197) and the tree is evaluated. Both
// sides of `&&` and `||` are always evaluated, as before, so resolvers see the same calls.
enum class ExprOp : std::uint8_t { Const, Var, Not, Neg, Or, And, Eq, Ne, Le, Ge, Lt, Gt, Add, Sub, Mul, Div, Mod, Visited, Round, Floor, Abs };

} // namespace

struct DialogueExpr {
    ExprOp op{ExprOp::Const};
    DialogueValue value; // Const
    std::string name;    // Var
    std::unique_ptr<DialogueExpr> a, b;
    std::uint32_t depth{1}; // longest path to a leaf, bounded by kMaxExprDepth
};

namespace {

using ExprPtr = std::unique_ptr<DialogueExpr>;

ExprPtr leaf(DialogueValue v) {
    auto n = std::make_unique<DialogueExpr>();
    n->value = std::move(v);
    return n;
}
ExprPtr node(ExprOp op, ExprPtr a, ExprPtr b = {}) {
    auto n = std::make_unique<DialogueExpr>();
    n->op = op;
    n->a = std::move(a);
    n->b = std::move(b);
    n->depth = 1 + std::max(n->a ? n->a->depth : 0u, n->b ? n->b->depth : 0u);
    return n;
}

// Parsing, evaluating and destroying an expression all recurse once per level, so dialogue files
// (untrusted content) cannot nest deeper than this: 100 000 '(' or a 100 000-term sum used to
// overflow the stack (ADR-1327).
constexpr std::uint32_t kMaxExprDepth = 128;

struct ExprCompiler {
    std::string_view src;
    std::size_t pos{0};
    std::string error;
    std::uint32_t nest{0};

    ExprPtr mk(ExprOp op, ExprPtr a, ExprPtr b = {}) {
        ExprPtr n = node(op, std::move(a), std::move(b));
        if (n->depth > kMaxExprDepth) fail("expression is nested too deeply");
        return n;
    }
    // Counts one level of parser recursion; false (with an error) past the limit.
    bool enter() {
        if (++nest <= kMaxExprDepth) return true;
        fail("expression is nested too deeply");
        return false;
    }

    void skip() {
        while (pos < src.size() && is_space(src[pos])) ++pos;
    }
    bool eat(std::string_view tok) {
        skip();
        if (src.substr(pos, tok.size()) != tok) return false;
        // `=` must not swallow the first half of `==`, `<` must not swallow `<=`
        if (tok.size() == 1 && (tok == "<" || tok == ">" || tok == "!" || tok == "=") && pos + 1 < src.size() && src[pos + 1] == '=') return false;
        pos += tok.size();
        return true;
    }
    void fail(std::string msg) {
        if (error.empty()) error = std::move(msg);
    }

    ExprPtr expr() {
        if (!enter()) {
            --nest;
            return leaf({});
        }
        ExprPtr r = or_expr();
        --nest;
        return r;
    }
    ExprPtr or_expr() {
        ExprPtr l = and_expr();
        while (error.empty() && eat("||")) l = mk(ExprOp::Or, std::move(l), and_expr());
        return l;
    }
    ExprPtr and_expr() {
        ExprPtr l = eq_expr();
        while (error.empty() && eat("&&")) l = mk(ExprOp::And, std::move(l), eq_expr());
        return l;
    }
    ExprPtr eq_expr() {
        ExprPtr l = cmp_expr();
        while (error.empty()) {
            if (eat("==")) l = mk(ExprOp::Eq, std::move(l), cmp_expr());
            else if (eat("!=")) l = mk(ExprOp::Ne, std::move(l), cmp_expr());
            else break;
        }
        return l;
    }
    ExprPtr cmp_expr() {
        ExprPtr l = add_expr();
        while (error.empty()) {
            if (eat("<=")) l = mk(ExprOp::Le, std::move(l), add_expr());
            else if (eat(">=")) l = mk(ExprOp::Ge, std::move(l), add_expr());
            else if (eat("<")) l = mk(ExprOp::Lt, std::move(l), add_expr());
            else if (eat(">")) l = mk(ExprOp::Gt, std::move(l), add_expr());
            else break;
        }
        return l;
    }
    ExprPtr add_expr() {
        ExprPtr l = mul_expr();
        while (error.empty()) {
            if (eat("+")) l = mk(ExprOp::Add, std::move(l), mul_expr());
            else if (eat("-")) l = mk(ExprOp::Sub, std::move(l), mul_expr());
            else break;
        }
        return l;
    }
    ExprPtr mul_expr() {
        ExprPtr l = unary();
        while (error.empty()) {
            if (eat("*")) l = mk(ExprOp::Mul, std::move(l), unary());
            else if (eat("/")) l = mk(ExprOp::Div, std::move(l), unary());
            else if (eat("%")) l = mk(ExprOp::Mod, std::move(l), unary());
            else break;
        }
        return l;
    }
    ExprPtr unary() {
        if (!enter()) {
            --nest;
            return leaf({});
        }
        ExprPtr r;
        if (eat("!")) r = mk(ExprOp::Not, unary());
        else if (eat("-")) r = mk(ExprOp::Neg, unary());
        else r = primary();
        --nest;
        return r;
    }
    ExprPtr primary() {
        skip();
        if (pos >= src.size()) {
            fail("expected a value");
            return leaf({});
        }
        const char c = src[pos];
        if (c == '(') {
            ++pos;
            ExprPtr v = expr();
            if (!eat(")")) fail("missing ')'");
            return v;
        }
        if (c == '"' || c == '\'') {
            ++pos;
            std::string out;
            while (pos < src.size() && src[pos] != c) {
                if (src[pos] == '\\' && pos + 1 < src.size()) ++pos;
                out.push_back(src[pos++]);
            }
            if (pos >= src.size()) {
                fail("unterminated string");
                return leaf({});
            }
            ++pos;
            return leaf(DialogueValue(std::move(out)));
        }
        if ((c >= '0' && c <= '9') || c == '.') {
            double d = 0;
            const auto r = gamut::from_chars_double(src.data() + pos, src.data() + src.size(), d);
            if (r.ec != std::errc{}) {
                fail("bad number");
                return leaf({});
            }
            pos = static_cast<std::size_t>(r.ptr - src.data());
            return leaf(DialogueValue(d));
        }
        if (is_ident_start(c)) {
            const std::size_t b = pos;
            while (pos < src.size() && is_ident(src[pos])) ++pos;
            const std::string_view name = src.substr(b, pos - b);
            if (name == "true") return leaf(DialogueValue(true));
            if (name == "false") return leaf(DialogueValue(false));
            if (name == "null") return leaf({});
            skip();
            if (pos < src.size() && src[pos] == '(') {
                ++pos;
                ExprPtr arg = expr();
                if (!eat(")")) fail("missing ')'");
                if (name == "visited") return mk(ExprOp::Visited, std::move(arg));
                if (name == "not") return mk(ExprOp::Not, std::move(arg));
                if (name == "round") return mk(ExprOp::Round, std::move(arg));
                if (name == "floor") return mk(ExprOp::Floor, std::move(arg));
                if (name == "abs") return mk(ExprOp::Abs, std::move(arg));
                fail("unknown function '" + std::string(name) + "'");
                return leaf({});
            }
            auto n = std::make_unique<DialogueExpr>();
            n->op = ExprOp::Var;
            n->name = std::string(name);
            return n;
        }
        fail(std::string("unexpected '") + c + "'");
        return leaf({});
    }
};

Result<std::shared_ptr<const DialogueExpr>> compile_expression(std::string_view expr) {
    ExprCompiler c{expr, 0, {}};
    ExprPtr root = c.expr();
    c.skip();
    if (c.error.empty() && c.pos < expr.size()) c.fail("unexpected '" + std::string(expr.substr(c.pos)) + "'");
    if (!c.error.empty()) return make_error(ErrorCode::ParseError, c.error);
    return std::shared_ptr<const DialogueExpr>(std::move(root));
}

double num(const DialogueValue& v) {
    if (v.is_number()) return v.as_number();
    if (v.is_bool()) return v.as_bool() ? 1.0 : 0.0;
    if (v.is_string()) {
        double d = 0;
        const std::string& s = v.as_string();
        (void)gamut::from_chars_double(s.data(), s.data() + s.size(), d);
        return d;
    }
    return 0.0;
}
int compare(const DialogueValue& a, const DialogueValue& b) {
    if (a.is_string() || b.is_string()) {
        const std::string x = dialogue_to_string(a), y = dialogue_to_string(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }
    const double x = num(a), y = num(b);
    return x < y ? -1 : (x > y ? 1 : 0);
}
bool equal(const DialogueValue& a, const DialogueValue& b) {
    if (a.is_null() && b.is_null()) return true;
    if (a.is_null()) return !dialogue_truthy(b);
    if (b.is_null()) return !dialogue_truthy(a);
    if (a.is_string() && b.is_string()) return a.as_string() == b.as_string();
    if (a.is_string() || b.is_string()) return false;
    return num(a) == num(b);
}

struct Runner {
    const Vars& vars;
    const DialogueResolver& resolve;
    const std::function<bool(std::string_view)>& visited;

    DialogueValue run(const DialogueExpr& n) const {
        switch (n.op) {
        case ExprOp::Const: return n.value;
        case ExprOp::Var:
            if (auto it = vars.find(n.name); it != vars.end()) return it->second;
            if (resolve)
                if (auto v = resolve(n.name)) return *v;
            return {};
        case ExprOp::Not: return DialogueValue(!dialogue_truthy(run(*n.a)));
        case ExprOp::Neg: return DialogueValue(-num(run(*n.a)));
        case ExprOp::Visited: {
            const DialogueValue arg = run(*n.a);
            return DialogueValue(visited ? visited(dialogue_to_string(arg)) : false);
        }
        case ExprOp::Round: return DialogueValue(std::round(num(run(*n.a))));
        case ExprOp::Floor: return DialogueValue(std::floor(num(run(*n.a))));
        case ExprOp::Abs: return DialogueValue(std::fabs(num(run(*n.a))));
        default: break;
        }
        const DialogueValue l = run(*n.a);
        const DialogueValue r = run(*n.b);
        switch (n.op) {
        case ExprOp::Or: return DialogueValue(dialogue_truthy(l) || dialogue_truthy(r));
        case ExprOp::And: return DialogueValue(dialogue_truthy(l) && dialogue_truthy(r));
        case ExprOp::Eq: return DialogueValue(equal(l, r));
        case ExprOp::Ne: return DialogueValue(!equal(l, r));
        case ExprOp::Le: return DialogueValue(compare(l, r) <= 0);
        case ExprOp::Ge: return DialogueValue(compare(l, r) >= 0);
        case ExprOp::Lt: return DialogueValue(compare(l, r) < 0);
        case ExprOp::Gt: return DialogueValue(compare(l, r) > 0);
        case ExprOp::Add:
            if (l.is_string() || r.is_string()) return DialogueValue(dialogue_to_string(l) + dialogue_to_string(r));
            return DialogueValue(num(l) + num(r));
        case ExprOp::Sub: return DialogueValue(num(l) - num(r));
        case ExprOp::Mul: return DialogueValue(num(l) * num(r));
        case ExprOp::Div: {
            const double d = num(r);
            return DialogueValue(d == 0.0 ? 0.0 : num(l) / d);
        }
        case ExprOp::Mod: {
            const double d = num(r);
            return DialogueValue(d == 0.0 ? 0.0 : std::fmod(num(l), d));
        }
        default: return {};
        }
    }
};

const Vars kNoVars;
const DialogueResolver kNoResolver;
const std::function<bool(std::string_view)> kNoVisited;

[[nodiscard]] std::string check_expression(std::string_view expr) {
    auto r = evaluate_dialogue_expression(expr, kNoVars, kNoResolver, kNoVisited);
    return r ? std::string() : r.error().message;
}

// `{expr}` spans inside text, for compile-time checking.
[[nodiscard]] std::string check_interpolation(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '{') continue;
        const std::size_t e = text.find('}', i);
        if (e == std::string_view::npos) return {};
        if (auto err = check_expression(text.substr(i + 1, e - i - 1)); !err.empty()) return err;
        i = e;
    }
    return {};
}

// ---------------------------------------------------------------- compiler

struct Compiler {
    Dialogue d;
    std::vector<DialogueDiagnostic>* warnings{nullptr};
    struct IfFrame {
        std::vector<std::uint32_t> end_jumps;
        std::optional<std::uint32_t> pending; // JumpIfNot to patch to the next branch
        bool had_else{false};
        std::uint32_t line{0};
    };
    std::vector<IfFrame> ifs;
    bool in_choice{false};       // the previous statement was an option (or its command)
    std::uint32_t once_in_section{0}; // [once] choices so far in the current section (ADR-1237)
    // Open choice groups, innermost last (ADR-0481). A group's options are the `*` lines at its
    // indent; lines indented deeper than the group are the content of its latest option.
    struct GroupFrame {
        std::uint32_t choice_pc{0};
        std::size_t indent{0};
        int body_option{-1};     // option whose content is being compiled (-1 = none)
        std::size_t body_ifs{0}; // open <<if>>s when that content started
        std::vector<std::uint32_t> end_jumps; // content-ending jumps to patch to the group's end
    };
    std::vector<GroupFrame> groups;
    std::uint32_t line{0};
    std::string error;

    void fail(std::string msg) {
        if (error.empty()) error = "line " + std::to_string(line) + ": " + msg;
    }
    void warn(std::uint32_t at, std::string msg) {
        if (warnings) warnings->push_back({at, std::move(msg)});
    }
    DialogueInstruction& emit(Op op) {
        DialogueInstruction ins;
        ins.op = op;
        ins.line = line;
        d.program.push_back(std::move(ins));
        return d.program.back();
    }
    [[nodiscard]] std::uint32_t here() const { return static_cast<std::uint32_t>(d.program.size()); }

    // Parses `<<command args>>` into an instruction appended to `out` (Set/Event/Wait/Stop), or
    // handles flow commands directly when `out` is the main program.
    void command(std::string_view body, bool for_option) {
        body = trim(body);
        std::size_t sp = 0;
        while (sp < body.size() && !is_space(body[sp])) ++sp;
        const std::string_view name = body.substr(0, sp);
        const std::string_view rest = trim(body.substr(sp));
        if (name == "set") {
            std::size_t i = 0;
            while (i < rest.size() && is_ident(rest[i])) ++i;
            const std::string_view var = rest.substr(0, i);
            std::string_view tail = trim(rest.substr(i));
            std::string op;
            for (const char* o : {"+=", "-=", "*=", "/=", "=", "to "}) {
                if (tail.substr(0, std::string_view(o).size()) == o) {
                    op = o;
                    break;
                }
            }
            if (!valid_name(var) || op.empty()) {
                fail("expected '<<set name = value>>'");
                return;
            }
            const std::string_view value = trim(tail.substr(op.size()));
            if (op == "to ") op = "=";
            if (value.empty()) {
                fail("missing value in <<set " + std::string(var) + ">>");
                return;
            }
            if (auto err = check_expression(value); !err.empty()) {
                fail(err + " in '" + std::string(value) + "'");
                return;
            }
            DialogueInstruction ins;
            ins.op = Op::Set;
            ins.a = std::string(var);
            ins.b = op;
            ins.c = std::string(value);
            ins.line = line;
            push_cmd(std::move(ins), for_option);
        } else if (name == "event" || name == "emit") {
            if (rest.empty()) {
                fail("<<event>> needs a name");
                return;
            }
            DialogueInstruction ins;
            ins.op = Op::Event;
            ins.a = std::string(rest);
            ins.line = line;
            push_cmd(std::move(ins), for_option);
        } else if (for_option) {
            fail("only <<set>> and <<event>> can follow a choice");
        } else if (name == "wait") {
            double s = 0;
            const auto r = gamut::from_chars_double(rest.data(), rest.data() + rest.size(), s);
            if (r.ec != std::errc{} || s < 0) {
                fail("<<wait>> needs seconds");
                return;
            }
            emit(Op::Wait).seconds = static_cast<float>(s);
        } else if (name == "stop") {
            emit(Op::Jump).a = "END";
        } else if (name == "if") {
            if (auto err = check_expression(rest); !err.empty() || rest.empty()) {
                fail(rest.empty() ? "<<if>> needs a condition" : err);
                return;
            }
            IfFrame f;
            f.line = line;
            f.pending = here();
            emit(Op::JumpIfNot).a = std::string(rest);
            ifs.push_back(std::move(f));
        } else if (name == "elseif") {
            if (ifs.empty() || ifs.back().had_else) {
                fail("<<elseif>> without <<if>>");
                return;
            }
            if (auto err = check_expression(rest); !err.empty() || rest.empty()) {
                fail(rest.empty() ? "<<elseif>> needs a condition" : err);
                return;
            }
            IfFrame& f = ifs.back();
            f.end_jumps.push_back(here());
            emit(Op::Jump);
            if (f.pending) d.program[*f.pending].target = here();
            f.pending = here();
            emit(Op::JumpIfNot).a = std::string(rest);
        } else if (name == "else") {
            if (ifs.empty() || ifs.back().had_else) {
                fail("<<else>> without <<if>>");
                return;
            }
            IfFrame& f = ifs.back();
            f.end_jumps.push_back(here());
            emit(Op::Jump);
            if (f.pending) d.program[*f.pending].target = here();
            f.pending.reset();
            f.had_else = true;
        } else if (name == "endif") {
            if (ifs.empty()) {
                fail("<<endif>> without <<if>>");
                return;
            }
            IfFrame f = std::move(ifs.back());
            ifs.pop_back();
            if (f.pending) d.program[*f.pending].target = here();
            for (std::uint32_t j : f.end_jumps) d.program[j].target = here();
        } else {
            fail("unknown command '<<" + std::string(name) + ">>'");
        }
    }
    void push_cmd(DialogueInstruction ins, bool for_option) {
        if (!for_option) {
            d.program.push_back(std::move(ins));
            return;
        }
        // option commands are appended contiguously while the option is the last one parsed
        d.option_commands.push_back(std::move(ins));
        d.program[groups.back().choice_pc].options.back().commands_end = static_cast<std::uint32_t>(d.option_commands.size());
    }

    // Splits trailing `<<...>>` commands off a choice line.
    static std::vector<std::string_view> trailing_commands(std::string_view& s) {
        std::vector<std::string_view> out;
        for (;;) {
            s = trim(s);
            if (s.size() < 4 || s.substr(s.size() - 2) != ">>") break;
            const std::size_t b = s.rfind("<<");
            if (b == std::string_view::npos) break;
            out.insert(out.begin(), s.substr(b + 2, s.size() - b - 4));
            s = s.substr(0, b);
        }
        return out;
    }

    // `#key=value` tokens at the end of `s`, removed from it. Lines accept any `#x` token; choices
    // (`strict`) only `#name` or `#name=value`, so a choice such as "Room #2" keeps its text.
    static std::vector<DialogueTag> trailing_tags(std::string_view& s, bool strict) {
        std::vector<DialogueTag> out;
        for (;;) {
            s = trim(s);
            const std::size_t sp = s.find_last_of(" \t");
            const std::string_view tok = sp == std::string_view::npos ? s : s.substr(sp + 1);
            if (tok.size() < 2 || tok.front() != '#' || sp == std::string_view::npos) break;
            if (strict && !is_ident_start(tok[1])) break;
            const std::string_view kv = tok.substr(1);
            const std::size_t eq = kv.find('=');
            DialogueTag tag;
            tag.key = std::string(kv.substr(0, eq));
            if (eq != std::string_view::npos) tag.value = std::string(kv.substr(eq + 1));
            out.insert(out.begin(), std::move(tag));
            s = s.substr(0, sp);
        }
        return out;
    }

    // `#id=` must name a key (ADR-0415).
    bool check_id(const std::vector<DialogueTag>& tags) {
        for (const DialogueTag& tag : tags)
            if (tag.key == "id" && (tag.value.empty() || tag.value.find_first_of("{}") != std::string::npos)) {
                fail("#id needs a key, for example #id=guard.halt");
                return false;
            } else if (tag.key == "id" && dialogue_key_too_deep(tag.value)) {
                fail(std::format("#id={}... has more than {} dot-separated parts", tag.value.substr(0, 32), kMaxKeyParts));
                return false;
            }
        return true;
    }

    void option(std::string_view s, std::size_t indent) {
        s = trim(s.substr(1));
        DialogueOption opt;
        opt.line = line;
        // `[once]` (ADR-1237) and `[if cond]` in either order, or together as `[once if cond]`.
        while (s.starts_with("[once]") || s.starts_with("[once if ") || s.starts_with("[if ") || s.starts_with("[fallback]")) {
            if (s.starts_with("[fallback]")) { // ADR-1239
                if (opt.fallback) {
                    fail("a choice is [fallback] only once");
                    return;
                }
                opt.fallback = true;
                s = trim(s.substr(10));
                continue;
            }
            const bool once = s.starts_with("[once");
            if (once && opt.once) {
                fail("a choice is [once] only once");
                return;
            }
            opt.once = opt.once || once;
            if (s.starts_with("[once]")) {
                s = trim(s.substr(6));
                continue;
            }
            const std::size_t open = once ? 9 : 4; // past "[once if " or "[if "
            const std::size_t e = s.find(']');
            if (e == std::string_view::npos) {
                fail("missing ']' after [if");
                return;
            }
            if (!opt.condition.empty()) {
                fail("a choice takes one [if] condition; join them with &&");
                return;
            }
            opt.condition = std::string(trim(s.substr(open, e - open)));
            if (auto err = check_expression(opt.condition); !err.empty()) {
                fail(err + " in '" + opt.condition + "'");
                return;
            }
            s = trim(s.substr(e + 1));
        }
        const auto cmds = trailing_commands(s);
        opt.tags = trailing_tags(s, true); // `* text -> target #id=x`
        if (const std::size_t arrow = s.rfind("->"); arrow != std::string_view::npos) {
            opt.target = std::string(trim(s.substr(arrow + 2)));
            s = trim(s.substr(0, arrow));
            auto before = trailing_tags(s, true); // `* text #id=x -> target`
            opt.tags.insert(opt.tags.begin(), before.begin(), before.end());
            if (opt.target != "END" && !valid_name(opt.target)) {
                fail("bad section name '" + opt.target + "'");
                return;
            }
        }
        if (opt.fallback) {
            if (!s.empty()) {
                fail("a [fallback] choice is never shown, so it has no text: '* [fallback] -> target'");
                return;
            }
            if (!dialogue_tag(opt.tags, "id").empty()) {
                fail("a [fallback] choice has no text to translate, so it takes no #id");
                return;
            }
        } else if (s.empty()) {
            fail("a choice needs text");
            return;
        }
        if (auto err = check_interpolation(s); !err.empty()) {
            fail(err);
            return;
        }
        if (!check_id(opt.tags)) return;
        opt.text = std::string(s);
        if (opt.once) {
            // Named by the choice's #id when it has one, else by its section and how many [once]
            // choices came before it there, so edits elsewhere in the file keep saved state.
            const std::string_view id = dialogue_tag(opt.tags, "id");
            const std::string section = d.sections.empty() ? std::string("start") : d.sections.back().name;
            opt.once_key = std::string(kOnceVariablePrefix) + (id.empty() ? section + "." + std::to_string(++once_in_section) : std::string(id));
        }
        // enter_line kept the group open only for an option at its indent with no open content.
        if (groups.empty() || groups.back().indent != indent || groups.back().body_option >= 0) {
            groups.push_back({.choice_pc = here(), .indent = indent});
            emit(Op::Choice);
        }
        opt.commands_begin = opt.commands_end = static_cast<std::uint32_t>(d.option_commands.size());
        d.program[groups.back().choice_pc].options.push_back(std::move(opt));
        for (std::string_view c : cmds) command(c, true);
        in_choice = true;
    }

    void spoken(std::string_view s) {
        DialogueInstruction ins;
        ins.op = Op::Line;
        ins.line = line;
        ins.tags = trailing_tags(s, false);
        if (!check_id(ins.tags)) return;
        // speaker prefix: `Name:` or `Name (emotion):`; a leading `:` forces narration
        std::string_view text = s;
        if (!s.empty() && s.front() == ':') {
            text = trim(s.substr(1));
        } else if (const std::size_t colon = s.find(':'); colon != std::string_view::npos && colon > 0 && colon <= 48) {
            std::string_view who = trim(s.substr(0, colon));
            std::string_view emotion;
            if (!who.empty() && who.back() == ')') {
                if (const std::size_t open = who.rfind('('); open != std::string_view::npos) {
                    emotion = trim(who.substr(open + 1, who.size() - open - 2));
                    who = trim(who.substr(0, open));
                }
            }
            const bool name_like = !who.empty() && std::all_of(who.begin(), who.end(), [](char c) {
                return is_ident(c) || c == ' ' || c == '-' || c == '\'' || static_cast<unsigned char>(c) >= 0x80;
            });
            if (name_like) {
                ins.a = std::string(who);
                ins.b = std::string(emotion);
                text = trim(s.substr(colon + 1));
            }
        }
        if (text.empty()) {
            fail("empty line");
            return;
        }
        if (auto err = check_interpolation(text); !err.empty()) {
            fail(err);
            return;
        }
        ins.c = std::string(text);
        if (!ins.a.empty() && std::find(d.speakers.begin(), d.speakers.end(), ins.a) == d.speakers.end()) d.speakers.push_back(ins.a);
        d.program.push_back(std::move(ins));
    }

    void close_section() {
        if (!ifs.empty()) {
            line = ifs.back().line;
            fail("<<if>> without <<endif>>");
            return;
        }
        if (d.sections.empty()) return;
        if (d.program.empty() || (d.program.back().op != Op::End && !(d.program.back().op == Op::Jump && d.program.back().a == "END"))) emit(Op::End);
    }

    static std::size_t indent_of(std::string_view raw) {
        std::size_t n = 0;
        for (const char c : raw) {
            if (c == ' ') ++n;
            else if (c == '\t') n += 4;
            else break;
        }
        return n;
    }
    // Ends the content of the group's open option: it continues at its `-> target`, or after the
    // group (patched when the group closes).
    void close_body(GroupFrame& g) {
        if (g.body_option < 0) return;
        if (ifs.size() != g.body_ifs) {
            line = ifs.back().line;
            fail("<<if>> inside a choice's content needs its <<endif>> there too");
            return;
        }
        const DialogueOption& o = d.program[g.choice_pc].options[static_cast<std::size_t>(g.body_option)];
        if (o.target.empty()) {
            g.end_jumps.push_back(here());
            emit(Op::Jump);
        } else {
            emit(Op::Jump).a = o.target;
        }
        g.body_option = -1;
    }
    void close_group() {
        GroupFrame g = std::move(groups.back());
        groups.pop_back();
        close_body(g);
        for (std::uint32_t j : g.end_jumps) d.program[j].target = here();
        for (DialogueOption& o : d.program[g.choice_pc].options) o.after_pc = here();
    }
    void close_groups() {
        while (!groups.empty() && error.empty()) close_group();
    }
    // Closes groups and contents that a line at `indent` leaves. Returns true when the line is a
    // leading option command (`<<set>>`/`<<event>>` indented under an option without content yet).
    bool enter_line(std::size_t indent, bool option_line, bool option_command) {
        while (!groups.empty() && error.empty()) {
            GroupFrame& g = groups.back();
            if (g.body_option >= 0) {
                if (indent > g.indent) return false; // more content of the open option
                close_body(g);
                continue;
            }
            if (option_line && indent == g.indent) return false; // another option of this group
            if (indent > g.indent) {
                if (option_command && in_choice) return true;
                g.body_option = static_cast<int>(d.program[g.choice_pc].options.size()) - 1;
                g.body_ifs = ifs.size();
                DialogueOption& o = d.program[g.choice_pc].options.back();
                o.has_body = true;
                o.body_pc = here();
                return false;
            }
            close_group();
        }
        return false;
    }

    void statement(std::string_view raw) {
        std::string_view s = trim(strip_comment(raw));
        if (s.empty()) return;
        const std::size_t indent = indent_of(raw);
        if (s.front() == '#' && (s.size() == 1 || s[1] == ' ' || is_ident_start(s[1]))) {
            const std::string_view name = trim(s.substr(1));
            if (!valid_name(name)) {
                fail("bad section name '" + std::string(name) + "'");
                return;
            }
            if (d.section(name)) {
                fail("section '" + std::string(name) + "' is defined twice");
                return;
            }
            close_groups();
            if (!error.empty()) return;
            close_section(); // statements before the first `#` already formed an implicit "start"
            d.sections.push_back({std::string(name), here()});
            once_in_section = 0;
            in_choice = false;
            return;
        }
        if (d.sections.empty() && d.program.empty()) d.sections.push_back({"start", 0});
        const bool is_command = s.substr(0, 2) == "<<";
        const std::string_view head = is_command && s.size() >= 4 ? trim(s.substr(2, s.size() - 4)) : std::string_view{};
        const bool option_command = is_command && (head.starts_with("set ") || head.starts_with("event ") || head.starts_with("emit "));
        const bool leading_command = enter_line(indent, s.front() == '*', option_command);
        if (!error.empty()) return;
        if (s.front() == '*') {
            option(s, indent);
            return;
        }
        if (s.substr(0, 2) == "<<") {
            if (s.size() < 4 || s.substr(s.size() - 2) != ">>") {
                fail("missing '>>'");
                return;
            }
            const std::string_view body = s.substr(2, s.size() - 4);
            if (leading_command) {
                command(body, true);
                return;
            }
            in_choice = false;
            command(body, false);
            return;
        }
        in_choice = false;
        if (s.substr(0, 2) == "->") {
            const std::string_view target = trim(s.substr(2));
            if (target != "END" && !valid_name(target)) {
                fail("bad section name '" + std::string(target) + "'");
                return;
            }
            emit(Op::Jump).a = std::string(target);
            return;
        }
        spoken(s);
    }

    void finish() {
        if (d.sections.empty()) {
            d.sections.push_back({"start", 0});
        }
        close_groups();
        if (!error.empty()) return;
        close_section();
        if (d.program.empty() || d.program.back().op != Op::End) emit(Op::End);
        if (!error.empty()) return;
        std::set<std::string, std::less<>> referenced;
        const auto resolve = [&](const std::string& name, std::uint32_t at, std::uint32_t& out) {
            if (name == "END") {
                out = kDialogueEnd;
                return true;
            }
            const DialogueSection* sec = d.section(name);
            if (!sec) {
                line = at;
                fail("no section named '" + name + "'");
                return false;
            }
            referenced.insert(name);
            out = sec->start;
            return true;
        };
        for (auto& ins : d.program) {
            if (ins.op == Op::Jump && !ins.a.empty() && !resolve(ins.a, ins.line, ins.target)) return;
            if (ins.op == Op::Choice) {
                for (auto& o : ins.options) {
                    if (o.target.empty()) continue;
                    if (!resolve(o.target, o.line, o.target_pc)) return;
                }
            }
        }
        std::set<std::string> vars;
        for (const auto* list : {&d.program, &d.option_commands})
            for (const auto& ins : *list)
                if (ins.op == Op::Set) vars.insert(ins.a);
        d.variables.assign(vars.begin(), vars.end());
        // One id, one text: the same #id on two different texts would show one of them for both.
        std::map<std::string, std::pair<std::string, std::uint32_t>, std::less<>> ids;
        const auto note_id = [&](const std::vector<DialogueTag>& tags, const std::string& text, std::uint32_t at) {
            const std::string_view id = dialogue_tag(tags, "id");
            if (id.empty()) return;
            auto [it, fresh] = ids.try_emplace(std::string(id), text, at);
            if (!fresh && it->second.first != text)
                warn(at, std::format("#id={} is also used on line {} for different text; both show the same translation", id,
                                     it->second.second));
        };
        for (const auto& ins : d.program) {
            if (ins.op == Op::Line) note_id(ins.tags, ins.c, ins.line);
            if (ins.op == Op::Choice)
                for (const auto& o : ins.options) note_id(o.tags, o.text, o.line);
        }
        for (std::size_t i = 1; i < d.sections.size(); ++i) {
            if (!referenced.count(d.sections[i].name)) {
                const std::uint32_t at = d.sections[i].start < d.program.size() ? d.program[d.sections[i].start].line : 0;
                warn(at, "section '" + d.sections[i].name + "' is never jumped to (it can still be started directly)");
            }
        }
    }
};

} // namespace

const DialogueSection* Dialogue::section(std::string_view name) const noexcept {
    for (const auto& s : sections)
        if (s.name == name) return &s;
    return nullptr;
}

Result<Dialogue> parse_dialogue(std::string_view text, std::vector<DialogueDiagnostic>* warnings) {
    Compiler c;
    c.warnings = warnings;
    std::size_t b = 0;
    if (text.substr(0, 3) == "\xEF\xBB\xBF") b = 3; // UTF-8 BOM
    while (b <= text.size() && c.error.empty()) {
        std::size_t e = text.find('\n', b);
        if (e == std::string_view::npos) e = text.size();
        ++c.line;
        c.statement(text.substr(b, e - b));
        b = e + 1;
    }
    if (c.error.empty()) c.finish();
    if (!c.error.empty()) return make_error(ErrorCode::ParseError, c.error);
    return std::move(c.d);
}

bool dialogue_truthy(const DialogueValue& v) noexcept {
    if (v.is_bool()) return v.as_bool();
    if (v.is_number()) return v.as_number() != 0.0;
    if (v.is_string()) return !v.as_string().empty();
    return !v.is_null();
}

std::string dialogue_to_string(const DialogueValue& v) {
    if (v.is_string()) return v.as_string();
    if (v.is_bool()) return v.as_bool() ? "true" : "false";
    if (v.is_number()) {
        const double d = v.as_number();
        char buf[32];
        // A value that rounds to zero prints "0", not "-0" (round(-0.4), 0 * -1). Other values keep
        // 15 significant digits, so 1234567.5 is not "1.23457e+06" while 0.1 + 0.2 is still
        // "0.3" (ADR-1403).
        if (std::fabs(d) < 0.5 && std::fabs(d - std::round(d)) < 1e-9) std::snprintf(buf, sizeof buf, "0");
        else if (std::fabs(d - std::round(d)) < 1e-9 && std::fabs(d) < 1e15) std::snprintf(buf, sizeof buf, "%.0f", d);
        else std::snprintf(buf, sizeof buf, "%.15g", d);
        return buf;
    }
    return {};
}

Result<DialogueValue> evaluate_dialogue_expression(std::string_view expr, const Vars& vars, const DialogueResolver& resolve,
                                                   const std::function<bool(std::string_view)>& visited) {
    auto compiled = compile_expression(expr);
    if (!compiled) return std::move(compiled).error();
    return Runner{vars, resolve, visited}.run(**compiled);
}

std::string_view dialogue_tag(const std::vector<DialogueTag>& tags, std::string_view key) noexcept {
    for (const auto& t : tags)
        if (t.key == key) return t.value;
    return {};
}

std::string_view DialogueLine::tag(std::string_view key) const noexcept { return dialogue_tag(tags, key); }

std::string dialogue_speaker_key(std::string_view speaker) { return "speaker." + std::string(speaker); }

namespace {
// True when `key` names an entry of `obj`, nested ("a": {"b": ...}), dotted ("a.b": ...) or mixed.
bool table_has(const json::Value& obj, std::string_view key) {
    if (!obj.is_object()) return false;
    for (const auto& [name, value] : obj.as_object()) {
        if (!key.starts_with(name)) continue;
        if (key.size() == name.size()) return true;
        if (key[name.size()] == '.' && table_has(value, key.substr(name.size() + 1))) return true;
    }
    return false;
}

// Inserts `key` = `text` as nested objects; false when a prefix of the key is already a string.
bool table_insert(json::Value& obj, std::string_view key, const std::string& text) {
    const std::size_t dot = key.find('.');
    const std::string_view head = key.substr(0, dot);
    json::Object& members = obj.as_object();
    auto it = std::find_if(members.begin(), members.end(), [&](const auto& m) { return m.first == head; });
    if (dot == std::string_view::npos) {
        if (it != members.end()) return false;
        members.emplace_back(std::string(head), json::Value(text));
        return true;
    }
    if (it == members.end()) {
        members.emplace_back(std::string(head), json::Value::object());
        it = std::prev(members.end());
    } else if (!it->second.is_object()) {
        return false;
    }
    return table_insert(it->second, key.substr(dot + 1), text);
}
} // namespace

Result<DialogueTableUpdate> add_dialogue_strings(std::string_view table_json, const std::vector<DialogueString>& strings, bool speakers) {
    json::Value root = json::Value::object();
    if (table_json.find_first_not_of(" \t\r\n") != std::string_view::npos) {
        auto parsed = json::parse(table_json);
        if (!parsed) return std::move(parsed).error();
        if (!parsed->is_object()) return make_error(ErrorCode::ParseError, "a string table must be a JSON object");
        root = std::move(*parsed);
    }
    const json::Value* existing = root.find("strings");
    if (existing && !existing->is_object()) return make_error(ErrorCode::ParseError, "\"strings\" must be an object");
    json::Value table = existing ? *existing : json::Value::object();

    DialogueTableUpdate out;
    std::set<std::string, std::less<>> done;
    auto add = [&](const std::string& key, const std::string& text) {
        if (dialogue_key_too_deep(key)) { // the table would not load, and the walks below recurse per part
            out.conflicts.push_back(key);
            return;
        }
        if (!done.insert(key).second || table_has(table, key)) return;
        if (table_insert(table, key, text)) out.added.push_back(key);
        else out.conflicts.push_back(key);
    };
    for (const DialogueString& s : strings) add(s.id, s.text);
    if (speakers)
        for (const DialogueString& s : strings)
            if (!s.speaker.empty()) add(dialogue_speaker_key(s.speaker), s.speaker);
    root.set("strings", std::move(table));
    out.text = json::stringify(root) + "\n";
    return out;
}

std::vector<DialogueString> dialogue_strings(const Dialogue& d) {
    std::vector<DialogueString> out;
    std::set<std::string, std::less<>> seen;
    const auto add = [&](const std::vector<DialogueTag>& tags, const std::string& text, const std::string& speaker,
                         std::uint32_t line, bool choice) {
        const std::string_view id = dialogue_tag(tags, "id");
        if (id.empty() || !seen.insert(std::string(id)).second) return;
        out.push_back({std::string(id), text, speaker, line, choice});
    };
    for (const auto& ins : d.program) {
        if (ins.op == Op::Line) add(ins.tags, ins.c, ins.a, ins.line, false);
        if (ins.op == Op::Choice)
            for (const auto& o : ins.options)
                if (!o.fallback) add(o.tags, o.text, {}, o.line, true);
    }
    return out;
}

std::string dialogue_id_prefix(std::string_view stem) {
    std::string out;
    for (const char c : stem) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u)) out += static_cast<char>(std::tolower(u));
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty() || !is_ident_start(out.front())) out.insert(0, "dlg_");
    if (out == "dlg_") out = "dlg";
    return out;
}

namespace {

// Where `#id=` goes in one source line: before a `//` comment, and for a choice before its
// `-> target` and trailing `<<commands>>`.
std::size_t id_insert_point(std::string_view raw, bool choice) {
    std::string_view code = strip_comment(raw);
    while (!code.empty() && (code.back() == ' ' || code.back() == '\t' || code.back() == '\r')) code.remove_suffix(1);
    if (!choice) return code.size();
    for (;;) { // trailing <<commands>>
        if (!code.ends_with(">>")) break;
        const std::size_t open = code.rfind("<<");
        if (open == std::string_view::npos) break;
        code = code.substr(0, open);
        while (!code.empty() && (code.back() == ' ' || code.back() == '\t')) code.remove_suffix(1);
    }
    if (const std::size_t arrow = code.rfind("->"); arrow != std::string_view::npos) {
        std::size_t at = arrow;
        while (at > 0 && (code[at - 1] == ' ' || code[at - 1] == '\t')) --at;
        return at;
    }
    return code.size();
}

} // namespace

std::string rename_dialogue_id(std::string_view screenplay, std::string_view from, std::string_view to, std::size_t* count) {
    if (count) *count = 0;
    std::string out(screenplay);
    if (from.empty() || screenplay.find(from) == std::string_view::npos) return out;
    auto d = parse_dialogue(screenplay);
    if (!d) return out;
    std::vector<std::uint32_t> lines; // 1-based lines whose line or choice has #id=from
    for (const auto& ins : d->program) { // every use, not only the first (dialogue_strings)
        if (ins.op == DialogueInstruction::Op::Line && dialogue_tag(ins.tags, "id") == from) lines.push_back(ins.line);
        if (ins.op == DialogueInstruction::Op::Choice)
            for (const auto& o : ins.options)
                if (dialogue_tag(o.tags, "id") == from) lines.push_back(o.line);
    }
    if (lines.empty()) return out;
    std::sort(lines.begin(), lines.end());
    const std::string tag = "#id=" + std::string(from);
    const std::string repl = "#id=" + std::string(to);
    std::string result;
    result.reserve(out.size() + lines.size() * (to.size() + 1));
    std::size_t start = 0;
    for (std::uint32_t n = 1; start <= out.size(); ++n) {
        std::size_t end = out.find('\n', start);
        if (end == std::string::npos) end = out.size();
        std::string_view ln(out.data() + start, end - start);
        if (std::binary_search(lines.begin(), lines.end(), n)) {
            // The tag is its own whitespace-separated token: "#id=a.b" never matches "#id=a.bc".
            for (std::size_t at = ln.find(tag); at != std::string_view::npos; at = ln.find(tag, at + 1)) {
                const bool before = at > 0 && (ln[at - 1] == ' ' || ln[at - 1] == '\t');
                const std::size_t after = at + tag.size();
                const bool ends = after == ln.size() || ln[after] == ' ' || ln[after] == '\t' || ln[after] == '\r';
                if (!before || !ends) continue;
                result.append(ln.substr(0, at)).append(repl);
                ln.remove_prefix(after);
                if (count) ++*count;
                break;
            }
        }
        result.append(ln);
        if (end == out.size()) break;
        result += '\n';
        start = end + 1;
    }
    return result;
}

Result<DialogueIdAssignment> assign_dialogue_ids(std::string_view screenplay, std::string_view prefix) {
    if (!valid_name(prefix)) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not an id prefix", prefix));
    auto d = parse_dialogue(screenplay);
    if (!d) return std::move(d).error();
    std::set<std::string, std::less<>> used;
    for (const DialogueString& s : dialogue_strings(*d)) used.insert(s.id);
    // A new key must not be a dotted prefix of a used one or the other way round: string tables nest.
    auto clashes = [&](const std::string& id) {
        for (const std::string& u : used)
            if (u == id || (u.size() > id.size() && u.starts_with(id) && u[id.size()] == '.') ||
                (id.size() > u.size() && id.starts_with(u) && id[u.size()] == '.'))
                return true;
        return false;
    };
    struct Need {
        std::uint32_t line;
        bool choice;
        std::string text, speaker, section;
    };
    std::vector<Need> needs;
    auto section_of = [&](std::size_t pc) {
        const DialogueSection* best = nullptr;
        for (const DialogueSection& sec : d->sections)
            if (sec.start <= pc && (!best || sec.start >= best->start)) best = &sec;
        return best ? best->name : std::string();
    };
    for (std::size_t pc = 0; pc < d->program.size(); ++pc) {
        const DialogueInstruction& ins = d->program[pc];
        if (ins.op == DialogueInstruction::Op::Line && dialogue_tag(ins.tags, "id").empty())
            needs.push_back({ins.line, false, ins.c, ins.a, section_of(pc)});
        if (ins.op == DialogueInstruction::Op::Choice)
            for (const DialogueOption& o : ins.options)
                if (!o.fallback && dialogue_tag(o.tags, "id").empty()) needs.push_back({o.line, true, o.text, {}, section_of(pc)});
    }
    std::ranges::stable_sort(needs, {}, &Need::line);
    // Split into lines, keeping each line's ending.
    std::vector<std::string> lines;
    for (std::size_t i = 0; i < screenplay.size();) {
        const std::size_t nl = screenplay.find('\n', i);
        const std::size_t end = nl == std::string_view::npos ? screenplay.size() : nl + 1;
        lines.emplace_back(screenplay.substr(i, end - i));
        i = end;
    }
    DialogueIdAssignment out;
    std::map<std::string, int, std::less<>> next;
    std::uint32_t last_line = 0;
    for (const Need& n : needs) {
        if (n.line == 0 || n.line > lines.size()) return make_error(ErrorCode::ParseError, std::format("line {} is out of range", n.line));
        if (n.line == last_line) continue; // one statement per source line
        last_line = n.line;
        const std::string base = n.section.empty() ? std::string(prefix) : std::format("{}.{}", prefix, n.section);
        std::string id;
        for (int& k = next[base];;) {
            id = std::format("{}.{}", base, ++k);
            if (!clashes(id)) break;
        }
        used.insert(id);
        std::string& l = lines[n.line - 1];
        std::string_view body = l;
        std::string ending;
        while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) {
            ending.insert(ending.begin(), body.back());
            body.remove_suffix(1);
        }
        const std::size_t at = id_insert_point(body, n.choice);
        std::string rest(body.substr(at));
        l = std::string(body.substr(0, at)) + " #id=" + id + rest + ending;
        out.added.push_back({id, n.text, n.speaker, n.line, n.choice});
    }
    for (const std::string& l : lines) out.text += l;
    // The edit must only have added ids: same strings, each new id on its line.
    auto check = parse_dialogue(out.text);
    if (!check) return make_error(ErrorCode::ParseError, std::format("adding ids broke the screenplay: {}", check.error().message));
    const std::vector<DialogueString> after = dialogue_strings(*check);
    for (const DialogueString& a : out.added) {
        const auto it = std::ranges::find(after, a.id, &DialogueString::id);
        if (it == after.end() || it->text != a.text || it->line != a.line)
            return make_error(ErrorCode::ParseError, std::format("line {}: could not add #id={} without changing the line", a.line, a.id));
    }
    return out;
}

// ---------------------------------------------------------------- runner

void DialogueRunner::set_dialogue(std::shared_ptr<const Dialogue> dialogue) {
    dialogue_ = std::move(dialogue);
    state_ = DialogueState::Idle;
    pc_ = 0;
    choices_.clear();
}

bool DialogueRunner::start(std::string_view section) {
    if (!dialogue_ || dialogue_->sections.empty()) return false;
    const DialogueSection* sec = section.empty() ? &dialogue_->sections.front() : dialogue_->section(section);
    if (!sec) return false;
    ++visits_[sec->name];
    choices_.clear();
    errors_.clear();
    enter(sec->start);
    return true;
}

void DialogueRunner::stop() {
    state_ = DialogueState::Ended;
    choices_.clear();
}

void DialogueRunner::enter(std::uint32_t pc) {
    pc_ = pc;
    run();
}

void DialogueRunner::advance() {
    if (state_ == DialogueState::Line) run();
}

bool DialogueRunner::choose(std::size_t index) {
    if (state_ != DialogueState::Choice || index >= choices_.size() || !dialogue_) return false;
    const DialogueOption& o = dialogue_->program[pc_].options[choices_[index].option];
    choices_.clear();
    if (take(o)) run();
    return true;
}

bool DialogueRunner::take(const DialogueOption& o) {
    if (o.once) vars_[o.once_key] = DialogueValue(true);
    exec_commands(o.commands_begin, o.commands_end);
    if (o.has_body) {
        pc_ = o.body_pc; // the content ends with a jump to the target or past the group
    } else if (o.target.empty()) {
        pc_ = o.after_pc;
    } else if (o.target_pc == kDialogueEnd) {
        state_ = DialogueState::Ended;
        return false;
    } else {
        ++visits_[o.target];
        pc_ = o.target_pc;
    }
    return true;
}

bool DialogueRunner::update(float dt) {
    if (state_ != DialogueState::Waiting) return false;
    wait_ -= dt;
    if (wait_ > 0.0f) return false;
    run();
    return true;
}

std::vector<std::string> DialogueRunner::take_events() {
    std::vector<std::string> out;
    out.swap(events_);
    return out;
}

void DialogueRunner::set_variable(std::string_view name, DialogueValue v) { vars_[std::string(name)] = std::move(v); }

DialogueValue DialogueRunner::variable(std::string_view name) const {
    if (auto it = vars_.find(name); it != vars_.end()) return it->second;
    return {};
}

bool DialogueRunner::visited(std::string_view section) const {
    auto it = visits_.find(section);
    return it != visits_.end() && it->second > 0;
}

DialogueValue DialogueRunner::eval(std::string_view expr, std::uint32_t line) {
    // Each distinct expression text is compiled once per runner (ADR-1197); failures are cached
    // too, so a broken condition reports its error on every evaluation without re-parsing.
    if (!expr_cache_) expr_cache_ = std::make_shared<DialogueExprCache>();
    auto it = expr_cache_->compiled.find(expr);
    if (it == expr_cache_->compiled.end()) {
        auto c = compile_expression(expr);
        DialogueExprCache::Entry e;
        if (c) e.expr = std::move(*c);
        else e.error = c.error().message;
        it = expr_cache_->compiled.emplace(std::string(expr), std::move(e)).first;
    }
    if (!it->second.expr) {
        errors_.push_back({line, it->second.error});
        return DialogueValue(false);
    }
    const std::function<bool(std::string_view)> seen = [this](std::string_view s) { return visited(s); };
    return Runner{vars_, resolve_, seen}.run(*it->second.expr);
}

std::string DialogueRunner::interpolate(std::string_view text, std::uint32_t line) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{') {
            const std::size_t e = text.find('}', i);
            if (e != std::string_view::npos) {
                out += dialogue_to_string(eval(text.substr(i + 1, e - i - 1), line));
                i = e;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::string DialogueRunner::localized(const std::vector<DialogueTag>& tags, const std::string& text, std::uint32_t line) {
    if (translate_)
        if (const std::string_view id = dialogue_tag(tags, "id"); !id.empty())
            if (auto tr = translate_(id); tr && !tr->empty()) return interpolate(*tr, line);
    return interpolate(text, line);
}

void DialogueRunner::exec_commands(std::uint32_t begin, std::uint32_t end) {
    for (std::uint32_t i = begin; i < end && i < dialogue_->option_commands.size(); ++i) {
        const DialogueInstruction& ins = dialogue_->option_commands[i];
        if (ins.op == Op::Event) {
            events_.push_back(ins.a);
        } else if (ins.op == Op::Set) {
            apply_set(ins);
        }
    }
}

void DialogueRunner::apply_set(const DialogueInstruction& ins) {
    DialogueValue v = eval(ins.c, ins.line);
    if (ins.b != "=") {
        const DialogueValue cur = variable(ins.a);
        if (ins.b == "+=" && (cur.is_string() || v.is_string())) {
            v = DialogueValue(dialogue_to_string(cur) + dialogue_to_string(v));
        } else {
            const double c = num(cur), r = num(v);
            if (ins.b == "+=") v = DialogueValue(c + r);
            else if (ins.b == "-=") v = DialogueValue(c - r);
            else if (ins.b == "*=") v = DialogueValue(c * r);
            else v = DialogueValue(r == 0.0 ? 0.0 : c / r);
        }
    }
    set_variable(ins.a, std::move(v));
}

void DialogueRunner::run() {
    if (!dialogue_) {
        state_ = DialogueState::Ended;
        return;
    }
    const auto& prog = dialogue_->program;
    for (std::uint32_t steps = 0; steps < kMaxSteps; ++steps) {
        if (pc_ >= prog.size()) {
            state_ = DialogueState::Ended;
            return;
        }
        const DialogueInstruction& ins = prog[pc_];
        switch (ins.op) {
        case Op::Line:
            line_.speaker = ins.a;
            line_.speaker_label = ins.a;
            if (translate_ && !ins.a.empty())
                if (auto label = translate_(dialogue_speaker_key(ins.a)); label && !label->empty()) line_.speaker_label = std::move(*label);
            line_.emotion = ins.b;
            line_.text = localized(ins.tags, ins.c, ins.line);
            line_.tags = ins.tags;
            line_.line = ins.line;
            state_ = DialogueState::Line;
            ++pc_;
            return;
        case Op::Choice: {
            choices_.clear();
            const auto available = [&](const DialogueOption& o) {
                if (o.once && dialogue_truthy(variable(o.once_key))) return false; // already picked (ADR-1237)
                return o.condition.empty() || dialogue_truthy(eval(o.condition, o.line));
            };
            for (std::uint32_t i = 0; i < ins.options.size(); ++i) {
                const DialogueOption& o = ins.options[i];
                if (o.fallback || !available(o)) continue;
                choices_.push_back({localized(o.tags, o.text, o.line), i});
            }
            if (choices_.empty()) {
                // Nothing to offer: the first available [fallback] is taken (ADR-1239), else the
                // conversation continues past the group.
                const DialogueOption* fallback = nullptr;
                for (const DialogueOption& o : ins.options)
                    if (o.fallback && available(o)) {
                        fallback = &o;
                        break;
                    }
                if (!fallback) pc_ = ins.options.empty() ? pc_ + 1 : ins.options.front().after_pc;
                else if (!take(*fallback)) return; // its target was END
                break;
            }
            state_ = DialogueState::Choice;
            return;
        }
        case Op::Jump:
            if (ins.target == kDialogueEnd) {
                state_ = DialogueState::Ended;
                return;
            }
            if (!ins.a.empty()) ++visits_[ins.a];
            pc_ = ins.target;
            break;
        case Op::JumpIfNot:
            pc_ = dialogue_truthy(eval(ins.a, ins.line)) ? pc_ + 1 : ins.target;
            break;
        case Op::Set:
        case Op::Event:
            if (ins.op == Op::Event) events_.push_back(ins.a);
            else apply_set(ins);
            ++pc_;
            break;
        case Op::Wait:
            ++pc_;
            if (ins.seconds <= 0.0f) break;
            wait_ = ins.seconds;
            state_ = DialogueState::Waiting;
            return;
        case Op::End:
            state_ = DialogueState::Ended;
            return;
        }
    }
    errors_.push_back({prog[std::min<std::size_t>(pc_, prog.size() - 1)].line, "dialogue ran too long without a line (endless loop?)"});
    state_ = DialogueState::Ended;
}

} // namespace gamut::gameplay
