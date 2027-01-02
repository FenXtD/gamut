// SPDX-License-Identifier: Apache-2.0
// MIMIC upper-lid fold (ADR-0734): + fills the upper lid over its crease and carries the skin over
// the inner canthus; - hollows the sulcus under the brow. The skin bake reads Body::lid_fold.
// ADR-2666: lid_crease defines (+) or hoods (-) the supratarsal crease; the bake reads
// Body::lid_crease.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <cmath>
#include <algorithm>
#include <cstddef>
#include <cstdint>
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

TEST_CASE("MIMIC: lid_crease defines or hoods the upper-lid crease, keeps the lash line and darkens the baked crease (ADR-2666)") {
    const int f = mimic::face_shape_index("lid_crease");
    REQUIRE(f == int(mimic::FaceShape::LidCrease));
    CHECK(mimic::face_shapes()[std::size_t(f)].group == "Eyelids");
    CHECK(mimic::face_shape_feature(std::size_t(f)) == mimic::Feature::Eyes);
    const Body base = mimic::generate();
    CHECK(base.lid_crease[0] == 0.0f);
    CHECK(base.lid_crease[1] == 0.0f);
    const Vec3 e = eye_l(base);
    float mm = 0.001f;
    for (const auto& j : base.joints)
        if (j.name == "Eye.R") mm = std::abs(e.x - j.world_position.x) / 63.0f;
    const auto skin = skin_of(base);
    // Front lid skin of the left eye within 4 mm of mid-lid, by height above the eye joint.
    const auto lid_moves = [&](const Body& b, float y0, float y1, float& fwd, float& down, float& most) {
        fwd = down = most = 0;
        for (std::size_t i = 0; i < b.positions.size(); ++i) {
            const Vec3 q = base.positions[i];
            if (!skin[i] || std::abs(q.x - e.x) > 4.0f * mm || q.z < e.z + 6.0f * mm) continue;
            const float y = (q.y - e.y) / mm;
            if (y < y0 || y > y1) continue;
            const Vec3 d = b.positions[i] - q;
            fwd = std::max(fwd, d.z / mm);
            down = std::max(down, -d.y / mm);
            most = std::max(most, math::length(d) / mm);
        }
    };
    for (const float k : {-1.0f, 1.0f}) {
        mimic::Params p;
        p.face[std::size_t(f)] = k;
        const Body b = mimic::generate(p);
        INFO("lid_crease " << k);
        CHECK(validate(b).empty());
        CHECK(b.lid_crease[0] == k);
        CHECK(b.lid_crease[1] == k);
        CHECK(b.lid_fold[0] == 0.0f);
        float fwd = 0, down = 0, most = 0;
        // Just above the crease (6 mm over a 2.2 mm margin at mid-lid): the fold comes forward
        // over it (+), or drops down over it (-).
        lid_moves(b, 8.5f, 11.5f, fwd, down, most);
        if (k > 0) CHECK(fwd > 0.25f);
        else CHECK(down > 0.25f);
        CHECK(most < 0.6f);
        // The lash line stays where the lid fit puts it.
        lid_moves(b, 0.0f, 2.5f, fwd, down, most);
        CHECK(most < 0.05f);
        // Nothing below the eye moves.
        float lower = 0;
        for (std::size_t i = 0; i < b.positions.size(); ++i)
            if (skin[i] && base.positions[i].y < e.y - 0.012f)
                lower = std::max(lower, math::length(b.positions[i] - base.positions[i]));
        CHECK(lower < 1e-6f);
    }
    // Per side.
    mimic::Params p;
    p.face[std::size_t(f)] = 0.5f;
    p.face_side[std::size_t(f)] = 0.5f;
    const Body sided = mimic::generate(p);
    CHECK(sided.lid_crease[0] == doctest::Approx(1.0f));
    CHECK(sided.lid_crease[1] == doctest::Approx(0.0f));
    // The photo fit leaves it alone: no landmark sees a crease. Random bodies leave it at 0.
    for (std::uint64_t seed = 1; seed <= 8; ++seed) CHECK(mimic::random(seed).raw.face[std::size_t(f)] == 0.0f);
    // The bake: a defined crease darkens the skin colour map near the eyes, a hooded one fades it.
    mimic::Look look;
    look.texture_size = 512;
    const auto skin_colour = [&](float k) {
        mimic::Design d;
        d.raw.face[std::size_t(f)] = k;
        const Body b = mimic::generate(d, look, true);
        for (const Texture& t : b.textures)
            if (t.name == "SkinColor") return t;
        return Texture{};
    };
    const Texture t0 = skin_colour(0.0f), tp = skin_colour(1.0f), tn = skin_colour(-1.0f);
    REQUIRE(!t0.rgba.empty());
    REQUIRE(tp.rgba.size() == t0.rgba.size());
    REQUIRE(tn.rgba.size() == t0.rgba.size());
    const auto compare = [&](const Texture& t, long& darker, long& lighter) {
        darker = lighter = 0;
        for (std::size_t i = 0; i + 3 < t.rgba.size(); i += 4) {
            const int d = int(t.rgba[i]) + int(t.rgba[i + 1]) + int(t.rgba[i + 2]) - int(t0.rgba[i]) - int(t0.rgba[i + 1]) - int(t0.rgba[i + 2]);
            if (d < -3) ++darker;
            if (d > 3) ++lighter;
        }
    };
    long darker = 0, lighter = 0;
    compare(tp, darker, lighter);
    MESSAGE("lid_crease +1: " << darker << " texels darker, " << lighter << " lighter of " << t0.rgba.size() / 4);
    CHECK(darker > 20);
    CHECK(darker > 4 * lighter);
    CHECK(darker < long(t0.rgba.size() / 4 / 200)); // only around the lids
    compare(tn, darker, lighter);
    MESSAGE("lid_crease -1: " << darker << " texels darker, " << lighter << " lighter");
    CHECK(lighter > 20);
    CHECK(lighter > 4 * darker);
    // .gbody round trip.
    mimic::Design d;
    d.raw.face[std::size_t(f)] = -0.6f;
    CHECK(mimic::parse_text(mimic::write_text(d)).design.raw.face[std::size_t(f)] == doctest::Approx(-0.6f));
}
