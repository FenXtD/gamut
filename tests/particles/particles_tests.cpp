// SPDX-License-Identifier: Apache-2.0
// Particle emitter simulation tests (Slice 13).
#include "gamut/particles/particles.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <set>
#include <string>
#include <tuple>

using namespace gamut;
using namespace gamut::particles;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

bool near(float a, float b, float eps = 1e-4f) { return std::abs(a - b) <= eps; }

std::vector<Billboard> billboards_of(Scene& s, Entity e) {
    std::vector<EmitterView> views;
    gather(s, views);
    for (const EmitterView& v : views)
        if (v.entity == e) return {v.billboards.begin(), v.billboards.end()};
    return {};
}

} // namespace

TEST_CASE("rate emission accumulates fractional particles exactly") {
    Scene s;
    const Entity e = s.create("Fx");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 30;
    c.lifetime_min = c.lifetime_max = 100;
    ParticleSystem sys;
    sys.update(s, 0.0f); // start
    for (int i = 0; i < 60; ++i) sys.update(s, 1.0f / 60.0f);
    // 60 frames of 1/60 s at 30/s = 30 particles (+-1 for float accumulation).
    const auto st = status(s, e);
    CHECK(st.valid);
    CHECK(st.alive >= 29);
    CHECK(st.alive <= 30);
    CHECK(sys.stats().emitters == 1);
    CHECK(sys.stats().alive == st.alive);
}

TEST_CASE("bursts, caps, lifetimes and non-looping cycles") {
    Scene s;
    const Entity e = s.create("Burst");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 500;
    c.max_particles = 64;
    c.duration = 1.0f;
    c.loop = false;
    c.lifetime_min = 0.5f;
    c.lifetime_max = 0.5f;
    ParticleSystem sys;
    sys.update(s, 0.0f);
    CHECK(status(s, e).alive == 64); // burst clamped to the cap
    CHECK(sys.stats().spawned == 64);
    sys.update(s, 0.4f);
    CHECK(status(s, e).alive == 64);
    sys.update(s, 0.2f); // age 0.6 > lifetime 0.5
    CHECK(status(s, e).alive == 0);
    CHECK(sys.stats().died == 64);
    sys.update(s, 0.6f); // cycle over: no new burst because loop is off
    CHECK(status(s, e).alive == 0);
    CHECK(status(s, e).finished);

    // Re-fetch: the first update added runtime state, which may move the component in the ECS.
    s.world().get<ParticleEmitterComponent>(e)->loop = true;
    reset(s, e);
    sys.update(s, 0.0f);
    CHECK(status(s, e).alive == 64);
    sys.update(s, 0.6f); // first burst died
    CHECK(status(s, e).alive == 0);
    sys.update(s, 0.5f); // t = 1.1: next cycle bursts again
    CHECK(status(s, e).alive == 64);
    CHECK(status(s, e).emitted == 192); // cumulative across reset()
}

TEST_CASE("emit queues extra particles even when not emitting") {
    Scene s;
    const Entity e = s.create("Dust");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.emitting = false;
    ParticleSystem sys;
    sys.update(s, 0.1f);
    CHECK(status(s, e).alive == 0);
    CHECK(emit(s, e, 12));
    sys.update(s, 0.0f);
    CHECK(status(s, e).alive == 12);
    CHECK_FALSE(emit(s, s.create("Plain"), 3));
    CHECK_FALSE(status(s, s.create("Other")).valid);
}

TEST_CASE("particles integrate gravity and drag and fade over their life") {
    Scene s;
    const Entity e = s.create("Spark");
    s.world().get<scene::Transform>(e)->position = {1, 2, 3};
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 1;
    c.shape = Shape::Point;
    c.angle = 0;
    c.speed_min = c.speed_max = 4;
    c.gravity = {0, -10, 0};
    c.lifetime_min = c.lifetime_max = 1;
    c.size_start = 1;
    c.size_end = 0;
    c.color_start = {1, 0.5f, 0, 1};
    c.color_end = {0, 0, 1, 0};
    c.intensity = 2;
    ParticleSystem sys;
    sys.update(s, 0.0f);
    auto b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    CHECK(near(b[0].position.x, 1));
    CHECK(near(b[0].position.y, 2));
    CHECK(near(b[0].size, 1));
    CHECK(near(b[0].color.r, 2)); // HDR intensity
    CHECK(near(b[0].color.a, 1));
    sys.update(s, 0.5f);
    b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    // Semi-implicit Euler: v = 4 - 10*0.5 = -1, y = 2 + (-1)*0.5.
    CHECK(near(b[0].position.y, 1.5f));
    CHECK(near(b[0].size, 0.5f));
    CHECK(near(b[0].color.a, 0.5f));
    CHECK(near(b[0].color.b, 1.0f)); // 0.5 * intensity 2

    // Drag damps velocity exponentially.
    auto& c2 = *s.world().get<ParticleEmitterComponent>(e);
    c2.gravity = {};
    c2.drag = 2;
    reset(s, e);
    sys.update(s, 0.0f);
    sys.update(s, 0.25f);
    b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    CHECK(near(b[0].position.y, 2 + 4 * std::exp(-0.5f) * 0.25f, 1e-3f));
}

TEST_CASE("emission follows the entity transform; local space follows it afterwards") {
    Scene s;
    const Entity parent = s.create("Rig");
    s.world().get<scene::Transform>(parent)->position = {10, 0, 0};
    const Entity e = s.create("Fx", parent);
    s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 0, 1}, -3.14159265f * 0.5f); // +Y -> +X
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 1;
    c.shape = Shape::Point;
    c.angle = 0;
    c.speed_min = c.speed_max = 1;
    c.lifetime_min = c.lifetime_max = 10;
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 1.0f);
    auto b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    CHECK(near(b[0].position.x, 11, 1e-3f));
    CHECK(near(b[0].position.y, 0, 1e-3f));

    // World space: moving the emitter leaves the particle behind.
    s.world().get<scene::Transform>(parent)->position = {20, 0, 0};
    sys.update(s, 0.0f);
    CHECK(near(billboards_of(s, e)[0].position.x, 11, 1e-3f));
    // Local space: the particle moves with the emitter.
    s.world().get<ParticleEmitterComponent>(e)->world_space = false;
    reset(s, e);
    sys.update(s, 0.0f);
    sys.update(s, 1.0f);
    s.world().get<scene::Transform>(parent)->position = {30, 0, 0};
    sys.update(s, 0.0f);
    CHECK(near(billboards_of(s, e)[0].position.x, 31, 1e-3f));
}

TEST_CASE("shapes stay inside their volume and bounds cover every billboard") {
    for (const Shape shape : {Shape::Point, Shape::Sphere, Shape::Cone, Shape::Box}) {
        Scene s;
        const Entity e = s.create("Fx");
        auto& c = s.world().add<ParticleEmitterComponent>(e);
        c.shape = shape;
        c.rate = 0;
        c.burst = 200;
        c.max_particles = 200;
        c.radius = 0.5f;
        c.box = {2, 1, 0.5f};
        c.speed_min = c.speed_max = 0;
        c.size_start = c.size_end = 0.1f;
        ParticleSystem sys;
        sys.update(s, 0.0f);
        std::vector<EmitterView> views;
        gather(s, views);
        REQUIRE(views.size() == 1);
        REQUIRE(views[0].billboards.size() == 200);
        for (const Billboard& b : views[0].billboards) {
            const Vec3 p = b.position;
            switch (shape) {
            case Shape::Point: CHECK(math::length(p) < 1e-5f); break;
            case Shape::Sphere: CHECK(math::length(p) <= 0.5f + 1e-4f); break;
            case Shape::Cone:
                CHECK(near(p.y, 0));
                CHECK(std::sqrt(p.x * p.x + p.z * p.z) <= 0.5f + 1e-4f);
                break;
            case Shape::Box:
                CHECK(std::abs(p.x) <= 1.0f);
                CHECK(std::abs(p.y) <= 0.5f);
                CHECK(std::abs(p.z) <= 0.25f);
                break;
            case Shape::Hemisphere:
            case Shape::Ring:
            case Shape::Line: break; // covered by the ADR-0346 shape test
            }
            CHECK(views[0].bounds.min.x <= p.x - 0.05f + 1e-5f);
            CHECK(views[0].bounds.max.y >= p.y + 0.05f - 1e-5f);
        }
    }
}

TEST_CASE("cone spread limits directions to the half angle") {
    Scene s;
    const Entity e = s.create("Fx");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.shape = Shape::Point;
    c.angle = 30;
    c.rate = 0;
    c.burst = 256;
    c.speed_min = c.speed_max = 1;
    c.lifetime_min = c.lifetime_max = 10;
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 1.0f);
    const float cos30 = std::cos(30.0f * 3.14159265f / 180.0f);
    float min_cos = 1;
    for (const Billboard& b : billboards_of(s, e)) {
        const float cy = b.position.y / math::length(b.position);
        CHECK(cy >= cos30 - 1e-4f);
        min_cos = std::min(min_cos, cy);
    }
    CHECK(min_cos < 0.95f); // actually spreads
}

TEST_CASE("simulation is deterministic and identical serially or on jobs") {
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        for (int i = 0; i < 24; ++i) {
            const Entity e = s.create("Fx" + std::to_string(i));
            s.world().get<scene::Transform>(e)->position = {static_cast<float>(i), 0, 0};
            auto& c = s.world().add<ParticleEmitterComponent>(e);
            c.seed = static_cast<std::uint32_t>(i + 1);
            c.shape = Shape::Sphere;
            c.rate = 120;
            c.gravity = {0, -3, 0};
            c.drag = 0.5f;
            c.spin_min = -90;
            c.spin_max = 90;
            c.size_variation = 0.5f;
        }
        ParticleSystem sys({.jobs = js, .parallel_threshold = 2});
        for (int f = 0; f < 90; ++f) sys.update(s, 1.0f / 60.0f);
        std::vector<EmitterView> views;
        gather(s, views);
        std::vector<Billboard> all;
        for (const auto& v : views) all.insert(all.end(), v.billboards.begin(), v.billboards.end());
        return all;
    };
    const auto a = run(nullptr);
    const auto b = run(nullptr);
    jobs::JobSystem js(2);
    const auto c = run(&js);
    REQUIRE(!a.empty());
    REQUIRE(a.size() == b.size());
    REQUIRE(a.size() == c.size());
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(Billboard)) == 0);
    CHECK(std::memcmp(a.data(), c.data(), a.size() * sizeof(Billboard)) == 0);
}

TEST_CASE("seed 0 derives distinct streams from entity UUIDs") {
    Scene s;
    const Entity a = s.create("A");
    const Entity b = s.create("B");
    for (const Entity e : {a, b}) {
        auto& c = s.world().add<ParticleEmitterComponent>(e);
        c.rate = 0;
        c.burst = 8;
        c.shape = Shape::Sphere;
    }
    ParticleSystem sys;
    sys.update(s, 0.0f);
    const auto ba = billboards_of(s, a);
    const auto bb = billboards_of(s, b);
    REQUIRE(ba.size() == 8);
    REQUIRE(bb.size() == 8);
    CHECK(std::memcmp(ba.data(), bb.data(), sizeof(Billboard) * 8) != 0);
}

TEST_CASE("emitter components serialize; runtime state is rebuilt") {
    register_components();
    Scene s;
    const Entity e = s.create("Fire");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.shape = Shape::Box;
    c.blend = Blend::Additive;
    c.rate = 42;
    c.color_start = {4, 2, 0.5f, 1};
    c.texture = Uuid::generate();
    c.layer = 3;
    c.flipbook_columns = 4;
    c.flipbook_rows = 2;
    c.flipbook_frames = 6;
    c.flipbook_fps = 12;
    c.flipbook_random_start = true;
    c.velocity_stretch = 0.05f;
    c.trail_lifetime = 0.4f;
    c.trail_max_points = 9;
    c.trail_billboards = false;
    c.visible = false; // ADR-1554
    ParticleSystem sys;
    sys.update(s, 0.5f);
    const std::string text = json::stringify(s.save());
    CHECK(text.find("ParticleEmitter") != std::string::npos);
    Scene loaded;
    REQUIRE(loaded.load(json::parse(text).value()).ok());
    const Entity le = loaded.find_by_name("Fire");
    const auto* lc = loaded.world().get<ParticleEmitterComponent>(le);
    REQUIRE(lc);
    CHECK(lc->shape == Shape::Box);
    CHECK(lc->blend == Blend::Additive);
    CHECK(near(lc->rate, 42));
    CHECK(near(lc->color_start.r, 4));
    CHECK(lc->texture == c.texture);
    CHECK_FALSE(lc->visible);
    CHECK(lc->layer == 3);
    CHECK(lc->flipbook_columns == 4);
    CHECK(lc->flipbook_rows == 2);
    CHECK(lc->flipbook_frames == 6);
    CHECK(near(lc->flipbook_fps, 12));
    CHECK(lc->flipbook_random_start);
    CHECK(near(lc->velocity_stretch, 0.05f));
    CHECK(near(lc->trail_lifetime, 0.4f));
    CHECK(lc->trail_max_points == 9);
    CHECK_FALSE(lc->trail_billboards);
    CHECK(status(loaded, le).alive == 0);

    // Removing the component drops its state; the system installs into a Simulation.
    gameplay::Simulation sim;
    add_particle_systems(sim, sys);
    sim.tick(loaded, 1.0f / 60.0f);
    CHECK(sys.stats().emitters == 1);
    // particles.update is parallel: it touches only the components it declares (ADR-2303).
    for (const auto& d : sim.schedule_diagnostics()) CHECK_MESSAGE(d.find("touches components") == std::string::npos, d);
    loaded.world().remove<ParticleEmitterComponent>(le);
    sim.tick(loaded, 1.0f / 60.0f);
    CHECK(sys.stats().emitters == 0);
}

