// SPDX-License-Identifier: Apache-2.0
// Blackboard values and behaviour tree parsing/validation.
#include "gamut/ai/ai.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace gamut::ai {

// ---- values -----------------------------------------------------------------------------------

Value value_from_json(const json::Value& v) {
    switch (v.type()) {
    case json::Type::Bool: return v.as_bool();
    case json::Type::Number: return v.as_number();
    case json::Type::String: return v.as_string();
    case json::Type::Array:
        if (v.size() == 3 && v[0].is_number() && v[1].is_number() && v[2].is_number())
            return math::Vec3{v[0].as_float(), v[1].as_float(), v[2].as_float()};
        return {};
    default: return {};
    }
}

std::string to_string(const Value& v) {
    struct Visitor {
        std::string operator()(std::monostate) const { return "nil"; }
        std::string operator()(bool b) const { return b ? "true" : "false"; }
        std::string operator()(double d) const { return std::format("{:g}", d); }
        std::string operator()(math::Vec3 p) const { return std::format("({:.2f}, {:.2f}, {:.2f})", p.x, p.y, p.z); }
        std::string operator()(Entity e) const {
            return e.is_null() ? std::string("entity(null)") : std::format("entity({}:{})", e.index, e.generation);
        }
        std::string operator()(const std::string& s) const { return s; }
    };
    return std::visit(Visitor{}, v);
}

bool truthy(const Value& v) noexcept {
    if (std::holds_alternative<std::monostate>(v)) return false;
    if (const bool* b = std::get_if<bool>(&v)) return *b;
    if (const double* d = std::get_if<double>(&v)) return *d != 0.0;
    if (const std::string* s = std::get_if<std::string>(&v)) return !s->empty();
    if (const Entity* e = std::get_if<Entity>(&v)) return !e->is_null();
    return true;
}

// ---- blackboard -------------------------------------------------------------------------------

namespace {
auto lower(std::vector<std::pair<std::string, Value>>& v, std::string_view key) {
    return std::lower_bound(v.begin(), v.end(), key, [](const auto& p, std::string_view k) { return p.first < k; });
}
auto lower(const std::vector<std::pair<std::string, Value>>& v, std::string_view key) {
    return std::lower_bound(v.begin(), v.end(), key, [](const auto& p, std::string_view k) { return p.first < k; });
}
} // namespace

void Blackboard::set(std::string_view key, Value value) {
    auto it = lower(entries_, key);
    const auto at = static_cast<std::size_t>(it - entries_.begin());
    changed_.resize(entries_.size(), clock_);
    if (it != entries_.end() && it->first == key) {
        if (it->second == value) return;
        it->second = std::move(value);
        changed_[at] = clock_;
    } else {
        entries_.insert(it, {std::string(key), std::move(value)});
        changed_.insert(changed_.begin() + static_cast<std::ptrdiff_t>(at), clock_);
    }
    ++revision_;
}

std::optional<double> Blackboard::changed_at(std::string_view key) const noexcept {
    const auto it = lower(entries_, key);
    if (it == entries_.end() || it->first != key) return std::nullopt;
    const auto at = static_cast<std::size_t>(it - entries_.begin());
    return at < changed_.size() ? changed_[at] : 0.0;
}

bool Blackboard::erase(std::string_view key) {
    auto it = lower(entries_, key);
    if (it == entries_.end() || it->first != key) return false;
    if (const auto at = static_cast<std::size_t>(it - entries_.begin()); at < changed_.size())
        changed_.erase(changed_.begin() + static_cast<std::ptrdiff_t>(at));
    entries_.erase(it);
    ++revision_;
    return true;
}

const Value* Blackboard::find(std::string_view key) const noexcept {
    auto it = lower(entries_, key);
    return it != entries_.end() && it->first == key ? &it->second : nullptr;
}

