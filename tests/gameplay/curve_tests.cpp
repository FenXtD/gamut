// SPDX-License-Identifier: Apache-2.0
// Curve assets: keyed float channels with tangents and wrapping (ADR-1158).
#include "gamut/gameplay/curve.hpp"

#include <doctest.h>

#include <array>
#include <cmath>
#include <ostream> // doctest prints std::string_view through operator<< (MSVC needs the full stream)
#include <string>

using namespace gamut;
using namespace gamut::gameplay;

namespace {

Curve parse_ok(std::string_view text) {
    auto r = parse_curve(text, "falloff.vcurve");
    if (!r) FAIL(r.error().message);
    return std::move(*r);
}

std::string parse_error(std::string_view text) {
    auto r = parse_curve(text, "falloff.vcurve");
    REQUIRE_FALSE(r.ok());
    return r.error().message;
}

CurveChannel linear(std::initializer_list<std::pair<float, float>> pts) {
    CurveChannel c;
    for (const auto& [t, v] : pts) c.keys.push_back(CurveKey{t, v, CurveInterp::Linear});
    return c;
}

} // namespace

TEST_CASE("curve: segments interpolate constant, linear and cubic") {
    CurveChannel c = linear({{0.0f, 0.0f}, {2.0f, 10.0f}});
    CHECK(c.evaluate(-1) == doctest::Approx(0));
    CHECK(c.evaluate(1) == doctest::Approx(5));
    CHECK(c.evaluate(3) == doctest::Approx(10));
    c.keys[0].interp = CurveInterp::Constant;
    CHECK(c.evaluate(1.99f) == doctest::Approx(0));
    CHECK(c.evaluate(2) == doctest::Approx(10));
    // Cubic with flat ends (auto tangents at the first and last key): smoothstep.
    c.keys[0].interp = CurveInterp::Cubic;
    CHECK(c.evaluate(1) == doctest::Approx(5));
    CHECK(c.evaluate(0.5f) == doctest::Approx(10 * (3 * 0.0625f - 2 * 0.015625f)));
    // User slope 5/s from (0,0) to (2,10) with a matching slope at the end: a straight line.
    c.keys[0].tangent = CurveTangent::User;
    c.keys[0].out_slope = 5;
    c.keys[1].tangent = CurveTangent::User;
    c.keys[1].out_slope = 5;
    CHECK(c.evaluate(0.5f) == doctest::Approx(2.5f));
    // Broken: the in slope at the end key is used arriving.
    c.keys[1].tangent = CurveTangent::Broken;
    c.keys[1].in_slope = 0;
    c.keys[1].out_slope = 100;
    CHECK(c.slopes(1).in == doctest::Approx(0));
    CHECK(c.slopes(1).out == doctest::Approx(100));
    CHECK(c.evaluate(1.9f) < 10.0f);
}

TEST_CASE("curve: auto tangents are monotone and flat at peaks") {
    CurveChannel c;
    c.keys = {CurveKey{0, 0}, CurveKey{1, 1}, CurveKey{2, 1.01f}, CurveKey{3, 5}};
    // Rising everywhere: no sample may fall outside its segment's two values.
    for (int i = 0; i < 300; ++i) {
        const float t = static_cast<float>(i) / 100.0f;
        const float v = c.evaluate(t);
        const float next = c.evaluate(t + 0.01f);
        CHECK(next >= v - 1e-5f);
    }
    CHECK(c.slopes(0).out == 0); // ends are flat
    CHECK(c.slopes(1).out > 0);
    // A peak is flat.
    CurveChannel peak;
    peak.keys = {CurveKey{0, 0}, CurveKey{1, 3}, CurveKey{2, 0}};
    CHECK(peak.slopes(1).in == 0);
    CHECK(peak.evaluate(0.5f) <= 3.0f);
    CHECK(peak.evaluate(1.5f) <= 3.0f);
}

