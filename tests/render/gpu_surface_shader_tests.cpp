// SPDX-License-Identifier: Apache-2.0
// Project surface shaders (.vshader) end to end: a material referencing a shader asset is
// compiled at load time and changes what reaches the screen, per-material parameters and time
// reach the shader, broken shaders fall back to built-in PBR, and hot reload recompiles them.
#include "gpu_fixture.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/texture_array.hpp"
#include "gamut/runtime/hot_reload.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/runtime/surface_shader.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <cmath>
#include <thread>
#include <filesystem>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::channel;
using gamut::test::gpu;
using gamut::test::pixel;
namespace sfs = std::filesystem;

namespace {

struct ShaderScene {
    fs::Path project;
    std::unique_ptr<assets::AssetDatabase> db;
    Uuid shader, material;
    Scene scene;
    Entity plane, camera;
    int bump{0};

    ShaderScene() {
        project = sfs::temp_directory_path() / ("gamut_shader_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(project / "assets" / "shaders");
        auto opened = assets::AssetDatabase::open(project);
        REQUIRE(opened.ok());
        db = std::move(opened).value();
        write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = i.params[0].rgb;\n}\n");
        assets::MaterialAsset m;
        m.unlit = true; // exact colours on screen, independent of lighting
        m.base_color = {1, 1, 1, 1};
        m.shader = shader;
        m.shader_params[0] = {0, 0, 1, 0};
        REQUIRE(assets::save_material_file(project / "assets" / "glow.vmat", m).ok());
        (void)db->refresh();
        material = db->find_path("glow.vmat")->uuid;

        const Entity cam = scene.create("Camera");
        scene.world().get<Transform>(cam)->position = {0, 6, 0};
        scene.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
        scene.world().add<CameraComponent>(cam);
        camera = cam;
        plane = scene.create("Floor");
        scene.world().get<Transform>(plane)->scale = {20, 1, 20};
        auto& mr = scene.world().add<MeshRendererComponent>(plane);
        mr.primitive = "plane";
        mr.material_asset = material;
        scene.update_transforms();
    }
    ~ShaderScene() {
        db.reset();
        std::error_code ec;
        sfs::remove_all(project, ec);
    }
    void write_shader(const std::string& code) {
        const fs::Path file = project / "assets" / "shaders" / "tint.vshader";
        REQUIRE(fs::write_atomic(file, std::span(reinterpret_cast<const std::uint8_t*>(code.data()), code.size())).ok());
        sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(++bump * 5));
        (void)db->refresh();
        shader = db->find_path("shaders/tint.vshader")->uuid;
    }
};

std::uint32_t g_surface_draws = 0; // SceneStats::surface_shader_draws of the last centre() frame

// Centre pixel of the rendered scene (RGBA8).
std::uint32_t centre(ShaderScene& s, runtime::GpuAssetCache& cache, std::optional<double> time = {}) {
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    if (time) (*sr)->set_time(*time);
    constexpr std::uint32_t W = 96, H = 64;
    auto target = test::make_target(W, H);
    const auto stats = runtime::extract_scene(s.scene, cache, **sr, {});
    CHECK(stats.meshes == 1);
    auto cmd = dev.begin_commands();
    REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    g_surface_draws = (*sr)->stats().surface_shader_draws;
    auto px = dev.read_texture(target);
    REQUIRE(px.ok());
    test::save_output("surface_shader", W, H, *px);
    dev.destroy(target);
    return pixel(*px, W, W / 2, H / 2);
}
bool is_blue(std::uint32_t p) { return channel(p, 2) > 150 && channel(p, 0) < 60 && channel(p, 1) < 60; }
bool is_white(std::uint32_t p) { return channel(p, 0) > 150 && channel(p, 1) > 150 && channel(p, 2) > 150; }

} // namespace

