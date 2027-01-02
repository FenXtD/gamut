// SPDX-License-Identifier: Apache-2.0
// Motion matching (ADR-0366): pose database, pruned search, trajectory prediction and the
// animator runtime on a synthetic in-place biped.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/motion_matching.hpp"
#include "gamut/scene/scene.hpp"
#include "../timing_budget.hpp"

#include <doctest.h>

#include <chrono>
#include <cmath>
#include <ostream>
#include <random>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

constexpr float kPi = 3.14159265358979f;

// In-place gait at `speed` m/s with a cycle of `period` s: each foot slides back under the body
// while planted (first half of its cycle) and swings forward lifted (second half).
Clip gait(const char* name, float speed, float period) {
    Clip c;
    c.name = name;
    c.duration = period;
    const float stride = speed * period * 0.5f;
    for (std::uint32_t side = 0; side < 2; ++side) {
        Channel ch;
        ch.node = 1 + side;
        ch.path = Path::Translation;
        constexpr int keys = 24;
        for (int k = 0; k <= keys; ++k) {
            const float t = period * static_cast<float>(k) / keys;
            float ph = static_cast<float>(k) / keys + (side ? 0.5f : 0.0f);
            ph -= std::floor(ph);
            float z = 0, y = -1.0f;
            if (ph < 0.5f) z = stride * (0.5f - ph * 2.0f);
            else {
                const float s = (ph - 0.5f) * 2.0f;
                z = stride * (s - 0.5f);
                y += 0.12f * std::sin(s * kPi);
            }
            ch.times.push_back(t);
            ch.values.insert(ch.values.end(), {side ? -0.1f : 0.1f, y, z});
        }
        c.channels.push_back(std::move(ch));
    }
    return c;
}

Clip idle() {
    Clip c;
    c.name = "Idle";
    c.duration = 2.0f;
    Channel ch;
    ch.node = 0;
    ch.path = Path::Translation;
    for (int k = 0; k <= 8; ++k) {
        ch.times.push_back(0.25f * static_cast<float>(k));
        ch.values.insert(ch.values.end(), {0, 1.0f + 0.005f * std::sin(static_cast<float>(k) * kPi / 4), 0});
    }
    c.channels.push_back(std::move(ch));
    return c;
}

