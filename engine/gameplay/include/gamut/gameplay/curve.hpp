// SPDX-License-Identifier: Apache-2.0
// Curve assets (ADR-1158): named float channels of keys a designer shapes in the Curve Editor and
// scripts sample by time, like Unreal's CurveFloat / CurveVector / CurveLinearColor and Unity's
// AnimationCurve. Typical uses: damage falloff over distance, XP per level, a camera shake
// envelope, a day-night colour ramp (four channels r, g, b, a).
//
// A `.vcurve` file is JSON:
//
//     {"format": "gamut.curve", "version": 1,
//      "channels": [{"name": "value", "pre": "clamp", "post": "loop",
//                    "keys": [{"t": 0, "v": 0}, {"t": 1, "v": 10, "interp": "linear"},
//                             {"t": 2, "v": 4, "tangent": "broken", "in": -3, "out": 0}]}]}
//
// Key fields: t (time), v (value), interp (the segment that starts at the key: constant, linear,
// cubic or one of the thirty easings below, default cubic), tangent (auto, flat, user or broken, default auto), in and out (slopes
// in value units per time unit, used by user and broken tangents), in_w and out_w (handle weights,
// ADR-1373: how far along the segment's time the arriving and leaving handles reach, 0 < w <= 1,
// default 1/3). Omitted fields take their defaults, so files stay short and diff well.
//
// A cubic segment whose two handles both have the default weight is a cubic Hermite curve. If either
// handle is weighted, the segment is the cubic Bezier through (t0, v0), (t0 + w0 h, v0 + m0 w0 h),
// (t1 - w1 h, v1 - m1 w1 h), (t1, v1), with h = t1 - t0, sampled by solving its time for t (the
// curve is a function of time for any weights in (0, 1]), like Unity's weighted tangents.
//
// Easing segments (ADR-1391) go from the key's value to the next key's value along one of the
// standard easing functions (Robert Penner's set, as named on easings.net and in CSS and most
// tweening libraries): `ease_in_<f>`, `ease_out_<f>` and `ease_in_out_<f>` for f in sine, quad,
// cubic, quart, quint, expo, circ, back, elastic and bounce. They ignore tangents and weights, so a
// key can say "ease out bounce to the next key" in one word. Back and elastic overshoot the two
// keys' values on purpose; the others stay between them.
//
// Two parametric segments follow CSS easing functions (ADR-1417): `steps` jumps between the two
// values in `steps` equal steps (`jump`: start, end, none or both, as CSS's jump-start, jump-end,
// jump-none and jump-both; default end), and `cubic_bezier` follows the CSS cubic-bezier(x1, y1,
// x2, y2) timing curve given by `bezier: [x1, y1, x2, y2]` (x1 and x2 in [0, 1], y free, so it may
// overshoot; default [0.25, 0.1, 0.25, 1], CSS's `ease`). Both ignore tangents and weights.
//
// Two more follow ADR-1440. `points` is CSS linear(): `points: [[x, y], ...]` lists the segment's
// progress y at time fractions x (x from 0 to 1, never decreasing; y free, so it may overshoot) and
// joins them with straight lines, as browsers sample spring and bounce timings. `spring` is a damped
// spring settling on the next key: `spring: [damping, frequency]`, the damping ratio (below 1
// rings, 1 is critical, above 1 creeps) and the undamped oscillations per segment; the spring's
// remaining distance at the segment's end is blended out over the segment, so it meets the next key.
#pragma once
#include "gamut/core/result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::gameplay {

inline constexpr std::string_view kCurveExtension = ".vcurve";
inline constexpr std::string_view kCurveFormat = "gamut.curve";
inline constexpr std::uint32_t kCurveVersion = 1;
inline constexpr std::size_t kMaxCurveChannels = 16;
inline constexpr std::size_t kMaxCurveKeys = 4096; // per channel
inline constexpr float kCurveDefaultWeight = 1.0f / 3.0f; // the unweighted handle length (ADR-1373)

