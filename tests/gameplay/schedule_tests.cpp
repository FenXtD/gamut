// SPDX-License-Identifier: Apache-2.0
// Simulation schedule (ADR-0165): system ordering constraints, cycle reporting, per-system
// intervals with exact accumulated time, and simulation LOD tiers with hysteresis, staggering and
// conserved per-entity time.
#include "gamut/core/jobs.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

using namespace gamut;
using namespace gamut::gameplay;
using scene::Scene;

namespace {

constexpr float kDt = 1.0f / 60.0f;

scene::Entity at(Scene& s, math::Vec3 p, bool lod = true) {
    const scene::Entity e = s.create("Agent");
    s.world().get<scene::Transform>(e)->position = p;
    if (lod) s.world().add<SimulationLodComponent>(e);
    return e;
}

scene::Entity source(Scene& s, math::Vec3 p) {
    const scene::Entity e = s.create("Source");
    s.world().get<scene::Transform>(e)->position = p;
    s.world().add<SimulationLodSource>(e);
    return e;
}

} // namespace

TEST_CASE("schedule: registration order by default, after/before reorder within a phase") {
    Simulation sim;
    std::vector<std::string> ran;
    const auto rec = [&](std::string n) { return [&ran, n](Scene&, const FrameTime&) { ran.push_back(n); }; };
    sim.add_system("a", Phase::Update, rec("a"));
    sim.add_system("b", Phase::Update, rec("b"));
    sim.add_system("c", Phase::Update, rec("c"), {.after = {}, .before = {"a"}});
    sim.add_system("d", Phase::Update, rec("d"), {.after = {"b"}, .before = {}});
    sim.add_system("p", Phase::PreUpdate, rec("p"), {.after = {"a"}, .before = {}}); // other phase: ignored
    Scene s;
    sim.tick(s, kDt);
    CHECK(ran == std::vector<std::string>{"p", "c", "a", "b", "d"});
    CHECK(sim.schedule(Phase::Update) == std::vector<std::string>{"c", "a", "b", "d"});
    REQUIRE(sim.schedule_diagnostics().size() == 1);
    CHECK(sim.schedule_diagnostics()[0].find("'p': after 'a'") != std::string::npos);

    // Existing two-argument registrations keep their order; adding a system rebuilds the order.
    sim.add_system("e", Phase::Update, rec("e"), {.after = {}, .before = {"b"}});
    CHECK(sim.schedule(Phase::Update) == std::vector<std::string>{"c", "a", "e", "b", "d"});
}

TEST_CASE("schedule: a cycle keeps registration order and is reported") {
    Simulation sim;
    std::vector<std::string> ran;
    const auto rec = [&](std::string n) { return [&ran, n](Scene&, const FrameTime&) { ran.push_back(n); }; };
    sim.add_system("x", Phase::Update, rec("x"), {.after = {"y"}, .before = {}});
    sim.add_system("y", Phase::Update, rec("y"), {.after = {"x"}, .before = {}});
    sim.add_system("z", Phase::Update, rec("z"));
    Scene s;
    sim.tick(s, kDt);
    CHECK(ran == std::vector<std::string>{"z", "x", "y"});
    REQUIRE(sim.schedule_diagnostics().size() == 1);
    CHECK(sim.schedule_diagnostics()[0].find("cycle among: x, y") != std::string::npos);
}

TEST_CASE("schedule: interval systems run every Nth pass with the summed delta") {
    Simulation sim;
    int runs_a = 0, runs_b = 0;
    double time_a = 0, time_b = 0;
    sim.add_system("every3", Phase::Update, [&](Scene&, const FrameTime& t) { ++runs_a; time_a += t.dt; },
                   {.after = {}, .before = {}, .interval = 3, .offset = 0});
    sim.add_system("every3b", Phase::Update, [&](Scene&, const FrameTime& t) { ++runs_b; time_b += t.dt; },
                   {.after = {}, .before = {}, .interval = 3, .offset = 1});
    int fixed = 0;
    sim.add_system("fixed2", Phase::FixedUpdate, [&](Scene&, const FrameTime&) { ++fixed; },
                   {.after = {}, .before = {}, .interval = 2, .offset = 0});
    Scene s;
    for (int i = 0; i < 30; ++i) sim.tick(s, kDt);
    CHECK(runs_a == 10);
    CHECK(runs_b == 10);
    // Offsets stagger: "every3" runs on passes 0,3,..,27 and its last run covers 1 pass; "every3b"
    // on passes 2,5,..,29 so all 30 frames are accounted for.
    CHECK(time_a == doctest::Approx(28 * kDt).epsilon(1e-4));
    CHECK(time_b == doctest::Approx(30 * kDt).epsilon(1e-4));
    CHECK(fixed == static_cast<int>((sim.fixed_steps() + 1) / 2));
    CHECK(sim.find("every3")->runs == 10);
    CHECK(sim.find("every3")->passes == 30);

    // Disabled systems do not count passes; reset clears scheduler state.
    sim.find("every3")->enabled = false;
    sim.tick(s, kDt);
    CHECK(sim.find("every3")->passes == 30);
    sim.reset();
    CHECK(sim.find("every3b")->runs == 0);
    CHECK(sim.find("every3b")->pending_dt == 0);
}