TEST_CASE("flipbook frames span the life once or loop at a fixed rate") {
    ParticleEmitterComponent c;
    CHECK(flipbook_frame_count(c) == 1);
    CHECK(flipbook_frame(c, 0.7f, 1.0f, 0) == 0);
    c.flipbook_columns = 4;
    c.flipbook_rows = 2;
    CHECK(flipbook_frame_count(c) == 8);
    CHECK(flipbook_frame(c, 0.0f, 1.0f, 0) == 0);
    CHECK(flipbook_frame(c, 0.5f, 1.0f, 0) == 4);
    CHECK(flipbook_frame(c, 0.999f, 1.0f, 0) == 7);
    CHECK(flipbook_frame(c, 1.0f, 1.0f, 0) == 7); // the last frame holds at the end of life
    CHECK(flipbook_frame(c, 0.5f, 1.0f, 6) == 2);  // start offset wraps
    c.flipbook_frames = 5;
    CHECK(flipbook_frame_count(c) == 5);
    CHECK(flipbook_frame(c, 0.999f, 1.0f, 0) == 4);
    c.flipbook_frames = 0;
    c.flipbook_fps = 10;
    CHECK(flipbook_frame(c, 0.25f, 1.0f, 0) == 2);
    CHECK(flipbook_frame(c, 0.85f, 1.0f, 0) == 0); // frame 8 wraps to 0
    c.flipbook_columns = 99;                         // clamped to 15
    CHECK(flipbook_frame_count(c) == 30);

    Billboard b;
    CHECK(flipbook_uv(b) == math::Vec4{0, 0, 1, 1});
    b.grid = 4 * 16 + 2;
    b.frame = 5; // column 1, row 1
    const math::Vec4 uv = flipbook_uv(b);
    CHECK(near(uv.x, 0.25f));
    CHECK(near(uv.y, 0.5f));
    CHECK(near(uv.z, 0.5f));
    CHECK(near(uv.w, 1.0f));
}

TEST_CASE("emitted billboards carry flipbook frames; the option keeps other randomness") {
    const auto run = [](bool flipbook, bool random_start) {
        Scene s;
        const Entity e = s.create("Smoke");
        auto& c = s.world().add<ParticleEmitterComponent>(e);
        c.rate = 0;
        c.burst = 32;
        c.lifetime_min = c.lifetime_max = 1.0f;
        c.seed = 7;
        if (flipbook) {
            c.flipbook_columns = 4;
            c.flipbook_rows = 4;
        }
        c.flipbook_random_start = random_start;
        ParticleSystem sys;
        sys.update(s, 0.0f);
        sys.update(s, 0.3f);
        return billboards_of(s, e);
    };
    const auto plain = run(false, false), book = run(true, false), random = run(true, true);
    REQUIRE(plain.size() == 32);
    REQUIRE(book.size() == 32);
    REQUIRE(random.size() == 32);
    std::set<int> starts;
    for (std::size_t i = 0; i < plain.size(); ++i) {
        CHECK(plain[i].grid == 0);
        CHECK(plain[i].frame == 0);
        CHECK(book[i].grid == 4 * 16 + 4);
        CHECK(book[i].frame == 4); // 0.3 of the life into 16 frames
        CHECK(near(book[i].position.x, plain[i].position.x)); // flipbooks do not change the motion
        CHECK(near(book[i].size, plain[i].size));
        starts.insert(static_cast<int>(random[i].frame));
    }
    CHECK(starts.size() > 4); // random start frames vary per particle
}

TEST_CASE("velocity stretch lengthens moving particles along their motion") {
    Scene s;
    const Entity e = s.create("Sparks");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 8;
    c.shape = Shape::Point;
    c.angle = 0;
    c.speed_min = c.speed_max = 2;
    c.size_start = c.size_end = 0.2f;
    c.lifetime_min = c.lifetime_max = 10;
    c.velocity_stretch = 0.1f;
    // Emit along +X: rotate the entity's +Y axis onto +X.
    s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 0, 1}, -1.5707963f);
    ParticleSystem sys;
    sys.update(s, 0.0f);
    std::vector<EmitterView> views;
    gather(s, views);
    REQUIRE(views.size() == 1);
    REQUIRE(views[0].velocities.size() == 8);
    for (std::size_t i = 0; i < 8; ++i) {
        const Billboard& b = views[0].billboards[i];
        CHECK(near(b.aspect, 1.0f + 2.0f * 0.1f / 0.2f, 1e-3f)); // length 0.2 + 2 m/s x 0.1 s
        CHECK(near(b.rotation, -1.5707963f, 1e-3f));              // up axis turned to +X
        CHECK(near(views[0].velocities[i].x, 2.0f, 1e-3f));
        CHECK(views[0].bounds.max.x - views[0].bounds.min.x >= 0.39f); // bounds cover the streak
    }
    // Without stretch there are no velocities and billboards stay square (`c` moved when the
    // system added its runtime state).
    s.world().get<ParticleEmitterComponent>(e)->velocity_stretch = 0;
    reset(s, e);
    sys.update(s, 0.0f);
    views.clear();
    gather(s, views);
    REQUIRE(views.size() == 1);
    CHECK(views[0].velocities.empty());
    CHECK(views[0].billboards[0].aspect == 0);
}

TEST_CASE("stretched billboards aim along their on-screen motion for a camera") {
    const math::Mat4 front = math::Mat4::look_at({0, 0, 5}, {0, 0, 0}, {0, 1, 0});
    Billboard b;
    b.size = 0.2f;
    b.aspect = 3;
    aim_stretched(b, {1, 0, 0}, front);
    CHECK(near(b.rotation, -1.5707963f, 1e-3f)); // screen right
    CHECK(near(b.aspect, 3.0f, 1e-3f));
    b.aspect = 3;
    aim_stretched(b, {0, -1, 0}, front);
    CHECK(near(std::abs(b.rotation), 3.1415926f, 1e-3f)); // screen down
    b.aspect = 3;
    aim_stretched(b, {0, 0, 1}, front); // straight at the camera: no streak
    CHECK(near(b.aspect, 1.0f));
    b.aspect = 3;
    aim_stretched(b, math::normalize(Vec3{1, 0, 1}), front); // half across the view: shorter streak
    CHECK(near(b.aspect, 1.0f + 2.0f * 0.70710678f, 1e-3f));
    // Seen from above (looking down -Y, screen up = -Z), motion along +X is still screen right
    // and motion along -Z is screen up.
    const math::Mat4 top = math::Mat4::look_at({0, 5, 0}, {0, 0, 0}, {0, 0, -1});
    b.aspect = 3;
    aim_stretched(b, {1, 0, 0}, top);
    CHECK(near(b.rotation, -1.5707963f, 1e-3f));
    b.aspect = 3;
    aim_stretched(b, {0, 0, -1}, top);
    CHECK(near(b.rotation, 0.0f, 1e-3f));
    // Off-centre particles follow the perspective: left of centre, moving up and away from the
    // camera, a particle also drifts toward the centre (view p = (-2, 0, -5), d = (0, 1, -1):
    // screen direction (2, 5)).
    Billboard off;
    off.position = {-2, 0, 0};
    off.size = 0.2f;
    off.aspect = 3;
    aim_stretched(off, math::normalize(Vec3{0, 1, -1}), front);
    CHECK(near(off.rotation, std::atan2(-2.0f, 5.0f), 1e-3f));
}

namespace {

// One particle flying along +X at 1 m/s (gravity off), emitted at the origin.
Entity trail_emitter(Scene& s) {
    const Entity e = s.create("Trail");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 1;
    c.shape = Shape::Point;
    c.angle = 0;
    c.speed_min = c.speed_max = 1;
    c.size_start = c.size_end = 0.2f;
    c.color_start = c.color_end = {1, 0.5f, 0.25f, 0.8f};
    c.lifetime_min = c.lifetime_max = 100;
    c.trail_lifetime = 0.5f;
    c.trail_min_distance = 0.1f;
    c.trail_max_points = 64;
    s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 0, 1}, -1.5707963f);
    return e;
}

EmitterView view_of(Scene& s, std::vector<EmitterView>& views) {
    views.clear();
    gather(s, views);
    REQUIRE(views.size() == 1);
    return views[0];
}

} // namespace

TEST_CASE("trails record points by distance, expire by age and taper toward the tail") {
    Scene s;
    const Entity e = trail_emitter(s);
    ParticleSystem sys;
    std::vector<EmitterView> views;
    sys.update(s, 0.0f); // spawn at the origin: a single point, no strip yet
    CHECK(view_of(s, views).ribbon_strips.empty());
    for (int i = 0; i < 20; ++i) sys.update(s, 0.05f); // 1 s at 1 m/s, a point every 0.1 m
    const EmitterView v = view_of(s, views);
    REQUIRE(v.ribbon_strips.size() == 1);
    const std::uint32_t n = v.ribbon_strips[0];
    REQUIRE(v.ribbon_points.size() == n);
    // Points older than 0.5 s expired: the trail spans about the last half metre.
    CHECK(n >= 5);
    CHECK(n <= 7);
    const RibbonPoint& tail = v.ribbon_points.front();
    const RibbonPoint& head = v.ribbon_points.back();
    CHECK(near(head.position.x, 1.0f, 1e-3f));
    CHECK(head.position.x - tail.position.x <= 0.5f + 1e-3f);
    CHECK(head.position.x - tail.position.x >= 0.35f);
    // Head: full width and alpha, v = 0; tail: tapered by its age.
    CHECK(near(head.v, 0));
    CHECK(near(head.width, 0.2f));
    CHECK(near(head.color.a, 0.8f));
    CHECK(near(head.color.r, 1.0f));
    CHECK(tail.v > 0.6f);
    CHECK(tail.width < head.width * 0.4f);
    CHECK(tail.color.a < 0.8f * 0.4f);
    for (std::uint32_t k = 1; k < n; ++k) {
        CHECK(v.ribbon_points[k].position.x > v.ribbon_points[k - 1].position.x); // tail to head
        CHECK(v.ribbon_points[k].v <= v.ribbon_points[k - 1].v);
    }
    CHECK(v.bounds.min.x <= tail.position.x);
    CHECK(v.bounds.max.x >= head.position.x);
    REQUIRE(v.billboards.size() == 1); // heads drawn by default

    // A full block drops its oldest points; a resize restarts the history.
    s.world().get<ParticleEmitterComponent>(e)->trail_max_points = 3;
    for (int i = 0; i < 10; ++i) sys.update(s, 0.05f);
    const EmitterView w = view_of(s, views);
    REQUIRE(w.ribbon_strips.size() == 1);
    CHECK(w.ribbon_strips[0] <= 4); // three recorded points + the live head
    CHECK(w.ribbon_points.back().position.x - w.ribbon_points.front().position.x <= 0.3f + 1e-3f);

    // Trails switched off: no ribbons.
    s.world().get<ParticleEmitterComponent>(e)->trail_lifetime = 0;
    sys.update(s, 0.05f);
    CHECK(view_of(s, views).ribbon_strips.empty());
}

TEST_CASE("trails follow local-space emitters, survive swap-removal and can draw alone") {
    Scene s;
    const Entity e = trail_emitter(s);
    {
        auto* c = s.world().get<ParticleEmitterComponent>(e);
        c->world_space = false;
        c->trail_billboards = false;
        c->burst = 0;
    }
    ParticleSystem sys;
    std::vector<EmitterView> views;
    sys.update(s, 0.0f);
    // Two particles with different lives: the first dies and the second is swapped into its slot,
    // carrying its own history.
    auto set_life = [&](float life, float speed) {
        auto* c = s.world().get<ParticleEmitterComponent>(e);
        c->lifetime_min = c->lifetime_max = life;
        c->speed_min = c->speed_max = speed;
    };
    set_life(0.3f, 3);
    emit(s, e, 1); // slot 0: fast, dies first
    sys.update(s, 0.0f);
    set_life(100, 1);
    emit(s, e, 1); // slot 1: moved into slot 0 with its history
    sys.update(s, 0.0f);
    for (int i = 0; i < 4; ++i) sys.update(s, 0.1f);
    CHECK(status(s, e).alive == 1);
    s.world().get<scene::Transform>(e)->position = {0, 10, 0}; // the emitter moved: its trails follow
    sys.update(s, 0.1f);
    const EmitterView v = view_of(s, views);
    CHECK(v.billboards.empty()); // trails only
    REQUIRE(v.ribbon_strips.size() == 1);
    for (const RibbonPoint& r : v.ribbon_points) {
        CHECK(near(r.position.y, 10.0f, 1e-3f));
        CHECK(r.position.x <= 0.5f + 1e-3f); // none of the dead fast particle's points
    }
    CHECK(near(v.ribbon_points.back().position.x, 0.5f, 1e-3f));
    CHECK(v.bounds.valid());
    CHECK(v.bounds.min.y > 9.8f);
}

// ---- GPU particles (ADR-0097): CPU bookkeeping, turbulence and the reference kernel ----

namespace {

const GpuEmitterView* gpu_view(Scene& s, Entity e, std::vector<EmitterView>& views) {
    gather(s, views);
    for (const EmitterView& v : views)
        if (v.entity == e) return v.gpu;
    return nullptr;
}

ParticleEmitterComponent& gpu_emitter(Scene& s, Entity e) {
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.gpu = true;
    c.rate = 200;
    c.burst = 0;
    c.max_particles = 64;
    c.lifetime_min = 0.2f;
    c.lifetime_max = 0.6f;
    c.seed = 1234;
    return c;
}

} // namespace

