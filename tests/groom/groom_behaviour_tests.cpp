// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair behaviour (ADR-1109): type presets and wetness.
#include "gamut/groom/behaviour.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {

Layer layer(float length) {
    Surface s = make_head_surface(0.1f, 32);
    s.mask.assign(s.positions.size(), 0.0f);
    for (std::size_t i = 0; i < s.positions.size(); ++i) s.mask[i] = s.positions[i].y > 0.03f ? 1.0f : 0.0f;
    Style st = region_style(Region::Scalp);
    st.length = length;
    auto l = grow_layer(s, Region::Scalp, st, 9);
    REQUIRE(l.ok());
    return std::move(l).value();
}

// Mean tip height after settling, then the tips' swing after a sharp head turn.
struct Motion {
    float tip_y{0}, swing{0}, rebound{0}; // swing: largest lag; rebound: seconds after the head stops until the tips move under 0.5 mm a frame
};
Motion run(const Layer& l, const SimSettings& s) {
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(l, at);
    Sphere head{{0, 1.6f, 0}, 0.085f}; // inside the 0.09 x 0.1 x 0.108 head, so no root starts in it
    for (int i = 0; i < 240; ++i) sim.step(1.0f / 60.0f, at, s, std::span(&head, 1));
    Motion m;
    const auto tips = [&] {
        Vec3 t{};
        const auto p = sim.positions();
        const auto per = sim.points_per_guide();
        for (std::uint32_t g = 0; g < sim.guide_count(); ++g) t += p[g * per + per - 1];
        return t * (1.0f / static_cast<float>(sim.guide_count()));
    };
    const Vec3 rest = tips();
    m.tip_y = rest.y;
    // Translate the head 10 cm sideways in 0.1 s, then hold: measure the largest tip excursion.
    // Per-tip positions relative to the head, so strands swinging out of phase do not cancel.
    const auto each = [&] {
        std::vector<Vec3> t;
        const auto p = sim.positions();
        const auto per = sim.points_per_guide();
        for (std::uint32_t g = 0; g < sim.guide_count(); ++g) t.push_back(p[g * per + per - 1] - Vec3{at.position.x, 0, 0});
        return t;
    };
    std::vector<Vec3> last = each();
    for (int i = 1; i <= 90; ++i) {
        if (i <= 6) at.position.x += 0.1f / 6.0f;
        head.centre = at.position;
        sim.step(1.0f / 60.0f, at, s, std::span(&head, 1));
        const Vec3 t = tips() - Vec3{at.position.x, 0, 0};
        m.swing = std::max(m.swing, rest.x - t.x);
        // Settling: the mean per-tip motion per frame, relative to the head.
        const std::vector<Vec3> now = each();
        float d = 0;
        for (std::size_t g = 0; g < now.size(); ++g) d += math::length(now[g] - last[g]);
        d /= static_cast<float>(now.size());
        if (i > 6 && d > 0.0005f) m.rebound = static_cast<float>(i - 6) / 60.0f; // last frame a tip still moved 0.5 mm
        last = now;
    }
    return m;
}

} // namespace

TEST_CASE("groom behaviour (ADR-1109): type names round-trip and curl classifies the type") {
    for (int i = 0; i <= static_cast<int>(HairType::Lashes); ++i) {
        HairType t{};
        REQUIRE(parse_hair_type(hair_type_name(static_cast<HairType>(i)), t));
        CHECK(t == static_cast<HairType>(i));
    }
    Style s;
    CHECK((classify(s) == HairType::Straight || classify(s) == HairType::FineStraight));
    s.curl_frequency = 40;
    s.curl_radius = 0.015f;
    CHECK(classify(s) == HairType::Wavy);
    s.curl_radius = 0.005f;
    CHECK(classify(s) == HairType::Curly);
    s.curl_radius = 0.0015f;
    CHECK(classify(s) == HairType::Coily);
}

