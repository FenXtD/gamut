// SPDX-License-Identifier: Apache-2.0
// Octahedral impostor bake (ADR-0956): mapping, frame layout and the CPU atlas.
#include "gamut/render/impostor.hpp"

#include "doctest.h"

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::render;
using math::Vec2;
using math::Vec3;

namespace {
// A unit cube centred on (0, 1, 0), +x faces red, every other face green, all vertex coloured.
MeshData coloured_box() {
    MeshData m;
    const Vec3 n[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int f = 0; f < 6; ++f) {
        const Vec3 nn = n[f];
        const Vec3 a = std::abs(nn.y) > 0.5f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
        const Vec3 b = math::cross(nn, a);
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        for (int k = 0; k < 4; ++k) {
            const float s = (k == 1 || k == 2) ? 1.0f : -1.0f, t = k >= 2 ? 1.0f : -1.0f;
            Vertex3D v;
            v.position = Vec3{0, 1, 0} + (nn + a * s + b * t) * 0.5f;
            v.normal = nn;
            v.color = f == 0 ? 0xFF0000FFu : 0xFF00FF00u;
            m.vertices.push_back(v);
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}
const std::uint8_t* texel(const Image& img, std::uint32_t x, std::uint32_t y) { return &img.pixels[(std::size_t{y} * img.width + x) * 4]; }
} // namespace

TEST_CASE("impostor: hemi-octahedral mapping round-trips the upper hemisphere (ADR-0956)") {
    for (float yaw = 0.0f; yaw < 6.28f; yaw += 0.37f)
        for (float pitch = 0.0f; pitch <= 1.5708f; pitch += 0.2f) {
            const Vec3 d{std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
            const Vec2 g = hemi_octahedral_encode(d);
            CHECK(std::max(std::abs(g.x), std::abs(g.y)) <= 1.0001f);
            const Vec3 back = hemi_octahedral_decode(g);
            CHECK(math::dot(back, d) > 0.9999f);
        }
    // Straight down is the grid centre; the grid's edges are horizon views; below is clamped.
    CHECK(math::length(hemi_octahedral_encode({0, 1, 0})) < 1e-6f);
    CHECK(std::abs(hemi_octahedral_decode({1, 0.3f}).y) < 1e-6f);
    CHECK(hemi_octahedral_decode(hemi_octahedral_encode({0.3f, -0.9f, 0.3f})).y < 1e-6f);
    // The view basis is right-handed with right horizontal, also looking straight down.
    for (const Vec3 d : {Vec3{0, 0, 1}, math::normalize(Vec3{1, 1, 0}), Vec3{0, 1, 0}}) {
        const ImpostorBasis b = impostor_basis(d);
        CHECK(std::abs(math::dot(b.right, d)) < 1e-5f);
        CHECK(std::abs(math::dot(b.up, d)) < 1e-5f);
        CHECK(math::dot(math::cross(b.right, b.up), d) > 0.999f);
        if (d.y < 0.9f) CHECK(std::abs(b.right.y) < 1e-5f);
    }
}

TEST_CASE("impostor: the bake renders each frame from its own direction (ADR-0956)") {
    const MeshData box = coloured_box();
    ImpostorBakeSettings s;
    s.frames = 5;
    s.frame_size = 32;
    auto atlas = bake_impostor(box, {}, s);
    REQUIRE(atlas.ok());
    CHECK(atlas->frames == 5);
    CHECK(atlas->albedo.width == 160);
    CHECK(atlas->normal.height == 160);
    CHECK(math::length(atlas->center - Vec3{0, 1, 0}) < 1e-5f);
    CHECK(std::abs(atlas->radius - std::sqrt(0.75f)) < 1e-4f);
    // A cube fills between 1/(pi*0.75)*... of its sphere's square: well inside (0, 1).
    CHECK(atlas->coverage() > 0.3f);
    CHECK(atlas->coverage() < 0.9f);

    // Frame centre texel of the frame looking along +x (from the +x side): the red face, its
    // normal facing the viewer. The +x horizon view is grid (1, 1): frame i = 4, j = 4.
    CHECK(math::dot(hemi_octahedral_decode({1, 1}), Vec3{1, 0, 0}) > 0.9999f);
    const auto centre = [&](std::uint32_t i, std::uint32_t j) { return texel(atlas->albedo, i * 32 + 16, j * 32 + 16); };
    const std::uint8_t* red = centre(4, 4);
    CHECK(red[0] > 200);
    CHECK(red[1] < 40);
    CHECK(red[3] == 255);
    const std::uint8_t* rn = texel(atlas->normal, 4 * 32 + 16, 4 * 32 + 16);
    CHECK(rn[2] > 240); // z: towards the viewer
    CHECK(std::abs(int(rn[0]) - 128) < 8);
    // Straight down (grid centre): the green top. Its depth is in front of the sphere centre.
    const std::uint8_t* top = centre(2, 2);
    CHECK(top[1] > 200);
    CHECK(top[0] < 40);
    CHECK(texel(atlas->normal, 2 * 32 + 16, 2 * 32 + 16)[3] > 128);
    // Frame corners lie outside the cube's silhouette from the top: empty, but dilated colour.
    const std::uint8_t* corner = texel(atlas->albedo, 2 * 32, 2 * 32);
    CHECK(corner[3] == 0);
    CHECK(int(corner[0]) + corner[1] + corner[2] > 100);

    // Deterministic.
    auto again = bake_impostor(box, {}, s);
    REQUIRE(again.ok());
    CHECK(again->albedo.pixels == atlas->albedo.pixels);
    CHECK(again->normal.pixels == atlas->normal.pixels);
}

TEST_CASE("impostor: alpha-tested textures cut holes and bad input is refused (ADR-0956)") {
    MeshData quad;
    for (const Vec2 uv : {Vec2{0, 0}, Vec2{1, 0}, Vec2{1, 1}, Vec2{0, 1}}) {
        Vertex3D v;
        v.position = {uv.x * 2 - 1, 1 - uv.y * 2, 0};
        v.normal = {0, 0, 1};
        v.uv = uv;
        quad.vertices.push_back(v);
    }
    quad.indices = {0, 3, 2, 0, 2, 1};
    // Left half opaque white, right half transparent.
    Image tex;
    tex.width = tex.height = 4;
    for (std::uint32_t y = 0; y < 4; ++y)
        for (std::uint32_t x = 0; x < 4; ++x) tex.pixels.insert(tex.pixels.end(), {255, 255, 255, std::uint8_t(x < 2 ? 255 : 0)});
    ImpostorLook look;
    look.base_color_texture = &tex;
    look.base_color = {0.2f, 0.5f, 1.0f, 1.0f};
    ImpostorBakeSettings s;
    s.frames = 4;
    s.frame_size = 16;
    auto solid = bake_impostor(quad, {}, s);
    look.alpha_cutoff = 0.5f;
    auto cut = bake_impostor(quad, look, s);
    REQUIRE(solid.ok());
    REQUIRE(cut.ok());
    CHECK(cut->coverage() < solid->coverage() * 0.75f);
    CHECK(cut->coverage() > solid->coverage() * 0.25f);
    // The tint reaches the atlas (sRGB): blue over green over red.
    bool tinted = false;
    for (std::size_t i = 0; i + 3 < cut->albedo.pixels.size(); i += 4)
        if (cut->albedo.pixels[i + 3] == 255) {
            tinted = cut->albedo.pixels[i + 2] > cut->albedo.pixels[i + 1] && cut->albedo.pixels[i + 1] > cut->albedo.pixels[i];
            break;
        }
    CHECK(tinted);

    CHECK_FALSE(bake_impostor(MeshData{}, {}, s).ok());
    ImpostorBakeSettings bad = s;
    bad.frames = 1;
    CHECK_FALSE(bake_impostor(quad, {}, bad).ok());
    bad = s;
    bad.frame_size = 4096;
    CHECK_FALSE(bake_impostor(quad, {}, bad).ok());
    MeshData broken = quad;
    broken.indices.push_back(99);
    broken.indices.push_back(0);
    broken.indices.push_back(1);
    CHECK_FALSE(bake_impostor(broken, {}, s).ok());

    // The draw quad's bounds are the sphere's cube.
    const MeshData q = impostor_quad({1, 2, 3}, 0.5f);
    REQUIRE(q.vertices.size() == 4);
    const math::Aabb b = q.bounds();
    CHECK(math::length(b.min - Vec3{0.5f, 1.5f, 2.5f}) < 1e-6f);
    CHECK(math::length(b.max - Vec3{1.5f, 2.5f, 3.5f}) < 1e-6f);
    CHECK_FALSE(impostor_surface_code().empty());
}
