// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC tied hair (ADR-2650): tie height, a parting in tied hair and loose face-framing locks.
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {
struct Frame {
    Vec3 eyes;
    float mm;
};
Frame frame_of(const Body& b) {
    Vec3 e[2]{};
    for (const Joint& j : b.joints) {
        if (j.name == "Eye.L") e[0] = j.world_position;
        if (j.name == "Eye.R") e[1] = j.world_position;
    }
    return {(e[0] + e[1]) * 0.5f, std::abs(e[0].x - e[1].x) / 63.0f};
}
// Hair vertices in head mm from the eye midpoint.
std::vector<Vec3> hair_points(const Body& base, mimic::HairStyle s, const HairShape& g) {
    Body b = base;
    mimic::HairOptions o;
    o.style = s;
    o.shape = g;
    o.texture_size = 128;
    REQUIRE(mimic::add_hair(b, o));
    const Frame F = frame_of(b);
    std::vector<Vec3> out;
    for (const BodyPart& p : b.parts) {
        if (!p.name.starts_with("hair_scalp")) continue;
        for (std::uint32_t i = 0; i < p.index_count; ++i) out.push_back((b.positions[b.indices[p.first_index + i]] - F.eyes) * (1.0f / F.mm));
    }
    return out;
}
} // namespace

TEST_CASE("MIMIC tied hair: tie controls leave untied styles unchanged (ADR-2650)") {
    const Body base = mimic::generate();
    HairShape g;
    const std::vector<Vec3> plain = hair_points(base, mimic::HairStyle::Bob, g);
    g.tie_height = 1, g.tie_part = 1, g.loose = 1;
    CHECK(hair_points(base, mimic::HairStyle::Bob, g) == plain);
}

TEST_CASE("MIMIC tied hair: tie height, parting and loose locks move the hair where asked (ADR-2650)") {
    const Body base = mimic::generate();
    HairShape g;
    float crest = 0;
    const auto measure = [&](const HairShape& s, float& tail_top, float& loose_n, float& front_x) {
        const std::vector<Vec3> P = hair_points(base, mimic::HairStyle::Ponytail, s);
        REQUIRE(!P.empty());
        tail_top = -1e9f, loose_n = 0, front_x = 0, crest = -1e9f;
        float fn = 0;
        for (const Vec3& q : P) {
            // Just behind the back of the skull (about 185 mm behind the eyes with its hair):
            // where the tail leaves the head. How high it leaves.
            if (q.z < -193.0f && q.z > -217.0f) tail_top = std::max(tail_top, q.y);
            crest = std::max(crest, q.y); // the top of the hair: a tie must not spike above it
            // Beside the face, in front of the ears and below the nose: only loose locks get there.
            if (q.z > -70.0f && std::abs(q.x) > 40.0f && q.y < -40.0f) loose_n += 1;
            // The top in front of the crown: the parting sweeps it out to the sides.
            if (q.z > -60.0f && q.y > 45.0f && std::abs(q.x) < 40.0f) front_x += std::abs(q.x), fn += 1;
        }
        front_x /= std::max(fn, 1.0f);
    };
    float top0, loose0, fx0;
    measure(g, top0, loose0, fx0);
    const float crest0 = crest;
    HairShape low = g, high = g;
    low.tie_height = -1, high.tie_height = 1;
    float top_lo, top_hi, d0, d1;
    measure(low, top_lo, d0, d1);
    measure(high, top_hi, d0, d1);
    MESSAGE("tail top: low " << top_lo << " mm, default " << top0 << ", high " << top_hi << "; crest: default " << crest0 << ", high " << crest);
    CHECK(top0 > top_lo + 15.0f);
    CHECK(top_hi > top0 + 40.0f);
    // The tail stands off the skull and falls from the tie; a crown tie used to arch about 25 mm
    // above the head in a spike. It must stay within the scalp's own height.
    CHECK(crest < crest0 + 5.0f);
    HairShape loose = g;
    loose.loose = 1;
    float t1, loose1, fx1;
    measure(loose, t1, loose1, fx1);
    MESSAGE("vertices beside the face below the nose: tied " << loose0 << ", loose " << loose1);
    CHECK(loose0 < 20.0f);
    CHECK(loose1 > loose0 + 100.0f);
    HairShape parted = g;
    parted.tie_part = 1;
    float t2, l2, fx2;
    measure(parted, t2, l2, fx2);
    MESSAGE("mean |x| over the front of the top: combed back " << fx0 << " mm, parted " << fx2);
    CHECK(fx2 > fx0 + 2.0f);
}

TEST_CASE("MIMIC tied hair: the tie controls round-trip through the look text (ADR-2650)") {
    mimic::Look l;
    l.hair_style = mimic::HairStyle::Ponytail;
    l.hair.tie_height = 0.75f, l.hair.tie_part = 1.0f, l.hair.loose = 0.5f;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("hair.loose 0.5") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.hair == l.hair);
}
