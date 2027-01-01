// SPDX-License-Identifier: Apache-2.0
// Heightmap terrain (ADR-0063): .vterrain files, generation, chunk meshes with LODs, the
// TerrainSystem (incremental rebuilds) and height-field collision.
#include "gamut/core/math.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/terrain/terrain.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <filesystem>
#include <ostream>

using namespace gamut;
using namespace gamut::terrain;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

Heightfield hills(std::uint32_t res = 65, std::uint64_t seed = 7) {
    auto hf = make_flat(res);
    REQUIRE(hf.ok());
    GenerateSettings g;
    g.seed = seed;
    generate(*hf, g);
    auto_paint(*hf, {64, 16, 64});
    return std::move(*hf);
}

std::unique_ptr<physics::PhysicsWorld> make_world() {
    auto w = physics::PhysicsWorld::create({});
    REQUIRE(w.ok());
    return std::move(w.value());
}

} // namespace

TEST_CASE("terrain: resolutions, flat fields and weight packing") {
    CHECK(valid_resolution(33));
    CHECK(valid_resolution(129));
    CHECK(valid_resolution(4097));
    CHECK_FALSE(valid_resolution(17));
    CHECK_FALSE(valid_resolution(64));
    CHECK_FALSE(valid_resolution(8193));
    CHECK_FALSE(make_flat(100).ok());
    auto flat = make_flat(33, 0.25f);
    REQUIRE(flat.ok());
    CHECK(flat->heights.size() == 33u * 33u);
    CHECK(flat->chunks_per_side() == 1);
    CHECK(flat->sample(0.5f, 0.5f) == doctest::Approx(0.25f));
    CHECK(flat->weights(0.3f, 0.7f).x == doctest::Approx(1.0f));

    const math::Vec4 w = unpack_weights(pack_weights({0.5f, 0.25f, 0.25f, 0.0f}));
    CHECK(w.x == doctest::Approx(0.5f).epsilon(0.01));
    CHECK(w.y == doctest::Approx(0.25f).epsilon(0.02));
    CHECK(w.x + w.y + w.z + w.w == doctest::Approx(1.0f).epsilon(0.001));
    CHECK(unpack_weights(pack_weights({0, 0, 0, 0})).x == doctest::Approx(1.0f)); // degenerate: layer 0
    CHECK(unpack_weights(pack_weights({NAN, 1, 0, 0})).y == doctest::Approx(1.0f));
}

TEST_CASE("terrain: .vterrain round trip and corrupt input rejection") {
    const Heightfield hf = hills();
    const auto bytes = serialize(hf);
    CHECK(bytes.size() == 16 + 65u * 65u * 6 + 8);
    auto back = deserialize(bytes);
    REQUIRE(back.ok());
    CHECK(back->resolution == 65);
    CHECK(back->splat == hf.splat);
    for (std::size_t i = 0; i < hf.heights.size(); ++i) REQUIRE(back->heights[i] == doctest::Approx(hf.heights[i]).epsilon(1e-4));
    CHECK(back->chunk_revisions.size() == 4);

    auto bad = bytes;
    bad[20] ^= 0x40; // payload byte: checksum mismatch
    CHECK_FALSE(deserialize(bad).ok());
    CHECK_FALSE(deserialize(std::span(bytes).first(bytes.size() - 1)).ok());
    CHECK_FALSE(deserialize({}).ok());
    auto magic = bytes;
    magic[0] = 'X';
    CHECK_FALSE(deserialize(magic).ok());

    const auto dir = std::filesystem::temp_directory_path() / "gamut_terrain_test";
    std::filesystem::create_directories(dir);
    REQUIRE(save_file(dir / "t.vterrain", hf).ok());
    auto loaded = load_file(dir / "t.vterrain");
    REQUIRE(loaded.ok());
    CHECK(loaded->splat == hf.splat);
    CHECK_FALSE(load_file(dir / "missing.vterrain").ok());
    std::filesystem::remove_all(dir);
}

TEST_CASE("terrain: generation is deterministic and auto paint follows slope and height") {
    const Heightfield a = hills(65, 3), b = hills(65, 3), c = hills(65, 4);
    CHECK(a.heights == b.heights);
    CHECK(a.splat == b.splat);
    CHECK(a.heights != c.heights);
    float lo = 1, hi = 0;
    for (float h : a.heights) {
        lo = std::min(lo, h);
        hi = std::max(hi, h);
    }
    CHECK(lo >= 0.0f);
    CHECK(hi <= 1.0f);
    CHECK(hi - lo > 0.1f);
    // A flat field paints layer 0 in the middle band, layer 2 below `low` and layer 3 above `high`.
    auto flat = make_flat(33, 0.4f);
    REQUIRE(flat.ok());
    auto_paint(*flat, {64, 16, 64});
    CHECK(unpack_weights(flat->splat[500]).x > 0.95f);
    auto low = make_flat(33, 0.0f);
    auto_paint(*low, {64, 16, 64});
    CHECK(unpack_weights(low->splat[500]).z > 0.95f);
    auto high = make_flat(33, 1.0f);
    auto_paint(*high, {64, 16, 64});
    CHECK(unpack_weights(high->splat[500]).w > 0.95f);
}

TEST_CASE("terrain: chunk meshes have skirts and monotonic LOD errors") {
    const Heightfield hf = hills();
    const math::Vec3 size{64, 16, 64};
    auto mesh = build_chunk(hf, size, 1, 0);
    REQUIRE(mesh.ok());
    const scene::ProceduralMesh& m = **mesh;
    CHECK(m.positions.size() == 33u * 33u + 4u * 33u);
    CHECK(m.normals.size() == m.positions.size());
    CHECK(m.colors.size() == m.positions.size());
    CHECK(m.lods.size() == 5); // strides 2, 4, 8, 16, 32
    float prev = 0.0f;
    std::size_t prev_count = m.indices.size();
    for (const auto& lod : m.lods) {
        CHECK(lod.error >= prev);
        CHECK(lod.indices.size() < prev_count);
        prev = lod.error;
        prev_count = lod.indices.size();
    }
    CHECK(m.lods.back().error > 0.0f);
    // Chunk (1, 0) starts at x = 0 (the terrain is centred) and every top vertex lies on the field.
    for (std::size_t i = 0; i < 33u * 33u; i += 37) {
        const math::Vec3 p = m.positions[i];
        CHECK(p.x >= -0.01f);
        const auto h = local_height(hf, size, p.x, p.z);
        REQUIRE(h);
        CHECK(*h == doctest::Approx(p.y).epsilon(0.001));
    }
    // Skirts hang below their edge vertices.
    CHECK(m.positions[33u * 33u].y < m.positions[0].y);
    // Up-facing triangles (counter-clockwise seen from +y).
    const math::Vec3 a = m.positions[m.indices[0]], b = m.positions[m.indices[1]], c = m.positions[m.indices[2]];
    CHECK(math::cross(b - a, c - a).y > 0.0f);
    CHECK_FALSE(build_chunk(hf, size, 2, 0).ok());

    auto flat = make_flat(33, 0.5f);
    auto fm = build_chunk(*flat, size, 0, 0);
    REQUIRE(fm.ok());
    for (const auto& lod : (*fm)->lods) CHECK(lod.error == doctest::Approx(0.0f));
    // Painted detail on flat ground still needs finer levels up close (splat-aware errors).
    for (std::uint32_t z = 0; z < 33; ++z)
        for (std::uint32_t x = 0; x < 16; ++x) flat->splat[flat->index(x, z)] = pack_weights({0, 1, 0, 0});
    auto painted = build_chunk(*flat, size, 0, 0);
    REQUIRE(painted.ok());
    CHECK((*painted)->lods.front().error > 0.0f);
    CHECK((*painted)->lods.back().error >= 16.0f); // a full weight swing over the 64 m coarse cell
    for (std::uint32_t z = 0; z < 33; ++z)
        for (std::uint32_t x = 0; x < 16; ++x) flat->splat[flat->index(x, z)] = pack_weights({1, 0, 0, 0});
    CHECK(sample_normal(*flat, size, 10, 10).y == doctest::Approx(1.0f));
    CHECK_FALSE(local_height(*flat, size, 40.0f, 0.0f));
    CHECK(*local_height(*flat, size, 0.0f, 0.0f) == doctest::Approx(8.0f));
}

TEST_CASE("terrain: touch marks only the chunks an edit reaches") {
    Heightfield hf = hills(129);
    REQUIRE(hf.chunks_per_side() == 4);
    hf.touch_all();
    const auto before = hf.chunk_revisions;
    hf.touch(10, 10, 12, 12); // well inside chunk (0, 0)
    for (std::size_t c = 0; c < before.size(); ++c) CHECK((hf.chunk_revisions[c] != before[c]) == (c == 0));
    const auto mid = hf.chunk_revisions;
    hf.touch(32, 70, 32, 70); // shared border column of chunks x 0/1, row 2
    for (std::size_t c = 0; c < mid.size(); ++c) CHECK((hf.chunk_revisions[c] != mid[c]) == (c == 8 || c == 9));
}

TEST_CASE("terrain: TerrainSystem builds chunks, rebuilds only dirty ones and keeps collision current") {
    auto shared = std::make_shared<Heightfield>(hills(129));
    const Uuid id = Uuid::generate();
    int provided = 0;
    TerrainSystem system([&](const Uuid& u) -> std::shared_ptr<Heightfield> {
        ++provided;
        return u == id ? shared : nullptr;
    });
    Scene scene;
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = {128, 20, 128};
    scene.world().add<TerrainComponent>(t, comp);
    scene.update_transforms();
    system.update(scene);
    CHECK(provided == 1);
    CHECK(system.stats().terrains == 1);
    CHECK(system.stats().chunks == 16);
    CHECK(system.stats().chunk_rebuilds == 16);
    CHECK(system.stats().collision_rebuilds == 1);
    const auto* rt = scene.world().get<TerrainRuntime>(t);
    REQUIRE(rt);
    CHECK(rt->chunks.size() == 16);
    const auto* shape = scene.world().get<physics::StaticHeightfieldComponent>(t);
    REQUIRE(shape);
    CHECK(shape->resolution == 129);
    CHECK(shape->spacing.x == doctest::Approx(1.0f));

    system.update(scene); // nothing changed
    CHECK(system.stats().chunk_rebuilds == 16);
    CHECK(system.stats().collision_rebuilds == 1);

    shared->heights[shared->index(5, 5)] = 1.0f;
    shared->touch(5, 5, 5, 5);
    system.update(scene);
    CHECK(system.stats().chunk_rebuilds == 17);
    // The collider is updated in place: only the touched chunk's samples, as a dirty rectangle.
    CHECK(system.stats().collision_rebuilds == 1);
    CHECK(system.stats().collision_updates == 1);
    shape = scene.world().get<physics::StaticHeightfieldComponent>(t);
    REQUIRE(shape);
    CHECK(shape->height_revision == 1);
    CHECK(shape->dirty.x0 == 0);
    CHECK(shape->dirty.x1 == 32); // chunk 0 spans samples 0..32
    CHECK(shape->dirty.z1 == 32);
    CHECK((*shape->heights)[shared->index(5, 5)] == doctest::Approx(20.0f));
    CHECK(shape->height_range.y == doctest::Approx(20.0f));

    // Changing the size rebuilds everything; disabling collision drops the collider.
    scene.world().get<TerrainComponent>(t)->size = {64, 20, 64};
    system.update(scene);
    CHECK(system.stats().chunk_rebuilds == 33);
    scene.world().get<TerrainComponent>(t)->collision = false;
    system.update(scene);
    CHECK_FALSE(scene.world().get<physics::StaticHeightfieldComponent>(t));

    // Missing data clears the runtime.
    scene.world().get<TerrainComponent>(t)->data = Uuid::generate();
    system.update(scene);
    CHECK(system.stats().missing_data == 1);
    CHECK(scene.world().get<TerrainRuntime>(t)->chunks.empty());
}

