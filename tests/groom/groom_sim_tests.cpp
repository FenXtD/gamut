// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom guide simulation (ADR-0368).
#include "gamut/core/jobs.hpp"
#include "gamut/groom/simulation.hpp"

#include <doctest.h>

#include <chrono>
#include <ostream>
#include <unordered_map>
#include <cmath>
#include <cstring>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;

// Sanitizer builds run this code 10-40x slower (TSan instruments every load and store), so
// the timing budget scales with them instead of being skipped.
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

Surface head(float r = 0.1f) {
    Surface s;
    const int rings = 32, sectors = 48;
    for (int i = 0; i <= rings; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (int j = 0; j <= sectors; ++j) {
            const float ph = 2 * kPi * static_cast<float>(j) / static_cast<float>(sectors);
            const Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            s.positions.push_back(n * r);
            s.normals.push_back(n);
            s.mask.push_back(n.y > 0.2f ? 1.0f : 0.0f);
        }
    }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sectors + 1) + j),
                       b = a + static_cast<std::uint32_t>(sectors + 1);
            s.indices.insert(s.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    return s;
}

Layer scalp_layer(float length = 0.15f) {
    Style st = region_style(Region::Scalp);
    st.length = length;
    auto l = grow_layer(head(), Region::Scalp, st, 7);
    REQUIRE(l.ok());
    return std::move(*l);
}

float dist(Vec3 a, Vec3 b) { return std::sqrt(math::dot(a - b, a - b)); }

float max_from_rest(const GuideSim& sim, const Layer& layer, const Attachment& at) {
    float d = 0;
    const auto p = sim.positions();
    const std::uint32_t per = sim.points_per_guide();
    for (std::size_t g = 0; g < layer.guides.size(); ++g)
        for (std::uint32_t j = 0; j < per; ++j)
            d = std::max(d,
                         dist(p[g * per + j], at.position + at.rotation.rotate(layer.guides[g].points[j] * at.scale)));
    return d;
}

Vec3 mean_tip(const GuideSim& sim) {
    Vec3 m{};
    const auto p = sim.positions();
    const std::uint32_t per = sim.points_per_guide();
    for (std::uint32_t g = 0; g < sim.guide_count(); ++g)
        m = m + p[g * per + per - 1];
    return m * (1.0f / static_cast<float>(sim.guide_count()));
}

const Sphere kHead{{0, 1.6f, 0}, 0.1f};

} // namespace

TEST_CASE("groom sim: without forces the rest pose is an equilibrium") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    s.gravity = {};
    for (int i = 0; i < 120; ++i)
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    CHECK(max_from_rest(sim, layer, at) < 1e-4f);
    CHECK(sim.stats().max_stretch < 1e-3f);
}

TEST_CASE("groom sim: gravity settles, strands keep their length and stay out of the head") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    s.global_stiffness = 0;
    s.local_stiffness = 0.05f;
    const Vec3 before = mean_tip(sim);
    for (int i = 0; i < 240; ++i)
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    const Vec3 after = mean_tip(sim);
    CHECK(after.y < before.y - 0.01f);
    CHECK(sim.stats().max_stretch < 0.03f);
    CHECK(sim.stats().max_penetration < 0.001f);
    for (Vec3 p : sim.positions()) {
        CHECK(std::isfinite(p.x));
        if (!std::isfinite(p.x)) break;
    }
}

TEST_CASE("groom sim: roots follow the attachment exactly") {
    const Layer layer = scalp_layer();
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    for (int i = 0; i < 60; ++i) {
        at.position = {0.2f * std::sin(i * 0.1f), 1.6f, 0};
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.8f * std::sin(i * 0.07f));
        sim.step(1.0f / 60.0f, at, s);
    }
    const auto p = sim.positions();
    float worst = 0;
    for (std::size_t g = 0; g < layer.guides.size(); ++g)
        worst = std::max(worst,
                         dist(p[g * sim.points_per_guide()], at.position + at.rotation.rotate(layer.guides[g].root)));
    CHECK(worst < 1e-5f);
}

TEST_CASE("groom sim: a head turn makes the hair lag, then it recovers") {
    const Layer layer = scalp_layer();
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    s.gravity = {};
    float peak = 0;
    for (int i = 0; i < 15; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, 1.2f * static_cast<float>(i + 1) / 15.0f);
        sim.step(1.0f / 60.0f, at, s);
        peak = std::max(peak, max_from_rest(sim, layer, at));
    }
    CHECK(peak > 0.005f); // inertia: tips trail the turn
    for (int i = 0; i < 300; ++i)
        sim.step(1.0f / 60.0f, at, s);
    CHECK(max_from_rest(sim, layer, at) < peak * 0.2f);
}

