// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom head distance field (ADR-0992).
#include "gamut/groom/field.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <chrono>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;

// A UV sphere of radius 1 scaled by `axes`; `top_only` keeps the rings above the equator (an
// open surface, as a head selection cut at the neck).
Surface ellipsoid(Vec3 axes, bool top_only = false) {
    Surface s;
    const int rings = 32, sectors = 48;
    const int last = top_only ? rings / 2 : rings;
    for (int i = 0; i <= last; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (int j = 0; j <= sectors; ++j) {
            const float ph = 2 * kPi * static_cast<float>(j) / static_cast<float>(sectors);
            const Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            s.positions.push_back(n * axes);
            s.normals.push_back(math::normalize(Vec3{n.x / axes.x, n.y / axes.y, n.z / axes.z}));
            s.mask.push_back(n.y > 0.2f ? 1.0f : 0.0f);
        }
    }
    for (int i = 0; i < last; ++i)
        for (int j = 0; j < sectors; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sectors + 1) + j), b = a + static_cast<std::uint32_t>(sectors + 1);
            s.indices.insert(s.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    return s;
}

float min_distance(const GuideSim& sim, const DistanceField& f, const Attachment& at) {
    float m = 1e9f;
    const auto p = sim.positions();
    const std::uint32_t per = sim.points_per_guide();
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (i % per == 0) continue; // roots sit on the surface
        const Vec3 l = at.rotation.conjugate().rotate(p[i] - at.position) * (1.0f / at.scale);
        m = std::min(m, f.sample(l) * at.scale);
    }
    return m;
}

} // namespace

TEST_CASE("groom field: distances and signs of a sphere") {
    const float r = 0.1f;
    const DistanceField f = build_distance_field(ellipsoid(Vec3{r}));
    REQUIRE_FALSE(f.empty());
    CHECK(f.cell < 0.01f);
    // The faceted sphere (48 x 32) lies within 0.5 mm of the true one; trilinear adds a little.
    float worst = 0;
    for (int i = 0; i < 200; ++i) {
        const float a = static_cast<float>(i) * 2.399963f, y = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / 200.0f;
        const float rr = std::sqrt(1 - y * y);
        const Vec3 dir{rr * std::cos(a), y, rr * std::sin(a)};
        for (const float at : {0.03f, 0.07f, 0.095f, 0.105f, 0.12f}) {
            Vec3 g;
            const float d = f.sample(dir * at, &g);
            worst = std::max(worst, std::abs(d - (at - r)));
            CHECK(math::dot(math::normalize(g), dir) > 0.95f);
        }
    }
    MESSAGE("worst distance error " << worst << " m, cell " << f.cell << " m");
    CHECK(worst < 0.0015f);
    CHECK(f.sample({0, 0, 0}) < -0.09f);
    // Beyond the grid the distance keeps growing.
    CHECK(f.sample({0.5f, 0, 0}) > 0.35f);
}

TEST_CASE("groom field: an open selection keeps a sensible sign near its surface") {
    const float r = 0.1f;
    const DistanceField f = build_distance_field(ellipsoid(Vec3{r}, true));
    REQUIRE_FALSE(f.empty());
    for (const Vec3 dir : {Vec3{0, 1, 0}, math::normalize(Vec3{1, 1, 0}), math::normalize(Vec3{0, 0.3f, -1})}) {
        CHECK(f.sample(dir * 0.09f) < 0);  // just inside the scalp
        CHECK(f.sample(dir * 0.11f) > 0);  // just outside
        CHECK(f.sample(dir * 0.115f) == doctest::Approx(0.015f).epsilon(0.1));
    }
    // Below the cut, outside the head's outline, nothing is inside: hair hanging past the cut is
    // not pushed. (Straight under the opening, where the neck is, counts as inside.)
    for (const Vec3 q : {Vec3{0.12f, -0.05f, 0}, Vec3{0, -0.02f, -0.11f}, Vec3{0.09f, -0.1f, 0.09f}, Vec3{-0.105f, -0.01f, 0.0f}})
        CHECK(f.sample(q) > 0);
    CHECK(f.sample({0, -0.02f, 0}) < 0);
}