double Blackboard::number(std::string_view key, double fallback) const noexcept {
    const Value* v = find(key);
    if (!v) return fallback;
    if (const double* d = std::get_if<double>(v)) return *d;
    if (const bool* b = std::get_if<bool>(v)) return *b ? 1.0 : 0.0;
    return fallback;
}

bool Blackboard::boolean(std::string_view key, bool fallback) const noexcept {
    const Value* v = find(key);
    return v ? truthy(*v) : fallback;
}

std::optional<math::Vec3> Blackboard::vec3(std::string_view key) const noexcept {
    const Value* v = find(key);
    if (const math::Vec3* p = v ? std::get_if<math::Vec3>(v) : nullptr) return *p;
    return std::nullopt;
}

Entity Blackboard::entity(std::string_view key) const noexcept {
    const Value* v = find(key);
    if (const Entity* e = v ? std::get_if<Entity>(v) : nullptr) return *e;
    return {};
}

void Blackboard::clear() {
    if (entries_.empty()) return;
    entries_.clear();
    changed_.clear();
    ++revision_;
}

// ---- names ------------------------------------------------------------------------------------

std::string_view status_name(NodeStatus s) noexcept {
    switch (s) {
    case NodeStatus::Idle: return "idle";
    case NodeStatus::Running: return "running";
    case NodeStatus::Success: return "success";
    case NodeStatus::Failure: return "failure";
    }
    return "?";
}

