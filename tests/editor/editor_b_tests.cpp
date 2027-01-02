// SPDX-License-Identifier: Apache-2.0
// Editor driven headlessly on the GPU, continued: split from editor_tests.cpp so neither
// translation unit is big enough to crash MSVC (ADR-1475).
#include "../render/gpu_fixture.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/core/process.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/animation/lipsync.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/traffic/traffic.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/simulation.hpp"
#include "gamut/scene/prefab.hpp"

#include "gamut/render/image.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/project/starter_materials.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/graph/material_graph.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/script/script.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/particles/effects.hpp"
#include "gamut/particles/particles.hpp"
#include <limits>
#include <cmath>
#include <imgui.h>
#include <imgui_internal.h>
#include <fstream>
#include <thread>

#include <algorithm>
#include <map>
#include <iterator>
#include <chrono>
#include <optional>
#include <filesystem>
#include <set>

#include "../embody/embody_rig.hpp"
#include "gamut/embody/embody.hpp"

using namespace gamut;
using namespace gamut::scene;
using gamut::test::channel;
using gamut::test::gpu;
using gamut::test::pixel;
namespace sfs = std::filesystem;

#include "editor_harness.hpp"

using namespace gamut::test::editor_harness;

TEST_CASE("editor: merge_edit applies only the fields changed on the primary") {
    auto parse = [](const char* t) { return *json::parse(t); };
    const auto before = parse(R"({"Transform":{"position":[0,0,0],"scale":[1,1,1]},"Rotator":{"degrees_per_second":10}})");
    const auto after = parse(R"({"Transform":{"position":[0,5,0],"scale":[1,1,1]},"MeshRenderer":{"primitive":"cube"}})");
    const auto target = parse(R"({"Transform":{"position":[1,2,3],"scale":[2,2,2]},"Rotator":{"degrees_per_second":99},"Light":{"type":"point"}})");
    const auto out = editor::merge_edit(before, after, target);
    CHECK(out["Transform"]["position"][0].as_number() == 1);
    CHECK(out["Transform"]["position"][1].as_number() == 5); // only y changed
    CHECK(out["Transform"]["position"][2].as_number() == 3);
    CHECK(out["Transform"]["scale"][0].as_number() == 2);    // untouched
    CHECK(out.find("Rotator") == nullptr);                   // removed on the primary
    CHECK(out["MeshRenderer"]["primitive"].as_string() == "cube"); // added on the primary
    CHECK(out["Light"]["type"].as_string() == "point");      // the target's own component stays
    CHECK(editor::merge_edit(before, before, target) == target);
}

TEST_CASE("editor: range, box and multi-entity editing of the selection") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Multi", "Multi", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const auto order = h.ed->hierarchy_order();
    REQUIRE(order.size() > 6);
    CHECK(order.size() == s.world().alive_count());

    // Shift+click range in hierarchy order; the clicked entity is primary.
    h.ed->select(order[1]);
    h.ed->select_range(order[4]);
    CHECK(h.ed->selection().size() == 4);
    CHECK(h.ed->selected() == order[4]);
    h.ed->select_range(order[2]); // extending again keeps the earlier picks
    CHECK(h.ed->selection().size() == 4);
    CHECK(h.ed->selected() == order[2]);

    // Box select: the whole viewport picks many objects, an empty corner none; additive keeps.
    const math::Vec2 size{800, 450};
    h.ed->clear_selection();
    CHECK(h.ed->box_select({0, 0}, {1, 1}, size) == 0);
    const std::size_t all = h.ed->box_select({0, 0}, size, size);
    CHECK(all >= 4);
    CHECK(h.ed->selection().size() == all);
    // Prefab parts collapse to their instance: no selected entity is a part of a selected instance.
    for (const Uuid& id : h.ed->selection()) {
        const auto e = s.find(id);
        const auto root = scene::instance_root(s, e);
        CHECK((root.is_null() || root == e));
    }
    h.ed->clear_selection();
    const std::size_t left = h.ed->box_select({0, 0}, {size.x * 0.5f, size.y}, size);
    const std::size_t right = h.ed->box_select({size.x * 0.5f, 0}, size, size, true);
    CHECK(left + right >= all - 1);
    CHECK(h.ed->selection().size() == left + right);

    // Multi edit: changing the primary's position.y moves every selected entity's y only.
    const auto a = h.ed->create_entity(editor::Primitive::Cube);
    const auto b = h.ed->create_entity(editor::Primitive::Sphere);
    s.world().get<scene::Transform>(a)->position = {1, 0, 0};
    s.world().get<scene::Transform>(b)->position = {-3, 2, 7};
    h.ed->select(b);
    h.ed->select(a, true); // a is primary
    const json::Value before = s.save_entity(a);
    s.world().get<scene::Transform>(a)->position.y = 4;
    s.world().add<gameplay::RotatorComponent>(a);
    h.ed->apply_multi_edit(a, before);
    const auto* tb = s.world().get<scene::Transform>(b);
    CHECK(tb->position.x == doctest::Approx(-3));
    CHECK(tb->position.y == doctest::Approx(4));
    CHECK(tb->position.z == doctest::Approx(7));
    CHECK(s.world().has<gameplay::RotatorComponent>(b));
}

TEST_CASE("editor: material graphs are created, edited on the canvas and shade the open material") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MatGraph", "MatGraph", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity box = ed.create_entity(editor::Primitive::Cube);
    ed.rename(box, "Orb");
    ed.select(box);
    ed.new_material_for_selection();
    const Uuid mat = ed.edit_scene().world().get<MeshRendererComponent>(box)->material_asset;
    REQUIRE_FALSE(mat.is_nil());

    // A new material graph is a shader asset with the starter graph; it opens in the Graph Editor
    // with the material node library.
    auto id = ed.create_material_graph();
    REQUIRE(id.ok());
    const Uuid graph = *id;
    const auto* rec = ed.assets()->find(graph);
    REQUIRE(rec);
    CHECK(rec->path == "shaders/MaterialGraph.vmatgraph");
    CHECK(rec->kind == assets::AssetKind::Shader);
    REQUIRE(ed.open_graph_editor(graph).ok());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);

    // Script nodes and variables do not belong in material graphs.
    CHECK(ed.graph_add_node("debug.log") == 0);
    CHECK_FALSE(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(1.0), true}));

    // Fresnel rim * Parameter 0 colour -> emission.
    std::uint32_t out = 0;
    for (const auto& n : ed.editing_graph().nodes)
        if (n.type == graph::kMaterialOutputNode) out = n.id;
    REQUIRE(out != 0);
    const auto fres = ed.graph_add_node("mat.fresnel", 0, 300);
    const auto param = ed.graph_add_node("mat.param0", 0, 420);
    const auto mul = ed.graph_add_node("mat.multiply", 260, 340);
    REQUIRE(fres);
    REQUIRE(param);
    REQUIRE(mul);
    CHECK(ed.graph_connect(fres, "value", mul, "a"));
    CHECK(ed.graph_connect(param, "rgb", mul, "b"));
    CHECK(ed.graph_connect(mul, "result", out, "emissive"));
    CHECK(ed.graph_set_literal(fres, "power", json::Value(2.0)));
    CHECK(ed.graph_set_literal(out, "roughness", json::Value(0.3)));
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);

    // Undo/redo keep the material domain.
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);
    REQUIRE(ed.graph_redo());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Material);

    // Assigned to the open material and saved: the renderer compiles the graph.
    ed.open_material_editor(mat);
    CHECK(ed.set_editing_material_shader(graph));
    REQUIRE(ed.save_graph().ok());
    const auto glsl = runtime::load_surface_shader_code(*ed.assets(), graph);
    REQUIRE(glsl.ok());
    CHECK(glsl->find("s.roughness = 0.3;") != std::string::npos);
    CHECK(glsl->find("s.emissive = ") != std::string::npos);
    auto mat_file = ed.assets()->load_material(mat);
    REQUIRE(mat_file);
    CHECK(mat_file->shader == graph);
    h.frames(3); // Material Editor shows the compile status, viewport renders with the graph
    const auto& msgs = ed.messages();
    CHECK(std::none_of(msgs.begin(), msgs.end(), [](const std::string& m) { return m.find("does not compile") != std::string::npos; }));

    // A broken graph is saved but reported.
    REQUIRE(ed.graph_remove_node(out));
    CHECK_FALSE(ed.graph_diagnostics().empty());
    REQUIRE(ed.save_graph().ok());
    CHECK(std::any_of(ed.messages().begin(), ed.messages().end(), [](const std::string& m) { return m.find("1 error") != std::string::npos; }));
    h.frames(2);
}

TEST_CASE("editor: procedural graphs are created, opened with their own nodes and generate onto the terrain (ADR-2501)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Scatter", "Scatter", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    REQUIRE(ed.create_terrain().ok());
    h.frames(3); // the terrain's height field is resolved

    auto id = ed.create_procedural_graph();
    REQUIRE(id.ok());
    const auto* rec = ed.assets()->find(*id);
    REQUIRE(rec);
    CHECK(rec->path == "world/ProceduralGraph.vpcg");
    CHECK(rec->kind == assets::AssetKind::ProceduralGraph); // ADR-2686
    REQUIRE(ed.open_graph_editor(*id).ok());
    CHECK(ed.editing_graph().domain == graph::GraphDomain::Procedural);
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2);
    // Script nodes and variables do not belong here; procedural nodes do.
    CHECK(ed.graph_add_node("debug.log") == 0);
    CHECK_FALSE(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(1.0), true}));
    const auto extra = ed.graph_add_node("pcg.random", 0, 300);
    CHECK(extra != 0);
    REQUIRE(ed.graph_remove_node(extra));
    REQUIRE(ed.save_graph().ok());

    Scene& s = ed.edit_scene();
    auto n = ed.generate_procedural_graph();
    REQUIRE_MESSAGE(n.ok(), n.error().message);
    CHECK(*n > 0);
    Entity root{};
    std::size_t roots = 0;
    s.world().each<scene::Name>([&](Entity e, scene::Name& name) {
        if (name.value.starts_with("Procedural: world/ProceduralGraph.vpcg")) {
            root = e;
            ++roots;
        }
    });
    REQUIRE(roots == 1);
    CHECK(s.world().get<scene::TransientComponent>(root) != nullptr);
    const auto kids = s.children(root);
    CHECK(kids.size() == *n);
    for (const Entity k : kids) {
        const auto* t = s.world().get<scene::Transform>(k);
        REQUIRE(t);
        const auto ground = terrain::height_at(s, t->position.x, t->position.z);
        REQUIRE(ground);
        CHECK(t->position.y == doctest::Approx(*ground).epsilon(1e-3));
        CHECK(s.world().get<MeshRendererComponent>(k)->primitive == "cube");
    }
    // Generating again replaces the previous points; Clear removes them; saving never keeps them.
    REQUIRE(ed.generate_procedural_graph().ok());
    roots = 0;
    s.world().each<scene::Name>([&](Entity, scene::Name& name) { roots += name.value.starts_with("Procedural: ") ? 1 : 0; });
    CHECK(roots == 1);
    CHECK(json::stringify(s.save()).find("Procedural: ") == std::string::npos);
    ed.clear_procedural_preview();
    roots = 0;
    s.world().each<scene::Name>([&](Entity, scene::Name& name) { roots += name.value.starts_with("Procedural: ") ? 1 : 0; });
    CHECK(roots == 0);

    // A Procedural Graph component keeps the points in the scene: built in edit mode, not saved.
    const Entity scatter = ed.create_entity(editor::Primitive::Empty);
    s.world().add<procgen::ProceduralGraphComponent>(scatter).graph = "world/ProceduralGraph.vpcg";
    h.frames(2);
    const std::size_t placed = s.children(scatter).size();
    CHECK(placed == *n);
    CHECK(json::stringify(s.save()).find("Point 0") == std::string::npos);
    REQUIRE(ed.save_graph().ok()); // rebuilds the component's points from the saved graph
    h.frames(2);
    CHECK(s.children(scatter).size() == placed);
    h.frames(2);
}

TEST_CASE("editor: Generate previews Mesh Surface over scene meshes and Volume Sampler in volumes (ADR-2682)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Moss", "Moss", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_procedural_graph();
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    // Keep only the Output, then feed it from one source node.
    std::uint32_t out = 0;
    std::vector<std::uint32_t> others;
    for (const auto& node : ed.editing_graph().nodes) {
        if (node.type == graph::kProceduralOutputNode)
            out = node.id;
        else
            others.push_back(node.id);
    }
    REQUIRE(out != 0);
    for (const std::uint32_t n : others)
        REQUIRE(ed.graph_remove_node(n));
    const std::uint32_t moss = ed.graph_add_node("pcg.mesh_surface", 0, 0);
    REQUIRE(moss != 0);
    REQUIRE(ed.graph_set_literal(moss, "mesh", json::Value(std::string("Rock"))));
    REQUIRE(ed.graph_set_literal(moss, "count", json::Value(20.0)));
    REQUIRE(ed.graph_connect(moss, "points", out, "points"));

    Scene& s = ed.edit_scene();
    const Entity rock = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(rock)->value = "Rock";
    s.world().get<scene::Transform>(rock)->position = {5, 0, 0};
    auto n = ed.generate_procedural_graph();
    REQUIRE_MESSAGE(n.ok(), n.error().message);
    CHECK(*n == 20);
    const auto preview_points = [&] {
        std::vector<math::Vec3> pts;
        s.world().each<scene::Name>([&](Entity e, scene::Name& name) {
            if (name.value.starts_with("Procedural: "))
                for (const Entity k : s.children(e))
                    pts.push_back(s.world_matrix(k).transform_point({}));
        });
        return pts;
    };
    for (const math::Vec3 p : preview_points()) { // on the unit cube's faces around (5, 0, 0)
        const math::Vec3 l = p - math::Vec3{5, 0, 0};
        CHECK(std::max({std::abs(l.x), std::abs(l.y), std::abs(l.z)}) == doctest::Approx(0.5f).epsilon(1e-3));
    }

    // A Procedural Volume entity: 3 x 3 x 3 lattice points at spacing 1.
    REQUIRE(ed.graph_remove_node(moss));
    const std::uint32_t fill = ed.graph_add_node("pcg.volume_sample", 0, 0);
    REQUIRE(fill != 0);
    REQUIRE(ed.graph_set_literal(fill, "volume", json::Value(std::string("Cloud"))));
    REQUIRE(ed.graph_connect(fill, "points", out, "points"));
    const Entity cloud = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Name>(cloud)->value = "Cloud";
    s.world().get<scene::Transform>(cloud)->position = {10, 0, 0};
    s.world().add<procgen::ProceduralVolumeComponent>(cloud).size = {2.5f, 2.5f, 2.5f};
    n = ed.generate_procedural_graph();
    REQUIRE_MESSAGE(n.ok(), n.error().message);
    CHECK(*n == 27);
    for (const math::Vec3 p : preview_points())
        CHECK(std::abs(p.x - 10.0f) <= 1.0001f);
    ed.clear_procedural_preview();
    h.frames(2);
}

TEST_CASE("editor: terrain is created as an asset and entity, collides in play mode and undoes") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Land", "Land", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const auto* comp = s.world().get<terrain::TerrainComponent>(*made);
    REQUIRE(comp);
    const assets::AssetRecord* rec = ed.assets()->find(comp->data);
    REQUIRE(rec);
    CHECK(rec->path == "terrain/Terrain.vterrain");
    CHECK(rec->kind == assets::AssetKind::Terrain);
    CHECK(ed.assets()->load_terrain(comp->data).ok());
    h.frames(3); // edit mode builds and draws the chunks
    const auto* rt = s.world().get<terrain::TerrainRuntime>(*made);
    REQUIRE(rt);
    CHECK(rt->chunks.size() == 16);
    auto second = ed.create_terrain();
    REQUIRE(second.ok());
    CHECK(ed.assets()->find(s.world().get<terrain::TerrainComponent>(*second)->data)->path == "terrain/Terrain_2.vterrain");
    ed.undo();
    CHECK(s.find(s.uuid(*made)) == *made);
    std::size_t terrains = 0;
    s.world().each<terrain::TerrainComponent>([&](Entity, terrain::TerrainComponent&) { ++terrains; });
    CHECK(terrains == 1);

    // Saved scenes keep the component; play mode gives the terrain a height-field collider.
    REQUIRE(ed.save_scene().ok());
    ed.play();
    h.frames(4);
    REQUIRE(ed.play_scene());
    bool collider = false;
    ed.play_scene()->world().each<physics::StaticHeightfieldComponent>(
        [&](Entity, physics::StaticHeightfieldComponent& c) { collider = c.resolution == 129; });
    CHECK(collider);
    ed.stop();
}

TEST_CASE("editor: terrain strokes sculpt and paint, undo and redo, and are written on save") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sculpt", "Sculpt", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    const auto* comp = s.world().get<terrain::TerrainComponent>(t);
    REQUIRE(comp);
    const Uuid data_id = comp->data;
    const std::filesystem::path file = ed.assets()->assets_dir() / ed.assets()->find(data_id)->path;
    h.frames(2);
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const auto original = data->heights;
    const auto original_splat = data->splat;
    const std::size_t centre = data->index(64, 64);

    // The editor camera looks at the terrain centre: the ray under the viewport centre hits it.
    const auto hover = ed.terrain_under({400, 300}, {800, 600});
    REQUIRE(hover);
    CHECK(hover->entity == t);
    CHECK(ed.pick({400, 300}, {800, 600}) == t);

    ed.select(t, false);
    ed.set_terrain_tool(true);
    ed.terrain_brush() = {.mode = terrain::BrushMode::Raise, .radius = 10, .strength = 1};
    const std::size_t undo_before = ed.undo_stack().size();
    const math::Vec3 p = s.world().get<scene::Transform>(t)->position;
    REQUIRE(ed.begin_terrain_stroke(t, p));
    CHECK(ed.terrain_stroke_active());
    for (int i = 0; i < 5; ++i) ed.continue_terrain_stroke(p + math::Vec3{static_cast<float>(i), 0, 0}, 0.1f);
    ed.end_terrain_stroke();
    CHECK_FALSE(ed.terrain_stroke_active());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    const float raised = data->heights[centre];
    CHECK(raised > original[centre]);
    CHECK(ed.unsaved_terrains() == 1);

    // An empty stroke records nothing; Shift-inverted strokes lower.
    REQUIRE(ed.begin_terrain_stroke(t, p));
    ed.end_terrain_stroke();
    CHECK(ed.undo_stack().size() == undo_before + 1);
    REQUIRE(ed.begin_terrain_stroke(t, p, true));
    ed.continue_terrain_stroke(p, 0.05f);
    ed.end_terrain_stroke();
    CHECK(data->heights[centre] < raised);
    ed.undo();
    CHECK(data->heights[centre] == doctest::Approx(raised));
    ed.undo();
    CHECK(data->heights == original);
    ed.redo();
    CHECK(data->heights[centre] == doctest::Approx(raised));

    // Stamp (ADR-0971): dragging places the shape once; Shift digs it in; one undo step each.
    {
        const auto before = data->heights;
        ed.terrain_brush() = {.mode = terrain::BrushMode::Stamp, .radius = 12, .strength = 1, .falloff = 0, .stamp_height = 4};
        REQUIRE(ed.begin_terrain_stroke(t, p));
        ed.continue_terrain_stroke(p, 0.1f);
        const auto once = data->heights;
        for (int i = 1; i < 6; ++i) ed.continue_terrain_stroke(p + math::Vec3{static_cast<float>(i), 0, 0}, 0.1f);
        CHECK(data->heights == once); // no smeared copies
        ed.end_terrain_stroke();
        const std::size_t undo_stamp = ed.undo_stack().size(); // the pending redo was dropped
        CHECK(data->heights[centre] > before[centre]);
        REQUIRE(ed.terrain_brush().stamp); // the default Mountain preset was built on demand
        REQUIRE(ed.begin_terrain_stroke(t, p, true));
        ed.continue_terrain_stroke(p, 0.1f);
        ed.end_terrain_stroke();
        CHECK(ed.undo_stack().size() == undo_stamp + 1); // one undo step per stamp
        CHECK(data->heights[centre] == doctest::Approx(before[centre]).epsilon(0.002)); // dug back out
        ed.undo();
        ed.undo();
        CHECK(data->heights == before);
    }

    // Painting, then whole-terrain operations, all undoable.
    ed.terrain_brush() = {.mode = terrain::BrushMode::Paint, .radius = 8, .strength = 1, .layer = 3};
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 10; ++i) ed.continue_terrain_stroke(p, 0.25f);
    ed.end_terrain_stroke();
    CHECK(terrain::unpack_weights(data->splat[centre]).w > 0.9f);
    REQUIRE(ed.generate_terrain(t, {.seed = 9}).ok());
    const auto generated = data->heights;
    CHECK(generated != original);
    REQUIRE(ed.auto_paint_terrain(t).ok());
    ed.undo();
    ed.undo();
    CHECK(terrain::unpack_weights(data->splat[centre]).w > 0.9f);
    CHECK(data->heights[centre] == doctest::Approx(raised));
    ed.redo();
    CHECK(data->heights == generated);

    // Saving writes the heightfield; the file reloads with the edits (16-bit quantized).
    REQUIRE(ed.save_scene().ok());
    CHECK(ed.unsaved_terrains() == 0);
    auto loaded = terrain::load_file(file);
    REQUIRE(loaded.ok());
    CHECK(loaded->heights[centre] == doctest::Approx(generated[centre]).epsilon(1e-4));
    // Asset reloads keep the edited data.
    h.frames(3);
    CHECK(s.world().get<terrain::TerrainRuntime>(t)->data == data);
    (void)original_splat;

    // Paint detail (ADR-1289): finer splat grid, undoable, painted, saved as version 6.
    {
        const auto splat_before = data->splat;
        CHECK_FALSE(ed.set_terrain_splat_scale(t, 3).ok());
        REQUIRE(ed.set_terrain_splat_scale(t, 2).ok());
        CHECK(data->splat_scale == 2);
        CHECK(data->splat.size() == data->splat_count());
        CHECK(data->splat[data->splat_index_at(64, 64)] == splat_before[centre]); // shared samples kept
        ed.undo();
        CHECK(data->splat_scale == 1);
        CHECK(data->splat == splat_before);
        ed.redo();
        CHECK(data->splat_scale == 2);
        ed.terrain_brush() = {.mode = terrain::BrushMode::Paint, .radius = 3, .strength = 1, .layer = 11};
        REQUIRE(ed.begin_terrain_stroke(t, p));
        for (int i = 0; i < 10; ++i) ed.continue_terrain_stroke(p, 0.25f);
        ed.end_terrain_stroke();
        CHECK(data->sample_weights(data->splat_index_at(64, 64))[11] > 0.9f);
        ed.undo();
        CHECK(data->sample_weights(data->splat_index_at(64, 64))[11] == 0.0f);
        ed.redo();
        REQUIRE(ed.save_scene().ok());
        auto fine = terrain::load_file(file);
        REQUIRE(fine.ok());
        CHECK(fine->splat_scale == 2);
        CHECK(fine->sample_weights(fine->splat_index_at(64, 64))[11] > 0.9f);
        ed.undo();
        ed.undo(); // back to the height grid for the rest of the test
        CHECK(data->splat_scale == 1);
    }

    // Foliage scatters on the generated terrain as an undoable child entity.
    auto bush = ed.add_foliage(t, -1);
    REQUIRE(bush.ok());
    CHECK(s.children(t).size() == 1);
    CHECK(s.world().get<terrain::FoliageComponent>(*bush)->layer == -1);
    CHECK(s.world().has<MeshRendererComponent>(*bush));
    // The default species is a procedural grass tuft, not a primitive (ADR-0969).
    REQUIRE(s.world().get<procgen::TreeComponent>(*bush));
    CHECK(s.world().get<procgen::TreeComponent>(*bush)->kind == procgen::TreeKind::Grass);
    CHECK(s.world().get<MeshRendererComponent>(*bush)->primitive.empty());
    REQUIRE(s.world().get<ProceduralMeshComponent>(*bush));
    CHECK(s.world().get<ProceduralMeshComponent>(*bush)->mesh->indices.size() / 3 < 256);
    CHECK(s.children(*bush).empty()); // no empty trunk child
    h.frames(2);
    const auto* frt = s.world().get<terrain::FoliageRuntime>(*bush);
    REQUIRE(frt);
    CHECK(frt->instances > 100u);
    ed.undo();
    CHECK(s.children(t).empty());
    ed.redo();
    CHECK(s.children(t).size() == 1);

    // Clear paints a clearing into the foliage (ADR-0409): one undo step, saved with the field.
    REQUIRE(s.children(t).size() == 1);
    const Entity grove = s.children(t)[0]; // redo recreated the entity
    h.frames(2);
    REQUIRE(s.world().get<terrain::FoliageRuntime>(grove));
    const std::uint32_t grown = s.world().get<terrain::FoliageRuntime>(grove)->instances;
    ed.select(t, false); // adding foliage selected the new child
    ed.terrain_brush() = {.mode = terrain::BrushMode::Clear, .radius = 12, .strength = 1};
    const std::size_t undo_clear = ed.undo_stack().size();
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 6; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    CHECK(ed.undo_stack().size() == undo_clear + 1);
    REQUIRE(data->has_foliage_mask());
    CHECK(data->foliage[centre] == 0);
    h.frames(2);
    const std::uint32_t thinned = s.world().get<terrain::FoliageRuntime>(grove)->instances;
    CHECK(thinned < grown);
    REQUIRE(ed.save_scene().ok());
    auto with_mask = terrain::load_file(file);
    REQUIRE(with_mask.ok());
    CHECK(with_mask->foliage == data->foliage);
    ed.undo();
    CHECK(data->foliage[centre] == 255);
    h.frames(2);
    CHECK(s.world().get<terrain::FoliageRuntime>(grove)->instances == grown);

    Entity none = s.create("Empty");
    CHECK_FALSE(ed.add_foliage(none).ok());
}

