// SPDX-License-Identifier: Apache-2.0
// Spawning procedural graph points into a scene (ADR-2501).
#include "doctest.h"
#include "gamut/procgen/city.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/procgen/pcg.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <map>
#include <ostream>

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

TEST_CASE("pcg: ProceduralGraphComponent regenerates its points on load and when it changes") {
    // A 3x3 grid projected onto a flat surface at height 2, under an owner at x = 10.
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(3.0));
    g.node(grid)->inputs.set("count_z", Value(3.0));
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(grid, "points", project, "points"));
    REQUIRE(g.connect(project, "points", out, "points"));
    std::map<std::string, std::string, std::less<>> files{{"world/grid.vpcg", graph::serialize_graph(g)},
                                                          {"world/broken.vpcg", "{ not json"}};
    int loads = 0;
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view path) -> Result<std::string> {
        ++loads;
        const auto it = files.find(path);
        if (it == files.end()) return make_error(ErrorCode::NotFound, std::string(path));
        return it->second;
    };
    settings.surface = [](scene::Scene&) -> graph::SurfaceSampler {
        return [](float, float, graph::SurfaceHit& hit) {
            hit.height = 2.0f;
            return true;
        };
    };
    procgen::ProceduralGraphSystem sys(settings);

    scene::Scene s;
    const Entity owner = s.create("Scatter");
    s.world().get<scene::Transform>(owner)->position = {10, 0, 0};
    s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/grid.vpcg";
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().points == 9);
    auto kids = s.children(owner);
    REQUIRE(kids.size() == 9);
    for (const Entity k : kids) {
        CHECK(s.world().get<scene::TransientComponent>(k) != nullptr);
        CHECK(s.world().get<scene::MeshRendererComponent>(k)->primitive == "cube");
        const Vec3 at = s.world_matrix(k).transform_point({});
        CHECK(at.y == doctest::Approx(2.0f)); // projected in world space, placed in the owner's
    }
    const float first_x = s.world().get<scene::Transform>(kids.front())->position.x;
    CHECK(s.world_matrix(kids.front()).transform_point({}).x == doctest::Approx(first_x + 10.0f));
    // Nothing changed: no rebuild, and the graph is not read again.
    CHECK(sys.update(s) == 0);
    CHECK(loads == 1);
    CHECK(s.children(owner).size() == 9);

    // Saving keeps only the component; a loaded scene builds the points again.
    const json::Value doc = s.save();
    scene::Scene t;
    REQUIRE(t.load(doc).ok());
    Entity loaded{};
    t.world().each<procgen::ProceduralGraphComponent>([&](Entity e, procgen::ProceduralGraphComponent& c) {
        loaded = e;
        CHECK(c.graph == "world/grid.vpcg");
        CHECK(c.default_primitive == "cube");
    });
    REQUIRE(!loaded.is_null());
    CHECK(t.children(loaded).empty());
    CHECK(sys.update(t) == 1);
    CHECK(t.children(loaded).size() == 9);

    // Changing a setting replaces the points; disabling removes them.
    s.world().get<procgen::ProceduralGraphComponent>(owner)->default_primitive = "sphere";
    CHECK(sys.update(s) == 1);
    kids = s.children(owner);
    REQUIRE(kids.size() == 9);
    CHECK(s.world().get<scene::MeshRendererComponent>(kids.front())->primitive == "sphere");
    s.world().get<procgen::ProceduralGraphComponent>(owner)->enabled = false;
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owner).empty());
    s.world().get<procgen::ProceduralGraphComponent>(owner)->enabled = true;
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owner).size() == 9);

    // reload() reads the file again and rebuilds: the edited graph has 4 points.
    g.node(grid)->inputs.set("count_x", Value(2.0));
    g.node(grid)->inputs.set("count_z", Value(2.0));
    files["world/grid.vpcg"] = graph::serialize_graph(g);
    CHECK(sys.update(s) == 0);
    sys.reload();
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owner).size() == 4);

    // Missing and broken graphs are counted, logged and leave no points.
    const Entity missing = s.create("Missing");
    s.world().add<procgen::ProceduralGraphComponent>(missing).graph = "world/none.vpcg";
    const Entity broken = s.create("Broken");
    s.world().add<procgen::ProceduralGraphComponent>(broken).graph = "world/broken.vpcg";
    CHECK(sys.update(s) == 2);
    CHECK(sys.stats().failed == 2);
    CHECK(sys.stats().graphs == 3);
    CHECK(s.children(missing).empty());
    CHECK(s.children(broken).empty());
}

