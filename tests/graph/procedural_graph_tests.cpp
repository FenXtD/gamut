// SPDX-License-Identifier: Apache-2.0
// Procedural content graphs (ADR-2501): sources, filters, determinism, limits and the file format.
#include "gamut/graph/procedural_graph.hpp"

#include "doctest.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>
#include <ostream> // doctest prints std::string_view operands through operator<< (MSVC 14.52)

using namespace gamut;
using graph::GraphDomain;
using graph::ProceduralPoint;
using graph::ScriptGraph;
using json::Value;
using math::Vec3;

namespace {

Value vec(double x, double y, double z) { return Value(json::Array{Value(x), Value(y), Value(z)}); }

ScriptGraph procedural() {
    ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    return g;
}

// source -> ... -> Output; returns the Output node's id.
std::uint32_t output_from(ScriptGraph& g, std::uint32_t node, std::string_view pin = "points") {
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(node, pin, out, "points"));
    return out;
}

float min_distance(const std::vector<ProceduralPoint>& pts) {
    float best = 1e30f;
    for (std::size_t i = 0; i < pts.size(); ++i)
        for (std::size_t j = i + 1; j < pts.size(); ++j) best = std::min(best, math::length(pts[i].position - pts[j].position));
    return best;
}

// A hill: y = 10 - 0.1 r^2 inside r < 10, nothing outside (like the edge of a terrain).
graph::SurfaceSampler hill() {
    return [](float x, float z, graph::SurfaceHit& hit) {
        const float r2 = x * x + z * z;
        if (r2 >= 100.0f) return false;
        hit.height = 10.0f - 0.1f * r2;
        hit.normal = math::normalize(Vec3{0.2f * x, 1.0f, 0.2f * z});
        return true;
    };
}

// Flat ground at y = 2 inside r < 15.
graph::SurfaceSampler plateau() {
    return [](float x, float z, graph::SurfaceHit& hit) {
        if (x * x + z * z >= 225.0f) return false;
        hit.height = 2.0f;
        return true;
    };
}

} // namespace

TEST_CASE("pcg: every node type is unique, has a tooltip and is found through the shared library") {
    std::set<std::string> seen;
    for (const graph::NodeDesc& d : graph::procedural_node_library()) {
        CAPTURE(d.type);
        CHECK(d.type.starts_with("pcg."));
        CHECK(seen.insert(d.type).second);
        CHECK_FALSE(d.tooltip.empty());
        CHECK(graph::find_node_desc(d.type, GraphDomain::Procedural) == &d);
        CHECK(graph::find_node_desc(d.type) == &d);
        CHECK(graph::find_node_desc(d.type, GraphDomain::Script) == nullptr);
    }
    CHECK(graph::node_library(GraphDomain::Procedural).size() == graph::procedural_node_library().size());
    {
        graph::PinType t = graph::PinType::Any;
        REQUIRE(graph::parse_pin_type("points", t));
        CHECK(t == graph::PinType::Points);
        CHECK(graph::pin_types_compatible(graph::PinType::Points, graph::PinType::Points, GraphDomain::Procedural));
        CHECK_FALSE(graph::pin_types_compatible(graph::PinType::Number, graph::PinType::Points, GraphDomain::Procedural));
        CHECK_FALSE(graph::pin_types_compatible(graph::PinType::Any, graph::PinType::Number, GraphDomain::Procedural));
    }
}

TEST_CASE("pcg: a grid is centred on its origin and jitter stays within the spacing") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("origin", vec(100, 5, -50));
    g.node(grid)->inputs.set("count_x", Value(4.0));
    g.node(grid)->inputs.set("count_z", Value(3.0));
    g.node(grid)->inputs.set("spacing", Value(2.0));
    output_from(g, grid);
    const auto r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 12);
    Vec3 sum{};
    for (const auto& p : r.points) sum += p.position;
    const Vec3 mean = sum / 12.0f;
    CHECK(mean.x == doctest::Approx(100.0f));
    CHECK(mean.y == doctest::Approx(5.0f));
    CHECK(mean.z == doctest::Approx(-50.0f));
    CHECK(r.points.front().position.x == doctest::Approx(97.0f));
    CHECK(r.points.back().position.z == doctest::Approx(-48.0f));
    CHECK(min_distance(r.points) == doctest::Approx(2.0f));

    g.node(grid)->inputs.set("jitter", Value(0.5));
    const auto j = graph::evaluate_procedural_graph(g);
    REQUIRE(j.points.size() == 12);
    float moved = 0.0f;
    for (std::size_t i = 0; i < 12; ++i) {
        const Vec3 d = j.points[i].position - r.points[i].position;
        CHECK(std::abs(d.x) <= 0.5f);
        CHECK(std::abs(d.z) <= 0.5f);
        CHECK(d.y == 0.0f);
        moved = std::max(moved, std::abs(d.x) + std::abs(d.z));
    }
    CHECK(moved > 0.1f);
}

TEST_CASE("pcg: Poisson disc keeps points radius apart, fills the area and repeats for a seed") {
    ScriptGraph g = procedural();
    const std::uint32_t fill = g.add_node("pcg.poisson");
    g.node(fill)->inputs.set("size", vec(40, 0, 30));
    g.node(fill)->inputs.set("radius", Value(2.0));
    output_from(g, fill);
    graph::ProceduralContext ctx;
    ctx.seed = 7;
    const auto a = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(a.ok(), a.error_text());
    CHECK(min_distance(a.points) >= 2.0f - 1e-4f);
    // Bridson's sets reach about 0.55-0.7 of the hexagonal packing (1200 m^2 / (0.866 * 4) = 346).
    MESSAGE("poisson points: ", a.points.size());
    CHECK(a.points.size() > 160);
    CHECK(a.points.size() < 346);
    for (const auto& p : a.points) {
        CHECK(std::abs(p.position.x) <= 20.0f);
        CHECK(std::abs(p.position.z) <= 15.0f);
    }
    const auto b = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE(b.points.size() == a.points.size());
    for (std::size_t i = 0; i < a.points.size(); ++i) CHECK(b.points[i].position == a.points[i].position);
    ctx.seed = 8;
    const auto c = graph::evaluate_procedural_graph(g, ctx);
    CHECK(c.points.front().position != a.points.front().position);

    g.node(fill)->inputs.set("max_points", Value(25.0));
    CHECK(graph::evaluate_procedural_graph(g, ctx).points.size() == 25);
}

TEST_CASE("pcg: Project drops points onto the surface, reports misses and filters split by slope and height") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(25.0));
    g.node(grid)->inputs.set("count_z", Value(25.0));
    g.node(grid)->inputs.set("spacing", Value(1.0));
    g.node(grid)->inputs.set("origin", vec(0, 50, 0));
    const std::uint32_t project = g.add_node("pcg.project");
    g.node(project)->inputs.set("offset", Value(0.25));
    REQUIRE(g.connect(grid, "points", project, "points"));
    const std::uint32_t slope = g.add_node("pcg.filter_slope");
    g.node(slope)->inputs.set("max_degrees", Value(45.3)); // r = 5 is exactly 45 degrees; the next grid radius is 45.6
    REQUIRE(g.connect(project, "points", slope, "points"));
    const std::uint32_t out = output_from(g, slope, "inside");

    graph::ProceduralContext ctx;
    ctx.surface = hill();
    const auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    // 45 degrees: |grad| = 0.2 r = 1 at r = 5.
    REQUIRE_FALSE(r.points.empty());
    for (const auto& p : r.points) {
        const float rr = std::sqrt(p.position.x * p.position.x + p.position.z * p.position.z);
        CHECK(rr <= 5.0f + 1e-4f);
        CHECK(p.position.y == doctest::Approx(10.0f - 0.1f * rr * rr + 0.25f).epsilon(1e-4));
        CHECK(p.normal.y >= std::cos(math::radians(45.0f)) - 1e-4f);
    }
    // 81 grid points lie within r <= 5 (the 9x9 block has 81, minus corners beyond 5, plus axis points).
    std::size_t expected = 0;
    for (int z = -12; z <= 12; ++z)
        for (int x = -12; x <= 12; ++x)
            if (x * x + z * z <= 25) ++expected;
    CHECK(r.points.size() == expected);

    // Missed points: everything at r >= 10.
    g.disconnect_input(out, "points");
    REQUIRE(g.connect(project, "missed", out, "points"));
    const auto missed = graph::evaluate_procedural_graph(g, ctx);
    std::size_t outside = 0;
    for (int z = -12; z <= 12; ++z)
        for (int x = -12; x <= 12; ++x)
            if (x * x + z * z >= 100) ++outside;
    CHECK(missed.points.size() == outside);
    for (const auto& p : missed.points) CHECK(p.position.y == 50.0f);

    // Height filter: the top of the hill.
    const std::uint32_t height = g.add_node("pcg.filter_height");
    g.node(height)->inputs.set("min", Value(9.0));
    g.node(height)->inputs.set("max", Value(20.0));
    REQUIRE(g.connect(project, "points", height, "points"));
    g.disconnect_input(out, "points");
    REQUIRE(g.connect(height, "inside", out, "points"));
    const auto top = graph::evaluate_procedural_graph(g, ctx);
    for (const auto& p : top.points) CHECK(p.position.y >= 9.0f);
    std::size_t above = 0;
    for (int z = -12; z <= 12; ++z)
        for (int x = -12; x <= 12; ++x)
            if (10.25f - 0.1f * static_cast<float>(x * x + z * z) >= 9.0f && x * x + z * z < 100) ++above;
    CHECK(top.points.size() == above);

    // Without a surface Project keeps heights and gives up normals.
    const auto flat = graph::evaluate_procedural_graph(g);
    REQUIRE(flat.ok());
    CHECK(flat.points.empty()); // y = 50.25 is above the height filter
}

