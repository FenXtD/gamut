// SPDX-License-Identifier: Apache-2.0
// Water buoyancy (ADR-0095): Jolt submerged-volume buoyancy against Gerstner water volumes,
// physical fluid density, currents, enter/exit events and the per-body water contact.
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/water.hpp"
#include "gamut/physics/physics.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::physics;
using scene::Scene;
using scene::Transform;

namespace {

constexpr float kDt = 1.0f / 60.0f;

std::unique_ptr<PhysicsWorld> make_world() {
    auto w = PhysicsWorld::create({});
    REQUIRE(w.ok());
    return std::move(w.value());
}

Entity pool(Scene& scene, float wave_height = 0.0f, math::Vec2 current = {0, 0}) {
    gameplay::register_components();
    const Entity e = scene.create("Pool");
    gameplay::WaterComponent w;
    w.size = {40, 40};
    w.wave_height = wave_height;
    w.current = current;
    scene.world().add<gameplay::WaterComponent>(e, w);
    return e;
}

// A 1 m cube of `mass` kg (density = mass kg/m^3), or a box of `size`.
Entity crate(Scene& scene, float mass, math::Vec3 at, math::Vec3 size = {1, 1, 1}) {
    const Entity e = scene.create("Crate");
    scene.world().get<Transform>(e)->position = at;
    ColliderComponent c;
    c.size = size;
    scene.world().add<ColliderComponent>(e, c);
    RigidBodyComponent rb;
    rb.mass = mass;
    scene.world().add<RigidBodyComponent>(e, rb);
    return e;
}

} // namespace

TEST_CASE("buoyancy: a half-density crate floats half submerged; a dense one sinks") {
    Scene scene;
    const Entity water = pool(scene);
    const Entity light = crate(scene, 500.0f, {-3, 2, 0});
    const Entity heavy = crate(scene, 3000.0f, {3, 2, 0});
    auto world = make_world();
    for (int i = 0; i < 600; ++i) world->step(scene, kDt);
    const float y = scene.world().get<Transform>(light)->position.y;
    CHECK(std::abs(y) < 0.08f);
    const WaterContact c = world->water_contact(light);
    CHECK(c.water == water);
    CHECK(c.submerged == doctest::Approx(0.5f).epsilon(0.15));
    CHECK(std::abs(c.surface) < 1e-4f);
    CHECK(scene.world().get<Transform>(heavy)->position.y < -5.0f);
    CHECK(world->water_contact(heavy).submerged == doctest::Approx(1.0f));
}

TEST_CASE("buoyancy: lighter rafts ride higher, denser water lifts more") {
    // A 2 x 0.5 x 2 m raft (2 m^3) is stable upright at any density (an upright cube is not
    // between ~21% and ~79% density and correctly tips onto an edge). Archimedes: the draft is
    // 0.5 m * density_body / density_fluid.
    auto rest = [](float density_body, float density) {
        Scene scene;
        const Entity w = pool(scene);
        scene.world().get<gameplay::WaterComponent>(w)->density = density;
        const Entity e = crate(scene, density_body * 2.0f, {0, 1, 0}, {2, 0.5f, 2});
        auto world = make_world();
        for (int i = 0; i < 600; ++i) world->step(scene, kDt);
        return scene.world().get<Transform>(e)->position.y;
    };
    const float y250 = rest(250.0f, 1000.0f), y750 = rest(750.0f, 1000.0f);
    CHECK(std::abs(y250 - 0.125f) < 0.02f); // draft 0.125 m: centre 0.25 - 0.125 above the surface
    CHECK(std::abs(y750 + 0.125f) < 0.02f);
    CHECK(std::abs(rest(500.0f, 2000.0f) - 0.125f) < 0.02f); // same draft as 250 in fresh water
}