TEST_CASE("groom behaviour (ADR-1109): presets order stiffness by type and soften long hair") {
    const float len = 0.2f;
    CHECK(behaviour_preset(HairType::FineStraight, len).local_stiffness < behaviour_preset(HairType::Straight, len).local_stiffness);
    CHECK(behaviour_preset(HairType::Straight, len).local_stiffness < behaviour_preset(HairType::Curly, len).local_stiffness);
    CHECK(behaviour_preset(HairType::Curly, len).local_stiffness < behaviour_preset(HairType::Coily, len).local_stiffness);
    CHECK(behaviour_preset(HairType::Coily, len).hair_friction > behaviour_preset(HairType::Straight, len).hair_friction);
    CHECK(behaviour_preset(HairType::Brows, len).kinematic);
    const SimSettings shorter = behaviour_preset(HairType::Straight, 0.05f), longer = behaviour_preset(HairType::Straight, 0.5f);
    CHECK(longer.local_stiffness < shorter.local_stiffness);
    CHECK(longer.follow < shorter.follow);
    CHECK(longer.iterations > shorter.iterations);
    for (int i = 0; i <= static_cast<int>(HairType::Lashes); ++i)
        for (float l : {0.0f, 0.01f, 0.1f, 0.4f, 2.0f, NAN}) {
            const SimSettings s = behaviour_preset(static_cast<HairType>(i), l);
            CHECK((s.local_stiffness >= 0 && s.local_stiffness <= 1));
            CHECK((s.global_stiffness >= 0 && s.global_stiffness <= 1));
            CHECK((s.follow >= 0 && s.follow <= 1));
        }
}

TEST_CASE("groom behaviour (ADR-1109): wetness is identity at 0 and moves every control the right way") {
    const SimSettings s = behaviour_preset(HairType::Wavy, 0.2f);
    const SimSettings w0 = wet(s, 0.0f);
    CHECK(w0.local_stiffness == s.local_stiffness);
    CHECK(w0.hair_friction == s.hair_friction);
    const SimSettings w1 = wet(s, 1.0f);
    CHECK(w1.drag < s.drag);
    CHECK(w1.global_stiffness < s.global_stiffness);
    CHECK(w1.hair_friction > s.hair_friction);
    CHECK(w1.damping > s.damping);

    Style st = region_style(Region::Scalp);
    st.curl_radius = 0.01f;
    st.curl_frequency = 30.0f;
    CHECK(wet(st, 0.0f) == st);
    const Style ws = wet(st, 1.0f);
    CHECK(ws.clump > st.clump);
    CHECK(ws.clump_shape < st.clump_shape);
    CHECK(ws.frizz < st.frizz);
    CHECK(ws.lift < st.lift);
    CHECK(ws.droop > st.droop);
    CHECK(ws.curl_radius < st.curl_radius);
    CHECK(ws.tip_color.x < st.tip_color.x);

    const fibre::Params p;
    const fibre::Params wp = wet(p, 1.0f);
    CHECK(wp.beta_m < p.beta_m);
    CHECK(wp.alpha < p.alpha);
    CHECK(wp.eta < p.eta);

    // Light hair darkens more than dark hair, and the hue holds (ratios stay close).
    const Vec3 blond{0.55f, 0.4f, 0.22f}, black{0.02f, 0.015f, 0.012f};
    const Vec3 wb = wet_color(blond, 1.0f), wk = wet_color(black, 1.0f);
    CHECK(blond.x - wb.x > black.x - wk.x);
    CHECK(wb.x / wb.y == doctest::Approx(blond.x / blond.y).epsilon(0.25));
    CHECK(wb.x < blond.x * 0.8f);

    CHECK(dry(1.0f, 0.0f) == 1.0f);
    CHECK(dry(1.0f, 600.0f) == doctest::Approx(std::exp(-1.0f)));
    CHECK(dry(0.7f, 1.0f, 0.0f) == 0.0f);
    CHECK(dry(2.0f, 0.0f) == 1.0f);
}