std::shared_ptr<AnimationSet> biped() {
    auto set = std::make_shared<AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {Vec3{0, 1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->nodes.push_back({.name = "Foot.L", .parent = 0, .rest = {Vec3{0.1f, -1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->nodes.push_back({.name = "Foot.R", .parent = 0, .rest = {Vec3{-0.1f, -1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->clips.push_back(idle());
    set->clips.push_back(gait("Walk", 1.4f, 1.0f));
    set->clips.push_back(gait("Run", 3.6f, 0.6f));
    set->clips.push_back(gait("Wave", 0.0f, 1.0f)); // not locomotion: left out by default
    return set;
}

struct Rig {
    Scene scene;
    Entity character, hips, foot_l, foot_r;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    explicit Rig(std::shared_ptr<AnimationSet> set = biped()) {
        system.add_set(model, std::move(set));
        character = scene.create("Character");
        hips = scene.create("Hips", character);
        foot_l = scene.create("Foot.L", hips);
        foot_r = scene.create("Foot.R", hips);
        auto& a = scene.world().add<AnimatorComponent>(character);
        a.model = model;
        a.clip = "Idle";
        auto& mm = scene.world().add<MotionMatchingComponent>(character);
        mm.follow_movement = false;
    }
    MotionMatchingComponent& mm() { return *scene.world().get<MotionMatchingComponent>(character); }
    void run(float seconds, float dt = 1.0f / 60.0f) {
        for (float t = 0; t < seconds; t += dt) system.update(scene, dt);
    }
};

std::shared_ptr<const MotionDatabase> build_db() {
    auto set = biped();
    auto db = MotionDatabase::build(*set, {});
    REQUIRE(db.ok());
    return *db;
}

} // namespace

TEST_CASE("motion matching: the database samples locomotion clips and recovers in-place speed") {
    auto set = biped();
    CHECK(default_motion_clips(*set) == std::vector<std::string>{"Idle", "Walk", "Run"});
    const auto db = build_db();
    REQUIRE(db->ranges().size() == 3);
    CHECK(db->frames() == 60u + 30u + 18u); // loops at 30 Hz: the closing key is the first frame
    float speeds[3]{};
    for (const auto& r : db->ranges()) speeds[r.clip] = r.speed;
    CHECK(speeds[0] < 0.05f);
    CHECK(speeds[1] == doctest::Approx(1.4f).epsilon(0.12));
    CHECK(speeds[2] == doctest::Approx(3.6f).epsilon(0.12));
    // A walking frame predicts ~1.4 m ahead after one second, straight forward, facing forward.
    const std::int32_t f = db->frame_at(1, 0.3f);
    REQUIRE(f >= 0);
    const auto x = db->raw_features(static_cast<std::size_t>(f));
    CHECK(x[20] == doctest::Approx(1.4f).epsilon(0.15)); // +1 s position z
    CHECK(std::abs(x[19]) < 0.05f);                      // +1 s position x
    CHECK(x[26] == doctest::Approx(1.0f).epsilon(0.01)); // +1 s facing z
    for (std::size_t i = 0; i < db->frames(); ++i)
        for (const float v : db->features(i)) REQUIRE(std::isfinite(v));
}

TEST_CASE("motion matching: missing joints and empty clip lists are errors") {
    AnimationSet empty;
    empty.nodes.push_back({.name = "Root"});
    CHECK_FALSE(MotionDatabase::build(empty, {}).ok());
    auto set = biped();
    MotionDatabaseSettings s;
    s.clips = {"Nope"};
    CHECK_FALSE(MotionDatabase::build(*set, s).ok());
    s.clips = {"Run", "Wave"};
    auto db = MotionDatabase::build(*set, s);
    REQUIRE(db.ok());
    CHECK((*db)->ranges().size() == 2);
}

TEST_CASE("motion matching: pruned search returns the brute-force best") {
    const auto db = build_db();
    std::mt19937 rng(7);
    std::normal_distribution<float> n(0.0f, 1.5f);
    for (int i = 0; i < 300; ++i) {
        std::array<float, kMotionFeatureCount> q{};
        if (i % 3 == 0) { // near a real frame
            const auto f = static_cast<std::size_t>(rng() % db->frames());
            const auto x = db->features(f);
            for (std::size_t d = 0; d < q.size(); ++d) q[d] = x[d] + 0.1f * n(rng);
        } else {
            for (float& v : q) v = n(rng);
        }
        const std::int32_t ex = i % 2 ? static_cast<std::int32_t>(rng() % db->frames()) : -1;
        const auto a = db->search(q, ex, ex + 5);
        const auto b = db->search_brute(q, ex, ex + 5);
        REQUIRE(a.frame >= 0);
        CHECK(a.cost == doctest::Approx(b.cost));
        CHECK((a.frame < ex || a.frame >= ex + 5));
    }
}

TEST_CASE("motion matching: predicted trajectory eases toward the desired velocity and facing") {
    std::array<Vec3, 3> p{}, d{};
    predict_trajectory({}, {0, 0, 2}, 0.2f, true, p, d);
    CHECK(p[0].z > 0.1f);
    CHECK(p[0].z < p[1].z);
    CHECK(p[1].z < p[2].z);
    CHECK(p[2].z < 2.0f);
    CHECK(p[2].z > 1.3f);
    CHECK(d[2].z == doctest::Approx(1.0f));
    predict_trajectory({}, {2, 0, 0}, 0.2f, true, p, d);
    CHECK(p[2].x > 1.3f);
    CHECK(d[2].x > 0.9f); // turned to face right
    CHECK(d[0].x < d[2].x);
    predict_trajectory({}, {2, 0, 0}, 0.2f, false, p, d);
    CHECK(d[2].z == doctest::Approx(1.0f)); // strafing keeps facing forward
}

TEST_CASE("motion matching: the animator picks idle, walk and run from the desired speed") {
    Rig rig;
    rig.run(0.5f);
    auto st = rig.system.motion_matching_status(rig.scene, rig.character);
    REQUIRE(st.active);
    CHECK(st.clip == "Idle");
    CHECK(st.database_frames == 108u);
    CHECK(rig.system.stats().motion_matching.characters == 1u);

    rig.mm().desired_velocity = {0, 0, 1.4f};
    rig.run(1.5f);
    st = rig.system.motion_matching_status(rig.scene, rig.character);
    CHECK(st.clip == "Walk");
    CHECK(st.speed == doctest::Approx(1.4f));
    CHECK(st.rate == doctest::Approx(1.0f).epsilon(0.15));

    rig.mm().desired_velocity = {0, 0, 3.6f};
    rig.run(1.5f);
    st = rig.system.motion_matching_status(rig.scene, rig.character);
    CHECK(st.clip == "Run");
    CHECK(st.switches >= 2u);

    rig.mm().desired_velocity = {};
    rig.run(2.0f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "Idle");
}

TEST_CASE("motion matching: switches are inertialized and the pose stays finite") {
    Rig rig;
    Vec3 last = rig.scene.world().get<scene::Transform>(rig.foot_l)->position;
    float worst = 0;
    std::uint32_t searches = 0;
    const float dt = 1.0f / 60.0f;
    for (int i = 0; i < 600; ++i) {
        const float t = static_cast<float>(i) * dt;
        rig.mm().desired_velocity = {0, 0, (i / 120) % 2 ? 3.6f : (i / 60) % 2 ? 1.4f : 0.0f};
        rig.system.update(rig.scene, dt);
        searches += rig.system.stats().motion_matching.searches;
        const Vec3 p = rig.scene.world().get<scene::Transform>(rig.foot_l)->position;
        REQUIRE(std::isfinite(p.x + p.y + p.z));
        if (t > 0.05f) worst = std::max(worst, math::length(p - last));
        last = p;
    }
    // A foot moves at most ~2x the run speed in a frame (swing); no teleporting pops.
    CHECK(worst < 7.2f * dt * 1.5f);
    CHECK(searches >= 50u);  // every 0.1 s
    CHECK(searches <= 110u); // and not every frame
}

TEST_CASE("motion matching: follow_movement reads the entity's own motion") {
    Rig rig;
    rig.mm().follow_movement = true;
    const float dt = 1.0f / 60.0f;
    for (int i = 0; i < 150; ++i) {
        rig.scene.world().get<scene::Transform>(rig.character)->position.z += 3.6f * dt;
        rig.system.update(rig.scene, dt);
    }
    auto st = rig.system.motion_matching_status(rig.scene, rig.character);
    CHECK(st.clip == "Run");
    CHECK(st.speed == doctest::Approx(3.6f).epsilon(0.05));
    // Turning the character 90 degrees: movement along world +X is still "forward".
    rig.scene.world().get<scene::Transform>(rig.character)->rotation = Quat::axis_angle({0, 1, 0}, kPi / 2);
    for (int i = 0; i < 90; ++i) {
        rig.scene.world().get<scene::Transform>(rig.character)->position.x += 1.4f * dt;
        rig.system.update(rig.scene, dt);
    }
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "Walk");
}

TEST_CASE("motion matching: disabling hands the character back to its clip") {
    Rig rig;
    rig.mm().desired_velocity = {0, 0, 3.6f};
    rig.run(1.0f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "Run");
    rig.mm().enabled = false;
    rig.run(0.2f);
    CHECK_FALSE(rig.system.motion_matching_status(rig.scene, rig.character).active);
    CHECK(rig.system.stats().motion_matching.characters == 0u);
    // The Idle clip drives the hips again (feet keep their last pose: Idle does not key them).
    CHECK(rig.scene.world().get<scene::Transform>(rig.hips)->position.y == doctest::Approx(1.0f).epsilon(0.01));
    rig.scene.world().remove<MotionMatchingComponent>(rig.character);
    rig.run(0.1f);
    CHECK_FALSE(rig.system.motion_matching_status(rig.scene, rig.character).active);
}

TEST_CASE("motion matching: characters sharing a model share one database") {
    auto set = biped();
    Rig a(set), b(set);
    a.run(0.2f);
    b.run(0.2f);
    CHECK(a.system.motion_matching_status(a.scene, a.character).database_frames == 108u);
    CHECK(b.system.motion_matching_status(b.scene, b.character).active);
    // A model without feet reports why and falls back to the Animator clip.
    auto bad = std::make_shared<AnimationSet>();
    bad->nodes.push_back({.name = "Hips"});
    bad->clips.push_back(idle());
    Rig r(bad);
    r.run(0.2f);
    const auto st = r.system.motion_matching_status(r.scene, r.character);
    CHECK_FALSE(st.active);
    CHECK(st.error.find("Foot.L") != std::string::npos);
}

// Performance budget (ADR-0475): a database the size of a few minutes of locomotion capture and a
// crowd of motion-matched characters. Gates are loose for Debug and sanitizer builds; the Release
// numbers are recorded in docs/KNOWN_LIMITATIONS.md.
TEST_CASE("motion matching: large databases build, search and animate a crowd within budget") {
    using clock = std::chrono::steady_clock;
    const auto ms = [](clock::time_point t0) { return std::chrono::duration<double, std::milli>(clock::now() - t0).count(); };
    auto set = std::make_shared<AnimationSet>();
    *set = *biped();
    set->clips.clear();
    set->clips.push_back(idle());
    // 48 gaits from 0.5 to 6 m/s with 8 s of keys each: 30 Hz x 8 s x 48 = ~11,500 frames (6.4 min).
    std::vector<std::string> names{"Idle"};
    for (int i = 0; i < 48; ++i) {
        const float speed = 0.5f + 5.5f * static_cast<float>(i) / 47.0f;
        Clip c = gait("Gait", speed, 0.6f + 0.6f * static_cast<float>(i % 5) / 4.0f);
        // Stretch to 8 s by repeating the cycle.
        const float period = c.duration;
        const int cycles = static_cast<int>(std::ceil(8.0f / period));
        for (auto& ch : c.channels) {
            const std::size_t keys = ch.times.size();
            for (int k = 1; k < cycles; ++k)
                for (std::size_t j = 1; j < keys; ++j) {
                    ch.times.push_back(ch.times[j] + period * static_cast<float>(k));
                    ch.values.insert(ch.values.end(), ch.values.begin() + static_cast<std::ptrdiff_t>(j * 3),
                                     ch.values.begin() + static_cast<std::ptrdiff_t>(j * 3 + 3));
                }
        }
        c.duration = period * static_cast<float>(cycles);
        c.name = "Walk_" + std::to_string(i);
        names.push_back(c.name);
        set->clips.push_back(std::move(c));
    }
    MotionDatabaseSettings settings;
    settings.clips = names;
    auto t0 = clock::now();
    auto built = MotionDatabase::build(*set, settings);
    const double build_ms = ms(t0);
    REQUIRE(built.ok());
    const auto& db = *built;
    REQUIRE(db->frames() > 10000);

    std::mt19937 rng(11);
    std::normal_distribution<float> n(0.0f, 1.0f);
    std::vector<std::array<float, kMotionFeatureCount>> queries(200);
    for (auto& q : queries) {
        const auto f = static_cast<std::size_t>(rng() % db->frames());
        const auto x = db->features(f);
        for (std::size_t d = 0; d < q.size(); ++d) q[d] = x[d] + 0.2f * n(rng);
    }
    t0 = clock::now();
    float sink = 0;
    for (const auto& q : queries) sink += db->search(q).cost;
    const double pruned_us = ms(t0) * 1000.0 / static_cast<double>(queries.size());
    t0 = clock::now();
    for (const auto& q : queries) sink -= db->search_brute(q).cost;
    const double brute_us = ms(t0) * 1000.0 / static_cast<double>(queries.size());
    CHECK(std::abs(sink) < 1e-2f * static_cast<float>(queries.size())); // same answers

    // 64 characters at 60 Hz searching every 0.1 s (the default), 2 s of animation.
    Rig rig(set);
    rig.scene.world().get<MotionMatchingComponent>(rig.character)->clips = [&] {
        std::string s;
        for (const auto& nm : names) s += (s.empty() ? "" : ",") + nm;
        return s;
    }();
    std::vector<Entity> crowd{rig.hips};
    for (int i = 1; i < 64; ++i) {
        const Entity c = rig.scene.create("C" + std::to_string(i));
        const Entity h = rig.scene.create("Hips", c);
        rig.scene.create("Foot.L", h);
        rig.scene.create("Foot.R", h);
        auto& a = rig.scene.world().add<AnimatorComponent>(c);
        a.model = rig.model;
        a.clip = "Idle";
        auto mm = rig.mm();
        mm.desired_velocity = {0, 0, 0.5f + 5.0f * static_cast<float>(i) / 63.0f};
        rig.scene.world().add<MotionMatchingComponent>(c, mm);
        crowd.push_back(h);
    }
    rig.system.update(rig.scene, 1.0f / 60.0f); // builds the shared database
    t0 = clock::now();
    constexpr int kFrames = 120;
    for (int f = 0; f < kFrames; ++f) rig.system.update(rig.scene, 1.0f / 60.0f);
    const double frame_ms = ms(t0) / kFrames;
    for (const Entity h : crowd) {
        const Vec3 p = rig.scene.world().get<scene::Transform>(h)->position;
        CHECK(std::isfinite(p.x + p.y + p.z));
    }
    MESSAGE("database: " << db->frames() << " frames built in " << build_ms << " ms; search " << pruned_us
                         << " us pruned vs " << brute_us << " us brute force; 64 characters: " << frame_ms << " ms per update");
    GAMUT_CHECK_BUDGET(build_ms, 30000.0);
    GAMUT_CHECK_BUDGET(pruned_us, 5000.0);
    GAMUT_CHECK_BUDGET(frame_ms, 200.0);
    GAMUT_CHECK_BUDGET(pruned_us, brute_us * 0.5 + 10.0); // nearest-first pruning skips most of the database
}

TEST_CASE("motion matching: clip patterns and tagged subsets (ADR-1582)") {
    CHECK(motion_clip_pattern_match("Crouch*", "crouchWalk"));
    CHECK(motion_clip_pattern_match("*_rifle*", "Run_Rifle_Fwd"));
    CHECK(motion_clip_pattern_match("Walk", "WALK"));
    CHECK_FALSE(motion_clip_pattern_match("Walk", "Walker"));
    CHECK(motion_clip_pattern_match("*", ""));
    CHECK_FALSE(motion_clip_pattern_match("a*b", "ab_c"));

    auto set = biped();
    set->clips.push_back(gait("CrouchWalk", 1.0f, 1.2f));
    MotionDatabaseSettings s;
    s.clips = {"Idle", "Walk", "Run", "CrouchWalk"};
    auto built = MotionDatabase::build(*set, s);
    REQUIRE(built.ok());
    const MotionDatabase& db = **built;
    REQUIRE(db.ranges().size() == 4);
    CHECK(motion_tag_filter(db, *set, "", "crouch").empty()); // no tags: everything
    const auto standing = motion_tag_filter(db, *set, "crouch: Crouch*", "");
    REQUIRE(standing.size() == 4);
    CHECK(standing == std::vector<std::uint8_t>{1, 1, 1, 0});
    const auto crouching = motion_tag_filter(db, *set, "crouch: Crouch*", "Crouch");
    CHECK(crouching == std::vector<std::uint8_t>{0, 0, 0, 1});
    // A clip with two tags needs both; a clip with one of the active tags is shared.
    const auto both = motion_tag_filter(db, *set, "crouch: Crouch*; fast: Run, CrouchWalk", "crouch, fast");
    CHECK(both == std::vector<std::uint8_t>{0, 0, 1, 1});
    // Only "crouch" active: CrouchWalk also carries "fast", so no clip qualifies and all are used.
    CHECK(motion_tag_filter(db, *set, "crouch: Crouch*; fast: Run, CrouchWalk", "crouch").empty());
    // A subset with no clips falls back to everything.
    CHECK(motion_tag_filter(db, *set, "swim: Swim*", "swim").empty());

    // The filtered search only returns allowed frames and matches a filtered brute force.
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> u(-2.0f, 2.0f);
    for (int k = 0; k < 20; ++k) {
        std::array<float, kMotionFeatureCount> q{};
        for (float& x : q) x = u(rng);
        const auto m = db.search(q, -1, -1, crouching);
        REQUIRE(m.frame >= 0);
        CHECK(db.range_index(static_cast<std::size_t>(m.frame)) == 3u);
        CHECK(m.frame == db.search_brute(q, -1, -1, crouching).frame);
    }
}

TEST_CASE("motion matching: tag patterns with time ranges filter frames inside a clip (ADR-1599)") {
    auto set = biped();
    MotionDatabaseSettings s;
    s.clips = {"Idle", "Walk", "Run"};
    auto built = MotionDatabase::build(*set, s);
    REQUIRE(built.ok());
    const MotionDatabase& db = **built;
    REQUIRE(db.ranges().size() == 3);
    const auto& walk = db.ranges()[1];
    const auto in_part = [&](std::size_t f) {
        if (db.range_index(f) != 1u) return false;
        const float t = static_cast<float>(f - walk.first) * walk.step;
        return t >= 0.2f - 1e-4f && t <= 0.4f + 1e-4f;
    };
    // Active: only Walk's frames between 0.2 and 0.4 s.
    const auto part = motion_tag_filter(db, *set, "step: Walk@0.2..0.4", "step");
    REQUIRE(part.size() == db.frames());
    std::size_t count = 0;
    for (std::size_t f = 0; f < db.frames(); ++f) {
        CHECK((part[f] != 0) == in_part(f));
        CHECK(db.allows(part, f) == in_part(f));
        count += part[f];
    }
    CHECK(count > 0);
    CHECK(count < walk.count);
    // Not active: every frame but that part, so the rest of Walk is still searched.
    const auto rest = motion_tag_filter(db, *set, "step: Walk@0.2..0.4", "");
    REQUIRE(rest.size() == db.frames());
    for (std::size_t f = 0; f < db.frames(); ++f) CHECK((rest[f] != 0) == !in_part(f));
    // Open ends, mixing with whole-clip patterns, and a malformed range read as a plain pattern.
    const auto open = motion_tag_filter(db, *set, "late: Walk@0.4..; late: Run", "late");
    REQUIRE(open.size() == db.frames());
    for (std::size_t f = 0; f < db.frames(); ++f) {
        const bool late = db.range_index(f) == 2u ||
                          (db.range_index(f) == 1u && static_cast<float>(f - walk.first) * walk.step >= 0.4f - 1e-4f);
        CHECK((open[f] != 0) == late);
    }
    CHECK(motion_tag_filter(db, *set, "x: Walk@a..b", "x").size() == 0u); // "Walk@a..b" names no clip: falls back
    CHECK(motion_tag_filter(db, *set, "x: Walk", "x").size() == db.ranges().size());
    // The filtered search only returns frames in the part and matches a filtered brute force.
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(-2.0f, 2.0f);
    for (int k = 0; k < 20; ++k) {
        std::array<float, kMotionFeatureCount> q{};
        for (float& x : q) x = u(rng);
        const auto m = db.search(q, -1, -1, part);
        REQUIRE(m.frame >= 0);
        CHECK(in_part(static_cast<std::size_t>(m.frame)));
        CHECK(m.frame == db.search_brute(q, -1, -1, part).frame);
    }
    // The animator stays inside the tagged part while it is active.
    Rig rig(set);
    rig.mm().clips = "Idle, Walk, Run";
    rig.mm().tags = "step: Walk@0.2..0.4";
    rig.mm().active_tags = "step";
    rig.mm().desired_velocity = {0, 0, 1.2f};
    rig.run(1.5f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "Walk");
}

TEST_CASE("motion matching: active tags switch the animator to the tagged clips (ADR-1582)") {
    auto set = biped();
    set->clips.push_back(gait("CrouchWalk", 1.0f, 1.2f));
    Rig rig(set);
    rig.mm().clips = "Idle, Walk, Run, CrouchWalk";
    rig.mm().tags = "crouch: Crouch*";
    rig.mm().desired_velocity = {0, 0, 1.2f};
    rig.run(1.5f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "Walk");
    rig.mm().active_tags = "crouch";
    rig.run(0.1f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "CrouchWalk");
    rig.run(1.0f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip == "CrouchWalk");
    rig.mm().active_tags = "";
    rig.run(0.5f);
    CHECK(rig.system.motion_matching_status(rig.scene, rig.character).clip != "CrouchWalk");
}

namespace {

// Sideways in-place gait: the planted foot slides toward +x, so the body moves toward -x.
Clip strafe(const char* name, float speed, float period) {
    Clip c = gait(name, speed, period);
    for (Channel& ch : c.channels)
        for (std::size_t k = 0; k + 2 < ch.values.size(); k += 3) {
            // The gait's -z slide (body moves +z) becomes a +x slide (body moves -x).
            ch.values[k] = (ch.values[k] > 0 ? 0.1f : -0.1f) - ch.values[k + 2];
            ch.values[k + 2] = 0.0f;
        }
    return c;
}

float qdot(Quat a, Quat b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
// Sign of the yaw a rotation applies to +z (positive turns toward +x).
float yaw_sign(Quat q) { return q.rotate({0, 0, 1}).x; }

} // namespace

TEST_CASE("motion matching: mirror names, pairs and poses (ADR-1583)") {
    CHECK(motion_mirror_name("Foot.L") == "Foot.R");
    CHECK(motion_mirror_name("Hand_R") == "Hand_L");
    CHECK(motion_mirror_name("LeftUpLeg") == "RightUpLeg");
    CHECK(motion_mirror_name("mixamorig:RightArm") == "mixamorig:LeftArm");
    CHECK(motion_mirror_name("l_thigh") == "r_thigh");
    CHECK(motion_mirror_name("Hips").empty());

    // Arms whose rest rotations are mirror images (local axes not mirrored), with a forearm.
    AnimationSet set;
    const Quat rl = Quat::axis_angle({0, 0, 1}, 1.2f), rr = Quat{rl.x, -rl.y, -rl.z, rl.w};
    set.nodes.push_back({.name = "Hips", .parent = -1, .rest = {Vec3{0, 1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set.nodes.push_back({.name = "Arm.L", .parent = 0, .rest = {Vec3{0.2f, 0.4f, 0}, rl, Vec3{1, 1, 1}}});
    set.nodes.push_back({.name = "Arm.R", .parent = 0, .rest = {Vec3{-0.2f, 0.4f, 0}, rr, Vec3{1, 1, 1}}});
    set.nodes.push_back({.name = "Hand.L", .parent = 1, .rest = {Vec3{0, 0.3f, 0}, Quat{}, Vec3{1, 1, 1}}});
    set.nodes.push_back({.name = "Hand.R", .parent = 2, .rest = {Vec3{0, 0.3f, 0}, Quat{}, Vec3{1, 1, 1}}});
    set.nodes.push_back({.name = "Tail", .parent = 0, .rest = {Vec3{0, 0, -0.2f}, Quat{}, Vec3{1, 1, 1}}});
    const auto pairs = motion_mirror_pairs(set);
    CHECK(pairs == std::vector<std::int32_t>{0, 2, 1, 4, 3, 5});

    std::vector<NodePose> rest;
    for (const auto& n : set.nodes) rest.push_back(n.rest);
    // The rest pose mirrors onto itself.
    std::vector<NodePose> m = rest;
    mirror_motion_pose(set, pairs, m);
    for (std::size_t i = 0; i < m.size(); ++i) {
        CHECK(m[i].translation.x == doctest::Approx(rest[i].translation.x).epsilon(1e-4));
        CHECK(std::abs(qdot(m[i].rotation, rest[i].rotation)) == doctest::Approx(1.0f).epsilon(1e-4));
    }
    // Raise the left arm forward and shift the hips: the mirror raises the right arm the same way.
    std::vector<NodePose> pose = rest;
    pose[0].translation = {0.3f, 1, 0.1f};
    pose[0].rotation = Quat::axis_angle({0, 1, 0}, 0.4f);
    pose[1].rotation = normalize(Quat::axis_angle({1, 0, 0}, -0.7f) * rl);
    m = pose;
    mirror_motion_pose(set, pairs, m);
    auto hand = [&](const std::vector<NodePose>& p, std::size_t arm) {
        const Quat hr = p[0].rotation, ar = normalize(hr * p[arm].rotation);
        const Vec3 h{p[0].translation.x, p[0].translation.y, p[0].translation.z};
        const Vec3 a = h + hr.rotate({p[arm].translation.x, p[arm].translation.y, p[arm].translation.z});
        return a + ar.rotate({0, 0.3f, 0});
    };
    const Vec3 left = hand(pose, 1), right = hand(m, 2);
    CHECK(right.x == doctest::Approx(-left.x).epsilon(1e-4));
    CHECK(right.y == doctest::Approx(left.y).epsilon(1e-4));
    CHECK(right.z == doctest::Approx(left.z).epsilon(1e-4));
    CHECK(m[0].translation.x == doctest::Approx(-0.3f));
    CHECK(yaw_sign(m[0].rotation) < 0.0f);
    // Mirroring twice is the identity.
    mirror_motion_pose(set, pairs, m);
    for (std::size_t i = 0; i < m.size(); ++i) {
        CHECK(m[i].translation.x == doctest::Approx(pose[i].translation.x).epsilon(1e-4));
        CHECK(m[i].translation.z == doctest::Approx(pose[i].translation.z).epsilon(1e-4));
        CHECK(std::abs(qdot(m[i].rotation, pose[i].rotation)) == doctest::Approx(1.0f).epsilon(1e-4));
    }
}

TEST_CASE("motion matching: mirrored clips double the database and flip its features (ADR-1583)") {
    auto set = biped();
    MotionDatabaseSettings s;
    s.mirror = true;
    auto built = MotionDatabase::build(*set, s);
    REQUIRE(built.ok());
    const auto& db = **built;
    const auto plain = build_db();
    REQUIRE(db.ranges().size() == 6);
    CHECK(db.frames() == 2 * plain->frames());
    for (std::size_t r = 0; r < 6; ++r) CHECK(db.ranges()[r].mirrored == (r % 2 == 1));
    CHECK(db.frame_at(1, 0.3f) == static_cast<std::int32_t>(db.ranges()[2].first + 9)); // the plain copy
    CHECK(db.frame_in(3, 0.3f) == static_cast<std::int32_t>(db.ranges()[3].first + 9));
    const auto a = db.raw_features(db.ranges()[2].first + 9), b = db.raw_features(db.ranges()[3].first + 9);
    CHECK(b[0] == doctest::Approx(-a[3]).epsilon(1e-3)); // left foot = mirrored right foot
    CHECK(b[2] == doctest::Approx(a[5]).epsilon(1e-3));
    CHECK(b[20] == doctest::Approx(a[20]).epsilon(1e-3)); // straight walking stays straight
    CHECK(db.ranges()[3].speed == doctest::Approx(db.ranges()[2].speed).epsilon(1e-3));
}

TEST_CASE("motion matching: a mirrored strafe serves the other direction (ADR-1583)") {
    auto set = biped();
    set->clips.push_back(strafe("Strafe", 1.4f, 1.0f));
    Rig rig(set);
    rig.mm().clips = "Idle, Strafe";
    rig.mm().face_movement = false;
    rig.mm().desired_velocity = {-1.4f, 0, 0};
    rig.run(1.5f);
    auto st = rig.system.motion_matching_status(rig.scene, rig.character);
    REQUIRE(st.active);
    CHECK(st.clip == "Strafe");
    CHECK_FALSE(st.mirrored);
    CHECK(st.database_frames == 90u);

    rig.mm().mirror = true;
    rig.mm().desired_velocity = {1.4f, 0, 0};
    rig.run(1.5f);
    st = rig.system.motion_matching_status(rig.scene, rig.character);
    REQUIRE(st.active);
    CHECK(st.database_frames == 180u);
    CHECK(st.clip == "Strafe");
    CHECK(st.mirrored);
    const auto* t = rig.scene.world().get<scene::Transform>(rig.foot_l);
    REQUIRE(t);
    CHECK(std::isfinite(t->position.x));
}

TEST_CASE("motion matching: clip loop flags and turn names decide one-shots (ADR-1588)") {
    CHECK(motion_clip_loops_by_name("Walk"));
    CHECK_FALSE(motion_clip_loops_by_name("Walk_Start"));
    CHECK_FALSE(motion_clip_loops_by_name("RunStop"));
    CHECK_FALSE(motion_clip_loops_by_name("Turn_Left_90"));
    CHECK_FALSE(motion_clip_loops_by_name("TurnRight"));
    CHECK_FALSE(motion_clip_loops_by_name("Idle_TurnLeft"));
    CHECK_FALSE(motion_clip_loops_by_name("pivot_r"));
    CHECK(motion_clip_loops_by_name("Return"));
    CHECK(motion_clip_loops_by_name("Saturnine_Walk"));

    auto set = biped();
    set->clips[1].loop = ClipLoop::Once;  // Walk plays once despite its name
    set->clips.push_back(gait("Walk_Start", 1.4f, 1.0f));
    set->clips.back().loop = ClipLoop::Loop; // and a Start clip can be made to loop
    MotionDatabaseSettings s;
    s.clips = {"Walk", "Walk_Start", "Run"};
    auto db = MotionDatabase::build(*set, s);
    REQUIRE(db.ok());
    const auto r = (*db)->ranges();
    REQUIRE(r.size() == 3);
    CHECK_FALSE(r[0].loop);
    CHECK(r[0].count == 31u); // one-shots keep the closing key as a frame
    CHECK(r[1].loop);
    CHECK(r[1].count == 30u);
    CHECK(r[2].loop);
}

namespace {
// A walk that travels: the hips move forward 1.4 m/s, so the planted feet stay put in model space.
Clip travelling_walk() {
    Clip c = gait("WalkTravel", 1.4f, 1.0f);
    Channel ch;
    ch.node = 0;
    ch.path = Path::Translation;
    for (int k = 0; k <= 10; ++k) {
        const float t = 0.1f * static_cast<float>(k);
        ch.times.push_back(t);
        ch.values.insert(ch.values.end(), {0, 1.0f, 1.4f * t});
    }
    c.channels.push_back(std::move(ch));
    return c;
}
} // namespace

TEST_CASE("motion matching: root motion from the database moves the entity (ADR-1589)") {
    auto set = biped();
    set->clips.push_back(travelling_walk());
    MotionDatabaseSettings s;
    s.clips = {"Idle", "WalkTravel"};
    auto db = MotionDatabase::build(*set, s);
    REQUIRE(db.ok());
    const auto ranges = (*db)->ranges();
    REQUIRE(ranges.size() == 2);
    CHECK((*db)->hips_node() == 0);
    // One loop of the travelling walk covers its 1.4 m; the closing key is the end of the cycle.
    const auto a = (*db)->root_at(1, 0.0f), b = (*db)->root_at(1, ranges[1].duration), m = (*db)->root_at(1, 0.25f);
    CHECK(b.position.z - a.position.z == doctest::Approx(1.4f).epsilon(0.01));
    CHECK(m.position.z == doctest::Approx(0.35f).epsilon(0.02));
    CHECK(a.position.y == 0.0f);
    // The travelling walk still reads as a 1.4 m/s walk.
    CHECK(ranges[1].speed == doctest::Approx(1.4f).epsilon(0.1));

    Rig rig(set);
    rig.mm().clips = "Idle, WalkTravel";
    rig.mm().root_motion = true;
    rig.mm().desired_velocity = {0, 0, 1.4f};
    rig.run(1.0f);
    REQUIRE(rig.system.motion_matching_status(rig.scene, rig.character).clip == "WalkTravel");
    const float z0 = rig.scene.world().get<scene::Transform>(rig.character)->position.z;
    float hips_drift = 0;
    for (int i = 0; i < 120; ++i) { // two seconds, across loop wraps
        rig.system.update(rig.scene, 1.0f / 60.0f);
        const Vec3 hp = rig.scene.world().get<scene::Transform>(rig.hips)->position;
        hips_drift = std::max(hips_drift, std::abs(hp.z));
        const RootMotion rm = rig.system.root_motion(rig.scene, rig.character);
        REQUIRE(rm.active);
        CHECK(rm.applied);
    }
    const float travelled = rig.scene.world().get<scene::Transform>(rig.character)->position.z - z0;
    CHECK(travelled == doctest::Approx(2.8f).epsilon(0.1)); // the entity walks; speed warp stays near 1
    CHECK(hips_drift < 0.02f); // the pose keeps the hips at the clip's start

    // Turned 90 degrees, the travel follows the entity's facing.
    auto* t = rig.scene.world().get<scene::Transform>(rig.character);
    t->rotation = Quat::axis_angle({0, 1, 0}, kPi / 2);
    rig.mm().desired_velocity = {1.4f, 0, 0};
    const Vec3 p0 = t->position;
    rig.run(0.5f);
    const Vec3 p1 = rig.scene.world().get<scene::Transform>(rig.character)->position;
    CHECK(p1.x - p0.x > 0.5f);
    CHECK(std::abs(p1.z - p0.z) < 0.05f);

    // Reported only: apply_root_motion off leaves the entity for a script to move.
    rig.scene.world().get<AnimatorComponent>(rig.character)->apply_root_motion = false;
    const Vec3 p2 = rig.scene.world().get<scene::Transform>(rig.character)->position;
    rig.run(0.5f);
    const RootMotion rm = rig.system.root_motion(rig.scene, rig.character);
    CHECK(rm.active);
    CHECK_FALSE(rm.applied);
    CHECK(rm.position.x > 0.0f);
    CHECK(math::length(rig.scene.world().get<scene::Transform>(rig.character)->position - p2) < 1e-5f);

    // Off: the hips travel in the pose and the entity stays.
    rig.mm().root_motion = false;
    rig.run(0.2f);
    CHECK_FALSE(rig.system.root_motion(rig.scene, rig.character).active);
}

TEST_CASE("motion matching: root motion from a separate root bone, with vertical travel (ADR-1600)") {
    // Root -> Hips -> feet; the climbing walk carries its travel (1.4 m forward and 0.3 m up a
    // cycle) on Root, while the hips bob.
    auto set = std::make_shared<AnimationSet>();
    set->nodes.push_back({.name = "Root", .parent = -1, .rest = {Vec3{0, 0, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->nodes.push_back({.name = "Hips", .parent = 0, .rest = {Vec3{0, 1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->nodes.push_back({.name = "Foot.L", .parent = 1, .rest = {Vec3{0.1f, -1, 0}, Quat{}, Vec3{1, 1, 1}}});
    set->nodes.push_back({.name = "Foot.R", .parent = 1, .rest = {Vec3{-0.1f, -1, 0}, Quat{}, Vec3{1, 1, 1}}});
    const auto shifted = [](Clip c) {
        for (Channel& ch : c.channels) ++ch.node;
        return c;
    };
    set->clips.push_back(shifted(idle()));
    Clip climb = shifted(gait("Climb", 1.4f, 1.0f));
    Channel root;
    root.node = 0;
    root.path = Path::Translation;
    Channel bob;
    bob.node = 1;
    bob.path = Path::Translation;
    for (int k = 0; k <= 10; ++k) {
        const float t = 0.1f * static_cast<float>(k);
        root.times.push_back(t);
        root.values.insert(root.values.end(), {0, 0.3f * t, 1.4f * t});
        bob.times.push_back(t);
        bob.values.insert(bob.values.end(), {0, 1.0f + 0.03f * std::sin(t * 2 * kPi), 0});
    }
    climb.channels.push_back(std::move(root));
    climb.channels.push_back(std::move(bob));
    set->clips.push_back(std::move(climb));

    MotionDatabaseSettings s;
    s.clips = {"Idle", "Climb"};
    s.root = "Missing";
    CHECK_FALSE(MotionDatabase::build(*set, s).ok());
    s.root = "Root";
    auto db = MotionDatabase::build(*set, s);
    REQUIRE(db.ok());
    CHECK((*db)->hips_node() == 1);
    CHECK((*db)->travel_node() == 0);
    const auto ranges = (*db)->ranges();
    REQUIRE(ranges.size() == 2);
    const auto a = (*db)->root_at(1, 0.0f), b = (*db)->root_at(1, ranges[1].duration);
    CHECK(b.position.z - a.position.z == doctest::Approx(1.4f).epsilon(0.01));
    CHECK(b.height - a.height == doctest::Approx(0.3f).epsilon(0.01));
    CHECK(a.position.y == 0.0f);
    // Without a root setting the hips are measured, as before.
    s.root.clear();
    auto by_hips = MotionDatabase::build(*set, s);
    REQUIRE(by_hips.ok());
    CHECK((*by_hips)->travel_node() == 1);

    const auto make = [&](bool vertical) {
        auto scene = std::make_unique<Scene>();
        const Uuid model = Uuid::generate();
        auto system = std::make_unique<AnimationSystem>();
        system->add_set(model, set);
        const Entity character = scene->create("Character");
        const Entity root_e = scene->create("Root", character);
        const Entity hips = scene->create("Hips", root_e);
        scene->create("Foot.L", hips);
        scene->create("Foot.R", hips);
        auto& an = scene->world().add<AnimatorComponent>(character);
        an.model = model;
        an.clip = "Idle";
        auto& mm = scene->world().add<MotionMatchingComponent>(character);
        mm.follow_movement = false;
        mm.clips = "Idle, Climb";
        mm.root_motion = true;
        mm.root_node = "Root";
        mm.root_vertical = vertical;
        mm.desired_velocity = {0, 0, 1.4f};
        for (int i = 0; i < 60; ++i) system->update(*scene, 1.0f / 60.0f);
        REQUIRE(system->motion_matching_status(*scene, character).clip == "Climb");
        const Vec3 p0 = scene->world().get<scene::Transform>(character)->position;
        float root_drift = 0, root_rise = 0, hips_bob = 0;
        for (int i = 0; i < 120; ++i) {
            system->update(*scene, 1.0f / 60.0f);
            const Vec3 rp = scene->world().get<scene::Transform>(root_e)->position;
            root_drift = std::max(root_drift, std::abs(rp.z));
            root_rise = std::max(root_rise, std::abs(rp.y));
            hips_bob = std::max(hips_bob, std::abs(scene->world().get<scene::Transform>(hips)->position.y - 1.0f));
        }
        const Vec3 p1 = scene->world().get<scene::Transform>(character)->position;
        CHECK(p1.z - p0.z == doctest::Approx(2.8f).epsilon(0.1)); // the entity walks
        CHECK(root_drift < 0.02f);                                // the root bone is pinned
        CHECK(hips_bob > 0.01f);                                  // the hips keep their bob
        return std::pair{p1.y - p0.y, root_rise};
    };
    // Vertical travel moves the entity up 0.3 m a cycle and keeps the root at its start height.
    const auto [rise, root_rise] = make(true);
    CHECK(rise == doctest::Approx(0.6f).epsilon(0.1));
    CHECK(root_rise < 0.02f);
    // Without it the entity stays level and the root climbs in the pose (within a cycle).
    const auto [flat, root_climb] = make(false);
    CHECK(std::abs(flat) < 1e-4f);
    CHECK(root_climb > 0.1f);
}
