// SPDX-License-Identifier: Apache-2.0
// Performance budgets for destruction, cloth and vehicles (ADR-0476). Each case builds a load a
// game scene could plausibly have, measures the physics step on the real Jolt backend and checks
// loose limits in optimised builds; Debug and sanitizer builds report the times only (ADR-2677).
// The Release numbers are recorded in docs/KNOWN_LIMITATIONS.md; the MESSAGE lines print them.
#include "gamut/physics/physics.hpp"
#include "../timing_budget.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::physics;
using scene::Scene;
using scene::Transform;

namespace {

constexpr float kDt = 1.0f / 60.0f;
using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

std::unique_ptr<PhysicsWorld> make_world() {
    auto w = PhysicsWorld::create({});
    REQUIRE(w.ok());
    return std::move(w.value());
}

void ground(Scene& scene, float size = 200.0f) {
    const Entity e = scene.create("Ground");
    scene.world().get<Transform>(e)->position = {0, -0.5f, 0};
    scene.world().add<ColliderComponent>(e, ColliderComponent{.size = {size, 1, size}});
}

} // namespace

TEST_CASE("budget: ten walls of 32 pieces shatter and their debris settles") {
    auto world = make_world();
    Scene scene;
    ground(scene);
    std::vector<Entity> walls;
    for (int i = 0; i < 10; ++i) {
        const Entity e = scene.create("Wall");
        scene.world().get<Transform>(e)->position = {static_cast<float>(i) * 5.0f - 22.5f, 1.0f, 0};
        scene.world().add<ColliderComponent>(e, ColliderComponent{.size = {3, 2, 0.3f}});
        RigidBodyComponent rb;
        rb.type = BodyType::Static;
        scene.world().add<RigidBodyComponent>(e, rb);
        DestructibleComponent d;
        d.pieces = 32;
        d.seed = 7u + static_cast<std::uint32_t>(i);
        d.strength = 10.0f;
        d.damage_radius = 3.0f; // frees the whole wall
        d.max_debris = 64;
        d.debris_lifetime = 0;
        scene.world().add<DestructibleComponent>(e, d);
        walls.push_back(e);
    }
    world->step(scene, kDt);
    for (const Entity w : walls) world->damage(w, scene.world().get<Transform>(w)->position, 1000.0f);
    auto t0 = Clock::now();
    world->step(scene, kDt); // fracture, fragment bodies, support pass
    const double break_ms = ms_since(t0);
    std::size_t pieces = 0, moving = 0;
    scene.world().each<DestructibleFragmentComponent>([&](Entity e, DestructibleFragmentComponent&) {
        ++pieces;
        if (scene.world().get<RigidBodyComponent>(e)->type == BodyType::Dynamic) ++moving;
    });
    CHECK(pieces == 320);
    CHECK(moving > 200);
    t0 = Clock::now();
    constexpr int kSteps = 180;
    double worst = 0;
    for (int i = 0; i < kSteps; ++i) {
        const auto s0 = Clock::now();
        world->step(scene, kDt);
        world->begin_frame();
        worst = std::max(worst, ms_since(s0));
    }
    const double step_ms = ms_since(t0) / kSteps;
    MESSAGE("destruction: 10 walls x 32 pieces break in " << break_ms << " ms; " << moving << " loose fragments step in "
                                                         << step_ms << " ms on average, worst " << worst << " ms");
    GAMUT_CHECK_BUDGET(break_ms, 2000.0);
    GAMUT_CHECK_BUDGET(step_ms, 200.0);
}

TEST_CASE("budget: sixteen 24 x 24 cloths (10,000 particles) simulate") {
    for (const bool self : {false, true}) {
        CAPTURE(self);
        auto world = make_world();
        Scene scene;
        ground(scene);
        for (int i = 0; i < 16; ++i) {
            const Entity e = scene.create("Banner");
            scene.world().get<Transform>(e)->position = {static_cast<float>(i % 4) * 3.0f, 3.0f,
                                                         static_cast<float>(i / 4) * 3.0f};
            scene.world().add<scene::MeshRendererComponent>(e);
            ClothComponent c;
            c.size = {2, 2};
            c.segments_x = c.segments_y = 24;
            c.self_collision = self; // ADR-1284 cost
            scene.world().add<ClothComponent>(e, c);
        }
        world->step(scene, kDt); // creates the soft bodies
        CHECK(world->stats().cloths == 16u);
        CHECK(world->stats().cloth_particles == 16u * 25u * 25u);
        constexpr int kSteps = 120;
        const auto t0 = Clock::now();
        for (int i = 0; i < kSteps; ++i)
            world->step(scene, kDt);
        const double step_ms = ms_since(t0) / kSteps;
        MESSAGE("cloth: 16 cloths, " << world->stats().cloth_particles << " particles, self-collision " << self << ": "
                                     << step_ms << " ms per step");
        GAMUT_CHECK_BUDGET(step_ms, 400.0);
    }
}

TEST_CASE("budget: thirty-two cars drive on their suspension") {
    auto w = PhysicsWorld::create({});
    REQUIRE(w.ok());
    auto world = std::move(w.value());
    Scene scene;
    ground(scene, 800.0f);
    std::vector<Entity> cars;
    for (int i = 0; i < 32; ++i) {
        const Entity c = scene.create("Car");
        scene.world().get<Transform>(c)->position = {static_cast<float>(i % 8) * 6.0f, 1.2f, static_cast<float>(i / 8) * 10.0f};
        scene.world().add<ColliderComponent>(c, ColliderComponent{.size = {1.8f, 0.6f, 4.0f}});
        RigidBodyComponent rb;
        rb.mass = 1500;
        scene.world().add<RigidBodyComponent>(c, rb);
        scene.world().add<VehicleComponent>(c);
        const math::Vec3 at[4] = {{0.9f, -0.3f, 1.4f}, {-0.9f, -0.3f, 1.4f}, {0.9f, -0.3f, -1.4f}, {-0.9f, -0.3f, -1.4f}};
        for (int k = 0; k < 4; ++k) {
            const Entity wh = scene.create("Wheel", c);
            scene.world().get<Transform>(wh)->position = at[k];
            VehicleWheelComponent wc;
            wc.steer_degrees = k < 2 ? 30.0f : 0.0f;
            wc.driven = k >= 2;
            scene.world().add<VehicleWheelComponent>(wh, wc);
        }
        cars.push_back(c);
    }
    world->step(scene, kDt);
    constexpr int kSteps = 240;
    const auto t0 = Clock::now();
    for (int i = 0; i < kSteps; ++i) {
        for (std::size_t k = 0; k < cars.size(); ++k)
            world->set_vehicle_input(cars[k], VehicleInput{.forward = 1.0f, .steer = k % 2 ? 0.3f : -0.3f});
        world->step(scene, kDt);
        world->begin_frame();
    }
    const double step_ms = ms_since(t0) / kSteps;
    float moved = 0;
    for (const Entity c : cars) moved += world->vehicle_state(c).speed;
    MESSAGE("vehicles: 32 cars: " << step_ms << " ms per step, mean speed " << moved / 32.0f << " m/s after 4 s");
    CHECK(moved / 32.0f > 3.0f); // they really drive
    GAMUT_CHECK_BUDGET(step_ms, 200.0);
}
