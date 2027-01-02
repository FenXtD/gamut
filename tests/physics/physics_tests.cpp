// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/jobs.hpp"
#include "gamut/gameplay/queries.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <ostream>

using namespace gamut;
using namespace gamut::physics;
using scene::Scene;
using scene::Transform;

namespace {

std::unique_ptr<PhysicsWorld> make_world(const PhysicsSettings& s) {
    auto w = PhysicsWorld::create(s);
    REQUIRE(w.ok());
    return std::move(w.value());
}

// A separate overload rather than a `PhysicsSettings s = {}` default argument: since
// PhysicsSettings gained a std::filesystem::path member, MSVC 14.52 crashes (C1001) generating
// code for the first test that calls make_world() with the defaulted by-value argument.
std::unique_ptr<PhysicsWorld> make_world() {
    const PhysicsSettings s;
    return make_world(s);
}

Entity ground_3d(Scene& scene) {
    const Entity g = scene.create("Ground");
    scene.world().get<Transform>(g)->position = {0, -0.5f, 0};
    ColliderComponent c;
    c.size = {20, 1, 20};
    scene.world().add<ColliderComponent>(g, c);
    return g;
}

Entity box_3d(Scene& scene, math::Vec3 p, BodyType type = BodyType::Dynamic) {
    const Entity e = scene.create("Box");
    scene.world().get<Transform>(e)->position = p;
    scene.world().add<ColliderComponent>(e, ColliderComponent{});
    RigidBodyComponent rb;
    rb.type = type;
    scene.world().add<RigidBodyComponent>(e, rb);
    return e;
}

Entity ground_2d(Scene& scene) {
    const Entity g = scene.create("Ground2D");
    scene.world().get<Transform>(g)->position = {0, -0.5f, 0};
    Collider2DComponent c;
    c.size = {20, 1};
    scene.world().add<Collider2DComponent>(g, c);
    return g;
}

Entity box_2d(Scene& scene, math::Vec3 p) {
    const Entity e = scene.create("Box2D");
    scene.world().get<Transform>(e)->position = p;
    scene.world().add<Collider2DComponent>(e, Collider2DComponent{});
    scene.world().add<RigidBody2DComponent>(e, RigidBody2DComponent{});
    return e;
}

void run(PhysicsWorld& w, Scene& scene, int steps, float dt = 1.0f / 60.0f) {
    for (int i = 0; i < steps; ++i) w.step(scene, dt);
}

bool has_event(const std::vector<ContactEvent>& evs, ContactEvent::Kind k, Entity a, Entity b, bool trigger) {
    return std::any_of(evs.begin(), evs.end(), [&](const ContactEvent& e) {
        return e.kind == k && e.trigger == trigger && ((e.a == a && e.b == b) || (e.a == b && e.b == a));
    });
}

} // namespace

TEST_CASE("3D dynamic box falls and rests on static ground") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_3d(scene);
    const Entity box = box_3d(scene, {0, 3, 0});
    w->begin_frame();
    run(*w, scene, 180);
    const float y = scene.world().get<Transform>(box)->position.y;
    CHECK(y == doctest::Approx(0.5f).epsilon(0.02));
    CHECK(w->has_body(box));
    CHECK(w->has_body(ground));
    CHECK(has_event(w->events(), ContactEvent::Kind::Begin, ground, box, false));
    const auto st = w->stats();
    CHECK(st.bodies_3d == 2);
    CHECK(st.steps == 180);
}

