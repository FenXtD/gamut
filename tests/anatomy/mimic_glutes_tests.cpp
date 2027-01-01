// SPDX-License-Identifier: Apache-2.0
// MIMIC buttock form (ADR-0732): each cheek stays convex until it meets the other in a narrow
// intergluteal cleft, and the lower buttock rounds under into the gluteal fold.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

float hips_y(const Body& b) {
    for (const auto& j : b.joints)
        if (j.name == "Hips") return j.world_position.y;
    return 0.0f;
}

float hips_z(const Body& b) {
    for (const auto& j : b.joints)
        if (j.name == "Hips") return j.world_position.z;
    return 0.0f;
}

// Back-surface crossings of the skin with the plane axis = value: (other coordinate, z) pairs
// behind the Hips joint. axis 1 slices at a height (pairs are (x, z)), axis 0 at an x (pairs (y, z)).
std::vector<std::pair<float, float>> back_section(const Body& b, int axis, float value) {
    const BodyPart& s = b.parts[0];
    const float hz = hips_z(b);
    std::vector<std::pair<float, float>> out;
    for (std::uint32_t t = s.first_index; t < s.first_index + s.index_count; t += 3)
        for (int k = 0; k < 3; ++k) {
            const Vec3 p = b.positions[b.indices[t + std::uint32_t(k)]], q = b.positions[b.indices[t + std::uint32_t((k + 1) % 3)]];
            const float d0 = (axis == 1 ? p.y : p.x) - value, d1 = (axis == 1 ? q.y : q.x) - value;
            if ((d0 < 0) == (d1 < 0)) continue;
            const Vec3 c = p + (q - p) * (d0 / (d0 - d1));
            if (c.z < hz - 0.02f) out.push_back({axis == 1 ? c.x : c.y, c.z});
        }
    return out;
}

// The back surface's z at coordinate `at` on a section, interpolated between the nearest crossings
// either side (the rearmost one where two are equally near).
float envelope(const std::vector<std::pair<float, float>>& sec, float at) {
    float lo_u = -1e9f, lo_z = 0, hi_u = 1e9f, hi_z = 0;
    for (const auto& [u, z] : sec) {
        if (u <= at && (u > lo_u + 1e-5f || (std::fabs(u - lo_u) <= 1e-5f && z < lo_z))) lo_u = u, lo_z = z;
        if (u >= at && (u < hi_u - 1e-5f || (std::fabs(u - hi_u) <= 1e-5f && z < hi_z))) hi_u = u, hi_z = z;
    }
    if (lo_u < -1e8f) return hi_z;
    if (hi_u > 1e8f) return lo_z;
    if (hi_u - lo_u < 1e-6f) return std::min(lo_z, hi_z);
    return lo_z + (hi_z - lo_z) * (at - lo_u) / (hi_u - lo_u);
}

float back_at_height(const Body& b, float y, float x0, float x1) {
    const auto sec = back_section(b, 1, y);
    float best = 1e9f;
    for (float x = x0; x <= x1 + 1e-6f; x += 0.0025f) best = std::min(best, envelope(sec, x));
    return best;
}

float back_at_x(const Body& b, float x, float y) { return envelope(back_section(b, 0, x), y); }

Body preset(std::string_view id, float glutes = 0.0f) {
    const mimic::Preset* p = mimic::find_preset(id);
    REQUIRE(p);
    mimic::Params params = p->design.resolve();
    params.detail.glutes = glutes;
    return mimic::generate(params);
}

} // namespace

