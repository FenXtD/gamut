// SPDX-License-Identifier: Apache-2.0
// Reference path tracer on the CPU (ADR-2420): closed-form scenes it must reproduce exactly,
// lights against their formulas, shadows, thread independence and convergence.
#include "gamut/core/jobs.hpp"
#include "gamut/render/mesh.hpp"
#include "gamut/render/path_tracer.hpp"

#include "doctest.h"

#include <cmath>
#include <limits>
#include <ostream>

using namespace gamut;
using namespace gamut::render;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr double kPiD = 3.14159265358979323846;

LightmapSky uniform_sky(float v) {
    LightmapSky s;
    s.sky = s.horizon = s.ground = Vec3{v};
    s.intensity = 1.0f;
    return s;
}

PathTraceSettings looking_down(std::uint32_t size = 16, std::uint32_t samples = 4) {
    PathTraceSettings s;
    s.width = s.height = size;
    s.samples = samples;
    s.camera.position = {0, 3, 0};
    s.camera.target = {0, 0, 0};
    s.camera.up = {0, 0, -1};
    s.camera.fov_y = 0.5f;
    return s;
}

double mean_red(const ImageF& img) {
    double sum = 0;
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) sum += img.pixels[i];
    return sum / static_cast<double>(img.width * img.height);
}

} // namespace

TEST_CASE("path trace: an open plane under a uniform sky reflects albedo times the sky exactly") {
    const MeshData plane = make_plane({400, 400}, 1);
    LightmapScene scene;
    LightmapInstance floor{&plane};
    floor.albedo = Vec3{0.5f};
    scene.instances.push_back(floor);
    scene.sky = uniform_sky(0.5f);
    auto img = path_trace_cpu(scene, looking_down());
    REQUIRE(img.ok());
    // Every bounce ray from an up-facing plane leaves to the sky, so each sample is exactly
    // 0.5 x 0.5 (no variance at all).
    for (std::size_t i = 0; i < img.value().pixels.size(); i += 4) {
        CHECK(img.value().pixels[i] == doctest::Approx(0.25f).epsilon(1e-5));
        CHECK(img.value().pixels[i + 3] == 1.0f);
    }
}

TEST_CASE("path trace: a closed emissive box sums the geometric series of its bounces") {
    // Inside a closed box every ray hits a wall, so with emission E and albedo a the radiance
    // after B bounces is E (1 - a^(B+1)) / (1 - a) for every sample.
    const MeshData cube = make_cube({2, 2, 2});
    LightmapScene scene;
    LightmapInstance box{&cube};
    box.albedo = Vec3{0.5f};
    box.emissive = Vec3{0.2f};
    scene.instances.push_back(box);
    scene.sky = uniform_sky(10.0f); // must never be seen
    for (std::uint32_t bounces : {0u, 1u, 4u}) {
        PathTraceSettings s;
        s.width = s.height = 8;
        s.samples = 2;
        s.bounces = bounces;
        s.camera.position = {0.3f, 0.1f, -0.2f};
        s.camera.target = {1, 0.4f, 0.5f};
        auto img = path_trace_cpu(scene, s);
        REQUIRE(img.ok());
        const float expect = 0.2f * (1.0f - std::pow(0.5f, static_cast<float>(bounces + 1))) / 0.5f;
        for (std::size_t i = 0; i < img.value().pixels.size(); i += 4)
            CHECK(img.value().pixels[i] == doctest::Approx(expect).epsilon(1e-4));
    }
}

