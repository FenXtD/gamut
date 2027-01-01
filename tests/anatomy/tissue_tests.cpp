// MIMIC soft tissue (ADR-0625): spring-handle secondary motion on skinned bodies.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/tissue.hpp"
#include <doctest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
#define GAMUT_TISSUE_SLOW 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define GAMUT_TISSUE_SLOW 1
#endif
#endif
#ifndef GAMUT_TISSUE_SLOW
#define GAMUT_TISSUE_SLOW 0
#endif
// Sanitizer builds (Debug + instrumentation, run beside other suites in CI) measured 21-54 ms
// and 12-16 ms here, past the plain-Debug allowance: their budget scales by 10.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define GAMUT_TISSUE_SANITIZER_SCALE 10.0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define GAMUT_TISSUE_SANITIZER_SCALE 10.0
#endif
#endif
#ifndef GAMUT_TISSUE_SANITIZER_SCALE
#define GAMUT_TISSUE_SANITIZER_SCALE 1.0
#endif

using namespace gamut;
using namespace gamut::anatomy;
using math::Quat;
using math::Vec3;

namespace {

float len(Vec3 v) { return std::sqrt(math::dot(v, v)); }

int joint(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}

// A pose from per-joint local rotations (rest where not given) and a root offset.
Pose make_pose(const Body& b, Vec3 root_offset, const std::vector<std::pair<int, Quat>>& turns = {}) {
    capture::Clip c;
    const std::size_t J = b.joints.size();
    c.times = {0.0f};
    c.rotations.resize(J);
    for (std::size_t j = 0; j < J; ++j)
        c.rotations[j] = b.joints[j].rotation;
    for (const auto& [j, q] : turns)
        c.rotations[std::size_t(j)] = math::normalize(b.joints[std::size_t(j)].rotation * q);
    std::size_t root = 0;
    while (root < J && b.joints[root].parent >= 0)
        ++root;
    c.root_translation = {b.joints[root].translation + root_offset};
    return capture::pose_at(b, c, 0);
}

struct Run {
    std::vector<float> peak; // per frame: largest vertex offset
    std::vector<std::vector<Vec3>> frames;
    float max_inward_excess{0};
    bool finite{true};
};

// Simulates `seconds` at `fps`; motion(t) gives the pose. Records every frame's offsets if `keep`.
Run simulate(const Body& b, tissue::Simulator& sim, float fps, float seconds, const std::function<Pose(float)>& motion,
             bool keep = false) {
    Run r;
    std::vector<Vec3> pos, nrm;
    const int frames = int(std::lround(seconds * fps));
    for (int f = 0; f <= frames; ++f) {
        const float t = float(f) / fps;
        skin(b, motion(t), pos, nrm);
        sim.step(f == 0 ? 0.0f : 1.0f / fps, pos, nrm);
        float peak = 0;
        for (std::size_t v = 0; v < pos.size(); ++v) {
            const Vec3 o = sim.offsets()[v];
            if (!std::isfinite(o.x) || !std::isfinite(o.y) || !std::isfinite(o.z)) r.finite = false;
            peak = std::max(peak, len(o));
        }
        r.peak.push_back(peak);
        if (keep) r.frames.push_back(sim.offsets());
    }
    return r;
}

// Walk forward at 1.2 m/s with a 2 Hz (step-rate) bounce for `run` seconds, then stop dead.
std::function<Pose(float)> walk_then_stop(const Body& b, float run) {
    return [&b, run](float t) {
        const float tt = std::min(t, run);
        const float bounce = 0.03f * std::sin(2 * 3.14159265f * 2.0f * tt);
        return make_pose(b, {0, bounce, 1.2f * tt});
    };
}

} // namespace

TEST_CASE("Tissue: profiles are text, round-trip and reject bad input") {
    const tissue::Profile d = tissue::default_profile();
    CHECK(d.name == "conservative");
    CHECK(d.quality == tissue::Quality::Medium);
    REQUIRE(d.regions.size() >= 8);
    // Non-sexualised by default: no region gets more than the torso's modest response.
    for (const tissue::Region& r : d.regions) {
        CHECK(r.max_offset <= 0.012f);
        CHECK(r.frequency_hz >= 3.0f);
        CHECK(r.damping >= 0.3f);
    }
    const auto back = tissue::parse_profile(tissue::to_text(d));
    REQUIRE(back.profile);
    CHECK(tissue::to_text(*back.profile) == tissue::to_text(d));
    REQUIRE(back.profile->regions.size() == d.regions.size());
    CHECK(back.profile->regions[3].joints == d.regions[3].joints);
    CHECK(back.profile->regions[3].frequency_hz == d.regions[3].frequency_hz);

    CHECK_FALSE(tissue::parse_profile("").profile);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 2\n").profile);
    const auto typo = tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n stifness 3\nend\n");
    CHECK_FALSE(typo.profile);
    CHECK(typo.error.find("line 4") != std::string::npos);
    CHECK(typo.error.find("stifness") != std::string::npos);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n frequency 40\nend\n").profile);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n").profile); // no end
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nregion a\nend\n").profile);           // no joints
    // Colliders round-trip and regions may only name defined ones.
    REQUIRE(d.colliders.size() >= 5);
    CHECK(back.profile->colliders.size() == d.colliders.size());
    CHECK(back.profile->colliders[1].from == d.colliders[1].from);
    CHECK(back.profile->regions[3].collide == d.regions[3].collide);
    const auto unknown = tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n collide legs\nend\n");
    CHECK_FALSE(unknown.profile);
    CHECK(unknown.error.find("legs") != std::string::npos);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\ncollider c\nend\n").profile);          // no bone
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\ncollider c\n bone A B\n").profile);    // no end
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\ncollider c\n bone A\nend\n").profile); // one joint
}