TEST_CASE("simulation lod: tiers by distance with hysteresis") {
    SimulationLodSettings s; // 30 / 80 / 200, hysteresis 0.1
    CHECK(simulation_lod_tier(s, 10, 0, false) == 0);
    CHECK(simulation_lod_tier(s, 50, 0, false) == 1);
    CHECK(simulation_lod_tier(s, 150, 0, false) == 2);
    CHECK(simulation_lod_tier(s, 500, 0, false) == 3);
    CHECK(simulation_lod_tier(s, INFINITY, 0, false) == 3);
    // Placed at tier 0, it stays until 33 m; then back only below 27 m.
    CHECK(simulation_lod_tier(s, 32, 0, true) == 0);
    CHECK(simulation_lod_tier(s, 34, 0, true) == 1);
    CHECK(simulation_lod_tier(s, 28, 1, true) == 1);
    CHECK(simulation_lod_tier(s, 26, 1, true) == 0);
    // Large jumps cross several tiers at once.
    CHECK(simulation_lod_tier(s, 1000, 0, true) == 3);
    CHECK(simulation_lod_tier(s, 1, 3, true) == 0);
}

TEST_CASE("simulation lod: due frames are staggered and per-entity time is conserved") {
    register_components();
    Scene s;
    Simulation sim;
    add_builtin_systems(sim);
    source(s, {0, 0, 0});
    std::vector<scene::Entity> near, far;
    for (int i = 0; i < 64; ++i) near.push_back(at(s, {static_cast<float>(i % 8), 0, 5}));
    for (int i = 0; i < 64; ++i) far.push_back(at(s, {500.0f + static_cast<float>(i), 0, 0}));
    const scene::Entity plain = at(s, {600, 0, 0}, false);

    // A LOD-aware system that integrates time per entity.
    std::vector<int> due_per_frame;
    std::vector<double> total(256, 0.0);
    sim.add_system("test.integrate", Phase::Update, [&](Scene& sc, const FrameTime& t) {
        int due = 0;
        sc.world().each<SimulationLodComponent>([&](scene::Entity e, SimulationLodComponent&) {
            const LodTick lt = simulation_lod_tick(sc, e, t.dt);
            if (!lt.due) return;
            ++due;
            total[e.index] += lt.dt;
        });
        due_per_frame.push_back(due);
        CHECK(simulation_lod_tick(sc, plain, t.dt).due); // no component: always due
    });
    sim.tick(s, kDt); // first frame: world transforms not yet computed, all at origin -> tier 0
    const int frames = 64;
    for (int i = 0; i < frames; ++i) sim.tick(s, kDt);

    const SimulationLodStats* st = simulation_lod_stats(s);
    REQUIRE(st);
    CHECK(st->entities == 128);
    CHECK(st->sources == 1);
    CHECK(st->tiers[0] == 64);
    CHECK(st->tiers[3] == 64);
    // Far agents tick every 8th frame; staggering keeps every frame's load close to 64 + 64/8.
    for (std::size_t f = 4; f < due_per_frame.size(); ++f) {
        CHECK(due_per_frame[f] >= 64);
        CHECK(due_per_frame[f] <= 64 + 24);
    }
    // Time is conserved: after a final full-rate frame everyone has simulated the same time.
    simulation_lod_settings(s).enabled = false;
    sim.tick(s, kDt);
    const double expected = (frames + 2) * static_cast<double>(kDt);
    for (const auto e : near) CHECK(total[e.index] == doctest::Approx(expected).epsilon(1e-4));
    for (const auto e : far) CHECK(total[e.index] == doctest::Approx(expected).epsilon(1e-4));
}

TEST_CASE("simulation lod: sources, camera fallback, bias, always_full and pause") {
    register_components();
    Scene s;
    Simulation sim;
    add_builtin_systems(sim);
    const scene::Entity a = at(s, {100, 0, 0});
    // No source and no camera: everything stays at full rate.
    sim.tick(s, kDt);
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);
    CHECK(simulation_lod_stats(s)->sources == 0);

    // A primary camera at the origin becomes the source.
    const scene::Entity cam = s.create("Camera");
    s.world().add<scene::CameraComponent>(cam);
    sim.tick(s, kDt);
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 2);

    // An explicit source replaces the camera; its radius scale widens the tiers.
    const scene::Entity src = source(s, {0, 0, 0});
    s.world().get<SimulationLodSource>(src)->radius_scale = 4.0f; // 100 m reads as 25 m
    sim.tick(s, kDt);
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);
    s.world().get<SimulationLodSource>(src)->radius_scale = 1.0f;

    // Bias and always_full.
    s.world().get<SimulationLodComponent>(a)->bias = -80.0f; // reads as 20 m
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);
    s.world().get<SimulationLodComponent>(a)->bias = 1000.0f;
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 3);
    s.world().get<SimulationLodComponent>(a)->always_full = true;
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);
    CHECK(s.world().get<SimulationLodComponent>(a)->due);

    // Paused games accumulate nothing.
    const float pending = s.world().get<SimulationLodComponent>(a)->pending_dt;
    set_game_paused(s, true);
    for (int i = 0; i < 10; ++i) sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->pending_dt == pending);
}