TEST_CASE("path trace: lights match their formulas and cast shadows") {
    const MeshData plane = make_plane({400, 400}, 1);
    LightmapScene scene;
    LightmapInstance floor{&plane};
    floor.albedo = Vec3{0.6f};
    scene.instances.push_back(floor);
    scene.sky = uniform_sky(0.0f);
    PathTraceSettings s = looking_down(9, 1);
    s.bounces = 0;
    s.camera.fov_y = 0.01f; // every pixel sees the origin

    SUBCASE("sun straight down") {
        LightmapLight sun;
        sun.type = LightmapLight::Type::Directional;
        sun.direction = {0, -1, 0};
        sun.radiance = Vec3{2.0f};
        scene.lights.push_back(sun);
        auto img = path_trace_cpu(scene, s);
        REQUIRE(img.ok());
        CHECK(img.value().at(4, 4).x == doctest::Approx(0.6f * 2.0f / kPi).epsilon(1e-4));
    }
    SUBCASE("point light above, with the shader's falloff") {
        LightmapLight point;
        point.type = LightmapLight::Type::Point;
        point.position = {0, 2, 0};
        point.radiance = Vec3{5.0f};
        point.range = 10.0f;
        scene.lights.push_back(point);
        auto img = path_trace_cpu(scene, s);
        REQUIRE(img.ok());
        const float r = 2.0f / 10.0f, f = 1.0f - r * r * r * r;
        const float expect = 0.6f / kPi * 5.0f * f * f / (4.0f + 1.0f);
        CHECK(img.value().at(4, 4).x == doctest::Approx(expect).epsilon(1e-3));
    }
    SUBCASE("a box between the sun and the floor shadows it") {
        LightmapLight sun;
        sun.type = LightmapLight::Type::Directional;
        sun.direction = {0, -1, 0};
        sun.radiance = Vec3{2.0f};
        scene.lights.push_back(sun);
        const MeshData cube = make_cube({0.5f, 0.05f, 0.5f});
        LightmapInstance blocker{&cube, math::Mat4::translation({0, 2.5f, 0})};
        scene.instances.push_back(blocker);
        s.camera.position = {0, 2, 0}; // below the blocker, looking at the floor
        auto img = path_trace_cpu(scene, s);
        REQUIRE(img.ok());
        CHECK(img.value().at(4, 4).x == doctest::Approx(0.0f));
        scene.lights[0].cast_shadows = false;
        auto lit = path_trace_cpu(scene, s);
        REQUIRE(lit.ok());
        CHECK(lit.value().at(4, 4).x == doctest::Approx(0.6f * 2.0f / kPi).epsilon(1e-4));
    }
}

namespace {

// A Cornell-style room: white floor, ceiling and back, red and green side walls, a box, an area
// light under the ceiling and a dim sky through the open front.
struct Room {
    MeshData wall = make_plane({4, 4}, 1);
    MeshData block = make_cube({0.5f, 0.8f, 0.5f});
    LightmapScene scene;
    Room() {
        using math::Mat4;
        auto add = [&](const MeshData* m, Mat4 model, Vec3 albedo) {
            LightmapInstance i{m, model};
            i.albedo = albedo;
            scene.instances.push_back(i);
        };
        const math::Quat rx = math::Quat::axis_angle({1, 0, 0}, kPi * 0.5f);
        const math::Quat rz = math::Quat::axis_angle({0, 0, 1}, kPi * 0.5f);
        add(&wall, Mat4::identity(), Vec3{0.75f});
        add(&wall, Mat4::translation({0, 4, 0}), Vec3{0.75f});
        add(&wall, Mat4::translation({0, 2, -2}) * Mat4::rotation(rx), Vec3{0.75f});
        add(&wall, Mat4::translation({-2, 2, 0}) * Mat4::rotation(rz), {0.7f, 0.1f, 0.1f});
        add(&wall, Mat4::translation({2, 2, 0}) * Mat4::rotation(rz), {0.1f, 0.7f, 0.1f});
        add(&block, Mat4::translation({0.6f, 0.8f, -0.5f}), Vec3{0.7f});
        LightmapLight area;
        area.type = LightmapLight::Type::Area;
        area.position = {0, 3.95f, 0};
        area.direction = {0, -1, 0};
        area.right = {1, 0, 0};
        area.width = area.height = 1.0f;
        area.radiance = Vec3{12.0f};
        area.range = 12.0f;
        scene.lights.push_back(area);
        scene.sky = uniform_sky(0.05f);
    }
    static PathTraceSettings view(std::uint32_t size, std::uint32_t samples) {
        PathTraceSettings s;
        s.width = s.height = size;
        s.samples = samples;
        s.camera.position = {0, 2, 6};
        s.camera.target = {0, 2, 0};
        s.camera.fov_y = 0.75f;
        return s;
    }
};

double rmse(const ImageF& a, const ImageF& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i)
        if (i % 4 != 3) sum += (a.pixels[i] - b.pixels[i]) * (a.pixels[i] - b.pixels[i]);
    return std::sqrt(sum / static_cast<double>(a.width * a.height * 3));
}

} // namespace