TEST_CASE("pcg: procedural_graph_directory_loader reads inside the assets folder only") {
    const auto loader = procgen::procedural_graph_directory_loader(std::filesystem::temp_directory_path());
    CHECK_FALSE(loader("../outside.vpcg").ok());
    CHECK_FALSE(loader("no_such_graph_here.vpcg").ok());
}

TEST_CASE("pcg: ProceduralGraphComponent follows its surface's revision (ADR-2504)") {
    graph::ScriptGraph g = graph::starter_procedural_graph();
    float ground = 0.0f;
    std::uint64_t revision = 1;
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view) -> Result<std::string> { return graph::serialize_graph(g); };
    settings.surface = [&](scene::Scene&) -> graph::SurfaceSampler {
        return [&](float, float, graph::SurfaceHit& hit) {
            hit.height = ground;
            return true;
        };
    };
    settings.surface_revision = [&](scene::Scene&) { return revision; };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity owner = s.create("Scatter");
    s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/g.vpcg";
    const Entity flat = s.create("Flat");
    auto& fc = s.world().add<procgen::ProceduralGraphComponent>(flat);
    fc.graph = "world/g.vpcg";
    fc.project = false;
    CHECK(sys.update(s) == 2);
    REQUIRE_FALSE(s.children(owner).empty());
    CHECK(sys.update(s) == 0);
    // The ground rises and its revision changes: only the projecting component rebuilds.
    ground = 3.0f;
    ++revision;
    CHECK(sys.update(s) == 1);
    CHECK(s.world_matrix(s.children(owner).front()).transform_point({}).y == doctest::Approx(3.0f));
    CHECK(sys.update(s) == 0);
}

TEST_CASE("pcg: spline nodes read scene splines and rebuild when the spline moves (ADR-2505)") {
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t posts = g.add_node("pcg.spline_sample");
    g.node(posts)->inputs.set("spline", Value(std::string("Road")));
    g.node(posts)->inputs.set("spacing", Value(5.0));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(posts, "points", out, "points"));
    graph::ScriptGraph plain = graph::starter_procedural_graph();

    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view path) -> Result<std::string> {
        return graph::serialize_graph(path == "world/posts.vpcg" ? g : plain);
    };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity road = s.create("Road");
    auto& sp = s.world().add<gameplay::SplineComponent>(road);
    sp.points = {{0, 0, 0}, {20, 0, 0}};
    sp.type = gameplay::SplineType::Linear;
    s.world().get<scene::Transform>(road)->position = {0, 0, 7};

    // The lookup flattens the spline to world space.
    graph::ProceduralSpline found;
    REQUIRE(procgen::scene_spline_lookup(s)("Road", found));
    REQUIRE(found.points.size() == 2);
    CHECK(found.points.front().z == doctest::Approx(7.0f));
    CHECK_FALSE(procgen::scene_spline_lookup(s)("River", found));

    const Entity owner = s.create("Posts");
    s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/posts.vpcg";
    const Entity other = s.create("Scatter");
    auto& oc = s.world().add<procgen::ProceduralGraphComponent>(other);
    oc.graph = "world/plain.vpcg";
    oc.project = false;
    CHECK(sys.update(s) == 2);
    CHECK(sys.stats().failed == 0);
    CHECK(s.children(owner).size() == 5); // 20 m every 5 m
    CHECK(s.world_matrix(s.children(owner).back()).transform_point({}).x == doctest::Approx(20.0f));
    CHECK(sys.update(s) == 0);

    // Moving the road rebuilds only the graph that reads it.
    const std::uint64_t before = procgen::scene_spline_revision(s);
    s.world().get<scene::Transform>(road)->position = {0, 0, -3};
    CHECK(procgen::scene_spline_revision(s) != before);
    CHECK(sys.update(s) == 1);
    CHECK(s.world_matrix(s.children(owner).front()).transform_point({}).z == doctest::Approx(-3.0f));
    s.world().get<gameplay::SplineComponent>(road)->points.push_back({20, 0, -10});
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owner).size() == 7);
    CHECK(sys.update(s) == 0);

    // A graph naming a spline that is gone fails cleanly.
    s.world().remove<gameplay::SplineComponent>(road);
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().failed == 1);
    CHECK(s.children(owner).empty());
}