TEST_CASE("curve: wrap modes before and after the keys") {
    CurveChannel c = linear({{1.0f, 0.0f}, {3.0f, 4.0f}});
    c.post = CurveWrap::Loop;
    CHECK(c.evaluate(4) == doctest::Approx(2));  // 4 -> 2 into the range
    CHECK(c.evaluate(6) == doctest::Approx(2));
    c.post = CurveWrap::PingPong;
    CHECK(c.evaluate(4) == doctest::Approx(2));   // backwards: 3 - 1 = 2 -> value 2
    CHECK(c.evaluate(4.5f) == doctest::Approx(1)); // 1.5 back from 3 -> t 1.5 -> 1
    CHECK(c.evaluate(5.5f) == doctest::Approx(1)); // forwards again: t 1.5
    c.post = CurveWrap::Offset;
    CHECK(c.evaluate(4) == doctest::Approx(6));   // one cycle up: 2 + 4
    CHECK(c.evaluate(7) == doctest::Approx(12));  // three cycles past t 1: 0 + 3 x 4
    c.pre = CurveWrap::Loop;
    CHECK(c.evaluate(0) == doctest::Approx(2));   // 0 -> t 2
    c.pre = CurveWrap::Clamp;
    CHECK(c.evaluate(-50) == doctest::Approx(0));
    CurveChannel empty;
    CHECK(empty.evaluate(1) == 0);
    CurveChannel one = linear({{2.0f, 7.0f}});
    one.post = CurveWrap::Loop;
    CHECK(one.evaluate(10) == doctest::Approx(7));
}

TEST_CASE("curve: files round trip with defaults left out") {
    const Curve c = parse_ok(R"({"format": "gamut.curve", "version": 1, "channels": [
        {"name": "r", "post": "pingpong", "keys": [{"t": 1, "v": 0.5}, {"t": 0, "v": 0, "interp": "linear"}]},
        {"name": "g", "keys": [{"t": 0, "v": 1, "tangent": "broken", "in": -2, "out": 3}]}]})");
    REQUIRE(c.channels.size() == 2);
    CHECK(c.channels[0].keys[0].time == 0); // sorted on read
    CHECK(c.channels[0].keys[0].interp == CurveInterp::Linear);
    CHECK(c.channels[0].post == CurveWrap::PingPong);
    CHECK(c.channels[1].keys[0].in_slope == -2);
    CHECK(c.channel("g") == 1);
    CHECK(c.channel("b") == Curve::npos);
    const auto range = c.range();
    REQUIRE(range);
    CHECK(range->first == 0);
    CHECK(range->second == 1);
    const std::string text = write_curve(c);
    CHECK(text.find("\"interp\": \"cubic\"") == std::string::npos);
    CHECK(parse_ok(text) == c);
    CHECK(parse_ok(write_curve(default_curve())) == default_curve());
    CHECK(default_curve().evaluate(0.5f) == doctest::Approx(0.5f));
}

TEST_CASE("curve: slopes a tangent mode does not use are dropped on load (ADR-1336)") {
    // Found by tools/fuzz/text_formats_fuzz: an auto key with slopes kept them in memory, but
    // write_curve leaves them out, so loading the saved file gave a different curve.
    const Curve c = parse_ok(R"({"format": "gamut.curve", "version": 1, "channels": [{"name": "value", "keys": [
        {"t": 0, "v": 0, "in": -3, "out": 2}, {"t": 1, "v": 1, "tangent": "user", "in": 5, "out": 4},
        {"t": 2, "v": 0, "tangent": "broken", "in": -1, "out": 6}, {"t": 3, "v": 2, "tangent": "flat", "out": 9}]}]})");
    const auto& k = c.channels[0].keys;
    REQUIRE(k.size() == 4);
    CHECK(k[0].in_slope == 0.0f);
    CHECK(k[0].out_slope == 0.0f);
    CHECK(k[1].in_slope == 0.0f);
    CHECK(k[1].out_slope == 4.0f);
    CHECK(k[2].in_slope == -1.0f);
    CHECK(k[2].out_slope == 6.0f);
    CHECK(k[3].out_slope == 0.0f);
    CHECK(parse_ok(write_curve(c)) == c);
}