TEST_CASE("path trace: a room render does not depend on the thread count and converges") {
    Room room;
    jobs::JobSystem js(2);
    PathTraceStats stats;
    auto single = path_trace_cpu(room.scene, Room::view(24, 8));
    auto threaded = path_trace_cpu(room.scene, Room::view(24, 8), &js, &stats);
    REQUIRE(single.ok());
    REQUIRE(threaded.ok());
    CHECK(single.value().pixels == threaded.value().pixels);
    CHECK(stats.samples == 8);
    CHECK(stats.triangles == 5 * 2 + 12);
    CHECK(stats.nodes >= 1);

    // Colour bleeding: the red wall's side of the floor is redder than the green wall's.
    auto ref = path_trace_cpu(room.scene, Room::view(24, 256), &js);
    REQUIRE(ref.ok());
    const math::Vec4 left = ref.value().at(4, 21), right = ref.value().at(19, 21);
    CHECK(left.x / std::max(left.y, 1e-4f) > right.x / std::max(right.y, 1e-4f));
    CHECK(mean_red(ref.value()) > 0.01);

    // Error against the 256-sample reference falls roughly as 1 / sqrt(samples).
    auto few = path_trace_cpu(room.scene, Room::view(24, 4), &js);
    auto more = path_trace_cpu(room.scene, Room::view(24, 64), &js);
    REQUIRE(few.ok());
    REQUIRE(more.ok());
    const double e4 = rmse(few.value(), ref.value()), e64 = rmse(more.value(), ref.value());
    MESSAGE("RMSE 4 spp " << e4 << ", 64 spp " << e64);
    CHECK(e64 < e4 * 0.45);
}

TEST_CASE("path trace: bad input fails or is skipped instead of crashing") {
    LightmapScene empty;
    empty.sky = uniform_sky(0.3f);
    PathTraceSettings s = looking_down(4, 1);
    auto sky_only = path_trace_cpu(empty, s);
    REQUIRE(sky_only.ok());
    CHECK(sky_only.value().at(1, 1).x == doctest::Approx(0.3f));
    s.width = 0;
    CHECK_FALSE(path_trace_cpu(empty, s).ok());

    MeshData broken = make_cube();
    broken.indices.push_back(999); // a triangle with an out-of-range index
    broken.indices.push_back(0);
    broken.indices.push_back(1);
    broken.vertices[0].position.x = std::numeric_limits<float>::quiet_NaN(); // and a NaN vertex
    LightmapScene scene;
    scene.instances.push_back({&broken});
    scene.instances.push_back({nullptr});
    const PathTraceGeometry geo = build_path_trace_geometry(scene);
    CHECK(geo.triangles.size() < 12);
    for (const auto& t : geo.triangles) CHECK(std::isfinite(t.v0.x));
    auto img = path_trace_cpu(scene, looking_down(4, 1));
    REQUIRE(img.ok());
    for (float v : img.value().pixels) CHECK(std::isfinite(v));
}

TEST_CASE("path trace: the random stream is the PCG hash") {
    // Reference values of Jarzynski & Olano's pcg_hash, which path_trace.comp also uses.
    CHECK(path_trace_hash(0u) == 129708002u);
    CHECK(path_trace_hash(1u) != path_trace_hash(2u));
}

// --- GGX materials (ADR-2422) ----------------------------------------------------------------

namespace {

// The specular lobe exactly as the tracer evaluates it, for quadrature in the tests.
float ggx_spec(float ndl, float ndv, float ndh, float vdh, float alpha, float f0) {
    const float a2 = alpha * alpha;
    const float dd = ndh * ndh * (a2 - 1.0f) + 1.0f;
    const float d = a2 / (kPi * dd * dd);
    const float vis = 0.5f / (ndl * std::sqrt(ndv * ndv * (1 - a2) + a2) + ndv * std::sqrt(ndl * ndl * (1 - a2) + a2));
    const float m = 1.0f - vdh;
    return (f0 + (1.0f - f0) * m * m * m * m * m) * d * vis;
}

// Directional albedo of the lobe for a view straight down the normal (midpoint quadrature).
double ggx_albedo_normal(float alpha, float f0) {
    const int nt = 4000;
    double sum = 0;
    for (int i = 0; i < nt; ++i) {
        const double th = (i + 0.5) / nt * (kPi * 0.5);
        const float ndl = static_cast<float>(std::cos(th));
        const float ndh = static_cast<float>(std::cos(th * 0.5)); // h halves the angle to n = v
        sum += ggx_spec(ndl, 1.0f, ndh, ndh, alpha, f0) * ndl * std::sin(th) * (kPi * 0.5 / nt) * 2.0 * kPi;
    }
    return sum;
}

} // namespace