TEST_CASE("Tissue: a still body stays exactly at rest, and motion jiggles, stays bounded and settles") {
    const Body b = mimic::generate();
    const tissue::Profile prof = tissue::default_profile();
    tissue::Simulator sim(b, prof);
    CHECK(sim.stats().handles > 20);
    CHECK(sim.stats().handles <= prof.max_handles);
    CHECK(sim.stats().vertices > 2000);
    CHECK(sim.stats().vertices < b.positions.size());
    MESSAGE("handles " << sim.stats().handles << ", moving vertices " << sim.stats().vertices << ", "
                       << sim.stats().memory_bytes / 1024 << " KiB");

    // Rest: two seconds standing still, nothing moves (gravity sag in the rest pose is in the
    // mesh already; what remains is rounding in the skinned frames).
    const Run still = simulate(b, sim, 60, 2.0f, [&](float) { return make_pose(b, {}); });
    CHECK(*std::max_element(still.peak.begin(), still.peak.end()) < 1e-6f);
    tissue::Profile no_sag = prof;
    no_sag.gravity = {0, 0, 0};
    tissue::Simulator exact(b, no_sag);
    const Run still0 = simulate(b, exact, 60, 1.0f, [&](float) { return make_pose(b, {}); });
    CHECK(*std::max_element(still0.peak.begin(), still0.peak.end()) == 0.0f);

    // Walk for a second, stop dead, watch two more seconds.
    sim.reset();
    const Run r = simulate(b, sim, 60, 3.0f, walk_then_stop(b, 1.0f));
    CHECK(r.finite);
    const float moving = *std::max_element(r.peak.begin(), r.peak.begin() + 61);
    const float after_stop = *std::max_element(r.peak.begin() + 61, r.peak.begin() + 91);
    const float settled = r.peak.back();
    MESSAGE("peak while walking " << moving * 1000 << " mm, after stopping " << after_stop * 1000 << " mm, at 3 s "
                                  << settled * 1000 << " mm");
    CHECK(moving > 0.001f);     // visible jiggle
    CHECK(after_stop > 0.001f); // the stop throws the tissue forward
    CHECK(moving <= 0.0121f);   // never more than the largest region allows
    CHECK(after_stop <= 0.0121f);
    CHECK(settled < 0.05f * after_stop); // and it settles

    // Determinism: the same input gives the same output, bit for bit.
    tissue::Simulator again(b, prof);
    const Run r2 = simulate(b, again, 60, 3.0f, walk_then_stop(b, 1.0f));
    CHECK(r2.peak == r.peak);
}

TEST_CASE("Tissue: damping, frame rate, compression, teleports and seams") {
    const Body b = mimic::generate();
    tissue::Profile soft = tissue::default_profile(), damped = soft;
    for (auto& r : soft.regions)
        r.damping = 0.15f;
    for (auto& r : damped.regions)
        r.damping = 1.0f;
    tissue::Simulator s_soft(b, soft), s_damped(b, damped);
    const Run a = simulate(b, s_soft, 60, 2.0f, walk_then_stop(b, 1.0f));
    const Run c = simulate(b, s_damped, 60, 2.0f, walk_then_stop(b, 1.0f));
    // Half a second after stopping, the lightly damped tissue is still moving, the critically
    // damped one has settled.
    CHECK(a.peak[90] > 2.0f * c.peak[90]);

    // Frame-rate independence: 30, 60 and 144 fps agree at shared times.
    const tissue::Profile prof = tissue::default_profile();
    const auto at = [&](float fps, float t) {
        tissue::Simulator s(b, prof);
        const Run r = simulate(b, s, fps, t, walk_then_stop(b, 0.6f));
        return r.peak.back();
    };
    for (const float t : {0.5f, 0.8f, 1.0f}) {
        const float p30 = at(30, t), p60 = at(60, t), p144 = at(144, t);
        MESSAGE("t=" << t << ": " << p30 * 1000 << " / " << p60 * 1000 << " / " << p144 * 1000 << " mm");
        const float ref = std::max({p30, p60, p144, 1e-4f});
        CHECK(std::fabs(p30 - p60) < 0.3f * ref);
        CHECK(std::fabs(p144 - p60) < 0.3f * ref);
    }

    // Compression: no vertex sinks along its normal by more than its region allows.
    {
        tissue::Simulator s(b, prof);
        std::vector<Vec3> pos, nrm;
        float worst = 0;
        const auto motion = walk_then_stop(b, 1.0f);
        const std::vector<float> mob = s.mobility();
        for (int f = 0; f <= 120; ++f) {
            skin(b, motion(float(f) / 60), pos, nrm);
            s.step(f == 0 ? 0.0f : 1.0f / 60, pos, nrm);
            for (std::size_t v = 0; v < pos.size(); ++v)
                if (mob[v] > 0) worst = std::max(worst, -math::dot(s.offsets()[v], nrm[v]));
        }
        float largest_limit = 0;
        for (const auto& r : prof.regions)
            largest_limit = std::max(largest_limit, r.compression * r.max_offset);
        CHECK(worst <= largest_limit + 1e-6f);
    }

    // Teleport: a 5 m jump resets instead of flinging the tissue.
    {
        tissue::Simulator s(b, prof);
        const Run r = simulate(b, s, 60, 1.0f, [&](float t) { return make_pose(b, {0, 0, t < 0.5f ? 0.0f : 5.0f}); });
        CHECK(r.peak[30] < 1e-6f);
        CHECK(*std::max_element(r.peak.begin(), r.peak.end()) < 1e-6f);
    }

    // Seams: nothing outside the regions moves, and neighbours move together.
    {
        tissue::Simulator s(b, prof);
        const Run r = simulate(b, s, 60, 1.2f, walk_then_stop(b, 1.0f), true);
        const std::vector<float> mob = s.mobility();
        std::size_t outside = 0;
        float worst_edge = 0, worst = 0; // worst_edge: strain
        for (const auto& fr : r.frames)
            for (std::size_t t = 0; t + 2 < b.indices.size(); t += 3)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t i = b.indices[t + std::size_t(e)], j = b.indices[t + std::size_t((e + 1) % 3)];
                    const float edge = len(b.positions[i] - b.positions[j]);
                    if (edge > 1e-5f) worst_edge = std::max(worst_edge, len(fr[i] - fr[j]) / edge);
                    worst = std::max(worst, len(fr[i]));
                    if (mob[i] == 0 && len(fr[i]) > 0) ++outside;
                }
        CHECK(outside == 0);
        // Strain: the offset difference across an edge over its length (0.2 is about an 11 degree shear).
        MESSAGE("largest offset " << worst * 1000 << " mm, largest strain " << worst_edge);
        CHECK(worst > 0.001f);
        CHECK(worst_edge < 0.2f);
    }
}

