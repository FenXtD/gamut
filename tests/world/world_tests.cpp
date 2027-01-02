// SPDX-License-Identifier: Apache-2.0
// World streaming (6h, ADR-0090): descriptors, partitioning, cell streaming with hysteresis,
// async loads and cancellation, dependency gating, cell state persistence and save games.
#include "gamut/core/jobs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/world/world.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <ostream>
#include <random>
#include <thread>
#include <set>

using namespace gamut;
using namespace gamut::world;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) : path(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

Entity add_prop(Scene& s, std::string_view name, math::Vec3 pos, Entity parent = scene::kNullEntity) {
    const Entity e = s.create(name, parent);
    s.world().get<Transform>(e)->position = pos;
    scene::MeshRendererComponent mr;
    mr.primitive = "cube";
    s.world().add<scene::MeshRendererComponent>(e, mr);
    return e;
}

// A world of `n` cells along +X, each cell_size wide with one prop ("prop_i") at its center.
struct LineWorld {
    TempDir dir;
    WorldDesc desc;
    std::vector<Uuid> props;
    LineWorld(const char* name, int n, float cell = 100.0f) : dir(name) {
        desc.name = "Line";
        desc.load_radius = 60.0f;
        desc.unload_margin = 20.0f;
        for (int i = 0; i < n; ++i) {
            Scene s;
            const Entity p = add_prop(s, "prop_" + std::to_string(i), {cell * static_cast<float>(i) + cell * 0.5f, 0, 0});
            add_prop(s, "child", {0, 1, 0}, p);
            props.push_back(s.uuid(p));
            CellDesc c;
            c.id = Uuid::generate();
            c.name = "cell_" + std::to_string(i);
            c.scene = "cells/" + c.name + ".vscene";
            c.bounds.min = {cell * static_cast<float>(i), -10, -cell * 0.5f};
            c.bounds.max = {cell * static_cast<float>(i + 1), 10, cell * 0.5f};
            std::filesystem::create_directories(dir.path / "cells");
            REQUIRE(s.save_file(dir.path / c.scene).ok());
            desc.cells.push_back(std::move(c));
        }
    }
};

std::vector<StreamingSource> at(float x) { return {StreamingSource{{x, 0, 0}, 1.0f}}; }

} // namespace

TEST_CASE("world descriptor round-trips and validates") {
    register_components();
    WorldDesc w;
    w.name = "Island";
    w.load_radius = 128;
    CellDesc c;
    c.id = Uuid::generate();
    c.name = "a";
    c.scene = "worlds/a.vscene";
    c.bounds.min = {0, 0, 0};
    c.bounds.max = {64, 8, 64};
    c.load_radius = 200;
    w.cells.push_back(c);
    auto back = parse_world(world_to_json(w));
    REQUIRE(back.ok());
    CHECK(back->name == "Island");
    CHECK(back->load_radius == doctest::Approx(128));
    REQUIRE(back->cells.size() == 1);
    CHECK(back->cells[0].id == c.id);
    CHECK(back->cells[0].scene == "worlds/a.vscene");
    CHECK(back->cells[0].bounds.max.z == doctest::Approx(64));
    CHECK(back->cells[0].load_radius == doctest::Approx(200));

    WorldDesc twice = w;
    twice.cells.push_back(c);
    json::Value dup = world_to_json(twice);
    CHECK_FALSE(parse_world(dup).ok());
    json::Value bad_format = world_to_json(w);
    bad_format.set("format", "gamut.scene");
    CHECK_FALSE(parse_world(bad_format).ok());
    w.cells[0].bounds.min = {100, 0, 0};
    CHECK_FALSE(parse_world(world_to_json(w)).ok());

    TempDir dir("gamut_world_desc");
    w.cells[0].bounds.min = {0, 0, 0};
    REQUIRE(save_world_file(w, dir.path / "a.vworld").ok());
    auto loaded = load_world_file(dir.path / "a.vworld");
    REQUIRE(loaded.ok());
    CHECK(loaded->cells.size() == 1);
}

TEST_CASE("Scene::load_additive adds entities, parents into the scene and rolls back") {
    Scene s;
    const Entity anchor = s.create("anchor");
    s.create("other");
    Scene src;
    const Entity a = src.create("a");
    src.create("b", a);
    json::Value doc = src.save();
    // Re-parent root "a" under the existing anchor.
    json::Value entities = doc["entities"];
    for (json::Value& ev : entities.as_array())
        if (ev["name"].as_string_or("") == "a") ev.set("parent", s.uuid(anchor).to_string());
    doc.set("entities", std::move(entities));
    std::vector<Entity> created;
    REQUIRE(s.load_additive(doc, &created).ok());
    CHECK(created.size() == 2);
    CHECK(s.size() == 4);
    const Entity added = s.find(src.uuid(a));
    REQUIRE(added != scene::kNullEntity);
    CHECK(s.parent(added) == anchor);

    // The same document again collides on every uuid: nothing is added.
    CHECK_FALSE(s.load_additive(doc).ok());
    CHECK(s.size() == 4);
    CHECK(s.find_by_name("anchor") == anchor);
}

TEST_CASE("streamer loads near cells, unloads with hysteresis and loads nearest first") {
    register_components();
    LineWorld w("gamut_world_stream", 4);
    Scene s;
    s.create("persistent");
    WorldStreamer st(w.desc, w.dir.path);
    const auto& cells = w.desc.cells;

    st.update(s, at(50)); // inside cell 0; cell 1 starts at 100, 50 away (< 60)
    // Synchronous: both load, one activates per update.
    CHECK(st.state(cells[0].id) == CellState::Active);
    CHECK(st.state(cells[1].id) == CellState::Waiting);
    CHECK(st.state(cells[2].id) == CellState::Unloaded);
    st.update(s, at(50));
    CHECK(st.state(cells[1].id) == CellState::Active);
    CHECK(s.size() == 5);
    CHECK(s.find(w.props[0]) != scene::kNullEntity);
    CHECK(s.world().get<CellMember>(s.find(w.props[1]))->cell == cells[1].id);

    // Move to x=170: cell 0 is 70 away — beyond 60 but inside 60+20, so it stays.
    st.update(s, at(170));
    CHECK(st.state(cells[0].id) == CellState::Active);
    // x=185: 85 away — unloaded; cell 2 (15 away) loads.
    st.update(s, at(185));
    CHECK(st.state(cells[0].id) == CellState::Unloaded);
    CHECK(s.find(w.props[0]) == scene::kNullEntity);
    CHECK(st.state(cells[2].id) == CellState::Active);
    CHECK(st.stats().unloads == 1);

    // No sources: everything unloads; the persistent entity stays.
    st.update(s, {});
    CHECK(st.stats().active == 0);
    CHECK(s.size() == 1);

    // Nearest-first with one load slot: from x=290 cell 2 (dist 0, contains it) beats cell 3 (10).
    StreamerSettings one;
    one.max_loading = 1;
    Scene s2;
    WorldStreamer st2(w.desc, w.dir.path, nullptr, {}, one);
    st2.update(s2, at(290));
    CHECK(st2.state(cells[2].id) == CellState::Active);
    CHECK(st2.state(cells[3].id) == CellState::Unloaded);
    st2.update(s2, at(290));
    CHECK(st2.state(cells[3].id) == CellState::Active);
}