TEST_CASE("path trace ggx: a sun highlight seen along the normal matches the lobe exactly") {
    const MeshData plane = make_plane({400, 400}, 1);
    LightmapScene scene;
    LightmapInstance floor{&plane};
    floor.albedo = Vec3{0.5f};
    floor.specular = Vec3{0.2f};
    floor.roughness = 0.5f;
    scene.instances.push_back(floor);
    scene.sky = uniform_sky(0.0f);
    LightmapLight sun;
    sun.type = LightmapLight::Type::Directional;
    sun.direction = {0, -1, 0};
    sun.radiance = Vec3{2.0f};
    scene.lights.push_back(sun);
    PathTraceSettings s = looking_down(9, 1);
    s.bounces = 0;
    s.camera.fov_y = 0.001f;
    auto img = path_trace_cpu(scene, s);
    REQUIRE(img.ok());
    // v = l = n = h: D = 1 / (pi alpha^2), the visibility term is 1/4 and F = F0.
    const float alpha = 0.25f;
    const float expect = 2.0f * (0.8f * 0.5f / kPi + 0.2f / (kPi * alpha * alpha) * 0.25f);
    CHECK(img.value().at(4, 4).x == doctest::Approx(expect).epsilon(2e-3));
}

TEST_CASE("path trace ggx: importance sampling reflects the sky by the lobe's integral") {
    // Under a uniform sky every bounce escapes, so the mean is sky x (kd albedo + lobe albedo);
    // the lobe albedo comes from quadrature, the image from the tracer's mixed lobe sampling.
    const MeshData plane = make_plane({400, 400}, 1);
    for (float rough : {0.2f, 0.5f, 1.0f}) {
        for (float f0 : {0.04f, 1.0f}) {
            LightmapScene scene;
            LightmapInstance floor{&plane};
            floor.albedo = Vec3{f0 < 0.5f ? 0.5f : 0.0f};
            floor.specular = Vec3{f0};
            floor.roughness = rough;
            scene.instances.push_back(floor);
            scene.sky = uniform_sky(1.0f);
            PathTraceSettings s = looking_down(16, 256);
            s.camera.fov_y = 0.001f;
            s.bounces = 1;
            auto img = path_trace_cpu(scene, s);
            REQUIRE(img.ok());
            const double expect = (1.0 - f0) * floor.albedo.x + ggx_albedo_normal(rough * rough, f0);
            const double got = mean_red(img.value());
            MESSAGE("roughness " << rough << " F0 " << f0 << ": traced " << got << " quadrature " << expect);
            CHECK(got == doctest::Approx(expect).epsilon(0.02));
            CHECK(got <= 1.0 + 1e-3); // never more energy than arrives
        }
    }
}

TEST_CASE("path trace ggx: a smooth metal mirrors what is in front of it") {
    // A mirror floor reflects a red emissive ceiling into the camera; a matte floor does not
    // tint, it shows the dim ambient.
    const MeshData plane = make_plane({400, 400}, 1);
    const MeshData panel = make_plane({400, 400}, 1);
    for (bool mirror : {true, false}) {
        LightmapScene scene;
        LightmapInstance floor{&plane};
        floor.albedo = Vec3{mirror ? 0.0f : 0.5f};
        floor.specular = Vec3{mirror ? 1.0f : 0.0f};
        floor.roughness = 0.02f;
        scene.instances.push_back(floor);
        LightmapInstance ceiling{&panel, math::Mat4::translation({0, 5, 0})};
        ceiling.albedo = Vec3{0.0f};
        ceiling.emissive = {0.8f, 0.0f, 0.0f};
        scene.instances.push_back(ceiling);
        scene.sky = uniform_sky(0.0f);
        PathTraceSettings s = looking_down(8, 16);
        s.bounces = 1;
        auto img = path_trace_cpu(scene, s);
        REQUIRE(img.ok());
        const math::Vec4 c = img.value().at(4, 4);
        if (mirror) CHECK(c.x == doctest::Approx(0.8f).epsilon(0.03));
        else CHECK(c.x == doctest::Approx(0.4f).epsilon(0.03)); // albedo x emitted radiance
        CHECK(c.y == doctest::Approx(0.0f));
    }
}

TEST_CASE("path trace ggx: bad material values are clamped") {
    const MeshData plane = make_plane({400, 400}, 1);
    LightmapScene scene;
    LightmapInstance floor{&plane};
    floor.specular = {std::numeric_limits<float>::quiet_NaN(), 5.0f, -1.0f};
    floor.roughness = -3.0f;
    scene.instances.push_back(floor);
    scene.sky = uniform_sky(1.0f);
    auto img = path_trace_cpu(scene, looking_down(4, 4));
    REQUIRE(img.ok());
    for (float v : img.value().pixels) {
        CHECK(std::isfinite(v));
        CHECK(v <= 1.0f + 1e-3f);
    }
}