TEST_CASE("Tissue: identities, asymmetric bodies and motion, transitions, the mannequin") {
    const tissue::Profile prof = tissue::default_profile();
    // Identity extremes stay finite and bounded.
    for (const std::uint64_t seed : {3u, 11u, 29u}) {
        const Body b = mimic::generate(mimic::random(seed, 2.0f).resolve());
        tissue::Simulator s(b, prof);
        CHECK(s.stats().handles > 10);
        const Run r = simulate(b, s, 60, 1.5f, walk_then_stop(b, 0.8f));
        CHECK(r.finite);
        CHECK(*std::max_element(r.peak.begin(), r.peak.end()) <= 0.0121f);
    }
    // An asymmetric body (thicker left thigh) and one-sided motion: the swinging leg's tissue moves,
    // the planted leg's barely does.
    mimic::Params p;
    p.girth[std::size_t(mimic::Girth::Thigh)] = 0.15f;
    p.girth_side[std::size_t(mimic::Girth::Thigh)] = 0.15f;
    const Body b = mimic::generate(p);
    tissue::Simulator s(b, prof);
    const int leg = joint(b, "UpperLeg.L");
    REQUIRE(leg >= 0);
    const Run r = simulate(
        b, s, 60, 1.0f,
        [&](float t) {
            const float swing = 0.6f * std::sin(2 * 3.14159265f * 1.5f * t);
            return make_pose(b, {}, {{leg, Quat::axis_angle({1, 0, 0}, swing)}});
        },
        true);
    CHECK(r.finite);
    float left = 0, right = 0;
    const std::vector<float> mob = s.mobility();
    for (const auto& fr : r.frames)
        for (std::size_t v = 0; v < fr.size(); ++v) {
            // Thighs, away from the groin (whose skin follows both legs).
            if (mob[v] == 0 || b.positions[v].y > 0.85f || b.positions[v].y < 0.45f ||
                std::fabs(b.positions[v].x) < 0.05f)
                continue;
            (b.positions[v].x > 0 ? left : right) = std::max(b.positions[v].x > 0 ? left : right, len(fr[v]));
        }
    MESSAGE("thigh tissue: swinging " << left * 1000 << " mm, planted " << right * 1000 << " mm");
    CHECK(left > 0.001f);
    CHECK(right < 0.5f * left);

    // An abrupt transition (rest to a raised arm in one frame) stays bounded and settles.
    {
        const Body m = mimic::generate();
        tissue::Simulator t(m, prof);
        const int arm = joint(m, "UpperArm.L");
        const Run tr = simulate(
            m, t, 60, 2.0f,
            [&](float tt) { return make_pose(m, {}, {{arm, Quat::axis_angle({0, 0, 1}, tt < 0.2f ? 0.0f : 1.2f)}}); },
            true);
        CHECK(tr.finite);
        const float peak = *std::max_element(tr.peak.begin(), tr.peak.end());
        CHECK(peak > 0.0005f);
        CHECK(peak <= 0.0121f);
        // It settles (into the raised arm's own sag, not back to zero): the last half second barely moves.
        float late = 0;
        for (std::size_t v = 0; v < tr.frames.back().size(); ++v)
            late = std::max(late, len(tr.frames.back()[v] - tr.frames[tr.frames.size() - 31][v]));
        MESSAGE("arm raise: peak " << peak * 1000 << " mm, movement over the last 0.5 s " << late * 1000 << " mm");
        CHECK(late < 0.05f * peak);
    }
    // The mannequin shares the layout and takes the same profile.
    const Body mq = generate(BodyParams{});
    tissue::Simulator ms(mq, prof);
    CHECK(ms.stats().handles > 5);
    const Run mr = simulate(mq, ms, 60, 1.2f, walk_then_stop(mq, 1.0f));
    CHECK(mr.finite);
    CHECK(*std::max_element(mr.peak.begin(), mr.peak.end()) > 0.0005f);
}

