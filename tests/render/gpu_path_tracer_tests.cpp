// SPDX-License-Identifier: Apache-2.0
// Compute path tracer (ADR-2420): the GPU must reproduce the closed-form scenes and agree with
// the CPU reference tracer, which draws the same random numbers.
#include "gpu_fixture.hpp"

#include "gamut/render/mesh.hpp"
#include "gamut/render/path_tracer.hpp"

#include <cmath>

using namespace gamut;
using namespace gamut::render;
using gamut::test::gpu;
using math::Vec3;

namespace {

LightmapSky uniform_sky(float v) {
    LightmapSky s;
    s.sky = s.horizon = s.ground = Vec3{v};
    s.intensity = 1.0f;
    return s;
}

PathTraceSettings view(std::uint32_t size) {
    PathTraceSettings s;
    s.width = s.height = size;
    s.camera.position = {0.5f, 2.5f, 4.0f};
    s.camera.target = {0, 0.5f, 0};
    s.camera.fov_y = 0.9f;
    return s;
}

double mean_abs_diff(const ImageF& a, const ImageF& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) sum += std::fabs(a.pixels[i] - b.pixels[i]);
    return sum / static_cast<double>(a.pixels.size());
}

double mean(const ImageF& a) {
    double sum = 0;
    for (std::size_t i = 0; i < a.pixels.size(); i += 4) sum += a.pixels[i] + a.pixels[i + 1] + a.pixels[i + 2];
    return sum / static_cast<double>(a.width * a.height * 3);
}

} // namespace

TEST_CASE("gpu path trace: closed-form scenes come out exactly") {
    GAMUT_REQUIRE_COMPUTE_OR_SKIP();
    auto pt = GpuPathTracer::create(*gpu().device);
    REQUIRE(pt.ok());

    const MeshData cube = make_cube({2, 2, 2});
    LightmapScene scene;
    LightmapInstance box{&cube};
    box.albedo = Vec3{0.5f};
    box.emissive = Vec3{0.2f};
    scene.instances.push_back(box);
    scene.sky = uniform_sky(10.0f);
    PathTraceSettings s;
    s.width = s.height = 8;
    s.bounces = 4;
    s.camera.position = {0.3f, 0.1f, -0.2f};
    s.camera.target = {1, 0.4f, 0.5f};
    REQUIRE(pt.value()->upload(scene, s).ok());
    REQUIRE(pt.value()->accumulate(3).ok());
    auto img = pt.value()->image();
    REQUIRE(img.ok());
    const float expect = 0.2f * (1.0f - std::pow(0.5f, 5.0f)) / 0.5f;
    for (std::size_t i = 0; i < img.value().pixels.size(); i += 4)
        CHECK(img.value().pixels[i] == doctest::Approx(expect).epsilon(1e-4));

    LightmapScene empty;
    empty.sky = uniform_sky(0.3f);
    REQUIRE(pt.value()->upload(empty, s).ok());
    REQUIRE(pt.value()->accumulate(1).ok());
    auto sky = pt.value()->image();
    REQUIRE(sky.ok());
    CHECK(sky.value().at(3, 3).x == doctest::Approx(0.3f));
}