TEST_CASE("simulation lod: built-in rotator turns far entities by the same total angle") {
    register_components();
    Scene s;
    Simulation sim;
    add_builtin_systems(sim);
    source(s, {0, 0, 0});
    const scene::Entity near = at(s, {1, 0, 0});
    const scene::Entity far = at(s, {900, 0, 0});
    for (const auto e : {near, far}) s.world().add<RotatorComponent>(e, RotatorComponent{{0, 1, 0}, 90.0f});
    for (int i = 0; i < 2; ++i) sim.tick(s, kDt); // settle tiers
    // Run until the far rotator is due on the same frame (its interval is 8).
    simulation_lod_settings(s).intervals = {1, 1, 1, 8};
    for (int i = 0; i < 96; ++i) sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(far)->tier == 3);
    simulation_lod_settings(s).enabled = false;
    sim.tick(s, kDt); // flush every pending delta
    const math::Quat qn = s.world().get<scene::Transform>(near)->rotation;
    const math::Quat qf = s.world().get<scene::Transform>(far)->rotation;
    const float dot = std::fabs(qn.x * qf.x + qn.y * qf.y + qn.z * qf.z + qn.w * qf.w);
    CHECK(dot == doctest::Approx(1.0f).epsilon(1e-4));
}

TEST_CASE("simulation lod: components round-trip through the scene format") {
    register_components();
    Scene s;
    const scene::Entity a = at(s, {1, 2, 3});
    s.world().get<SimulationLodComponent>(a)->bias = -12.5f;
    s.world().get<SimulationLodComponent>(a)->always_full = true;
    const scene::Entity src = source(s, {0, 0, 0});
    s.world().get<SimulationLodSource>(src)->radius_scale = 2.5f;
    const json::Value doc = s.save();
    Scene t;
    REQUIRE(t.load(doc).ok());
    const auto* c = t.world().get<SimulationLodComponent>(t.find(s.uuid(a)));
    REQUIRE(c);
    CHECK(c->bias == -12.5f);
    CHECK(c->always_full);
    const auto* so = t.world().get<SimulationLodSource>(t.find(s.uuid(src)));
    REQUIRE(so);
    CHECK(so->radius_scale == 2.5f);
}

TEST_CASE("simulation lod: assignment cost for 20,000 agents (Release evidence)") {
    register_components();
    Scene s;
    Simulation sim;
    add_builtin_systems(sim);
    source(s, {0, 0, 0});
    for (int i = 0; i < 20000; ++i) {
        const float a = static_cast<float>(i) * 0.37f;
        const float r = static_cast<float>(i % 400);
        at(s, {std::cos(a) * r, 0, std::sin(a) * r});
    }
    for (int i = 0; i < 3; ++i) sim.tick(s, kDt);
    const auto t0 = std::chrono::steady_clock::now();
    const int frames = 30;
    for (int i = 0; i < frames; ++i) update_simulation_lod(s, sim.time());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / frames;
    const SimulationLodStats* st = simulation_lod_stats(s);
    REQUIRE(st);
    MESSAGE("simlod.assign 20000 agents: " << ms << " ms/frame; tiers " << st->tiers[0] << "/" << st->tiers[1] << "/"
                                           << st->tiers[2] << "/" << st->tiers[3]);
    CHECK(st->entities == 20000);
    CHECK(st->tiers[0] + st->tiers[1] + st->tiers[2] + st->tiers[3] == 20000);
}

// ---- parallel systems (ADR-0305) ------------------------------------------------------------

namespace {

struct ParA {
    float v{0};
};
struct ParB {
    float v{0};
};
struct ParC {
    float v{0};
};

SystemOptions par(std::vector<std::string> reads, std::vector<std::string> writes) {
    SystemOptions o;
    o.parallel = true;
    o.reads = std::move(reads);
    o.writes = std::move(writes);
    return o;
}

} // namespace

TEST_CASE("parallel systems are batched by declared access and ordering") {
    Simulation sim;
    const auto noop = [](Scene&, const FrameTime&) {};
    sim.add_system("a", Phase::Update, noop, par({}, {"ParA"}));
    sim.add_system("b", Phase::Update, noop, par({"Transform"}, {"ParB"}));
    sim.add_system("c", Phase::Update, noop, par({"ParA"}, {}));          // reads what a writes
    sim.add_system("d", Phase::Update, noop, par({"Transform"}, {"ParC"})); // reads with b's reads: fine
    sim.add_system("seq", Phase::Update, noop);                             // not parallel: alone
    sim.add_system("e", Phase::Update, noop, par({}, {"ParA"}));
    SystemOptions f = par({}, {"ParB"});
    f.after = {"e"};
    sim.add_system("f", Phase::Update, noop, f); // ordered after e: next batch
    sim.add_system("g", Phase::Update, noop, par({}, {"ParC"}));
    sim.add_system("all", Phase::Update, noop, par({"*"}, {}));             // conflicts with every writer
    const auto batches = sim.schedule_batches(Phase::Update);
    const std::vector<std::vector<std::string>> expect{{"a", "b"}, {"c", "d"}, {"seq"}, {"e"}, {"f", "g"}, {"all"}};
    CHECK(batches == expect);
    CHECK(sim.schedule(Phase::Update) == std::vector<std::string>{"a", "b", "c", "d", "seq", "e", "f", "g", "all"});
    CHECK(sim.schedule_diagnostics().empty());
    // Two read-only systems share a batch.
    Simulation ro;
    ro.add_system("r1", Phase::Update, noop, par({"*"}, {}));
    ro.add_system("r2", Phase::Update, noop, par({"ParA"}, {}));
    CHECK(ro.schedule_batches(Phase::Update).size() == 1);
}

