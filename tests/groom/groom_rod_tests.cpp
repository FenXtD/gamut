// SPDX-License-Identifier: Apache-2.0
// ADR-1911: XPBD Cosserat rods in physical units, checked against beam theory.
#include "gamut/groom/rods.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/field.hpp"

#include <doctest.h>

#include <chrono>
#include <cstdint>
#include <ostream>
#include <unordered_map>
#include <cmath>
#include <numbers>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr double kTimeScale = 10.0;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr double kTimeScale = 10.0;
#else
constexpr double kTimeScale = 1.0;
#endif
#else
constexpr double kTimeScale = 1.0;
#endif

// One straight guide of `n` points from the origin along `dir`.
Layer straight(float length, std::uint32_t n, Vec3 dir = {1, 0, 0}, Vec3 normal = {0, 1, 0}) {
    Layer l;
    Guide g;
    g.normal = normal;
    for (std::uint32_t j = 0; j < n; ++j) g.points.push_back(dir * (length * float(j) / float(n - 1)));
    g.root = g.points[0];
    l.guides.push_back(g);
    return l;
}

RodSettings stiff_rod() {
    RodSettings s;
    s.thickness = 0.5e-3f; // a 0.5 mm wisp
    s.tip_thickness = 1.0f;
    s.damping = 6.0f;
    s.drag = 0.0f;
    s.bend_damping = 0.0f;
    return s;
}
} // namespace

TEST_CASE("Cosserat rods: a clamped wisp sags as Euler-Bernoulli predicts") {
    const float L = 0.05f;
    RodSettings s = stiff_rod();
    const double expect = rod_cantilever_sag(s, L);
    // The follicle segment is rigid, so the discrete rod converges to the beam at first order in
    // the segment length: the error must shrink as the rod is refined and be under 10% at 40.
    double prev_err = 1e9;
    for (const std::uint32_t n : {11u, 21u, 41u}) {
        RodSim sim;
        sim.reset(straight(L, n), Attachment{});
        for (int i = 0; i < 240; ++i) sim.step(1.0f / 60, Attachment{}, s);
        const double sag = -double(sim.positions().back().y);
        const double err = std::abs(sag / expect - 1.0);
        MESSAGE(n << " points: tip sag " << sag * 1e3 << " mm, beam theory " << expect * 1e3 << " mm, stretch " << sim.stats().max_stretch);
        CHECK(err < prev_err);
        prev_err = err;
        CHECK(sim.stats().max_stretch < 1e-4f);
        CHECK(sim.kinetic_energy() < 1e-12);
        if (n == 41) CHECK(err < 0.10);
    }
}

TEST_CASE("Cosserat rods: stiffness follows the fourth power of thickness") {
    const float L = 0.05f;
    RodSettings thin = stiff_rod(), thick = stiff_rod();
    thin.thickness = 0.4e-3f, thick.thickness = 0.8e-3f;
    RodSim a, b;
    a.reset(straight(L, 21), Attachment{});
    b.reset(straight(L, 21), Attachment{});
    for (int i = 0; i < 240; ++i) a.step(1.0f / 60, Attachment{}, thin), b.step(1.0f / 60, Attachment{}, thick);
    // Weight grows with r^2 and stiffness with r^4: twice as thick sags a quarter as much.
    const double ratio = double(a.positions().back().y) / double(b.positions().back().y);
    MESSAGE("thin / thick sag " << ratio);
    CHECK(ratio > 3.6);
    CHECK(ratio < 4.4);
}