TEST_CASE("buoyancy: the current carries floating bodies; waves move them") {
    Scene scene;
    (void)pool(scene, 0.0f, {1.5f, 0});
    const Entity e = crate(scene, 500.0f, {0, 0.2f, 0});
    auto world = make_world();
    for (int i = 0; i < 180; ++i) world->step(scene, kDt);
    CHECK(scene.world().get<Transform>(e)->position.x > 1.0f);

    Scene wavy;
    (void)pool(wavy, 1.0f);
    const Entity f = crate(wavy, 500.0f, {0, 0.0f, 0});
    auto w2 = make_world();
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 600; ++i) {
        gameplay::advance_water_time(wavy, kDt);
        w2->step(wavy, kDt);
        if (i > 120) {
            const float y = wavy.world().get<Transform>(f)->position.y;
            lo = std::min(lo, y);
            hi = std::max(hi, y);
        }
    }
    CHECK(hi - lo > 0.2f); // bobs with the swell
    CHECK(hi < 1.5f);
    CHECK(lo > -1.5f);
}

TEST_CASE("buoyancy: a raft as long as the waves pitches by the plane fitted under it") {
    // A 12 m raft on 12 m swell spans crests and troughs at once. With the wave plane taken at its
    // centre it pitched by up to 52 degrees; fitted over its footprint (ADR-1346) it stays
    // within about 20, and the contact still reports the exact surface at its centre.
    Scene scene;
    const Entity water = pool(scene, 1.2f);
    auto& w = *scene.world().get<gameplay::WaterComponent>(water);
    w.wavelength = 12.0f;
    w.wave_direction = 0.0f;
    const Entity raft = crate(scene, 0.5f * 1000.0f * 12 * 0.5f * 3, {0, 0.0f, 0}, {12, 0.5f, 3});
    auto world = make_world();
    float tilt = 0, worst = 0;
    int wet = 0;
    for (int i = 0; i < 900; ++i) {
        gameplay::advance_water_time(scene, kDt);
        world->step(scene, kDt);
        if (i <= 180) continue;
        const Transform& t = *scene.world().get<Transform>(raft);
        tilt = std::max(tilt, std::acos(std::clamp(t.rotation.rotate(math::Vec3{0, 1, 0}).y, -1.0f, 1.0f)));
        const WaterContact c = world->water_contact(raft);
        if (c.water != water) continue;
        ++wet;
        const float expect = gameplay::sample_volume(gameplay::water_volumes(scene)[0], {t.position.x, t.position.z}).height;
        worst = std::max(worst, std::abs(c.surface - expect));
    }
    MESSAGE("raft max tilt " << tilt * 57.2958f << " degrees, surface mismatch " << worst << " m");
    CHECK(tilt < 0.45f);
    CHECK(wet > 600);
    CHECK(worst < 0.05f);
}

TEST_CASE("buoyancy: a yawed pool floats bodies along its own axes") {
    Scene scene;
    const Entity water = pool(scene);
    scene.world().get<gameplay::WaterComponent>(water)->size = {20, 2};
    // Turned 90 degrees: the 20 m length runs along world Z.
    scene.world().get<Transform>(water)->rotation = math::Quat::axis_angle({0, 1, 0}, 1.5707963f);
    const Entity in = crate(scene, 500.0f, {0, 1.5f, 6});
    const Entity out = crate(scene, 500.0f, {6, 1.5f, 0}); // inside the unturned pool only
    auto world = make_world();
    for (int i = 0; i < 300; ++i) world->step(scene, kDt);
    CHECK(world->water_contact(in).water == water);
    CHECK(std::abs(scene.world().get<Transform>(in)->position.y) < 0.1f);
    CHECK(world->water_contact(out).water.is_null());
    CHECK(scene.world().get<Transform>(out)->position.y < -10.0f);
}

TEST_CASE("buoyancy: water_entered / water_exited events and outside bodies") {
    Scene scene;
    const Entity water = pool(scene);
    scene.world().get<gameplay::WaterComponent>(water)->size = {4, 4};
    const Entity e = crate(scene, 500.0f, {0, 1.5f, 0});
    const Entity dry = crate(scene, 500.0f, {10, 1.5f, 0}); // outside the 4 x 4 pool: falls freely
    std::vector<std::string> seen;
    (void)gameplay::listen(scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) {
        if (ev.name.rfind("water_", 0) == 0) {
            CHECK(ev.sender == water);
            CHECK(ev.target == e);
            seen.push_back(ev.name);
        }
    });
    auto world = make_world();
    for (int i = 0; i < 120; ++i) world->step(scene, kDt);
    REQUIRE(seen.size() == 1);
    CHECK(seen[0] == "water_entered");
    CHECK(world->water_contact(dry).water.is_null());
    CHECK(scene.world().get<Transform>(dry)->position.y < -10.0f);

    // Teleport out of the pool: exit fires once.
    scene.world().get<Transform>(e)->position = {0, 10, 0};
    world->set_linear_velocity(e, {0, 0, 0});
    for (int i = 0; i < 3; ++i) world->step(scene, kDt);
    REQUIRE(seen.size() == 2);
    CHECK(seen[1] == "water_exited");
    CHECK(world->water_contact(e).water.is_null());
}

