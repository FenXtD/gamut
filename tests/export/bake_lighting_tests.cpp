// SPDX-License-Identifier: Apache-2.0
// Project lighting bakes (gamut/player/bake_lighting.hpp, ADR-0134): what counts as static for
// lighting, and 3D templates that ship baked.
#include "doctest.h"
#include "gamut/assets/database.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/player/bake_lighting.hpp"
#include "gamut/project/project.hpp"
#include "gamut/render/lightmap.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/script.hpp"

#include <cmath>
#include <filesystem>
#include <limits>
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

scene::MeshRendererComponent* renderer(scene::Scene& s, std::string_view name) {
    const scene::Entity e = s.find_by_name(name);
    return e.is_null() ? nullptr : s.world().get<scene::MeshRendererComponent>(e);
}

} // namespace

TEST_CASE("bake lighting: only meshes nothing can move are static for lighting") {
    project::register_components();
    scene::Scene s;
    auto make = [&](std::string_view name) {
        const scene::Entity e = s.create(name);
        s.world().add<scene::MeshRendererComponent>(e).primitive = "cube";
        return e;
    };
    const scene::Entity wall = make("Wall");
    s.world().add<physics::RigidBodyComponent>(wall).type = physics::BodyType::Static;
    const scene::Entity crate = make("Crate");
    s.world().add<physics::RigidBodyComponent>(crate).type = physics::BodyType::Dynamic;
    const scene::Entity door = make("Door");
    s.world().add<physics::RigidBodyComponent>(door).type = physics::BodyType::Kinematic;
    const scene::Entity gem = make("Gem");
    s.world().add<gameplay::RotatorComponent>(gem);
    const scene::Entity bob = make("Bob");
    s.world().add<gameplay::OscillatorComponent>(bob);
    const scene::Entity turret = s.create("Turret");
    s.world().add<script::ScriptComponent>(turret);
    const scene::Entity head = make("Head");
    REQUIRE(s.set_parent(head, turret));
    const scene::Entity hidden = make("Hidden");
    s.world().get<scene::MeshRendererComponent>(hidden)->visible = false;

    CHECK(player::is_static_for_lighting(s, wall));
    CHECK_FALSE(player::is_static_for_lighting(s, crate));
    CHECK_FALSE(player::is_static_for_lighting(s, door));
    CHECK_FALSE(player::is_static_for_lighting(s, gem));
    CHECK_FALSE(player::is_static_for_lighting(s, bob));
    CHECK_FALSE(player::is_static_for_lighting(s, head)); // its scripted parent moves it
    CHECK(player::mark_static_lighting(s) == 1);
    CHECK(renderer(s, "Wall")->lightmapped);
    for (const char* n : {"Crate", "Door", "Gem", "Bob", "Head", "Hidden"}) CHECK_FALSE(renderer(s, n)->lightmapped);
    CHECK(player::mark_static_lighting(s) == 0); // already marked
}

TEST_CASE("bake lighting: 3D templates mark their scenery static and bake it on creation") {
    project::register_components();
    TempDir tmp("gamut_template_bake");
    jobs::JobSystem workers(0); // as gamut new and Studio do (ADR-1484); one thread took minutes
    for (const char* id : {"3d", "nocode3d", "multiplayer"}) {
        CAPTURE(id);
        // Every Static Lighting renderer in a template really is static.
        scene::Scene s;
        REQUIRE(project::build_template_scene(id, s).ok());
        std::uint32_t lightmapped = 0;
        std::vector<scene::Entity> marked;
        s.world().each<scene::MeshRendererComponent>([&](ecs::Entity e, scene::MeshRendererComponent& mr) {
            if (mr.lightmapped) marked.push_back(e);
        });
        for (scene::Entity e : marked) {
            CHECK(player::is_static_for_lighting(s, e));
            ++lightmapped;
        }
        CHECK(lightmapped >= 3);

        auto p = project::Project::create(tmp.path / id, "Baked", id);
        REQUIRE(p.ok());
        auto baked = player::bake_template_lighting(*p, &workers);
        REQUIRE_MESSAGE(baked.ok(), (baked.ok() ? "" : baked.error().message));
        CHECK(*baked);
        auto bytes = fs::read_binary(p->root() / "scenes" / "main.vlightmap");
        REQUIRE(bytes.ok());
        auto file = render::decode_lightmap_file(*bytes);
        REQUIRE(file.ok());
        CHECK(file->entries.size() == lightmapped);
        CHECK_FALSE(file->probes.empty());
        scene::Scene saved;
        REQUIRE(saved.load_file(p->root() / "scenes" / "main.vscene").ok());
        std::string ref;
        saved.world().each<gameplay::EnvironmentComponent>([&](gameplay::EnvironmentComponent& env) { ref = env.lightmap; });
        CHECK(ref == "scenes/main.vlightmap");
    }
    // Templates without Static Lighting renderers are left alone.
    auto flat = project::Project::create(tmp.path / "flat", "Flat", "2d");
    REQUIRE(flat.ok());
    auto baked = player::bake_template_lighting(*flat);
    REQUIRE(baked.ok());
    CHECK_FALSE(*baked);
    CHECK_FALSE(std::filesystem::exists(flat->root() / "scenes" / "main.vlightmap"));
}