TEST_CASE("curve: bad files fail with the file and the reason") {
    CHECK(parse_error("{").find("falloff.vcurve") == 0);
    CHECK(parse_error(R"({"format": "gamut.sequence", "channels": []})").find("not a curve") != std::string::npos);
    CHECK(parse_error(R"({"version": 9, "channels": [{"keys": []}]})").find("newer") != std::string::npos);
    CHECK(parse_error(R"({"channels": []})").find("at least one channel") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"name": "a b"}]})").find("channel 'a b'") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"name": "x"}, {"name": "x"}]})").find("used twice") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0}]}]})").find("key 1: needs 't'") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": "x"}]}]})").find("finite number") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "bounce"}]}]})").find("unknown interp 'bounce'") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"post": "mirror", "keys": []}]})").find("unknown post 'mirror'") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 1, "v": 0}, {"t": 1, "v": 2}]}]})").find("same time") != std::string::npos);
    // Finite as a double but infinite as a float (ADR-1318).
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 1e39}]}]})").find("finite number") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": -1e300, "v": 0}]}]})").find("finite number") != std::string::npos);
}

TEST_CASE("curve: insert keeps keys ordered and replaces a key at the same time") {
    CurveChannel c = linear({{0.0f, 0.0f}, {2.0f, 2.0f}});
    CHECK(c.insert(CurveKey{1, 5}) == 1);
    CHECK(c.insert(CurveKey{3, 1}) == 3);
    CHECK(c.insert(CurveKey{-1, 1}) == 0);
    CHECK(c.insert(CurveKey{1, 9}) == 2);
    REQUIRE(c.keys.size() == 5);
    CHECK(c.keys[2].value == 9);
    CHECK(parse_curve_wrap("ping_pong") == CurveWrap::PingPong);
    CHECK(std::string(to_string(CurveTangent::Broken)) == "broken");
}

TEST_CASE("curve: weighted handles shape cubic segments as a Bezier in time (ADR-1373)") {
    CurveChannel c;
    c.keys = {CurveKey{0, 0, CurveInterp::Cubic, CurveTangent::User, 0, 0}, CurveKey{2, 10, CurveInterp::Cubic, CurveTangent::User, 0, 0}};
    // Unweighted handles are the Hermite curve: smoothstep with flat ends.
    const float hermite = c.evaluate(0.5f);
    CHECK(hermite == doctest::Approx(10 * (3 * 0.0625f - 2 * 0.015625f)));
    CHECK_FALSE(c.keys[0].weighted());
    // Weights of exactly 1/3 on both sides set explicitly give the same values.
    c.keys[0].out_weight = kCurveDefaultWeight;
    CHECK(c.evaluate(0.5f) == hermite);

    // A long leaving handle on a flat key holds the value low for longer; a short one rises sooner.
    c.keys[0].out_weight = 0.9f;
    CHECK(c.keys[0].weighted());
    const float slow = c.evaluate(0.5f);
    c.keys[0].out_weight = 0.05f;
    const float fast = c.evaluate(0.5f);
    CHECK(slow < hermite);
    CHECK(fast > hermite);
    // The ends are still the keys, and the curve stays inside the flat-handle hull.
    for (const float w : {0.01f, 0.2f, 0.5f, 1.0f}) {
        c.keys[0].out_weight = w;
        c.keys[1].in_weight = 1.0f - w * 0.5f;
        CHECK(c.evaluate(0) == doctest::Approx(0));
        CHECK(c.evaluate(2) == doctest::Approx(10));
        float prev = -1;
        for (int i = 0; i <= 200; ++i) {
            const float v = c.evaluate(2.0f * static_cast<float>(i) / 200.0f);
            CHECK(v >= prev - 1e-4f); // flat handles: never goes back down
            CHECK(v >= -1e-4f);
            CHECK(v <= 10 + 1e-4f);
            prev = v;
        }
    }

    // Against an independent evaluation: sample the Bezier densely by its parameter and compare
    // the curve's value at each sample's time.
    c.keys[0].tangent = CurveTangent::Broken;
    c.keys[0].out_slope = 12;
    c.keys[0].out_weight = 0.7f;
    c.keys[1].tangent = CurveTangent::Broken;
    c.keys[1].in_slope = -4;
    c.keys[1].in_weight = 0.25f;
    const double h = 2, w0 = 0.7, w1 = 0.25;
    const double px[4] = {0, w0 * h, h - w1 * h, h};
    const double py[4] = {0, 12 * w0 * h, 10 + 4 * w1 * h, 10};
    for (int i = 1; i < 50; ++i) {
        const double u = i / 50.0, v = 1 - u;
        const double x = v * v * v * px[0] + 3 * v * v * u * px[1] + 3 * v * u * u * px[2] + u * u * u * px[3];
        const double y = v * v * v * py[0] + 3 * v * v * u * py[1] + 3 * v * u * u * py[2] + u * u * u * py[3];
        CHECK(c.evaluate(static_cast<float>(x)) == doctest::Approx(y).epsilon(1e-4));
    }
}