TEST_CASE("buoyancy: bodies ride FFT ocean waves at the surface the spectrum reports (ADR-0261)") {
    Scene scene;
    const Entity water = pool(scene);
    auto& w = *scene.world().get<gameplay::WaterComponent>(water);
    w.waves = gameplay::WaveModel::Spectrum;
    w.wave_height = 1.0f;
    w.wavelength = 12.0f;
    w.spectrum_tile = 64.0f;
    const Entity raft = crate(scene, 500.0f, {2, 0.5f, -3}, {2, 0.5f, 2});
    auto world = make_world();
    float lo = 1e9f, hi = -1e9f, worst = 0;
    int wet = 0;
    for (int i = 0; i < 600; ++i) {
        gameplay::advance_water_time(scene, kDt);
        world->step(scene, kDt);
        if (i > 120) {
            const float y = scene.world().get<Transform>(raft)->position.y;
            lo = std::min(lo, y);
            hi = std::max(hi, y);
            const WaterContact c = world->water_contact(raft);
            if (c.water != water) continue; // briefly clear of a falling trough
            ++wet;
            // The contact's surface is the spectrum's height at the body (same field the renderer draws).
            const auto vols = gameplay::water_volumes(scene);
            const math::Vec3 p = scene.world().get<Transform>(raft)->position;
            const float expect = gameplay::sample_volume(vols[0], {p.x, p.z}).height;
            worst = std::max(worst, std::abs(c.surface - expect));
        }
    }
    MESSAGE("raft height range " << lo << " .. " << hi << ", in the water " << wet << "/479 steps, worst surface mismatch " << worst << " m");
    CHECK(wet > 400);
    CHECK(hi - lo > 0.1f); // bobs with the sea
    CHECK(hi < 1.5f);
    CHECK(lo > -1.5f);
    CHECK(worst < 0.25f);
}

namespace {

Entity rounded(Scene& scene, ColliderComponent::Shape shape, float radius, float height, float mass, math::Vec3 at,
               math::Quat rotation = {}) {
    const Entity e = scene.create("Float");
    scene.world().get<Transform>(e)->position = at;
    scene.world().get<Transform>(e)->rotation = rotation;
    ColliderComponent c;
    c.shape = shape;
    c.radius = radius;
    c.height = height;
    scene.world().add<ColliderComponent>(e, c);
    RigidBodyComponent rb;
    rb.mass = mass;
    scene.world().add<RigidBodyComponent>(e, rb);
    return e;
}

} // namespace

TEST_CASE("buoyancy: cylinders and capsules displace their own volume, not their bounding box (ADR-1341)") {
    Scene scene;
    pool(scene);
    // A flat disc (r 1 m, 0.5 m tall) at half density floats with its centre on the surface; the
    // bounding box (2 x 0.5 x 2 = 2 m^3 for 1.57 m^3) used to lift it about 5 cm too high.
    constexpr float kPi = 3.14159265f;
    const float disc_mass = 500.0f * kPi * 1.0f * 0.5f;
    const Entity disc = rounded(scene, ColliderComponent::Shape::Cylinder, 1.0f, 0.5f, disc_mass, {-4, 1, 0});
    // A lying capsule (r 0.3 m, 1.6 m long) at a quarter density floats a quarter under.
    const float r = 0.3f, cyl = 1.6f - 2 * r;
    const float cap_volume = 4.0f / 3.0f * kPi * r * r * r + kPi * r * r * cyl;
    const Entity cap = rounded(scene, ColliderComponent::Shape::Capsule, r, 1.6f, 250.0f * cap_volume, {4, 1, 0},
                               math::Quat::axis_angle({0, 0, 1}, kPi / 2));
    auto world = make_world();
    for (int i = 0; i < 900; ++i) world->step(scene, kDt);
    CHECK(std::abs(scene.world().get<Transform>(disc)->position.y) < 0.015f);
    CHECK(world->water_contact(disc).submerged == doctest::Approx(0.5f).epsilon(0.03));
    CHECK(world->water_contact(cap).submerged == doctest::Approx(0.25f).epsilon(0.06));
    // Mass = density x submerged volume at rest: the capsule's centre sits above the surface.
    const float cy = scene.world().get<Transform>(cap)->position.y;
    CHECK(cy > 0.03f);
    CHECK(cy < r);
    CHECK(world->linear_velocity(cap).y == doctest::Approx(0.0f).epsilon(0.02));
}

