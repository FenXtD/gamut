// SPDX-License-Identifier: Apache-2.0
// Particle update graphs (ADR-2511) and spawn stages (ADR-2514) on CPU emitters.
#include "gamut/particles/particles.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>

using namespace gamut;
using namespace gamut::particles;
using graph::ScriptGraph;
using json::Value;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

std::vector<Billboard> views_of(Scene& s, Entity e) {
    std::vector<EmitterView> views;
    gather(s, views);
    for (const EmitterView& v : views)
        if (v.entity == e) return {v.billboards.begin(), v.billboards.end()};
    return {};
}

ScriptGraph update_only() {
    ScriptGraph g;
    g.domain = graph::GraphDomain::Particle;
    g.add_node(std::string(graph::kParticleUpdateNode));
    return g;
}
std::uint32_t update_node(const ScriptGraph& g) { return g.nodes.front().id; }

// A loader over in-memory graphs.
struct Graphs {
    std::map<std::string, ScriptGraph, std::less<>> by_path;
    int loads{0};
    auto loader() {
        return [this](std::string_view path) -> Result<std::shared_ptr<const graph::ParticleProgram>> {
            ++loads;
            const auto it = by_path.find(path);
            if (it == by_path.end()) return make_error(ErrorCode::NotFound, std::format("no graph '{}'", path));
            auto c = graph::compile_particle_graph(it->second);
            if (!c.ok()) return make_error(ErrorCode::InvalidArgument, c.error_text());
            return c.program;
        };
    }
};

ParticleEmitterComponent& emitter(Scene& s, Entity e) {
    auto& c = s.world().add<ParticleEmitterComponent>(e);
    c.rate = 0;
    c.burst = 64;
    c.loop = false;
    c.duration = 10;
    c.lifetime_min = c.lifetime_max = 4;
    c.seed = 7;
    c.size_start = c.size_end = 1;
    c.color_start = c.color_end = {1, 1, 1, 1};
    return c;
}

} // namespace

TEST_CASE("particle graphs: an Update acceleration matches emitter gravity step for step") {
    Graphs graphs;
    ScriptGraph g = update_only();
    g.node(update_node(g))->inputs.set("acceleration", Value(json::Array{Value(0.0), Value(-10.0), Value(0.0)}));
    graphs.by_path["fx/fall.vpfx"] = g;
    ParticleSettings settings;
    settings.update_graphs = graphs.loader();
    ParticleSystem sys(settings);

    Scene s;
    const Entity a = s.create("Gravity");
    emitter(s, a).gravity = {0, -10, 0};
    const Entity b = s.create("Graph");
    emitter(s, b).update_graph = "fx/fall.vpfx";
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 30.0f);
    const auto va = views_of(s, a), vb = views_of(s, b);
    REQUIRE(va.size() == 64);
    REQUIRE(vb.size() == va.size());
    for (std::size_t i = 0; i < va.size(); ++i) {
        CHECK(vb[i].position.x == doctest::Approx(va[i].position.x).epsilon(1e-4));
        CHECK(vb[i].position.y == doctest::Approx(va[i].position.y).epsilon(1e-4));
    }
    CHECK(va.front().position.y < -3.0f);
    CHECK(sys.stats().graph_particles == 64);
    CHECK(sys.stats().graph_failed == 0);
    CHECK(graphs.loads == 1); // cached per path
    sys.reload_graphs();
    sys.update(s, 1.0f / 30.0f);
    CHECK(graphs.loads == 2);
}

TEST_CASE("particle graphs: size, colour and kill from the particle's progress and random number") {
    Graphs graphs;
    ScriptGraph g = update_only();
    const std::uint32_t up = update_node(g);
    const std::uint32_t p = g.add_node("pfx.particle");
    // size = 0.5 while young
    g.node(up)->inputs.set("size", Value(0.5));
    // colour alpha = 1 - progress
    const std::uint32_t fade = g.add_node("pfx.color_lerp");
    g.node(fade)->inputs.set("a", Value(json::Array{Value(1.0), Value(1.0), Value(1.0), Value(1.0)}));
    g.node(fade)->inputs.set("b", Value(json::Array{Value(1.0), Value(1.0), Value(1.0), Value(0.0)}));
    REQUIRE(g.connect(p, "progress", fade, "t"));
    REQUIRE(g.connect(fade, "result", up, "color"));
    // kill particles whose random number is below 0.25 once they are 1 s old
    const std::uint32_t old = g.add_node("pfx.greater");
    g.node(old)->inputs.set("b", Value(1.0));
    REQUIRE(g.connect(p, "age", old, "a"));
    const std::uint32_t unlucky = g.add_node("pfx.less");
    g.node(unlucky)->inputs.set("b", Value(0.25));
    REQUIRE(g.connect(p, "random", unlucky, "a"));
    const std::uint32_t both = g.add_node("pfx.and");
    REQUIRE(g.connect(old, "result", both, "a"));
    REQUIRE(g.connect(unlucky, "result", both, "b"));
    REQUIRE(g.connect(both, "result", up, "kill"));
    graphs.by_path["fx/cull.vpfx"] = g;

    ParticleSettings settings;
    settings.update_graphs = graphs.loader();
    ParticleSystem sys(settings);
    Scene s;
    const Entity e = s.create("Fx");
    auto& c = emitter(s, e);
    c.burst = 400;
    c.max_particles = 400;
    c.update_graph = "fx/cull.vpfx";
    for (int i = 0; i < 15; ++i) sys.update(s, 1.0f / 30.0f); // 0.5 s
    auto v = views_of(s, e);
    REQUIRE(v.size() == 400);
    for (const Billboard& b : v) {
        CHECK(b.size == doctest::Approx(0.5f));
        CHECK(b.color.a == doctest::Approx(1.0f - 0.5f / 4.0f).epsilon(0.02));
    }
    for (int i = 0; i < 30; ++i) sys.update(s, 1.0f / 30.0f); // 1.5 s
    v = views_of(s, e);
    MESSAGE("survivors after the cull: " << v.size());
    CHECK(v.size() > 250);
    CHECK(v.size() < 350);
    const auto died = 400 - v.size();
    CHECK(died > 0);
}