TEST_CASE("gpu emitters keep exact slot bookkeeping and deterministic spawn records") {
    const auto run = [](std::vector<GpuSpawnRecord>& all, std::vector<std::uint32_t>& alive) {
        Scene s;
        const Entity e = s.create("Gpu");
        gpu_emitter(s, e);
        ParticleSystem sys;
        sys.update(s, 0.0f);
        std::uint64_t seen = 0;
        double now = 0;
        for (int f = 0; f < 120; ++f) {
            sys.update(s, 1.0f / 60.0f);
            now += 1.0 / 60.0;
            std::vector<EmitterView> views;
            const GpuEmitterView* v = gpu_view(s, e, views);
            REQUIRE(v != nullptr);
            CHECK(views.front().billboards.empty());
            CHECK(v->capacity == 64);
            CHECK(std::abs(v->time - now) < 1e-5); // float steps summed in double
            // Records are ascending, every live record owns a distinct slot.
            std::set<std::uint32_t> slots;
            std::uint32_t live = 0;
            for (std::size_t i = 0; i < v->records.size(); ++i) {
                const GpuSpawnRecord& r = v->records[i];
                if (i > 0) CHECK(r.index == v->records[i - 1].index + 1);
                CHECK(r.particle.meta[0] < 64);
                CHECK(r.time <= v->time + 1e-12);
                if (r.time + r.particle.life > v->time) {
                    ++live;
                    CHECK(slots.insert(r.particle.meta[0]).second);
                }
                if (r.index >= seen) all.push_back(r);
            }
            CHECK(live == v->alive);
            CHECK(status(s, e).alive == v->alive);
            alive.push_back(v->alive);
            seen = v->spawned;
            CHECK(sys.stats().gpu_emitters == 1);
            CHECK(sys.stats().gpu_alive == v->alive);
        }
    };
    std::vector<GpuSpawnRecord> a, b;
    std::vector<std::uint32_t> alive_a, alive_b;
    run(a, alive_a);
    run(b, alive_b);
    REQUIRE(a.size() == b.size());
    CHECK(a.size() > 100);
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(GpuSpawnRecord)) == 0);
    CHECK(alive_a == alive_b);
    // 200/s with a mean life of 0.4 s wants ~80 live particles: the 64-slot cap holds.
    CHECK(*std::max_element(alive_a.begin(), alive_a.end()) == 64);
}

TEST_CASE("gpu emitters reset, resize, finish and switch back to the CPU") {
    Scene s;
    const Entity e = s.create("Gpu");
    auto& c = gpu_emitter(s, e);
    ParticleSystem sys;
    sys.update(s, 0.0f);
    for (int i = 0; i < 10; ++i) sys.update(s, 0.05f);
    std::vector<EmitterView> views;
    const GpuEmitterView* v = gpu_view(s, e, views);
    REQUIRE(v != nullptr);
    const std::uint32_t gen = v->generation;
    const std::uint64_t instance = v->instance;
    CHECK(v->alive > 0);
    CHECK(views.front().bounds.valid());
    // reset() drops every particle: a new generation the renderer clears on.
    CHECK(reset(s, e));
    sys.update(s, 0.0f);
    v = gpu_view(s, e, views);
    CHECK(v->generation != gen);
    CHECK(v->instance == instance);
    CHECK(status(s, e).alive == 0);
    // A capacity change is also a new generation.
    const std::uint32_t gen2 = v->generation;
    s.world().get<ParticleEmitterComponent>(e)->max_particles = 16;
    sys.update(s, 0.05f);
    v = gpu_view(s, e, views);
    CHECK(v->generation != gen2);
    CHECK(v->capacity == 16);
    CHECK(v->alive <= 16);
    // A non-looping cycle finishes once its last particle has died.
    auto* cc = s.world().get<ParticleEmitterComponent>(e);
    cc->loop = false;
    cc->duration = 0.1f;
    CHECK(reset(s, e));
    for (int i = 0; i < 40 && !status(s, e).finished; ++i) sys.update(s, 0.05f);
    CHECK(status(s, e).finished);
    CHECK(status(s, e).alive == 0);
    // Back on the CPU path the emitter simulates billboards again.
    cc->gpu = false;
    cc->loop = true;
    CHECK(reset(s, e));
    for (int i = 0; i < 5; ++i) sys.update(s, 0.05f);
    views.clear();
    gather(s, views);
    CHECK(views.front().gpu == nullptr);
    CHECK(!views.front().billboards.empty());
    (void)c;
}

TEST_CASE("turbulence is a divergence-free swirling field") {
    ParticleEmitterComponent e;
    e.turbulence = 3;
    e.turbulence_frequency = 0.7f;
    float max_div = 0, mean_mag = 0;
    const float h = 1e-3f;
    int n = 0;
    for (float x = -2; x <= 2; x += 0.9f)
        for (float y = -2; y <= 2; y += 0.8f)
            for (float z = -2; z <= 2; z += 1.1f) {
                const Vec3 p{x, y, z};
                const float ph = 0.37f;
                const float div = (turbulence_at(e, p + Vec3{h, 0, 0}, ph).x - turbulence_at(e, p - Vec3{h, 0, 0}, ph).x +
                                   turbulence_at(e, p + Vec3{0, h, 0}, ph).y - turbulence_at(e, p - Vec3{0, h, 0}, ph).y +
                                   turbulence_at(e, p + Vec3{0, 0, h}, ph).z - turbulence_at(e, p - Vec3{0, 0, h}, ph).z) /
                                  (2 * h);
                max_div = std::max(max_div, std::abs(div));
                mean_mag += math::length(turbulence_at(e, p, ph));
                ++n;
            }
    mean_mag /= static_cast<float>(n);
    MESSAGE("turbulence: mean |a| " << mean_mag << ", max |div| " << max_div);
    CHECK(mean_mag > 0.5f);
    CHECK(max_div < 0.05f); // finite-difference noise only (an exact field has zero divergence)
    // The field evolves with time and is off at zero amplitude.
    CHECK(math::length(turbulence_at(e, {0.3f, 0.2f, 0.1f}, 0.0f) - turbulence_at(e, {0.3f, 0.2f, 0.1f}, 1.0f)) > 0.1f);
    e.turbulence = 0;
    CHECK(math::length(turbulence_at(e, {1, 2, 3}, 0.5f)) == 0.0f);
    // Phase wraps so it stays precise for long-running emitters.
    e.turbulence_speed = 2;
    CHECK(turbulence_phase(e, 1e6) < 6.2832f);
    CHECK(turbulence_phase(e, 1e6) >= 0.0f);
}

TEST_CASE("gpu reference kernel integrates ballistic motion and writes billboards") {
    ParticleEmitterComponent e;
    e.gravity = {0, -10, 0};
    e.drag = 0;
    e.size_start = 1;
    e.size_end = 0;
    e.color_start = {1, 0, 0, 1};
    e.color_end = {0, 0, 1, 0};
    e.intensity = 2;
    GpuParticle p;
    p.velocity = {2, 5, 0};
    p.life = 2;
    p.spin = 1;
    // Integrated in frame-sized pieces, as the GPU does across frames.
    for (int i = 0; i < 60; ++i) gpu_integrate(e, p, 1.0f / 60.0f, i / 60.0);
    CHECK(near(p.age, 1.0f, 1e-4f));
    CHECK(near(p.position.x, 2.0f, 1e-3f));
    CHECK(near(p.velocity.y, -5.0f, 1e-3f));
    CHECK(std::abs(p.position.y - (5.0f - 5.0f)) < 0.2f); // semi-implicit Euler, h = 1/60 s
    CHECK(near(p.rotation, 1.0f, 1e-4f));
    const Billboard b = gpu_billboard(e, p, math::Mat4::identity(), math::Mat4::identity());
    CHECK(near(b.size, 0.5f, 1e-3f));
    CHECK(near(b.color.r, 1.0f, 1e-3f)); // halfway, times intensity 2
    CHECK(near(b.color.b, 1.0f, 1e-3f));
    CHECK(near(b.color.a, 0.5f, 1e-3f));
    gpu_integrate(e, p, 1.5f, 1.0);
    CHECK(gpu_billboard(e, p, math::Mat4::identity(), math::Mat4::identity()).size == 0.0f); // dead
    // Turbulence off leaves the CPU path untouched: the field adds nothing.
    CHECK(math::length(turbulence_at(e, p.position, 0.3f)) == 0.0f);
}

TEST_CASE("sub-emitters burst where source particles die or are born, deterministically") {
    const auto setup = [](Scene& s, Entity& src, Entity& dst) {
        src = s.create("Firework");
        dst = s.create("Sparks");
        s.world().get<scene::Transform>(dst)->position = {5, 0, 0}; // spawns follow the events, not this
        auto& c = s.world().add<ParticleEmitterComponent>(src);
        c.rate = 0;
        c.burst = 10;
        c.shape = Shape::Point;
        c.angle = 30;
        c.speed_min = c.speed_max = 2;
        c.lifetime_min = c.lifetime_max = 0.5f;
        c.sub_emitter = s.uuid(dst);
        c.sub_emitter_count = 3;
        c.sub_emitter_inherit_velocity = 0.5f;
        auto& t = s.world().add<ParticleEmitterComponent>(dst);
        t.rate = 0;
        t.shape = Shape::Point;
        t.speed_min = t.speed_max = 0;
        t.lifetime_min = t.lifetime_max = 10;
    };
    Scene s;
    Entity src, dst;
    setup(s, src, dst);
    ParticleSystem sys;
    sys.update(s, 0.0f);
    CHECK(status(s, src).alive == 10);
    sys.update(s, 0.25f);
    CHECK(sys.stats().sub_emitter_events == 0);
    sys.update(s, 0.25f); // age 0.5: every source particle dies
    CHECK(status(s, src).alive == 0);
    CHECK(sys.stats().sub_emitter_events == 10);
    CHECK(sys.stats().sub_emitter_dropped == 0);
    CHECK(status(s, dst).alive == 0); // delivered on the target's next update
    sys.update(s, 0.0f);
    CHECK(status(s, dst).alive == 30);
    CHECK(sys.stats().spawned == 30);
    // Speed 2 for 0.5 s from the origin: every spark starts 1 m out, within the 30 degree cone.
    const auto sparks = billboards_of(s, dst);
    REQUIRE(sparks.size() == 30);
    for (const Billboard& b : sparks) {
        CHECK(near(math::length(b.position), 1.0f, 1e-3f));
        CHECK(b.position.y >= std::cos(30.0f * 3.14159265f / 180.0f) - 1e-3f);
    }
    // Inherited velocity (0.5 x 2 m/s outward) moves them a further 0.1 m in 0.1 s.
    sys.update(s, 0.1f);
    for (const Billboard& b : billboards_of(s, dst)) CHECK(near(math::length(b.position), 1.1f, 1e-3f));

    // Birth trigger, a chain (sparks -> embers on birth) and a self-reference that is dropped.
    const auto run = [&](jobs::JobSystem* js) {
        Scene sc;
        Entity a, b;
        setup(sc, a, b);
        const Entity embers = sc.create("Embers");
        auto& ec = sc.world().add<ParticleEmitterComponent>(embers);
        ec.rate = 0;
        ec.shape = Shape::Sphere;
        ec.lifetime_min = 0.2f;
        ec.lifetime_max = 0.6f;
        auto* bc = sc.world().get<ParticleEmitterComponent>(b);
        bc->sub_emitter = sc.uuid(embers);
        bc->sub_emitter_trigger = SubEmitterTrigger::Birth;
        bc->sub_emitter_count = 2;
        auto* ac = sc.world().get<ParticleEmitterComponent>(a);
        ac->rate = 40;
        ac->loop = true;
        const Entity self = sc.create("Self");
        auto& sf = sc.world().add<ParticleEmitterComponent>(self);
        sf.rate = 30;
        sf.lifetime_min = sf.lifetime_max = 0.1f;
        sf.sub_emitter = sc.uuid(self);
        std::uint32_t seed = 1; // UUIDs differ between runs: fix the streams
        sc.world().each<ParticleEmitterComponent>([&](Entity, ParticleEmitterComponent& pc) { pc.seed = seed++; });
        ParticleSystem ps({.jobs = js, .parallel_threshold = 2});
        std::uint32_t events = 0, dropped = 0;
        for (int f = 0; f < 90; ++f) {
            ps.update(sc, 1.0f / 60.0f);
            events += ps.stats().sub_emitter_events;
            dropped += ps.stats().sub_emitter_dropped;
        }
        CHECK(events > 0);
        CHECK(dropped > 0); // the self-targeting emitter
        CHECK(status(sc, embers).alive > 0);
        CHECK(status(sc, self).alive <= 4);
        std::vector<Billboard> all = billboards_of(sc, b);
        const auto e2 = billboards_of(sc, embers);
        all.insert(all.end(), e2.begin(), e2.end());
        return all;
    };
    const auto x = run(nullptr);
    jobs::JobSystem js(2);
    const auto y = run(&js);
    REQUIRE(!x.empty());
    REQUIRE(x.size() == y.size());
    CHECK(std::memcmp(x.data(), y.data(), x.size() * sizeof(Billboard)) == 0);
}