TEST_CASE("a parallel batch runs its systems at the same time on workers") {
    jobs::JobSystem js(2);
    Simulation sim;
    sim.jobs = &js;
    std::atomic<int> started{0};
    std::atomic<bool> overlapped{false};
    const auto meet = [&](Scene&, const FrameTime&) {
        started.fetch_add(1);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (started.load() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        if (started.load() >= 2) overlapped = true;
    };
    sim.add_system("x", Phase::Update, meet, par({}, {"ParA"}));
    sim.add_system("y", Phase::Update, meet, par({}, {"ParB"}));
    Scene s;
    sim.tick(s, 1.0f / 60.0f);
    CHECK(overlapped.load());
    CHECK(sim.parallel_batches() == 1);
    // Without a job system the same schedule runs in order on this thread.
    Simulation seq;
    std::vector<std::string> ran;
    seq.add_system("x", Phase::Update, [&](Scene&, const FrameTime&) { ran.push_back("x"); }, par({}, {"ParA"}));
    seq.add_system("y", Phase::Update, [&](Scene&, const FrameTime&) { ran.push_back("y"); }, par({}, {"ParB"}));
    seq.tick(s, 1.0f / 60.0f);
    CHECK(ran == std::vector<std::string>{"x", "y"});
    CHECK(seq.parallel_batches() == 0);
}

TEST_CASE("parallel systems give the same results as running in order, intervals included") {
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        for (int i = 0; i < 5000; ++i) {
            const auto e = s.create("e" + std::to_string(i));
            s.world().add<ParA>(e, ParA{static_cast<float>(i)});
            s.world().add<ParB>(e, ParB{1.0f});
            if (i % 3 == 0) s.world().add<ParC>(e, ParC{});
        }
        Simulation sim;
        sim.jobs = js;
        sim.add_system("grow_a", Phase::Update, [](Scene& sc, const FrameTime& t) {
            sc.world().each<ParA>([&](ParA& a) { a.v += t.dt * 2.0f; });
        }, par({}, {"ParA"}));
        sim.add_system("grow_b", Phase::Update, [](Scene& sc, const FrameTime& t) {
            sc.world().each<ParB>([&](ParB& b) { b.v = b.v * 1.01f + t.dt; });
        }, par({}, {"ParB"}));
        SystemOptions slow = par({"ParA"}, {"ParC"});
        slow.interval = 3;
        sim.add_system("mix_c", Phase::Update, [](Scene& sc, const FrameTime& t) {
            sc.world().each<ParA, ParC>([&](ParA& a, ParC& c) { c.v += a.v * t.dt; });
        }, slow);
        for (int f = 0; f < 30; ++f) sim.tick(s, 1.0f / 30.0f);
        double sum = 0;
        s.world().each<ParA, ParB>([&](ParA& a, ParB& b) { sum += a.v + b.v; });
        s.world().each<ParC>([&](ParC& c) { sum += c.v; });
        return std::pair{sum, sim.find("mix_c")->runs};
    };
    jobs::JobSystem js(2);
    const auto [seq_sum, seq_runs] = run(nullptr);
    const auto [par_sum, par_runs] = run(&js);
    CHECK(par_sum == seq_sum); // disjoint writes: bit-identical
    CHECK(par_runs == seq_runs);
    CHECK(seq_runs == 10);
}

TEST_CASE("structural changes inside a parallel batch are reported") {
    jobs::JobSystem js(2);
    Simulation sim;
    sim.jobs = &js;
    sim.add_system("spawner", Phase::Update, [](Scene& sc, const FrameTime&) { (void)sc.create("oops"); }, par({}, {"ParA"}));
    sim.add_system("idle", Phase::Update, [](Scene&, const FrameTime&) {}, par({}, {"ParB"}));
    Scene s;
    sim.tick(s, 1.0f / 60.0f);
    const auto& d = sim.schedule_diagnostics();
    const auto it = std::find_if(d.begin(), d.end(), [](const std::string& m) { return m.find("structural changes") != std::string::npos; });
    REQUIRE(it != d.end());
    CHECK(it->find("spawner") != std::string::npos);
    CHECK(d.size() == (ecs::kAccessChecks ? 2u : 1u));
}