TEST_CASE("streamer keeps the state of unloaded cells and saves it") {
    register_components();
    LineWorld w("gamut_world_state", 2);
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    st.update(s, at(50));
    REQUIRE(st.state(w.desc.cells[0].id) == CellState::Active);
    const Entity p0 = s.find(w.props[0]);
    s.world().get<Transform>(p0)->position = {42, 7, 0};
    s.destroy(s.children(p0).front()); // the child is gone for good

    st.update(s, at(1000));
    CHECK(st.state(w.desc.cells[0].id) == CellState::Unloaded);
    st.update(s, at(50));
    REQUIRE(st.state(w.desc.cells[0].id) == CellState::Active);
    const Entity again = s.find(w.props[0]);
    REQUIRE(again != scene::kNullEntity);
    CHECK(s.world().get<Transform>(again)->position.x == doctest::Approx(42));
    CHECK(s.children(again).empty());

    // A save game carries the changed cell into a fresh session.
    const json::Value save = st.save_state(s);
    Scene fresh;
    WorldStreamer st2(w.desc, w.dir.path);
    REQUIRE(st2.load_state(save).ok());
    st2.update(fresh, at(50));
    const Entity restored = fresh.find(w.props[0]);
    REQUIRE(restored != scene::kNullEntity);
    CHECK(fresh.world().get<Transform>(restored)->position.y == doctest::Approx(7));
    CHECK(fresh.children(restored).empty());
    // Loading state into an active cell is refused.
    CHECK_FALSE(st2.load_state(save).ok());
}

TEST_CASE("streamer waits for cell dependencies and times out") {
    register_components();
    LineWorld w("gamut_world_deps", 1);
    // Give the prop a mesh asset reference the fake cache tracks.
    const Uuid mesh = Uuid::generate();
    {
        Scene s;
        REQUIRE(s.load_file(w.dir.path / w.desc.cells[0].scene).ok());
        s.world().get<scene::MeshRendererComponent>(s.find(w.props[0]))->mesh_asset = mesh;
        REQUIRE(s.save_file(w.dir.path / w.desc.cells[0].scene).ok());
    }
    std::set<Uuid> requested;
    bool resident = false;
    Dependencies deps;
    deps.request = [&](const Uuid& id) { requested.insert(id); };
    deps.ready = [&](const Uuid& id) { return id != mesh || resident; };
    Scene s;
    StreamerSettings settings;
    settings.max_wait_updates = 3;
    WorldStreamer st(w.desc, w.dir.path, nullptr, deps, settings);
    st.update(s, at(50));
    CHECK(requested.contains(mesh));
    CHECK(st.state(w.desc.cells[0].id) == CellState::Waiting);
    st.update(s, at(50));
    CHECK(st.state(w.desc.cells[0].id) == CellState::Waiting);
    resident = true;
    st.update(s, at(50));
    CHECK(st.state(w.desc.cells[0].id) == CellState::Active);
    CHECK(st.stats().dependency_timeouts == 0);

    // Never resident: activates after max_wait_updates anyway.
    resident = false;
    Scene s2;
    WorldStreamer st2(w.desc, w.dir.path, nullptr, deps, settings);
    for (int i = 0; i < 6 && st2.state(w.desc.cells[0].id) != CellState::Active; ++i) st2.update(s2, at(50));
    CHECK(st2.state(w.desc.cells[0].id) == CellState::Active);
    CHECK(st2.stats().dependency_timeouts == 1);
}

TEST_CASE("streamer reads cells on jobs and cancels loads no source wants") {
    register_components();
    LineWorld w("gamut_world_async", 3);
    jobs::JobSystem js(2);
    Scene s;
    WorldStreamer st(w.desc, w.dir.path, &js);
    // Background reads finish whenever the pool gets to them (the suite runs tests in parallel).
    auto until_active = [&](const Uuid& id) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (st.state(id) != CellState::Active && std::chrono::steady_clock::now() < deadline) {
            st.update(s, at(50));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return st.state(id) == CellState::Active;
    };
    CHECK(until_active(w.desc.cells[0].id));
    CHECK(until_active(w.desc.cells[1].id));

    // Start cell 2 loading, then leave at once: the load is cancelled or discarded.
    st.update(s, at(250));
    st.update(s, at(-5000));
    st.wait_idle();
    st.update(s, at(-5000));
    CHECK(st.state(w.desc.cells[2].id) == CellState::Unloaded);
    CHECK(st.stats().active == 0);
    CHECK(s.size() == 0);
}