TEST_CASE("Cosserat rods: a short hair stands and a long one hangs") {
    RodSettings s; // one 80 um terminal hair
    s.damping = 4.0f;
    RodSim brow, lock;
    brow.reset(straight(0.01f, 9), Attachment{});
    lock.reset(straight(0.3f, 33), Attachment{});
    for (int i = 0; i < 300; ++i) brow.step(1.0f / 60, Attachment{}, s), lock.step(1.0f / 60, Attachment{}, s);
    const Vec3 bt = brow.positions().back(), lt = lock.positions().back();
    MESSAGE("1 cm tip y " << bt.y * 1e3 << " mm, 30 cm tip x " << lt.x << " y " << lt.y);
    CHECK(std::abs(bt.y) < 0.002f);   // stands within 2 mm
    CHECK(lt.y < -0.2f);              // hangs: most of its length below the root
    CHECK(brow.stats().max_stretch < 2e-3f);
    CHECK(lock.stats().max_stretch < 2e-3f);
}

TEST_CASE("Cosserat rods: the first bending mode rings near its analytic frequency") {
    const float L = 0.05f;
    RodSettings s = stiff_rod();
    s.substeps = 32;
    RodSim sim;
    sim.reset(straight(L, 21), Attachment{});
    for (int i = 0; i < 240; ++i) sim.step(1.0f / 60, Attachment{}, s); // settle bent under gravity
    s.gravity = {0, 0, 0};
    s.damping = 0.0f;
    // XPBD is implicit Euler and damps a 46 Hz mode by e^-1 in about 0.06 s at this step, so the
    // period is read from the first 0.1 s (ADR-1911 records the numerical damping).
    const float dt = 1.0f / 9600.0f;
    float prev = sim.positions().back().y;
    std::vector<float> ups;
    float t = 0;
    for (int i = 0; i < 960; ++i) {
        sim.step(dt, Attachment{}, s);
        t += dt;
        const float y = sim.positions().back().y;
        if (prev < 0 && y >= 0) ups.push_back(t);
        prev = y;
    }
    REQUIRE(ups.size() >= 4);
    const double f = double(ups.size() - 1) / double(ups.back() - ups.front());
    const double r = 0.5 * double(s.thickness);
    const double rhoA = double(s.density) * std::numbers::pi * r * r;
    const double f1 = 1.8751 * 1.8751 / (2 * std::numbers::pi) * std::sqrt(rod_bending_stiffness(s) / (rhoA * std::pow(double(L), 4)));
    MESSAGE("ringing " << f << " Hz, analytic " << f1 << " Hz");
    CHECK(f > 0.85 * f1);
    CHECK(f < 1.15 * f1);
}

TEST_CASE("Cosserat rods: curls are rest shape and survive zero gravity") {
    Layer l;
    Guide g;
    g.normal = {0, 1, 0};
    const int n = 41;
    for (int j = 0; j < n; ++j) {
        const float a = float(j) * 0.35f; // a 5 mm radius helix
        g.points.push_back({0.005f * std::sin(a), 0.004f * float(j) * -0.25f, 0.005f * (1 - std::cos(a))});
    }
    l.guides.push_back(g);
    RodSettings s;
    s.gravity = {0, 0, 0};
    s.damping = 2.0f;
    RodSim sim;
    sim.reset(l, Attachment{});
    // Swing the root and stop: the helix must come back to its rest shape.
    for (int i = 0; i < 60; ++i) sim.step(1.0f / 60, Attachment{{0.02f * std::sin(float(i) * 0.3f), 0, 0}, {}, 1}, s);
    const Attachment rest_at{{0.02f * std::sin(59 * 0.3f), 0, 0}, {}, 1};
    for (int i = 0; i < 400; ++i) sim.step(1.0f / 60, rest_at, s);
    float worst = 0;
    for (int j = 0; j < n; ++j) worst = std::max(worst, math::length(sim.positions()[j] - (rest_at.position + g.points[j])));
    MESSAGE("helix return error " << worst * 1e3 << " mm, bend error " << sim.stats().max_bend_error);
    CHECK(worst < 0.001f);
}