TEST_CASE("parallel systems that touch undeclared components are reported once (ADR-2303)") {
    if (!ecs::kAccessChecks) { MESSAGE("built without GAMUT_ECS_ACCESS_CHECKS; nothing to check"); return; }
    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        for (int i = 0; i < 8; ++i) { const auto e = s.create("e" + std::to_string(i)); s.world().add<ParA>(e); s.world().add<ParB>(e); }
        Simulation sim; sim.jobs = js;
        sim.add_system("sneaky", Phase::Update, [](Scene& sc, const FrameTime&) { sc.world().each<ParA, ParB>([](ParA& a, const ParB& b) { a.v += b.v; }); }, par({}, {"ParA"}));
        sim.add_system("honest", Phase::Update, [](Scene& sc, const FrameTime&) { sc.world().each<ParB>([](const ParB& b) { (void)b.v; }); }, par({}, {"ParC"}));
        sim.add_system("clean", Phase::Update, [](Scene& sc, const FrameTime&) { sc.world().each<ParC>([](ParC& c) { c.v += 1; }); }, par({}, {"ParC"}));
        sim.add_system("serial", Phase::Update, [](Scene& sc, const FrameTime&) { sc.world().each<ParA, ParB>([](ParA&, ParB&) {}); });
        for (int f = 0; f < 5; ++f) sim.tick(s, 1.0f / 60.0f);
        return sim.schedule_diagnostics();
    };
    jobs::JobSystem js(2);
    for (jobs::JobSystem* j : {static_cast<jobs::JobSystem*>(nullptr), &js}) {
        const auto d = run(j); REQUIRE(d.size() == 2);
        CHECK(d[0] == "parallel system sneaky touches components its reads and writes do not name: ParB");
        CHECK(d[1] == "parallel system honest touches components its reads and writes do not name: ParB");
    }
}

TEST_CASE("the built-in parallel systems touch only what they declare (ADR-2303)") {
    if (!ecs::kAccessChecks) { MESSAGE("built without GAMUT_ECS_ACCESS_CHECKS; nothing to check"); return; }
    register_components(); Scene s;
    for (int i = 0; i < 6; ++i) {
        const auto e = s.create("e" + std::to_string(i)); auto& w = s.world();
        w.add<RotatorComponent>(e); w.add<OscillatorComponent>(e);
        MaterialOverridesComponent mo; mo.uv_scroll = {0.5f, 0.25f}; w.add<MaterialOverridesComponent>(e, mo);
        if (i % 2 == 0) w.add<SimulationLodComponent>(e);
    }
    jobs::JobSystem js(2); Simulation sim; sim.jobs = &js; add_builtin_systems(sim);
    for (int f = 0; f < 10; ++f) sim.tick(s, 1.0f / 60.0f);
    for (const auto& d : sim.schedule_diagnostics()) CHECK_MESSAGE(d.find("touches components") == std::string::npos, d);
}

TEST_CASE("commands queued by systems are applied after each batch, in schedule order (ADR-1265)") {
    // Each parallel member spawns tagged entities through World::commands(); the spawns land
    // after the batch, member by member in schedule order, whatever the worker timing was.
    const auto run = [](jobs::JobSystem* js) {
        Simulation sim;
        sim.jobs = js;
        const auto spawner = [](float tag) {
            return [tag](Scene& sc, const FrameTime&) {
                for (int i = 0; i < 200; ++i)
                    sc.world().commands().spawn([tag, i](ecs::World& w, ecs::Entity e) {
                        w.add<ParA>(e, ParA{tag * 1000.0f + static_cast<float>(i)});
                    });
            };
        };
        sim.add_system("first", Phase::Update, spawner(1), par({}, {"ParA.first"}));
        sim.add_system("second", Phase::Update, spawner(2), par({}, {"ParA.second"}));
        std::size_t seen_by_later = 0;
        sim.add_system("count", Phase::Update, [&](Scene& sc, const FrameTime&) {
            sc.world().each<ParA>([&](ParA&) { ++seen_by_later; });
        });
        // A serial system's queued destroy is applied before the next phase runs.
        sim.add_system("cull", Phase::Update, [](Scene& sc, const FrameTime&) {
            sc.world().each<ParA>([&](ecs::Entity e, ParA& a) {
                if (a.v >= 2000.0f && a.v < 2100.0f) sc.world().commands().destroy(e);
            });
        });
        std::size_t seen_post = 0;
        sim.add_system("post", Phase::PostUpdate, [&](Scene& sc, const FrameTime&) {
            sc.world().each<ParA>([&](ParA&) { ++seen_post; });
        });
        Scene s;
        sim.tick(s, 1.0f / 60.0f);
        std::vector<float> order;
        s.world().each<ParA>([&](ParA& a) { order.push_back(a.v); });
        CHECK(seen_by_later == 400);
        CHECK(seen_post == 300);
        CHECK(s.world().commands().empty());
        for (const auto& d : sim.schedule_diagnostics()) CHECK_MESSAGE(d.find("structural changes") == std::string::npos, d);
        return order;
    };
    jobs::JobSystem js(2);
    const auto seq = run(nullptr);
    REQUIRE(seq.size() == 300);
    for (int k = 0; k < 5; ++k) CHECK(run(&js) == seq);
}

TEST_CASE("commands: recording from many threads at once is safe and a scope routes this thread only") {
    ecs::World w;
    ecs::Commands own;
    {
        const ecs::World::CommandScope scope(w, own);
        CHECK(&w.commands() == &own);
        std::thread other([&] { CHECK(&w.commands() != &own); });
        other.join();
        ecs::World w2;
        CHECK(&w2.commands() != &own); // routing is per world
    }
    CHECK(&w.commands() != &own);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < 500; ++i) w.commands().spawn([](ecs::World&, ecs::Entity) {});
        });
    for (auto& th : threads) th.join();
    w.flush();
    CHECK(w.alive_count() == 2000);
}

