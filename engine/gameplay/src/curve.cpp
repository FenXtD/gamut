// SPDX-License-Identifier: Apache-2.0
// Curve assets (ADR-1158): JSON channels of keys, sampled with Hermite segments and wrapping.
#include "gamut/gameplay/curve.hpp"

#include "gamut/core/json.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <set>

namespace gamut::gameplay {

namespace {

constexpr float kSameTime = 1e-6f;

template <class E, std::size_t N> std::optional<E> lookup(const std::array<const char*, N>& names, std::string_view name) noexcept {
    for (std::size_t i = 0; i < N; ++i)
        if (name == names[i]) return static_cast<E>(i);
    return std::nullopt;
}

constexpr std::array<const char*, 3> kInterpNames{"constant", "linear", "cubic"};
constexpr std::array<const char*, 4> kTangentNames{"auto", "flat", "user", "broken"};
constexpr std::array<const char*, 4> kWrapNames{"clamp", "loop", "pingpong", "offset"};

// Value inside the keyed range [first, last]; `keys` is not empty.
float evaluate_inside(const CurveChannel& c, float t) noexcept {
    const auto& keys = c.keys;
    if (!(t > keys.front().time)) return keys.front().value;
    if (!(t < keys.back().time)) return keys.back().value;
    // First key with time > t; the segment starts one before it.
    const auto it = std::upper_bound(keys.begin(), keys.end(), t, [](float v, const CurveKey& k) { return v < k.time; });
    const std::size_t i = static_cast<std::size_t>(it - keys.begin()) - 1;
    const CurveKey& a = keys[i];
    const CurveKey& b = keys[i + 1];
    const float h = b.time - a.time;
    if (!(h > 0)) return b.value;
    const float s = (t - a.time) / h;
    switch (a.interp) {
    case CurveInterp::Constant: return a.value;
    case CurveInterp::Linear: return a.value + (b.value - a.value) * s;
    case CurveInterp::Cubic: break;
    }
    const float m0 = c.slopes(i).out;
    const float m1 = c.slopes(i + 1).in;
    if (a.out_weight != kCurveDefaultWeight || b.in_weight != kCurveDefaultWeight) {
        // Weighted handles (ADR-1373): a cubic Bezier in (time, value). Its time component is
        // x(u) = 3w0 u(1-u)^2 + 3(1-w1) u^2(1-u) + u^3 (in units of h), increasing for weights in
        // (0, 1], so u is found by bisection refined with Newton steps.
        const double w0 = std::clamp(static_cast<double>(a.out_weight), 1e-4, 1.0);
        const double w1 = std::clamp(static_cast<double>(b.in_weight), 1e-4, 1.0);
        const double x1 = w0, x2 = 1.0 - w1, target = s;
        auto bez = [](double p0, double p1, double p2, double p3, double u) {
            const double v = 1.0 - u;
            return v * v * v * p0 + 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u * p3;
        };
        double lo = 0.0, hi = 1.0, u = target;
        for (int step = 0; step < 48; ++step) {
            const double x = bez(0.0, x1, x2, 1.0, u) - target;
            if (std::abs(x) < 1e-9) break;
            if (x < 0) lo = u;
            else hi = u;
            const double v = 1.0 - u;
            const double dx = 3 * (v * v * x1 + 2 * v * u * (x2 - x1) + u * u * (1.0 - x2));
            double next = dx > 1e-9 ? u - x / dx : 0.5 * (lo + hi);
            if (!(next > lo && next < hi)) next = 0.5 * (lo + hi); // keep inside the bracket
            u = next;
        }
        const double y1 = a.value + static_cast<double>(m0) * w0 * h;
        const double y2 = b.value - static_cast<double>(m1) * w1 * h;
        return static_cast<float>(bez(a.value, y1, y2, b.value, u));
    }
    const float s2 = s * s;
    const float s3 = s2 * s;
    const float h00 = 2 * s3 - 3 * s2 + 1;
    const float h10 = s3 - 2 * s2 + s;
    const float h01 = -2 * s3 + 3 * s2;
    const float h11 = s3 - s2;
    return h00 * a.value + h10 * h * m0 + h01 * b.value + h11 * h * m1;
}

json::Value write_key(const CurveKey& k) {
    json::Value o = json::Value::object();
    o.set("t", k.time);
    o.set("v", k.value);
    if (k.interp != CurveInterp::Cubic) o.set("interp", to_string(k.interp));
    if (k.tangent != CurveTangent::Auto) o.set("tangent", to_string(k.tangent));
    if (k.tangent == CurveTangent::Broken) o.set("in", k.in_slope);
    if (k.tangent == CurveTangent::User || k.tangent == CurveTangent::Broken) o.set("out", k.out_slope);
    if (k.in_weight != kCurveDefaultWeight) o.set("in_w", k.in_weight);
    if (k.out_weight != kCurveDefaultWeight) o.set("out_w", k.out_weight);
    return o;
}

Result<float> number_field(const json::Value& o, std::string_view field, float fallback, const std::string& where) {
    const json::Value* v = o.find(field);
    if (!v) return fallback;
    if (!v->is_number() || !std::isfinite(v->as_float())) // finite as a float (ADR-1318)
        return make_error(ErrorCode::ParseError, std::format("{}: '{}' must be a finite number", where, field));
    return v->as_float();
}

template <class E>
Result<E> enum_field(const json::Value& o, std::string_view field, E fallback, std::optional<E> (*parse)(std::string_view) noexcept,
                     const char* choices, const std::string& where) {
    const json::Value* v = o.find(field);
    if (!v) return fallback;
    if (!v->is_string()) return make_error(ErrorCode::ParseError, std::format("{}: '{}' must be one of {}", where, field, choices));
    const auto e = parse(v->as_string());
    if (!e) return make_error(ErrorCode::ParseError, std::format("{}: unknown {} '{}' (expected {})", where, field, v->as_string(), choices));
    return *e;
}

} // namespace

const char* to_string(CurveInterp i) noexcept { return kInterpNames[static_cast<std::size_t>(i)]; }
const char* to_string(CurveTangent t) noexcept { return kTangentNames[static_cast<std::size_t>(t)]; }
const char* to_string(CurveWrap w) noexcept { return kWrapNames[static_cast<std::size_t>(w)]; }
std::optional<CurveInterp> parse_curve_interp(std::string_view name) noexcept { return lookup<CurveInterp>(kInterpNames, name); }
std::optional<CurveTangent> parse_curve_tangent(std::string_view name) noexcept { return lookup<CurveTangent>(kTangentNames, name); }
std::optional<CurveWrap> parse_curve_wrap(std::string_view name) noexcept {
    if (name == "ping_pong") return CurveWrap::PingPong;
    return lookup<CurveWrap>(kWrapNames, name);
}

CurveSlopes CurveChannel::slopes(std::size_t i) const noexcept {
    if (i >= keys.size()) return {};
    const CurveKey& k = keys[i];
    switch (k.tangent) {
    case CurveTangent::Flat: return {};
    case CurveTangent::User: return {k.out_slope, k.out_slope};
    case CurveTangent::Broken: return {k.in_slope, k.out_slope};
    case CurveTangent::Auto: break;
    }
    if (i == 0 || i + 1 >= keys.size()) return {};
    const CurveKey& p = keys[i - 1];
    const CurveKey& n = keys[i + 1];
    const float hp = k.time - p.time;
    const float hn = n.time - k.time;
    if (!(hp > 0) || !(hn > 0)) return {};
    const float dp = (k.value - p.value) / hp;
    const float dn = (n.value - k.value) / hn;
    // A peak, a valley or a flat side: flat, so the curve never overshoots the keys.
    if (dp == 0 || dn == 0 || (dp > 0) != (dn > 0)) return {};
    float m = 0.5f * (dp + dn);
    // Fritsch-Carlson limit: keep (m/dp, m/dn) inside the circle of radius 3.
    const float a = m / dp;
    const float b = m / dn;
    const float r = a * a + b * b;
    if (r > 9) m *= 3 / std::sqrt(r);
    return {m, m};
}

float CurveChannel::evaluate(float time) const noexcept {
    if (keys.empty() || !std::isfinite(time)) return keys.empty() ? 0.0f : keys.front().value;
    const float t0 = keys.front().time;
    const float t1 = keys.back().time;
    const bool before = time < t0;
    const bool after = time > t1;
    if (!before && !after) return evaluate_inside(*this, time);
    const CurveWrap wrap = before ? pre : post;
    const double len = static_cast<double>(t1) - t0;
    if (wrap == CurveWrap::Clamp || !(len > 0)) return before ? keys.front().value : keys.back().value;
    const double cycles = std::floor((static_cast<double>(time) - t0) / len);
    double local = static_cast<double>(time) - cycles * len; // in [t0, t1)
    switch (wrap) {
    case CurveWrap::Loop: return evaluate_inside(*this, static_cast<float>(local));
    case CurveWrap::PingPong:
        if (std::fmod(std::abs(cycles), 2.0) == 1.0) local = t1 - (local - t0);
        return evaluate_inside(*this, static_cast<float>(local));
    case CurveWrap::Offset:
        return evaluate_inside(*this, static_cast<float>(local)) + static_cast<float>(cycles) * (keys.back().value - keys.front().value);
    case CurveWrap::Clamp: break;
    }
    return keys.back().value;
}

void CurveChannel::sort() {
    std::stable_sort(keys.begin(), keys.end(), [](const CurveKey& a, const CurveKey& b) { return a.time < b.time; });
}

std::size_t CurveChannel::insert(CurveKey key) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (std::abs(keys[i].time - key.time) <= kSameTime) {
            keys[i] = key;
            return i;
        }
        if (keys[i].time > key.time) {
            keys.insert(keys.begin() + static_cast<std::ptrdiff_t>(i), key);
            return i;
        }
    }
    keys.push_back(key);
    return keys.size() - 1;
}

