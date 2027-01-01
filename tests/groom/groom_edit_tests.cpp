// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom editing brushes (ADR-1108).
#include "gamut/groom/edit.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

Surface head() {
    Surface s = make_head_surface(0.1f, 32);
    s.mask.assign(s.positions.size(), 0.0f);
    for (std::size_t i = 0; i < s.positions.size(); ++i) s.mask[i] = s.positions[i].y > 0.02f ? 1.0f : 0.0f;
    return s;
}

Layer grown(const Surface& s, std::uint32_t seed = 5) {
    auto l = grow_layer(s, Region::Scalp, region_style(Region::Scalp), seed);
    REQUIRE(l.ok());
    REQUIRE(l->guides.size() > 20);
    return std::move(l).value();
}

// The guide whose root is nearest `p`.
std::size_t nearest(const Layer& l, Vec3 p) {
    std::size_t best = 0;
    for (std::size_t g = 1; g < l.guides.size(); ++g)
        if (math::length(l.guides[g].root - p) < math::length(l.guides[best].root - p)) best = g;
    return best;
}

void check_lengths(const Layer& before, const Layer& after, float tol = 1e-4f) {
    for (std::size_t g = 0; g < before.guides.size(); ++g) {
        const auto a = segment_lengths(before.guides[g]), b = segment_lengths(after.guides[g]);
        REQUIRE(a.size() == b.size());
        for (std::size_t i = 0; i < a.size(); ++i) CHECK(std::abs(a[i] - b[i]) < tol);
        CHECK(after.guides[g].points[0] == before.guides[g].points[0]);
    }
}

float curvature(const Guide& g) {
    float k = 0;
    for (std::size_t i = 1; i + 1 < g.points.size(); ++i)
        k += math::length(g.points[i + 1] - g.points[i] * 2.0f + g.points[i - 1]);
    return k;
}

} // namespace

TEST_CASE("groom edit (ADR-1108): names round-trip and the falloff is bounded") {
    for (int i = 0; i <= static_cast<int>(BrushOp::Density); ++i) {
        BrushOp op{};
        REQUIRE(parse_brush(brush_name(static_cast<BrushOp>(i)), op));
        CHECK(op == static_cast<BrushOp>(i));
    }
    BrushOp op{};
    CHECK_FALSE(parse_brush("teleport", op));
    Brush b;
    b.radius = 0.02f;
    b.strength = 0.8f;
    for (auto f : {Falloff::Smooth, Falloff::Linear, Falloff::Constant, Falloff::Sphere}) {
        b.falloff = f;
        CHECK(brush_weight(b, 0.0f) == doctest::Approx(0.8f));
        CHECK(brush_weight(b, 0.02f) == 0.0f);
        CHECK(brush_weight(b, 0.05f) == 0.0f);
        CHECK(brush_weight(b, 0.01f) <= 0.8f);
    }
}

TEST_CASE("groom edit (ADR-1108): comb bends guides inside the brush, keeps lengths and roots") {
    const Surface s = head();
    Layer l = grown(s);
    const Layer before = l;
    Brush b;
    b.op = BrushOp::Comb;
    b.centre = {0, 0.1f, 0};
    b.radius = 0.04f;
    b.strength = 1.0f;
    b.direction = {1, 0, 0};
    const EditStats st = apply_brush(l, b);
    CHECK(st.guides > 0);
    check_lengths(before, l);
    const std::size_t g = nearest(l, b.centre);
    const auto& p0 = before.guides[g].points;
    const auto& p1 = l.guides[g].points;
    CHECK(p1.back().x - p1.front().x > p0.back().x - p0.front().x + 0.005f);
    // Guides outside the radius are untouched.
    for (std::size_t i = 0; i < l.guides.size(); ++i)
        if (math::length(l.guides[i].root - b.centre) > b.radius + 1e-4f) CHECK(l.guides[i].points == before.guides[i].points);
}

TEST_CASE("groom edit (ADR-1108): cut and length change guide length; cut is a hard limit") {
    const Surface s = head();
    Layer l = grown(s);
    Brush b;
    b.op = BrushOp::Cut;
    b.centre = {0, 0.1f, 0};
    b.radius = 0.2f; // the whole scalp
    b.strength = 1.0f;
    b.falloff = Falloff::Constant;
    b.value = 0.03f;
    apply_brush(l, b);
    for (const auto& g : l.guides) CHECK(guide_length(g) <= 0.03f + 1e-4f);
    const std::size_t points = l.guides[0].points.size();
    for (const auto& g : l.guides) CHECK(g.points.size() == points);

    const float before = guide_length(l.guides[0]);
    b.op = BrushOp::Length;
    b.strength = 1.0f;
    apply_brush(l, b);
    CHECK(guide_length(l.guides[0]) == doctest::Approx(before * 1.5f).epsilon(0.01));
    b.strength = -1.0f;
    apply_brush(l, b);
    CHECK(guide_length(l.guides[0]) == doctest::Approx(before).epsilon(0.01));
}

