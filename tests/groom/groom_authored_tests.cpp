// SPDX-License-Identifier: Apache-2.0
// Authored render strands (ADR-2304): bound to the guides, exact at rest, rigid under rigid
// guide motion, saved in .vgroom, thinned by prefix and imported from Alembic.
#include "gamut/groom/alembic.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/jobs.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265f;

// A 4 x 4 patch of straight guides hanging down from y = 0, 2 cm apart, and `per` wavy authored
// strands rooted between them.
Layer patch(std::size_t strands, std::uint32_t segments = 8) {
    Layer l;
    l.name = "patch";
    l.region = Region::Custom;
    l.seed = 7;
    l.style = region_style(Region::Custom);
    l.style.segments = segments;
    l.style.length = 0.2f;
    l.style.guide_spacing = 0.02f;
    for (int gx = 0; gx < 4; ++gx)
        for (int gz = 0; gz < 4; ++gz) {
            Guide g;
            for (std::uint32_t m = 0; m <= segments; ++m)
                g.points.push_back({0.02f * gx, -0.2f * static_cast<float>(m) / static_cast<float>(segments), 0.02f * gz});
            g.root = g.points[0];
            g.normal = {0, -1, 0};
            l.guides.push_back(std::move(g));
        }
    std::vector<Vec3> pts;
    std::vector<std::uint32_t> first{0};
    for (std::size_t k = 0; k < strands; ++k) {
        const float x = 0.06f * static_cast<float>((k * 37) % 101) / 100.0f;
        const float z = 0.06f * static_cast<float>((k * 53) % 103) / 102.0f;
        const float len = 0.12f + 0.1f * static_cast<float>(k % 7) / 6.0f; // some longer than the guides
        for (int j = 0; j <= 40; ++j) {
            const float u = static_cast<float>(j) / 40.0f;
            pts.push_back({x + 0.004f * std::sin(u * 12.0f + static_cast<float>(k)), -len * u, z + 0.004f * std::cos(u * 12.0f)});
        }
        first.push_back(static_cast<std::uint32_t>(pts.size()));
    }
    l.style.render_segments = 24;
    REQUIRE(bind_authored_strands(l, {pts, first, {}, {}}).ok());
    return l;
}

Vec3 xyz(math::Vec4 v) { return {v.x, v.y, v.z}; }

float max_error(const StrandBuffer& b, const Layer& l, auto&& expect) {
    float worst = 0.0f;
    const std::uint32_t pps = l.authored.points_per_strand;
    for (std::size_t s = 0; s < b.strands; ++s)
        for (std::uint32_t j = 0; j < pps; ++j) {
            const Vec3 d = xyz(b.points[s * pps + j]) - expect(l.authored.points[s * pps + j]);
            worst = std::max(worst, math::length(d));
        }
    return worst;
}

} // namespace

TEST_CASE("authored strands: binding resamples, shuffles and validates (ADR-2304)") {
    const Layer l = patch(300);
    CHECK(l.strands.size() == 300);
    CHECK(l.authored.points_per_strand == 25);
    CHECK(l.authored.points.size() == 300 * 25);
    CHECK(l.authored.frame_ref.size() == l.guides.size());
    CHECK(l.authored_strands == 300);
    for (std::size_t g = 0; g < l.guides.size(); ++g) CHECK(l.authored.frame_ref[g] != g);
    for (const Strand& s : l.strands) CHECK(s.weights[0] + s.weights[1] + s.weights[2] == doctest::Approx(1.0f));
    Groom g;
    g.layers.push_back(l);
    CHECK(validate(g).ok());
    g.layers[0].authored.points.pop_back();
    CHECK_FALSE(validate(g).ok());
}

TEST_CASE("authored strands: the rest pose reproduces the authored curves (ADR-2304)") {
    const Layer l = patch(300);
    StrandBuffer b;
    deform_strands(l, guide_points(l), {}, b);
    REQUIRE(b.strands == 300);
    REQUIRE(b.points_per_strand == 25);
    CHECK(max_error(b, l, [](Vec3 p) { return p; }) < 1e-6f);
    // Widths taper from root to tip.
    CHECK(b.points[0].w == doctest::Approx(l.style.root_width * l.strands[0].width).epsilon(1e-4));
}

TEST_CASE("authored strands: a rigid motion of the guides moves every strand rigidly (ADR-2304)") {
    const Layer l = patch(300);
    const Quat r = math::normalize(Quat::axis_angle(math::normalize(Vec3{0.3f, 1.0f, -0.4f}), 1.1f));
    const Vec3 t{0.05f, 1.6f, -0.2f};
    std::vector<Vec3> moved = guide_points(l);
    for (Vec3& p : moved) p = r.rotate(p) + t;
    StrandBuffer b;
    deform_strands(l, moved, {}, b);
    REQUIRE(b.strands == 300);
    const float err = max_error(b, l, [&](Vec3 p) { return r.rotate(p) + t; });
    MESSAGE("rigid motion error " << err * 1e6f << " um");
    CHECK(err < 2e-5f);
}