TEST_CASE("studio: Add Tree Foliage scatters a procedural tree species with impostors (ADR-0962)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TreeSpecies", "TreeSpecies", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    h.frames(2);
    const std::size_t undo_before = ed.undo_stack().size();
    auto forest = ed.add_tree_foliage(t, -1);
    REQUIRE(forest.ok());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    const auto* tree = s.world().get<procgen::TreeComponent>(*forest);
    REQUIRE(tree);
    CHECK(tree->single_mesh);
    CHECK(tree->kind == procgen::TreeKind::Branched);
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->impostor_distance > 0.0f);
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->footprint > 0.0f); // clears the ground under trunks (ADR-0968)
    CHECK(s.world().get<terrain::FoliageComponent>(*forest)->priority > 0);
    REQUIRE(s.world().get<ProceduralMeshComponent>(*forest));
    CHECK(s.children(*forest).empty());
    h.frames(2);
    const auto* rt = s.world().get<terrain::FoliageRuntime>(*forest);
    REQUIRE(rt);
    CHECK(rt->instances > 10u);
    CHECK(ed.foliage_layers(t).size() == 1);
    ed.undo();
    CHECK(s.children(t).empty());
    ed.redo();
    REQUIRE(s.children(t).size() == 1);
    h.frames(2); // the recreated entity rebuilds its tree mesh
    const Entity again = s.children(t)[0];
    CHECK(s.world().get<ProceduralMeshComponent>(again));
    CHECK(s.world().get<terrain::FoliageRuntime>(again)->instances == rt->instances);
    CHECK_FALSE(ed.add_tree_foliage(s.create("Empty")).ok());
}

TEST_CASE("studio: foliage species palette gives a layer its own density in one undo step (ADR-0955)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Species", "Species", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    const Uuid data_id = s.world().get<terrain::TerrainComponent>(t)->data;
    const std::filesystem::path file = ed.assets()->assets_dir() / ed.assets()->find(data_id)->path;
    h.frames(2);
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const std::size_t centre = data->index(64, 64);
    const math::Vec3 p = s.world().get<WorldTransform>(t)->matrix.transform_point(
        {0, data->heights[centre] * s.world().get<terrain::TerrainComponent>(t)->size.y, 0});

    auto grass = ed.add_foliage(t, -1);
    auto trees = ed.add_foliage(t, -1);
    REQUIRE(grass.ok());
    REQUIRE(trees.ok());
    // ADR-0976: with the starter materials in the project, the default grass sways and bends.
    if (ed.assets()->find(project::starter_leaves_uuid()))
        CHECK(s.world().get<procgen::TreeComponent>(*grass)->leaf_material == project::starter_leaves_uuid());
    const std::vector<Entity> layers = ed.foliage_layers(t);
    REQUIRE(layers.size() == 2);
    CHECK(ed.foliage_layers(s.create("Empty")).empty());

    // Clearing the shared density first, so the copy into the new channel is observable.
    ed.select(t, false);
    ed.terrain_brush() = {.mode = terrain::BrushMode::Clear, .radius = 6, .strength = 1};
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 6; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    REQUIRE(data->has_foliage_mask());
    CHECK(data->foliage[centre] == 0);
    h.frames(2);
    const std::uint32_t trees_before = s.world().get<terrain::FoliageRuntime>(layers[1])->instances;

    // "Own": channel 1, seeded with the shared mask (same plants), and the brush follows.
    const std::size_t undo_own = ed.undo_stack().size();
    auto channel = ed.give_foliage_own_density(layers[1]);
    REQUIRE(channel.ok());
    CHECK(*channel == 1);
    CHECK(ed.undo_stack().size() == undo_own + 1);
    CHECK(s.world().get<terrain::FoliageComponent>(layers[1])->density_channel == 1);
    CHECK(data->foliage_channels[0] == data->foliage);
    CHECK(ed.terrain_brush().channel == 1);
    h.frames(2);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[1])->instances == trees_before);
    CHECK_FALSE(ed.give_foliage_own_density(layers[1]).ok()); // already has one

    // Planting channel 1 brings the trees back, the grass stays cleared.
    const std::uint32_t grass_cleared = s.world().get<terrain::FoliageRuntime>(layers[0])->instances;
    ed.terrain_brush().mode = terrain::BrushMode::Plant;
    REQUIRE(ed.begin_terrain_stroke(t, p));
    for (int i = 0; i < 8; ++i) ed.continue_terrain_stroke(p, 0.5f);
    ed.end_terrain_stroke();
    h.frames(2);
    CHECK(data->foliage_channels[0][centre] == 255);
    CHECK(data->foliage[centre] == 0);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[0])->instances == grass_cleared);
    CHECK(s.world().get<terrain::FoliageRuntime>(layers[1])->instances > trees_before);

    // Saved as a version 4 field with the channel.
    REQUIRE(ed.save_scene().ok());
    auto saved = terrain::load_file(file);
    REQUIRE(saved.ok());
    CHECK(saved->foliage_channels[0] == data->foliage_channels[0]);

    // Undo the plant stroke, then "Own": the layer is shared again and the channel is empty.
    ed.undo();
    ed.undo();
    CHECK(s.world().get<terrain::FoliageComponent>(s.children(t)[1])->density_channel == 0);
    CHECK(data->foliage_channels[0].empty());
    ed.redo();
    CHECK(s.world().get<terrain::FoliageComponent>(s.children(t)[1])->density_channel == 1);
    CHECK(data->foliage_channels[0] == data->foliage);

    // Picking a row points the brush at what that layer follows.
    ed.terrain_brush().mode = terrain::BrushMode::Raise;
    ed.paint_foliage_layer(s.children(t)[0]);
    CHECK(ed.terrain_brush().channel == 0);
    CHECK(ed.terrain_brush().mode == terrain::BrushMode::Plant);
    ed.paint_foliage_layer(s.children(t)[1]);
    CHECK(ed.terrain_brush().channel == 1);
}

TEST_CASE("editor: play sessions run behaviour trees and expose them to the AI debugger") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Brains", "Brains", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto tree_file = ed.assets()->assets_dir() / "ai" / "counter.vbt";
    std::filesystem::create_directories(tree_file.parent_path());
    REQUIRE(fs::write_text_atomic(tree_file, R"({"blackboard": {"mood": "curious"},
        "root": {"type": "sequence", "children": [{"type": "wait", "seconds": 0.01}, {"type": "set", "key": "done", "value": true}]}})").ok());
    Scene& s = ed.edit_scene();
    const Entity e = s.create("Thinker");
    s.world().add<ai::BehaviorTreeComponent>(e, ai::BehaviorTreeComponent{.tree = "ai/counter.vbt"});
    s.world().add<ai::PerceptionComponent>(e, ai::PerceptionComponent{});
    CHECK(ed.play_ai() == nullptr);
    CHECK(ed.ai_debug_lines(e).empty());
    ed.play();
    h.frames(10);
    REQUIRE(ed.play_ai() != nullptr);
    Scene& play = ed.active_scene();
    const Entity pe = play.find(s.uuid(e));
    REQUIRE_FALSE(pe.is_null());
    const auto d = ed.play_ai()->debug(play, pe);
    REQUIRE(d);
    CHECK(d->error.empty());
    CHECK(d->ticks >= 5);
    CHECK(d->completions >= 1);
    const auto lines = ed.ai_debug_lines(pe);
    REQUIRE(lines.size() >= 4);
    CHECK(lines[0].find("ai/counter.vbt") != std::string::npos);
    CHECK(lines[1].find("sequence") != std::string::npos);
    CHECK(std::find(lines.begin(), lines.end(), "bb mood = curious") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "bb done = true") != lines.end());
    ed.set_show_ai(true);
    ed.select(e, false);
    h.frames(2); // debugger window and perception overlay draw without errors
    ed.stop();
    CHECK(ed.play_ai() == nullptr);
}

TEST_CASE("editor: the Animation window previews and drives animation controllers") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Anim", "Anim", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const auto same_rotation = [](math::Quat a, math::Quat b) {
        return std::abs(std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) - 1.0f) <= 1e-4f;
    };
    const Entity leg = s.find_by_name("UpperLeg.L");
    const Transform authored = *s.world().get<Transform>(leg);
    const std::string clip_before = s.world().get<animation::AnimatorComponent>(robot)->clip;
    ed.set_show_animation(true);
    ed.select(robot, false);
    h.frames(2); // window with the Preview button
    CHECK(ed.animation_inspected() == nullptr);
    CHECK(ed.animation_debug_lines(robot).empty());

    // Edit-mode preview: the controller runs on the selected robot only.
    REQUIRE(ed.begin_animation_preview(robot));
    CHECK(ed.animation_previewing());
    CHECK(ed.animation_preview_target() == robot);
    auto lines = ed.animation_debug_lines(robot);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines[0] == "controller anim/characters/gamut_locomotion.vanim state Locomotion time 0.00");
    CHECK(std::find(lines.begin(), lines.end(), "weight Idle 1.00") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "param speed float = 0.00") != lines.end());
    REQUIRE(ed.set_animation_parameter(robot, "speed", 5.0f));
    CHECK_FALSE(ed.set_animation_parameter(robot, "nope", 1.0f));
    h.frames(10);
    lines = ed.animation_debug_lines(robot);
    CHECK(std::find(lines.begin(), lines.end(), "weight Run 1.00") != lines.end());
    CHECK(std::find(lines.begin(), lines.end(), "param speed float = 5.00") != lines.end());
    CHECK_FALSE(same_rotation(s.world().get<Transform>(leg)->rotation, authored.rotation)); // striding
    CHECK_FALSE(ed.dirty()); // previews are not edits
    REQUIRE(ed.fire_animation_trigger(robot, "jump"));
    h.frames(2);
    CHECK(ed.animation_debug_lines(robot)[0].find("state Jump") != std::string::npos);
    REQUIRE(ed.enter_animation_state(robot, "Locomotion"));
    CHECK_FALSE(ed.enter_animation_state(robot, "NoSuchState"));
    ed.set_animation_preview_paused(true);
    h.frames(3); // paused preview still draws
    // Saving ends the preview and restores the authored pose first.
    REQUIRE(ed.save_scene().ok());
    CHECK_FALSE(ed.animation_previewing());
    CHECK(same_rotation(s.world().get<Transform>(leg)->rotation, authored.rotation));
    CHECK(math::length(s.world().get<Transform>(leg)->position - authored.position) < 1e-6f);
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip == clip_before);

    // Play: the window reads and drives the live session (starting play ends a preview).
    REQUIRE(ed.begin_animation_preview(robot));
    ed.play();
    CHECK_FALSE(ed.animation_previewing());
    h.frames(5);
    Scene& play = ed.active_scene();
    const Entity probot = play.find(s.uuid(robot));
    REQUIRE_FALSE(probot.is_null());
    REQUIRE(ed.animation_inspected() != nullptr);
    CHECK_FALSE(ed.begin_animation_preview(probot)); // no edit previews while playing
    ed.select(probot, false);
    h.frames(2);
    lines = ed.animation_debug_lines(probot);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines[0].find("state Locomotion") != std::string::npos);
    CHECK(ed.fire_animation_trigger(probot, "jump"));
    h.frames(2);
    CHECK(ed.animation_debug_lines(probot)[0].find("state Jump") != std::string::npos);
    ed.stop();
    CHECK(ed.animation_inspected() == nullptr);

    // Layers: a weighted-mask upper-body layer shows in the window and its weight is adjustable.
    REQUIRE(fs::write_text_atomic(h.dir / "Anim" / "assets" / "anim" / "layered.vanim",
                             R"({ "states": [ { "name": "Idle", "clip": "Idle" } ],
                                  "layers": [ { "name": "Upper", "mask_weights": { "Spine": 0.4, "Chest": 1 },
                                                "states": [ { "name": "Wave", "clip": "Interact" } ] } ] })")
                .ok());
    s.world().get<animation::AnimatorComponent>(robot)->controller = "anim/layered.vanim";
    REQUIRE(ed.begin_animation_preview(robot));
    h.frames(3); // the Layers section draws
    lines = ed.animation_debug_lines(robot);
    const auto layer_line = std::find_if(lines.begin(), lines.end(), [](const std::string& l) { return l.starts_with("layer Upper"); });
    REQUIRE(layer_line != lines.end());
    CHECK(layer_line->starts_with("layer Upper override state Wave weight 1.00 nodes "));
    CHECK(layer_line->substr(layer_line->rfind(' ') + 1) != "0");
    REQUIRE(ed.set_animation_layer_weight(robot, "Upper", 0.5f));
    CHECK_FALSE(ed.set_animation_layer_weight(robot, "Nope", 0.5f));
    h.frames(2);
    lines = ed.animation_debug_lines(robot);
    CHECK(std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
              return l.starts_with("layer Upper override state Wave weight 0.50");
          }) != lines.end());
    ed.end_animation_preview();
}

TEST_CASE("editor: the sequencer panel edits, previews, records and saves sequences") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cine", "Cine", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    using sequencer::TrackType;
    const Entity rig = s.create("Rig");
    const Entity door = s.create("Door", rig);
    s.world().get<Transform>(door)->position = {1, 0, 0};
    const Entity cam = s.create("ShotCam");
    s.world().add<CameraComponent>(cam, CameraComponent{.primary = false});
    auto door_pos = [&] { return s.world().get<Transform>(door)->position; };
    ed.select(rig);

    // Create, open, assign.
    auto path = ed.create_sequence();
    REQUIRE(path.ok());
    CHECK(*path == "sequences/Sequence.vseq");
    REQUIRE(ed.assets()->find_path(*path));
    CHECK(ed.assets()->find_path(*path)->kind == assets::AssetKind::Sequence);
    REQUIRE(ed.open_sequence(*path).ok());
    CHECK(ed.sequencer_open());
    CHECK(ed.editing_sequence_path() == *path);
    CHECK(ed.editing_sequence()->duration == doctest::Approx(5));
    CHECK(ed.sequence_preview_player().is_null());
    h.frames(2); // panel with "No preview player"
    REQUIRE(ed.assign_sequence(rig));
    CHECK(s.world().get<sequencer::SequencePlayerComponent>(rig)->sequence == *path);
    CHECK(ed.sequence_preview_player() == rig);

    // Record a transform key, move the door, record another; scrubbing interpolates.
    const int tr = ed.sequence_add_track(TrackType::Transform, "Door");
    CHECK(tr == 0);
    const auto k0 = ed.sequence_record_transform(tr, 0);
    CHECK(k0.valid());
    ed.sequence_seek(0);
    CHECK(ed.sequence_previewing());
    s.world().get<Transform>(door)->position = {1, 4, 0};
    const auto k1 = ed.sequence_record_transform(tr, 2.0f);
    REQUIRE(k1.valid());
    REQUIRE(ed.editing_sequence()->tracks[0].position.size() == 2);
    CHECK(ed.editing_sequence()->tracks[0].rotation.size() == 2);
    ed.sequence_seek(1.0f);
    CHECK(door_pos().y == doctest::Approx(2));
    CHECK(ed.sequence_dirty());

    // Event and camera tracks.
    const int ev = ed.sequence_add_track(TrackType::Event);
    const auto ek = ed.sequence_add_key(ev, 1.5f, "boom");
    CHECK(ek.valid());
    CHECK(ed.editing_sequence()->tracks[1].events.at(0).name == "boom");
    const int ct = ed.sequence_add_track(TrackType::Camera);
    CHECK(ed.sequence_add_key(ct, 0.5f, "ShotCam").valid());
    ed.sequence_seek(1.0f);
    CHECK(s.world().get<CameraComponent>(cam)->primary);

    // Moving a transform key moves its rotation and scale keys too.
    const auto moved = ed.sequence_move_key(k1, 3.0f);
    REQUIRE(moved.valid());
    CHECK(*ed.sequence_key_time(moved) == doctest::Approx(3));
    CHECK(ed.editing_sequence()->tracks[0].rotation.back().time == doctest::Approx(3));
    CHECK(ed.editing_sequence()->tracks[0].scale.back().time == doctest::Approx(3));
    ed.sequence_seek(1.5f);
    CHECK(door_pos().y == doctest::Approx(2));

    // Delete, undo, redo.
    CHECK(ed.sequence_delete_key(ek));
    CHECK(ed.editing_sequence()->tracks[1].events.empty());
    CHECK(ed.sequence_undo());
    CHECK(ed.editing_sequence()->tracks[1].events.size() == 1);
    CHECK(ed.sequence_redo());
    CHECK(ed.editing_sequence()->tracks[1].events.empty());
    CHECK(ed.sequence_undo());

    // Real-time preview and the panel drawing with a selected key.
    ed.sequence_preview_play(true);
    h.frames(6);
    CHECK(ed.sequence_time() > 1.5f);
    ed.sequence_preview_play(false);
    (void)ed.sequence_add_key(ev, 2.5f, "late");
    h.frames(3);

    // Ending the preview restores the authored scene.
    ed.end_sequence_preview();
    CHECK_FALSE(ed.sequence_previewing());
    CHECK(door_pos() == math::Vec3{1, 0, 0});
    CHECK_FALSE(s.world().get<CameraComponent>(cam)->primary);

    // Save: the runtime accepts the file and our own write is not reported as an outside change.
    REQUIRE(ed.save_sequence().ok());
    CHECK_FALSE(ed.sequence_dirty());
    const auto file = ed.assets()->assets_dir() / *path;
    auto text = fs::read_text(file);
    REQUIRE(text.ok());
    auto parsed = sequencer::Sequence::parse(*text);
    REQUIRE(parsed.ok());
    CHECK((*parsed)->tracks.size() == 3);
    CHECK((*parsed)->tracks[0].position.back().time == doctest::Approx(3));
    CHECK((*parsed)->tracks[1].events.size() == 2);
    sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    std::size_t before = ed.messages().size();
    (void)ed.check_asset_changes();
    for (std::size_t i = before; i < ed.messages().size(); ++i) CHECK(ed.messages()[i].find("Reloaded sequence") == std::string::npos);

    // An outside edit reloads the open (clean) sequence.
    REQUIRE(fs::write_text_atomic(file, R"({"duration": 1, "tracks": [{"type": "transform", "target": "Door",
        "position": [{"t": 0, "v": [0, 0, 0]}, {"t": 0.1, "v": [0, 5, 0]}]}]})").ok());
    sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(4));
    before = ed.messages().size();
    (void)ed.check_asset_changes();
    bool reported = false;
    for (std::size_t i = before; i < ed.messages().size(); ++i) reported |= ed.messages()[i] == "Reloaded sequence " + *path;
    CHECK(reported);
    REQUIRE(ed.editing_sequence()->tracks.size() == 1);

    // Saving the scene while previewing stores the authored pose.
    ed.sequence_seek(0.1f);
    CHECK(door_pos().y == doctest::Approx(5));
    REQUIRE(ed.save_scene_as("scenes/cine.vscene").ok());
    CHECK_FALSE(ed.sequence_previewing());
    CHECK(door_pos() == math::Vec3{1, 0, 0});

    // Play sessions run the saved sequence.
    ed.play();
    h.frames(20);
    REQUIRE(ed.play_sequencer() != nullptr);
    Scene& play = ed.active_scene();
    const Entity pd = play.find(s.uuid(door));
    REQUIRE_FALSE(pd.is_null());
    CHECK(play.world().get<Transform>(pd)->position.y == doctest::Approx(5));
    ed.stop();
    CHECK(ed.play_sequencer() == nullptr);
    CHECK(door_pos() == math::Vec3{1, 0, 0});

    // Relative tracks record offsets from the pre-preview transform.
    const int rel = ed.sequence_add_track(TrackType::Transform, "Door");
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) { q.tracks[static_cast<std::size_t>(rel)].relative = true; }));
    ed.sequence_seek(0);
    s.world().get<Transform>(door)->position = {1, 0, 2};
    REQUIRE(ed.sequence_record_transform(rel, 0.5f).valid());
    CHECK(ed.editing_sequence()->tracks[static_cast<std::size_t>(rel)].position.at(0).value == math::Vec3{0, 0, 2});
    ed.close_sequence();
    CHECK(ed.editing_sequence() == nullptr);
    CHECK(door_pos() == math::Vec3{1, 0, 0});
}

TEST_CASE("editor: Sequencer Export Video runs gamut run --video (ADR-0462)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using Opts = editor::Editor::VideoExportOptions;
    REQUIRE(ed.save_scene().ok());
    auto path = ed.create_sequence("sequences/intro.vseq", 2.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());

    auto cmd = ed.video_export_command(Opts{.output = "build/videos/intro.mp4", .fps = 30, .cli = "gamut-cli"});
    REQUIRE(cmd.ok());
    const std::vector<std::string>& a = *cmd;
    REQUIRE(a.size() >= 11);
    CHECK(a[0] == "gamut-cli");
    CHECK(a[1] == "run");
    CHECK(a[3] == "--scene");
    CHECK(a[4] == ed.scene_path());
    CHECK(a[5] == "--frames");
    CHECK(a[6] == "120"); // the sequence's 2 s at 60 steps per second
    CHECK(a[7] == "--video");
    CHECK(fs::Path(a[8]).filename() == "intro.mp4");
    CHECK(fs::Path(a[8]).is_absolute());
    CHECK(a[10] == "30");
    auto sized = ed.video_export_command(Opts{.output = "x.webm", .seconds = 0.5f, .width = 640, .height = 360});
    REQUIRE(sized.ok());
    CHECK((*sized)[6] == "30");
    CHECK(std::find(sized->begin(), sized->end(), "640") != sized->end());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.avi"}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4", .fps = 25}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = ""}).ok());
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4", .seconds = 601}).ok());
    // Unsaved scene edits are refused: the recording plays the saved file.
    (void)ed.create_entity(editor::Primitive::Cube);
    CHECK_FALSE(ed.video_export_command(Opts{.output = "x.mp4"}).ok());
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    h.frames(2); // the Sequencer toolbar with its Export Video button

#if !defined(_WIN32)
    const auto wait = [&] {
        for (int i = 0; i < 500 && ed.video_exporting(); ++i) {
            ed.poll_video_export();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ed.poll_video_export();
    };
    // A stand-in for the gamut CLI that writes the file it is given, as a recording would.
    const fs::Path fake = h.dir / "fake_gamut.sh";
    {
        std::ofstream f(fake);
        f << "#!/bin/sh\necho \"recording $6 frames\"\nprintf 'video' > \"$8\"\necho done\n";
    }
    std::filesystem::permissions(fake, std::filesystem::perms::owner_all);
    REQUIRE(ed.start_video_export(Opts{.output = "build/videos/intro.mp4", .cli = fake.string()}).ok());
    CHECK(ed.video_exporting());
    CHECK_FALSE(ed.start_video_export(Opts{.output = "build/videos/again.mp4", .cli = fake.string()}).ok());
    wait();
    CHECK_FALSE(ed.video_exporting());
    CHECK_FALSE(ed.video_export_failed());
    CHECK(ed.video_export_status().starts_with("Exported "));
    CHECK(std::filesystem::exists(ed.project()->root() / "build" / "videos" / "intro.mp4"));
    // A recorder that fails (e.g. no ffmpeg) is reported with its last line.
    const fs::Path bad = h.dir / "bad_gamut.sh";
    {
        std::ofstream f(bad);
        f << "#!/bin/sh\necho 'error: ffmpeg was not found'\nexit 1\n";
    }
    std::filesystem::permissions(bad, std::filesystem::perms::owner_all);
    REQUIRE(ed.start_video_export(Opts{.output = "build/videos/bad.mp4", .cli = bad.string()}).ok());
    wait();
    CHECK(ed.video_export_failed());
    CHECK(ed.video_export_status().find("ffmpeg was not found") != std::string::npos);
    // A missing recorder fails at once or when it exits.
    if (ed.start_video_export(Opts{.output = "build/videos/none.mp4", .cli = (h.dir / "missing").string()}).ok()) {
        wait();
        CHECK(ed.video_export_failed());
    }
#endif
}

TEST_CASE("editor: sequencer multi-key and box selection (ADR-0464)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MultiKey", "MultiKey", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using sequencer::TrackType;
    using SeqKey = editor::Editor::SeqKey;
    using SeqChannel = editor::Editor::SeqChannel;
    auto path = ed.create_sequence("sequences/multi.vseq", 4.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    const int a = ed.sequence_add_track(TrackType::Event);
    const int b = ed.sequence_add_track(TrackType::Event);
    for (float t : {0.5f, 1.0f, 1.5f}) REQUIRE(ed.sequence_add_key(a, t, "a").valid());
    for (float t : {1.0f, 2.0f}) REQUIRE(ed.sequence_add_key(b, t, "b").valid());
    const auto times = [&](int track) {
        std::vector<float> out;
        for (const auto& k : ed.editing_sequence()->tracks[static_cast<std::size_t>(track)].events) out.push_back(k.time);
        return out;
    };

    // A box over 0.9..1.6 s on both tracks picks three keys.
    CHECK(ed.sequence_box_select(1.6f, 0.9f, b, a) == 3);
    CHECK(ed.sequence_selected_keys().size() == 3);
    h.frames(2); // the timeline draws the selection
    // Moving the selection keeps the spacing, as one undo step.
    REQUIRE(ed.sequence_move_selected(0.5f));
    CHECK(times(a) == std::vector<float>{0.5f, 1.5f, 2.0f});
    CHECK(times(b) == std::vector<float>{1.5f, 2.0f});
    CHECK(ed.sequence_selected_keys().size() == 3);
    // b's old 2.0 s key was not selected and the moved 1.5 s key did not land on it: both stay.
    ed.sequence_undo();
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK(times(b) == std::vector<float>{1.0f, 2.0f});
    CHECK(ed.sequence_selected_keys().empty()); // undo clears the selection

    // Ctrl-click toggles keys in and out.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 0});
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 1}, true);
    CHECK(ed.sequence_selected_keys().size() == 2);
    CHECK(ed.sequence_selected_key() == SeqKey{b, SeqChannel::Keys, 1});
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 1}, true);
    CHECK(ed.sequence_selected_keys().size() == 1);
    CHECK(ed.sequence_selected_key() == SeqKey{a, SeqChannel::Keys, 0});
    // A plain click replaces the selection.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 2}, true);
    ed.sequence_select_key(SeqKey{b, SeqChannel::Keys, 0});
    CHECK(ed.sequence_selected_keys().size() == 1);

    // Moving left stops the earliest key at 0 and keeps the others' spacing.
    CHECK(ed.sequence_box_select(0.0f, 1.0f, a, a) == 2);
    REQUIRE(ed.sequence_move_selected(-5.0f));
    CHECK(times(a) == std::vector<float>{0.0f, 0.5f, 1.5f});
    // Another edit (adding a key) clears the selection, whose indices it may have shifted.
    REQUIRE(ed.sequence_add_key(b, 3.0f, "b").valid());
    CHECK(ed.sequence_selected_keys().size() <= 1);

    // Delete removes every selected key in one undo step.
    CHECK(ed.sequence_box_select(0.0f, 10.0f, a, b) == 6);
    CHECK(ed.sequence_delete_selected() == 6);
    CHECK(times(a).empty());
    CHECK(times(b).empty());
    CHECK(ed.sequence_selected_keys().empty());
    ed.sequence_undo();
    CHECK(times(a).size() == 3);
    CHECK(times(b).size() == 3);
    // An empty box clears the selection.
    ed.sequence_select_key(SeqKey{a, SeqChannel::Keys, 0});
    CHECK(ed.sequence_box_select(3.5f, 3.9f, a, a) == 0);
    CHECK(ed.sequence_selected_keys().empty());
    h.frames(2);
}

