// SPDX-License-Identifier: Apache-2.0
// Approximate convex decomposition (V-HACD, ADR-0705): the decomposition itself and decomposed
// convex colliders on static and dynamic bodies, synchronous and on the job system.
#include "gamut/physics/physics.hpp"
#include "gamut/core/jobs.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <thread>

using namespace gamut;
using namespace gamut::physics;
using scene::Scene;
using scene::Transform;

namespace {

// Closed axis-aligned box with outward-facing triangles.
void add_box(std::vector<math::Vec3>& p, std::vector<std::uint32_t>& idx, math::Vec3 lo, math::Vec3 hi) {
    const auto b = static_cast<std::uint32_t>(p.size());
    for (int i = 0; i < 8; ++i) p.push_back({(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z});
    const std::uint32_t f[12][3] = {{0, 2, 1}, {1, 2, 3}, {4, 5, 6}, {5, 7, 6}, {0, 1, 4}, {1, 5, 4},
                                    {2, 6, 3}, {3, 6, 7}, {0, 4, 2}, {2, 4, 6}, {1, 3, 5}, {3, 7, 5}};
    for (const auto& t : f) idx.insert(idx.end(), {b + t[0], b + t[1], b + t[2]});
}

// A "U": a 3 x 0.5 x 1 base with two 0.5-wide pillars rising to y = 2, leaving a 2 m wide notch
// over x in [-1, 1] whose floor is at y = 0.5. Its single convex hull fills the notch.
scene::ProceduralMesh u_shape() {
    scene::ProceduralMesh pm;
    std::vector<std::uint32_t> idx;
    add_box(pm.positions, idx, {-1.5f, 0, -0.5f}, {1.5f, 0.5f, 0.5f});
    add_box(pm.positions, idx, {-1.5f, 0.5f, -0.5f}, {-1.0f, 2.0f, 0.5f});
    add_box(pm.positions, idx, {1.0f, 0.5f, -0.5f}, {1.5f, 2.0f, 0.5f});
    pm.indices = std::move(idx);
    return pm;
}

std::shared_ptr<const CollisionMesh> u_collision_mesh() {
    scene::ProceduralMesh pm = u_shape();
    auto m = make_collision_mesh(std::move(pm.positions), std::move(pm.indices));
    REQUIRE(m.ok());
    return *m;
}

Entity u_entity(Scene& scene, ColliderComponent::Shape shape, bool decompose, math::Vec3 pos, bool dynamic) {
    auto pm = scene::publish_mesh(u_shape());
    REQUIRE(pm.ok());
    const Entity e = scene.create("U");
    scene.world().get<Transform>(e)->position = pos;
    scene.world().add<scene::ProceduralMeshComponent>(e, scene::ProceduralMeshComponent{*pm});
    ColliderComponent c;
    c.shape = shape;
    c.decompose = decompose;
    c.max_hulls = 8;
    scene.world().add<ColliderComponent>(e, c);
    if (dynamic) {
        RigidBodyComponent rb;
        rb.mass = 20;
        scene.world().add<RigidBodyComponent>(e, rb);
    }
    return e;
}

void run(PhysicsWorld& w, Scene& scene, int steps) {
    for (int i = 0; i < steps; ++i) w.step(scene, 1.0f / 60.0f);
}

} // namespace

TEST_CASE("decompose_convex splits a concave mesh into pieces that leave its notch open (ADR-0705)") {
    const auto mesh = u_collision_mesh();
    ConvexDecompositionSettings s;
    s.max_hulls = 8;
    const auto t0 = std::chrono::steady_clock::now();
    auto hulls = decompose_convex(*mesh, s);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(hulls.ok());
    MESSAGE("U shape (36 triangles) decomposed into " << hulls->size() << " hulls in " << ms << " ms");
    CHECK(hulls->size() >= 3); // base + two pillars at least
    CHECK(hulls->size() <= 8);
    for (const auto& h : *hulls) {
        CHECK(h.size() >= 4);
        for (const math::Vec3 p : h) {
            CHECK(p.x >= -1.55f);
            CHECK(p.x <= 1.55f);
            CHECK(p.y >= -0.05f);
            CHECK(p.y <= 2.05f);
        }
    }
    // No piece reaches into the middle of the notch (x near 0, above the base).
    for (const auto& h : *hulls) {
        bool spans_notch_top = false;
        float lo = 1e9f, hi = -1e9f, top = -1e9f;
        for (const math::Vec3 p : h) lo = std::min(lo, p.x), hi = std::max(hi, p.x), top = std::max(top, p.y);
        spans_notch_top = lo < -0.2f && hi > 0.2f && top > 1.0f;
        CHECK_FALSE(spans_notch_top);
    }
    // Deterministic: the same input decomposes identically.
    auto again = decompose_convex(*mesh, s);
    REQUIRE(again.ok());
    REQUIRE(again->size() == hulls->size());
    for (std::size_t i = 0; i < hulls->size(); ++i) {
        REQUIRE((*again)[i].size() == (*hulls)[i].size());
        for (std::size_t k = 0; k < (*hulls)[i].size(); ++k) {
            CHECK((*again)[i][k].x == (*hulls)[i][k].x);
            CHECK((*again)[i][k].y == (*hulls)[i][k].y);
            CHECK((*again)[i][k].z == (*hulls)[i][k].z);
        }
    }
    // A budget of one piece is the hull; a convex box stays one piece.
    s.max_hulls = 1;
    auto one = decompose_convex(*mesh, s);
    REQUIRE(one.ok());
    CHECK(one->size() == 1);
    std::vector<math::Vec3> bp;
    std::vector<std::uint32_t> bi;
    add_box(bp, bi, {0, 0, 0}, {1, 1, 1});
    auto box = make_collision_mesh(std::move(bp), std::move(bi));
    REQUIRE(box.ok());
    auto box_hulls = decompose_convex(**box, {});
    REQUIRE(box_hulls.ok());
    CHECK(box_hulls->size() == 1);
    // Meshes with nothing to decompose fail instead of producing garbage.
    auto empty = make_collision_mesh({}, {});
    REQUIRE(empty.ok());
    CHECK_FALSE(decompose_convex(**empty).ok());
    auto degenerate = make_collision_mesh({{0, 0, 0}, {1, 0, 0}}, {0, 1, 1});
    REQUIRE(degenerate.ok());
    CHECK_FALSE(decompose_convex(**degenerate).ok());
}

TEST_CASE("a decomposed convex collider keeps the notch a single hull fills (ADR-0705)") {
    Scene scene;
    auto created = PhysicsWorld::create();
    REQUIRE(created.ok());
    PhysicsWorld& w = *created.value();
    const Entity hull = u_entity(scene, ColliderComponent::Shape::Convex, false, {0, 0, 0}, false);
    const Entity pieces = u_entity(scene, ColliderComponent::Shape::Convex, true, {0, 0, 10}, false);
    run(w, scene, 1);
    REQUIRE(w.has_body(hull));
    REQUIRE(w.has_body(pieces));
    // Straight down into the notch: the hull's lid is at the pillar tops, the pieces leave the
    // notch open down to the base.
    const auto on_hull = w.raycast({0, 5, 0}, {0, -1, 0}, 20);
    REQUIRE(on_hull.has_value());
    CHECK(on_hull->entity == hull);
    CHECK(on_hull->point.y == doctest::Approx(2.0f).epsilon(0.03));
    const auto on_pieces = w.raycast({0, 5, 10}, {0, -1, 0}, 20);
    REQUIRE(on_pieces.has_value());
    CHECK(on_pieces->entity == pieces);
    CHECK(on_pieces->point.y < 0.7f);
    CHECK(on_pieces->point.y > 0.3f);
    // The pillars still block.
    const auto on_pillar = w.raycast({1.25f, 5, 10}, {0, -1, 0}, 20);
    REQUIRE(on_pillar.has_value());
    CHECK(on_pillar->point.y > 1.8f);
}

TEST_CASE("a dynamic mesh collider simulates its decomposition: a ball settles inside the U (ADR-0705)") {
    Scene scene;
    auto created = PhysicsWorld::create();
    REQUIRE(created.ok());
    PhysicsWorld& w = *created.value();
    const Entity ground = scene.create("Ground");
    scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    ColliderComponent gc;
    gc.size = {40, 1, 40};
    scene.world().add<ColliderComponent>(ground, gc);
    const Entity u = u_entity(scene, ColliderComponent::Shape::Mesh, false, {0, 0.05f, 0}, true);
    const Entity ball = scene.create("Ball");
    scene.world().get<Transform>(ball)->position = {0, 3.0f, 0};
    ColliderComponent bc;
    bc.shape = ColliderComponent::Shape::Sphere;
    bc.radius = 0.3f;
    scene.world().add<ColliderComponent>(ball, bc);
    scene.world().add<RigidBodyComponent>(ball, RigidBodyComponent{});
    run(w, scene, 240);
    REQUIRE(w.has_body(u));
    // The U rests on the ground (it did not tip over or sink) and the ball sits on its base,
    // inside the notch: with a single hull it would rest on the lid at y = 2 + 0.3.
    const math::Vec3 up = scene.world().get<Transform>(u)->position;
    CHECK(up.y == doctest::Approx(0.0f).epsilon(0.05));
    const math::Vec3 bp = scene.world().get<Transform>(ball)->position;
    CHECK(bp.y == doctest::Approx(0.8f).epsilon(0.08));
    CHECK(std::fabs(bp.x) < 0.75f);
}

TEST_CASE("decompositions build on the job system and are shared by colliders with the same budget (ADR-0705)") {
    jobs::JobSystem js(2);
    PhysicsSettings ps;
    ps.jobs = &js;
    auto created = PhysicsWorld::create(ps);
    REQUIRE(created.ok());
    PhysicsWorld& w = *created.value();
    clear_convex_decomposition_cache();
    Scene scene;
    auto pm = scene::publish_mesh(u_shape());
    REQUIRE(pm.ok());
    std::vector<Entity> es;
    for (int i = 0; i < 3; ++i) {
        const Entity e = scene.create("U");
        scene.world().get<Transform>(e)->position = {static_cast<float>(i) * 5.0f, 0, 0};
        scene.world().add<scene::ProceduralMeshComponent>(e, scene::ProceduralMeshComponent{*pm});
        ColliderComponent c;
        c.shape = ColliderComponent::Shape::Convex;
        c.decompose = true;
        c.max_hulls = 8;
        scene.world().add<ColliderComponent>(e, c);
        es.push_back(e);
    }
    w.step(scene, 1.0f / 60.0f);
    CHECK_FALSE(w.has_body(es[0]));
    CHECK(w.stats().mesh_shapes_pending == 1); // one build for the shared mesh and budget
    // Bounded by wall time, not a step count: V-HACD on the job system takes well under a second
    // in Release but tens of seconds under Debug, ASan or TSan on a two-core CI runner.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (!w.has_body(es[2]) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        w.step(scene, 1.0f / 60.0f);
    }
    for (const Entity e : es) CHECK(w.has_body(e));
    CHECK(w.stats().mesh_shapes_pending == 0);
    CHECK(w.stats().mesh_shapes_built == 1);
    const auto hit = w.raycast({5, 5, 0}, {0, -1, 0}, 20);
    REQUIRE(hit.has_value());
    CHECK(hit->point.y < 0.7f);
}

