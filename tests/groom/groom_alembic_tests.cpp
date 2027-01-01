// SPDX-License-Identifier: Apache-2.0
// Alembic groom import (ADR-1935) against fixtures written by the reference Alembic library
// (tests/data/groom/README.md).
#include "gamut/groom/alembic.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

std::vector<std::uint8_t> fixture(const char* name) {
    auto bytes = fs::read_binary(fs::Path(GAMUT_SOURCE_DIR) / "tests" / "data" / "groom" / name);
    REQUIRE(bytes.ok());
    return std::move(*bytes);
}

bool near(Vec3 a, Vec3 b, float tol) { return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.z - b.z) <= tol; }

} // namespace

TEST_CASE("alembic groom: linear curves under a transform with Unreal groom attributes import as guides (ADR-1935)") {
    const auto bytes = fixture("alembic_linear_guides.abc");
    AlembicReport rep;
    auto g = import_alembic_groom(bytes, {}, &rep, "Hero");
    REQUIRE(g.ok());
    CHECK(g->name == "Hero");
    CHECK(rep.curve_objects == 1);
    CHECK(rep.curves == 240);
    CHECK(rep.file_guides == 20);
    CHECK(rep.skipped == 0);
    CHECK(rep.transforms == 1);
    // groom_group_id splits the object into two layers.
    REQUIRE(g->layers.size() == 2);
    const Layer& a = g->layers[0];
    CHECK(a.name == "scalp_0");
    CHECK(g->layers[1].name == "scalp_1");
    CHECK(a.region == Region::Custom);
    REQUIRE(a.guides.size() == 10);        // groom_guide curves 0, 12, ..., 108
    CHECK(a.authored_strands == 110);      // the other 110 curves of group 0
    CHECK(g->layers[1].authored_strands == 110);
    CHECK(a.style.segments == 7);
    // Curve 0: (10, 0, 0) cm rotated 90 degrees about +Y and lifted 150 cm, which Alembic's own
    // reader gives as (0, 150, -10) cm; in metres.
    CHECK(near(a.guides[0].root, {0.0f, 1.5f, -0.1f}, 1e-5f));
    CHECK(near(a.guides[0].points.back(), {0.0f, 1.3f, -0.1f}, 1e-5f));
    CHECK(near(a.guides[0].normal, {0, -1, 0}, 1e-5f));
    CHECK(a.style.length == doctest::Approx(0.2f).epsilon(1e-4));
    CHECK(a.style.root_width == doctest::Approx(1e-4f).epsilon(1e-3));
    CHECK(a.style.tip_width == doctest::Approx(4e-5f).epsilon(1e-3));
    CHECK(near(a.style.root_color, {0.1f, 0.05f, 0.02f}, 1e-5f));
    CHECK(near(a.style.tip_color, {0.3f, 0.15f, 0.07f}, 1e-5f));
    CHECK(a.style.frizz == 0.0f);
    CHECK(a.style.curl_radius == 0.0f);
    // Guides 18 degrees apart on a 10 cm circle: a chord of 2 x 0.1 x sin(9 degrees).
    CHECK(a.style.guide_spacing == doctest::Approx(0.2f * std::sin(9.0f * 3.14159265f / 180.0f)).epsilon(1e-3));
    MESSAGE("layer 0: " << a.guides.size() << " guides, " << a.authored_strands << " strands, spacing "
                        << a.style.guide_spacing << " m, density " << a.style.density << " /cm2");

    // It saves as .vgroom and reads back unchanged.
    auto back = from_json(to_json(*g));
    REQUIRE(back.ok());
    REQUIRE(back->layers.size() == 2);
    CHECK(back->layers[0].guides.size() == 10);
    CHECK(back->layers[0].authored_strands == 110);
    CHECK(near(back->layers[0].guides[3].root, a.guides[3].root, 1e-6f));

    // And rebinds to a Groom component's head with the authored strand count. Like any .vgroom
    // its roots must be in the surface's space: this file's head sits 1.5 m up, the procedural
    // head at the origin, so move it there first (a character mesh's file needs no move).
    Groom placed = *g;
    for (Layer& l : placed.layers)
        for (Guide& gd : l.guides) {
            for (Vec3& p : gd.points) p.y -= 1.5f;
            gd.root = gd.points[0];
        }
    for (Layer& l : placed.layers)
        for (Vec3& p : l.authored.points) p.y -= 1.5f; // ADR-2304: the authored strands move with them
    GroomComponent c;
    auto bound = bind_authored_groom(c, placed);
    REQUIRE(bound.ok());
    REQUIRE(bound->layers.size() == 2);
    MESSAGE("bound to the procedural head: " << bound->layers[0].strands.size() << " + " << bound->layers[1].strands.size()
                                             << " strands");
    CHECK(bound->layers[0].strands.size() > 0);

    // Units: scale 1 keeps the file's numbers.
    AlembicImport raw;
    raw.scale = 1.0f;
    auto unscaled = import_alembic_groom(bytes, raw);
    REQUIRE(unscaled.ok());
    CHECK(near(unscaled->layers[0].guides[0].root, {0.0f, 150.0f, -10.0f}, 1e-3f));
    // A fixed segment count resamples every guide.
    AlembicImport seg;
    seg.segments = 16;
    auto fine = import_alembic_groom(bytes, seg);
    REQUIRE(fine.ok());
    CHECK(fine->layers[0].guides[0].points.size() == 17);
}

