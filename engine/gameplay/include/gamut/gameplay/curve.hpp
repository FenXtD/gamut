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
#pragma once
#include "gamut/core/result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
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
};
inline constexpr std::size_t kCurveInterpCount = static_cast<std::size_t>(CurveInterp::CubicBezier) + 1;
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
// True for the easing segments (everything after Cubic, including Steps and CubicBezier).
[[nodiscard]] constexpr bool is_curve_easing(CurveInterp i) noexcept { return i > CurveInterp::Cubic; }
// The easing's progress at `s` in [0, 1] (s is clamped): 0 at s = 0 and 1 at s = 1. Constant gives
// 0 until s reaches 1, Linear gives s, and Cubic (which needs slopes) gives the smoothstep.
// Steps and CubicBezier use their defaults here (one jump-end step; CSS `ease`).
[[nodiscard]] float curve_ease(CurveInterp i, float s) noexcept;
// CSS steps(n, jump) at `s` in [0, 1] (clamped); n is raised to 1 (2 for None) and capped at kCurveMaxSteps.
[[nodiscard]] float curve_steps(std::uint32_t n, CurveStepJump jump, float s) noexcept;
// CSS cubic-bezier(x1, y1, x2, y2) at `s` in [0, 1] (clamped); x1 and x2 are clamped to [0, 1].
[[nodiscard]] float curve_cubic_bezier(const std::array<float, 4>& p, float s) noexcept;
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
    // (0, 1], step counts, bezier x outside [0, 1]), each starting with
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