TEST_CASE("terrain: height queries, raycasts and resting bodies follow the transform") {
    auto shared = std::make_shared<Heightfield>(hills(129, 11));
    const Uuid id = Uuid::generate();
    TerrainSystem system;
    system.add_data(id, shared);
    Scene scene;
    const Entity t = scene.create("Terrain");
    scene.world().get<Transform>(t)->position = {10, -2, -5};
    TerrainComponent comp;
    comp.data = id;
    comp.size = {128, 20, 128};
    scene.world().add<TerrainComponent>(t, comp);

    auto w = make_world();
    gameplay::Simulation sim;
    add_terrain_systems(sim, system);
    physics::add_physics_systems(sim, *w);
    const Entity box = scene.create("Box");
    scene.world().get<Transform>(box)->position = {12, 30, -3};
    scene.world().add<physics::RigidBodyComponent>(box);
    scene.world().add<physics::ColliderComponent>(box).size = {1, 1, 1};
    for (int i = 0; i < 240; ++i) sim.tick(scene, 1.0f / 60);
    CHECK(w->has_body(t));

    const auto ground = height_at(scene, t, 12, -3);
    REQUIRE(ground);
    const auto local = local_height(*shared, comp.size, 2, 2);
    REQUIRE(local);
    CHECK(*ground == doctest::Approx(*local - 2.0f).epsilon(0.001));
    CHECK(height_at(scene, 12, -3).value_or(-1e9f) == doctest::Approx(*ground));
    CHECK_FALSE(height_at(scene, t, 200, 0));

    auto hit = w->raycast({12, 50, -3}, {0, -1, 0}, 100, physics::kAllLayers, box);
    REQUIRE(hit);
    CHECK(hit->entity == t);
    CHECK(hit->point.y == doctest::Approx(*ground).epsilon(0.02));
    CHECK(hit->normal.y > 0.3f);
    // The box settled on the surface (within its half extent plus slope tolerance).
    const float y = scene.world().get<Transform>(box)->position.y;
    MESSAGE("box y " << y << " ground " << *ground);
    CHECK(y > *ground - 0.1f);
    CHECK(y < *ground + 1.5f);

    // Moving the terrain moves its collider.
    scene.world().get<Transform>(t)->position.y = 3;
    for (int i = 0; i < 2; ++i) sim.tick(scene, 1.0f / 60);
    auto hit2 = w->raycast({12, 50, -3}, {0, -1, 0}, 100, physics::kAllLayers, box);
    REQUIRE(hit2);
    CHECK(hit2->point.y == doctest::Approx(*ground + 5.0f).epsilon(0.02));

    // Editing the heightfield updates the existing collider in place (no rebuild): a raised
    // patch under (12, -3) (local (2, 2) = sample (66, 66)) is what rays and bodies now meet.
    const auto builds = w->stats().heightfield_builds;
    CHECK(builds == 1);
    for (std::uint32_t z = 63; z <= 69; ++z)
        for (std::uint32_t x = 63; x <= 69; ++x) shared->heights[shared->index(x, z)] = 0.9f;
    shared->touch(63, 63, 69, 69);
    const float raised = 3.0f + 0.9f * 20.0f; // terrain at y = 3, 0.9 of 20 m
    const Entity crate = scene.create("Crate"); // dropped onto the patch after the edit
    scene.world().get<Transform>(crate)->position = {12, raised + 3.0f, -3};
    scene.world().add<physics::RigidBodyComponent>(crate);
    scene.world().add<physics::ColliderComponent>(crate).size = {1, 1, 1};
    for (int i = 0; i < 120; ++i) sim.tick(scene, 1.0f / 60);
    CHECK(w->stats().heightfield_builds == builds);
    CHECK(w->stats().heightfield_updates == 1);
    CHECK(system.stats().collision_rebuilds == 1);
    CHECK(system.stats().collision_updates == 1);
    CHECK(scene.world().get<physics::StaticHeightfieldComponent>(t)->dirty.empty()); // consumed
    auto hit3 = w->raycast({12, 50, -3}, {0, -1, 0}, 100, physics::kAllLayers, crate);
    REQUIRE(hit3);
    CHECK(hit3->point.y == doctest::Approx(raised).epsilon(0.01));
    const float box_y = scene.world().get<Transform>(crate)->position.y;
    MESSAGE("crate y on the raised patch " << box_y << ", surface " << raised);
    CHECK(box_y > raised - 0.1f);
    CHECK(box_y < raised + 1.5f);
    // Away from the edit the old surface is unchanged.
    auto far = w->raycast({60, 50, 40}, {0, -1, 0}, 100, physics::kAllLayers, box);
    REQUIRE(far);
    const auto far_local = local_height(*shared, comp.size, 50, 45);
    REQUIRE(far_local);
    CHECK(far->point.y == doctest::Approx(*far_local + 3.0f).epsilon(0.02));
}

TEST_CASE("terrain: brushes raise, lower, smooth, flatten and paint inside their radius") {
    const math::Vec3 size{64, 16, 64}; // 1 m between samples at 65
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    hf.touch_all();
    CHECK(brush_weight({.radius = 4, .falloff = 0.5f}, 0.0f) == doctest::Approx(1.0f));
    CHECK(brush_weight({.radius = 4, .falloff = 0.5f}, 1.9f) == doctest::Approx(1.0f));
    CHECK(brush_weight({.radius = 4, .falloff = 0.5f}, 3.0f) == doctest::Approx(0.5f));
    CHECK(brush_weight({.radius = 4, .falloff = 0.5f}, 4.0f) == doctest::Approx(0.0f));
    CHECK(brush_weight({.radius = 4, .falloff = 0.0f}, 3.9f) == doctest::Approx(1.0f));

    Brush raise{.mode = BrushMode::Raise, .radius = 4, .strength = 1, .falloff = 0.5f};
    const std::uint64_t rev = hf.revision;
    const SampleRect r = apply_brush(hf, size, raise, 0, 0, 1.0f); // centre sample (32, 32)
    REQUIRE_FALSE(r.empty());
    CHECK(hf.revision > rev);
    CHECK(r.x0 >= 28);
    CHECK(r.x1 <= 36);
    CHECK(hf.heights[hf.index(32, 32)] == doctest::Approx(0.5f + 2.0f / 16.0f)); // radius / 2 metres
    CHECK(hf.heights[hf.index(20, 32)] == doctest::Approx(0.5f));
    CHECK(hf.heights[hf.index(35, 32)] > 0.5f);
    CHECK(hf.heights[hf.index(35, 32)] < hf.heights[hf.index(32, 32)]);
    for (int i = 0; i < 100; ++i) (void)apply_brush(hf, size, raise, 0, 0, 1.0f);
    CHECK(hf.heights[hf.index(32, 32)] == doctest::Approx(1.0f)); // clamped
    CHECK(apply_brush(hf, size, raise, 0, 0, 1.0f).count() < r.count()); // only the rim still moves

    Brush lower = raise;
    lower.mode = BrushMode::Lower;
    (void)apply_brush(hf, size, lower, 10, 10, 1.0f);
    CHECK(hf.heights[hf.index(42, 42)] < 0.5f);

    // Smoothing pulls a spike towards its neighbours; flatten moves towards the target.
    auto spike = make_flat(65, 0.2f);
    spike->heights[spike->index(32, 32)] = 0.8f;
    (void)apply_brush(*spike, size, {.mode = BrushMode::Smooth, .radius = 2, .strength = 1}, 0, 0, 1.0f);
    CHECK(spike->heights[spike->index(32, 32)] < 0.4f);
    CHECK(spike->heights[spike->index(31, 32)] > 0.2f);
    (void)apply_brush(*spike, size, {.mode = BrushMode::Flatten, .radius = 3, .strength = 1, .target = 0.6f}, 0, 0, 1.0f);
    CHECK(spike->heights[spike->index(32, 32)] == doctest::Approx(0.6f));
    CHECK(spike->heights[spike->index(33, 32)] == doctest::Approx(0.6f));

    // Painting converges on the layer; untouched samples keep theirs.
    Brush paint{.mode = BrushMode::Paint, .radius = 3, .strength = 0.2f, .layer = 2};
    for (int i = 0; i < 40; ++i) (void)apply_brush(hf, size, paint, -20, -20, 0.25f);
    CHECK(unpack_weights(hf.splat[hf.index(12, 12)]).z > 0.95f);
    CHECK(unpack_weights(hf.splat[hf.index(32, 32)]).x == doctest::Approx(1.0f));
    CHECK(apply_brush(hf, size, {.mode = BrushMode::Paint, .layer = kMaxLayers}, 0, 0, 1.0f).empty());

    // Degenerate input changes nothing.
    CHECK(apply_brush(hf, size, raise, 500, 0, 1.0f).empty());
    CHECK(apply_brush(hf, size, raise, NAN, 0, 1.0f).empty());
    CHECK(apply_brush(hf, size, raise, 0, 0, 0.0f).empty());
    CHECK(brush_mode_name(BrushMode::Flatten) == "Flatten");
}

TEST_CASE("terrain: regions restore edits exactly; rays hit the surface") {
    Heightfield hf = hills(65, 5);
    const math::Vec3 size{64, 16, 64};
    const HeightfieldRegion before = copy_region(hf, {-5, 10, 20, 30});
    CHECK(before.rect == SampleRect{0, 10, 20, 30});
    CHECK(before.heights.size() == 21u * 21u);
    const auto original = hf.heights;
    const auto splat = hf.splat;
    (void)apply_brush(hf, size, {.mode = BrushMode::Raise, .radius = 5, .strength = 1}, -22, -12, 1.0f);
    (void)apply_brush(hf, size, {.mode = BrushMode::Paint, .radius = 5, .strength = 1, .layer = 3}, -22, -12, 1.0f);
    CHECK(hf.heights != original);
    const std::uint64_t rev = hf.revision;
    paste_region(hf, before);
    CHECK(hf.revision > rev);
    CHECK(hf.heights == original);
    CHECK(hf.splat == splat);
    HeightfieldRegion bad = before;
    bad.heights.pop_back();
    paste_region(hf, bad); // mismatched sizes are ignored
    CHECK(hf.heights == original);

    // Straight down onto the field, and a slanted ray.
    const auto down = raycast_local(hf, size, {3.3f, 40, -7.1f}, {0, -1, 0}, 100);
    REQUIRE(down);
    CHECK(down->y == doctest::Approx(*local_height(hf, size, 3.3f, -7.1f)).epsilon(0.001));
    const auto slant = raycast_local(hf, size, {-40, 30, 0}, {1, -0.5f, 0.2f}, 200);
    REQUIRE(slant);
    CHECK(slant->y == doctest::Approx(*local_height(hf, size, slant->x, slant->z)).epsilon(0.01));
    CHECK_FALSE(raycast_local(hf, size, {0, 40, 0}, {0, 1, 0}, 100)); // pointing away
    CHECK_FALSE(raycast_local(hf, size, {0, 40, 0}, {0, -1, 0}, 5));  // too short
    CHECK_FALSE(raycast_local(hf, size, {100, 40, 0}, {0, -1, 0}, 100)); // outside

    // World rays through a placed, rotated terrain.
    auto shared = std::make_shared<Heightfield>(hf);
    TerrainSystem system;
    const Uuid id = Uuid::generate();
    system.add_data(id, shared);
    Scene scene;
    const Entity t = scene.create("Terrain");
    scene.world().get<Transform>(t)->position = {100, 5, 0};
    scene.world().get<Transform>(t)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(90));
    scene.world().get<Transform>(t)->scale = {3, 3, 3}; // ignored
    TerrainComponent comp;
    comp.data = id;
    comp.size = size;
    comp.collision = false;
    scene.world().add<TerrainComponent>(t, comp);
    scene.update_transforms();
    system.update(scene);
    const auto hit = raycast(scene, {104, 60, 2}, {0, -1, 0}, 200);
    REQUIRE(hit);
    CHECK(hit->entity == t);
    CHECK(hit->point.y == doctest::Approx(*height_at(scene, t, 104, 2)).epsilon(0.01));
    CHECK(hit->normal.y > 0.2f);
    CHECK(hit->distance == doctest::Approx(60.0f - hit->point.y).epsilon(0.001));
    CHECK_FALSE(raycast(scene, {0, 60, 0}, {0, -1, 0}, 200));
}