TEST_CASE("alembic groom: cubic B-spline strands without guides are decimated into guides (ADR-1935)") {
    const auto bytes = fixture("alembic_bspline.abc");
    AlembicReport rep;
    auto g = import_alembic_groom(bytes, {}, &rep);
    REQUIRE(g.ok());
    CHECK(g->name == "Alembic");
    CHECK(rep.curves == 320);
    CHECK(rep.file_guides == 0);
    CHECK(rep.transforms == 0);
    REQUIRE(g->layers.size() == 1);
    const Layer& l = g->layers[0];
    CHECK(l.name == "fringe");
    CHECK(l.authored_strands == 320);
    CHECK(l.guides.size() == 5); // one per 64 strands
    CHECK(l.style.segments == 5); // 6 control points, not the evaluated polyline
    // Clamped B-spline: each guide starts and ends on its end control points.
    float xmin = 1e9f, xmax = -1e9f;
    for (const Guide& gd : l.guides) {
        CHECK(gd.root.y == doctest::Approx(1.70f).epsilon(1e-5));
        CHECK(gd.root.z == doctest::Approx(0.09f).epsilon(1e-5));
        CHECK(gd.points.back().y == doctest::Approx(1.55f).epsilon(1e-5));
        CHECK(gd.points.back().z == doctest::Approx(0.115f).epsilon(1e-5));
        xmin = std::min(xmin, gd.root.x), xmax = std::max(xmax, gd.root.x);
    }
    // Spread across the fringe, not bunched at one end.
    CHECK(xmin < -0.05f);
    CHECK(xmax > 0.05f);
    CHECK(l.style.length == doctest::Approx(0.05f * std::sqrt(9.25f)).epsilon(1e-3));
    CHECK(l.style.root_width == doctest::Approx(8e-5f).epsilon(1e-3));
    CHECK(l.style.tip_width == doctest::Approx(8e-5f).epsilon(1e-3));
    AlembicImport dense;
    dense.strands_per_guide = 8;
    auto more = import_alembic_groom(bytes, dense);
    REQUIRE(more.ok());
    CHECK(more->layers[0].guides.size() == 40);
}

TEST_CASE("alembic groom: damaged, foreign and HDF5 files are errors, never crashes (ADR-1935)") {
    const auto bytes = fixture("alembic_linear_guides.abc");
    CHECK_FALSE(import_alembic_groom({}).ok());
    const std::uint8_t hdf5[16] = {0x89, 'H', 'D', 'F', '\r', '\n', 0x1a, '\n'};
    auto h = import_alembic_groom(hdf5);
    REQUIRE_FALSE(h.ok());
    CHECK(h.error().code == ErrorCode::Unsupported);
    std::vector<std::uint8_t> open = bytes;
    open[5] = 0; // not frozen: the writer did not finish
    CHECK_FALSE(import_alembic_groom(open).ok());
    AlembicImport bad_scale;
    bad_scale.scale = 0.0f;
    CHECK_FALSE(import_alembic_groom(bytes, bad_scale).ok());

    // Every truncation, and bytes flipped all over the file, either import or fail cleanly.
    std::size_t truncated_ok = 0, flipped_ok = 0;
    for (std::size_t n = 0; n < bytes.size(); n += 97) {
        const std::span<const std::uint8_t> cut(bytes.data(), n);
        truncated_ok += import_alembic_groom(cut).ok() ? 1u : 0u;
    }
    std::uint32_t rng = 12345u;
    for (int i = 0; i < 1500; ++i) {
        std::vector<std::uint8_t> m = bytes;
        for (int k = 0; k < 4; ++k) {
            rng = rng * 1664525u + 1013904223u;
            m[(rng >> 8) % m.size()] ^= static_cast<std::uint8_t>(1u + (rng >> 24) % 255u);
        }
        auto r = import_alembic_groom(m);
        if (r.ok()) {
            ++flipped_ok;
            CHECK(validate(*r).ok());
        }
    }
    MESSAGE("truncations that still import: " << truncated_ok << "; damaged files that still import: " << flipped_ok << " of 1500");
    CHECK(truncated_ok == 0);
}

