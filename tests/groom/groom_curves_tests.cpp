// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom from authored curves and the MIMIC Human bridge (ADR-1110).
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/curves.hpp"
#include "gamut/groom/edit.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <chrono>
#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

TEST_CASE("groom curves (ADR-1110): resample keeps ends and spacing") {
    const std::vector<Vec3> c{{0, 0, 0}, {0, -0.01f, 0}, {0, -0.05f, 0}, {0.02f, -0.05f, 0}};
    const auto r = resample_curve(c, 7);
    REQUIRE(r.size() == 7);
    CHECK(r.front() == c.front());
    CHECK(r.back() == c.back());
    for (std::size_t i = 1; i < r.size(); ++i) CHECK(math::length(r[i] - r[i - 1]) == doctest::Approx(0.07f / 6).epsilon(0.02));
}

TEST_CASE("groom curves (ADR-1110): curves become guides on their nearest triangle and simulate") {
    const Surface s = make_head_surface(0.1f, 24);
    std::vector<Vec3> pts;
    std::vector<std::uint32_t> first{0};
    for (int i = 0; i < 40; ++i) {
        const float a = 6.2831853f * static_cast<float>(i) / 40.0f;
        const Vec3 root{0.06f * std::cos(a), 0.075f, 0.06f * std::sin(a)};
        const Vec3 out = math::normalize(Vec3{root.x, 0, root.z});
        // A root slightly off the surface and a 5-point curve that falls outward and down.
        for (int k = 0; k < 5; ++k) pts.push_back(root * 1.02f + out * (0.01f * static_cast<float>(k)) + Vec3{0, -0.03f * static_cast<float>(k), 0});
        first.push_back(static_cast<std::uint32_t>(pts.size()));
    }
    pts.push_back({0, 0.1f, 0}); // a one-point curve is skipped
    first.push_back(static_cast<std::uint32_t>(pts.size()));
    Style st = region_style(Region::Scalp);
    st.segments = 10;
    auto l = layer_from_curves(s, CurveSet{pts, first, {}}, st, 3, "imported");
    REQUIRE(l.ok());
    const Layer& layer = l.value();
    CHECK(layer.guides.size() == 40);
    CHECK(!layer.strands.empty());
    for (const Guide& g : layer.guides) {
        CHECK(g.points.size() == 11);
        CHECK(g.points[0] == g.root);
        CHECK(math::dot(g.normal, math::normalize(g.root)) > 0.5f);
        const std::uint32_t i0 = s.indices[3 * g.triangle], i1 = s.indices[3 * g.triangle + 1], i2 = s.indices[3 * g.triangle + 2];
        const Vec3 q = s.positions[i0] * g.bary.x + s.positions[i1] * g.bary.y + s.positions[i2] * g.bary.z;
        CHECK(math::length(q - g.root) < 1e-5f);
        CHECK(guide_length(g) > 0.1f);
    }
    Groom gr;
    gr.layers.push_back(layer);
    CHECK(validate(gr).ok());
    CHECK(bind_layer(layer, s).ok());
    GuideSim sim;
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    for (int i = 0; i < 60; ++i) sim.step(1.0f / 60.0f, at, SimSettings{});
    CHECK(sim.stats().max_stretch < 0.05f);

    const std::vector<std::uint32_t> broken{0, 9999};
    CHECK_FALSE(layer_from_curves(s, CurveSet{pts, broken, {}}, st, 3).ok());
    CHECK_FALSE(layer_from_curves(Surface{}, CurveSet{pts, first, {}}, st, 3).ok());
}

TEST_CASE("groom curves (ADR-1113): curve widths deal the strands as locks") {
    const Surface s = make_head_surface(0.1f, 24);
    std::vector<Vec3> pts;
    std::vector<std::uint32_t> first{0};
    std::vector<float> widths;
    for (int i = 0; i < 40; ++i) {
        const float a = 6.2831853f * static_cast<float>(i) / 40.0f;
        const Vec3 root{0.06f * std::cos(a), 0.075f, 0.06f * std::sin(a)};
        const Vec3 out = math::normalize(Vec3{root.x, 0, root.z});
        for (int k = 0; k < 5; ++k) pts.push_back(root + out * (0.01f * static_cast<float>(k)) + Vec3{0, -0.03f * static_cast<float>(k), 0});
        first.push_back(static_cast<std::uint32_t>(pts.size()));
        widths.push_back(i % 2 == 0 ? 0.004f : 0.016f); // narrow and wide locks alternate
    }
    Style st = region_style(Region::Scalp);
    st.segments = 10;
    auto plain = layer_from_curves(s, CurveSet{pts, first, {}}, st, 3);
    auto l = layer_from_curves(s, CurveSet{pts, first, {}, widths}, st, 3);
    REQUIRE(plain.ok());
    REQUIRE(l.ok());
    CHECK(l->strands.size() == plain->strands.size());
    std::vector<int> count(40, 0);
    for (const Strand& sd : l->strands) {
        REQUIRE(sd.guides[0] < 40);
        CHECK(sd.weights[0] == 1.0f);
        ++count[sd.guides[0]];
        CHECK(std::hypot(sd.offset.x, sd.offset.z) <= 0.5f * widths[sd.guides[0]] + 1e-6f);
        CHECK(sd.offset.y == 0.0f);
    }
    double narrow = 0, wide = 0;
    for (int i = 0; i < 40; ++i) (i % 2 == 0 ? narrow : wide) += count[static_cast<std::size_t>(i)];
    MESSAGE(l->strands.size() << " strands: " << narrow / 20 << " per narrow lock, " << wide / 20 << " per wide lock");
    CHECK(wide / narrow == doctest::Approx(4.0).epsilon(0.05));
    std::vector<float> bad_widths(3, 0.01f);
    CHECK_FALSE(layer_from_curves(s, CurveSet{pts, first, {}, bad_widths}, st, 3).ok());
}