// The segment that starts at a key (the last key holds its value).
enum class CurveInterp : std::uint8_t {
    Constant, // hold until the next key
    Linear,   // straight line to the next key
    Cubic,    // cubic Hermite with this key's out slope and the next key's in slope
    // Easings (ADR-1391): the value moves from this key's to the next key's along ease(s), s the
    // fraction of the segment's time. Each family has In, Out and InOut, in that order.
    EaseInSine, EaseOutSine, EaseInOutSine,
    EaseInQuad, EaseOutQuad, EaseInOutQuad,
    EaseInCubic, EaseOutCubic, EaseInOutCubic,
    EaseInQuart, EaseOutQuart, EaseInOutQuart,
    EaseInQuint, EaseOutQuint, EaseInOutQuint,
    EaseInExpo, EaseOutExpo, EaseInOutExpo,
    EaseInCirc, EaseOutCirc, EaseInOutCirc,
    EaseInBack, EaseOutBack, EaseInOutBack,
    EaseInElastic, EaseOutElastic, EaseInOutElastic,
    EaseInBounce, EaseOutBounce, EaseInOutBounce,
    // Parametric CSS easings (ADR-1417), shaped by the key's `steps`/`jump` and `bezier` fields.
    Steps,       // CSS steps(n, jump)
    CubicBezier, // CSS cubic-bezier(x1, y1, x2, y2)
    // ADR-1440, shaped by the key's `points` and `spring` fields.
    Points, // CSS linear(): straight lines through (x, y) progress points
    Spring, // a damped spring: damping ratio and oscillations per segment
};
inline constexpr std::size_t kCurveInterpCount = static_cast<std::size_t>(CurveInterp::Spring) + 1;
// Where a Steps segment jumps (CSS's step position).
enum class CurveStepJump : std::uint8_t {
    End,   // jump-end: hold the start value for the first step, reach the end value at the segment's end
    Start, // jump-start: jump at once, so the last step already holds the end value
    None,  // jump-none: start and end values each hold a full step (needs at least 2 steps)
    Both,  // jump-both: jump at both ends, n - 1 steps in between
};
inline constexpr std::uint32_t kCurveMaxSteps = 10000;
// CSS's `ease`, the default cubic-bezier.
inline constexpr std::array<float, 4> kCurveDefaultBezier{0.25f, 0.1f, 0.25f, 1.0f};
// Points segments (ADR-1440): at least 2 and at most this many points.
inline constexpr std::size_t kCurveMaxPoints = 256;
using CurvePoint = std::array<float, 2>; // x (time fraction in [0, 1]), y (progress)
// CSS linear(0, 1): a straight line, the default for a new Points segment.
inline constexpr std::array<CurvePoint, 2> kCurveDefaultPoints{{{0.0f, 0.0f}, {1.0f, 1.0f}}};
// Spring segments (ADR-1440): damping ratio in [kCurveMinDamping, kCurveMaxDamping] and
// oscillations per segment in [kCurveMinFrequency, kCurveMaxFrequency].
inline constexpr float kCurveMinDamping = 0.01f, kCurveMaxDamping = 20.0f;
inline constexpr float kCurveMinFrequency = 0.05f, kCurveMaxFrequency = 100.0f;
inline constexpr std::array<float, 2> kCurveDefaultSpring{0.4f, 2.0f};
// Back and elastic easings (ADR-1442) take per-key shapes: the back overshoot (Penner's s, 1.70158
// by default; in-out uses it times 1.525 as easings.net does) and the elastic amplitude and period
// (Penner's a and p, 1 and 0.3 by default; in-out uses the period times 1.5). The amplitude is at
// least 1 (a smaller one is the default wave), so the swing past the target grows with it.
inline constexpr float kCurveDefaultOvershoot = 1.70158f;
inline constexpr float kCurveMinOvershoot = 0.0f, kCurveMaxOvershoot = 10.0f;
inline constexpr std::array<float, 2> kCurveDefaultElastic{1.0f, 0.3f};
inline constexpr float kCurveMinAmplitude = 1.0f, kCurveMaxAmplitude = 5.0f;
inline constexpr float kCurveMinPeriod = 0.05f, kCurveMaxPeriod = 2.0f;
[[nodiscard]] constexpr bool is_curve_back(CurveInterp i) noexcept { return i >= CurveInterp::EaseInBack && i <= CurveInterp::EaseInOutBack; }
[[nodiscard]] constexpr bool is_curve_elastic(CurveInterp i) noexcept {
    return i >= CurveInterp::EaseInElastic && i <= CurveInterp::EaseInOutElastic;
}
// True for the easing segments (everything after Cubic, including the parametric ones).
[[nodiscard]] constexpr bool is_curve_easing(CurveInterp i) noexcept { return i > CurveInterp::Cubic; }
// The easing's progress at `s` in [0, 1] (s is clamped): 0 at s = 0 and 1 at s = 1. Constant gives
// 0 until s reaches 1, Linear gives s, and Cubic (which needs slopes) gives the smoothstep.
// Steps and CubicBezier use their defaults here (one jump-end step; CSS `ease`).
[[nodiscard]] float curve_ease(CurveInterp i, float s) noexcept;
// The same with a back overshoot and an elastic [amplitude, period] (ADR-1442), clamped to their
// ranges; other easings ignore them. curve_ease(i, s) is this with the defaults.
[[nodiscard]] float curve_ease(CurveInterp i, float s, float overshoot, const std::array<float, 2>& elastic) noexcept;
// CSS steps(n, jump) at `s` in [0, 1] (clamped); n is raised to 1 (2 for None) and capped at kCurveMaxSteps.
[[nodiscard]] float curve_steps(std::uint32_t n, CurveStepJump jump, float s) noexcept;
// CSS cubic-bezier(x1, y1, x2, y2) at `s` in [0, 1] (clamped); x1 and x2 are clamped to [0, 1].
[[nodiscard]] float curve_cubic_bezier(const std::array<float, 4>& p, float s) noexcept;
// CSS linear() through `points` at `s` in [0, 1] (clamped): the y on the straight line between the
// points around s; where several points share an x, the last one wins (a jump). Points are assumed
// valid (see Curve::problems); fewer than two give s.
[[nodiscard]] float curve_points(const std::vector<CurvePoint>& points, float s) noexcept;
// A damped spring from 0 to 1 at `s` in [0, 1] (clamped), exactly 0 at s = 0 and 1 at s = 1;
// damping and frequency are clamped to their ranges.
[[nodiscard]] float curve_spring(float damping, float frequency, float s) noexcept;
// Reads the argument list of a CSS linear() easing ("0, 0.25 75%, 1", with or without the
// surrounding `linear(...)`) into points, filling missing inputs as CSS does (the first is 0, the
// last 1, runs between known inputs are spread evenly, and an input below an earlier one is raised
// to it); a stop with two percentages is two points. Fails with a message on bad syntax.
[[nodiscard]] Result<std::vector<CurvePoint>> parse_css_linear(std::string_view text);
// Writes points as a CSS linear() argument list ("0, 0.25 75%, 1 100%") that parse_css_linear reads back.
[[nodiscard]] std::string format_css_linear(const std::vector<CurvePoint>& points);
// How a key's slopes are chosen (the same rules as sequencer tangents, ADR-0190).
enum class CurveTangent : std::uint8_t {
    Auto,   // from the neighbouring keys, flat at peaks and limited so the curve does not
            // overshoot between keys (monotone, Fritsch-Carlson); flat at the first and last key
    Flat,   // zero slope on both sides
    User,   // `out_slope` on both sides (handles kept in line)
    Broken, // `in_slope` arriving and `out_slope` leaving, independently
};
// What the curve does before its first key (pre) and after its last key (post).
enum class CurveWrap : std::uint8_t {
    Clamp,    // hold the end key's value
    Loop,     // repeat the keyed range
    PingPong, // repeat it forwards then backwards
    Offset,   // repeat it, shifted by (last value - first value) per cycle, so a ramp keeps rising
};