TEST_CASE("MIMIC: the buttocks meet in a narrow cleft and round under into the fold (ADR-0732)") {
    for (const std::string id : {"average_female", "average_male", "slim_female", "heavy_female", "athletic_male"}) {
        const Body b = preset(id);
        const float hy = hips_y(b);
        // Across the back, 8 cm below the Hips joint: the skin 2 cm off the midline sits in the
        // outer half of the cleft's depth (0.30-0.44 on the presets; MHR's straight V put it at 0.62-0.82). The mesh's first
        // ring off the midline is 1.5-1.7 cm out, so the crease itself is one edge wide.
        const float y = hy - 0.08f;
        const float crown = back_at_height(b, y, 0.04f, 0.10f), floor = back_at_height(b, y, 0.0f, 0.0f);
        const float near = back_at_height(b, y, 0.02f, 0.02f);
        const float depth = floor - crown;
        MESSAGE(id << " cleft depth " << depth * 100 << " cm, 1 cm out at " << (near - crown) / depth);
        CHECK(depth > 0.02f);
        CHECK((near - crown) / depth < 0.5f);
        // Down the cheek, 7 cm out: the profile bulges at least 2.5 mm behind the chord from 6 cm
        // to 12 cm below the Hips joint (3.5-6.7 mm on the presets; MHR's ramp is straight or hollow,
        // -2.8 .. +0.8 mm).
        const float a = back_at_x(b, 0.07f, hy - 0.06f), m = back_at_x(b, 0.07f, hy - 0.09f), c = back_at_x(b, 0.07f, hy - 0.12f);
        MESSAGE(id << " underside bulge " << (0.5f * (a + c) - m) * 1000 << " mm");
        CHECK(0.5f * (a + c) - m > 0.0025f);
        const auto issues = validate(b);
        for (const auto& s : issues) MESSAGE(s);
        CHECK(issues.empty());
    }
}

TEST_CASE("MIMIC: the glutes control scales the buttock and leaves the front alone (ADR-0732)") {
    const Body lo = preset("average_female", -1.0f), mid = preset("average_female", 0.0f), hi = preset("average_female", 1.0f);
    const float hy = hips_y(mid);
    const float zl = back_at_x(lo, 0.07f, hy - 0.08f), zm = back_at_x(mid, 0.07f, hy - 0.08f), zh = back_at_x(hi, 0.07f, hy - 0.08f);
    MESSAGE("cheek at -8 cm: " << zl * 100 << " / " << zm * 100 << " / " << zh * 100 << " cm");
    CHECK(zh < zm - 0.004f);
    CHECK(zm < zl - 0.004f);
    // Only back-facing skin behind the Hips joint moves.
    float hips_z = 0.0f;
    for (const auto& j : mid.joints)
        if (j.name == "Hips") hips_z = j.world_position.z;
    REQUIRE(lo.positions.size() == hi.positions.size());
    for (std::size_t i = 0; i < lo.positions.size(); ++i)
        if (lo.positions[i].z > hips_z + 0.01f) REQUIRE(lo.positions[i] == hi.positions[i]);
    // It round-trips through .gbody and clamps.
    mimic::Design d;
    d.raw.detail.glutes = 0.5f;
    CHECK(mimic::parse_text(mimic::write_text(d)).design.raw.detail.glutes == 0.5f);
    mimic::SkinDetail big;
    big.glutes = 4.0f;
    CHECK(big.clamped().glutes == 1.0f);
}

TEST_CASE("MIMIC: detail_controls lists every SkinDetail field for the Creator and CLI (ADR-1363)") {
    const auto dc = mimic::detail_controls();
    REQUIRE(dc.size() == 10);
    CHECK(mimic::detail_control_index("glutes") >= 0);
    CHECK(mimic::detail_control_index("cleavage") >= 0);
    CHECK(mimic::detail_control_index("nope") < 0);
    // The raw rows the Creator offers are exactly the fields no slider drives.
    std::vector<std::string_view> raw;
    for (const auto& c : dc)
        if (!c.slider) raw.push_back(c.name);
    CHECK(raw == std::vector<std::string_view>{"cleavage", "bust_height", "glutes"});
    // Every field reads back through .gbody text by its control name.
    mimic::Design d = mimic::find_preset("average_female")->design;
    float v = 0.05f;
    for (const auto& c : dc) d.raw.detail.*c.field = (v += 0.05f);
    d.raw.face_side[0] = 0.25f;
    const auto r = mimic::parse_text(mimic::write_text(d));
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.detail == d.raw.detail);
    CHECK(r.design.raw.face_side[0] == 0.25f);
    // Out-of-range values clamp like the other detail fields.
    mimic::SkinDetail s;
    s.*dc[std::size_t(mimic::detail_control_index("glutes"))].field = 4.0f;
    CHECK(s.clamped().glutes == 1.0f);
}