TEST_CASE("groom behaviour (ADR-1109): in the simulation wet hair hangs lower, trails and rebounds less, coily hair holds") {
    const Layer l = layer(0.2f);
    const Motion dry_m = run(l, behaviour_preset(HairType::Straight, 0.2f));
    const Motion wet_m = run(l, wet(behaviour_preset(HairType::Straight, 0.2f), 1.0f));
    MESSAGE("dry tip y " << dry_m.tip_y << " lag " << dry_m.swing << " rebound " << dry_m.rebound << "; wet tip y " << wet_m.tip_y
                         << " lag " << wet_m.swing << " rebound " << wet_m.rebound);
    // Heavy, damped wet hair trails the head further but comes to rest sooner.
    CHECK(wet_m.tip_y < dry_m.tip_y);
    CHECK(wet_m.swing > dry_m.swing);
    CHECK(wet_m.rebound < dry_m.rebound);
    const Motion coily = run(l, behaviour_preset(HairType::Coily, 0.2f));
    MESSAGE("coily tip y " << coily.tip_y << " lag " << coily.swing << " rebound " << coily.rebound);
    CHECK(coily.tip_y > dry_m.tip_y);
    CHECK(coily.swing < dry_m.swing);
}


// ADR-1111: follow-the-leader gains energy faster the shorter the substep, and the DFTL reaction
// that removes it was taken from the last iteration's length fix only (nearly zero with two or
// more). Soft hair at rest then flailed at several metres a second from four substeps up. The
// reaction now sums the substep's length and bend fixes: hair at rest stays still at any substep
// count, and a head move swings and settles alike.
TEST_CASE("groom behaviour: hair at rest stays still and swings alike at every substep count (ADR-1111)") {
    const Layer l = layer(0.2f);
    for (const float loc : {0.0f, 0.1f, 0.38f}) {
        float lo = 1e30f, hi = 0;
        for (const std::uint32_t sub : {1u, 2u, 4u, 6u, 8u}) {
            SimSettings s;
            s.local_stiffness = loc, s.hair_friction = 0, s.substeps = sub;
            GuideSim sim;
            Attachment at{{0, 1.6f, 0}, {}, 1.0f};
            sim.reset(l, at);
            for (int i = 0; i < 300; ++i) sim.step(1.0f / 60.0f, at, s);
            std::vector<Vec3> rest(sim.positions().begin(), sim.positions().end()), last = rest;
            float still = 0;
            for (int i = 0; i < 60; ++i) {
                sim.step(1.0f / 60.0f, at, s);
                const auto p = sim.positions();
                for (std::size_t q = 0; q < p.size(); ++q) still += math::length(p[q] - last[q]);
                last.assign(p.begin(), p.end());
            }
            still = still / static_cast<float>(rest.size()); // metres a point travels in 1 s
            rest = last;
            float peak = 0, settle = 0;
            for (int i = 1; i <= 240; ++i) {
                if (i <= 6) at.position.x += 0.1f / 6.0f;
                sim.step(1.0f / 60.0f, at, s);
                const auto p = sim.positions();
                float d = 0;
                for (std::size_t q = 0; q < p.size(); ++q) d += math::length(p[q] - (rest[q] + Vec3{0.1f, 0, 0}));
                d /= static_cast<float>(p.size());
                if (i > 6) peak = std::max(peak, d);
                if (d > 0.002f) settle = static_cast<float>(i) / 60.0f;
            }
            MESSAGE("local " << loc << ", substeps " << sub << ": at rest " << still * 1000.0f << " mm/s, swing " << peak * 1000.0f
                             << " mm, settled (mean under 2 mm) at " << settle << " s");
            CHECK(still < 0.5e-3f);
            CHECK(settle < 1.2f);
            lo = std::min(lo, peak), hi = std::max(hi, peak);
        }
        CHECK(hi < lo * 1.7f);
    }
}