TEST_CASE("curve: weights round trip, default weights are left out and bad weights fail (ADR-1373)") {
    Curve c = default_curve();
    c.channels[0].keys[0].out_weight = 0.75f;
    c.channels[0].keys[1].in_weight = 0.125f;
    const std::string text = write_curve(c);
    CHECK(text.find("\"out_w\"") != std::string::npos);
    CHECK(text.find("\"in_w\"") != std::string::npos);
    const Curve back = parse_ok(text);
    CHECK(back == c);
    CHECK(write_curve(default_curve()).find("_w\"") == std::string::npos);

    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0, "out_w": 0}, {"t": 1, "v": 1}]}]})").find("handle weight outside 0 to 1") !=
          std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0}, {"t": 1, "v": 1, "in_w": 1.5}]}]})").find("handle weight") != std::string::npos);
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0, "in_w": "x"}]}]})").find("'in_w' must be a finite number") != std::string::npos);
}

TEST_CASE("curve: easing segments follow the standard easing functions (ADR-1391)") {
    // Reference values from the easings.net definitions, computed independently in double.
    struct Ref {
        CurveInterp interp;
        double at_quarter, at_half, at_three_quarters;
    };
    const double pi = 3.14159265358979323846;
    const double c1 = 1.70158, c2 = c1 * 1.525, c3 = c1 + 1;
    const Ref refs[] = {
        {CurveInterp::EaseInSine, 1 - std::cos(0.25 * pi / 2), 1 - std::cos(0.5 * pi / 2), 1 - std::cos(0.75 * pi / 2)},
        {CurveInterp::EaseOutSine, std::sin(0.25 * pi / 2), std::sin(0.5 * pi / 2), std::sin(0.75 * pi / 2)},
        {CurveInterp::EaseInOutSine, -(std::cos(pi * 0.25) - 1) / 2, 0.5, -(std::cos(pi * 0.75) - 1) / 2},
        {CurveInterp::EaseInQuad, 0.0625, 0.25, 0.5625},
        {CurveInterp::EaseOutQuad, 0.4375, 0.75, 0.9375},
        {CurveInterp::EaseInOutQuad, 0.125, 0.5, 0.875},
        {CurveInterp::EaseInCubic, 0.015625, 0.125, 0.421875},
        {CurveInterp::EaseOutCubic, 0.578125, 0.875, 0.984375},
        {CurveInterp::EaseInOutCubic, 0.0625, 0.5, 0.9375},
        {CurveInterp::EaseInQuart, std::pow(0.25, 4), std::pow(0.5, 4), std::pow(0.75, 4)},
        {CurveInterp::EaseOutQuint, 1 - std::pow(0.75, 5), 1 - std::pow(0.5, 5), 1 - std::pow(0.25, 5)},
        {CurveInterp::EaseInExpo, std::pow(2, 10 * 0.25 - 10), std::pow(2, 10 * 0.5 - 10), std::pow(2, 10 * 0.75 - 10)},
        {CurveInterp::EaseOutExpo, 1 - std::pow(2, -10 * 0.25), 1 - std::pow(2, -10 * 0.5), 1 - std::pow(2, -10 * 0.75)},
        {CurveInterp::EaseInOutExpo, std::pow(2, 20 * 0.25 - 10) / 2, 0.5, (2 - std::pow(2, -20 * 0.75 + 10)) / 2},
        {CurveInterp::EaseInCirc, 1 - std::sqrt(1 - 0.0625), 1 - std::sqrt(0.75), 1 - std::sqrt(1 - 0.5625)},
        {CurveInterp::EaseOutCirc, std::sqrt(1 - 0.5625), std::sqrt(0.75), std::sqrt(1 - 0.0625)},
        {CurveInterp::EaseInBack, c3 * 0.015625 - c1 * 0.0625, c3 * 0.125 - c1 * 0.25, c3 * 0.421875 - c1 * 0.5625},
        {CurveInterp::EaseOutBack, 1 + c3 * std::pow(-0.75, 3) + c1 * std::pow(-0.75, 2), 1 + c3 * std::pow(-0.5, 3) + c1 * 0.25,
         1 + c3 * std::pow(-0.25, 3) + c1 * 0.0625},
        {CurveInterp::EaseInOutBack, (0.25 * ((c2 + 1) * 0.5 - c2)) / 2, 0.5, (0.25 * (-(c2 + 1) * 0.5 + c2) + 2) / 2},
        {CurveInterp::EaseInOutElastic, -std::pow(2, 20 * 0.25 - 10) * std::sin((20 * 0.25 - 11.125) * (2 * pi / 4.5)) / 2, 0.5,
         std::pow(2, -20 * 0.75 + 10) * std::sin((20 * 0.75 - 11.125) * (2 * pi / 4.5)) / 2 + 1},
        {CurveInterp::EaseOutElastic, std::pow(2, -2.5) * std::sin((2.5 - 0.75) * (2 * pi / 3)) + 1,
         std::pow(2, -5.0) * std::sin((5 - 0.75) * (2 * pi / 3)) + 1, std::pow(2, -7.5) * std::sin((7.5 - 0.75) * (2 * pi / 3)) + 1},
        {CurveInterp::EaseOutBounce, 7.5625 * 0.0625, 7.5625 * std::pow(0.5 - 1.5 / 2.75, 2) + 0.75,
         7.5625 * std::pow(0.75 - 2.25 / 2.75, 2) + 0.9375},
        {CurveInterp::EaseInBounce, 1 - (7.5625 * std::pow(0.75 - 2.25 / 2.75, 2) + 0.9375),
         1 - (7.5625 * std::pow(0.5 - 1.5 / 2.75, 2) + 0.75), 1 - 7.5625 * 0.0625},
    };
    for (const Ref& r : refs) {
        const std::string name = to_string(r.interp);
        CAPTURE(name);
        CHECK(curve_ease(r.interp, 0) == 0.0f);
        CHECK(curve_ease(r.interp, 1) == 1.0f);
        CHECK(curve_ease(r.interp, 0.25f) == doctest::Approx(r.at_quarter).epsilon(1e-5));
        CHECK(curve_ease(r.interp, 0.5f) == doctest::Approx(r.at_half).epsilon(1e-5));
        CHECK(curve_ease(r.interp, 0.75f) == doctest::Approx(r.at_three_quarters).epsilon(1e-5));
    }

    // In a channel, the easing runs between the two keys' values over the segment's time and
    // ignores tangents and weights.
    CurveChannel c = linear({{1.0f, 10.0f}, {3.0f, 30.0f}});
    c.keys[0].interp = CurveInterp::EaseInQuad;
    c.keys[0].tangent = CurveTangent::User;
    c.keys[0].out_slope = 100;
    c.keys[0].out_weight = 0.9f;
    CHECK(c.evaluate(1) == doctest::Approx(10));
    CHECK(c.evaluate(2) == doctest::Approx(15)); // 10 + 20 * 0.5^2
    CHECK(c.evaluate(2.5f) == doctest::Approx(10 + 20 * 0.5625));
    CHECK(c.evaluate(3) == doctest::Approx(30));
    // Back overshoots on purpose; a falling segment eases the same way.
    c.keys[0].interp = CurveInterp::EaseInBack;
    CHECK(c.evaluate(1.5f) < 10.0f);
    c.keys[1].value = -10;
    c.keys[0].interp = CurveInterp::EaseOutCubic;
    CHECK(c.evaluate(2) == doctest::Approx(10 - 20 * 0.875));

    // Every easing is continuous at the keys and the in-out forms are symmetric about the middle.
    for (std::size_t n = static_cast<std::size_t>(CurveInterp::EaseInSine); n <= static_cast<std::size_t>(CurveInterp::EaseInOutBounce); ++n) {
        const auto i = static_cast<CurveInterp>(n);
        const std::string name = to_string(i);
        CAPTURE(name);
        CHECK(is_curve_easing(i));
        // circ has an infinite slope at its ends (sqrt), so the distance is small enough for it.
        CHECK(std::abs(curve_ease(i, 1e-6f)) < 2e-3f);
        CHECK(std::abs(curve_ease(i, 1 - 1e-6f) - 1) < 2e-3f);
        CHECK(curve_ease(i, -5) == 0.0f);
        CHECK(curve_ease(i, 7) == 1.0f);
        if ((n - static_cast<std::size_t>(CurveInterp::EaseInSine)) % 3 == 2)
            for (float s : {0.1f, 0.3f, 0.45f})
                CHECK(curve_ease(i, s) + curve_ease(i, 1 - s) == doctest::Approx(1).epsilon(1e-5));
    }
    CHECK_FALSE(is_curve_easing(CurveInterp::Cubic));
}