TEST_CASE("pcg: Mesh Surface reads scene meshes and rebuilds when the mesh moves, not on its own spawns (ADR-2519)") {
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t moss = g.add_node("pcg.mesh_surface");
    g.node(moss)->inputs.set("mesh", Value(std::string("Rock")));
    g.node(moss)->inputs.set("count", Value(12.0));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(moss, "points", out, "points"));

    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view) -> Result<std::string> { return graph::serialize_graph(g); };
    int reads = 0;
    // A 2 x 2 floor quad at local y = 0 for every renderer (what runtime::static_mesh_data gives
    // for real meshes).
    settings.mesh_data = [&reads](scene::Scene&, Entity, graph::ProceduralMesh& local) {
        ++reads;
        local.positions = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}};
        local.indices = {0, 2, 1, 0, 3, 2};
        return true;
    };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity rock = s.create("Rock");
    s.world().add<scene::MeshRendererComponent>(rock).primitive = "cube";
    s.world().get<scene::Transform>(rock)->position = {10, 4, 0};

    graph::ProceduralMesh found;
    REQUIRE(procgen::scene_mesh_lookup(s, settings.mesh_data)("Rock", found));
    CHECK(found.positions.front().x == doctest::Approx(9.0f));
    CHECK(found.positions.front().y == doctest::Approx(4.0f));
    CHECK_FALSE(procgen::scene_mesh_lookup(s, settings.mesh_data)("Tree", found));
    CHECK_FALSE(procgen::scene_mesh_lookup(s, {})("Rock", found));

    const Entity owner = s.create("Moss");
    auto& pc = s.world().add<procgen::ProceduralGraphComponent>(owner);
    pc.graph = "world/moss.vpcg";
    pc.project = false;
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().failed == 0);
    REQUIRE(s.children(owner).size() == 12);
    for (const Entity child : s.children(owner)) {
        const Vec3 p = s.world_matrix(child).transform_point({});
        CHECK(p.y == doctest::Approx(4.0f));
        CHECK(std::abs(p.x - 10.0f) <= 1.0001f);
    }
    // The spawned cubes are MeshRenderers too, but transient: no rebuild loop.
    CHECK(sys.update(s) == 0);
    CHECK(sys.update(s) == 0);

    const std::uint64_t before = procgen::scene_mesh_revision(s);
    s.world().get<scene::Transform>(rock)->position = {0, 8, 0};
    CHECK(procgen::scene_mesh_revision(s) != before);
    CHECK(sys.update(s) == 1);
    CHECK(s.world_matrix(s.children(owner).front()).transform_point({}).y == doctest::Approx(8.0f));
    CHECK(sys.update(s) == 0);

    // A mesh that is gone fails cleanly.
    s.world().remove<scene::MeshRendererComponent>(rock);
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().failed == 1);
    CHECK(s.children(owner).empty());
    CHECK(reads > 0);
}