TEST_CASE("surface shader assets: material references, JSON and validation") {
    CHECK(assets::kind_for_extension(".VShader") == assets::AssetKind::Shader);
    CHECK(std::string_view(assets::to_string(assets::AssetKind::Shader)) == "shader");
    assets::MaterialAsset m;
    m.shader = Uuid::generate();
    m.shader_params[0] = {1, 2, 3, 4};
    m.shader_params[2] = {0.5f, 0, 0, 0};
    auto back = assets::MaterialAsset::from_json(m.to_json());
    REQUIRE(back.ok());
    CHECK(*back == m);
    CHECK(m.to_json()["shader_params"].size() == 3); // trailing zero vectors are not written
    auto shortp = json::parse(R"({"gamut_material": 1, "shader_params": [[2], [1, 2]]})");
    REQUIRE(shortp.ok());
    auto sp = assets::MaterialAsset::from_json(*shortp);
    REQUIRE(sp.ok());
    CHECK(sp->shader_params[0] == math::Vec4{2, 0, 0, 0});
    CHECK(sp->shader_params[1] == math::Vec4{1, 2, 0, 0});
    for (const char* bad : {R"({"gamut_material": 1, "shader": 5})", R"({"gamut_material": 1, "shader_params": [[1],[1],[1],[1],[1]]})",
                            R"({"gamut_material": 1, "shader_params": [["x"]]})", R"({"gamut_material": 1, "shader_params": [[1,2,3,4,5]]})"}) {
        auto doc = json::parse(bad);
        REQUIRE(doc.ok());
        CHECK_FALSE(assets::MaterialAsset::from_json(*doc).ok());
    }

    // The editor template compiles; extra resources are rejected with a clear message.
    CHECK(runtime::compile_surface_shader(runtime::surface_shader_template(), "template.vshader").ok());
    auto extra = runtime::compile_surface_shader("layout(set = 2, binding = 6) uniform sampler2D u_extra;\n"
                                                 "void surface(SurfaceInput i, inout Surface s) { s.base_color = texture(u_extra, i.uv).rgb; }\n",
                                                 "extra.vshader");
    REQUIRE_FALSE(extra.ok());
    CHECK(extra.error().message.find("extra.vshader") != std::string::npos);
    auto broken = runtime::compile_surface_shader("void surface(SurfaceInput i, inout Surface s) {\n  s.nope = 1.0;\n}\n", "b.vshader");
    REQUIRE_FALSE(broken.ok());
    CHECK(broken.error().message.find("b.vshader:2") != std::string::npos);
}

TEST_CASE("gpu: surface shaders recolour meshes, read params and time, fall back and hot reload") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    ShaderScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());

    // params[0] = blue replaces the white base colour.
    auto mat = cache.material(s.material);
    REQUIRE(mat.ok());
    CHECK(mat->surface_shader);
    CHECK(mat->shader_params[0] == math::Vec4{0, 0, 1, 0});
    CHECK(is_blue(centre(s, cache)));
    CHECK(g_surface_draws == 1);

    // Time reaches the shader: brightness follows fract(time / 10).
    runtime::AssetHotReloader reloader(*s.db);
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = vec3(fract(i.time / 10.0));\n}\n");
    auto changes = reloader.check();
    REQUIRE(changes.shaders.size() == 1);
    CHECK(changes.shaders[0] == "shaders/tint.vshader");
    CHECK(changes.restart_needed.empty());
    runtime::AssetHotReloader::apply(changes, &cache, nullptr);
    const auto dark = centre(s, cache, 1.0);
    const auto bright = centre(s, cache, 9.0);
    CHECK(channel(bright, 0) > channel(dark, 0) + 80);

    // A compile error: logged, cached as a failure, the material renders with built-in PBR (white).
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = undefined_thing;\n}\n");
    changes = reloader.check();
    REQUIRE(changes.shaders.size() == 1);
    runtime::AssetHotReloader::apply(changes, &cache, nullptr);
    CHECK_FALSE(cache.surface_shader(s.shader).ok());
    mat = cache.material(s.material);
    REQUIRE(mat.ok());
    CHECK_FALSE(mat->surface_shader);
    CHECK(is_white(centre(s, cache)));
    CHECK(g_surface_draws == 0); // the fallback is counted as built-in shading

    // Fixed again: the custom look returns.
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = i.params[0].rgb;\n}\n");
    runtime::AssetHotReloader::apply(reloader.check(), &cache, nullptr);
    CHECK(is_blue(centre(s, cache)));
    cache.clear();
}

// ADR-1268: every hot reload makes a new shader handle and so a new pipeline set. Past the cap the
// least recently used sets go, one renderer keeps drawing the current shader, and the cache stays
// bounded instead of being wiped.
TEST_CASE("gpu: surface pipeline sets are trimmed least recently used across many hot reloads") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    ShaderScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    runtime::AssetHotReloader reloader(*s.db);
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    constexpr std::uint32_t W = 32, H = 32;
    auto target = test::make_target(W, H);
    std::uint32_t evicted = 0;
    std::size_t most = 0;
    for (int n = 0; n < 72; ++n) {
        s.write_shader(std::format("void surface(SurfaceInput i, inout Surface s) {{\n    s.base_color = i.params[0].rgb * {}.0 / {}.0;\n}}\n", n + 1, n + 1));
        runtime::AssetHotReloader::apply(reloader.check(), &cache, nullptr);
        (void)runtime::extract_scene(s.scene, cache, **sr, {});
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        CHECK((*sr)->stats().surface_shader_draws == 1);
        evicted += (*sr)->stats().surface_pipeline_sets_evicted;
        most = std::max(most, (*sr)->surface_pipeline_set_count());
    }
    auto px = dev.read_texture(target);
    REQUIRE(px.ok());
    CHECK(is_blue(pixel(*px, W, W / 2, H / 2)));
    CHECK(evicted > 0);
    CHECK(most <= 3 * 64);
    CHECK((*sr)->surface_pipeline_set_count() > 1); // trimmed, not wiped
    dev.destroy(target);
    cache.clear();
}