TEST_CASE("curve: easing names parse, round trip and unknown ones are rejected (ADR-1391)") {
    for (std::size_t n = 0; n < kCurveInterpCount; ++n) {
        const auto i = static_cast<CurveInterp>(n);
        const auto back = parse_curve_interp(to_string(i));
        REQUIRE(back.has_value());
        CHECK(*back == i);
    }
    const Curve c = parse_ok(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "ease_out_bounce"}, {"t": 1, "v": 1}]}]})");
    CHECK(c.channels[0].keys[0].interp == CurveInterp::EaseOutBounce);
    CHECK(c.evaluate(0.5f) == doctest::Approx(7.5625 * std::pow(0.5 - 1.5 / 2.75, 2) + 0.75));
    const std::string text = write_curve(c);
    CHECK(text.find("\"ease_out_bounce\"") != std::string::npos);
    CHECK(parse_ok(text) == c);
    const std::string e = parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "ease_sideways"}]}]})");
    CHECK(e.find("unknown interp 'ease_sideways'") != std::string::npos);
    CHECK(e.find("ease_in_out_sine") != std::string::npos);
}

TEST_CASE("curve: steps segments follow CSS steps() (ADR-1417)") {
    // CSS Easing Functions Level 1 examples: steps(4, jump-end) at 0.3 is 0.25, jump-start 0.5,
    // jump-none (3 jumps) 1/3, jump-both (5 jumps) 0.4.
    CHECK(curve_steps(4, CurveStepJump::End, 0.3f) == doctest::Approx(0.25));
    CHECK(curve_steps(4, CurveStepJump::Start, 0.3f) == doctest::Approx(0.5));
    CHECK(curve_steps(4, CurveStepJump::None, 0.3f) == doctest::Approx(1.0 / 3.0));
    CHECK(curve_steps(4, CurveStepJump::Both, 0.3f) == doctest::Approx(0.4));
    for (auto j : {CurveStepJump::End, CurveStepJump::None}) CHECK(curve_steps(4, j, 0.0f) == 0.0f);
    CHECK(curve_steps(4, CurveStepJump::Start, 0.0f) == doctest::Approx(0.25));
    CHECK(curve_steps(4, CurveStepJump::Both, 0.0f) == doctest::Approx(0.2));
    CHECK(curve_steps(4, CurveStepJump::End, 0.999f) == doctest::Approx(0.75));
    CHECK(curve_steps(4, CurveStepJump::Start, 0.999f) == doctest::Approx(1.0));
    for (auto j : {CurveStepJump::End, CurveStepJump::Start, CurveStepJump::None, CurveStepJump::Both}) {
        CHECK(curve_steps(3, j, 1.0f) == 1.0f);
        CHECK(curve_steps(3, j, 5.0f) == 1.0f);
        CHECK(curve_steps(3, j, std::nanf("")) == curve_steps(3, j, 0.0f));
        // Never leaves [0, 1] and never goes backwards.
        float last = -1;
        for (int k = 0; k <= 100; ++k) {
            const float y = curve_steps(3, j, k / 100.0f);
            CHECK(y >= last);
            CHECK(y >= 0.0f);
            CHECK(y <= 1.0f);
            last = y;
        }
    }
    CHECK(curve_steps(0, CurveStepJump::End, 0.5f) == 0.0f);                  // raised to one step
    CHECK(curve_steps(1, CurveStepJump::None, 0.75f) == doctest::Approx(1.0)); // raised to two

    // In a channel: a staircase from 10 to 30 over two seconds in four steps.
    Curve c = parse_ok(R"({"channels": [{"keys": [{"t": 1, "v": 10, "interp": "steps", "steps": 4},
                                                  {"t": 3, "v": 30}]}]})");
    CHECK(c.channels[0].keys[0].steps == 4u);
    CHECK(c.evaluate(1.0f) == doctest::Approx(10));
    CHECK(c.evaluate(1.4f) == doctest::Approx(10));
    CHECK(c.evaluate(1.6f) == doctest::Approx(15));
    CHECK(c.evaluate(2.9f) == doctest::Approx(25));
    CHECK(c.evaluate(3.0f) == doctest::Approx(30));
}