TEST_CASE("decompositions are cached by content in memory and on disk (ADR-0705)") {
    namespace sfs = std::filesystem;
    const sfs::path dir = sfs::temp_directory_path() / "gamut_vhull_cache_test";
    std::error_code ec;
    sfs::remove_all(dir, ec);
    clear_convex_decomposition_cache();
    ConvexDecompositionSettings s;
    s.max_hulls = 8;
    s.resolution = 20000;
    const auto mesh = u_collision_mesh();
    auto first = decompose_convex_cached(*mesh, s, dir);
    REQUIRE(first.ok());
    CHECK(convex_decomposition_cache_stats().computed == 1);
    // Same content from a different mesh object: a memory hit returning the same pieces.
    const auto copy = u_collision_mesh();
    auto again = decompose_convex_cached(*copy, s, dir);
    REQUIRE(again.ok());
    CHECK(again->get() == first->get());
    CHECK(convex_decomposition_cache_stats().memory_hits == 1);
    // Different settings are a different entry.
    ConvexDecompositionSettings other = s;
    other.max_hulls = 4;
    auto fewer = decompose_convex_cached(*mesh, other);
    REQUIRE(fewer.ok());
    CHECK(convex_decomposition_cache_stats().computed == 2);
    CHECK((*fewer)->size() <= 4);
    // A new session (memory cleared) reads the file back, identical to the computed pieces.
    std::size_t files = 0;
    for (const auto& f : sfs::directory_iterator(dir)) files += f.path().extension() == ".vhull";
    CHECK(files == 1);
    clear_convex_decomposition_cache();
    auto loaded = decompose_convex_cached(*mesh, s, dir);
    REQUIRE(loaded.ok());
    CHECK(convex_decomposition_cache_stats().disk_hits == 1);
    CHECK(convex_decomposition_cache_stats().computed == 0);
    REQUIRE((*loaded)->size() == (*first)->size());
    for (std::size_t i = 0; i < (*loaded)->size(); ++i) {
        REQUIRE((**loaded)[i].size() == (**first)[i].size());
        for (std::size_t k = 0; k < (**loaded)[i].size(); ++k) CHECK((**loaded)[i][k].y == (**first)[i][k].y);
    }
    // A truncated file is ignored and rewritten.
    for (const auto& f : sfs::directory_iterator(dir)) sfs::resize_file(f.path(), 20, ec);
    clear_convex_decomposition_cache();
    auto rebuilt = decompose_convex_cached(*mesh, s, dir);
    REQUIRE(rebuilt.ok());
    CHECK(convex_decomposition_cache_stats().computed == 1);
    CHECK(convex_decomposition_cache_stats().disk_hits == 0);
    clear_convex_decomposition_cache();
    CHECK(decompose_convex_cached(*mesh, s, dir).ok());
    CHECK(convex_decomposition_cache_stats().disk_hits == 1);
    // Failures are not cached.
    auto empty = make_collision_mesh({}, {});
    REQUIRE(empty.ok());
    CHECK_FALSE(decompose_convex_cached(**empty, s, dir).ok());
    CHECK(convex_decomposition_cache_stats().entries == 1);
    // Two physics worlds (two Play sessions) share one decomposition.
    clear_convex_decomposition_cache();
    for (int session = 0; session < 2; ++session) {
        Scene scene;
        auto created = PhysicsWorld::create();
        REQUIRE(created.ok());
        const Entity u = u_entity(scene, ColliderComponent::Shape::Convex, true, {}, false);
        run(*created.value(), scene, 1);
        CHECK(created.value()->has_body(u));
    }
    CHECK(convex_decomposition_cache_stats().computed == 1);
    CHECK(convex_decomposition_cache_stats().memory_hits == 1);
    sfs::remove_all(dir, ec);
}

