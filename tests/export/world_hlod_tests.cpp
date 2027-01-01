// SPDX-License-Identifier: Apache-2.0
// HLOD proxies for streamed worlds (runtime::build_world_hlod, ADR-2452): what gets merged,
// what is left out, the files written, and that the streamer and export use them.
#include "doctest.h"
#include "gamut/assets/database.hpp"
#include "gamut/project/project.hpp"
#include "gamut/runtime/world_streaming.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/world/world.hpp"

#include <filesystem>
#include <ostream>

using namespace gamut;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

scene::Entity prop(scene::Scene& s, std::string_view name, std::string_view primitive, math::Vec3 pos, math::Vec3 scale,
                   math::Color colour) {
    const scene::Entity e = s.create(name);
    auto* t = s.world().get<scene::Transform>(e);
    t->position = pos;
    t->scale = scale;
    auto& mr = s.world().add<scene::MeshRendererComponent>(e);
    mr.primitive = std::string(primitive);
    mr.base_color = colour;
    return e;
}

// A project with a two-cell world: a town cell (two red houses, a blue dome, a pebble and a
// hidden crate) and an empty field.
struct TownWorld {
    TempDir dir{"gamut_hlod"};
    world::WorldDesc desc;
    TownWorld() {
        std::filesystem::create_directories(dir.path / "worlds" / "town");
        scene::Scene town;
        prop(town, "House A", "cube", {10, 2, 10}, {6, 4, 6}, {0.8f, 0.1f, 0.1f, 1});
        prop(town, "House B", "cube", {30, 3, 12}, {8, 6, 5}, {0.8f, 0.1f, 0.1f, 1});
        prop(town, "Dome", "sphere", {20, 4, 40}, {10, 10, 10}, {0.1f, 0.2f, 0.9f, 1});
        prop(town, "Pebble", "cube", {5, 0, 5}, {0.1f, 0.1f, 0.1f}, {1, 1, 1, 1});
        const scene::Entity hidden = prop(town, "Hidden", "cube", {40, 1, 40}, {2, 2, 2}, {0, 1, 0, 1});
        town.world().get<scene::MeshRendererComponent>(hidden)->visible = false;
        REQUIRE(town.save_file(dir.path / "worlds/town/town.vscene").ok());
        scene::Scene field;
        field.create("Marker");
        REQUIRE(field.save_file(dir.path / "worlds/town/field.vscene").ok());
        world::CellDesc a;
        a.id = Uuid::generate();
        a.name = "town";
        a.scene = "worlds/town/town.vscene";
        a.bounds.min = {0, -1, 0};
        a.bounds.max = {64, 20, 64};
        world::CellDesc b = a;
        b.id = Uuid::generate();
        b.name = "field";
        b.scene = "worlds/town/field.vscene";
        b.bounds.min = {64, -1, 0};
        b.bounds.max = {128, 20, 64};
        desc.cells = {a, b};
        desc.load_radius = 40;
        REQUIRE(world::save_world_file(desc, dir.path / "worlds/town.vworld").ok());
    }
};

} // namespace