TEST_CASE("3D mass properties report the solver's mass, centre of mass and inertia (ADR-1507)") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_3d(scene);
    // A 2 kg, 1 x 2 x 3 m box whose collider sits 1 m above the entity, turned 90 degrees about Y.
    const Entity box = box_3d(scene, {4, 10, 0});
    auto& t = *scene.world().get<Transform>(box);
    t.rotation = math::Quat::axis_angle({0, 1, 0}, std::numbers::pi_v<float> * 0.5f);
    auto& c = *scene.world().get<ColliderComponent>(box);
    c.size = {1, 2, 3};
    c.offset = {0, 1, 0};
    scene.world().get<RigidBodyComponent>(box)->mass = 2.0f;
    CHECK_FALSE(w->mass_properties(box)); // no body before the first sync
    w->sync(scene, 0.0f);
    const auto m = w->mass_properties(box);
    REQUIRE(m);
    CHECK(m->dynamic);
    CHECK(m->mass == doctest::Approx(2.0f).epsilon(0.001));
    CHECK(m->center_of_mass.x == doctest::Approx(4.0f).epsilon(0.001));
    CHECK(m->center_of_mass.y == doctest::Approx(11.0f).epsilon(0.001));
    CHECK(m->local_center_of_mass.y == doctest::Approx(1.0f).epsilon(0.001));
    // A solid box: I = m (b^2 + c^2) / 12 about each axis; the three moments in some order.
    std::array<float, 3> got{m->inertia.x, m->inertia.y, m->inertia.z};
    std::ranges::sort(got);
    const float expect[3] = {2.0f * (1 + 4) / 12.0f, 2.0f * (1 + 9) / 12.0f, 2.0f * (4 + 9) / 12.0f};
    for (int i = 0; i < 3; ++i) CHECK(got[static_cast<std::size_t>(i)] == doctest::Approx(expect[i]).epsilon(0.02));
    // The axis with the largest moment is the one across the 2 x 3 face, the box's local X,
    // which the 90 degree turn points along world -Z or +Z.
    int big = 0;
    const float mom[3] = {m->inertia.x, m->inertia.y, m->inertia.z};
    for (int i = 1; i < 3; ++i)
        if (mom[i] > mom[big]) big = i;
    const math::Vec3 axis = m->principal_axes.rotate(big == 0 ? math::Vec3{1, 0, 0} : big == 1 ? math::Vec3{0, 1, 0} : math::Vec3{0, 0, 1});
    CHECK(std::abs(axis.z) == doctest::Approx(1.0f).epsilon(0.01));
    // Static ground: a body with no mass.
    const auto g = w->mass_properties(ground);
    REQUIRE(g);
    CHECK_FALSE(g->dynamic);
    CHECK(g->mass == 0.0f);
    CHECK(g->center_of_mass.y == doctest::Approx(-0.5f));
}

TEST_CASE("3D simulation on the job system matches expectations") {
    jobs::JobSystem js(2);
    PhysicsSettings s;
    s.jobs = &js;
    Scene scene;
    auto w = make_world(s);
    ground_3d(scene);
    std::vector<Entity> boxes;
    for (int i = 0; i < 20; ++i) boxes.push_back(box_3d(scene, {static_cast<float>(i % 5) * 1.5f - 3, 1.0f + static_cast<float>(i) * 0.4f, 0}));
    run(*w, scene, 240);
    for (Entity b : boxes) CHECK(scene.world().get<Transform>(b)->position.y > 0.3f);
}

TEST_CASE("3D raycast and overlap queries") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_3d(scene);
    const Entity box = box_3d(scene, {0, 3, 0}, BodyType::Static);
    w->sync(scene, 1.0f / 60);
    auto hit = w->raycast({0, 10, 0}, {0, -1, 0}, 100);
    REQUIRE(hit);
    CHECK(hit->entity == box);
    CHECK(hit->point.y == doctest::Approx(3.5f).epsilon(0.01));
    CHECK(hit->normal.y == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(hit->distance == doctest::Approx(6.5f).epsilon(0.01));
    // Ignore the box: the ground is next.
    hit = w->raycast({0, 10, 0}, {0, -1, 0}, 100, kAllLayers, box);
    REQUIRE(hit);
    CHECK(hit->entity == ground);
    CHECK_FALSE(w->raycast({0, 10, 0}, {0, 1, 0}, 100));
    const auto near_box = w->overlap_sphere({0, 3, 0}, 0.25f);
    REQUIRE(near_box.size() == 1);
    CHECK(near_box[0] == box);
    CHECK(w->overlap_box({0, 1.5f, 0}, {5, 2.1f, 5}).size() == 2);
}