TEST_CASE("buoyancy: simulated ragdolls float by their bones (ADR-1341)") {
    register_components();
    auto drop = [](float total_mass) {
        Scene scene;
        pool(scene);
        const Entity root = scene.create("Character");
        scene.world().get<Transform>(root)->position = {0, 0.5f, 0};
        const Entity hips = scene.create("Hips", root);
        scene.world().get<Transform>(hips)->position = {0, 1.0f, 0};
        const Entity spine = scene.create("Spine", hips);
        scene.world().get<Transform>(spine)->position = {0, 0.15f, 0};
        const Entity chest = scene.create("Chest", spine);
        scene.world().get<Transform>(chest)->position = {0, 0.2f, 0};
        const Entity head = scene.create("Head", chest);
        scene.world().get<Transform>(head)->position = {0, 0.3f, 0};
        for (const float s : {1.0f, -1.0f}) {
            const Entity ul = scene.create(s > 0 ? "UpperLeg.L" : "UpperLeg.R", hips);
            scene.world().get<Transform>(ul)->position = {s * 0.1f, -0.05f, 0};
            const Entity ll = scene.create(s > 0 ? "LowerLeg.L" : "LowerLeg.R", ul);
            scene.world().get<Transform>(ll)->position = {0, -0.43f, 0};
            const Entity ft = scene.create(s > 0 ? "Foot.L" : "Foot.R", ll);
            scene.world().get<Transform>(ft)->position = {0, -0.42f, 0};
        }
        REQUIRE(make_humanoid_ragdoll(scene, root) > 4);
        auto& rc = *scene.world().get<RagdollComponent>(root);
        rc.mode = RagdollComponent::Mode::Passive;
        rc.total_mass = total_mass;
        auto world = make_world();
        gameplay::Simulation sim(kDt);
        add_physics_systems(sim, *world);
        for (int i = 0; i < 480; ++i) sim.tick(scene, kDt);
        const float y = scene.world_matrix(hips).transform_point({}).y;
        const WaterContact c = world->water_contact(hips);
        return std::pair{y, c};
    };
    const auto [light_y, light_c] = drop(15.0f);
    CHECK(light_y > -0.6f);
    CHECK(light_y < 0.6f);
    CHECK(!light_c.water.is_null());
    CHECK(light_c.submerged > 0.0f);
    const auto [heavy_y, heavy_c] = drop(400.0f);
    CHECK(heavy_y < -3.0f); // denser than water: sinks
    CHECK(heavy_c.submerged == doctest::Approx(1.0f));
}

namespace {

Entity body_2d(Scene& scene, Collider2DComponent::Shape shape, math::Vec2 size, float radius, float mass, math::Vec2 at) {
    const Entity e = scene.create("Float2D");
    scene.world().get<Transform>(e)->position = {at.x, at.y, 0};
    Collider2DComponent c;
    c.shape = shape;
    c.size = size;
    c.radius = radius;
    scene.world().add<Collider2DComponent>(e, c);
    RigidBody2DComponent rb;
    rb.mass = mass;
    scene.world().add<RigidBody2DComponent>(e, rb);
    return e;
}

} // namespace