TEST_CASE("Cosserat rods: twisting the root twists the rod's frames") {
    RodSettings s = stiff_rod();
    s.gravity = {0, 0, 0};
    RodSim sim;
    const Layer l = straight(0.05f, 11, {0, -1, 0}, {1, 0, 0});
    sim.reset(l, Attachment{});
    const Attachment twisted{{}, math::Quat::axis_angle({0, 1, 0}, 1.0f), 1};
    for (int i = 0; i < 240; ++i) sim.step(1.0f / 60, twisted, s);
    // A free end carries no torque, so the whole rod turns with the root about its own axis.
    const Vec3 x_tip = sim.frames().back().rotate({1, 0, 0});
    const Vec3 x_root = sim.frames().front().rotate({1, 0, 0});
    MESSAGE("tip frame . root frame " << math::dot(x_tip, x_root));
    CHECK(math::dot(x_tip, x_root) > 0.999f);
    CHECK(math::length(sim.positions().back() - Vec3{0, -0.05f, 0}) < 1e-4f);
}

TEST_CASE("Cosserat rods: collisions, teleports and timing") {
    // 256 guides of 32 points hanging over a head sphere.
    Layer l;
    for (int g = 0; g < 256; ++g) {
        const float a = float(g) * 2.39996f, z = 1.0f - 2.0f * (float(g) + 0.5f) / 512.0f;
        const float rr = std::sqrt(1 - z * z);
        const Vec3 nrm{rr * std::cos(a), z, rr * std::sin(a)};
        Guide gd;
        gd.normal = nrm;
        for (int j = 0; j < 32; ++j) gd.points.push_back(nrm * 0.1f + nrm * (0.2f * float(j) / 31.0f));
        l.guides.push_back(gd);
    }
    RodSettings s;
    s.thickness = 1.5e-3f; // one guide stands for a wisp of about 300 hairs
    RodSim sim;
    sim.reset(l, Attachment{});
    const Sphere head{{0, 0, 0}, 0.1f};
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) sim.step(1.0f / 60, Attachment{}, s, std::span(&head, 1));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 60.0;
    MESSAGE("256 x 32 rod step " << ms << " ms (" << sim.stats().substeps << " substeps), penetration " << sim.stats().max_penetration << ", stretch "
                                 << sim.stats().max_stretch);
    CHECK(sim.stats().max_penetration < 1e-4f);
    CHECK(sim.stats().max_stretch < 5e-3f);
    // Unoptimised builds are about 4x slower (Linux and Windows Debug CI measured 104 ms); the
    // budget there guards against regressions in kind, as in the anatomy budget (ADR-1496).
#ifdef NDEBUG
    constexpr double kDebugScale = 1.0;
#else
    constexpr double kDebugScale = 8.0;
#endif
    CHECK(ms < 25.0 * kTimeScale * kDebugScale);
    sim.step(1.0f / 60, Attachment{{2, 0, 0}, {}, 1}, s, std::span(&head, 1));
    CHECK(sim.stats().reset);
    CHECK(math::length(sim.positions()[0] - (Vec3{2, 0, 0} + l.guides[0].points[0])) < 1e-6f);
}

TEST_CASE("Cosserat rods: sag-free styling makes the groomed pose the exact equilibrium") {
    // A 10 cm, 80 um hair groomed as an arc out and up: far too fine to hold it unaided.
    Layer l;
    Guide g;
    g.normal = {0, 1, 0};
    for (int j = 0; j < 21; ++j) {
        const float a = 1.2f * float(j) / 20.0f;
        g.points.push_back({0.08f * std::sin(a), 0.08f * (1 - std::cos(a)), 0});
    }
    l.guides.push_back(g);
    RodSettings s;
    s.damping = 8.0f;
    const auto drift = [&](const RodSim& sim) {
        float worst = 0;
        for (std::size_t j = 0; j < g.points.size(); ++j) worst = std::max(worst, math::length(sim.positions()[j] - g.points[j]));
        return worst;
    };
    RodSim raw, styled;
    raw.reset(l, Attachment{});
    styled.reset(l, Attachment{});
    CHECK(styled.settle_rest(s) > 0.0f);
    styled.snap(Attachment{});
    for (int i = 0; i < 600; ++i) raw.step(1.0f / 60, Attachment{}, s), styled.step(1.0f / 60, Attachment{}, s);
    MESSAGE("drift without " << drift(raw) * 1e3 << " mm, with sag-free rest " << drift(styled) * 1e3 << " mm");
    CHECK(drift(raw) > 0.02f);
    CHECK(drift(styled) < 1e-5f);
    // Still a rod: swinging the root moves it, and it comes back.
    for (int i = 0; i < 30; ++i) styled.step(1.0f / 60, Attachment{{0.01f * std::sin(float(i) * 0.5f), 0, 0}, {}, 1}, s);
    CHECK(drift(styled) > 1e-3f);
}

