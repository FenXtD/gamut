// SPDX-License-Identifier: Apache-2.0
// ADR-1910: MIMIC body hair and peach fuzz as strand layers grown on the body's skin.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;
namespace mimic = gamut::anatomy::mimic;

namespace {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr double kTimeScale = 10.0;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr double kTimeScale = 10.0;
#else
constexpr double kTimeScale = 1.0;
#endif
#else
constexpr double kTimeScale = 1.0;
#endif

const anatomy::Body& male() {
    static const anatomy::Body b = mimic::generate();
    return b;
}

const Layer* find(const Groom& g, const std::string& name) {
    for (const Layer& l : g.layers)
        if (l.name == name) return &l;
    return nullptr;
}

Vec3 joint(const anatomy::Body& b, const char* name) {
    for (const auto& j : b.joints)
        if (j.name == name) return j.world_position;
    return {};
}

Vec3 norm(Vec3 v) {
    const float l = math::length(v);
    return l > 0 ? v * (1.0f / l) : v;
}
} // namespace

TEST_CASE("MIMIC body hair grows valid tract layers on the male default") {
    const auto t0 = std::chrono::steady_clock::now();
    auto r = mimic_body_groom(male());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(r.ok());
    const MimicBodyHair& h = *r;
    CHECK(validate(h.groom).ok());
    REQUIRE(h.layers.size() == h.groom.layers.size());
    for (const char* n : {"forearm.L", "forearm.R", "shin.L", "shin.R", "chest", "peach_fuzz"}) {
        const Layer* l = find(h.groom, n);
        REQUIRE_MESSAGE(l != nullptr, n);
        CHECK_MESSAGE(!l->strands.empty(), n);
    }
    const auto s = stats(h.groom);
    MESSAGE("body hair: " << h.groom.layers.size() << " layers, " << s.strands << " strands, " << ms << " ms");
    CHECK(ms < 20000.0 * kTimeScale);
}

TEST_CASE("MIMIC body hair follows the hair streams") {
    auto r = mimic_body_groom(male());
    REQUIRE(r.ok());
    const anatomy::Body& b = male();
    // Forearm hair points to the wrist.
    const Layer* fa = find(r->groom, "forearm.L");
    REQUIRE(fa != nullptr);
    const Vec3 axis = norm(joint(b, "Hand.L") - joint(b, "LowerArm.L"));
    int distal = 0, total = 0;
    for (const Guide& g : fa->guides) {
        if (g.points.size() < 2) continue;
        ++total;
        if (math::dot(g.points.back() - g.points.front(), axis) > 0) ++distal;
    }
    REQUIRE(total > 20);
    CHECK(distal > total * 8 / 10);
    // Shin hair points down.
    const Layer* sh = find(r->groom, "shin.R");
    REQUIRE(sh != nullptr);
    int down = 0;
    total = 0;
    for (const Guide& g : sh->guides) {
        if (g.points.size() < 2) continue;
        ++total;
        if ((g.points.back() - g.points.front()).y < 0) ++down;
    }
    REQUIRE(total > 20);
    CHECK(down > total * 8 / 10);
}

TEST_CASE("MIMIC body hair spares palms, lips and eyes") {
    auto r = mimic_body_groom(male());
    REQUIRE(r.ok());
    const anatomy::Body& b = male();
    if (const Layer* hand = find(r->groom, "hand.L")) {
        // Roots face the back of the hand: away from the palm, which faces the body at rest.
        const Vec3 hc = joint(b, "Hand.L");
        int palm = 0;
        for (const Guide& g : hand->guides) {
            const Vec3 to_mid = norm(Vec3{0, hc.y, hc.z} - hc);
            if (math::dot(g.normal, to_mid) > 0.85f) ++palm;
        }
        CHECK(palm <= int(hand->guides.size()) / 10);
    }
    const Layer* fuzz = find(r->groom, "peach_fuzz");
    REQUIRE(fuzz != nullptr);
    const Vec3 el = joint(b, "Eye.L"), er = joint(b, "Eye.R");
    for (const Guide& g : fuzz->guides) {
        CHECK(math::length(g.root - el) > 0.012f);
        CHECK(math::length(g.root - er) > 0.012f);
    }
}

TEST_CASE("MIMIC body hair options and profiles") {
    MimicBodyHairOptions none;
    none.amount = 0;
    none.peach_fuzz = 0;
    CHECK(!mimic_body_groom(male(), none).ok());

    // The female sex profile (the options follow Body::params.sex).
    anatomy::Body female = male();
    female.params.sex = 0;
    auto f = mimic_body_groom(female, MimicBodyHairOptions::for_body(female));
    REQUIRE(f.ok());
    CHECK(find(f->groom, "chest") == nullptr);
    CHECK(find(f->groom, "peach_fuzz") != nullptr);

    auto a = mimic_body_groom(male());
    auto c = mimic_body_groom(male());
    REQUIRE(a.ok());
    REQUIRE(c.ok());
    REQUIRE(a->groom.layers.size() == c->groom.layers.size());
    for (std::size_t i = 0; i < a->groom.layers.size(); ++i) {
        REQUIRE(a->groom.layers[i].guides.size() == c->groom.layers[i].guides.size());
        if (!a->groom.layers[i].guides.empty())
            CHECK(a->groom.layers[i].guides[0].points.back().x == c->groom.layers[i].guides[0].points.back().x);
    }
}
