// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/cvar.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>

namespace gamut::cvar {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parse_bool(std::string_view t, bool& out) {
    const std::string l = lower(t);
    if (l == "1" || l == "true" || l == "on" || l == "yes") return out = true, true;
    if (l == "0" || l == "false" || l == "off" || l == "no") return out = false, true;
    return false;
}

bool parse_number(std::string_view t, double& out) {
    if (t.empty()) return false;
    const char* b = t.data();
    const char* e = b + t.size();
    if (*b == '+') ++b;
    const auto r = gamut::from_chars_double(b, e, out);
    return r.ec == std::errc{} && r.ptr == e && std::isfinite(out);
}

std::string format_number(double v, Type t) {
    if (t == Type::Int) return std::to_string(static_cast<std::int64_t>(v));
    std::string s = std::format("{}", v);
    return s;
}

// Splits on ';' outside double quotes.
std::vector<std::string_view> split_commands(std::string_view line) {
    std::vector<std::string_view> out;
    bool quoted = false;
    std::size_t start = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            ++i;
            continue;
        }
        if (line[i] == '"') quoted = !quoted;
        if (line[i] == ';' && !quoted) {
            out.push_back(line.substr(start, i - start));
            start = i + 1;
        }
    }
    out.push_back(line.substr(start));
    return out;
}

constexpr std::string_view kBuiltins[] = {"find", "help", "reset", "toggle"};

} // namespace

const char* type_name(Type t) noexcept {
    switch (t) {
    case Type::Bool:
        return "bool";
    case Type::Int:
        return "int";
    case Type::Float:
        return "float";
    case Type::String:
        return "string";
    }
    return "";
}

std::string Var::to_string() const {
    switch (type_) {
    case Type::Bool:
        return number_ != 0.0 ? "true" : "false";
    case Type::Int:
    case Type::Float:
        return format_number(number_, type_);
    case Type::String:
        return text_;
    }
    return {};
}

std::string Var::default_string() const {
    switch (type_) {
    case Type::Bool:
        return default_number_ != 0.0 ? "true" : "false";
    case Type::Int:
    case Type::Float:
        return format_number(default_number_, type_);
    case Type::String:
        return default_text_;
    }
    return {};
}

std::vector<std::string> split_words(std::string_view line) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false, any = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\' && i + 1 < line.size() && (line[i + 1] == '"' || line[i + 1] == '\\')) {
            cur += line[++i];
            any = true;
        } else if (c == '"') {
            quoted = !quoted;
            any = true;
        } else if (!quoted && std::isspace(static_cast<unsigned char>(c))) {
            if (any) out.push_back(std::move(cur));
            cur.clear();
            any = false;
        } else {
            cur += c;
            any = true;
        }
    }
    if (any) out.push_back(std::move(cur));
    return out;
}

Result<Var*> Registry::add(std::string name, Type type, std::string help, std::uint32_t flags) {
    if (name.empty() || name.find_first_of(" \t\";") != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, std::format("bad console variable name '{}'", name));
    if (commands_.contains(name) || std::find(std::begin(kBuiltins), std::end(kBuiltins), name) != std::end(kBuiltins))
        return make_error(ErrorCode::AlreadyExists, std::format("'{}' is already a command", name));
    if (auto it = vars_.find(name); it != vars_.end()) {
        if (it->second->type_ != type)
            return make_error(ErrorCode::InvalidArgument,
                              std::format("'{}' is already a {} variable", name, type_name(it->second->type_)));
        return it->second.get();
    }
    auto v = std::make_unique<Var>();
    v->name_ = name;
    v->help_ = std::move(help);
    v->type_ = type;
    v->flags_ = flags;
    Var* raw = v.get();
    vars_.emplace(std::move(name), std::move(v));
    return raw;
}

Result<Var*> Registry::add_bool(std::string name, bool value, std::string help, std::uint32_t flags) {
    const bool fresh = !find(name);
    auto added = add(std::move(name), Type::Bool, std::move(help), flags);
    if (!added) return std::move(added).error();
    Var* v = added.value();
    if (fresh) {
        v->number_ = v->default_number_ = value ? 1.0 : 0.0;
        apply_pending(*v);
    }
    return v;
}

Result<Var*> Registry::add_int(std::string name, std::int64_t value, std::string help, std::int64_t min, std::int64_t max,
                               std::uint32_t flags) {
    const bool fresh = !find(name);
    auto added = add(std::move(name), Type::Int, std::move(help), flags);
    if (!added) return std::move(added).error();
    Var* v = added.value();
    if (fresh) {
        v->min_ = static_cast<double>(min);
        v->max_ = static_cast<double>(std::max(min, max));
        v->number_ = v->default_number_ = std::clamp(static_cast<double>(value), v->min_, v->max_);
        apply_pending(*v);
    }
    return v;
}

Result<Var*> Registry::add_float(std::string name, double value, std::string help, double min, double max,
                                 std::uint32_t flags) {
    const bool fresh = !find(name);
    auto added = add(std::move(name), Type::Float, std::move(help), flags);
    if (!added) return std::move(added).error();
    Var* v = added.value();
    if (fresh) {
        v->min_ = min;
        v->max_ = std::max(min, max);
        v->number_ = v->default_number_ = std::clamp(value, v->min_, v->max_);
        apply_pending(*v);
    }
    return v;
}

