// SPDX-License-Identifier: Apache-2.0
// CPU particles against real physics colliders through runtime::physics_particle_collider (ADR-0306).
#include "gamut/particles/particles.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/runtime/physics_ground_probe.hpp"

#include <doctest.h>

#include <algorithm>
#include <ostream>

using namespace gamut;
using math::Vec3;
using scene::Entity;
using scene::Scene;

TEST_CASE("CPU particles land on physics colliders and bounce off walls") {
    physics::register_components();
    Scene s;
    const auto box = [&](Vec3 pos, Vec3 half) {
        const Entity e = s.create("Box");
        s.world().get<scene::Transform>(e)->position = pos;
        physics::ColliderComponent c;
        c.size = half * 2.0f;
        s.world().add<physics::ColliderComponent>(e, c);
    };
    box({0, -0.5f, 0}, {5, 0.5f, 5});    // floor, top at y = 0
    box({1.5f, 1, 0}, {0.1f, 1, 5});     // wall, face at x = 1.4
    const Entity fx = s.create("Sparks");
    s.world().get<scene::Transform>(fx)->position = {0, 1, 0};
    s.world().get<scene::Transform>(fx)->rotation = math::Quat::axis_angle({0, 0, 1}, -3.14159265f * 0.5f); // +Y -> +X
    auto& c = s.world().add<particles::ParticleEmitterComponent>(fx);
    c.rate = 0;
    c.burst = 32;
    c.loop = false;
    c.shape = particles::Shape::Point;
    c.angle = 10;
    c.speed_min = c.speed_max = 4;
    c.gravity = {0, -9.81f, 0};
    c.lifetime_min = c.lifetime_max = 4;
    c.collision = true;
    c.bounce = 0.3f;
    c.friction = 0.5f;
    c.seed = 5;
    auto pw = physics::PhysicsWorld::create({});
    REQUIRE(pw.ok());
    auto world = std::move(pw.value());
    world->step(s, 1.0f / 60.0f);
    jobs::JobSystem js(2);
    particles::ParticleSystem sys({.jobs = &js, .parallel_threshold = 1, .collider = runtime::physics_particle_collider(*world)});
    std::uint32_t contacts = 0;
    float max_x = -10, min_y = 10;
    for (int f = 0; f < 180; ++f) {
        sys.update(s, 1.0f / 60.0f);
        contacts += sys.stats().collisions;
        std::vector<particles::EmitterView> views;
        particles::gather(s, views);
        for (const auto& v : views)
            for (const auto& b : v.billboards) {
                max_x = std::max(max_x, b.position.x);
                min_y = std::min(min_y, b.position.y);
            }
    }
    MESSAGE("contacts " << contacts << ", max x " << max_x << ", min y " << min_y);
    CHECK(contacts >= 32);
    CHECK(max_x < 1.41f);  // nothing passed the wall
    CHECK(min_y > -0.01f); // nothing fell through the floor
    CHECK(particles::status(s, fx).alive == 32);
}