TEST_CASE("editor: sequencer copy, paste and scale of a key selection (ADR-0480)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "KeyClipboard", "KeyClipboard", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using sequencer::Interp;
    using sequencer::Tangent;
    using sequencer::TrackType;
    using SeqKey = editor::Editor::SeqKey;
    using SeqChannel = editor::Editor::SeqChannel;
    auto path = ed.create_sequence("sequences/clip.vseq", 4.0f);
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    const int a = ed.sequence_add_track(TrackType::Event);
    const int b = ed.sequence_add_track(TrackType::Event);
    const int cam = ed.sequence_add_track(TrackType::Camera);
    REQUIRE(ed.sequence_add_key(a, 0.5f, "first").valid());
    REQUIRE(ed.sequence_add_key(a, 1.0f, "second").valid());
    REQUIRE(ed.sequence_add_key(b, 0.75f, "other").valid());
    const auto& doc = [&]() -> const sequencer::Sequence& { return *ed.editing_sequence(); };
    const auto times = [&](int track) {
        std::vector<float> out;
        for (const auto& k : doc().tracks[static_cast<std::size_t>(track)].events) out.push_back(k.time);
        return out;
    };

    ImGui::SetClipboardText(""); // no keys from an earlier test on the system clipboard
    CHECK_FALSE(ed.sequence_can_paste());
    CHECK(ed.sequence_paste(1.0f) == 0);
    // Copy two keys of track a and paste them at 2 s onto track b (the selected, matching track).
    CHECK(ed.sequence_box_select(0.0f, 1.0f, a, a) == 2);
    CHECK(ed.sequence_copy_selected() == 2);
    REQUIRE(ed.sequence_can_paste());
    h.frames(1);
    REQUIRE(ed.sequence_add_key(b, 3.0f, "keep").valid()); // marks b as the selected track
    CHECK(ed.sequence_paste(2.0f) == 2);
    CHECK(times(b) == std::vector<float>{0.75f, 2.0f, 2.5f, 3.0f});
    CHECK(doc().tracks[static_cast<std::size_t>(b)].events[1].name == "first");
    CHECK(ed.sequence_selected_keys().size() == 2);
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f}); // the source is unchanged
    // One undo step.
    ed.sequence_undo();
    CHECK(times(b) == std::vector<float>{0.75f, 3.0f});
    // Pasting onto an incompatible selected track falls back to the source track; a pasted key
    // replaces the key at the same time.
    REQUIRE(ed.sequence_add_key(cam, 0.0f, "").valid()); // camera track selected
    CHECK(ed.sequence_paste(1.0f) == 2);
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[1].name == "first");

    // Scale about the first key: 0.5, 1.0, 1.5 -> 0.5, 1.5, 2.5.
    CHECK(ed.sequence_box_select(0.0f, 2.0f, a, a) == 3);
    REQUIRE(ed.sequence_scale_selected(2.0f, 0.5f));
    CHECK(times(a) == std::vector<float>{0.5f, 1.5f, 2.5f});
    CHECK(ed.sequence_selected_keys().size() == 3);
    // Stretching about the last key pushes earlier keys below 0: they clamp to 0 and merge, and
    // the later key (1.5 s, "first") wins.
    REQUIRE(ed.sequence_scale_selected(3.0f, 2.5f));
    CHECK(times(a) == std::vector<float>{0.0f, 2.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[0].name == "first");
    ed.sequence_undo();
    ed.sequence_undo();
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f});
    CHECK_FALSE(ed.sequence_scale_selected(2.0f, 0.0f)); // undo cleared the selection

    // Transform keys copy with all three lanes and bezier slopes scale with time.
    const int tr = ed.sequence_add_track(TrackType::Transform);
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        auto& t = q.tracks[static_cast<std::size_t>(tr)];
        for (const float time : {0.0f, 1.0f}) {
            t.position.push_back({.time = time, .value = {time, 0, 0}});
            t.rotation.push_back({.time = time});
            t.scale.push_back({.time = time, .value = {1, 1, 1}});
        }
        t.position[0].interp = Interp::Bezier;
        t.position[0].tangent = Tangent::User;
        t.position[0].out_slope = {4, 0, 0};
    }));
    const SeqKey p1{tr, SeqChannel::Position, 1};
    CHECK(ed.sequence_box_select(0.0f, 1.0f, tr, tr) >= 2);
    REQUIRE(ed.sequence_scale_selected(2.0f, 0.0f));
    const auto& track = doc().tracks[static_cast<std::size_t>(tr)];
    REQUIRE(track.position.size() == 2);
    CHECK(track.position[1].time == doctest::Approx(2.0f));
    CHECK(track.rotation[1].time == doctest::Approx(2.0f));
    CHECK(track.scale[1].time == doctest::Approx(2.0f));
    CHECK(track.position[0].out_slope.x == doctest::Approx(2.0f));
    ed.sequence_select_key(p1);
    CHECK(ed.sequence_copy_selected() == 1);
    CHECK(ed.sequence_paste(3.0f) == 1);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].position.size() == 3);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].rotation.size() == 3);
    CHECK(doc().tracks[static_cast<std::size_t>(tr)].scale.size() == 3);
    CHECK(doc().duration >= 3.0f);

    // The system clipboard carries keys between Studios (ADR-0990): copy track a's keys, copy
    // something else, then paste text "from another Studio" holding a's keys.
    CHECK(ed.sequence_box_select(0.0f, 2.0f, a, a) == 3);
    REQUIRE(ed.sequence_copy_selected() == 3);
    const std::string from_other = ImGui::GetClipboardText();
    CHECK(from_other.find("gamut_sequence_keys") != std::string::npos);
    CHECK(from_other == ed.sequence_clipboard_text());
    ed.sequence_select_key(p1);
    REQUIRE(ed.sequence_copy_selected() == 1);
    ImGui::SetClipboardText(from_other.c_str());
    CHECK(ed.sequence_paste(3.5f) == 3); // the selected transform track does not match: onto a
    CHECK(times(a) == std::vector<float>{0.5f, 1.0f, 1.5f, 3.5f, 4.0f, 4.5f});
    CHECK(doc().tracks[static_cast<std::size_t>(a)].events[3].name == "first");
    ed.sequence_undo();
    // Text that is not a key clipboard is ignored and the Studio's own keys paste.
    CHECK_FALSE(ed.sequence_set_clipboard_text("hello"));
    CHECK_FALSE(ed.sequence_set_clipboard_text(R"({"gamut_sequence_keys":1,"from_tracks":[],"sequence":{}})"));
    ImGui::SetClipboardText("hello");
    CHECK(ed.sequence_paste(0.0f) == 3);
    h.frames(2); // the timeline draws the pasted selection and the toolbar

    // Keys follow the thing they animate, not the track index (ADR-1220): copy keys of a door
    // and a lamp track, swap the tracks, and each paste still lands on its own target.
    const int door = ed.sequence_add_track(TrackType::Event, "Door"), lamp = ed.sequence_add_track(TrackType::Event, "Lamp");
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        q.tracks[static_cast<std::size_t>(door)].events.push_back({.time = 0.25f, .name = "open"});
        q.tracks[static_cast<std::size_t>(lamp)].events.push_back({.time = 0.25f, .name = "on"});
    }));
    CHECK(ed.sequence_box_select(0.2f, 0.3f, door, lamp) == 2);
    REQUIRE(ed.sequence_copy_selected() == 2);
    REQUIRE(ed.edit_sequence([&](sequencer::Sequence& q) {
        std::swap(q.tracks[static_cast<std::size_t>(door)], q.tracks[static_cast<std::size_t>(lamp)]);
    }));
    CHECK(ed.sequence_paste(5.0f) == 2);
    const auto& lamp_now = doc().tracks[static_cast<std::size_t>(door)];
    const auto& door_now = doc().tracks[static_cast<std::size_t>(lamp)];
    CHECK(lamp_now.target == "Lamp");
    REQUIRE(lamp_now.events.size() == 2);
    CHECK(lamp_now.events[1].name == "on");
    REQUIRE(door_now.events.size() == 2);
    CHECK(door_now.events[1].name == "open");
}

TEST_CASE("editor: the sequencer curve editor edits tangents and property tracks") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Curves", "Curves", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    using sequencer::Interp;
    using sequencer::Tangent;
    using sequencer::TrackType;
    using SeqChannel = editor::Editor::SeqChannel;
    using SeqSide = editor::Editor::SeqSide;
    const Entity rig = s.create("Rig");
    const Entity lamp = s.create("Lamp", rig);
    s.world().add<LightComponent>(lamp);
    auto light = [&]() -> LightComponent& { return *s.world().get<LightComponent>(lamp); };
    light().intensity = 3.0f;
    light().color = {1, 1, 1, 1};
    auto path = ed.create_sequence();
    REQUIRE(path.ok());
    REQUIRE(ed.open_sequence(*path).ok());
    REQUIRE(ed.assign_sequence(rig));

    // Property tracks need a target that has the property.
    CHECK(ed.sequence_add_property_track("Lamp", "Light", "nope") == -1);
    CHECK(ed.sequence_add_property_track("Ghost", "Light", "intensity") == -1);
    const int pt = ed.sequence_add_property_track("Lamp", "Light", "intensity");
    REQUIRE(pt == 0);
    CHECK(ed.editing_sequence()->tracks[0].channels == 1);
    const int ct = ed.sequence_add_property_track("Lamp", "Light", "color");
    REQUIRE(ct == 1);
    CHECK(ed.editing_sequence()->tracks[1].channels == 4);

    // Keys record the current value; scrubbing animates it and ending the preview restores it.
    const auto k0 = ed.sequence_add_key(pt, 0);
    REQUIRE(k0.valid());
    CHECK(*ed.sequence_key_value(k0, 0) == doctest::Approx(3));
    const auto k1 = ed.sequence_add_key(pt, 2.0f);
    REQUIRE(k1.valid());
    CHECK(ed.sequence_key_components(k1) == 1);
    CHECK_FALSE(ed.sequence_key_value(k1, 1));
    REQUIRE(ed.sequence_set_key_value(k1, 0, 7.0f));
    REQUIRE(ed.sequence_add_key(ct, 0).valid());
    const auto c1 = ed.sequence_add_key(ct, 2.0f);
    REQUIRE(ed.sequence_set_key_value(c1, 2, 0.0f)); // blue goes to 0
    ed.sequence_seek(1.0f);
    CHECK(ed.sequence_previewing());
    CHECK(light().intensity == doctest::Approx(5.0f));
    CHECK(light().color.b == doctest::Approx(0.5f));

    // Bezier with auto tangents: two keys ease like smoothstep (flat ends).
    REQUIRE(ed.sequence_set_key_interp(k0, Interp::Bezier));
    ed.sequence_seek(0.5f);
    CHECK(light().intensity == doctest::Approx(3.0f + 4.0f * 0.15625f));
    // A user slope on the first key (switching freezes the current 0 slope first).
    REQUIRE(ed.sequence_set_key_tangent(k0, Tangent::User));
    CHECK(ed.editing_sequence()->tracks[0].values[0].out_slope.x == doctest::Approx(0));
    REQUIRE(ed.sequence_set_key_slope(k0, 0, SeqSide::Out, 8.0f));
    CHECK(ed.editing_sequence()->tracks[0].values[0].in_slope.x == doctest::Approx(8));
    ed.sequence_seek(0.01f);
    CHECK(light().intensity == doctest::Approx(3.0f + 0.08f).epsilon(0.01));
    // Breaking (Alt-drag) keeps the other side.
    REQUIRE(ed.sequence_set_key_slope(k0, 0, SeqSide::In, -1.0f, true));
    CHECK(ed.editing_sequence()->tracks[0].values[0].tangent == Tangent::Broken);
    CHECK(ed.editing_sequence()->tracks[0].values[0].out_slope.x == doctest::Approx(8));
    CHECK(ed.editing_sequence()->tracks[0].values[0].in_slope.x == doctest::Approx(-1));
    CHECK(ed.sequence_undo());
    CHECK(ed.editing_sequence()->tracks[0].values[0].tangent == Tangent::User);
    CHECK_FALSE(ed.sequence_set_key_slope(k0, 0, SeqSide::Out, std::nanf("")));

    // Curve drags move time and value in one undo step; a neighbour is never merged.
    const auto moved = ed.sequence_move_curve_key(k1, 1.0f, 0, 9.0f);
    REQUIRE(moved.valid());
    CHECK(*ed.sequence_key_time(moved) == doctest::Approx(1));
    CHECK(*ed.sequence_key_value(moved, 0) == doctest::Approx(9));
    const auto onto = ed.sequence_move_curve_key(moved, 0.0f, 0, 9.0f);
    REQUIRE(onto.valid());
    CHECK(ed.editing_sequence()->tracks[0].values.size() == 2);
    CHECK(ed.sequence_undo());
    CHECK(ed.sequence_undo());
    CHECK(*ed.sequence_key_time(k1) == doctest::Approx(2));

    // Inserting on the curve keeps its shape.
    ed.sequence_seek(1.3f);
    const float before = light().intensity;
    const auto ins = ed.sequence_insert_curve_key(pt, SeqChannel::Keys, 1.3f);
    REQUIRE(ins.valid());
    CHECK(ed.editing_sequence()->tracks[0].values.size() == 3);
    CHECK(*ed.sequence_key_value(ins, 0) == doctest::Approx(before));

    // Transform curves: position keys are curve keys; rotation keys are curves in degrees with
    // automatic tangents (ADR-0989).
    const int tt = ed.sequence_add_track(TrackType::Transform, "Lamp");
    const auto pk = ed.sequence_record_transform(tt, 0);
    REQUIRE(pk.valid());
    CHECK(ed.sequence_key_components(pk) == 3);
    CHECK(ed.sequence_key_components({tt, SeqChannel::Rotation, 0}) == 3);
    CHECK_FALSE(ed.sequence_set_key_tangent({tt, SeqChannel::Rotation, 0}, Tangent::Flat));
    CHECK_FALSE(ed.sequence_set_key_slope({tt, SeqChannel::Rotation, 0}, 1, SeqSide::Out, 1.0f));
    CHECK(ed.sequence_set_key_interp({tt, SeqChannel::Rotation, 0}, Interp::Bezier));
    const auto pk2 = ed.sequence_insert_curve_key(tt, SeqChannel::Position, 1.0f);
    REQUIRE(pk2.valid());
    CHECK(ed.editing_sequence()->tracks[2].position.size() == 2);
    CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 1); // only that channel
    CHECK(ed.sequence_delete_key(pk2, false));
    CHECK(ed.editing_sequence()->tracks[2].position.size() == 1);

    // Rotation keys: yaw edits store a quaternion; a turn past 180 degrees stays continuous.
    {
        const editor::Editor::SeqKey r0{tt, SeqChannel::Rotation, 0};
        CHECK(*ed.sequence_key_value(r0, 1) == doctest::Approx(0).epsilon(1e-4));
        const auto r1 = ed.sequence_insert_curve_key(tt, SeqChannel::Rotation, 1.0f);
        REQUIRE(r1.valid());
        CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 2);
        CHECK(ed.editing_sequence()->tracks[2].position.size() == 1); // only that channel
        REQUIRE(ed.sequence_set_key_value(r1, 1, 120.0f));
        const auto r2 = ed.sequence_insert_curve_key(tt, SeqChannel::Rotation, 2.0f);
        REQUIRE(r2.valid());
        REQUIRE(ed.sequence_set_key_value(r2, 1, 220.0f)); // stored as -140, shown as 220
        CHECK(*ed.sequence_key_value(r1, 1) == doctest::Approx(120).epsilon(1e-3));
        CHECK(*ed.sequence_key_value(r2, 1) == doctest::Approx(220).epsilon(1e-3));
        const math::Quat q = ed.editing_sequence()->tracks[2].rotation[2].value;
        const math::Quat want = math::Quat::euler(0, math::radians(220.0f), 0);
        CHECK(std::abs(q.x * want.x + q.y * want.y + q.z * want.z + q.w * want.w) == doctest::Approx(1).epsilon(1e-4));
        // Moving a rotation key in time keeps its angle, and undo restores it.
        const auto moved_r = ed.sequence_move_curve_key(r2, 2.5f, 1, 200.0f);
        REQUIRE(moved_r.valid());
        CHECK(*ed.sequence_key_time(moved_r) == doctest::Approx(2.5));
        CHECK(*ed.sequence_key_value(moved_r, 1) == doctest::Approx(200).epsilon(1e-3));
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(r2, 1) == doctest::Approx(220).epsilon(1e-3));
        REQUIRE(ed.sequence_delete_key(r2, false));
        REQUIRE(ed.sequence_delete_key(r1, false));
        CHECK(ed.editing_sequence()->tracks[2].rotation.size() == 1);
    }

    // The panel draws the curve view for property and transform tracks.
    REQUIRE(ed.sequence_set_key_value(pk, 0, 2.0f)); // separate the x, y and z curves
    REQUIRE(ed.sequence_set_key_value(pk, 2, -2.0f));
    ed.set_sequence_curves_view(true);
    h.frames(3);
    CHECK(ed.sequence_curves_view());
    // Dragging a key in the curve view (real mouse input) moves its value as one undo step.
    {
        const SeqChannel pos = SeqChannel::Position;
        const editor::Editor::SeqKey key{tt, pos, 0};
        const auto at = ed.sequence_curve_key_screen(key, 1);
        REQUIRE(at);
        const float y0 = *ed.sequence_key_value(key, 1);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at->x, at->y);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            io.AddMousePosEvent(at->x, at->y - 10.0f * static_cast<float>(i));
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        CHECK(*ed.sequence_key_value(key, 1) > y0 + 1e-3f);
        CHECK(*ed.sequence_key_time(key) == doctest::Approx(0));
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(key, 1) == doctest::Approx(y0));
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    }
    // Rotation curves are drawn and their keys drag in the curve view like the others.
    {
        const editor::Editor::SeqKey rk{tt, SeqChannel::Rotation, 0};
        REQUIRE(ed.sequence_set_key_value(rk, 0, 30.0f)); // pitch apart from the other curves
        // Rotation curves start hidden (degrees would flatten the position curves); show them.
        // Dragging pitch past 90 degrees stops there (beyond it the Euler reading flips).
        CHECK_FALSE(ed.sequence_rotation_curves_visible());
        ed.set_sequence_rotation_curves_visible(true);
        CHECK(ed.sequence_rotation_curves_visible());
        h.frames(3);
        const auto at = ed.sequence_curve_key_screen(rk, 0);
        REQUIRE(at);
        const float p0v = *ed.sequence_key_value(rk, 0);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at->x, at->y);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            io.AddMousePosEvent(at->x, at->y - 8.0f * static_cast<float>(i));
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        CHECK(*ed.sequence_key_value(rk, 0) > p0v + 1e-3f);
        CHECK(*ed.sequence_key_value(rk, 0) <= 90.0f + 1e-3f);
        REQUIRE(ed.sequence_undo());
        CHECK(*ed.sequence_key_value(rk, 0) == doctest::Approx(p0v).epsilon(1e-3));
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    }

    // Saving writes tangents and property tracks the runtime reads back.
    REQUIRE(ed.save_sequence().ok());
    auto text = fs::read_text(ed.assets()->assets_dir() / *path);
    REQUIRE(text.ok());
    auto back = sequencer::Sequence::parse(*text);
    REQUIRE(back.ok());
    REQUIRE((*back)->tracks.size() == 3);
    CHECK((*back)->tracks[0].type == TrackType::Property);
    CHECK((*back)->tracks[0].values.size() == 3);
    CHECK((*back)->tracks[0].values[0].tangent == Tangent::User);
    CHECK((*back)->tracks[0].values[0].out_slope.x == doctest::Approx(8));
    CHECK((*back)->tracks[1].channels == 4);
    CHECK((*back)->tracks[1].property == "color");

    ed.end_sequence_preview();
    CHECK(light().intensity == doctest::Approx(3.0f));
    CHECK(light().color.b == doctest::Approx(1.0f));
}

TEST_CASE("editor: New Scene keeps the HDR sky its sun is calibrated for, or a default sun without it (ADR-0242)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    const auto count_env = [](scene::Scene& s, gameplay::EnvironmentComponent* out) {
        int n = 0;
        s.world().each<gameplay::EnvironmentComponent>([&](scene::Entity, gameplay::EnvironmentComponent& env) {
            ++n;
            if (out) *out = env;
        });
        return n;
    };
    const auto sun_intensity = [](scene::Scene& s) {
        float v = -1;
        s.world().each<scene::LightComponent>([&](scene::Entity, scene::LightComponent& l) {
            if (l.type == scene::LightComponent::Type::Directional) v = l.intensity;
        });
        return v;
    };
    const auto clipped = [&] {
        const auto px = h.viewport();
        std::size_t n = 0, total = 0;
        for (std::uint32_t y = 0; y < Harness::VH; y += 2)
            for (std::uint32_t x = 0; x < Harness::VW; x += 2, ++total) {
                const auto p = pixel(px, Harness::VW, x, y);
                if (channel(p, 0) > 250 && channel(p, 1) > 250 && channel(p, 2) > 250) ++n;
            }
        return static_cast<double>(n) / static_cast<double>(total);
    };

    REQUIRE(h.ed->create_project(h.dir / "Sky", "Sky", "3d").ok());
    h.ed->new_scene();
    scene::Scene& s = h.ed->edit_scene();
    gameplay::EnvironmentComponent env;
    REQUIRE(count_env(s, &env) == 1);
    CHECK(env.environment_map == project::starter_sky_uuid());
    CHECK(env.exposure == doctest::Approx(0.6f));
    CHECK(env.fog_from_sky);
    CHECK(env.lightmap.empty());
    CHECK(sun_intensity(s) == doctest::Approx(5.0f));
    CHECK(s.find_by_name("Backdrop").is_null());
    CHECK(s.find_by_name("Ground").is_null());
    h.frames(3);
    const double hdr_clip = clipped();

    REQUIRE(h.ed->create_project(h.dir / "Flat", "Flat", "2d").ok());
    h.ed->new_scene();
    scene::Scene& s2 = h.ed->edit_scene();
    CHECK(count_env(s2, nullptr) == 0);
    CHECK(sun_intensity(s2) == doctest::Approx(scene::LightComponent{}.intensity));
    MESSAGE("New Scene viewport: " << hdr_clip * 100.0 << " % clipped white pixels with the HDR sky");
    CHECK(hdr_clip < 0.02); // the sky renders without blowing out
}