TEST_CASE("fracture_concave cuts every decomposed piece and keeps the notch open (ADR-0706)") {
    const auto mesh = u_collision_mesh();
    clear_convex_decomposition_cache();
    const auto t0 = std::chrono::steady_clock::now();
    auto a = fracture_concave(*mesh, {12, 3}, 8);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(a.ok());
    MESSAGE("concave fracture: " << a->pieces.size() << " fragments, volume " << a->volume << " m^3, " << ms
                                 << " ms including the decomposition");
    CHECK(a->pieces.size() >= 12);
    // The U's volume is 3.0 m^3 (its hull's is 6.0); V-HACD's voxel pieces approximate it.
    CHECK(a->volume == doctest::Approx(3.0f).epsilon(0.12));
    float sum = 0;
    for (const FracturePiece& p : a->pieces) {
        sum += p.volume;
        CHECK(p.volume > 0.0f);
        for (const math::Vec3 v : p.positions) {
            const bool in_notch = v.x > -0.9f && v.x < 0.9f && v.y > 0.65f && v.y < 1.9f;
            CHECK_FALSE(in_notch);
        }
    }
    CHECK(sum == doctest::Approx(a->volume).epsilon(1e-4));
    // The neighbour graph joins the fragments of both pillars through the base.
    std::vector<bool> seen(a->pieces.size(), false);
    std::vector<std::uint32_t> stack{0};
    seen[0] = true;
    while (!stack.empty()) {
        const std::uint32_t i = stack.back();
        stack.pop_back();
        for (const std::uint32_t n : a->pieces[i].neighbours)
            if (!seen[n]) seen[n] = true, stack.push_back(n);
    }
    CHECK(std::count(seen.begin(), seen.end(), true) == static_cast<std::ptrdiff_t>(a->pieces.size()));
    // Deterministic.
    auto b = fracture_concave(*mesh, {12, 3}, 8);
    REQUIRE(b.ok());
    REQUIRE(b->pieces.size() == a->pieces.size());
    for (std::size_t i = 0; i < a->pieces.size(); ++i) {
        CHECK(b->pieces[i].centroid.x == a->pieces[i].centroid.x);
        CHECK(b->pieces[i].neighbours == a->pieces[i].neighbours);
    }
    // The convex fracture of the same mesh fills the notch.
    auto hull = fracture_convex(mesh->positions, mesh->indices, {12, 3});
    REQUIRE(hull.ok());
    CHECK(hull->volume == doctest::Approx(6.0f).epsilon(0.02));
}