// ADR-0469: with asynchronous loading on, the compile runs on a worker job. The first frames draw
// built-in PBR, pump() creates the shaders when the job finishes and the material picks them up.
TEST_CASE("gpu: surface shaders compile on worker jobs with asynchronous loading") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    ShaderScene s;
    jobs::JobSystem jobs(2);
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    cache.set_async_loading(&jobs);

    auto first = cache.surface_shader(s.shader);
    REQUIRE_FALSE(first.ok());
    CHECK(first.error().code == ErrorCode::Pending);
    CHECK(cache.async_stats().shaders_compiling == 1);
    CHECK(cache.surface_shader(s.shader).error().code == ErrorCode::Pending); // no second job
    auto mat = cache.material(s.material);
    REQUIRE(mat.ok());
    CHECK_FALSE(mat->surface_shader); // built-in PBR until the compile lands

    cache.finish_loads();
    CHECK(cache.async_stats().shaders_compiling == 0);
    CHECK(cache.async_stats().shaders_compiled == 1);
    REQUIRE(cache.surface_shader(s.shader).ok());
    mat = cache.material(s.material);
    REQUIRE(mat.ok());
    CHECK(mat->surface_shader);
    CHECK(is_blue(centre(s, cache)));
    CHECK(g_surface_draws == 1);

    // A frame-by-frame load (no finish_loads): extract_scene()'s pump installs it.
    cache.evict_shaders();
    CHECK(cache.surface_shader(s.shader).error().code == ErrorCode::Pending);
    bool blue = false;
    for (int frame = 0; frame < 200 && !blue; ++frame) {
        blue = is_blue(centre(s, cache));
        if (!blue) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(blue);

    // Hot reload while a compile is in flight: the stale result is dropped, the new code wins.
    runtime::AssetHotReloader reloader(*s.db);
    cache.evict_shaders();
    CHECK(cache.surface_shader(s.shader).error().code == ErrorCode::Pending);
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = vec3(1.0, 0.0, 0.0);\n}\n");
    runtime::AssetHotReloader::apply(reloader.check(), &cache, nullptr);
    cache.finish_loads();
    (void)cache.material(s.material);
    cache.finish_loads();
    const auto red = centre(s, cache);
    CHECK(channel(red, 0) > 150);
    CHECK(channel(red, 2) < 60);

    // Errors and vertex functions take the same path.
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = undefined_thing;\n}\n");
    runtime::AssetHotReloader::apply(reloader.check(), &cache, nullptr);
    CHECK(cache.surface_shader(s.shader).error().code == ErrorCode::Pending);
    cache.finish_loads();
    auto broken = cache.surface_shader(s.shader);
    REQUIRE_FALSE(broken.ok());
    CHECK(broken.error().message.find("undefined_thing") != std::string::npos);
    CHECK(is_white(centre(s, cache)));

    s.write_shader("void vertex(VertexInput i, inout Vertex v) { v.world_position.y += 0.0; }\n"
                   "void surface(SurfaceInput i, inout Surface s) { s.base_color = i.params[0].rgb; }\n");
    runtime::AssetHotReloader::apply(reloader.check(), &cache, nullptr);
    (void)cache.surface_shader(s.shader);
    cache.finish_loads();
    REQUIRE(cache.surface_shader(s.shader).ok());
    CHECK(cache.surface_vertex_stage(s.shader) != nullptr);
    CHECK(is_blue(centre(s, cache)));

    // Turning asynchronous loading off with a compile in flight installs it first.
    cache.evict_shaders();
    (void)cache.surface_shader(s.shader);
    cache.set_async_loading(nullptr);
    CHECK(cache.async_stats().shaders_compiling == 0);
    CHECK(cache.surface_shader(s.shader).ok());
    cache.clear();
}

namespace {
// Mean of the red channel over the image (RGBA8).
double mean_red(const std::vector<std::uint8_t>& px) {
    double sum = 0;
    for (std::size_t i = 0; i < px.size(); i += 4) sum += px[i];
    return sum / static_cast<double>(px.size() / 4);
}
} // namespace