std::optional<std::pair<float, float>> CurveChannel::range() const noexcept {
    if (keys.empty()) return std::nullopt;
    return std::pair{keys.front().time, keys.back().time};
}

std::size_t Curve::channel(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < channels.size(); ++i)
        if (channels[i].name == name) return i;
    return npos;
}

float Curve::evaluate(float time) const noexcept { return channels.empty() ? 0.0f : channels.front().evaluate(time); }

std::optional<std::pair<float, float>> Curve::range() const noexcept {
    std::optional<std::pair<float, float>> r;
    for (const auto& c : channels) {
        const auto cr = c.range();
        if (!cr) continue;
        if (!r) r = cr;
        else r = std::pair{std::min(r->first, cr->first), std::max(r->second, cr->second)};
    }
    return r;
}

bool is_curve_channel_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    if (!alpha(name.front())) return false;
    return std::all_of(name.begin(), name.end(), [&](char c) { return alpha(c) || (c >= '0' && c <= '9'); });
}

std::vector<std::string> Curve::problems() const {
    std::vector<std::string> out;
    if (channels.empty()) out.emplace_back("a curve needs at least one channel");
    if (channels.size() > kMaxCurveChannels) out.push_back(std::format("{} channels (at most {})", channels.size(), kMaxCurveChannels));
    std::set<std::string, std::less<>> names;
    for (const auto& c : channels) {
        if (!is_curve_channel_name(c.name)) out.push_back(std::format("channel '{}': the name must be a letter or _ followed by letters, digits or _", c.name));
        else if (!names.insert(c.name).second) out.push_back(std::format("channel '{}': the name is used twice", c.name));
        if (c.keys.size() > kMaxCurveKeys) out.push_back(std::format("channel '{}': {} keys (at most {})", c.name, c.keys.size(), kMaxCurveKeys));
        for (std::size_t i = 0; i < c.keys.size(); ++i) {
            const CurveKey& k = c.keys[i];
            if (!std::isfinite(k.time) || !std::isfinite(k.value) || !std::isfinite(k.in_slope) || !std::isfinite(k.out_slope))
                out.push_back(std::format("channel '{}': key {} has a number that is not finite", c.name, i + 1));
            else if (!(k.in_weight > 0 && k.in_weight <= 1) || !(k.out_weight > 0 && k.out_weight <= 1))
                out.push_back(std::format("channel '{}': key {} has a handle weight outside 0 to 1", c.name, i + 1));
            else if (i > 0 && !(k.time - c.keys[i - 1].time > kSameTime))
                out.push_back(std::format("channel '{}': keys {} and {} are at the same time {} (move or delete one)", c.name, i, i + 1, k.time));
        }
    }
    return out;
}