TEST_CASE("editor: particle effects preview in edit mode without touching the scene (ADR-0484)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "EffectPreview", "EffectPreview", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    using Mode = editor::Editor::EffectPreview;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity fire = ed.add_effect("fire", scene::kNullEntity, {0, 0, 0});
    const scene::Entity boom = ed.add_effect("explosion", scene::kNullEntity, {6, 0, 0});
    REQUIRE_FALSE(fire.is_null());
    REQUIRE_FALSE(boom.is_null());
    const auto emitters_of = [&](scene::Entity root) {
        std::vector<scene::Entity> out, todo{root};
        while (!todo.empty()) {
            const scene::Entity e = todo.back();
            todo.pop_back();
            if (s.world().has<particles::ParticleEmitterComponent>(e)) out.push_back(e);
            for (const scene::Entity c : s.children(e)) todo.push_back(c);
        }
        return out;
    };
    const auto alive = [&](scene::Entity root) {
        std::uint32_t n = 0;
        for (const scene::Entity e : emitters_of(root)) n += particles::status(s, e).alive;
        return n;
    };
    const auto fire_emitters = emitters_of(fire);
    REQUIRE(fire_emitters.size() >= 2);
    const std::string saved_before = json::stringify(s.save(), false);

    // Nothing selected: nothing simulates.
    ed.select(scene::kNullEntity);
    CHECK(ed.effect_preview() == Mode::Selected); // on by default
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_root().is_null());
    CHECK(alive(fire) == 0);

    // Selecting one layer of the fire previews the whole preset and only it.
    ed.select(fire_emitters.front());
    CHECK(ed.effect_preview_root() == fire);
    for (int i = 0; i < 30; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(alive(fire) > 0);
    CHECK(ed.effect_preview_particles() == alive(fire));
    CHECK(alive(boom) == 0);
    std::size_t layers_alive = 0;
    for (const scene::Entity e : fire_emitters) layers_alive += particles::status(s, e).alive > 0;
    CHECK(layers_alive >= 2);

    // The preview changes nothing that is saved.
    CHECK(json::stringify(s.save(), false) == saved_before);

    // Pause freezes the effect; speed scales the clock.
    ed.set_effect_preview_paused(true);
    const float t_paused = ed.effect_preview_time();
    const std::uint64_t emitted_paused = particles::status(s, fire_emitters.front()).emitted;
    for (int i = 0; i < 10; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == t_paused);
    CHECK(particles::status(s, fire_emitters.front()).emitted == emitted_paused);
    ed.set_effect_preview_paused(false);
    ed.set_effect_preview_speed(0.5f);
    ed.update_effect_preview(0.1f);
    CHECK(ed.effect_preview_time() == doctest::Approx(t_paused + 0.05f));
    ed.set_effect_preview_speed(1.0f);
    // A stalled frame never jumps the effect ahead by more than 0.1 s.
    ed.update_effect_preview(5.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(t_paused + 0.15f));

    // Restart starts over.
    ed.restart_effect_preview();
    CHECK(ed.effect_preview_time() == 0.0f);
    CHECK(alive(fire) == 0);

    // Selecting the explosion moves the preview: the fire empties, the explosion plays once,
    // then replays after a short pause.
    ed.select(boom);
    CHECK(ed.effect_preview_root() == boom);
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) == 0);
    for (int i = 0; i < 5; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(boom) > 0);
    const float boom_len = particles::effect_duration(s, boom);
    REQUIRE(boom_len > 0.0f);
    bool replayed = false;
    float last_t = ed.effect_preview_time();
    for (int i = 0; i < static_cast<int>((boom_len + 2.0f) * 30.0f) && !replayed; ++i) {
        ed.update_effect_preview(1.0f / 30.0f);
        replayed = ed.effect_preview_time() < last_t;
        last_t = ed.effect_preview_time();
    }
    CHECK(replayed);

    // An emitter with Emitting off (started by gameplay) shows nothing until Emit fires a burst;
    // the component is not changed.
    {
        // Component pointers do not survive the preview adding its runtime state (archetype moves).
        const auto emitter = [&] { return s.world().get<particles::ParticleEmitterComponent>(fire_emitters.front()); };
        REQUIRE(emitter() != nullptr);
        emitter()->emitting = false;
        ed.select(fire_emitters.front());
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(ed.effect_preview_has_idle_emitters());
        particles::reset(s, fire_emitters.front());
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(particles::status(s, fire_emitters.front()).alive == 0);
        CHECK(ed.emit_effect_preview() > 0);
        ed.update_effect_preview(1.0f / 30.0f);
        CHECK(particles::status(s, fire_emitters.front()).alive > 0);
        CHECK_FALSE(emitter()->emitting);
        emitter()->emitting = true;
    }

    // All previews every effect; Off clears every particle.
    ed.set_effect_preview(Mode::All);
    for (int i = 0; i < 10; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) > 0);
    CHECK(alive(boom) > 0);
    ed.set_effect_preview(Mode::Off);
    ed.update_effect_preview(1.0f / 30.0f);
    CHECK(alive(fire) == 0);
    CHECK(alive(boom) == 0);
    CHECK(ed.effect_preview_particles() == 0);

    // The overlay draws (and the frame loop drives the preview) without errors; Play clears it.
    ed.set_effect_preview(Mode::Selected);
    ed.select(fire);
    h.frames(5);
    CHECK(alive(fire) > 0);
    ed.play();
    h.frames(1);
    CHECK(alive(fire) == 0); // the authored scene's preview state is gone during Play
    ed.stop();
    h.frames(1);
    CHECK(json::stringify(s.save(), false) == saved_before);
}

TEST_CASE("editor: effect preview scrubs deterministically to any time (ADR-0485)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "EffectScrub", "EffectScrub", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity fire = ed.add_effect("fire", scene::kNullEntity, {0, 0, 0});
    REQUIRE_FALSE(fire.is_null());
    const std::string saved_before = json::stringify(s.save(), false);
    ed.select(fire);
    ed.update_effect_preview(1.0f / 30.0f); // starts the preview
    REQUIRE(ed.effect_preview_root() == fire);
    const float span = ed.effect_preview_span();
    CHECK(span >= 1.0f);
    CHECK(span <= 60.0f);

    ed.seek_effect_preview(1.5f);
    CHECK(ed.effect_preview_paused());
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    const std::uint32_t at_15 = ed.effect_preview_particles();
    CHECK(at_15 > 0);
    // Forward then back again: the same moment shows the same particles.
    ed.seek_effect_preview(3.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(3.0f).epsilon(0.001));
    ed.seek_effect_preview(1.5f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    CHECK(ed.effect_preview_particles() == at_15);
    // Paused after a seek: updates do not advance the clock.
    for (int i = 0; i < 5; ++i) ed.update_effect_preview(1.0f / 30.0f);
    CHECK(ed.effect_preview_time() == doctest::Approx(1.5f).epsilon(0.001));
    // Seeking to zero empties the effect; out-of-range times clamp.
    ed.seek_effect_preview(0.0f);
    CHECK(ed.effect_preview_time() == 0.0f);
    CHECK(ed.effect_preview_particles() == 0);
    ed.seek_effect_preview(-4.0f);
    CHECK(ed.effect_preview_time() == 0.0f);
    // Resuming continues from the scrubbed moment.
    ed.seek_effect_preview(0.5f);
    ed.set_effect_preview_paused(false);
    ed.update_effect_preview(0.1f);
    CHECK(ed.effect_preview_time() == doctest::Approx(0.6f).epsilon(0.001));
    h.frames(2); // the overlay with its scrub bar draws
    CHECK(json::stringify(s.save(), false) == saved_before);
}

TEST_CASE("editor: Play > Step Frame and Time Scale") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Step", "Step", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK_FALSE(ed.can_step_frame()); // editing
    CHECK_FALSE(ed.step_frame());
    ed.play();
    h.frames(3);
    CHECK_FALSE(ed.can_step_frame()); // playing
    ed.pause();
    const auto steps0 = ed.play_simulation().fixed_steps();
    h.frames(10); // paused: the game does not advance
    CHECK(ed.play_simulation().fixed_steps() == steps0);
    REQUIRE(ed.can_step_frame());
    CHECK(ed.step_frame());
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 1);
    CHECK(ed.play_state() == editor::PlayState::Paused);
    CHECK(ed.step_frame());
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 2);

    // Time scale: 60 frames of 1/60 s at 0.5x advance about 30 fixed steps, at 2x about 120.
    ed.set_play_time_scale(0.5f);
    CHECK(ed.effective_play_time_scale() == doctest::Approx(0.5f));
    CHECK(ed.step_frame()); // a single step ignores the scale
    CHECK(ed.play_simulation().fixed_steps() == steps0 + 3);
    ed.play();
    auto before = ed.play_simulation().fixed_steps();
    h.frames(60);
    const auto half = ed.play_simulation().fixed_steps() - before;
    MESSAGE("0.5x: " << half << " fixed steps in 60 frames");
    CHECK(half >= 29);
    CHECK(half <= 31);
    ed.set_play_time_scale(2.0f);
    before = ed.play_simulation().fixed_steps();
    h.frames(60);
    const auto twice = ed.play_simulation().fixed_steps() - before;
    MESSAGE("2x: " << twice << " fixed steps in 60 frames");
    CHECK(twice >= 119);
    CHECK(twice <= 121);
    ed.set_play_time_scale(100.0f);
    CHECK(ed.play_time_scale() == doctest::Approx(4.0f));
    ed.set_play_time_scale(0.0f);
    CHECK(ed.play_time_scale() == doctest::Approx(0.05f));
    ed.set_play_time_scale(std::numeric_limits<float>::quiet_NaN());
    CHECK(ed.play_time_scale() == doctest::Approx(1.0f));
    ed.stop();
    CHECK_FALSE(ed.step_frame());
    h.frames(1);
}

TEST_CASE("editor: Play > Language and pseudo-localization (ADR-0561)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Lang", "Lang", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::create_directories(loc_dir);
    std::ofstream(loc_dir / "en.vstrings") << R"({"strings":{"menu":{"start":"Start"}}})";
    std::ofstream(loc_dir / "fr.vstrings") << R"({"strings":{"menu":{"start":"Commencer"}}})";
    std::ofstream(loc_dir / "notes.txt") << "not a table";
    CHECK(ed.project_locales() == std::vector<std::string>{"en", "fr"});
    CHECK(ed.play_locale().empty());

    // Chosen before Play: the game starts in it.
    CHECK(ed.set_play_locale("fr"));
    ed.play();
    h.frames(2);
    REQUIRE(ed.play_scripts() != nullptr);
    CHECK(ed.play_scripts()->locale() == "fr");
    // Changed while playing: applies at once; an unknown code is refused and nothing changes.
    CHECK(ed.set_play_locale(std::string(gameui::kPseudoLocale)));
    CHECK(ed.play_scripts()->locale() == "qps-ploc");
    CHECK_FALSE(ed.set_play_locale("de"));
    CHECK(ed.play_locale() == "qps-ploc");
    h.frames(2);
    ed.stop();
    h.frames(1);
    // The choice lasts and the project file is untouched.
    CHECK(ed.play_locale() == "qps-ploc");
    CHECK(ed.project()->settings().default_locale == "en");
    // ADR-1059: language and time scale are remembered per project across a reopen.
    ed.set_play_time_scale(0.5f);
    const auto play_file = ed.project()->root() / ".gamut" / "play_settings.json";
    CHECK(std::filesystem::exists(play_file));
    const auto lang_root = ed.project()->root();
    REQUIRE(ed.open_project(lang_root).ok());
    h.frames(1);
    CHECK(ed.play_locale() == "qps-ploc");
    CHECK(ed.play_time_scale() == doctest::Approx(0.5f));
    ed.set_play_time_scale(1.0f);
    CHECK(ed.set_play_locale({}));
    CHECK_FALSE(std::filesystem::exists(play_file)); // back to defaults: nothing kept
    ed.play();
    h.frames(2);
    REQUIRE(ed.play_scripts() != nullptr);
    CHECK(ed.play_scripts()->locale() == "en");
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: String Tables export a CSV sheet and import translations as one undo step (ADR-0566)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sheet", "Sheet", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::remove_all(loc_dir);
    ed.reload_string_tables();
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(ed.add_string_key("menu.quit", "Quit").ok());
    REQUIRE(ed.add_language("fr", "Francais").ok());

    auto out = ed.export_string_sheet();
    REQUIRE(out);
    CHECK(*out == ed.project()->root() / "localization.csv");
    auto csv = fs::read_text(*out);
    REQUIRE(csv);
    CHECK(csv->find("key,en,fr\r\n") != std::string::npos);
    CHECK(csv->find("menu.start,Start,\r\n") != std::string::npos);

    // A translator fills French, adds German and leaves one French cell empty.
    const auto back = h.dir / "translated.csv";
    REQUIRE(fs::write_text_atomic(back, "key;en;fr;de\nmenu.start;Start;Commencer;Starten\nmenu.quit;Quit;;Beenden\n").ok());
    auto rep = ed.import_string_sheet(back);
    REQUIRE(rep);
    CHECK(rep->added == 3); // fr start, de start, de quit
    CHECK(rep->changed == 0);
    CHECK(rep->unchanged == 2); // en
    REQUIRE(ed.string_table_columns().size() == 3);
    const auto* fr = &ed.string_table_columns()[2];
    if (fr->locale != "fr") fr = &ed.string_table_columns()[1];
    REQUIRE(fr->locale == "fr");
    CHECK(*fr->table.find("menu.start") == "Commencer");
    CHECK(fr->table.find("menu.quit") == nullptr);
    CHECK(std::filesystem::exists(loc_dir / "de.vstrings"));

    // One undo step reverts every table the import touched (and removes the new one).
    REQUIRE(ed.string_tables_undo());
    CHECK_FALSE(std::filesystem::exists(loc_dir / "de.vstrings"));
    CHECK(ed.string_table_columns().size() == 2);
    REQUIRE(ed.string_tables_redo());
    CHECK(std::filesystem::exists(loc_dir / "de.vstrings"));

    REQUIRE(fs::write_text_atomic(back, "id,en\n").ok());
    auto bad = ed.import_string_sheet(back);
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("translated.csv") != std::string::npos);
}

TEST_CASE("editor: String Tables export one language as PO / XLIFF and import it back (ADR-1002)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Po", "Po", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    std::filesystem::remove_all(ed.project()->root() / "assets" / "localization");
    ed.reload_string_tables();
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(ed.add_language("fr", "Francais").ok());
    auto po = ed.export_string_translation("fr", gameui::ExchangeFormat::Po);
    REQUIRE(po);
    CHECK(*po == ed.project()->root() / "localization-fr.po");
    auto text = fs::read_text(*po);
    REQUIRE(text);
    CHECK(text->find("msgctxt \"menu.start\"\nmsgid \"Start\"\nmsgstr \"\"") != std::string::npos);
    auto xlf = ed.export_string_translation("fr", gameui::ExchangeFormat::Xliff);
    REQUIRE(xlf);
    CHECK(xlf->extension() == ".xlf");
    CHECK_FALSE(ed.export_string_translation("de", gameui::ExchangeFormat::Po));
    CHECK_FALSE(ed.export_string_translation(ed.project()->settings().default_locale, gameui::ExchangeFormat::Po));

    // The translator's tool fills the entry; importing it changes the French table only.
    std::string filled = *text;
    const std::string empty = "msgid \"Start\"\nmsgstr \"\"";
    filled.replace(filled.find(empty), empty.size(), "msgid \"Start\"\nmsgstr \"Commencer\"");
    REQUIRE(fs::write_text_atomic(*po, filled).ok());
    auto rep = ed.import_string_sheet(*po);
    REQUIRE(rep);
    CHECK(rep->added == 1);
    bool checked = false;
    for (const auto& c : ed.string_table_columns())
        if (c.locale == "fr") {
            REQUIRE(c.table.find("menu.start") != nullptr);
            CHECK(*c.table.find("menu.start") == "Commencer");
            checked = true;
        }
    CHECK(checked);
}

TEST_CASE("editor: String Tables window edits translations with undo (ADR-0562)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Strings", "Strings", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto loc_dir = ed.project()->root() / "assets" / "localization";
    std::filesystem::remove_all(loc_dir); // start from no tables, whatever the template ships
    const auto read = [](const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    ed.reload_string_tables();
    CHECK(ed.string_table_columns().empty());

    // The first key creates the default locale's table.
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());
    REQUIRE(std::filesystem::exists(loc_dir / "en.vstrings"));
    CHECK_FALSE(ed.add_string_key("menu.start", "Again").ok()); // already a key
    REQUIRE(ed.add_language("fr", "Francais").ok());
    CHECK_FALSE(ed.add_language("fr", "x").ok());
    CHECK_FALSE(ed.add_language("bad code", "x").ok());
    CHECK_FALSE(ed.add_language("qps-ploc", "x").ok());
    REQUIRE(ed.string_table_columns().size() == 2);
    CHECK(ed.string_table_columns()[0].locale == "en"); // default first
    CHECK(ed.string_table_columns()[1].name == "Francais");
    CHECK(ed.string_table_columns()[1].missing == 1);
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.start"});

    REQUIRE(ed.set_translation("fr", "menu.start", std::string("Commencer")).ok());
    CHECK(ed.string_table_columns()[1].missing == 0);
    CHECK(read(loc_dir / "fr.vstrings").find("Commencer") != std::string::npos);
    CHECK_FALSE(ed.set_translation("de", "menu.start", std::string("x")).ok()); // no such table

    // Undo and redo walk the same files back and forth.
    const std::string fr_after = read(loc_dir / "fr.vstrings");
    REQUIRE(ed.string_tables_undo());
    CHECK(read(loc_dir / "fr.vstrings").find("Commencer") == std::string::npos);
    REQUIRE(ed.string_tables_redo());
    CHECK(read(loc_dir / "fr.vstrings") == fr_after);

    // Removing a key is one step across every table.
    REQUIRE(ed.add_string_key("menu.quit", "Quit").ok());
    REQUIRE(ed.set_translation("fr", "menu.quit", std::string("Quitter")).ok());
    REQUIRE(ed.remove_string_key("menu.quit").ok());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.start"});
    REQUIRE(ed.string_tables_undo());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "menu.start"});
    CHECK(read(loc_dir / "fr.vstrings").find("Quitter") != std::string::npos);
    CHECK(read(loc_dir / "en.vstrings").find("Quit") != std::string::npos);

    // Renaming moves the key in every table, with its note, as one step (ADR-1171, ADR-1172).
    REQUIRE(ed.set_string_note("menu.start", std::string("Title screen button")).ok());
    REQUIRE(ed.rename_string_key("menu.start", "title.play").ok());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "title.play"});
    CHECK(read(loc_dir / "fr.vstrings").find("title") != std::string::npos);
    REQUIRE(ed.string_table_columns()[0].table.note("title.play"));
    CHECK(*ed.string_table_columns()[0].table.note("title.play") == "Title screen button");
    CHECK_FALSE(ed.rename_string_key("title.play", "menu.quit").ok()); // taken
    CHECK_FALSE(ed.rename_string_key("nope", "x").ok());
    REQUIRE(ed.string_tables_undo());
    CHECK(ed.string_table_keys() == std::vector<std::string>{"menu.quit", "menu.start"});
    REQUIRE(ed.string_tables_undo()); // the note
    CHECK_FALSE(ed.string_table_columns()[0].table.note("menu.start"));

    // Undoing the language creation deletes the file again.
    while (ed.string_tables_can_undo() && std::filesystem::exists(loc_dir / "fr.vstrings")) (void)ed.string_tables_undo();
    CHECK_FALSE(std::filesystem::exists(loc_dir / "fr.vstrings"));
    REQUIRE(ed.string_tables_redo()); // recreated

    // A change made outside the window clears the history instead of overwriting it.
    REQUIRE(ed.set_translation("en", "menu.start", std::string("Begin")).ok());
    std::ofstream(loc_dir / "en.vstrings", std::ios::trunc) << R"({"strings":{"menu":{"start":"Pulled"}}})";
    CHECK_FALSE(ed.string_tables_undo());
    CHECK_FALSE(ed.string_tables_can_undo());
    CHECK(read(loc_dir / "en.vstrings").find("Pulled") != std::string::npos);

    // A table that does not parse is read-only.
    std::ofstream(loc_dir / "de.vstrings") << "{broken";
    ed.reload_string_tables();
    const auto& cols = ed.string_table_columns();
    const auto de = std::ranges::find(cols, std::string("de"), &editor::Editor::StringTableColumn::locale);
    REQUIRE(de != cols.end());
    CHECK_FALSE(de->error.empty());
    CHECK_FALSE(ed.set_translation("de", "menu.start", std::string("Start")).ok());

    // The window draws with tables, filters and the empty state.
    ed.show_panel(editor::Panel::StringTables);
    h.frames(3);
    CHECK(ed.panel_open(editor::Panel::StringTables));
    ed.close_project();
    CHECK_FALSE(ed.string_tables_can_undo());
    h.frames(1);
}

TEST_CASE("editor: copy, paste and reset component values") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity a = ed.create_entity(editor::Primitive::PointLight);
    const Entity b = ed.create_entity(editor::Primitive::PointLight);
    const Entity cube = ed.create_entity(editor::Primitive::Cube);
    const float b_intensity = s.world().get<LightComponent>(b)->intensity;
    // Reset restores the component's own defaults, not the Point Light preset's.
    const float default_intensity = LightComponent{}.intensity;
    s.world().get<LightComponent>(a)->intensity = 7.5f;
    s.world().get<LightComponent>(a)->range = 3.25f;
    s.world().get<LightComponent>(a)->color = {1.0f, 0.2f, 0.1f, 1.0f};

    CHECK_FALSE(ed.can_paste_component(b));
    CHECK_FALSE(ed.paste_component(b).ok()); // nothing copied
    CHECK_FALSE(ed.copy_component(cube, "Light")); // cube has no light
    CHECK_FALSE(ed.copy_component(a, "NoSuchComponent"));
    REQUIRE(ed.copy_component(a, "Light"));
    CHECK(ed.component_clipboard_type() == "Light");
    CHECK(ed.can_paste_component(b, "Light"));
    CHECK_FALSE(ed.can_paste_component(b, "Transform"));
    CHECK(std::string(ImGui::GetClipboardText()).find("\"gamut_component\":\"Light\"") != std::string::npos);

    const auto undo_before = ed.undo_stack().size();
    REQUIRE(ed.paste_component(b).ok());
    CHECK(s.world().get<LightComponent>(b)->intensity == doctest::Approx(7.5f));
    CHECK(s.world().get<LightComponent>(b)->range == doctest::Approx(3.25f));
    CHECK(s.world().get<LightComponent>(b)->color.g == doctest::Approx(0.2f));
    CHECK(ed.undo_stack().size() == undo_before + 1);
    CHECK(ed.undo_stack().next_undo()->label == "Paste Light Values");
    ed.undo();
    {
        const Entity b2 = s.find(s.uuid(b));
        REQUIRE_FALSE(b2.is_null());
        CHECK(s.world().get<LightComponent>(b2)->intensity == doctest::Approx(b_intensity));
    }

    // Pasting onto an entity without the component adds it, as one undo step.
    REQUIRE(ed.paste_component(cube).ok());
    REQUIRE(s.world().has<LightComponent>(cube));
    CHECK(s.world().get<LightComponent>(cube)->intensity == doctest::Approx(7.5f));
    CHECK(ed.undo_stack().next_undo()->label == "Paste Light");
    ed.undo();
    CHECK_FALSE(s.world().has<LightComponent>(s.find(s.uuid(cube))));

    // Reset restores a freshly added component's values.
    REQUIRE(ed.reset_component(a, "Light").ok());
    CHECK(s.world().get<LightComponent>(a)->intensity == doctest::Approx(default_intensity));
    CHECK(ed.undo_stack().next_undo()->label == "Reset Light");
    CHECK_FALSE(ed.reset_component(a, "NoSuchComponent").ok());
    CHECK_FALSE(ed.reset_component(cube, "Light").ok());

    // Values the serializer omits at their default are still copied (no stale values).
    s.world().get<LightComponent>(a)->baked = true;
    REQUIRE(ed.copy_component(b, "Light"));
    REQUIRE(ed.paste_component(a).ok());
    CHECK_FALSE(s.world().get<LightComponent>(a)->baked);

    // Transform too: reset returns to the origin with no rotation and unit scale.
    s.world().get<Transform>(a)->position = {4, 5, 6};
    s.world().get<Transform>(a)->scale = {2, 2, 2};
    REQUIRE(ed.reset_component(a, "Transform").ok());
    CHECK(s.world().get<Transform>(a)->position.x == doctest::Approx(0.0f));
    CHECK(s.world().get<Transform>(a)->scale.y == doctest::Approx(1.0f));
    h.frames(2);
}

TEST_CASE("editor: terrain heightmap import and export round trip with undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Heights", "Heights", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    const Entity t = *made;
    h.frames(2);
    Scene& s = ed.edit_scene();
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const auto original = data->heights;
    const auto splat = data->splat;

    // A 65 x 65 raw ramp from an external tool, resampled onto the 129 x 129 terrain.
    std::vector<std::uint8_t> raw(65 * 65 * 2);
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) {
            const auto v = static_cast<std::uint16_t>(x * 65535 / 64);
            raw[2 * (z * 65 + x)] = static_cast<std::uint8_t>(v & 0xff);
            raw[2 * (z * 65 + x) + 1] = static_cast<std::uint8_t>(v >> 8);
        }
    const auto rawfile = h.dir / "ramp.r16";
    REQUIRE(fs::write_atomic(rawfile, raw).ok());
    const std::size_t undo_before = ed.undo_stack().size();
    REQUIRE(ed.import_terrain_heightmap(t, rawfile).ok());
    CHECK(ed.undo_stack().size() == undo_before + 1);
    CHECK(data->heights[data->index(0, 10)] == doctest::Approx(0.0f));
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));
    CHECK(data->heights[data->index(64, 10)] == doctest::Approx(0.5f).epsilon(0.001));
    CHECK(data->splat == splat);
    CHECK(ed.unsaved_terrains() == 1);
    h.frames(2); // chunks rebuild from the new heights

    // Export to the default location and read it back losslessly.
    auto out = ed.export_terrain_heightmap(t);
    REQUIRE(out.ok());
    CHECK(out->filename() == "Terrain.png");
    CHECK(out->parent_path().filename() == "heightmaps");
    auto back = terrain::import_heightmap_file(*out);
    REQUIRE(back.ok());
    CHECK(back->resolution == 129);
    float diff = 0;
    for (std::size_t i = 0; i < back->heights.size(); ++i) diff = std::max(diff, std::abs(back->heights[i] - data->heights[i]));
    CHECK(diff <= 1.0f / 65535.0f);

    ed.undo();
    CHECK(data->heights == original);
    ed.redo();
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));

    // Float export writes metres (ADR-1278); importing it back with a 0..height source range
    // restores the heights exactly, and a tile set joins into one import.
    const float metres = s.world().get<terrain::TerrainComponent>(t)->size.y;
    auto exr = ed.export_terrain_heightmap(t, {}, terrain::HeightmapFormat::Exr);
    REQUIRE(exr.ok());
    CHECK(exr->filename() == "Terrain.exr");
    auto exr_bytes = fs::read_binary(*exr);
    REQUIRE(exr_bytes.ok());
    auto exr_img = terrain::decode_heightmap(*exr_bytes);
    REQUIRE(exr_img.ok());
    CHECK(exr_img->values[data->index(128, 10)] == doctest::Approx(metres));
    const auto exported = data->heights;
    terrain::HeightmapImport in_metres;
    in_metres.source_low = 0.0f;
    in_metres.source_high = metres;
    REQUIRE(ed.import_terrain_heightmap(t, *exr, in_metres).ok());
    float exr_diff = 0;
    for (std::size_t i = 0; i < exported.size(); ++i) exr_diff = std::max(exr_diff, std::abs(exported[i] - data->heights[i]));
    CHECK(exr_diff < 1e-6f);
    for (const char* name : {"tile_x0_y0.r16", "tile_x1_y0.r16"}) REQUIRE(ed.export_terrain_heightmap(t, h.dir / name).ok());
    editor::TerrainHeightmapSource tiles;
    tiles.tile_set = true;
    REQUIRE(ed.import_terrain_heightmap(t, h.dir / "tile_x1_y0.r16", {}, tiles).ok());
    // Two copies of the ramp side by side: the middle is the right tile's left (low) edge.
    CHECK(data->heights[data->index(0, 10)] == doctest::Approx(0.0f));
    CHECK(data->heights[data->index(128, 10)] == doctest::Approx(1.0f));
    CHECK(data->heights[data->index(64, 10)] == doctest::Approx(0.0f).epsilon(0.01));
    tiles.raw_width = 7; // 129 x 129 tiles do not split into rows of 7
    CHECK_FALSE(ed.import_terrain_heightmap(t, h.dir / "tile_x1_y0.r16", {}, tiles).ok());
    ed.undo();
    ed.undo();
    CHECK(data->heights == exported);

    // Bad files leave the terrain and the undo stack alone.
    const auto junk = h.dir / "junk.png";
    REQUIRE(fs::write_atomic(junk, std::vector<std::uint8_t>{1, 2, 3}).ok());
    const std::size_t undo_now = ed.undo_stack().size();
    CHECK_FALSE(ed.import_terrain_heightmap(t, junk).ok());
    CHECK_FALSE(ed.import_terrain_heightmap(t, h.dir / "missing.r16").ok());
    CHECK(ed.undo_stack().size() == undo_now);
    CHECK_FALSE(ed.export_terrain_heightmap(t, h.dir / "x.bmp").ok());
    ed.play();
    h.frames(1);
    CHECK_FALSE(ed.import_terrain_heightmap(t, rawfile).ok());
    ed.stop();
}