[[nodiscard]] const char* to_string(CurveInterp i) noexcept;
[[nodiscard]] const char* to_string(CurveTangent t) noexcept;
[[nodiscard]] const char* to_string(CurveWrap w) noexcept;
[[nodiscard]] const char* to_string(CurveStepJump j) noexcept;
[[nodiscard]] std::optional<CurveStepJump> parse_curve_step_jump(std::string_view name) noexcept;
[[nodiscard]] std::optional<CurveInterp> parse_curve_interp(std::string_view name) noexcept;
[[nodiscard]] std::optional<CurveTangent> parse_curve_tangent(std::string_view name) noexcept;
[[nodiscard]] std::optional<CurveWrap> parse_curve_wrap(std::string_view name) noexcept;

struct CurveKey {
    float time{0};
    float value{0};
    CurveInterp interp{CurveInterp::Cubic};
    CurveTangent tangent{CurveTangent::Auto};
    float in_slope{0};  // used when tangent is Broken
    float out_slope{0}; // used when tangent is User or Broken
    float in_weight{kCurveDefaultWeight};  // arriving handle length, a fraction of the segment's time (ADR-1373)
    float out_weight{kCurveDefaultWeight}; // leaving handle length
    std::uint32_t steps{1};                       // Steps segments: the number of steps (ADR-1417)
    CurveStepJump jump{CurveStepJump::End};       // Steps segments: where the jumps fall
    std::array<float, 4> bezier{kCurveDefaultBezier}; // CubicBezier segments: x1, y1, x2, y2
    std::vector<CurvePoint> points = std::vector<CurvePoint>(kCurveDefaultPoints.begin(), kCurveDefaultPoints.end()); // Points segments (ADR-1440)
    std::array<float, 2> spring{kCurveDefaultSpring};    // Spring segments: damping ratio, oscillations
    float overshoot{kCurveDefaultOvershoot};            // back easings: how far past the ends they swing (ADR-1442)
    std::array<float, 2> elastic{kCurveDefaultElastic}; // elastic easings: amplitude, period
    [[nodiscard]] bool weighted() const noexcept { return in_weight != kCurveDefaultWeight || out_weight != kCurveDefaultWeight; }
    bool operator==(const CurveKey&) const = default;
};