TEST_CASE("groom curl types (ADR-1119): each De La Mettrie type grows strands with its measured curve diameter and curl index") {
    for (int k = 0; k < 8; ++k) {
        const auto t = static_cast<CurlType>(k);
        CurlType back{};
        REQUIRE(parse_curl_type(curl_type_name(t), back));
        CHECK(back == t);
        CHECK(curl_type_of(curl_measure(t)) == t);
    }
    const Surface s = make_head_surface(0.1f, 24);
    for (int k = 1; k < 8; ++k) {
        const auto t = static_cast<CurlType>(k);
        Style st = region_style(Region::Scalp);
        st.length = 0.06f; // the measured length of the method
        st.length_variation = 0, st.droop = 0, st.lift = 1, st.clump = 0, st.frizz = 0;
        st.guide_spacing = 0.03f, st.max_strands = 40, st.density = 2;
        const float per_turn = apply_curl(st, t);
        CHECK(st.segments <= 64);
        CHECK(strand_segments(st) <= kMaxRenderSegments);
        const CurlMeasure want = curl_measure(t), back = curl_measure(st);
        CHECK(back.curve_diameter == doctest::Approx(want.curve_diameter).epsilon(1e-3));
        CHECK(back.curl_index == doctest::Approx(want.curl_index).epsilon(1e-3));
        if (per_turn < 6.0f) {
            // Too tight for 255 render segments over 6 cm: the strands would alias. A shorter cut fits.
            MESSAGE("type " << curl_type_name(t) << ": " << per_turn << " points per turn at 6 cm");
            st.length = static_cast<float>(kMaxRenderSegments) / (6.5f * st.curl_frequency);
            st.segments = 12;
            CHECK(apply_curl(st, t) >= 6.0f);
        }
        auto layer = grow_layer(s, Region::Scalp, st, 7);
        REQUIRE(layer.ok());
        const Layer& l = layer.value();
        StrandBuffer buf;
        deform_strands(l, guide_points(l), Lod{}, buf);
        REQUIRE(buf.strands > 0);
        const std::uint32_t n = buf.points_per_strand;
        // Curvature diameters (circle through three neighbours) and the arc over the path's
        // length, past the root's curl ramp.
        std::vector<float> diam;
        double arc = 0, path = 0;
        const std::uint32_t j0 = n * 3 / 10, j1 = n - 2;
        // Points per turn: the strand averaged over one turn is its path.
        const auto w = static_cast<std::uint32_t>(std::max(1.0f, std::round(static_cast<float>(n - 1) / (st.curl_frequency * st.length))));
        for (std::uint32_t sd = 0; sd < buf.strands; ++sd) {
            const auto P = [&](std::uint32_t j) { const math::Vec4 v = buf.points[std::size_t(sd) * n + j]; return Vec3{v.x, v.y, v.z}; };
            for (std::uint32_t j = j0; j < j1; ++j) {
                const Vec3 a = P(j - 1), b = P(j), c = P(j + 1);
                const float ab = math::length(b - a), bc = math::length(c - b), ca = math::length(a - c);
                const float area2 = math::length(math::cross(b - a, c - a));
                if (area2 > 1e-14f) diam.push_back(ab * bc * ca / area2); // 2R = abc / (2 area)
            }
            if (j0 + 2 * w >= j1) continue;
            const auto mean = [&](std::uint32_t j) {
                Vec3 m{};
                for (std::uint32_t q = 0; q < w; ++q) m = m + P(j + q);
                return m * (1.0f / static_cast<float>(w));
            };
            // Arc and path over whole turns: from j0 to j0 + m w.
            const std::uint32_t turns = (j1 - j0 - w) / w;
            for (std::uint32_t j = j0; j < j0 + turns * w; ++j) arc += math::length(P(j + 1) - P(j));
            path += math::length(mean(j0 + turns * w) - mean(j0));
        }
        std::sort(diam.begin(), diam.end());
        const float cd = diam[diam.size() / 2];
        MESSAGE("type " << curl_type_name(t) << ": curve diameter " << cd * 1000 << " mm (wanted " << want.curve_diameter * 1000
                        << "), helix radius " << st.curl_radius * 1000 << " mm, " << st.curl_frequency << " turns/m, "
                        << n << " points");
        CHECK(cd == doctest::Approx(want.curve_diameter).epsilon(0.12));
        if (path > 0) {
            MESSAGE("  curl index " << arc / path << " (wanted " << want.curl_index << ")");
            CHECK(arc / path == doctest::Approx(want.curl_index).epsilon(0.12));
        }
    }
}