TEST_CASE("3D raycast_all returns every surface in order; bind installs the segment query") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_3d(scene);
    const Entity low = box_3d(scene, {0, 1, 0}, BodyType::Static);
    const Entity high = box_3d(scene, {0, 4, 0}, BodyType::Static);
    const Entity trig = box_3d(scene, {0, 6, 0}, BodyType::Static);
    scene.world().get<ColliderComponent>(trig)->is_trigger = true;
    w->sync(scene, 1.0f / 60);
    const auto hits = w->raycast_all({0, 10, 0}, {0, -2, 0}, 100);
    REQUIRE(hits.size() == 3); // the trigger is not a surface
    CHECK(hits[0].entity == high);
    CHECK(hits[0].distance == doctest::Approx(5.5f).epsilon(0.01));
    CHECK(hits[1].entity == low);
    CHECK(hits[1].point.y == doctest::Approx(1.5f).epsilon(0.01));
    CHECK(hits[2].entity == ground);
    CHECK(hits[2].normal.y == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(w->raycast_all({0, 10, 0}, {0, -1, 0}, 100, kAllLayers, 2).size() == 2);
    CHECK(w->raycast_all({0, 10, 0}, {0, -1, 0}, 7.0f).size() == 1); // max distance
    CHECK(w->raycast_all({0, 10, 0}, {0, 0, 0}, 7.0f).empty());

    CHECK_FALSE(gameplay::has_segment_query(scene));
    bind(scene, w.get());
    std::vector<gameplay::SegmentHit> seg;
    REQUIRE(gameplay::segment_hits(scene, {0, 10, 0}, {0, 2, 0}, 8, seg));
    REQUIRE(seg.size() == 1);
    CHECK(seg[0].entity == high);
    CHECK(seg[0].distance == doctest::Approx(5.5f).epsilon(0.01));
    bind(scene, nullptr);
    CHECK_FALSE(gameplay::segment_hits(scene, {0, 10, 0}, {0, 2, 0}, 8, seg));
    CHECK(seg.empty());
}

TEST_CASE("3D layer masks filter collisions and queries") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_3d(scene);
    scene.world().get<ColliderComponent>(ground)->layer = 1;
    const Entity ghost = box_3d(scene, {0, 2, 0});
    scene.world().get<ColliderComponent>(ghost)->mask = kAllLayers & ~(1u << 1);
    run(*w, scene, 120);
    CHECK(scene.world().get<Transform>(ghost)->position.y < -2.0f); // fell through
    CHECK_FALSE(w->raycast({0, 10, 0}, {0, -1, 0}, 100, 1u << 0, ghost));
    CHECK(w->raycast({0, 10, 0}, {0, -1, 0}, 100, 1u << 1, ghost));
}

TEST_CASE("layer collision matrix: layers it separates pass through each other in 3D and 2D (ADR-0505)") {
    PhysicsSettings s;
    s.layer_matrix[1] &= ~(1u << 2); // layers 1 and 2 never touch (both directions)
    s.layer_matrix[2] &= ~(1u << 1);
    for (const bool separated : {true, false}) {
        CAPTURE(separated);
        Scene scene;
        auto w = make_world(separated ? s : PhysicsSettings{});
        const Entity ground = ground_3d(scene);
        scene.world().get<ColliderComponent>(ground)->layer = 1;
        const Entity box = box_3d(scene, {0, 2, 0});
        scene.world().get<ColliderComponent>(box)->layer = 2;
        const Entity g2 = ground_2d(scene);
        scene.world().get<Collider2DComponent>(g2)->layer = 1;
        const Entity b2 = box_2d(scene, {0, 2, 0});
        scene.world().get<Collider2DComponent>(b2)->layer = 2;
        run(*w, scene, 120);
        CHECK((scene.world().get<Transform>(box)->position.y < -2.0f) == separated);
        CHECK((scene.world().get<Transform>(b2)->position.y < -2.0f) == separated);
    }
}