TEST_CASE("authored strands: bending the guides bends the strands and keeps their lengths (ADR-2304)") {
    const Layer l = patch(200);
    // Swing every guide 60 degrees about its root, more toward the tip (a bend, not a rotation).
    std::vector<Vec3> bent = guide_points(l);
    const std::size_t per = l.style.segments + 1;
    for (std::size_t g = 0; g < l.guides.size(); ++g) {
        Vec3 at = bent[g * per];
        for (std::size_t m = 1; m < per; ++m) {
            const float seg = 0.2f / static_cast<float>(l.style.segments);
            const float a = kPi / 3.0f * static_cast<float>(m) / static_cast<float>(per - 1);
            at = at + Vec3{std::sin(a), -std::cos(a), 0.0f} * seg;
            bent[g * per + m] = at;
        }
    }
    StrandBuffer b;
    deform_strands(l, bent, {}, b);
    const std::uint32_t pps = b.points_per_strand;
    float worst = 0.0f;
    for (std::size_t s = 0; s < b.strands; ++s) {
        float rest = 0.0f, now = 0.0f;
        for (std::uint32_t j = 1; j < pps; ++j) {
            rest += math::length(l.authored.points[s * pps + j] - l.authored.points[s * pps + j - 1]);
            now += math::length(xyz(b.points[s * pps + j]) - xyz(b.points[s * pps + j - 1]));
        }
        worst = std::max(worst, std::abs(now - rest) / rest);
        CHECK(b.points[s * pps + pps - 1].x > l.authored.points[s * pps + pps - 1].x); // swung toward +x
    }
    MESSAGE("worst length change " << worst * 100.0f << " %");
    // A strand up to ~1.4 cm off a guide bent to a 19 cm radius is a fibre off a bent rod's axis:
    // it stretches or compresses by offset / radius, up to ~7 %; the guides themselves keep length.
    CHECK(worst < 0.07f);
}

TEST_CASE("authored strands: LOD keeps a prefix and resamples; parallel equals serial (ADR-2304)") {
    const Layer l = patch(1200);
    const auto guides = guide_points(l);
    StrandBuffer full, part;
    deform_strands(l, guides, {}, full);
    deform_strands(l, guides, Lod{0.25f, 6}, part);
    CHECK(part.strands == 300);
    CHECK(part.points_per_strand == 7);
    // Point 3 of 7 is point 12 of 25: the same rest point.
    for (std::size_t s = 0; s < part.strands; ++s)
        CHECK(math::length(xyz(part.points[s * 7 + 3]) - xyz(full.points[s * 25 + 12])) < 1e-6f);
    jobs::JobSystem js(2);
    StrandBuffer par;
    deform_strands(l, guides, {}, par, &js);
    REQUIRE(par.points.size() == full.points.size());
    bool same = true;
    for (std::size_t i = 0; i < par.points.size(); ++i) same = same && par.points[i].x == full.points[i].x && par.points[i].w == full.points[i].w;
    CHECK(same);
}

TEST_CASE("authored strands: .vgroom stores them to within 10 um (ADR-2304)") {
    Groom g;
    g.name = "authored";
    g.layers.push_back(patch(250));
    g.layers[0].authored.widths.assign(250, 0.8f);
    g.layers[0].authored.colors.assign(250, Vec3{1.1f, 0.9f, 1.0f});
    REQUIRE(rebind_authored_strands(g.layers[0]).ok());
    auto back = from_json(to_json(g));
    REQUIRE(back.ok());
    const Layer& a = g.layers[0];
    const Layer& b = back->layers[0];
    REQUIRE(b.authored.points.size() == a.authored.points.size());
    float worst = 0.0f;
    for (std::size_t i = 0; i < a.authored.points.size(); ++i) worst = std::max(worst, math::length(a.authored.points[i] - b.authored.points[i]));
    CHECK(worst < 1e-5f);
    CHECK(b.authored.widths == a.authored.widths);
    CHECK(b.authored.colors == a.authored.colors);
    CHECK(b.strands.size() == a.strands.size());
    CHECK(b.strands[17].guides == a.strands[17].guides);
    CHECK(b.strands[17].width == doctest::Approx(0.8f));
}

TEST_CASE("authored strands: transfer carries strands to moved guides (ADR-2304)") {
    Layer l = patch(200);
    const auto from = guide_points(l);
    std::vector<Vec3> to = from;
    for (Vec3& p : to) p = p + Vec3{0.0f, 0.0f, 0.01f};
    const std::vector<Vec3> before = l.authored.points;
    REQUIRE(transfer_authored_strands(l, from, to).ok());
    float worst = 0.0f;
    for (std::size_t i = 0; i < before.size(); ++i)
        worst = std::max(worst, math::length(l.authored.points[i] - (before[i] + Vec3{0.0f, 0.0f, 0.01f})));
    CHECK(worst < 1e-5f);
    CHECK(l.guides[0].root.z == doctest::Approx(0.01f));
}