TEST_CASE("Tissue: gravity hangs the tissue toward the new down when the body turns") {
    const Body b = mimic::generate();
    const tissue::Profile prof = tissue::default_profile();
    std::size_t root = 0;
    while (root < b.joints.size() && b.joints[root].parent >= 0)
        ++root;
    const int spine = joint(b, "Spine");
    REQUIRE(spine >= 0);
    // Lying face down: the body pitched 90 degrees forward about its root.
    const Quat prone = Quat::axis_angle({1, 0, 0}, 1.5707963f);
    const auto lying = [&](float) { return make_pose(b, {}, {{int(root), prone}}); };
    std::vector<Vec3> pos, nrm;
    skin(b, lying(0), pos, nrm);
    const std::vector<Vec3> skinned = pos;
    tissue::Simulator s(b, prof);
    const std::vector<float> mob = s.mobility();
    s.step(0, pos, nrm);
    // Starts settled: the first frame already hangs, and two seconds later nothing has changed.
    const std::vector<Vec3> first = s.offsets();
    const Run r = simulate(b, s, 60, 2.0f, lying);
    float down = 0, drift = 0, along_back = 0;
    std::size_t belly = 0;
    for (std::size_t v = 0; v < first.size(); ++v) {
        drift = std::max(drift, len(s.offsets()[v] - first[v]));
        if (mob[v] < 0.9f) continue;
        // Belly: in front of the spine at rest, between navel and hips.
        if (b.positions[v].z < b.joints[std::size_t(spine)].world_position.z + 0.06f || b.positions[v].y > 1.1f ||
            b.positions[v].y < 0.95f)
            continue;
        ++belly;
        down = std::max(down, -first[v].y);
        along_back = std::max(along_back, std::fabs(first[v].z));
    }
    MESSAGE("lying face down: belly hangs " << down * 1000 << " mm (" << belly << " vertices), drift " << drift * 1000
                                            << " mm");
    REQUIRE(belly > 20);
    CHECK(down > 0.003f);   // the belly hangs toward the floor ...
    CHECK(down <= 0.0121f); // ... within its bound
    CHECK(drift < 1e-4f);   // and nothing swings: it started settled
    CHECK(r.finite);
    (void)skinned;
    (void)along_back;

    // No gravity: lying down does nothing.
    tissue::Profile zero = prof;
    zero.gravity = {0, 0, 0};
    tissue::Simulator z(b, zero);
    const Run rz = simulate(b, z, 60, 0.5f, lying);
    CHECK(*std::max_element(rz.peak.begin(), rz.peak.end()) == 0.0f);

    // Rolling over from standing to lying lets the tissue swing into its new sag and settle there.
    tissue::Simulator roll(b, prof);
    const Run rr = simulate(b, roll, 60, 3.0f, [&](float t) {
        const float a = std::clamp(t / 0.5f, 0.0f, 1.0f) * 1.5707963f;
        return make_pose(b, {}, {{int(root), Quat::axis_angle({1, 0, 0}, a)}});
    });
    CHECK(rr.finite);
    float settled_diff = 0;
    for (std::size_t v = 0; v < first.size(); ++v)
        settled_diff = std::max(settled_diff, len(roll.offsets()[v] - first[v]));
    MESSAGE("after rolling over: " << settled_diff * 1000 << " mm from the settled sag");
    CHECK(settled_diff < 5e-4f);
}

TEST_CASE("Tissue: quality tiers, significance and budgets") {
    const Body b = mimic::generate();
    tissue::Profile prof = tissue::default_profile();
    tissue::Simulator s(b, prof);
    const std::uint32_t medium = s.stats().handles;
    s.set_quality(tissue::Quality::Low);
    const std::uint32_t low = s.stats().handles;
    s.set_quality(tissue::Quality::High);
    const std::uint32_t high = s.stats().handles;
    CHECK(low < medium);
    CHECK(high > medium);
    CHECK(high <= prof.max_handles);
    s.set_quality(tissue::Quality::Off);
    CHECK(s.stats().handles == 0);
    CHECK(s.stats().vertices == 0);
    {
        const Run r = simulate(b, s, 60, 0.5f, walk_then_stop(b, 1.0f));
        CHECK(*std::max_element(r.peak.begin(), r.peak.end()) == 0.0f);
    }

    // A hard handle cap holds whatever the profile asks for.
    tissue::Profile capped = prof;
    capped.max_handles = 12;
    for (auto& r : capped.regions)
        r.handles = 40;
    tissue::Simulator c(b, capped);
    CHECK(c.stats().handles <= 12);

    // Significance 0 fades out and stops simulating; 1 brings it back from rest.
    tissue::Simulator g(b, prof);
    std::vector<Vec3> pos, nrm;
    const auto motion = walk_then_stop(b, 10.0f);
    float faded = 1, back = 0;
    for (int f = 0; f <= 150; ++f) {
        if (f == 60) g.set_significance(0);
        if (f == 110) g.set_significance(1);
        skin(b, motion(float(f) / 60), pos, nrm);
        g.step(f == 0 ? 0.0f : 1.0f / 60, pos, nrm);
        float peak = 0;
        for (const Vec3& o : g.offsets())
            peak = std::max(peak, len(o));
        if (f == 100) faded = peak;
        if (f == 150) back = peak;
    }
    CHECK(faded == 0.0f);
    CHECK(back > 0.0005f);

    // Time: the default profile's step (without skinning) inside its budget.
    std::vector<Vec3> p0, n0;
    tissue::Simulator t(b, prof);
    std::vector<std::vector<Vec3>> poses_p, poses_n;
    for (int f = 0; f < 30; ++f) {
        skin(b, motion(float(f) / 60), p0, n0);
        poses_p.push_back(p0);
        poses_n.push_back(n0);
    }
    double total = 0;
    for (int f = 0; f < 300; ++f) {
        std::vector<Vec3> frame = poses_p[std::size_t(f % 30)];
        t.step(1.0f / 60, frame, poses_n[std::size_t(f % 30)]);
        if (f >= 30) total += t.stats().last_ms;
    }
    const double ms = total / 270;
    MESSAGE("tissue step: " << ms << " ms per frame (" << t.stats().handles << " handles, " << t.stats().vertices
                            << " vertices)");
    CHECK(ms < (GAMUT_TISSUE_SLOW ? 10.0 * GAMUT_TISSUE_SANITIZER_SCALE : double(prof.budget_ms)));
}