TEST_CASE("path trace display: exposure, ACES and sRGB to 8 bits") {
    ImageF img;
    img.width = 4;
    img.height = 1;
    img.pixels = {0, 0, 0, 1, 1, 1, 1, 1, 100, 0.5f, std::numeric_limits<float>::quiet_NaN(), 1, -1, 0.214f, 0.0031308f, 1};
    const Image none = path_trace_display(img, 0.0f, false);
    REQUIRE(none.pixels.size() == 16);
    CHECK(none.pixels[0] == 0);
    CHECK(none.pixels[4] == 255);
    CHECK(none.pixels[8] == 255);   // clamped
    CHECK(none.pixels[10] == 0);    // NaN is black
    CHECK(none.pixels[12] == 0);    // negative is black
    CHECK(none.pixels[13] == 127);  // 0.214 linear is about half in sRGB
    CHECK(none.pixels[15] == 255);
    const Image aces = path_trace_display(img, 0.0f, true);
    CHECK(aces.pixels[4] < 255);    // the curve rolls off 1.0
    CHECK(aces.pixels[4] > 200);
    CHECK(aces.pixels[8] == 255);   // and saturates by 100
    const Image brighter = path_trace_display(img, 1.0f, false);
    CHECK(brighter.pixels[13] > none.pixels[13]);
}

TEST_CASE("path trace: an HDR sky is read from its equirect table (ADR-2424)") {
    LightmapScene empty;
    empty.sky.intensity = 2.0f;
    empty.sky.radiance = [](Vec3 d) { return Vec3{1.0f + d.x, 1.0f + d.y, 1.0f - d.z}; };
    PathTraceSettings s;
    s.width = s.height = 64;
    s.samples = 1;
    s.camera.position = {0, 0, 0};
    s.camera.target = {0.3f, 0.2f, -1.0f};
    s.camera.fov_y = 0.05f;
    auto img = path_trace_cpu(empty, s);
    REQUIRE(img.ok());
    // Nearest lookup in a 256x128 table: within one texel (~1.4 degrees) of the function.
    const Vec3 centre = math::normalize(Vec3{0.3f, 0.2f, -1.0f});
    const math::Vec4 px = img.value().at(32, 32);
    const Vec3 expect = Vec3{1.0f + centre.x, 1.0f + centre.y, 1.0f - centre.z} * 2.0f;
    CHECK(px.x == doctest::Approx(expect.x).epsilon(0.08));
    CHECK(px.y == doctest::Approx(expect.y).epsilon(0.08));
    CHECK(px.z == doctest::Approx(expect.z).epsilon(0.08));

    // A sky that returns NaN reads as black rather than poisoning the image.
    empty.sky.radiance = [](Vec3) { return Vec3{std::nanf("")}; };
    auto dark = path_trace_cpu(empty, s);
    REQUIRE(dark.ok());
    CHECK(dark.value().at(3, 3).x == 0.0f);
}

namespace {

ImageF flat_image(std::uint32_t w, std::uint32_t h, Vec3 v, float a = 1.0f) {
    ImageF im;
    im.width = w;
    im.height = h;
    im.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < im.pixels.size(); i += 4) {
        im.pixels[i] = v.x;
        im.pixels[i + 1] = v.y;
        im.pixels[i + 2] = v.z;
        im.pixels[i + 3] = a;
    }
    return im;
}

double image_rmse(const ImageF& a, const ImageF& b) {
    double s = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.pixels.size(); i += 4)
        for (int c = 0; c < 3; ++c, ++n) {
            const double d = a.pixels[i + c] - b.pixels[i + c];
            s += d * d;
        }
    return std::sqrt(s / static_cast<double>(n));
}

} // namespace

TEST_CASE("path trace denoise: flat input stays flat, bad input is refused (ADR-2433)") {
    PathTraceAovs aovs{flat_image(16, 8, Vec3{0.5f}), flat_image(16, 8, Vec3{0, 1, 0}, 3.0f)};
    const ImageF flat = flat_image(16, 8, Vec3{0.3f, 0.2f, 0.1f});
    auto out = path_trace_denoise(flat, aovs);
    REQUIRE(out.ok());
    for (std::size_t i = 0; i < out.value().pixels.size(); i += 4) {
        CHECK(out.value().pixels[i] == doctest::Approx(0.3f).epsilon(1e-5));
        CHECK(out.value().pixels[i + 2] == doctest::Approx(0.1f).epsilon(1e-5));
    }
    CHECK_FALSE(path_trace_denoise(flat_image(8, 8, Vec3{1}), aovs).ok());
    CHECK_FALSE(path_trace_denoise(ImageF{}, aovs).ok());
    PathTraceDenoiseSettings bad;
    bad.iterations = 9;
    CHECK_FALSE(path_trace_denoise(flat, aovs, nullptr, bad).ok());
    bad = {};
    bad.sigma_luminance = 0.0f;
    CHECK_FALSE(path_trace_denoise(flat, aovs, nullptr, bad).ok());
}

