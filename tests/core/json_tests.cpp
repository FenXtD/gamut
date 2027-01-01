// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ostream>
#include <string>
#include <limits>

using namespace gamut;

TEST_CASE("json: parse and access nested values") {
    auto r = json::parse(R"({"name":"Hero","hp":100,"pos":[1.5,-2,3e2],"tags":{"a":true,"b":null}})");
    REQUIRE(r.ok());
    const json::Value& v = *r;
    CHECK(v["name"].as_string() == "Hero");
    CHECK(v["hp"].as_int() == 100);
    CHECK(v["pos"][1].as_number() == -2.0);
    CHECK(v["pos"][2].as_number() == 300.0);
    CHECK(v["tags"]["a"].as_bool());
    CHECK(v["tags"]["b"].is_null());
    CHECK(v["missing"]["deeper"].is_null());
}

TEST_CASE("json: round trip preserves order and values") {
    json::Value v = json::Value::object();
    v.set("z", 1);
    v.set("a", "text \"quoted\"\n");
    v.set("f", 0.1);
    json::Value arr = json::Value::array();
    arr.push(1);
    arr.push(json::Value::object());
    v.set("arr", arr);
    const std::string text = json::stringify(v);
    auto back = json::parse(text);
    REQUIRE(back.ok());
    CHECK(*back == v);
    CHECK(back->as_object()[0].first == "z");
    CHECK(json::stringify(*back) == text);
}

TEST_CASE("json: unicode escapes decode to UTF-8") {
    auto r = json::parse(R"("\u00e9\ud83d\ude00")");
    REQUIRE(r.ok());
    CHECK(r->as_string() == "\xc3\xa9\xf0\x9f\x98\x80");
}

TEST_CASE("json: malformed input is rejected with location") {
    for (const char* bad : {"{", "[1,]", "{\"a\" 1}", "tru", "\"unterminated", "01x", "{} extra", "[\"\\q\"]", "\"\\ud800\""}) {
        auto r = json::parse(bad);
        CHECK_FALSE(r.ok());
        if (!r.ok()) {
            CHECK(r.error().code == ErrorCode::ParseError);
            CHECK(r.error().message.find("JSON 1:") == 0);
        }
    }
}

TEST_CASE("json: depth and size limits protect against hostile input") {
    std::string deep(1000, '[');
    deep += std::string(1000, ']');
    CHECK_FALSE(json::parse(deep).ok());
    json::ParseLimits limits;
    limits.max_bytes = 4;
    CHECK(json::parse("[1,2,3]", limits).error().code == ErrorCode::LimitExceeded);
}

TEST_CASE("json: the value limit counts every element and member, nested or not") {
    json::ParseLimits limits;
    limits.max_values = 4; // the root counts too
    CHECK(json::parse("[1,2,3]", limits).ok());
    CHECK_FALSE(json::parse("[1,2,3,4]", limits).ok());
    CHECK(json::parse(R"({"a":1,"b":[2]})", limits).ok());
    auto r = json::parse(R"({"a":[[1],[2]]})", limits);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("number of values") != std::string::npos);
    // The default allows large documents: a million numbers parse.
    std::string big = "[0";
    for (int i = 1; i < 1'000'000; ++i) big += ",0";
    big += "]";
    auto ok = json::parse(big);
    REQUIRE(ok.ok());
    CHECK(ok->size() == 1'000'000);
}

TEST_CASE("json: copy-on-write isolates copies") {
    json::Value a = json::Value::object();
    a.set("x", 1);
    json::Value b = a;
    b.set("x", 2);
    CHECK(a["x"].as_int() == 1);
    CHECK(b["x"].as_int() == 2);
}

TEST_CASE("json: line comments tolerated") {
    auto r = json::parse("{\n // comment\n \"a\": 1 // trailing\n}");
    REQUIRE(r.ok());
    CHECK((*r)["a"].as_int() == 1);
}