TEST_CASE("pcg: graphs rebuild only for edits to the splines and meshes they name (ADR-2680)") {
    const auto along = [](const char* spline) {
        graph::ScriptGraph g;
        g.domain = GraphDomain::Procedural;
        const std::uint32_t posts = g.add_node("pcg.spline_sample");
        g.node(posts)->inputs.set("spline", Value(std::string(spline)));
        g.node(posts)->inputs.set("spacing", Value(5.0));
        const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
        REQUIRE(g.connect(posts, "points", out, "points"));
        return g;
    };
    const auto on = [](const char* mesh) {
        graph::ScriptGraph g;
        g.domain = GraphDomain::Procedural;
        const std::uint32_t moss = g.add_node("pcg.mesh_surface");
        g.node(moss)->inputs.set("mesh", Value(std::string(mesh)));
        g.node(moss)->inputs.set("count", Value(4.0));
        const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
        REQUIRE(g.connect(moss, "points", out, "points"));
        return g;
    };
    const std::map<std::string, graph::ScriptGraph> graphs{{"road.vpcg", along("Road")},
                                                           {"river.vpcg", along("River")},
                                                           {"rock.vpcg", on("Rock")},
                                                           {"hull.vpcg", on("Hull")}};
    CHECK(graph::procedural_graph_spline_names(graphs.at("road.vpcg")) == std::vector<std::string>{"Road"});
    CHECK(graph::procedural_graph_mesh_names(graphs.at("road.vpcg")).empty());
    CHECK(graph::procedural_graph_mesh_names(graphs.at("hull.vpcg")) == std::vector<std::string>{"Hull"});

    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view path) -> Result<std::string> {
        return graph::serialize_graph(graphs.at(std::string(path)));
    };
    settings.mesh_data = [](scene::Scene&, Entity, graph::ProceduralMesh& local) {
        local.positions = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}};
        local.indices = {0, 2, 1, 0, 3, 2};
        return true;
    };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const auto spline = [&](const char* name, float z) {
        const Entity e = s.create(name);
        auto& sp = s.world().add<gameplay::SplineComponent>(e);
        sp.points = {{0, 0, z}, {20, 0, z}};
        sp.type = gameplay::SplineType::Linear;
        return e;
    };
    const auto mesh = [&](const char* name, float x) {
        const Entity e = s.create(name);
        s.world().add<scene::MeshRendererComponent>(e).primitive = "cube";
        s.world().get<scene::Transform>(e)->position = {x, 0, 0};
        return e;
    };
    const Entity road = spline("Road", 0.0f);
    const Entity river = spline("River", 30.0f);
    const Entity rock = mesh("Rock", 50.0f);
    const Entity hull = mesh("Hull", -50.0f);
    std::map<std::string, Entity> owners;
    for (const auto& [path, g] : graphs) {
        const Entity o = s.create(path);
        auto& c = s.world().add<procgen::ProceduralGraphComponent>(o);
        c.graph = path;
        c.project = false;
        owners[path] = o;
    }
    CHECK(sys.update(s) == 4);
    CHECK(sys.stats().failed == 0);
    CHECK(sys.update(s) == 0);

    const std::vector<std::string> road_only{"Road"};
    const std::uint64_t road_rev = procgen::scene_spline_revision(s, road_only);
    const std::uint64_t all_rev = procgen::scene_spline_revision(s);
    const auto first_z = [&](const std::string& path) {
        return s.world_matrix(s.children(owners.at(path)).front()).transform_point({}).z;
    };

    // The river moves: the road's graph and revision stay, only the river's graph rebuilds.
    s.world().get<scene::Transform>(river)->position = {0, 0, 5};
    CHECK(procgen::scene_spline_revision(s) != all_rev);
    CHECK(procgen::scene_spline_revision(s, road_only) == road_rev);
    CHECK(sys.update(s) == 1);
    CHECK(first_z("river.vpcg") == doctest::Approx(35.0f));
    CHECK(sys.update(s) == 0);
    // The road gains a point: only the road's graph rebuilds.
    s.world().get<gameplay::SplineComponent>(road)->points.push_back({20, 0, -10});
    CHECK(procgen::scene_spline_revision(s, road_only) != road_rev);
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owners.at("road.vpcg")).size() == 7);

    // Meshes likewise: moving the hull rebuilds the hull's graph and not the rock's.
    s.world().get<scene::Transform>(hull)->position = {-60, 0, 0};
    CHECK(sys.update(s) == 1);
    CHECK(std::abs(s.world_matrix(s.children(owners.at("hull.vpcg")).front()).transform_point({}).x + 60.0f) <=
          1.0001f);
    s.world().get<scene::Transform>(rock)->position = {40, 0, 0};
    CHECK(sys.update(s) == 1);
    CHECK(std::abs(s.world_matrix(s.children(owners.at("rock.vpcg")).front()).transform_point({}).x - 40.0f) <=
          1.0001f);

    // A new entity taking a name a graph reads counts as an edit of that name; renaming one away
    // does too.
    const Entity second = spline("River", 60.0f);
    CHECK(sys.update(s) == 1);
    s.world().get<scene::Name>(second)->value = "Canal";
    CHECK(sys.update(s) == 1);
    // Unrelated splines and meshes rebuild nothing.
    (void)spline("Path", 90.0f);
    (void)mesh("Crate", 0.0f);
    CHECK(sys.update(s) == 0);
    // Removing a named mesh fails only its reader.
    s.world().remove<scene::MeshRendererComponent>(rock);
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().failed == 1);
    CHECK(s.children(owners.at("rock.vpcg")).empty());
    CHECK(s.children(owners.at("hull.vpcg")).size() == 4);
}