TEST_CASE("layer_query_mask: queries see what a body on that layer would touch (ADR-1288)") {
    PhysicsSettings s;
    s.layer_matrix[1] &= ~(1u << 2); // layers 1 and 2 never touch
    s.layer_matrix[2] &= ~(1u << 1);
    Scene scene;
    auto w = make_world(s);
    const Entity ground = ground_3d(scene);
    scene.world().get<ColliderComponent>(ground)->layer = 1;
    const Entity g2 = ground_2d(scene);
    scene.world().get<Collider2DComponent>(g2)->layer = 1;
    run(*w, scene, 1);
    CHECK(w->layer_query_mask(2) == (kAllLayers & ~(1u << 1)));
    CHECK(w->layer_query_mask(0) == kAllLayers);
    CHECK(w->layer_query_mask(-1) == kAllLayers);
    CHECK(w->layer_query_mask(kMaxLayers) == kAllLayers);
    CHECK_FALSE(w->raycast({0, 10, 0}, {0, -1, 0}, 100, w->layer_query_mask(2)));
    CHECK(w->raycast({0, 10, 0}, {0, -1, 0}, 100, w->layer_query_mask(3)));
    CHECK_FALSE(w->raycast_2d({0, 10}, {0, -1}, 100, w->layer_query_mask(2)));
    CHECK(w->raycast_2d({0, 10}, {0, -1}, 100, w->layer_query_mask(0)));
    CHECK(w->overlap_sphere({0, 0, 0}, 1, w->layer_query_mask(2)).empty());
    CHECK_FALSE(w->overlap_sphere({0, 0, 0}, 1, w->layer_query_mask(0)).empty());
}

TEST_CASE("raycasts that ignore an entity filter as its body collides by default (ADR-2691)") {
    PhysicsSettings s;
    s.layer_matrix[1] &= ~(1u << 2); // layers 1 and 2 never touch
    s.layer_matrix[2] &= ~(1u << 1);
    Scene scene;
    auto w = make_world(s);
    const Entity ground = ground_3d(scene);
    scene.world().get<ColliderComponent>(ground)->layer = 1;
    const Entity g2 = ground_2d(scene);
    scene.world().get<Collider2DComponent>(g2)->layer = 1;
    // Bodies on layer 2 (3D box, 3D character, 2D box, 2D character) stand beside the ray.
    const Entity box = box_3d(scene, {5, 3, 0}, BodyType::Kinematic);
    scene.world().get<ColliderComponent>(box)->layer = 2;
    const Entity ch = scene.create("Character");
    scene.world().get<Transform>(ch)->position = {-5, 0, 0};
    CharacterControllerComponent cc;
    cc.layer = 2;
    scene.world().add<CharacterControllerComponent>(ch, cc);
    const Entity b2 = box_2d(scene, {5, 3, 0});
    scene.world().get<Collider2DComponent>(b2)->layer = 2;
    scene.world().get<RigidBody2DComponent>(b2)->type = BodyType::Kinematic;
    const Entity c2 = scene.create("Character2D");
    scene.world().get<Transform>(c2)->position = {-5, 3, 0};
    CharacterController2DComponent cc2;
    cc2.layer = 2;
    scene.world().add<CharacterController2DComponent>(c2, cc2);
    // On layer 0, with a collider mask without layer 1.
    const Entity masked = box_3d(scene, {8, 3, 0}, BodyType::Kinematic);
    scene.world().get<ColliderComponent>(masked)->mask = kAllLayers & ~(1u << 1);
    // On layer 3, which the ground's own mask leaves out.
    const Entity other = box_3d(scene, {-8, 3, 0}, BodyType::Kinematic);
    scene.world().get<ColliderComponent>(other)->layer = 3;
    scene.world().get<ColliderComponent>(ground)->mask = kAllLayers & ~(1u << 3);
    run(*w, scene, 1);
    REQUIRE(w->has_body(box));
    REQUIRE(w->has_body(ch));
    REQUIRE(w->has_body(b2));
    REQUIRE(w->has_body(c2));

    const math::Vec3 from{0, 10, 0}, down{0, -1, 0};
    // No ignored entity, or an explicit mask: the raw layer test, as before.
    CHECK(w->raycast(from, down, 100));
    CHECK(w->raycast(from, down, 100, kAllLayers, box));
    CHECK(w->raycast_2d({0, 10}, {0, -1}, 100, kAllLayers, b2));
    // As a layer-2 body or character: layer 1 is not touched.
    CHECK_FALSE(w->raycast(from, down, 100, kDefaultQueryMask, box));
    CHECK_FALSE(w->raycast(from, down, 100, kDefaultQueryMask, ch));
    CHECK_FALSE(w->raycast_2d({0, 10}, {0, -1}, 100, kDefaultQueryMask, b2));
    CHECK_FALSE(w->raycast_2d({0, 10}, {0, -1}, 100, kDefaultQueryMask, c2));
    // The ignored body's collider mask counts, and so does the hit's.
    CHECK_FALSE(w->raycast(from, down, 100, kDefaultQueryMask, masked));
    CHECK_FALSE(w->raycast(from, down, 100, kDefaultQueryMask, other));
    // A layer-0 body with the default mask still sees the ground; the raw mask still narrows.
    const Entity plain = box_3d(scene, {0, 30, 10}, BodyType::Kinematic);
    run(*w, scene, 1);
    const auto hit = w->raycast(from, down, 100, kDefaultQueryMask, plain);
    REQUIRE(hit);
    CHECK(hit->entity == ground);
    CHECK_FALSE(w->raycast(from, down, 100, kQueryAsIgnored | (kAllLayers & ~(1u << 1)), plain));
    // An ignored entity without a body leaves the flag without effect.
    CHECK(w->raycast(from, down, 100, kDefaultQueryMask, scene.create("NoBody")));
}

