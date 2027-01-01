// SPDX-License-Identifier: Apache-2.0
// Spawning procedural graph points into a scene (ADR-2501).
#include "doctest.h"
#include "gamut/procgen/city.hpp"
#include "gamut/procgen/pcg.hpp"

#include <cmath>
#include <map>

using namespace gamut;
using graph::GraphDomain;
using json::Value;
using math::Quat;
using math::Vec3;
using scene::Entity;

namespace {

Vec3 rotate(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = math::cross(u, v) * 2.0f;
    return v + t * q.w + math::cross(u, t);
}

graph::ScriptGraph two_kinds() {
    // A 4x4 grid tagged as cubes merged with a 2x2 grid of trees, standing on a 30 degree slope.
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t cubes = g.add_node("pcg.grid");
    g.node(cubes)->inputs.set("count_x", Value(4.0));
    g.node(cubes)->inputs.set("count_z", Value(4.0));
    const std::uint32_t cube_tag = g.add_node("pcg.asset");
    g.node(cube_tag)->inputs.set("asset", Value("cube"));
    const std::uint32_t trees = g.add_node("pcg.grid");
    g.node(trees)->inputs.set("count_x", Value(2.0));
    g.node(trees)->inputs.set("count_z", Value(2.0));
    g.node(trees)->inputs.set("origin", Value(json::Array{Value(100.0), Value(0.0), Value(0.0)}));
    const std::uint32_t tree_tag = g.add_node("pcg.asset");
    g.node(tree_tag)->inputs.set("asset", Value("prefabs/tree.vprefab"));
    const std::uint32_t merge = g.add_node("pcg.merge");
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t turn = g.add_node("pcg.transform");
    g.node(turn)->inputs.set("scale_min", Value(2.0));
    g.node(turn)->inputs.set("scale_max", Value(2.0));
    g.node(turn)->inputs.set("align_to_normal", Value(true));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(cubes, "points", cube_tag, "points"));
    REQUIRE(g.connect(trees, "points", tree_tag, "points"));
    REQUIRE(g.connect(cube_tag, "points", merge, "a"));
    REQUIRE(g.connect(tree_tag, "points", merge, "b"));
    REQUIRE(g.connect(merge, "points", project, "points"));
    REQUIRE(g.connect(project, "points", turn, "points"));
    REQUIRE(g.connect(turn, "points", out, "points"));
    return g;
}

graph::SurfaceSampler slope30() {
    return [](float x, float, graph::SurfaceHit& hit) {
        const float t = std::tan(math::radians(30.0f));
        hit.height = x * t;
        hit.normal = math::normalize(Vec3{-t, 1.0f, 0.0f});
        return true;
    };
}

} // namespace

TEST_CASE("pcg spawn: the point rotation stands +Y on the up direction and turns about it") {
    const Vec3 up = math::normalize(Vec3{0.3f, 1.0f, -0.2f});
    const Quat q = procgen::procedural_point_rotation(up, 1.1f);
    const Vec3 y = rotate(q, {0, 1, 0});
    CHECK(y.x == doctest::Approx(up.x).epsilon(1e-5));
    CHECK(y.y == doctest::Approx(up.y).epsilon(1e-5));
    CHECK(y.z == doctest::Approx(up.z).epsilon(1e-5));
    // With world up the rotation is the plain yaw; upside down still puts +Y on -Y.
    const Vec3 x = rotate(procgen::procedural_point_rotation({0, 1, 0}, math::kPi * 0.5f), {1, 0, 0});
    CHECK(x.z == doctest::Approx(-1.0f));
    CHECK(rotate(procgen::procedural_point_rotation({0, -1, 0}, 0.3f), {0, 1, 0}).y == doctest::Approx(-1.0f));
    const Quat bad = procgen::procedural_point_rotation({0, 0, 0}, std::nanf(""));
    CHECK(bad == Quat{});
}

TEST_CASE("pcg spawn: primitives, prefabs and unknown assets from one graph") {
    procgen::register_components();
    // The tree prefab: a root with a child.
    scene::Scene src;
    const Entity root = src.create("Tree");
    src.world().get<scene::Transform>(root)->scale = {1, 3, 1};
    (void)src.create("Leaves", root);
    const scene::Prefab tree = scene::make_prefab(src, root);
    const Uuid tree_id = Uuid::generate();

    graph::ProceduralContext ctx;
    ctx.surface = slope30();
    const graph::ProceduralResult r = graph::evaluate_procedural_graph(two_kinds(), ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 20);

    scene::Scene s;
    const Entity owner = s.create("Forest");
    procgen::PcgSpawnOptions o;
    o.resolve = [&](std::string_view path) { return path == "prefabs/tree.vprefab" ? tree_id : Uuid{}; };
    o.prefabs = [&](const Uuid& id) -> Result<scene::Prefab> {
        if (id == tree_id) return tree;
        return make_error(ErrorCode::NotFound, "no such prefab");
    };
    const procgen::PcgSpawnStats st = procgen::spawn_procedural_points(s, owner, r, o);
    CHECK(st.spawned == 20);
    CHECK(st.unresolved == 0);
    const std::vector<Entity> kids = s.children(owner);
    REQUIRE(kids.size() == 20);
    std::map<std::string, int> kinds;
    for (const Entity e : kids) {
        CHECK(s.world().get<scene::TransientComponent>(e) != nullptr);
        const auto* t = s.world().get<scene::Transform>(e);
        REQUIRE(t);
        // On the 30 degree slope, standing along its normal.
        CHECK(t->position.y == doctest::Approx(t->position.x * std::tan(math::radians(30.0f))).epsilon(1e-4));
        const Vec3 y = rotate(t->rotation, {0, 1, 0});
        CHECK(math::degrees(std::acos(math::clamp(y.y, -1.0f, 1.0f))) == doctest::Approx(30.0f).epsilon(1e-3));
        if (const auto* mr = s.world().get<scene::MeshRendererComponent>(e)) {
            ++kinds[mr->primitive];
            CHECK(t->scale.y == doctest::Approx(2.0f));
        } else {
            ++kinds["tree"];
            CHECK(s.world().get<scene::PrefabInstance>(e) != nullptr);
            CHECK(t->scale.y == doctest::Approx(6.0f)); // the prefab's 3 times the point's 2
            CHECK(s.children(e).size() == 1);
        }
    }
    CHECK(kinds["cube"] == 16);
    CHECK(kinds["tree"] == 4);

    // Saving skips the generated entities.
    const std::string saved = json::stringify(s.save());
    CHECK(saved.find("Forest") != std::string::npos);
    CHECK(saved.find("Leaves") == std::string::npos);

    // Without a resolver the trees are counted as unresolved and not spawned; no asset falls back
    // to the default primitive, or to nothing.
    scene::Scene t;
    const Entity owner2 = t.create("Forest");
    const procgen::PcgSpawnStats bare = procgen::spawn_procedural_points(t, owner2, r);
    CHECK(bare.spawned == 16);
    CHECK(bare.unresolved == 4);
    graph::ProceduralResult untagged = r;
    for (auto& p : untagged.points) p.asset = 0;
    procgen::PcgSpawnOptions none;
    none.default_primitive = "sphere";
    CHECK(procgen::spawn_procedural_points(t, owner2, untagged, none).spawned == 20);
    none.default_primitive.clear();
    CHECK(procgen::spawn_procedural_points(t, owner2, untagged, none).spawned == 0);
}