TEST_CASE("path trace denoise: albedo and depth edges stay sharp (ADR-2433)") {
    constexpr std::uint32_t w = 32, h = 16;
    PathTraceAovs aovs{flat_image(w, h, Vec3{0.8f}), flat_image(w, h, Vec3{0, 0, 1}, 5.0f)};
    ImageF noisy = flat_image(w, h, Vec3{0});
    std::uint32_t state = 7;
    auto rnd = [&] {
        state = path_trace_hash(state);
        return static_cast<float>(state >> 8) / 16777216.0f;
    };
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t i = (y * w + x) * 4;
            const bool left = x < w / 2;
            // Left half: a dark albedo; top half: twice as far away and ten times brighter light.
            const float albedo = left ? 0.2f : 0.8f;
            const bool far = y < h / 2;
            for (int c = 0; c < 3; ++c) aovs.albedo.pixels[i + c] = albedo;
            aovs.normal.pixels[i + 3] = far ? 10.0f : 5.0f;
            const float light = far ? 2.0f : 0.2f;
            for (int c = 0; c < 3; ++c) noisy.pixels[i + c] = albedo * light * (0.5f + rnd());
        }
    auto out = path_trace_denoise(noisy, aovs);
    REQUIRE(out.ok());
    // Next to both edges every pixel keeps its own side's mean, within the leftover noise.
    for (std::uint32_t y : {h / 2 - 1, h / 2})
        for (std::uint32_t x : {w / 2 - 1, w / 2}) {
            const float expect = (x < w / 2 ? 0.2f : 0.8f) * (y < h / 2 ? 2.0f : 0.2f);
            CHECK(out.value().at(x, y).x == doctest::Approx(expect).epsilon(0.15));
        }
}

TEST_CASE("path trace denoise: a 4 spp render comes much closer to the converged image (ADR-2433)") {
    const MeshData floor_mesh = make_plane({6, 6}, 2);
    const MeshData cube = make_cube({0.5f, 0.5f, 0.5f});
    LightmapScene scene;
    LightmapInstance floor{&floor_mesh};
    floor.albedo = {0.7f, 0.7f, 0.7f};
    scene.instances.push_back(floor);
    LightmapInstance block{&cube, math::Mat4::translation({0, 0.5f, 0})};
    block.albedo = {0.8f, 0.3f, 0.2f};
    scene.instances.push_back(block);
    LightmapLight area;
    area.type = LightmapLight::Type::Area;
    area.position = {0.5f, 2.5f, 0.5f};
    area.direction = {0, -1, 0};
    area.right = {1, 0, 0};
    area.width = area.height = 1.5f;
    area.radiance = Vec3{3.0f};
    area.range = 8.0f;
    scene.lights.push_back(area);
    scene.sky.intensity = 0.3f;
    PathTraceSettings s;
    s.width = s.height = 64;
    s.bounces = 2;
    s.camera.position = {1.5f, 2.0f, 3.0f};
    s.camera.target = {0, 0.4f, 0};
    jobs::JobSystem workers(2);
    s.samples = 4;
    ImageF variance;
    auto noisy = path_trace_cpu(scene, s, &workers, nullptr, &variance);
    REQUIRE(noisy.ok());
    s.samples = 512;
    s.seed = 99;
    auto ref = path_trace_cpu(scene, s, &workers);
    REQUIRE(ref.ok());
    auto aovs = path_trace_aovs(scene, s, &workers);
    REQUIRE(aovs.ok());
    // Features: the floor faces up, the sky has no normal or depth.
    CHECK(aovs.value().normal.at(32, 62).y > 0.9f);
    CHECK(aovs.value().normal.at(32, 62).w > 0.0f);
    CHECK(aovs.value().albedo.at(0, 0).x == doctest::Approx(1.0f));
    // The variance is that of each pixel's mean: positive where the image is noisy, with the
    // sample count in w.
    double var_sum = 0;
    for (std::size_t i = 0; i < variance.pixels.size(); i += 4) var_sum += variance.pixels[i];
    CHECK(var_sum > 0.0);
    CHECK(variance.pixels[3] == 4.0f);
    auto den = path_trace_denoise(noisy.value(), aovs.value(), &variance, {}, &workers);
    REQUIRE(den.ok());
    const double before = image_rmse(noisy.value(), ref.value()), after = image_rmse(den.value(), ref.value());
    // Without the tracer's variance the noise is estimated from neighbours: still a clear gain.
    auto spatial = path_trace_denoise(noisy.value(), aovs.value(), nullptr, {}, &workers);
    REQUIRE(spatial.ok());
    const double after_spatial = image_rmse(spatial.value(), ref.value());
    MESSAGE("RMSE vs 512 spp: 4 spp " << before << ", denoised " << after << ", without variance " << after_spatial);
    CHECK(after < 0.5 * before);
    CHECK(after_spatial < 0.6 * before);
}

