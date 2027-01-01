// SPDX-License-Identifier: Apache-2.0
// Curve assets (ADR-1158): JSON channels of keys, sampled with Hermite segments and wrapping.
#include "gamut/gameplay/curve.hpp"
#include "gamut/core/charconv.hpp"

#include "gamut/core/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <set>

namespace gamut::gameplay {

namespace {

constexpr float kSameTime = 1e-6f;

template <class E, std::size_t N> std::optional<E> lookup(const std::array<const char*, N>& names, std::string_view name) noexcept {
    for (std::size_t i = 0; i < N; ++i)
        if (name == names[i]) return static_cast<E>(i);
    return std::nullopt;
}

constexpr std::array<const char*, kCurveInterpCount> kInterpNames{
    "constant",          "linear",           "cubic",
    "ease_in_sine",      "ease_out_sine",    "ease_in_out_sine",
    "ease_in_quad",      "ease_out_quad",    "ease_in_out_quad",
    "ease_in_cubic",     "ease_out_cubic",   "ease_in_out_cubic",
    "ease_in_quart",     "ease_out_quart",   "ease_in_out_quart",
    "ease_in_quint",     "ease_out_quint",   "ease_in_out_quint",
    "ease_in_expo",      "ease_out_expo",    "ease_in_out_expo",
    "ease_in_circ",      "ease_out_circ",    "ease_in_out_circ",
    "ease_in_back",      "ease_out_back",    "ease_in_out_back",
    "ease_in_elastic",   "ease_out_elastic", "ease_in_out_elastic",
    "ease_in_bounce",    "ease_out_bounce",  "ease_in_out_bounce",
    "steps",             "cubic_bezier",
    "points",            "spring",
};
constexpr const char* kInterpChoices = "constant, linear, cubic, steps, cubic_bezier, points, spring or an easing such as ease_in_out_sine";
constexpr std::array<const char*, 4> kJumpNames{"end", "start", "none", "both"};

double bez1(double p1, double p2, double u) noexcept { // a 1D cubic Bezier from 0 to 1
    const double v = 1.0 - u;
    return 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u;
}
// The parameter u at which the Bezier time x(u) = 3 x1 u(1-u)^2 + 3 x2 u^2(1-u) + u^3 reaches
// `target`; x is non-decreasing for x1, x2 in [0, 1], so bisection refined by Newton steps finds it.
double solve_bezier_u(double x1, double x2, double target) noexcept {
    double lo = 0.0, hi = 1.0, u = target;
    for (int step = 0; step < 48; ++step) {
        const double x = bez1(x1, x2, u) - target;
        if (std::abs(x) < 1e-9) break;
        if (x < 0) lo = u;
        else hi = u;
        const double v = 1.0 - u;
        const double dx = 3 * (v * v * x1 + 2 * v * u * (x2 - x1) + u * u * (1.0 - x2));
        double next = dx > 1e-9 ? u - x / dx : 0.5 * (lo + hi);
        if (!(next > lo && next < hi)) next = 0.5 * (lo + hi); // keep inside the bracket
        u = next;
    }
    return u;
}

constexpr double kPi = 3.14159265358979323846;

// The "in" form of each easing family on [0, 1] (ADR-1391). Out is 1 - in(1 - s), and InOut runs
// in(2s)/2 for the first half and 1 - in(2 - 2s)/2 for the second, as easings.net defines them
// (Bounce is defined by its Out form, so its In is derived from that; Back and Elastic have their
// own in-out forms, written out in curve_ease).
double ease_out_bounce(double s) noexcept {
    constexpr double n = 7.5625, d = 2.75;
    if (s < 1 / d) return n * s * s;
    if (s < 2 / d) { s -= 1.5 / d; return n * s * s + 0.75; }
    if (s < 2.5 / d) { s -= 2.25 / d; return n * s * s + 0.9375; }
    s -= 2.625 / d;
    return n * s * s + 0.984375;
}
// Penner's elastic in with amplitude a >= 1 and period p (a = 1, p = 0.3 is easings.net's form).
double elastic_in(double s, double a, double p) noexcept {
    if (s <= 0) return 0;
    if (s >= 1) return 1;
    const double s0 = p / (2 * kPi) * std::asin(1 / a);
    const double t = s - 1;
    return -a * std::pow(2.0, 10 * t) * std::sin((t - s0) * 2 * kPi / p);
}
double back_in(double s, double c1) noexcept { return (c1 + 1) * s * s * s - c1 * s * s; }
double ease_in_family(int family, double s) noexcept {
    switch (family) {
    case 0: return 1 - std::cos(s * kPi / 2);                                // sine
    case 1: return s * s;                                                    // quad
    case 2: return s * s * s;                                                // cubic
    case 3: return s * s * s * s;                                            // quart
    case 4: return s * s * s * s * s;                                        // quint
    case 5: return s <= 0 ? 0.0 : std::pow(2.0, 10 * s - 10);                // expo
    case 6: return 1 - std::sqrt(std::max(0.0, 1 - s * s));                  // circ
    case 7: { constexpr double c1 = 1.70158, c3 = c1 + 1; return c3 * s * s * s - c1 * s * s; } // back
    case 8:                                                                  // elastic
        if (s <= 0) return 0;
        if (s >= 1) return 1;
        return -std::pow(2.0, 10 * s - 10) * std::sin((s * 10 - 10.75) * (2 * kPi / 3));
    default: return 1 - ease_out_bounce(1 - s);                              // bounce
    }
}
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
    case CurveInterp::Steps: return a.value + (b.value - a.value) * curve_steps(a.steps, a.jump, s);
    case CurveInterp::CubicBezier: return a.value + (b.value - a.value) * curve_cubic_bezier(a.bezier, s);
    case CurveInterp::Points: return a.value + (b.value - a.value) * curve_points(a.points, s);
    case CurveInterp::Spring: return a.value + (b.value - a.value) * curve_spring(a.spring[0], a.spring[1], s);
    default: return a.value + (b.value - a.value) * curve_ease(a.interp, s, a.overshoot, a.elastic); // easings (ADR-1391, ADR-1442)
    }
    const float m0 = c.slopes(i).out;
    const float m1 = c.slopes(i + 1).in;
    if (a.out_weight != kCurveDefaultWeight || b.in_weight != kCurveDefaultWeight) {
        // Weighted handles (ADR-1373): a cubic Bezier in (time, value). Its time component is
        // x(u) = 3w0 u(1-u)^2 + 3(1-w1) u^2(1-u) + u^3 (in units of h), increasing for weights in
        // (0, 1], so u is found by bisection refined with Newton steps.
        const double w0 = std::clamp(static_cast<double>(a.out_weight), 1e-4, 1.0);
        const double w1 = std::clamp(static_cast<double>(b.in_weight), 1e-4, 1.0);
        const double u = solve_bezier_u(w0, 1.0 - w1, s);
        auto bez = [](double p0, double p1, double p2, double p3, double uu) {
            const double v = 1.0 - uu;
            return v * v * v * p0 + 3 * v * v * uu * p1 + 3 * v * uu * uu * p2 + uu * uu * uu * p3;
        };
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
    if (k.interp == CurveInterp::Steps) {
        o.set("steps", k.steps);
        if (k.jump != CurveStepJump::End) o.set("jump", to_string(k.jump));
    }
    if (k.interp == CurveInterp::CubicBezier) {
        json::Value b = json::Value::array();
        for (const float x : k.bezier) b.push(x);
        o.set("bezier", std::move(b));
    }
    if (k.interp == CurveInterp::Points) { // ADR-1440
        json::Value pts = json::Value::array();
        for (const CurvePoint& pt : k.points) {
            json::Value xy = json::Value::array();
            xy.push(pt[0]);
            xy.push(pt[1]);
            pts.push(std::move(xy));
        }
        o.set("points", std::move(pts));
    }
    if (is_curve_back(k.interp) && k.overshoot != kCurveDefaultOvershoot) o.set("overshoot", k.overshoot); // ADR-1442
    if (is_curve_elastic(k.interp) && k.elastic != kCurveDefaultElastic) {
        json::Value el = json::Value::array();
        el.push(k.elastic[0]);
        el.push(k.elastic[1]);
        o.set("elastic", std::move(el));
    }
    if (k.interp == CurveInterp::Spring) {
        json::Value sp = json::Value::array();
        sp.push(k.spring[0]);
        sp.push(k.spring[1]);
        o.set("spring", std::move(sp));
    }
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

const char* to_string(CurveInterp i) noexcept {
    const auto n = static_cast<std::size_t>(i);
    return n < kInterpNames.size() ? kInterpNames[n] : "cubic";
}

float curve_steps(std::uint32_t n, CurveStepJump jump, float s) noexcept {
    const double x = std::isfinite(s) ? std::clamp(static_cast<double>(s), 0.0, 1.0) : 0.0;
    const std::uint32_t lowest = jump == CurveStepJump::None ? 2 : 1;
    const double steps = static_cast<double>(std::clamp(n, lowest, kCurveMaxSteps));
    // CSS Easing Functions Level 1, "steps()": the current step, then the number of jumps.
    double step = std::floor(x * steps);
    if (jump == CurveStepJump::Start || jump == CurveStepJump::Both) step += 1;
    double jumps = steps;
    if (jump == CurveStepJump::None) jumps = steps - 1;
    else if (jump == CurveStepJump::Both) jumps = steps + 1;
    if (x >= 1) return 1.0f; // the segment always meets the next key
    return static_cast<float>(std::clamp(step, 0.0, jumps) / jumps);
}

float curve_cubic_bezier(const std::array<float, 4>& p, float s) noexcept {
    const double x = std::isfinite(s) ? std::clamp(static_cast<double>(s), 0.0, 1.0) : 0.0;
    if (x <= 0) return 0.0f;
    if (x >= 1) return 1.0f;
    const auto finite_or = [](float v, double d) { return std::isfinite(v) ? static_cast<double>(v) : d; };
    const double x1 = std::clamp(finite_or(p[0], 0.25), 0.0, 1.0);
    const double x2 = std::clamp(finite_or(p[2], 0.25), 0.0, 1.0);
    const double y1 = finite_or(p[1], 0.1), y2 = finite_or(p[3], 1.0);
    return static_cast<float>(bez1(y1, y2, solve_bezier_u(x1, x2, x)));
}

float curve_points(const std::vector<CurvePoint>& points, float s) noexcept {
    const double x = std::isfinite(s) ? std::clamp(static_cast<double>(s), 0.0, 1.0) : 0.0;
    if (points.size() < 2) return static_cast<float>(x);
    // CSS Easing Functions Level 2, "linear easing function output": point A is the last point
    // whose input is <= x (the first if none), stepped back one if it is the last point.
    const auto it = std::upper_bound(points.begin(), points.end(), x, [](double v, const CurvePoint& p) { return v < p[0]; });
    std::size_t ia = it == points.begin() ? 0 : static_cast<std::size_t>(it - points.begin()) - 1;
    if (ia + 1 >= points.size()) ia = points.size() - 2;
    const CurvePoint& a = points[ia];
    const CurvePoint& b = points[ia + 1];
    const double range = static_cast<double>(b[0]) - a[0];
    if (!(range > 0)) return b[1];
    const double f = (x - a[0]) / range;
    return static_cast<float>(a[1] + f * (static_cast<double>(b[1]) - a[1]));
}

namespace {
// A unit spring released at 0 towards 1 with no initial velocity, at time s (one segment = 1).
double spring_raw(double zeta, double omega, double s) noexcept {
    if (std::abs(zeta - 1.0) < 1e-6) return 1.0 - std::exp(-omega * s) * (1.0 + omega * s); // critical
    if (zeta < 1.0) {
        const double wd = omega * std::sqrt(1.0 - zeta * zeta);
        return 1.0 - std::exp(-zeta * omega * s) * (std::cos(wd * s) + zeta * omega / wd * std::sin(wd * s));
    }
    const double root = std::sqrt(zeta * zeta - 1.0); // overdamped: two real decay rates
    const double r1 = -omega * (zeta - root), r2 = -omega * (zeta + root);
    return 1.0 - (r2 * std::exp(r1 * s) - r1 * std::exp(r2 * s)) / (r2 - r1);
}
} // namespace

float curve_spring(float damping, float frequency, float s) noexcept {
    const double x = std::isfinite(s) ? std::clamp(static_cast<double>(s), 0.0, 1.0) : 0.0;
    if (x <= 0) return 0.0f;
    if (x >= 1) return 1.0f;
    const double zeta = std::isfinite(damping) ? std::clamp(static_cast<double>(damping), double{kCurveMinDamping}, double{kCurveMaxDamping}) : kCurveDefaultSpring[0];
    const double f = std::isfinite(frequency) ? std::clamp(static_cast<double>(frequency), double{kCurveMinFrequency}, double{kCurveMaxFrequency}) : kCurveDefaultSpring[1];
    const double omega = 2.0 * kPi * f;
    // Blend out what the spring has left at the segment's end, so the segment meets the next key
    // without a jump (a lightly damped, slow spring is still ringing there).
    return static_cast<float>(spring_raw(zeta, omega, x) + x * (1.0 - spring_raw(zeta, omega, 1.0)));
}

namespace {
std::string_view trim(std::string_view t) noexcept {
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\n' || t.front() == '\r')) t.remove_prefix(1);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\n' || t.back() == '\r')) t.remove_suffix(1);
    return t;
}
// A whole finite number (ADR-1408: no trailing text).
std::optional<double> whole_number(std::string_view t) noexcept {
    if (!t.empty() && t.front() == '+') t.remove_prefix(1);
    double d = 0;
    const auto [end, ec] = gamut::from_chars_double(t.data(), t.data() + t.size(), d);
    if (ec != std::errc{} || end != t.data() + t.size() || !std::isfinite(d)) return std::nullopt;
    return d;
}
} // namespace