TEST_CASE("groom sim: wind blows the tips downwind") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim calm, windy;
    calm.reset(layer, at);
    windy.reset(layer, at);
    SimSettings s;
    SimSettings w = s;
    w.wind = {6.0f, 0, 0};
    for (int i = 0; i < 180; ++i) {
        calm.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
        windy.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
    }
    CHECK(mean_tip(windy).x > mean_tip(calm).x + 0.01f);
}

TEST_CASE("groom sim: long hair rests on a shoulder capsule") {
    const Layer layer = scalp_layer(0.35f);
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    const Capsule shoulders{{-0.25f, 1.42f, 0}, {0.25f, 1.42f, 0}, 0.06f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    s.global_stiffness = 0;
    s.local_stiffness = 0.05f;
    for (int i = 0; i < 300; ++i)
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1), std::span(&shoulders, 1));
    MESSAGE("shoulder drape: penetration " << sim.stats().max_penetration << " stretch " << sim.stats().max_stretch);
    CHECK(sim.stats().max_penetration < 0.002f);
    // Contact and length are alternated until both hold, so a drape stretches well under 1 %.
    CHECK(sim.stats().max_stretch < 0.02f);
}

TEST_CASE("groom sim: teleport and kinematic snap to rest") {
    const Layer layer = scalp_layer();
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    for (int i = 0; i < 30; ++i)
        sim.step(1.0f / 60.0f, at, s);
    at.position = {10, 1.6f, 0};
    sim.step(1.0f / 60.0f, at, s);
    CHECK(sim.stats().reset);
    CHECK(max_from_rest(sim, layer, at) < 1e-5f);
    s.kinematic = true;
    at.rotation = Quat::axis_angle({0, 1, 0}, 0.4f);
    at.position = {10.1f, 1.6f, 0};
    sim.step(1.0f / 60.0f, at, s);
    CHECK(max_from_rest(sim, layer, at) < 1e-5f);
}

TEST_CASE("groom sim: kinematic steps ease into the rest pose (ADR-0997)") {
    const Layer layer = scalp_layer(0.3f);
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    for (int i = 0; i < 40; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.8f * std::sin(static_cast<float>(i) * 0.25f));
        sim.step(1.0f / 60.0f, at, s);
    }
    const float swung = max_from_rest(sim, layer, at);
    MESSAGE("offset from rest when switching " << swung * 1000 << " mm");
    REQUIRE(swung > 0.005f);
    // The first kinematic frame keeps exp(-dt / rest_blend) of the offset: no pop.
    s.kinematic = true;
    sim.step(1.0f / 60.0f, at, s);
    const float first = max_from_rest(sim, layer, at);
    CHECK(first > swung * 0.85f);
    CHECK(first < swung * 0.95f);
    // It follows a moving head while it settles, and is at rest within a second.
    for (int i = 0; i < 60; ++i) {
        at.position = at.position + Vec3{0.01f, 0, 0};
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.05f * static_cast<float>(i));
        sim.step(1.0f / 60.0f, at, s);
        if (i == 0) CHECK(max_from_rest(sim, layer, at) < first); // turning, still shrinking
    }
    CHECK(max_from_rest(sim, layer, at) < swung * 0.002f + 1e-5f);
    // rest_blend 0 snaps.
    s.kinematic = false;
    for (int i = 0; i < 20; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.8f * std::sin(static_cast<float>(i) * 0.25f));
        sim.step(1.0f / 60.0f, at, s);
    }
    s.kinematic = true;
    s.rest_blend = 0;
    sim.step(1.0f / 60.0f, at, s);
    CHECK(max_from_rest(sim, layer, at) < 1e-5f);
}

TEST_CASE("groom sim: violent motion and hitches stay bounded") {
    const Layer layer = scalp_layer(0.3f);
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    for (int i = 0; i < 200; ++i) {
        at.rotation = Quat::axis_angle({0.3f, 1, 0.2f}, static_cast<float>(i) * 0.35f);
        at.position = {0.3f * std::sin(i * 0.9f), 1.6f + 0.2f * std::cos(i * 1.3f), 0};
        sim.step(i % 37 == 0 ? 0.5f : 1.0f / 60.0f, at, s);
    }
    bool finite = true;
    float far = 0;
    for (Vec3 p : sim.positions()) {
        finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        far = std::max(far, dist(p, at.position));
    }
    CHECK(finite);
    CHECK(far < 0.3f + 0.1f + 0.02f); // never longer than strand + head radius
    CHECK(sim.stats().max_stretch < 0.1f);
}

TEST_CASE("groom sim: deterministic, and parallel equals serial") {
    const Layer layer = scalp_layer();
    jobs::JobSystem jobs(2);
    GuideSim a, b;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    a.reset(layer, at);
    b.reset(layer, at);
    SimSettings s;
    s.wind = {2, 0, 1};
    for (int i = 0; i < 90; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.5f * std::sin(i * 0.1f));
        a.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
        b.step(1.0f / 60.0f, at, s, std::span(&kHead, 1), {}, &jobs);
    }
    REQUIRE(a.positions().size() == b.positions().size());
    float d = 0;
    for (std::size_t i = 0; i < a.positions().size(); ++i)
        d = std::max(d, dist(a.positions()[i], b.positions()[i]));
    CHECK(d == 0.0f);
}

