// SPDX-License-Identifier: Apache-2.0
// Curve assets: keyed float channels with tangents and wrapping (ADR-1158).
#include "gamut/gameplay/curve.hpp"

#include <doctest.h>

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