TEST_CASE("path trace project: renders a template scene from its camera with real materials (ADR-2423)") {
    project::register_components();
    TempDir tmp("gamut_pathtrace");
    auto p = project::Project::create(tmp.path / "pt", "Traced", "3d");
    REQUIRE(p.ok());

    // The gather keeps every visible renderer and turns metallic-roughness into F0.
    scene::Scene s;
    const scene::Entity metal = s.create("Metal");
    auto& mm = s.world().add<scene::MeshRendererComponent>(metal);
    mm.primitive = "sphere";
    mm.base_color = {0.9f, 0.5f, 0.2f, 1};
    mm.metallic = 1.0f;
    mm.roughness = 0.25f;
    const scene::Entity matte = s.create("Matte");
    auto& pm = s.world().add<scene::MeshRendererComponent>(matte);
    pm.primitive = "cube";
    pm.base_color = {0.5f, 0.5f, 0.5f, 1};
    pm.roughness = std::numeric_limits<float>::quiet_NaN();
    s.update_transforms();
    auto prepared = runtime::prepare_scene_path_trace(s, nullptr);
    REQUIRE(prepared.ok());
    REQUIRE(prepared->items.size() == 2);
    for (const auto& it : prepared->items) {
        if (it.entity == s.uuid(metal)) {
            CHECK(it.albedo.x == doctest::Approx(0.0f));
            CHECK(it.specular.x == doctest::Approx(0.9f));
            CHECK(it.specular.z == doctest::Approx(0.2f));
            CHECK(it.roughness == doctest::Approx(0.25f));
        } else {
            CHECK(it.albedo.x == doctest::Approx(0.5f));
            CHECK(it.specular.x == doctest::Approx(0.04f));
            CHECK(it.roughness == doctest::Approx(0.5f)); // NaN falls back
        }
    }
    CHECK_FALSE(runtime::prepare_scene_lightmap(s, nullptr).ok()); // the bake still needs receivers
    CHECK_FALSE(runtime::scene_path_trace_camera(s).has_value());
    const render::LightmapScene ls = runtime::prepared_lightmap_scene(*prepared);
    CHECK(ls.instances.size() == 2);
    CHECK(ls.instances[0].mesh == &prepared->items[0].mesh);

    jobs::JobSystem workers(2);
    player::PathTraceProjectOptions o;
    o.settings.width = 32;
    o.settings.height = 18;
    o.settings.samples = 2;
    o.settings.bounces = 1;
    o.jobs = &workers;
    auto r = player::path_trace_project(*p, o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->used_scene_camera);
    CHECK(r->exposure == doctest::Approx(0.6f)); // the 3D template's Environment
    CHECK(r->meshes >= 3);
    CHECK(r->lights >= 1);
    CHECK(r->stats.triangles > 0);
    REQUIRE(r->image.width == 32);
    double sum = 0;
    for (float v : r->image.pixels) {
        REQUIRE(std::isfinite(v));
        sum += v;
    }
    CHECK(sum > 32 * 18 * 0.5); // lit, not black (alpha alone is 576)
    CHECK_FALSE(r->denoised);

    // Denoised (ADR-2433): same size, finite, and smoother than the 2 spp original.
    o.denoise = true;
    auto d = player::path_trace_project(*p, o);
    REQUIRE(d.ok());
    CHECK(d->denoised);
    REQUIRE(d->image.pixels.size() == r->image.pixels.size());
    auto roughness = [](const render::ImageF& im) {
        double t = 0;
        for (std::uint32_t y = 0; y < im.height; ++y)
            for (std::uint32_t x = 1; x < im.width; ++x) t += std::fabs(im.at(x, y).y - im.at(x - 1, y).y);
        return t;
    };
    for (float v : d->image.pixels) REQUIRE(std::isfinite(v));
    CHECK(roughness(d->image) < roughness(r->image));
    o.denoise = false;

    o.scene = "scenes/missing.vscene";
    CHECK_FALSE(player::path_trace_project(*p, o).ok());
}