// ---- fixed-step interpolation (ADR-0432) ----

namespace {
struct Mover {
    Simulation sim;
    Scene s;
    scene::Entity e;
    std::vector<float> fixed_seen; // x seen by FixedUpdate
    explicit Mover(bool interpolate) {
        sim.interpolate = interpolate;
        e = s.create("Body");
        sim.add_system("move", Phase::FixedUpdate, [this](Scene& sc, const FrameTime&) {
            auto* t = sc.world().get<scene::Transform>(e);
            fixed_seen.push_back(t->position.x);
            t->position.x += 1.0f; // one metre per fixed step
        });
    }
    float x() { return s.world().get<scene::Transform>(e)->position.x; }
};
} // namespace

TEST_CASE("interpolation: off by default, Transform holds the simulated pose") {
    Mover m(false);
    for (int i = 0; i < 10; ++i) m.sim.tick(m.s, 1.0f / 144.0f);
    CHECK(m.sim.interpolated() == 0);
    CHECK(m.x() == doctest::Approx(static_cast<float>(m.fixed_seen.size())));
}

TEST_CASE("interpolation: 144 Hz frames show poses between the last two fixed steps") {
    Mover m(true);
    float last = -1.0f;
    for (int i = 0; i < 144; ++i) {
        m.sim.tick(m.s, 1.0f / 144.0f);
        if (m.fixed_seen.empty()) continue;
        const auto steps = static_cast<float>(m.fixed_seen.size());
        const float shown = m.x();
        CHECK(shown >= steps - 1.0f - 1e-4f); // between pose before and after the last step
        CHECK(shown <= steps + 1e-4f);
        CHECK(shown >= last - 1e-4f); // monotonic: no jitter backwards
        last = shown;
    }
    CHECK(m.sim.interpolated() == 1);
    // FixedUpdate always saw the simulated pose 0, 1, 2, ...
    for (std::size_t i = 0; i < m.fixed_seen.size(); ++i) CHECK(m.fixed_seen[i] == doctest::Approx(static_cast<float>(i)));
}

TEST_CASE("interpolation: an outside move and a teleport are not smoothed") {
    Mover m(true);
    for (int i = 0; i < 20; ++i) m.sim.tick(m.s, 1.0f / 144.0f);
    REQUIRE(m.sim.interpolated() == 1);
    m.s.world().get<scene::Transform>(m.e)->position.x = 100.0f; // e.g. the Inspector
    const std::size_t before = m.fixed_seen.size();
    for (int i = 0; i < 3 && m.fixed_seen.size() == before; ++i) m.sim.tick(m.s, 1.0f / 144.0f);
    REQUIRE(m.fixed_seen.size() > before);
    CHECK(m.fixed_seen[before] == doctest::Approx(100.0f)); // the outside move won

    Mover t(true);
    t.sim.interpolation_teleport_distance = 0.5f; // each 1 m step counts as a teleport
    for (int i = 0; i < 20; ++i) t.sim.tick(t.s, 1.0f / 144.0f);
    CHECK(t.sim.interpolated() == 0);
    CHECK(t.x() == doctest::Approx(static_cast<float>(t.fixed_seen.size())));
}

TEST_CASE("built-in systems: rotator and uv_scroll share a batch, oscillator runs after them (ADR-0502)") {
    Simulation sim;
    add_builtin_systems(sim);
    const auto update = sim.schedule_batches(Phase::Update);
    REQUIRE(update.size() >= 2);
    CHECK(update[0] == std::vector<std::string>{"builtin.rotator", "builtin.uv_scroll"});
    CHECK(update[1] == std::vector<std::string>{"builtin.oscillator"});
    CHECK(sim.schedule(Phase::Update) == std::vector<std::string>{"builtin.rotator", "builtin.uv_scroll", "builtin.oscillator",
                                                                   "builtin.spline_follow"});

    const auto run = [](jobs::JobSystem* js) {
        Scene s;
        for (int i = 0; i < 3000; ++i) {
            const auto e = s.create("e" + std::to_string(i));
            s.world().add<RotatorComponent>(e) = {{0, 1, 0}, 10.0f + static_cast<float>(i % 7)};
            if (i % 2 == 0) s.world().add<OscillatorComponent>(e) = {{0, 0.5f, 0}, 0.5f, static_cast<float>(i) * 0.01f, {}, false};
            auto& o = s.world().add<MaterialOverridesComponent>(e);
            o.uv_scroll = {0.1f * static_cast<float>(i % 5), 0.25f};
        }
        Simulation run_sim;
        run_sim.jobs = js;
        add_builtin_systems(run_sim);
        for (int f = 0; f < 45; ++f) run_sim.tick(s, 1.0f / 60.0f);
        std::vector<float> out;
        s.world().each<scene::Transform>([&](scene::Transform& t) {
            out.insert(out.end(), {t.position.y, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w});
        });
        s.world().each<MaterialOverridesComponent>([&](MaterialOverridesComponent& o) { out.insert(out.end(), {o.scrolled.x, o.scrolled.y}); });
        for (const auto& d : run_sim.schedule_diagnostics()) CHECK_MESSAGE(d.find("structural changes") == std::string::npos, d);
        return std::pair{out, run_sim.parallel_batches()};
    };
    jobs::JobSystem js(2);
    const auto [serial, serial_batches] = run(nullptr);
    const auto [parallel, par_batches] = run(&js);
    CHECK(serial_batches == 0);
    CHECK(par_batches == 45);
    REQUIRE(parallel.size() == serial.size());
    CHECK(std::memcmp(parallel.data(), serial.data(), serial.size() * sizeof(float)) == 0);
}