TEST_CASE("3D triggers report enter and exit") {
    Scene scene;
    auto w = make_world();
    const Entity trigger = scene.create("Trigger");
    scene.world().get<Transform>(trigger)->position = {0, 2, 0};
    ColliderComponent tc;
    tc.size = {2, 0.5f, 2};
    tc.is_trigger = true;
    scene.world().add<ColliderComponent>(trigger, tc);
    const Entity ball = box_3d(scene, {0, 4, 0});
    bool entered = false, exited = false;
    for (int i = 0; i < 180; ++i) {
        w->begin_frame();
        w->step(scene, 1.0f / 60);
        entered |= has_event(w->events(), ContactEvent::Kind::Begin, trigger, ball, true);
        exited |= has_event(w->events(), ContactEvent::Kind::End, trigger, ball, true);
    }
    CHECK(entered);
    CHECK(exited);
    // A trigger does not stop the body.
    CHECK(scene.world().get<Transform>(ball)->position.y < 0.0f);
}

TEST_CASE("3D kinematic bodies follow their transform and push dynamic bodies") {
    Scene scene;
    auto w = make_world();
    ground_3d(scene);
    const Entity pusher = box_3d(scene, {-3, 0.5f, 0}, BodyType::Kinematic);
    const Entity box = box_3d(scene, {0, 0.5f, 0});
    for (int i = 0; i < 120; ++i) {
        scene.world().get<Transform>(pusher)->position.x += 0.05f;
        w->step(scene, 1.0f / 60);
    }
    CHECK(scene.world().get<Transform>(pusher)->position.x == doctest::Approx(3.0f));
    CHECK(scene.world().get<Transform>(box)->position.x > 3.4f);
}