namespace {
struct TypeName {
    NodeType type;
    std::string_view name;
};
constexpr TypeName kTypes[] = {
    {NodeType::Sequence, "sequence"},   {NodeType::Selector, "selector"},     {NodeType::Parallel, "parallel"},
    {NodeType::Inverter, "inverter"},   {NodeType::Succeeder, "succeeder"},   {NodeType::Failer, "failer"},
    {NodeType::Repeat, "repeat"},       {NodeType::Cooldown, "cooldown"},     {NodeType::Timeout, "timeout"},
    {NodeType::Guard, "guard"},         {NodeType::Wait, "wait"},             {NodeType::Check, "check"},
    {NodeType::Set, "set"},             {NodeType::Clear, "clear"},           {NodeType::MoveTo, "move_to"},
    {NodeType::RandomPoint, "random_point"}, {NodeType::Action, "action"},   {NodeType::Succeed, "succeed"},
    {NodeType::Fail, "fail"},           {NodeType::Log, "log"},             {NodeType::Query, "query"},
    {NodeType::Utility, "utility"},     {NodeType::ReserveObject, "reserve_object"},
    {NodeType::ReleaseObject, "release_object"},
};

struct CurveName {
    ResponseCurve curve;
    std::string_view name;
};
constexpr CurveName kCurves[] = {
    {ResponseCurve::Linear, "linear"}, {ResponseCurve::Power, "power"},
    {ResponseCurve::Logistic, "logistic"}, {ResponseCurve::Step, "step"},
    {ResponseCurve::Points, "points"},
};

float finite_nonneg(const json::Value* v, float fallback);

float finite_or(const json::Value* v, float fallback) {
    if (!v || !v->is_number()) return fallback;
    const float f = v->as_float();
    return std::isfinite(f) ? f : fallback;
}

// The optional "utility" object on a child of a utility composite.
Status parse_utility(const json::Value& v, Node& n, const std::string& path) {
    const json::Value* u = v.find("utility");
    if (!u) return {};
    if (!u->is_object()) return make_error(ErrorCode::ParseError, path + ": \"utility\" must be an object");
    n.utility_weight = finite_nonneg(u->find("weight"), 1.0f);
    const json::Value* list = u->find("considerations");
    if (!list) return {};
    if (!list->is_array()) return make_error(ErrorCode::ParseError, path + ": \"considerations\" must be an array");
    if (list->size() > 32) return make_error(ErrorCode::LimitExceeded, path + ": more than 32 considerations");
    for (std::size_t i = 0; i < list->size(); ++i) {
        const json::Value& c = (*list)[i];
        const std::string at = std::format("{}/considerations/{}", path, i);
        if (!c.is_object()) return make_error(ErrorCode::ParseError, at + ": a consideration must be an object");
        Consideration k;
        k.key = c["key"].as_string_or("");
        if (k.key.empty()) return make_error(ErrorCode::ParseError, at + ": needs a \"key\"");
        const std::string input = c["input"].as_string_or("value");
        if (input == "value") k.input = ConsiderationInput::Value;
        else if (input == "distance") k.input = ConsiderationInput::Distance;
        else if (input == "attribute") k.input = ConsiderationInput::Attribute;
        else if (input == "tag") k.input = ConsiderationInput::Tag;
        else if (input == "angle") k.input = ConsiderationInput::Angle;
        else if (input == "time_since") k.input = ConsiderationInput::TimeSince;
        else return make_error(ErrorCode::ParseError, at + ": unknown input \"" + input + "\" (value, distance, attribute, tag, angle or time_since)");
        const std::string curve = c["curve"].as_string_or("linear");
        const auto rc = response_curve_from_name(curve);
        if (!rc) return make_error(ErrorCode::ParseError, at + ": unknown curve \"" + curve + "\" (linear, power, logistic, step or points)");
        k.curve = *rc;
        if (k.curve == ResponseCurve::Points) {
            const json::Value* pts = c.find("points");
            if (!pts || !pts->is_array() || pts->size() < 2 || pts->size() > kMaxCurvePoints)
                return make_error(ErrorCode::ParseError, std::format("{}: a points curve needs \"points\": 2 to {} [x, y] pairs", at, kMaxCurvePoints));
            for (std::size_t p = 0; p < pts->size(); ++p) {
                const json::Value& xy = (*pts)[p];
                if (!xy.is_array() || xy.size() != 2 || !xy[0].is_number() || !xy[1].is_number() ||
                    !std::isfinite(xy[0].as_float()) || !std::isfinite(xy[1].as_float())) // as floats (ADR-1318)
                    return make_error(ErrorCode::ParseError, std::format("{}/points/{}: must be [x, y] numbers", at, p));
                k.points.push_back({static_cast<float>(xy[0].as_number()), static_cast<float>(xy[1].as_number())});
            }
            tidy_curve_points(k.points);
            k.smooth = c["smooth"].as_bool(false);
        }
        k.min = finite_or(c.find("min"), 0.0f);
        k.max = finite_or(c.find("max"), 1.0f);
        if (k.max == k.min) return make_error(ErrorCode::ParseError, at + ": \"min\" and \"max\" must differ");
        k.exponent = finite_nonneg(c.find("exponent"), 2.0f);
        k.steepness = finite_or(c.find("steepness"), 10.0f);
        k.midpoint = finite_or(c.find("midpoint"), 0.5f);
        k.invert = c["invert"].as_bool(false);
        n.considerations.push_back(std::move(k));
    }
    return {};
}

struct OpName {
    CompareOp op;
    std::string_view name;
};
constexpr OpName kOps[] = {
    {CompareOp::IsSet, "set"},     {CompareOp::NotSet, "unset"},      {CompareOp::Equal, "=="},
    {CompareOp::NotEqual, "!="},   {CompareOp::Less, "<"},            {CompareOp::LessEqual, "<="},
    {CompareOp::Greater, ">"},     {CompareOp::GreaterEqual, ">="},   {CompareOp::True, "true"},
    {CompareOp::False, "false"},
};

using Arity = NodeArity;
Arity arity(NodeType t) { return node_arity(t); }

float finite_nonneg(const json::Value* v, float fallback) {
    if (!v || !v->is_number()) return fallback;
    const float f = v->as_float();
    return std::isfinite(f) ? std::max(f, 0.0f) : fallback;
}

struct Parser {
    std::vector<Node>& nodes;

