// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC scalp hair as fibres (ADR-0783).
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {
// Distance from p to triangle abc (Ericson, Real-Time Collision Detection 5.1.5).
float point_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    using math::dot, math::length;
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return length(p - a);
    const Vec3 bp = p - b;
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return length(p - b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return length(p - (a + ab * (d1 / (d1 - d3))));
    const Vec3 cp = p - c;
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return length(p - c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return length(p - (a + ac * (d2 / (d2 - d6))));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0) return length(p - (b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)))));
    const float den = 1 / (va + vb + vc);
    return length(p - (a + ab * (vb * den) + ac * (vc * den)));
}
} // namespace

TEST_CASE("MIMIC: hair fibres grow from the scalp, deterministically, without touching add_hair") {
    const Body base = mimic::generate();
    mimic::HairFibres none;
    {
        mimic::HairOptions o;
        o.style = mimic::HairStyle::None;
        CHECK_FALSE(mimic::grow_hair_fibres(base, o, none));
        CHECK_FALSE(mimic::grow_hair_fibres(generate(BodyParams{}), mimic::HairOptions{}, none)); // non-MIMIC
    }
    const std::vector<float> mask = mimic::scalp_mask(base);
    float top = -1e9f;
    for (std::uint32_t v = 0; v < mimic::info().vertices; ++v) top = std::max(top, base.positions[v].y);

    for (const auto style : {mimic::HairStyle::Crop, mimic::HairStyle::Bob, mimic::HairStyle::Long}) {
        CAPTURE(int(style));
        mimic::HairOptions o;
        o.style = style;
        mimic::FibreOptions fo;
        fo.density = 0.1f; // 10 000 fibres keeps the test fast
        mimic::HairFibres f;
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(mimic::grow_hair_fibres(base, o, f, fo));
        MESSAGE("fibres " << f.fibres() << " in " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() << " ms");
        CHECK(f.fibres() > 5000);
        CHECK(f.fibres() < 20000);
        REQUIRE(f.first.back() == f.points.size());
        CHECK(f.radius.size() == f.points.size());
        CHECK(f.skin_joints.size() == f.points.size());
        CHECK(f.skin_weights.size() == f.points.size());
        CHECK(f.color.size() == f.fibres());
        CHECK(f.layer.size() == f.fibres());

        // Roots sit on the scalp: within 2 mm of a triangle the scalp mask covers.
        int far_roots = 0, sampled = 0;
        for (std::size_t i = 0; i < f.fibres(); i += 199, ++sampled) {
            const Vec3 r = f.points[f.first[i]];
            float best = 1e9f;
            for (std::size_t t = 0; t + 2 < base.indices.size(); t += 3) {
                const std::uint32_t A = base.indices[t], B = base.indices[t + 1], C = base.indices[t + 2];
                if (A >= mimic::info().vertices || B >= mimic::info().vertices || C >= mimic::info().vertices) continue;
                if (mask[A] <= 0.0f && mask[B] <= 0.0f && mask[C] <= 0.0f) continue;
                best = std::min(best, point_triangle(r, base.positions[A], base.positions[B], base.positions[C]));
            }
            if (best > 0.002f) ++far_roots;
        }
        CHECK(far_roots * 50 <= sampled); // at most 2 %
        // Fibres taper and never rise far above the crown.
        for (std::size_t i = 0; i < f.fibres(); i += 31) {
            const std::uint32_t a = f.first[i], b = f.first[i + 1];
            REQUIRE(b - a >= 2);
            CHECK(f.radius[b - 1] < f.radius[a]);
            for (std::uint32_t k = a; k < b; ++k) CHECK(f.points[k].y < top + 0.06f);
            for (std::uint32_t k = a; k < b; ++k) {
                float w = 0;
                for (const float x : f.skin_weights[k]) w += x;
                CHECK(w == doctest::Approx(1.0f).epsilon(0.01));
            }
        }
        mimic::HairFibres again;
        REQUIRE(mimic::grow_hair_fibres(base, o, again, fo));
        CHECK(again.points == f.points);
        CHECK(again.first == f.first);
    }
    // More density, more fibres; add_hair output is unaffected by growing fibres.
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Bob;
    mimic::FibreOptions lo, hi;
    lo.density = 0.05f, hi.density = 0.2f;
    mimic::HairFibres a, b;
    REQUIRE(mimic::grow_hair_fibres(base, o, a, lo));
    REQUIRE(mimic::grow_hair_fibres(base, o, b, hi));
    CHECK(b.fibres() > a.fibres() * 3);
    Body c1 = base, c2 = base;
    REQUIRE(mimic::add_hair(c1, o));
    mimic::HairFibres tmp;
    REQUIRE(mimic::grow_hair_fibres(c2, o, tmp, lo));
    REQUIRE(mimic::add_hair(c2, o));
    CHECK(c1.positions == c2.positions);
    CHECK(c1.indices == c2.indices);
}