TEST_CASE("pcg: a point's random choices survive upstream filtering, so editing one branch does not reshuffle another") {
    // Grid -> Random Keep -> Transform -> Output, then insert a Box Filter before Random Keep:
    // every point that survives both graphs has the same yaw and scale and the same keep decision.
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(30.0));
    g.node(grid)->inputs.set("count_z", Value(30.0));
    const std::uint32_t keep = g.add_node("pcg.random");
    g.node(keep)->inputs.set("keep", Value(0.3));
    const std::uint32_t turn = g.add_node("pcg.transform");
    g.node(turn)->inputs.set("scale_min", Value(0.5));
    g.node(turn)->inputs.set("scale_max", Value(2.0));
    REQUIRE(g.connect(grid, "points", keep, "points"));
    REQUIRE(g.connect(keep, "inside", turn, "points"));
    const std::uint32_t out = output_from(g, turn);
    const auto before = graph::evaluate_procedural_graph(g);
    REQUIRE(before.ok());
    const double kept = static_cast<double>(before.points.size()) / 900.0;
    CHECK(kept == doctest::Approx(0.3).epsilon(0.2));

    const std::uint32_t box = g.add_node("pcg.bounds");
    g.node(box)->inputs.set("size", vec(30, 10, 30));
    REQUIRE(g.connect(grid, "points", box, "points"));
    REQUIRE(g.connect(box, "inside", keep, "points"));
    const auto after = graph::evaluate_procedural_graph(g);
    REQUIRE(after.ok());
    REQUIRE_FALSE(after.points.empty());
    std::size_t matched = 0;
    for (const auto& p : after.points) {
        CHECK(std::abs(p.position.x) <= 15.0f);
        const auto it = std::find_if(before.points.begin(), before.points.end(), [&](const ProceduralPoint& q) { return q.seed == p.seed; });
        REQUIRE(it != before.points.end());
        CHECK(it->yaw == p.yaw);
        CHECK(it->scale == p.scale);
        CHECK(p.scale >= 0.5f);
        CHECK(p.scale <= 2.0f);
        CHECK(p.yaw >= 0.0f);
        CHECK(p.yaw <= math::kTau);
        ++matched;
    }
    // And every point of `before` inside the box is still there.
    const auto inside = std::count_if(before.points.begin(), before.points.end(),
                                      [](const ProceduralPoint& p) { return std::abs(p.position.x) <= 15.0f && std::abs(p.position.z) <= 15.0f; });
    CHECK(matched == static_cast<std::size_t>(inside));
    (void)out;
}

// ADR-2705: Set Attribute's layer source reads the paint under each point from the surface.
TEST_CASE("pcg: Set Attribute reads terrain paint layers") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(10.0));
    g.node(grid)->inputs.set("count_z", Value(1.0));
    g.node(grid)->inputs.set("spacing", Value(1.0));
    const std::uint32_t rock = g.add_node("pcg.set_attribute");
    g.node(rock)->inputs.set("name", Value("rock"));
    g.node(rock)->inputs.set("source", Value("layer"));
    g.node(rock)->inputs.set("layer", Value(3.0));
    const std::uint32_t keep = g.add_node("pcg.filter_attribute");
    g.node(keep)->inputs.set("name", Value("rock"));
    g.node(keep)->inputs.set("min", Value(0.5));
    g.node(keep)->inputs.set("max", Value(1.0));
    REQUIRE(g.connect(grid, "points", rock, "points"));
    REQUIRE(g.connect(rock, "points", keep, "points"));
    output_from(g, keep, "inside");
    graph::ProceduralContext ctx;
    // Layer 3 fades in along +X: 0 at x = -4.5, 1 at x = 4.5; off the terrain past x = 4.
    ctx.surface = [](float x, float, graph::SurfaceHit& h) {
        if (x > 4.0f) return false;
        h.has_layers = true;
        h.layers[3] = (x + 4.5f) / 9.0f;
        h.layers[0] = 1.0f - h.layers[3];
        return true;
    };
    const auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    // x = 0.5 .. 3.5 have at least half rock; 4.5 is off the terrain (weight 0).
    REQUIRE(r.points.size() == 4);
    for (const auto& p : r.points) {
        CHECK(p.position.x >= 0.5f - 1e-4f);
        CHECK(p.position.x <= 3.5f + 1e-4f);
        CHECK(r.attribute(p, "rock") == doctest::Approx((p.position.x + 4.5f) / 9.0f));
    }
    // A surface without paint, or none, reads 0.
    ctx.surface = [](float, float, graph::SurfaceHit& h) {
        h.height = 0;
        return true;
    };
    CHECK(graph::evaluate_procedural_graph(g, ctx).points.empty());
    CHECK(graph::evaluate_procedural_graph(g).points.empty());
    // The layer must be a whole number 0..15.
    for (const double bad : {-1.0, 16.0, 2.5}) {
        g.node(rock)->inputs.set("layer", Value(bad));
        const auto e = graph::evaluate_procedural_graph(g, ctx);
        CHECK_FALSE(e.ok());
        CHECK(e.error_text().find("layer must be a whole number 0..15") != std::string::npos);
    }
}

// ADR-2698: across_ground measures Self Prune and Difference over XZ, so height does not count.
TEST_CASE("pcg: Self Prune and Difference across the ground") {
    ScriptGraph g = procedural();
    // A 5 x 5 grid 1 m apart on a steep ramp: y = 10 x, so neighbours along x are about 10 m apart in 3D.
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(5.0));
    g.node(grid)->inputs.set("count_z", Value(5.0));
    g.node(grid)->inputs.set("spacing", Value(1.0));
    const std::uint32_t marker = g.add_node("pcg.grid");
    g.node(marker)->inputs.set("count_x", Value(1.0));
    g.node(marker)->inputs.set("count_z", Value(1.0));
    const std::uint32_t diff = g.add_node("pcg.difference");
    g.node(diff)->inputs.set("radius", Value(1.5));
    REQUIRE(g.connect(marker, "points", diff, "exclude"));
    const std::uint32_t project = g.add_node("pcg.project");
    REQUIRE(g.connect(grid, "points", project, "points"));
    REQUIRE(g.connect(project, "points", diff, "points"));
    output_from(g, diff);
    graph::ProceduralContext ctx;
    ctx.surface = [](float x, float, graph::SurfaceHit& h) {
        h.height = 10.0f * x;
        h.normal = {-10.0f, 1.0f, 0.0f};
        return true;
    };
    // In 3D only the marker's own spot and its z neighbours (same x, so same height) are near it.
    const auto straight = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(straight.ok(), straight.error_text());
    CHECK(straight.points.size() == 25 - 3);
    // Across the ground the 3 x 3 block around it (diagonals at 1.41 m) is cleared.
    g.node(diff)->inputs.set("across_ground", Value(true));
    const auto ground = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(ground.ok(), ground.error_text());
    CHECK(ground.points.size() == 25 - 9);
    for (const auto& p : ground.points)
        CHECK(std::max(std::abs(p.position.x), std::abs(p.position.z)) > 1.5f);

    // Self Prune: 3D keeps every ramp column apart but prunes along z; across the ground only
    // points at least 2 m apart on the map survive.
    ScriptGraph q = procedural();
    const std::uint32_t qgrid = q.add_node("pcg.grid");
    q.node(qgrid)->inputs.set("count_x", Value(6.0));
    q.node(qgrid)->inputs.set("count_z", Value(6.0));
    q.node(qgrid)->inputs.set("spacing", Value(1.0));
    const std::uint32_t qproject = q.add_node("pcg.project");
    REQUIRE(q.connect(qgrid, "points", qproject, "points"));
    const std::uint32_t prune = q.add_node("pcg.self_prune");
    q.node(prune)->inputs.set("radius", Value(2.0));
    REQUIRE(q.connect(qproject, "points", prune, "points"));
    output_from(q, prune);
    const auto pruned3d = graph::evaluate_procedural_graph(q, ctx);
    REQUIRE_MESSAGE(pruned3d.ok(), pruned3d.error_text());
    q.node(prune)->inputs.set("across_ground", Value(true));
    const auto pruned2d = graph::evaluate_procedural_graph(q, ctx);
    REQUIRE_MESSAGE(pruned2d.ok(), pruned2d.error_text());
    CHECK(pruned2d.points.size() < pruned3d.points.size());
    for (std::size_t i = 0; i < pruned2d.points.size(); ++i)
        for (std::size_t j = i + 1; j < pruned2d.points.size(); ++j) {
            const Vec3 d = pruned2d.points[i].position - pruned2d.points[j].position;
            CHECK(d.x * d.x + d.z * d.z >= 4.0f - 1e-4f);
        }
    q.node(prune)->inputs.set("across_ground", Value(false));
    CHECK(graph::evaluate_procedural_graph(q, ctx).points.size() == pruned3d.points.size());
}