TEST_CASE("editor: Hair panel grows hair on a character's head, edits it in undo steps and reports its cost (ADR-0568)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Hair", "Hair", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    const Entity hips = s.create("Hips", hero);
    const Entity neck = s.create("Neck", hips);
    const Entity head_end = s.create("Head_End", hips);
    const Entity head = s.create("mixamorig:Head", neck);
    (void)head_end;
    CHECK(ed.hair_target(hero) == head); // exact joint name wins over a nearer helper

    // A look adds Groom to the head joint in one undo step.
    const Entity got = ed.add_hair(hero, editor::HairLook::Bearded);
    REQUIRE(got == head);
    const auto* g = s.world().get<groom::GroomComponent>(head);
    REQUIRE(g);
    CHECK(g->regions == "scalp, eyebrows, eyelashes, moustache, beard, sideburns");
    CHECK(s.world().get<groom::GroomComponent>(hero) == nullptr);
    CHECK(ed.hair_target(hero) == head);
    CHECK(ed.add_hair(hero) == head); // existing hair is kept
    CHECK(s.world().get<groom::GroomComponent>(head)->regions.find("beard") != std::string::npos);

    // The report counts every region and has no warnings for a head joint.
    const auto& report = ed.hair_report(head);
    CHECK(report.regions.size() == 6);
    CHECK(report.total.strands > 1000);
    CHECK(report.bytes > report.total.points * 16u);
    CHECK(report.warnings.empty());

    // Edits are one undo step each.
    groom::GroomComponent c = *g;
    editor::apply_hair_look(c, editor::HairLook::Buzz);
    c.root_color = editor::hair_colors()[5].root;
    c.tip_color = editor::hair_colors()[5].tip;
    REQUIRE(ed.set_hair(head, c, "Hair Look: Buzz cut"));
    CHECK_FALSE(s.world().get<groom::GroomComponent>(head)->simulate);
    CHECK(s.world().get<groom::GroomComponent>(head)->root_color.a == doctest::Approx(1.0f));
    CHECK(ed.hair_report(head).total.points < report.total.points * 2); // rebuilt, not stale
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head)->simulate);
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head) == nullptr);
    ed.redo();
    REQUIRE(s.world().get<groom::GroomComponent>(head));

    // Hair on an object that is not a head, with no regions, warns.
    const Entity rock = s.create("Rock");
    REQUIRE(ed.add_hair(rock, editor::HairLook::Fur) == rock);
    groom::GroomComponent bare = *s.world().get<groom::GroomComponent>(rock);
    bare.regions.clear();
    REQUIRE(ed.set_hair(rock, bare, "No Regions"));
    const auto& warn = ed.hair_report(rock);
    CHECK(warn.total.strands == 0);
    CHECK(warn.warnings.size() == 2);
    CHECK_FALSE(ed.set_hair(hips, bare, "nothing"));

    // The panel draws with and without hair on the selection.
    ed.show_panel(editor::Panel::Hair);
    ed.select(hero);
    h.frames(2);
    ed.select(hips);
    h.frames(1);
    ed.clear_selection();
    h.frames(1);
    CHECK(ed.panel_open(editor::Panel::Hair));
    CHECK(std::string_view(editor::panel_title(editor::Panel::Hair)) == "Hair");
}

TEST_CASE("editor: Hair panel saves grown hair as a .vgroom the Groom then draws (ADR-1930)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairFile", "HairFile", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    REQUIRE(ed.add_hair(head, editor::HairLook::Short) == head);
    groom::GroomComponent c = *s.world().get<groom::GroomComponent>(head);
    c.density_scale = 0.5f;
    c.width_scale = 1.5f;
    REQUIRE(ed.set_hair(head, c, "Thin"));
    const std::uint32_t grown = ed.hair_report(head).total.strands;
    REQUIRE(grown > 1000);

    auto saved = ed.save_hair_groom(head, "hair/hero");
    REQUIRE(saved.ok());
    CHECK(*saved == "hair/hero.vgroom");
    const auto* g = s.world().get<groom::GroomComponent>(head);
    CHECK(g->asset == "hair/hero.vgroom");
    CHECK(g->density_scale == doctest::Approx(1.0f)); // baked into the file
    CHECK(g->width_scale == doctest::Approx(1.0f));
    const assets::AssetRecord* rec = ed.assets()->find_path("hair/hero.vgroom");
    REQUIRE(rec != nullptr);
    CHECK(rec->kind == assets::AssetKind::Groom);
    auto text = fs::read_text(ed.assets()->source_path(*rec));
    REQUIRE(text.ok());
    auto file = groom::parse_groom(*text);
    REQUIRE(file.ok());
    CHECK(file->name == "Head");
    const auto& report = ed.hair_report(head);
    MESSAGE("strands: grown " << grown << ", drawn from the saved file " << report.total.strands);
    CHECK(report.total.strands == grown); // the file keeps the count
    CHECK(report.warnings.empty());

    // Errors: already a file, a path out of the project, mesh hair the viewport has not grown
    // (this entity has no MeshRenderer, so nothing grows; ADR-1934).
    CHECK_FALSE(ed.save_hair_groom(head, "hair/again").ok());
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head)->asset.empty());
    CHECK(s.world().get<groom::GroomComponent>(head)->density_scale == doctest::Approx(0.5f));
    CHECK_FALSE(ed.save_hair_groom(head, "../outside").ok());
    groom::GroomComponent mesh = *s.world().get<groom::GroomComponent>(head);
    mesh.surface = groom::GroomSurface::Mesh;
    REQUIRE(ed.set_hair(head, mesh, "Mesh"));
    CHECK_FALSE(ed.save_hair_groom(head, "hair/mesh").ok());
    ed.undo();
    ed.redo();
    ed.undo();

    // A file that is gone warns in the report instead of drawing.
    groom::GroomComponent missing = *s.world().get<groom::GroomComponent>(head);
    missing.asset = "hair/missing.vgroom";
    REQUIRE(ed.set_hair(head, missing, "Missing"));
    const auto& gone = ed.hair_report(head);
    CHECK(gone.total.strands == 0);
    REQUIRE(gone.warnings.size() == 1);
    CHECK(gone.warnings[0].find("not in the project") != std::string::npos);

    // The panel draws with a file and without one.
    ed.show_panel(editor::Panel::Hair);
    ed.select(head);
    h.frames(2);
    ed.undo();
    h.frames(1);
}

TEST_CASE("editor: Hair panel saves hair grown on a character mesh, in mesh space, and it rebinds there (ADR-1934)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MeshHair", "MeshHair", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = ed.add_character("mannequin_m", kNullEntity, {0, 0, 0});
    REQUIRE(hero != kNullEntity);
    Entity body = kNullEntity;
    s.world().each<animation::SkinnedMeshComponent, scene::MeshRendererComponent>(
        [&](Entity e, const animation::SkinnedMeshComponent&, const scene::MeshRendererComponent&) {
            if (body == kNullEntity) body = e;
        });
    REQUIRE(body != kNullEntity);
    groom::GroomComponent c;
    c.surface = groom::GroomSurface::Mesh;
    c.regions = "scalp";
    c.simulate = false;
    c.density_scale = 0.5f;
    s.world().add<groom::GroomComponent>(body) = c;

    // Before the viewport has grown it there is nothing to save, and nothing changes.
    const std::size_t undo_before = ed.undo_stack().size();
    auto early = ed.save_hair_groom(body, "hair/early");
    CHECK_FALSE(early.ok());
    CHECK(ed.undo_stack().size() == undo_before);

    auto saved = ed.save_hair_groom(body, "hair/mesh");
    for (int i = 0; i < 60 && !saved.ok(); ++i) {
        h.frames(1);
        saved = ed.save_hair_groom(body, "hair/mesh");
    }
    REQUIRE(saved.ok());
    CHECK(*saved == "hair/mesh.vgroom");
    const auto* g = s.world().get<groom::GroomComponent>(body);
    CHECK(g->asset == "hair/mesh.vgroom");
    CHECK(g->surface == groom::GroomSurface::Mesh);
    CHECK(g->density_scale == doctest::Approx(1.0f));
    const assets::AssetRecord* rec = ed.assets()->find_path("hair/mesh.vgroom");
    REQUIRE(rec != nullptr);
    auto text = fs::read_text(ed.assets()->source_path(*rec));
    REQUIRE(text.ok());
    auto file = groom::parse_groom(*text);
    REQUIRE(file.ok());
    REQUIRE(file->layers.size() == 1);
    const groom::Layer& scalp = file->layers[0];
    REQUIRE(scalp.guides.size() > 50);
    CHECK(scalp.authored_strands > 1000);
    // Mesh space: roots sit on the mannequin's head (the model is about 1.8 m tall), not on the
    // procedural head at the origin.
    float min_y = 1e9f, max_y = -1e9f;
    for (const groom::Guide& gd : scalp.guides) {
        min_y = std::min(min_y, gd.root.y);
        max_y = std::max(max_y, gd.root.y);
    }
    MESSAGE("mesh hair file: " << scalp.guides.size() << " guides, " << scalp.authored_strands
                               << " strands, roots y " << min_y << ".." << max_y << " m");
    CHECK(min_y > 1.3f);
    CHECK(max_y < 2.1f);

    // The Groom now draws the file, rebound on the same mesh.
    std::optional<runtime::GroomLodReport> lod;
    for (int i = 0; i < 30 && !(lod && lod->layers == 1); ++i) {
        h.frames(1);
        lod = ed.hair_lod(body);
    }
    REQUIRE(lod.has_value());
    CHECK(lod->layers == 1);

    // One undo step restores the grown hair and its density.
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(body)->asset.empty());
    CHECK(s.world().get<groom::GroomComponent>(body)->density_scale == doctest::Approx(0.5f));
}

TEST_CASE("editor: Hair panel imports an Alembic groom onto the head (ADR-1936)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairAbc", "HairAbc", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    const std::string abc = std::string(GAMUT_SOURCE_DIR) + "/tests/data/groom/alembic_linear_guides.abc";
    CHECK_FALSE(ed.import_hair_alembic(head, abc).ok()); // no hair yet
    REQUIRE(ed.add_hair(head, editor::HairLook::Short) == head);
    const std::uint32_t grown = ed.hair_report(head).total.strands;

    auto done = ed.import_hair_alembic(head, "\"" + abc + "\"");
    REQUIRE(done.ok());
    CHECK(*done == "hair/alembic_linear_guides.vgroom");
    const auto* g = s.world().get<groom::GroomComponent>(head);
    CHECK(g->asset == *done);
    const assets::AssetRecord* rec = ed.assets()->find_path(*done);
    REQUIRE(rec != nullptr);
    CHECK(rec->kind == assets::AssetKind::Groom);
    auto file = groom::parse_groom(*fs::read_text(ed.assets()->source_path(*rec)));
    REQUIRE(file.ok());
    REQUIRE(file->layers.size() == 2);
    // The file's head sat 1.5 m up; its roots now ring the procedural head's centre.
    groom::Sphere roots_fit;
    {
        std::vector<math::Vec3> roots;
        for (const auto& l : file->layers)
            for (const auto& gd : l.guides) roots.push_back(gd.root);
        roots_fit = groom::fit_sphere(roots);
    }
    MESSAGE("roots centre " << roots_fit.centre.x << " " << roots_fit.centre.y << " " << roots_fit.centre.z
                            << ", radius " << roots_fit.radius << ", head radius " << g->head_radius);
    CHECK(math::length(roots_fit.centre) < 1e-4f);
    CHECK(g->head_radius == doctest::Approx(roots_fit.radius).epsilon(1e-4));
    const auto& report = ed.hair_report(head);
    MESSAGE("strands: grown " << grown << ", imported " << report.total.strands);
    CHECK(report.total.strands == 220); // the file's 2 x 110 authored strands
    CHECK(report.warnings.empty());

    // A project-relative path; metres; errors; undo.
    REQUIRE(std::filesystem::copy_file(abc, ed.assets()->assets_dir() / "curly.abc"));
    ed.undo();
    CHECK(s.world().get<groom::GroomComponent>(head)->asset.empty());
    auto rel = ed.import_hair_alembic(head, "assets/curly.abc", "hair/curly_m", 1.0f);
    CHECK(rel.ok());
    if (rel) CHECK(*rel == "hair/curly_m.vgroom");
    ed.undo();
    CHECK_FALSE(ed.import_hair_alembic(head, "missing.abc").ok());
    CHECK_FALSE(ed.import_hair_alembic(head, abc, "../outside").ok());
    CHECK_FALSE(ed.import_hair_alembic(head, abc, {}, 0.0f).ok());
    const fs::Path junk = ed.assets()->assets_dir() / "junk.abc";
    REQUIRE(fs::write_text_atomic(junk, "not an alembic file").ok());
    CHECK_FALSE(ed.import_hair_alembic(head, junk.string()).ok());
    CHECK(s.world().get<groom::GroomComponent>(head)->asset.empty());

    ed.show_panel(editor::Panel::Hair);
    ed.select(head);
    h.frames(2);
}

TEST_CASE("editor: Hair panel keys hair joints into the groom file with undo (ADR-1933)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairKeys", "HairKeys", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    REQUIRE(ed.add_hair(head, editor::HairLook::Short) == head);
    // Before a file there is nothing to key.
    CHECK_FALSE(ed.hair_file_rig(head).ok());
    CHECK_FALSE(ed.key_hair_joint(head, 0, "flick", 0.5f, 0, math::Quat{}).ok());
    REQUIRE(ed.save_hair_groom(head, "hair/keys").ok());
    const assets::AssetRecord* rec = ed.assets()->find_path("hair/keys.vgroom");
    REQUIRE(rec != nullptr);
    const fs::Path file = ed.assets()->source_path(*rec);
    const auto saved_text = fs::read_text(file);
    REQUIRE(saved_text.ok());
    auto rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    REQUIRE(!rigs->empty());
    CHECK((*rigs)[0].joints == 0);

    // Add a rig to the scalp layer: 6 chains of 4 joints, stored in the file.
    REQUIRE(ed.add_hair_file_rig(head, 0, 6, 4).ok());
    CHECK(s.world().get<groom::GroomComponent>(head)->rig == groom::HairRigSource::File);
    rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    REQUIRE((*rigs)[0].joints == 24);
    REQUIRE((*rigs)[0].roots.size() == 6);
    const std::uint32_t root = (*rigs)[0].roots[0];

    // Key a swing: rest at 0, the first chain bent 35 degrees at 0.5 s.
    const math::Quat bend = math::Quat::axis_angle({1, 0, 0}, 0.61f);
    REQUIRE(ed.key_hair_joint(head, 0, "flick", 0.0f, root, math::Quat{}).ok());
    REQUIRE(ed.key_hair_joint(head, 0, "flick", 0.5f, root, bend).ok());
    const auto* g = s.world().get<groom::GroomComponent>(head);
    CHECK(g->rig_clip == "flick");
    rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    REQUIRE((*rigs)[0].clips.size() == 1);
    CHECK((*rigs)[0].clips[0].keys == std::vector<float>{0.0f, 0.5f});
    auto pose = ed.hair_rig_pose(head, 0, "flick", 0.25f);
    REQUIRE(pose.ok());
    REQUIRE(pose->size() == 24);
    const math::Quat half = math::slerp(math::Quat{}, bend, 0.5f);
    CHECK(std::abs(std::abs((*pose)[root].x * half.x + (*pose)[root].y * half.y + (*pose)[root].z * half.z + (*pose)[root].w * half.w) - 1.0f) < 1e-5f);
    // The keyed file plays: the component's rig poses the strands away from rest.
    {
        auto text = fs::read_text(file);
        REQUIRE(text.ok());
        auto parsed = groom::parse_groom(*text);
        REQUIRE(parsed.ok());
        groom::GroomComponent a = *g;
        a.animation_tip = 1.0f;
        auto bound = groom::bind_authored_groom(a, *parsed);
        REQUIRE(bound.ok());
        auto built = groom::build_component_rig(a, bound->layers[0]);
        REQUIRE(built.ok());
        groom::ComponentRig r = std::move(*built);
        groom::GuideSim sim;
        sim.reset(bound->layers[0], groom::Attachment{});
        REQUIRE(groom::animate_component_rig(r, a, bound->layers[0], 0.0f, sim));
        const std::vector<math::Vec3> rest = r.pose;
        REQUIRE(groom::animate_component_rig(r, a, bound->layers[0], 0.5f, sim));
        float moved = 0;
        for (std::size_t i = 0; i < rest.size(); ++i) moved = std::max(moved, math::length(r.pose[i] - rest[i]));
        MESSAGE("Studio keys: 24 joints, 2 keys, tips move " << moved * 1e3f << " mm at 0.5 s");
        CHECK(moved > 0.01f);
    }

    // Undo the key at 0.5 s: the file goes back to one key; redo brings it back.
    ed.undo();
    rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    CHECK((*rigs)[0].clips[0].keys == std::vector<float>{0.0f});
    ed.redo();
    rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    CHECK((*rigs)[0].clips[0].keys.size() == 2);
    // Delete the key, then bad edits change nothing.
    REQUIRE(ed.delete_hair_key(head, 0, "flick", 0.5f).ok());
    CHECK_FALSE(ed.delete_hair_key(head, 0, "flick", 0.5f).ok());
    CHECK_FALSE(ed.key_hair_joint(head, 0, "flick", 0.5f, 24, bend).ok());
    CHECK_FALSE(ed.key_hair_joint(head, 7, "flick", 0.5f, 0, bend).ok());
    CHECK_FALSE(ed.key_hair_joint(head, 0, "", 0.5f, 0, bend).ok());
    rigs = ed.hair_file_rig(head);
    REQUIRE(rigs.ok());
    CHECK((*rigs)[0].clips[0].keys == std::vector<float>{0.0f});

    // The panel draws the keying controls.
    ed.show_panel(editor::Panel::Hair);
    ed.select(head);
    h.frames(2);
    // Undo every step: the file is back as it was saved, and the hair grows from regions.
    for (int i = 0; i < 5; ++i) ed.undo();
    auto back = fs::read_text(file);
    REQUIRE(back.ok());
    CHECK(*back == *saved_text);
    h.frames(1);
}

TEST_CASE("editor: Hair panel previews the hair on a neutral head and renders only on change (ADR-2314)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairPreview", "HairPreview", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    REQUIRE(ed.add_hair(head, editor::HairLook::Long) == head);
    // Closed panel: nothing renders.
    ed.set_panel_open(editor::Panel::Hair, false);
    ed.set_hair_preview_entity(head);
    h.frames(2);
    CHECK(ed.hair_preview_renders() == 0);
    ed.set_panel_open(editor::Panel::Hair, true);
    ed.select(head);
    // It renders until the strands show, then settles and stops.
    for (int i = 0; i < 120 && ed.hair_preview_strands() == 0; ++i) {
        ed.set_hair_preview_entity(head);
        h.frames(1);
    }
    REQUIRE(ed.hair_preview_strands() > 0);
    REQUIRE(ed.hair_preview_texture());
    for (int i = 0; i < 20; ++i) {
        ed.set_hair_preview_entity(head);
        h.frames(1);
    }
    const auto settled = ed.hair_preview_renders();
    for (int i = 0; i < 3; ++i) {
        ed.set_hair_preview_entity(head);
        h.frames(1);
    }
    CHECK(ed.hair_preview_renders() == settled);
    // The hair is in view: the middle differs from the corner backdrop.
    auto px = gpu().ctx->device().read_texture(ed.hair_preview_texture());
    REQUIRE(px.ok());
    constexpr std::uint32_t n = 256;
    CHECK(diff(pixel(*px, n, n / 2, n / 2), pixel(*px, n, 2, 2)) > 20);
    // A colour change and a turn each render again.
    auto c = *s.world().get<groom::GroomComponent>(head);
    c.root_color = {0.6f, 0.1f, 0.05f, 1};
    c.tip_color = {0.8f, 0.2f, 0.1f, 1};
    REQUIRE(ed.set_hair(head, c, "Hair: Colour"));
    ed.set_hair_preview_entity(head);
    h.frames(1);
    CHECK(ed.hair_preview_renders() > settled);
    const auto recoloured = ed.hair_preview_renders();
    ed.orbit_hair_preview(90.0f, 0.0f);
    ed.set_hair_preview_entity(head);
    h.frames(1);
    CHECK(ed.hair_preview_renders() > recoloured);
}

TEST_CASE("editor: the viewport hair brush sculpts the groom file's guides with undo (ADR-2313)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairBrush", "HairBrush", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    REQUIRE(ed.add_hair(head, editor::HairLook::Long) == head);
    h.frames(1);
    // Without a groom file there is nothing to brush.
    ed.select(head);
    CHECK(ed.hair_brush_target().is_null());
    REQUIRE(ed.save_hair_groom(head, "hair/brushed").ok());
    h.frames(1);
    CHECK(ed.hair_brush_target() == head);
    const assets::AssetRecord* rec = ed.assets()->find_path("hair/brushed.vgroom");
    REQUIRE(rec != nullptr);
    const fs::Path file = ed.assets()->source_path(*rec);
    const auto before_text = fs::read_text(file);
    REQUIRE(before_text.ok());
    auto before = groom::parse_groom(*before_text);
    REQUIRE(before.ok());

    // A ray straight down onto the crown finds the hair above the head.
    const float top = s.world().get<groom::GroomComponent>(head)->head_radius;
    const auto hit = ed.hair_brush_hit(head, {0, 2, 0}, {0, -1, 0});
    REQUIRE(hit.has_value());
    CHECK(hit->y > top * 0.8f);
    CHECK_FALSE(ed.hair_brush_hit(head, {5, 2, 0}, {0, -1, 0}).has_value());

    // Length, 5 cm radius around the crown: guides there grow, those far away keep their length.
    auto& brush = ed.hair_brush();
    brush.op = groom::BrushOp::Length;
    brush.radius = 0.05f;
    brush.strength = 0.5f;
    const std::vector<math::Vec3> path{*hit, *hit + math::Vec3{0.01f, 0, 0}};
    groom::EditStats st;
    REQUIRE(ed.brush_hair(head, path, false, &st).ok());
    CHECK(st.guides > 0);
    CHECK(st.max_move > 0.001f);
    const auto after_text = fs::read_text(file);
    REQUIRE(after_text.ok());
    CHECK(*after_text != *before_text);
    auto after = groom::parse_groom(*after_text);
    REQUIRE(after.ok());
    const auto guide_length = [](const groom::Guide& g) {
        float l = 0;
        for (std::size_t k = 1; k < g.points.size(); ++k) l += length(g.points[k] - g.points[k - 1]);
        return l;
    };
    std::size_t grown = 0, far_changed = 0;
    for (std::size_t li = 0; li < before->layers.size(); ++li)
        for (std::size_t gi = 0; gi < before->layers[li].guides.size(); ++gi) {
            const groom::Guide& a = before->layers[li].guides[gi];
            const groom::Guide& b = after->layers[li].guides[gi];
            const float d = length(a.root - *hit);
            if (d < 0.03f && guide_length(b) > guide_length(a) * 1.01f) ++grown;
            if (d > 0.08f && std::abs(guide_length(b) - guide_length(a)) > 1e-4f) ++far_changed;
        }
    MESSAGE(grown << " guides near the crown grew, " << far_changed << " far ones changed");
    CHECK(grown > 0);
    CHECK(far_changed == 0);

    // One undo step restores the file; redo writes the stroke again.
    ed.undo();
    auto undone = fs::read_text(file);
    REQUIRE(undone.ok());
    CHECK(*undone == *before_text);
    ed.redo();
    auto redone = fs::read_text(file);
    REQUIRE(redone.ok());
    CHECK(*redone == *after_text);

    // A stroke that misses every guide, and the density brush, are errors that write nothing.
    const std::vector<math::Vec3> away{{5, 0, 0}};
    CHECK_FALSE(ed.brush_hair(head, away).ok());
    brush.op = groom::BrushOp::Density;
    CHECK_FALSE(ed.brush_hair(head, path).ok());
    auto still = fs::read_text(file);
    REQUIRE(still.ok());
    CHECK(*still == *after_text);
}