TEST_CASE("pcg: Procedural Volume components feed Volume Sampler, save with the scene, and rebuild only their readers "
          "(ADR-2681)") {
    const auto fill = [](const char* volume) {
        graph::ScriptGraph g;
        g.domain = GraphDomain::Procedural;
        const std::uint32_t s = g.add_node("pcg.volume_sample");
        g.node(s)->inputs.set("volume", Value(std::string(volume)));
        g.node(s)->inputs.set("spacing", Value(2.0));
        const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
        REQUIRE(g.connect(s, "points", out, "points"));
        return g;
    };
    const std::map<std::string, graph::ScriptGraph> graphs{{"cloud.vpcg", fill("Cloud")}, {"orb.vpcg", fill("Orb")}};
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view path) -> Result<std::string> {
        return graph::serialize_graph(graphs.at(std::string(path)));
    };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity cloud = s.create("Cloud");
    auto& box = s.world().add<procgen::ProceduralVolumeComponent>(cloud);
    box.size = {9, 1, 9}; // x, z -4..4 every 2 m, y 0: 25 points
    s.world().get<scene::Transform>(cloud)->position = {100, 0, 0};
    const Entity orb = s.create("Orb");
    auto& ball = s.world().add<procgen::ProceduralVolumeComponent>(orb);
    ball.shape = procgen::ProceduralVolumeShape::Sphere;
    ball.size = {4.5f, 4.5f, 4.5f}; // r 2.25: the 7 lattice points at 0 and +-2 on one axis
    std::map<std::string, Entity> owners;
    for (const auto& [path, g] : graphs) {
        const Entity o = s.create(path);
        auto& c = s.world().add<procgen::ProceduralGraphComponent>(o);
        c.graph = path;
        c.project = false;
        owners[path] = o;
    }
    CHECK(sys.update(s) == 2);
    CHECK(sys.stats().failed == 0);
    CHECK(s.children(owners.at("cloud.vpcg")).size() == 25);
    CHECK(s.children(owners.at("orb.vpcg")).size() == 7);
    for (const Entity p : s.children(owners.at("cloud.vpcg")))
        CHECK(std::abs(s.world_matrix(p).transform_point({}).x - 100.0f) <= 4.0f);
    CHECK(sys.update(s) == 0);

    // Moving and stretching the cloud rebuilds the cloud's graph only.
    const std::vector<std::string> orb_only{"Orb"};
    const std::uint64_t orb_rev = procgen::scene_volume_revision(s, orb_only);
    const std::uint64_t all_rev = procgen::scene_volume_revision(s);
    s.world().get<scene::Transform>(cloud)->scale = {2, 1, 1};
    CHECK(procgen::scene_volume_revision(s) != all_rev);
    CHECK(procgen::scene_volume_revision(s, orb_only) == orb_rev);
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owners.at("cloud.vpcg")).size() == 9u * 5u); // x -8..8
    CHECK(sys.update(s) == 0);
    // Changing the orb's shape rebuilds the orb's graph: a box of the same size keeps 27 points.
    s.world().get<procgen::ProceduralVolumeComponent>(orb)->shape = procgen::ProceduralVolumeShape::Box;
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owners.at("orb.vpcg")).size() == 27);
    // A volume with no size fails its graph with a warning rather than spawning anything.
    s.world().get<procgen::ProceduralVolumeComponent>(orb)->size = {4, 0, 4};
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().failed == 1);
    CHECK(s.children(owners.at("orb.vpcg")).empty());

    // The component saves and loads with the scene; the spawned points do not.
    s.world().get<procgen::ProceduralVolumeComponent>(orb)->shape = procgen::ProceduralVolumeShape::Sphere;
    s.world().get<procgen::ProceduralVolumeComponent>(orb)->size = {3, 5, 7};
    scene::Scene copy;
    REQUIRE(copy.load(s.save()));
    const Entity loaded = copy.find_by_name("Orb");
    REQUIRE(loaded != scene::kNullEntity);
    const auto* v = copy.world().get<procgen::ProceduralVolumeComponent>(loaded);
    REQUIRE(v);
    CHECK(v->shape == procgen::ProceduralVolumeShape::Sphere);
    CHECK(v->size == Vec3{3, 5, 7});
    CHECK(copy.children(copy.find_by_name("orb.vpcg")).empty());

    // A transient entity (a spawned point) is not a volume, and unknown names are not found.
    graph::ProceduralVolume out;
    const auto lookup = procgen::scene_volume_lookup(s);
    CHECK(lookup("Orb", out));
    CHECK(out.sphere);
    CHECK_FALSE(lookup("Nowhere", out));
    const Entity ghost = s.create("Ghost");
    s.world().add<procgen::ProceduralVolumeComponent>(ghost);
    s.world().add<scene::TransientComponent>(ghost);
    CHECK_FALSE(lookup("Ghost", out));
}

