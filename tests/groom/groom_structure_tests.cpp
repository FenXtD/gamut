// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair structures and tied guides (ADR-1116).
#include "gamut/groom/structure.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

Surface scalp() { return make_head_surface(0.1f, 32); }

HeadFrame frame_of(const Surface& s) {
    HeadFrame h;
    h.head = fit_sphere(s.positions);
    return h;
}

// A spine down the back of the head and off it, like a braid from the crown to below the nape.
std::vector<Vec3> back_spine(const HeadFrame& h, float off, float hang_below) {
    std::vector<Vec3> sp;
    const float r = h.head.radius + h.clearance + off;
    for (int i = 0; i <= 40; ++i) {
        const float a = 0.25f + 1.45f * static_cast<float>(i) / 40.0f; // from near the crown to the nape
        sp.push_back(h.head.centre + Vec3{0, std::cos(a), -std::sin(a)} * r);
    }
    const Vec3 end = sp.back();
    for (int i = 1; i <= 10; ++i) sp.push_back(end + Vec3{0, -hang_below * static_cast<float>(i) / 10.0f, -0.004f * static_cast<float>(i)});
    return sp;
}

// Worst depth inside the head sphere, allowing each curve's first points to sit as deep as its
// root (a real scalp is not a sphere), and nothing past its first half.
float min_head_distance(const CurveBuffer& c, const HeadFrame& h) {
    float best = 1e30f;
    for (std::size_t k = 0; k < c.count(); ++k) {
        const auto curve = c.curve(k);
        const float root = std::min(math::length(curve[0] - h.head.centre) - h.head.radius, 0.0f);
        for (std::size_t i = 0; i < curve.size(); ++i) {
            const float d = math::length(curve[i] - h.head.centre) - h.head.radius;
            best = std::min(best, i * 2 < curve.size() ? d - root : d);
        }
    }
    return best;
}

std::vector<Vec3> sample_roots(const Surface& s, float min_y, float max_y, std::size_t step) {
    std::vector<Vec3> r;
    for (std::size_t i = 0; i < s.positions.size(); i += step)
        if (s.positions[i].y > min_y && s.positions[i].y < max_y) r.push_back(s.positions[i]);
    return r;
}

} // namespace

TEST_CASE("groom structures (ADR-1116): a three-strand plait crosses its strands alternately and they never meet") {
    BraidSpec b;
    b.spine = {{0, 0, 0}, {0, -0.3f, 0}};
    b.out = {0, 0, 1};
    const std::uint32_t samples = 1200;
    const auto strands = braid_strands(b, samples);
    REQUIRE(strands.size() == 3);
    // Closest pass relative to the bundle diameter there (the braid tapers to end_width).
    float closest = 1e30f;
    for (std::size_t i = 0; i < samples; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(samples - 1);
        const float bundle = 2.0f * b.strand_radius * (1.0f + (b.end_width - 1.0f) * u);
        for (int a = 0; a < 3; ++a)
            for (int c = a + 1; c < 3; ++c) closest = std::min(closest, math::length(strands[a][i] - strands[c][i]) / bundle);
    }
    MESSAGE("closest pass between plait strands " << closest << " bundle diameters (tightness " << b.tightness << ")");
    CHECK(closest >= 0.99f / b.tightness);
    // At every crossing (two strands at the same lateral place) one is on top (+z); each strand
    // alternates over and under.
    const auto lateral = [&](int k, std::size_t i) { return strands[k][i].x; };
    for (int k = 0; k < 3; ++k) {
        std::vector<int> pattern;
        for (std::size_t i = 1; i < samples; ++i)
            for (int o = 0; o < 3; ++o) {
                if (o == k) continue;
                const float d0 = lateral(k, i - 1) - lateral(o, i - 1), d1 = lateral(k, i) - lateral(o, i);
                if ((d0 < 0) != (d1 < 0)) pattern.push_back(strands[k][i].z > strands[o][i].z ? 1 : -1);
            }
        REQUIRE(pattern.size() >= 8);
        int alternations = 0;
        for (std::size_t i = 1; i < pattern.size(); ++i) alternations += pattern[i] != pattern[i - 1] ? 1 : 0;
        CHECK(alternations == static_cast<int>(pattern.size()) - 1);
    }
    // Dutch: every crossing is the other way up.
    BraidSpec d = b;
    d.dutch = true;
    const auto ds = braid_strands(d, samples);
    for (std::size_t i = 0; i < samples; i += 37)
        for (int k = 0; k < 3; ++k) CHECK(ds[k][i].z == doctest::Approx(-strands[k][i].z).epsilon(1e-4));
}

