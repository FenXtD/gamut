// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom skin binding (ADR-0974).
#include "gamut/groom/binding.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;

// A unit-ish sphere "head" with a scalp mask on the upper half.
Surface sphere_head(float r = 0.1f) {
    Surface s;
    const int rings = 24, sectors = 36;
    for (int i = 0; i <= rings; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (int j = 0; j <= sectors; ++j) {
            const float ph = 2 * kPi * static_cast<float>(j) / static_cast<float>(sectors);
            const Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            s.positions.push_back(n * r);
            s.normals.push_back(n);
            s.mask.push_back(n.y > 0.2f ? 1.0f : 0.0f);
        }
    }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sectors + 1) + j), b = a + static_cast<std::uint32_t>(sectors + 1);
            if (i != 0) s.indices.insert(s.indices.end(), {a, b, a + 1});
            if (i + 1 != rings) s.indices.insert(s.indices.end(), {a + 1, b, b + 1});
        }
    return s;
}

Layer grow(const Surface& s, float length = 0.08f) {
    Style st = region_style(Region::Scalp);
    st.length = length;
    st.max_strands = 2000;
    auto l = grow_layer(s, Region::Scalp, st, 11);
    REQUIRE(l.ok());
    return std::move(*l);
}

float max_diff(const std::vector<Vec3>& a, const std::vector<Vec3>& b) {
    REQUIRE(a.size() == b.size());
    float m = 0;
    for (std::size_t i = 0; i < a.size(); ++i) m = std::max(m, math::length(a[i] - b[i]));
    return m;
}

} // namespace

TEST_CASE("select_surface keeps the triangles above the weight threshold and maps vertices back") {
    // Two quads side by side (four triangles); weight the right-hand one.
    const std::vector<Vec3> pos{{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, 1, 0}, {1, 1, 0}, {2, 1, 0}};
    const std::vector<std::uint32_t> idx{0, 1, 4, 0, 4, 3, 1, 2, 5, 1, 5, 4};
    const std::vector<float> w{0, 1, 1, 0, 1, 1};
    auto sel = select_surface(pos, {}, idx, w, 0.5f);
    REQUIRE(sel.ok());
    CHECK(sel->surface.indices.size() == 6);
    CHECK(sel->surface.positions.size() == 4);
    for (std::size_t i = 0; i < sel->surface.positions.size(); ++i)
        CHECK(math::length(sel->surface.positions[i] - pos[sel->source_vertices[i]]) == 0.0f);
    // No weights keeps everything; an impossible threshold is an error, as is a bad index.
    CHECK(select_surface(pos, {}, idx, {}, 0.5f)->surface.indices.size() == idx.size());
    CHECK_FALSE(select_surface(pos, {}, idx, w, 2.0f).ok());
    const std::vector<std::uint32_t> bad{0, 1, 9};
    CHECK_FALSE(select_surface(pos, {}, bad, {}, 0.0f).ok());
}

TEST_CASE("a bound groom on an unmoved surface reproduces its rest guides") {
    const Surface s = sphere_head();
    const Layer layer = grow(s);
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    CHECK(b->size() == layer.guides.size());
    CHECK_FALSE(b->vertices.empty());
    std::vector<Attachment> roots;
    bound_roots(*b, s.positions, 1.0f, roots);
    std::vector<Vec3> placed;
    place_guides(layer, roots, placed);
    CHECK(max_diff(placed, guide_points(layer)) < 1e-5f);
}

TEST_CASE("bound guides follow a rigid motion of the surface exactly") {
    const Surface s = sphere_head();
    const Layer layer = grow(s);
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    const Quat q = Quat::axis_angle({0.3f, 1, 0.2f}, 1.1f);
    const Vec3 t{0.4f, 1.6f, -0.2f};
    const float scale = 1.5f;
    std::vector<Vec3> moved;
    for (const Vec3 p : s.positions) moved.push_back(t + q.rotate(p * scale));
    std::vector<Attachment> roots;
    bound_roots(*b, moved, scale, roots);
    std::vector<Vec3> placed, expected;
    place_guides(layer, roots, placed);
    for (const Vec3 p : guide_points(layer)) expected.push_back(t + q.rotate(p * scale));
    CHECK(max_diff(placed, expected) < 1e-4f);
}