TEST_CASE("pcg: Self Prune, Difference, Noise, Merge and Set Asset") {
    ScriptGraph g = procedural();
    const std::uint32_t scatter = g.add_node("pcg.scatter");
    g.node(scatter)->inputs.set("size", vec(50, 0, 50));
    g.node(scatter)->inputs.set("count", Value(3000.0));
    const std::uint32_t prune = g.add_node("pcg.self_prune");
    g.node(prune)->inputs.set("radius", Value(1.5));
    REQUIRE(g.connect(scatter, "points", prune, "points"));
    const std::uint32_t out = output_from(g, prune);
    const auto pruned = graph::evaluate_procedural_graph(g);
    REQUIRE(pruned.ok());
    CHECK(pruned.points.size() < 3000);
    CHECK(pruned.points.size() > 300);
    CHECK(min_distance(pruned.points) >= 1.5f - 1e-4f);

    // Keep "trees" (a sparse Poisson set) and "bushes" (the pruned scatter) apart, tag and merge them.
    const std::uint32_t trees = g.add_node("pcg.poisson");
    g.node(trees)->inputs.set("size", vec(50, 0, 50));
    g.node(trees)->inputs.set("radius", Value(8.0));
    const std::uint32_t diff = g.add_node("pcg.difference");
    g.node(diff)->inputs.set("radius", Value(3.0));
    REQUIRE(g.connect(prune, "points", diff, "points"));
    REQUIRE(g.connect(trees, "points", diff, "exclude"));
    const std::uint32_t tree_asset = g.add_node("pcg.asset");
    g.node(tree_asset)->inputs.set("asset", Value("prefabs/tree.vprefab"));
    const std::uint32_t bush_asset = g.add_node("pcg.asset");
    g.node(bush_asset)->inputs.set("asset", Value("prefabs/bush.vprefab"));
    REQUIRE(g.connect(trees, "points", tree_asset, "points"));
    REQUIRE(g.connect(diff, "points", bush_asset, "points"));
    const std::uint32_t merge = g.add_node("pcg.merge");
    REQUIRE(g.connect(tree_asset, "points", merge, "a"));
    REQUIRE(g.connect(bush_asset, "points", merge, "b"));
    g.disconnect_input(out, "points");
    REQUIRE(g.connect(merge, "points", out, "points"));
    const auto mixed = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(mixed.ok(), mixed.error_text());
    REQUIRE(mixed.assets.size() == 3);
    std::vector<Vec3> tree_pos, bush_pos;
    for (const auto& p : mixed.points) {
        const std::string_view a = mixed.asset_of(p);
        if (a == "prefabs/tree.vprefab") tree_pos.push_back(p.position);
        else if (a == "prefabs/bush.vprefab") bush_pos.push_back(p.position);
        else FAIL("point without an asset");
    }
    CHECK(tree_pos.size() > 10);
    CHECK(bush_pos.size() > 100);
    CHECK(bush_pos.size() < pruned.points.size());
    float closest = 1e30f;
    for (const Vec3& b : bush_pos)
        for (const Vec3& t : tree_pos) closest = std::min(closest, math::length(b - t));
    CHECK(closest >= 3.0f);
    // Merge keeps a before b.
    CHECK(mixed.asset_of(mixed.points.front()) == "prefabs/tree.vprefab");
    CHECK(mixed.asset_of(mixed.points.back()) == "prefabs/bush.vprefab");

    // Noise: inside and outside partition the points, inside ones have density >= threshold, and
    // they gather in patches (neighbours agree far more often than chance).
    ScriptGraph n = procedural();
    const std::uint32_t grid = n.add_node("pcg.grid");
    n.node(grid)->inputs.set("count_x", Value(60.0));
    n.node(grid)->inputs.set("count_z", Value(60.0));
    n.node(grid)->inputs.set("spacing", Value(1.0));
    const std::uint32_t noise = n.add_node("pcg.noise");
    n.node(noise)->inputs.set("scale", Value(0.1));
    REQUIRE(n.connect(grid, "points", noise, "points"));
    const std::uint32_t nout = output_from(n, noise, "inside");
    const auto in = graph::evaluate_procedural_graph(n);
    n.disconnect_input(nout, "points");
    REQUIRE(n.connect(noise, "outside", nout, "points"));
    const auto outside = graph::evaluate_procedural_graph(n);
    CHECK(in.points.size() + outside.points.size() == 3600);
    CHECK(in.points.size() > 300);
    CHECK(outside.points.size() > 300);
    for (const auto& p : in.points) CHECK(p.density >= 0.5f);
    for (const auto& p : outside.points) CHECK(p.density < 0.5f);
    std::set<std::pair<int, int>> inside_cells;
    for (const auto& p : in.points) inside_cells.emplace(static_cast<int>(std::lround(p.position.x * 2)), static_cast<int>(std::lround(p.position.z * 2)));
    std::size_t agree = 0, pairs = 0;
    for (int z = -59; z <= 57; z += 2)
        for (int x = -59; x <= 57; x += 2) {
            ++pairs;
            if (inside_cells.contains({x, z}) == inside_cells.contains({x + 2, z})) ++agree;
        }
    CHECK(static_cast<double>(agree) / static_cast<double>(pairs) > 0.85);
}

TEST_CASE("pcg: structure errors, bad literals and point limits are diagnosed, not crashed on") {
    const auto errors_of = [](const ScriptGraph& g) {
        std::vector<std::string> out;
        for (const auto& d : graph::validate_procedural_graph(g))
            if (d.severity == graph::GraphDiagnostic::Severity::Error) out.push_back(d.message);
        return out;
    };
    ScriptGraph g = procedural();
    CHECK(errors_of(g).front().find("Output") != std::string::npos);

    const std::uint32_t grid = g.add_node("pcg.grid");
    const std::uint32_t out = output_from(g, grid);
    CHECK(errors_of(g).empty());
    const std::uint32_t lonely = g.add_node("pcg.scatter");
    const auto diags = graph::validate_procedural_graph(g);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].severity == graph::GraphDiagnostic::Severity::Warning);
    CHECK(diags[0].node == lonely);

    g.node(grid)->inputs.set("count_x", Value(2000.0));
    g.node(grid)->inputs.set("count_z", Value(2000.0));
    CHECK(errors_of(g).front().find("limit") != std::string::npos);
    const auto r = graph::evaluate_procedural_graph(g);
    CHECK_FALSE(r.ok());
    CHECK(r.points.empty());
    g.node(grid)->inputs.set("count_x", Value(-1.0));
    CHECK_FALSE(errors_of(g).empty());
    g.node(grid)->inputs.set("count_x", Value(2.5));
    CHECK_FALSE(errors_of(g).empty());
    g.node(grid)->inputs.set("count_x", Value(10.0));
    g.node(grid)->inputs.set("count_z", Value(10.0));
    g.node(grid)->inputs.set("spacing", Value(0.0));
    CHECK_FALSE(errors_of(g).empty());
    g.node(grid)->inputs.set("spacing", Value("wide"));
    CHECK_FALSE(errors_of(g).empty());
    g.node(grid)->inputs.set("spacing", Value(1.0));
    CHECK(errors_of(g).empty());

    // A tiny Poisson radius over a huge area is refused up front.
    const std::uint32_t fill = g.add_node("pcg.poisson");
    g.node(fill)->inputs.set("size", vec(1e6, 0, 1e6));
    g.node(fill)->inputs.set("radius", Value(0.01));
    g.node(fill)->inputs.set("max_points", Value(1e6));
    g.disconnect_input(out, "points");
    REQUIRE(g.connect(fill, "points", out, "points"));
    const auto huge = graph::evaluate_procedural_graph(g);
    CHECK_FALSE(huge.ok());
    CHECK(huge.error_text().find("too small") != std::string::npos);

    // Cycles (written by hand: connect() would accept them) and duplicate Output nodes.
    ScriptGraph c = procedural();
    const std::uint32_t a = c.add_node("pcg.self_prune");
    const std::uint32_t b = c.add_node("pcg.self_prune");
    c.links.push_back({a, "points", b, "points"});
    c.links.push_back({b, "points", a, "points"});
    output_from(c, b);
    CHECK(errors_of(c).front().find("loop") != std::string::npos);
    CHECK_FALSE(graph::evaluate_procedural_graph(c).ok());
    c.add_node(std::string(graph::kProceduralOutputNode));
    const auto two = errors_of(c);
    CHECK(std::any_of(two.begin(), two.end(), [](const std::string& m) { return m.find("only one Output") != std::string::npos; }));

    // Non-point pins cannot be linked, and script graphs are not procedural.
    ScriptGraph wrong = procedural();
    const std::uint32_t s = wrong.add_node("pcg.scatter");
    const std::uint32_t o = output_from(wrong, s);
    wrong.links.push_back({s, "points", o, "count"});
    CHECK_FALSE(errors_of(wrong).empty());
    ScriptGraph script;
    CHECK(errors_of(script).front().find("not a procedural graph") != std::string::npos);
}

