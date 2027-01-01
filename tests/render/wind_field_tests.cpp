// SPDX-License-Identifier: Apache-2.0
// Gusts, local wind zones and foliage benders (ADR-0976): uniform packing and the vertex template.
#include "gamut/render/scene_renderer.hpp"
#include "gamut/shadercompiler/shader_compiler.hpp"

#include "doctest.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <ostream>
#include <string>

using namespace gamut;
namespace sc = gamut::shadercompiler;

TEST_CASE("wind field: uniforms match the std140 block and carry zones, gusts and benders") {
    // 32 vec4s: time, params[4], wind, gust, counts, zone_pos[4], zone_wind[4], benders[16].
    static_assert(sizeof(render::VertexMaterialUniforms) == 32 * 16);
    render::Environment env;
    env.wind = {3, 0, 0};
    env.wind_gust = 0.6f;
    env.wind_gust_frequency = 0.2f;
    env.wind_gust_size = 40.0f;
    env.wind_zone_count = 1;
    env.wind_zones[0] = {{1, 2, 3}, 15.0f, 4.0f, 0.5f, 0.25f, 0.5f};
    env.foliage_bender_count = 2;
    env.foliage_benders[0] = {{5, 0, 5}, 0.7f};
    env.foliage_benders[1] = {{-5, 0, 5}, 0.3f};
    const std::array<math::Vec4, 4> params{};
    const auto u = render::vertex_material_uniforms(env, 2.0f, 1.9f, params, true);
    CHECK(u.time.x == 2.0f);
    CHECK(u.time.y == 1.0f);
    CHECK(u.time.z == doctest::Approx(1.9f));
    CHECK(u.wind.x == 3.0f);
    CHECK(u.gust.x == doctest::Approx(0.6f));
    CHECK(u.gust.y == doctest::Approx(0.2f));
    CHECK(u.gust.z == doctest::Approx(40.0f));
    CHECK(u.gust.w == doctest::Approx(1.0f)); // default bend strength
    CHECK(u.counts.x == 1.0f);
    CHECK(u.counts.y == 2.0f);
    CHECK(u.zone_pos[0].y == 2.0f);
    CHECK(u.zone_pos[0].w == 15.0f);
    CHECK(u.zone_wind[0].x == 4.0f);
    CHECK(u.zone_wind[0].w == doctest::Approx(0.5f));
    CHECK(u.benders[1].x == -5.0f);
    CHECK(u.benders[1].w == doctest::Approx(0.3f));
}

TEST_CASE("wind field: counts are capped and bad values cannot reach the shader") {
    render::Environment env;
    env.wind_zone_count = 99;
    env.foliage_bender_count = 99;
    env.wind_gust = std::numeric_limits<float>::quiet_NaN();
    env.wind_gust_size = 0.0f;
    env.wind_zones[0].radius = -3.0f;
    env.wind_zones[0].pulse_magnitude = 7.0f;
    env.foliage_benders[0].radius = std::numeric_limits<float>::infinity();
    const auto u = render::vertex_material_uniforms(env, 0, 0, {}, false);
    CHECK(u.counts.x == static_cast<float>(render::kMaxWindZones));
    CHECK(u.counts.y == static_cast<float>(render::kMaxFoliageBenders));
    CHECK(u.gust.x == 0.0f);
    CHECK(u.gust.z == 1.0f);
    CHECK(u.zone_pos[0].w > 0.0f);
    CHECK(u.zone_wind[0].z == 1.0f);
    CHECK(u.benders[0].w == doctest::Approx(0.6f));
    // A default environment adds nothing: old scenes render as before.
    const auto still = render::vertex_material_uniforms(render::Environment{}, 0, 0, {}, false);
    CHECK(still.gust.x == 0.0f);
    CHECK(still.counts.x == 0.0f);
    CHECK(still.counts.y == 0.0f);
}