TEST_CASE("terrain: foliage scatter is deterministic and follows layers, slope and height") {
    const math::Vec3 size{64, 16, 64};
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    hf.touch_all();
    FoliageComponent f;
    f.layer = -1;
    f.density = 1.0f;
    const float spacing = foliage_spacing(size, f);
    CHECK(spacing == doctest::Approx(1.0f));
    std::size_t total = 0;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) total += scatter_chunk(hf, size, f, spacing, cx, cz).size();
    CHECK(total == 64u * 64u); // one per grid cell, each in exactly one chunk
    const auto a = scatter_chunk(hf, size, f, spacing, 1, 0);
    const auto b = scatter_chunk(hf, size, f, spacing, 1, 0);
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) CHECK(a[i].transform_point({}) == b[i].transform_point({}));
    for (const auto& m : a) {
        const math::Vec3 p = m.transform_point({});
        CHECK(p.x >= -0.001f);
        CHECK(p.z < 0.001f);
        CHECK(p.y == doctest::Approx(8.0f));
        const float s = math::length(m.transform_vector({1, 0, 0}));
        CHECK(s >= f.min_scale - 1e-4f);
        CHECK(s <= f.max_scale + 1e-4f);
        CHECK(m.transform_vector({0, 1, 0}).y == doctest::Approx(s)); // upright
    }
    FoliageComponent other = f;
    other.seed = 2;
    CHECK(scatter_chunk(hf, size, other, spacing, 1, 0)[0].transform_point({}) != a[0].transform_point({}));

    // Layer-driven: none on layer 0 ground, all where layer 2 is painted at full weight.
    f.layer = 2;
    CHECK(scatter_chunk(hf, size, f, spacing, 0, 0).empty());
    for (std::uint32_t z = 0; z <= 32; ++z)
        for (std::uint32_t x = 0; x <= 32; ++x) hf.splat[hf.index(x, z)] = pack_weights({0, 0, 1, 0});
    CHECK(scatter_chunk(hf, size, f, spacing, 0, 0).size() > 32u * 32u * 9u / 10u);
    f.min_weight = 1.01f; // above every weight
    CHECK(scatter_chunk(hf, size, f, spacing, 0, 0).empty());
    f.min_weight = 0.3f;

    // Height range and slope filters.
    f.layer = -1;
    f.min_height = 0.6f;
    CHECK(scatter_chunk(hf, size, f, spacing, 0, 0).empty());
    f.min_height = 0.0f;
    Heightfield steep = hf;
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) steep.heights[steep.index(x, z)] = static_cast<float>(x) / 64.0f * 1.0f;
    // 16 m rise over 64 m: ~14 degrees.
    f.max_slope = 10.0f;
    CHECK(scatter_chunk(steep, size, f, spacing, 0, 0).empty());
    f.max_slope = 20.0f;
    f.align_to_normal = 1.0f;
    const auto tilted = scatter_chunk(steep, size, f, spacing, 0, 0);
    REQUIRE_FALSE(tilted.empty());
    const math::Vec3 up = math::normalize(tilted[0].transform_vector({0, 1, 0}));
    CHECK(up.x < -0.2f); // leans with the slope (surface rises along +x)
    CHECK(local_normal(steep, size, 0, 0).x == doctest::Approx(up.x).epsilon(0.01));

    // The instance budget coarsens the grid; degenerate settings place nothing.
    f.max_instances = 100;
    CHECK(foliage_spacing(size, f) == doctest::Approx(6.4f));
    f.density = 0;
    CHECK(foliage_spacing(size, f) == 0.0f);
    f.density = NAN;
    CHECK(foliage_spacing(size, f) == 0.0f);
    CHECK(scatter_chunk(hf, size, f, 0.0f, 0, 0).empty());
    CHECK(scatter_chunk(hf, size, FoliageComponent{}, 1.0f, 5, 0).empty());
}

TEST_CASE("terrain: natural foliage placement: blue-noise spacing, clumping and soft edges (ADR-0967)") {
    const math::Vec3 size{64, 16, 64};
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    hf.touch_all();
    FoliageComponent f;
    f.layer = -1;
    f.density = 1.0f;
    const float spacing = foliage_spacing(size, f);
    auto all = [&](const Heightfield& h, const FoliageComponent& fc) {
        std::vector<math::Vec3> pts;
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx)
                for (const auto& m : scatter_chunk(h, size, fc, spacing, cx, cz)) pts.push_back(m.transform_point({}));
        return pts;
    };
    auto closest = [](const std::vector<math::Vec3>& pts) {
        float best = 1e9f;
        for (std::size_t a = 0; a < pts.size(); ++a)
            for (std::size_t b = a + 1; b < pts.size(); ++b) {
                const float dx = pts[a].x - pts[b].x, dz = pts[a].z - pts[b].z;
                best = std::min(best, dx * dx + dz * dz);
            }
        return std::sqrt(best);
    };
    const auto grid = all(hf, f);
    REQUIRE(grid.size() == 64u * 64u);
    // The plain jittered grid lets neighbours almost touch: the reason for the option.
    CHECK(closest(grid) < 0.2f);

    // Blue noise: the spacing holds over the whole terrain, across chunk edges, and only
    // removes candidates (survivors keep their exact transforms).
    FoliageComponent blue = f;
    blue.min_distance = 0.6f;
    const auto spaced = all(hf, blue);
    CHECK(closest(spaced) >= 0.6f * spacing - 1e-4f);
    CHECK(spaced.size() > grid.size() / 2);
    CHECK(spaced.size() < grid.size());
    for (const math::Vec3& p : spaced)
        CHECK(std::any_of(grid.begin(), grid.end(), [&](const math::Vec3& q) { return q == p; }));
    const auto again = all(hf, blue);
    REQUIRE(again.size() == spaced.size());
    for (std::size_t i = 0; i < again.size(); ++i) CHECK(again[i] == spaced[i]);
    // Painting density away and back restores exactly the same plants (ADR-0409 property).
    Heightfield painted = hf;
    painted.ensure_foliage_mask();
    for (auto& d : painted.foliage) d = 0;
    CHECK(all(painted, blue).empty());
    for (auto& d : painted.foliage) d = 255;
    CHECK(all(painted, blue).size() == spaced.size());

    // Clumping: counts per 8 m block vary far more than the even layer's, fewer plants overall.
    auto block_variance = [&](const std::vector<math::Vec3>& pts) {
        std::array<float, 64> blocks{};
        for (const math::Vec3& p : pts) {
            const int bx = std::clamp(static_cast<int>((p.x + 32.0f) / 8.0f), 0, 7);
            const int bz = std::clamp(static_cast<int>((p.z + 32.0f) / 8.0f), 0, 7);
            blocks[static_cast<std::size_t>(bz * 8 + bx)] += 1.0f;
        }
        float mean = 0, var = 0;
        for (float b : blocks) mean += b / 64.0f;
        for (float b : blocks) var += (b - mean) * (b - mean) / 64.0f;
        return var / std::max(mean * mean, 1e-6f); // squared coefficient of variation
    };
    FoliageComponent clumped = f;
    clumped.clumping = 1.0f;
    clumped.clump_size = 12.0f;
    const auto patches = all(hf, clumped);
    CHECK(patches.size() < grid.size());
    CHECK(patches.size() > grid.size() / 5);
    CHECK(block_variance(patches) > 10.0f * block_variance(grid) + 0.05f);
    for (const math::Vec3& p : patches)
        CHECK(std::any_of(grid.begin(), grid.end(), [&](const math::Vec3& q) { return q == p; }));
    FoliageComponent other_seed = clumped;
    other_seed.seed = 7;
    CHECK(all(hf, other_seed).size() != patches.size());

    // Soft height edge: a ramp from normalized height 0 to 1 across x thins near the limits.
    Heightfield ramp = hf;
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) ramp.heights[ramp.index(x, z)] = static_cast<float>(x) / 64.0f;
    FoliageComponent soft = f;
    soft.max_slope = 90.0f;
    soft.height_falloff = 0.25f;
    std::size_t low = 0, mid = 0;
    for (const math::Vec3& p : all(ramp, soft)) {
        const float hn = p.y / size.y;
        if (hn < 0.1f) ++low;
        if (hn >= 0.45f && hn < 0.55f) ++mid;
    }
    CHECK(mid > 350u);         // the middle band is untouched (one tenth of 4096)
    CHECK(low * 3 < mid);      // the lowest band keeps well under half
    // Soft slope edge: a 14 degree ramp with max_slope 20 and a 12 degree falloff keeps about half.
    FoliageComponent soft_slope = f;
    soft_slope.max_slope = 20.0f;
    soft_slope.slope_falloff = 12.0f;
    const std::size_t sloped = all(ramp, soft_slope).size();
    CHECK(sloped > grid.size() / 4);
    CHECK(sloped < grid.size() * 3 / 4);
    MESSAGE("grid closest " << closest(grid) << " m; blue noise " << spaced.size() << " of " << grid.size() << ", closest "
                            << closest(spaced) << " m; clumped " << patches.size() << " cv2 " << block_variance(patches) << " vs "
                            << block_variance(grid) << "; height edge low " << low << " mid " << mid << "; slope edge " << sloped);

    // Damaged values fall back to the defaults instead of placing garbage.
    FoliageComponent bad = f;
    bad.min_distance = NAN;
    bad.clumping = NAN;
    bad.clump_size = NAN;
    bad.slope_falloff = NAN;
    bad.height_falloff = NAN;
    CHECK(all(hf, bad).size() == grid.size());
}

TEST_CASE("terrain: higher-priority foliage keeps lower layers out of its footprints (ADR-0968)") {
    // The helper on its own: inside a disc is removed, on or outside the rim is kept.
    std::vector<math::Mat4> some{math::Mat4::trs({0, 0, 0}, {}, {1, 1, 1}), math::Mat4::trs({1.5f, 0, 0}, {}, {1, 1, 1}),
                                 math::Mat4::trs({5, 0, 5}, {}, {1, 1, 1})};
    CHECK(exclude_footprints(some, {}) == 0);
    CHECK(exclude_footprints(some, {{0.2f, 0.0f, 1.0f}, {5.0f, 5.0f, 0.0f}, {NAN, 0.0f, 3.0f}}) == 1);
    REQUIRE(some.size() == 2);
    CHECK(some[0].transform_point({}).x == doctest::Approx(1.5f));

    register_components();
    auto data = std::make_shared<Heightfield>(hills(129, 3));
    TerrainSystem system;
    const Uuid id = Uuid::generate();
    system.add_data(id, data);
    Scene scene;
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = {128, 20, 128};
    comp.collision = false;
    scene.world().add<TerrainComponent>(t, comp);
    // Grass is created first, so only the priority sort puts the trees ahead of it.
    const Entity grass = scene.create("Grass", t);
    FoliageComponent g;
    g.layer = -1;
    g.density = 1.0f;
    g.max_slope = 90.0f;
    scene.world().add<FoliageComponent>(grass, g);
    scene.update_transforms();
    system.update(scene);
    const std::uint32_t alone = scene.world().get<FoliageRuntime>(grass)->instances;
    REQUIRE(alone == 128u * 128u);

    const Entity trees = scene.create("Trees", t);
    FoliageComponent tr;
    tr.layer = -1;
    tr.density = 0.02f;
    tr.max_slope = 90.0f;
    tr.min_scale = 0.8f;
    tr.max_scale = 1.4f;
    tr.priority = 1;
    tr.footprint = 2.5f;
    scene.world().add<FoliageComponent>(trees, tr);
    scene.update_transforms();
    system.update(scene);
    const auto* trt = scene.world().get<FoliageRuntime>(trees);
    const auto* grt = scene.world().get<FoliageRuntime>(grass);
    REQUIRE(trt->instances > 100u);
    CHECK(grt->instances < alone);
    CHECK(grt->instances > alone / 2);
    auto check_clear = [&] {
        std::size_t inside = 0;
        for (const auto& tc : trt->chunks)
            for (const auto& m : tc) {
                const math::Vec3 tp = m.transform_point({});
                const float r = tr.footprint * math::length(m.transform_vector({1, 0, 0}));
                for (const auto& gc : grt->chunks)
                    for (const auto& q : gc) {
                        const math::Vec3 gp = q.transform_point({});
                        if ((gp.x - tp.x) * (gp.x - tp.x) + (gp.z - tp.z) * (gp.z - tp.z) < r * r) ++inside;
                    }
            }
        return inside;
    };
    CHECK(check_clear() == 0); // including grass in the chunk next to a tree near a chunk edge
    const std::uint32_t with_trees = grt->instances;
    MESSAGE("grass alone " << alone << ", with " << trt->instances << " trees " << with_trees);

    // Idle frames rebuild nothing; a dab in one chunk rebuilds the trees there and the grass in
    // that chunk and its neighbours only.
    const std::uint32_t before = system.stats().foliage_rebuilds;
    system.update(scene);
    CHECK(system.stats().foliage_rebuilds == before);
    (void)apply_brush(*data, comp.size, {.mode = BrushMode::Raise, .radius = 3, .strength = 1}, -48, -48, 1.0f);
    system.update(scene);
    const std::uint32_t dab = system.stats().foliage_rebuilds - before;
    CHECK(dab >= 2u);
    CHECK(dab <= 1u + 9u);
    CHECK(check_clear() == 0);

    // Equal priorities ignore each other; removing the footprint restores the grass exactly.
    scene.world().get<FoliageComponent>(trees)->priority = 0;
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(grass)->instances == alone);
    scene.world().get<FoliageComponent>(trees)->priority = 1;
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(grass)->instances == with_trees);
    scene.world().get<FoliageComponent>(trees)->footprint = 0.0f;
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(grass)->instances == alone);

    // A footprint on another terrain does not reach this one.
    const Entity other = scene.create("Other terrain");
    scene.world().add<TerrainComponent>(other, comp);
    FoliageComponent far = tr;
    scene.world().add<FoliageComponent>(other, far);
    scene.update_transforms();
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(grass)->instances == alone);

    // Saved with the component.
    const auto* ser = scene::SerializerRegistry::instance().by_name("Foliage");
    REQUIRE(ser);
    FoliageComponent back;
    REQUIRE(ser->load(&back, ser->save(&tr)).ok());
    CHECK(back.priority == 1);
    CHECK(back.footprint == doctest::Approx(2.5f));
}