TEST_CASE("pcg: procedural graphs round-trip through the .vpcg format and the starter graph runs") {
    const ScriptGraph g = graph::starter_procedural_graph();
    const std::string text = graph::serialize_graph(g);
    CHECK(text.find("\"domain\": \"procedural\"") != std::string::npos);
    auto back = graph::parse_graph(text);
    REQUIRE(back);
    CHECK(back->domain == GraphDomain::Procedural);
    CHECK(graph::serialize_graph(*back) == text);
    CHECK(graph::validate_graph(*back).empty());
    // Procedural graphs do not compile to Luau.
    CHECK_FALSE(graph::compile_graph(*back).ok());

    graph::ProceduralContext ctx;
    ctx.seed = 3;
    ctx.surface = plateau();
    const auto r = graph::evaluate_procedural_graph(*back, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE_FALSE(r.points.empty());
    for (const auto& p : r.points) {
        CHECK(p.position.x * p.position.x + p.position.z * p.position.z < 225.0f); // on the plateau
        CHECK(p.position.y == 2.0f);
        CHECK(p.scale >= 0.8f);
        CHECK(p.scale <= 1.2f);
    }
    CHECK(min_distance(r.points) >= 3.0f - 1e-3f);
    const float far = graph::procedural_noise(1e30f, 0.0f, 1); // clamped to the lattice range
    CHECK(far >= 0.0f);
    CHECK(far <= 1.0f);
    CHECK(graph::procedural_noise(std::numeric_limits<float>::infinity(), 0.0f, 1) == 0.0f);
    CHECK(graph::procedural_noise(std::nanf(""), 0.0f, 1) == 0.0f);
}

namespace {

// An L-shaped road: (0,0,0) -> (20,0,0) -> (20,0,-10), and a 10 x 10 closed square at the origin.
bool errors_in(const std::vector<graph::GraphDiagnostic>& d) {
    return std::any_of(d.begin(), d.end(), [](const auto& x) { return x.severity == graph::GraphDiagnostic::Severity::Error; });
}

graph::SplineLookup test_splines(int* lookups = nullptr) {
    return [lookups](std::string_view name, graph::ProceduralSpline& out) {
        if (lookups) ++*lookups;
        if (name == "road") {
            out.points = {{0, 0, 0}, {20, 0, 0}, {20, 0, -10}};
            out.closed = false;
            return true;
        }
        if (name == "square") {
            out.points = {{-5, 0, -5}, {5, 0, -5}, {5, 0, 5}, {-5, 0, 5}};
            out.closed = true;
            return true;
        }
        return false;
    };
}

} // namespace

TEST_CASE("pcg: Spline Points walk a spline at a spacing, face along it and mirror to both sides (ADR-2505)") {
    ScriptGraph g = procedural();
    const std::uint32_t s = g.add_node("pcg.spline_sample");
    g.node(s)->inputs.set("spline", Value(std::string("road")));
    g.node(s)->inputs.set("spacing", Value(5.0));
    output_from(g, s);
    CHECK(graph::procedural_graph_uses_splines(g));
    graph::ProceduralContext ctx;
    ctx.splines = test_splines();
    auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    // 30 m of road every 5 m: 0, 5, ... 30 -> 7 points.
    REQUIRE(r.points.size() == 7);
    CHECK(r.points[0].position.x == doctest::Approx(0.0f));
    CHECK(r.points[2].position.x == doctest::Approx(10.0f));
    CHECK(r.points[5].position.x == doctest::Approx(20.0f));
    CHECK(r.points[5].position.z == doctest::Approx(-5.0f));
    CHECK(r.points[6].position.z == doctest::Approx(-10.0f));
    // Facing +X then -Z: yaw turns -Z onto the direction of travel.
    CHECK(r.points[1].yaw == doctest::Approx(-math::kPi * 0.5f));
    CHECK(r.points[6].yaw == doctest::Approx(0.0f));

    // offset moves to the right of travel (direction x up); the mirrored row faces back the other way.
    g.node(s)->inputs.set("offset", Value(3.0));
    g.node(s)->inputs.set("both_sides", Value(true));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 14);
    const Vec3 right = math::cross(Vec3{1, 0, 0}, Vec3{0, 1, 0});
    CHECK(r.points[2].position.z == doctest::Approx(3.0f * right.z));
    CHECK(r.points[3].position.z == doctest::Approx(-3.0f * right.z));
    CHECK(r.points[3].yaw == doctest::Approx(r.points[2].yaw + math::kPi));
    for (const auto& p : r.points) CHECK(std::isfinite(p.yaw));

    // A closed spline does not repeat its first point at the end: 40 m every 5 m -> 8.
    g.node(s)->inputs.set("spline", Value(std::string("square")));
    g.node(s)->inputs.set("offset", Value(0.0));
    g.node(s)->inputs.set("both_sides", Value(false));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points.size() == 8);
    CHECK(min_distance(r.points) == doctest::Approx(5.0f));
}

TEST_CASE("pcg: Spline Distance clears a road corridor and Inside Spline fills a closed outline (ADR-2505)") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(41.0));
    g.node(grid)->inputs.set("count_z", Value(41.0));
    g.node(grid)->inputs.set("spacing", Value(1.0));
    const std::uint32_t dist = g.add_node("pcg.spline_distance");
    g.node(dist)->inputs.set("spline", Value(std::string("road")));
    g.node(dist)->inputs.set("max", Value(2.0));
    REQUIRE(g.connect(grid, "points", dist, "points"));
    output_from(g, dist, "outside");
    int lookups = 0;
    graph::ProceduralContext ctx;
    ctx.splines = test_splines(&lookups);
    auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE_FALSE(r.points.empty());
    const auto seg = [](Vec3 p, Vec3 a, Vec3 b) {
        const Vec3 ab = b - a;
        const float t = math::clamp(math::dot(p - a, ab) / math::dot(ab, ab), 0.0f, 1.0f);
        return math::length(a + ab * t - p);
    };
    for (const auto& p : r.points) {
        const Vec3 q{p.position.x, 0, p.position.z};
        CHECK(std::min(seg(q, {0, 0, 0}, {20, 0, 0}), seg(q, {20, 0, 0}, {20, 0, -10})) > 2.0f);
    }
    CHECK(r.points.size() < 41u * 41u);

    // Inside the square: the 9 x 9 block strictly inside plus the edges the even-odd rule assigns.
    ScriptGraph h = procedural();
    const std::uint32_t grid2 = h.add_node("pcg.grid");
    h.node(grid2)->inputs.set("count_x", Value(20.0));
    h.node(grid2)->inputs.set("count_z", Value(20.0));
    h.node(grid2)->inputs.set("spacing", Value(1.0)); // half-integer positions: none on the outline
    const std::uint32_t in = h.add_node("pcg.spline_inside");
    h.node(in)->inputs.set("spline", Value(std::string("square")));
    REQUIRE(h.connect(grid2, "points", in, "points"));
    output_from(h, in, "inside");
    r = graph::evaluate_procedural_graph(h, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points.size() == 100);
    for (const auto& p : r.points) CHECK((std::abs(p.position.x) < 5.0f && std::abs(p.position.z) < 5.0f));

    // An open spline cannot bound anything; a missing one and a missing lookup are errors.
    h.node(in)->inputs.set("spline", Value(std::string("road")));
    r = graph::evaluate_procedural_graph(h, ctx);
    CHECK_FALSE(r.ok());
    CHECK(r.error_text().find("open") != std::string::npos);
    h.node(in)->inputs.set("spline", Value(std::string("river")));
    r = graph::evaluate_procedural_graph(h, ctx);
    CHECK(r.error_text().find("no spline named 'river'") != std::string::npos);
    r = graph::evaluate_procedural_graph(h, graph::ProceduralContext{});
    CHECK(r.error_text().find("no splines are available") != std::string::npos);
    h.node(in)->inputs.set("spline", Value(std::string()));
    CHECK(errors_in(graph::validate_procedural_graph(h)));
}

