// SPDX-License-Identifier: Apache-2.0
// MIMIC through the engine renderer (M10): a dressed, textured MIMIC character is written by
// write_glb(), imported through the asset database like any project model, and drawn by the
// scene renderer (skinned draws, subsurface skin, clearcoat eyes) at a face close-up and a full
// body view. The frames are saved under test_output (mimic_face.png, mimic_body.png) with a hash
// and the render time, so review renders and the Kaggle T4 run use exactly the shipping path.
#include "gpu_fixture.hpp"
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/instantiate.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/runtime/scene_rendering.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

using namespace gamut;
using gamut::test::gpu;

namespace {

std::uint64_t fnv1a(const std::vector<std::uint8_t>& px) {
    std::uint64_t h = 1469598103934665603ull;
    for (const std::uint8_t b : px)
        h = (h ^ b) * 1099511628211ull;
    return h;
}

std::uint32_t env_size(const char* name, std::uint32_t fallback) {
    if (const char* v = std::getenv(name); v && *v) {
        const long n = std::strtol(v, nullptr, 10);
        if (n >= 64 && n <= 4096) return std::uint32_t(n);
    }
    return fallback;
}

} // namespace

TEST_CASE("gpu mimic: a textured MIMIC character renders through the engine pipeline") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();

    // GAMUT_MIMIC_RENDER_SIZE / GAMUT_MIMIC_TEXTURE_SIZE raise the resolution for review runs.
    const std::uint32_t W = env_size("GAMUT_MIMIC_RENDER_SIZE", 384), H = W;
    anatomy::mimic::Look look;
    look.texture_size = env_size("GAMUT_MIMIC_TEXTURE_SIZE", 512);
    look.skin.tone = 0.35f;
    look.skin.stubble = 0.4f;
    look.hair_style = anatomy::mimic::HairStyle::Crop;
    const auto t0 = std::chrono::steady_clock::now();
    const anatomy::Body body = anatomy::mimic::generate(anatomy::mimic::Design{}, look, true);
    const auto glb = anatomy::write_glb(body, "Mimic", {}, {look.flat_color[0], look.flat_color[1], look.flat_color[2]},
                                        true, "apose");
    const double gen_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(glb.size() > 1000);

    const fs::Path project =
        std::filesystem::temp_directory_path() / ("gamut_mimic_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(project / "assets" / "models");
    {
        std::ofstream f(project / "assets" / "models" / "mimic.glb", std::ios::binary);
        f.write(reinterpret_cast<const char*>(glb.data()), std::streamsize(glb.size()));
    }
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    const assets::AssetRecord* rec = (*db)->find_path("models/mimic.glb");
    REQUIRE(rec);
    auto model = (*db)->load_model(rec->uuid);
    REQUIRE(model.ok());

    runtime::GpuAssetCache cache(ctx, db->get());
    auto sr = render::SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
    // TAA on, as games ship: lashes, brows and hair cards are sub-pixel and alias without it.
    rs.taa = true;
    rs.auto_exposure = false;
    sr.value()->set_settings(rs);

    scene::Scene s;
    (void)assets::instantiate_model(s, rec->uuid, *model, "Mimic");
    // A portrait set-up: a warm key from the front-left and above with shadows, a cool, dim fill
    // from the other side (local -Z is the light direction).
    const auto light = [&](const char* name, float yaw, float pitch, math::Color color, float intensity, bool shadows) {
        const scene::Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(yaw)) *
                                                       math::Quat::axis_angle({1, 0, 0}, math::radians(pitch));
        auto& l = s.world().add<scene::LightComponent>(e);
        l.color = color;
        l.intensity = intensity;
        l.shadows = shadows;
    };
    light("Key", 35.0f, -35.0f, {1.0f, 0.95f, 0.88f, 1}, 4.0f, true);
    light("Fill", -60.0f, -10.0f, {0.80f, 0.88f, 1.0f, 1}, 0.8f, false);
    s.update_transforms();

    const float eye_y = body.height_m * 0.935f;
    struct View {
        const char* name;
        math::Vec3 target;
        math::Vec3 dir;
        float distance, fov_deg;
    };
    const View views[] = {
        {"mimic_face", {0, eye_y - 0.04f, 0.05f}, math::normalize(math::Vec3{0.45f, 0.05f, 1.0f}), 0.55f, 30.0f},
        {"mimic_body", {0, body.height_m * 0.52f, 0}, math::normalize(math::Vec3{0.35f, 0.08f, 1.0f}), 3.2f, 40.0f},
    };
    for (const View& v : views) {
        sr.value()->reset_history();
        render::Camera3D cam = render::Camera3D::look_at(v.target + v.dir * v.distance, v.target);
        cam.fov_y = math::radians(v.fov_deg);
        cam.z_near = 0.02f;
        runtime::SceneViewSettings view;
        (void)runtime::extract_scene(s, cache, **sr, view, &cam);
        auto rt = test::make_target(W, H);
        // The temporal filter converges over a few frames of the still pose; the time reported is
        // the last frame's.
        // The triangle count accumulates over the renders since the last extract, so the per-frame
        // count is the total divided by the frame count.
        constexpr int kFrames = 12;
        double ms = 0;
        for (int frame = 0; frame < kFrames; ++frame) {
            const auto r0 = std::chrono::steady_clock::now();
            auto cmd = dev.begin_commands();
            REQUIRE(sr.value()->render(cmd, rt, W, H, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
        }
        const std::vector<std::uint8_t> px = dev.read_texture(rt).value();
        dev.destroy(rt);
        test::save_output(v.name, W, H, px);
        const render::SceneStats st = sr.value()->stats();
        // Skin-coloured pixels (red above green above blue) cover a good part of either view.
        std::size_t skin = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4)
            if (px[i] > px[i + 1] + 8 && px[i + 1] > px[i + 2] && px[i] > 60) ++skin;
        const double frac = double(skin) / double(W * H);
        MESSAGE(std::format("{}: {}x{}, hash {:016x}, {:.1f} ms, {} skinned draws, {} triangles, skin pixels {:.1f}%, "
                            "generate+export {:.0f} ms",
                            v.name, W, H, fnv1a(px), ms, st.skinned_draws, st.triangles / kFrames, frac * 100, gen_ms));
        CHECK(st.skinned_draws > 0);
        CHECK(frac > 0.10);
    }
    std::error_code ec;
    std::filesystem::remove_all(project, ec);
}