TEST_CASE("terrain: the system scatters foliage for child entities and rebuilds only edited chunks") {
    register_components();
    auto data = std::make_shared<Heightfield>(hills(129, 3));
    TerrainSystem system;
    const Uuid id = Uuid::generate();
    system.add_data(id, data);
    Scene scene;
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = {128, 20, 128};
    comp.collision = false;
    scene.world().add<TerrainComponent>(t, comp);
    const Entity grass = scene.create("Grass", t);
    FoliageComponent f;
    f.layer = -1;
    f.density = 0.25f;
    f.max_slope = 90.0f;
    scene.world().add<FoliageComponent>(grass, f);
    const Entity orphan = scene.create("Orphan");
    scene.world().add<FoliageComponent>(orphan, f);
    scene.update_transforms();
    system.update(scene);
    const auto* rt = scene.world().get<FoliageRuntime>(grass);
    REQUIRE(rt);
    CHECK(rt->terrain == t);
    CHECK(rt->chunks.size() == 16u);
    CHECK(rt->instances == 64u * 64u);
    CHECK(system.stats().foliage == 2);
    CHECK(system.stats().foliage_instances == 64u * 64u);
    CHECK(system.stats().foliage_rebuilds == 16u);
    CHECK(scene.world().get<FoliageRuntime>(orphan)->instances == 0);

    // Unchanged: nothing rebuilt. One dab in a chunk interior: only that chunk.
    system.update(scene);
    CHECK(system.stats().foliage_rebuilds == 16u);
    (void)apply_brush(*data, comp.size, {.mode = BrushMode::Raise, .radius = 3, .strength = 1}, -48, -48, 1.0f);
    system.update(scene);
    CHECK(system.stats().foliage_rebuilds == 17u);
    // Changing a setting rebuilds everything and changes the count.
    scene.world().get<FoliageComponent>(grass)->density = 1.0f;
    system.update(scene);
    CHECK(system.stats().foliage_rebuilds == 33u);
    CHECK(scene.world().get<FoliageRuntime>(grass)->instances == 128u * 128u);
    // Instances sit on the surface (terrain local space).
    for (const auto& m : scene.world().get<FoliageRuntime>(grass)->chunks[5]) {
        const math::Vec3 p = m.transform_point({});
        CHECK(p.y == doctest::Approx(*local_height(*data, comp.size, p.x, p.z)).epsilon(0.001));
    }

    // Reflection round trip.
    const auto* ser = scene::SerializerRegistry::instance().by_name("Foliage");
    REQUIRE(ser);
    FoliageComponent edited = f;
    edited.layer = 3;
    edited.draw_distance = 42;
    const json::Value saved = ser->save(&edited);
    FoliageComponent back;
    REQUIRE(ser->load(&back, saved).ok());
    CHECK(back.layer == 3);
    CHECK(back.draw_distance == doctest::Approx(42.0f));
}

TEST_CASE("terrain: run-time edits sculpt a private copy and update only what they touch (ADR-0406)") {
    auto shared = std::make_shared<Heightfield>(hills(129, 5));
    const std::vector<float> original = shared->heights;
    const Uuid id = Uuid::generate();
    TerrainSystem system;
    system.add_data(id, shared);
    // Two scenes show the same asset, like the Studio's edit scene and its Play copy.
    Scene play, edit;
    TerrainComponent comp;
    comp.data = id;
    comp.size = {128, 20, 128};
    const Entity t = play.create("Terrain");
    play.world().get<Transform>(t)->position = {10, -2, -5};
    play.world().add<TerrainComponent>(t, comp);
    const Entity grass = play.create("Grass");
    play.set_parent(grass, t);
    play.world().add<FoliageComponent>(grass).layer = -1;
    const Entity te = edit.create("Terrain");
    edit.world().add<TerrainComponent>(te, comp);
    auto w = make_world();
    gameplay::Simulation sim;
    add_terrain_systems(sim, system);
    physics::add_physics_systems(sim, *w);
    for (int i = 0; i < 2; ++i) sim.tick(play, 1.0f / 60);
    system.update(edit);
    REQUIRE(w->stats().heightfield_builds == 1);
    const auto chunk_rebuilds = system.stats().chunk_rebuilds;
    const auto foliage_rebuilds = system.stats().foliage_rebuilds;
    const float before = height_at(play, t, 12, -3).value_or(0);
    const float edit_before = height_at(edit, te, 2, 2).value_or(0);

    CHECK_FALSE(has_edits(play, t));
    Brush dig;
    dig.mode = BrushMode::Lower;
    dig.radius = 3;
    dig.strength = 1;
    dig.falloff = 0.5f;
    const SampleRect changed = deform(play, t, dig, 12, -3, 1.0f);
    CHECK_FALSE(changed.empty());
    CHECK(has_edits(play, t));
    // The same frame already sees the crater (radius / 2 metres at full strength).
    CHECK(height_at(play, t, 12, -3).value_or(0) == doctest::Approx(before - 1.5f).epsilon(0.02));
    // The shared asset data and the other scene are untouched.
    CHECK(shared->heights == original);
    for (int i = 0; i < 2; ++i) sim.tick(play, 1.0f / 60);
    system.update(edit);
    CHECK(height_at(edit, te, 2, 2).value_or(0) == doctest::Approx(edit_before));
    // Only the touched chunks and their foliage were rebuilt; the collider was patched in place.
    const auto rebuilt = system.stats().chunk_rebuilds - chunk_rebuilds;
    MESSAGE("chunks rebuilt after the dig: " << rebuilt);
    CHECK(rebuilt >= 1);
    CHECK(rebuilt <= 4);
    CHECK(system.stats().foliage_rebuilds - foliage_rebuilds <= 4);
    CHECK(w->stats().heightfield_builds == 1);
    CHECK(w->stats().heightfield_updates >= 1);
    auto hit = w->raycast({12, 50, -3}, {0, -1, 0}, 100);
    REQUIRE(hit);
    CHECK(hit->point.y == doctest::Approx(before - 1.5f).epsilon(0.03));

    // Flatten levels to a world height; paint changes the splat weights.
    Brush flat;
    flat.mode = BrushMode::Flatten;
    flat.radius = 4;
    flat.falloff = 0;
    for (int i = 0; i < 20; ++i) deform(play, t, flat, 40, 20, 1.0f, 1.0f);
    CHECK(height_at(play, t, 40, 20).value_or(0) == doctest::Approx(1.0f).epsilon(0.05));
    Brush paint;
    paint.mode = BrushMode::Paint;
    paint.layer = 3;
    paint.radius = 4;
    for (int i = 0; i < 10; ++i) deform(play, t, paint, 40, 20, 1.0f);
    sim.tick(play, 1.0f / 60);
    CHECK(sample_at(play, t, 40, 20)->weights[3] > 0.9f);

    // Reset goes back to the saved shape.
    CHECK(reset_edits(play, t));
    CHECK_FALSE(reset_edits(play, t));
    sim.tick(play, 1.0f / 60);
    CHECK(height_at(play, t, 12, -3).value_or(0) == doctest::Approx(before));
    // Entities without a terrain are refused.
    CHECK(deform(play, grass, dig, 12, -3, 1.0f).empty());
}

TEST_CASE("terrain: Plant and Clear paint the foliage density, saved and undone with the field (ADR-0409)") {
    const math::Vec3 size{64, 16, 64};
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    hf.touch_all();
    FoliageComponent f;
    f.layer = -1;
    f.density = 1.0f;
    const float spacing = foliage_spacing(size, f);
    const auto count = [&](const Heightfield& h, const FoliageComponent& fc) {
        std::size_t n = 0;
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) n += scatter_chunk(h, size, fc, spacing, cx, cz).size();
        return n;
    };
    const std::size_t full = count(hf, f);
    CHECK_FALSE(hf.has_foliage_mask());
    CHECK(hf.foliage_density(0.5f, 0.5f) == 1.0f);
    // Plant on a field without a mask changes nothing (already full) and makes no mask.
    CHECK(apply_brush(hf, size, {.mode = BrushMode::Plant, .radius = 6, .strength = 1}, 0, 0, 1.0f).empty());
    CHECK_FALSE(hf.has_foliage_mask());

    // Clear a clearing in the middle: no plants inside, the rest untouched.
    const HeightfieldRegion before = copy_region(hf, {20, 20, 44, 44});
    CHECK(before.foliage.empty());
    SampleRect changed;
    for (int i = 0; i < 4; ++i)
        changed.merge(apply_brush(hf, size, {.mode = BrushMode::Clear, .radius = 8, .strength = 1, .falloff = 0.2f}, 0, 0, 1.0f));
    REQUIRE(hf.has_foliage_mask());
    CHECK_FALSE(changed.empty());
    CHECK(hf.foliage_density(0.5f, 0.5f) == 0.0f);
    CHECK(hf.foliage_density(0.05f, 0.05f) == 1.0f);
    const std::size_t cleared = count(hf, f);
    CHECK(cleared < full - 150); // a circle of radius ~7 m at one plant per square metre
    CHECK(cleared > full - 260);
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx)
            for (const auto& m : scatter_chunk(hf, size, f, spacing, cx, cz)) {
                const math::Vec3 p = m.transform_point({});
                CHECK(p.x * p.x + p.z * p.z > 6.0f * 6.0f);
            }
    // Species can opt out; layer-driven ones are thinned too.
    FoliageComponent ignore = f;
    ignore.use_density = false;
    CHECK(count(hf, ignore) == full);

    // Saved as version 2 and read back; a field without a mask is still written as version 1.
    const auto bytes = serialize(hf);
    CHECK(bytes.size() == 16 + 65u * 65u * 7 + 8);
    CHECK(bytes[4] == 2);
    auto back = deserialize(bytes);
    REQUIRE(back.ok());
    CHECK(back->foliage == hf.foliage);
    CHECK(count(*back, f) == cleared);
    auto plain = make_flat(65, 0.5f);
    REQUIRE(plain.ok());
    const auto v1 = serialize(*plain);
    CHECK(v1[4] == 1);
    CHECK(v1.size() == 16 + 65u * 65u * 6 + 8);
    REQUIRE(deserialize(v1).ok());
    CHECK_FALSE(deserialize(v1)->has_foliage_mask());

    // Undo: pasting the region copied before the first stroke brings full density back, and
    // planting restores the very same plants (density thins a fixed set of candidates).
    const HeightfieldRegion after = copy_region(hf, {20, 20, 44, 44});
    CHECK(after.foliage.size() == after.rect.count());
    paste_region(hf, before);
    CHECK(count(hf, f) == full);
    paste_region(hf, after);
    CHECK(count(hf, f) == cleared);
    for (int i = 0; i < 6; ++i) (void)apply_brush(hf, size, {.mode = BrushMode::Plant, .radius = 10, .strength = 1}, 0, 0, 1.0f);
    CHECK(count(hf, f) == full);
    CHECK(brush_mode_name(BrushMode::Clear) == "Clear");
}