TEST_CASE("editor: Hair panel shows the live strand LOD the viewport chose (ADR-1627)") {
    runtime::GroomLodReport r;
    r.head_pixels = 140.4f;
    r.layers = 4;
    r.layers_drawn = 4;
    r.strands = 0.45f;
    r.segments = 8;
    r.full_segments = 16;
    r.sim_tier = 1;
    CHECK(editor::hair_lod_text(r) == "Head 140 px tall: 45% of strands, 8 of 16 segments, simulation at half substeps");
    r.layers_drawn = 3;
    r.sim_tier = 2;
    CHECK(editor::hair_lod_text(r).ends_with("rest pose (no simulation) (3 of 4 layers in view)"));
    r.clump_layers = 3; // ADR-1924
    CHECK(editor::hair_lod_text(r).ends_with("(3 of 4 layers in view); clump strands (one per clump)"));
    r.clump_layers = 1;
    CHECK(editor::hair_lod_text(r).ends_with("; 1 layer as clump strands"));
    r.clump_layers = 0;
    r.layers_drawn = 0;
    CHECK(editor::hair_lod_text(r) == "Head 140 px tall: out of view, nothing drawn");

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HairLod", "HairLod", "3d").ok());
    h.ed->set_viewport_size_override(320, 180);
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity head = s.create("Head");
    CHECK_FALSE(ed.hair_lod(head)); // no hair
    REQUIRE(ed.add_hair(head, editor::HairLook::Fur) == head); // fur grows on a bare object
    ed.select(head);
    ed.frame_selected();
    ed.show_panel(editor::Panel::Hair);
    // The groom builds off the frame; the readout appears once the viewport has drawn it.
    std::optional<runtime::GroomLodReport> lod;
    for (int i = 0; i < 300 && !lod; ++i) {
        h.frames(1);
        lod = ed.hair_lod(head);
        if (!lod) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(lod);
    CHECK(lod->layers >= 1);
    CHECK(lod->head_pixels > 0.0f);
    CHECK(lod->sim_tier <= 2);
    if (lod->layers_drawn > 0) {
        CHECK(lod->strands > 0.0f);
        CHECK(lod->strands <= 1.0f);
        CHECK(lod->segments >= 1);
        CHECK(lod->segments <= lod->full_segments);
    }
    // Farther away, the head is smaller on screen and never keeps more strands.
    const float near_px = lod->head_pixels;
    const float near_strands = lod->strands;
    s.world().get<Transform>(head)->position = {0, 0, -400};
    h.frames(3);
    const auto far = ed.hair_lod(head);
    REQUIRE(far);
    CHECK(far->head_pixels < near_px);
    if (far->layers_drawn > 0 && lod->layers_drawn > 0) CHECK(far->strands <= near_strands);
    s.world().remove<groom::GroomComponent>(head);
    CHECK_FALSE(ed.hair_lod(head));
    h.frames(1);
}

TEST_CASE("editor: Face panel sets emotions, previews reactions and lines live, and the preview leaves no trace (ADR-0569)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Face", "Face", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    const Entity head = s.create("Head", s.create("Neck", hero));
    CHECK(ed.face_root(head) == hero);

    CHECK(editor::face_emotion_mix("happy", "", 0.5f) == "happy");
    CHECK(editor::face_emotion_mix("happy", "sad", 0.0f) == "happy");
    CHECK(editor::face_emotion_mix("happy", "sad", 1.0f) == "sad");
    CHECK(editor::face_emotion_mix("happy", "surprised", 0.3f) == "happy 0.70, surprised 0.30");

    // One undo step adds all three face components to the character root.
    REQUIRE(ed.add_face(head) == hero);
    CHECK(s.world().get<animation::ExpressionComponent>(hero));
    CHECK(s.world().get<animation::EyesComponent>(hero));
    CHECK(s.world().get<animation::LipSyncComponent>(hero));
    CHECK(ed.face_root(head) == hero);
    ed.undo();
    CHECK_FALSE(s.world().get<animation::ExpressionComponent>(hero));
    CHECK_FALSE(s.world().get<animation::LipSyncComponent>(hero));
    ed.redo();
    REQUIRE(s.world().get<animation::ExpressionComponent>(hero));

    REQUIRE(ed.set_face_emotion(hero, editor::face_emotion_mix("happy", "surprised", 0.3f), 1.4f));
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->emotion == "happy 0.70, surprised 0.30");
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->intensity == doctest::Approx(1.4f));
    ed.undo();
    CHECK(s.world().get<animation::ExpressionComponent>(hero)->emotion == "neutral");
    CHECK_FALSE(ed.set_face_emotion(head, "happy"));

    // Reactions and lines need the live preview.
    CHECK_FALSE(ed.face_say(hero, "Hello"));
    CHECK_FALSE(ed.face_react(hero, "nod"));
    REQUIRE(ed.begin_face_preview(hero));
    CHECK(ed.face_previewing());
    CHECK(ed.face_say(hero, "Hello there."));
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->playing);
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->text == "Hello there.");
    CHECK(ed.face_react(hero, "nod"));
    CHECK_FALSE(ed.face_react(hero, "no-such-reaction"));
    ed.show_panel(editor::Panel::Face);
    ed.select(head);
    h.frames(3);
    CHECK(ed.face_previewing());
    ed.end_face_preview();
    CHECK_FALSE(ed.face_previewing());
    CHECK_FALSE(s.world().get<animation::LipSyncComponent>(hero)->playing);
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->text.empty());

    // Closing the window ends a running preview; the panel draws without a face too.
    REQUIRE(ed.begin_face_preview(hero));
    ed.set_panel_open(editor::Panel::Face, false);
    h.frames(1);
    CHECK_FALSE(ed.face_previewing());
    ed.show_panel(editor::Panel::Face);
    ed.select(s.create("Rock"));
    h.frames(1);
    ed.clear_selection();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Face)) == "Face");
}

TEST_CASE("editor: Face panel picks a voice clip and lip-syncs the line to the recording (ADR-1625)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FaceVoice", "FaceVoice", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    // A half-second voiced burst between silences, written as a project audio asset.
    std::vector<float> pcm(24000, 0.0f);
    for (std::size_t i = 6000; i < 18000; ++i) pcm[i] = 0.6f * std::sin(static_cast<float>(i) * 0.08f);
    const std::filesystem::path dir = ed.assets()->assets_dir() / "audio";
    std::filesystem::create_directories(dir);
    REQUIRE(audio::write_wav(dir / "hello.wav", pcm.data(), pcm.size(), 1, 24000).ok());
    (void)ed.assets()->refresh();
    const std::vector<std::string> clips = ed.face_voice_clips();
    REQUIRE(std::find(clips.begin(), clips.end(), "audio/hello.wav") != clips.end());

    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    REQUIRE(ed.add_face(hero) == hero);
    CHECK_FALSE(ed.face_say_voice(hero, "Hello there.", "audio/hello.wav").ok()); // needs the preview
    REQUIRE(ed.begin_face_preview(hero));
    CHECK_FALSE(ed.face_say_voice(hero, "Hello there.", "").ok());
    CHECK_FALSE(ed.face_say_voice(hero, "Hello there.", "audio/missing.wav").ok());
    REQUIRE(ed.face_say_voice(hero, "Hello there.", "audio/hello.wav").ok());
    CHECK(s.world().get<animation::LipSyncComponent>(hero)->playing);
    CHECK(animation::lipsync_status(s, hero).has_voice);
    // From the recording alone, with the cached envelope.
    REQUIRE(ed.face_say_voice(hero, "", "audio/hello.wav").ok());
    CHECK(animation::lipsync_status(s, hero).has_voice);
    ed.show_panel(editor::Panel::Face);
    ed.select(hero);
    h.frames(3);
    ed.end_face_preview();
    CHECK_FALSE(s.world().get<animation::LipSyncComponent>(hero)->playing);
}

TEST_CASE("editor: Face panel lists each blend shape with its weight this frame (ADR-1637)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FaceShapes", "FaceShapes", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    const Entity face = s.create("FaceMesh", hero);
    const Entity rock = s.create("Rock", hero); // a mesh without targets is not listed
    REQUIRE(ed.add_face(hero) == hero);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "FaceMesh", .parent = -1, .rest = {}});
    set->mesh_morphs.push_back({.names = {"Smile", "", "Blink"}, .defaults = {0.0f, 0.0f, 0.25f}});
    const Uuid model = Uuid::generate();
    s.world().add<scene::MeshRendererComponent>(face).mesh_asset = model;
    s.world().add<scene::MeshRendererComponent>(rock).mesh_asset = Uuid::generate();
    CHECK(ed.face_blend_shapes(hero).empty()); // needs the live preview
    REQUIRE(ed.begin_face_preview(hero));
    animation::AnimationSystem* sys = ed.animation_inspected();
    REQUIRE(sys != nullptr);
    sys->add_set(model, set);
    auto shapes = ed.face_blend_shapes(hero);
    REQUIRE(shapes.size() == 3);
    CHECK(shapes[0].mesh == "FaceMesh");
    CHECK(shapes[0].shape == "Smile");
    CHECK(shapes[1].shape == "#1");
    CHECK(shapes[2].shape == "Blink");
    CHECK(shapes[2].weight == doctest::Approx(0.25f));
    REQUIRE(sys->set_morph_weight(s, face, "Smile", 0.75f));
    shapes = ed.face_blend_shapes(hero);
    REQUIRE(shapes.size() == 3);
    CHECK(shapes[0].weight == doctest::Approx(0.75f));
    ed.show_panel(editor::Panel::Face);
    ed.select(hero);
    h.frames(3); // draws the Blend shapes section
    ed.end_face_preview();
    CHECK(ed.face_blend_shapes(hero).empty());
}

TEST_CASE("editor: Face panel connects a Live Link Face stream to the character and leaves no trace (ADR-1387)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LiveFace", "LiveFace", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    const Entity hero = s.create("Hero");
    (void)s.world().add<animation::AnimatorComponent>(hero);
    const Entity rock = s.create("Rock");
    CHECK_FALSE(ed.connect_live_face(rock, 0)); // no Animator: no preview to run it in
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(ed.live_face_link().error.empty());

    REQUIRE(ed.connect_live_face(hero, 0, false));
    CHECK(ed.face_previewing());
    const auto link = ed.live_face_link();
    REQUIRE(link.connected);
    REQUIRE(link.port != 0);
    CHECK(ed.pump_live_face() == 0); // nothing sent yet

    anatomy::capture::LiveFaceFrame f;
    f.subject = "phone";
    f.tracked = true;
    const auto names = anatomy::expression_names();
    const std::size_t jaw = std::size_t(std::find(names.begin(), names.end(), "jawOpen") - names.begin());
    REQUIRE(jaw < f.weights.size());
    f.weights[jaw] = 0.8f;
    const std::vector<std::uint8_t> bytes = anatomy::capture::encode_live_face(f);
    REQUIRE(anatomy::capture::send_live_face("127.0.0.1", link.port, bytes));
    std::size_t applied = 0;
    for (int i = 0; i < 200 && applied == 0; ++i) {
        applied = ed.pump_live_face();
        if (applied == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(applied == 1);
    CHECK(ed.live_face_link().subject == "phone");
    CHECK(s.world().get<animation::FacePerformanceComponent>(hero));
    CHECK(animation::face_performance_status(s, hero).frames == 1);

    // The panel keeps it running; ending the preview disconnects and removes the performance.
    ed.show_panel(editor::Panel::Face);
    ed.select(hero);
    h.frames(2);
    CHECK(ed.live_face_link().connected);
    ed.end_face_preview();
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(s.world().get<animation::FacePerformanceComponent>(hero));

    // Closing the panel disconnects too.
    REQUIRE(ed.connect_live_face(hero, 0));
    ed.set_panel_open(editor::Panel::Face, false);
    h.frames(1);
    CHECK_FALSE(ed.live_face_link().connected);
    CHECK_FALSE(ed.face_previewing());
}

TEST_CASE("editor: Embodiment panel shows live balance, pushes, injures and heals an embodied body (ADR-1444)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Embody", "Embody", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    embody_test::ground(s);
    const embody_test::Body b = embody_test::humanoid(s);
    s.world().add<embody::EmbodiedComponent>(b.root);
    const Uuid id = s.uuid(b.root);
    REQUIRE(ed.embodied_entities().size() == 1);
    // Editing: listed, but nothing runs and the live calls explain why.
    CHECK(ed.embody_status(b.root).embodied);
    CHECK_FALSE(ed.embody_status(b.root).running);
    CHECK_FALSE(ed.embody_heal(b.root).ok());
    ed.show_panel(editor::Panel::Embodiment);
    ed.select(b.root);
    h.frames(2); // the panel draws in edit mode

    ed.play();
    h.frames(90);
    Scene& play = ed.active_scene();
    const Entity root = play.find(id);
    REQUIRE_FALSE(root.is_null());
    auto st = ed.embody_status(root);
    REQUIRE(st.running);
    CHECK((st.strategy == "ankle" || st.strategy == "hip"));
    CHECK(st.margin > 0.0f);
    REQUIRE_FALSE(st.bones.empty());
    REQUIRE(ed.embody_injure(root, 1, 0.5f).ok());
    CHECK(ed.embody_status(root).bones[1].injury == doctest::Approx(0.5f));
    CHECK(ed.embody_status(root).bones[1].strength < 0.75f);
    CHECK_FALSE(ed.embody_injure(root, 9999, 0.5f).ok());
    REQUIRE(ed.embody_heal(root).ok());
    CHECK(ed.embody_status(root).bones[1].injury == doctest::Approx(0.0f));
    CHECK_FALSE(ed.embody_push(root, {0, 0, 0}, 60).ok());
    // A firm shove from behind leaves the ankle strategy (hip, a step or a fall).
    REQUIRE(ed.embody_push(root, {0, 0, 1}, 150).ok());
    bool reacted = false;
    for (int i = 0; i < 60 && !reacted; ++i) {
        h.frames(1);
        const auto now = ed.embody_status(root);
        reacted = now.total_steps >= 1 || now.strategy != "ankle";
    }
    CHECK(reacted);
    REQUIRE(ed.embody_reset(root).ok());
    CHECK(ed.embody_status(root).total_steps == 0);
    ed.stop();
}

TEST_CASE("editor: Navigation panel makes ground walkable, tunes the agent size in undo steps and tests paths (ADR-0570)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Nav", "Nav", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    // A fresh scene: no surface yet, so the panel offers one.
    if (const Entity old = ed.nav_surface(); !old.is_null()) s.destroy(old);
    CHECK(ed.nav_surface().is_null());
    CHECK(editor::nav_agent_presets().size() == 4);
    CHECK(std::string_view(editor::nav_agent_presets()[0].name) == "Human");

    const Entity ground = s.create("Ground Slab");
    s.world().get<Transform>(ground)->position = {100, -0.5f, 100};
    auto& col = s.world().add<physics::ColliderComponent>(ground);
    col.size = {20, 1, 20};
    s.update_transforms();

    const Entity surf = ed.ensure_nav_surface();
    REQUIRE_FALSE(surf.is_null());
    CHECK(ed.nav_surface() == surf);
    CHECK(ed.ensure_nav_surface() == surf); // idempotent
    ed.undo();
    CHECK(ed.nav_surface().is_null());
    ed.redo();
    const Entity surf2 = ed.nav_surface();
    REQUIRE_FALSE(surf2.is_null());

    // Presets and edits are single undo steps, clamped to buildable values.
    const auto large = editor::nav_agent_presets()[2];
    navigation::NavMeshSurfaceComponent v = *s.world().get<navigation::NavMeshSurfaceComponent>(surf2);
    v.agent_radius = large.radius;
    v.agent_height = large.height;
    REQUIRE(ed.set_nav_surface(v, "Navmesh Agent: Large creature"));
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->agent_radius == doctest::Approx(1.0f));
    ed.undo();
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->agent_radius == doctest::Approx(0.4f));
    v.cell_size = 0.0f;
    REQUIRE(ed.set_nav_surface(v, "Navmesh: Detail"));
    CHECK(s.world().get<navigation::NavMeshSurfaceComponent>(surf2)->cell_size >= 0.02f);
    ed.undo();

    // The navmesh builds over the slab; a path across it is found and kept for the overlay.
    REQUIRE(ed.rebuild_navmesh().ok());
    navigation::NavigationSystem* nav = ed.navigation_tools();
    REQUIRE(nav != nullptr);
    CHECK(nav->valid());
    CHECK(nav->stats().polygons > 0);
    const auto& p = ed.test_nav_path({94, 0, 94}, {106, 0, 106});
    CHECK(p.found);
    CHECK_FALSE(p.partial);
    CHECK(p.points.size() >= 2);
    CHECK(p.length >= 16.0f);
    CHECK(ed.nav_path_test().found);

    // A wide agent is flagged; problems are plain sentences.
    const Entity bot = s.create("Bot");
    s.world().add<navigation::NavAgentComponent>(bot).radius = 0.9f;
    bool wide = false;
    for (const auto& msg : ed.nav_problems()) wide |= msg.find("\"Bot\" is wider") != std::string::npos;
    CHECK(wide);

    // The panel draws (with the path overlay) with and without a selection.
    ed.set_show_navmesh(true);
    ed.show_panel(editor::Panel::Navigation);
    ed.select(bot);
    h.frames(2);
    ed.clear_selection();
    h.frames(1);
    ed.clear_nav_path_test();
    CHECK_FALSE(ed.nav_path_test().found);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Navigation)) == "Navigation");
}

TEST_CASE("editor: Navigation panel places NavLinks and NavArea volumes in undo steps and flags links off the navmesh (ADR-1624)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "NavL", "NavL", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    CHECK(editor::nav_link_presets().size() == 5);
    CHECK(std::string_view(editor::nav_link_presets()[1].name) == "Jump");
    CHECK(editor::nav_area_presets().size() == 4);

    // Two slabs with a 3 m gap between them.
    for (const float x : {100.0f, 113.0f}) {
        const Entity g = s.create("Slab");
        w.get<Transform>(g)->position = {x, -0.5f, 100};
        w.add<physics::ColliderComponent>(g).size = {10, 1, 10};
    }
    s.update_transforms();
    REQUIRE(ed.rebuild_navmesh().ok());
    REQUIRE(ed.navigation_tools());
    REQUIRE(ed.navigation_tools()->valid());

    // A jump across the gap: ends snap onto the navmesh, the preset sets tag and arc; undo removes it.
    const Entity link = ed.add_nav_link({104, 0.3f, 100}, {109, 0.3f, 100}, "Jump");
    REQUIRE_FALSE(link.is_null());
    const auto* lc = w.get<navigation::NavLinkComponent>(link);
    REQUIRE(lc);
    CHECK(lc->tag == "jump");
    CHECK(lc->arc_height == doctest::Approx(1.0f));
    CHECK(lc->bidirectional);
    CHECK(w.get<Name>(link)->value == "Nav Link (Jump)");
    auto links = ed.nav_links();
    REQUIRE(links.size() == 1);
    CHECK(links[0].entity == link);
    CHECK(links[0].length == doctest::Approx(5.0f).epsilon(0.05));
    CHECK(links[0].start_on_navmesh);
    CHECK(links[0].end_on_navmesh);
    for (const auto& msg : ed.nav_problems()) CHECK(msg.find("Nav Link (Jump)") == std::string::npos);
    ed.undo();
    CHECK(ed.nav_links().empty());
    ed.redo();
    CHECK(ed.nav_links().size() == 1);

    // A drop is one way; a link that ends in the air is reported as a problem.
    const Entity drop = ed.add_nav_link({102, 0, 102}, {130, 0, 130}, "Drop");
    REQUIRE_FALSE(drop.is_null());
    CHECK_FALSE(w.get<navigation::NavLinkComponent>(drop)->bidirectional);
    bool flagged = false;
    for (const auto& msg : ed.nav_problems()) flagged |= msg.find("\"Nav Link (Drop)\": its end is not on the navmesh") != std::string::npos;
    CHECK(flagged);
    // Unknown preset names fall back to the first; non-finite points are refused.
    const Entity walk = ed.add_nav_link({101, 0, 101}, {103, 0, 101}, "nope");
    REQUIRE_FALSE(walk.is_null());
    CHECK(w.get<navigation::NavLinkComponent>(walk)->tag.empty());
    CHECK(ed.add_nav_link({std::numeric_limits<float>::quiet_NaN(), 0, 0}, {1, 0, 0}).is_null());

    // An area volume, one undo step, with the preset's cost or cut-out.
    const Entity mud = ed.add_nav_area({100, 0, 100}, {4, 2, 4}, "Mud");
    REQUIRE_FALSE(mud.is_null());
    CHECK(w.get<navigation::NavAreaComponent>(mud)->cost == doctest::Approx(3.0f));
    CHECK(w.get<navigation::NavAreaComponent>(mud)->walkable);
    const Entity wall = ed.add_nav_area({98, 0, 98}, {-1, 2, 0}, "Blocked");
    REQUIRE_FALSE(wall.is_null());
    CHECK_FALSE(w.get<navigation::NavAreaComponent>(wall)->walkable);
    CHECK(w.get<navigation::NavAreaComponent>(wall)->size.x == doctest::Approx(1.0f));
    CHECK(w.get<navigation::NavAreaComponent>(wall)->size.z == doctest::Approx(0.1f));
    const Uuid wall_id = s.uuid(wall);
    ed.undo();
    CHECK(s.find(wall_id).is_null());

    // The panel draws its links and areas tables.
    ed.show_panel(editor::Panel::Navigation);
    ed.select(link);
    h.frames(2);
}

TEST_CASE("editor: Physics panel makes objects physical in one undo step and explains what will not behave (ADR-0571)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Phys", "Phys", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    using P = editor::Editor::PhysicsPreset;
    CHECK(std::string_view(editor::Editor::physics_preset_name(P::Prop)) == "Falling prop");
    const auto base = ed.physics_report();

    // A sphere becomes a falling prop with a sphere collider, in one undo step.
    const Entity ball = ed.create_entity(editor::Primitive::Sphere);
    REQUIRE(ed.make_physical(ball, P::Prop));
    REQUIRE(w.get<physics::ColliderComponent>(ball));
    CHECK(w.get<physics::ColliderComponent>(ball)->shape == physics::ColliderComponent::Shape::Sphere);
    REQUIRE(w.get<physics::RigidBodyComponent>(ball));
    CHECK(w.get<physics::RigidBodyComponent>(ball)->type == physics::BodyType::Dynamic);
    CHECK(ed.physics_report().dynamic == base.dynamic + 1);
    ed.undo();
    CHECK_FALSE(w.get<physics::ColliderComponent>(ball));
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(ball));
    ed.redo();
    // Switching presets keeps the collider but changes the body: trigger drops it, platform is kinematic.
    REQUIRE(ed.make_physical(ball, P::Trigger));
    CHECK(w.get<physics::ColliderComponent>(ball)->is_trigger);
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(ball));
    REQUIRE(ed.make_physical(ball, P::Platform));
    CHECK_FALSE(w.get<physics::ColliderComponent>(ball)->is_trigger);
    CHECK(w.get<physics::RigidBodyComponent>(ball)->type == physics::BodyType::Kinematic);
    const Entity floor = ed.create_entity(editor::Primitive::Plane);
    REQUIRE(ed.make_physical(floor, P::Solid));
    CHECK(w.get<physics::ColliderComponent>(floor)->size.y == doctest::Approx(0.02f));
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(floor));

    // Problems name the object: a body without a collider, a stretched sphere, a broken joint.
    const Entity lonely = s.create("Lonely Body");
    w.add<physics::RigidBodyComponent>(lonely);
    const Entity egg = s.create("Egg");
    w.add<physics::ColliderComponent>(egg).shape = physics::ColliderComponent::Shape::Sphere;
    w.get<Transform>(egg)->scale = {1, 2, 1};
    const Entity door = s.create("Door");
    w.add<physics::RigidBodyComponent>(door);
    w.add<physics::ColliderComponent>(door);
    w.add<physics::JointComponent>(door).connected = s.uuid(lonely);
    const auto r = ed.physics_report();
    const auto has = [&](std::string_view needle) {
        return std::any_of(r.problems.begin(), r.problems.end(), [&](const auto& p) { return p.text.find(needle) != std::string::npos; });
    };
    CHECK(has("\"Lonely Body\" has a Rigidbody but no Collider"));
    CHECK(has("\"Egg\" is stretched"));
    CHECK_FALSE(has("\"Door\"'s Joint connects to an object that no longer exists"));
    CHECK(r.joints == base.joints + 1);
    CHECK(std::any_of(r.bodies.begin(), r.bodies.end(), [&](const auto& b) { return b.name == "Door"; }));

    // The panel draws with and without a selection, and during Play with live numbers.
    ed.show_panel(editor::Panel::Physics);
    ed.select(ball);
    h.frames(2);
    ed.clear_selection();
    h.frames(1);
    ed.play();
    h.frames(3);
    ed.stop();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Physics)) == "Physics");
}

TEST_CASE("editor: Physics panel shows mass, centre of mass and inertia and marks the centre (ADR-1507)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Mass", "Mass", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    const Entity crate = ed.create_entity(editor::Primitive::Cube);
    w.get<Transform>(crate)->position = {50, 2, 0};
    s.update_transforms();
    CHECK_FALSE(ed.body_mass_properties(crate)); // no collider yet
    REQUIRE(ed.make_physical(crate, editor::Editor::PhysicsPreset::Prop));
    w.get<physics::RigidBodyComponent>(crate)->mass = 12.0f;
    auto m = ed.body_mass_properties(crate);
    REQUIRE(m);
    CHECK(m->dynamic);
    CHECK(m->mass == doctest::Approx(12.0f).epsilon(0.001));
    CHECK(m->center_of_mass.x == doctest::Approx(50.0f).epsilon(0.001));
    CHECK(m->center_of_mass.y == doctest::Approx(2.0f).epsilon(0.001));
    CHECK(m->inertia.x == doctest::Approx(12.0f * 2.0f / 12.0f).epsilon(0.02)); // unit cube: m (1 + 1) / 12
    // An offset collider moves the centre; moving the object carries it along (no re-measure needed).
    w.get<physics::ColliderComponent>(crate)->offset = {0, 0.25f, 0};
    w.get<Transform>(crate)->position = {60, 3, 0};
    s.update_transforms();
    m = ed.body_mass_properties(crate);
    REQUIRE(m);
    CHECK(m->local_center_of_mass.y == doctest::Approx(0.25f).epsilon(0.001));
    CHECK(m->center_of_mass.x == doctest::Approx(60.0f).epsilon(0.001));
    CHECK(m->center_of_mass.y == doctest::Approx(3.25f).epsilon(0.001));
    // Doubling the scale doubles each side: inertia grows four times at the same mass.
    w.get<Transform>(crate)->scale = {2, 2, 2};
    s.update_transforms();
    m = ed.body_mass_properties(crate);
    REQUIRE(m);
    CHECK(m->inertia.x == doctest::Approx(12.0f * 8.0f / 12.0f).epsilon(0.02));
    CHECK(m->local_center_of_mass.y == doctest::Approx(0.5f).epsilon(0.001)); // the offset scales too
    // Static objects have no mass to show; triggers have no body.
    REQUIRE(ed.make_physical(crate, editor::Editor::PhysicsPreset::Solid));
    m = ed.body_mass_properties(crate);
    REQUIRE(m);
    CHECK_FALSE(m->dynamic);
    REQUIRE(ed.make_physical(crate, editor::Editor::PhysicsPreset::Trigger));
    CHECK_FALSE(ed.body_mass_properties(crate));
    // The panel and the viewport marker draw with a dynamic body selected.
    REQUIRE(ed.make_physical(crate, editor::Editor::PhysicsPreset::Prop));
    ed.select(crate);
    ed.show_panel(editor::Panel::Physics);
    h.frames(3);
}