TEST_CASE("gpu: surface shader vertex functions move geometry in the main and shadow passes") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& dev = gpu().ctx->device();
    // Code checks first: function detection ignores comments and prototypes.
    CHECK(render::surface_code_has_function("void vertex(VertexInput i, inout Vertex v) { }", "vertex"));
    CHECK_FALSE(render::surface_code_has_function("// void vertex(VertexInput i, inout Vertex v) { }", "vertex"));
    CHECK_FALSE(render::surface_code_has_function("void vertex(VertexInput i, inout Vertex v);", "vertex"));
    CHECK_FALSE(render::surface_code_has_function("void vertexy(VertexInput i) {}", "vertex"));
    const std::string both = "void surface(SurfaceInput i, inout Surface s) {\n s.base_color = vec3(1);\n}\nvoid vertex(VertexInput i, inout Vertex v) {\n}\n";
    const std::string no_vertex = render::surface_code_without_function(both, "vertex");
    CHECK(std::count(no_vertex.begin(), no_vertex.end(), '\n') == std::count(both.begin(), both.end(), '\n'));
    CHECK(no_vertex.find("vertex") == std::string::npos);
    CHECK(no_vertex.find("surface") != std::string::npos);
    // Vertex-only shaders compile (built-in surface), errors carry the user's line, resources are refused.
    CHECK(runtime::compile_surface_shader("void vertex(VertexInput i, inout Vertex v) {\n    v.world_position.y += 1.0;\n}\n", "ok", false).ok());
    auto bad = runtime::compile_surface_shader("void vertex(VertexInput i, inout Vertex v) {\n\n    v.world_position = nope;\n}\n", "wave.vshader", false);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("wave.vshader:3") != std::string::npos);
    auto res = runtime::compile_surface_shader("layout(set = 0, binding = 0) uniform sampler2D extra;\n"
                                               "void vertex(VertexInput i, inout Vertex v) { v.world_position.y += texture(extra, i.uv).r; }\n",
                                               "res", false);
    REQUIRE_FALSE(res.ok());

    ShaderScene s;
    // Main pass: a 20 m plane shifted 10 m along +x by params[0].x leaves half the view empty.
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = i.params[0].yzw;\n}\n"
                   "void vertex(VertexInput i, inout Vertex v) {\n    v.world_position.x += i.params[0].x;\n}\n");
    assets::MaterialAsset m;
    m.unlit = true;
    m.shader = s.shader;
    m.shader_params[0] = {0, 0, 0, 1};
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    constexpr std::uint32_t W = 96, H = 64;
    auto frame = [&](runtime::GpuAssetCache& cache) {
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        (*sr)->set_time(0.0);
        auto target = test::make_target(W, H);
        (void)runtime::extract_scene(s.scene, cache, **sr, {});
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        dev.destroy(target);
        return *px;
    };
    {
        runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
        REQUIRE(cache.surface_vertex_stage(s.shader));
        auto still = frame(cache);
        CHECK(is_blue(pixel(still, W, W / 4, H / 2)));
        CHECK(is_blue(pixel(still, W, 3 * W / 4, H / 2)));
        m.shader_params[0] = {10, 0, 0, 1};
        REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
        (void)s.db->refresh();
        cache.evict_materials();
        auto moved = frame(cache);
        test::save_output("surface_vertex_shift", W, H, moved);
        const bool left = is_blue(pixel(moved, W, W / 4, H / 2)), right = is_blue(pixel(moved, W, 3 * W / 4, H / 2));
        CHECK(left != right);
        cache.clear();
    }

    // Shadow pass: a cube over a lit floor under an overhead sun hides its own shadow; moving it
    // 2 m sideways only while drawing shadows uncovers a dark patch on the floor.
    Scene& sc = s.scene;
    auto* floor_mr = sc.world().get<MeshRendererComponent>(s.plane);
    floor_mr->material_asset = Uuid{};
    const Entity sun = sc.create("Sun");
    sc.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
    sc.world().add<LightComponent>(sun).intensity = 3.0f;
    const Entity cube = sc.create("Cube");
    sc.world().get<Transform>(cube)->position = {0, 1.5f, 0};
    auto& cmr = sc.world().add<MeshRendererComponent>(cube);
    cmr.primitive = "cube";
    cmr.material_asset = s.material;
    sc.update_transforms();
    m.unlit = false;
    m.shader_params[0] = {0, 0, 0, 1};
    s.write_shader("void vertex(VertexInput i, inout Vertex v) {\n    if (i.shadow) v.world_position.x += i.params[0].x;\n}\n");
    m.shader = s.shader;
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    // The camera looks straight down from 6 m: floor x = +2 m lands near pixel (66, 32).
    auto red_at = [&](const std::vector<std::uint8_t>& px) { return double(px[(std::size_t(H / 2) * W + 66) * 4]); };
    const auto still = frame(cache);
    const double hidden = red_at(still), hidden_mean = mean_red(still);
    m.shader_params[0] = {2, 0, 0, 1};
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    cache.evict_materials();
    auto shadowed = frame(cache);
    test::save_output("surface_vertex_shadow", W, H, shadowed);
    const double uncovered = red_at(shadowed);
    MESSAGE("red at x=+2 m: shadow under the cube " << hidden << ", shadow moved out " << uncovered);
    CHECK(uncovered < hidden - 30.0);
    CHECK(mean_red(shadowed) < hidden_mean);
    cache.clear();
}