TEST_CASE("sub-emitters feed GPU and local-space targets; missing targets are counted") {
    Scene s;
    const Entity src = s.create("Src");
    const Entity dst = s.create("GpuDst");
    const Entity loc = s.create("LocalDst");
    s.world().get<scene::Transform>(loc)->position = {0, 3, 0};
    auto& c = s.world().add<ParticleEmitterComponent>(src);
    c.rate = 0;
    c.burst = 4;
    c.shape = Shape::Point;
    c.speed_min = c.speed_max = 0;
    c.lifetime_min = c.lifetime_max = 0.1f;
    c.sub_emitter = s.uuid(dst);
    c.sub_emitter_count = 5;
    auto& g = s.world().add<ParticleEmitterComponent>(dst);
    g.gpu = true;
    g.shape = Shape::Point;
    g.rate = 0;
    g.max_particles = 64;
    g.speed_min = g.speed_max = 0;
    g.lifetime_min = g.lifetime_max = 5;
    auto& l = s.world().add<ParticleEmitterComponent>(loc);
    l.rate = 0;
    l.shape = Shape::Point;
    l.world_space = false;
    l.speed_min = l.speed_max = 0;
    l.lifetime_min = l.lifetime_max = 5;
    s.world().get<scene::Transform>(src)->position = {1, 0, 0};
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 0.2f); // all four die at (1, 0, 0)
    CHECK(sys.stats().sub_emitter_events == 4);
    sys.update(s, 0.0f);
    std::vector<EmitterView> views;
    gather(s, views);
    const GpuEmitterView* v = nullptr;
    for (const auto& ev : views)
        if (ev.entity == dst) v = ev.gpu;
    REQUIRE(v != nullptr);
    CHECK(v->alive == 20);
    REQUIRE(v->records.size() == 20);
    for (const GpuSpawnRecord& r : v->records) {
        CHECK(near(r.particle.position.x, 1.0f));
        CHECK(near(r.particle.position.y, 0.0f));
    }

    // Retarget to the local-space emitter: particles are stored relative to it, drawn in world space.
    s.world().get<ParticleEmitterComponent>(src)->sub_emitter = s.uuid(loc);
    reset(s, src);
    sys.update(s, 0.0f);
    sys.update(s, 0.2f);
    sys.update(s, 0.0f);
    const auto lb = billboards_of(s, loc);
    REQUIRE(lb.size() == 20);
    for (const Billboard& b : lb) {
        CHECK(near(b.position.x, 1.0f));
        CHECK(near(b.position.y, 0.0f));
    }
    s.world().get<scene::Transform>(loc)->position = {0, 4, 0}; // local-space particles follow it
    sys.update(s, 0.0f);
    for (const Billboard& b : billboards_of(s, loc)) CHECK(near(b.position.y, 1.0f));

    // A target that no longer exists drops the events.
    s.world().get<ParticleEmitterComponent>(src)->sub_emitter = Uuid::generate();
    reset(s, src);
    sys.update(s, 0.0f);
    sys.update(s, 0.2f);
    CHECK(sys.stats().sub_emitter_events == 0);
    CHECK(sys.stats().sub_emitter_dropped == 4);
}

TEST_CASE("over-life colour gradients and size curves replace the linear ramps (ADR-0209)") {
    ParticleEmitterComponent e;
    e.size_start = 2;
    e.size_end = 0;
    e.color_start = {1, 0, 0, 1};
    e.color_end = {0, 0, 1, 0};
    // Empty curves keep the old linear behaviour exactly.
    CHECK(near(size_at(e, 0.25f), 1.5f));
    CHECK(near(color_at(e, 0.25f).r, 0.75f));
    CHECK(near(max_size(e), 2));
    // Fire: white -> orange -> transparent dark red, with a step at 0.8.
    e.color_over_life = {{0.0f, {1, 1, 1, 1}}, {0.4f, {1, 0.5f, 0, 1}}, {0.8f, {0.5f, 0, 0, 0.6f}}, {0.8f, {0.2f, 0, 0, 0.3f}}, {1.0f, {0, 0, 0, 0}}};
    CHECK(near(color_at(e, -1).g, 1));       // before the first key: held
    CHECK(near(color_at(e, 0.2f).g, 0.75f)); // halfway to the second key
    CHECK(near(color_at(e, 0.6f).r, 0.75f));
    CHECK(near(color_at(e, 0.8f).r, 0.5f));  // equal times step: t == 0.8 hits the first
    CHECK(near(color_at(e, 0.9f).r, 0.1f));
    CHECK(near(color_at(e, 2).a, 0));        // after the last key: held
    // Size: pops to 3x, then settles at 1x.
    e.size_over_life = {{0.0f, 0.5f}, {0.1f, 3.0f}, {1.0f, 1.0f}};
    CHECK(near(size_at(e, 0.05f), 2 * 1.75f));
    CHECK(near(size_at(e, 0.55f), 2 * 2.0f));
    CHECK(near(size_at(e, 1.0f), 2));
    CHECK(near(max_size(e), 6));
    // Only kMaxCurveKeys keys count, in both lookups.
    std::vector<math::Vec2> many;
    for (int i = 0; i < 12; ++i) many.push_back({static_cast<float>(i) / 11.0f, static_cast<float>(i)});
    e.size_over_life = many;
    CHECK(near(size_at(e, 1.0f), 2 * 7.0f));
    CHECK(near(max_size(e), 14));
}

TEST_CASE("emitters draw billboards through the over-life curves; curves serialize") {
    register_components();
    Scene s;
    const Entity e = s.create("Smoke");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 1;
    c.shape = Shape::Point;
    c.speed_min = c.speed_max = 0;
    c.lifetime_min = c.lifetime_max = 1;
    c.size_start = 1;
    c.intensity = 2;
    c.color_over_life = {{0, {0, 0, 0, 0}}, {0.5f, {1, 0.5f, 0.25f, 1}}, {1, {0, 0, 0, 0}}};
    c.size_over_life = {{0, 0}, {0.5f, 4}};
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 0.25f);
    auto b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    CHECK(near(b[0].size, 2));
    CHECK(near(b[0].color.r, 1)); // 0.5 x intensity 2
    CHECK(near(b[0].color.a, 0.5f));
    sys.update(s, 0.5f);
    b = billboards_of(s, e);
    REQUIRE(b.size() == 1);
    CHECK(near(b[0].size, 4)); // held after the last point
    CHECK(near(b[0].color.g, 0.5f));
    std::vector<EmitterView> views;
    gather(s, views);
    REQUIRE(views.size() == 1);
    CHECK(views[0].bounds.valid());

    const auto keys = s.world().get<ParticleEmitterComponent>(e)->color_over_life;
    CHECK(keys.size() == 3);
    const std::string text = json::stringify(s.save());
    CHECK(text.find("color_over_life") != std::string::npos);
    Scene loaded;
    REQUIRE(loaded.load(json::parse(text).value()).ok());
    const auto* lc = loaded.world().get<ParticleEmitterComponent>(loaded.find_by_name("Smoke"));
    REQUIRE(lc);
    CHECK(lc->color_over_life == keys);
    CHECK(lc->size_over_life.size() == 2);
    CHECK(near(lc->size_over_life[1].y, 4));
    // Malformed keys are rejected with the field named; four numbers mean opaque rgb.
    const auto* schema = scene::find_schema("ParticleEmitter");
    REQUIRE(schema);
    ParticleEmitterComponent tmp;
    auto bad = json::parse(R"({"color_over_life": [[0, 1, 1]]})");
    REQUIRE(bad.ok());
    const auto st = schema->load(&tmp, bad.value());
    CHECK_FALSE(st.ok());
    auto rgb = json::parse(R"({"color_over_life": [[0.5, 1, 0, 0]]})");
    REQUIRE(schema->load(&tmp, rgb.value()).ok());
    REQUIRE(tmp.color_over_life.size() == 1);
    CHECK(near(tmp.color_over_life[0].color.a, 1));
}

TEST_CASE("gpu reference billboards use the over-life curves") {
    ParticleEmitterComponent e;
    e.gpu = true;
    e.size_start = 0.5f;
    e.color_over_life = {{0, {1, 1, 0, 1}}, {1, {0, 0, 1, 0}}};
    e.size_over_life = {{0, 1}, {1, 3}};
    GpuParticle p;
    p.age = 0.5f;
    p.life = 2;
    p.size_scale = 1;
    const Billboard b = gpu_billboard(e, p, math::Mat4::identity(), math::Mat4::identity());
    CHECK(near(b.size, 0.5f * 1.5f));
    CHECK(near(b.color.r, 0.75f));
    CHECK(near(b.color.a, 0.75f));
}

namespace {

Entity lod_emitter(Scene& s, const char* name, Vec3 at) {
    const Entity e = s.create(name);
    s.world().get<scene::Transform>(e)->position = at;
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 120;
    c.max_particles = 4096;
    c.lifetime_min = c.lifetime_max = 0.5f;
    c.shape = Shape::Point;
    c.speed_min = c.speed_max = 1;
    c.gravity = {0, -2, 0};
    return e;
}

ParticleEmitterComponent& emitter_of(Scene& s, Entity e) { return *s.world().get<ParticleEmitterComponent>(e); }

} // namespace

TEST_CASE("particle LOD: distant emitters update less often, spawn less and keep correct lifetimes (ADR-0210)") {
    Scene s;
    const Entity near_e = lod_emitter(s, "Near", {0, 0, 0});
    const Entity far_e = lod_emitter(s, "Far", {100, 0, 0});
    for (const Entity e : {near_e, far_e}) {
        emitter_of(s, e).lod_distance = 50;
        emitter_of(s, e).lod_rate = 10;
        emitter_of(s, e).lod_spawn_scale = 0.5f;
    }
    s.update_transforms();
    ParticleSystem sys;
    // No cameras in the scene and no viewers set: everything at full rate.
    sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().viewers == 0);
    CHECK(status(s, far_e).lod == Lod::Full);
    CHECK(status(s, far_e).viewer_distance < 0);
    reset(s, near_e);
    reset(s, far_e);

    const ParticleViewer eye{{0, 0, 5}, {}, false};
    sys.set_viewers(std::span(&eye, 1));
    std::uint32_t skipped = 0, steps = 0;
    for (int f = 0; f < 120; ++f) { // two seconds
        sys.update(s, 1.0f / 60.0f);
        skipped += sys.stats().lod_skipped;
        steps += status(s, far_e).lod == Lod::Throttled && sys.stats().lod_skipped == 0;
    }
    CHECK(status(s, near_e).lod == Lod::Full);
    CHECK(status(s, far_e).lod == Lod::Throttled);
    CHECK(std::abs(status(s, far_e).viewer_distance - std::sqrt(100.0f * 100.0f + 25.0f)) < 1e-2f);
    CHECK(sys.stats().lod_throttled == 1);
    CHECK(sys.stats().lod_full == 1);
    MESSAGE("throttled emitter: " << steps << " updates and " << skipped << " skipped in 120 frames");
    CHECK(steps >= 19);
    CHECK(steps <= 21); // 10 updates per second
    CHECK(skipped >= 99);
    // Half the rate: 120/s for 2 s at full rate (240) against about 120 throttled.
    const auto near_emitted = status(s, near_e).emitted, far_emitted = status(s, far_e).emitted;
    MESSAGE("emitted: near " << near_emitted << ", far " << far_emitted);
    CHECK(near_emitted >= 239);
    CHECK(far_emitted >= 115);
    CHECK(far_emitted <= 124);
    // Lifetimes follow elapsed time: with 0.5 s lives at 60 particles/s about 30 stay alive.
    CHECK(status(s, far_e).alive >= 25);
    CHECK(status(s, far_e).alive <= 36);
    // Bursts are scaled too.
    auto& fc = emitter_of(s, far_e);
    fc.burst = 40;
    fc.duration = 10;
    fc.loop = false;
    fc.rate = 0;
    reset(s, far_e);
    const auto before = status(s, far_e).emitted;
    for (int f = 0; f < 12; ++f) sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, far_e).emitted - before == 20);
}

TEST_CASE("particle LOD: emitters beyond cull_distance drop their particles and wake up on return") {
    Scene s;
    const Entity e = lod_emitter(s, "Torch", {0, 0, 0});
    emitter_of(s, e).cull_distance = 60;
    emitter_of(s, e).burst = 10;
    s.update_transforms();
    ParticleSystem sys;
    ParticleViewer eye{{0, 0, 10}, {}, false};
    sys.set_viewers(std::span(&eye, 1));
    for (int f = 0; f < 30; ++f) sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).alive > 20);
    eye.position = {0, 0, 80};
    sys.set_viewers(std::span(&eye, 1));
    sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).lod == Lod::Culled);
    CHECK(status(s, e).alive == 0);
    CHECK(billboards_of(s, e).empty());
    const auto emitted = status(s, e).emitted;
    for (int f = 0; f < 30; ++f) sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).emitted == emitted); // asleep
    CHECK(sys.stats().lod_culled == 1);
    emit(s, e, 5); // queued requests wait while culled
    eye.position = {0, 0, 10};
    sys.set_viewers(std::span(&eye, 1));
    sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).lod == Lod::Full);
    CHECK(status(s, e).alive >= 10); // the cycle restarted with its burst
    // GPU emitters: culling bumps the generation so the renderer drops their GPU particles.
    emitter_of(s, e).gpu = true;
    for (int f = 0; f < 10; ++f) sys.update(s, 1.0f / 60.0f);
    std::vector<EmitterView> views;
    gather(s, views);
    REQUIRE(views.size() == 1);
    REQUIRE(views[0].gpu);
    const auto generation = views[0].gpu->generation;
    eye.position = {0, 0, 80};
    sys.set_viewers(std::span(&eye, 1));
    sys.update(s, 1.0f / 60.0f);
    views.clear();
    gather(s, views);
    REQUIRE(views.size() == 1);
    CHECK(views[0].gpu->generation != generation);
    CHECK(views[0].gpu->alive == 0);
}