Result<std::vector<CurvePoint>> parse_css_linear(std::string_view text) {
    std::string_view t = trim(text);
    if (t.starts_with("linear(")) {
        if (!t.ends_with(")")) return make_error(ErrorCode::ParseError, "linear( needs a closing )");
        t = trim(t.substr(7, t.size() - 8));
    }
    struct Stop {
        double y;
        std::optional<double> x;
    };
    std::vector<Stop> stops;
    std::size_t stop_no = 0;
    while (true) {
        const std::size_t comma = t.find(',');
        const std::string_view item = trim(t.substr(0, comma));
        ++stop_no;
        if (item.empty()) return make_error(ErrorCode::ParseError, std::format("stop {} is empty", stop_no));
        std::optional<double> y;
        std::vector<double> xs;
        std::string_view rest = item;
        while (!rest.empty()) {
            const std::size_t sp = rest.find_first_of(" \t");
            const std::string_view tok = rest.substr(0, sp);
            rest = sp == std::string_view::npos ? std::string_view{} : trim(rest.substr(sp));
            if (tok.ends_with('%')) {
                const auto pct = whole_number(tok.substr(0, tok.size() - 1));
                if (!pct) return make_error(ErrorCode::ParseError, std::format("stop {}: '{}' is not a percentage", stop_no, tok));
                if (*pct < 0 || *pct > 100) return make_error(ErrorCode::ParseError, std::format("stop {}: {} is outside 0% to 100%", stop_no, tok));
                xs.push_back(*pct / 100.0);
            } else {
                const auto num = whole_number(tok);
                if (!num || y) return make_error(ErrorCode::ParseError, std::format("stop {}: expected one number and up to two percentages, got '{}'", stop_no, item));
                y = num;
            }
        }
        if (!y || xs.size() > 2) return make_error(ErrorCode::ParseError, std::format("stop {}: expected one number and up to two percentages, got '{}'", stop_no, item));
        if (xs.empty()) stops.push_back({*y, std::nullopt});
        for (const double x : xs) stops.push_back({*y, x});
        if (stops.size() > kCurveMaxPoints) return make_error(ErrorCode::ParseError, std::format("more than {} points", kCurveMaxPoints));
        if (comma == std::string_view::npos) break;
        t = t.substr(comma + 1);
    }
    if (stops.size() < 2) return make_error(ErrorCode::ParseError, "linear() needs at least two stops");
    // CSS Easing Functions Level 2, "create a linear easing function": the first input defaults to
    // 0, the last to the largest input so far (at least 1), inputs never go back, and runs of
    // missing inputs are spread evenly between their neighbours.
    if (!stops.front().x) stops.front().x = 0.0;
    double largest = 0.0;
    for (std::size_t i = 0; i + 1 < stops.size(); ++i)
        if (stops[i].x) largest = std::max(largest, *stops[i].x), stops[i].x = largest;
    if (!stops.back().x) stops.back().x = std::max(1.0, largest);
    else stops.back().x = std::max(*stops.back().x, largest);
    for (std::size_t i = 1; i < stops.size();) {
        if (stops[i].x) { ++i; continue; }
        std::size_t j = i;
        while (!stops[j].x) ++j; // the last stop always has an input
        const double x0 = *stops[i - 1].x, x1 = *stops[j].x;
        for (std::size_t k = i; k < j; ++k) stops[k].x = x0 + (x1 - x0) * static_cast<double>(k - i + 1) / static_cast<double>(j - i + 1);
        i = j;
    }
    std::vector<CurvePoint> out;
    out.reserve(stops.size());
    for (const Stop& st : stops) {
        if (!(std::abs(st.y) <= std::numeric_limits<float>::max())) return make_error(ErrorCode::ParseError, "a number is too large");
        out.push_back({static_cast<float>(*st.x), static_cast<float>(st.y)});
    }
    return out;
}

