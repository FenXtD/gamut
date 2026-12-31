// SPDX-License-Identifier: Apache-2.0
// Groom fitting (ADR-2305): one groom carried onto heads of other shapes and topologies.
#include "gamut/groom/component.hpp"
#include "gamut/groom/fit.hpp"
#include "gamut/groom/groom.hpp"

#include <doctest.h>

#include <cmath>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

Groom scalp_groom() {
    GroomComponent c;
    Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    // Keep the scalp, and give it authored strands copied from its guides (ADR-2304).
    g.layers.resize(1);
    Layer& l = g.layers[0];
    std::vector<Vec3> pts;
    std::vector<std::uint32_t> first{0};
    for (const Guide& gd : l.guides) {
        pts.insert(pts.end(), gd.points.begin(), gd.points.end());
        first.push_back(static_cast<std::uint32_t>(pts.size()));
    }
    REQUIRE(bind_authored_strands(l, {pts, first, {}, {}}).ok());
    return g;
}

float curve_length(std::span<const Vec3> p) {
    float s = 0.0f;
    for (std::size_t i = 1; i < p.size(); ++i) s += math::length(p[i] - p[i - 1]);
    return s;
}

// Exact distance from p to triangle abc (Ericson 5.1.5).
float to_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return math::length(p - a);
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return math::length(p - b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return math::length(p - (a + ab * (d1 / (d1 - d3))));
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return math::length(p - c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return math::length(p - (a + ac * (d2 / (d2 - d6))));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return math::length(p - (b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)))));
    const float den = 1.0f / (va + vb + vc);
    return math::length(p - (a + ab * (vb * den) + ac * (vc * den)));
}
// Distance from p to the nearest triangle of s (brute force).
float to_surface(const Surface& s, Vec3 p) {
    float best = 1e9f;
    for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
        best = std::min(best, to_triangle(p, s.positions[s.indices[t]], s.positions[s.indices[t + 1]], s.positions[s.indices[t + 2]]));
    return best;
}

} // namespace

TEST_CASE("groom fit: the same head changes nothing; a moved head moves the groom rigidly (ADR-2305)") {
    const Groom g = scalp_groom();
    const Surface head = make_head_surface(0.11f);
    FitReport rep;
    auto same = fit_groom(g, head, head, {}, &rep);
    REQUIRE(same.ok());
    CHECK(rep.same_topology);
    CHECK(rep.guides == g.layers[0].guides.size());
    float worst = 0.0f;
    for (std::size_t i = 0; i < g.layers[0].guides.size(); ++i)
        for (std::size_t k = 0; k < g.layers[0].guides[i].points.size(); ++k)
            worst = std::max(worst, math::length(same->layers[0].guides[i].points[k] - g.layers[0].guides[i].points[k]));
    MESSAGE("identity fit: worst point move " << worst * 1e6f << " um, centre error " << rep.max_centre_error * 1e6f << " um");
    CHECK(worst < 2e-5f);

    const Quat r = math::normalize(Quat::axis_angle({0.2f, 1.0f, 0.1f}, 0.7f));
    const Vec3 t{0.3f, 1.6f, -0.1f};
    Surface moved = head;
    for (Vec3& p : moved.positions) p = r.rotate(p) + t;
    auto rigid = fit_groom(g, head, moved, {}, &rep);
    REQUIRE(rigid.ok());
    worst = 0.0f;
    for (std::size_t i = 0; i < g.layers[0].guides.size(); ++i)
        for (std::size_t k = 0; k < g.layers[0].guides[i].points.size(); ++k)
            worst = std::max(worst, math::length(rigid->layers[0].guides[i].points[k] - (r.rotate(g.layers[0].guides[i].points[k]) + t)));
    const AuthoredStrands& au = rigid->layers[0].authored;
    for (std::size_t i = 0; i < au.points.size(); ++i)
        worst = std::max(worst, math::length(au.points[i] - (r.rotate(g.layers[0].authored.points[i]) + t)));
    MESSAGE("rigid fit: worst error " << worst * 1e6f << " um");
    CHECK(worst < 5e-5f);
}