TEST_CASE("terrain: per-species density channels paint one Foliage layer without the others (ADR-0955)") {
    const math::Vec3 size{64, 16, 64};
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    FoliageComponent grass, ferns;
    grass.layer = ferns.layer = -1;
    grass.density = ferns.density = 1.0f;
    ferns.seed = 2;
    ferns.density_channel = 3;
    const float spacing = foliage_spacing(size, grass);
    const auto count = [&](const Heightfield& h, const FoliageComponent& fc) {
        std::size_t n = 0;
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) n += scatter_chunk(h, size, fc, spacing, cx, cz).size();
        return n;
    };
    const std::size_t grass_full = count(hf, grass), ferns_full = count(hf, ferns);
    REQUIRE(grass_full > 1000);
    // Channel bookkeeping: 0 is the shared mask, 1..8 species, anything above is invalid.
    CHECK(hf.foliage_mask(0) == &hf.foliage);
    CHECK(hf.foliage_mask(1) == &hf.foliage_channels[0]);
    CHECK(hf.foliage_mask(kFoliageChannels + 1) == nullptr);
    CHECK(hf.foliage_density(0.5f, 0.5f, 3) == 1.0f);
    CHECK(apply_brush(hf, size, {.mode = BrushMode::Clear, .radius = 8, .strength = 1, .channel = kFoliageChannels + 1}, 0, 0, 1).empty());

    // Clearing channel 3 removes ferns only; the shared mask (and the grass) stays untouched.
    const HeightfieldRegion before = copy_region(hf, {0, 0, 64, 64});
    for (int i = 0; i < 4; ++i)
        (void)apply_brush(hf, size, {.mode = BrushMode::Clear, .radius = 8, .strength = 1, .falloff = 0.2f, .channel = 3}, 0, 0, 1);
    CHECK_FALSE(hf.has_foliage_mask());
    REQUIRE(hf.has_foliage_mask(3));
    CHECK_FALSE(hf.has_foliage_mask(2));
    CHECK(hf.foliage_density(0.5f, 0.5f, 3) == 0.0f);
    CHECK(hf.foliage_density(0.5f, 0.5f) == 1.0f);
    CHECK(count(hf, grass) == grass_full);
    const std::size_t ferns_cleared = count(hf, ferns);
    CHECK(ferns_cleared < ferns_full - 150);
    // The shared brush leaves the fern channel alone.
    for (int i = 0; i < 4; ++i)
        (void)apply_brush(hf, size, {.mode = BrushMode::Clear, .radius = 4, .strength = 1, .falloff = 0.2f}, 20, 20, 1);
    CHECK(count(hf, grass) < grass_full);
    CHECK(count(hf, ferns) == ferns_cleared);

    // Version 4 round trip keeps exactly the channels that exist, with the right sizes.
    const auto bytes = serialize(hf);
    CHECK(bytes[4] == 4);
    CHECK(bytes.size() == 16 + 65u * 65u * (6 + 1 + 1) + 4 + 8);
    auto back = deserialize(bytes);
    REQUIRE(back.ok());
    CHECK(back->foliage == hf.foliage);
    CHECK(back->foliage_channels[2] == hf.foliage_channels[2]);
    CHECK_FALSE(back->has_foliage_mask(1));
    CHECK(count(*back, ferns) == ferns_cleared);
    // A field without channels is still written with the old versions.
    CHECK(serialize(*make_flat(65, 0.5f))[4] == 1);
    // Corrupt channel bits are refused, not read past the end.
    auto bad = bytes;
    const std::size_t bits_at = 16 + 65u * 65u * 7;
    bad[bits_at] = 0;
    CHECK_FALSE(deserialize(bad).ok());
    bad = bytes;
    bad[bits_at + 1] = 0x01; // channel 9
    CHECK_FALSE(deserialize(bad).ok());
    // A version-3 file never had flag 4.
    bad = bytes;
    bad[4] = 3;
    CHECK_FALSE(deserialize(bad).ok());

    // Undo through regions: pasting the pre-stroke copy restores full fern density, redo clears again.
    const HeightfieldRegion after = copy_region(hf, {0, 0, 64, 64});
    CHECK(after.foliage_channels[2].size() == after.rect.count());
    CHECK(after.foliage_channels[0].empty());
    paste_region(hf, before);
    CHECK(count(hf, ferns) == ferns_full);
    CHECK(count(hf, grass) == grass_full);
    paste_region(hf, after);
    CHECK(count(hf, ferns) == ferns_cleared);
    // Planting brings the very same ferns back.
    for (int i = 0; i < 6; ++i)
        (void)apply_brush(hf, size, {.mode = BrushMode::Plant, .radius = 10, .strength = 1, .channel = 3}, 0, 0, 1);
    CHECK(count(hf, ferns) == ferns_full);
}

TEST_CASE("terrain: the system follows a Foliage layer's density channel and finds free channels (ADR-0955)") {
    register_components();
    auto data = std::make_shared<Heightfield>(*make_flat(65, 0.5f));
    TerrainSystem system;
    const Uuid id = Uuid::generate();
    system.add_data(id, data);
    Scene scene;
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = {64, 16, 64};
    comp.collision = false;
    scene.world().add<TerrainComponent>(t, comp);
    const auto layer = [&](std::uint32_t channel) {
        const Entity e = scene.create("Foliage", t);
        FoliageComponent f;
        f.layer = -1;
        f.density = 1.0f;
        f.density_channel = channel;
        scene.world().add<FoliageComponent>(e, f);
        return e;
    };
    const Entity shared = layer(0), own = layer(1);
    CHECK(free_foliage_channel(scene, t) == 2);
    scene.update_transforms();
    system.update(scene);
    const std::uint32_t shared_full = scene.world().get<FoliageRuntime>(shared)->instances;
    const std::uint32_t own_full = scene.world().get<FoliageRuntime>(own)->instances;
    REQUIRE(shared_full > 0);
    for (int i = 0; i < 4; ++i)
        (void)apply_brush(*data, comp.size, {.mode = BrushMode::Clear, .radius = 10, .strength = 1, .channel = 1}, 0, 0, 1);
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(shared)->instances == shared_full);
    CHECK(scene.world().get<FoliageRuntime>(own)->instances < own_full);
    // Changing the channel is a settings change: the layer rebuilds against the new mask.
    scene.world().get<FoliageComponent>(own)->density_channel = 0;
    system.update(scene);
    CHECK(scene.world().get<FoliageRuntime>(own)->instances == own_full);
    // All eight taken: no free channel. Layers elsewhere in the scene do not count.
    scene.world().get<FoliageComponent>(own)->density_channel = 1;
    for (std::uint32_t c = 2; c <= kFoliageChannels; ++c) (void)layer(c);
    CHECK(free_foliage_channel(scene, t) == 0);
    const Entity other = scene.create("Other terrain");
    CHECK(free_foliage_channel(scene, other) == 1);
}

TEST_CASE("terrain: holes cut the mesh, collision, rays, heights and foliage, and are saved and undone (ADR-0411)") {
    const math::Vec3 size{64, 16, 64};
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    auto shared = std::make_shared<Heightfield>(std::move(*flat));
    Heightfield& hf = *shared;
    CHECK_FALSE(hf.has_holes());
    CHECK_FALSE(hf.hole_at(32.5f, 32.5f));
    // Fill on a field without holes does nothing and makes no mask.
    CHECK(apply_brush(hf, size, {.mode = BrushMode::Fill, .radius = 4, .strength = 1}, 0, 0, 1.0f).empty());
    CHECK_FALSE(hf.has_holes());
    const HeightfieldRegion before = copy_region(hf, {24, 24, 40, 40});
    CHECK(before.holes.empty());

    // A 3 m hole in the middle (samples within the inner half of the brush weight).
    const SampleRect cut = apply_brush(hf, size, {.mode = BrushMode::Hole, .radius = 3, .strength = 1, .falloff = 0}, 0, 0, 1.0f);
    REQUIRE(hf.has_holes());
    CHECK_FALSE(cut.empty());
    CHECK(hf.hole(32, 32));
    CHECK_FALSE(hf.hole(32, 40));
    CHECK(local_hole(hf, size, 0.2f, 0.3f));
    CHECK_FALSE(local_hole(hf, size, 10, 10));
    CHECK(local_height(hf, size, 0, 0).has_value()); // the samples still describe a surface
    // A single sample removes exactly the triangles touching it, like Jolt's height field: with
    // the x = z diagonal, the cell to its +x/-z keeps one triangle.
    {
        auto one = make_flat(33, 0.5f);
        REQUIRE(one.ok());
        one->ensure_hole_mask();
        one->holes[one->index(10, 10)] = 1;
        CHECK(one->hole_at(10.5f, 10.2f));  // cell (10,10), lower triangle touches (10,10)
        CHECK(one->hole_at(9.2f, 9.7f));    // cell (9,9) touches it on the diagonal
        CHECK(one->hole_at(9.7f, 10.2f));   // cell (9,10), lower triangle has (10,10)
        CHECK_FALSE(one->hole_at(9.2f, 10.7f)); // its upper triangle (9,10),(9,11),(10,11) does not
        CHECK(one->hole_at(10.2f, 9.7f));       // cell (10,9) upper triangle has (10,10)
        CHECK_FALSE(one->hole_at(10.8f, 9.2f)); // its lower triangle (10,9),(11,9),(11,10) does not
    }

    // Rays fall through and meet nothing below (single-layer terrain); next to it they hit.
    CHECK_FALSE(raycast_local(hf, size, {0, 30, 0}, {0, -1, 0}, 100));
    const auto beside = raycast_local(hf, size, {10, 30, 0}, {0, -1, 0}, 100);
    REQUIRE(beside);
    CHECK(beside->y == doctest::Approx(8.0f).epsilon(0.01));
    // A slanted ray through the hole does not hit the underside on its way out.
    CHECK_FALSE(raycast_local(hf, size, {-1, 9, 0}, math::normalize(math::Vec3{1, -4, 0}), 4));

    // Foliage never grows over the hole.
    FoliageComponent f;
    f.layer = -1;
    f.density = 1.0f;
    const float spacing = foliage_spacing(size, f);
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx)
            for (const auto& m : scatter_chunk(hf, size, f, spacing, cx, cz)) {
                const math::Vec3 p = m.transform_point({});
                CHECK_FALSE(local_hole(hf, size, p.x, p.z));
                CHECK(p.x * p.x + p.z * p.z > 1.5f * 1.5f);
            }

    // Mesh: the chunks around the hole lose its triangles at every level and keep their LODs
    // (ADR-1294); others keep every triangle.
    {
        auto plain = build_chunk(*make_flat(65, 0.5f), size, 0, 0);
        REQUIRE(plain.ok());
        auto holed = build_chunk(hf, size, 0, 0); // chunk 0 spans samples 0..32, the hole reaches it
        REQUIRE(holed.ok());
        CHECK((*holed)->lods.size() == (*plain)->lods.size());
        CHECK((*holed)->lods.front().indices.size() < (*holed)->indices.size() / 2);
        CHECK((*holed)->indices.size() < (*plain)->indices.size());
        CHECK_FALSE((*plain)->lods.empty());
        for (std::size_t t = 0; t < (*holed)->indices.size(); t += 3) {
            math::Vec3 c{};
            for (int k = 0; k < 3; ++k) c = c + (*holed)->positions[(*holed)->indices[t + k]] * (1.0f / 3.0f);
            if (c.y > 7.9f) CHECK_FALSE(local_hole(hf, size, c.x, c.z)); // surface triangles (skirts hang lower)
        }
    }

    // Saved as version 3 with the hole flag, read back; old versions still read.
    const auto bytes = serialize(hf);
    CHECK(bytes[4] == 3);
    CHECK(bytes[12] == 2); // holes, no foliage mask
    CHECK(bytes.size() == 16 + 65u * 65u * 7 + 8);
    auto back = deserialize(bytes);
    REQUIRE(back.ok());
    CHECK(back->holes == hf.holes);
    hf.ensure_foliage_mask();
    const auto both = serialize(hf);
    CHECK(both[12] == 3);
    CHECK(both.size() == 16 + 65u * 65u * 8 + 8);
    REQUIRE(deserialize(both).ok());
    CHECK(deserialize(both)->has_foliage_mask());
    auto bad_flags = both;
    bad_flags[12] = 4;
    CHECK_FALSE(deserialize(bad_flags).ok());

    // Undo and redo with regions; Fill closes.
    const HeightfieldRegion after = copy_region(hf, {24, 24, 40, 40});
    CHECK(after.holes.size() == after.rect.count());
    paste_region(hf, before);
    CHECK_FALSE(hf.hole(32, 32));
    paste_region(hf, after);
    CHECK(hf.hole(32, 32));

    // Through the TerrainSystem: no ground in the hole, a body falls through it while one beside
    // it rests, and filling it brings the collider back in place.
    TerrainSystem system;
    const Uuid id = Uuid::generate();
    system.add_data(id, shared);
    Scene scene;
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = size;
    scene.world().add<TerrainComponent>(t, comp);
    auto w = make_world();
    gameplay::Simulation sim;
    add_terrain_systems(sim, system);
    physics::add_physics_systems(sim, *w);
    const auto drop = [&](const char* name, float x) {
        const Entity b = scene.create(name);
        scene.world().get<Transform>(b)->position = {x, 10, 0};
        scene.world().add<physics::RigidBodyComponent>(b);
        scene.world().add<physics::ColliderComponent>(b).size = {0.5f, 0.5f, 0.5f};
        return b;
    };
    const Entity falls = drop("Falls", 0), rests = drop("Rests", 8);
    for (int i = 0; i < 120; ++i) sim.tick(scene, 1.0f / 60);
    CHECK_FALSE(height_at(scene, t, 0, 0));
    CHECK(height_at(scene, t, 8, 0).value_or(-1) == doctest::Approx(8.0f));
    CHECK_FALSE(raycast(scene, {0, 30, 0}, {0, -1, 0}, 100));
    CHECK(scene.world().get<Transform>(falls)->position.y < 0.0f);
    CHECK(scene.world().get<Transform>(rests)->position.y > 7.5f);
    CHECK_FALSE(w->raycast({0, 30, 0}, {0, -1, 0}, 100, physics::kAllLayers, falls));
    CHECK((*scene.world().get<physics::StaticHeightfieldComponent>(t)->heights)[hf.index(32, 32)] == physics::kHeightfieldHole);
    const auto updates = system.stats().collision_updates;
    for (int i = 0; i < 3; ++i)
        (void)apply_brush(hf, size, {.mode = BrushMode::Fill, .radius = 5, .strength = 1, .falloff = 0}, 0, 0, 1.0f);
    CHECK_FALSE(hf.hole(32, 32));
    for (int i = 0; i < 2; ++i) sim.tick(scene, 1.0f / 60);
    CHECK(system.stats().collision_updates > updates); // in place, no rebuild
    const auto closed = w->raycast({0, 30, 0}, {0, -1, 0}, 100, physics::kAllLayers, falls);
    REQUIRE(closed);
    CHECK(closed->point.y == doctest::Approx(8.0f).epsilon(0.01));
    CHECK(brush_mode_name(BrushMode::Hole) == "Hole");
}