std::string format_css_linear(const std::vector<CurvePoint>& points) {
    std::string out;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (i) out += ", ";
        // Doubles hold float * 100 exactly, so "{}" (shortest round trip) reads back to the same float.
        out += std::format("{} {}%", static_cast<double>(points[i][1]), static_cast<double>(points[i][0]) * 100.0);
    }
    return out;
}

float curve_ease(CurveInterp i, float s) noexcept { return curve_ease(i, s, kCurveDefaultOvershoot, kCurveDefaultElastic); }

float curve_ease(CurveInterp i, float s, float overshoot, const std::array<float, 2>& elastic) noexcept {
    const bool shaped = overshoot != kCurveDefaultOvershoot || elastic != kCurveDefaultElastic;
    const double c1 = std::isfinite(overshoot) ? std::clamp(static_cast<double>(overshoot), double{kCurveMinOvershoot}, double{kCurveMaxOvershoot})
                                               : double{kCurveDefaultOvershoot};
    const double amp = std::isfinite(elastic[0]) ? std::clamp(static_cast<double>(elastic[0]), double{kCurveMinAmplitude}, double{kCurveMaxAmplitude})
                                                 : 1.0;
    const double period = std::isfinite(elastic[1]) ? std::clamp(static_cast<double>(elastic[1]), double{kCurveMinPeriod}, double{kCurveMaxPeriod})
                                                    : 0.3;
    const double x = std::isfinite(s) ? std::clamp(static_cast<double>(s), 0.0, 1.0) : 0.0;
    switch (i) {
    case CurveInterp::Constant: return x >= 1 ? 1.0f : 0.0f;
    case CurveInterp::Linear: return static_cast<float>(x);
    case CurveInterp::Cubic: return static_cast<float>(x * x * (3 - 2 * x));
    case CurveInterp::Steps: return curve_steps(1, CurveStepJump::End, s);
    case CurveInterp::CubicBezier: return curve_cubic_bezier(kCurveDefaultBezier, s);
    case CurveInterp::Points: return static_cast<float>(x); // linear(0, 1)
    case CurveInterp::Spring: return curve_spring(kCurveDefaultSpring[0], kCurveDefaultSpring[1], s);
    default: break;
    }
    const int n = static_cast<int>(i) - static_cast<int>(CurveInterp::EaseInSine);
    if (n < 0 || n >= 30) return static_cast<float>(x);
    const int family = n / 3;
    double y = 0;
    // Shaped back and elastic keys (ADR-1442); the defaults keep the fixed formulas below exactly.
    auto ease_in = [&](double v) {
        if (shaped && family == 7) return back_in(v, c1);
        if (shaped && family == 8) return elastic_in(v, amp, period);
        return ease_in_family(family, v);
    };
    switch (n % 3) {
    case 0: y = ease_in(x); break;
    case 1: y = 1 - ease_in(1 - x); break;
    default:
        if (shaped && family == 7) {
            const double c2 = c1 * 1.525;
            const double u = x < 0.5 ? 2 * x : 2 - 2 * x;
            const double b = back_in(u, c2);
            y = x < 0.5 ? 0.5 * b : 1 - 0.5 * b;
        } else if (shaped && family == 8) { // Penner's in-out: the period is 1.5 times longer
            const double p = period * 1.5;
            const double s0 = p / (2 * kPi) * std::asin(1 / amp);
            const double t = 2 * x - 1;
            const double w = std::sin((t - s0) * 2 * kPi / p);
            y = t < 0 ? -0.5 * amp * std::pow(2.0, 10 * t) * w : 0.5 * amp * std::pow(2.0, -10 * t) * w + 1;
        } else if (family == 7) { // back: easings.net's in-out overshoots by c1 * 1.525, not c1
            constexpr double c2 = 1.70158 * 1.525;
            const double u = x < 0.5 ? 2 * x : 2 - 2 * x;
            const double in = (c2 + 1) * u * u * u - c2 * u * u;
            y = x < 0.5 ? 0.5 * in : 1 - 0.5 * in;
        } else if (family == 8) { // elastic: easings.net's in-out has a period of 4.5 half-segments
            constexpr double c5 = 2 * kPi / 4.5;
            const double w = std::sin((20 * x - 11.125) * c5);
            y = x < 0.5 ? -0.5 * std::pow(2.0, 20 * x - 10) * w : 0.5 * std::pow(2.0, -20 * x + 10) * w + 1;
        } else {
            y = x < 0.5 ? 0.5 * ease_in_family(family, 2 * x) : 1 - 0.5 * ease_in_family(family, 2 - 2 * x);
        }
        break;
    }
    // Exact ends, so a segment meets its keys whatever rounding the formula has (expo's 2^-10).
    if (x <= 0) return 0.0f;
    if (x >= 1) return 1.0f;
    return static_cast<float>(y);
}
const char* to_string(CurveTangent t) noexcept { return kTangentNames[static_cast<std::size_t>(t)]; }
const char* to_string(CurveWrap w) noexcept { return kWrapNames[static_cast<std::size_t>(w)]; }
const char* to_string(CurveStepJump j) noexcept {
    const auto n = static_cast<std::size_t>(j);
    return n < kJumpNames.size() ? kJumpNames[n] : "end";
}
std::optional<CurveStepJump> parse_curve_step_jump(std::string_view name) noexcept {
    // CSS spells them jump-start etc. and also accepts start/end; take both.
    if (name.starts_with("jump-") || name.starts_with("jump_")) name.remove_prefix(5);
    return lookup<CurveStepJump>(kJumpNames, name);
}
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