TEST_CASE("3D teleport, velocity control and body removal") {
    Scene scene;
    auto w = make_world();
    w->set_gravity({0, 0, 0});
    CHECK(w->gravity().y == doctest::Approx(0));
    const Entity box = box_3d(scene, {0, 0, 0});
    w->sync(scene, 1.0f / 60);
    w->set_linear_velocity(box, {2, 0, 0});
    run(*w, scene, 60);
    CHECK(scene.world().get<Transform>(box)->position.x == doctest::Approx(2.0f).epsilon(0.05));
    CHECK(w->linear_velocity(box).x == doctest::Approx(2.0f).epsilon(0.05));
    scene.world().get<Transform>(box)->position = {10, 10, 10}; // teleport
    w->step(scene, 1.0f / 60);
    CHECK(scene.world().get<Transform>(box)->position.y == doctest::Approx(10.0f).epsilon(0.01));
    w->add_impulse(box, {0, 5, 0}); // mass 1 -> +5 m/s
    CHECK(w->linear_velocity(box).y == doctest::Approx(5.0f).epsilon(0.01));
    scene.world().remove<ColliderComponent>(box);
    w->sync(scene, 1.0f / 60);
    CHECK_FALSE(w->has_body(box));
}

TEST_CASE("3D dynamic children write back local transforms") {
    Scene scene;
    auto w = make_world();
    ground_3d(scene);
    const Entity parent = scene.create("Parent");
    scene.world().get<Transform>(parent)->position = {5, 0, 0};
    const Entity child = box_3d(scene, {0, 3, 0});
    scene.set_parent(child, parent);
    run(*w, scene, 180);
    const auto* t = scene.world().get<Transform>(child);
    CHECK(t->position.x == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(t->position.y == doctest::Approx(0.5f).epsilon(0.02));
}

TEST_CASE("2D dynamic box lands, preserves z and reports contacts") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_2d(scene);
    const Entity box = box_2d(scene, {0, 3, 7});
    w->begin_frame();
    run(*w, scene, 180);
    const auto* t = scene.world().get<Transform>(box);
    CHECK(t->position.y == doctest::Approx(0.5f).epsilon(0.02));
    CHECK(t->position.z == doctest::Approx(7.0f));
    CHECK(has_event(w->events(), ContactEvent::Kind::Begin, ground, box, false));
    for (const auto& e : w->events()) CHECK(e.is_2d);
    CHECK(w->stats().bodies_2d == 2);
}

TEST_CASE("2D on the job system with many bodies") {
    jobs::JobSystem js(2);
    PhysicsSettings s;
    s.jobs = &js;
    Scene scene;
    auto w = make_world(s);
    ground_2d(scene);
    std::vector<Entity> boxes;
    for (int i = 0; i < 60; ++i)
        boxes.push_back(box_2d(scene, {static_cast<float>(i % 10) * 1.1f - 5, 1.0f + static_cast<float>(i / 10) * 1.1f, 0}));
    run(*w, scene, 300);
    for (Entity b : boxes) CHECK(scene.world().get<Transform>(b)->position.y > 0.3f);
}