TEST_CASE("Tissue: thighs pressed together do not sink into each other") {
    // Legs drawn together until the inner thighs touch, swaying hard from side to side, with the
    // thigh tissue made loose (20 mm, heavy) so it would swing well into the other thigh.
    const Body b = mimic::generate();
    const int ul = joint(b, "UpperLeg.L"), ur = joint(b, "UpperLeg.R"), kl = joint(b, "LowerLeg.L");
    REQUIRE(ul >= 0);
    REQUIRE(ur >= 0);
    const auto motion = [&](float t) {
        const float x = 0.05f * std::sin(2 * 3.14159265f * 2.5f * t);
        return make_pose(b, {x, 0, 0},
                         {{ul, Quat::axis_angle({0, 0, 1}, 0.06f)}, {ur, Quat::axis_angle({0, 0, 1}, -0.06f)}});
    };
    const float hip = b.joints[std::size_t(ul)].world_position.y, knee = b.joints[std::size_t(kl)].world_position.y;
    struct Result {
        float worst{0};
        std::uint32_t contacts{0};
        double ms{0};
    };
    const auto run = [&](bool collide) {
        tissue::Profile prof = tissue::default_profile();
        for (auto& r : prof.regions) {
            if (!collide) r.collide.clear();
            if (r.name.starts_with("thigh")) r.max_offset = 0.02f, r.mass = 1.2f;
        }
        tissue::Simulator sim(b, prof);
        CHECK(sim.stats().colliders == prof.colliders.size());
        const auto mob = sim.mobility();
        std::vector<std::uint32_t> left, right;
        for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
            const Vec3 p = b.positions[v];
            if (p.y < knee || p.y > hip) continue;
            if (mob[v] > 0.05f && p.x > 0.005f) left.push_back(v);
            if (p.x < -0.005f) right.push_back(v);
        }
        // Penetration of a moved left-thigh vertex behind the right thigh's skinned surface (the
        // nearest right vertex's tangent plane), beyond what the skinned pose already has.
        Result res;
        std::vector<Vec3> pos, nrm;
        for (int f = 0; f <= 120; ++f) {
            skin(b, motion(float(f) / 60), pos, nrm);
            const std::vector<Vec3> skinned = pos;
            sim.step(f == 0 ? 0.0f : 1.0f / 60, pos, nrm);
            res.contacts = std::max(res.contacts, sim.stats().contacts);
            res.ms += sim.stats().last_ms;
            if (f % 4) continue;
            const auto nearest = [&](Vec3 x, float& d2) {
                d2 = 1e9f;
                std::uint32_t q = 0;
                for (const std::uint32_t w : right) {
                    const Vec3 d = x - skinned[w];
                    if (const float dd = math::dot(d, d); dd < d2) d2 = dd, q = w;
                }
                return q;
            };
            for (const std::uint32_t v : left) {
                float da = 0, db = 0;
                const std::uint32_t qa = nearest(skinned[v], da);
                if (da > 0.03f * 0.03f) continue;
                const std::uint32_t qb = nearest(pos[v], db);
                const float p0 = std::max(0.0f, -math::dot(skinned[v] - skinned[qa], nrm[qa]));
                const float p1 = std::max(0.0f, -math::dot(pos[v] - skinned[qb], nrm[qb]));
                res.worst = std::max(res.worst, p1 - p0);
            }
        }
        res.ms /= 121;
        return res;
    };
    const Result off = run(false), on = run(true);
    MESSAGE("thigh contact: " << off.worst * 1000 << " mm into the other thigh without colliders, " << on.worst * 1000
                              << " mm with (" << on.contacts << " vertices pushed, " << on.ms << " ms per step vs "
                              << off.ms << ")");
    CHECK(off.worst > 0.005f); // the scene does drive the thighs into each other
    CHECK(on.worst < 0.0005f);
    CHECK(on.contacts > 0);
    CHECK(off.contacts == 0);
}