namespace {
bool points_valid(const std::vector<CurvePoint>& pts) noexcept {
    float prev = 0.0f;
    for (const CurvePoint& p : pts) {
        if (!std::isfinite(p[1]) || !(p[0] >= prev && p[0] <= 1.0f)) return false;
        prev = p[0];
    }
    return true;
}
bool spring_valid(const std::array<float, 2>& sp) noexcept {
    return sp[0] >= kCurveMinDamping && sp[0] <= kCurveMaxDamping && sp[1] >= kCurveMinFrequency && sp[1] <= kCurveMaxFrequency;
}
} // namespace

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
            else if (k.interp == CurveInterp::Steps && (k.steps < (k.jump == CurveStepJump::None ? 2u : 1u) || k.steps > kCurveMaxSteps))
                out.push_back(std::format("channel '{}': key {} needs {} to {} steps", c.name, i + 1, k.jump == CurveStepJump::None ? 2 : 1, kCurveMaxSteps));
            else if (k.interp == CurveInterp::CubicBezier &&
                     (!std::ranges::all_of(k.bezier, [](float v) { return std::isfinite(v); }) || !(k.bezier[0] >= 0 && k.bezier[0] <= 1) ||
                      !(k.bezier[2] >= 0 && k.bezier[2] <= 1)))
                out.push_back(std::format("channel '{}': key {} has a cubic bezier whose x1 or x2 is outside 0 to 1", c.name, i + 1));
            else if (k.interp == CurveInterp::Points && (k.points.size() < 2 || k.points.size() > kCurveMaxPoints))
                out.push_back(std::format("channel '{}': key {} needs 2 to {} points", c.name, i + 1, kCurveMaxPoints));
            else if (k.interp == CurveInterp::Points && !points_valid(k.points))
                out.push_back(std::format("channel '{}': key {} has points whose x leaves 0 to 1, goes back or is not finite", c.name, i + 1));
            else if (k.interp == CurveInterp::Spring && !spring_valid(k.spring))
                out.push_back(std::format("channel '{}': key {} needs a spring damping of {} to {} and {} to {} oscillations", c.name, i + 1,
                                          kCurveMinDamping, kCurveMaxDamping, kCurveMinFrequency, kCurveMaxFrequency));
            else if (is_curve_back(k.interp) && !(k.overshoot >= kCurveMinOvershoot && k.overshoot <= kCurveMaxOvershoot))
                out.push_back(std::format("channel '{}': key {} needs a back overshoot of {} to {}", c.name, i + 1, kCurveMinOvershoot, kCurveMaxOvershoot));
            else if (is_curve_elastic(k.interp) && !(k.elastic[0] >= kCurveMinAmplitude && k.elastic[0] <= kCurveMaxAmplitude &&
                                                     k.elastic[1] >= kCurveMinPeriod && k.elastic[1] <= kCurveMaxPeriod))
                out.push_back(std::format("channel '{}': key {} needs an elastic amplitude of {} to {} and a period of {} to {}", c.name, i + 1,
                                          kCurveMinAmplitude, kCurveMaxAmplitude, kCurveMinPeriod, kCurveMaxPeriod));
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
            auto interp = enum_field(ko, "interp", CurveInterp::Cubic, &parse_curve_interp, kInterpChoices, kw);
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
            // Steps and cubic-bezier parameters (ADR-1417), kept only for the segment that uses them.
            if (k.interp == CurveInterp::Steps) {
                if (const json::Value* n = ko.find("steps")) {
                    const double d = n->as_number(-1.0);
                    if (!(d >= 1 && d <= kCurveMaxSteps) || d != std::floor(d))
                        return make_error(ErrorCode::ParseError, std::format("{}: 'steps' must be a whole number from 1 to {}", kw, kCurveMaxSteps));
                    k.steps = static_cast<std::uint32_t>(d);
                }
                auto jump = enum_field(ko, "jump", CurveStepJump::End, &parse_curve_step_jump, "start, end, none or both", kw);
                if (!jump) return std::move(jump).error();
                k.jump = *jump;
            }
            if (k.interp == CurveInterp::CubicBezier) {
                if (const json::Value* b = ko.find("bezier")) {
                    if (!b->is_array() || b->size() != 4)
                        return make_error(ErrorCode::ParseError, kw + ": 'bezier' must be four numbers [x1, y1, x2, y2]");
                    for (std::size_t j = 0; j < 4; ++j) {
                        const json::Value& e = (*b)[j];
                        if (!e.is_number() || !std::isfinite(e.as_float()))
                            return make_error(ErrorCode::ParseError, kw + ": 'bezier' must be four finite numbers [x1, y1, x2, y2]");
                        k.bezier[j] = e.as_float();
                    }
                }
            }
            // CSS linear() points and spring parameters (ADR-1440), likewise kept only for their mode.
            if (k.interp == CurveInterp::Points) {
                if (const json::Value* pts = ko.find("points")) {
                    if (!pts->is_array() || pts->size() < 2 || pts->size() > kCurveMaxPoints)
                        return make_error(ErrorCode::ParseError, std::format("{}: 'points' must be 2 to {} [x, y] pairs", kw, kCurveMaxPoints));
                    k.points.clear();
                    for (std::size_t j = 0; j < pts->size(); ++j) {
                        const json::Value& e = (*pts)[j];
                        if (!e.is_array() || e.size() != 2 || !e[0].is_number() || !e[1].is_number() || !std::isfinite(e[0].as_float()) ||
                            !std::isfinite(e[1].as_float()))
                            return make_error(ErrorCode::ParseError, std::format("{}: point {} must be two finite numbers [x, y]", kw, j + 1));
                        k.points.push_back({e[0].as_float(), e[1].as_float()});
                    }
                }
            }
            // Back overshoot and elastic amplitude and period (ADR-1442), likewise kept only for their family.
            if (is_curve_back(k.interp)) {
                if (const json::Value* ov = ko.find("overshoot")) {
                    if (!ov->is_number() || !std::isfinite(ov->as_float())) return make_error(ErrorCode::ParseError, kw + ": 'overshoot' must be a number");
                    k.overshoot = ov->as_float();
                }
            }
            if (is_curve_elastic(k.interp)) {
                if (const json::Value* el = ko.find("elastic")) {
                    if (!el->is_array() || el->size() != 2 || !(*el)[0].is_number() || !(*el)[1].is_number() ||
                        !std::isfinite((*el)[0].as_float()) || !std::isfinite((*el)[1].as_float()))
                        return make_error(ErrorCode::ParseError, kw + ": 'elastic' must be two numbers [amplitude, period]");
                    k.elastic = {(*el)[0].as_float(), (*el)[1].as_float()};
                }
            }
            if (k.interp == CurveInterp::Spring) {
                if (const json::Value* sp = ko.find("spring")) {
                    if (!sp->is_array() || sp->size() != 2 || !(*sp)[0].is_number() || !(*sp)[1].is_number() ||
                        !std::isfinite((*sp)[0].as_float()) || !std::isfinite((*sp)[1].as_float()))
                        return make_error(ErrorCode::ParseError, kw + ": 'spring' must be two numbers [damping, oscillations]");
                    k.spring = {(*sp)[0].as_float(), (*sp)[1].as_float()};
                }
            }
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