TEST_CASE("streamer stays consistent under teleports, fast movement and memory pressure") {
    // Issue #5 stress case: the source jumps between areas, moves fast in random directions and
    // the memory pressure flaps while cells read on jobs. After every update a cell is either
    // wholly in the scene (Active) or not at all, nothing is duplicated, and edits survive.
    register_components();
    LineWorld w("gamut_world_stress", 8);
    jobs::JobSystem js(2);
    Scene s;
    WorldStreamer st(w.desc, w.dir.path, &js);
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> where(-200.0f, 1000.0f);
    std::uniform_real_distribution<float> speed(-300.0f, 300.0f);
    std::uniform_int_distribution<int> pick(0, 9);
    float x = 50.0f;
    bool moved = false;
    for (int i = 0; i < 600; ++i) {
        const int r = pick(rng);
        if (r == 0) x = where(rng); // teleport / area transition
        const float v = r < 5 ? speed(rng) : 0.0f;
        x += v * (1.0f / 30.0f);
        st.set_pressure(r == 9 ? 1.0f : (r == 8 ? 0.5f : 0.0f));
        const std::vector<StreamingSource> src{StreamingSource{{x, 0, 0}, 1.0f, {v, 0, 0}}};
        st.update(s, src);
        std::size_t active = 0;
        for (std::size_t c = 0; c < w.desc.cells.size(); ++c) {
            const bool is_active = st.state(w.desc.cells[c].id) == CellState::Active;
            const Entity e = s.find(w.props[c]);
            REQUIRE(is_active == (e != scene::kNullEntity));
            if (!is_active) continue;
            ++active;
            REQUIRE(s.children(e).size() == 1);
            if (c == 0 && !moved) {
                s.world().get<Transform>(e)->position.z = 33.0f;
                moved = true;
            }
        }
        REQUIRE(s.size() == 2 * active);
        CHECK(st.stats().pressure == doctest::Approx(r == 9 ? 1.0f : (r == 8 ? 0.5f : 0.0f)));
        if (i % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(st.stats().failed == 0);

    // Settle at cell 0 under full pressure: its own cell still loads and the edit came back.
    st.set_pressure(1.0f);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (st.state(w.desc.cells[0].id) != CellState::Active && std::chrono::steady_clock::now() < deadline) {
        st.update(s, at(50));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(st.state(w.desc.cells[0].id) == CellState::Active);
    if (moved) CHECK(s.world().get<Transform>(s.find(w.props[0]))->position.z == doctest::Approx(33.0f));

    // Leave the world entirely: everything unloads and no stray entities stay behind.
    st.set_pressure(0.0f);
    st.update(s, at(-5000));
    st.wait_idle();
    st.update(s, at(-5000));
    CHECK(st.stats().active == 0);
    CHECK(s.size() == 0);
}

TEST_CASE("streamer reports missing cells as failed") {
    register_components();
    LineWorld w("gamut_world_missing", 2);
    std::filesystem::remove(w.dir.path / w.desc.cells[1].scene);
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    st.update(s, at(100));
    st.update(s, at(100));
    CHECK(st.state(w.desc.cells[0].id) == CellState::Active);
    CHECK(st.state(w.desc.cells[1].id) == CellState::Failed);
    REQUIRE(st.error(w.desc.cells[1].id) != nullptr);
    CHECK(st.stats().failed == 1);
}

TEST_CASE("partition_scene splits root subtrees into grid cells") {
    register_components();
    Scene s;
    const Entity cam = s.create("camera");
    s.world().add<scene::CameraComponent>(cam, scene::CameraComponent{});
    const Entity a = add_prop(s, "a", {10, 0, 10});
    add_prop(s, "a_child", {0, 1, 0}, a);
    add_prop(s, "b", {20, 0, 30});      // same 64-cell as a
    add_prop(s, "c", {130, 0, -10});    // cell (2,-1)
    const Entity ground = add_prop(s, "ground", {0, 0, 0});
    s.world().get<Transform>(ground)->scale = {200, 1, 200}; // wider than a cell: stays persistent
    PartitionSettings ps;
    ps.cell_size = 64;
    ps.directory = "worlds/test";
    ps.name = "Test";
    auto part = partition_scene(s, ps, "worlds/test.vworld");
    REQUIRE(part.ok());
    CHECK(part->moved_entities == 4);
    REQUIRE(part->world.cells.size() == 2);
    CHECK(part->world.cells[0].name == "cell_0_0");
    CHECK(part->world.cells[1].name == "cell_2_-1");
    CHECK(part->cells[0].first == "worlds/test/cell_0_0.vscene");
    CHECK(part->cells[0].second["entities"].size() == 3);
    CHECK(part->world.load_radius == doctest::Approx(96));
    CHECK(parse_world(world_to_json(part->world)).ok());

    // The persistent scene keeps the camera and gains the WorldStreaming marker.
    Scene persistent;
    REQUIRE(persistent.load(part->persistent).ok());
    CHECK(persistent.size() == 3);
    CHECK(persistent.find_by_name("ground") != scene::kNullEntity);
    CHECK(persistent.find_by_name("camera") != scene::kNullEntity);
    const Entity marker = persistent.find_by_name("World Streaming");
    REQUIRE(marker != scene::kNullEntity);
    CHECK(persistent.world().get<WorldStreamingComponent>(marker)->world == "worlds/test.vworld");

    // Streaming the partition back reproduces the original content.
    TempDir dir("gamut_world_partition");
    for (const auto& [rel, doc] : part->cells) {
        std::filesystem::create_directories((dir.path / rel).parent_path());
        REQUIRE(fs::write_text_atomic(dir.path / rel, json::stringify(doc)).ok());
    }
    WorldStreamer st(part->world, dir.path);
    std::vector<StreamingSource> both{{{20, 0, 20}, 1.0f}, {{140, 0, -20}, 1.0f}};
    st.update(persistent, both);
    st.update(persistent, both);
    CHECK(persistent.size() == 7);
    CHECK(persistent.find_by_name("a_child") != scene::kNullEntity);

    CHECK_FALSE(partition_scene(s, {.cell_size = 0}, "w.vworld").ok());

    // Content too far out for a cell index stays persistent instead of an unreachable cell (ADR-1404).
    add_prop(s, "far", {1e30f, 0, 0});
    auto far = partition_scene(s, ps, "worlds/test.vworld");
    REQUIRE(far.ok());
    CHECK(far->moved_entities == 4);
    CHECK(far->world.cells.size() == 2);
    Scene far_persistent;
    REQUIRE(far_persistent.load(far->persistent).ok());
    CHECK(far_persistent.find_by_name("far") != scene::kNullEntity);
}

TEST_CASE("gather_sources uses streaming source entities, else the fallback") {
    register_components();
    Scene s;
    const math::Vec3 cam{1, 2, 3};
    s.update_transforms();
    auto none = gather_sources(s, &cam);
    REQUIRE(none.size() == 1);
    CHECK(none[0].position.z == doctest::Approx(3));
    const Entity e = s.create("player");
    s.world().get<Transform>(e)->position = {5, 0, 0};
    s.world().add<StreamingSourceComponent>(e, StreamingSourceComponent{.radius_scale = 2.0f});
    s.update_transforms();
    auto one = gather_sources(s, &cam);
    REQUIRE(one.size() == 1);
    CHECK(one[0].position.x == doctest::Approx(5));
    CHECK(one[0].radius_scale == doctest::Approx(2));
}

TEST_CASE("streamer prefetches the cells ahead of a moving source, after the cells it needs now (ADR-0302)") {
    register_components();
    LineWorld w("gamut_world_prefetch", 4);
    const auto& cells = w.desc.cells;
    const auto moving = [](float x, float vx) { return std::vector<StreamingSource>{StreamingSource{{x, 0, 0}, 1.0f, {vx, 0, 0}}}; };

    // Standing still at x=50: cells 0 and 1 only.
    {
        Scene s;
        WorldStreamer st(w.desc, w.dir.path);
        for (int i = 0; i < 4; ++i) st.update(s, moving(50, 0));
        CHECK(st.state(cells[2].id) == CellState::Unloaded);
        CHECK(st.stats().prefetching == 0);
    }
    // Driving +X at 100 m/s: in 2 s it would be 200 m on, capped at 2 x 60 = 120 m (x=170), so
    // cell 2 (from x=200, 30 m from there) is prefetched; cell 3 is not.
    {
        Scene s;
        StreamerSettings one;
        one.max_loading = 1;
        WorldStreamer st(w.desc, w.dir.path, nullptr, {}, one);
        st.update(s, moving(50, 100));
        CHECK(st.stats().prefetching == 1);
        CHECK(st.state(cells[0].id) == CellState::Active); // current cells first
        CHECK(st.state(cells[2].id) == CellState::Unloaded);
        for (int i = 0; i < 3; ++i) st.update(s, moving(50, 100));
        CHECK(st.state(cells[1].id) == CellState::Active);
        CHECK(st.state(cells[2].id) == CellState::Active);
        CHECK(st.state(cells[3].id) == CellState::Unloaded);
        CHECK(s.find(w.props[2]) != scene::kNullEntity);
        // Stopping: the prefetched cell is beyond radius + margin (150 m away) and unloads.
        st.update(s, moving(50, 0));
        CHECK(st.state(cells[2].id) == CellState::Unloaded);
        // Driving the other way prefetches nothing new (there is nothing behind cell 0).
        st.update(s, moving(50, -100));
        CHECK(st.state(cells[2].id) == CellState::Unloaded);
    }
    // Prefetch off.
    {
        Scene s;
        StreamerSettings off;
        off.prefetch_seconds = 0;
        WorldStreamer st(w.desc, w.dir.path, nullptr, {}, off);
        for (int i = 0; i < 4; ++i) st.update(s, moving(50, 100));
        CHECK(st.state(cells[2].id) == CellState::Unloaded);
    }
}

TEST_CASE("streamer keeps fewer cells under memory pressure but never the one a source is in (ADR-0302)") {
    register_components();
    LineWorld w("gamut_world_pressure", 4);
    const auto& cells = w.desc.cells;
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    const std::vector<StreamingSource> src{StreamingSource{{40, 0, 0}, 1.0f, {100, 0, 0}}};
    for (int i = 0; i < 4; ++i) st.update(s, src);
    CHECK(st.state(cells[0].id) == CellState::Active);
    CHECK(st.state(cells[1].id) == CellState::Active); // 60 m away: at the load radius
    CHECK(st.state(cells[2].id) == CellState::Active); // prefetched

    // Over budget: radius 30 m, no prefetch. Cell 1 (60 m > 30 + 20) and cell 2 unload, cell 0 stays.
    st.set_pressure(1.0f);
    st.update(s, src);
    CHECK(st.state(cells[0].id) == CellState::Active);
    CHECK(st.state(cells[1].id) == CellState::Unloaded);
    CHECK(st.state(cells[2].id) == CellState::Unloaded);
    CHECK(st.stats().pressure == doctest::Approx(1.0f));
    CHECK(st.stats().pressure_unloads == 2);
    CHECK(st.stats().prefetching == 0);
    CHECK(s.find(w.props[0]) != scene::kNullEntity);

    // Even a zero minimum scale keeps the source's own cell.
    StreamerSettings tight;
    tight.pressure_min_scale = 0.0f;
    Scene s2;
    WorldStreamer st2(w.desc, w.dir.path, nullptr, {}, tight);
    st2.set_pressure(1.0f);
    for (int i = 0; i < 3; ++i) st2.update(s2, src);
    CHECK(st2.state(cells[0].id) == CellState::Active);
    CHECK(st2.stats().active == 1);

    // Pressure gone: the cells come back, with the state they had.
    st.set_pressure(0.0f);
    for (int i = 0; i < 4; ++i) st.update(s, src);
    CHECK(st.state(cells[1].id) == CellState::Active);
    CHECK(st.state(cells[2].id) == CellState::Active);
    // Out-of-range and non-finite pressure is clamped.
    st.set_pressure(7.0f);
    CHECK(st.pressure() == doctest::Approx(1.0f));
    st.set_pressure(std::numeric_limits<float>::quiet_NaN());
    CHECK(st.pressure() == 0.0f);
}

TEST_CASE("residency_pressure rises over the last 15 percent of the budget (ADR-0302)") {
    CHECK(residency_pressure(900, 0, true) == 0.0f); // no budget
    CHECK(residency_pressure(80, 100, false) == 0.0f);
    CHECK(residency_pressure(85, 100, false) == doctest::Approx(0.0f));
    CHECK(residency_pressure(925, 1000, false) == doctest::Approx(0.5f));
    CHECK(residency_pressure(100, 100, false) == doctest::Approx(1.0f));
    CHECK(residency_pressure(10, 100, true) == 1.0f); // in-use assets held it over budget
}

TEST_CASE("gather_sources estimates source velocity between calls (ADR-0302)") {
    register_components();
    Scene s;
    const Entity e = s.create("player");
    s.world().add<StreamingSourceComponent>(e, StreamingSourceComponent{});
    s.update_transforms();
    auto first = gather_sources(s, nullptr, 0.5f);
    REQUIRE(first.size() == 1);
    CHECK(first[0].velocity.x == 0.0f); // nothing to compare with yet
    s.world().get<Transform>(e)->position = {10, 0, -5};
    s.update_transforms();
    auto second = gather_sources(s, nullptr, 0.5f);
    REQUIRE(second.size() == 1);
    CHECK(second[0].velocity.x == doctest::Approx(20.0f));
    CHECK(second[0].velocity.z == doctest::Approx(-10.0f));
    // Without dt there is no estimate; the fallback takes the velocity it is given.
    CHECK(gather_sources(s)[0].velocity.x == 0.0f);
    s.world().get<StreamingSourceComponent>(e)->enabled = false;
    const math::Vec3 cam{0, 0, 0}, vel{3, 0, 0};
    auto fb = gather_sources(s, &cam, 0.5f, &vel);
    REQUIRE(fb.size() == 1);
    CHECK(fb[0].velocity.x == doctest::Approx(3.0f));
}

TEST_CASE("streamer unloads cells that leave in the same update in the world's cell order") {
    register_components();
    LineWorld w("gamut_world_unload_order", 8, 10.0f);
    w.desc.load_radius = 200.0f;
    w.desc.unload_margin = 0.0f;
    std::reverse(w.desc.cells.begin(), w.desc.cells.end()); // world order differs from layout and ids
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    for (int i = 0; i < 10; ++i) st.update(s, at(40));
    REQUIRE(st.stats().active == 8);
    const std::size_t before = st.events().size();
    st.update(s, {}); // all eight unload at once
    std::vector<std::string> order;
    for (std::size_t i = before; i < st.events().size(); ++i) {
        const CellEvent& e = st.events()[i];
        CHECK_FALSE(e.loaded);
        for (const CellDesc& c : w.desc.cells)
            if (c.id == e.cell) order.push_back(c.name);
    }
    REQUIRE(order.size() == 8);
    for (std::size_t i = 0; i < order.size(); ++i) CHECK(order[i] == w.desc.cells[i].name);
}

TEST_CASE("data layers gate cells, round-trip and validate (ADR-0713)") {
    register_components();
    LineWorld w("gamut_world_layers", 3);
    w.desc.layers = {{"night", false}, {"event", true}};
    w.desc.cells[1].layers = {"night"};
    w.desc.cells[2].layers = {"night", "event"};

    // Descriptor round-trip keeps layers and their initial states.
    auto parsed = parse_world(world_to_json(w.desc));
    REQUIRE(parsed.ok());
    REQUIRE(parsed->layers.size() == 2);
    CHECK(parsed->layers[0].name == "night");
    CHECK_FALSE(parsed->layers[0].enabled);
    CHECK(parsed->cells[2].layers == std::vector<std::string>{"night", "event"});
    CHECK(parsed->cells[0].layers.empty());
    // Undeclared, duplicate and malformed layers are refused.
    json::Value doc = world_to_json(w.desc);
    {
        WorldDesc bad = w.desc;
        bad.cells[0].layers = {"day"};
        CHECK_FALSE(parse_world(world_to_json(bad)).ok());
        bad = w.desc;
        bad.layers.push_back({"night", true});
        CHECK_FALSE(parse_world(world_to_json(bad)).ok());
        json::Value v = doc;
        v.set("layers", "night");
        CHECK_FALSE(parse_world(v).ok());
    }

    // Standing between all three cells (x=150 is in cell 1, 50 from cells 0 and 2).
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    const auto& c = w.desc.cells;
    CHECK(st.layer_enabled("night") == std::optional<bool>(false));
    CHECK_FALSE(st.layer_enabled("day").has_value());
    CHECK_FALSE(st.set_layer("day", true));
    for (int i = 0; i < 4; ++i) st.update(s, at(150));
    CHECK(st.state(c[0].id) == CellState::Active);
    CHECK(st.state(c[1].id) == CellState::Unloaded); // even though the source stands in it
    CHECK(st.state(c[2].id) == CellState::Unloaded);

    REQUIRE(st.set_layer("night", true));
    for (int i = 0; i < 4; ++i) st.update(s, at(150));
    CHECK(st.state(c[1].id) == CellState::Active);
    CHECK(st.state(c[2].id) == CellState::Active); // night and event both on

    // Change cell 1, then turn "event" off: only cell 2 needs it.
    s.world().get<Transform>(s.find(w.props[1]))->position.y = 9;
    REQUIRE(st.set_layer("event", false));
    st.update(s, at(150));
    CHECK(st.state(c[1].id) == CellState::Active);
    CHECK(st.state(c[2].id) == CellState::Unloaded);
    CHECK(s.find(w.props[2]) == scene::kNullEntity);
    // "night" off unloads cell 1 at once and keeps its state for the next time it loads.
    REQUIRE(st.set_layer("night", false));
    st.update(s, at(150));
    CHECK(st.state(c[1].id) == CellState::Unloaded);
    REQUIRE(st.set_layer("night", true));
    for (int i = 0; i < 2; ++i) st.update(s, at(150));
    REQUIRE(st.state(c[1].id) == CellState::Active);
    CHECK(s.world().get<Transform>(s.find(w.props[1]))->position.y == doctest::Approx(9));

    // A save carries the layer states into a fresh session.
    const json::Value save = st.save_state(s);
    Scene fresh;
    WorldStreamer st2(w.desc, w.dir.path);
    REQUIRE(st2.load_state(save).ok());
    CHECK(st2.layer_enabled("night") == std::optional<bool>(true));
    CHECK(st2.layer_enabled("event") == std::optional<bool>(false));
    for (int i = 0; i < 4; ++i) st2.update(fresh, at(150));
    CHECK(st2.state(c[1].id) == CellState::Active);
    CHECK(st2.state(c[2].id) == CellState::Unloaded);
}

TEST_CASE("pinned cells load first and stay without sources or under pressure (ADR-0713)") {
    register_components();
    LineWorld w("gamut_world_pins", 4);
    w.desc.layers = {{"night", true}};
    w.desc.cells[3].layers = {"night"};
    const auto& c = w.desc.cells;
    StreamerSettings one;
    one.max_loading = 1;
    Scene s;
    WorldStreamer st(w.desc, w.dir.path, nullptr, {}, one);
    CHECK_FALSE(st.pin(Uuid::generate()));
    REQUIRE(st.pin(c[3].id));
    CHECK(st.pinned(c[3].id));

    // With one load slot, the pinned far cell loads before the cell the source stands in.
    st.update(s, at(50));
    CHECK(st.state(c[3].id) == CellState::Active);
    CHECK(st.state(c[0].id) == CellState::Unloaded);
    st.update(s, at(50));
    CHECK(st.state(c[0].id) == CellState::Active);

    // No sources and full pressure: only the pinned cell stays.
    st.set_pressure(1.0f);
    st.update(s, {});
    CHECK(st.state(c[0].id) == CellState::Unloaded);
    CHECK(st.state(c[3].id) == CellState::Active);
    st.set_pressure(0.0f);

    // A disabled layer beats the pin; the pin comes back with the layer.
    REQUIRE(st.set_layer("night", false));
    st.update(s, {});
    CHECK(st.state(c[3].id) == CellState::Unloaded);
    CHECK(st.pinned(c[3].id));
    REQUIRE(st.set_layer("night", true));
    st.update(s, {});
    CHECK(st.state(c[3].id) == CellState::Active);

    // Pins are saved; loading a save replaces the current pins.
    REQUIRE(st.pin(c[1].id));
    const json::Value save = st.save_state(s);
    Scene fresh;
    WorldStreamer st2(w.desc, w.dir.path);
    REQUIRE(st2.pin(c[0].id));
    REQUIRE(st2.load_state(save).ok());
    CHECK_FALSE(st2.pinned(c[0].id));
    CHECK(st2.pinned(c[1].id));
    CHECK(st2.pinned(c[3].id));
    for (int i = 0; i < 3; ++i) st2.update(fresh, {});
    CHECK(st2.state(c[1].id) == CellState::Active);
    CHECK(st2.state(c[3].id) == CellState::Active);
    CHECK(st2.state(c[0].id) == CellState::Unloaded);

    // Unpin: the cell unloads at the next update with no source near it.
    REQUIRE(st2.pin(c[1].id, false));
    st2.update(fresh, {});
    CHECK(st2.state(c[1].id) == CellState::Unloaded);
}

TEST_CASE("networked worlds: skipped components, existing entities and foreign children (ADR-0714)") {
    register_components();
    LineWorld w("gamut_world_net", 2);
    // Cell 0 gets a "networked" crate (marked by a component the test names) with a child.
    {
        Scene cs;
        REQUIRE(cs.load_file(w.dir.path / w.desc.cells[0].scene).ok());
        const Entity crate = add_prop(cs, "crate", {20, 0, 0});
        cs.world().add<StreamingSourceComponent>(crate); // stands in for NetworkIdentity
        add_prop(cs, "lid", {0, 1, 0}, crate);
        REQUIRE(cs.save_file(w.dir.path / w.desc.cells[0].scene).ok());
    }
    const auto& c = w.desc.cells;

    // Client-like: the marked subtree is left out, the rest of the cell loads.
    StreamerSettings client;
    client.skip_components = {"StreamingSource"};
    Scene s;
    WorldStreamer st(w.desc, w.dir.path, nullptr, {}, client);
    st.update(s, at(50));
    REQUIRE(st.state(c[0].id) == CellState::Active);
    CHECK(s.find(w.props[0]) != scene::kNullEntity);
    CHECK(s.find_by_name("crate").is_null());
    CHECK(s.find_by_name("lid").is_null());
    CHECK(st.stats().skipped_entities == 2);
    CHECK(st.cell_entities(c[0].id) == 2); // prop_0 and its child

    // A foreign entity (built by the network, spawned by a script) parented under a cell entity
    // survives the unload, keeps its world position and is not saved into the cell.
    const Entity foreign = s.create("projectile", s.find(w.props[0]));
    s.world().get<Transform>(foreign)->position = {0, 3, 0};
    s.update_transforms();
    const math::Vec3 at_world = s.world_matrix(foreign).transform_point({});
    st.update(s, at(1000));
    REQUIRE(st.state(c[0].id) == CellState::Unloaded);
    REQUIRE(s.world().alive(foreign));
    CHECK(s.parent(foreign).is_null());
    s.update_transforms();
    CHECK(math::length(s.world_matrix(foreign).transform_point({}) - at_world) < 1e-4f);
    CHECK(st.stats().detached_entities == 1);
    st.update(s, at(50));
    REQUIRE(st.state(c[0].id) == CellState::Active);
    std::size_t projectiles = 0;
    s.world().each<scene::Name>([&](const scene::Name& n) { projectiles += n.value == "projectile" ? 1u : 0u; });
    CHECK(projectiles == 1);

    // Without skip_existing an entity already in the scene fails the cell, as before.
    Scene strict_scene;
    WorldStreamer strict(w.desc, w.dir.path);
    strict_scene.create("prop_1 copy", scene::kNullEntity, w.props[1]);
    for (int i = 0; i < 3; ++i) strict.update(strict_scene, at(150));
    CHECK(strict.state(c[1].id) == CellState::Failed);
    // With it, the existing entity (and its subtree in the cell) is kept and the cell loads.
    StreamerSettings keep;
    keep.skip_existing = true;
    Scene s2;
    const Entity pre = s2.create("prop_1 from network", scene::kNullEntity, w.props[1]);
    WorldStreamer st2(w.desc, w.dir.path, nullptr, {}, keep);
    for (int i = 0; i < 3; ++i) st2.update(s2, at(150));
    CHECK(st2.state(c[1].id) == CellState::Active);
    CHECK(s2.find(w.props[1]) == pre);
    CHECK(s2.world().get<scene::Name>(pre)->value == "prop_1 from network");
    CHECK(s2.children(pre).empty()); // the cell's child of prop_1 was left out with it
    CHECK(st2.stats().skipped_entities == 2);
    // Unloading does not destroy the entity the cell did not create.
    st2.update(s2, at(5000));
    CHECK(s2.world().alive(pre));
}

// --- HLOD proxies (ADR-2452) and the streaming soak test (issue #5) ---------------------------

namespace {

// Gives every cell of `w` a one-entity proxy scene ("hlod/cell_i.vscene"); returns the proxy uuids.
std::vector<Uuid> add_proxies(LineWorld& w) {
    std::vector<Uuid> ids;
    std::filesystem::create_directories(w.dir.path / "hlod");
    for (CellDesc& c : w.desc.cells) {
        Scene p;
        const Entity e = add_prop(p, "proxy_" + c.name, c.bounds.center());
        ids.push_back(p.uuid(e));
        c.hlod = "hlod/" + c.name + ".vscene";
        REQUIRE(p.save_file(w.dir.path / c.hlod).ok());
    }
    return ids;
}

// After every update: a proxy is in the scene exactly when the streamer says it is shown, never
// together with its cell, and only within the HLOD radius of the source.
void check_proxies(const WorldStreamer& st, const Scene& s, const LineWorld& w, const std::vector<Uuid>& proxies, float x) {
    for (std::size_t c = 0; c < w.desc.cells.size(); ++c) {
        const CellDesc& d = w.desc.cells[c];
        const bool shown = st.hlod_shown(d.id);
        REQUIRE(shown == !s.find(proxies[c]).is_null());
        if (shown) {
            REQUIRE(st.state(d.id) != CellState::Active);
            const float dx = std::max({d.bounds.min.x - x, 0.0f, x - d.bounds.max.x});
            REQUIRE(dx <= hlod_radius(st.world(), d) + 1e-3f);
        }
    }
}

} // namespace

TEST_CASE("world descriptor keeps HLOD proxies and radii") {
    register_components();
    WorldDesc w;
    w.hlod_radius = 500;
    CellDesc c;
    c.id = Uuid::generate();
    c.name = "a";
    c.scene = "worlds/a.vscene";
    c.bounds.min = {0, 0, 0};
    c.bounds.max = {64, 8, 64};
    c.hlod = "worlds/a_hlod.vscene";
    c.hlod_radius = 300;
    w.cells.push_back(c);
    auto back = parse_world(world_to_json(w));
    REQUIRE(back.ok());
    CHECK(back->hlod_radius == doctest::Approx(500));
    CHECK(back->cells[0].hlod == "worlds/a_hlod.vscene");
    CHECK(hlod_radius(*back, back->cells[0]) == doctest::Approx(300));
    back->cells[0].hlod_radius = 0;
    CHECK(hlod_radius(*back, back->cells[0]) == doctest::Approx(500));
    back->hlod_radius = 0;
    CHECK(hlod_radius(*back, back->cells[0]) == doctest::Approx(4 * back->load_radius));
    // Descriptors without proxies do not mention them.
    WorldDesc plain = w;
    plain.hlod_radius = 0;
    plain.cells[0].hlod.clear();
    plain.cells[0].hlod_radius = 0;
    const json::Value pj = world_to_json(plain);
    CHECK(pj.find("hlod_radius") == nullptr);
    CHECK(pj["cells"][0].find("hlod") == nullptr);

    WorldDesc outside = w;
    outside.cells[0].hlod = "../outside.vscene";
    json::Value escape = world_to_json(outside);
    CHECK_FALSE(parse_world(escape).ok());
    json::Value negative = world_to_json(w);
    negative.set("hlod_radius", -1.0);
    CHECK_FALSE(parse_world(negative).ok());
}

TEST_CASE("HLOD proxies stand in for cells that are not loaded") {
    register_components();
    LineWorld w("gamut_world_hlod", 5);
    const std::vector<Uuid> proxies = add_proxies(w);
    w.desc.hlod_radius = 250;
    Scene s;
    WorldStreamer st(w.desc, w.dir.path);
    auto settle = [&](float x) {
        for (int i = 0; i < 8; ++i) {
            st.update(s, at(x));
            check_proxies(st, s, w, proxies, x);
        }
    };
    settle(50);
    // Cells 0 and 1 are within the load radius (60); 2 and 3 are within 250 and show proxies;
    // cell 4 starts 350 away and shows nothing.
    CHECK(st.state(w.desc.cells[0].id) == CellState::Active);
    CHECK(st.state(w.desc.cells[1].id) == CellState::Active);
    CHECK_FALSE(st.hlod_shown(w.desc.cells[0].id));
    CHECK(st.hlod_shown(w.desc.cells[2].id));
    CHECK(st.hlod_shown(w.desc.cells[3].id));
    CHECK_FALSE(st.hlod_shown(w.desc.cells[4].id));
    CHECK(st.stats().hlod_proxies == 2);
    CHECK(st.stats().hlod_entities == 2);
    // Proxy entities are not cell members and carry the proxy marker.
    const Entity p2 = s.find(proxies[2]);
    CHECK(s.world().get<CellMember>(p2) == nullptr);
    REQUIRE(s.world().get<HlodProxy>(p2) != nullptr);
    CHECK(s.world().get<HlodProxy>(p2)->cell == w.desc.cells[2].id);

    // Walking on swaps proxies for cells in the update the cell activates, and back on unload.
    for (float x = 50; x <= 450; x += 10) settle(x);
    CHECK(st.state(w.desc.cells[4].id) == CellState::Active);
    CHECK_FALSE(st.hlod_shown(w.desc.cells[4].id));
    CHECK(st.hlod_shown(w.desc.cells[1].id));
    CHECK_FALSE(st.hlod_shown(w.desc.cells[0].id)); // 450 - 100 = 350 > 250
    CHECK(st.stats().hlod_shows >= 4);

    // A disabled data layer hides its cell's proxy too.
    WorldDesc layered = w.desc;
    layered.layers.push_back(DataLayerDesc{"night", false});
    layered.cells[2].layers = {"night"};
    Scene s2;
    WorldStreamer st2(layered, w.dir.path);
    st2.update(s2, at(50));
    CHECK_FALSE(st2.hlod_shown(layered.cells[2].id));
    CHECK(st2.hlod_shown(layered.cells[3].id));
    st2.set_layer("night", true);
    st2.update(s2, at(50));
    CHECK(st2.hlod_shown(layered.cells[2].id));

    // Turning proxies off (dedicated servers) shows none; unload_all removes them.
    StreamerSettings off;
    off.hlod = false;
    Scene s3;
    WorldStreamer st3(w.desc, w.dir.path, nullptr, {}, off);
    st3.update(s3, at(50));
    CHECK(st3.stats().hlod_proxies == 0);
    st.unload_all(s);
    CHECK(st.stats().hlod_proxies == 0);
    CHECK(s.size() == 0);
}

TEST_CASE("HLOD proxies wait for their assets and a broken proxy leaves its cell streaming") {
    register_components();
    LineWorld w("gamut_world_hlod_deps", 3);
    add_proxies(w);
    // Proxy 2 references a model asset that is not ready yet; proxy 1's file is missing.
    const Uuid model = Uuid::generate();
    {
        Scene p;
        const Entity e = p.create("proxy");
        scene::MeshRendererComponent mr;
        mr.mesh_asset = model;
        p.world().add<scene::MeshRendererComponent>(e, mr);
        REQUIRE(p.save_file(w.dir.path / w.desc.cells[2].hlod).ok());
    }
    w.desc.cells[1].hlod = "hlod/missing.vscene";
    w.desc.hlod_radius = 1000;
    bool ready = false;
    std::set<Uuid> requested;
    Dependencies deps;
    deps.request = [&](const Uuid& id) { requested.insert(id); };
    deps.ready = [&](const Uuid& id) { return id != model || ready; };
    Scene s;
    WorldStreamer st(w.desc, w.dir.path, nullptr, deps);
    st.update(s, at(-200)); // only proxies in range (default radius 240)
    CHECK(requested.count(model) == 1);
    CHECK_FALSE(st.hlod_shown(w.desc.cells[2].id));
    CHECK(st.hlod_shown(w.desc.cells[0].id));
    CHECK(st.stats().hlod_failed == 1);
    ready = true;
    st.update(s, at(-200));
    CHECK(st.hlod_shown(w.desc.cells[2].id));
    // The cell with the broken proxy still streams normally.
    for (int i = 0; i < 4; ++i) st.update(s, at(150));
    CHECK(st.state(w.desc.cells[1].id) == CellState::Active);
}

TEST_CASE("streaming soak keeps memory bounded over a long run") {
    // Issue #5 soak: a 12 x 12 grid with proxies, read on jobs, a source that wanders, sprints and
    // teleports for thousands of updates under flapping memory pressure. After every update the
    // resident set is bounded by distance (cells, proxies and entities), the counters agree, and
    // a second tour over the same ground holds no more saved state than the first.
    register_components();
    constexpr int kSide = 12;
    constexpr float kCell = 50.0f;
    TempDir dir("gamut_world_soak");
    WorldDesc desc;
    desc.load_radius = 60.0f;
    desc.unload_margin = 20.0f;
    desc.hlod_radius = 150.0f;
    std::filesystem::create_directories(dir.path / "cells");
    std::vector<Uuid> roots;
    for (int z = 0; z < kSide; ++z)
        for (int x = 0; x < kSide; ++x) {
            CellDesc c;
            c.id = Uuid::generate();
            c.name = "cell_" + std::to_string(x) + "_" + std::to_string(z);
            c.scene = "cells/" + c.name + ".vscene";
            c.hlod = "cells/" + c.name + ".hlod.vscene";
            c.bounds.min = {kCell * static_cast<float>(x), -10, kCell * static_cast<float>(z)};
            c.bounds.max = {kCell * static_cast<float>(x + 1), 10, kCell * static_cast<float>(z + 1)};
            Scene s;
            const Entity p = add_prop(s, "house", c.bounds.center());
            add_prop(s, "roof", {0, 2, 0}, p);
            add_prop(s, "door", {0, 0, 1}, p);
            roots.push_back(s.uuid(p));
            REQUIRE(s.save_file(dir.path / c.scene).ok());
            Scene h;
            add_prop(h, "proxy", c.bounds.center());
            REQUIRE(h.save_file(dir.path / c.hlod).ok());
            desc.cells.push_back(std::move(c));
        }
    jobs::JobSystem js(2);
    Scene s;
    WorldStreamer st(desc, dir.path, &js);
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> where(-100.0f, kSide * kCell + 100.0f);
    std::uniform_real_distribution<float> turn(-0.6f, 0.6f);
    std::uniform_int_distribution<int> pick(0, 99);
    // A cell can be active only while some source is within its load radius plus the margin, or
    // its prefetch look-ahead (capped at twice the load radius) is.
    const float active_reach = 3.0f * desc.load_radius + desc.unload_margin;
    std::size_t peak_active = 0, peak_entities = 0, peak_proxies = 0;
    std::size_t first_tour_state = 0;
    auto tour = [&](int updates, std::uint32_t seed) {
        rng.seed(seed);
        math::Vec3 pos{300, 0, 300};
        float heading = 0.0f;
        for (int i = 0; i < updates; ++i) {
            const int r = pick(rng);
            if (r == 0) pos = {where(rng), 0, where(rng)}; // area transition
            heading += turn(rng);
            const float speed = r < 10 ? 120.0f : 8.0f; // sprints (vehicles) and walking
            const math::Vec3 vel{std::cos(heading) * speed, 0, std::sin(heading) * speed};
            pos = pos + vel * (1.0f / 30.0f);
            pos.x = std::clamp(pos.x, -100.0f, kSide * kCell + 100.0f);
            pos.z = std::clamp(pos.z, -100.0f, kSide * kCell + 100.0f);
            st.set_pressure(r >= 95 ? 1.0f : (r >= 90 ? 0.5f : 0.0f));
            const std::vector<StreamingSource> src{StreamingSource{pos, 1.0f, vel}};
            st.update(s, src);
            const StreamerStats stats = st.stats();
            std::size_t active = 0, proxies = 0;
            for (std::size_t c = 0; c < desc.cells.size(); ++c) {
                const CellDesc& d = desc.cells[c];
                const float dx = std::max({d.bounds.min.x - pos.x, 0.0f, pos.x - d.bounds.max.x});
                const float dz = std::max({d.bounds.min.z - pos.z, 0.0f, pos.z - d.bounds.max.z});
                const float dist = std::sqrt(dx * dx + dz * dz);
                const bool is_active = st.state(d.id) == CellState::Active;
                REQUIRE(is_active == !s.find(roots[c]).is_null());
                if (is_active) {
                    ++active;
                    REQUIRE(dist <= active_reach + 1e-3f);
                }
                if (st.hlod_shown(d.id)) {
                    ++proxies;
                    REQUIRE_FALSE(is_active);
                    REQUIRE(dist <= desc.hlod_radius + 1e-3f);
                }
            }
            REQUIRE(stats.active == active);
            REQUIRE(stats.hlod_proxies == proxies);
            REQUIRE(stats.loads - stats.unloads == active);
            REQUIRE(stats.active_entities == 3 * active);
            REQUIRE(s.size() == 3 * active + proxies); // nothing leaks into the scene
            REQUIRE(st.events().size() <= kMaxCellEvents);
            peak_active = std::max(peak_active, active);
            peak_entities = std::max<std::size_t>(peak_entities, s.size());
            peak_proxies = std::max(peak_proxies, proxies);
        }
    };
    // Visit every cell once so each has saved state; afterwards the state may change but not grow.
    for (int z = 0; z < kSide; ++z)
        for (int x = 0; x < kSide; ++x) {
            const math::Vec3 c = desc.cells[static_cast<std::size_t>(z * kSide + x)].bounds.center();
            const std::vector<StreamingSource> here{StreamingSource{c, 1.0f}};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (st.state(desc.cells[static_cast<std::size_t>(z * kSide + x)].id) != CellState::Active &&
                   std::chrono::steady_clock::now() < deadline)
                st.update(s, here);
        }
    st.update(s, at(-5000));
    st.wait_idle();
    st.update(s, at(-5000));
    const std::size_t visited_state = json::stringify(st.save_state(s)).size();
    tour(3000, 11);
    st.set_pressure(0.0f);
    st.update(s, at(-5000));
    st.wait_idle();
    st.update(s, at(-5000));
    first_tour_state = json::stringify(st.save_state(s)).size();
    CHECK(first_tour_state == visited_state);
    tour(3000, 12); // a different path: the saved state still does not grow
    st.update(s, at(-5000));
    st.wait_idle();
    st.update(s, at(-5000));
    CHECK(json::stringify(st.save_state(s)).size() == first_tour_state);
    CHECK(s.size() == 0);
    CHECK(st.stats().active == 0);
    CHECK(st.stats().hlod_proxies == 0);
    CHECK(st.stats().failed == 0);
    // The bounds the run actually reached are far below the world's size.
    const float reach_cells = (active_reach / kCell) * 2.0f + 2.0f;
    CHECK(peak_active <= static_cast<std::size_t>(reach_cells * reach_cells));
    CHECK(peak_active < desc.cells.size() / 2);
    CHECK(peak_proxies < desc.cells.size() / 2);
    MESSAGE("soak peaks: " << peak_active << " cells, " << peak_proxies << " proxies, " << peak_entities << " entities; "
                           << st.stats().loads << " loads, " << st.stats().hlod_shows << " proxy shows");
}

TEST_CASE("world_extent is the union of the cell bounds (ADR-2706)") {
    WorldDesc w;
    CHECK_FALSE(world_extent(w).valid());
    CellDesc a, b;
    a.bounds.min = {-50, -5, 0}, a.bounds.max = {0, 5, 50};
    b.bounds.min = {100, -20, -30}, b.bounds.max = {150, 2, 10};
    w.cells = {a, b};
    const math::Aabb box = world_extent(w);
    REQUIRE(box.valid());
    CHECK(box.min.x == -50);
    CHECK(box.min.y == -20);
    CHECK(box.min.z == -30);
    CHECK(box.max.x == 150);
    CHECK(box.max.y == 5);
    CHECK(box.max.z == 50);
}