TEST_CASE("Tissue: authored masks limit a region, and regions turn on and off per character (ADR-0742)") {
    const Body b = mimic::generate();
    // Masks are text and round-trip; bad input names its line.
    tissue::Mask m{"belly", {3, 10, 11}, {1.0f, 0.5f, 0.25f}};
    const auto mb = tissue::parse_mask(tissue::to_text(m));
    REQUIRE(mb.mask);
    CHECK(mb.mask->name == "belly");
    CHECK(mb.mask->vertices == m.vertices);
    CHECK(mb.mask->weights == m.weights);
    CHECK_FALSE(tissue::parse_mask("").mask);
    CHECK_FALSE(tissue::parse_mask("tissue_mask 1\nv 1 0.5\n").mask); // no name
    const auto desc = tissue::parse_mask("tissue_mask 1\nname a\nv 4 1\nv 2 1\n");
    CHECK_FALSE(desc.mask);
    CHECK(desc.error.find("line 4") != std::string::npos);
    CHECK_FALSE(tissue::parse_mask("tissue_mask 1\nname a\nv 4 1.5\n").mask);
    // Region keys round-trip; old profiles (no mask, enabled) print as before.
    const auto pr = tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n mask belly\n enabled 0\nend\n");
    REQUIRE(pr.profile);
    CHECK(pr.profile->regions[0].mask == "belly");
    CHECK_FALSE(pr.profile->regions[0].enabled);
    const auto pr2 = tissue::parse_profile(tissue::to_text(*pr.profile));
    REQUIRE(pr2.profile);
    CHECK(tissue::to_text(*pr2.profile) == tissue::to_text(*pr.profile));
    CHECK(tissue::to_text(tissue::default_profile()).find("enabled") == std::string::npos);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nregion a\n joints Spine\n enabled yes\nend\n").profile);

    // Every default region binds on MIMIC and the mannequin (the abdomen did not on MIMIC, whose
    // belly is skinned mostly to Hips).
    const Body mq = generate(BodyParams{});
    for (const tissue::Region& r : tissue::default_profile().regions) {
        CAPTURE(r.name);
        tissue::Profile one = tissue::default_profile();
        one.regions = {r};
        CHECK(tissue::Simulator(b, one).stats().vertices > 400);
        CHECK(tissue::Simulator(mq, one).stats().vertices > 40);
    }

    // The abdomen alone, then with a ball mask round its fullest point.
    tissue::Profile belly = tissue::default_profile();
    belly.regions.erase(std::remove_if(belly.regions.begin(), belly.regions.end(),
                                       [](const tissue::Region& r) { return r.name != "abdomen"; }),
                        belly.regions.end());
    REQUIRE(belly.regions.size() == 1);
    tissue::Simulator full(b, belly);
    const std::vector<float> m_full = full.mobility();
    const std::size_t top = std::size_t(std::max_element(m_full.begin(), m_full.end()) - m_full.begin());
    const tissue::Mask ball = tissue::sphere_mask(b, "belly", b.positions[top], 0.05f, 0.04f);
    CHECK(ball.vertices.size() > 50);
    CHECK(std::is_sorted(ball.vertices.begin(), ball.vertices.end()));
    tissue::Profile masked = belly;
    masked.regions[0].mask = "belly";
    tissue::Simulator none(b, masked); // mask not passed: the region binds nothing
    CHECK(none.stats().missing_masks == 1);
    CHECK(none.stats().regions == 0);
    CHECK(none.stats().handles == 0);
    tissue::Simulator part(b, masked, std::span<const tissue::Mask>(&ball, 1));
    CHECK(part.stats().missing_masks == 0);
    CHECK(part.stats().regions == 1);
    const std::vector<float> m_part = part.mobility();
    std::size_t inside = 0, outside_moving = 0, raised = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const float d = len(b.positions[v] - b.positions[top]);
        if (m_part[v] > m_full[v] + 1e-6f) ++raised;
        if (d > 0.09f + 1e-4f && m_part[v] > 0) ++outside_moving;
        if (d < 0.04f && m_part[v] > 0.1f) ++inside;
    }
    CHECK(raised == 0);         // a mask only removes coverage
    CHECK(outside_moving == 0); // nothing past radius + feather
    CHECK(inside > 10);
    CHECK(m_part[top] > 0.9f * m_full[top]); // the mask centre keeps its coverage
    CHECK(part.stats().vertices < full.stats().vertices / 2);
    MESSAGE("abdomen vertices " << full.stats().vertices << ", masked " << part.stats().vertices);

    // Per-region enablement: abdomen and thighs, the abdomen shipping off (opt-in). The default
    // abdomen overlaps the pelvis and chest, so those stay out to give it vertices of its own.
    const auto keep = [](const tissue::Region& r) {
        return r.name == "abdomen" || r.name == "thigh_l" || r.name == "thigh_r";
    };
    tissue::Profile opt = tissue::default_profile();
    opt.regions.erase(std::remove_if(opt.regions.begin(), opt.regions.end(),
                                     [&](const tissue::Region& r) { return !keep(r); }),
                      opt.regions.end());
    REQUIRE(opt.regions.size() == 3);
    for (tissue::Region& r : opt.regions)
        if (r.name == "abdomen") r.enabled = false;
    tissue::Simulator sim(b, opt);
    CHECK_FALSE(sim.region_enabled("abdomen"));
    CHECK(sim.region_enabled("thigh_l"));
    CHECK_FALSE(sim.set_region_enabled("tail", true));
    // Abdomen-only vertices: covered by the abdomen and no other region.
    tissue::Simulator only(b, belly);
    tissue::Profile rest_of = opt;
    rest_of.regions.erase(std::remove_if(rest_of.regions.begin(), rest_of.regions.end(),
                                         [](const tissue::Region& r) { return r.name == "abdomen"; }),
                          rest_of.regions.end());
    tissue::Simulator others(b, rest_of);
    std::vector<std::uint32_t> solo;
    for (std::size_t v = 0; v < b.positions.size(); ++v)
        if (only.mobility()[v] > 0.2f && others.mobility()[v] == 0) solo.push_back(std::uint32_t(v));
    REQUIRE(solo.size() > 100);
    MESSAGE("abdomen-only vertices " << solo.size());
    const auto walk = walk_then_stop(b, 10.0f);
    std::vector<Vec3> pos, nrm;
    float off_peak = 0, on_peak = 0, max_jump = 0, others_peak = 0;
    std::vector<Vec3> prev(b.positions.size(), Vec3{0, 0, 0});
    for (int f = 0; f <= 120; ++f) {
        if (f == 60) CHECK(sim.set_region_enabled("abdomen", true));
        skin(b, walk(float(f) / 60.0f), pos, nrm);
        sim.step(f == 0 ? 0.0f : 1.0f / 60.0f, pos, nrm);
        float peak = 0;
        for (const std::uint32_t v : solo) {
            peak = std::max(peak, len(sim.offsets()[v]));
            if (f > 0) max_jump = std::max(max_jump, len(sim.offsets()[v] - prev[v]));
            prev[v] = sim.offsets()[v];
        }
        for (std::size_t v = 0; v < b.positions.size(); ++v)
            if (others.mobility()[v] > 0.5f) others_peak = std::max(others_peak, len(sim.offsets()[v]));
        (f < 60 ? off_peak : on_peak) = std::max(f < 60 ? off_peak : on_peak, peak);
    }
    MESSAGE("abdomen off " << off_peak * 1000 << " mm, on " << on_peak * 1000 << " mm, largest frame step "
                           << max_jump * 1000 << " mm, other regions " << others_peak * 1000 << " mm");
    CHECK(off_peak == 0.0f);    // a disabled region does not move
    CHECK(others_peak > 0.001f); // the rest of the profile does
    CHECK(on_peak > 0.001f);     // once enabled, it moves ...
    CHECK(max_jump < 0.004f);    // ... fading in, not popping
    // Enablement survives a quality change (which rebinds), and turning off fades back to rest.
    sim.set_quality(tissue::Quality::High);
    CHECK(sim.region_enabled("abdomen"));
    sim.set_region_enabled("abdomen", false);
    for (int f = 0; f <= 30; ++f) {
        skin(b, walk(2.0f + float(f) / 60.0f), pos, nrm);
        sim.step(f == 0 ? 0.0f : 1.0f / 60.0f, pos, nrm);
    }
    float after = 0;
    for (const std::uint32_t v : solo)
        after = std::max(after, len(sim.offsets()[v]));
    CHECK(after == 0.0f);
}