TEST_CASE("pcg: rebuilds spread over updates within a budget, fairly, and wait for a surface to settle (ADR-2687)") {
    graph::ScriptGraph g = graph::starter_procedural_graph();
    float ground = 0.0f;
    std::uint64_t revision = 1;
    double clock = 0.0;
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view) -> Result<std::string> { return graph::serialize_graph(g); };
    settings.surface = [&](scene::Scene&) -> graph::SurfaceSampler {
        return [&](float, float, graph::SurfaceHit& hit) {
            hit.height = ground;
            return true;
        };
    };
    settings.surface_revision = [&](scene::Scene&) { return revision; };
    settings.rebuild_budget_seconds = 0.5;
    settings.clock = [&] { return clock += 1.0; }; // every rebuild overruns the budget
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    std::vector<Entity> owners;
    for (const char* name : {"A", "B", "C"}) {
        const Entity e = s.create(name);
        s.world().add<procgen::ProceduralGraphComponent>(e).graph = "world/g.vpcg";
        owners.push_back(e);
    }
    // One rebuild per update; the others keep waiting (and are counted).
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().pending == 2);
    CHECK_FALSE(s.children(owners[0]).empty());
    CHECK(s.children(owners[1]).empty());
    // A keeps changing, but B and C have waited longer and go first.
    s.world().get<procgen::ProceduralGraphComponent>(owners[0])->seed = 1;
    CHECK(sys.update(s) == 1);
    CHECK_FALSE(s.children(owners[1]).empty());
    s.world().get<procgen::ProceduralGraphComponent>(owners[0])->seed = 2;
    CHECK(sys.update(s) == 1);
    CHECK_FALSE(s.children(owners[2]).empty());
    CHECK(sys.stats().pending == 1);
    CHECK(sys.update(s) == 1); // A, with seed 2
    CHECK(sys.stats().pending == 0);
    CHECK(sys.update(s) == 0);

    // No budget: everything at once, as before.
    procgen::ProceduralGraphSettings all = settings;
    all.rebuild_budget_seconds = 0;
    procgen::ProceduralGraphSystem unlimited(all);
    scene::Scene t;
    for (int i = 0; i < 4; ++i)
        t.world().add<procgen::ProceduralGraphComponent>(t.create("G")).graph = "world/g.vpcg";
    CHECK(unlimited.update(t) == 4);
    CHECK(unlimited.stats().pending == 0);

    // Settling: while the ground changes every update, projecting components keep their old
    // points; a flat one still follows its own edits; after 3 still updates they rebuild once.
    procgen::ProceduralGraphSettings settle = all;
    settle.surface_settle_updates = 3;
    procgen::ProceduralGraphSystem sculpt(settle);
    scene::Scene u;
    const Entity hill = u.create("Hill");
    u.world().add<procgen::ProceduralGraphComponent>(hill).graph = "world/g.vpcg";
    const Entity flat = u.create("Flat");
    auto& fc = u.world().add<procgen::ProceduralGraphComponent>(flat);
    fc.graph = "world/g.vpcg";
    fc.project = false;
    CHECK(sculpt.update(u) == 2); // the first update builds at once
    const auto height = [&] { return u.world_matrix(u.children(hill).front()).transform_point({}).y; };
    CHECK(height() == doctest::Approx(0.0f));
    for (int stroke = 1; stroke <= 5; ++stroke) {
        ground = static_cast<float>(stroke);
        ++revision;
        u.world().get<procgen::ProceduralGraphComponent>(flat)->seed = static_cast<std::uint32_t>(stroke);
        CHECK(sculpt.update(u) == 1); // the flat component only
        CHECK(sculpt.stats().pending == 1);
        CHECK(height() == doctest::Approx(0.0f));
    }
    CHECK(sculpt.update(u) == 0); // held still for 1 update
    CHECK(sculpt.update(u) == 0); // 2
    CHECK(sculpt.stats().pending == 1);
    CHECK(sculpt.update(u) == 1); // 3: rebuilt on the final ground
    CHECK(sculpt.stats().pending == 0);
    CHECK(height() == doctest::Approx(5.0f));
    CHECK(sculpt.update(u) == 0);
}