TEST_CASE("Cosserat rods: GuideSim runs them as solver Rods on a groom") {
    GroomComponent c;
    c.regions = "scalp";
    const Groom groom = build_component_groom(c);
    REQUIRE(!groom.layers.empty());
    const Layer& layer = groom.layers[0];
    SimSettings s;
    s.solver = Solver::Rods;
    GuideSim sim;
    sim.reset(layer, Attachment{});
    sim.settle_rest(s);
    // The procedural head's own field (ADR-1912); a sphere of the head radius embeds 217 of the
    // 372 roots by up to 11 mm and pulls their segments apart with either solver.
    const DistanceField* field = unit_head_field();
    REQUIRE(field != nullptr);
    sim.set_field(field, Attachment{{}, {}, c.head_radius});
    const std::span<const Sphere> head{};
    for (int i = 0; i < 120; ++i) sim.step(1.0f / 60, Attachment{}, s, head);
    // Sag-free: the styled scalp holds its shape under gravity with real hair stiffness.
    float worst = 0;
    const std::vector<Vec3> rest = guide_points(layer);
    for (std::size_t i = 0; i < rest.size(); ++i) worst = std::max(worst, math::length(sim.positions()[i] - rest[i]));
    MESSAGE("scalp rods: drift from the style " << worst * 1e3 << " mm, stretch " << sim.stats().max_stretch << ", penetration "
                                                << sim.stats().max_penetration);
    CHECK(worst < 0.005f);
    CHECK(sim.stats().max_stretch < 1e-3f);
    CHECK(sim.stats().max_penetration < 1e-3f);
    // A copy steps identically; a head turn moves the hair; a teleport resets.
    GuideSim twin = sim;
    const Attachment turned{{0.05f, 0, 0}, math::Quat::axis_angle({0, 1, 0}, 0.4f), 1};
    const Attachment turned_head{turned.position, turned.rotation, c.head_radius};
    sim.set_field(field, turned_head), twin.set_field(field, turned_head);
    for (int i = 0; i < 10; ++i) sim.step(1.0f / 60, turned, s, head), twin.step(1.0f / 60, turned, s, head);
    float diff = 0, moved = 0;
    for (std::size_t i = 0; i < rest.size(); ++i) {
        diff = std::max(diff, math::length(sim.positions()[i] - twin.positions()[i]));
        moved = std::max(moved, math::length(sim.positions()[i] - rest[i]));
    }
    CHECK(diff == 0.0f);
    CHECK(moved > 0.01f);
    sim.step(1.0f / 60, Attachment{{3, 0, 0}, {}, 1}, s, head);
    CHECK(sim.stats().reset);
}