TEST_CASE("pcg: spline nodes validate spacing and range, and respect the point limit (ADR-2505)") {
    ScriptGraph g = procedural();
    const std::uint32_t s = g.add_node("pcg.spline_sample");
    g.node(s)->inputs.set("spline", Value(std::string("road")));
    g.node(s)->inputs.set("spacing", Value(0.0));
    output_from(g, s);
    CHECK(errors_in(graph::validate_procedural_graph(g)));
    g.node(s)->inputs.set("spacing", Value(1e-5));
    graph::ProceduralContext ctx;
    ctx.splines = test_splines();
    const auto r = graph::evaluate_procedural_graph(g, ctx);
    CHECK_FALSE(r.ok());
    CHECK(r.error_text().find("the limit is") != std::string::npos);

    ScriptGraph h = procedural();
    const std::uint32_t d = h.add_node("pcg.spline_distance");
    h.node(d)->inputs.set("spline", Value(std::string("road")));
    h.node(d)->inputs.set("min", Value(5.0));
    h.node(d)->inputs.set("max", Value(1.0));
    output_from(h, d, "inside");
    CHECK(errors_in(graph::validate_procedural_graph(h)));
    CHECK_FALSE(graph::procedural_graph_uses_splines(procedural()));
}

TEST_CASE("pcg: attributes are set, filtered, remapped onto scale and yaw, and reach the Output (ADR-2510)") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(20.0));
    g.node(grid)->inputs.set("count_z", Value(20.0));
    const std::uint32_t age = g.add_node("pcg.set_attribute");
    g.node(age)->inputs.set("name", Value("age"));
    g.node(age)->inputs.set("source", Value("random"));
    g.node(age)->inputs.set("min", Value(0.0));
    g.node(age)->inputs.set("max", Value(10.0));
    REQUIRE(g.connect(grid, "points", age, "points"));
    const std::uint32_t tall = g.add_node("pcg.set_attribute");
    g.node(tall)->inputs.set("name", Value("kind"));
    g.node(tall)->inputs.set("source", Value("constant"));
    g.node(tall)->inputs.set("value", Value(3.0));
    REQUIRE(g.connect(age, "points", tall, "points"));
    const std::uint32_t filter = g.add_node("pcg.filter_attribute");
    g.node(filter)->inputs.set("name", Value("age"));
    g.node(filter)->inputs.set("min", Value(5.0));
    g.node(filter)->inputs.set("max", Value(10.0));
    REQUIRE(g.connect(tall, "points", filter, "points"));
    const std::uint32_t use = g.add_node("pcg.use_attribute");
    g.node(use)->inputs.set("name", Value("age"));
    g.node(use)->inputs.set("in_min", Value(5.0));
    g.node(use)->inputs.set("in_max", Value(10.0));
    g.node(use)->inputs.set("out_min", Value(1.0));
    g.node(use)->inputs.set("out_max", Value(2.0));
    REQUIRE(g.connect(filter, "inside", use, "points"));
    const std::uint32_t yaw = g.add_node("pcg.use_attribute");
    g.node(yaw)->inputs.set("name", Value("age"));
    g.node(yaw)->inputs.set("target", Value("yaw"));
    g.node(yaw)->inputs.set("in_min", Value(0.0));
    g.node(yaw)->inputs.set("in_max", Value(10.0));
    g.node(yaw)->inputs.set("out_min", Value(0.0));
    g.node(yaw)->inputs.set("out_max", Value(90.0));
    REQUIRE(g.connect(use, "points", yaw, "points"));
    output_from(g, yaw);

    const auto r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.attributes == std::vector<std::string>{"age", "kind"});
    CHECK(r.points.size() > 120);
    CHECK(r.points.size() < 280);
    for (const ProceduralPoint& p : r.points) {
        const float a = *r.attribute(p, "age");
        CHECK(a >= 5.0f);
        CHECK(a <= 10.0f);
        CHECK(*r.attribute(p, "kind") == doctest::Approx(3.0f));
        CHECK(p.scale == doctest::Approx(1.0f + (a - 5.0f) / 5.0f).epsilon(1e-4));
        CHECK(p.yaw == doctest::Approx(math::radians(a * 9.0f)).epsilon(1e-4));
    }
    CHECK_FALSE(r.attribute(r.points.front(), "missing").has_value());

    // Deterministic per point: the same graph gives the same values.
    const auto again = graph::evaluate_procedural_graph(g);
    REQUIRE(again.points.size() == r.points.size());
    CHECK(again.points.front().attributes == r.points.front().attributes);

    // Height and slope sources read the point.
    g.node(tall)->inputs.set("source", Value("height"));
    const auto h = graph::evaluate_procedural_graph(g);
    REQUIRE(h.ok());
    CHECK(*h.attribute(h.points.front(), "kind") == doctest::Approx(h.points.front().position.y));
}

TEST_CASE("pcg: attribute nodes diagnose bad names, sources, targets, ranges and too many names (ADR-2510)") {
    const auto first_error = [](const ScriptGraph& g) {
        const auto r = graph::evaluate_procedural_graph(g);
        for (const auto& d : r.diagnostics)
            if (d.severity == graph::GraphDiagnostic::Severity::Error) return d.message;
        return std::string();
    };
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    const std::uint32_t set = g.add_node("pcg.set_attribute");
    REQUIRE(g.connect(grid, "points", set, "points"));
    const std::uint32_t filter = g.add_node("pcg.filter_attribute");
    REQUIRE(g.connect(set, "points", filter, "points"));
    output_from(g, filter, "inside");
    CHECK(first_error(g).empty());

    g.node(set)->inputs.set("name", Value("1bad"));
    CHECK(first_error(g).find("name the attribute") != std::string::npos);
    g.node(set)->inputs.set("name", Value("value"));
    g.node(set)->inputs.set("source", Value("colour"));
    CHECK(first_error(g).find("source must be") != std::string::npos);
    g.node(set)->inputs.set("source", Value("random"));
    g.node(filter)->inputs.set("name", Value("other"));
    CHECK(first_error(g).find("no Set Attribute node writes 'other'") != std::string::npos);
    g.node(filter)->inputs.set("name", Value("value"));

    std::uint32_t prev = set;
    for (int i = 0; i < 8; ++i) {
        const std::uint32_t s = g.add_node("pcg.set_attribute");
        g.node(s)->inputs.set("name", Value(std::format("a{}", i)));
        REQUIRE(g.connect(prev, "points", s, "points"));
        prev = s;
    }
    CHECK(first_error(g).find("at most 8 attribute names") != std::string::npos);

    ScriptGraph u = procedural();
    const std::uint32_t ug = u.add_node("pcg.grid");
    const std::uint32_t us = u.add_node("pcg.set_attribute");
    REQUIRE(u.connect(ug, "points", us, "points"));
    const std::uint32_t use = u.add_node("pcg.use_attribute");
    REQUIRE(u.connect(us, "points", use, "points"));
    output_from(u, use);
    u.node(use)->inputs.set("target", Value("colour"));
    CHECK(first_error(u).find("target must be") != std::string::npos);
    u.node(use)->inputs.set("target", Value("density"));
    u.node(use)->inputs.set("in_max", Value(0.0));
    CHECK(first_error(u).find("must differ") != std::string::npos);
}