TEST_CASE("simulation lod: authored scene settings are saved and drive the tiers (ADR-1623)") {
    register_components();
    Scene s;
    Simulation sim;
    add_builtin_systems(sim);
    source(s, {0, 0, 0});
    const scene::Entity a = at(s, {50, 0, 0}); // tier 1 with the defaults (30 / 80 / 200)
    sim.tick(s, kDt);
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 1);

    const scene::Entity settings = s.create("Simulation LOD");
    auto& c = s.world().add<SimulationLodSettingsComponent>(settings);
    c.near_distance = 60;  // 50 m is now full rate
    c.mid_distance = 10;   // below near: normalised up to 60
    c.far_distance = 500;
    c.distant_interval = 0; // clamped to 1
    c.hysteresis = 5;       // clamped to 0.9
    CHECK(simulation_lod_settings_entity(s) == settings);

    const json::Value doc = s.save();
    Scene loaded;
    REQUIRE(loaded.load(doc).ok());
    const scene::Entity le = simulation_lod_settings_entity(loaded);
    REQUIRE(!le.is_null());
    const auto* lc = loaded.world().get<SimulationLodSettingsComponent>(le);
    REQUIRE(lc);
    CHECK(lc->near_distance == doctest::Approx(60));
    CHECK(lc->far_distance == doctest::Approx(500));

    sim.tick(s, kDt);
    sim.tick(s, kDt);
    const SimulationLodSettings& applied = simulation_lod_settings(s);
    CHECK(applied.distances[0] == doctest::Approx(60));
    CHECK(applied.distances[1] == doctest::Approx(60));
    CHECK(applied.distances[2] == doctest::Approx(500));
    CHECK(applied.intervals[3] == 1);
    CHECK(applied.hysteresis == doctest::Approx(0.9f));
    // With 90 % hysteresis it must come within 6 m before it leaves tier 1; without, it is full rate.
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 1);
    s.world().get<SimulationLodSettingsComponent>(settings)->hysteresis = 0;
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);

    // The scene file wins over code that set the resource, and the round trip is lossless.
    simulation_lod_settings(s).distances[0] = 1;
    sim.tick(s, kDt);
    CHECK(simulation_lod_settings(s).distances[0] == doctest::Approx(60));
    const SimulationLodSettingsComponent back = simulation_lod_settings_component(applied);
    const SimulationLodSettings again = simulation_lod_settings_from(back);
    CHECK(again.distances == applied.distances);
    CHECK(again.intervals == applied.intervals);

    // Disabling it in the authored settings puts everyone back at full rate.
    s.world().get<SimulationLodSettingsComponent>(settings)->enabled = false;
    s.world().get<scene::Transform>(a)->position = {1000, 0, 0};
    sim.tick(s, kDt);
    sim.tick(s, kDt);
    CHECK(s.world().get<SimulationLodComponent>(a)->tier == 0);
}

// ---- fixed frames (ADR-2613) ----

namespace {
// Moves its entity in Update by dt while "D" is held and counts presses of "Space" and mouse
// motion, as a network game's character controller would.
struct Walker {
    Simulation sim;
    Scene s;
    scene::Entity e;
    ManualInput input;
    int presses{0};
    float look{0};
    std::vector<float> update_dt;
    int fixed_in_frame{0};
    std::vector<int> fixed_per_frame;
    Walker() {
        sim.fixed_frames = true;
        sim.input = &input;
        e = s.create("Body");
        sim.add_system("fixed", Phase::FixedUpdate, [this](Scene&, const FrameTime&) { ++fixed_in_frame; });
        sim.add_system("walk", Phase::Update, [this](Scene& sc, const FrameTime& t) {
            update_dt.push_back(t.dt);
            fixed_per_frame.push_back(fixed_in_frame);
            fixed_in_frame = 0;
            if (sim.input->key_down("D")) sc.world().get<scene::Transform>(e)->position.x += 2.0f * t.dt;
            if (sim.input->key_pressed("Space")) ++presses;
            look += sim.input->mouse_delta().x;
        });
    }
    // One host frame of `dt`: the host's input is read, then its edges end, as in the player.
    void tick(float dt) {
        sim.tick(s, dt);
        input.end_frame();
    }
    float x() { return s.world().get<scene::Transform>(e)->position.x; }
};
} // namespace