TEST_CASE("groom structures (ADR-1116): a rope twist winds two strands round each other") {
    BraidSpec b;
    b.weave = Weave::Twist;
    b.spine = {{0, 0, 0}, {0, -0.2f, 0}};
    const auto s = braid_strands(b, 400);
    REQUIRE(s.size() == 2);
    float lo = 1e30f, hi = 0;
    for (std::size_t i = 0; i < 400; ++i) {
        const float d = math::length(s[0][i] - s[1][i]);
        lo = std::min(lo, d), hi = std::max(hi, d);
        // Opposite each other about the spine.
        CHECK(math::length((s[0][i] + s[1][i]) * 0.5f - Vec3{0, s[0][i].y, 0}) < 1e-4f);
    }
    CHECK(lo >= 2.0f * b.strand_radius * b.end_width * b.tightness * 0.99f);
}

TEST_CASE("groom structures (ADR-1116): braid fibres stay in their bundles, outside the head, and French fibres root on it") {
    const Surface s = scalp();
    const HeadFrame h = frame_of(s);
    BraidSpec b;
    b.head = h;
    b.spine = back_spine(h, 0.009f, 0.12f);
    b.out = math::normalize(b.spine[0] - h.head.centre);
    b.fibres = 12;
    const CurveBuffer hanging = braid(b);
    CHECK(hanging.count() == 1 + 3 * 12); // the core leader, then the fibres
    CHECK(hanging.widths[0] == 0.0f);
    for (std::size_t c = 1; c < hanging.count(); ++c) CHECK(hanging.leaders[c] == 0);
    CHECK(min_head_distance(hanging, h) >= h.clearance * 0.99f);
    // The braid lies on the head down to the nape: that part is held.
    for (const float t : hanging.ties) CHECK(t > 0.3f);

    {
        // An absurd tail at the finest pitch is capped like the braid body instead of allocating
        // millions of points per fibre; an infinite tail no longer reaches an undefined cast (ADR-1412).
        BraidSpec big = b;
        big.pitch = 0.002f;
        big.samples_per_cycle = 64;
        big.tail = 1000.0f;
        const CurveBuffer capped = braid(big);
        CHECK(capped.count() == hanging.count());
        CHECK(capped.points.size() <= capped.count() * (2 * 4097 + 64));
        big.tail = std::numeric_limits<float>::infinity();
        CHECK(braid(big).count() >= 1);
    }

    b.feed = 0.6f;
    const CurveBuffer french = braid(b);
    REQUIRE(french.count() == 37);
    std::size_t rooted_on_head = 0, fed = 0;
    float lowest_tie = 1;
    for (std::size_t c = 1; c < french.count(); ++c) {
        const Vec3 root = french.curve(c)[0];
        if (std::abs(math::length(root - h.head.centre) - h.head.radius) < 1e-4f) ++rooted_on_head;
        if (math::length(root - b.spine[0]) > 0.02f) ++fed;
        lowest_tie = std::min(lowest_tie, french.ties[c]);
    }
    MESSAGE(fed << " of 36 French fibres join the braid along the scalp; lowest tie " << lowest_tie);
    CHECK(rooted_on_head >= 30);
    CHECK(fed >= 18);
    CHECK(lowest_tie > 0.05f);
    CHECK(min_head_distance(french, h) >= -1e-5f);

    auto layer = structure_layer(s, french, region_style(Region::Scalp), 3, "french braid");
    REQUIRE(layer.ok());
    const Layer& l = layer.value();
    CHECK(l.guides.size() == 37);
    for (std::size_t i = 1; i < l.guides.size(); ++i) CHECK(l.guides[i].leader == 0);
    std::size_t tied = 0;
    for (const Guide& g : l.guides) tied += g.tie > 0 ? 1 : 0;
    CHECK(tied == 37);
    Groom groom{"braid", {l}};
    CHECK(validate(groom).ok());
    auto back = from_json(to_json(groom));
    REQUIRE(back.ok());
    for (std::size_t i = 0; i < l.guides.size(); ++i) {
        CHECK(back.value().layers[0].guides[i].tie == l.guides[i].tie);
        CHECK(back.value().layers[0].guides[i].leader == l.guides[i].leader);
    }
    Groom broken = groom;
    broken.layers[0].guides[0].leader = 1; // a leader may not follow a follower
    CHECK_FALSE(validate(broken).ok());
}