TEST_CASE("alembic groom: P's time samples bake into a looping guide cache that plays on the guides (ADR-2312)") {
    const auto bytes = fixture("alembic_animated.abc");
    AlembicReport rep;
    auto g = import_alembic_groom(bytes, {}, &rep, "Swing");
    REQUIRE(g.ok());
    REQUIRE(g->layers.size() == 1);
    const Layer& l = g->layers[0];
    CHECK(rep.frames == 24);
    CHECK(rep.fps == doctest::Approx(24.0f));
    REQUIRE(l.guides.size() == 12);
    const std::size_t ppg = l.style.segments + 1;
    REQUIRE(l.cache.frames == 24);
    CHECK(l.cache.fps == doctest::Approx(24.0f));
    REQUIRE(l.cache.offsets.size() == 24 * 12 * ppg);
    // Frame 0 is the rest shape; frame f swings each guide along +X by 2 sin(2 pi f / 24) cm at
    // the tip, in proportion down the guide.
    float worst = 0;
    for (std::uint32_t f = 0; f < 24; ++f) {
        const float swing = 0.02f * std::sin(6.2831853f * static_cast<float>(f) / 24.0f);
        for (std::size_t gi = 0; gi < l.guides.size(); ++gi)
            for (std::size_t k = 0; k < ppg; ++k) {
                const Vec3 want{swing * static_cast<float>(k) / static_cast<float>(ppg - 1), 0, 0};
                const Vec3 d = l.cache.offsets[(f * l.guides.size() + gi) * ppg + k] - want;
                worst = std::max({worst, std::abs(d.x), std::abs(d.y), std::abs(d.z)});
            }
    }
    MESSAGE("worst cache offset error " << worst * 1000.0f << " mm");
    CHECK(worst < 1e-5f);

    // Sampling: frame 6 at 0.25 s, halfway between 6 and 7, and the clip loops.
    std::vector<Vec3> pose;
    REQUIRE(sample_guide_cache(l, 0.25f, pose));
    REQUIRE(pose.size() == l.guides.size() * ppg);
    const Vec3 tip0 = l.guides[0].points.back();
    CHECK(pose[ppg - 1].x - tip0.x == doctest::Approx(0.02f).epsilon(1e-3));
    REQUIRE(sample_guide_cache(l, 6.5f / 24.0f, pose));
    const float mid = 0.01f * (std::sin(6.2831853f * 6.0f / 24.0f) + std::sin(6.2831853f * 7.0f / 24.0f));
    CHECK(pose[ppg - 1].x - tip0.x == doctest::Approx(mid).epsilon(1e-3));
    std::vector<Vec3> wrapped;
    REQUIRE(sample_guide_cache(l, 0.25f + l.cache.duration(), wrapped));
    REQUIRE(sample_guide_cache(l, 0.25f, pose));
    CHECK(near(wrapped[ppg - 1], pose[ppg - 1], 1e-5f));

    // Saved and loaded with the groom, quantised to 16 bits over its bounds.
    auto back = from_json(to_json(*g));
    REQUIRE(back.ok());
    const GuideCache& bc = back->layers[0].cache;
    REQUIRE(bc.frames == 24);
    REQUIRE(bc.offsets.size() == l.cache.offsets.size());
    float drift = 0;
    for (std::size_t i = 0; i < bc.offsets.size(); ++i) drift = std::max(drift, length(bc.offsets[i] - l.cache.offsets[i]));
    CHECK(drift < 1e-6f);
    Layer broken = l;
    broken.cache.offsets.pop_back();
    Groom bad = *g;
    bad.layers[0] = broken;
    CHECK_FALSE(from_json(to_json(bad)).ok());

    // Played through the component, pinned at 1 the simulated guides follow the cache.
    GuideSim sim;
    sim.reset(l, Attachment{});
    GroomComponent c;
    SimSettings s;
    float gap = 0;
    for (int f = 0; f < 48; ++f) {
        const float t = static_cast<float>(f) / 60.0f;
        REQUIRE(animate_guide_cache(c, l, t, pose, sim));
        sim.step(1.0f / 60.0f, Attachment{}, s);
        for (std::size_t i = 0; i < pose.size(); ++i) gap = std::max(gap, length(sim.positions()[i] - pose[i]));
    }
    MESSAGE("worst gap to the cache " << gap * 1000.0f << " mm");
    CHECK(gap < 1e-4f);
    c.play_cache = false;
    CHECK_FALSE(animate_guide_cache(c, l, 0.5f, pose, sim));
    CHECK_FALSE(sim.animated());
    GroomComponent live = c;
    live.play_cache = true, live.cache_speed = 2.0f, live.cache_pin = 0.5f;
    CHECK(same_build(c, live));

    // Bound to the procedural head (re-rooted guides), the cache comes along and still plays.
    GroomComponent head;
    auto bound = bind_authored_groom(head, *g);
    REQUIRE(bound.ok());
    REQUIRE(bound->layers.size() == 1);
    CHECK(bound->layers[0].cache == l.cache);
    REQUIRE(sample_guide_cache(bound->layers[0], 0.25f, pose));
    const Layer& bl = bound->layers[0];
    CHECK(pose[ppg - 1].x - bl.guides[0].points.back().x == doctest::Approx(0.02f).epsilon(1e-3));

    // The still fixtures carry no cache.
    AlembicReport still;
    auto lin = import_alembic_groom(fixture("alembic_linear_guides.abc"), {}, &still);
    REQUIRE(lin.ok());
    CHECK(still.frames == 0);
    CHECK(lin->layers[0].cache.empty());
    AlembicImport off;
    off.animation = false;
    auto noanim = import_alembic_groom(bytes, off);
    REQUIRE(noanim.ok());
    CHECK(noanim->layers[0].cache.empty());
}