TEST_CASE("groom sim: simulated guides drive the render strands") {
    const Layer layer = scalp_layer();
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    for (int i = 0; i < 60; ++i)
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    StrandBuffer out;
    deform_strands(layer, sim.positions(), {}, out);
    REQUIRE(out.strands == layer.strands.size());
    // Roots stay on the head, everything stays finite.
    float worst = 0;
    for (std::uint32_t i = 0; i < out.strands; ++i) {
        const auto& p = out.points[i * out.points_per_strand];
        worst = std::max(worst, std::abs(dist({p.x, p.y, p.z}, kHead.centre) - kHead.radius));
    }
    CHECK(worst < 0.004f);
}

TEST_CASE("groom sim: a full scalp steps within budget") {
    const Layer layer = scalp_layer();
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, 0.5f * std::sin(i * 0.1f));
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 60.0;
    MESSAGE("guide sim " << sim.guide_count() << " guides x " << sim.points_per_guide() << " points: " << ms
                         << " ms/frame");
    CHECK(ms < 20.0 * kTimeScale);
}

// --- ADR-0981: follow (velocity shock propagation), hair-hair grid, sag-free styling -------------

namespace {
float turn_peak(float follow, float speed_rad_per_s, float grid = 1.0f) {
    const Layer layer = scalp_layer(0.25f);
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    s.gravity = {};
    s.follow = follow;
    s.hair_friction *= grid;
    float peak = 0;
    for (int i = 0; i < 20; ++i) {
        at.rotation = Quat::axis_angle({0, 1, 0}, speed_rad_per_s * static_cast<float>(i + 1) / 60.0f);
        sim.step(1.0f / 60.0f, at, s);
        peak = std::max(peak, max_from_rest(sim, layer, at));
    }
    return peak;
}
} // namespace

TEST_CASE("groom sim: follow carries the head motion, from full inertia to glued") {
    const float free = turn_peak(0.0f, 4.0f), part = turn_peak(0.5f, 4.0f), glued = turn_peak(1.0f, 4.0f);
    MESSAGE("turn lag at 4 rad/s: follow 0 " << free << " m, 0.5 " << part << " m, 1 " << glued << " m");
    CHECK(part < free * 0.9f);
    CHECK(glued < 1e-3f);
    // A violent turn ramps the follow up, so the lag does not grow with the speed.
    const float slow = turn_peak(0.25f, 4.0f), whip = turn_peak(0.25f, 40.0f);
    MESSAGE("turn lag follow 0.25: 4 rad/s " << slow << " m, 40 rad/s " << whip << " m");
    CHECK(whip < 0.05f);
}

TEST_CASE("groom sim: follow keeps a dash from stretching the groom") {
    const Layer layer = scalp_layer(0.3f);
    for (const float follow : {0.0f, 0.25f}) {
        GuideSim sim;
        Attachment at{{0, 1.6f, 0}, {}, 1.0f};
        sim.reset(layer, at);
        SimSettings s;
        s.follow = follow;
        s.max_speed = 100.0f;
        float stretch = 0;
        for (int i = 0; i < 30; ++i) {
            at.position.x += 0.12f; // 7.2 m/s, below the teleport distance per frame
            sim.step(1.0f / 60.0f, at, s);
            stretch = std::max(stretch, sim.stats().max_stretch);
        }
        MESSAGE("dash at 7.2 m/s, follow " << follow << ": stretch " << stretch);
        CHECK(stretch < 0.1f);
    }
}