TEST_CASE("wind field: vertex functions can call gamut_bend and gamut_wind_at in every variant") {
    const std::string code = "void vertex(VertexInput i, inout Vertex v) {\n"
                             "    float h = max(i.position.y, 0.0);\n"
                             "    v.world_position += normalize(i.wind + vec3(1e-4, 0.0, 0.0)) * h * 0.1;\n"
                             "    v.world_position += gamut_bend(v.world_position, h);\n"
                             "    v.world_position += gamut_wind_at(v.world_position, i.time) * 0.0;\n"
                             "}\n";
    for (int k = 0; k < static_cast<int>(render::kSurfaceVertexVariants); ++k) {
        CAPTURE(k);
        sc::CompileOptions o;
        o.name = "bend.vshader";
        auto r = sc::compile_glsl(render::surface_vertex_source(code, static_cast<render::SurfaceVertexVariant>(k)), sc::Stage::Vertex, o);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    }
}

TEST_CASE("wind field: render::wind_at is the CPU twin of gamut_wind_at (ADR-0999)") {
    using math::Vec3;
    // Still air stays still; plain wind passes through untouched.
    const Vec3 still = render::wind_at(render::Environment{}, {3, 1, -2}, 5.0f);
    CHECK(still.x == 0.0f);
    CHECK(still.y == 0.0f);
    CHECK(still.z == 0.0f);
    render::Environment env;
    env.wind = {4, 0, 0};
    const Vec3 plain = render::wind_at(env, {3, 1, -2}, 5.0f);
    CHECK(plain.x == doctest::Approx(4.0f));
    CHECK(plain.z == doctest::Approx(0.0f));
    // Gusts only strengthen the wind along its own direction, by at most 1 + 2 * strength, and
    // differ from place to place (bands roll across the world).
    env.wind_gust = 0.5f;
    float lo = 1e9f, hi = 0.0f;
    for (int i = 0; i < 64; ++i) {
        const Vec3 w = render::wind_at(env, {static_cast<float>(i) * 1.7f, 0, 0}, 2.0f);
        CHECK(w.z == doctest::Approx(0.0f));
        CHECK(w.x >= 4.0f - 1e-4f);
        CHECK(w.x <= 4.0f * 2.0f + 1e-3f);
        lo = std::min(lo, w.x);
        hi = std::max(hi, w.x);
    }
    CHECK(hi - lo > 1.0f);
    // A wind zone blows outward from its centre, fades to nothing at its radius, and its clamped
    // values match what the shader receives (a NaN gust is dropped, not propagated).
    render::Environment zone;
    zone.wind_gust = std::numeric_limits<float>::quiet_NaN();
    zone.wind_zone_count = 1;
    zone.wind_zones[0] = {{0, 0, 0}, 10.0f, 6.0f, 0.0f, 0.0f, 0.0f};
    const Vec3 near = render::wind_at(zone, {2, 0, 0}, 1.0f);
    CHECK(near.x > 4.0f);
    CHECK(near.x < 6.0f);
    CHECK(std::abs(near.y) < 1e-5f);
    const Vec3 side = render::wind_at(zone, {0, 0, -5}, 1.0f);
    CHECK(side.z < -1.0f);
    const Vec3 edge = render::wind_at(zone, {9.99f, 0, 0}, 1.0f);
    CHECK(std::abs(edge.x) < 1e-3f);
    const Vec3 outside = render::wind_at(zone, {12, 0, 0}, 1.0f);
    CHECK(outside.x == 0.0f);
    // The shader keeps its own copy: the formula's distinctive constants must stay in step.
    const std::string glsl = render::surface_vertex_source("void vertex(VertexInput i, inout Vertex v) {}\n", render::SurfaceVertexVariant::Static);
    CHECK(glsl.find("1.7 * sin(across * 6.2831853 + 0.9)") != std::string::npos);
    CHECK(glsl.find("0.65 + 0.35 * sin(2.3 * along + 0.7)") != std::string::npos);
    CHECK(glsl.find("float(k) * 1.3") != std::string::npos);
    CHECK(glsl.find("sin(t * 3.7 + dot(p, vec3(0.9, 0.0, 1.3)))") != std::string::npos);
}