TEST_CASE("path trace glass: clear glass in a uniform sky loses no energy (ADR-2441)") {
    // A furnace: every path through colourless, lossless glass ends at the sky, so each pixel
    // sees exactly the sky's radiance whatever the refraction and reflection did on the way.
    const MeshData sphere = make_uv_sphere(0.8f, 24, 16);
    const MeshData cube = make_cube({0.4f, 0.4f, 0.4f});
    LightmapScene scene;
    LightmapInstance ball{&sphere};
    ball.albedo = Vec3{1.0f};
    ball.transmission = 1.0f;
    ball.ior = 1.5f;
    scene.instances.push_back(ball);
    LightmapInstance block{&cube, math::Mat4::translation({1.2f, 0, 0})};
    block.albedo = Vec3{1.0f};
    block.transmission = 1.0f;
    block.ior = 1.33f;
    scene.instances.push_back(block);
    scene.sky.sky = scene.sky.horizon = scene.sky.ground = Vec3{0.7f};
    scene.sky.intensity = 1.0f;
    PathTraceSettings s;
    s.width = s.height = 16;
    s.samples = 4;
    s.bounces = 48;
    s.camera.position = {0.4f, 0.3f, 3.0f};
    s.camera.target = {0.4f, 0, 0};
    auto img = path_trace_cpu(scene, s);
    REQUIRE(img.ok());
    for (std::size_t i = 0; i < img.value().pixels.size(); i += 4)
        CHECK(img.value().pixels[i] == doctest::Approx(0.7f).epsilon(1e-4));

    // A tint darkens the light that enters; transmission 0 is the opaque surface it was.
    scene.instances[0].albedo = {1.0f, 0.5f, 0.25f};
    auto tinted = path_trace_cpu(scene, s);
    REQUIRE(tinted.ok());
    const math::Vec4 c = tinted.value().at(4, 8); // through the sphere
    CHECK(c.x == doctest::Approx(0.7f).epsilon(0.01));
    CHECK(c.y < 0.6f);
    CHECK(c.z < c.y);
}

TEST_CASE("path trace glass: light passes through glass that an opaque wall blocks (ADR-2441)") {
    // A glowing panel behind a pane: through glass most of its light arrives (minus the two
    // ~4 % reflections at normal incidence); an opaque pane is black from the camera side.
    const MeshData panel = make_plane({4, 4}, 1);
    const MeshData pane = make_cube({1.5f, 1.5f, 0.05f});
    LightmapScene scene;
    LightmapInstance glow{&panel, math::Mat4::translation({0, 0, -2}) * math::Mat4::rotation(math::Quat::axis_angle({1, 0, 0}, math::radians(90.0f)))};
    glow.albedo = Vec3{0.0f};
    glow.emissive = Vec3{2.0f};
    scene.instances.push_back(glow);
    LightmapInstance wall{&pane};
    wall.albedo = Vec3{1.0f};
    wall.transmission = 1.0f;
    wall.ior = 1.5f;
    scene.instances.push_back(wall);
    scene.sky.intensity = 0.0f;
    PathTraceSettings s;
    s.width = s.height = 8;
    s.samples = 1024;
    s.bounces = 8;
    s.camera.position = {0, 0, 3};
    s.camera.target = {0, 0, 0};
    s.camera.fov_y = 0.3f;
    auto glass = path_trace_cpu(scene, s);
    REQUIRE(glass.ok());
    // Normal incidence: R = ((1.5 - 1) / 2.5)^2 = 4 % per face, and the incoherent
    // slab sum (1 - R) / (1 + R) lets ~92.3 % through.
    CHECK(glass.value().at(4, 4).x == doctest::Approx(2.0f * 0.96f / 1.04f).epsilon(0.03));
    scene.instances[1].transmission = 0.0f;
    auto opaque = path_trace_cpu(scene, s);
    REQUIRE(opaque.ok());
    CHECK(opaque.value().at(4, 4).x < 0.05f);
}