TEST_CASE("groom sim: the hair grid smooths velocities between neighbouring guides") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    // Nearest neighbour of every guide by root.
    std::vector<std::size_t> near(layer.guides.size(), 0);
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        float best = 1e30f;
        for (std::size_t k = 0; k < layer.guides.size(); ++k) {
            const float d = dist(layer.guides[g].root, layer.guides[k].root);
            if (k != g && d < best) best = d, near[g] = k;
        }
    }
    struct Out {
        float relative, speed;
    };
    auto run = [&](float friction) {
        GuideSim sim;
        sim.reset(layer, at);
        SimSettings s;
        s.wind = {5, 0, 0};
        s.wind_turbulence = 1.0f;
        s.hair_friction = friction;
        std::vector<Vec3> before;
        double rel = 0, speed = 0;
        int count = 0;
        for (int i = 0; i < 120; ++i) {
            before.assign(sim.positions().begin(), sim.positions().end());
            sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
            if (i < 60) continue;
            const auto p = sim.positions();
            const std::uint32_t per = sim.points_per_guide();
            for (std::uint32_t g = 0; g < sim.guide_count(); ++g) {
                const std::size_t t = g * per + per - 1, n = near[g] * per + per - 1;
                rel += dist(p[t] - before[t], p[n] - before[n]);
                speed += dist(p[t], before[t]);
                ++count;
            }
        }
        return Out{static_cast<float>(rel / count * 60.0), static_cast<float>(speed / count * 60.0)};
    };
    for (float f : {0.0f, 0.1f, 0.3f, 0.6f, 1.0f}) {
        const Out o = run(f);
        MESSAGE("friction " << f << ": neighbour tip relative speed " << o.relative << " m/s, tip speed " << o.speed
                            << " m/s, ratio " << o.relative / o.speed);
    }
    // Coupled hair moves as a mass: neighbours differ less, absolutely and relative to how fast the
    // tips move, and the coupling only takes energy out. Before ADR-1111 friction 1 sped the tips
    // up from 0.04 to 0.3 m/s (the smoothing fed the length corrections back), which is what made
    // the earlier ratio check pass; here the per-guide gusts keep driving neighbours apart every
    // substep, so a 1/60 s smoothing narrows the gap by about a fifth, not by half.
    const Out loose = run(0.0f), coherent = run(0.6f), full = run(1.0f);
    CHECK(coherent.relative < loose.relative * 0.9f);
    CHECK(full.relative < loose.relative * 0.8f);
    CHECK(coherent.relative / coherent.speed < loose.relative / loose.speed);
    CHECK(full.relative / full.speed < loose.relative / loose.speed * 0.97f);
    CHECK(coherent.speed <= loose.speed * 1.02f);
    CHECK(full.speed <= loose.speed * 1.02f);
}

TEST_CASE("groom sim: sag-free styling holds the authored shape under gravity") {
    const Layer layer = scalp_layer(0.25f);
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    SimSettings s;
    GuideSim plain, styled;
    plain.reset(layer, at);
    styled.reset(layer, at);
    const float left = styled.settle_rest(s);
    // The authored pose is the start state, and the solve leaves the sim where it was.
    CHECK(max_from_rest(styled, layer, at) < 1e-5f);
    for (int i = 0; i < 240; ++i) {
        plain.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
        styled.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    }
    const float sag = max_from_rest(plain, layer, at), kept = max_from_rest(styled, layer, at);
    MESSAGE("sag after 4 s: plain " << sag << " m, sag-free " << kept << " m (solve residual " << left << " m)");
    CHECK(kept < sag * 0.35f);
    // Still dynamic: a head turn swings the styled hair.
    Attachment turned = at;
    float peak = 0;
    for (int i = 0; i < 15; ++i) {
        turned.rotation = Quat::axis_angle({0, 1, 0}, 0.06f * static_cast<float>(i + 1));
        styled.step(1.0f / 60.0f, turned, s, std::span(&kHead, 1));
        peak = std::max(peak, max_from_rest(styled, layer, turned));
    }
    CHECK(peak > kept + 0.002f);
}
TEST_CASE("groom sim: hair friction comes to rest after a head turn") {
    const Layer layer = scalp_layer();
    GuideSim sim;
    Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    sim.reset(layer, at);
    SimSettings s;
    s.hair_friction = 0.3f;
    std::vector<Vec3> before;
    for (int i = 0; i < 240; ++i) {
        if (i < 15) at.rotation = Quat::axis_angle({0, 1, 0}, 0.08f * static_cast<float>(i + 1));
        before.assign(sim.positions().begin(), sim.positions().end());
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    }
    float fastest = 0;
    for (std::size_t k = 0; k < before.size(); ++k)
        fastest = std::max(fastest, dist(sim.positions()[k], before[k]) * 60.0f);
    CHECK(fastest < 0.01f);
}