TEST_CASE("2D raycast, overlaps, triggers and fixed rotation") {
    Scene scene;
    auto w = make_world();
    const Entity ground = ground_2d(scene);
    const Entity trigger = scene.create("Coin");
    scene.world().get<Transform>(trigger)->position = {0, 2, 0};
    Collider2DComponent tc;
    tc.shape = Collider2DComponent::Shape::Circle;
    tc.radius = 0.4f;
    tc.is_trigger = true;
    scene.world().add<Collider2DComponent>(trigger, tc);
    const Entity player = box_2d(scene, {0, 5, 0});
    scene.world().get<RigidBody2DComponent>(player)->fixed_rotation = true;
    w->sync(scene, 1.0f / 60);
    auto hit = w->raycast_2d({3, 10}, {0, -1}, 50);
    REQUIRE(hit);
    CHECK(hit->entity == ground);
    CHECK(hit->point.y == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(hit->normal.y == doctest::Approx(1.0f).epsilon(0.01));
    // Triggers are ignored by queries.
    hit = w->raycast_2d({0, 3}, {0, -1}, 50);
    REQUIRE(hit);
    CHECK(hit->entity == ground);
    CHECK(w->overlap_circle_2d({0, 5}, 0.2f) == std::vector<Entity>{player});
    CHECK(w->overlap_box_2d({0, 2.5f}, {10, 3}).size() == 2);
    bool entered = false;
    for (int i = 0; i < 180; ++i) {
        w->begin_frame();
        w->add_torque(player, {0, 0, 50});
        w->step(scene, 1.0f / 60);
        entered |= has_event(w->events(), ContactEvent::Kind::Begin, trigger, player, true);
    }
    CHECK(entered);
    const auto* t = scene.world().get<Transform>(player);
    CHECK(t->position.y == doctest::Approx(0.5f).epsilon(0.02));
    CHECK(std::abs(t->rotation.z) < 1e-3f);
}

TEST_CASE("2D kinematic platform carries its own transform") {
    Scene scene;
    auto w = make_world();
    const Entity platform = scene.create("Platform");
    Collider2DComponent c;
    c.size = {3, 0.5f};
    scene.world().add<Collider2DComponent>(platform, c);
    RigidBody2DComponent rb;
    rb.type = BodyType::Kinematic;
    scene.world().add<RigidBody2DComponent>(platform, rb);
    const Entity box = box_2d(scene, {0, 1, 0});
    run(*w, scene, 60);
    for (int i = 0; i < 60; ++i) {
        scene.world().get<Transform>(platform)->position.y += 0.02f;
        w->step(scene, 1.0f / 60);
    }
    CHECK(scene.world().get<Transform>(box)->position.y == doctest::Approx(1.2f + 0.25f + 0.5f).epsilon(0.02));
}

TEST_CASE("physics components are reflected and round-trip through scene files") {
    register_components();
    for (const char* name : {"RigidBody", "Collider", "RigidBody2D", "Collider2D"}) CHECK(scene::find_schema(name));
    Scene scene;
    const Entity e = scene.create("Body");
    RigidBodyComponent rb;
    rb.type = BodyType::Kinematic;
    rb.mass = 3.5f;
    rb.lock_rotation = true;
    rb.linear_velocity = {1, 2, 3};
    ColliderComponent col;
    col.shape = ColliderComponent::Shape::Capsule;
    col.radius = 0.3f;
    col.height = 1.8f;
    col.is_trigger = true;
    col.layer = 3;
    col.mask = 0x00F0;
    scene.world().add<RigidBodyComponent>(e, rb);
    scene.world().add<ColliderComponent>(e, col);
    RigidBody2DComponent rb2;
    rb2.fixed_rotation = true;
    Collider2DComponent c2;
    c2.shape = Collider2DComponent::Shape::Circle;
    scene.world().add<RigidBody2DComponent>(e, rb2);
    scene.world().add<Collider2DComponent>(e, c2);
    const json::Value doc = scene.save();
    Scene loaded;
    REQUIRE(loaded.load(doc).ok());
    Entity le;
    loaded.world().each<ColliderComponent>([&](Entity x, ColliderComponent&) { le = x; });
    REQUIRE_FALSE(le.is_null());
    CHECK(*loaded.world().get<RigidBodyComponent>(le) == rb);
    CHECK(*loaded.world().get<ColliderComponent>(le) == col);
    CHECK(*loaded.world().get<RigidBody2DComponent>(le) == rb2);
    CHECK(*loaded.world().get<Collider2DComponent>(le) == c2);
    // Invalid enum names are rejected.
    const auto* schema = scene::find_schema("Collider");
    ColliderComponent tmp;
    auto bad = json::parse(R"({"shape":"pyramid"})");
    REQUIRE(bad.ok());
    CHECK_FALSE(schema->load(&tmp, bad.value()).ok());
}

TEST_CASE("simulation systems bind the world and gather a tick's events") {
    Scene scene;
    auto w = make_world();
    gameplay::Simulation sim;
    add_physics_systems(sim, *w);
    const Entity ground = ground_3d(scene);
    const Entity box = box_3d(scene, {0, 0.7f, 0});
    bool began = false;
    for (int i = 0; i < 60; ++i) {
        sim.tick(scene, 1.0f / 60);
        began |= has_event(w->events(), ContactEvent::Kind::Begin, ground, box, false);
    }
    CHECK(began);
    CHECK(world_of(scene) == w.get());
}

TEST_CASE("collider wireframes are generated without a simulation") {
    Scene scene;
    ground_3d(scene);
    ground_2d(scene);
    std::vector<DebugLine> lines;
    collider_lines(scene, lines);
    CHECK(lines.size() == 12 + 4);
}

TEST_CASE("ConstantForce pushes dynamic bodies every step, in world or local axes (ADR-0973)") {
    Scene scene;
    auto w = make_world();
    w->set_gravity({0, 0, 0});
    const Entity a = box_3d(scene, {0, 0, 0});
    scene.world().get<RigidBodyComponent>(a)->linear_damping = 0;
    scene.world().add<ConstantForceComponent>(a, ConstantForceComponent{.force = {2, 0, 0}});
    // Heavy body, acceleration mode: mass does not matter.
    const Entity b = box_3d(scene, {0, 0, 10});
    scene.world().get<RigidBodyComponent>(b)->mass = 8;
    scene.world().get<RigidBodyComponent>(b)->linear_damping = 0;
    scene.world().add<ConstantForceComponent>(b, ConstantForceComponent{.force = {0, 3, 0}, .acceleration = true});
    // Turned 90 degrees about Y: local +X thrust points along world -Z.
    const Entity c = box_3d(scene, {10, 0, 0});
    scene.world().get<Transform>(c)->rotation = math::Quat::axis_angle({0, 1, 0}, std::numbers::pi_v<float> * 0.5f);
    scene.world().get<RigidBodyComponent>(c)->linear_damping = 0;
    scene.world().get<RigidBodyComponent>(c)->lock_rotation = true;
    scene.world().add<ConstantForceComponent>(c, ConstantForceComponent{.relative_force = {1, 0, 0}});
    // Kinematic and disabled ones do nothing.
    const Entity k = box_3d(scene, {-10, 0, 0}, BodyType::Kinematic);
    scene.world().add<ConstantForceComponent>(k, ConstantForceComponent{.force = {0, 100, 0}});
    const Entity off = box_3d(scene, {-10, 0, 10});
    scene.world().add<ConstantForceComponent>(off, ConstantForceComponent{.enabled = false, .force = {0, 100, 0}});

    w->sync(scene, 1.0f / 60);
    CHECK(apply_constant_forces(scene, *w) == 3);
    run(*w, scene, 60); // one second
    CHECK(w->linear_velocity(a).x == doctest::Approx(2.0f).epsilon(0.05)); // F / m * t
    CHECK(w->linear_velocity(b).y == doctest::Approx(3.0f).epsilon(0.05));
    const math::Vec3 vc = w->linear_velocity(c);
    CHECK(std::abs(vc.x) < 0.05f);
    CHECK(std::abs(std::abs(vc.z) - 1.0f) < 0.05f);
    CHECK(w->linear_velocity(off).y == doctest::Approx(0.0f));
    CHECK(scene.world().get<Transform>(k)->position.y == doctest::Approx(0.0f));

    // Non-finite values are ignored instead of poisoning the body.
    scene.world().get<ConstantForceComponent>(a)->force = {std::numeric_limits<float>::quiet_NaN(), 0, 0};
    run(*w, scene, 2);
    CHECK(std::isfinite(w->linear_velocity(a).x));
}

TEST_CASE("ConstantForce is a reflected Physics 3D component") {
    register_components();
    const auto* info = scene::find_schema("ConstantForce");
    REQUIRE(info);
    CHECK(info->category == "Physics 3D");
}
