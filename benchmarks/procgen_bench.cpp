// SPDX-License-Identifier: Apache-2.0
// Procedural graph benchmarks (ADR-2696). "pcg/evaluate_*" time graph::evaluate_procedural_graph on
// an analytic rolling surface (items: output points); "pcg/rebuild_*" time one
// ProceduralGraphSystem update of a 10 000-point component, either moving every object after the
// surface changes (ADR-2693) or spawning every object again after its primitive changes (items:
// objects placed).
#include "bench_harness.hpp"

#include "gamut/graph/procedural_graph.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/scene/scene.hpp"

#include <cmath>
#include <cstdint>
#include <string>

using namespace gamut;
using json::Value;

namespace {

// side x side grid -> Noise Filter -> Project -> Random Keep -> Transform -> Output.
graph::ScriptGraph forest(double side) {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Procedural;
    const std::uint32_t grid = g.add_node("pcg.grid");
    g.node(grid)->inputs.set("count_x", Value(side));
    g.node(grid)->inputs.set("count_z", Value(side));
    g.node(grid)->inputs.set("spacing", Value(1.0));
    g.node(grid)->inputs.set("jitter", Value(0.8));
    const std::uint32_t noise = g.add_node("pcg.noise");
    g.node(noise)->inputs.set("threshold", Value(0.0));
    const std::uint32_t project = g.add_node("pcg.project");
    const std::uint32_t keep = g.add_node("pcg.random");
    g.node(keep)->inputs.set("keep", Value(1.0));
    const std::uint32_t turn = g.add_node("pcg.transform");
    g.node(turn)->inputs.set("scale_min", Value(0.8));
    g.node(turn)->inputs.set("scale_max", Value(1.2));
    g.node(turn)->inputs.set("align_to_normal", Value(true));
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    (void)g.connect(grid, "points", noise, "points");
    (void)g.connect(noise, "inside", project, "points");
    (void)g.connect(project, "points", keep, "points");
    (void)g.connect(keep, "inside", turn, "points");
    (void)g.connect(turn, "points", out, "points");
    return g;
}

graph::SurfaceSampler hills(float lift) {
    return [lift](float x, float z, graph::SurfaceHit& hit) {
        hit.height = std::sin(x * 0.05f) * std::cos(z * 0.05f) * 8.0f + lift;
        hit.normal = math::normalize(math::Vec3{-std::cos(x * 0.05f) * 0.4f, 1.0f, std::sin(z * 0.05f) * 0.4f});
        return true;
    };
}

} // namespace

int main(int argc, char** argv) {
    bench::Harness h(bench::parse_options(argc, argv));

    for (const double side : {100.0, 316.0}) {
        const std::string name = "pcg/evaluate_forest_" + std::to_string(std::lround(side * side / 1000)) + "k";
        if (!h.selected(name)) continue;
        const graph::ScriptGraph g = forest(side);
        graph::ProceduralContext ctx;
        ctx.surface = hills(0.0f);
        const auto probe = graph::evaluate_procedural_graph(g, ctx);
        h.run(name, probe.points.size(), [&] { bench::do_not_optimize(graph::evaluate_procedural_graph(g, ctx).points.size()); });
    }

    if (h.selected("pcg/evaluate_copy_points_100k")) {
        // 10 000 targets x a 10-point pattern.
        graph::ScriptGraph g = forest(100.0);
        const std::uint32_t pattern = g.add_node("pcg.grid");
        g.node(pattern)->inputs.set("count_x", Value(5.0));
        g.node(pattern)->inputs.set("count_z", Value(2.0));
        g.node(pattern)->inputs.set("spacing", Value(0.3));
        const std::uint32_t copy = g.add_node("pcg.copy_points");
        const graph::GraphNode* out = nullptr;
        for (const auto& n : g.nodes)
            if (n.type == graph::kProceduralOutputNode) out = &n;
        const std::uint32_t out_id = out->id;
        std::uint32_t turn = 0;
        for (const auto& n : g.nodes)
            if (n.type == "pcg.transform") turn = n.id;
        g.disconnect_input(out_id, "points");
        (void)g.connect(turn, "points", copy, "points");
        (void)g.connect(pattern, "points", copy, "source");
        (void)g.connect(copy, "points", out_id, "points");
        graph::ProceduralContext ctx;
        ctx.surface = hills(0.0f);
        const auto probe = graph::evaluate_procedural_graph(g, ctx);
        h.run("pcg/evaluate_copy_points_100k", probe.points.size(),
              [&] { bench::do_not_optimize(graph::evaluate_procedural_graph(g, ctx).points.size()); });
    }

    for (const bool reuse : {true, false}) {
        const std::string name = reuse ? "pcg/rebuild_10k_move" : "pcg/rebuild_10k_respawn";
        if (!h.selected(name)) continue;
        const std::string text = graph::serialize_graph(forest(100.0));
        float lift = 0.0f;
        std::uint64_t revision = 1;
        procgen::ProceduralGraphSettings settings;
        settings.loader = [&](std::string_view) -> Result<std::string> { return text; };
        settings.surface = [&](scene::Scene&) { return hills(lift); };
        settings.surface_revision = [&](scene::Scene&) { return revision; };
        procgen::ProceduralGraphSystem sys(settings);
        scene::Scene s;
        const scene::Entity owner = s.create("Forest");
        s.world().add<procgen::ProceduralGraphComponent>(owner).graph = "world/forest.vpcg";
        (void)sys.update(s);
        const std::uint64_t items = sys.stats().points;
        bool sphere = false;
        h.run(name, items, [&] {
            if (reuse) {
                lift += 0.1f;
                ++revision;
            } else {
                sphere = !sphere;
                s.world().get<procgen::ProceduralGraphComponent>(owner)->default_primitive = sphere ? "sphere" : "cube";
            }
            (void)sys.update(s);
            bench::do_not_optimize(sys.stats().points);
        });
    }
    return h.finish();
}