TEST_CASE("groom sim: the motion does not depend on the frame rate (ADR-1000)") {
    // One second of a head turn in wind against the head, stepped at 30 to 240 frames per second:
    // the tips trace the same path at every rate, sampled at the times every rate reaches (k / 6 s).
    // With 2 substeps per frame (before ADR-1000) 30 and 144 fps tips were on average 89 and 60 mm
    // off the 60 fps path (turn ending at 0.3 s); fixed substeps bring every rate within 0.1 mm.
    const Layer layer = scalp_layer(0.25f);
    SimSettings s;
    s.wind = {3.0f, 0, 0};
    s.wind_turbulence = 0.0f;
    const std::uint32_t per = static_cast<std::uint32_t>(layer.guides[0].points.size());
    const auto run = [&](int fps, int& substeps) {
        GuideSim sim;
        Attachment at{{0, 1.6f, 0}, {}, 1.0f};
        sim.reset(layer, at);
        std::vector<std::vector<Vec3>> samples;
        const int every = fps / 6;
        for (int i = 1; i <= fps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(fps);
            at.rotation =
                Quat::axis_angle({0, 1, 0}, 1.2f * std::min(t * 3.0f, 1.0f)); // turn ends on a frame at every rate
            sim.step(1.0f / static_cast<float>(fps), at, s, std::span(&kHead, 1));
            substeps = static_cast<int>(sim.substeps_run());
            if (i % every == 0) {
                const auto p = sim.positions();
                samples.emplace_back(p.begin(), p.end());
                // Roots sit exactly on the head whatever is left over between substeps.
                CHECK(dist(p[0], at.position + at.rotation.rotate(layer.guides[0].points[0])) < 1e-5f);
            }
        }
        return samples;
    };
    int total = 0;
    const auto ref = run(60, total);
    CHECK(total == 120); // two substeps per 1/60 s
    float travel = 0;
    for (std::size_t k = 0; k < ref.size(); ++k)
        for (std::size_t g = 0; g < layer.guides.size(); ++g)
            travel += dist(ref[k][g * per + per - 1], ref[0][g * per + per - 1]);
    travel /= static_cast<float>(ref.size() * layer.guides.size());
    for (int fps : {30, 48, 90, 144, 240}) {
        CAPTURE(fps);
        const auto got = run(fps, total);
        REQUIRE(got.size() == ref.size());
        CHECK(std::abs(total - 120) <= 1); // the same substeps a second, whatever the rate
        float worst = 0, mean = 0;
        for (std::size_t k = 0; k < ref.size(); ++k)
            for (std::size_t g = 0; g < layer.guides.size(); ++g) {
                const std::size_t i = g * per + per - 1;
                const float d = dist(got[k][i], ref[k][i]);
                worst = std::max(worst, d);
                mean += d;
            }
        mean /= static_cast<float>(ref.size() * layer.guides.size());
        MESSAGE(fps << " fps vs 60: tip error mean " << mean * 1000.0f << " mm, worst " << worst * 1000.0f
                    << " mm, tips travel " << travel * 1000.0f << " mm");
        CHECK(mean < 0.5e-3f);
        CHECK(worst < 0.02f);
    }
}

TEST_CASE(
    "groom sim: wind eddies (ADR-1126) are divergence-free, coherent, carried by the wind, and ripple the groom") {
    SimSettings s;
    s.wind = {4, 0, 1};
    CHECK(dist(wind_at(s, {0.3f, 1.2f, -0.4f}, 2.0f), s.wind) == 0.0f); // off by default
    s.wind_eddy = 0.4f;
    s.wind_eddy_scale = 0.35f;
    const float speed = std::sqrt(math::dot(s.wind, s.wind));
    std::uint32_t h = 12345;
    const auto rnd = [&] {
        h = h * 1664525u + 1013904223u;
        return static_cast<float>(h >> 8) / 16777216.0f;
    };
    double var = 0, div = 0, grad = 0, near = 0, far = 0, carried = 0, still = 0;
    const int n = 2000;
    const float e = 1e-3f, dt = 0.02f;
    for (int i = 0; i < n; ++i) {
        const Vec3 x{rnd() * 2 - 1, rnd() * 2 + 0.5f, rnd() * 2 - 1};
        const float t = rnd() * 10;
        const Vec3 v = wind_at(s, x, t) - s.wind;
        var += math::dot(v, v);
        const auto d = [&](Vec3 ax) { return (wind_at(s, x + ax * e, t) - wind_at(s, x - ax * e, t)) * (0.5f / e); };
        const Vec3 gx = d({1, 0, 0}), gy = d({0, 1, 0}), gz = d({0, 0, 1});
        div += std::abs(gx.x + gy.y + gz.z);
        grad += std::sqrt(math::dot(gx, gx) + math::dot(gy, gy) + math::dot(gz, gz));
        near += dist(wind_at(s, x + Vec3{0.01f, 0, 0}, t), wind_at(s, x, t));
        far += dist(wind_at(s, x + Vec3{0.7f, 0.4f, 0.9f}, t), wind_at(s, x, t));
        carried += dist(wind_at(s, x + s.wind * dt, t + dt), wind_at(s, x, t));
        still += dist(wind_at(s, x, t + dt), wind_at(s, x, t));
    }
    const double rms = std::sqrt(var / n);
    MESSAGE("eddy rms " << rms << " m/s (want " << s.wind_eddy * speed << "), |div| / |grad| " << div / grad
                        << ", 1 cm " << near / n << ", 1.2 m " << far / n << ", carried " << carried / n
                        << " vs fixed point " << still / n);
    CHECK(rms == doctest::Approx(s.wind_eddy * speed).epsilon(0.15));
    CHECK(div / grad < 1e-2);
    CHECK(near < 0.4 * far); // Kolmogorov: about (1 cm / 1.2 m)^(1/3) = 0.2
    CHECK(carried < 0.5 * still);

    // In the simulation, guides at different places get different wind: their tips spread apart,
    // while neighbours still move together.
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    const auto spread = [&](float eddy) {
        GuideSim sim;
        sim.reset(layer, at);
        SimSettings w;
        w.wind = {5, 0, 0};
        w.wind_turbulence = 0;
        w.wind_eddy = eddy;
        std::vector<Vec3> rest(sim.positions().begin(), sim.positions().end()), before;
        double dev = 0;
        int count = 0;
        float stretch = 0;
        for (int i = 0; i < 120; ++i) {
            before.assign(sim.positions().begin(), sim.positions().end());
            sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
            stretch = std::max(stretch, sim.stats().max_stretch);
            if (i < 60) continue;
            // Spread of the tips' motion this frame about the groom's mean motion.
            const auto p = sim.positions();
            const std::uint32_t per = sim.points_per_guide();
            Vec3 mean{};
            for (std::uint32_t g = 0; g < sim.guide_count(); ++g)
                mean = mean + (p[g * per + per - 1] - before[g * per + per - 1]);
            mean = mean * (1.0f / static_cast<float>(sim.guide_count()));
            for (std::uint32_t g = 0; g < sim.guide_count(); ++g) {
                const Vec3 m = p[g * per + per - 1] - before[g * per + per - 1] - mean;
                REQUIRE(std::isfinite(m.x));
                dev += std::sqrt(math::dot(m, m));
                ++count;
            }
        }
        MESSAGE("eddy " << eddy << ": tip motion spread " << dev / count * 60 << " m/s, stretch " << stretch);
        CHECK(stretch < 0.05f);
        return dev / count;
    };
    const double calm = spread(0), rippled = spread(0.5f);
    CHECK(rippled > 1.5 * calm);
}