TEST_CASE("json: as_int saturates out-of-range numbers instead of overflowing") {
    using gamut::json::Value;
    CHECK(Value(1e300).as_int() == INT64_MAX);
    CHECK(Value(-1e300).as_int() == INT64_MIN);
    CHECK(Value(9.3e18).as_int() == INT64_MAX);
    CHECK(Value(-2.9).as_int() == -2);
    CHECK(Value(42.0).as_int(7) == 42);
    CHECK(Value(std::numeric_limits<double>::quiet_NaN()).as_int(7) == 7);
    CHECK(Value("12").as_int(7) == 7);
    auto parsed = gamut::json::parse("[1e400, -1e400]");
    if (parsed.ok()) { // whatever the parser does with overflowing literals, as_int stays defined
        (void)(*parsed)[0].as_int();
        (void)(*parsed)[1].as_int();
    }
}

// ADR-1941: narrowing a double past FLT_MAX is undefined behaviour; as_float saturates to
// infinity so finiteness validators (ADR-1318) keep rejecting 1e300.
TEST_CASE("json: as_float saturates out-of-range numbers to infinity") {
    using gamut::json::Value;
    // Route literals through a volatile so MSVC cannot constant-fold the saturating narrowing
    // and raise C4756 (overflow in constant arithmetic), which /WX turns into an error.
    const auto num = [](double d) {
        volatile double v = d;
        return Value(static_cast<double>(v));
    };
    constexpr float inf = std::numeric_limits<float>::infinity();
    constexpr float fmax = std::numeric_limits<float>::max();
    CHECK(num(1e300).as_float() == inf);
    CHECK(num(-1e300).as_float() == -inf);
    CHECK(num(1e39).as_float() == inf);
    CHECK(num(static_cast<double>(fmax)).as_float() == fmax);
    CHECK(num(-static_cast<double>(fmax)).as_float() == -fmax);
    CHECK(num(std::numeric_limits<double>::infinity()).as_float() == inf);
    CHECK(num(1e-300).as_float() == 0.0f); // underflow is defined and rounds to zero
    CHECK(num(0.5).as_float() == 0.5f);
    CHECK(std::isnan(Value(std::numeric_limits<double>::quiet_NaN()).as_float(7.0f)));
    CHECK(Value("1.5").as_float(7.0f) == 7.0f);
    auto parsed = gamut::json::parse("[1e300, -1e300, 3.5]");
    REQUIRE(parsed.ok());
    CHECK_FALSE(std::isfinite((*parsed)[0].as_float()));
    CHECK_FALSE(std::isfinite((*parsed)[1].as_float()));
    CHECK((*parsed)[2].as_float() == 3.5f);
}

TEST_CASE("json: escaped and plain runs round trip; Value stays compact") {
    static_assert(sizeof(json::Value) <= 32, "json::Value grew: documents use one per number");
    const std::string tricky = std::string("plain \"quoted\" back\\slash\ttab\nline ") + '\x01' + " end\x7f caf\xc3\xa9";
    json::Value doc = json::Value::object();
    doc.set("s", tricky);
    doc.set("t", true);
    doc.set("f", false);
    doc.set("n", -1234567.0);
    doc.set("big", 9007199254740991.0);
    doc.set("x", 0.1);
    for (const bool pretty : {true, false}) {
        const std::string text = json::stringify(doc, pretty);
        CHECK(text.find("\\u0001") != std::string::npos);
        auto back = json::parse(text);
        REQUIRE(back.ok());
        CHECK((*back)["s"].as_string() == tricky);
        CHECK((*back)["t"].as_bool());
        CHECK_FALSE((*back)["f"].as_bool(true));
        CHECK((*back)["n"].as_int() == -1234567);
        CHECK((*back)["big"].as_int() == 9007199254740991);
        CHECK((*back)["x"].as_number() == 0.1);
        CHECK(*back == doc);
    }
    // Strings that are only an escape, or end with one, keep every character.
    auto only = json::parse(R"(["\n", "a\\", "\"b\"", ""])");
    REQUIRE(only.ok());
    CHECK((*only)[0].as_string() == "\n");
    CHECK((*only)[1].as_string() == "a\\");
    CHECK((*only)[2].as_string() == "\"b\"");
    CHECK((*only)[3].as_string().empty());
    // A copy is equal to its source and still isolated from later edits.
    json::Value copy = doc;
    CHECK(copy == doc);
    copy.set("s", "changed");
    CHECK(doc["s"].as_string() == tricky);
}

