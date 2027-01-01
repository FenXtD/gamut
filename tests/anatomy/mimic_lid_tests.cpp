// SPDX-License-Identifier: Apache-2.0
// MIMIC upper-lid fold (ADR-0734): + fills the upper lid over its crease and carries the skin over
// the inner canthus; - hollows the sulcus under the brow. The skin bake reads Body::lid_fold.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <cmath>
#include <algorithm>
#include <cstddef>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

Vec3 eye_l(const Body& b) {
    for (const auto& j : b.joints)
        if (j.name == "Eye.L") return j.world_position;
    return {};
}

std::vector<char> skin_of(const Body& b) {
    std::vector<char> s(b.positions.size(), 0);
    const BodyPart& p = b.parts[0];
    for (std::uint32_t i = 0; i < p.index_count; ++i) s[b.indices[p.first_index + i]] = 1;
    return s;
}

// The front-most skin vertex over the upper lid's sulcus: within 1.5 mm of the eye joint's x,
// 8-11 mm above it (in face millimetres).
std::size_t sulcus_vertex(const Body& b) {
    const Vec3 e = eye_l(b);
    float mm = 0.001f;
    for (const auto& j : b.joints)
        if (j.name == "Eye.R") mm = std::abs(e.x - j.world_position.x) / 63.0f;
    const auto skin = skin_of(b);
    std::size_t best = 0;
    float bz = -1e9f;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const Vec3 q = b.positions[v];
        if (!skin[v] || std::abs(q.x - e.x) > 1.5f * mm || q.y < e.y + 8.0f * mm || q.y > e.y + 11.0f * mm) continue;
        if (q.z > bz) bz = q.z, best = v;
    }
    return best;
}

} // namespace

TEST_CASE("MIMIC: lid_fold fills or hollows the upper lid and records the fold for the skin bake (ADR-0734)") {
    const int f = mimic::face_shape_index("lid_fold");
    REQUIRE(f >= 0);
    const Body base = mimic::generate();
    const std::size_t v = sulcus_vertex(base);
    CHECK(base.lid_fold[0] == 0.0f);
    for (const float k : {-1.0f, 1.0f}) {
        mimic::Params p;
        p.face[std::size_t(f)] = k;
        const Body b = mimic::generate(p);
        INFO("lid_fold " << k);
        CHECK(validate(b).empty());
        CHECK(b.lid_fold[0] == k);
        CHECK(b.lid_fold[1] == k);
        const float dz = (b.positions[v].z - base.positions[v].z) * 1000.0f;
        if (k > 0) CHECK(dz > 1.5f); // fuller: the lid comes forward over the sulcus
        else CHECK(dz < -1.5f);      // hollow
        // The mouth and nose do not move.
        const Vec3 e = eye_l(base);
        const auto skin = skin_of(base);
        float lower = 0;
        for (std::size_t i = 0; i < b.positions.size(); ++i)
            if (skin[i] && base.positions[i].y < e.y - 0.035f)
                lower = std::max(lower, math::length(b.positions[i] - base.positions[i]));
        CHECK(lower < 1e-6f);
    }
    // Per side: face_side sets each eye's fold apart.
    mimic::Params p;
    p.face[std::size_t(f)] = 0.5f;
    p.face_side[std::size_t(f)] = 0.5f;
    const Body b = mimic::generate(p);
    CHECK(b.lid_fold[0] == doctest::Approx(1.0f));
    CHECK(b.lid_fold[1] == doctest::Approx(0.0f));
    // .gbody round trip.
    mimic::Design d;
    d.raw.face[std::size_t(f)] = 0.75f;
    CHECK(mimic::parse_text(mimic::write_text(d)).design.raw.face[std::size_t(f)] == doctest::Approx(0.75f));
}