namespace {
// Mean number of points sharing a point's 1 cm cell: how packed the hair is.
double packing(std::span<const Vec3> p, std::uint32_t per) {
    std::unordered_map<std::uint64_t, int> cells;
    const auto key = [](Vec3 v) {
        const auto q = [](float x) {
            return std::uint64_t(std::int64_t(std::floor(x / 0.01f)) + (1 << 20)) & 0x1FFFFF;
        };
        return q(v.x) | (q(v.y) << 21) | (q(v.z) << 42);
    };
    for (std::size_t i = 0; i < p.size(); ++i)
        if (i % per) ++cells[key(p[i])];
    double sum = 0, n = 0;
    for (const auto& [k, c] : cells)
        sum += double(c) * c, n += c;
    return sum / n;
}
} // namespace

TEST_CASE("groom sim (ADR-1129): volume preservation keeps hair from packing flat under wind") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    const auto run = [&](float volume, bool windy) {
        GuideSim sim;
        sim.reset(layer, at);
        SimSettings w;
        if (windy) w.wind = {6, 0, 0};
        w.wind_turbulence = 0;
        w.volume = volume;
        const double rest = packing(sim.positions(), sim.points_per_guide());
        float stretch = 0;
        double still = 0;
        std::vector<Vec3> start(sim.positions().begin(), sim.positions().end());
        for (int i = 0; i < 180; ++i) {
            sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
            stretch = std::max(stretch, sim.stats().max_stretch);
        }
        for (std::size_t i = 0; i < start.size(); ++i)
            still = std::max<double>(still, dist(start[i], sim.positions()[i]));
        // Settled: no jitter, no energy pumped in (ADR-0991's pressure solve flung tips out).
        std::vector<Vec3> before(sim.positions().begin(), sim.positions().end());
        for (int i = 0; i < 300; ++i)
            sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
        before.assign(sim.positions().begin(), sim.positions().end());
        sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
        double speed = 0, rms = 0;
        std::size_t worst = 0, fast = 0;
        for (std::size_t i = 0; i < before.size(); ++i) {
            const double v = dist(before[i], sim.positions()[i]) * 60.0;
            rms += v * v;
            fast += v > 0.05;
            if (v > speed) speed = v, worst = i;
        }
        rms = std::sqrt(rms / double(before.size()));
        MESSAGE("  after 5 s more: fastest point " << speed << " m/s (point " << worst % sim.points_per_guide()
                                                   << "), rms " << rms << ", " << fast << " of " << before.size()
                                                   << " over 5 cm/s");
        CHECK(speed < (windy ? 0.1 : 0.05));
        CHECK(rms < 0.003);
        const double packed = packing(sim.positions(), sim.points_per_guide()) / rest;
        MESSAGE("volume " << volume << " " << (windy ? " windy" : " calm") << ": packing x" << packed << ", stretch "
                          << stretch << ", moved " << still * 1000 << " mm");
        CHECK(stretch < 0.05f);
        return std::pair{packed, still};
    };
    // Sagging under gravity alone packs the hair a little; volume removes about half of that.
    const auto calm0 = run(0, false), calm1 = run(1.0f, false);
    CHECK(calm1.first - 1.0 < 0.6 * (calm0.first - 1.0));
    CHECK(calm1.second < calm0.second + 0.002);
    const auto off = run(0, true), on = run(1.0f, true);
    CHECK(off.first > 1.2);                          // the wind packs the hair against itself
    CHECK(on.first < 1.0 + 0.6 * (off.first - 1.0)); // volume removes a good part of that
}