TEST_CASE("editor: Drop with Physics settles the selection on meshes and terrain as one undo step (ADR-1503)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Drop", "Drop", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    // Far from the starter content: a 20 m slab with no collider (level art), its top at y = 0.
    const Entity slab = ed.create_entity(editor::Primitive::Cube);
    w.get<Transform>(slab)->position = {200, -0.5f, 0};
    w.get<Transform>(slab)->scale = {20, 1, 20};
    // A ball 5 m up, a tilted crate 3 m up and a ball off the edge with nothing below it.
    const Entity ball = ed.create_entity(editor::Primitive::Sphere);
    w.get<Transform>(ball)->position = {200, 5, 0};
    const Entity crate = ed.create_entity(editor::Primitive::Cube);
    w.get<Transform>(crate)->position = {203, 3, 2};
    w.get<Transform>(crate)->rotation = math::Quat::axis_angle({1, 0, 0}, 0.3f);
    const Entity lost = ed.create_entity(editor::Primitive::Sphere);
    w.get<Transform>(lost)->position = {600, 2, 600};
    w.get<Transform>(lost)->scale = {1, 1, 1};
    s.update_transforms();
    h.frames(1);

    ed.select(ball);
    ed.select(crate, true);
    const auto r = ed.drop_with_physics(10.0f);
    CHECK(r.moved == 2);
    CHECK(r.fell_off == 0);
    CHECK(r.seconds <= 10.01f);
    INFO("seconds " << r.seconds << " settled " << r.settled);
    // The ball rests on the slab (radius 0.5) and the crate lies flat on a face (half height 0.5).
    const math::Vec3 bp = w.get<Transform>(ball)->position;
    INFO("ball " << bp.x << " " << bp.y << " " << bp.z);
    CHECK(bp.y == doctest::Approx(0.5f).epsilon(0.05));
    const math::Vec3 cp = w.get<Transform>(crate)->position;
    INFO("crate " << cp.x << " " << cp.y << " " << cp.z);
    CHECK(cp.y == doctest::Approx(0.5f).epsilon(0.05));
    const math::Vec3 up = w.get<Transform>(crate)->rotation.rotate({0, 1, 0});
    const float flat = std::max({std::abs(up.x), std::abs(up.y), std::abs(up.z)});
    CHECK(flat > 0.99f);
    // A ball with nothing below it falls off the world and is left where it was.
    ed.select(lost);
    const auto off = ed.drop_with_physics(10.0f);
    CHECK(off.moved == 0);
    CHECK(off.fell_off == 1);
    // The fallen-off ball stayed, the authored scene gained no physics and scale is untouched.
    CHECK(w.get<Transform>(lost)->position.y == doctest::Approx(2.0f));
    CHECK_FALSE(w.get<physics::ColliderComponent>(slab));
    CHECK_FALSE(w.get<physics::ColliderComponent>(ball));
    CHECK_FALSE(w.get<physics::RigidBodyComponent>(crate));
    CHECK(w.get<Transform>(ball)->scale.x == doctest::Approx(1.0f));
    CHECK(ed.play_state() == editor::PlayState::Editing);

    // One undo puts both back; redo lands them again.
    ed.undo();
    INFO("after undo ball " << w.get<Transform>(ball)->position.y);
    CHECK(w.get<Transform>(ball)->position.y == doctest::Approx(5.0f));
    CHECK(w.get<Transform>(crate)->position.y == doctest::Approx(3.0f));
    ed.redo();
    CHECK(w.get<Transform>(ball)->position.y == doctest::Approx(0.5f).epsilon(0.05));

    // A group (an empty with a mesh child) falls as one body using its children's bounds.
    const Entity group = ed.create_entity(editor::Primitive::Empty);
    w.get<Transform>(group)->position = {195, 4, -5};
    const Entity part = ed.create_entity(editor::Primitive::Cube);
    s.set_parent(part, group);
    w.get<Transform>(part)->position = {0, 1, 0};
    s.update_transforms();
    ed.select(group);
    const auto g = ed.drop_with_physics();
    CHECK(g.moved == 1);
    INFO("group " << w.get<Transform>(group)->position.y);
    // The child's bottom (group y + 0.5) rests on the slab top.
    CHECK(w.get<Transform>(group)->position.y == doctest::Approx(-0.5f).epsilon(0.1));
    CHECK(w.get<Transform>(part)->position.y == doctest::Approx(1.0f));
    h.frames(1);
    ed.show_panel(editor::Panel::Physics);
    h.frames(2);
}

TEST_CASE("editor: Gameplay panel edits game rules, tags and attributes in undo steps and round-trips definitions (ADR-0573)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gp", "Gp", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();

    // Definitions written by the panel parse back to the same attributes.
    for (const auto& p : editor::attribute_presets()) {
        auto a = gameplay::parse_attributes(p.definition);
        REQUIRE(a);
        const std::string text = editor::format_attributes(*a);
        auto b = gameplay::parse_attributes(text);
        REQUIRE(b);
        REQUIRE(a->size() == b->size());
        for (std::size_t i = 0; i < a->size(); ++i) {
            CHECK((*a)[i].name == (*b)[i].name);
            CHECK((*a)[i].base == (*b)[i].base);
            CHECK((*a)[i].max_attribute == (*b)[i].max_attribute);
            CHECK(((*a)[i].min == (*b)[i].min));
        }
    }
    CHECK(editor::format_attributes(*gameplay::parse_attributes("hp = 5 [0..max_hp]; max_hp = 5; x = 1")) == "hp = 5 [0..max_hp]; max_hp = 5; x = 1");

    // Game Rules: one undo step to add, found again afterwards.
    if (const Entity old = ed.game_rules(); !old.is_null()) s.destroy(old);
    CHECK(ed.game_rules().is_null());
    const Entity rules = ed.ensure_game_rules();
    REQUIRE_FALSE(rules.is_null());
    CHECK(ed.ensure_game_rules() == rules);
    ed.undo();
    CHECK(ed.game_rules().is_null());
    ed.redo();
    REQUIRE_FALSE(ed.game_rules().is_null());

    // Tags: invalid and duplicate names are dropped; undo restores.
    const Entity orc = s.create("Orc");
    REQUIRE(ed.set_tags(orc, {"Enemy", "Status.Burning", "bad tag!", "Enemy"}));
    CHECK(w.get<gameplay::TagsComponent>(orc)->tags == "Enemy Status.Burning");
    CHECK(gameplay::has_tag(s, orc, "Status"));
    ed.undo();
    CHECK_FALSE(w.get<gameplay::TagsComponent>(orc));
    ed.redo();
    const auto tags = ed.scene_tags();
    CHECK(std::any_of(tags.begin(), tags.end(), [](const auto& t) { return t.first == "Enemy" && t.second == 1; }));

    // Attributes: a bad definition is refused, a good one is one undo step.
    CHECK_FALSE(ed.set_attributes(orc, "health = lots").ok());
    CHECK_FALSE(w.get<gameplay::AttributeSetComponent>(orc));
    REQUIRE(ed.set_attributes(orc, editor::attribute_presets()[0].definition).ok());
    CHECK(gameplay::attribute(s, orc, "health").value_or(-1) == doctest::Approx(100.0f));
    ed.undo();
    CHECK_FALSE(w.get<gameplay::AttributeSetComponent>(orc));
    ed.redo();

    // The panel draws while editing and during Play with live values.
    ed.show_panel(editor::Panel::Gameplay);
    ed.select(orc);
    h.frames(2);
    ed.play();
    h.frames(2);
    ed.stop();
    ed.clear_selection();
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::Gameplay)) == "Gameplay");
}

TEST_CASE("editor: Gameplay panel edits starting timers, inventory and Simulation LOD in undo steps (ADR-1598)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gs", "Gs", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    const Entity e = s.create("Chest");

    // Timers: unnamed ones are dropped, repeating ones get their period; undo removes them.
    REQUIRE(ed.set_starting_timers(e, std::vector<gameplay::Timer>{{"spawn", 2.0f, 0.0f, true, false}, {"", 1.0f, 0.0f, false, false}}));
    REQUIRE(w.get<gameplay::TimersComponent>(e));
    REQUIRE(w.get<gameplay::TimersComponent>(e)->timers.size() == 1u);
    CHECK(w.get<gameplay::TimersComponent>(e)->timers[0].interval == doctest::Approx(2.0f));
    ed.undo();
    CHECK_FALSE(w.get<gameplay::TimersComponent>(e));
    ed.redo();
    REQUIRE(ed.set_starting_timers(e, std::nullopt));
    CHECK_FALSE(w.get<gameplay::TimersComponent>(e));

    // Inventory: empty and zero stacks are dropped, slots beyond the capacity too.
    gameplay::InventoryComponent inv;
    inv.capacity = 2;
    inv.slots = {{"gold", 10}, {"", 3}, {"key", 0}, {"potion", 2}, {"gem", 1}};
    REQUIRE(ed.set_starting_inventory(e, inv));
    REQUIRE(w.get<gameplay::InventoryComponent>(e));
    CHECK(w.get<gameplay::InventoryComponent>(e)->slots.size() == 2u);
    CHECK(gameplay::item_count(s, e, "potion") == 2u);
    ed.undo();
    CHECK_FALSE(w.get<gameplay::InventoryComponent>(e));
    ed.redo();
    CHECK(gameplay::item_count(s, e, "gold") == 10u);

    // Simulation LOD: added, changed and removed as undo steps.
    REQUIRE(ed.set_simulation_lod(e, -5.0f, true));
    REQUIRE(w.get<gameplay::SimulationLodComponent>(e));
    CHECK(w.get<gameplay::SimulationLodComponent>(e)->always_full);
    REQUIRE(ed.set_simulation_lod(e, std::nullopt));
    CHECK_FALSE(w.get<gameplay::SimulationLodComponent>(e));
    ed.undo();
    CHECK(w.get<gameplay::SimulationLodComponent>(e)->bias == doctest::Approx(-5.0f));

    // The panel draws the sections while editing.
    ed.show_panel(editor::Panel::Gameplay);
    ed.select(e);
    h.frames(2);
}

TEST_CASE("editor: Gameplay panel edits the scene-wide Simulation LOD settings in undo steps (ADR-1623)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sl", "Sl", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.edit_scene();
    auto& w = s.world();
    CHECK(gameplay::simulation_lod_settings_entity(s).is_null());

    // Adding creates a "Simulation LOD" object; undo removes it.
    gameplay::SimulationLodSettingsComponent c;
    c.near_distance = 50;
    c.mid_distance = 20; // below near: stored as 50, the value the runtime uses
    c.distant_interval = 16;
    REQUIRE(ed.set_scene_simulation_lod(c));
    Entity le = gameplay::simulation_lod_settings_entity(s);
    REQUIRE(!le.is_null());
    CHECK(w.get<scene::Name>(le)->value == "Simulation LOD");
    CHECK(w.get<gameplay::SimulationLodSettingsComponent>(le)->mid_distance == doctest::Approx(50));
    CHECK(w.get<gameplay::SimulationLodSettingsComponent>(le)->distant_interval == 16u);
    ed.undo();
    CHECK(gameplay::simulation_lod_settings_entity(s).is_null());
    ed.redo();
    le = gameplay::simulation_lod_settings_entity(s);
    REQUIRE(!le.is_null());

    // Changing is one step; an unchanged value records nothing.
    const std::uint64_t steps = ed.undo_stack().revision();
    c = *w.get<gameplay::SimulationLodSettingsComponent>(le);
    REQUIRE(ed.set_scene_simulation_lod(c));
    CHECK(ed.undo_stack().revision() == steps);
    c.far_distance = 400;
    c.enabled = false;
    REQUIRE(ed.set_scene_simulation_lod(c));
    CHECK(ed.undo_stack().revision() != steps);
    CHECK_FALSE(w.get<gameplay::SimulationLodSettingsComponent>(le)->enabled);
    ed.undo();
    CHECK(w.get<gameplay::SimulationLodSettingsComponent>(le)->enabled);
    CHECK(w.get<gameplay::SimulationLodSettingsComponent>(le)->far_distance == doctest::Approx(200));

    // Removing takes the component off the object; undo brings it back.
    REQUIRE(ed.set_scene_simulation_lod(std::nullopt));
    CHECK(gameplay::simulation_lod_settings_entity(s).is_null());
    ed.undo();
    CHECK(!gameplay::simulation_lod_settings_entity(s).is_null());

    // The panel draws the section while editing and during Play, where the settings drive tiers.
    ed.show_panel(editor::Panel::Gameplay);
    h.frames(2);
    ed.play();
    h.frames(2);
    CHECK(gameplay::simulation_lod_settings(ed.active_scene()).distances[0] == doctest::Approx(50));
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: Version Control panel starts git, summarises scene changes, commits, pulls and discards (ADR-0580)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Vcs", "Vcs", "3d").ok());
    const sfs::path root = h.dir / "Vcs";
    CHECK(sfs::exists(root / ".gitattributes")); // new projects route scenes to the merge driver
    ed.show_panel(editor::Panel::VersionControl);
    h.frames(2);
    REQUIRE(ed.vcs());
    CHECK(ed.vcs()->git_found);
    CHECK_FALSE(ed.vcs()->repository);

    REQUIRE(ed.vcs_start().ok());
    REQUIRE(ed.vcs()->repository);
    const auto git = [&](const sfs::path& dir, std::vector<std::string> args) {
        auto r = project::run_git(dir, args);
        REQUIRE(r);
        INFO(r->output);
        REQUIRE(r->ok());
        return r->output;
    };
    git(root, {"config", "user.name", "Studio Test"});
    git(root, {"config", "user.email", "studio@example.invalid"});
    git(root, {"config", "commit.gpgsign", "false"});
    CHECK(git(root, {"config", "merge.gamut.driver"}).find("merge %O %A %B") != std::string::npos);
    REQUIRE(ed.vcs_refresh().ok());
    CHECK_FALSE(ed.vcs()->files.empty());
    h.frames(2); // draws the file list
    CHECK_FALSE(ed.vcs_commit("  ").ok());
    REQUIRE(ed.vcs_commit("New project").ok());
    CHECK(ed.vcs()->files.empty());
    // Slow frames can start the periodic refresh before the commit; its stale status is dropped
    // rather than putting the committed files back (ADR-1333).
    REQUIRE(ed.vcs_background_refresh_finished(30000));
    CHECK(ed.vcs()->files.empty());

    // The periodic refresh reads the status on a worker thread (ADR-1189).
    REQUIRE(fs::write_text_atomic(root / "notes.txt", "hello\n").ok());
    ed.begin_vcs_background_refresh();
    CHECK(ed.vcs_refreshing());
    REQUIRE(ed.vcs_background_refresh_finished(30000));
    CHECK_FALSE(ed.vcs_refreshing());
    CHECK(std::ranges::any_of(ed.vcs()->files, [](const project::VcsFile& f) { return f.path.ends_with("notes.txt"); }));
    sfs::remove(root / "notes.txt");
    REQUIRE(ed.vcs_refresh().ok());
    CHECK(ed.vcs()->files.empty());

    // An unsaved edit: commit saves first; the diff names the new entity.
    const std::string scene_file = ed.vcs_scene_path();
    REQUIRE_FALSE(scene_file.empty());
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(cube.is_null());
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.vcs_refresh().ok());
    const auto changed = std::ranges::find(ed.vcs()->files, scene_file, &project::VcsFile::path);
    REQUIRE(changed != ed.vcs()->files.end());
    CHECK(changed->change == project::VcsChange::Modified);
    auto diff = ed.vcs_file_diff(scene_file);
    REQUIRE(diff);
    CHECK(diff->added >= 1);
    const auto* cube_label = ed.edit_scene().world().get<scene::Name>(cube);
    const std::string cube_name = cube_label ? cube_label->value : std::string();
    INFO(cube_name);
    CHECK(std::ranges::any_of(diff->changes, [&](const scene::DocumentChange& c) {
        return c.kind == scene::DocumentChangeKind::Added && c.path.find(cube_name) != std::string::npos;
    }));
    h.frames(2);
    REQUIRE(ed.vcs_commit("Add a cube", {scene_file}).ok());

    // Discard puts the scene file back and reopens it.
    const scene::Entity doomed = ed.create_entity(editor::Primitive::Sphere);
    ed.rename(doomed, "DiscardMe");
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.vcs_discard({scene_file}).ok());
    CHECK(ed.edit_scene().find_by_name("DiscardMe").is_null());
    CHECK_FALSE(ed.edit_scene().find_by_name(cube_name).is_null());
    CHECK_FALSE(ed.dirty());

    // Pull from a remote another clone pushed to: the open scene reloads with their entity.
    const sfs::path remote = h.dir / "remote.git";
    sfs::create_directories(remote);
    git(remote, {"init", "--bare", "-q"});
    git(root, {"remote", "add", "origin", remote.string()});
    std::string branch = git(root, {"rev-parse", "--abbrev-ref", "HEAD"});
    while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
    git(root, {"push", "-q", "-u", "origin", branch});
    git(h.dir, {"clone", "-q", remote.string(), "other"});
    const sfs::path other = h.dir / "other";
    git(other, {"config", "user.name", "Other"});
    git(other, {"config", "user.email", "other@example.invalid"});
    git(other, {"config", "commit.gpgsign", "false"});
    {
        scene::Scene s;
        const sfs::path file = other / sfs::path(scene_file);
        REQUIRE(s.load_file(file).ok());
        const scene::Entity e = s.create("FromTeammate");
        (void)e;
        REQUIRE(s.save_file(file).ok());
    }
    git(other, {"commit", "-q", "-am", "Teammate"});
    git(other, {"push", "-q"});
    (void)ed.create_entity(editor::Primitive::Cube); // unsaved: pull is refused
    CHECK_FALSE(ed.begin_vcs_pull().ok());
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    REQUIRE(ed.begin_vcs_pull().ok());
    CHECK(ed.vcs_pulling());
    REQUIRE(ed.vcs_pull_finished(60000));
    INFO(ed.vcs_message());
    CHECK_FALSE(ed.vcs_error());
    CHECK_FALSE(ed.edit_scene().find_by_name("FromTeammate").is_null());
    h.frames(2);
    ed.set_panel_open(editor::Panel::VersionControl, false);
    h.frames(1);
}

TEST_CASE("editor: Version Control pushes, switches and creates branches, shows history and restores a version (ADR-1050)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "VcsBranches", "VcsBranches", "3d").ok());
    const sfs::path root = h.dir / "VcsBranches";
    const auto git = [&](const sfs::path& dir, std::vector<std::string> args) {
        auto r = project::run_git(dir, args);
        REQUIRE(r);
        INFO(r->output);
        REQUIRE(r->ok());
        return r->output;
    };
    ed.show_panel(editor::Panel::VersionControl);
    REQUIRE(ed.vcs_start().ok());
    git(root, {"config", "user.name", "Studio Test"});
    git(root, {"config", "user.email", "studio@example.invalid"});
    git(root, {"config", "commit.gpgsign", "false"});
    REQUIRE(ed.vcs_commit("New project").ok());
    const std::string scene_file = ed.vcs_scene_path();
    REQUIRE_FALSE(scene_file.empty());
    std::string main_branch = git(root, {"rev-parse", "--abbrev-ref", "HEAD"});
    while (!main_branch.empty() && (main_branch.back() == '\n' || main_branch.back() == '\r')) main_branch.pop_back();

    // A new branch keeps the open scene; an entity committed there disappears on the main branch.
    REQUIRE(ed.vcs_create_branch("feature/enemy").ok());
    CHECK(ed.vcs()->branch == "feature/enemy");
    CHECK(ed.vcs_branches().size() == 2);
    const scene::Entity enemy = ed.create_entity(editor::Primitive::Cube);
    ed.rename(enemy, "BranchEnemy");
    CHECK_FALSE(ed.vcs_switch_branch(main_branch).ok()); // unsaved scene edits
    REQUIRE(ed.vcs_commit("Add the enemy").ok());        // saves the scene first
    h.frames(2);                                         // draws the branch combo, push button and history
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    CHECK(ed.vcs()->branch == main_branch);
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    REQUIRE(ed.vcs_switch_branch("feature/enemy").ok());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());

    // History of the scene file, then restore the version before the enemy: the scene reopens.
    auto history = ed.vcs_history(scene_file);
    REQUIRE(history);
    REQUIRE(history->size() == 2);
    CHECK(history->front().subject == "Add the enemy");
    REQUIRE(ed.vcs_restore_version(history->back().hash, scene_file).ok());
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    CHECK_FALSE(ed.dirty());
    auto text_diff = ed.vcs_line_diff(scene_file);
    REQUIRE(text_diff);
    CHECK(text_diff->removed > 0);
    h.frames(2);
    REQUIRE(ed.vcs_discard({scene_file}).ok());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());

    // Push publishes the branch and starts tracking it.
    const sfs::path remote = h.dir / "branches_remote.git";
    sfs::create_directories(remote);
    git(remote, {"init", "--bare", "-q"});
    git(root, {"remote", "add", "origin", remote.string()});
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.begin_vcs_push().ok());
    CHECK(ed.vcs_pushing());
    REQUIRE(ed.vcs_push_finished(60000));
    INFO(ed.vcs_message());
    CHECK_FALSE(ed.vcs_error());
    CHECK(ed.vcs()->upstream == "origin/feature/enemy");
    CHECK(git(remote, {"branch", "--list"}).find("feature/enemy") != std::string::npos);
    h.frames(2);

    // ADR-1100: merge the branch into main (the enemy arrives in the open scene), then delete it.
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    CHECK(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    CHECK_FALSE(ed.vcs_delete_branch(main_branch).ok()); // the current branch
    auto merged = ed.vcs_merge_branch("feature/enemy");
    REQUIRE(merged);
    CHECK(merged->conflicts.empty());
    CHECK_FALSE(ed.vcs_merging());
    CHECK_FALSE(ed.edit_scene().find_by_name("BranchEnemy").is_null());
    REQUIRE(ed.vcs_delete_branch("feature/enemy").ok());
    CHECK(ed.vcs_branches().size() == 1);
    h.frames(2);
    // A conflicting merge stays in progress with its file listed until aborted.
    REQUIRE(ed.vcs_create_branch("feature/rename").ok());
    ed.rename(ed.edit_scene().find_by_name("BranchEnemy"), "RenamedOnBranch");
    REQUIRE(ed.vcs_commit("Rename on the branch").ok());
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    ed.rename(ed.edit_scene().find_by_name("BranchEnemy"), "RenamedOnMain");
    REQUIRE(ed.vcs_commit("Rename on main").ok());
    auto clash = ed.vcs_merge_branch("feature/rename");
    REQUIRE(clash);
    if (!clash->conflicts.empty()) { // the scene merge driver may resolve it by itself
        CHECK(ed.vcs_merging());
        CHECK(ed.vcs_merge_conflicts().size() == clash->conflicts.size());
        h.frames(2); // the merge bar with Abort Merge
        REQUIRE(ed.vcs_abort_merge().ok());
        CHECK_FALSE(ed.vcs_merging());
        CHECK_FALSE(ed.edit_scene().find_by_name("RenamedOnMain").is_null());
        // ADR-1064: merge again and take the branch's version of the scene; it reopens with it.
        auto again = ed.vcs_merge_branch("feature/rename");
        REQUIRE(again);
        REQUIRE_FALSE(again->conflicts.empty());
        const std::string first = again->conflicts.front();
        CHECK_FALSE(ed.vcs_resolve_conflict("no/such/file.vscene", project::VcsResolve::Theirs).ok());
        for (const std::string& f : again->conflicts) REQUIRE(ed.vcs_resolve_conflict(f, project::VcsResolve::Theirs).ok());
        CHECK(ed.vcs_merging());
        CHECK(ed.vcs_merge_conflicts().empty());
        CHECK_FALSE(ed.edit_scene().find_by_name("RenamedOnBranch").is_null());
        h.frames(2); // "every conflict is resolved; commit to finish it"
        REQUIRE(ed.vcs_commit("Merge feature/rename").ok());
        CHECK_FALSE(ed.vcs_merging());
    }
    REQUIRE(ed.vcs_delete_branch("feature/rename", true).ok());

    // ADR-1151: a text conflict resolved block by block in the panel, and blame of the scene.
    const std::string clash_file = "assets/scripts/clash.luau";
    sfs::create_directories(root / "assets/scripts");
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 1\nreturn a\n").ok());
    git(root, {"add", "--", clash_file});
    git(root, {"commit", "-q", "-m", "Add clash"});
    REQUIRE(ed.vcs_refresh().ok());
    REQUIRE(ed.vcs_create_branch("feature/clash").ok());
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 2\nreturn a\n").ok());
    git(root, {"commit", "-q", "-am", "Theirs"});
    REQUIRE(ed.vcs_switch_branch(main_branch).ok());
    REQUIRE(fs::write_text_atomic(root / clash_file, "local a = 3\nreturn a\n").ok());
    git(root, {"commit", "-q", "-am", "Mine"});
    REQUIRE(ed.vcs_refresh().ok());
    auto text_clash = ed.vcs_merge_branch("feature/clash");
    REQUIRE(text_clash);
    REQUIRE(text_clash->conflicts.size() == 1);
    auto blocks = ed.vcs_conflict_blocks(clash_file);
    REQUIRE(blocks);
    REQUIRE(blocks->size() == 1);
    CHECK((*blocks)[0].mine == "local a = 3\n");
    CHECK((*blocks)[0].theirs == "local a = 2\n");
    ed.set_panel_open(editor::Panel::VersionControl, true);
    h.frames(2); // the merge bar lists the file; its blocks are drawn once shown
    auto left = ed.vcs_pick_conflict(clash_file, 0, project::ConflictPick::TheirsThenMine);
    REQUIRE(left);
    CHECK(*left == 0);
    CHECK(*fs::read_text(root / clash_file) == "local a = 2\nlocal a = 3\nreturn a\n");
    CHECK_FALSE(ed.vcs_pick_conflict(clash_file, 0, project::ConflictPick::Mine));
    REQUIRE(ed.vcs_resolve_conflict(clash_file, project::VcsResolve::AsIs).ok());
    REQUIRE(ed.vcs_commit("Merge feature/clash").ok());
    REQUIRE(ed.vcs_delete_branch("feature/clash", true).ok());
    auto blame = ed.vcs_blame(scene_file);
    REQUIRE(blame);
    REQUIRE_FALSE(blame->empty());
    CHECK_FALSE(blame->front().short_hash.empty());
    CHECK_FALSE(ed.vcs_blame("no/such/file.luau"));
    h.frames(2);
    ed.set_panel_open(editor::Panel::VersionControl, false);
    h.frames(1);
}