TEST_CASE("pcg: Attribute Math combines attributes and constants, and diagnoses bad ops and reads (ADR-2519)") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(5.0));
    g.node(grid)->inputs.set("count_z", Value(5.0));
    const std::uint32_t a = g.add_node("pcg.set_attribute");
    g.node(a)->inputs.set("name", Value("a"));
    g.node(a)->inputs.set("source", Value("random"));
    g.node(a)->inputs.set("min", Value(1.0));
    g.node(a)->inputs.set("max", Value(3.0));
    REQUIRE(g.connect(grid, "points", a, "points"));
    const std::uint32_t b = g.add_node("pcg.set_attribute");
    g.node(b)->inputs.set("name", Value("b"));
    g.node(b)->inputs.set("source", Value("constant"));
    g.node(b)->inputs.set("value", Value(4.0));
    REQUIRE(g.connect(a, "points", b, "points"));
    const std::uint32_t sum = g.add_node("pcg.attribute_math");
    g.node(sum)->inputs.set("name", Value("sum"));
    g.node(sum)->inputs.set("a", Value("a"));
    g.node(sum)->inputs.set("op", Value("add"));
    g.node(sum)->inputs.set("b", Value("b"));
    REQUIRE(g.connect(b, "points", sum, "points"));
    const std::uint32_t half = g.add_node("pcg.attribute_math");
    g.node(half)->inputs.set("name", Value("a")); // rewrites an existing attribute in place
    g.node(half)->inputs.set("a", Value("sum"));
    g.node(half)->inputs.set("op", Value("divide"));
    g.node(half)->inputs.set("value", Value(2.0));
    REQUIRE(g.connect(sum, "points", half, "points"));
    output_from(g, half);

    const auto r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.attributes == std::vector<std::string>{"a", "b", "sum"});
    REQUIRE(r.points.size() == 25);
    for (const ProceduralPoint& p : r.points) {
        const float s = *r.attribute(p, "sum");
        CHECK(s >= 5.0f);
        CHECK(s <= 7.0f);
        CHECK(*r.attribute(p, "a") == doctest::Approx(s * 0.5f));
    }

    const auto first_error = [](const ScriptGraph& graph_in) {
        const auto res = graph::evaluate_procedural_graph(graph_in);
        for (const auto& d : res.diagnostics)
            if (d.severity == graph::GraphDiagnostic::Severity::Error) return d.message;
        return std::string();
    };
    g.node(half)->inputs.set("op", Value("modulo"));
    CHECK(first_error(g).find("op must be") != std::string::npos);
    g.node(half)->inputs.set("op", Value("pow"));
    g.node(half)->inputs.set("b", Value("nope"));
    CHECK(first_error(g).find("no Set Attribute node writes 'nope'") != std::string::npos);
    g.node(half)->inputs.set("b", Value(""));
    g.node(half)->inputs.set("value", Value(0.0));
    const auto zero_pow = graph::evaluate_procedural_graph(g);
    REQUIRE(zero_pow.ok());
    CHECK(*zero_pow.attribute(zero_pow.points.front(), "a") == doctest::Approx(1.0f));
}

TEST_CASE("pcg: Mesh Surface scatters points over a mesh by area with face normals (ADR-2519)") {
    // Two squares: a 1 x 1 floor (y = 0, up) and a 3 x 3 wall (z = 5, facing -Z), so 90% of the
    // area (and of the points) is on the wall.
    graph::ProceduralMesh mesh;
    mesh.positions = {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 0, 5}, {3, 0, 5}, {3, 3, 5}, {0, 3, 5}};
    mesh.indices = {0, 2, 1, 0, 3, 2, 4, 6, 5, 4, 7, 6, 1, 1, 1}; // the last triangle is degenerate
    graph::ProceduralContext ctx;
    ctx.meshes = [&mesh](std::string_view name, graph::ProceduralMesh& out) {
        if (name != "Rock") return false;
        out = mesh;
        return true;
    };
    ScriptGraph g = procedural();
    const std::uint32_t surf = g.add_node("pcg.mesh_surface");
    g.node(surf)->inputs.set("mesh", Value("Rock"));
    g.node(surf)->inputs.set("count", Value(2000.0));
    output_from(g, surf);
    REQUIRE(graph::procedural_graph_uses_meshes(g));

    const auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 2000);
    std::size_t on_wall = 0;
    for (const ProceduralPoint& p : r.points) {
        const bool wall = std::abs(p.position.z - 5.0f) < 1e-4f;
        if (wall) {
            ++on_wall;
            CHECK(p.position.x >= -1e-4f);
            CHECK(p.position.x <= 3.0001f);
            CHECK(p.position.y >= -1e-4f);
            CHECK(p.position.y <= 3.0001f);
            CHECK(p.normal.z == doctest::Approx(-1.0f));
        } else {
            CHECK(std::abs(p.position.y) < 1e-4f);
            CHECK(p.position.x <= 1.0001f);
            CHECK(p.position.z <= 1.0001f);
            CHECK(p.normal.y == doctest::Approx(1.0f));
        }
        CHECK(math::length(p.up - p.normal) < 1e-4f); // align_to_normal is on by default
    }
    CHECK(on_wall > 1700);
    CHECK(on_wall < 1900);
    const auto again = graph::evaluate_procedural_graph(g, ctx);
    CHECK(again.points.front().position == r.points.front().position);

    g.node(surf)->inputs.set("align_to_normal", Value(false));
    const auto upright = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE(upright.ok());
    CHECK(upright.points.front().up == Vec3{0.0f, 1.0f, 0.0f});

    g.node(surf)->inputs.set("mesh", Value("Tree"));
    CHECK(graph::evaluate_procedural_graph(g, ctx).error_text().find("no mesh named 'Tree'") != std::string::npos);
    CHECK(graph::evaluate_procedural_graph(g).error_text().find("no meshes are available") != std::string::npos);
    g.node(surf)->inputs.set("mesh", Value(""));
    CHECK(graph::evaluate_procedural_graph(g, ctx).error_text().find("name the mesh") != std::string::npos);
    mesh.indices = {1, 1, 1};
    g.node(surf)->inputs.set("mesh", Value("Rock"));
    CHECK(graph::evaluate_procedural_graph(g, ctx).error_text().find("no triangles with area") != std::string::npos);
}

TEST_CASE(
    "pcg: a chain as long as a document allows evaluates without recursion, and one output feeds several readers") {
    // 19,998 Transform nodes between a Grid and the Output: the 20,000-node document limit. A
    // recursive evaluator needs a stack frame per node here.
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(3.0));
    g.node(grid)->inputs.set("count_z", Value(2.0));
    // Built directly: ScriptGraph::add_node and connect search the whole document each time.
    std::uint32_t last = grid;
    for (std::uint32_t i = 0; i < 19'998; ++i) {
        graph::GraphNode t;
        t.id = grid + 1 + i;
        t.type = "pcg.transform";
        t.inputs.set("offset", vec(0, 0.001, 0));
        t.inputs.set("yaw_max", Value(0.0));
        g.nodes.push_back(std::move(t));
        g.links.push_back({last, "points", grid + 1 + i, "points"});
        last = grid + 1 + i;
    }
    graph::GraphNode out;
    out.id = last + 1;
    out.type = std::string(graph::kProceduralOutputNode);
    g.nodes.push_back(std::move(out));
    g.links.push_back({last, "points", last + 1, "points"});
    const auto r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 6);
    for (const auto& p : r.points)
        CHECK(p.position.y == doctest::Approx(19.998).epsilon(1e-3));

    // One pin read by both inputs of a Merge and by a Difference: every reader gets the whole set.
    ScriptGraph f = procedural();
    const std::uint32_t src = f.add_node("pcg.grid");
    f.node(src)->inputs.set("count_x", Value(4.0));
    f.node(src)->inputs.set("count_z", Value(4.0));
    const std::uint32_t merge = f.add_node("pcg.merge");
    REQUIRE(f.connect(src, "points", merge, "a"));
    REQUIRE(f.connect(src, "points", merge, "b"));
    const std::uint32_t moved = f.add_node("pcg.transform");
    f.node(moved)->inputs.set("offset", vec(100, 0, 0));
    REQUIRE(f.connect(merge, "points", moved, "points"));
    const std::uint32_t diff = f.add_node("pcg.difference");
    REQUIRE(f.connect(moved, "points", diff, "points"));
    REQUIRE(f.connect(src, "points", diff, "exclude"));
    const std::uint32_t both = f.add_node("pcg.merge");
    REQUIRE(f.connect(diff, "points", both, "a"));
    REQUIRE(f.connect(src, "points", both, "b"));
    output_from(f, both);
    const auto fr = graph::evaluate_procedural_graph(f);
    REQUIRE_MESSAGE(fr.ok(), fr.error_text());
    CHECK(fr.points.size() == 32 + 16);
    const auto again = graph::evaluate_procedural_graph(f);
    REQUIRE(again.points.size() == fr.points.size());
    for (std::size_t i = 0; i < fr.points.size(); ++i)
        CHECK(again.points[i].seed == fr.points[i].seed);
}

