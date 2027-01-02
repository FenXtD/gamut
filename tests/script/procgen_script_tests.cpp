// SPDX-License-Identifier: Apache-2.0
// The `procgen` script API over procedural graphs on disk (ADR-2503).
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>

using namespace gamut;

namespace {

struct GraphDir {
    std::filesystem::path path;
    GraphDir() {
        path = std::filesystem::temp_directory_path() / ("gamut_pcg_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "world");
    }
    ~GraphDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = path / rel;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

// A 3x2 grid 2 m apart at height 1.5, tagged as rocks.
std::string rocks() {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", json::Value(3.0));
    g.node(grid)->inputs.set("count_z", json::Value(2.0));
    g.node(grid)->inputs.set("spacing", json::Value(2.0));
    g.node(grid)->inputs.set("origin", json::Value(json::Array{json::Value(0.0), json::Value(1.5), json::Value(0.0)}));
    const std::uint32_t tag = g.add_node("pcg.asset");
    g.node(tag)->inputs.set("asset", json::Value("prefabs/rock.vprefab"));
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(grid, "points", tag, "points"));
    REQUIRE(g.connect(tag, "points", project, "points"));
    REQUIRE(g.connect(project, "points", out, "points"));
    return graph::serialize_graph(g);
}

std::unique_ptr<script::ScriptHost> host_for(const GraphDir& d) {
    script::HostOptions o;
    o.assets_root = d.path;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

std::string eval_str(script::ScriptHost& h, const char* src, scene::Scene* s = nullptr) {
    auto r = h.eval(src, s);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    return r->as_string_or("<not a string>");
}

std::string eval_error(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src);
    REQUIRE_FALSE(r.ok());
    return r.error().message;
}

} // namespace

TEST_CASE("script: procgen.evaluate returns a graph's points") {
    GraphDir d;
    d.write("world/rocks.vpcg", rocks());
    auto host = host_for(d);
    // Without a terrain, Project keeps the heights.
    CHECK(eval_str(*host, R"(
        local pts = procgen.evaluate("world/rocks.vpcg")
        local p = pts[1]
        return #pts .. " " .. p.asset .. " " .. p.position.y .. " " .. p.up.y .. " " .. p.scale .. " " .. p.density .. " " .. type(p.seed) .. " " .. type(p.yaw)
    )") == "6 prefabs/rock.vprefab 1.5 1 1 1 number number");
    scene::Scene s;
    CHECK(eval_str(*host, R"(return tostring(#procgen.evaluate("world/rocks.vpcg", {project = false, seed = 7, limit = 6})))", &s) == "6");
    // Same seed, same points.
    CHECK(eval_str(*host, R"(
        local a = procgen.evaluate("world/rocks.vpcg", {seed = 3})
        local b = procgen.evaluate("world/rocks.vpcg", {seed = 3})
        for i = 1, #a do
            if a[i].seed ~= b[i].seed or a[i].position ~= b[i].position then return "differ" end
        end
        return "same"
    )") == "same");
}

TEST_CASE("script: procgen.evaluate returns named point attributes (ADR-2510)") {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", json::Value(2.0));
    g.node(grid)->inputs.set("count_z", json::Value(1.0));
    const std::uint32_t set = g.add_node("pcg.set_attribute");
    g.node(set)->inputs.set("name", json::Value("age"));
    g.node(set)->inputs.set("source", json::Value("constant"));
    g.node(set)->inputs.set("value", json::Value(4.0));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(grid, "points", set, "points"));
    REQUIRE(g.connect(set, "points", out, "points"));
    GraphDir d;
    d.write("world/aged.vpcg", graph::serialize_graph(g));
    d.write("world/rocks.vpcg", rocks());
    auto host = host_for(d);
    CHECK(eval_str(*host, R"(
        local p = procgen.evaluate("world/aged.vpcg")[2]
        local r = procgen.evaluate("world/rocks.vpcg")[1]
        return p.attributes.age .. " " .. tostring(next(r.attributes))
    )") == "4 nil");
}

TEST_CASE("script: procgen.point reads what a spawned object's point carried (ADR-2690)") {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", json::Value(3.0));
    g.node(grid)->inputs.set("count_z", json::Value(1.0));
    const std::uint32_t set = g.add_node("pcg.set_attribute");
    g.node(set)->inputs.set("name", json::Value("age"));
    g.node(set)->inputs.set("source", json::Value("constant"));
    g.node(set)->inputs.set("value", json::Value(4.0));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(grid, "points", set, "points"));
    REQUIRE(g.connect(set, "points", out, "points"));
    const graph::ProceduralResult r = graph::evaluate_procedural_graph(g, {});
    REQUIRE(r.ok());
    scene::Scene s;
    const scene::Entity owner = s.create("Owner");
    REQUIRE(procgen::spawn_procedural_points(s, owner, r).spawned == 3);
    const auto* pd = s.world().get<procgen::ProceduralPointComponent>(s.children(owner)[1]);
    REQUIRE(pd != nullptr);
    CHECK(pd->index == 1);
    CHECK(pd->seed == r.points[1].seed);
    CHECK(pd->attribute("age") == 4.0f);
    CHECK_FALSE(pd->attribute("height").has_value());
    GraphDir d;
    auto host = host_for(d);
    CHECK(eval_str(*host, R"(
        local p = procgen.point(scene.find("Point 2"))
        return p.index .. " " .. p.attributes.age .. " " .. p.density .. " " .. tostring(procgen.point(scene.find("Owner")))
    )",
                   &s) == "2 4 1 nil");
    // Spawning without point data adds nothing.
    scene::Scene t;
    const scene::Entity bare = t.create("Bare");
    procgen::PcgSpawnOptions none;
    none.point_data = false;
    REQUIRE(procgen::spawn_procedural_points(t, bare, r, none).spawned == 3);
    CHECK(t.world().count<procgen::ProceduralPointComponent>() == 0);
}

TEST_CASE("script: procgen.evaluate errors name the graph and respect the limit") {
    GraphDir d;
    d.write("world/rocks.vpcg", rocks());
    d.write("world/broken.vpcg", "{ not json");
    auto host = host_for(d);
    CHECK(eval_error(*host, R"(return procgen.evaluate("world/rocks.vpcg", {limit = 5}))").find("over the limit of 5") != std::string::npos);
    CHECK(eval_error(*host, R"(return procgen.evaluate("world/rocks.vpcg", {limit = 1e9}))").find("limit must be") != std::string::npos);
    CHECK(eval_error(*host, R"(return procgen.evaluate("world/rocks.vpcg", {seed = -1}))").find("seed must be") != std::string::npos);
    CHECK(eval_error(*host, R"(return procgen.evaluate("world/broken.vpcg"))").find("world/broken.vpcg") != std::string::npos);
    CHECK(eval_error(*host, R"(return procgen.evaluate("world/missing.vpcg"))").find("world/missing.vpcg") != std::string::npos);
    CHECK_FALSE(host->eval(R"(return procgen.evaluate("../outside.vpcg"))").ok());
    CHECK_FALSE(host->eval(R"(return procgen.evaluate("world/rocks.vpcg", 5))").ok());
}