Result<Curve> parse_curve(std::string_view text, std::string_view name) {
    const std::string file(name);
    auto doc = json::parse(text);
    if (!doc) return make_error(ErrorCode::ParseError, std::format("{}: {}", file, doc.error().message));
    const json::Value& root = *doc;
    if (!root.is_object()) return make_error(ErrorCode::ParseError, std::format("{}: expected a JSON object", file));
    if (const auto* f = root.find("format"); f && f->as_string_or("") != kCurveFormat)
        return make_error(ErrorCode::ParseError, std::format("{}: not a curve (format '{}', expected '{}')", file, f->as_string_or("?"), kCurveFormat));
    if (const auto* v = root.find("version"); v && (!v->is_number() || v->as_int() < 1 || v->as_int() > static_cast<std::int64_t>(kCurveVersion)))
        return make_error(ErrorCode::ParseError, std::format("{}: curve version {} is newer than this Gamut reads ({}); update Gamut", file, v->as_int(), kCurveVersion));
    const json::Value* chans = root.find("channels");
    if (!chans || !chans->is_array()) return make_error(ErrorCode::ParseError, std::format("{}: 'channels' must be an array", file));
    Curve curve;
    for (std::size_t ci = 0; ci < chans->size(); ++ci) {
        const json::Value& co = (*chans)[ci];
        const std::string where = std::format("{}: channel {}", file, ci + 1);
        if (!co.is_object()) return make_error(ErrorCode::ParseError, where + ": expected an object");
        CurveChannel c;
        c.name = co["name"].as_string_or("value");
        auto pre = enum_field(co, "pre", CurveWrap::Clamp, &parse_curve_wrap, "clamp, loop, pingpong or offset", where);
        if (!pre) return std::move(pre).error();
        auto post = enum_field(co, "post", CurveWrap::Clamp, &parse_curve_wrap, "clamp, loop, pingpong or offset", where);
        if (!post) return std::move(post).error();
        c.pre = *pre;
        c.post = *post;
        const json::Value* keys = co.find("keys");
        if (keys && !keys->is_array()) return make_error(ErrorCode::ParseError, where + ": 'keys' must be an array");
        const std::size_t nk = keys ? keys->size() : 0;
        if (nk > kMaxCurveKeys) return make_error(ErrorCode::ParseError, std::format("{}: {} keys (at most {})", where, nk, kMaxCurveKeys));
        for (std::size_t ki = 0; ki < nk; ++ki) {
            const json::Value& ko = (*keys)[ki];
            const std::string kw = std::format("{} key {}", where, ki + 1);
            if (!ko.is_object()) return make_error(ErrorCode::ParseError, kw + ": expected an object");
            if (!ko.find("t") || !ko.find("v")) return make_error(ErrorCode::ParseError, kw + ": needs 't' (time) and 'v' (value)");
            CurveKey k;
            auto t = number_field(ko, "t", 0, kw);
            auto v = number_field(ko, "v", 0, kw);
            auto in = number_field(ko, "in", 0, kw);
            auto out = number_field(ko, "out", 0, kw);
            auto in_w = number_field(ko, "in_w", kCurveDefaultWeight, kw);
            auto out_w = number_field(ko, "out_w", kCurveDefaultWeight, kw);
            for (auto* r : {&t, &v, &in, &out, &in_w, &out_w})
                if (!*r) return std::move(*r).error();
            auto interp = enum_field(ko, "interp", CurveInterp::Cubic, &parse_curve_interp, "constant, linear or cubic", kw);
            if (!interp) return std::move(interp).error();
            auto tangent = enum_field(ko, "tangent", CurveTangent::Auto, &parse_curve_tangent, "auto, flat, user or broken", kw);
            if (!tangent) return std::move(tangent).error();
            k.time = *t;
            k.value = *v;
            k.interp = *interp;
            k.tangent = *tangent;
            k.in_weight = *in_w;
            k.out_weight = *out_w;
            // ADR-1336: keep only the slopes this tangent mode uses, the ones write_curve writes,
            // so a curve loads, saves and loads again unchanged.
            k.in_slope = k.tangent == CurveTangent::Broken ? *in : 0.0f;
            k.out_slope = k.tangent == CurveTangent::User || k.tangent == CurveTangent::Broken ? *out : 0.0f;
            c.keys.push_back(k);
        }
        c.sort();
        curve.channels.push_back(std::move(c));
    }
    if (const auto p = curve.problems(); !p.empty()) return make_error(ErrorCode::ParseError, std::format("{}: {}", file, p.front()));
    return curve;
}

std::string write_curve(const Curve& curve) {
    json::Value root = json::Value::object();
    root.set("format", kCurveFormat);
    root.set("version", kCurveVersion);
    json::Value chans = json::Value::array();
    for (const auto& c : curve.channels) {
        json::Value co = json::Value::object();
        co.set("name", c.name);
        if (c.pre != CurveWrap::Clamp) co.set("pre", to_string(c.pre));
        if (c.post != CurveWrap::Clamp) co.set("post", to_string(c.post));
        json::Value keys = json::Value::array();
        for (const auto& k : c.keys) keys.push(write_key(k));
        co.set("keys", std::move(keys));
        chans.push(std::move(co));
    }
    root.set("channels", std::move(chans));
    return json::stringify(root) + "\n";
}

Curve default_curve() {
    Curve c;
    CurveChannel ch;
    ch.keys = {CurveKey{0, 0}, CurveKey{1, 1}};
    c.channels.push_back(std::move(ch));
    return c;
}

} // namespace gamut::gameplay