// --- ADR-1497: guide self-collision --------------------------------------------------------------

TEST_CASE("groom sim (ADR-1497): self-collision leaves the styled pose at rest") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings s;
    s.gravity = {};
    s.self_collision = 1.0f;
    s.self_radius = 0.004f;
    for (int i = 0; i < 120; ++i)
        sim.step(1.0f / 60.0f, at, s, std::span(&kHead, 1));
    CHECK(max_from_rest(sim, layer, at) < 1e-4f);
    CHECK(sim.stats().max_stretch < 1e-3f);
    CHECK(sim.stats().self_contacts == 0);
}

namespace {
// Two hanging guides 1 cm apart along x: A is tied along its whole length (a rigid post, taller
// and longer than B), B is free and the wind blows it in -x, straight through A unless the wisps
// collide.
Layer strand_and_post() {
    Layer l;
    Guide b;
    b.root = {0.01f, 0, 0}, b.normal = {0, -1, 0};
    for (int j = 0; j < 16; ++j)
        b.points.push_back(b.root + Vec3{0, -0.01f * static_cast<float>(j), 0});
    l.guides.push_back(b);
    Guide a;
    a.root = {0, 0.05f, 0}, a.normal = {0, -1, 0};
    for (int j = 0; j < 16; ++j)
        a.points.push_back(a.root + Vec3{0, -0.015f * static_cast<float>(j), 0});
    a.tie = 15;
    l.guides.push_back(a);
    return l;
}
} // namespace

TEST_CASE("groom sim (ADR-1497): a strand blown against another rests on it instead of passing through") {
    const Layer layer = strand_and_post();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    for (const float wind : {3.0f, 8.0f}) {
        const auto run = [&](float self) {
            GuideSim sim;
            sim.reset(layer, at);
            SimSettings s;
            s.gravity = {};
            s.wind = {-wind, 0, 0};
            s.wind_turbulence = 0;
            s.hair_friction = 0;
            s.volume = 0;
            s.self_collision = self;
            s.self_radius = 0.003f;
            float lowest = 1, stretch = 0;
            int crossed = 0;
            for (int i = 0; i < 240; ++i) {
                sim.step(1.0f / 60.0f, at, s);
                stretch = std::max(stretch, sim.stats().max_stretch);
                float frame = 1;
                for (std::uint32_t j = 1; j < 16; ++j)
                    frame = std::min(frame, sim.positions()[j].x);
                lowest = std::min(lowest, frame);
                crossed += frame < 0.0f;
            }
            MESSAGE("wind " << wind << " self " << self << ": B reached x = " << lowest * 1000 << " mm, crossed A in "
                            << crossed << " of 240 frames, " << sim.stats().self_contacts << " contacts, stretch "
                            << stretch);
            CHECK(stretch < 0.05f);
            return std::pair{lowest, crossed};
        };
        const auto off = run(0), on = run(1.0f);
        CHECK(off.first < -0.02f); // without self-collision B swings straight through A
        CHECK(off.second > 100);
        CHECK(on.second == 0);    // with it B never crosses A
        CHECK(on.first > 0.003f); // and rests against it, about two wisp radii (6 mm) off
    }
}

TEST_CASE("groom sim (ADR-1497): a full scalp under wind keeps its wisps apart, settles, and is deterministic") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    const auto run = [&](float self, std::vector<Vec3>* out) {
        GuideSim sim;
        sim.reset(layer, at);
        SimSettings w;
        w.wind = {6, 0, 0};
        w.wind_turbulence = 0;
        w.self_collision = self;
        w.self_radius = 0.003f;
        float stretch = 0;
        double ms = 0;
        for (int i = 0; i < 240; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            stretch = std::max(stretch, sim.stats().max_stretch);
        }
        ms /= 240;
        // Settled under the steady wind: the contacts do not make the hair buzz.
        std::vector<Vec3> before(sim.positions().begin(), sim.positions().end());
        sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
        double speed = 0;
        for (std::size_t i = 0; i < before.size(); ++i)
            speed = std::max<double>(speed, dist(before[i], sim.positions()[i]) * 60.0);
        MESSAGE("self " << self << ": " << sim.stats().self_contacts << " contacts left, overlap "
                        << sim.stats().self_overlap * 1000 << " mm, stretch " << stretch << ", fastest point " << speed
                        << " m/s, " << ms << " ms/frame");
        CHECK(stretch < 0.05f);
        CHECK(std::isfinite(speed));
        CHECK(speed < 0.1);
        // MSVC Debug builds ran this at 31.9 ms/frame on the Windows runner (run 52757278327),
        // so unoptimised builds get twice the budget, as in groom_mimic_tests.cpp.
#if !defined(NDEBUG)
        constexpr double kDebugScale = 2.0;
#else
        constexpr double kDebugScale = 1.0;
#endif
        CHECK(ms < 25.0 * kTimeScale * kDebugScale);
        if (out) out->assign(sim.positions().begin(), sim.positions().end());
        return sim.stats();
    };
    std::vector<Vec3> a, b;
    const SimStats on = run(1.0f, &a);
    run(1.0f, &b);
    REQUIRE(a.size() == b.size());
    float d = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        d = std::max(d, dist(a[i], b[i]));
    CHECK(d == 0.0f);
    CHECK(on.self_overlap < 0.003f); // less than one radius of overlap left anywhere
    run(0, nullptr);
}