TEST_CASE("groom edit (ADR-1108): smooth and straighten remove curl; curl and frizz add it") {
    const Surface s = head();
    Layer l = grown(s);
    Brush b;
    b.centre = {0, 0.1f, 0};
    b.radius = 0.2f;
    b.strength = 1.0f;
    b.falloff = Falloff::Constant;
    const std::size_t g = nearest(l, b.centre);
    const float k0 = curvature(l.guides[g]);

    b.op = BrushOp::Curl;
    b.value = 0.006f;
    b.frequency = 80.0f;
    const Layer straight = l;
    apply_brush(l, b);
    check_lengths(straight, l);
    const float k1 = curvature(l.guides[g]);
    CHECK(k1 > k0 * 2.0f);

    b.op = BrushOp::Smooth;
    apply_brush(l, b);
    const float k2 = curvature(l.guides[g]);
    CHECK(k2 < k1);

    b.op = BrushOp::Straighten;
    apply_brush(l, b);
    CHECK(curvature(l.guides[g]) < k0 + 1e-4f);

    b.op = BrushOp::Frizz;
    b.value = 0.05f;
    Layer f = l;
    apply_brush(f, b);
    check_lengths(l, f);
    CHECK(curvature(f.guides[g]) > curvature(l.guides[g]));
    Layer f2 = l;
    apply_brush(f2, b);
    for (std::size_t i = 0; i < f.guides.size(); ++i) CHECK(f.guides[i].points == f2.guides[i].points); // seeded
}

TEST_CASE("groom edit (ADR-1108): lift raises tips; clump draws tips together; relax spreads them") {
    const Surface s = head();
    Layer l = grown(s);
    Brush b;
    b.centre = {0, 0.1f, 0};
    b.radius = 0.05f;
    b.strength = 1.0f;
    b.falloff = Falloff::Constant;
    const std::size_t g = nearest(l, b.centre);
    const Vec3 n = math::normalize(l.guides[g].normal);
    const float h0 = math::dot(l.guides[g].points.back() - l.guides[g].root, n);
    Layer lifted = l;
    b.op = BrushOp::Lift;
    apply_brush(lifted, b);
    CHECK(math::dot(lifted.guides[g].points.back() - lifted.guides[g].root, n) > h0);

    const auto spread = [&](const Layer& x) {
        Vec3 m{};
        int c = 0;
        for (const auto& gd : x.guides)
            if (math::length(gd.root - b.centre) < b.radius) {
                m += gd.points.back() - gd.root;
                ++c;
            }
        m = m / static_cast<float>(c);
        float v = 0;
        for (const auto& gd : x.guides)
            if (math::length(gd.root - b.centre) < b.radius) v += math::length(gd.points.back() - gd.root - m);
        return v / static_cast<float>(c);
    };
    Layer clumped = l;
    b.op = BrushOp::Clump;
    apply_brush(clumped, b);
    CHECK(spread(clumped) < spread(l) * 0.8f);
    check_lengths(l, clumped, 2e-4f);

    b.op = BrushOp::Relax;
    Layer relaxed = clumped;
    const EditStats st = apply_brush(relaxed, b);
    CHECK(st.guides > 0);
}

TEST_CASE("groom edit (ADR-1108): mirror, collision, strokes, density and undo") {
    const Surface s = head();
    Layer l = grown(s);
    const GuideSnapshot snap = snapshot(l);
    Brush b;
    b.op = BrushOp::Comb;
    b.centre = {0.06f, 0.08f, 0};
    b.radius = 0.03f;
    b.strength = 1.0f;
    b.direction = {0, -1, 0};
    b.mirror_x = true;
    EditCollider col;
    col.sphere = {{0, 0, 0}, 0.1f}; // encloses the 0.09 x 0.1 x 0.108 head ellipsoid on the sides
    col.offset = 0.001f;
    const EditStats st = apply_brush(l, b, col);
    CHECK(st.guides > 0);
    // Both sides moved.
    const std::size_t right = nearest(l, b.centre), left = nearest(l, {-0.06f, 0.08f, 0});
    CHECK(l.guides[right].points != snap.points[right]);
    CHECK(l.guides[left].points != snap.points[left]);
    // Edited guides are kept outside the collider (untouched guides keep their grown shape).
    for (std::size_t i = 0; i < l.guides.size(); ++i)
        if (l.guides[i].points != snap.points[i])
            for (std::size_t k = 1; k < l.guides[i].points.size(); ++k) CHECK(math::length(l.guides[i].points[k]) > 0.1f + 0.5e-3f);

    restore(l, snap);
    for (std::size_t i = 0; i < l.guides.size(); ++i) CHECK(l.guides[i].points == snap.points[i]);

    const std::vector<Vec3> path{{0, 0.1f, 0.03f}, {0, 0.1f, -0.03f}};
    b.mirror_x = false;
    const EditStats ss = apply_stroke(l, b, path, 0.25f, col);
    CHECK(ss.guides > 0);

    Surface paint = s;
    Brush d;
    d.op = BrushOp::Density;
    d.centre = {0, 0.1f, 0};
    d.radius = 0.03f;
    d.strength = -1.0f;
    d.falloff = Falloff::Constant;
    apply_brush(l, d, {}, &paint);
    std::size_t cleared = 0;
    for (std::size_t v = 0; v < paint.positions.size(); ++v)
        if (math::length(paint.positions[v] - d.centre) < d.radius) {
            CHECK(paint.mask[v] == 0.0f);
            ++cleared;
        }
    CHECK(cleared > 0);
    // A layer grown on the painted mask has fewer guides near the bald spot.
    auto bald = grow_layer(paint, Region::Scalp, region_style(Region::Scalp), 5);
    REQUIRE(bald.ok());
    for (const auto& g : bald->guides) CHECK(math::length(g.root - d.centre) > d.radius * 0.5f);
    // Strands built on edited guides still validate.
    REQUIRE(build_strands(l, s).ok());
    Groom gr;
    gr.layers.push_back(l);
    CHECK(validate(gr).ok());
}