TEST_CASE("authored strands: Alembic strands import as authored strands and bind to a head (ADR-2304)") {
    auto bytes = fs::read_binary(fs::Path(GAMUT_SOURCE_DIR) / "tests" / "data" / "groom" / "alembic_linear_guides.abc");
    REQUIRE(bytes.ok());
    auto g = import_alembic_groom(*bytes);
    REQUIRE(g.ok());
    const Layer& a = g->layers[0];
    CHECK(a.strands.size() == 110);
    CHECK(a.authored.points_per_strand >= 5);
    // At rest the drawn strands are the file's strands: each starts at its root circle (10 cm, 1.5 m up).
    StrandBuffer b;
    deform_strands(a, guide_points(a), {}, b);
    REQUIRE(b.strands == 110);
    for (std::size_t s = 0; s < b.strands; ++s) {
        const Vec3 root = xyz(b.points[s * b.points_per_strand]);
        CHECK(std::hypot(root.x, root.z) == doctest::Approx(0.1f).epsilon(1e-3));
        CHECK(root.y == doctest::Approx(1.5f).epsilon(1e-4));
    }
    // Count only (the earlier behaviour) when asked.
    AlembicImport counts;
    counts.keep_strands = false;
    auto c = import_alembic_groom(*bytes, counts);
    REQUIRE(c.ok());
    CHECK(c->layers[0].authored.empty());
    CHECK(c->layers[0].authored_strands == 110);
    // Bound to the procedural head (moved to the origin first), the strands stay authored.
    Groom placed = *g;
    for (Layer& l : placed.layers) {
        for (Guide& gd : l.guides) {
            for (Vec3& p : gd.points) p.y -= 1.5f;
            gd.root = gd.points[0];
        }
        for (Vec3& p : l.authored.points) p.y -= 1.5f;
    }
    auto bound = bind_authored_groom(GroomComponent{}, placed);
    REQUIRE(bound.ok());
    CHECK(bound->layers[0].strands.size() == 110);
    CHECK_FALSE(bound->layers[0].authored.empty());
}

TEST_CASE("authored strands: roots far from every guide bind to the exact three nearest, once each") {
    // Two guide clusters 40 cm apart, and strands rooted near them, between them and up to 1 000 km
    // away: the shapes a damaged or hostile Alembic file gives. The grid search used to scan 33
    // rings of cells (about 4.6 million lookups) per far strand before falling back to brute force,
    // and that fallback could keep a guide twice. Every binding must match a brute-force search.
    Layer l;
    l.name = "far";
    l.region = Region::Custom;
    l.seed = 3;
    l.style = region_style(Region::Custom);
    l.style.segments = 4;
    l.style.render_segments = 8;
    for (int cluster = 0; cluster < 2; ++cluster)
        for (int k = 0; k < 5; ++k) {
            Guide g;
            const Vec3 root{0.4f * static_cast<float>(cluster) + 0.01f * static_cast<float>(k), 0.0f, 0.003f * static_cast<float>(k * k)};
            for (std::uint32_t m = 0; m <= l.style.segments; ++m) g.points.push_back(root + Vec3{0.0f, -0.05f * static_cast<float>(m), 0.0f});
            g.root = root;
            g.normal = {0, -1, 0};
            l.guides.push_back(std::move(g));
        }
    std::vector<Vec3> pts;
    std::vector<std::uint32_t> first{0};
    const float reach[] = {0.0f, 0.02f, 0.2f, 0.7f, 3.0f, 50.0f, 1e4f, 1e6f};
    for (const float r : reach)
        for (int k = 0; k < 6; ++k) {
            const float a = 1.1f * static_cast<float>(k);
            const Vec3 root{0.2f + r * std::cos(a), 0.3f * r * std::sin(a * 0.7f), r * std::sin(a)};
            pts.push_back(root);
            pts.push_back(root + Vec3{0.0f, -0.1f, 0.0f});
            first.push_back(static_cast<std::uint32_t>(pts.size()));
        }
    REQUIRE(bind_authored_strands(l, {pts, first, {}, {}}).ok());
    const std::uint32_t pps = l.authored.points_per_strand;
    REQUIRE(l.strands.size() == std::size(reach) * 6);
    for (std::size_t s = 0; s < l.strands.size(); ++s) {
        const Vec3 root = l.authored.points[s * pps];
        std::vector<std::pair<float, std::uint32_t>> all;
        for (std::uint32_t g = 0; g < l.guides.size(); ++g) {
            const Vec3 d = l.guides[g].root - root;
            all.push_back({math::dot(d, d), g});
        }
        std::sort(all.begin(), all.end());
        const auto& st = l.strands[s];
        CHECK(st.guides[0] != st.guides[1]);
        CHECK(st.guides[1] != st.guides[2]);
        CHECK(st.guides[0] != st.guides[2]);
        for (int k = 0; k < 3; ++k) {
            const Vec3 d = l.guides[st.guides[k]].root - root;
            CHECK(math::dot(d, d) == doctest::Approx(all[k].first).epsilon(1e-5));
        }
    }
}