TEST_CASE("particle graphs: a missing or broken graph is reported and the emitter runs without it") {
    Graphs graphs;
    ScriptGraph broken;
    broken.domain = graph::GraphDomain::Particle; // no Update node
    graphs.by_path["fx/broken.vpfx"] = broken;
    ParticleSettings settings;
    settings.update_graphs = graphs.loader();
    ParticleSystem sys(settings);
    Scene s;
    const Entity a = s.create("A");
    emitter(s, a).update_graph = "fx/missing.vpfx";
    const Entity b = s.create("B");
    emitter(s, b).update_graph = "fx/broken.vpfx";
    sys.update(s, 0.1f);
    CHECK(sys.stats().graph_failed == 2);
    CHECK(sys.stats().graph_particles == 0);
    CHECK(sys.graph_error("fx/missing.vpfx").find("no graph") != std::string::npos);
    CHECK(sys.graph_error("fx/broken.vpfx").find("Update node") != std::string::npos);
    CHECK(views_of(s, a).size() == 64);

    // Without a loader the path is ignored.
    ParticleSystem plain;
    Scene t;
    const Entity c = t.create("C");
    emitter(t, c).update_graph = "fx/missing.vpfx";
    plain.update(t, 0.1f);
    CHECK(plain.stats().graph_failed == 0);
    CHECK(views_of(t, c).size() == 64);
}

TEST_CASE("particle graphs: the directory loader reads .vpfx files under the assets folder") {
    const auto root = std::filesystem::temp_directory_path() /
                      std::format("gamut_pfx_{}", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root / "fx");
    std::ofstream(root / "fx" / "swirl.vpfx", std::ios::binary) << graph::serialize_graph(graph::starter_particle_graph());
    auto load = particle_graph_directory_loader(root);
    auto ok = load("fx/swirl.vpfx");
    REQUIRE_MESSAGE(ok, (ok ? "" : ok.error().message));
    CHECK((*ok)->instruction_count() > 0);
    CHECK_FALSE(load("../outside.vpfx"));
    CHECK_FALSE(load("fx/none.vpfx"));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST_CASE("particle graphs: a Spawn stage sets each newborn's position, velocity, life and colour") {
    ScriptGraph g;
    g.domain = graph::GraphDomain::Particle;
    const std::uint32_t spawn = g.add_node(std::string(graph::kParticleSpawnNode));
    const std::uint32_t p = g.add_node("pfx.particle");
    const std::uint32_t at = g.add_node("pfx.compose");
    REQUIRE(g.connect(p, "index", at, "x"));
    REQUIRE(g.connect(at, "vector", spawn, "position"));
    g.node(spawn)->inputs.set("velocity", Value(json::Array{Value(0.0), Value(0.0), Value(0.0)}));
    g.node(spawn)->inputs.set("life", Value(0.5));
    g.node(spawn)->inputs.set("color", Value(json::Array{Value(1.0), Value(0.0), Value(0.0), Value(1.0)}));
    Graphs graphs;
    graphs.by_path["fx/line.vpfx"] = g;
    ParticleSettings settings;
    settings.update_graphs = graphs.loader();
    ParticleSystem sys(settings);

    Scene s;
    const Entity e = s.create("Line");
    emitter(s, e).update_graph = "fx/line.vpfx";
    sys.update(s, 1.0f / 30.0f);
    CHECK(sys.stats().graph_failed == 0);
    CHECK(sys.stats().graph_spawned == 64);
    CHECK(sys.stats().graph_particles == 0); // no Update node: nothing runs per step
    auto v = views_of(s, e);
    REQUIRE(v.size() == 64);
    std::vector<float> xs;
    for (const Billboard& b : v) {
        xs.push_back(b.position.x);
        CHECK(b.position.y == doctest::Approx(0.0f));
        CHECK(b.color.g == doctest::Approx(0.0f));
        CHECK(b.color.r > 0.5f);
    }
    std::sort(xs.begin(), xs.end());
    for (std::size_t i = 0; i < xs.size(); ++i) CHECK(xs[i] == doctest::Approx(static_cast<float>(i)));
    // The Spawn life (0.5 s) replaces the emitter's 4 s.
    for (int i = 0; i < 20; ++i) sys.update(s, 1.0f / 30.0f);
    CHECK(views_of(s, e).empty());
}