TEST_CASE("Cosserat rods: hair hanging onto a head distance field stays out of it") {
    const Surface head = make_head_surface(0.1f);
    const DistanceField field = build_distance_field(head);
    // Guides rooted on top of the head, combed sideways so they fall onto it.
    Layer l;
    for (int g = 0; g < 16; ++g) {
        const float a = float(g) * 0.39f;
        const Vec3 root{0.02f * std::cos(a), 0.1f, 0.02f * std::sin(a)};
        Guide gd;
        gd.normal = {0, 1, 0};
        for (int j = 0; j < 16; ++j) gd.points.push_back(root + Vec3{std::cos(a), 0.4f, std::sin(a)} * (0.15f * float(j) / 15.0f));
        l.guides.push_back(gd);
    }
    RodSettings s; // 80 um hair: a 15 cm strand cannot hold itself up (beam sag is metres)
    RodSim sim;
    sim.reset(l, Attachment{});
    const Attachment at{{0.2f, 0, 0}, math::Quat::axis_angle({0, 1, 0}, 0.3f), 1};
    sim.snap(at);
    sim.set_field(&field, at);
    for (int i = 0; i < 180; ++i) sim.step(1.0f / 60, at, s);
    float worst = 0, lowest = 1;
    for (const Vec3 p : sim.positions()) {
        const Vec3 local = at.rotation.conjugate().rotate(p - at.position);
        worst = std::max(worst, -field.sample(local));
        lowest = std::min(lowest, local.y);
    }
    MESSAGE("deepest point inside the head field " << worst * 1e3 << " mm, lowest point y " << lowest);
    CHECK(worst < 1e-4f);
    CHECK(lowest < 0.05f); // the hair fell and draped over the head instead of standing off it
}

namespace {
// Mean number of other points sharing a point's 1 cm cell (roots excluded): how packed the hair is.
double rod_packing(std::span<const Vec3> p, std::uint32_t per) {
    std::unordered_map<std::uint64_t, int> cells;
    const auto key = [](Vec3 v) {
        const auto q = [](float x) { return std::uint64_t(std::int64_t(std::floor(x / 0.01f)) + (1 << 20)) & 0x1FFFFF; };
        return q(v.x) | (q(v.y) << 21) | (q(v.z) << 42);
    };
    for (std::size_t i = 0; i < p.size(); ++i)
        if (i % per) ++cells[key(p[i])];
    double sum = 0, n = 0;
    for (const auto& [k, c] : cells) sum += double(c) * c, n += c;
    return sum / n;
}

struct RodScalp {
    GroomComponent c;
    Groom groom;
    const DistanceField* field;
    RodScalp() {
        c.regions = "scalp";
        groom = build_component_groom(c);
        field = unit_head_field();
    }
    [[nodiscard]] GuideSim make(const SimSettings& s, bool sag_free = true) const {
        GuideSim sim;
        sim.reset(groom.layers[0], Attachment{});
        if (sag_free) sim.settle_rest(s);
        sim.set_field(field, Attachment{{}, {}, c.head_radius});
        return sim;
    }
};
} // namespace

TEST_CASE("Cosserat rods (ADR-1913): hair-hair friction couples rods without adding motion") {
    const RodScalp scalp;
    const Layer& layer = scalp.groom.layers[0];
    std::vector<std::size_t> near(layer.guides.size());
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        float best = 1e30f;
        for (std::size_t k = 0; k < layer.guides.size(); ++k) {
            const float d = math::length(layer.guides[g].root - layer.guides[k].root);
            if (k != g && d < best) best = d, near[g] = k;
        }
    }
    const auto run = [&](float friction) {
        SimSettings s;
        s.solver = Solver::Rods;
        s.hair_friction = friction;
        s.volume = 0;
        s.wind = {5, 0, 0};
        s.wind_turbulence = 1.0f; // per-guide gusts drive neighbours apart
        GuideSim sim = scalp.make(s);
        double rel = 0, speed = 0;
        int count = 0;
        std::vector<Vec3> before;
        for (int i = 0; i < 120; ++i) {
            before.assign(sim.positions().begin(), sim.positions().end());
            sim.step(1.0f / 60, Attachment{}, s);
            if (i < 30) continue;
            const auto p = sim.positions();
            const std::uint32_t per = sim.points_per_guide();
            for (std::uint32_t g = 0; g < sim.guide_count(); ++g) {
                const std::size_t tp = g * per + per - 1, n = near[g] * per + per - 1;
                rel += math::length((p[tp] - before[tp]) - (p[n] - before[n]));
                speed += math::length(p[tp] - before[tp]);
                ++count;
            }
        }
        return std::pair{rel / count * 60.0, speed / count * 60.0};
    };
    const auto [loose_rel, loose_speed] = run(0.0f);
    const auto [held_rel, held_speed] = run(1.0f);
    MESSAGE("rods, gusting 5 m/s wind: neighbour tip relative speed " << loose_rel << " -> " << held_rel << " m/s, tip speed "
                                                                      << loose_speed << " -> " << held_speed << " m/s");
    // Rods at real hair stiffness answer the gusts quasi-statically, so smoothing their velocities
    // changes little (about 1%); it must still only take motion out.
    CHECK(loose_rel > 0.0);
    CHECK(held_rel <= loose_rel);
    CHECK(held_speed <= loose_speed);
}

