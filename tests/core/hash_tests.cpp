// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/hash.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ostream>
#include <set>
#include <string>

using namespace gamut;

TEST_CASE("hash: base64 decode round-trips and rejects bad input") {
    std::vector<std::uint8_t> out;
    auto dec = [&](std::string_view t) {
        REQUIRE(gamut::base64_decode(t, out));
        return std::string(out.begin(), out.end());
    };
    CHECK(dec("") == "");
    CHECK(dec("Zg==") == "f");
    CHECK(dec("Zm8=") == "fo");
    CHECK(dec("Zm9v") == "foo");
    CHECK(dec("Zm9vYg") == "foob"); // unpadded
    CHECK(dec("Zm9vYmFy") == "foobar");
    CHECK_FALSE(gamut::base64_decode("Zm9v!", out));
    CHECK_FALSE(gamut::base64_decode("Z", out));
    CHECK_FALSE(gamut::base64_decode("Zm 9v", out));
    gamut::Random rng(7);
    std::vector<std::uint8_t> bytes(1000);
    for (auto& b : bytes) b = static_cast<std::uint8_t>(rng.next_u32());
    REQUIRE(gamut::base64_decode(gamut::base64_encode(bytes), out));
    CHECK(out == bytes);
}

TEST_CASE("hash: base64 RFC 4648 test vectors") {
    auto enc = [](std::string_view t) {
        return gamut::base64_encode({reinterpret_cast<const std::uint8_t*>(t.data()), t.size()});
    };
    CHECK(enc("") == "");
    CHECK(enc("f") == "Zg==");
    CHECK(enc("fo") == "Zm8=");
    CHECK(enc("foo") == "Zm9v");
    CHECK(enc("foob") == "Zm9vYg==");
    CHECK(enc("fooba") == "Zm9vYmE=");
    CHECK(enc("foobar") == "Zm9vYmFy");
}

TEST_CASE("hash: fnv1a64 reference values") {
    CHECK(fnv1a64("") == 0xcbf29ce484222325ull);
    CHECK(fnv1a64("a") == 0xaf63dc4c8601ec8cull);
    static_assert(fnv1a64("foobar") == 0x85944171f73967e8ull);
}

TEST_CASE("random: PCG32 matches the reference sequence") {
    // pcg32-demo with seed 42, stream 54 (pcg-c-basic reference output).
    Random rng(42u, 54u);
    const std::uint32_t expected[] = {0xa15c02b7, 0x7b47f409, 0xba1d3330, 0x83d2f293, 0xbfa4784b, 0xcbed606e};
    for (auto e : expected) CHECK(rng.next_u32() == e);
}

TEST_CASE("random: uniform bounds and determinism") {
    Random a(7), b(7);
    for (int i = 0; i < 1000; ++i) {
        const auto v = a.uniform(10);
        CHECK(v < 10);
        CHECK(v == b.uniform(10));
        const float f = a.next_float();
        b.next_float();
        CHECK(f >= 0.0f);
        CHECK(f < 1.0f);
        const int r = a.range(-3, 3);
        b.range(-3, 3);
        CHECK(r >= -3);
        CHECK(r <= 3);
    }
    Random c(1);
    c.restore(a.state(), a.increment());
    CHECK(c.next_u64() == a.next_u64());
}

TEST_CASE("uuid: generate, format and parse") {
    std::set<Uuid> seen;
    for (int i = 0; i < 1000; ++i) {
        const Uuid u = Uuid::generate();
        CHECK(seen.insert(u).second);
        const std::string s = u.to_string();
        CHECK(s.size() == 36);
        CHECK(s[14] == '4');
        Uuid parsed;
        REQUIRE(Uuid::parse(s, parsed));
        CHECK(parsed == u);
    }
    Uuid out;
    CHECK_FALSE(Uuid::parse("not-a-uuid", out));
    CHECK_FALSE(Uuid::parse("zzzzzzzz-0000-0000-0000-000000000000", out));
}

namespace {
// The original character-by-character parser, kept as a reference for the table-driven one.
bool reference_parse(std::string_view text, gamut::Uuid& out) {
    if (text.size() != 36) return false;
    std::uint64_t parts[2]{0, 0};
    int nibbles = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
            continue;
        }
        std::uint64_t v;
        if (c >= '0' && c <= '9') v = static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = static_cast<std::uint64_t>(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') v = static_cast<std::uint64_t>(c - 'A') + 10;
        else return false;
        parts[nibbles / 16] = (parts[nibbles / 16] << 4) | v;
        ++nibbles;
    }
    out = gamut::Uuid{parts[0], parts[1]};
    return nibbles == 32;
}
} // namespace

TEST_CASE("uuid: parse matches the reference parser on mutated input") {
    gamut::Random rng(1234);
    const char alphabet[] = "0123456789abcdefABCDEF-gG/:@`xZ \x80\xff";
    int accepted = 0;
    for (int n = 0; n < 200000; ++n) {
        std::string s = gamut::Uuid::generate().to_string();
        if (n % 3 == 0) std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        const int edits = static_cast<int>(rng.next_u32() % 3);
        for (int k = 0; k < edits; ++k)
            s[rng.next_u32() % s.size()] = alphabet[rng.next_u32() % (sizeof alphabet - 1)];
        if (n % 97 == 0) s.pop_back();
        gamut::Uuid a{7, 7}, b{7, 7};
        const bool ra = gamut::Uuid::parse(s, a);
        const bool rb = reference_parse(s, b);
        REQUIRE(ra == rb);
        if (ra) {
            REQUIRE(a == b);
            ++accepted;
        }
    }
    CHECK(accepted > 50000);
}

TEST_CASE("uuid: to_string matches the printf format and round-trips") {
    gamut::Random rng(99);
    for (int n = 0; n < 100000; ++n) {
        const std::uint64_t hi = (static_cast<std::uint64_t>(rng.next_u32()) << 32) | rng.next_u32();
        const std::uint64_t lo = (static_cast<std::uint64_t>(rng.next_u32()) << 32) | rng.next_u32();
        const gamut::Uuid u{n % 7 == 0 ? 0 : hi, n % 11 == 0 ? ~0ull : lo};
        char buf[37];
        std::snprintf(buf, sizeof buf, "%08x-%04x-%04x-%04x-%012llx", static_cast<unsigned>(u.hi >> 32),
                      static_cast<unsigned>((u.hi >> 16) & 0xffff), static_cast<unsigned>(u.hi & 0xffff),
                      static_cast<unsigned>(u.lo >> 48), static_cast<unsigned long long>(u.lo & 0xffffffffffffull));
        const std::string s = u.to_string();
        REQUIRE(s == buf);
        gamut::Uuid back;
        REQUIRE(gamut::Uuid::parse(s, back));
        REQUIRE(back == u);
    }
}