TEST_CASE("groom curl flatness (ADR-1124): waves lie in one plane, coils stay round, CPU and GPU parameters agree") {
    const Surface s = make_head_surface(0.1f, 24);
    Style st = region_style(Region::Scalp);
    st.length = 0.2f;
    st.length_variation = 0, st.droop = 0, st.lift = 1, st.clump = 0, st.frizz = 0;
    st.guide_spacing = 0.03f, st.max_strands = 40, st.density = 2;
    apply_curl(st, CurlType::III);
    // Offsets from the uncurled strand: a helix turns them every point, a planar wave keeps them on one line.
    const auto twist = [&](float flat) {
        Style a = st, base = st;
        a.curl_flatness = flat;
        base.curl_radius = 0;
        auto la = grow_layer(s, Region::Scalp, a, 3), lb = grow_layer(s, Region::Scalp, base, 3);
        REQUIRE(la.ok());
        REQUIRE(lb.ok());
        StrandBuffer ba, bb;
        deform_strands(la.value(), guide_points(la.value()), Lod{}, ba);
        deform_strands(lb.value(), guide_points(lb.value()), Lod{}, bb);
        REQUIRE(ba.strands == bb.strands);
        REQUIRE(ba.points_per_strand == bb.points_per_strand);
        const std::uint32_t n = ba.points_per_strand;
        double cross = 0, norm = 0, lo = 1e9, hi = 0;
        for (std::uint32_t k = 0; k < ba.strands; ++k)
            for (std::uint32_t j = n / 3; j + 1 < n; ++j) {
                const auto d = [&](std::uint32_t q) {
                    const math::Vec4 x = ba.points[std::size_t(k) * n + q], y = bb.points[std::size_t(k) * n + q];
                    return Vec3{x.x - y.x, x.y - y.y, x.z - y.z};
                };
                const Vec3 d0 = d(j), d1 = d(j + 1);
                cross += double(math::length(math::cross(d0, d1)));
                norm += double(math::length(d0) * math::length(d1));
                lo = std::min(lo, double(math::length(d0)));
                hi = std::max(hi, double(math::length(d0)));
            }
        return std::array<double, 3>{cross / std::max(norm, 1e-30), lo, hi};
    };
    const auto helix = twist(0), wave = twist(1), half = twist(0.5f);
    MESSAGE("turn per point: helix " << helix[0] << ", half " << half[0] << ", wave " << wave[0]);
    CHECK(wave[0] < 0.1 * helix[0]);
    CHECK(half[0] < helix[0]);
    CHECK(half[0] > wave[0]);
    // The helix keeps its radius; the wave passes through the centre line.
    CHECK(helix[1] > 0.8 * double(st.curl_radius));
    CHECK(wave[1] < 0.2 * double(st.curl_radius));
    CHECK(wave[2] == doctest::Approx(helix[2]).epsilon(0.15));
    // GPU parameters carry it; documents keep it; out of range fails validation.
    Style g = st;
    g.curl_flatness = 0.65f;
    auto layer = grow_layer(s, Region::Scalp, g, 3);
    REQUIRE(layer.ok());
    CHECK(gpu_deform_params(layer.value(), Lod{}).style2.z == doctest::Approx(0.65f));
    Groom doc;
    doc.layers.push_back(layer.value());
    doc.layers[0].name = "wavy";
    auto back = from_json(to_json(doc));
    REQUIRE(back);
    CHECK(back->layers[0].style.curl_flatness == doctest::Approx(0.65f));
    doc.layers[0].style.curl_flatness = 1.5f;
    CHECK_FALSE(validate(doc));
    CHECK(natural_flatness(CurlType::II) > natural_flatness(CurlType::IV));
    CHECK(natural_flatness(CurlType::VI) == 0.0f);
}