TEST_CASE(
    "pcg: procedural_volume_outline draws a box's edges and a sphere's three ellipses in world space (ADR-2688)") {
    procgen::ProceduralVolumeComponent v;
    v.size = {2, 4, 6};
    const math::Mat4 at = math::Mat4::translation({10, 0, 0});
    std::vector<std::pair<math::Vec3, math::Vec3>> lines;
    CHECK(procgen::procedural_volume_outline(v, at, lines) == 12);
    for (const auto& [a, b] : lines) {
        for (const math::Vec3& p : {a, b}) {
            CHECK(std::abs(p.x - 10.0f) == doctest::Approx(1.0f));
            CHECK(std::abs(p.y) == doctest::Approx(2.0f));
            CHECK(std::abs(p.z) == doctest::Approx(3.0f));
        }
    }
    v.shape = procgen::ProceduralVolumeShape::Sphere;
    lines.clear();
    CHECK(procgen::procedural_volume_outline(v, at, lines, 16) == 48);
    for (const auto& [a, b] : lines) {
        const math::Vec3 q{(a.x - 10.0f) / 1.0f, a.y / 2.0f, a.z / 3.0f};
        CHECK(q.x * q.x + q.y * q.y + q.z * q.z == doctest::Approx(1.0f).epsilon(1e-4));
    }
    // Each ellipse closes on itself.
    CHECK(lines[15].second.x == doctest::Approx(lines[0].first.x));
    CHECK(lines[15].second.y == doctest::Approx(lines[0].first.y));
    CHECK(lines[15].second.z == doctest::Approx(lines[0].first.z));
    v.size = {0, 1, 1};
    CHECK(procgen::procedural_volume_outline(v, at, lines) == 0);
    v.size = {std::numeric_limits<float>::quiet_NaN(), 1, 1};
    CHECK(procgen::procedural_volume_outline(v, at, lines) == 0);
}

// ADR-2702: an edited prefab's objects are spawned again from the new version; the rest are kept.
TEST_CASE("pcg: a changed prefab respawns only its objects") {
    procgen::register_components();
    scene::Scene src;
    const Entity root = src.create("Tree");
    (void)src.create("Leaves", root);
    scene::Prefab tree = scene::make_prefab(src, root);
    const Uuid tree_id = Uuid::generate();
    // Six trees and six rocks.
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const auto grid_of = [&](float x) {
        const std::uint32_t grid = g.add_node("pcg.grid");
        g.node(grid)->inputs.set("count_x", json::Value(3.0));
        g.node(grid)->inputs.set("count_z", json::Value(2.0));
        g.node(grid)->inputs.set("origin",
                                 json::Value(json::Array{json::Value(x), json::Value(0.0), json::Value(0.0)}));
        return grid;
    };
    const std::uint32_t trees = g.add_node("pcg.asset");
    g.node(trees)->inputs.set("asset", json::Value("prefabs/tree.vprefab"));
    const std::uint32_t rocks = g.add_node("pcg.asset");
    g.node(rocks)->inputs.set("asset", json::Value("prefabs/rock.vprefab"));
    REQUIRE(g.connect(grid_of(0.0f), "points", trees, "points"));
    REQUIRE(g.connect(grid_of(20.0f), "points", rocks, "points"));
    const std::uint32_t merge = g.add_node("pcg.merge");
    REQUIRE(g.connect(trees, "points", merge, "a"));
    REQUIRE(g.connect(rocks, "points", merge, "b"));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(merge, "points", out, "points"));
    const Uuid rock_id = Uuid::generate();
    scene::Scene rsrc;
    const scene::Prefab rock = scene::make_prefab(rsrc, rsrc.create("Rock"));
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view) -> Result<std::string> { return graph::serialize_graph(g); };
    settings.resolve = [&](std::string_view path) {
        return path == "prefabs/tree.vprefab" ? tree_id : path == "prefabs/rock.vprefab" ? rock_id : Uuid{};
    };
    settings.prefabs = [&](const Uuid& id) -> Result<scene::Prefab> {
        if (id == tree_id) return tree;
        if (id == rock_id) return rock;
        return make_error(ErrorCode::NotFound, "no such prefab");
    };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity owner = s.create("Grove");
    s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/g.vpcg";
    REQUIRE(sys.update(s) == 1);
    REQUIRE(sys.stats().points == 12);
    const auto kids_named = [&](std::string_view child) {
        std::vector<Entity> v;
        for (const Entity e : s.children(owner))
            for (const Entity c : s.children(e))
                if (s.world().get<scene::Name>(c)->value == child) v.push_back(e);
        return v;
    };
    const std::vector<Entity> before = s.children(owner);
    REQUIRE(kids_named("Leaves").size() == 6);

    // Nothing changed: no rebuild.
    CHECK(sys.update(s) == 0);
    // An unrelated file changed: a rebuild that keeps every object.
    const std::vector<std::string> other{"prefabs/bench.vprefab"};
    sys.assets_changed(other);
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().reused == 12);
    CHECK(s.children(owner) == before);

    // The tree prefab gains a trunk: its six objects are spawned again from the new version, the
    // rocks are kept.
    (void)src.create("Trunk", root);
    tree = scene::make_prefab(src, root);
    const std::vector<std::string> edited{"prefabs/tree.vprefab"};
    sys.assets_changed(edited);
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().points == 12);
    CHECK(sys.stats().reused == 6);
    CHECK(kids_named("Trunk").size() == 6);
    CHECK(kids_named("Leaves").size() == 6);
    std::size_t kept = 0;
    for (const Entity e : s.children(owner))
        kept += std::count(before.begin(), before.end(), e);
    CHECK(kept == 6);
    for (const Entity e : kids_named("Trunk"))
        CHECK(std::count(before.begin(), before.end(), e) == 0);
    // Later rebuilds keep the new objects.
    const std::vector<Entity> after = s.children(owner);
    sys.reload();
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().reused == 12);
    CHECK(s.children(owner) == after);
}