TEST_CASE("particle LOD: off-screen emitters pause or throttle using the scene's primary cameras") {
    Scene s;
    const Entity cam = s.create("Camera");
    s.world().add<scene::CameraComponent>(cam); // at the origin looking down -Z
    const Entity ahead = lod_emitter(s, "Ahead", {0, 0, -10});
    const Entity behind = lod_emitter(s, "Behind", {0, 0, 10});
    const Entity behind_throttled = lod_emitter(s, "BehindThrottled", {2, 0, 10});
    emitter_of(s, ahead).offscreen = Offscreen::Pause;
    emitter_of(s, behind).offscreen = Offscreen::Pause;
    emitter_of(s, behind_throttled).offscreen = Offscreen::Throttle;
    emitter_of(s, behind_throttled).lod_rate = 20;
    s.update_transforms();
    ParticleSystem sys;
    for (int f = 0; f < 30; ++f) sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().viewers == 1);
    CHECK(status(s, ahead).lod == Lod::Full);
    CHECK(status(s, ahead).alive > 0);
    CHECK(status(s, behind).lod == Lod::Paused);
    CHECK(status(s, behind).alive == 0);
    CHECK(status(s, behind_throttled).lod == Lod::Throttled);
    CHECK(sys.stats().lod_paused == 1);
    // Turn the camera around: the paused emitter starts, the visible one freezes in place.
    const auto frozen = billboards_of(s, ahead);
    s.world().get<scene::Transform>(cam)->rotation = math::Quat::axis_angle({0, 1, 0}, math::kPi);
    s.update_transforms();
    sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, behind).lod == Lod::Full);
    CHECK(status(s, behind).alive > 0);
    CHECK(status(s, ahead).lod == Lod::Paused);
    sys.update(s, 0.1f);
    const auto still = billboards_of(s, ahead);
    REQUIRE(still.size() == frozen.size());
    for (std::size_t i = 0; i < still.size(); ++i) CHECK(still[i].position.y == frozen[i].position.y);
    // A non-primary camera is ignored.
    s.world().get<scene::CameraComponent>(cam)->primary = false;
    sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().viewers == 0);
    CHECK(status(s, ahead).lod == Lod::Full);
}

TEST_CASE("particle LOD: results are identical serially and on jobs; fields serialize") {
    register_components();
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        std::vector<Entity> es;
        for (int i = 0; i < 12; ++i) {
            const Entity e = lod_emitter(s, "E", {static_cast<float>(i) * 15.0f, 0, 0});
            emitter_of(s, e).seed = 7 + static_cast<std::uint32_t>(i);
            emitter_of(s, e).lod_distance = 40;
            emitter_of(s, e).cull_distance = 140;
            emitter_of(s, e).lod_rate = 12;
            es.push_back(e);
        }
        s.update_transforms();
        ParticleSystem sys({.jobs = js, .parallel_threshold = 2});
        ParticleViewer eye{{0, 0, 0}, {}, false};
        sys.set_viewers(std::span(&eye, 1));
        std::vector<float> out;
        for (int f = 0; f < 90; ++f) {
            eye.position.x = static_cast<float>(f);
            sys.set_viewers(std::span(&eye, 1));
            sys.update(s, 1.0f / 60.0f);
        }
        for (const Entity e : es)
            for (const auto& b : billboards_of(s, e)) out.push_back(b.position.x + b.position.y * 3 + b.size);
        return out;
    };
    jobs::JobSystem js(2);
    const auto serial = run(nullptr), parallel = run(&js);
    REQUIRE(serial.size() == parallel.size());
    CHECK(std::memcmp(serial.data(), parallel.data(), serial.size() * sizeof(float)) == 0);

    Scene s;
    const Entity e = lod_emitter(s, "Saved", {});
    auto& c = emitter_of(s, e);
    c.cull_distance = 80;
    c.lod_distance = 30;
    c.lod_rate = 8;
    c.lod_spawn_scale = 0.25f;
    c.offscreen = Offscreen::Throttle;
    Scene loaded;
    REQUIRE(loaded.load(json::parse(json::stringify(s.save())).value()).ok());
    const auto& lc = *loaded.world().get<ParticleEmitterComponent>(loaded.find_by_name("Saved"));
    CHECK(near(lc.cull_distance, 80));
    CHECK(near(lc.lod_distance, 30));
    CHECK(near(lc.lod_rate, 8));
    CHECK(near(lc.lod_spawn_scale, 0.25f));
    CHECK(lc.offscreen == Offscreen::Throttle);
}

TEST_CASE("particle speed and spin curves over life scale motion and rotation (ADR-0211)") {
    const auto run = [](std::vector<math::Vec2> speed, std::vector<math::Vec2> spin, int frames, bool stretch = false) {
        Scene s;
        const Entity e = s.create("Spark");
        auto& c = s.world().add<ParticleEmitterComponent>(e);
        c.rate = 0;
        c.burst = 1;
        c.duration = 5;
        c.loop = false;
        c.shape = Shape::Point;
        c.angle = 0;
        c.speed_min = c.speed_max = 2;
        c.lifetime_min = c.lifetime_max = 1;
        c.spin_min = c.spin_max = 90;
        c.seed = 5;
        c.velocity_stretch = stretch ? 0.1f : 0.0f; // stretched billboards aim along motion instead of spinning
        c.speed_over_life = std::move(speed);
        c.spin_over_life = std::move(spin);
        s.update_transforms();
        ParticleSystem sys;
        for (int f = 0; f < frames; ++f) sys.update(s, 1.0f / 60.0f);
        const auto b = billboards_of(s, e);
        REQUIRE(b.size() == 1);
        return b[0];
    };
    const Billboard plain = run({}, {}, 54, true);
    // Moves at full speed for the first half of its life, then stops (a step at t = 0.5).
    const Billboard stopping = run({{0, 1}, {0.5f, 1}, {0.5f, 0}}, {}, 54, true);
    MESSAGE("travelled: plain " << math::length(plain.position) << " m, stopping " << math::length(stopping.position) << " m");
    CHECK(math::length(plain.position) > 1.7f);
    CHECK(std::abs(math::length(stopping.position) - 1.0f) < 0.06f);
    CHECK(stopping.aspect <= 1.0f); // stopped: no velocity stretch left
    CHECK(plain.aspect > 1.5f);
    // Constant 2x spin doubles the rotation; a spin curve to 0 stops it.
    const float r1 = run({}, {}, 30).rotation, r2 = run({}, {{0, 2}, {1, 2}}, 30).rotation;
    const float r0 = run({}, {}, 1).rotation;
    CHECK(r1 - r0 > 0.5f);
    CHECK(std::abs((r2 - r0) - 2 * (r1 - r0)) < 0.06f); // the first frame spins at the base rate either way
    const float settled_a = run({}, {{0, 1}, {0.25f, 0}}, 30).rotation, settled_b = run({}, {{0, 1}, {0.25f, 0}}, 50).rotation;
    CHECK(std::abs(settled_a - settled_b) < 1e-5f);
    // Helpers and the reference kernel follow the same curves.
    ParticleEmitterComponent e;
    CHECK(speed_at(e, 0.3f) == 1.0f);
    CHECK(spin_at(e, 0.3f) == 1.0f);
    CHECK(max_speed_scale(e) == 1.0f);
    e.speed_over_life = {{0, 3}, {1, -0.5f}};
    CHECK(near(speed_at(e, 0.5f), 1.25f));
    CHECK(near(max_speed_scale(e), 3));
    GpuParticle p;
    p.life = 1;
    p.velocity = {1, 0, 0};
    gpu_integrate(e, p, 0.01f, 0);
    CHECK(near(p.position.x, 0.03f));
    // Round trip through a scene file.
    register_components();
    Scene sc;
    const Entity se = sc.create("Saved");
    auto& c = sc.world().add<ParticleEmitterComponent>(se);
    c.speed_over_life = {{0, 2}, {1, 0.5f}};
    c.spin_over_life = {{0.5f, 0}};
    Scene loaded;
    REQUIRE(loaded.load(json::parse(json::stringify(sc.save())).value()).ok());
    const auto& lc = *loaded.world().get<ParticleEmitterComponent>(loaded.find_by_name("Saved"));
    REQUIRE(lc.speed_over_life.size() == 2);
    CHECK(near(lc.speed_over_life[1].y, 0.5f));
    REQUIRE(lc.spin_over_life.size() == 1);
}

TEST_CASE("particle budget: the nearest emitters keep spawning, distant ones wait, GPU emitters are exempt (ADR-0213)") {
    const auto make = [](Scene& s, const char* name, Vec3 at) {
        const Entity e = lod_emitter(s, name, at);
        auto& c = emitter_of(s, e);
        c.rate = 300;
        c.lifetime_min = c.lifetime_max = 0.5f;
        c.max_particles = 1000;
        return e;
    };
    Scene s;
    const Entity a = make(s, "A", {0, 0, 0});
    const Entity b = make(s, "B", {40, 0, 0});
    const Entity g = make(s, "Gpu", {80, 0, 0});
    emitter_of(s, g).gpu = true;
    s.update_transforms();
    ParticleSystem sys({.max_cpu_particles = 120});
    ParticleViewer eye{{0, 0, 2}, {}, false};
    sys.set_viewers(std::span(&eye, 1));
    std::uint32_t worst = 0;
    for (int f = 0; f < 60; ++f) {
        sys.update(s, 1.0f / 60.0f);
        worst = std::max(worst, status(s, a).alive + status(s, b).alive);
    }
    MESSAGE("budget 120: A " << status(s, a).alive << ", B " << status(s, b).alive << ", GPU " << status(s, g).alive << ", worst CPU total "
                             << worst << ", denied " << sys.stats().budget_denied);
    CHECK(worst <= 120);
    CHECK(status(s, a).alive >= 110); // the nearest emitter gets its steady state (150 wanted, 120 allowed)
    CHECK(status(s, b).alive <= 10);
    CHECK(status(s, b).budget_limited);
    CHECK(sys.stats().budget_limited >= 1);
    CHECK(sys.stats().budget_denied > 0);
    CHECK(status(s, g).alive >= 140); // GPU emitter unaffected
    CHECK_FALSE(status(s, g).budget_limited);
    // The viewer walks over to B: B takes the room as A's particles die out.
    eye.position = {40, 0, 2};
    sys.set_viewers(std::span(&eye, 1));
    for (int f = 0; f < 60; ++f) {
        sys.update(s, 1.0f / 60.0f);
        worst = std::max(worst, status(s, a).alive + status(s, b).alive);
    }
    CHECK(worst <= 120);
    CHECK(status(s, b).alive >= 110);
    CHECK(status(s, a).alive <= 10);
    // Without a budget both run freely (300/s for 0.5 s each).
    ParticleSystem free_sys;
    free_sys.set_viewers(std::span(&eye, 1));
    reset(s, a);
    reset(s, b);
    for (int f = 0; f < 60; ++f) free_sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, a).alive >= 140);
    CHECK(status(s, b).alive >= 140);
    CHECK(free_sys.stats().budget_limited == 0);
}

TEST_CASE("particle budget: identical serially and on jobs") {
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        std::vector<Entity> es;
        for (int i = 0; i < 10; ++i) {
            const Entity e = lod_emitter(s, "E", {static_cast<float>((i * 7) % 10) * 5.0f, 0, 0});
            emitter_of(s, e).seed = 3 + static_cast<std::uint32_t>(i);
            emitter_of(s, e).rate = 200;
            es.push_back(e);
        }
        s.update_transforms();
        ParticleSystem sys({.jobs = js, .parallel_threshold = 2, .max_cpu_particles = 300});
        ParticleViewer eye{{0, 0, 0}, {}, false};
        std::vector<float> out;
        std::uint32_t worst = 0;
        for (int f = 0; f < 90; ++f) {
            eye.position.x = static_cast<float>(f) * 0.5f;
            sys.set_viewers(std::span(&eye, 1));
            sys.update(s, 1.0f / 60.0f);
            worst = std::max(worst, sys.stats().alive);
        }
        CHECK(worst <= 300);
        for (const Entity e : es)
            for (const auto& bb : billboards_of(s, e)) out.push_back(bb.position.x + bb.position.y * 3 + bb.size);
        return out;
    };
    jobs::JobSystem js(2);
    const auto serial = run(nullptr), parallel = run(&js);
    REQUIRE(serial.size() == parallel.size());
    CHECK(serial.size() > 200);
    CHECK(std::memcmp(serial.data(), parallel.data(), serial.size() * sizeof(float)) == 0);
}

namespace {
std::vector<math::Mat4> mesh_transforms_of(Scene& s, Entity e, bool* has_billboards = nullptr) {
    std::vector<EmitterView> views;
    gather(s, views);
    for (const EmitterView& v : views)
        if (v.entity == e) {
            if (has_billboards) *has_billboards = !v.billboards.empty() || v.gpu != nullptr;
            return {v.mesh_transforms.begin(), v.mesh_transforms.end()};
        }
    return {};
}
} // namespace