TEST_CASE("bound guides follow local skin deformation, not one head transform") {
    const Surface s = sphere_head();
    const Layer layer = grow(s);
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    // Push the right half of the scalp out by 2 cm (smoothly, so no triangle tears).
    std::vector<Vec3> moved = s.positions;
    for (Vec3& p : moved) {
        const float w = std::clamp((p.x - 0.01f) / 0.02f, 0.0f, 1.0f);
        p = p + Vec3{0.02f * w, 0, 0};
    }
    std::vector<Attachment> roots;
    bound_roots(*b, moved, 1.0f, roots);
    int left = 0, right = 0;
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        const Vec3 rest = layer.guides[g].points[0];
        const Vec3 now = roots[g].position + roots[g].rotation.rotate(rest);
        if (rest.x < -0.03f) {
            CHECK(math::length(now - rest) < 1e-5f);
            ++left;
        } else if (rest.x > 0.05f) {
            CHECK(std::abs((now.x - rest.x) - 0.02f) < 1e-4f);
            ++right;
        }
    }
    CHECK(left > 10);
    CHECK(right > 10);
}

TEST_CASE("guides whose triangle is stale are rebound to the nearest triangle") {
    const Surface s = sphere_head();
    Layer layer = grow(s);
    for (Guide& g : layer.guides) g.triangle = 1u << 30; // out of range
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    std::vector<Attachment> roots;
    bound_roots(*b, s.positions, 1.0f, roots);
    std::vector<Vec3> placed;
    place_guides(layer, roots, placed);
    CHECK(max_diff(placed, guide_points(layer)) < 1e-5f);
    Surface empty;
    CHECK_FALSE(bind_layer(layer, empty).ok());
}

TEST_CASE("the guide simulation follows per-guide root attachments") {
    const Surface s = sphere_head();
    const Layer layer = grow(s, 0.12f);
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    std::vector<Attachment> roots;
    bound_roots(*b, s.positions, 1.0f, roots);
    GuideSim sim;
    sim.reset(layer, roots);
    // Kinematic: positions are exactly the placed rest guides under a deformation.
    std::vector<Vec3> moved = s.positions;
    for (Vec3& p : moved) p = p + Vec3{0, 0.01f * std::max(p.x, 0.0f) / 0.1f, 0};
    bound_roots(*b, moved, 1.0f, roots);
    SimSettings kin;
    kin.kinematic = true;
    sim.step(1.0f / 60.0f, roots, kin);
    std::vector<Vec3> placed;
    place_guides(layer, roots, placed);
    const std::vector<Vec3> got(sim.positions().begin(), sim.positions().end());
    CHECK(max_diff(got, placed) < 1e-6f);
    // Dynamic: roots stay pinned to the skin and segment lengths hold while the head turns.
    SimSettings dyn;
    const Sphere collider{{0, 0, 0}, 0.097f};
    for (int f = 0; f < 90; ++f) {
        const Quat q = Quat::axis_angle({0, 1, 0}, 0.8f * std::sin(static_cast<float>(f) * 0.1f));
        std::vector<Vec3> turned;
        for (const Vec3 p : moved) turned.push_back(q.rotate(p));
        bound_roots(*b, turned, 1.0f, roots);
        const Sphere c{q.rotate(collider.centre), collider.radius};
        sim.step(1.0f / 60.0f, roots, dyn, std::span(&c, 1));
    }
    CHECK_FALSE(sim.stats().reset);
    CHECK(sim.stats().max_stretch < 0.02f);
    const auto pos = sim.positions();
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        const Vec3 rest = layer.guides[g].points[0];
        const Vec3 want = roots[g].position + roots[g].rotation.rotate(rest);
        CHECK(math::length(pos[g * sim.points_per_guide()] - want) < 1e-5f);
    }
    // A mismatched attachment count is ignored rather than read out of bounds.
    std::vector<Attachment> two(2);
    if (layer.guides.size() != 2) sim.step(1.0f / 60.0f, two, dyn);
}

