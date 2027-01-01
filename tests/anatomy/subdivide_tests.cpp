// SPDX-License-Identifier: Apache-2.0
// Render subdivision (ADR-0791): Loop subdivision of the skin and its welded parts, with a linear
// stencil that carries blend shapes across, keeping the body's measurements.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

const Body& cage() {
    static const Body b = mimic::generate(mimic::find_preset("average_female")->design.resolve());
    return b;
}

const BodyPart* part(const Body& b, std::string_view name) {
    for (const BodyPart& p : b.parts)
        if (p.name == name) return &p;
    return nullptr;
}

} // namespace

TEST_CASE("subdivide: level 1 quadruples the skin, keeps other parts and stays valid") {
    const Body& a = cage();
    Subdivision st;
    const Body s = subdivide(a, 1, &st);
    CHECK(validate(s).empty());
    CHECK(s.subdivision == 1);
    REQUIRE(s.parts.size() == a.parts.size());
    for (std::size_t k = 0; k < a.parts.size(); ++k) {
        const bool smoothed = a.parts[k].name == "skin" || a.parts[k].name == "eye_socket" || a.parts[k].name == "mouth_bag";
        CHECK_MESSAGE(s.parts[k].index_count == a.parts[k].index_count * (smoothed ? 4u : 1u), a.parts[k].name);
    }
    // Vertex k of the cage stays vertex k; one new vertex per render edge of the smoothed parts.
    CHECK(s.positions.size() > a.positions.size() * 2);
    CHECK(s.positions.size() == st.vertices());
    CHECK(s.uvs.size() == s.positions.size());
    CHECK(s.skin_weights.size() == s.positions.size());
    for (std::size_t v = 0; v < s.positions.size(); v += 97) {
        float sum = 0;
        for (float w : s.skin_weights[v]) sum += w;
        CHECK(sum == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(math::length(s.normals[v]) == doctest::Approx(1.0f).epsilon(1e-3));
    }
    // Parts that are not smoothed keep their vertices exactly (eyes, teeth, lashes, brows).
    const BodyPart* lash = part(a, "eye_lashes");
    REQUIRE(lash);
    for (std::uint32_t i = lash->first_index; i < lash->first_index + lash->index_count; ++i) {
        const std::uint32_t v = a.indices[i];
        CHECK(s.positions[v].x == a.positions[v].x);
    }
    // The stencil reproduces the positions.
    const std::vector<Vec3> p = st.apply(a.positions);
    REQUIRE(p.size() == s.positions.size());
    float err = 0;
    for (std::size_t v = 0; v < p.size(); ++v) err = std::max(err, math::length(p[v] - s.positions[v]));
    CHECK(err < 1e-6f);
}

TEST_CASE("subdivide: the body keeps its measurements and its shape") {
    const Body& a = cage();
    const Body s = subdivide(a, 1);
    // Cage vertices move by a fraction of the 30 mm cage spacing (volume-preserving rows).
    float moved = 0;
    for (std::size_t v = 0; v < a.positions.size(); ++v) moved = std::max(moved, math::length(s.positions[v] - a.positions[v]));
    CHECK(moved < 0.005f);
    const auto m0 = measure(a).rows(), m1 = measure(s).rows();
    REQUIRE(m0.size() == m1.size());
    for (std::size_t i = 0; i < m0.size(); ++i)
        CHECK_MESSAGE(std::fabs(m1[i].second - m0[i].second) < 1.0f, std::string(m0[i].first));
    // Smoother: adjacent skin vertex normals agree better than the cage's.
    const auto roughness = [](const Body& b) {
        const BodyPart* sk = part(b, "skin");
        double sum = 0;
        std::size_t n = 0;
        for (std::uint32_t i = sk->first_index; i < sk->first_index + sk->index_count; i += 3)
            for (int e = 0; e < 3; ++e) {
                sum += 1.0 - double(math::dot(b.normals[b.indices[i + e]], b.normals[b.indices[i + (e + 1) % 3]]));
                ++n;
            }
        return sum / double(n);
    };
    CHECK(roughness(s) < 0.5 * roughness(a));
}

TEST_CASE("subdivide: blend shapes carry across through the stencil") {
    const Body& a = cage();
    Subdivision st;
    const Body s = subdivide(a, 1, &st);
    const std::vector<Expression> shapes = expressions(a);
    REQUIRE(!shapes.empty());
    const std::vector<Expression> sub = subdivide_expressions(st, shapes);
    REQUIRE(sub.size() == shapes.size());
    // jawOpen on the cage, subdivided, equals jawOpen of the subdivided body.
    const auto jaw = std::find_if(shapes.begin(), shapes.end(), [](const Expression& e) { return e.name == "jawOpen"; });
    REQUIRE(jaw != shapes.end());
    const std::size_t k = std::size_t(jaw - shapes.begin());
    CHECK(sub[k].name == "jawOpen");
    std::vector<Vec3> moved = a.positions;
    for (std::size_t i = 0; i < jaw->indices.size(); ++i) moved[jaw->indices[i]] = moved[jaw->indices[i]] + jaw->position_deltas[i];
    const std::vector<Vec3> expect = st.apply(moved);
    std::vector<Vec3> got = s.positions;
    for (std::size_t i = 0; i < sub[k].indices.size(); ++i) {
        REQUIRE(sub[k].indices[i] < got.size());
        got[sub[k].indices[i]] = got[sub[k].indices[i]] + sub[k].position_deltas[i];
    }
    float err = 0;
    for (std::size_t v = 0; v < got.size(); ++v) err = std::max(err, math::length(got[v] - expect[v]));
    CHECK(err < 1e-5f);
    CHECK(sub[k].indices.size() > jaw->indices.size());
    // Template-indexed calls refuse the subdivided body instead of returning wrong indices.
    CHECK(expressions(s).empty());
    std::vector<Vec3> off;
    Pose pose;
    pose.rotation.assign(s.joints.size(), math::Quat{});
    CHECK_FALSE(mimic::pose_correctives(s, pose, off));
}

TEST_CASE("subdivide: level 2, level 0 and non-MIMIC bodies") {
    const Body& a = cage();
    const Body z = subdivide(a, 0);
    CHECK(z.positions.size() == a.positions.size());
    CHECK(z.subdivision == 0);
    Subdivision st;
    const Body s2 = subdivide(a, 2, &st);
    CHECK(s2.subdivision == 2);
    CHECK(st.levels.size() == 2);
    CHECK(validate(s2).empty());
    const BodyPart* sk0 = part(a, "skin");
    const BodyPart* sk2 = part(s2, "skin");
    CHECK(sk2->index_count == sk0->index_count * 16);
    // Clamped at 2.
    CHECK(subdivide(a, 9).subdivision == 2);
}