TEST_CASE("editor: Frame Debugger lists the viewport's render passes and captures a pass's colour target (ADR-0581)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "FrameDebug", "FrameDebug", "3d").ok());
    ed.show_panel(editor::Panel::FrameDebugger);
    h.frames(3);
    const render::CompiledGraphInfo& g = ed.frame_graph();
    REQUIRE_FALSE(g.passes.empty());
    std::size_t alive = 0;
    for (const auto& p : g.passes) alive += p.culled ? 0u : 1u;
    CHECK(alive == g.executed_passes.size());
    CHECK_FALSE(g.captured); // nothing selected: no capture cost

    // The first pass that writes a sampled transient colour texture.
    std::string pass, resource;
    for (const auto& p : g.passes) {
        if (p.culled || !p.raster) continue;
        for (const auto& u : p.uses)
            if (!u.imported && (u.kind == render::GraphResourceUse::Kind::Color || u.kind == render::GraphResourceUse::Kind::Resolve) &&
                u.format != rhi::Format::Invalid) {
                pass = p.name;
                resource = u.name;
                break;
            }
        if (!pass.empty()) break;
    }
    REQUIRE_FALSE(pass.empty());
    INFO(pass << " / " << resource);
    ed.frame_debug_select(pass, resource);
    h.frames(2);
    CHECK(ed.frame_debug_pass() == pass);
    CHECK(ed.frame_debug_captured());
    CHECK(ed.frame_debug_texture());
    CHECK(ed.frame_graph().captured_resource == resource);

    // Freezing keeps the list while rendering continues.
    ed.set_frame_debug_frozen(true);
    const std::size_t frozen_passes = ed.frame_graph().passes.size();
    h.frames(1);
    CHECK(ed.frame_graph().passes.size() == frozen_passes);
    ed.set_frame_debug_frozen(false);

    ed.frame_debug_select({});
    h.frames(2);
    CHECK_FALSE(ed.frame_debug_captured());
    CHECK_FALSE(ed.frame_debug_texture());

    // Closing the panel stops capturing.
    ed.frame_debug_select(pass, resource);
    ed.set_panel_open(editor::Panel::FrameDebugger, false);
    h.frames(2);
    CHECK(ed.frame_debug_pass().empty());
    CHECK_FALSE(ed.frame_graph().captured);
}

TEST_CASE("editor: Frame Debugger lists each pass's draws and steps through them (ADR-1156)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "FrameDraws", "FrameDraws", "3d").ok());
    h.frames(2);
    CHECK(ed.frame_draws().draws.empty()); // closed: nothing recorded
    ed.show_panel(editor::Panel::FrameDebugger);
    h.frames(3);
    const rhi::DrawCapture& cap = ed.frame_draws();
    REQUIRE_FALSE(cap.draws.empty());
    // The pass with the most draws.
    std::map<std::string, std::uint32_t> per_pass;
    for (const auto& d : cap.draws) ++per_pass[d.pass];
    const auto busiest = std::max_element(per_pass.begin(), per_pass.end(),
                                          [](const auto& a, const auto& b) { return a.second < b.second; });
    const std::string pass = busiest->first;
    const std::uint32_t count = busiest->second;
    INFO(pass << " " << count);
    CHECK(ed.frame_pass_draws(pass).size() == count);
    ed.frame_debug_select_draw(0u);
    CHECK_FALSE(ed.frame_debug_draw()); // no pass selected yet
    ed.frame_debug_select(pass);
    ed.frame_debug_step(1);
    REQUIRE(ed.frame_debug_draw());
    CHECK(*ed.frame_debug_draw() == 0);
    ed.frame_debug_step(-5);
    CHECK(*ed.frame_debug_draw() == 0);
    ed.frame_debug_step(1000);
    CHECK(*ed.frame_debug_draw() == count - 1);
    ed.frame_debug_select_draw(0u);
    h.frames(2);
    CHECK(ed.frame_draws().skipped == count - 1);
    ed.frame_debug_select_draw(std::nullopt);
    h.frames(2);
    CHECK(ed.frame_draws().skipped == 0);
    // Changing pass forgets the draw; closing the panel clears the list.
    ed.frame_debug_select_draw(0u);
    ed.frame_debug_select({});
    CHECK_FALSE(ed.frame_debug_draw());
    ed.set_panel_open(editor::Panel::FrameDebugger, false);
    h.frames(2);
    CHECK(ed.frame_draws().draws.empty());
}

TEST_CASE("editor: keyboard shortcuts can be rebound, recorded, conflict-checked and persist (ADR-0582)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Keys", "Keys", "3d").ok());
    h.frames(2);
    auto& io = ImGui::GetIO();
    const auto press = [&](std::initializer_list<ImGuiKey> mods, ImGuiKey key) {
        for (ImGuiKey m : mods) io.AddKeyEvent(m, true);
        io.AddKeyEvent(key, true);
        h.frames(1);
        io.AddKeyEvent(key, false);
        for (ImGuiKey m : mods) io.AddKeyEvent(m, false);
        h.frames(1);
    };
    // Defaults: E switches to the rotate tool.
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Rotate);

    // Rebind Rotate to Shift+E: plain E no longer rotates, Shift+E does.
    ed.set_shortcut(editor::ShortcutAction::GizmoRotate, 0, *editor::parse_chord("Shift+E"));
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Translate);
    press({ImGuiMod_Shift}, ImGuiKey_E);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Rotate);

    // Recording from Preferences: the pressed chord is stored and does not run its command.
    ed.open_preferences();
    h.frames(1);
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoScale, 0);
    CHECK(ed.shortcut_capturing());
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    press({ImGuiMod_Alt}, ImGuiKey_K);
    CHECK_FALSE(ed.shortcut_capturing());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoScale) == "Alt+K");
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Translate);
    press({ImGuiMod_Alt}, ImGuiKey_K);
    CHECK(ed.gizmo_settings().mode == editor::gizmo::Mode::Scale);
    // Escape cancels, Backspace clears.
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoSpace, 1);
    press({}, ImGuiKey_Escape);
    CHECK(ed.shortcuts().bindings(editor::ShortcutAction::GizmoSpace)[1].empty());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoSpace) == "T");
    ed.begin_shortcut_capture(editor::ShortcutAction::GizmoSpace, 0);
    press({}, ImGuiKey_Backspace);
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoSpace).empty());

    // A clash is reported.
    ed.set_shortcut(editor::ShortcutAction::Duplicate, 0, *editor::parse_chord("Ctrl+Z"));
    CHECK(ed.shortcuts().conflicts().size() == 2);
    h.frames(2); // Preferences draws the warning

    // Saved and reloaded by the next Studio session.
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text->find("\"shortcuts\"") != std::string::npos);
    CHECK(text->find("Alt+K") != std::string::npos);
    {
        editor::EditorOptions o;
        o.recent_file = h.dir / "recent.json";
        o.default_project_dir = h.dir;
        auto e2 = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
        REQUIRE(e2);
        CHECK(e2.value()->shortcuts().label(editor::ShortcutAction::GizmoScale) == "Alt+K");
        CHECK(e2.value()->shortcuts().label(editor::ShortcutAction::GizmoRotate) == "Shift+E");
        CHECK(e2.value()->shortcuts().conflicts().size() == 2);
    }

    ed.reset_shortcuts();
    CHECK(ed.shortcuts().conflicts().empty());
    CHECK(ed.shortcuts().label(editor::ShortcutAction::GizmoScale) == "R");
}

TEST_CASE("editor: Play > Play From Here starts with the player at the camera target") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FromHere", "FromHere", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    // Without a player nothing starts.
    Scene& s = ed.edit_scene();
    std::vector<Entity> existing;
    s.world().each<physics::CharacterControllerComponent>([&](Entity e, const auto&) { existing.push_back(e); });
    for (const Entity e : existing) s.world().remove<physics::CharacterControllerComponent>(e);
    s.world().each<scene::Name>([&](Entity, scene::Name& n) {
        if (n.value == "Player") n.value = "Former player";
    });
    CHECK_FALSE(ed.play_from_here());
    CHECK(ed.play_state() == editor::PlayState::Editing);
    // A decoy controller and the player (picked by name).
    const Entity decoy = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Name>(decoy)->value = "Guard";
    s.world().add<physics::CharacterControllerComponent>(decoy);
    const Entity hero = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Name>(hero)->value = "PlayerCharacter";
    s.world().add<physics::CharacterControllerComponent>(hero);
    s.world().get<Transform>(hero)->position = {0, 1, 0};
    s.update_transforms();
    CHECK(ed.find_play_spawn_player(s) == hero);

    ed.camera().target = {6.0f, 2.0f, -4.0f};
    REQUIRE(ed.play_from_here());
    CHECK(ed.play_state() == editor::PlayState::Playing);
    REQUIRE(ed.play_scene());
    Scene& ps = *ed.play_scene();
    const Entity played = ed.find_play_spawn_player(ps);
    REQUIRE_FALSE(played.is_null());
    const math::Vec3 start = ps.world_matrix(played).transform_point({});
    CHECK(start.x == doctest::Approx(6.0f));
    CHECK(start.z == doctest::Approx(-4.0f));
    // The authored scene keeps its position.
    CHECK(s.world().get<Transform>(hero)->position.x == doctest::Approx(0.0f));
    CHECK_FALSE(ed.play_from_here()); // already playing
    h.frames(3);
    ed.stop();
    h.frames(1);
    CHECK(ed.play_state() == editor::PlayState::Editing);
    CHECK(ed.edit_scene().world().get<Transform>(hero)->position.x == doctest::Approx(0.0f));

    // A mesh under the target is ground too (ADR-1204): the player lands on the platform's top.
    const Entity platform = ed.create_entity(editor::Primitive::Cube);
    s.world().get<Transform>(platform)->position = {6.0f, 3.0f, -4.0f};
    s.world().get<Transform>(platform)->scale = {2.0f, 0.2f, 2.0f};
    s.update_transforms();
    ed.camera().target = {6.0f, 2.0f, -4.0f};
    REQUIRE(ed.play_from_here());
    REQUIRE(ed.play_scene());
    const math::Vec3 on_top = ed.play_scene()->world_matrix(ed.find_play_spawn_player(*ed.play_scene())).transform_point({});
    CHECK(on_top.y == doctest::Approx(3.1f).epsilon(0.01));
    ed.stop();
    h.frames(1);
}

TEST_CASE("editor: failing project tests show in Problems until they pass (ADR-1057)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Probed", "Probed", "empty").ok());
    ed.wait_for_project_check();
    CHECK(ed.test_problems().empty());
    auto made = ed.create_test_file("Score");
    REQUIRE(made);
    using project::TestCaseResult;
    using project::TestStatus;
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_ok", .status = TestStatus::Passed});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_bad", .status = TestStatus::Failed,
                                         .message = "expected 5, got 4", .location = *made, .line = 3});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_broken", .status = TestStatus::Error, .message = "no scene"});
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_later", .status = TestStatus::Skipped});
    REQUIRE(ed.test_problems().size() == 2);
    CHECK(ed.test_problems()[0].name == "test_bad");
    CHECK(ed.test_problems()[1].name == "test_broken");
    ed.show_panel(editor::Panel::Problems);
    h.frames(3); // the Problems panel and the status bar count draw the failing tests
    REQUIRE(ed.open_test_result(ed.test_problems()[0]).ok());
    // A passing re-run of one case clears only that case.
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_bad", .status = TestStatus::Passed});
    REQUIRE(ed.test_problems().size() == 1);
    CHECK(ed.test_problems()[0].name == "test_broken");
    ed.record_test_result(TestCaseResult{.file = *made, .name = "test_broken", .status = TestStatus::Failed, .message = "still"});
    REQUIRE(ed.test_problems().size() == 1);
    CHECK(ed.test_problems()[0].message == "still");
    h.frames(2);
    // Another project starts clean.
    REQUIRE(ed.create_project(h.dir / "Other", "Other", "empty").ok());
    CHECK(ed.test_problems().empty());
}

TEST_CASE("editor: Test Runner runs gamut test --json and streams results (ADR-0850)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    auto& ed = *h.ed;
    REQUIRE(ed.create_project(h.dir / "Tested", "Tested", "empty").ok());
    const sfs::path root = h.dir / "Tested";
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::TestRunner)) == "Test Runner");
    CHECK(ed.test_files().empty());

    // New Test File writes an example under tests/, numbered when taken.
    auto made = ed.create_test_file("Player Moves");
    REQUIRE(made);
    CHECK(*made == "tests/Player_Moves.test.luau");
    auto again = ed.create_test_file("Player Moves");
    REQUIRE(again);
    CHECK(*again == "tests/Player_Moves_2.test.luau");
    REQUIRE(ed.test_files().size() == 2);
    CHECK(ed.test_files()[0].kind == project::TestFileKind::Script);

    using Req = editor::Editor::TestRunRequest;
    auto cmd = ed.test_run_command(Req{.filter = "jump", .files = {"tests/a.test.luau", "tests/b.vcapture"}, .stop_on_failure = true,
                                       .cli = "gamut-cli"});
    REQUIRE(cmd);
    const std::vector<std::string> want{"gamut-cli", "test", root.string(), "--json", "--filter", "jump",
                                        "--file", "tests/a.test.luau,tests/b.vcapture", "--stop-on-failure"};
    CHECK(*cmd == want);
    CHECK_FALSE(ed.test_run_command(Req{.files = {"a,b"}}).ok());

#if !defined(_WIN32)
    // A stand-in for `gamut test`: two results, a stray line and a failing exit code.
    const sfs::path fake = h.dir / "fake_gamut.sh";
    {
        project::TestCaseResult pass{.file = "tests/a.test.luau", .name = "test_ok", .status = project::TestStatus::Passed, .frames = 4};
        project::TestCaseResult fail{.file = "tests/a.test.luau", .name = "test_bad", .status = project::TestStatus::Failed,
                                     .message = "expected 5, got 4", .location = "tests/a.test.luau", .line = 9, .frames = 2,
                                     .logs = {"hp 3"}};
        std::ofstream f(fake);
        f << "#!/bin/sh\n";
        f << "echo \"$@\" > \"" << (h.dir / "fake_args.txt").string() << "\"\n";
        f << "echo 'warming up'\n";
        f << "cat <<'EOF'\n" << json::stringify(project::to_json(pass), false) << "\n"
          << json::stringify(project::to_json(fail), false) << "\nEOF\n";
        f << "exit 1\n";
    }
    sfs::permissions(fake, sfs::perms::owner_all);
    REQUIRE(ed.start_tests(Req{.filter = "test_", .cli = fake.string()}).ok());
    CHECK(ed.tests_running());
    CHECK_FALSE(ed.start_tests(Req{.cli = fake.string()}).ok()); // one run at a time
    for (int i = 0; i < 100 && !ed.tests_finished(100); ++i) {}
    REQUIRE_FALSE(ed.tests_running());
    REQUIRE(ed.test_results().size() == 2);
    CHECK(ed.test_results()[0].status == project::TestStatus::Passed);
    const auto& bad = ed.test_results()[1];
    CHECK(bad.status == project::TestStatus::Failed);
    CHECK(bad.location == "tests/a.test.luau");
    CHECK(bad.line == 9);
    CHECK(bad.logs == std::vector<std::string>{"hp 3"});
    CHECK(ed.tests_failed());
    CHECK(ed.tests_status() == "1 passed, 1 failed, 0 skipped, 0 errors");
    REQUIRE(ed.test_output().size() == 1);
    CHECK(ed.test_output()[0] == "warming up");
    {
        std::ifstream in(h.dir / "fake_args.txt");
        std::string args;
        std::getline(in, args);
        CHECK(args == "test " + root.string() + " --json --filter test_");
    }
    CHECK_FALSE(ed.open_test_result(project::TestCaseResult{.file = "tests/x.vcapture", .name = "x.vcapture"}).ok());

    // A program that cannot start reports why; Stop ends a run that never finishes.
    if (ed.start_tests(Req{.cli = (h.dir / "no_such_gamut").string()}).ok()) // posix_spawn may only fail in the child
        for (int i = 0; i < 100 && !ed.tests_finished(100); ++i) {}
    CHECK_FALSE(ed.tests_running());
    CHECK(ed.tests_failed());
    CHECK(ed.test_results().empty());
    {
        std::ofstream f(fake);
        f << "#!/bin/sh\nexec sleep 30\n";
    }
    REQUIRE(ed.start_tests(Req{.cli = fake.string()}).ok());
    ed.show_panel(editor::Panel::TestRunner);
    h.frames(2);
    CHECK(ed.tests_running());
    ed.stop_tests();
    CHECK_FALSE(ed.tests_running());
    CHECK(ed.tests_status().starts_with("Stopped"));
    h.frames(1);
#endif
}

TEST_CASE("wind zones and foliage benders feed the renderer environment (ADR-0976)") {
    gameplay::register_components();
    scene::Scene s;
    const auto add = [&](const char* name, math::Vec3 at) {
        const Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->position = at;
        return e;
    };
    // A directional zone facing -Z (the default forward) adds its wind and sets the gusts.
    auto& dz = s.world().add<gameplay::WindZoneComponent>(add("Wind", {0, 0, 0}));
    dz.main = 4.0f;
    dz.pulse_magnitude = 0.7f;
    dz.pulse_frequency = 0.3f;
    dz.turbulence = 0.5f;
    // Six spherical zones: only the four nearest the camera (by distance to their edge) are active.
    for (int i = 0; i < 6; ++i) {
        auto& z = s.world().add<gameplay::WindZoneComponent>(add("Fan", {static_cast<float>(i) * 50.0f, 0, 0}));
        z.mode = gameplay::WindZoneMode::Spherical;
        z.radius = 5.0f;
        z.main = 2.0f + static_cast<float>(i);
    }
    auto& off = s.world().add<gameplay::WindZoneComponent>(add("Off", {0, 0, 0}));
    off.mode = gameplay::WindZoneMode::Spherical;
    off.enabled = false;
    // Twenty benders in a row; the 16 nearest the camera are sent.
    for (int i = 0; i < 20; ++i) s.world().add<gameplay::FoliageBenderComponent>(add("Feet", {0, 0, static_cast<float>(i)})).radius = 0.5f;
    s.update_transforms();

    render::Environment env;
    env.wind = {1, 0, 0};
    runtime::apply_wind_sources(s, {0, 0, 0}, env);
    CHECK(env.wind.x == doctest::Approx(1.0f));
    CHECK(env.wind.z == doctest::Approx(-4.0f));
    CHECK(env.wind_gust == doctest::Approx(0.7f));
    CHECK(env.wind_gust_frequency == doctest::Approx(0.3f));
    CHECK(env.wind_gust_size == doctest::Approx(20.0f));
    REQUIRE(env.wind_zone_count == 4);
    for (std::uint32_t i = 0; i < 4; ++i) CHECK(env.wind_zones[i].position.x == doctest::Approx(static_cast<float>(i) * 50.0f));
    CHECK(env.wind_zones[1].main == doctest::Approx(3.0f));
    REQUIRE(env.foliage_bender_count == 16);
    for (std::uint32_t i = 0; i < 16; ++i) CHECK(env.foliage_benders[i].position.z < 16.0f);

    // Both are reflected: serialized with the scene and listed in Add Component.
    const auto* schema = scene::find_schema("WindZone");
    REQUIRE(schema);
    CHECK(scene::find_schema("FoliageBender"));

    // No sources: the environment is untouched.
    scene::Scene empty;
    render::Environment still;
    runtime::apply_wind_sources(empty, {}, still);
    CHECK(still.wind_zone_count == 0);
    CHECK(still.foliage_bender_count == 0);
    CHECK(still.wind_gust == 0.0f);
}

TEST_CASE("editor: String Tables > Dialogue Strings assigns ids and fills the default table as one undo step (ADR-1191)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Dlg", "Dlg", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets = ed.project()->root() / "assets";
    std::filesystem::create_directories(assets / "dialogue");
    const std::string screenplay = "Guard: Halt!\nGuard: Who goes there? #id=gate.who\n";
    REQUIRE(fs::write_text_atomic(assets / "dialogue" / "gate.vdlg", screenplay).ok());
    ed.reload_string_tables();
    auto r = ed.update_dialogue_strings();
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r);
    CHECK(r->files == 1);
    CHECK(r->ids_assigned == 1);
    CHECK(r->strings_added >= 2);
    auto tagged = fs::read_text(assets / "dialogue" / "gate.vdlg");
    REQUIRE(tagged);
    CHECK(tagged->find("Halt! #id=gate.start.1") != std::string::npos);
    CHECK(std::ranges::binary_search(ed.string_table_keys(), std::string("gate.who")));
    // A second run changes nothing; undo restores the screenplay and the table together.
    auto again = ed.update_dialogue_strings();
    REQUIRE(again);
    CHECK(again->ids_assigned == 0);
    CHECK(again->strings_added == 0);
    REQUIRE(ed.string_tables_undo());
    CHECK(*fs::read_text(assets / "dialogue" / "gate.vdlg") == screenplay);
    CHECK_FALSE(std::ranges::binary_search(ed.string_table_keys(), std::string("gate.who")));
}

TEST_CASE("editor: renaming a string key updates scripts, scenes, dialogue and the open scene (ADR-1482)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "KeyRefs", "KeyRefs", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto root = ed.project()->root();
    const auto read = [](const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    const auto write = [](const std::filesystem::path& p, std::string_view text) {
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
    };
    std::filesystem::remove_all(root / "assets" / "localization");
    ed.reload_string_tables();
    REQUIRE(ed.add_string_key("menu.start", "Start").ok());

    const std::string script = "local a = loc.text(\"menu.start\")\nprint(\"menu.start\")\nself.entity:set_text_key('menu.start')\n"
                               "local b = loc.text(\"menu.start.more\")\n";
    write(root / "assets" / "scripts" / "hud_keys.luau", script);
    write(root / "scenes" / "menu_keys.vscene",
          "{\n  \"entities\": [\n    {\"components\": {\"UiText\": {\"text\": \"\", \"key\": \"menu.start\"}}},\n"
          "    {\"components\": {\"Name\": {\"value\": \"menu.start\"}}}\n  ]\n}\n");
    write(root / "assets" / "ui" / "button_keys.vprefab", "{\"entities\": [{\"components\": {\"TextRender\": {\"key\": \"menu.start\"}}}]}");
    write(root / "assets" / "ui" / "other.vprefab", "{\"entities\": [{\"components\": {\"TextRender\": {\"key\": \"menu.other\"}}}]}");
    const std::string other_before = read(root / "assets" / "ui" / "other.vprefab");
    write(root / "assets" / "dialogue" / "intro_keys.vdlg", "Guide: Press start. #id=menu.start\n-> END\n"); // ADR-1487

    // The open scene's UiText is edited in memory, as an undo step of its own.
    auto& s = ed.active_scene();
    const auto label = ed.create_entity(editor::Primitive::Empty);
    s.world().add<gameui::UiTextComponent>(label).key = "menu.start";

    REQUIRE(ed.rename_string_key("menu.start", "title.play").ok());
    const std::string renamed = read(root / "assets" / "scripts" / "hud_keys.luau");
    CHECK(renamed.find("loc.text(\"title.play\")") != std::string::npos);
    CHECK(renamed.find("set_text_key('title.play')") != std::string::npos);
    CHECK(renamed.find("print(\"menu.start\")") != std::string::npos);    // not a loc call
    CHECK(renamed.find("loc.text(\"menu.start.more\")") != std::string::npos); // another key
    const std::string scene_text = read(root / "scenes" / "menu_keys.vscene");
    CHECK(scene_text.find("\"key\": \"title.play\"") != std::string::npos);
    CHECK(scene_text.find("\"value\": \"menu.start\"") != std::string::npos); // a Name is not a key
    CHECK(read(root / "assets" / "ui" / "button_keys.vprefab").find("title.play") != std::string::npos);
    CHECK(read(root / "assets" / "ui" / "other.vprefab") == other_before); // untouched, not reformatted
    CHECK(read(root / "assets" / "dialogue" / "intro_keys.vdlg") == "Guide: Press start. #id=title.play\n-> END\n");
    REQUIRE(s.world().get<gameui::UiTextComponent>(label));
    CHECK(s.world().get<gameui::UiTextComponent>(label)->key == "title.play");

    // Undo in the String Tables window restores the tables and the files; Edit > Undo the scene.
    REQUIRE(ed.string_tables_undo());
    CHECK(read(root / "assets" / "scripts" / "hud_keys.luau") == script);
    CHECK(read(root / "scenes" / "menu_keys.vscene").find("\"key\": \"menu.start\"") != std::string::npos);
    ed.undo();
    CHECK(s.world().get<gameui::UiTextComponent>(label)->key == "menu.start");
}