namespace {

// "crate": a 4.5 x 2.5 x 6.5 box at the origin; "ball": a sphere 10.5 across at (0, 20, 0);
// "turned": a 10 x 2 x 2 box yawed 45 degrees; "flat": a box with a zero height.
graph::VolumeLookup test_volumes(Vec3 crate_offset = {}, int* lookups = nullptr) {
    return [crate_offset, lookups](std::string_view name, graph::ProceduralVolume& out) {
        if (lookups) ++*lookups;
        if (name == "crate")
            out = {math::Mat4::trs(crate_offset, {}, {4.5f, 2.5f, 6.5f}), false};
        else if (name == "ball")
            out = {math::Mat4::trs({0, 20, 0}, {}, Vec3{10.5f}), true};
        else if (name == "turned")
            out = {math::Mat4::trs({}, math::Quat::axis_angle({0, 1, 0}, math::kPi * 0.25f), {10, 2, 2}), false};
        else if (name == "flat")
            out = {math::Mat4::scale({5, 0, 5}), false};
        else
            return false;
        return true;
    };
}

} // namespace

TEST_CASE(
    "pcg: Volume Sampler fills boxes and spheres on a world lattice whose seeds survive moving the volume (ADR-2681)") {
    ScriptGraph g = procedural();
    const std::uint32_t s = g.add_node("pcg.volume_sample");
    g.node(s)->inputs.set("volume", Value(std::string("crate")));
    output_from(g, s);
    CHECK(graph::procedural_graph_volume_names(g) == std::vector<std::string>{"crate"});
    CHECK(graph::procedural_graph_volume_names(procedural()).empty());
    graph::ProceduralContext ctx;
    ctx.volumes = test_volumes();
    auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    // x -2..2, y -1..1, z -3..3 at 1 m.
    REQUIRE(r.points.size() == 5u * 3u * 7u);
    std::set<std::uint32_t> seeds;
    for (const auto& p : r.points) {
        CHECK(p.position.x == std::round(p.position.x));
        CHECK(std::abs(p.position.y) <= 1.0f);
        seeds.insert(p.seed);
    }
    CHECK(seeds.size() == r.points.size());

    // Moving the crate 1 m along X keeps every lattice point it still covers, with the same seed.
    graph::ProceduralContext moved = ctx;
    moved.volumes = test_volumes({1, 0, 0});
    const auto m = graph::evaluate_procedural_graph(g, moved);
    REQUIRE_MESSAGE(m.ok(), m.error_text());
    REQUIRE(m.points.size() == r.points.size());
    std::size_t shared = 0;
    for (const auto& p : m.points)
        for (const auto& q : r.points)
            if (math::length(p.position - q.position) < 1e-4f) {
                CHECK(p.seed == q.seed);
                ++shared;
            }
    CHECK(shared == 4u * 3u * 7u);

    // A sphere keeps exactly the lattice points within its radius.
    g.node(s)->inputs.set("volume", Value(std::string("ball")));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    std::size_t expected = 0;
    for (int x = -6; x <= 6; ++x)
        for (int y = -6; y <= 6; ++y)
            for (int z = -6; z <= 6; ++z)
                expected += (x * x + y * y + z * z) * 4 <= 10 * 10 + 10 + 1 ? 1 : 0; // r = 5.25
    CHECK(r.points.size() == expected);
    for (const auto& p : r.points)
        CHECK(math::length(p.position - Vec3{0, 20, 0}) <= 5.25f + 1e-4f);

    // A rotated box: every point lies within it in the box's own frame.
    g.node(s)->inputs.set("volume", Value(std::string("turned")));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() > 20u);
    const float c = std::cos(math::kPi * 0.25f);
    for (const auto& p : r.points) {
        const float along = (p.position.x - p.position.z) * c, across = (p.position.x + p.position.z) * c;
        CHECK(std::abs(along) <= 5.0f + 1e-4f);
        CHECK(std::abs(across) <= 1.0f + 1e-4f);
        CHECK(std::abs(p.position.y) <= 1.0f);
    }

    // Jitter moves points off the lattice, keeps them inside, and is deterministic.
    g.node(s)->inputs.set("volume", Value(std::string("crate")));
    g.node(s)->inputs.set("jitter", Value(0.8));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points.size() <= 105u);
    CHECK(r.points.size() > 20u);
    bool off_lattice = false;
    for (const auto& p : r.points) {
        off_lattice = off_lattice || p.position.x != std::round(p.position.x);
        CHECK(std::abs(p.position.x) <= 2.25f);
        CHECK(std::abs(p.position.y) <= 1.25f);
        CHECK(std::abs(p.position.z) <= 3.25f);
    }
    CHECK(off_lattice);
    const auto again = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE(again.points.size() == r.points.size());
    for (std::size_t i = 0; i < r.points.size(); ++i)
        CHECK(again.points[i].position == r.points[i].position);
}

TEST_CASE("pcg: Inside Volume splits points in 3D, and volume nodes diagnose names, sizes and limits (ADR-2681)") {
    ScriptGraph g = procedural();
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(20.0));
    g.node(grid)->inputs.set("count_z", Value(20.0));
    g.node(grid)->inputs.set("spacing", Value(1.0)); // -9.5 .. 9.5
    const std::uint32_t in = g.add_node("pcg.volume_filter");
    g.node(in)->inputs.set("volume", Value(std::string("crate")));
    REQUIRE(g.connect(grid, "points", in, "points"));
    const std::uint32_t out = output_from(g, in, "inside");
    int lookups = 0;
    graph::ProceduralContext ctx;
    ctx.volumes = test_volumes({}, &lookups);
    auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points.size() == 4u * 6u); // x +-0.5, +-1.5; z up to +-2.5
    CHECK(lookups == 1);
    // The sphere sits 20 m up: nothing on the ground is inside it.
    g.node(in)->inputs.set("volume", Value(std::string("ball")));
    r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points.empty());
    g.links.erase(std::remove_if(g.links.begin(), g.links.end(), [&](const auto& l) { return l.to_node == out; }),
                  g.links.end());
    REQUIRE(g.connect(in, "outside", out, "points"));
    r = graph::evaluate_procedural_graph(g, ctx);
    CHECK(r.points.size() == 400u);

    // Missing volumes, no lookup and a flat volume are errors naming the problem.
    g.node(in)->inputs.set("volume", Value(std::string("shed")));
    r = graph::evaluate_procedural_graph(g, ctx);
    CHECK(r.error_text().find("no volume named 'shed'") != std::string::npos);
    r = graph::evaluate_procedural_graph(g, graph::ProceduralContext{});
    CHECK(r.error_text().find("no volumes are available") != std::string::npos);
    g.node(in)->inputs.set("volume", Value(std::string("flat")));
    r = graph::evaluate_procedural_graph(g, ctx);
    CHECK(r.error_text().find("has no size") != std::string::npos);
    g.node(in)->inputs.set("volume", Value(std::string()));
    CHECK(errors_in(graph::validate_procedural_graph(g)));

    // Sampler literals are validated, and a fine spacing is refused before it allocates.
    ScriptGraph h = procedural();
    const std::uint32_t s = h.add_node("pcg.volume_sample");
    h.node(s)->inputs.set("volume", Value(std::string("ball")));
    output_from(h, s);
    CHECK_FALSE(errors_in(graph::validate_procedural_graph(h)));
    h.node(s)->inputs.set("spacing", Value(0.0));
    CHECK(errors_in(graph::validate_procedural_graph(h)));
    h.node(s)->inputs.set("spacing", Value(1.0));
    h.node(s)->inputs.set("jitter", Value(1.5));
    CHECK(errors_in(graph::validate_procedural_graph(h)));
    h.node(s)->inputs.set("jitter", Value(0.0));
    h.node(s)->inputs.set("spacing", Value(0.01));
    r = graph::evaluate_procedural_graph(h, ctx);
    CHECK_FALSE(r.ok());
    CHECK(r.error_text().find("point limit") != std::string::npos);
    h.node(s)->inputs.set("spacing", Value(1e-30));
    r = graph::evaluate_procedural_graph(h, ctx);
    CHECK_FALSE(r.ok());
}

namespace {
// The spawner's orientation for a point (ADR-2502): +Y onto up by the shortest arc, then yaw.
math::Quat frame_of(const Vec3& up, float yaw) {
    const math::Quat turn = math::Quat::axis_angle({0, 1, 0}, yaw);
    const Vec3 u = math::normalize(up);
    if (u.y < -0.9999f) return math::Quat::axis_angle({1, 0, 0}, math::kPi) * turn;
    const Vec3 c = math::cross({0, 1, 0}, u);
    return math::normalize(math::normalize(math::Quat{c.x, c.y, c.z, 1.0f + u.y}) * turn);
}
} // namespace