TEST_CASE("a concave destructible breaks into fragments that keep its opening and support (ADR-0706)") {
    Scene scene;
    auto created = PhysicsWorld::create();
    REQUIRE(created.ok());
    PhysicsWorld& w = *created.value();
    const Entity ground = scene.create("Ground");
    scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    ColliderComponent gc;
    gc.size = {40, 1, 40};
    scene.world().add<ColliderComponent>(ground, gc);
    const Entity u = u_entity(scene, ColliderComponent::Shape::Convex, true, {0, 0, 0}, false);
    RigidBodyComponent rb;
    rb.type = BodyType::Static;
    scene.world().add<RigidBodyComponent>(u, rb);
    DestructibleComponent d;
    d.pieces = 16;
    d.seed = 5;
    d.strength = 10.0f;
    d.damage_radius = 0.4f;
    d.concave = true;
    scene.world().add<DestructibleComponent>(u, d);
    w.step(scene, 1.0f / 60.0f);
    REQUIRE(w.has_body(u));
    // Knock the top off the left pillar.
    w.damage(u, {-1.25f, 1.9f, 0}, 50.0f);
    w.step(scene, 1.0f / 60.0f);
    REQUIRE(scene.world().get<DestructibleComponent>(u)->broken);
    std::size_t total = 0, dynamic = 0, right_static = 0;
    scene.update_transforms();
    scene.world().each<DestructibleFragmentComponent>([&](Entity e, DestructibleFragmentComponent&) {
        ++total;
        const auto* frb = scene.world().get<RigidBodyComponent>(e);
        if (frb->type == BodyType::Dynamic) ++dynamic;
        else if (scene.world().get<Transform>(e)->position.x > 1.0f) ++right_static;
    });
    CHECK(total >= 16);
    CHECK(dynamic >= 1);
    CHECK(dynamic < total);
    CHECK(right_static >= 1); // the untouched pillar stands on the base
    for (int i = 0; i < 5; ++i) w.step(scene, 1.0f / 60.0f);
    // Down the middle of the notch the first fragment hit is on the base, not a lid at y = 2.
    const auto hit = w.raycast({0, 5, 0}, {0, -1, 0}, 20);
    REQUIRE(hit.has_value());
    CHECK(hit->point.y < 0.7f);
}