TEST_CASE("groom sub-clumps (ADR-1125): strands gather into small clumps inside the guide clumps, roots stay put") {
    const Surface s = make_head_surface(0.1f, 24);
    Style st = region_style(Region::Scalp);
    st.length = 0.15f;
    st.length_variation = 0, st.droop = 0, st.lift = 1, st.clump = 0, st.frizz = 0, st.curl_radius = 0;
    st.guide_spacing = 0.06f, st.max_strands = 3000, st.density = 40;
    const auto tips = [&](float sub, std::vector<Vec3>& roots, Layer* keep) {
        Style a = st;
        a.sub_clump = sub, a.sub_clump_shape = 0.5f, a.sub_clump_size = 0.025f;
        auto layer = grow_layer(s, Region::Scalp, a, 5);
        REQUIRE(layer.ok());
        StrandBuffer b;
        deform_strands(layer.value(), guide_points(layer.value()), Lod{}, b);
        std::vector<Vec3> out;
        roots.clear();
        for (std::uint32_t k = 0; k < b.strands; ++k) {
            const math::Vec4 r = b.points[std::size_t(k) * b.points_per_strand], t = b.points[std::size_t(k + 1) * b.points_per_strand - 1];
            roots.push_back({r.x, r.y, r.z});
            out.push_back({t.x, t.y, t.z});
        }
        if (keep) *keep = layer.value();
        return out;
    };
    // Mean distance from each tip to its nearest other tip: sub-clumps close the gaps.
    const auto spacing = [](const std::vector<Vec3>& p) {
        double sum = 0;
        for (std::size_t i = 0; i < p.size(); ++i) {
            float best = 1e9f;
            for (std::size_t k = 0; k < p.size(); ++k)
                if (k != i) best = std::min(best, math::length(p[k] - p[i]));
            sum += best;
        }
        return sum / double(p.size());
    };
    std::vector<Vec3> r0, r1;
    Layer layer;
    const auto loose = tips(0, r0, nullptr), clumped = tips(1, r1, &layer);
    REQUIRE(loose.size() == clumped.size());
    REQUIRE(loose.size() > 500);
    for (std::size_t i = 0; i < r0.size(); ++i) CHECK(math::length(r0[i] - r1[i]) < 1e-6f);
    const double d0 = spacing(loose), d1 = spacing(clumped);
    MESSAGE("tip spacing: loose " << d0 * 1000 << " mm, sub-clumped " << d1 * 1000 << " mm");
    CHECK(d1 < 0.5 * d0);
    std::size_t seeds = 0;
    float far = 0;
    for (std::size_t i = 0; i < layer.strands.size(); ++i) {
        const Strand& sd = layer.strands[i];
        if (sd.sub_seed == kNoSubSeed) {
            ++seeds;
            continue;
        }
        REQUIRE(sd.sub_seed < layer.strands.size());
        CHECK(layer.strands[sd.sub_seed].sub_seed == kNoSubSeed);
        CHECK(layer.strands[sd.sub_seed].clump == sd.clump);
        far = std::max(far, math::length(r1[sd.sub_seed] - r1[i]));
    }
    MESSAGE(seeds << " sub-clumps for " << layer.strands.size() << " strands");
    CHECK(seeds > 20);
    CHECK(seeds < layer.strands.size() / 4);
    CHECK(far <= 0.0251f);
    // GPU records and parameters carry it; documents keep the style.
    std::vector<math::Vec4> rec;
    pack_gpu_strands(layer, rec);
    REQUIRE(rec.size() == layer.strands.size() * kGpuStrandRecordVec4s);
    for (std::uint32_t i = 0; i < 20; ++i) {
        const std::uint32_t want = layer.strands[i].sub_seed == kNoSubSeed ? i : layer.strands[i].sub_seed;
        CHECK(std::bit_cast<std::uint32_t>(rec[i * kGpuStrandRecordVec4s + 4].x) == want);
    }
    const GpuDeformParams gp = gpu_deform_params(layer, Lod{});
    CHECK(gp.style3.x == doctest::Approx(1.0f));
    CHECK(gp.style3.y == doctest::Approx(0.5f));
    Groom doc;
    doc.layers.push_back(layer);
    auto back = from_json(to_json(doc));
    REQUIRE(back);
    CHECK(back->layers[0].style.sub_clump_size == doctest::Approx(0.025f));
    doc.layers[0].style.sub_clump = 2;
    CHECK_FALSE(validate(doc));
}