struct CurveSlopes {
    float in{0}, out{0};
};

struct CurveChannel {
    std::string name{"value"};
    std::vector<CurveKey> keys; // ascending time, no two at the same time
    CurveWrap pre{CurveWrap::Clamp};
    CurveWrap post{CurveWrap::Clamp};

    // The value at `time` (0 when there are no keys), applying pre/post wrapping outside the keys.
    [[nodiscard]] float evaluate(float time) const noexcept;
    // The slopes the cubic segments arriving at and leaving key `i` use, after its tangent mode.
    [[nodiscard]] CurveSlopes slopes(std::size_t i) const noexcept;
    // Sorts keys by time (stable, so equal times keep their order).
    void sort();
    // Adds a key keeping the order; a key already at `time` (within 1e-6) is replaced. Returns its index.
    std::size_t insert(CurveKey key);
    // First and last key time; nullopt without keys.
    [[nodiscard]] std::optional<std::pair<float, float>> range() const noexcept;
    bool operator==(const CurveChannel&) const = default;
};

// Handle weights for several keys at once (ADR-1587). `in` sets the arriving handle of each key
// whose previous segment is Cubic, `out` the leaving handle of each key whose own segment is
// Cubic and has a next key; other sides, and a side left nullopt, keep their weight. Weights are
// clamped to [0.01, 1]; returns how many keys changed (0 for out-of-range indices or non-finite
// weights, which change nothing).
std::size_t set_curve_key_weights(CurveChannel& channel, std::span<const std::size_t> keys, std::optional<float> in,
                                  std::optional<float> out);
// Whether key `i` has a weightable arriving / leaving cubic handle.
[[nodiscard]] bool curve_key_has_in_handle(const CurveChannel& channel, std::size_t i) noexcept;
[[nodiscard]] bool curve_key_has_out_handle(const CurveChannel& channel, std::size_t i) noexcept;

class Curve {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    std::vector<CurveChannel> channels;

    [[nodiscard]] std::size_t channel(std::string_view name) const noexcept; // npos when absent
    // The first channel's value; 0 for a curve without channels.
    [[nodiscard]] float evaluate(float time) const noexcept;
    // Earliest first key and latest last key over all channels; nullopt without keys.
    [[nodiscard]] std::optional<std::pair<float, float>> range() const noexcept;
    // Every problem (channel count and names, key order, non-finite numbers, weights outside
    // (0, 1], step counts, bezier x outside [0, 1], points and spring parameters), each starting with
    // the channel name. Empty when the curve is valid.
    [[nodiscard]] std::vector<std::string> problems() const;
    bool operator==(const Curve&) const = default;
};

// A channel name is an identifier (`[A-Za-z_][A-Za-z0-9_]*`), so scripts can index by it.
[[nodiscard]] bool is_curve_channel_name(std::string_view name) noexcept;

// Parses a `.vcurve`. `name` prefixes error messages ("curves/falloff.vcurve: ..."). Keys are
// sorted by time; fails on bad JSON, a wrong format or newer version, an unknown field value, or
// any of Curve::problems().
[[nodiscard]] Result<Curve> parse_curve(std::string_view text, std::string_view name = "curve");
// Writes JSON that parse_curve reads back to the same curve (defaults left out).
[[nodiscard]] std::string write_curve(const Curve& curve);
// A new curve: one channel "value" from (0, 0) to (1, 1) with auto tangents.
[[nodiscard]] Curve default_curve();

} // namespace gamut::gameplay