TEST_CASE("path trace project: alpha-blended materials trace as glass (ADR-2442)") {
    project::register_components();
    TempDir tmp("gamut_pathtrace_glass");
    const fs::Path root = tmp.path / "proj";
    std::filesystem::create_directories(root / "assets");
    auto opened = assets::AssetDatabase::open(root);
    REQUIRE(opened.ok());
    auto db = std::move(opened).value();
    assets::MaterialAsset glass;
    glass.base_color = {0.9f, 1.0f, 0.95f, 0.2f};
    glass.metallic = 0.0f;
    glass.blend = assets::MaterialBlendMode::Alpha;
    REQUIRE(assets::save_material_file(root / "assets" / "glass.vmat", glass).ok());
    assets::MaterialAsset additive = glass;
    additive.blend = assets::MaterialBlendMode::Additive;
    REQUIRE(assets::save_material_file(root / "assets" / "glow.vmat", additive).ok());
    (void)db->refresh();
    const Uuid glass_id = db->find_path("glass.vmat")->uuid;
    const Uuid glow_id = db->find_path("glow.vmat")->uuid;

    scene::Scene s;
    const scene::Entity pane = s.create("Pane");
    auto& a = s.world().add<scene::MeshRendererComponent>(pane);
    a.primitive = "cube";
    a.material_asset = glass_id;
    a.base_color = {1, 1, 1, 0.5f}; // the renderer's tint multiplies alpha too
    const scene::Entity glow = s.create("Glow");
    auto& b = s.world().add<scene::MeshRendererComponent>(glow);
    b.primitive = "sphere";
    b.material_asset = glow_id;
    const scene::Entity solid = s.create("Solid");
    s.world().add<scene::MeshRendererComponent>(solid).primitive = "plane";
    s.update_transforms();
    auto prepared = runtime::prepare_scene_path_trace(s, db.get());
    REQUIRE(prepared.ok());
    REQUIRE(prepared->items.size() == 3);
    const render::LightmapScene ls = runtime::prepared_lightmap_scene(*prepared);
    for (std::size_t i = 0; i < prepared->items.size(); ++i) {
        const auto& it = prepared->items[i];
        if (it.entity == s.uuid(pane)) {
            CHECK(it.transmission == doctest::Approx(0.9f)); // 1 - 0.2 x 0.5
            CHECK(it.albedo.y == doctest::Approx(1.0f));
        } else {
            CHECK(it.transmission == 0.0f); // additive and opaque stay surfaces
        }
        CHECK(ls.instances[i].transmission == it.transmission);
    }
}

TEST_CASE("scene lightmap: .vmat albedo textures are sampled per texel with the material tiling (ADR-2602)") {
    project::register_components();
    TempDir tmp("gamut_lightmap_vmat_texture");
    const fs::Path root = tmp.path / "proj";
    std::filesystem::create_directories(root / "assets");
    // A 2 x 1 texture: red on the left, green on the right.
    render::Image img;
    img.width = 2;
    img.height = 1;
    img.pixels = {255, 0, 0, 255, 0, 255, 0, 255};
    REQUIRE(render::save_png(root / "assets" / "split.png", img).ok());
    auto opened = assets::AssetDatabase::open(root);
    REQUIRE(opened.ok());
    auto db = std::move(opened).value();
    (void)db->refresh();
    const Uuid tex_id = db->find_path("split.png")->uuid;
    assets::MaterialAsset tiled;
    tiled.base_color_texture = tex_id;
    tiled.uv_scale = {2, 1};
    tiled.uv_offset = {0.25f, 0};
    REQUIRE(assets::save_material_file(root / "assets" / "tiled.vmat", tiled).ok());
    assets::MaterialAsset projected = tiled;
    projected.triplanar = true;
    REQUIRE(assets::save_material_file(root / "assets" / "projected.vmat", projected).ok());
    (void)db->refresh();
    const Uuid tiled_id = db->find_path("tiled.vmat")->uuid;
    const Uuid projected_id = db->find_path("projected.vmat")->uuid;

    scene::Scene s;
    const auto add = [&](const char* name, Uuid material) {
        const scene::Entity e = s.create(name);
        auto& mr = s.world().add<scene::MeshRendererComponent>(e);
        mr.primitive = "plane";
        mr.material_asset = material;
        mr.lightmapped = true;
        return s.uuid(e);
    };
    const Uuid a = add("A", tiled_id);
    const Uuid b = add("B", tiled_id);
    const Uuid c = add("C", projected_id);
    s.update_transforms();
    auto prepared = runtime::prepare_scene_lightmap(s, db.get());
    REQUIRE(prepared.ok());
    REQUIRE(prepared->items.size() == 3);
    const render::Image* shared = nullptr;
    for (const auto& it : prepared->items) {
        if (it.entity == a || it.entity == b) {
            REQUIRE(it.albedo_texture);
            CHECK(it.albedo_texture->width == 2);
            if (!shared) shared = it.albedo_texture.get();
            CHECK(it.albedo_texture.get() == shared); // one copy per texture
            float lo = 1e9f, hi = -1e9f;
            for (const auto& v : it.mesh.vertices) {
                lo = std::min(lo, v.uv.x);
                hi = std::max(hi, v.uv.x);
            }
            CHECK(lo == doctest::Approx(0.25f)); // plane uvs 0..1 times 2 plus 0.25
            CHECK(hi == doctest::Approx(2.25f));
            CHECK(it.albedo.x == doctest::Approx(it.albedo.y)); // the colour is in the texture now
        } else {
            REQUIRE(it.entity == c);
            CHECK_FALSE(it.albedo_texture); // triplanar: mean colour, half red and half green
            CHECK(it.albedo.x > 0.3f);
            CHECK(it.albedo.y > 0.3f);
            CHECK(it.albedo.z < 0.05f);
        }
    }
    // The bake scene hands the image to the tracer, and the fingerprint still ignores the tiling.
    const render::LightmapScene ls = runtime::prepared_lightmap_scene(*prepared);
    for (std::size_t i = 0; i < ls.instances.size(); ++i)
        CHECK(ls.instances[i].albedo_texture == prepared->items[i].albedo_texture.get());
    auto plain = runtime::static_mesh_data(s, s.find_by_name("A"), db.get());
    REQUIRE(plain.ok());
    CHECK(runtime::scene_lightmap_fingerprint(*plain, prepared->items[0].model) ==
          runtime::scene_lightmap_fingerprint(prepared->items[0].mesh, prepared->items[0].model));
}

