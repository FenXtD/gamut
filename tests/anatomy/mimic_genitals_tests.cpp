// SPDX-License-Identifier: Apache-2.0
// MIMIC external genitalia (ADR-0790): opt-in, adult-gated, symmetric, within published anatomical
// dimensions, built on the refined-groin template variant only when on.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

mimic::Params female() { return mimic::find_preset("average_female")->design.resolve(); }

bool same_positions(const Body& a, const Body& b) {
    return a.positions.size() == b.positions.size() &&
           std::memcmp(a.positions.data(), b.positions.data(), a.positions.size() * sizeof(Vec3)) == 0;
}

} // namespace

TEST_CASE("mimic genitals: off by default, leaves the body unchanged") {
    CHECK_FALSE(mimic::Params{}.genitals.enabled());
    const mimic::Params p = female();
    const Body off = mimic::generate(p);
    CHECK_FALSE(off.genitals.ok);
    CHECK(off.genitals.su.empty());
    // Shape controls do nothing while the detail itself is off.
    mimic::Params q = p;
    q.genitals.labia_minora = 1.0f;
    q.genitals.mons = -1.0f;
    q.genitals.pigment = 1.0f;
    CHECK(same_positions(off, mimic::generate(q)));
}

TEST_CASE("mimic genitals: controls clamp and round-trip through .gbody") {
    mimic::Genitals g;
    g.vulva = 3.0f;
    g.labia_minora = -7.0f;
    g.anus = std::nanf("");
    const mimic::Genitals c = g.clamped();
    CHECK(c.vulva == 1.0f);
    CHECK(c.labia_minora == -1.0f);
    CHECK(c.anus == 0.0f);
    CHECK(mimic::genital_controls().size() == 8);
    CHECK(mimic::genital_control_index("labia_minora") >= 0);
    CHECK(mimic::genital_control_index("nope") < 0);

    mimic::Design d = mimic::find_preset("average_female")->design;
    d.raw.genitals.vulva = 0.75f;
    d.raw.genitals.clitoral_hood = 0.5f;
    d.raw.genitals.pigment = -0.25f;
    const std::string text = mimic::write_text(d);
    CHECK(text.find("genitals.vulva 0.75") != std::string::npos);
    const auto r = mimic::parse_text(text);
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.genitals == d.raw.genitals);
}

TEST_CASE("mimic genitals: anatomical form within published ranges, symmetric") {
    // The reference is the same variant with the detail all but off (vulva 1e-4), so the two
    // bodies share the refined topology.
    mimic::Params p = female(), q = p;
    p.genitals.vulva = 1e-4f;
    q.genitals.vulva = 1.0f;
    const Body off = mimic::generate(p), on = mimic::generate(q);
    REQUIRE(on.genitals.ok);
    REQUIRE(off.genitals.ok);
    REQUIRE(on.positions.size() == off.positions.size());
    CHECK(on.indices == off.indices);
    CHECK(on.genitals.su.size() <= on.positions.size());

    // Displacement per vertex; the largest (labia majora, mons) is under 15 mm, and there is a
    // recessed pudendal cleft as well as raised labia.
    float raised = 0, recessed = 0, left = 0, right = 0;
    std::size_t moved = 0;
    Vec3 hips{};
    for (const auto& j : on.joints)
        if (j.name == "Hips") hips = j.world_position;
    for (std::size_t v = 0; v < on.positions.size(); ++v) {
        const Vec3 d = on.positions[v] - off.positions[v];
        const float l = math::length(d);
        if (l < 1e-5f) continue;
        ++moved;
        // Everything that moves is around the groin.
        CHECK(off.positions[v].y < hips.y + 0.01f);
        CHECK(std::fabs(off.positions[v].x - hips.x) < 0.075f);
        float& side = off.positions[v].x > hips.x ? left : right;
        side = std::max(side, l);
        // Down (out of the crotch floor) is raised tissue; up is the cleft.
        if (d.y < 0) raised = std::max(raised, -d.y);
        else recessed = std::max(recessed, d.y);
    }
    MESSAGE("moved " << moved << ", raised " << raised * 1e3f << " mm, recessed " << recessed * 1e3f << " mm");
    CHECK(moved > 2000);
    CHECK(raised > 0.004f);
    CHECK(raised < 0.015f);
    CHECK(recessed > 0.001f);
    CHECK(std::fabs(left - right) < 0.1f * std::max(left, right));
}

TEST_CASE("mimic genitals: not applied below the adult height gate") {
    mimic::Params p = female();
    p.height_cm = mimic::kGenitalMinHeightCm - 10.0f;
    mimic::Params q = p;
    q.genitals.vulva = 1.0f;
    const Body off = mimic::generate(p), on = mimic::generate(q);
    CHECK_FALSE(on.genitals.ok);
    CHECK(same_positions(off, on));
}

TEST_CASE("mimic genitals: the variant template costs nothing when off and keeps every rig") {
    const mimic::Params p = female();
    mimic::Params q = p;
    q.genitals.vulva = 1.0f;
    const Body off = mimic::generate(p), on = mimic::generate(q);
    REQUIRE(on.genitals.ok);
    // Default bodies keep the baked topology; the variant adds the groin refinement.
    CHECK(off.positions.size() == mimic::generate(mimic::Params{}).positions.size());
    CHECK(on.positions.size() > off.positions.size() + 4000);
    CHECK(on.parts.size() == off.parts.size());
    // Eyes, mouth, expressions and pose correctives all follow the variant.
    const auto ef = mimic::facs(off), en = mimic::facs(on);
    REQUIRE(en.size() == ef.size());
    CHECK(!en.empty());
    // Pose correctives: the variant keeps every template position's index, so a deep hip bend
    // gives the same offsets on the shared skin vertices (and some on the new groin ones).
    const auto bent = [](const Body& b) {
        Pose P;
        for (const Joint& j : b.joints) {
            P.rotation.push_back(j.rotation);
            P.translation.push_back(j.translation);
            P.world_position.push_back(j.world_position);
        }
        for (std::size_t j = 0; j < b.joints.size(); ++j)
            if (b.joints[j].name == "UpperLeg.L")
                P.rotation[j] = b.joints[j].rotation * math::Quat::axis_angle({1, 0, 0}, -1.2f);
        return P;
    };
    std::vector<Vec3> co, cn;
    REQUIRE(mimic::pose_correctives(off, bent(off), co));
    REQUIRE(mimic::pose_correctives(on, bent(on), cn));
    REQUIRE(cn.size() == on.positions.size());
    const std::uint32_t nr = mimic::info().vertices;
    float diff = 0, moved = 0;
    for (std::uint32_t v = 0; v < nr; ++v) {
        diff = std::max(diff, math::length(cn[v] - co[v]));
        moved = std::max(moved, math::length(co[v]));
    }
    CHECK(moved > 0.005f);
    CHECK(diff < 1e-3f * moved);
}