TEST_CASE("pcg: rebuilds keep the objects of surviving points and move them (ADR-2693)") {
    graph::ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", json::Value(10.0));
    g.node(grid)->inputs.set("count_z", json::Value(10.0));
    const std::uint32_t keep = g.add_node("pcg.random");
    g.node(keep)->inputs.set("keep", json::Value(1.0));
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(grid, "points", keep, "points"));
    REQUIRE(g.connect(keep, "inside", project, "points"));
    REQUIRE(g.connect(project, "points", out, "points"));
    float ground = 0.0f;
    std::uint64_t revision = 1;
    procgen::ProceduralGraphSettings settings;
    settings.loader = [&](std::string_view) -> Result<std::string> { return graph::serialize_graph(g); };
    settings.surface = [&](scene::Scene&) -> graph::SurfaceSampler {
        return [&](float, float, graph::SurfaceHit& hit) {
            hit.height = ground;
            return true;
        };
    };
    settings.surface_revision = [&](scene::Scene&) { return revision; };
    procgen::ProceduralGraphSystem sys(settings);
    scene::Scene s;
    const Entity owner = s.create("Scatter");
    const Entity keepsake = s.create("Keepsake", owner); // authored children are never touched
    s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/g.vpcg";
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().points == 100);
    CHECK(sys.stats().reused == 0);
    const auto by_seed = [&] {
        std::map<std::uint32_t, Entity> m;
        for (const Entity e : s.children(owner))
            if (const auto* pd = s.world().get<procgen::ProceduralPointComponent>(e)) m[pd->seed] = e;
        return m;
    };
    const auto first = by_seed();
    REQUIRE(first.size() == 100);

    // The ground rises: every object is kept and moved up.
    ground = 2.0f;
    ++revision;
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().reused == 100);
    CHECK(by_seed() == first);
    for (const auto& [seed, e] : first)
        CHECK(s.world_matrix(e).transform_point({}).y == doctest::Approx(2.0f));

    // The graph keeps about half: survivors keep their entities, the rest are destroyed.
    g.node(keep)->inputs.set("keep", json::Value(0.5));
    sys.reload();
    CHECK(sys.update(s) == 1);
    const auto half = by_seed();
    CHECK(half.size() > 20);
    CHECK(half.size() < 80);
    CHECK(sys.stats().reused == half.size());
    for (const auto& [seed, e] : half) {
        REQUIRE(first.contains(seed));
        CHECK(first.at(seed) == e);
    }
    std::size_t alive = 0;
    for (const auto& [seed, e] : first)
        alive += s.world().alive(e) ? 1 : 0;
    CHECK(alive == half.size());
    CHECK(s.children(owner).size() == half.size() + 1);
    CHECK(s.world().alive(keepsake));
    // Names follow the new point order.
    for (const Entity e : s.children(owner))
        if (const auto* pd = s.world().get<procgen::ProceduralPointComponent>(e))
            CHECK(s.world().get<scene::Name>(e)->value == std::format("Point {}", pd->index));

    // Back to all: the kept half stays, the other half is spawned again.
    g.node(keep)->inputs.set("keep", json::Value(1.0));
    sys.reload();
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().reused == half.size());
    CHECK(sys.stats().points == 100);

    // A different asset is not the same object: everything is spawned again.
    s.world().get<procgen::ProceduralGraphComponent>(owner)->default_primitive = "sphere";
    CHECK(sys.update(s) == 1);
    CHECK(sys.stats().reused == 0);
    CHECK(sys.stats().points == 100);

    // A graph that fails clears the objects.
    g.node(keep)->inputs.set("keep", json::Value(2.0));
    sys.reload();
    CHECK(sys.update(s) == 1);
    CHECK(s.children(owner).size() == 1);
}