TEST_CASE("mesh particles: one transform per particle at its position and size, tumbling, CPU-simulated (ADR-0215)") {
    register_components();
    Scene s;
    const Entity e = s.create("Debris");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 20;
    c.lifetime_min = c.lifetime_max = 10;
    c.speed_min = c.speed_max = 0;
    c.size_start = c.size_end = 0.5f;
    c.spin_min = c.spin_max = 90; // degrees per second
    c.seed = 3;
    c.gpu = true; // ignored: mesh emitters are CPU-simulated
    c.mesh_primitive = "cube";
    CHECK(has_mesh(c));
    CHECK_FALSE(simulated_on_gpu(c));
    ParticleSystem sys;
    sys.update(s, 0.0f);
    bool has_billboards = true;
    const auto t0 = mesh_transforms_of(s, e, &has_billboards);
    REQUIRE(t0.size() == 20);
    CHECK_FALSE(has_billboards);
    CHECK(sys.stats().gpu_emitters == 0);
    std::set<int> axes;
    for (const math::Mat4& m : t0) {
        // Uniform scale 0.5 (columns of length 0.5), orthogonal rotation.
        for (int k = 0; k < 3; ++k) CHECK(near(math::length(Vec3{m[k].x, m[k].y, m[k].z}), 0.5f, 1e-4f));
        CHECK(near(math::dot(Vec3{m[0].x, m[0].y, m[0].z}, Vec3{m[1].x, m[1].y, m[1].z}), 0.0f, 1e-4f));
        CHECK(math::length(Vec3{m[3].x, m[3].y, m[3].z}) <= 0.2f); // at the particle (default cone base radius 0.1)
        axes.insert(static_cast<int>(std::round(m[1].y * 8))); // orientations differ between particles
    }
    CHECK(axes.size() > 3);
    // Spin turns each mesh about its own axis: 1 s at 90 deg/s changes every orientation, keeps positions.
    sys.update(s, 1.0f);
    const auto t1 = mesh_transforms_of(s, e);
    REQUIRE(t1.size() == 20);
    for (std::size_t i = 0; i < t1.size(); ++i) {
        CHECK(near(t1[i][3].x, t0[i][3].x));
        CHECK(math::length(Vec3{t1[i][1].x - t0[i][1].x, t1[i][1].y - t0[i][1].y, t1[i][1].z - t0[i][1].z}) > 0.05f);
    }
    // Without a mesh the same emitter draws billboards again (on the GPU path, as authored).
    s.world().get<ParticleEmitterComponent>(e)->mesh_primitive.clear();
    s.world().get<ParticleEmitterComponent>(e)->gpu = false;
    sys.update(s, 0.0f);
    CHECK(mesh_transforms_of(s, e, &has_billboards).empty());
    CHECK(has_billboards);
}

TEST_CASE("mesh particles: stretched emitters point +Y along the motion; fields serialize") {
    register_components();
    Scene s;
    const Entity e = s.create("Shards");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 8;
    c.lifetime_min = c.lifetime_max = 10;
    c.shape = Shape::Point;
    c.angle = 0; // straight up the emitter's +Y
    c.speed_min = c.speed_max = 4;
    c.gravity = {0, 0, 0};
    c.velocity_stretch = 0.1f;
    c.size_start = c.size_end = 1;
    c.seed = 5;
    c.mesh_primitive = "cylinder";
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 0.1f);
    const auto t = mesh_transforms_of(s, e);
    REQUIRE(t.size() == 8);
    for (const math::Mat4& m : t) CHECK(near(m[1].y, 1.0f, 1e-3f)); // +Y column (unit size) along the motion

    auto& w = *s.world().get<ParticleEmitterComponent>(e);
    w.mesh_asset = Uuid::generate();
    w.mesh_index = 2;
    w.mesh_material = Uuid::generate();
    w.mesh_cast_shadows = false;
    Scene loaded;
    REQUIRE(loaded.load(json::parse(json::stringify(s.save())).value()).ok());
    const auto& lc = *loaded.world().get<ParticleEmitterComponent>(loaded.find_by_name("Shards"));
    CHECK(lc.mesh_primitive == "cylinder");
    CHECK(lc.mesh_asset == w.mesh_asset);
    CHECK(lc.mesh_index == 2);
    CHECK(lc.mesh_material == w.mesh_material);
    CHECK_FALSE(lc.mesh_cast_shadows);
}

namespace {

// Ground plane y = 0 as a particle collider (ADR-0306).
ParticleCollider ground_plane() {
    return [](const Vec3& from, const Vec3& to, ParticleHit& hit) {
        if (from.y < 0 || to.y >= 0) return false;
        const float t = from.y / (from.y - to.y);
        hit.point = from + (to - from) * t;
        hit.normal = {0, 1, 0};
        return true;
    };
}

Entity dropper(Scene& s, float bounce, float friction, bool world_space = true) {
    const Entity e = s.create("Drops");
    s.world().get<scene::Transform>(e)->position = {0, 1, 0};
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 16;
    c.loop = false;
    c.shape = Shape::Point;
    c.angle = 30;
    c.speed_min = c.speed_max = 1;
    c.gravity = {0, -10, 0};
    c.lifetime_min = c.lifetime_max = 5;
    c.world_space = world_space;
    c.collision = true;
    c.bounce = bounce;
    c.friction = friction;
    c.seed = 7;
    return e;
}

} // namespace

TEST_CASE("CPU particles collide with the system collider, bounce and come to rest") {
    for (const bool world_space : {true, false}) {
        Scene s;
        const Entity e = dropper(s, 0.5f, 0.5f, world_space);
        ParticleSystem sys({.collider = ground_plane()});
        std::uint32_t contacts = 0, queries = 0;
        float lowest = 10;
        for (int f = 0; f < 240; ++f) {
            sys.update(s, 1.0f / 60.0f);
            contacts += sys.stats().collisions;
            queries += sys.stats().collision_queries;
            for (const Billboard& b : billboards_of(s, e)) lowest = std::min(lowest, b.position.y);
        }
        CHECK(contacts >= 16);
        CHECK(queries >= contacts);
        CHECK(lowest > -1e-3f); // nothing tunnels below the ground
        CHECK(status(s, e).alive == 16);
        // Four seconds later every particle lies on the ground.
        for (const Billboard& b : billboards_of(s, e)) CHECK(near(b.position.y, 0.0f, 0.05f));
    }
    // Without a collider (or with collision off) particles fall through.
    Scene s;
    const Entity e = dropper(s, 0.5f, 0.5f);
    ParticleSystem sys;
    for (int f = 0; f < 60; ++f) sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().collisions == 0);
    for (const Billboard& b : billboards_of(s, e)) CHECK(b.position.y < -1.0f);
}

TEST_CASE("bounce and friction shape the reflected velocity") {
    Scene s;
    const Entity e = s.create("Ball");
    s.world().get<scene::Transform>(e)->position = {0, 0.5f, 0};
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 1;
    c.loop = false;
    c.shape = Shape::Point;
    c.angle = 0;
    s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 0, 1}, 3.14159265f * 0.75f); // +Y -> down-left
    c.speed_min = c.speed_max = 2;
    c.lifetime_min = c.lifetime_max = 10;
    c.collision = true;
    c.bounce = 1.0f;
    c.friction = 0.0f;
    ParticleSystem sys({.collider = ground_plane()});
    sys.update(s, 0.0f);
    for (int f = 0; f < 30; ++f) sys.update(s, 1.0f / 60.0f);
    const auto bs = billboards_of(s, e);
    REQUIRE(bs.size() == 1);
    // Elastic, frictionless: it keeps moving left and climbs back above the ground.
    CHECK(bs[0].position.x < -0.5f);
    CHECK(bs[0].position.y > 0.05f);
}

TEST_CASE("collision kill, lifetime loss and collision-triggered sub-emitters") {
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        const Entity rain = dropper(s, 0.2f, 0.2f);
        const Entity splash = s.create("Splash");
        auto& sc = s.world().add<ParticleEmitterComponent>(splash);
        sc.rate = 0;
        sc.shape = Shape::Sphere;
        sc.lifetime_min = sc.lifetime_max = 0.5f;
        sc.seed = 3;
        auto* rc = s.world().get<ParticleEmitterComponent>(rain);
        rc->collision_kill = true;
        rc->sub_emitter = s.uuid(splash);
        rc->sub_emitter_trigger = SubEmitterTrigger::Collision;
        rc->sub_emitter_count = 3;
        // Two extra emitters so the job path runs.
        for (int i = 0; i < 2; ++i) s.world().add<ParticleEmitterComponent>(s.create("Filler")).seed = 11u + i;
        ParticleSystem sys({.jobs = js, .parallel_threshold = 2, .collider = ground_plane()});
        std::uint32_t died = 0, events = 0;
        for (int f = 0; f < 60; ++f) {
            sys.update(s, 1.0f / 60.0f);
            events += sys.stats().sub_emitter_events;
            if (f == 59) died = status(s, rain).alive;
        }
        CHECK(died == 0);    // every drop died on impact
        CHECK(events == 16); // one splash per drop
        const auto b = billboards_of(s, splash);
        CHECK(!b.empty());
        for (const Billboard& p : b) CHECK(p.position.y > -1.0f);
        return b;
    };
    const auto x = run(nullptr);
    jobs::JobSystem js(2);
    const auto y = run(&js);
    REQUIRE(x.size() == y.size());
    CHECK(std::memcmp(x.data(), y.data(), x.size() * sizeof(Billboard)) == 0);

    // Lifetime loss: each contact costs half the full lifetime, so two contacts end a particle.
    Scene s;
    const Entity e = dropper(s, 0.9f, 0.0f);
    s.world().get<ParticleEmitterComponent>(e)->collision_life_loss = 0.5f;
    ParticleSystem sys({.collider = ground_plane()});
    std::uint32_t contacts = 0;
    for (int f = 0; f < 240; ++f) {
        sys.update(s, 1.0f / 60.0f);
        contacts += sys.stats().collisions;
    }
    CHECK(status(s, e).alive == 0);
    CHECK(contacts <= 32);
}

// ---- ADR-0346: force fields, start delay, prewarm, emission over distance, inherited velocity,
// new shapes and per-particle tint.

namespace {

Entity still_emitter(Scene& s, std::uint32_t burst) {
    const Entity e = s.create("Fx");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = burst;
    c.loop = false;
    c.duration = 100;
    c.lifetime_min = c.lifetime_max = 100;
    c.shape = Shape::Point;
    c.speed_min = c.speed_max = 0;
    return e;
}

Entity field_at(Scene& s, Vec3 at, ForceFieldKind kind, float strength, float radius = 0) {
    const Entity f = s.create("Field");
    s.world().get<scene::Transform>(f)->position = at;
    auto& c = s.world().add<ParticleForceFieldComponent>(f);
    c.kind = kind;
    c.strength = strength;
    c.radius = radius;
    return f;
}

} // namespace

TEST_CASE("force field acceleration: attract, vortex and wind with radius and falloff") {
    ForceField attract{.position = {0, 0, 0}, .axis = {0, 1, 0}, .kind = ForceFieldKind::Attract, .strength = 4, .radius = 0, .falloff = true};
    Vec3 a = force_field_acceleration(std::span(&attract, 1), {2, 0, 0});
    CHECK(near(a.x, -4));
    attract.radius = 4;
    a = force_field_acceleration(std::span(&attract, 1), {2, 0, 0});
    CHECK(near(a.x, -2)); // half way to the radius: half strength
    a = force_field_acceleration(std::span(&attract, 1), {5, 0, 0});
    CHECK(near(a.x, 0)); // outside
    ForceField vortex{.position = {0, 0, 0}, .axis = {0, 1, 0}, .kind = ForceFieldKind::Vortex, .strength = 3, .radius = 0, .falloff = false, .pull = 1};
    a = force_field_acceleration(std::span(&vortex, 1), {1, 7, 0});
    CHECK(near(a.x, -1)); // pull towards the axis
    CHECK(near(a.y, 0));
    CHECK(near(std::abs(a.z), 3)); // tangential
    ForceField wind{.position = {100, 0, 0}, .axis = {0, 0, 1}, .kind = ForceFieldKind::Wind, .strength = 2, .radius = 0};
    a = force_field_acceleration(std::span(&wind, 1), {0, 0, 0});
    CHECK(near(a.z, 2));
    const std::vector<ForceField> two{attract, wind};
    a = force_field_acceleration(two, {2, 0, 0});
    CHECK(near(a.x, -2));
    CHECK(near(a.z, 2));
}

TEST_CASE("particles are pulled by attract fields and pushed by wind; force_fields off ignores them") {
    Scene s;
    const Entity e = still_emitter(s, 10);
    const Entity f = field_at(s, {3, 0, 0}, ForceFieldKind::Attract, 10);
    ParticleSystem sys;
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().force_fields == 1);
    auto bb = billboards_of(s, e);
    REQUIRE(bb.size() == 10);
    for (const Billboard& b : bb) CHECK(b.position.x > 0.5f);

    s.world().get<ParticleForceFieldComponent>(f)->kind = ForceFieldKind::Wind; // +Y of the field entity
    reset(s, e);
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    bb = billboards_of(s, e);
    REQUIRE(!bb.empty());
    for (const Billboard& b : bb) {
        CHECK(b.position.y > 0.5f);
        CHECK(near(b.position.x, 0, 1e-3f));
    }

    s.world().get<ParticleEmitterComponent>(e)->force_fields = false;
    reset(s, e);
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    for (const Billboard& b : billboards_of(s, e)) CHECK(near(b.position.y, 0, 1e-4f));

    s.world().get<ParticleEmitterComponent>(e)->force_fields = true;
    s.world().get<ParticleForceFieldComponent>(f)->enabled = false;
    reset(s, e);
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().force_fields == 0);
    for (const Billboard& b : billboards_of(s, e)) CHECK(near(b.position.y, 0, 1e-4f));
}