TEST_CASE("gpu: vertex functions read the scene wind from the Environment (ADR-0807)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& dev = gpu().ctx->device();
    ShaderScene s;
    // The 20 m plane moves along +x by the wind's x speed (in metres): 10 m/s leaves half the view empty.
    s.write_shader("void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = vec3(0, 0, 1);\n}\n"
                   "void vertex(VertexInput i, inout Vertex v) {\n    v.world_position.x += i.wind.x;\n}\n");
    assets::MaterialAsset m;
    m.unlit = true;
    m.shader = s.shader;
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    const Entity env_e = s.scene.create("Environment");
    auto& env = s.scene.world().add<gameplay::EnvironmentComponent>(env_e);
    constexpr std::uint32_t W = 96, H = 64;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    auto frame = [&] {
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        (*sr)->set_time(0.0);
        auto target = test::make_target(W, H);
        (void)runtime::extract_scene(s.scene, cache, **sr, {});
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        dev.destroy(target);
        return *px;
    };
    const auto blue = [](std::uint32_t p) { return is_blue(p); };
    const auto still = frame();
    CHECK(blue(pixel(still, W, W / 4, H / 2)));
    CHECK(blue(pixel(still, W, 3 * W / 4, H / 2)));
    env.wind = {10.0f, 0.0f, 0.0f};
    const auto windy = frame();
    test::save_output("surface_vertex_wind", W, H, windy);
    CHECK(blue(pixel(windy, W, W / 4, H / 2)) != blue(pixel(windy, W, 3 * W / 4, H / 2)));
    env.wind = {std::nanf(""), 0.0f, 0.0f}; // not finite: still air
    const auto bad = frame();
    CHECK(blue(pixel(bad, W, W / 4, H / 2)));
    CHECK(blue(pixel(bad, W, 3 * W / 4, H / 2)));
    cache.clear();
}

