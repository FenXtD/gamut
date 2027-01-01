// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom flyaways (ADR-1112).
#include "gamut/groom/flyaways.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

Surface scalp() {
    Surface s = make_head_surface(0.1f, 32);
    s.mask.assign(s.positions.size(), 0.0f);
    for (std::size_t i = 0; i < s.positions.size(); ++i) s.mask[i] = s.positions[i].y > 0.03f ? 1.0f : 0.0f;
    return s;
}

Layer base_layer(const Surface& s) {
    Style st = region_style(Region::Scalp);
    st.length = 0.2f;
    auto l = grow_layer(s, Region::Scalp, st, 9, "scalp");
    REQUIRE(l.ok());
    return std::move(l).value();
}

float dist_to_polyline(Vec3 p, const std::vector<Vec3>& c) {
    float best = 1e30f;
    for (std::size_t i = 1; i < c.size(); ++i) {
        const Vec3 ab = c[i] - c[i - 1];
        const float t = std::clamp(math::dot(p - c[i - 1], ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
        best = std::min(best, math::length(p - (c[i - 1] + ab * t)));
    }
    return best;
}

} // namespace

TEST_CASE("groom flyaways (ADR-1112): a sparse layer that follows the hair, then breaks away from it") {
    const Surface s = scalp();
    const Layer base = base_layer(s);
    FlyawayOptions o;
    auto f = make_flyaways(base, s, o);
    REQUIRE(f.ok());
    const Layer& fl = f.value();
    const auto n = fl.guides.size();
    const float share = static_cast<float>(n) / static_cast<float>(base.guides.size());
    MESSAGE(base.guides.size() << " base guides, " << n << " flyaways (" << share * 100 << " %), " << fl.strands.size() << " strands");
    CHECK(share > 0.015f);
    CHECK(share < 0.1f);
    CHECK(fl.strands.size() == n * o.strands_per_guide);
    for (const Strand& st : fl.strands) {
        CHECK(st.weights[0] == 1.0f);
        CHECK(st.guides[0] < n);
    }
    CHECK(fl.style.root_width < base.style.root_width);
    CHECK(fl.style.clump == 0.0f);

    // Near the root a flyaway lies along some base guide; at the tip it has left the mass: farther
    // from the head than the base hair near it, and away from every base guide.
    std::vector<Vec3> roots;
    for (const Guide& g : base.guides) roots.push_back(g.root);
    const Sphere head = fit_sphere(roots); // the scalp the hair grows from
    double near_root = 0, tip_gap = 0, tip_out = 0;
    int gaps = 0;
    for (const Guide& g : fl.guides) {
        const Vec3 early = g.points[2], tip = g.points.back();
        float best_early = 1e30f, best_tip = 1e30f, mass = 1e30f;
        for (const Guide& b : base.guides) {
            mass = std::min(mass, dist_to_polyline(tip, b.points));
            if (math::length(b.root - g.root) > 0.004f) continue; // its own base guide (and twins)
            best_early = std::min(best_early, dist_to_polyline(early, b.points));
            best_tip = std::min(best_tip, dist_to_polyline(tip, b.points));
        }
        if (best_early > 1e29f) continue;
        near_root += best_early, tip_gap += best_tip, tip_out += mass;
        ++gaps;
    }
    REQUIRE(gaps > 0);
    near_root /= gaps, tip_gap /= gaps, tip_out /= gaps;
    MESSAGE("mean gap to its base guide: " << near_root * 1000 << " mm near the root, " << tip_gap * 1000 << " mm at the tip; tip "
                                           << tip_out * 1000 << " mm from the nearest base guide");
    CHECK(near_root < 0.003);
    CHECK(tip_gap > 0.02);
    CHECK(tip_out > 0.008); // base guides are about 12 mm apart: the tips sit outside the mass
    // No flyaway point inside the head.
    for (const Guide& g : fl.guides)
        for (const Vec3 p : g.points) CHECK(math::length(p - head.centre) > head.radius * 0.9f);

    // It is an ordinary layer: validates, binds to the skin, simulates without stretching.
    Groom gr;
    gr.layers = {base, fl};
    CHECK(validate(gr).ok());
    CHECK(bind_layer(fl, s).ok());
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(fl, at);
    const SimSettings ss = flyaway_sim(SimSettings{});
    CHECK(ss.global_stiffness < SimSettings{}.global_stiffness);
    for (int i = 0; i < 180; ++i) {
        if (i < 6) at.position.x += 0.1f / 6.0f;
        sim.step(1.0f / 60.0f, at, ss);
    }
    for (const Vec3 p : sim.positions()) CHECK(std::isfinite(p.x + p.y + p.z));
    CHECK(sim.stats().max_stretch < 0.02f);
}

TEST_CASE("groom flyaways (ADR-1112): seeded, tunable, and errors when nothing is selected") {
    const Surface s = scalp();
    const Layer base = base_layer(s);
    auto a = make_flyaways(base, s), b = make_flyaways(base, s);
    REQUIRE(a.ok());
    REQUIRE(b.ok());
    REQUIRE(a->guides.size() == b->guides.size());
    for (std::size_t i = 0; i < a->guides.size(); ++i) CHECK(a->guides[i].points == b->guides[i].points);
    FlyawayOptions other;
    other.seed = 18;
    auto c = make_flyaways(base, s, other);
    REQUIRE(c.ok());
    CHECK((c->guides.size() != a->guides.size() || c->guides[0].points != a->guides[0].points));

    // More lift takes the tips farther from the hair mass.
    auto mean_gap = [&](float lift) {
        FlyawayOptions o;
        o.lift = lift, o.fraction = 0.3f;
        auto l = make_flyaways(base, s, o);
        REQUIRE(l.ok());
        double r = 0;
        for (const Guide& g : l->guides) {
            float m = 1e30f;
            for (const Guide& bg : base.guides) m = std::min(m, dist_to_polyline(g.points.back(), bg.points));
            r += m;
        }
        return r / static_cast<double>(l->guides.size());
    };
    const double low = mean_gap(0.15f), high = mean_gap(0.95f);
    MESSAGE("mean tip gap to the hair mass: lift 0.15 " << low * 1000 << " mm, lift 0.95 " << high * 1000 << " mm");
    CHECK(high > low * 1.3);

    FlyawayOptions none;
    none.fraction = 0.0f;
    CHECK(!make_flyaways(base, s, none).ok());
    CHECK(!make_flyaways(Layer{}, s).ok());
}
