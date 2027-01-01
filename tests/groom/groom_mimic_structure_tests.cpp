// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom: hair structures on a MIMIC Human's real scalp (ADR-1118).
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/structure.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

// Deepest any curve point goes below the skin (metres; negative inside), skipping each curve's
// root point, which lies on the skin.
float worst_depth(const CurveBuffer& c, const std::function<float(Vec3)>& skin) {
    float best = 1e30f;
    for (std::size_t k = 0; k < c.count(); ++k) {
        const auto curve = c.curve(k);
        for (std::size_t i = 1; i < curve.size(); ++i) best = std::min(best, skin(curve[i]));
    }
    return best;
}

HeadFrame frame_of(const anatomy::mimic::HairScalp& s, bool use_skin) {
    HeadFrame h;
    h.head = {s.centre, s.radius};
    h.up = s.up, h.forward = s.forward;
    if (use_skin) h.skin = s.distance;
    return h;
}

} // namespace

TEST_CASE("groom structures on MIMIC (ADR-1118): the scalp export covers the hairline and its field measures the skin") {
    const anatomy::Body body = anatomy::mimic::generate();
    anatomy::mimic::HairOptions o;
    o.style = anatomy::mimic::HairStyle::Long;
    anatomy::mimic::HairScalp s;
    REQUIRE(anatomy::mimic::hair_scalp(body, o, s, 6.0f));
    MESSAGE(s.roots.size() << " roots, head sphere radius " << s.radius * 1000 << " mm");
    CHECK(s.roots.size() > 300);
    CHECK(s.normals.size() == s.roots.size());
    CHECK(s.radius > 0.06f);
    CHECK(s.radius < 0.12f);
    REQUIRE(s.distance);
    CHECK(s.distance(s.centre) < 0.0f);
    float on_skin = 0, spacing = 1e9f;
    for (std::size_t i = 0; i < s.roots.size(); ++i) {
        on_skin = std::max(on_skin, std::abs(s.distance(s.roots[i])));
        CHECK(math::dot(s.normals[i], s.roots[i] - s.centre) > 0.0f);
        for (std::size_t j = i + 1; j < s.roots.size(); ++j) spacing = std::min(spacing, math::length(s.roots[i] - s.roots[j]));
    }
    MESSAGE("roots within " << on_skin * 1000 << " mm of the field's zero; closest pair " << spacing * 1000 << " mm (6 head mm asked)");
    CHECK(on_skin < 0.003f); // the field is sampled on a 5 head mm grid
    CHECK(spacing >= 6.0f * s.mm * 0.999f);
    anatomy::mimic::HairScalp again;
    REQUIRE(anatomy::mimic::hair_scalp(body, o, again, 6.0f));
    CHECK(again.roots == s.roots);
    // A receded hairline grows fewer roots.
    o.shape.recession = 1.0f, o.shape.crown = 0.8f;
    anatomy::mimic::HairScalp thin;
    REQUIRE(anatomy::mimic::hair_scalp(body, o, thin, 6.0f));
    MESSAGE("receded with a thin crown: " << thin.roots.size() << " roots");
    CHECK(thin.roots.size() < s.roots.size());
}

TEST_CASE("groom structures on MIMIC (ADR-1118): ponytails, French braids and locs keep off the real head") {
    const anatomy::Body body = anatomy::mimic::generate();
    anatomy::mimic::HairOptions o;
    o.style = anatomy::mimic::HairStyle::Long;
    anatomy::mimic::HairScalp s;
    REQUIRE(anatomy::mimic::hair_scalp(body, o, s, 7.0f));
    const auto skin = s.distance;
    const Vec3 back = math::normalize(Vec3{0, 0.35f, -1});

    for (const bool use_skin : {false, true}) {
        const HeadFrame h = frame_of(s, use_skin);
        GatherSpec g;
        g.head = h;
        g.roots = s.roots;
        g.normals = s.normals;
        g.tie = s.centre + back * (s.radius + 0.01f);
        const CurveBuffer tail = gather(g);
        REQUIRE(tail.count() == s.roots.size());

        BraidSpec b;
        b.head = h;
        b.spine = head_path(h, math::normalize(Vec3{0, 1, 0.55f}), math::normalize(Vec3{0, -0.45f, -1}), 0.009f, 64);
        b.out = math::normalize(b.spine[0] - s.centre);
        b.feed = 0.6f;
        b.fibres = 12;
        b.tail = 0.12f;
        const CurveBuffer french = braid(b);
        REQUIRE(french.count() == 1 + 3 * 12);

        std::vector<Vec3> lr, ln;
        for (std::size_t i = 0; i < s.roots.size(); i += 9) lr.push_back(s.roots[i]), ln.push_back(s.normals[i]);
        LocSpec l;
        l.head = h;
        l.roots = lr;
        l.normals = ln;
        const CurveBuffer ropes = locs(l);

        const float dt = worst_depth(tail, skin), db = worst_depth(french, skin), dl = worst_depth(ropes, skin);
        MESSAGE(std::string(use_skin ? "skin field" : "sphere only") << ": lowest point off the skin (negative: inside, the field saturates at about -20 mm): ponytail "
                                                                     << dt * 1000 << " mm, French braid " << db * 1000 << " mm, locs " << dl * 1000 << " mm");
        if (use_skin) {
            CHECK(dt > -0.0015f);
            CHECK(db > -0.0015f);
            CHECK(dl > -0.0015f);
            // French roots sit on the skin.
            // French: the fibres fed in along the scalp root on the skin itself.
            std::size_t rooted = 0;
            for (std::size_t c = 1; c < french.count(); ++c) rooted += std::abs(skin(french.curve(c)[0])) < 0.0005f ? 1 : 0;
            MESSAGE(rooted << " of 36 French fibres root on the skin");
            CHECK(rooted >= 24);
            // The layer builds on the body's head skin with every curve as a guide.
            const auto& part = body.parts[0];
            const std::span<const std::uint32_t> idx(body.indices.data() + part.first_index, part.index_count);
            std::vector<float> weight(body.positions.size(), 0.0f);
            for (std::size_t v = 0; v < weight.size(); ++v) weight[v] = skin(body.positions[v]) < 0.01f && math::length(body.positions[v] - s.centre) < s.radius * 1.35f ? 1.0f : 0.0f;
            auto sel = select_surface(body.positions, body.normals, idx, weight, 0.5f);
            REQUIRE(sel.ok());
            Style st = region_style(Region::Scalp);
            st.segments = 24;
            auto layer = structure_layer(sel.value().surface, french, st, 3, "french");
            REQUIRE(layer.ok());
            CHECK(layer.value().guides.size() == french.count());
        } else {
            // On a sphere alone the same hair cuts into the real head somewhere.
            CHECK(std::min({dt, db, dl}) < -0.0015f);
        }
    }
}