TEST_CASE("box force fields act inside an oriented, scaled box and fade to its faces (ADR-1287)") {
    // A wind box 4 x 2 x 2 m turned 90 degrees about Z: its +Y (the wind) points along -X.
    Scene s;
    const Entity f = field_at(s, {10, 0, 0}, ForceFieldKind::Wind, 6);
    auto& c = *s.world().get<ParticleForceFieldComponent>(f);
    c.shape = ForceFieldShape::Box;
    c.size = {4, 2, 2};
    c.falloff = false;
    auto& t = *s.world().get<scene::Transform>(f);
    t.rotation = math::Quat::axis_angle({0, 0, 1}, math::kPi * 0.5f);
    t.scale = {1, 2, 1}; // doubles the box along its own Y (world X): 4 m long
    s.update_transforms();
    const std::vector<ForceField> fields = gather_force_fields(s);
    REQUIRE(fields.size() == 1);
    CHECK(fields[0].shape == ForceFieldShape::Box);
    CHECK(near(fields[0].half_extents.x, 2));
    CHECK(near(fields[0].half_extents.y, 2));
    CHECK(near(fields[0].half_extents.z, 1));
    // Box +X (4 m) runs along world Y, box +Y (wind, 2 x 2 m scaled) along world -X, box Z along Z.
    Vec3 a = force_field_acceleration(fields, {10 + 1.9f, 1.9f, 0.9f});
    CHECK(near(a.x, -6));
    CHECK(near(a.y, 0));
    CHECK(near(force_field_acceleration(fields, {10 + 2.1f, 0, 0}).x, 0)); // beyond the scaled length
    CHECK(near(force_field_acceleration(fields, {10, 2.1f, 0}).x, 0));     // beyond its width
    CHECK(near(force_field_acceleration(fields, {10, 0, 1.1f}).x, 0));     // above its depth
    // Falloff fades towards the nearest face: half way to a face, half strength.
    c.falloff = true;
    const std::vector<ForceField> faded = gather_force_fields(s);
    CHECK(near(force_field_acceleration(faded, {10, 0, 0}).x, -6));
    CHECK(near(force_field_acceleration(faded, {10, 0, 0.5f}).x, -3));
    // A degenerate (flat) box does nothing; the radius is ignored for boxes.
    c.size = {4, 0, 2};
    CHECK(near(math::length(force_field_acceleration(gather_force_fields(s), {10, 0, 0})), 0));
    c.size = {4, 2, 2};
    c.radius = 0.01f;
    CHECK(near(force_field_acceleration(gather_force_fields(s), {10, 1.5f, 0}).x, -6 * 0.25f));
}

TEST_CASE("vortex fields swirl particles around the field's up axis") {
    Scene s;
    const Entity e = still_emitter(s, 1);
    s.world().get<scene::Transform>(e)->position = {1, 0, 0};
    field_at(s, {0, 0, 0}, ForceFieldKind::Vortex, 2);
    ParticleSystem sys;
    for (int i = 0; i < 20; ++i) sys.update(s, 1.0f / 60.0f);
    const auto bb = billboards_of(s, e);
    REQUIRE(bb.size() == 1);
    CHECK(std::abs(bb[0].position.z) > 0.05f);
    CHECK(near(bb[0].position.y, 0, 1e-4f));
}

TEST_CASE("start delay holds emission; prewarm starts looping effects fully developed") {
    Scene s;
    const Entity e = s.create("Fx");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 100;
    c.lifetime_min = c.lifetime_max = 1;
    c.max_particles = 1000;
    c.start_delay = 0.5f;
    ParticleSystem sys;
    for (int i = 0; i < 24; ++i) sys.update(s, 1.0f / 60.0f); // 0.4 s
    CHECK(status(s, e).alive == 0);
    for (int i = 0; i < 18; ++i) sys.update(s, 1.0f / 60.0f); // 0.7 s
    CHECK(status(s, e).alive > 5);

    Scene w;
    const Entity p = w.create("Warm");
    auto& pc = w.world().add<ParticleEmitterComponent>(p);
    pc.rate = 100;
    pc.lifetime_min = pc.lifetime_max = 1;
    pc.max_particles = 1000;
    pc.prewarm = true;
    pc.start_delay = 3; // prewarmed emitters skip their delay
    ParticleSystem ws;
    ws.update(w, 1.0f / 60.0f);
    const auto alive = status(w, p).alive;
    CHECK(alive >= 90);
    CHECK(alive <= 102);
    for (int i = 0; i < 60; ++i) ws.update(w, 1.0f / 60.0f);
    CHECK(status(w, p).alive >= 90);
    CHECK(status(w, p).alive <= 102);
}

TEST_CASE("rate over distance spawns per metre moved and inherited velocity carries particles along") {
    Scene s;
    const Entity e = s.create("Runner");
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.rate_over_distance = 10;
    c.lifetime_min = c.lifetime_max = 100;
    c.max_particles = 1000;
    c.shape = Shape::Point;
    c.speed_min = c.speed_max = 0;
    ParticleSystem sys;
    sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).alive == 0);
    for (int i = 1; i <= 20; ++i) {
        s.world().get<scene::Transform>(e)->position = {0.1f * static_cast<float>(i), 0, 0};
        sys.update(s, 1.0f / 60.0f);
    }
    const auto n = status(s, e).alive;
    CHECK(n >= 19);
    CHECK(n <= 21);
    // Spawns are spread along the path, not bunched at the frame's end point.
    const auto bb = billboards_of(s, e);
    float lo = 1e9f, hi = -1e9f;
    for (const Billboard& b : bb) lo = std::min(lo, b.position.x), hi = std::max(hi, b.position.x);
    CHECK(lo < 0.3f);
    CHECK(hi > 1.7f);
    // Teleports do not dump particles.
    s.world().get<scene::Transform>(e)->position = {500, 0, 0};
    sys.update(s, 1.0f / 60.0f);
    CHECK(status(s, e).alive == n);

    Scene v;
    const Entity m = still_emitter(v, 0);
    auto& mc = *v.world().get<ParticleEmitterComponent>(m);
    mc.rate = 60;
    mc.loop = true;
    mc.inherit_velocity = 1;
    ParticleSystem vs;
    vs.update(v, 1.0f / 60.0f);
    for (int i = 1; i <= 10; ++i) {
        v.world().get<scene::Transform>(m)->position = {0.1f * static_cast<float>(i), 0, 0}; // 6 m/s
        vs.update(v, 1.0f / 60.0f);
    }
    v.world().get<ParticleEmitterComponent>(m)->emitting = false; // the system may have moved the component
    const auto before = billboards_of(v, m);
    REQUIRE(!before.empty());
    for (int i = 0; i < 30; ++i) vs.update(v, 1.0f / 60.0f); // emitter stays put
    const auto after = billboards_of(v, m);
    REQUIRE(after.size() == before.size());
    float moved = 0;
    for (std::size_t i = 0; i < after.size(); ++i) moved += after[i].position.x - before[i].position.x;
    moved /= static_cast<float>(after.size());
    CHECK(near(moved, 3.0f, 0.3f)); // 6 m/s for 0.5 s
}

TEST_CASE("hemisphere, ring and line shapes emit from their surfaces") {
    const auto positions = [](Shape shape, bool outward = false) {
        Scene s;
        const Entity e = still_emitter(s, 200);
        auto& c = *s.world().get<ParticleEmitterComponent>(e);
        c.max_particles = 200;
        c.shape = shape;
        c.radius = 2;
        c.box = {4, 1, 1};
        c.angle = 0;
        c.ring_outward = outward;
        c.speed_min = c.speed_max = 1;
        ParticleSystem sys;
        sys.update(s, 1e-4f);
        return billboards_of(s, e);
    };
    for (const Billboard& b : positions(Shape::Hemisphere)) {
        CHECK(b.position.y >= -1e-3f);
        CHECK(math::length(b.position) <= 2.01f);
    }
    for (const Billboard& b : positions(Shape::Ring)) {
        CHECK(near(std::hypot(b.position.x, b.position.z), 2, 0.01f));
        CHECK(std::abs(b.position.y) < 0.01f);
    }
    const auto line = positions(Shape::Line);
    REQUIRE(line.size() == 200);
    float lo = 1e9f, hi = -1e9f;
    for (const Billboard& b : line) {
        CHECK(std::abs(b.position.x) <= 2.001f);
        CHECK(std::abs(b.position.z) < 0.01f);
        lo = std::min(lo, b.position.x), hi = std::max(hi, b.position.x);
    }
    CHECK(hi - lo > 3.0f);
}

TEST_CASE("ring_outward shockwaves leave radially") {
    Scene s;
    const Entity e = still_emitter(s, 64);
    auto& c = *s.world().get<ParticleEmitterComponent>(e);
    c.shape = Shape::Ring;
    c.radius = 1;
    c.angle = 0;
    c.ring_outward = true;
    c.speed_min = c.speed_max = 2;
    ParticleSystem sys;
    sys.update(s, 1e-4f);
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    for (const Billboard& b : billboards_of(s, e)) {
        CHECK(near(std::hypot(b.position.x, b.position.z), 2.0f, 0.05f));
        CHECK(std::abs(b.position.y) < 0.01f);
    }
}

TEST_CASE("per-particle tint mixes tint_min..tint_max; equal tints keep emitters deterministic") {
    Scene s;
    const Entity e = still_emitter(s, 100);
    auto& c = *s.world().get<ParticleEmitterComponent>(e);
    c.color_start = c.color_end = {1, 1, 1, 1};
    c.tint_min = {1, 0, 0, 1};
    c.tint_max = {0, 0, 1, 1};
    ParticleSystem sys;
    sys.update(s, 1.0f / 60.0f);
    const auto bb = billboards_of(s, e);
    REQUIRE(bb.size() == 100);
    float lo = 2, hi = -1;
    for (const Billboard& b : bb) {
        CHECK(near(b.color.r + b.color.b, 1, 1e-3f));
        lo = std::min(lo, b.color.r), hi = std::max(hi, b.color.r);
    }
    CHECK(hi - lo > 0.5f);

    const math::Color t = gpu_tint(c, 7, 42);
    CHECK(near(t.r + t.b, 1, 1e-4f));
    const math::Color u = gpu_tint(c, 7, 42);
    CHECK(near(t.r, u.r));
    float glo = 2, ghi = -1;
    for (std::uint32_t i = 0; i < 64; ++i) glo = std::min(glo, gpu_tint(c, i, 3).r), ghi = std::max(ghi, gpu_tint(c, i, 3).r);
    CHECK(ghi - glo > 0.5f);
    c.tint_max = c.tint_min;
    CHECK(near(gpu_tint(c, 7, 42).r, 1));
}

TEST_CASE("gpu reference integration applies force fields in world space for local emitters") {
    ParticleEmitterComponent e;
    e.gpu = true;
    e.world_space = false;
    GpuParticle p;
    p.life = 10;
    const ForceField wind{.position = {}, .axis = {1, 0, 0}, .kind = ForceFieldKind::Wind, .strength = 2, .radius = 0};
    // The emitter is turned 90 degrees about Z: world +X is local -Y.
    const math::Mat4 world = math::Mat4::rotation(math::Quat::axis_angle({0, 0, 1}, math::kPi * 0.5f));
    gpu_integrate(e, p, 1.0f, 0.0, std::span(&wind, 1), world);
    CHECK(near(p.velocity.y, -2, 1e-3f));
    CHECK(near(p.velocity.x, 0, 1e-3f));
    GpuParticle q;
    q.life = 10;
    e.force_fields = false;
    gpu_integrate(e, q, 1.0f, 0.0, std::span(&wind, 1), world);
    CHECK(near(math::length(q.velocity), 0));
}

TEST_CASE("force fields and the new emitter fields serialize") {
    Scene s;
    const Entity e = still_emitter(s, 1);
    auto& c = *s.world().get<ParticleEmitterComponent>(e);
    c.shape = Shape::Ring;
    c.ring_outward = true;
    c.start_delay = 1.5f;
    c.prewarm = true;
    c.rate_over_distance = 4;
    c.inherit_velocity = 0.5f;
    c.tint_min = {0.5f, 0.25f, 1, 1};
    c.force_fields = false;
    const Entity ff = field_at(s, {1, 2, 3}, ForceFieldKind::Vortex, 7, 9);
    s.world().get<ParticleForceFieldComponent>(ff)->shape = ForceFieldShape::Box;
    s.world().get<ParticleForceFieldComponent>(ff)->size = {1, 2, 3};
    register_components();
    const std::string text = json::stringify(s.save());
    Scene r;
    REQUIRE(r.load(json::parse(text).value()).ok());
    bool found = false, field = false;
    r.world().each<ParticleEmitterComponent>([&](Entity, ParticleEmitterComponent& x) {
        found = true;
        CHECK(x.shape == Shape::Ring);
        CHECK(x.ring_outward);
        CHECK(near(x.start_delay, 1.5f));
        CHECK(x.prewarm);
        CHECK(near(x.rate_over_distance, 4));
        CHECK(near(x.inherit_velocity, 0.5f));
        CHECK(near(x.tint_min.g, 0.25f));
        CHECK(!x.force_fields);
    });
    r.world().each<ParticleForceFieldComponent>([&](Entity, ParticleForceFieldComponent& x) {
        field = true;
        CHECK(x.kind == ForceFieldKind::Vortex);
        CHECK(near(x.strength, 7));
        CHECK(near(x.radius, 9));
        CHECK(x.shape == ForceFieldShape::Box);
        CHECK(near(x.size.z, 3));
    });
    CHECK(found);
    CHECK(field);
}