bool curve_key_has_in_handle(const CurveChannel& channel, std::size_t i) noexcept {
    return i > 0 && i < channel.keys.size() && channel.keys[i - 1].interp == CurveInterp::Cubic;
}

bool curve_key_has_out_handle(const CurveChannel& channel, std::size_t i) noexcept {
    return i + 1 < channel.keys.size() && channel.keys[i].interp == CurveInterp::Cubic;
}

std::size_t set_curve_key_weights(CurveChannel& channel, std::span<const std::size_t> keys, std::optional<float> in,
                                  std::optional<float> out) {
    if ((in && !std::isfinite(*in)) || (out && !std::isfinite(*out))) return 0;
    const auto clamp_w = [](float w) { return std::clamp(w, 0.01f, 1.0f); };
    std::size_t changed = 0;
    for (std::size_t n = 0; n < keys.size(); ++n) {
        const std::size_t i = keys[n];
        if (i >= channel.keys.size()) continue;
        if (std::find(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(n), i) != keys.begin() + static_cast<std::ptrdiff_t>(n))
            continue; // listed twice
        CurveKey& k = channel.keys[i];
        bool any = false;
        if (in && curve_key_has_in_handle(channel, i) && k.in_weight != clamp_w(*in)) k.in_weight = clamp_w(*in), any = true;
        if (out && curve_key_has_out_handle(channel, i) && k.out_weight != clamp_w(*out)) k.out_weight = clamp_w(*out), any = true;
        changed += any ? 1 : 0;
    }
    return changed;
}

} // namespace gamut::gameplay