TEST_CASE("terrain: noise, erode and terrace brushes (ADR-0599)") {
    const math::Vec3 size{64, 16, 64}; // 1 m between samples at 65
    const auto field = [](float (*h)(int, int)) {
        auto made = make_flat(65, 0.5f);
        REQUIRE(made.ok());
        Heightfield hf = std::move(*made);
        for (std::uint32_t z = 0; z < 65; ++z)
            for (std::uint32_t x = 0; x < 65; ++x) hf.heights[hf.index(x, z)] = h(static_cast<int>(x), static_cast<int>(z));
        hf.touch_all();
        return hf;
    };
    const auto outside_unchanged = [](const Heightfield& a, const Heightfield& b, float radius) {
        for (std::uint32_t z = 0; z < 65; ++z)
            for (std::uint32_t x = 0; x < 65; ++x) {
                const float dx = static_cast<float>(x) - 32, dz = static_cast<float>(z) - 32;
                if (std::sqrt(dx * dx + dz * dz) > radius + 1.5f) CHECK(a.heights[a.index(x, z)] == b.heights[b.index(x, z)]);
            }
    };
    CHECK(brush_mode_name(BrushMode::Noise) == "Noise");
    CHECK(brush_mode_name(BrushMode::Erode) == "Erode");
    CHECK(brush_mode_name(BrushMode::Terrace) == "Terrace");

    // Noise: bumps both ways around the old height, the same pattern every time, nothing outside.
    {
        Heightfield a = field([](int, int) { return 0.5f; }), b = a;
        const Heightfield orig = a;
        const Brush noise{.mode = BrushMode::Noise, .radius = 12, .strength = 1, .falloff = 0.3f, .scale = 6};
        REQUIRE_FALSE(apply_brush(a, size, noise, 0, 0, 1.0f).empty());
        (void)apply_brush(b, size, noise, 0, 0, 1.0f);
        float lo = 1, hi = 0;
        for (std::size_t i = 0; i < a.heights.size(); ++i) {
            CHECK(a.heights[i] == b.heights[i]);
            lo = std::min(lo, a.heights[i]);
            hi = std::max(hi, a.heights[i]);
        }
        CHECK(lo < 0.5f - 0.01f);
        CHECK(hi > 0.5f + 0.01f);
        outside_unchanged(a, orig, 12);
        Brush other = noise;
        other.seed = 7;
        Heightfield c = orig;
        (void)apply_brush(c, size, other, 0, 0, 1.0f);
        CHECK(c.heights[c.index(32, 32)] != a.heights[a.index(32, 32)]);
    }

    // Terrace: a ramp becomes flat treads 2 m (1/8 of the 16 m height) apart.
    {
        Heightfield hf = field([](int x, int) { return 0.2f + static_cast<float>(x) / 64.0f * 0.5f; });
        const Heightfield orig = hf;
        const Brush terrace{.mode = BrushMode::Terrace, .radius = 14, .strength = 1, .falloff = 0.2f, .step = 2};
        for (int i = 0; i < 20; ++i) (void)apply_brush(hf, size, terrace, 0, 0, 0.25f);
        int on_tread = 0, total = 0;
        for (std::uint32_t x = 24; x <= 40; ++x) {
            const float metres = hf.heights[hf.index(x, 32)] * 16.0f;
            const float off = std::abs(metres / 2.0f - std::round(metres / 2.0f)) * 2.0f;
            ++total;
            if (off < 0.05f) ++on_tread;
        }
        CHECK(on_tread >= total * 3 / 4); // most samples sit on a tread; the rest are risers
        outside_unchanged(hf, orig, 14);
        Brush none = terrace;
        none.step = 0;
        CHECK(apply_brush(hf, size, none, 0, 0, 1.0f).empty());
    }

    // Erode: carves a rough slope, eases a cliff, stays in 0..1 and inside the brush, and is
    // deterministic.
    {
        Heightfield a = field([](int x, int z) {
            const float bumps = 0.02f * std::sin(static_cast<float>(x) * 1.7f) * std::cos(static_cast<float>(z) * 1.3f);
            return std::clamp(0.15f + static_cast<float>(x) / 64.0f * 0.7f + bumps, 0.0f, 1.0f);
        });
        Heightfield b = a;
        const Heightfield orig = a;
        const Brush erode{.mode = BrushMode::Erode, .radius = 14, .strength = 1, .falloff = 0.3f};
        SampleRect changed;
        for (int i = 0; i < 10; ++i) changed.merge(apply_brush(a, size, erode, 0, 0, 0.25f));
        for (int i = 0; i < 10; ++i) (void)apply_brush(b, size, erode, 0, 0, 0.25f);
        REQUIRE_FALSE(changed.empty());
        float moved = 0;
        for (std::size_t i = 0; i < a.heights.size(); ++i) {
            CHECK(a.heights[i] == b.heights[i]);
            CHECK(a.heights[i] >= 0.0f);
            CHECK(a.heights[i] <= 1.0f);
            moved = std::max(moved, std::abs(a.heights[i] - orig.heights[i]) * 16.0f);
        }
        CHECK(moved > 0.01f);  // something visible happened
        CHECK(moved < 4.0f);   // but no spikes or pits
        outside_unchanged(a, orig, 14);

        // A 6 m cliff: slope collapse lowers its steepest step.
        Heightfield cliff = field([](int x, int) { return x < 32 ? 0.2f : 0.2f + 6.0f / 16.0f; });
        const auto steepest = [](const Heightfield& hf) {
            float m = 0;
            for (std::uint32_t x = 20; x < 44; ++x) m = std::max(m, std::abs(hf.heights[hf.index(x + 1, 32)] - hf.heights[hf.index(x, 32)]));
            return m * 16.0f;
        };
        const float before = steepest(cliff);
        for (int i = 0; i < 20; ++i) (void)apply_brush(cliff, size, erode, 0, 0, 0.25f);
        CHECK(steepest(cliff) < before * 0.8f);
    }
}

TEST_CASE("terrain: stamp presets are deterministic landforms that fade to the ground") {
    for (std::uint32_t p = 0; p < kStampPresetCount; ++p) {
        const auto preset = static_cast<StampPreset>(p);
        CAPTURE(stamp_preset_name(preset));
        const StampShape a = make_stamp(preset, 7, 64), b = make_stamp(preset, 7, 64);
        REQUIRE_FALSE(a.empty());
        CHECK(a.size == 64);
        CHECK(a.values == b.values);
        const float peak = *std::max_element(a.values.begin(), a.values.end());
        CHECK(peak == doctest::Approx(1.0f).epsilon(0.001));
        for (std::uint32_t i = 0; i < a.size; ++i) { // the border meets the ground around it
            CHECK(std::abs(a.values[i]) < 0.02f);
            CHECK(std::abs(a.values[std::size_t{a.size - 1} * a.size + i]) < 0.02f);
        }
    }
    const StampShape crater = make_stamp(StampPreset::Crater, 1, 65);
    CHECK(crater.sample(0.5f, 0.5f) < 0.0f); // the bowl is dug below the ground
    CHECK(make_stamp(StampPreset::Mountain, 1, 64).values != make_stamp(StampPreset::Mountain, 2, 64).values);
    CHECK(make_stamp(StampPreset::Hill, 1, 4).size == 16); // clamped
    CHECK(stamp_preset_name(StampPreset::Volcano) == "Volcano");
    CHECK(brush_mode_name(BrushMode::Stamp) == "Stamp");
}

TEST_CASE("terrain: stamp shapes sample bilinearly and come from heightmap images") {
    StampShape s{.size = 2, .values = {0.0f, 1.0f, 0.0f, 1.0f}};
    CHECK(s.sample(0.5f, 0.5f) == doctest::Approx(0.5f));
    CHECK(s.sample(1.0f, 0.0f) == doctest::Approx(1.0f));
    CHECK(s.sample(-0.1f, 0.5f) == 0.0f);
    CHECK(s.sample(0.5f, 1.1f) == 0.0f);
    CHECK(StampShape{}.sample(0.5f, 0.5f) == 0.0f);

    HeightImage img{.width = 3, .height = 3, .samples = {0, 0, 0, 0, 65535, 0, 0, 0, 0}};
    auto shape = stamp_from_heightmap(img);
    REQUIRE(shape.ok());
    CHECK(shape->sample(0.5f, 0.5f) == doctest::Approx(1.0f));
    CHECK(shape->sample(0.0f, 0.0f) == doctest::Approx(0.0f));
    CHECK_FALSE(stamp_from_heightmap(HeightImage{}).ok());
    CHECK_FALSE(stamp_from_heightmap(HeightImage{.width = 4, .height = 4, .samples = {1, 2}}).ok());
}