    Result<std::uint32_t> node(const json::Value& v, std::uint32_t depth, const std::string& path) {
        if (!v.is_object()) return make_error(ErrorCode::ParseError, path + ": a node must be an object");
        if (nodes.size() >= BehaviorTree::kMaxNodes)
            return make_error(ErrorCode::LimitExceeded, std::format("more than {} nodes", BehaviorTree::kMaxNodes));
        const json::Value* type = v.find("type");
        if (!type || !type->is_string()) return make_error(ErrorCode::ParseError, path + ": missing \"type\"");
        const auto* t = std::find_if(std::begin(kTypes), std::end(kTypes), [&](const TypeName& n) { return n.name == type->as_string(); });
        if (t == std::end(kTypes)) return make_error(ErrorCode::ParseError, path + ": unknown node type \"" + type->as_string() + "\"");
        const auto index = static_cast<std::uint32_t>(nodes.size());
        {
            Node n;
            n.type = t->type;
            n.depth = depth;
            n.name = v["name"].as_string_or("");
            n.key = v["key"].as_string_or("");
            n.action = v["action"].as_string_or(v["message"].as_string_or(""));
            n.reactive = v["reactive"].as_bool(false);
            n.seconds = finite_nonneg(v.find("seconds"), 0.0f);
            n.deviation = finite_nonneg(v.find("deviation"), 0.0f);
            n.acceptance = finite_nonneg(v.find("acceptance"), 0.5f);
            n.speed = finite_nonneg(v.find("speed"), 3.5f);
            n.radius = finite_nonneg(v.find("radius"), 8.0f);
            n.count = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["count"].as_int(0), 0, 1 << 30));
            n.threshold = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["threshold"].as_int(0), 0, 1 << 30));
            if (const json::Value* val = v.find("value")) n.value = value_from_json(*val);
            if (const json::Value* op = v.find("op")) {
                if (!op->is_string()) return make_error(ErrorCode::ParseError, path + ": \"op\" must be a string");
                const auto* o = std::find_if(std::begin(kOps), std::end(kOps), [&](const OpName& x) { return x.name == op->as_string(); });
                if (o == std::end(kOps)) return make_error(ErrorCode::ParseError, path + ": unknown op \"" + op->as_string() + "\"");
                n.op = o->op;
            } else if (n.type == NodeType::Check || n.type == NodeType::Guard) {
                // A value means equality, no value means "is set".
                n.op = v.find("value") ? CompareOp::Equal : CompareOp::IsSet;
            }
            if (n.type == NodeType::ReserveObject) n.activity = v["activity"].as_string_or("");
            if (n.type == NodeType::Utility) n.momentum = finite_nonneg(v.find("momentum"), 0.1f);
            if (auto u = parse_utility(v, n, path); !u) return std::move(u).error();
            if (n.type == NodeType::Query) {
                auto q = query_from_json(v, path);
                if (!q) return std::move(q).error();
                n.query = std::move(*q);
            }
            nodes.push_back(std::move(n));
        }
        const NodeType nt = t->type;
        const bool needs_key = nt == NodeType::Check || nt == NodeType::Guard || nt == NodeType::Set || nt == NodeType::Clear ||
                               nt == NodeType::MoveTo || nt == NodeType::RandomPoint || nt == NodeType::Query ||
                               nt == NodeType::ReserveObject;
        if (needs_key && nodes[index].key.empty()) return make_error(ErrorCode::ParseError, path + ": \"" + std::string(t->name) + "\" needs a \"key\"");
        if (nt == NodeType::Action && nodes[index].action.empty())
            return make_error(ErrorCode::ParseError, path + ": \"action\" needs an \"action\" name");
        if (nt == NodeType::ReserveObject && nodes[index].activity.empty())
            return make_error(ErrorCode::ParseError, path + ": \"reserve_object\" needs an \"activity\"");
        if (nt == NodeType::Set && std::holds_alternative<std::monostate>(nodes[index].value))
            return make_error(ErrorCode::ParseError, path + ": \"set\" needs a \"value\" (number, bool, string or [x, y, z])");

        std::vector<const json::Value*> kids;
        if (const json::Value* c = v.find("children")) {
            if (!c->is_array()) return make_error(ErrorCode::ParseError, path + ": \"children\" must be an array");
            for (const auto& k : c->as_array()) kids.push_back(&k);
        }
        if (const json::Value* c = v.find("child")) kids.push_back(c);
        const Arity a = arity(nt);
        if (a == Arity::Leaf && !kids.empty()) return make_error(ErrorCode::ParseError, path + ": \"" + std::string(t->name) + "\" takes no children");
        if (a == Arity::One && kids.size() != 1) return make_error(ErrorCode::ParseError, path + ": \"" + std::string(t->name) + "\" needs exactly one child");
        if (a == Arity::Many && kids.empty()) return make_error(ErrorCode::ParseError, path + ": \"" + std::string(t->name) + "\" needs children");
        std::vector<std::uint32_t> children;
        for (std::size_t i = 0; i < kids.size(); ++i) {
            auto c = node(*kids[i], depth + 1, std::format("{}/{}", path, i));
            if (!c) return std::move(c).error();
            children.push_back(*c);
        }
        nodes[index].children = std::move(children);
        if (nt == NodeType::Parallel && nodes[index].threshold > nodes[index].children.size())
            nodes[index].threshold = static_cast<std::uint32_t>(nodes[index].children.size());
        return index;
    }
};
} // namespace