TEST_CASE("gpu: surface shader named parameters and textures reach both stages") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& dev = gpu().ctx->device();
    // Declarations: slots in order, hints, defaults; comments are ignored.
    const auto d = render::parse_surface_declarations("uniform float wind : hint_range(0, 2, 0.5) = 0.5;\n"
                                                      "// uniform float nope = 1.0;\n"
                                                      "uniform vec3 tint : source_color = vec3(1, 0.5, 0);\n"
                                                      "uniform vec2 scroll = vec2(2);\n"
                                                      "uniform sampler2D mask : hint_default_black;\n"
                                                      "uniform sampler2D bumps : hint_normal;\n"
                                                      "void surface(SurfaceInput i, inout Surface s) {}\n");
    REQUIRE(d.ok());
    REQUIRE(d.params.size() == 3);
    CHECK(d.params[0].name == "wind");
    CHECK(d.params[0].components == 1);
    CHECK(d.params[0].has_range);
    CHECK(d.params[0].max == 2.0f);
    CHECK(d.params[0].step == 0.5f);
    CHECK(d.params[0].value.x == 0.5f);
    CHECK(d.params[1].slot == 1);
    CHECK(d.params[1].color);
    CHECK(d.params[1].value == math::Vec4{1, 0.5f, 0, 0});
    CHECK(d.params[1].line == 3);
    CHECK(d.params[2].value == math::Vec4{2, 2, 0, 0});
    REQUIRE(d.textures.size() == 2);
    CHECK(d.textures[0].fallback == render::SurfaceTextureDefault::Black);
    CHECK(d.textures[1].fallback == render::SurfaceTextureDefault::Normal);
    CHECK(d.textures[1].slot == 1);
    for (const char* bad : {"uniform float a = 1;\nuniform float a = 2;\n", "uniform float a : hint_rnge(0, 1);\n",
                            "uniform vec3 c = vec2(1, 2);\n", "uniform float u_x;\n", "uniform sampler2D t = 1;\n",
                            "uniform float a;\nuniform float b;\nuniform float c;\nuniform float d;\nuniform float e;\n",
                            "uniform float a : source_color;\n"})
        CHECK_FALSE(render::parse_surface_declarations(bad).ok());
    auto dup = runtime::compile_surface_shader("void surface(SurfaceInput i, inout Surface s) {}\nuniform float a;\nuniform float a;\n",
                                               "dup.vshader", false);
    REQUIRE_FALSE(dup.ok());
    CHECK(dup.error().message.find("dup.vshader:3") != std::string::npos);
    // GLES: one shader texture (16 texture units per stage).
    auto gles = runtime::compile_surface_shader("uniform sampler2D a;\nuniform sampler2D b;\nvoid surface(SurfaceInput i, inout Surface s) {}\n",
                                                "two.vshader", rhi::Backend::GLES);
    REQUIRE_FALSE(gles.ok());
    CHECK(gles.error().message.find("two.vshader:2") != std::string::npos);
    CHECK(runtime::compile_surface_shader("uniform sampler2D a;\nvoid surface(SurfaceInput i, inout Surface s) { s.base_color = texture(a, i.uv).rgb; }\n",
                                          "one.vshader", rhi::Backend::GLES)
              .ok());
    // Four textures, used only by the vertex function, still compile for desktop backends.
    CHECK(runtime::compile_surface_shader("uniform sampler2D a;\nuniform sampler2D b;\nuniform sampler2D c;\nuniform sampler2D e;\n"
                                          "void vertex(VertexInput i, inout Vertex v) {\n"
                                          "    v.world_position.y += textureLod(a, i.uv, 0.0).r + textureLod(e, i.uv, 0.0).r;\n}\n",
                                          "four.vshader", false)
              .ok());

    ShaderScene s;
    auto png = render::encode_png(render::make_checker(4, 1, 0xff0000ffu, 0xff0000ffu)); // solid red
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(s.project / "assets" / "red.png", *png).ok());
    (void)s.db->refresh();
    const Uuid red = s.db->find_path("red.png")->uuid;
    // tint (default blue) + mask (default black); the vertex function moves the plane by 10 m times
    // the mask's red channel, so a red mask both colours and shifts it.
    s.write_shader("uniform vec3 tint : source_color = vec3(0, 0, 1);\n"
                   "uniform sampler2D mask : hint_default_black;\n"
                   "void surface(SurfaceInput i, inout Surface s) {\n    s.base_color = tint + texture(mask, i.mesh_uv).rgb;\n}\n"
                   "void vertex(VertexInput i, inout Vertex v) {\n    v.world_position.x += textureLod(mask, vec2(0.5), 0.0).r * 10.0;\n}\n");
    assets::MaterialAsset m;
    m.unlit = true;
    m.shader = s.shader;
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    constexpr std::uint32_t W = 96, H = 64;
    auto frame = [&](runtime::GpuAssetCache& cache, const char* name) {
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        auto target = test::make_target(W, H);
        (void)runtime::extract_scene(s.scene, cache, **sr, {});
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        test::save_output(name, W, H, *px);
        dev.destroy(target);
        return *px;
    };
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    const auto* decl = cache.surface_declarations(s.shader);
    REQUIRE(decl);
    CHECK(decl->params.size() == 1);
    CHECK(decl->textures.size() == 1);
    {
        auto mat = cache.material(s.material);
        REQUIRE(mat.ok());
        CHECK(mat->shader_texture_count == 1);
        CHECK(mat->shader_params[0] == math::Vec4{0, 0, 1, 0}); // declared default
        auto px = frame(cache, "surface_named_default");
        CHECK(is_blue(pixel(px, W, W / 4, H / 2)));
        CHECK(is_blue(pixel(px, W, 3 * W / 4, H / 2)));
    }
    // A material value overrides the default (green), and a texture fills the mask.
    m.shader_params[0] = {0, 1, 0, 0};
    m.shader_textures[0] = red;
    REQUIRE(assets::save_material_file(s.project / "assets" / "glow.vmat", m).ok());
    (void)s.db->refresh();
    auto loaded = assets::load_material_file(s.project / "assets" / "glow.vmat");
    REQUIRE(loaded.ok());
    CHECK(loaded->shader_textures[0] == red);
    cache.evict_materials();
    for (int i = 0; i < 50 && !cache.material(s.material)->shader_textures[0]; ++i) {
        cache.pump();
        cache.evict_materials();
    }
    auto px = frame(cache, "surface_named_texture");
    const std::uint32_t left = pixel(px, W, W / 4, H / 2), right = pixel(px, W, 3 * W / 4, H / 2);
    MESSAGE("left " << std::hex << left << " right " << right);
    // Shifted 10 m along +x: one half shows the clear colour, the other red + green (yellow).
    const auto yellow = [](std::uint32_t p) { return channel(p, 0) > 150 && channel(p, 1) > 150 && channel(p, 2) < 60; };
    CHECK(yellow(left) != yellow(right));
    CHECK((yellow(left) || yellow(right)));
    cache.clear();
}