namespace {

// A dim sky with a small, very bright sun: the case bounce rays alone handle badly.
LightmapScene sun_sky_scene(const MeshData& floor) {
    LightmapScene scene;
    LightmapInstance f{&floor};
    f.albedo = Vec3{0.5f};
    scene.instances.push_back(f);
    const Vec3 sun = math::normalize(Vec3{0.4f, 1.0f, 0.3f});
    scene.sky.intensity = 1.0f;
    scene.sky.radiance = [sun](Vec3 d) { return math::dot(d, sun) > 0.9990f ? Vec3{3000.0f, 2800.0f, 2500.0f} : Vec3{0.2f}; };
    return scene;
}

double mean_luma(const ImageF& im) {
    double s = 0;
    for (std::size_t i = 0; i < im.pixels.size(); i += 4) s += im.pixels[i] * 0.2126 + im.pixels[i + 1] * 0.7152 + im.pixels[i + 2] * 0.0722;
    return s / static_cast<double>(im.pixels.size() / 4);
}

} // namespace

TEST_CASE("path trace: an HDR sun is importance-sampled without bias (ADR-2444)") {
    const MeshData floor = make_plane({400, 400}, 1);
    const LightmapScene scene = sun_sky_scene(floor);
    // What the 256 x 128 table holds, integrated over the floor's hemisphere: the floor's
    // radiance is albedo / pi times this irradiance (a quadrature at texel centres).
    double irradiance = 0;
    for (int y = 0; y < 128; ++y) {
        const double th = (y + 0.5) / 128 * kPiD, omega = 2 * kPiD / 256 * (std::cos(y / 128.0 * kPiD) - std::cos((y + 1) / 128.0 * kPiD));
        for (int x = 0; x < 256; ++x) {
            const double ph = ((x + 0.5) / 256 - 0.5) * 2 * kPiD;
            const Vec3 d{float(std::sin(th) * std::sin(ph)), float(std::cos(th)), float(-std::sin(th) * std::cos(ph))};
            if (d.y <= 0) continue;
            const Vec3 l = scene.sky.radiance(d);
            irradiance += (l.x * 0.2126 + l.y * 0.7152 + l.z * 0.0722) * omega * d.y;
        }
    }
    const double expect = 0.5 / kPiD * irradiance;
    PathTraceSettings s;
    s.width = s.height = 16;
    s.bounces = 2;
    s.camera.position = {0, 3, 0.01f};
    s.camera.target = {0, 0, 0};
    s.camera.fov_y = 0.5f;
    jobs::JobSystem workers(2);
    s.samples = 1024;
    auto reference = path_trace_cpu(scene, s, &workers);
    REQUIRE(reference.ok());
    s.samples = 16;
    auto sampled = path_trace_cpu(scene, s, &workers);
    s.sky_sampling = false;
    auto naive = path_trace_cpu(scene, s, &workers);
    REQUIRE((naive.ok() && sampled.ok()));
    MESSAGE("mean: table quadrature " << expect << ", sampled 1024 spp " << mean_luma(reference.value()) << ", 16 spp sampled "
                                      << mean_luma(sampled.value()) << ", bounce-only " << mean_luma(naive.value()));
    MESSAGE("RMSE at 16 spp vs sampled 1024 spp: bounce-only " << rmse(naive.value(), reference.value()) << ", sampled "
                                                              << rmse(sampled.value(), reference.value()));
    CHECK(mean_luma(reference.value()) == doctest::Approx(expect).epsilon(0.02));
    CHECK(mean_luma(sampled.value()) == doctest::Approx(expect).epsilon(0.1));
    CHECK(rmse(sampled.value(), reference.value()) < 0.25 * rmse(naive.value(), reference.value()));

    // The analytic sky is not sampled, so the flag changes nothing there.
    LightmapScene plain = scene;
    plain.sky.radiance = nullptr;
    s.samples = 4;
    s.sky_sampling = true;
    auto a = path_trace_cpu(plain, s);
    s.sky_sampling = false;
    auto b = path_trace_cpu(plain, s);
    REQUIRE((a.ok() && b.ok()));
    CHECK(a.value().pixels == b.value().pixels);
}