TEST_CASE("terrain: the stamp brush adds its shape once, rotated, and digs with a negative height") {
    const math::Vec3 size{64, 32, 64}; // 1 m between samples at 65
    auto flat = make_flat(65, 0.5f);
    REQUIRE(flat.ok());
    Heightfield hf = std::move(*flat);
    hf.touch_all();
    Brush b{.mode = BrushMode::Stamp, .radius = 16, .strength = 1, .falloff = 0};
    CHECK(apply_brush(hf, size, b, 0, 0, 1.0f).empty()); // no shape: nothing happens
    CHECK(hf.heights[hf.index(32, 32)] == doctest::Approx(0.5f));

    b.stamp = std::make_shared<const StampShape>(make_stamp(StampPreset::Hill, 1, 64));
    b.stamp_height = 8.0f;
    const SampleRect r = apply_brush(hf, size, b, 0, 0, 0.01f); // `amount` does not scale a stamp
    REQUIRE_FALSE(r.empty());
    CHECK(r.x0 >= 16);
    CHECK(r.x1 <= 48);
    float top = 0.0f;
    for (float h : hf.heights) top = std::max(top, h);
    CHECK((top - 0.5f) * 32.0f == doctest::Approx(8.0f).epsilon(0.05)); // the peak rises stamp_height metres
    CHECK(hf.heights[hf.index(5, 5)] == doctest::Approx(0.5f));          // outside the radius

    // A ramp shape (rises along +x) turned 90 degrees rises along z instead.
    StampShape ramp{.size = 2, .values = {0.0f, 1.0f, 0.0f, 1.0f}};
    auto flat2 = make_flat(65, 0.5f);
    REQUIRE(flat2.ok());
    Heightfield h2 = std::move(*flat2);
    Brush rb{.mode = BrushMode::Stamp, .radius = 16, .strength = 1, .falloff = 0};
    rb.stamp = std::make_shared<const StampShape>(ramp);
    rb.stamp_height = 4.0f;
    (void)apply_brush(h2, size, rb, 0, 0, 1.0f);
    CHECK(h2.heights[h2.index(40, 32)] > h2.heights[h2.index(24, 32)]);
    auto flat3 = make_flat(65, 0.5f);
    REQUIRE(flat3.ok());
    Heightfield h3 = std::move(*flat3);
    rb.rotation = 90.0f;
    (void)apply_brush(h3, size, rb, 0, 0, 1.0f);
    CHECK(h3.heights[h3.index(40, 32)] == doctest::Approx(h3.heights[h3.index(24, 32)]).epsilon(0.01));
    CHECK(h3.heights[h3.index(32, 40)] != doctest::Approx(h3.heights[h3.index(32, 24)]));

    // Negative height digs the shape in.
    auto flat4 = make_flat(65, 0.5f);
    REQUIRE(flat4.ok());
    Heightfield h4 = std::move(*flat4);
    b.stamp_height = -8.0f;
    (void)apply_brush(h4, size, b, 0, 0, 1.0f);
    float low = 1.0f;
    for (float h : h4.heights) low = std::min(low, h);
    CHECK((0.5f - low) * 32.0f == doctest::Approx(8.0f).epsilon(0.05));
}

// ADR-1286: 16 paint layers in four splat groups, painted, sampled, undone and saved (v5).
TEST_CASE("terrain: sixteen paint layers pack, paint, sample, undo and save as version 5 (ADR-1286)") {
    // Packing: bytes sum to 255 across all groups; layers 0..3 alone match pack_weights.
    LayerWeights w{};
    w[0] = 0.2f, w[5] = 0.3f, w[15] = 0.5f;
    const auto words = pack_layer_weights(w);
    std::uint32_t sum = 0;
    for (std::uint32_t word : words)
        for (int c = 0; c < 4; ++c) sum += (word >> (8 * c)) & 0xFFu;
    CHECK(sum == 255u);
    const LayerWeights back = unpack_layer_weights(words);
    CHECK(back[5] == doctest::Approx(0.3f).epsilon(0.01));
    CHECK(back[15] == doctest::Approx(0.5f).epsilon(0.01));
    LayerWeights legacy{};
    legacy[0] = 0.1f, legacy[1] = 0.6f, legacy[3] = 0.3f;
    const auto lw = pack_layer_weights(legacy);
    CHECK(lw[0] == pack_weights({0.1f, 0.6f, 0.0f, 0.3f}));
    CHECK((lw[1] | lw[2] | lw[3]) == 0u);
    CHECK(pack_layer_weights(LayerWeights{})[0] == 255u); // nothing painted reads as layer 0
    LayerWeights nan{};
    nan[3] = NAN, nan[9] = -1.0f;
    CHECK(pack_layer_weights(nan)[0] == 255u);

    const math::Vec3 size{64, 16, 64};
    auto made = make_flat(65, 0.5f);
    REQUIRE(made.ok());
    Heightfield hf = std::move(*made);
    hf.touch_all();
    CHECK(hf.splat_groups() == 1);
    CHECK(serialize(hf)[4] == 1); // plain fields keep the oldest version

    // Undo region copied before the first stroke on layer 9 (group 2 does not exist yet).
    const HeightfieldRegion before = copy_region(hf, {0, 0, 64, 64});
    CHECK(before.splat_extra[1].empty());
    Brush paint{.mode = BrushMode::Paint, .radius = 4, .strength = 1.0f, .layer = 9};
    for (int i = 0; i < 20; ++i) (void)apply_brush(hf, size, paint, 0, 0, 0.25f);
    CHECK(hf.splat_groups() == 3);
    CHECK(hf.has_splat_group(2));
    CHECK_FALSE(hf.has_splat_group(1)); // groups are allocated on demand
    const std::size_t centre = hf.index(32, 32), corner = hf.index(2, 2);
    CHECK(hf.sample_weights(centre)[9] > 0.95f);
    CHECK(hf.sample_weights(corner)[0] == doctest::Approx(1.0f));
    CHECK(hf.layer_weight(0.5f, 0.5f, 9) > 0.95f);
    CHECK(hf.layer_weights(0.5f, 0.5f)[9] > 0.95f);
    CHECK(hf.weights(0.5f, 0.5f).x < 0.05f); // layers 0..3 are fractions of all layers
    CHECK(hf.layer_weight(0.03f, 0.03f, 9) == doctest::Approx(0.0f));
    CHECK(hf.layer_weight(NAN, 0.5f, 9) == 0.0f);
    CHECK(hf.layer_weight(0.5f, 0.5f, kMaxLayers) == 0.0f);

    // Paint layer 2 back over part of it: the extra group drains, the sum stays whole.
    Brush back2{.mode = BrushMode::Paint, .radius = 2, .strength = 1.0f, .layer = 2};
    for (int i = 0; i < 20; ++i) (void)apply_brush(hf, size, back2, 0, 0, 0.25f);
    CHECK(hf.sample_weights(centre)[2] > 0.95f);
    CHECK(hf.sample_weights(centre)[9] < 0.05f);

    // Save and load: version 5, every group back exactly.
    const auto bytes = serialize(hf);
    CHECK(bytes[4] == 5);
    auto loaded = deserialize(bytes);
    REQUIRE(loaded.ok());
    CHECK((loaded->splat_extra == hf.splat_extra)); // the empty group 1 stays empty
    CHECK((loaded->splat == hf.splat));
    // Corruption: a bad group count, a truncated group, a v4 file claiming the flag.
    auto bad = bytes;
    const std::size_t at = bytes.size() - 8 - 4 * 2 * hf.heights.size() - 4;
    REQUIRE(bad[at] == 2);
    bad[at] = 9;
    CHECK_FALSE(deserialize(bad).ok());
    bad[at] = 0;
    CHECK_FALSE(deserialize(bad).ok());
    CHECK_FALSE(deserialize(std::span(bytes).first(bytes.size() - 5)).ok());
    bad = bytes;
    bad[4] = 4;
    CHECK_FALSE(deserialize(bad).ok());

    // Undo: pasting the region from before the strokes clears the groups it lacked.
    paste_region(hf, before);
    CHECK(hf.sample_weights(centre)[0] == doctest::Approx(1.0f));
    CHECK(hf.sample_weights(centre)[9] == 0.0f);
    // A region with the groups restores them.
    paste_region(hf, copy_region(*loaded, {0, 0, 64, 64}));
    CHECK((hf.splat_extra[1] == loaded->splat_extra[1]));

    // Auto paint resets to layers 0..3; saving rejects a mis-sized group.
    auto_paint(hf, size, {});
    CHECK(hf.splat_groups() == 1);
    hf.splat_extra[0].assign(3, 0u);
    CHECK(hf.splat_groups() == 1); // a mis-sized group is ignored when reading
    const auto dir = std::filesystem::temp_directory_path() / "gamut_terrain_v5";
    std::filesystem::create_directories(dir);
    CHECK_FALSE(save_file(dir / "bad.vterrain", hf).ok());
    hf.splat_extra[0].clear();
    REQUIRE(save_file(dir / "v5.vterrain", *loaded).ok());
    auto file = load_file(dir / "v5.vterrain");
    REQUIRE(file.ok());
    CHECK((file->splat_extra == loaded->splat_extra));
    std::filesystem::remove_all(dir);

    // Foliage follows a layer past 3.
    FoliageComponent f;
    f.layer = 9;
    f.density = 1.0f;
    f.min_weight = 0.5f;
    const float spacing = foliage_spacing(size, f);
    std::size_t on9 = 0;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) on9 += scatter_chunk(*loaded, size, f, spacing, cx, cz).size();
    CHECK(on9 > 0u);
    CHECK(on9 < 64u * 64u / 4);
}