// ADR-1241: a surface-shader object still out of view has its pipeline created on the frame it is
// first submitted, so turning towards it compiles nothing new (no hitch) and it draws correctly.
TEST_CASE("gpu: pipelines are pre-warmed for submitted draws that are still out of view (ADR-1241)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    ShaderScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    REQUIRE(cache.material(s.material).ok());
    auto& dev = gpu().ctx->device();
    constexpr std::uint32_t W = 96, H = 64;
    const Entity cam = s.camera;
    for (const bool prewarm : {true, false}) {
        CAPTURE(prewarm);
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        auto settings = (*sr)->settings();
        settings.prewarm_pipelines = prewarm;
        (*sr)->set_settings(settings);
        auto target = test::make_target(W, H);
        const auto frame = [&]() {
            s.scene.update_transforms();
            (void)runtime::extract_scene(s.scene, cache, **sr, {});
            auto cmd = dev.begin_commands();
            const auto t0 = std::chrono::steady_clock::now();
            REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            cmd.submit_and_wait();
            return ms;
        };
        // Looking up, away from the floor: it is culled.
        s.scene.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(90));
        const double away = frame();
        CHECK((*sr)->stats().visible == 0);
        CHECK((*sr)->stats().pipelines_prewarmed == (prewarm ? 1u : 0u));
        // Turning to it: drawn with its shader, and with pre-warming nothing is created now.
        s.scene.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
        const double towards = frame();
        CHECK((*sr)->stats().visible == 1);
        CHECK((*sr)->stats().pipelines_prewarmed == 0);
        CHECK((*sr)->stats().surface_shader_draws == 1);
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        CHECK(is_blue(pixel(*px, W, W / 2, H / 2)));
        MESSAGE("prewarm " << prewarm << ": frame away " << away << " ms, first frame in view " << towards << " ms");
        dev.destroy(target);
    }
    cache.clear();
}

// ADR-1653: with asynchronous pipelines a surface shader first seen mid-game does not stall the
// frame on the driver compile: the built-in pipeline draws it until the worker's build is ready.
TEST_CASE("gpu: asynchronous surface pipelines draw the fallback until the build is ready (ADR-1653)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    ShaderScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    REQUIRE(cache.material(s.material).ok());
    auto& dev = gpu().ctx->device();
    constexpr std::uint32_t W = 96, H = 64;
    s.scene.world().get<Transform>(s.camera)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
    for (const bool async : {false, true}) {
        CAPTURE(async);
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        auto settings = (*sr)->settings();
        settings.prewarm_pipelines = false;
        settings.async_pipelines = async;
        (*sr)->set_settings(settings);
        auto target = test::make_target(W, H);
        const auto frame = [&]() {
            s.scene.update_transforms();
            (void)runtime::extract_scene(s.scene, cache, **sr, {});
            auto cmd = dev.begin_commands();
            const auto t0 = std::chrono::steady_clock::now();
            REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            cmd.submit_and_wait();
            return ms;
        };
        const double first = frame();
        CHECK((*sr)->stats().visible == 1);
        const bool threaded = async && dev.async_pipelines();
        CHECK((*sr)->stats().pipelines_pending == (threaded ? 1u : 0u));
        auto first_px = dev.read_texture(target);
        REQUIRE(first_px.ok());
        // The fallback draws the built-in material, not the shader's blue.
        CHECK(is_blue(pixel(*first_px, W, W / 2, H / 2)) == !threaded);
        int frames = 1;
        std::uint32_t installed = 0;
        while (((*sr)->stats().pipelines_pending > 0 || frames == 1) && frames < 5000) {
            if (threaded) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            frame();
            installed += (*sr)->stats().pipelines_async_ready;
            ++frames;
        }
        CHECK((*sr)->stats().pipelines_pending == 0);
        CHECK(installed == (threaded ? 1u : 0u));
        frame();
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        CHECK(is_blue(pixel(*px, W, W / 2, H / 2)));
        MESSAGE("async " << async << ": first frame " << first << " ms, shader drawn after " << frames << " frames");
        dev.destroy(target);
    }
    // A renderer destroyed with a build in flight waits for it and releases it.
    {
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        auto settings = (*sr)->settings();
        settings.prewarm_pipelines = false;
        settings.async_pipelines = true;
        (*sr)->set_settings(settings);
        auto target = test::make_target(W, H);
        s.scene.update_transforms();
        (void)runtime::extract_scene(s.scene, cache, **sr, {});
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
    }
    CHECK(dev.pending_pipelines() == 0);
    cache.clear();
}