TEST_CASE("MIMIC: fibre roots cover the lock patches and leave a parting a line, not a strip (ADR-1114)") {
    // Locks root about a lock width (13 mm on the long groom) apart; before ADR-1114 each fibre
    // rooted only across its lock, so a centre parting showed a 13 mm bare strip on one side.
    const Body base = mimic::generate();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Long;
    mimic::FibreOptions fo;
    fo.density = 0.3f;
    mimic::HairFibres f;
    REQUIRE(mimic::grow_hair_fibres(base, o, f, fo));
    float ymax = -1e9f, cx = 0, cz = 0;
    for (std::size_t i = 0; i < f.fibres(); ++i) {
        const Vec3 r = f.points[f.first[i]];
        ymax = std::max(ymax, r.y), cx += r.x, cz += r.z;
    }
    REQUIRE(f.fibres() > 0);
    // At least one, so MSVC's /W4 sees no division by zero (C4723) after inlining fibres().
    const float fibre_count = float(std::max<std::size_t>(f.fibres(), 1));
    cx /= fibre_count, cz /= fibre_count;
    // Front of the crown, on top: roots by x in 1 mm bins over 40 mm around the centre line.
    int bins[40]{};
    for (std::size_t i = 0; i < f.fibres(); ++i) {
        const Vec3 r = f.points[f.first[i]];
        if (r.y < ymax - 0.04f || r.z < cz) continue;
        const int b = int(std::floor((r.x - cx) * 1000.0f)) + 20;
        if (b >= 0 && b < 40) ++bins[b];
    }
    // The parting reads as a thin line: no 1 mm column within 15 mm of the centre falls below a
    // third of the median column (the old strip fell to under a tenth over several mm).
    std::vector<int> mid(bins + 5, bins + 35);
    std::vector<int> sorted = mid;
    std::sort(sorted.begin(), sorted.end());
    const float median = float(sorted[sorted.size() / 2]);
    int thin = 0, total = 0;
    for (int b : mid) thin += float(b) < median / 3.0f ? 1 : 0, total += b;
    MESSAGE("median column " << median << ", columns under a third of it: " << thin);
    CHECK(thin <= 1);
    CHECK(median >= 20.0f); // 43 now; 6 before, as the top of the head rooted few fibres
    CHECK(total > 800);
}

TEST_CASE("MIMIC: baby hairs soften the hairline: short, fine, on the skin, and optional (ADR-1115)") {
    const Body base = mimic::generate();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Long;
    mimic::FibreOptions fo;
    fo.density = 0.1f;
    mimic::HairFibres with, without;
    REQUIRE(mimic::grow_hair_fibres(base, o, with, fo));
    fo.baby_hairs = 0;
    REQUIRE(mimic::grow_hair_fibres(base, o, without, fo));
    REQUIRE(with.fibres() > without.fibres());
    const std::size_t babies = with.fibres() - without.fibres();
    MESSAGE("baby hairs " << babies);
    CHECK(babies >= 250); // 3 000 at full density
    CHECK(babies <= 300);
    // The lock fibres are unchanged: the baby hairs come after them.
    CHECK(std::equal(without.points.begin(), without.points.end(), with.points.begin(),
                     [](Vec3 a, Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }));
    float longest = 0, thickest = 0;
    for (std::size_t f = without.fibres(); f < with.fibres(); ++f) {
        float len = 0;
        for (std::uint32_t i = with.first[f] + 1; i < with.first[f + 1]; ++i) len += math::length(with.points[i] - with.points[i - 1]);
        longest = std::max(longest, len);
        thickest = std::max(thickest, with.radius[with.first[f]]);
    }
    MESSAGE("longest " << longest * 1000 << " mm, thickest root " << thickest * 1e6 << " um");
    CHECK(longest < 0.025f);
    CHECK(thickest < 0.6f * 0.04e-3f * 1.15f + 1e-9f);
}