NodeArity node_arity(NodeType t) noexcept {
    switch (t) {
    case NodeType::Sequence:
    case NodeType::Selector:
    case NodeType::Parallel:
    case NodeType::Utility: return NodeArity::Many;
    case NodeType::Inverter:
    case NodeType::Succeeder:
    case NodeType::Failer:
    case NodeType::Repeat:
    case NodeType::Cooldown:
    case NodeType::Timeout:
    case NodeType::Guard: return NodeArity::One;
    default: return NodeArity::Leaf;
    }
}

std::optional<NodeType> node_type_from_name(std::string_view name) noexcept {
    for (const auto& n : kTypes)
        if (n.name == name) return n.type;
    return std::nullopt;
}

std::string_view response_curve_name(ResponseCurve c) noexcept {
    for (const auto& n : kCurves)
        if (n.curve == c) return n.name;
    return "?";
}

std::optional<ResponseCurve> response_curve_from_name(std::string_view name) noexcept {
    for (const auto& n : kCurves)
        if (n.name == name) return n.curve;
    return std::nullopt;
}

std::string_view consideration_input_name(ConsiderationInput i) noexcept {
    switch (i) {
    case ConsiderationInput::Distance: return "distance";
    case ConsiderationInput::Attribute: return "attribute";
    case ConsiderationInput::Tag: return "tag";
    case ConsiderationInput::Angle: return "angle";
    case ConsiderationInput::TimeSince: return "time_since";
    case ConsiderationInput::Value: break;
    }
    return "value";
}