TEST_CASE("groom structures (ADR-1116): a ponytail gathers every root through its band and hangs below it") {
    const Surface s = scalp();
    const HeadFrame h = frame_of(s);
    const std::vector<Vec3> roots = sample_roots(s, 0.0f, 1.0f, 3);
    REQUIRE(roots.size() > 100);
    GatherSpec g;
    g.head = h;
    g.roots = roots;
    g.tie = h.head.centre + Vec3{0, 0.55f, -0.83f} * h.head.radius;
    const CurveBuffer c = gather(g);
    REQUIRE(c.count() == roots.size());
    const Vec3 band = h.head.centre + math::normalize(g.tie - h.head.centre) * (h.head.radius + h.clearance + g.tie_radius);
    for (std::size_t i = 0; i < c.count(); ++i) {
        const auto curve = c.curve(i);
        CHECK(math::length(curve[0] - roots[i]) < 1e-6f);
        float best = 1e30f;
        for (const Vec3 p : curve) best = std::min(best, math::length(p - band));
        CHECK(best <= g.tie_radius * 1.01f);
        CHECK(c.ties[i] > 0.0f);
        CHECK(c.ties[i] < 1.0f);
        CHECK(curve.back().y < band.y - 0.05f);
    }
    CHECK(min_head_distance(c, h) >= -1e-5f);

    g.tail = Gather::Bun;
    const CurveBuffer bun = gather(g);
    REQUIRE(bun.count() == roots.size());
    const Vec3 axis = math::normalize(g.tie - h.head.centre);
    float reach = 0;
    for (std::size_t i = 0; i < bun.count(); ++i) {
        CHECK(bun.ties[i] == 1.0f);
        const auto curve = bun.curve(i);
        for (std::size_t k = curve.size() / 2; k < curve.size(); ++k) {
            const Vec3 d = curve[k] - band;
            reach = std::max(reach, math::length(d - axis * math::dot(d, axis)));
        }
    }
    MESSAGE("bun reaches " << reach * 1000 << " mm from its axis (radius " << g.bun_radius * 1000 << " mm)");
    CHECK(reach <= g.bun_radius + g.tie_radius);

    g.tail = Gather::Braid;
    const CurveBuffer bt = gather(g);
    REQUIRE(bt.count() == roots.size() + 1); // a braided tail rides a core
    CHECK(min_head_distance(bt, h) >= -1e-5f);
}

TEST_CASE("groom structures (ADR-1116): locs are ropes of coiled fibres round a hanging core") {
    const Surface s = scalp();
    const HeadFrame h = frame_of(s);
    const std::vector<Vec3> roots = sample_roots(s, 0.04f, 1.0f, 40);
    REQUIRE(!roots.empty());
    LocSpec o;
    o.head = h;
    o.roots = roots;
    const CurveBuffer c = locs(o);
    REQUIRE(c.count() == roots.size() * (o.fibres + 1));
    for (std::size_t r = 0; r < roots.size(); ++r) {
        // Fibres of one loc stay within a rope's width of each other along it.
        const std::size_t f0 = r * (o.fibres + 1) + 1; // each loc: its core, then its fibres
        const std::size_t mid = c.curve(f0).size() / 2;
        for (std::uint32_t k = 1; k < o.fibres; ++k)
            CHECK(math::length(c.curve(f0 + k)[mid] - c.curve(f0)[mid]) <= 2.0f * o.rope_radius * (1.0f + o.frizz) + 1e-5f);
        CHECK(c.curve(f0).back().y < roots[r].y);
    }
    CHECK(min_head_distance(c, h) >= -1e-5f);
}