TEST_CASE("Cosserat rods (ADR-1913): volume keeps rods from packing flat under wind") {
    const RodScalp scalp;
    const auto run = [&](float volume) {
        SimSettings s;
        s.solver = Solver::Rods;
        s.wind = {6, 0, 0};
        s.wind_turbulence = 0;
        s.volume = volume;
        GuideSim sim = scalp.make(s, false); // sagging as well as blown: hair piles up on the head
        const double rest = rod_packing(sim.positions(), sim.points_per_guide());
        float stretch = 0;
        for (int i = 0; i < 240; ++i) {
            sim.step(1.0f / 60, Attachment{}, s);
            stretch = std::max(stretch, sim.stats().max_stretch);
        }
        std::vector<Vec3> before(sim.positions().begin(), sim.positions().end());
        sim.step(1.0f / 60, Attachment{}, s);
        double fastest = 0;
        for (std::size_t i = 0; i < before.size(); ++i) fastest = std::max<double>(fastest, math::length(sim.positions()[i] - before[i]) * 60.0);
        const double packed = rod_packing(sim.positions(), sim.points_per_guide()) / rest;
        MESSAGE("rods, wind 6 m/s, volume " << volume << ": packing x" << packed << ", stretch " << stretch << ", fastest point "
                                           << fastest << " m/s after 4 s");
        CHECK(stretch < 0.05f);
        CHECK(fastest < 0.1);
        return packed;
    };
    const double packed = run(0.0f), held = run(1.0f);
    CHECK(packed > 1.05);                          // the wind packs rods against each other
    // Volume removes a tenth of that or more (15% on the default scalp since its front hairline
    // was raised, ADR-2311; 23% before, when more roots stood on the forehead).
    CHECK(held - 1.0 < (packed - 1.0) * 0.9);
}

TEST_CASE("Cosserat rods (ADR-1913): gusts and eddies reach the rods") {
    const RodScalp scalp;
    const auto run = [&](float turbulence, float eddy) {
        SimSettings s;
        s.solver = Solver::Rods;
        s.wind = {5, 0, 0};
        s.wind_turbulence = turbulence, s.wind_eddy = eddy;
        GuideSim sim = scalp.make(s);
        for (int i = 0; i < 60; ++i) sim.step(1.0f / 60, Attachment{}, s);
        return std::vector<Vec3>(sim.positions().begin(), sim.positions().end());
    };
    const auto steady = run(0, 0), gusty = run(1, 0), eddying = run(0, 0.5f), again = run(0, 0.5f);
    float dg = 0, de = 0, dr = 0;
    for (std::size_t i = 0; i < steady.size(); ++i) {
        dg = std::max(dg, math::length(gusty[i] - steady[i]));
        de = std::max(de, math::length(eddying[i] - steady[i]));
        dr = std::max(dr, math::length(eddying[i] - again[i]));
    }
    MESSAGE("after 1 s: gusts move points up to " << dg * 1e3 << " mm, eddies " << de * 1e3 << " mm from steady wind");
    CHECK(dg > 1e-3f);
    CHECK(de > 1e-3f);
    CHECK(dr == 0.0f); // deterministic
}