TEST_CASE("select_morphs keeps the bound vertices of each target and morph_surface applies them") {
    // Source mesh of 6 vertices; the selection keeps source vertices 1, 2, 4 and 5 (surface 0..3).
    SurfaceSelection sel;
    sel.surface.positions = {{1, 0, 0}, {2, 0, 0}, {1, 1, 0}, {2, 1, 0}};
    sel.source_vertices = {1, 2, 4, 5};
    const std::vector<std::uint32_t> needed{0, 2, 3}; // surface vertex 1 is not read by any root
    const std::vector<std::uint32_t> va{0, 1, 2, 5}, vb{3}, vc{2, 4};
    const std::vector<Vec3> pa{{9, 9, 9}, {0, 1, 0}, {0, 0, 5}, {0, 0, 1}}, pb{{1, 1, 1}}, pc{{0, 0, 0}, {0.5f, 0, 0}};
    const std::vector<MorphTargetView> targets{{va, pa}, {vb, pb}, {vc, pc}};
    const SurfaceMorphs m = select_morphs(sel, needed, targets);
    // Target 1 moves only source vertex 3 (not selected) and is dropped; target 0 keeps source
    // 1 and 5 (surface 0 and 3); source 2 (surface 1) is not needed; target 2 keeps source 4 only
    // (its zero delta on source 2 is dropped).
    REQUIRE(m.targets.size() == 2);
    CHECK(m.targets[0].target == 0);
    CHECK(m.targets[0].vertices == std::vector<std::uint32_t>{0, 3});
    CHECK(m.targets[1].target == 2);
    CHECK(m.targets[1].vertices == std::vector<std::uint32_t>{2});
    std::vector<Vec3> out(4, Vec3{-1, -1, -1});
    const std::vector<float> weights{0.5f, 1.0f, 2.0f};
    CHECK(morph_surface(m, weights, sel.surface.positions, needed, out));
    CHECK(math::length(out[0] - Vec3{1, 0.5f, 0}) < 1e-6f);
    CHECK(math::length(out[1] - Vec3{-1, -1, -1}) == 0.0f); // not needed: untouched
    CHECK(math::length(out[2] - Vec3{2, 1, 0}) < 1e-6f);
    CHECK(math::length(out[3] - Vec3{2, 1, 0.5f}) < 1e-6f);
    // Zero, missing and non-finite weights give the rest positions.
    const std::vector<float> none{0.0f, 1.0f, std::nanf("")};
    CHECK_FALSE(morph_surface(m, none, sel.surface.positions, needed, out));
    CHECK(math::length(out[3] - sel.surface.positions[3]) == 0.0f);
    CHECK_FALSE(morph_surface(m, {}, sel.surface.positions, needed, out));
}

TEST_CASE("bound roots follow a morph target on the scalp") {
    const Surface s = sphere_head();
    const Layer layer = grow(s);
    auto b = bind_layer(layer, s);
    REQUIRE(b.ok());
    // A "brow raise": the front of the scalp (z > 0.04) moves up 1 cm, smoothly.
    std::vector<std::uint32_t> verts;
    std::vector<Vec3> deltas;
    for (std::uint32_t v = 0; v < s.positions.size(); ++v) {
        const float w = std::clamp((s.positions[v].z - 0.02f) / 0.03f, 0.0f, 1.0f);
        if (w > 0) verts.push_back(v), deltas.push_back({0, 0.01f * w, 0});
    }
    SurfaceSelection sel;
    sel.surface = s;
    for (std::uint32_t v = 0; v < s.positions.size(); ++v) sel.source_vertices.push_back(v);
    const std::vector<MorphTargetView> targets{{verts, deltas}};
    const SurfaceMorphs m = select_morphs(sel, b->vertices, targets);
    REQUIRE_FALSE(m.empty());
    std::vector<Vec3> morphed;
    const std::vector<float> w{1.0f};
    REQUIRE(morph_surface(m, w, s.positions, b->vertices, morphed));
    std::vector<Attachment> roots;
    bound_roots(*b, morphed, 1.0f, roots);
    int front = 0, back = 0;
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        const Vec3 rest = layer.guides[g].points[0];
        const Vec3 now = roots[g].position + roots[g].rotation.rotate(rest);
        if (rest.z > 0.06f) {
            CHECK(std::abs((now.y - rest.y) - 0.01f) < 1e-4f);
            ++front;
        } else if (rest.z < 0.0f) {
            CHECK(math::length(now - rest) < 1e-5f);
            ++back;
        }
    }
    CHECK(front > 5);
    CHECK(back > 10);
}