TEST_CASE("gpu path trace: matches the CPU tracer and accumulates progressively") {
    GAMUT_REQUIRE_COMPUTE_OR_SKIP();
    auto created = GpuPathTracer::create(*gpu().device);
    REQUIRE(created.ok());
    GpuPathTracer& pt = *created.value();

    const MeshData floor_mesh = make_plane({6, 6}, 2);
    const MeshData cube = make_cube({0.5f, 0.5f, 0.5f});
    const MeshData sphere = make_uv_sphere(0.4f, 16, 12);
    LightmapScene scene;
    LightmapInstance floor{&floor_mesh};
    floor.albedo = {0.7f, 0.7f, 0.7f};
    floor.specular = Vec3{0.04f};
    floor.roughness = 0.4f;
    scene.instances.push_back(floor);
    LightmapInstance block{&cube, math::Mat4::translation({-0.6f, 0.5f, 0})};
    block.albedo = {0.8f, 0.2f, 0.2f};
    scene.instances.push_back(block);
    LightmapInstance ball{&sphere, math::Mat4::translation({0.8f, 0.4f, 0.3f})};
    ball.albedo = {0.2f, 0.3f, 0.8f};
    ball.emissive = {0.1f, 0.1f, 0.0f};
    ball.specular = {0.9f, 0.6f, 0.3f}; // a copper-like GGX metal (ADR-2422)
    ball.roughness = 0.3f;
    scene.instances.push_back(ball);
    LightmapLight sun;
    sun.type = LightmapLight::Type::Directional;
    sun.direction = math::normalize(Vec3{-0.4f, -1.0f, -0.3f});
    sun.radiance = Vec3{1.5f};
    scene.lights.push_back(sun);
    LightmapLight point;
    point.type = LightmapLight::Type::Point;
    point.position = {0.5f, 1.8f, 1.0f};
    point.radiance = {3, 2, 1};
    point.range = 6.0f;
    scene.lights.push_back(point);
    LightmapLight area;
    area.type = LightmapLight::Type::Area;
    area.position = {0, 3, 0};
    area.direction = {0, -1, 0};
    area.right = {1, 0, 0};
    area.width = area.height = 1.0f;
    area.radiance = Vec3{4.0f};
    area.range = 8.0f;
    scene.lights.push_back(area);
    scene.sky.intensity = 0.5f;

    PathTraceSettings s = view(32);
    s.samples = 16;
    REQUIRE(pt.upload(scene, s).ok());
    CHECK(pt.stats().triangles > 0);
    REQUIRE(pt.accumulate(16).ok());
    CHECK(pt.samples() == 16);
    ImageF gpu_var, cpu_var;
    auto gpu16 = pt.image(&gpu_var);
    REQUIRE(gpu16.ok());
    auto cpu16 = path_trace_cpu(scene, s, nullptr, nullptr, &cpu_var);
    REQUIRE(cpu16.ok());
    // Both tracers report the same per-pixel variance of the mean luminance (ADR-2433).
    CHECK(gpu_var.pixels[3] == 16.0f);
    CHECK(cpu_var.pixels[3] == 16.0f);
    double var_mean = 0;
    for (std::size_t i = 0; i < cpu_var.pixels.size(); i += 4) var_mean += cpu_var.pixels[i];
    var_mean /= static_cast<double>(cpu_var.width * cpu_var.height);
    CHECK(var_mean > 0.0);
    CHECK(mean_abs_diff(gpu_var, cpu_var) < 0.01 * var_mean + 1e-7);
    // Same random numbers, same maths: only float rounding differs, which can flip the odd
    // grazing path, so compare the image as a whole.
    const double diff = mean_abs_diff(gpu16.value(), cpu16.value());
    MESSAGE("GPU vs CPU mean |diff| " << diff << " (image mean " << mean(cpu16.value()) << ")");
    CHECK(diff < 0.01 * std::max(mean(cpu16.value()), 0.05));
    CHECK(mean(gpu16.value()) > 0.02);

    // Two passes of 8 are the same estimate as one pass of 16.
    pt.reset();
    CHECK(pt.samples() == 0);
    REQUIRE(pt.accumulate(8).ok());
    REQUIRE(pt.accumulate(8).ok());
    auto split = pt.image();
    REQUIRE(split.ok());
    CHECK(mean_abs_diff(split.value(), gpu16.value()) < 1e-5);

    // Moving the camera clears the image; the size cannot change without a new upload.
    PathTraceSettings moved = s;
    moved.camera.position = {-2, 2, 3};
    REQUIRE(pt.set_view(moved).ok());
    CHECK(pt.samples() == 0);
    PathTraceSettings bigger = s;
    bigger.width = 64;
    CHECK_FALSE(pt.set_view(bigger).ok());
    CHECK_FALSE(pt.accumulate(0).ok());
}

TEST_CASE("gpu path trace: HDR skies and albedo textures match the CPU tracer (ADR-2424)") {
    GAMUT_REQUIRE_COMPUTE_OR_SKIP();
    auto created = GpuPathTracer::create(*gpu().device);
    REQUIRE(created.ok());
    GpuPathTracer& pt = *created.value();

    // A checkerboard floor (red and white texels, tiled twice by uv wrap) under an HDR sky whose
    // radiance varies with direction, with a bright patch the analytic gradient cannot express.
    Image checker;
    checker.width = checker.height = 4;
    checker.pixels.resize(4 * 4 * 4);
    for (std::uint32_t y = 0; y < 4; ++y)
        for (std::uint32_t x = 0; x < 4; ++x) {
            std::uint8_t* p = &checker.pixels[(y * 4 + x) * 4];
            const bool red = ((x + y) & 1u) != 0;
            p[0] = 230;
            p[1] = red ? 20 : 230;
            p[2] = red ? 20 : 230;
            p[3] = 255;
        }
    MeshData floor_mesh = make_plane({6, 6}, 2);
    for (auto& v : floor_mesh.vertices) v.uv = v.uv * 2.0f;
    const MeshData cube = make_cube({0.5f, 0.5f, 0.5f});
    LightmapScene scene;
    LightmapInstance floor{&floor_mesh};
    floor.albedo = Vec3{1.0f};
    floor.albedo_texture = &checker;
    scene.instances.push_back(floor);
    LightmapInstance block{&cube, math::Mat4::translation({0, 0.5f, 0})};
    block.albedo = Vec3{0.6f};
    block.albedo_texture = &checker; // shared image: uploaded once
    scene.instances.push_back(block);
    scene.sky.intensity = 0.8f;
    scene.sky.radiance = [](Vec3 d) {
        const Vec3 base = Vec3{0.2f, 0.3f, 0.6f} * (0.5f + 0.5f * d.y);
        return d.x > 0.6f && d.y > 0.4f ? base + Vec3{20.0f, 18.0f, 12.0f} : base;
    };

    PathTraceSettings s = view(32);
    s.samples = 8;
    REQUIRE(pt.upload(scene, s).ok());
    CHECK(pt.stats().textures == 1);
    CHECK(pt.stats().mean_colour_textures == 0);
    REQUIRE(pt.accumulate(8).ok());
    auto g = pt.image();
    REQUIRE(g.ok());
    auto c = path_trace_cpu(scene, s);
    REQUIRE(c.ok());
    const double diff = mean_abs_diff(g.value(), c.value());
    MESSAGE("GPU vs CPU mean |diff| " << diff << " (image mean " << mean(c.value()) << ")");
    CHECK(diff < 0.01 * std::max(mean(c.value()), 0.05));

    // The texture shows: the floor is not a uniform colour (a mean-colour stand-in would be).
    double red_bias = 0;
    for (std::size_t i = 0; i < g.value().pixels.size(); i += 4)
        red_bias = std::max(red_bias, static_cast<double>(g.value().pixels[i] - g.value().pixels[i + 1]));
    CHECK(red_bias > 0.05);
}