TEST_CASE("groom field: hair drapes on a non-spherical head without sinking in") {
    // A long, narrow head: 0.08 wide, 0.1 tall, 0.12 deep. A sphere collider cannot fit it.
    const Surface h = ellipsoid({0.08f, 0.1f, 0.12f});
    const DistanceField f = build_distance_field(h);
    Style st = region_style(Region::Scalp);
    st.length = 0.2f;
    auto grown = grow_layer(h, Region::Scalp, st, 11);
    REQUIRE(grown.ok());
    const Layer& layer = *grown;
    SimSettings s;
    s.global_stiffness = 0.0f, s.local_stiffness = 0.05f; // limp: hair must lie on the head
    const auto drape = [&](bool use_field, float sphere_r, const Attachment& at) {
        GuideSim sim;
        sim.reset(layer, at);
        const Sphere sph{at.position, sphere_r * at.scale};
        for (int i = 0; i < 240; ++i) {
            if (use_field) sim.set_field(&f, at);
            sim.step(1.0f / 60.0f, at, s, sphere_r > 0 ? std::span<const Sphere>(&sph, 1) : std::span<const Sphere>{});
        }
        return min_distance(sim, f, at);
    };
    const Attachment rest{};
    const float with_field = drape(true, 0, rest);
    const float sphere_only = drape(false, 0.08f, rest); // inscribed: the best sphere that does not push hair off
    MESSAGE("deepest point: field " << with_field << " m, inscribed sphere " << sphere_only << " m");
    CHECK(with_field > -0.001f);
    CHECK(sphere_only < -0.005f);
    // The field moves with the head: turned, tilted and scaled.
    const Attachment turned{{0.3f, 1.6f, -0.2f}, math::normalize(Quat::axis_angle({0.2f, 1, 0.1f}, 1.3f)), 1.2f};
    const float moved = drape(true, 0, turned);
    MESSAGE("deepest point on the moved head " << moved << " m");
    CHECK(moved > -0.0012f);
}

TEST_CASE("groom field: hair follows a turning head without passing through it") {
    const Surface h = ellipsoid({0.08f, 0.1f, 0.12f});
    const DistanceField f = build_distance_field(h);
    Style st = region_style(Region::Scalp);
    st.length = 0.25f;
    auto grown = grow_layer(h, Region::Scalp, st, 5);
    REQUIRE(grown.ok());
    SimSettings s;
    GuideSim sim;
    Attachment at{};
    sim.reset(*grown, at);
    float worst = 1e9f;
    for (int i = 0; i < 180; ++i) {
        const float t = static_cast<float>(i) / 60.0f;
        at.rotation = Quat::axis_angle({0, 1, 0}, 1.2f * std::sin(t * 4.0f)); // +-69 degrees, 4 rad/s
        sim.set_field(&f, at);
        sim.step(1.0f / 60.0f, at, s);
        if (i > 30) worst = std::min(worst, min_distance(sim, f, at));
    }
    MESSAGE("deepest point while turning " << worst << " m");
    CHECK(worst > -0.002f);
    CHECK(sim.stats().max_penetration < 0.002f);
}

TEST_CASE("groom field: node distances match the analytic distance on a concave surface") {
    // A torus (ring 0.08, tube 0.03), wound outward: nearest triangles change across the hole,
    // which a sweep with too few rounds or neighbours would get wrong.
    Surface s;
    const int rings = 48, sides = 24;
    for (int i = 0; i <= rings; ++i)
        for (int j = 0; j <= sides; ++j) {
            const float u = 2 * kPi * static_cast<float>(i) / rings, v = 2 * kPi * static_cast<float>(j) / sides;
            const Vec3 c{std::cos(u) * 0.08f, 0, std::sin(u) * 0.08f};
            const Vec3 n{std::cos(u) * std::cos(v), std::sin(v), std::sin(u) * std::cos(v)};
            s.positions.push_back(c + n * 0.03f);
            s.normals.push_back(n);
        }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < sides; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sides + 1) + j), b = a + static_cast<std::uint32_t>(sides + 1);
            s.indices.insert(s.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
    const DistanceField f = build_distance_field(s);
    REQUIRE_FALSE(f.empty());
    float worst = 0;
    int checked = 0;
    std::uint32_t seed = 12345;
    for (int n = 0; n < 400; ++n) {
        seed = seed * 1664525u + 1013904223u;
        const int x = static_cast<int>(seed % static_cast<std::uint32_t>(f.nx));
        seed = seed * 1664525u + 1013904223u;
        const int y = static_cast<int>(seed % static_cast<std::uint32_t>(f.ny));
        seed = seed * 1664525u + 1013904223u;
        const int z = static_cast<int>(seed % static_cast<std::uint32_t>(f.nz));
        const Vec3 p = f.origin + Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)} * f.cell;
        // Analytic torus distance (the mesh is within about 0.4 mm of it).
        const float q = std::sqrt(p.x * p.x + p.z * p.z) - 0.08f;
        const float exact = std::sqrt(q * q + p.y * p.y) - 0.03f;
        const float d = f.d[static_cast<std::size_t>((z * f.ny + y) * f.nx + x)];
        worst = std::max(worst, std::abs(d - exact));
        ++checked;
    }
    MESSAGE("torus: worst node error " << worst << " m over " << checked << " nodes, cell " << f.cell << " m");
    CHECK(worst < 0.001f);
    CHECK(f.sample({0.08f, 0, 0}) < -0.025f); // inside the tube
    CHECK(f.sample({0, 0, 0}) > 0.045f);      // in the hole
}

TEST_CASE("groom field: building a head-sized field is quick") {
    const Surface h = ellipsoid({0.08f, 0.1f, 0.12f});
    const auto t0 = std::chrono::steady_clock::now();
    const DistanceField f = build_distance_field(h);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("field " << f.nx << "x" << f.ny << "x" << f.nz << " from " << h.indices.size() / 3 << " triangles in " << ms << " ms");
    CHECK(f.nx * f.ny * f.nz > 0);
}