TEST_CASE("curve: cubic bezier segments follow CSS cubic-bezier() (ADR-1417)") {
    // Linear control points give the identity.
    for (float s : {0.1f, 0.5f, 0.9f}) CHECK(curve_cubic_bezier({0, 0, 1, 1}, s) == doctest::Approx(s).epsilon(1e-5));
    // ease-in-out is symmetric about the middle and passes through it.
    const std::array<float, 4> in_out{0.42f, 0, 0.58f, 1};
    CHECK(curve_cubic_bezier(in_out, 0.5f) == doctest::Approx(0.5).epsilon(1e-5));
    for (float s : {0.1f, 0.3f}) CHECK(curve_cubic_bezier(in_out, s) + curve_cubic_bezier(in_out, 1 - s) == doctest::Approx(1).epsilon(1e-5));
    // CSS `ease` at the midpoint, as browsers compute it (about 0.8024).
    CHECK(curve_cubic_bezier(kCurveDefaultBezier, 0.5f) == doctest::Approx(0.8024).epsilon(1e-3));
    CHECK(curve_ease(CurveInterp::CubicBezier, 0.5f) == curve_cubic_bezier(kCurveDefaultBezier, 0.5f));
    // An independent check: pick u, compute (x, y) directly, then sample at x.
    const std::array<float, 4> p{0.3f, -0.4f, 0.7f, 1.6f};
    for (double u : {0.2, 0.5, 0.8}) {
        const double v = 1 - u;
        const double x = 3 * v * v * u * p[0] + 3 * v * u * u * p[2] + u * u * u;
        const double y = 3 * v * v * u * p[1] + 3 * v * u * u * p[3] + u * u * u;
        CHECK(curve_cubic_bezier(p, static_cast<float>(x)) == doctest::Approx(y).epsilon(1e-4));
    }
    CHECK(curve_cubic_bezier(p, 0) == 0.0f);
    CHECK(curve_cubic_bezier(p, 1) == 1.0f);
    CHECK(curve_cubic_bezier(p, -3) == 0.0f);
    // y outside [0, 1] overshoots, like CSS back-style curves.
    bool over = false;
    for (int k = 1; k < 100; ++k) over |= curve_cubic_bezier({0.3f, 0, 0.7f, 1.6f}, k / 100.0f) > 1.0f;
    CHECK(over);

    Curve c = parse_ok(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": [0.42, 0, 0.58, 1]},
                                                  {"t": 2, "v": 10}]}]})");
    CHECK(c.evaluate(1.0f) == doctest::Approx(5).epsilon(1e-4));
    CHECK(c.evaluate(0.5f) == doctest::Approx(10 * curve_cubic_bezier(in_out, 0.25f)));
}