TEST_CASE("gpu path trace: glass matches the CPU tracer (ADR-2441)") {
    GAMUT_REQUIRE_COMPUTE_OR_SKIP();
    auto created = GpuPathTracer::create(*gpu().device);
    REQUIRE(created.ok());
    const MeshData floor_mesh = make_plane({6, 6}, 2);
    const MeshData sphere = make_uv_sphere(0.5f, 24, 16);
    const MeshData cube = make_cube({0.3f, 0.3f, 0.3f});
    LightmapScene scene;
    LightmapInstance floor{&floor_mesh};
    floor.albedo = {0.7f, 0.7f, 0.7f};
    scene.instances.push_back(floor);
    LightmapInstance ball{&sphere, math::Mat4::translation({0, 0.5f, 0})};
    ball.albedo = {0.9f, 1.0f, 0.95f};
    ball.transmission = 1.0f;
    ball.ior = 1.5f;
    scene.instances.push_back(ball);
    LightmapInstance frosted{&cube, math::Mat4::translation({-0.9f, 0.3f, 0.2f})};
    frosted.albedo = {0.8f, 0.3f, 0.2f};
    frosted.transmission = 0.5f; // half glass, half painted
    scene.instances.push_back(frosted);
    LightmapLight sun;
    sun.type = LightmapLight::Type::Directional;
    sun.direction = math::normalize(Vec3{-0.3f, -1.0f, -0.4f});
    sun.radiance = Vec3{2.0f};
    scene.lights.push_back(sun);
    scene.sky.intensity = 0.6f;
    PathTraceSettings s = view(32);
    s.samples = 8;
    s.bounces = 8;
    REQUIRE(created.value()->upload(scene, s).ok());
    REQUIRE(created.value()->accumulate(8).ok());
    auto g = created.value()->image();
    REQUIRE(g.ok());
    auto c = path_trace_cpu(scene, s);
    REQUIRE(c.ok());
    const double diff = mean_abs_diff(g.value(), c.value());
    MESSAGE("GPU vs CPU mean |diff| " << diff << " (image mean " << mean(c.value()) << ")");
    CHECK(diff < 0.01 * std::max(mean(c.value()), 0.05));
}

TEST_CASE("gpu path trace: HDR sky importance sampling matches the CPU tracer (ADR-2444)") {
    GAMUT_REQUIRE_COMPUTE_OR_SKIP();
    auto created = GpuPathTracer::create(*gpu().device);
    REQUIRE(created.ok());
    const MeshData floor_mesh = make_plane({8, 8}, 2);
    const MeshData sphere = make_uv_sphere(0.5f, 24, 16);
    LightmapScene scene;
    LightmapInstance floor{&floor_mesh};
    floor.albedo = {0.6f, 0.6f, 0.6f};
    scene.instances.push_back(floor);
    LightmapInstance ball{&sphere, math::Mat4::translation({0, 0.5f, 0})};
    ball.albedo = {0.8f, 0.4f, 0.3f};
    ball.specular = Vec3{0.04f};
    ball.roughness = 0.4f;
    scene.instances.push_back(ball);
    const Vec3 sun = math::normalize(Vec3{0.4f, 1.0f, 0.3f});
    scene.sky.radiance = [sun](Vec3 d) { return math::dot(d, sun) > 0.999f ? Vec3{400.0f} : Vec3{0.3f, 0.4f, 0.6f}; };
    PathTraceSettings s = view(32);
    s.samples = 8;
    s.bounces = 3;
    REQUIRE(created.value()->upload(scene, s).ok());
    REQUIRE(created.value()->accumulate(8).ok());
    auto g = created.value()->image();
    REQUIRE(g.ok());
    auto c = path_trace_cpu(scene, s);
    REQUIRE(c.ok());
    const double diff = mean_abs_diff(g.value(), c.value());
    MESSAGE("GPU vs CPU mean |diff| " << diff << " (image mean " << mean(c.value()) << ")");
    CHECK(diff < 0.01 * std::max(mean(c.value()), 0.05));
}