namespace {

// Slope of the segment from point i to i + 1 (0 for a jump, where the x values are equal).
double secant(const std::vector<std::array<float, 2>>& p, std::size_t i) noexcept {
    const double h = static_cast<double>(p[i + 1][0]) - p[i][0];
    return h > 1e-9 ? (static_cast<double>(p[i + 1][1]) - p[i][1]) / h : 0.0;
}

// Tangent at point i (Steffen, "A simple method for monotonic interpolation in one dimension",
// A&A 239, 1990): the harmonic-style blend of the two neighbouring secants, limited so the cubic
// on either side stays between its two points. At the ends and next to a jump the one usable
// secant is used, which keeps that segment within its points as well.
double steffen_tangent(const std::vector<std::array<float, 2>>& p, std::size_t i) noexcept {
    const std::size_t n = p.size();
    const bool left = i > 0 && static_cast<double>(p[i][0]) - p[i - 1][0] > 1e-9;
    const bool right = i + 1 < n && static_cast<double>(p[i + 1][0]) - p[i][0] > 1e-9;
    if (!left && !right) return 0.0;
    if (!left) return secant(p, i);
    if (!right) return secant(p, i - 1);
    const double h0 = static_cast<double>(p[i][0]) - p[i - 1][0], h1 = static_cast<double>(p[i + 1][0]) - p[i][0];
    const double s0 = secant(p, i - 1), s1 = secant(p, i);
    if (s0 * s1 <= 0.0) return 0.0; // a peak, a valley or a flat side: level out
    const double blend = (s0 * h1 + s1 * h0) / (h0 + h1);
    const double sign = s0 > 0 ? 1.0 : -1.0;
    return sign * std::min({std::fabs(s0), std::fabs(s1), 0.5 * std::fabs(blend)}) * 2.0;
}

} // namespace

double curve_points_value(const std::vector<std::array<float, 2>>& p, bool smooth, double x) noexcept {
    if (p.size() < 2) return x;
    if (x <= p.front()[0]) return p.front()[1];
    for (std::size_t i = 1; i < p.size(); ++i) {
        if (x > p[i][0]) continue;
        const double x0 = p[i - 1][0], x1 = p[i][0], y0 = p[i - 1][1], y1 = p[i][1];
        const double h = x1 - x0;
        if (!(h > 1e-9)) return y1;
        const double t = (x - x0) / h;
        if (!smooth) return y0 + (y1 - y0) * t;
        // Cubic Hermite with Steffen tangents.
        const double m0 = steffen_tangent(p, i - 1) * h, m1 = steffen_tangent(p, i) * h;
        const double t2 = t * t, t3 = t2 * t;
        return (2 * t3 - 3 * t2 + 1) * y0 + (t3 - 2 * t2 + t) * m0 + (-2 * t3 + 3 * t2) * y1 + (t3 - t2) * m1;
    }
    return p.back()[1];
}

float consideration_response(const Consideration& c, double input) noexcept {
    const double span = static_cast<double>(c.max) - static_cast<double>(c.min);
    double x = span != 0.0 ? (input - c.min) / span : 0.0;
    x = std::isfinite(x) ? std::clamp(x, 0.0, 1.0) : 0.0;
    double y = x;
    switch (c.curve) {
    case ResponseCurve::Linear: break;
    case ResponseCurve::Power: y = std::pow(x, static_cast<double>(std::max(c.exponent, 0.0f))); break;
    case ResponseCurve::Logistic: y = 1.0 / (1.0 + std::exp(-static_cast<double>(c.steepness) * (x - c.midpoint))); break;
    case ResponseCurve::Step: y = x + 1e-6 >= c.midpoint ? 1.0 : 0.0; break;
    case ResponseCurve::Points: y = curve_points_value(c.points, c.smooth, x); break;
    }
    if (c.invert) y = 1.0 - y;
    return static_cast<float>(std::isfinite(y) ? std::clamp(y, 0.0, 1.0) : 0.0);
}