TEST_CASE("Tissue: projected size fades tissue with hysteresis, and a hard time budget switches it off (ADR-0743)") {
    const Body b = mimic::generate();
    // Projection: a 1.8 m character at 10 m under a 60 degree lens on 1080 rows is about 168 px.
    CHECK(tissue::projected_pixels(1.8f, 10.0f, 1.0471976f, 1080.0f) == doctest::Approx(168.4f).epsilon(0.002));
    CHECK(tissue::projected_pixels(1.8f, 0.0f, 1.0471976f, 1080.0f) == 1080.0f);

    const tissue::Profile def = tissue::default_profile();
    CHECK(def.view_off_px == 60.0f);
    CHECK(def.view_full_px == 240.0f);
    CHECK(def.budget_frames == 0); // report only by default
    tissue::Profile p = def;
    p.budget_frames = 12;
    const auto pr = tissue::parse_profile(tissue::to_text(p));
    REQUIRE(pr.profile);
    CHECK(pr.profile->budget_frames == 12);
    CHECK(pr.profile->view_full_px == 240.0f);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nview_pixels 200 100\n").profile);
    CHECK_FALSE(tissue::parse_profile("tissue_profile 1\nbudget_frames 2.5\n").profile);

    // Walking without stopping; the projected height follows a schedule per frame.
    const auto walk = walk_then_stop(b, 10.0f);
    const auto run = [&](tissue::Simulator& sim, int frames, const std::function<float(int)>& px,
                         std::vector<float>& peak, int start = 0) {
        std::vector<Vec3> pos, nrm;
        for (int f = start; f < start + frames; ++f) {
            if (px) sim.set_view_pixels(px(f));
            skin(b, walk(float(f) / 60.0f), pos, nrm);
            sim.step(f == 0 ? 0.0f : 1.0f / 60.0f, pos, nrm);
            float m = 0;
            for (const Vec3& o : sim.offsets())
                m = std::max(m, len(o));
            peak.push_back(m);
        }
    };
    const auto max_of = [](const std::vector<float>& v, std::size_t a, std::size_t e) {
        return *std::max_element(v.begin() + std::ptrdiff_t(a), v.begin() + std::ptrdiff_t(e));
    };
    // Near (no policy call), at 150 px (in the fade band) and at 30 px (off).
    tissue::Simulator near(b, def), mid(b, def), far(b, def);
    std::vector<float> pn, pm, pf;
    run(near, 90, {}, pn);
    run(mid, 90, [](int) { return 150.0f; }, pm);
    run(far, 90, [](int) { return 30.0f; }, pf);
    const float n_peak = max_of(pn, 30, 90), m_peak = max_of(pm, 30, 90);
    MESSAGE("walk peak: near " << n_peak * 1000 << " mm, 150 px " << m_peak * 1000 << " mm (view significance "
                               << mid.view_significance() << "), 30 px " << max_of(pf, 0, 90) * 1000 << " mm");
    CHECK(n_peak > 0.002f);
    CHECK(m_peak < 0.8f * n_peak);
    CHECK(m_peak > 0.2f * n_peak);
    CHECK(max_of(pf, 0, 90) == 0.0f);
    CHECK(far.view_significance() == 0.0f);

    // Hysteresis: off below 60 px, back on only above 69 px; a character hovering at 62-66 px after
    // going off stays off instead of restarting every frame.
    tissue::Simulator h(b, def);
    std::vector<float> ph;
    run(h, 60, [](int) { return 300.0f; }, ph);                                   // full
    run(h, 30, [](int) { return 50.0f; }, ph, 60);                                // off (fades over 0.25 s)
    run(h, 60, [](int f) { return f % 2 ? 62.0f : 66.0f; }, ph, 90);              // hovering: still off
    run(h, 60, [](int) { return 300.0f; }, ph, 150);                              // back to full
    CHECK(max_of(ph, 0, 60) > 0.002f);
    CHECK(ph[89] == 0.0f);
    CHECK(max_of(ph, 90, 150) == 0.0f);
    CHECK(max_of(ph, 170, 210) > 0.002f);
    float step = 0;
    for (std::size_t f = 151; f < ph.size(); ++f)
        step = std::max(step, ph[f] - ph[f - 1]);
    CHECK(step < 0.002f); // fades back in, no pop
    // Without hysteresis the hovering schedule would toggle: 62 px alone is inside the band.
    tissue::Simulator h2(b, def);
    h2.set_view_pixels(62.0f);
    CHECK(h2.view_significance() > 0.0f);
    MESSAGE("hysteresis: off while hovering at 62-66 px; fade-in step " << step * 1000 << " mm");

    // Hard budget: with budget_ms 0 every step is over budget, so after 5 steps the character fades out.
    tissue::Profile tight = def;
    tight.budget_ms = 0.0f;
    tight.budget_frames = 5;
    tissue::Simulator t(b, tight);
    std::vector<float> pt;
    run(t, 40, {}, pt);
    CHECK(t.stats().budget_off);
    CHECK(pt.back() == 0.0f);
    const double off_ms = t.stats().last_ms;
    t.reset_budget();
    CHECK_FALSE(t.stats().budget_off);
    // Report-only profiles never switch off.
    tissue::Profile report = def;
    report.budget_ms = 0.0f;
    tissue::Simulator r(b, report);
    std::vector<float> pr2;
    run(r, 40, {}, pr2);
    CHECK_FALSE(r.stats().budget_off);
    CHECK(r.stats().over_budget >= 39);
    CHECK(pr2.back() > 0.0f);
    MESSAGE("budget: switched off after " << tight.budget_frames << " steps over budget; an off step costs "
                                          << off_ms << " ms");
    // set_quality clears the switch-off even when the tier does not change.
    tissue::Simulator t2(b, tight);
    std::vector<float> pt2;
    run(t2, 20, {}, pt2);
    REQUIRE(t2.stats().budget_off);
    t2.set_quality(t2.profile().quality);
    CHECK_FALSE(t2.stats().budget_off);
}