TEST_CASE("fixed frames: every phase steps at fixed_dt whatever the frame rate (ADR-2613)") {
    Walker fast, slow;
    fast.input.set_key("D", true);
    slow.input.set_key("D", true);
    for (int i = 0; i < 144; ++i) fast.tick(1.0f / 144.0f);
    for (int i = 0; i < 30; ++i) slow.tick(1.0f / 30.0f);
    // One second either way: the same 60 frames (give or take the one rounding puts on the edge).
    CHECK(std::abs(static_cast<int>(fast.update_dt.size()) - 60) <= 1);
    CHECK(std::abs(static_cast<int>(slow.update_dt.size()) - 60) <= 1);
    for (const float dt : fast.update_dt) CHECK(dt == doctest::Approx(kDt));
    for (const float dt : slow.update_dt) CHECK(dt == doctest::Approx(kDt));
    for (const int n : fast.fixed_per_frame) CHECK(n == 1);
    for (const int n : slow.fixed_per_frame) CHECK(n == 1);
    // Identical frames give identical motion per frame: 2 m/s for the frames that ran.
    CHECK(fast.x() == doctest::Approx(2.0f * kDt * static_cast<float>(fast.update_dt.size())));
    CHECK(slow.x() == doctest::Approx(2.0f * kDt * static_cast<float>(slow.update_dt.size())));
    CHECK(fast.sim.time().dt == doctest::Approx(kDt));
}

TEST_CASE("fixed frames: presses are reported once and motion is summed across frames and ticks (ADR-2613)") {
    // 144 Hz host: a press and release land between two frames; the next frame still sees it.
    Walker fast;
    int quiet = 0;
    for (int i = 0; i < 40; ++i) {
        const std::size_t before = fast.update_dt.size();
        fast.tick(1.0f / 144.0f);
        if (fast.update_dt.size() == before && i > 4) { // this tick ran no frame
            quiet = i;
            break;
        }
    }
    REQUIRE(quiet > 0);
    fast.input.set_key("Space", true);
    const std::size_t at_press = fast.update_dt.size();
    fast.sim.tick(fast.s, 0.0f); // a tick too short for any frame
    fast.input.end_frame();
    fast.input.set_key("Space", false);
    REQUIRE(fast.update_dt.size() == at_press);
    for (int i = 0; i < 6; ++i) fast.tick(1.0f / 144.0f);
    CHECK(fast.presses == 1);

    // 30 Hz host: one tick runs two frames; the press counts once, not twice.
    Walker slow;
    for (int i = 0; i < 5; ++i) slow.tick(1.0f / 30.0f);
    slow.input.set_key("Space", true);
    const std::size_t before = slow.update_dt.size();
    slow.tick(1.0f / 30.0f);
    CHECK(slow.update_dt.size() - before >= 2);
    CHECK(slow.presses == 1);
    slow.tick(1.0f / 30.0f);
    CHECK(slow.presses == 1); // still held: no new press
}

namespace {
// Mouse motion as a delta the host reports each tick.
class DeltaInput final : public InputSource {
public:
    math::Vec2 delta{};
    [[nodiscard]] bool key_down(std::string_view) const override { return false; }
    [[nodiscard]] bool key_pressed(std::string_view) const override { return false; }
    [[nodiscard]] bool key_released(std::string_view) const override { return false; }
    [[nodiscard]] bool mouse_down(int) const override { return false; }
    [[nodiscard]] bool mouse_pressed(int) const override { return false; }
    [[nodiscard]] math::Vec2 mouse_position() const override { return {}; }
    [[nodiscard]] math::Vec2 mouse_delta() const override { return delta; }
};
} // namespace

TEST_CASE("fixed frames: mouse motion of ticks that run no frame reaches the next frame (ADR-2613)") {
    Simulation sim;
    sim.fixed_frames = true;
    DeltaInput in;
    in.delta = {3, 0};
    sim.input = &in;
    Scene s;
    float look = 0;
    sim.add_system("look", Phase::Update, [&](Scene&, const FrameTime&) { look += sim.input->mouse_delta().x; });
    for (int i = 0; i < 144; ++i) sim.tick(s, 1.0f / 144.0f);
    in.delta = {};
    sim.tick(s, kDt); // a frame for the ticks since the last one
    // Every tick's 3 px arrive, whichever frame they land in.
    CHECK(look == doctest::Approx(3.0f * 144.0f));
    CHECK(sim.input == &in); // the host's source is put back after each tick
}

TEST_CASE("fixed frames: with interpolation, what the last frame moved is shown between its poses (ADR-2613)") {
    Simulation sim;
    sim.fixed_frames = true;
    sim.interpolate = true;
    Scene s;
    const scene::Entity e = s.create("Body");
    int frames = 0;
    sim.add_system("move", Phase::Update, [&](Scene& sc, const FrameTime&) {
        ++frames;
        sc.world().get<scene::Transform>(e)->position.x += 1.0f; // moved in Update, not FixedUpdate
    });
    float last = -1.0f;
    for (int i = 0; i < 144; ++i) {
        sim.tick(s, 1.0f / 144.0f);
        if (frames == 0) continue;
        const float shown = s.world().get<scene::Transform>(e)->position.x;
        CHECK(shown >= static_cast<float>(frames) - 1.0f - 1e-4f);
        CHECK(shown <= static_cast<float>(frames) + 1e-4f);
        CHECK(shown >= last - 1e-4f);
        last = shown;
    }
    CHECK(sim.interpolated() == 1);
}