TEST_CASE("groom fit: a differently shaped head keeps roots on the scalp and every length (ADR-2305)") {
    const Groom g = scalp_groom();
    const Surface head = make_head_surface(0.11f);
    // Wider, shorter, with a longer back of the skull: a different person, the same mesh.
    Surface other = head;
    for (Vec3& p : other.positions) {
        const float back = p.z < 0 ? 1.0f - 0.25f * p.z / 0.11f : 1.0f;
        p = {p.x * 1.15f, p.y * 0.92f, p.z * 1.05f * back};
    }
    FitReport rep;
    auto fitted = fit_groom(g, head, other, {}, &rep);
    REQUIRE(fitted.ok());
    const Layer& a = g.layers[0];
    const Layer& b = fitted->layers[0];
    float root_off = 0.0f, len_err = 0.0f;
    for (std::size_t i = 0; i < a.guides.size(); i += 7) {
        root_off = std::max(root_off, std::abs(to_surface(other, b.guides[i].root) - to_surface(head, a.guides[i].root)));
        const float la = curve_length(a.guides[i].points), lb = curve_length(b.guides[i].points);
        len_err = std::max(len_err, std::abs(lb - la) / la);
    }
    for (std::size_t s = 0; s < b.strands.size(); s += 11) {
        const std::uint32_t pps = b.authored.points_per_strand;
        const std::span<const Vec3> pa(a.authored.points.data() + s * pps, pps), pb(b.authored.points.data() + s * pps, pps);
        len_err = std::max(len_err, std::abs(curve_length(pb) - curve_length(pa)) / curve_length(pa));
    }
    MESSAGE("shape fit: root lift kept within " << root_off * 1e6f << " um, lengths within " << len_err * 100.0f << " %, "
                                       << rep.centres << " centres");
    CHECK(root_off < 1e-4f);
    CHECK(len_err < 1e-4f);
    // The hair is wider where the head is wider.
    float xa = 0.0f, xb = 0.0f;
    for (std::size_t i = 0; i < a.guides.size(); ++i) xa = std::max(xa, a.guides[i].root.x), xb = std::max(xb, b.guides[i].root.x);
    CHECK(xb > xa * 1.1f);
    // Strands follow at rest: drawn strands start on the guides' new scalp.
    StrandBuffer buf;
    deform_strands(b, guide_points(b), {}, buf);
    REQUIRE(buf.strands == b.strands.size());
    CHECK(to_surface(other, {buf.points[0].x, buf.points[0].y, buf.points[0].z}) < to_surface(head, b.authored.points.empty() ? Vec3{} : a.authored.points[0]) + 1e-4f);
}

TEST_CASE("groom fit: heads of different topology fit through landmarks (ADR-2305)") {
    const Groom g = scalp_groom();
    const Surface head = make_head_surface(0.11f, 32);
    const Surface big = make_head_surface(0.13f, 20); // a different mesh and a bigger head
    std::vector<Vec3> src, dst;
    for (int x = -1; x <= 1; ++x)
        for (int y = -1; y <= 1; ++y)
            for (int z = -1; z <= 1; ++z) {
                if (x == 0 && y == 0 && z == 0) continue;
                const Vec3 d = math::normalize(Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
                src.push_back(d * 0.11f), dst.push_back(d * 0.13f);
            }
    FitOptions o;
    o.source_landmarks = src;
    o.target_landmarks = dst;
    FitReport rep;
    auto fitted = fit_groom(g, head, big, o, &rep);
    REQUIRE(fitted.ok());
    CHECK_FALSE(rep.same_topology);
    CHECK(rep.centres == 26);
    MESSAGE("landmark fit: deformed roots were within " << rep.max_root_offset * 1e3f << " mm of the target before snapping");
    float off = 0.0f;
    for (std::size_t i = 0; i < fitted->layers[0].guides.size(); i += 5) off = std::max(off, to_surface(big, fitted->layers[0].guides[i].root));
    MESSAGE("landmark fit: roots within " << off * 1e6f << " um of the target");
    CHECK(off < 1e-4f);
    CHECK(rep.max_root_offset < 0.005f);

    FitOptions none;
    CHECK_FALSE(fit_groom(g, head, big, none).ok()); // different topology, no landmarks
    std::vector<Vec3> flat{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}, {0.5f, 0.5f, 0}};
    FitOptions planar;
    planar.source_landmarks = flat;
    planar.target_landmarks = flat;
    CHECK_FALSE(fit_groom(g, head, big, planar).ok()); // all on one plane: no affine part
}