TEST_CASE("curve: steps and bezier fields parse, round trip and bad values fail (ADR-1417)") {
    const Curve c = parse_ok(R"({"channels": [{"keys": [
        {"t": 0, "v": 0, "interp": "steps", "steps": 3, "jump": "jump-both"},
        {"t": 1, "v": 1, "interp": "cubic_bezier", "bezier": [0.1, -0.5, 0.9, 1.5]},
        {"t": 2, "v": 0, "steps": 9, "bezier": [0, 0, 1, 1]},
        {"t": 3, "v": 1}]}]})");
    const auto& k = c.channels[0].keys;
    CHECK(k[0].jump == CurveStepJump::Both);
    CHECK(k[1].bezier[1] == doctest::Approx(-0.5));
    // Parameters of another segment mode are dropped, so the file loads, saves and loads the same.
    CHECK(k[2].steps == 1u);
    CHECK(k[2].bezier == kCurveDefaultBezier);
    const std::string text = write_curve(c);
    CHECK(text.find("\"both\"") != std::string::npos);
    std::size_t steps_words = 0;
    for (std::size_t at = text.find("\"steps\""); at != std::string::npos; at = text.find("\"steps\"", at + 1)) ++steps_words;
    CHECK(steps_words == 2); // the steps key's interp and its count; the cubic key writes neither
    CHECK(parse_ok(text) == c);
    CHECK(parse_ok(write_curve(parse_ok(text))) == c);
    // A steps segment without "steps" is one jump-end step.
    CHECK(parse_ok(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps"}, {"t": 1, "v": 1}]}]})").evaluate(0.99f) == 0.0f);

    for (const char* bad : {
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 0}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 2.5}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 1e12}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": "4"}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 1, "jump": "none"}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "jump": "sideways"}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": [0, 0, 1]}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": [1.5, 0, 0.5, 1]}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": [0.5, 0, -0.1, 1]}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": [0.5, "a", 0.5, 1]}]}]})",
             R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "cubic_bezier", "bezier": 4}]}]})",
         }) {
        CAPTURE(bad);
        CHECK_FALSE(parse_curve(bad, "c.vcurve").ok());
    }
    CHECK(parse_error(R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 0}]}]})").find("'steps' must be a whole number") != std::string::npos);
    // Values set in code are checked too.
    Curve bad = default_curve();
    bad.channels[0].keys[0].interp = CurveInterp::CubicBezier;
    bad.channels[0].keys[0].bezier = {2, 0, 0.5f, 1};
    CHECK_FALSE(bad.problems().empty());
    bad.channels[0].keys[0].interp = CurveInterp::Steps;
    bad.channels[0].keys[0].steps = 0;
    CHECK_FALSE(bad.problems().empty());
}