TEST_CASE("Tissue: an abrupt reversal and a jump landing stay bounded and settle (ADR-0744)") {
    // The review scenes of tools/anatomy/review/mimic_tissue.cpp that the other cases do not cover.
    const Body b = mimic::generate();
    const tissue::Profile def = tissue::default_profile();
    float cap = 0;
    for (const tissue::Region& r : def.regions)
        cap = std::max(cap, r.max_offset);
    const auto turn = [&b](float t) {
        const float z = t < 1.0f ? 2.5f * t : 2.5f - 2.5f * (std::min(t, 2.0f) - 1.0f);
        return make_pose(b, {0, 0, z});
    };
    const auto jump = [&b](float t) {
        float y = 0;
        if (t > 0.5f && t < 1.0f) {
            const float u = (t - 0.5f) / 0.5f;
            y = 1.2f * u * (1 - u);
        }
        return make_pose(b, {0, y, 0});
    };
    struct Case {
        std::string name;
        std::function<Pose(float)> motion;
        float seconds, end;
    };
    for (const Case& c : {Case{"turn", turn, 3.0f, 2.0f}, Case{"jump", jump, 2.5f, 1.0f}}) {
        CAPTURE(c.name);
        tissue::Simulator sim(b, def);
        const Run r = simulate(b, sim, 60, c.seconds, c.motion);
        CHECK(r.finite);
        const float peak = *std::max_element(r.peak.begin(), r.peak.end());
        CHECK(peak > 0.002f);
        CHECK(peak <= cap * 1.001f);
        // Within 0.6 s after the motion ends the response is under 5 % of its peak, and stays there.
        const std::size_t from = std::size_t(std::lround((c.end + 0.6f) * 60));
        const float late = *std::max_element(r.peak.begin() + std::ptrdiff_t(from), r.peak.end());
        CHECK(late < 0.05f * peak);
        MESSAGE(c.name << ": peak " << peak * 1000 << " mm (cap " << cap * 1000 << "), 0.6 s after the motion "
                       << late * 1000 << " mm");
    }
}

TEST_CASE("Tissue: mask vertex indices above 2^24 round-trip exactly (ADR-1419)") {
    // Read through a float, 16777217 became 16777216, so this mask failed with "must ascend" and
    // a lone high index named the wrong vertex.
    const tissue::Mask m{"dense", {16777216u, 16777217u, 4294967295u}, {1.0f, 0.5f, 0.25f}};
    const auto back = tissue::parse_mask(tissue::to_text(m));
    REQUIRE(back.mask);
    CHECK(back.mask->vertices == m.vertices);
    const auto lone = tissue::parse_mask("tissue_mask 1\nname a\nv 16777219 1\n");
    REQUIRE(lone.mask);
    CHECK(lone.mask->vertices == std::vector<std::uint32_t>{16777219u});
    CHECK_FALSE(tissue::parse_mask("tissue_mask 1\nname a\nv 4294967296 1\n").mask); // past uint32
    CHECK_FALSE(tissue::parse_mask("tissue_mask 1\nname a\nv -1 1\n").mask);
    CHECK_FALSE(tissue::parse_mask("tissue_mask 1\nname a\nv 2.5 1\n").mask);
}