TEST_CASE("groom fit: the space map is exact at its centres and affine maps are reproduced (ADR-2305)") {
    std::vector<Vec3> from, to;
    for (int i = 0; i < 60; ++i) {
        const Vec3 p{std::sin(i * 1.3f), std::cos(i * 0.7f), std::sin(i * 2.1f + 0.4f)};
        from.push_back(p);
        to.push_back({2.0f * p.x + 0.1f * p.y + 1.0f, -p.y + 0.5f, 0.5f * p.z - 0.2f * p.x});
    }
    auto f = SpaceFit::fit(from, to, 64, 0.0f);
    REQUIRE(f.ok());
    CHECK(f->max_error() < 1e-4f);
    const Vec3 q{0.3f, -0.2f, 0.9f};
    const Vec3 want{2.0f * q.x + 0.1f * q.y + 1.0f, -q.y + 0.5f, 0.5f * q.z - 0.2f * q.x};
    CHECK(math::length(f->apply(q) - want) < 1e-3f);
    Vec3 dx, dy, dz;
    f->jacobian(q, dx, dy, dz);
    CHECK(dx.x == doctest::Approx(2.0f).epsilon(1e-3));
    CHECK(dy.y == doctest::Approx(-1.0f).epsilon(1e-3));
}

TEST_CASE("groom component: a groom fitted from its source head keeps its lift on a reshaped head (ADR-2306)") {
    const Groom g = scalp_groom();
    const Surface source = make_head_surface(0.11f);
    Surface target = source;
    for (Vec3& p : target.positions) p = {p.x * 1.18f, p.y * 0.94f, p.z * 1.06f};
    target.normals.clear();
    // How far each guide's tip stands off its head, on the source and after binding.
    const auto lifts = [](const Groom& gr, const Surface& s) {
        std::vector<float> out;
        for (const Guide& gd : gr.layers[0].guides) out.push_back(to_surface(s, gd.points.back()));
        return out;
    };
    const std::vector<float> want = lifts(g, source);
    FitReport rep;
    auto fitted = bind_authored_groom(GroomComponent{}, g, target, source, &rep);
    REQUIRE(fitted.ok());
    CHECK(rep.same_topology);
    auto rooted = bind_authored_groom(GroomComponent{}, g, target);
    REQUIRE(rooted.ok());
    REQUIRE(fitted->layers[0].guides.size() == want.size());
    REQUIRE(rooted->layers[0].guides.size() == want.size());
    const std::vector<float> got = lifts(*fitted, target), plain = lifts(*rooted, target);
    double err_fit = 0, err_plain = 0;
    for (std::size_t i = 0; i < want.size(); ++i) {
        err_fit += std::abs(got[i] - want[i]);
        err_plain += std::abs(plain[i] - want[i]);
    }
    err_fit /= static_cast<double>(want.size());
    err_plain /= static_cast<double>(want.size());
    MESSAGE("mean tip lift error: fitted " << err_fit * 1000.0 << " mm, roots only " << err_plain * 1000.0 << " mm");
    CHECK(err_fit < 0.5 * err_plain);
    CHECK(fitted->layers[0].authored.points.size() == g.layers[0].authored.points.size());
    for (const Guide& gd : fitted->layers[0].guides) CHECK(to_surface(target, gd.points.front()) < 1e-4f);
    // Another topology has no landmarks here: the groom binds by its roots.
    auto other = bind_authored_groom(GroomComponent{}, g, target, make_head_surface(0.11f, 20));
    REQUIRE(other.ok());
    CHECK(other->layers[0].guides.size() == want.size());
}