Result<Var*> Registry::add_string(std::string name, std::string value, std::string help, std::vector<std::string> choices,
                                  std::uint32_t flags) {
    const bool fresh = !find(name);
    auto added = add(std::move(name), Type::String, std::move(help), flags);
    if (!added) return std::move(added).error();
    Var* v = added.value();
    if (fresh) {
        v->choices_ = std::move(choices);
        v->text_ = v->default_text_ = std::move(value);
        apply_pending(*v);
    }
    return v;
}

Status Registry::add_command(std::string name, std::string help, Command fn) {
    if (name.empty() || name.find_first_of(" \t\";") != std::string::npos || !fn)
        return make_error(ErrorCode::InvalidArgument, std::format("bad console command '{}'", name));
    if (vars_.contains(name) || std::find(std::begin(kBuiltins), std::end(kBuiltins), name) != std::end(kBuiltins))
        return make_error(ErrorCode::AlreadyExists, std::format("'{}' is already taken", name));
    commands_[std::move(name)] = Cmd{std::move(help), std::move(fn)};
    return {};
}

void Registry::apply_pending(Var& v) {
    const auto it = pending_.find(v.name());
    if (it == pending_.end()) return;
    const std::string value = std::move(it->second);
    pending_.erase(it);
    (void)set(v.name(), value); // an invalid value leaves the default, as a bad console line would
}

std::vector<std::string> Registry::pending() const {
    std::vector<std::string> names;
    for (const auto& [name, value] : pending_) names.push_back(name);
    return names;
}

void Registry::remove(std::string_view name) {
    if (auto it = vars_.find(name); it != vars_.end()) vars_.erase(it);
    if (auto it = commands_.find(name); it != commands_.end()) commands_.erase(it);
}

Var* Registry::find(std::string_view name) {
    const auto it = vars_.find(name);
    return it == vars_.end() ? nullptr : it->second.get();
}

const Var* Registry::find(std::string_view name) const {
    const auto it = vars_.find(name);
    return it == vars_.end() ? nullptr : it->second.get();
}

bool Registry::has_command(std::string_view name) const { return commands_.contains(name); }

bool Registry::on_change(std::string_view name, std::function<void(const Var&)> fn) {
    Var* v = find(name);
    if (!v || !fn) return false;
    v->on_change_.push_back(std::move(fn));
    return true;
}

Status Registry::set(std::string_view name, std::string_view text, bool force) {
    Var* v = find(name);
    if (!v) return make_error(ErrorCode::NotFound, std::format("unknown console variable '{}'", name));
    if ((v->flags_ & ReadOnly) && !force)
        return make_error(ErrorCode::Unsupported, std::format("'{}' is read-only", name));
    double number = v->number_;
    std::string str = v->text_;
    switch (v->type_) {
    case Type::Bool: {
        bool b = false;
        if (!parse_bool(text, b))
            return make_error(ErrorCode::InvalidArgument, std::format("'{}' takes true or false, not '{}'", name, text));
        number = b ? 1.0 : 0.0;
        break;
    }
    case Type::Int:
    case Type::Float: {
        double d = 0;
        if (!parse_number(text, d))
            return make_error(ErrorCode::InvalidArgument, std::format("'{}' takes a number, not '{}'", name, text));
        if (v->type_ == Type::Int) d = std::round(d);
        number = std::clamp(d, v->min_, v->max_);
        break;
    }
    case Type::String:
        str = std::string(text);
        if (!v->choices_.empty()) {
            const std::string l = lower(text);
            const auto it = std::find_if(v->choices_.begin(), v->choices_.end(), [&](const std::string& c) { return lower(c) == l; });
            if (it == v->choices_.end()) {
                std::string opts;
                for (const auto& c : v->choices_) opts += (opts.empty() ? "" : ", ") + c;
                return make_error(ErrorCode::InvalidArgument, std::format("'{}' takes one of: {}", name, opts));
            }
            str = *it;
        }
        break;
    }
    const bool changed = number != v->number_ || str != v->text_;
    v->number_ = number;
    v->text_ = std::move(str);
    if (changed) {
        const auto callbacks = v->on_change_; // a callback may register another
        for (const auto& fn : callbacks) fn(*v);
    }
    return {};
}

Status Registry::reset(std::string_view name) {
    Var* v = find(name);
    if (!v) return make_error(ErrorCode::NotFound, std::format("unknown console variable '{}'", name));
    return set(name, v->default_string(), true);
}