TEST_CASE("particle lights: a share of particles carry stable, fading point lights (ADR-0347)") {
    Scene s;
    const Entity e = still_emitter(s, 100);
    auto& c = *s.world().get<ParticleEmitterComponent>(e);
    c.lifetime_min = c.lifetime_max = 1;
    c.color_start = {1, 0.5f, 0.25f, 1};
    c.color_end = {1, 0.5f, 0.25f, 0};
    c.lights = 0.25f;
    c.light_max = 8;
    c.light_intensity = 4;
    c.light_range = 3;
    ParticleSystem sys;
    sys.update(s, 1.0f / 60.0f);
    std::vector<EmitterView> views;
    gather(s, views);
    REQUIRE(views.size() == 1);
    REQUIRE(views[0].lights.size() == 8);
    const ParticleLight first = views[0].lights[0];
    CHECK(near(first.color.g, 0.5f));
    CHECK(near(first.range, 3));
    CHECK(first.intensity > 3.5f);
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 60.0f);
    views.clear();
    gather(s, views);
    REQUIRE(views[0].lights.size() == 8);
    CHECK(views[0].lights[0].intensity < first.intensity); // fades with alpha
    CHECK(views[0].lights[0].intensity > 1.0f);

    const auto em = [&]() -> ParticleEmitterComponent& { return *s.world().get<ParticleEmitterComponent>(e); };
    em().lights = 0;
    sys.update(s, 1.0f / 60.0f);
    views.clear();
    gather(s, views);
    CHECK(views[0].lights.empty());

    em().lights = 1;
    em().light_max = 1000; // clamped
    sys.update(s, 1.0f / 60.0f);
    views.clear();
    gather(s, views);
    CHECK(views[0].lights.size() == kMaxEmitterLights);
    em().light_particle_color = false;
    em().light_color = {0, 1, 0, 1};
    sys.update(s, 1.0f / 60.0f);
    views.clear();
    gather(s, views);
    CHECK(near(views[0].lights[0].color.g, 1));
    CHECK(near(views[0].lights[0].color.r, 0));
}

// ---- ADR-0348: ready-made effects.
#include "gamut/particles/effects.hpp"

TEST_CASE("effect presets: unique ids, every preset builds, simulates cleanly and shows particles") {
    std::set<std::string_view> ids;
    for (const EffectPreset& p : effect_presets()) {
        CHECK(ids.insert(p.id).second);
        CHECK(!p.name.empty());
        CHECK(!p.description.empty());
        CHECK(find_effect_preset(p.id) == &p);
    }
    CHECK(ids.size() >= 20);
    CHECK(find_effect_preset("nope") == nullptr);
    {
        Scene s;
        CHECK(!create_effect(s, "nope"));
    }
    for (const EffectPreset& p : effect_presets()) {
        CAPTURE(p.id);
        Scene s;
        auto root = create_effect(s, p.id, scene::kNullEntity, {1, 0, 2});
        REQUIRE(root);
        CHECK(s.world().get<scene::Name>(*root)->value == p.name);
        CHECK(near(s.world().get<scene::Transform>(*root)->position.z, 2));
        ParticleSystem sys;
        std::uint64_t peak = 0;
        std::uint32_t lights = 0;
        for (int i = 0; i < 90; ++i) {
            sys.update(s, 1.0f / 30.0f);
            peak = std::max<std::uint64_t>(peak, sys.stats().alive);
            lights = std::max(lights, [&] {
                std::vector<EmitterView> views;
                gather(s, views);
                std::uint32_t n = 0;
                for (const EmitterView& v : views) {
                    n += static_cast<std::uint32_t>(v.lights.size());
                    for (const Billboard& b : v.billboards) {
                        REQUIRE(std::isfinite(b.position.x));
                        REQUIRE(std::isfinite(b.position.y));
                        REQUIRE(std::isfinite(b.size));
                        REQUIRE(std::isfinite(b.color.r));
                    }
                }
                return n;
            }());
        }
        CHECK(peak > 0);
        CHECK(sys.stats().emitters >= 1);
        const float d = effect_duration(s, *root);
        if (p.one_shot) {
            CHECK(d > 0);
            CHECK(d < 15);
            for (int i = 0; i < static_cast<int>(d * 30) + 30; ++i) sys.update(s, 1.0f / 30.0f);
            CHECK(sys.stats().alive == 0);
        } else {
            CHECK(d == 0);
        }
        if (p.id == "fire" || p.id == "fireflies" || p.id == "explosion") CHECK(lights > 0);
    }
}

TEST_CASE("effect presets: prewarmed loops start developed; effects parent and serialize") {
    Scene s;
    const Entity holder = s.create("Holder");
    auto root = create_effect(s, "smoke", holder);
    REQUIRE(root);
    CHECK(s.parent(*root) == holder);
    ParticleSystem sys;
    sys.update(s, 1.0f / 60.0f);
    CHECK(sys.stats().alive > 30); // prewarmed column
    register_components();
    const std::string text = json::stringify(s.save());
    Scene r;
    REQUIRE(r.load(json::parse(text).value()).ok());
    CHECK(r.find_by_name("Smoke Column") != scene::kNullEntity);
}

TEST_CASE("blended flipbooks carry the fraction toward the next frame (ADR-0493)") {
    ParticleEmitterComponent c;
    CHECK(flipbook_frame_blended(c, 0.5f, 1.0f, 0) == 0.0f);
    CHECK(flipbook_grid(c) == 0.0f);
    c.flipbook_columns = 4;
    c.flipbook_rows = 2;
    CHECK(flipbook_grid(c) == 4 * 16 + 2); // not blended: the plain grid
    c.flipbook_blend = true;
    CHECK(flipbook_grid(c) == -(8 * 256 + 4 * 16 + 2));
    // Once over the life: frame centres at (i + 0.5) / 8; the first and last hold alone.
    CHECK(near(flipbook_frame_blended(c, 0.0f, 1.0f, 0), 0.0f));
    CHECK(near(flipbook_frame_blended(c, 0.25f, 1.0f, 0), 1.5f)); // 2 - 0.5
    CHECK(near(flipbook_frame_blended(c, 1.0f, 1.0f, 0), 7.0f));  // last frame, no wrap to 0
    CHECK(near(flipbook_frame_blended(c, 0.25f, 1.0f, 7), 0.5f)); // start offset wraps the integer part
    // Looping at a rate blends the last frame into the first.
    c.flipbook_fps = 10;
    CHECK(near(flipbook_frame_blended(c, 0.75f, 1.0f, 0), 7.5f));
    CHECK(near(flipbook_frame_blended(c, 0.84f, 1.0f, 0), 0.4f));
    // The integer part always matches the nearest-frame mode's frame below it.
    c.flipbook_fps = 0;
    for (float a = 0.0f; a < 1.0f; a += 0.05f) {
        const float f = flipbook_frame_blended(c, a, 1.0f, 0);
        CHECK(f >= 0.0f);
        CHECK(f < 8.0f);
        CHECK(f - std::floor(f) < 1.0f);
    }
    // 2D sprites take the current (lower) frame of a blended billboard.
    Billboard b;
    b.grid = flipbook_grid(c);
    b.frame = 4.9f;
    const math::Vec4 uv = flipbook_uv(b); // frame 4: column 0, row 1
    CHECK(near(uv.x, 0.0f));
    CHECK(near(uv.y, 0.5f));
    // Emitted billboards use the encoding and keep the motion.
    Scene s;
    const Entity e = s.create("Smoke");
    auto& ec = s.world().add<ParticleEmitterComponent>(e);
    ec.rate = 0;
    ec.burst = 4;
    ec.lifetime_min = ec.lifetime_max = 1.0f;
    ec.flipbook_columns = ec.flipbook_rows = 4;
    ec.flipbook_blend = true;
    ParticleSystem sys;
    sys.update(s, 0.0f);
    sys.update(s, 0.3f);
    const auto bs = billboards_of(s, e);
    REQUIRE(bs.size() == 4);
    for (const auto& x : bs) {
        CHECK(x.grid == -(16 * 256 + 4 * 16 + 4));
        CHECK(near(x.frame, 0.3f * 16 - 0.5f, 1e-3f));
    }
}

// ---- parallel scheduling (ADR-0502) ----

namespace {
struct Sink {
    float v{0};
};
} // namespace

TEST_CASE("particles: sync makes the structural changes, so update shares a parallel batch") {
    const auto build = [](Scene& s) {
        for (int i = 0; i < 64; ++i) {
            const Entity e = s.create("Fx" + std::to_string(i));
            s.world().get<scene::Transform>(e)->position = {static_cast<float>(i), 0, 0};
            auto& c = s.world().add<ParticleEmitterComponent>(e);
            c.seed = static_cast<std::uint32_t>(i + 1); // fixed: the two runs have different UUIDs
            c.rate = 200;
            c.lifetime_min = c.lifetime_max = 2;
        }
    };
    const auto run = [&](jobs::JobSystem* js) {
        Scene s;
        build(s);
        const Entity marker = s.create("Marker");
        s.world().add<Sink>(marker);
        ParticleSystem sys;
        gameplay::Simulation sim;
        sim.jobs = js;
        add_particle_systems(sim, sys);
        // A stand-in for audio.update: reads Transform, writes something of its own.
        gameplay::SystemOptions other;
        other.parallel = true;
        other.reads = {"Transform"};
        other.writes = {"Sink"};
        sim.add_system("other", gameplay::Phase::PostUpdate, [](Scene& sc, const gameplay::FrameTime& t) {
            sc.world().each<Sink>([&](Sink& k) { k.v += static_cast<float>(t.dt); });
        }, other);
        for (int f = 0; f < 60; ++f) {
            if (f == 30) { // a new emitter mid-run: sync adds its state outside the parallel batch
                const Entity late = s.create("Late");
                auto& lc = s.world().add<ParticleEmitterComponent>(late);
                lc.rate = 100;
                lc.seed = 999;
            }
            sim.tick(s, 1.0f / 60.0f);
        }
        const auto batches = sim.schedule_batches(gameplay::Phase::PostUpdate);
        CHECK(batches == std::vector<std::vector<std::string>>{{"particles.sync"}, {"particles.update", "other"}});
        for (const auto& d : sim.schedule_diagnostics()) CHECK_MESSAGE(d.find("structural changes") == std::string::npos, d);
        std::vector<float> xs;
        std::vector<EmitterView> views;
        gather(s, views);
        for (const EmitterView& v : views)
            for (const Billboard& b : v.billboards) xs.insert(xs.end(), {b.position.x, b.position.y, b.position.z});
        return std::tuple{sys.stats().alive, xs, sim.parallel_batches()};
    };
    jobs::JobSystem js(2);
    const auto [serial_alive, serial_xs, serial_batches] = run(nullptr);
    const auto [par_alive, par_xs, par_batches] = run(&js);
    CHECK(serial_batches == 0);
    CHECK(par_batches == 60);
    CHECK(serial_alive > 0);
    CHECK(par_alive == serial_alive);
    REQUIRE(par_xs.size() == serial_xs.size());
    CHECK(std::memcmp(par_xs.data(), serial_xs.data(), serial_xs.size() * sizeof(float)) == 0);
}

TEST_CASE("particles: sync reports added and removed emitter state, then nothing") {
    Scene s;
    const Entity a = s.create("A");
    s.world().add<ParticleEmitterComponent>(a);
    const Entity b = s.create("B");
    s.world().add<ParticleEmitterComponent>(b);
    ParticleSystem sys;
    CHECK(sys.sync(s) == 2);
    CHECK(sys.sync(s) == 0);
    const std::uint64_t version = s.world().structural_version();
    sys.update(s, 1.0f / 60.0f); // already synced: no structural change
    CHECK(s.world().structural_version() == version);
    s.world().remove<ParticleEmitterComponent>(b);
    CHECK(sys.sync(s) == 1); // b's orphaned state
    sys.set_filter([&](Entity e) { return e != a; });
    CHECK(sys.sync(s) == 1); // a filtered out
    CHECK(sys.sync(s) == 0);
}

TEST_CASE("built-in smoke and flame textures use their own 4 x 4 flipbook grid (ADR-0987)") {
    ParticleEmitterComponent c;
    c.flipbook_columns = 3;
    c.flipbook_rows = 2;
    CHECK(flipbook_columns_used(c) == 3); // the soft disc keeps the authored grid
    CHECK(flipbook_frame_count(c) == 6);
    c.builtin_texture = BuiltinTexture::Smoke;
    CHECK(flipbook_columns_used(c) == 4);
    CHECK(flipbook_rows_used(c) == 4);
    CHECK(flipbook_frame_count(c) == 16);
    CHECK(flipbook_grid(c) == 4 * 16 + 4);
    c.flipbook_frames = 10;
    CHECK(flipbook_frame_count(c) == 10);
    // A texture asset replaces the built-in one, with its own grid.
    c.texture = Uuid::generate();
    CHECK(flipbook_columns_used(c) == 3);
    CHECK(flipbook_frame_count(c) == 6);

    // The ready-made fire uses the flame flipbook (looping) and its smoke the smoke flipbook; both
    // survive a save and load.
    Scene s;
    auto root = create_effect(s, "fire");
    REQUIRE(root);
    const ParticleEmitterComponent* flames = s.world().get<ParticleEmitterComponent>(s.find_by_name("Flames"));
    const ParticleEmitterComponent* smoke = s.world().get<ParticleEmitterComponent>(s.find_by_name("Smoke"));
    REQUIRE(flames);
    REQUIRE(smoke);
    CHECK(flames->builtin_texture == BuiltinTexture::Flame);
    CHECK(flames->flipbook_fps > 0);
    CHECK(smoke->builtin_texture == BuiltinTexture::Smoke);
    ParticleSystem sys;
    sys.update(s, 1.0f / 60.0f);
    std::vector<EmitterView> views;
    gather(s, views);
    bool framed = false;
    for (const EmitterView& v : views)
        for (const Billboard& b : v.billboards) framed = framed || b.grid != 0.0f;
    CHECK(framed);
    register_components();
    Scene r;
    REQUIRE(r.load(json::parse(json::stringify(s.save())).value()).ok());
    const ParticleEmitterComponent* loaded = r.world().get<ParticleEmitterComponent>(r.find_by_name("Flames"));
    REQUIRE(loaded);
    CHECK(loaded->builtin_texture == BuiltinTexture::Flame);
}