// ADR-1282: sampler2DArray slots. Assets get a one-layer default array; engine systems bind
// arrays built on the GPU from separate textures (each layer filtered from the nearest mip,
// missing ones cleared to a fill colour) and can redraw single layers.
TEST_CASE("gpu: surface shader texture arrays are declared, defaulted, built and sampled per layer (ADR-1282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const auto d = render::parse_surface_declarations("uniform sampler2D flat;\n"
                                                      "uniform sampler2DArray layers : hint_default_black;\n"
                                                      "void surface(SurfaceInput i, inout Surface s) {}\n");
    REQUIRE(d.ok());
    REQUIRE(d.textures.size() == 2);
    CHECK_FALSE(d.textures[0].array);
    CHECK(d.textures[1].array);
    CHECK(d.textures[1].slot == 1);
    CHECK(d.textures[1].fallback == render::SurfaceTextureDefault::Black);

    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    ShaderScene s;
    s.write_shader("uniform sampler2DArray layers;\n"
                   "void surface(SurfaceInput i, inout Surface s) {\n"
                   "    s.base_color = texture(layers, vec3(i.mesh_uv, i.params[0].x)).rgb;\n}\n");
    runtime::GpuAssetCache cache(ctx, s.db.get());
    auto mat = cache.material(s.material);
    REQUIRE(mat.ok());
    REQUIRE(mat->surface_shader);
    CHECK(mat->shader_texture_arrays == 1);
    CHECK(mat->shader_textures[0] == ctx.white_array());
    CHECK(is_white(centre(s, cache))); // default array, layer index clamped to its one layer
    if (dev.capabilities().backend == rhi::Backend::GLES) {
        // GLES gets the one-layer default only; building arrays is refused by design.
        const render::TextureArrayLayer one[] = {{{}, {0, 1, 0, 1}}};
        auto refused = render::build_texture_array(ctx, one, 16, true, "gles_layers");
        REQUIRE_FALSE(refused.ok());
        CHECK(refused.error().code == ErrorCode::Unsupported);
        cache.clear();
        return;
    }

    const auto solid_tex = [&](std::uint32_t size, std::uint32_t rgba) {
        auto t = ctx.create_texture(render::make_checker(size, 1, rgba, rgba), {true, true, "solid"});
        REQUIRE(t.ok());
        return t.value();
    };
    const rhi::TextureHandle red = solid_tex(64, 0xff0000ffu), blue = solid_tex(512, 0xffff0000u);
    const render::TextureArrayLayer layers[] = {{red, {}}, {{}, {0, 1, 0, 1}}, {blue, {}}};
    auto arr = render::build_texture_array(ctx, layers, 128, true, "test_layers");
    REQUIRE_MESSAGE(arr.ok(), arr.error().message);
    const rhi::TextureDesc* ad = dev.describe(*arr);
    REQUIRE(ad);
    CHECK(ad->depth_or_layers == 3);
    CHECK(ad->mip_levels == 8);
    CHECK_FALSE(render::build_texture_array(ctx, {}, 128, true, "empty").ok());
    CHECK_FALSE(render::update_texture_array_layer(ctx, red, 0, {}).ok()); // not an array
    CHECK_FALSE(render::update_texture_array_layer(ctx, *arr, 3, {}).ok());

    s.scene.world().remove<MeshRendererComponent>(s.plane);
    const render::GpuMesh* plane = cache.primitive("plane");
    REQUIRE(plane);
    const auto layer_pixel = [&](float layer) {
        auto sr = render::SceneRenderer::create(ctx);
        REQUIRE(sr.ok());
        constexpr std::uint32_t W = 64, H = 64;
        auto target = test::make_target(W, H);
        (void)runtime::extract_scene(s.scene, cache, **sr, {}); // camera only
        render::Material m = *mat;
        m.shader_textures[0] = *arr;
        m.shader_params[0] = {layer, 0, 0, 0};
        (*sr)->submit(*plane, m, s.scene.world_matrix(s.plane));
        auto cmd = dev.begin_commands();
        REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target);
        REQUIRE(px.ok());
        dev.destroy(target);
        return pixel(*px, W, W / 2, H / 2);
    };
    const auto is_red = [](std::uint32_t p) { return channel(p, 0) > 200 && channel(p, 1) < 40 && channel(p, 2) < 40; };
    const auto is_green = [](std::uint32_t p) { return channel(p, 1) > 200 && channel(p, 0) < 40 && channel(p, 2) < 40; };
    CHECK(is_red(layer_pixel(0)));
    CHECK(is_green(layer_pixel(1))); // no texture: the fill colour
    CHECK(is_blue(layer_pixel(2)));  // 512 px source drawn from its 128 px mip
    REQUIRE(render::update_texture_array_layer(ctx, *arr, 1, {red, {}}).ok());
    CHECK(is_red(layer_pixel(1)));
    CHECK(is_blue(layer_pixel(2))); // other layers untouched
    dev.destroy(*arr);
    dev.destroy(red);
    dev.destroy(blue);
    cache.clear();
}