// ADR-1005: the number fast path and the word-at-a-time string scan must give exactly what the
// general paths give.
TEST_CASE("json: fast number path matches from_chars bit for bit") {
    const char* cases[] = {"0", "-0", "7", "-12", "1.5", "-0.25", "0.1", "0.3", "3.14159", "123456789012345",
                           "9007199254740992", "9007199254740993", "0.7234567403793335", "1234567890123456789",
                           "12345678901234567890", "0.0000000000000000000001", "0.00000000000000000000001",
                           "1e5", "2.5E-3", "01", "-0.0", "4503599627370497.5"};
    for (const char* c : cases) {
        CAPTURE(c);
        auto r = json::parse(c);
        REQUIRE(r.ok());
        double ref = 0;
        const std::string_view sv(c);
        REQUIRE(std::from_chars(sv.data(), sv.data() + sv.size(), ref).ec == std::errc());
        const double got = r->as_number();
        CHECK(std::memcmp(&got, &ref, sizeof got) == 0);
    }
    for (const char* bad : {"-", "1.2.3", "1-2", "--1", "1e", "0x10"}) {
        CAPTURE(bad);
        CHECK_FALSE(json::parse(bad).ok());
    }
}

TEST_CASE("json: strings around eight-byte boundaries round trip") {
    for (std::size_t len = 0; len < 40; ++len) {
        for (const char special : {'"', '\\', '\n', '\x01', 'a'}) {
            for (std::size_t at = 0; at <= len; ++at) {
                std::string s(len, 'x');
                if (at < len) s[at] = special;
                const std::string text = json::stringify(json::Value(s), false);
                auto back = json::parse(text);
                REQUIRE(back.ok());
                CHECK(back->as_string() == s);
                auto in_object = json::parse("{" + text + ":" + text + "}");
                REQUIRE(in_object.ok());
                CHECK((*in_object)[s].as_string() == s);
            }
        }
    }
    CHECK_FALSE(json::parse("\"abcdefghij\x01klm\"").ok());
    CHECK_FALSE(json::parse("\"abcdefghijklmnop").ok());
}

TEST_CASE("json: non-finite numbers are written as null, keeping the document valid") {
    json::Value o = json::Value::object();
    o.set("nan", std::numeric_limits<double>::quiet_NaN());
    o.set("inf", std::numeric_limits<double>::infinity());
    o.set("ninf", -std::numeric_limits<double>::infinity());
    o.set("ok", 1.5);
    json::Value arr = json::Value::array();
    arr.push(std::numeric_limits<double>::quiet_NaN());
    arr.push(2.0);
    o.set("vec", std::move(arr));
    for (const bool pretty : {false, true}) {
        const std::string text = json::stringify(o, pretty);
        auto back = json::parse(text);
        REQUIRE(back);
        CHECK((*back)["nan"].is_null());
        CHECK((*back)["inf"].is_null());
        CHECK((*back)["ninf"].is_null());
        CHECK((*back)["ok"].as_number() == 1.5);
        CHECK((*back)["vec"].as_array()[0].is_null());
        CHECK((*back)["vec"].as_array()[1].as_number() == 2.0);
    }
}

TEST_CASE("json: unpaired surrogates of either kind are rejected") {
    CHECK_FALSE(json::parse("\"\\uD800\""));
    CHECK_FALSE(json::parse("\"\\uDC00\""));
    CHECK_FALSE(json::parse("\"a\\uDFFFb\""));
    CHECK_FALSE(json::parse("\"\\uDC00\\uD800\""));
    auto pair = json::parse("\"\\uD83D\\uDE00\"");
    REQUIRE(pair);
    CHECK(pair->as_string() == "\xF0\x9F\x98\x80");
}