TEST_CASE("terrain: splat detail paints finer than the height grid, resamples, undoes and saves as version 6 (ADR-1289)") {
    CHECK(valid_splat_scale(65, 1));
    CHECK(valid_splat_scale(65, 2));
    CHECK(valid_splat_scale(65, 4));
    CHECK_FALSE(valid_splat_scale(65, 3));
    CHECK_FALSE(valid_splat_scale(65, 8));
    CHECK_FALSE(valid_splat_scale(64, 2));
    CHECK(valid_splat_scale(2049, 2));
    CHECK_FALSE(valid_splat_scale(4097, 2)); // the paint grid stays within kMaxResolution
    CHECK(valid_splat_scale(1025, 4));
    CHECK_FALSE(valid_splat_scale(2049, 4));

    const math::Vec3 size{64, 16, 64}; // one metre per height cell
    auto made = make_flat(65, 0.5f);
    REQUIRE(made.ok());
    Heightfield coarse = std::move(*made);
    Heightfield fine = coarse;
    CHECK_FALSE(set_splat_scale(fine, 3).ok());
    REQUIRE(set_splat_scale(fine, 4).ok());
    CHECK(fine.splat_scale == 4);
    CHECK(fine.splat_resolution() == 257u);
    CHECK(fine.splat.size() == 257u * 257u);
    CHECK(fine.splat[fine.splat_index(100, 37)] == 255u); // all layer 0

    // A 0.3 m dab on a height sample: on the height grid the paint bleeds half a cell away (the
    // samples interpolate over the whole cell); four times finer it stays within the brush.
    Brush dab{.mode = BrushMode::Paint, .radius = 0.3f, .strength = 1.0f, .layer = 9};
    for (int i = 0; i < 20; ++i) {
        (void)apply_brush(coarse, size, dab, 0, 0, 0.25f);
        (void)apply_brush(fine, size, dab, 0, 0, 0.25f);
    }
    const float u0 = 0.5f, half = 0.5f / 64.0f; // the centre sample and half a cell from it
    CHECK(coarse.layer_weight(u0, u0, 9) > 0.95f);
    CHECK(fine.layer_weight(u0, u0, 9) > 0.95f);
    CHECK(coarse.layer_weight(u0 + half, u0, 9) > 0.45f);
    CHECK(fine.layer_weight(u0 + half, u0, 9) == doctest::Approx(0.0f));
    CHECK(fine.layer_weights(u0, u0)[9] > 0.95f);

    // A dab between height samples: the coarse grid has no sample inside the brush, the fine one does.
    Heightfield coarse2 = *make_flat(65, 0.5f);
    Heightfield fine2 = coarse2;
    REQUIRE(set_splat_scale(fine2, 4).ok());
    Brush between{.mode = BrushMode::Paint, .radius = 0.3f, .strength = 1.0f, .layer = 1};
    const SampleRect none = apply_brush(coarse2, size, between, 0.5f, 0.5f, 1.0f);
    CHECK(none.empty());
    fine2.touch_all();
    const std::vector<std::uint64_t> revs = fine2.chunk_revisions;
    const SampleRect hit = apply_brush(fine2, size, between, 0.5f, 0.5f, 1.0f);
    REQUIRE_FALSE(hit.empty());
    // The changed rect is in height samples and covers the cell of the painted splat samples.
    CHECK(hit.x0 == 32);
    CHECK(hit.z0 == 32);
    CHECK(hit.x1 == 33);
    CHECK(hit.z1 == 33);
    CHECK((fine2.chunk_revisions != revs));
    CHECK(fine2.layer_weight(u0 + half, u0 + half, 1) > 0.5f);

    // Resampling: shared samples keep their words exactly; a finer grid interpolates between them.
    Heightfield up = coarse;
    REQUIRE(set_splat_scale(up, 2).ok());
    bool shared = true;
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) shared &= up.splat_word(2, up.splat_index_at(x, z)) == coarse.splat_word(2, coarse.index(x, z));
    CHECK(shared);
    CHECK(up.sample_weights(up.splat_index(65, 64))[9] == doctest::Approx(coarse.layer_weight(u0 + half, u0, 9)).epsilon(0.02));
    Heightfield down = up;
    REQUIRE(set_splat_scale(down, 1).ok());
    CHECK((down.splat == coarse.splat));
    CHECK((down.splat_extra == coarse.splat_extra));

    // Sampling at a height vertex (the mesh's vertex colour) reads that vertex's own splat sample.
    CHECK(fine.splat[fine.splat_index_at(32, 32)] == fine.splat_word(0, fine.splat_index(128, 128)));

    // Save and load: version 6 with the scale; a height-grid field keeps its older version.
    CHECK(serialize(coarse)[4] == 5);
    const auto bytes = serialize(fine);
    CHECK(bytes[4] == 6);
    auto loaded = deserialize(bytes);
    REQUIRE(loaded.ok());
    CHECK(loaded->splat_scale == 4);
    CHECK((loaded->splat == fine.splat));
    CHECK((loaded->splat_extra == fine.splat_extra));
    // Corrupt scales with a valid checksum, so the scale check itself rejects them.
    const auto reseal = [](std::vector<std::uint8_t> b) {
        const std::uint64_t h = fnv1a64(std::span<const std::uint8_t>(b).first(b.size() - 8));
        for (int i = 0; i < 8; ++i) b[b.size() - 8 + i] = static_cast<std::uint8_t>(h >> (8 * i));
        return b;
    };
    CHECK(deserialize(reseal(bytes)).ok());
    auto bad = bytes;
    REQUIRE(bad[16] == 4);
    for (const std::uint8_t s : {std::uint8_t{1}, std::uint8_t{3}, std::uint8_t{8}}) {
        bad[16] = s;
        CHECK_FALSE(deserialize(reseal(bad)).ok());
    }
    CHECK_FALSE(deserialize(std::span(bytes).first(bytes.size() - 9)).ok());
    bad = bytes;
    bad[4] = 5; // a version 5 file cannot claim splat detail
    CHECK_FALSE(deserialize(reseal(bad)).ok());
    const auto dir = std::filesystem::temp_directory_path() / "gamut_terrain_v6";
    std::filesystem::create_directories(dir);
    REQUIRE(save_file(dir / "v6.vterrain", fine).ok());
    auto file = load_file(dir / "v6.vterrain");
    REQUIRE(file.ok());
    CHECK(file->splat_scale == 4);
    Heightfield broken = fine;
    broken.splat_scale = 3;
    CHECK_FALSE(save_file(dir / "bad.vterrain", broken).ok());
    broken = fine;
    broken.splat.resize(65 * 65);
    CHECK_FALSE(save_file(dir / "bad.vterrain", broken).ok());
    std::filesystem::remove_all(dir);

    // Undo regions hold the rect's splat samples; partial regions need the same scale, a whole
    // field region also brings back its scale (undo of a detail change).
    const HeightfieldRegion part = copy_region(fine, {30, 30, 34, 34});
    CHECK(part.splat_scale == 4);
    CHECK(part.splat.size() == 17u * 17u);
    CHECK(part.splat_extra[1].size() == 17u * 17u);
    Heightfield edited = fine;
    Brush wipe{.mode = BrushMode::Paint, .radius = 3, .strength = 1.0f, .layer = 0};
    for (int i = 0; i < 20; ++i) (void)apply_brush(edited, size, wipe, 0, 0, 0.25f);
    CHECK(edited.layer_weight(u0, u0, 9) < 0.05f);
    paste_region(edited, part);
    CHECK((edited.splat == fine.splat));
    paste_region(coarse2, part); // wrong scale, partial: ignored
    CHECK(coarse2.splat_scale == 1);
    CHECK(coarse2.layer_weight(u0, u0, 9) == 0.0f);
    const HeightfieldRegion whole_before = copy_region(coarse, {0, 0, 64, 64});
    Heightfield changed = coarse;
    REQUIRE(set_splat_scale(changed, 4).ok());
    paste_region(changed, whole_before);
    CHECK(changed.splat_scale == 1);
    CHECK((changed.splat == coarse.splat));
    CHECK((changed.splat_extra == coarse.splat_extra));
    paste_region(changed, copy_region(fine, {0, 0, 64, 64})); // and redo
    CHECK(changed.splat_scale == 4);
    CHECK((changed.splat == fine.splat));

    // Auto paint covers the fine grid and matches the height grid at shared samples.
    Heightfield hill = *make_flat(65, 0.0f);
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) hill.heights[hill.index(x, z)] = std::clamp(static_cast<float>(x) / 40.0f, 0.0f, 1.0f);
    Heightfield hill_fine = hill;
    REQUIRE(set_splat_scale(hill_fine, 2).ok());
    auto_paint(hill, size, {});
    auto_paint(hill_fine, size, {});
    CHECK(hill_fine.splat.size() == 129u * 129u);
    bool same = true;
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) same &= hill_fine.splat[hill_fine.splat_index_at(x, z)] == hill.splat[hill.index(x, z)];
    CHECK(same);

    // Foliage on layer 9 grows only inside the fine dab.
    FoliageComponent f;
    f.layer = 9;
    f.density = 16.0f;
    f.min_weight = 0.5f;
    const float spacing = foliage_spacing(size, f);
    std::size_t count = 0;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx)
            for (const math::Mat4& inst : scatter_chunk(fine, size, f, spacing, cx, cz)) {
                ++count;
                const math::Vec3 at = inst.transform_point({0, 0, 0});
                CHECK(std::hypot(at.x, at.z) < 0.35f);
            }
    CHECK(count > 0u);
}

TEST_CASE("terrain: chunks with holes keep their LODs without cracks around the cut cells (ADR-1294)") {
    constexpr std::uint32_t n = kChunkQuads + 1;
    const math::Vec3 size{64, 16, 64};
    Heightfield hf = *make_flat(65, 0.0f);
    generate(hf, {.seed = 3, .frequency = 3.0f, .amplitude = 0.6f});
    hf.ensure_hole_mask();
    // An irregular cave mouth across the corner of chunk (0, 0) and a single hole sample inside it.
    for (std::uint32_t z = 20; z <= 26; ++z)
        for (std::uint32_t x = 27; x <= 35; ++x)
            if ((x + z) % 3 != 0) hf.holes[hf.index(x, z)] = 1;
    hf.holes[hf.index(9, 5)] = 1;
    auto built = build_chunk(hf, size, 0, 0);
    REQUIRE(built.ok());
    const scene::ProceduralMesh& m = **built;
    REQUIRE(m.lods.size() == 5); // strides 2, 4, 8, 16 and 32
    const auto grid_of = [&](std::uint32_t v) { return std::pair<std::int32_t, std::int32_t>(v % n, v / n); };
    const auto surface_area = [&](const std::vector<std::uint32_t>& idx) {
        double area = 0;
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
            if (idx[t] >= n * n || idx[t + 1] >= n * n || idx[t + 2] >= n * n) continue; // skirts
            const auto [x0, z0] = grid_of(idx[t]);
            const auto [x1, z1] = grid_of(idx[t + 1]);
            const auto [x2, z2] = grid_of(idx[t + 2]);
            const double cross = double(x1 - x0) * double(z2 - z0) - double(z1 - z0) * double(x2 - x0);
            CHECK(cross < 0); // counter-clockwise seen from +y (x right, z towards the viewer)
            area += std::abs(cross) * 0.5;
        }
        return area;
    };
    const double full = surface_area(m.indices);
    CHECK(full < 32.0 * 32.0);
    for (std::size_t level = 0; level < m.lods.size(); ++level) {
        const std::vector<std::uint32_t>& idx = m.lods[level].indices;
        CAPTURE(level);
        // The same ground is covered: the coarse cells never cover the cut, the cut cells match level 0.
        CHECK(surface_area(idx) == doctest::Approx(full));
        // No triangle touches a hole sample.
        bool touches = false;
        std::vector<std::uint8_t> used(n * n, 0);
        for (std::size_t t = 0; t < idx.size(); ++t) {
            std::uint32_t v = idx[t];
            if (v >= n * n) continue;
            used[v] = 1;
            const auto [x, z] = grid_of(v);
            touches |= hf.hole(x, z);
        }
        CHECK_FALSE(touches);
        // Crack test: no used surface vertex lies strictly inside an edge of another triangle
        // (a T-junction opens a gap as soon as the heights differ).
        std::size_t t_junctions = 0;
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = idx[t + e], b = idx[t + (e + 1) % 3];
                if (a >= n * n || b >= n * n) continue;
                const auto [ax, az] = grid_of(a);
                const auto [bx, bz] = grid_of(b);
                const int len = std::max(std::abs(bx - ax), std::abs(bz - az));
                if (len < 2 || (ax != bx && az != bz)) continue; // only grid-line edges can meet other cells
                for (int k = 1; k < len; ++k) {
                    const int x = ax + (bx - ax) * k / len, z = az + (bz - az) * k / len;
                    if (used[static_cast<std::size_t>(z) * n + x]) ++t_junctions;
                }
            }
        CHECK(t_junctions == 0u);
        // Coarser levels never draw more: only the quads around the holes stay fine.
        CHECK(idx.size() <= (level == 0 ? m.indices.size() : m.lods[level - 1].indices.size()));
        MESSAGE("level " << level + 1 << ": " << idx.size() / 3 << " triangles (full detail " << m.indices.size() / 3 << ")");
    }
    CHECK(m.lods[0].indices.size() * 3 < m.indices.size());
    CHECK(m.lods.back().indices.size() * 10 < m.indices.size());
    // Skirts along the chunk edge follow the fine segments beside the cave mouth: every surface
    // edge on the chunk border at x = 32 has a skirt quad below it.
    for (const auto& lod : m.lods) {
        std::size_t border = 0, skirt = 0;
        for (std::size_t t = 0; t + 2 < lod.indices.size(); t += 3) {
            int on = 0, below = 0;
            for (int k = 0; k < 3; ++k) {
                const std::uint32_t v = lod.indices[t + k];
                if (v >= n * n) {
                    below += (v - n * n) / n == 3 ? 1 : 0;
                } else {
                    on += grid_of(v).first == 32 ? 1 : 0;
                }
            }
            if (on == 2 && below == 0) ++border;
            if (below > 0) ++skirt;
        }
        CHECK(skirt == border * 2);
    }
}

TEST_CASE("terrain: surface_revision changes with edits, moves, resizes and other data (ADR-2504)") {
    auto shared = std::make_shared<Heightfield>(hills(33, 3));
    auto other = std::make_shared<Heightfield>(hills(33, 5));
    const Uuid id = Uuid::generate(), id2 = Uuid::generate();
    TerrainSystem system;
    system.add_data(id, shared);
    system.add_data(id2, other);
    Scene scene;
    CHECK(surface_revision(scene) == 0);
    const Entity t = scene.create("Terrain");
    TerrainComponent comp;
    comp.data = id;
    comp.size = {32, 8, 32};
    scene.world().add<TerrainComponent>(t, comp);
    scene.update_transforms();
    system.update(scene);
    const std::uint64_t r0 = surface_revision(scene);
    CHECK(r0 != 0);
    system.update(scene);
    CHECK(surface_revision(scene) == r0);
    shared->touch_all(); // an edit
    const std::uint64_t r1 = surface_revision(scene);
    CHECK(r1 != r0);
    scene.world().get<Transform>(t)->position = {4, 0, 0};
    scene.update_transforms();
    const std::uint64_t r2 = surface_revision(scene);
    CHECK(r2 != r1);
    scene.world().get<TerrainComponent>(t)->size.y = 16;
    const std::uint64_t r3 = surface_revision(scene);
    CHECK(r3 != r2);
    scene.world().get<TerrainComponent>(t)->data = id2;
    system.update(scene);
    CHECK(surface_revision(scene) != r3);
    scene.destroy(t);
    CHECK(surface_revision(scene) == 0);
}