TEST_CASE("scene lightmap: the physical sky is baked, following the sun (ADR-2603)") {
    project::register_components();
    const auto prepare = [](float sun_elevation_degrees, bool tint) {
        scene::Scene s;
        const scene::Entity floor = s.create("Floor");
        auto& mr = s.world().add<scene::MeshRendererComponent>(floor);
        mr.primitive = "plane";
        mr.lightmapped = true;
        const scene::Entity env_e = s.create("Environment");
        auto& env = s.world().add<gameplay::EnvironmentComponent>(env_e);
        env.physical_sky = true;
        env.atmosphere_tints_sun = tint;
        const scene::Entity sun_e = s.create("Sun");
        auto& sun = s.world().add<scene::LightComponent>(sun_e);
        sun.type = scene::LightComponent::Type::Directional;
        sun.color = {1, 1, 1, 1};
        sun.intensity = 3.0f;
        // The light travels along its -Z; pitch it down by the elevation.
        s.world().get<scene::Transform>(sun_e)->rotation =
            math::Quat::axis_angle({1, 0, 0}, -math::radians(sun_elevation_degrees));
        s.update_transforms();
        auto p = runtime::prepare_scene_lightmap(s, nullptr);
        REQUIRE(p.ok());
        return std::move(p).value();
    };
    const auto noon = prepare(60.0f, true);
    for (const auto& w : noon.warnings) CHECK(w.find("physical sky") == std::string::npos);
    REQUIRE(noon.sky.radiance);
    const math::Vec3 zenith = noon.sky.radiance({0, 1, 0});
    CHECK(zenith.z > zenith.x); // a blue sky overhead
    CHECK(zenith.z > 0.0f);
    REQUIRE(noon.lights.size() == 1);

    // At sunset the sky and the sun redden; without tinting the sun keeps its colour.
    const auto dusk = prepare(3.0f, true);
    REQUIRE(dusk.lights.size() == 1);
    const math::Vec3 d = dusk.lights[0].radiance;
    CHECK(d.x > d.z);
    CHECK(d.x < 3.0f);
    const math::Vec3 n = noon.lights[0].radiance;
    CHECK(n.z / n.x > d.z / d.x);
    const auto plain = prepare(3.0f, false);
    CHECK(plain.lights[0].radiance.x == doctest::Approx(3.0f));
    CHECK(plain.lights[0].radiance.z == doctest::Approx(3.0f));
    // Deterministic: the same scene gives the same sky.
    CHECK(prepare(60.0f, true).sky.radiance({0.3f, 0.5f, 0.2f}).y == doctest::Approx(noon.sky.radiance({0.3f, 0.5f, 0.2f}).y));
}