// --- ADR-1499: self-collision candidate list -------------------------------------------------------

TEST_CASE("groom sim (ADR-1499): the self-collision list gives the same hair, bit for bit, as searching every pass") {
    const Layer layer = scalp_layer();
    jobs::JobSystem jobs(2);
    // A head that turns hard and stops, under wind: the list is built, outrun, given up on while
    // the hair thrashes, and taken up again once it calms.
    const auto run = [&](bool list, jobs::JobSystem* js, SimStats* stats) {
        GuideSim sim;
        sim.reset(layer, Attachment{{0, 1.6f, 0}, {}, 1.0f});
        SimSettings w;
        w.wind = {4, 0, 0};
        w.wind_turbulence = 0;
        w.self_collision = 1.0f;
        w.self_radius = 0.003f;
        w.self_friction = 0.3f;
        w.self_list = list;
        double ms = 0;
        for (int i = 0; i < 300; ++i) {
            const float t = static_cast<float>(i) / 60.0f;
            const float yaw = t > 1.5f && t < 2.0f ? 2.5f * std::sin((t - 1.5f) * 2.0f * kPi) : 0.0f;
            const Attachment at{{0, 1.6f, 0}, Quat::axis_angle({0, 1, 0}, yaw), 1.0f};
            const auto t0 = std::chrono::steady_clock::now();
            sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1), {}, js);
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
        *stats = sim.stats();
        MESSAGE("list " << list << (js ? " jobs" : "") << ": " << stats->self_list_builds << " searches, "
                        << stats->self_contacts << " contacts, " << ms / 300 << " ms/frame");
        return std::vector<Vec3>(sim.positions().begin(), sim.positions().end());
    };
    SimStats plain{}, listed{}, plain_jobs{}, listed_jobs{};
    const std::vector<Vec3> a = run(false, nullptr, &plain);
    const std::vector<Vec3> b = run(true, nullptr, &listed);
    const std::vector<Vec3> c = run(false, &jobs, &plain_jobs);
    const std::vector<Vec3> d = run(true, &jobs, &listed_jobs);
    REQUIRE(a.size() == b.size());
    REQUIRE(a.size() == c.size());
    REQUIRE(a.size() == d.size());
    bool same = true;
    for (std::size_t i = 0; i < a.size(); ++i)
        same = same && std::memcmp(&a[i], &b[i], sizeof(Vec3)) == 0 && std::memcmp(&a[i], &c[i], sizeof(Vec3)) == 0 &&
               std::memcmp(&a[i], &d[i], sizeof(Vec3)) == 0;
    CHECK(same);
    CHECK(plain.self_contacts > 0);
    CHECK(listed.self_contacts == plain.self_contacts);
    CHECK(listed.self_overlap == plain.self_overlap);
    // Searching every pass searches 300 times; the list, a fraction of that.
    CHECK(plain.self_list_builds == 300);
    CHECK(listed.self_list_builds < 150);
    CHECK(listed_jobs.self_list_builds == listed.self_list_builds);
}

TEST_CASE("groom sim (ADR-1499): a calm groom keeps its self-collision list") {
    const Layer layer = scalp_layer();
    const Attachment at{{0, 1.6f, 0}, {}, 1.0f};
    GuideSim sim;
    sim.reset(layer, at);
    SimSettings w;
    w.wind = {6, 0, 0};
    w.wind_turbulence = 0;
    w.self_collision = 1.0f;
    w.self_radius = 0.003f;
    for (int i = 0; i < 240; ++i)
        sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
    const std::uint32_t settled = sim.stats().self_list_builds;
    for (int i = 0; i < 120; ++i)
        sim.step(1.0f / 60.0f, at, w, std::span(&kHead, 1));
    MESSAGE(settled << " searches to settle, " << sim.stats().self_list_builds - settled << " in the next 120 passes");
    CHECK(sim.stats().self_contacts > 0);
    CHECK(sim.stats().self_list_builds - settled <= 4);
}