TEST_CASE("HLOD: a cell's static meshes become one simplified proxy per colour") {
    project::register_components();
    TownWorld w;
    auto db = assets::AssetDatabase::open(w.dir.path);
    REQUIRE(db.ok());
    runtime::HlodSettings hs;
    hs.max_triangles = 200; // the dome alone has ~1000 triangles
    auto rep = runtime::build_world_hlod(**db, "worlds/town.vworld", hs);
    REQUIRE_MESSAGE(rep.ok(), rep.error().message);
    REQUIRE(rep->cells.size() == 2);
    CHECK(rep->proxies == 1);
    const runtime::CellHlodReport& town = rep->cells[0];
    CHECK(town.objects == 3);     // two houses and the dome
    CHECK(town.skipped == 1);     // the pebble (hidden renderers are not gathered at all)
    CHECK(town.meshes == 2);      // red and blue
    CHECK(town.triangles_out < town.triangles_in);
    CHECK(town.triangles_out <= 200 + 24);
    CHECK(town.model == "assets/hlod/town/town.gltf");
    CHECK(town.scene == "worlds/town_hlod/town.vscene");
    CHECK(rep->cells[1].model.empty()); // the field has no geometry: no proxy
    CHECK(std::filesystem::exists(w.dir.path / town.model));

    // The descriptor names the proxy for the town only.
    auto back = world::load_world_file(w.dir.path / "worlds/town.vworld");
    REQUIRE(back.ok());
    CHECK(back->cells[0].hlod == town.scene);
    CHECK(back->cells[1].hlod.empty());

    // The proxy scene draws the imported model, shadowless, in world space.
    scene::Scene proxy;
    REQUIRE(proxy.load_file(w.dir.path / town.scene).ok());
    const assets::AssetRecord* rec = (*db)->find_path("hlod/town/town.gltf");
    REQUIRE(rec);
    const Uuid model_id = rec->uuid; // records move when the database refreshes
    std::uint32_t renderers = 0;
    proxy.world().each<scene::MeshRendererComponent>([&](const scene::MeshRendererComponent& mr) {
        CHECK(mr.mesh_asset == model_id);
        CHECK_FALSE(mr.cast_shadows);
        ++renderers;
    });
    CHECK(renderers == 2);
    auto model = (*db)->load_model(model_id);
    REQUIRE(model.ok());
    REQUIRE(model->meshes.size() == 2);
    math::Aabb all;
    for (const assets::ModelMesh& m : model->meshes) {
        const math::Aabb b = m.data.bounds();
        all.expand(b.min);
        all.expand(b.max);
    }
    // Houses span x 7..34, the dome reaches z 45: the proxy covers them where they stand.
    CHECK(all.min.x == doctest::Approx(7.0f).epsilon(0.05));
    CHECK(all.max.x == doctest::Approx(34.0f).epsilon(0.05));
    CHECK(all.max.z == doctest::Approx(45.0f).epsilon(0.05));
    bool red = false, blue = false;
    for (const assets::ModelMaterial& m : model->materials) {
        red |= m.base_color.r > 0.7f && m.base_color.b < 0.2f;
        blue |= m.base_color.b > 0.8f && m.base_color.r < 0.2f;
    }
    CHECK(red);
    CHECK(blue);

    // Rebuilding keeps the model's asset id and the proxy entities' uuids.
    std::vector<Uuid> first;
    proxy.world().each<scene::MeshRendererComponent>([&](scene::Entity e, const scene::MeshRendererComponent&) { first.push_back(proxy.uuid(e)); });
    auto again = runtime::build_world_hlod(**db, "worlds/town.vworld", hs);
    REQUIRE(again.ok());
    REQUIRE((*db)->find_path("hlod/town/town.gltf"));
    CHECK((*db)->find_path("hlod/town/town.gltf")->uuid == model_id);
    scene::Scene proxy2;
    REQUIRE(proxy2.load_file(w.dir.path / town.scene).ok());
    std::vector<Uuid> second;
    proxy2.world().each<scene::MeshRendererComponent>([&](scene::Entity e, const scene::MeshRendererComponent&) { second.push_back(proxy2.uuid(e)); });
    CHECK(first == second);

    // The streamer shows it while the town is out of load range.
    world::WorldStreamer st(*back, w.dir.path);
    scene::Scene live;
    st.update(live, std::vector<world::StreamingSource>{{{150, 0, 32}, 1.0f}});
    CHECK(st.hlod_shown(back->cells[0].id));
    CHECK(st.state(back->cells[0].id) != world::CellState::Active);
    std::uint32_t live_renderers = 0;
    live.world().each<scene::MeshRendererComponent, world::HlodProxy>(
        [&](const scene::MeshRendererComponent&, const world::HlodProxy&) { ++live_renderers; });
    CHECK(live_renderers == 2);
}

TEST_CASE("HLOD: output folders must stay inside the project") {
    project::register_components();
    TownWorld w;
    auto db = assets::AssetDatabase::open(w.dir.path);
    REQUIRE(db.ok());
    runtime::HlodSettings hs;
    hs.scene_dir = "../elsewhere";
    CHECK_FALSE(runtime::build_world_hlod(**db, "worlds/town.vworld", hs).ok());
    CHECK_FALSE(runtime::build_world_hlod(**db, "worlds/missing.vworld").ok());
}