TEST_CASE("groom curves (ADR-1110): a MIMIC Human's hair locks become a simulated, bound, brushable groom") {
    const anatomy::Body body = anatomy::mimic::generate();
    anatomy::mimic::HairOptions o;
    o.style = anatomy::mimic::HairStyle::Long;
    anatomy::mimic::HairLocks locks;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(anatomy::mimic::grow_hair_locks(body, o, locks));
    REQUIRE(locks.locks() > 100);
    CHECK(locks.normals.size() == locks.locks());
    CHECK(locks.width.size() == locks.locks());
    anatomy::mimic::HairLocks again;
    REQUIRE(anatomy::mimic::grow_hair_locks(body, o, again));
    CHECK(again.points == locks.points); // deterministic

    // The head's skin: every skin triangle above the lowest root (less 2 cm), so the nape and the
    // temples, where the scalp mask fades, still have triangles under their roots.
    const auto& skin = body.parts[0];
    const std::span<const std::uint32_t> idx(body.indices.data() + skin.first_index, skin.index_count);
    float lowest = 1e9f;
    for (std::size_t c = 0; c < locks.locks(); ++c) lowest = std::min(lowest, locks.points[locks.first[c]].y);
    std::vector<float> weight(body.positions.size(), 0.0f);
    for (std::size_t v = 0; v < weight.size(); ++v) weight[v] = body.positions[v].y > lowest - 0.02f ? 1.0f : 0.0f;
    auto sel = select_surface(body.positions, body.normals, idx, weight, 0.5f);
    REQUIRE(sel.ok());
    Style st = region_style(Region::Scalp);
    st.segments = 16;
    auto l = layer_from_curves(sel.value().surface, CurveSet{locks.points, locks.first, locks.normals, locks.width}, st, 1, "mimic_scalp");
    REQUIRE(l.ok());
    Layer layer = std::move(l).value();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE(locks.locks() << " locks -> " << layer.guides.size() << " guides, " << layer.strands.size() << " strands in " << ms << " ms");
    // Every lock was usable, so guide g is lock g: its root snaps onto the skin by the lock's
    // shell stand-off (outer layers grow a few millimetres out) and no further.
    REQUIRE(layer.guides.size() == locks.locks());
    {   // ADR-1113: each lock holds strands in proportion to its card width.
        std::vector<double> got(locks.locks(), 0.0);
        for (const Strand& sd : layer.strands) got[sd.guides[0]] += 1.0;
        double wsum = 0, off = 0;
        for (const float w : locks.width) wsum += w;
        float wmin = 1e9f, wmax = 0;
        for (std::size_t g = 0; g < got.size(); ++g) {
            off = std::max(off, std::abs(got[g] - static_cast<double>(layer.strands.size()) * locks.width[g] / wsum));
            wmin = std::min(wmin, locks.width[g]), wmax = std::max(wmax, locks.width[g]);
        }
        MESSAGE("lock widths " << wmin * 1000 << " to " << wmax * 1000 << " mm; strands per lock within " << off << " of the width share");
        CHECK(off <= 2.0); // stratified: within two of the exact share
    }
    float root_gap = 0, worst_shell = 0;
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        const float gap = math::length(layer.guides[g].root - locks.points[locks.first[g]]);
        root_gap = std::max(root_gap, gap - locks.shell[g]);
        worst_shell = std::max(worst_shell, locks.shell[g]);
    }
    MESSAGE("root snap beyond the shell stand-off " << root_gap * 1000 << " mm (largest stand-off " << worst_shell * 1000 << " mm)");
    CHECK(root_gap < 0.004f);

    auto bind = bind_layer(layer, sel.value().surface);
    REQUIRE(bind.ok());
    // Simulate under gravity attached at the head: the long hair stays connected and finite.
    GuideSim sim;
    const Attachment at{};
    sim.reset(layer, at);
    sim.settle_rest(SimSettings{});
    for (int i = 0; i < 60; ++i) sim.step(1.0f / 60.0f, at, SimSettings{});
    CHECK(sim.stats().max_stretch < 0.05f);
    bool finite = true;
    for (const Vec3 p : sim.positions()) finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
    CHECK(finite);
    // And the brushes apply to it.
    Brush b;
    b.op = BrushOp::Cut;
    b.centre = layer.guides[0].root;
    b.radius = 0.05f;
    b.value = 0.05f;
    b.strength = 1.0f;
    CHECK(apply_brush(layer, b).guides > 0);
}