// ADR-2703: a copy's up and yaw give exactly the target's frame times the pattern point's, even
// when both lean and turn (before, a tilted pattern point on a tilted, yawed target was skewed).
TEST_CASE("pcg: Copy Points orients copies exactly on tilted targets") {
    ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t targets = g.add_node("pcg.grid");
    g.node(targets)->inputs.set("count_x", Value(3.0));
    g.node(targets)->inputs.set("count_z", Value(1.0));
    g.node(targets)->inputs.set("spacing", Value(10.0));
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t stand = g.add_node("pcg.transform");
    g.node(stand)->inputs.set("yaw_min", Value(0.0));
    g.node(stand)->inputs.set("yaw_max", Value(360.0));
    g.node(stand)->inputs.set("align_to_normal", Value(true));
    const std::uint32_t pattern = g.add_node("pcg.grid");
    g.node(pattern)->inputs.set("count_x", Value(2.0));
    g.node(pattern)->inputs.set("count_z", Value(2.0));
    // The pattern's points lean too (a cluster of tilted rocks): projected onto the slope and
    // stood along its normal, with their own yaws.
    const std::uint32_t lean = g.add_node("pcg.project");
    const std::uint32_t twist = g.add_node("pcg.transform");
    g.node(twist)->inputs.set("yaw_min", Value(0.0));
    g.node(twist)->inputs.set("yaw_max", Value(360.0));
    g.node(twist)->inputs.set("align_to_normal", Value(true));
    const std::uint32_t copy = g.add_node("pcg.copy_points");
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(targets, "points", project, "points"));
    REQUIRE(g.connect(project, "points", stand, "points"));
    REQUIRE(g.connect(stand, "points", copy, "points"));
    REQUIRE(g.connect(pattern, "points", lean, "points"));
    REQUIRE(g.connect(lean, "points", twist, "points"));
    REQUIRE(g.connect(twist, "points", copy, "source"));
    REQUIRE(g.connect(copy, "points", out, "points"));
    graph::ProceduralContext ctx;
    // A 35 degree slope rising along +X and falling along +Z a little: a normal off every axis.
    const Vec3 n = math::normalize(Vec3{-0.7f, 1.0f, 0.2f});
    ctx.surface = [n](float x, float z, graph::SurfaceHit& h) {
        h.height = 0.7f * x - 0.2f * z;
        h.normal = n;
        return true;
    };
    const auto r = graph::evaluate_procedural_graph(g, ctx);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 12);
    // The inputs on their own: the stood-up targets and the twisted pattern.
    ScriptGraph tg = g;
    tg.disconnect_input(out, "points");
    REQUIRE(tg.connect(stand, "points", out, "points"));
    const auto t = graph::evaluate_procedural_graph(tg, ctx);
    REQUIRE(t.points.size() == 3);
    ScriptGraph pg = g;
    pg.disconnect_input(out, "points");
    REQUIRE(pg.connect(twist, "points", out, "points"));
    const auto pat = graph::evaluate_procedural_graph(pg, ctx);
    REQUIRE(pat.points.size() == 4);
    for (std::size_t i = 0; i < 12; ++i) {
        const ProceduralPoint& q = r.points[i];
        const ProceduralPoint& tp = t.points[i / 4];
        const ProceduralPoint& pp = pat.points[i % 4];
        CHECK(math::dot(math::normalize(tp.up), n) == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(math::dot(math::normalize(pp.up), n) == doctest::Approx(1.0f).epsilon(1e-4));
        const math::Quat want = frame_of(tp.up, tp.yaw) * frame_of(pp.up, pp.yaw);
        const math::Quat got = frame_of(q.up, q.yaw);
        for (const Vec3 axis : {Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{0, 0, 1}}) {
            const Vec3 a = want.rotate(axis), b = got.rotate(axis);
            CHECK(math::length(a - b) < 1e-4f);
        }
        // Positions as before: the pattern offset in the target's frame.
        const Vec3 at = tp.position + frame_of(tp.up, tp.yaw).rotate(pp.position);
        CHECK(math::length(q.position - at) < 1e-4f);
    }
}

TEST_CASE("pcg: Copy Points stamps a pattern onto every point, turned and scaled with it (ADR-2692)") {
    ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t targets = g.add_node("pcg.grid");
    g.node(targets)->inputs.set("count_x", Value(2.0));
    g.node(targets)->inputs.set("count_z", Value(1.0));
    g.node(targets)->inputs.set("spacing", Value(10.0));
    const std::uint32_t turn = g.add_node("pcg.transform");
    g.node(turn)->inputs.set("yaw_min", Value(90.0));
    g.node(turn)->inputs.set("yaw_max", Value(90.0));
    g.node(turn)->inputs.set("scale_min", Value(2.0));
    g.node(turn)->inputs.set("scale_max", Value(2.0));
    const std::uint32_t tag = g.add_node("pcg.set_attribute");
    g.node(tag)->inputs.set("name", Value("side"));
    g.node(tag)->inputs.set("source", Value("constant"));
    g.node(tag)->inputs.set("value", Value(7.0));
    const std::uint32_t pattern = g.add_node("pcg.grid");
    g.node(pattern)->inputs.set("count_x", Value(2.0));
    g.node(pattern)->inputs.set("count_z", Value(1.0));
    g.node(pattern)->inputs.set("spacing", Value(1.0));
    const std::uint32_t rock = g.add_node("pcg.asset");
    g.node(rock)->inputs.set("asset", Value("prefabs/rock.vprefab"));
    const std::uint32_t copy = g.add_node("pcg.copy_points");
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(targets, "points", turn, "points"));
    REQUIRE(g.connect(turn, "points", tag, "points"));
    REQUIRE(g.connect(tag, "points", copy, "points"));
    REQUIRE(g.connect(pattern, "points", rock, "points"));
    REQUIRE(g.connect(rock, "points", copy, "source"));
    REQUIRE(g.connect(copy, "points", out, "points"));
    auto r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    REQUIRE(r.points.size() == 4);
    std::vector<std::uint32_t> seeds;
    for (std::size_t i = 0; i < 4; ++i) {
        const ProceduralPoint& p = r.points[i];
        const float tx = i < 2 ? -5.0f : 5.0f; // target-major order
        // The pattern's (+-0.5, 0, 0) doubled and turned 90 degrees about +Y lands on the Z axis.
        CHECK(p.position.x == doctest::Approx(tx).epsilon(1e-4));
        CHECK(std::abs(p.position.z) == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(p.yaw == doctest::Approx(math::radians(90.0f)));
        CHECK(p.scale == doctest::Approx(2.0f));
        CHECK(r.asset_of(p) == "prefabs/rock.vprefab");
        CHECK(r.attribute(p, "side") == 0.0f); // the source's values by default
        seeds.push_back(p.seed);
    }
    CHECK(r.points[0].position.z == doctest::Approx(-r.points[1].position.z));
    std::sort(seeds.begin(), seeds.end());
    CHECK(std::adjacent_find(seeds.begin(), seeds.end()) == seeds.end());
    // Same graph, same copies.
    const auto again = graph::evaluate_procedural_graph(g);
    REQUIRE(again.ok());
    CHECK(again.points[3].seed == r.points[3].seed);

    // Without rotate and scale the pattern is only moved; attributes = points keeps the targets' values.
    g.node(copy)->inputs.set("rotate", Value(false));
    g.node(copy)->inputs.set("scale", Value(false));
    g.node(copy)->inputs.set("attributes", Value("points"));
    r = graph::evaluate_procedural_graph(g);
    REQUIRE_MESSAGE(r.ok(), r.error_text());
    CHECK(r.points[0].position.x == doctest::Approx(-5.5f));
    CHECK(r.points[0].position.z == doctest::Approx(0.0f));
    CHECK(r.points[0].scale == doctest::Approx(1.0f));
    CHECK(r.points[0].yaw == doctest::Approx(0.0f));
    CHECK(r.attribute(r.points[0], "side") == 7.0f);

    g.node(copy)->inputs.set("attributes", Value("both"));
    CHECK_FALSE(graph::evaluate_procedural_graph(g).ok());
    g.node(copy)->inputs.set("attributes", Value("source"));
    // The product of both sides is limited like every node's output.
    g.node(targets)->inputs.set("count_x", Value(1000.0));
    g.node(targets)->inputs.set("count_z", Value(600.0));
    const auto big = graph::evaluate_procedural_graph(g);
    CHECK_FALSE(big.ok());
    CHECK(big.error_text().find("Copy Points would make 1200000 points") != std::string::npos);
}