// A strand groom (the engine's Groom component, surface Mesh) on a MIMIC head without hair cards,
// saved as mimic_groom.png so changes to grooms on character meshes are reviewed through the
// shipping path. GAMUT_GROOM_REGIONS picks the regions and GAMUT_GROOM_QUALITY the LOD bias for
// review runs.
TEST_CASE("gpu mimic: a strand groom grows and renders on a MIMIC head") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    const std::uint32_t W = env_size("GAMUT_MIMIC_RENDER_SIZE", 384), H = W;
    anatomy::mimic::Look look;
    look.texture_size = env_size("GAMUT_MIMIC_TEXTURE_SIZE", 512);
    look.skin.tone = 0.35f;
    const anatomy::Body body = anatomy::mimic::generate(anatomy::mimic::Design{}, look, true);
    const auto glb = anatomy::write_glb(body, "Mimic", {}, {look.flat_color[0], look.flat_color[1], look.flat_color[2]},
                                        true, "apose");
    REQUIRE(glb.size() > 1000);
    const fs::Path project =
        std::filesystem::temp_directory_path() / ("gamut_mimic_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(project / "assets" / "models");
    {
        std::ofstream f(project / "assets" / "models" / "mimic.glb", std::ios::binary);
        f.write(reinterpret_cast<const char*>(glb.data()), std::streamsize(glb.size()));
    }
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    const assets::AssetRecord* rec = (*db)->find_path("models/mimic.glb");
    REQUIRE(rec);
    auto model = (*db)->load_model(rec->uuid);
    REQUIRE(model.ok());
    runtime::GpuAssetCache cache(ctx, db->get());
    auto sr = render::SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
    rs.taa = true;
    rs.auto_exposure = false;
    sr.value()->set_settings(rs);

    scene::Scene s;
    (void)assets::instantiate_model(s, rec->uuid, *model, "Mimic");
    bool grown = false;
    s.world().each<animation::SkinnedMeshComponent>([&](scene::Entity e, const animation::SkinnedMeshComponent&) {
        if (grown) return;
        auto& g = s.world().add<groom::GroomComponent>(e);
        g.surface = groom::GroomSurface::Mesh;
        const char* regions = std::getenv("GAMUT_GROOM_REGIONS");
        g.regions = regions && *regions ? regions : "scalp";
        g.simulate = false;
        if (const char* q = std::getenv("GAMUT_GROOM_QUALITY"); q && *q) g.quality = std::strtof(q, nullptr);
        grown = true;
    });
    REQUIRE(grown);
    const auto light = [&](const char* name, float yaw, float pitch, math::Color color, float intensity, bool shadows) {
        const scene::Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(yaw)) *
                                                       math::Quat::axis_angle({1, 0, 0}, math::radians(pitch));
        auto& l = s.world().add<scene::LightComponent>(e);
        l.color = color;
        l.intensity = intensity;
        l.shadows = shadows;
    };
    light("Key", 35.0f, -35.0f, {1.0f, 0.95f, 0.88f, 1}, 4.0f, true);
    light("Fill", -60.0f, -10.0f, {0.80f, 0.88f, 1.0f, 1}, 0.8f, false);
    s.update_transforms();

    const float eye_y = body.height_m * 0.935f;
    const math::Vec3 target{0, eye_y, 0.03f};
    render::Camera3D cam =
        render::Camera3D::look_at(target + math::normalize(math::Vec3{0.6f, 0.12f, 1.0f}) * 0.62f, target);
    cam.fov_y = math::radians(30.0f);
    cam.z_near = 0.02f;
    auto rt = test::make_target(W, H);
    runtime::SceneViewSettings view;
    runtime::ExtractStats es;
    // The mesh groom's head distance field builds on a background job, and the temporal filter
    // converges over the still pose: render a run of extracted frames and keep the last.
    for (int frame = 0; frame < 24; ++frame) {
        es = runtime::extract_scene(s, cache, **sr, view, &cam);
        auto cmd = dev.begin_commands();
        REQUIRE(sr.value()->render(cmd, rt, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
    }
    const std::vector<std::uint8_t> px = dev.read_texture(rt).value();
    dev.destroy(rt);
    test::save_output("mimic_groom", W, H, px);
    MESSAGE(std::format("mimic_groom: {}x{}, hash {:016x}, {} groom strands in {} grooms", W, H, fnv1a(px),
                        es.groom_strands, es.grooms));
    CHECK(es.grooms == 1);
    CHECK(es.groom_strands > 1000);
    std::error_code ec;
    std::filesystem::remove_all(project, ec);
}

// The reference sheet's ponytail as strand hair (ADR-2660): the replica face design
// (tools/anatomy/fit/replica_face.gbody) wearing the high, parted ponytail with loose
// face-framing locks of docs/images/mimic/likeness/tied_hair_before_after.jpg, grown as a strand
// groom by groom::mimic_look_groom (the Character studio's Strands path, ADR-2629), saved as a
// .vgroom and drawn by a Groom on the bald model's skinned mesh, as Save & Place does. Front,
// profile and three-quarter-back frames go to test_output/mimic_ponytail_*.png for
// docs/images/hair/. GAMUT_MIMIC_RENDER_SIZE sets the size (384 on CI).
TEST_CASE("gpu mimic: the reference-sheet ponytail grows as strand hair on the MIMIC head (ADR-2660)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    namespace mimic = anatomy::mimic;
    groom::register_components();
    const std::uint32_t W = env_size("GAMUT_MIMIC_RENDER_SIZE", 384), H = W;
    std::string text;
    {
        std::ifstream f(fs::Path(GAMUT_SOURCE_DIR) / "tools/anatomy/fit/replica_face.gbody");
        REQUIRE(f);
        text.assign(std::istreambuf_iterator<char>(f), {});
    }
    const mimic::Design design = mimic::parse_text(text).design;
    mimic::Look look = mimic::parse_look(text).look;
    look.accessories = {};
    look.texture_size = env_size("GAMUT_MIMIC_TEXTURE_SIZE", 512);
    look.hair_style = mimic::HairStyle::Ponytail;
    look.hair = {};
    look.hair.tie_height = 0.8f, look.hair.tie_part = 1.0f, look.hair.loose = 1.0f, look.hair.volume = 0.5f;
    look.hair.part = 0.0f, look.hair.clump = 0.6f, look.hair.frizz = 0.15f;

    auto grown = groom::mimic_look_groom(design, look, "ponytail", {}, true);
    REQUIRE(grown.ok());
    const anatomy::Body& body = grown.value().body;
    const auto glb = anatomy::write_glb(body, "Mimic", {}, {look.flat_color[0], look.flat_color[1], look.flat_color[2]}, true, "apose");
    const fs::Path project = std::filesystem::temp_directory_path() / ("gamut_mimic_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(project / "assets" / "models");
    std::filesystem::create_directories(project / "assets" / "hair");
    {
        std::ofstream f(project / "assets" / "models" / "mimic.glb", std::ios::binary);
        f.write(reinterpret_cast<const char*>(glb.data()), std::streamsize(glb.size()));
        std::ofstream g(project / "assets" / "hair" / "ponytail.vgroom");
        g << json::stringify(groom::to_json(grown.value().groom));
    }
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    const assets::AssetRecord* rec = (*db)->find_path("models/mimic.glb");
    REQUIRE(rec);
    auto model = (*db)->load_model(rec->uuid);
    REQUIRE(model.ok());
    runtime::GpuAssetCache cache(ctx, db->get());
    auto sr = render::SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
    rs.taa = true;
    rs.auto_exposure = false;
    rs.bloom = false;
    sr.value()->set_settings(rs);

    scene::Scene s;
    (void)assets::instantiate_model(s, rec->uuid, *model, "Mimic");
    bool placed = false;
    s.world().each<animation::SkinnedMeshComponent>([&](scene::Entity e, const animation::SkinnedMeshComponent&) {
        if (placed || !s.world().get<scene::MeshRendererComponent>(e)) return;
        auto& g = s.world().add<groom::GroomComponent>(e);
        g.surface = groom::GroomSurface::Mesh;
        g.asset = "hair/ponytail.vgroom";
        g.simulate = false;
        g.quality = static_cast<float>(W) / 384.0f * 2.0f;
        placed = true;
    });
    REQUIRE(placed);
    const auto light = [&](const char* name, float yaw, float pitch, math::Color color, float intensity, bool shadows) {
        const scene::Entity e = s.create(name);
        s.world().get<scene::Transform>(e)->rotation =
            math::Quat::axis_angle({0, 1, 0}, math::radians(yaw)) * math::Quat::axis_angle({1, 0, 0}, math::radians(pitch));
        auto& l = s.world().add<scene::LightComponent>(e);
        l.color = color;
        l.intensity = intensity;
        l.shadows = shadows;
    };
    // The reference sheet's soft studio: a broad key from the front-left, a fill, a rim from behind.
    light("Key", 25.0f, -30.0f, {1.0f, 0.96f, 0.9f, 1}, 3.2f, true);
    light("Fill", -55.0f, -10.0f, {0.85f, 0.9f, 1.0f, 1}, 0.9f, false);
    light("Rim", 180.0f, -20.0f, {0.9f, 0.93f, 1.0f, 1}, 1.6f, false);
    s.update_transforms();

    const float eye_y = body.height_m * 0.935f;
    struct View {
        const char* name;
        math::Vec3 target, dir;
        float distance;
    };
    const View views[] = {
        {"mimic_ponytail_front", {0, eye_y - 0.03f, 0.02f}, {0, 0.02f, 1}, 0.78f},
        {"mimic_ponytail_side", {0, eye_y - 0.04f, -0.03f}, {-1, 0.02f, 0}, 0.85f},
        {"mimic_ponytail_back", {0, eye_y - 0.06f, -0.03f}, math::normalize(math::Vec3{-0.6f, 0.1f, -1.0f}), 0.9f},
    };
    runtime::ExtractStats es;
    for (const View& v : views) {
        sr.value()->reset_history();
        render::Camera3D cam = render::Camera3D::look_at(v.target + math::normalize(v.dir) * v.distance, v.target);
        cam.fov_y = math::radians(30.0f);
        cam.z_near = 0.02f;
        runtime::SceneViewSettings view;
        view.environment.draw_sky = false;
        view.environment.ambient_intensity = 0.35f;
        view.environment.clear_color = {0.045f, 0.045f, 0.055f, 1};
        auto rt = test::make_target(W, H);
        for (int frame = 0; frame < 24; ++frame) {
            es = runtime::extract_scene(s, cache, **sr, view, &cam);
            auto cmd = dev.begin_commands();
            REQUIRE(sr.value()->render(cmd, rt, W, H, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
        }
        const std::vector<std::uint8_t> px = dev.read_texture(rt).value();
        dev.destroy(rt);
        test::save_output(v.name, W, H, px);
        MESSAGE(std::format("{}: {}x{}, hash {:016x}, {} strands", v.name, W, H, fnv1a(px), es.groom_strands));
    }
    CHECK(es.grooms == 1);
    // At 384 px the distance LOD (ADR-1924) draws about 3 100 of the groom's strands.
    CHECK(es.groom_strands > 2500);
    std::error_code ec;
    std::filesystem::remove_all(project, ec);
}