Result<std::string> Registry::run_one(std::span<const std::string> words) {
    if (words.empty()) return std::string{};
    const std::string& head = words[0];
    const std::span<const std::string> args = words.subspan(1);
    if (head == "help" || head == "find") {
        const std::string needle = args.empty() ? std::string{} : lower(args[0]);
        std::string out;
        for (const auto& [n, h] : list()) {
            const bool hit = head == "help" ? n.starts_with(needle) : (lower(n).find(needle) != std::string::npos ||
                                                                        lower(h).find(needle) != std::string::npos);
            if (!hit) continue;
            if (const Var* v = find(n)) out += std::format("{} = {}  ({}) {}\n", n, v->to_string(), type_name(v->type_), h);
            else out += std::format("{}  {}\n", n, h);
        }
        if (out.empty()) return std::format("nothing matches '{}'", needle);
        if (head == "help" && args.empty())
            out = "Type a variable name to see it, 'name value' to set it, 'reset name', 'toggle name', 'find text'.\n" + out;
        out.pop_back();
        return out;
    }
    if (head == "reset" || head == "toggle") {
        if (args.empty()) return make_error(ErrorCode::InvalidArgument, std::format("usage: {} <variable>", head));
        Var* v = find(args[0]);
        if (!v) return make_error(ErrorCode::NotFound, std::format("unknown console variable '{}'", args[0]));
        if (head == "reset") {
            GAMUT_TRY_STATUS(reset(args[0]));
        } else {
            if (v->type_ != Type::Bool) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not true/false", args[0]));
            GAMUT_TRY_STATUS(set(args[0], v->get_bool() ? "false" : "true"));
        }
        return std::format("{} = {}", v->name_, v->to_string());
    }
    if (auto it = commands_.find(head); it != commands_.end()) {
        const Command fn = it->second.fn; // the command may remove itself
        return fn(args);
    }
    if (Var* v = find(head)) {
        if (args.empty())
            return std::format("{} = {}  (default {}{}) {}", v->name_, v->to_string(), v->default_string(),
                               (v->flags_ & ReadOnly) ? ", read-only" : "", v->help_);
        std::string value = args[0];
        for (std::size_t i = 1; i < args.size(); ++i) value += " " + args[i]; // strings may hold spaces
        GAMUT_TRY_STATUS(set(head, value));
        return std::format("{} = {}", v->name_, v->to_string());
    }
    std::string hint;
    const auto close = complete(head.substr(0, std::min<std::size_t>(head.size(), 3)));
    if (!close.empty()) hint = std::format(" (did you mean {}?)", close.front());
    return make_error(ErrorCode::NotFound, std::format("unknown command or variable '{}'{}", head, hint));
}

Result<std::string> Registry::execute(std::string_view line) {
    std::string out;
    for (const std::string_view part : split_commands(line)) {
        const std::vector<std::string> words = split_words(part);
        if (words.empty()) continue;
        auto ran = run_one(words);
        if (!ran) return std::move(ran).error();
        const std::string& r = ran.value();
        if (!r.empty()) out += (out.empty() ? "" : "\n") + r;
    }
    return out;
}

std::vector<std::string> Registry::complete(std::string_view prefix) const {
    std::vector<std::string> out;
    for (const auto& [n, v] : vars_)
        if (n.starts_with(prefix)) out.push_back(n);
    for (const auto& [n, c] : commands_)
        if (n.starts_with(prefix)) out.push_back(n);
    for (const std::string_view b : kBuiltins)
        if (b.starts_with(prefix)) out.emplace_back(b);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::pair<std::string, std::string>> Registry::list() const {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [n, v] : vars_) out.emplace_back(n, v->help_);
    for (const auto& [n, c] : commands_) out.emplace_back(n, c.help);
    std::sort(out.begin(), out.end());
    return out;
}

json::Value Registry::save_saved() const {
    json::Value o = json::Value::object();
    for (const auto& [n, v] : vars_)
        if ((v->flags_ & Saved) && !v->is_default()) o.set(n, v->to_string());
    return o;
}

std::vector<std::string> Registry::load(const json::Value& values) {
    std::vector<std::string> problems;
    if (!values.is_object()) return problems;
    for (const auto& [n, val] : values.as_object()) {
        const Var* v = find(n);
        if (!v || !(v->flags_ & Saved)) {
            problems.push_back(std::format("'{}' is not a saved console variable", n));
            continue;
        }
        std::string text = val.is_string() ? val.as_string_or("") : val.is_bool() ? (val.as_bool() ? "true" : "false")
                                                                                    : std::format("{}", val.as_float());
        if (auto st = set(n, text, true); !st.ok()) problems.push_back(st.error().message);
    }
    return problems;
}

std::vector<std::string> Registry::apply_args(std::span<const std::string> args) {
    std::vector<std::string> problems;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] != "+set") continue;
        if (i + 2 >= args.size()) {
            problems.push_back("+set needs a name and a value");
            break;
        }
        const std::string& name = args[i + 1];
        const std::string& value = args[i + 2];
        i += 2;
        if (!find(name) && !has_command(name) && !name.empty() && name.find_first_of(" \t\";") == std::string::npos) {
            // Kept until something registers the name (game scripts declare theirs after launch).
            pending_[name] = value;
            continue;
        }
        if (auto st = set(name, value); !st.ok()) problems.push_back(st.error().message);
    }
    return problems;
}

Registry& global() {
    static Registry r;
    return r;
}

} // namespace gamut::cvar