void tidy_curve_points(std::vector<std::array<float, 2>>& points) {
    std::erase_if(points, [](const std::array<float, 2>& p) { return !std::isfinite(p[0]) || !std::isfinite(p[1]); });
    for (auto& p : points) {
        p[0] = std::clamp(p[0], 0.0f, 1.0f);
        p[1] = std::clamp(p[1], 0.0f, 1.0f);
    }
    std::stable_sort(points.begin(), points.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
    if (points.size() > kMaxCurvePoints) points.resize(kMaxCurvePoints);
}

float combine_considerations(const float* responses, std::size_t count, float weight) noexcept {
    double score = std::isfinite(weight) ? std::max(weight, 0.0f) : 0.0;
    if (count == 0 || score == 0.0) return static_cast<float>(score);
    // Compensation (Dave Mark, "Building a Better Centaur", GDC 2015): lifts each factor towards 1
    // by (1 - 1/n) of its shortfall so a product of n factors is not dragged down by n alone.
    const double mod = 1.0 - 1.0 / static_cast<double>(count);
    for (std::size_t i = 0; i < count; ++i) {
        const double r = std::clamp(static_cast<double>(responses[i]), 0.0, 1.0);
        score *= r + (1.0 - r) * mod * r;
    }
    return static_cast<float>(score);
}

std::string_view compare_op_name(CompareOp op) noexcept {
    for (const auto& o : kOps)
        if (o.op == op) return o.name;
    return "?";
}

json::Value value_to_json(const Value& v) {
    struct Visitor {
        json::Value operator()(std::monostate) const { return {}; }
        json::Value operator()(bool b) const { return b; }
        json::Value operator()(double d) const { return d; }
        json::Value operator()(math::Vec3 p) const { return json::Array{json::Value(p.x), json::Value(p.y), json::Value(p.z)}; }
        json::Value operator()(Entity) const { return {}; }
        json::Value operator()(const std::string& s) const { return s; }
    };
    return std::visit(Visitor{}, v);
}

namespace {
Result<json::Value> node_to_json(const std::vector<Node>& nodes, std::uint32_t index, std::vector<std::uint8_t>& seen, std::uint32_t depth) {
    if (index >= nodes.size()) return make_error(ErrorCode::InvalidArgument, std::format("child index {} is out of range", index));
    if (seen[index]) return make_error(ErrorCode::InvalidArgument, std::format("node {} is used twice (or in a cycle)", index));
    if (depth > 120) return make_error(ErrorCode::LimitExceeded, "the tree is more than 120 levels deep");
    seen[index] = 1;
    const Node& n = nodes[index];
    const Node def;
    json::Value o = json::Value::object();
    o.set("type", std::string(node_type_name(n.type)));
    if (!n.name.empty()) o.set("name", n.name);
    if (!n.key.empty()) o.set("key", n.key);
    const bool compares = n.type == NodeType::Check || n.type == NodeType::Guard;
    if (compares) o.set("op", std::string(compare_op_name(n.op)));
    if (!std::holds_alternative<std::monostate>(n.value)) {
        if (json::Value v = value_to_json(n.value); !v.is_null()) o.set("value", std::move(v));
    }
    if (n.type == NodeType::Action && !n.action.empty()) o.set("action", n.action);
    if (n.type == NodeType::Log && !n.action.empty()) o.set("message", n.action);
    if (n.seconds != def.seconds) o.set("seconds", n.seconds);
    if (n.deviation != def.deviation) o.set("deviation", n.deviation);
    if (n.count != def.count) o.set("count", n.count);
    if (n.threshold != def.threshold) o.set("threshold", n.threshold);
    if (n.reactive) o.set("reactive", true);
    if (n.type == NodeType::MoveTo) {
        if (n.acceptance != def.acceptance) o.set("acceptance", n.acceptance);
        if (n.speed != def.speed) o.set("speed", n.speed);
    }
    if ((n.type == NodeType::RandomPoint || n.type == NodeType::ReserveObject) && n.radius != def.radius)
        o.set("radius", n.radius);
    if (n.type == NodeType::ReserveObject) o.set("activity", n.activity);
    if (n.type == NodeType::Query) query_to_json(n.query, o);
    if (n.type == NodeType::Utility && n.momentum != def.momentum) o.set("momentum", n.momentum);
    if (n.utility_weight != def.utility_weight || !n.considerations.empty()) {
        const Consideration dk;
        json::Value u = json::Value::object();
        if (n.utility_weight != def.utility_weight) u.set("weight", n.utility_weight);
        if (!n.considerations.empty()) {
            json::Value list = json::Value::array();
            for (const Consideration& k : n.considerations) {
                json::Value c = json::Value::object();
                c.set("key", k.key);
                if (k.input != dk.input) c.set("input", std::string(consideration_input_name(k.input)));
                c.set("curve", std::string(response_curve_name(k.curve)));
                c.set("min", k.min);
                c.set("max", k.max);
                if (k.curve == ResponseCurve::Power) c.set("exponent", k.exponent);
                if (k.curve == ResponseCurve::Logistic) c.set("steepness", k.steepness);
                if ((k.curve == ResponseCurve::Logistic || k.curve == ResponseCurve::Step) && k.midpoint != dk.midpoint)
                    c.set("midpoint", k.midpoint);
                if (k.curve == ResponseCurve::Points) {
                    json::Value pts = json::Value::array();
                    for (const auto& xy : k.points) {
                        json::Value pair = json::Value::array();
                        pair.push(xy[0]);
                        pair.push(xy[1]);
                        pts.push(std::move(pair));
                    }
                    c.set("points", std::move(pts));
                    if (k.smooth) c.set("smooth", true);
                }
                if (k.invert) c.set("invert", true);
                list.push(std::move(c));
            }
            u.set("considerations", std::move(list));
        }
        o.set("utility", std::move(u));
    }
    if (!n.children.empty()) {
        json::Value kids = json::Value::array();
        for (const std::uint32_t c : n.children) {
            auto k = node_to_json(nodes, c, seen, depth + 1);
            if (!k) return k;
            kids.push(std::move(*k));
        }
        o.set("children", std::move(kids));
    }
    return o;
}
} // namespace

Result<json::Value> tree_to_json(const std::vector<Node>& nodes, const Blackboard& defaults) {
    if (nodes.empty()) return make_error(ErrorCode::InvalidArgument, "the tree has no nodes");
    std::vector<std::uint8_t> seen(nodes.size(), 0);
    auto root = node_to_json(nodes, 0, seen, 0);
    if (!root) return root;
    json::Value doc = json::Value::object();
    doc.set("root", std::move(*root));
    if (!defaults.entries().empty()) {
        json::Value bb = json::Value::object();
        for (const auto& [k, v] : defaults.entries())
            if (json::Value j = value_to_json(v); !j.is_null()) bb.set(k, std::move(j));
        doc.set("blackboard", std::move(bb));
    }
    return doc;
}

std::string_view node_type_name(NodeType t) noexcept {
    for (const auto& n : kTypes)
        if (n.type == t) return n.name;
    return "?";
}

Result<std::shared_ptr<const BehaviorTree>> BehaviorTree::from_json(const json::Value& doc, std::string name) {
    if (!doc.is_object()) return make_error(ErrorCode::ParseError, "behaviour tree: expected an object");
    const json::Value* root = doc.find("root");
    if (!root) return make_error(ErrorCode::ParseError, "behaviour tree: missing \"root\"");
    auto tree = std::make_shared<BehaviorTree>();
    tree->name_ = std::move(name);
    Parser p{tree->nodes_};
    auto r = p.node(*root, 0, "root");
    if (!r) return make_error(r.error().code, "behaviour tree: " + r.error().message);
    if (const json::Value* bb = doc.find("blackboard")) {
        if (!bb->is_object()) return make_error(ErrorCode::ParseError, "behaviour tree: \"blackboard\" must be an object");
        for (const auto& [k, v] : bb->as_object()) tree->defaults_.set(k, value_from_json(v));
    }
    return std::shared_ptr<const BehaviorTree>(std::move(tree));
}

Result<std::shared_ptr<const BehaviorTree>> BehaviorTree::parse(std::string_view text, std::string name) {
    auto doc = json::parse(text, {.max_depth = 128, .max_bytes = 16u * 1024u * 1024u, .max_string_bytes = 1u << 20});
    if (!doc) return make_error(ErrorCode::ParseError, "behaviour tree: " + doc.error().message);
    return from_json(*doc, std::move(name));
}

} // namespace gamut::ai