namespace {
// Two hanging guides 1 cm apart along x, as in the guide solver's test (ADR-1497): A is tied
// along its whole length (a rigid post), B is free and the wind blows it in -x through A.
Layer rod_strand_and_post() {
    Layer l;
    Guide b;
    b.root = {0.01f, 0, 0}, b.normal = {0, -1, 0};
    for (int j = 0; j < 16; ++j) b.points.push_back(b.root + Vec3{0, -0.01f * float(j), 0});
    l.guides.push_back(b);
    Guide a;
    a.root = {0, 0.05f, 0}, a.normal = {0, -1, 0};
    for (int j = 0; j < 16; ++j) a.points.push_back(a.root + Vec3{0, -0.015f * float(j), 0});
    a.tie = 15;
    l.guides.push_back(a);
    return l;
}
} // namespace

TEST_CASE("Cosserat rods (ADR-1915): a rod blown against another goes around it instead of through it") {
    const Layer layer = rod_strand_and_post();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    for (const float wind : {3.0f, 8.0f}) {
        const auto run = [&](float self) {
            GuideSim sim;
            sim.reset(layer, at);
            SimSettings s;
            s.solver = Solver::Rods;
            s.gravity = {};
            s.wind = {-wind, 0, 0};
            s.wind_turbulence = 0;
            s.hair_friction = 0;
            s.volume = 0;
            s.self_collision = self;
            s.self_radius = 0.003f;
            // Closest approach of B's points to A's axis (A is straight along y at x = z = 0 and
            // spans B's height), and the frame B first rests against A.
            float closest = 1, stretch = 0;
            int rest = -1;
            for (int i = 0; i < 240; ++i) {
                sim.step(1.0f / 60.0f, at, s);
                stretch = std::max(stretch, sim.stats().max_stretch);
                for (std::uint32_t j = 1; j < 16; ++j) {
                    const Vec3 p = sim.positions()[j];
                    closest = std::min(closest, std::sqrt(p.x * p.x + p.z * p.z));
                }
                if (rest < 0 && sim.stats().self_contacts > 0) rest = i;
            }
            float tip_x = sim.positions()[15].x, tip_z = sim.positions()[15].z;
            MESSAGE("rods, wind " << wind << " self " << self << ": closest to A's axis " << closest * 1e3
                                  << " mm, first contact frame " << rest << ", tip at x " << tip_x * 1e3 << " z "
                                  << tip_z * 1e3 << " mm, stretch " << stretch);
            CHECK(stretch < 0.06f);
            return closest;
        };
        CHECK(run(0) < 0.001f);   // without self-collision B passes through A's axis
        CHECK(run(1) > 0.0055f);  // with it B stays two wisp radii (6 mm) from it, sliding around
    }
}

TEST_CASE("Cosserat rods (ADR-1915): a blown scalp keeps its wisps apart and stays deterministic") {
    const RodScalp scalp;
    const auto run = [&](float self, std::vector<Vec3>* out) {
        SimSettings s;
        s.solver = Solver::Rods;
        s.wind = {6, 0, 0};
        s.wind_turbulence = 0;
        s.self_collision = self;
        s.self_radius = 0.003f;
        GuideSim sim = scalp.make(s);
        float stretch = 0, overlap = 0;
        double ms = 0;
        for (int i = 0; i < 240; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            sim.step(1.0f / 60, Attachment{}, s);
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            stretch = std::max(stretch, sim.stats().max_stretch);
            if (i >= 120) overlap = std::max(overlap, sim.stats().self_overlap);
        }
        MESSAGE("rods scalp, self " << self << ": " << sim.stats().self_contacts << " contacts, deepest overlap "
                                    << overlap * 1e3 << " mm, stretch " << stretch << ", penetration "
                                    << sim.stats().max_penetration << ", " << ms / 240 << " ms per step");
        CHECK(stretch < 0.05f);
        CHECK(sim.stats().max_penetration < 1e-3f);
        if (out) out->assign(sim.positions().begin(), sim.positions().end());
        return overlap;
    };
    std::vector<Vec3> a, b;
    run(0, nullptr);
    const float ov = run(1, &a);
    run(1, &b);
    CHECK(a == b);
    CHECK(ov < 0.003f);
}