TEST_CASE("groom tied guides (ADR-1116): the held part rides the head exactly while the tail swings") {
    const Surface s = scalp();
    const HeadFrame h = frame_of(s);
    const std::vector<Vec3> roots = sample_roots(s, 0.02f, 1.0f, 6);
    GatherSpec g;
    g.head = h;
    g.roots = roots;
    g.tie = h.head.centre + Vec3{0, 0.55f, -0.83f} * h.head.radius;
    Style st = region_style(Region::Scalp);
    st.segments = 24;
    auto layer = structure_layer(s, gather(g), st, 5, "ponytail");
    REQUIRE(layer.ok());
    const Layer& l = layer.value();
    std::uint32_t max_tie = 0;
    for (const Guide& gd : l.guides) max_tie = std::max(max_tie, gd.tie);
    REQUIRE(max_tie > 2);

    GuideSim sim;
    sim.reset(l, Attachment{});
    SimSettings ss;
    ss.follow = 0.0f;
    float held_err = 0, tail_motion = 0, stretch = 0;
    const std::vector<Vec3> rest = guide_points(l);
    for (int f = 0; f < 120; ++f) {
        const float t = static_cast<float>(f) / 60.0f;
        Attachment at;
        at.rotation = math::Quat::axis_angle({0, 1, 0}, 0.8f * std::sin(6.0f * t));
        at.position = {0.05f * std::sin(4.0f * t), 0, 0};
        sim.step(1.0f / 60.0f, at, ss);
        stretch = std::max(stretch, sim.stats().max_stretch);
        const auto pos = sim.positions();
        const std::uint32_t per = sim.points_per_guide();
        for (std::size_t gi = 0; gi < l.guides.size(); ++gi)
            for (std::uint32_t j = 0; j < per; ++j) {
                const Vec3 want = at.position + at.rotation.rotate(rest[gi * per + j]);
                const float e = math::length(pos[gi * per + j] - want);
                if (j <= l.guides[gi].tie) held_err = std::max(held_err, e);
                else if (j + 1 == per) tail_motion = std::max(tail_motion, e);
            }
    }
    MESSAGE("held points within " << held_err * 1000 << " mm of the head, tail tips swing " << tail_motion * 1000 << " mm, stretch " << stretch);
    CHECK(held_err < 2e-4f);
    CHECK(tail_motion > 0.02f);
    CHECK(stretch < 0.05f);
}

TEST_CASE("groom leader guides (ADR-1117): a braid's fibres ride its core, so the weave holds while it swings") {
    const Surface s = scalp();
    const HeadFrame h = frame_of(s);
    BraidSpec b;
    b.head = h;
    b.spine = back_spine(h, 0.009f, 0.14f);
    b.out = math::normalize(b.spine[0] - h.head.centre);
    b.fibres = 8;
    Style st = region_style(Region::Scalp);
    st.segments = 48;
    const auto run = [&](bool bundle, float& weave_change, float& swing) {
        BraidSpec bs = b;
        bs.bundle = bundle;
        auto layer = structure_layer(s, braid(bs), st, 2, "braid");
        REQUIRE(layer.ok());
        const Layer& l = layer.value();
        GuideSim sim;
        sim.reset(l, Attachment{});
        SimSettings ss;
        ss.follow = 0.0f;
        const std::vector<Vec3> rest = guide_points(l);
        const std::uint32_t per = sim.points_per_guide();
        const std::size_t first = bundle ? 1 : 0, n = l.guides.size();
        weave_change = swing = 0;
        for (int f = 0; f < 120; ++f) {
            const float t = static_cast<float>(f) / 60.0f;
            Attachment at;
            at.rotation = math::Quat::axis_angle({0, 1, 0}, 0.9f * std::sin(7.0f * t));
            sim.step(1.0f / 60.0f, at, ss);
            const auto pos = sim.positions();
            // The braid's cross-section: how far its fibres spread round their centroid, point by
            // point along them, against the same at rest. A weave coming apart spreads or collapses.
            const auto spread = [&](std::span<const Vec3> q, std::uint32_t j) {
                Vec3 m{};
                for (std::size_t a = first; a < n; ++a) m = m + q[a * per + j];
                m = m * (1.0f / static_cast<float>(n - first));
                float r2 = 0;
                for (std::size_t a = first; a < n; ++a) r2 += math::dot(q[a * per + j] - m, q[a * per + j] - m);
                return std::sqrt(r2 / static_cast<float>(n - first));
            };
            for (std::uint32_t j = per / 2; j < per; ++j)
                weave_change = std::max(weave_change, std::abs(spread(pos, j) - spread(rest, j)));
            for (std::size_t a = first; a < n; ++a)
                swing = std::max(swing, math::length(pos[a * per + per - 1] - at.rotation.rotate(rest[a * per + per - 1])));
        }
    };
    float tied_change = 0, tied_swing = 0, loose_change = 0, loose_swing = 0;
    run(true, tied_change, tied_swing);
    run(false, loose_change, loose_swing);
    MESSAGE("with a core: the cross-section holds within " << tied_change * 1000 << " mm while swinging " << tied_swing * 1000
                                                             << " mm; fibre by fibre: " << loose_change * 1000 << " mm, swing "
                                                             << loose_swing * 1000 << " mm");
    CHECK(tied_swing > 0.02f);
    CHECK(tied_change < 0.002f);
    CHECK(loose_change > 3.0f * tied_change);
}