TEST_CASE("buoyancy: 2D bodies float as 1 m thick slabs (ADR-1343)") {
    Scene scene;
    const Entity water = pool(scene);
    std::vector<std::string> events;
    (void)gameplay::listen(scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) {
        if (ev.name.rfind("water_", 0) == 0) events.push_back(ev.name);
    });
    // A 1 x 1 m crate of 500 kg floats half under; a 0.5 m circle of a quarter density a quarter.
    const Entity crate2 = body_2d(scene, Collider2DComponent::Shape::Box, {1, 1}, 0.5f, 500.0f, {-6, 0.7f});
    constexpr float kPi = 3.14159265f;
    const Entity ball = body_2d(scene, Collider2DComponent::Shape::Circle, {1, 1}, 0.5f, 250.0f * kPi * 0.25f, {0, 0.7f});
    const Entity rock = body_2d(scene, Collider2DComponent::Shape::Box, {0.5f, 0.5f}, 0.5f, 2000.0f, {6, 2});
    auto world = make_world();
    for (int i = 0; i < 900; ++i) world->step(scene, kDt);
    CHECK(std::abs(scene.world().get<Transform>(crate2)->position.y) < 0.03f);
    const WaterContact cc = world->water_contact(crate2);
    CHECK(cc.water == water);
    CHECK(cc.submerged == doctest::Approx(0.5f).epsilon(0.05));
    CHECK(world->water_contact(ball).submerged == doctest::Approx(0.25f).epsilon(0.08));
    CHECK(scene.world().get<Transform>(ball)->position.y > 0.1f);
    CHECK(scene.world().get<Transform>(rock)->position.y < -5.0f);
    CHECK(world->water_contact(rock).submerged == doctest::Approx(1.0f));
    CHECK(std::count(events.begin(), events.end(), "water_entered") == 3);
    // Out of the water: exited, no contact.
    scene.world().get<Transform>(crate2)->position = {60, 5, 0};
    world->step(scene, kDt);
    world->step(scene, kDt);
    CHECK(world->water_contact(crate2).water.is_null());
    CHECK(std::count(events.begin(), events.end(), "water_exited") == 1);
}

TEST_CASE("buoyancy: the current carries floating 2D bodies (ADR-1343)") {
    Scene scene;
    pool(scene, 0.0f, {1.5f, 0});
    const Entity raft = body_2d(scene, Collider2DComponent::Shape::Box, {2.0f, 0.4f}, 0.5f, 300.0f, {0, 1});
    auto world = make_world();
    for (int i = 0; i < 360; ++i) world->step(scene, kDt);
    CHECK(world->linear_velocity(raft).x == doctest::Approx(1.5f).epsilon(0.1));
    CHECK(scene.world().get<Transform>(raft)->position.x > 3.0f);
    CHECK(std::abs(scene.world().get<Transform>(raft)->position.y) < 0.5f);
}

TEST_CASE("buoyancy: a long 2D plank pitches by the wave line fitted along it (ADR-1346)") {
    auto max_tilt = [](bool fitted_scene_has_waves) {
        Scene scene;
        const Entity water = pool(scene, fitted_scene_has_waves ? 1.2f : 0.0f);
        auto& w = *scene.world().get<gameplay::WaterComponent>(water);
        w.wavelength = 12.0f;
        w.wave_direction = 0.0f;
        const Entity plank = body_2d(scene, Collider2DComponent::Shape::Box, {12, 0.5f}, 0.5f, 3000.0f, {0, 0.2f});
        auto world = make_world();
        float tilt = 0;
        int wet = 0;
        for (int i = 0; i < 900; ++i) {
            gameplay::advance_water_time(scene, kDt);
            world->step(scene, kDt);
            if (i <= 180) continue;
            const math::Vec3 up = scene.world().get<Transform>(plank)->rotation.rotate(math::Vec3{0, 1, 0});
            tilt = std::max(tilt, std::acos(std::clamp(up.y, -1.0f, 1.0f)));
            wet += world->water_contact(plank).water == water;
        }
        CHECK(wet > 600); // briefly clear of the steepest troughs at most
        return tilt;
    };
    const float calm = max_tilt(false), swell = max_tilt(true);
    MESSAGE("plank max tilt calm " << calm * 57.2958f << ", swell " << swell * 57.2958f << " degrees");
    CHECK(calm < 0.01f);
    CHECK(swell < 0.45f);
}
