// SPDX-License-Identifier: Apache-2.0
// Photo to mesh (ADR-0264): masks, Poisson inflation, watertight output, pixel-exact front
// colours and the textured .glb round trip through the glTF importer.
#include "doctest.h"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/photo_mesh.hpp"

#include <cmath>
#include <map>
#include <ostream>
#include <utility>

using namespace gamut;
using namespace gamut::assets;

namespace {

// A disc of `fg` colour on a uniform `bg` backdrop (opaque), with a darker ring on the disc so
// there is shading detail to turn into relief.
render::Image disc_photo(std::uint32_t size, std::uint32_t bg = 0xFFF0F0F0u, bool alpha_bg = false) {
    render::Image img;
    img.width = img.height = size;
    img.pixels.resize(std::size_t{size} * size * 4);
    const float c = 0.5f * static_cast<float>(size), r = 0.35f * static_cast<float>(size);
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const float dx = x + 0.5f - c, dy = y + 0.5f - c, d = std::sqrt(dx * dx + dy * dy);
            std::uint8_t* p = &img.pixels[(std::size_t{y} * size + x) * 4];
            if (d <= r) {
                const bool ring = std::abs(d - 0.6f * r) < 0.08f * r;
                p[0] = ring ? 60 : 200, p[1] = ring ? 30 : 90, p[2] = ring ? 20 : 40, p[3] = 255;
            } else {
                p[0] = std::uint8_t(bg), p[1] = std::uint8_t(bg >> 8), p[2] = std::uint8_t(bg >> 16);
                p[3] = alpha_bg ? 0 : 255;
            }
        }
    return img;
}

std::size_t count(const std::vector<std::uint8_t>& m) {
    std::size_t n = 0;
    for (auto v : m) n += v ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("photo mask: alpha, border colour and full frame") {
    PhotoMask used{};
    const auto alpha = photo_subject_mask(disc_photo(64, 0xFF000000u, true), PhotoMask::Auto, 0.12f, 0.0f, &used);
    CHECK(used == PhotoMask::Alpha);
    const double disc = 3.14159 * (0.35 * 64) * (0.35 * 64);
    CHECK(std::abs(double(count(alpha)) - disc) < disc * 0.05);

    const auto border = photo_subject_mask(disc_photo(64), PhotoMask::Auto, 0.12f, 0.0f, &used);
    CHECK(used == PhotoMask::Border);
    CHECK(std::abs(double(count(border)) - disc) < disc * 0.05);

    // A photo with no uniform backdrop is all subject.
    render::Image noise;
    noise.width = noise.height = 32;
    noise.pixels.resize(32 * 32 * 4);
    for (std::size_t i = 0; i < noise.pixels.size(); ++i) noise.pixels[i] = std::uint8_t((i * 2654435761u) >> 13);
    for (std::size_t i = 3; i < noise.pixels.size(); i += 4) noise.pixels[i] = 255;
    const auto full = photo_subject_mask(noise, PhotoMask::Auto, 0.05f, 0.0f, &used);
    CHECK(used == PhotoMask::None);
    CHECK(count(full) == 32u * 32u);
}

TEST_CASE("photo mask: small islands are dropped") {
    auto img = disc_photo(64);
    for (int y = 2; y < 4; ++y)
        for (int x = 2; x < 4; ++x) img.pixels[(std::size_t(y) * 64 + x) * 4] = 0; // 4-pixel speck
    const auto keep = photo_subject_mask(img, PhotoMask::Border, 0.12f, 0.0f);
    const auto drop = photo_subject_mask(img, PhotoMask::Border, 0.12f, 0.002f);
    CHECK(count(keep) == count(drop) + 4);
}

TEST_CASE("silhouette inflation of a disc is a hemisphere") {
    constexpr std::uint32_t n = 129;
    std::vector<std::uint8_t> in(n * n, 0);
    const float c = 64.0f, r = 50.0f;
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x)
            in[y * n + x] = std::hypot(x - c, y - c) < r ? 1 : 0;
    const auto h = inflate_silhouette(in, n, n);
    // sqrt(4u) with u = (R^2 - r^2) / 4 is sqrt(R^2 - r^2): height R at the centre.
    CHECK(h[64 * n + 64] == doctest::Approx(r).epsilon(0.05));
    CHECK(h[64 * n + 64 + 30] == doctest::Approx(std::sqrt(r * r - 30.0f * 30.0f)).epsilon(0.08));
    CHECK(h[0] == 0.0f);
}

TEST_CASE("photo_to_mesh builds a closed mesh whose front shows the photo") {
    PhotoMeshSettings s;
    s.resolution = 64;
    s.width = 2.0f;
    const auto photo = disc_photo(128);
    auto r = photo_to_mesh(photo, s);
    REQUIRE(r);
    const auto& pm = r.value();
    CHECK(pm.mask_used == PhotoMask::Border);
    CHECK(pm.coverage == doctest::Approx(3.14159 * 0.35 * 0.35).epsilon(0.05));
    REQUIRE(pm.model.meshes.size() == 1);
    const auto& mesh = pm.model.meshes[0].data;
    REQUIRE(mesh.triangle_count() > 100);

    // Watertight: every undirected edge is shared by exactly two triangles.
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
    for (std::size_t t = 0; t < mesh.indices.size(); t += 3)
        for (int e = 0; e < 3; ++e) {
            auto a = mesh.indices[t + e], b = mesh.indices[t + (e + 1) % 3];
            ++edges[{std::min(a, b), std::max(a, b)}];
        }
    bool closed = true;
    for (const auto& [edge, uses] : edges) closed = closed && uses == 2;
    CHECK(closed);

    // Round: the disc's radius is 0.35 * 2 m = 0.7 m, so the front bulges about 0.8 * 0.7 m.
    CHECK(pm.max_depth == doctest::Approx(0.8 * 0.7).epsilon(0.15));
    const auto box = mesh.bounds();
    CHECK(box.min.y == doctest::Approx(0.0f).epsilon(1e-3)); // rests on the ground
    CHECK(box.max.z > 0.4f);
    CHECK(box.min.z < -0.2f);                                // inflated back

    // The base colour texture is the photo inside the subject (pixel for pixel).
    REQUIRE(pm.model.textures.size() == 2); // base colour + relief normal map
    const auto& albedo = pm.model.textures[0].mips[0];
    REQUIRE(albedo.width == photo.width);
    for (std::uint32_t y = 40; y < 90; y += 7)
        for (std::uint32_t x = 40; x < 90; x += 7)
            for (int c = 0; c < 3; ++c)
                CHECK(albedo.pixels[(std::size_t{y} * 128 + x) * 4 + c] == photo.pixels[(std::size_t{y} * 128 + x) * 4 + c]);
    // Outside the subject the backdrop colour is replaced by padded subject colours.
    CHECK(albedo.pixels[(std::size_t{64} * 128 + 10) * 4] != 0xF0);
    CHECK(pm.model.materials[0].normal_texture == 1);
}

TEST_CASE("photo_to_mesh: options and errors") {
    PhotoMeshSettings s;
    s.resolution = 48;
    s.back = false;
    s.unlit = true;
    auto shell = photo_to_mesh(disc_photo(96), s);
    REQUIRE(shell);
    CHECK(shell.value().model.textures.size() == 1); // unlit: no normal map
    CHECK(shell.value().model.materials[0].unlit);
    CHECK(shell.value().model.meshes[0].data.bounds().min.z > -1e-4f);

    s.resolution = 4;
    CHECK_FALSE(photo_to_mesh(disc_photo(96), s));
    s.resolution = 64;
    CHECK_FALSE(photo_to_mesh(render::Image{}, s));
    s.inflation = NAN;
    CHECK_FALSE(photo_to_mesh(disc_photo(96), s));
    s.inflation = 0.8f;
    s.mask = PhotoMask::Alpha;
    auto blank = disc_photo(32, 0xFF000000u, true);
    for (std::size_t i = 3; i < blank.pixels.size(); i += 4) blank.pixels[i] = 0;
    CHECK_FALSE(photo_to_mesh(blank, s)); // nothing opaque
}

TEST_CASE("textured glb round trips through the glTF importer") {
    PhotoMeshSettings s;
    s.resolution = 40;
    auto r = photo_to_mesh(disc_photo(64), s);
    REQUIRE(r);
    auto glb = encode_textured_glb(r.value().model);
    REQUIRE(glb);
    ModelImportSettings settings;
    settings.optimize_meshes = false;
    auto back = import_gltf_memory(glb.value(), "photo.glb", settings);
    REQUIRE(back);
    const auto& m = back.value();
    REQUIRE(m.meshes.size() == 1);
    CHECK(m.meshes[0].data.triangle_count() == r.value().model.meshes[0].data.triangle_count());
    REQUIRE(m.textures.size() == 2);
    CHECK(m.textures[0].mips[0].width == 64);
    CHECK(m.materials[0].base_color_texture >= 0);
    CHECK(m.materials[0].normal_texture >= 0);
    CHECK(m.materials[0].metallic == doctest::Approx(0.0f));

    s.unlit = true;
    auto unlit = photo_to_mesh(disc_photo(64), s);
    REQUIRE(unlit);
    auto ub = encode_textured_glb(unlit.value().model);
    REQUIRE(ub);
    auto ui = import_gltf_memory(ub.value(), "unlit.glb", settings);
    REQUIRE(ui);
    CHECK(ui.value().materials[0].unlit);

    CHECK_FALSE(encode_textured_glb(CookedModel{}));
}

TEST_CASE("photo mask: graph cut separates a subject from a busy background") {
    // Sky gradient over a checkered floor (the border is not one colour), a red figure in the middle.
    constexpr std::uint32_t W = 160, H = 120;
    render::Image img;
    img.width = W, img.height = H;
    img.pixels.resize(std::size_t{W} * H * 4);
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            std::uint8_t* p = &img.pixels[(std::size_t{y} * W + x) * 4];
            if (y < H / 2) p[0] = std::uint8_t(120 + y), p[1] = std::uint8_t(170 + y / 2), p[2] = 235;
            else {
                const bool dark = ((x / 8) + (y / 8)) % 2 == 0;
                p[0] = dark ? 90 : 150, p[1] = dark ? 100 : 160, p[2] = dark ? 60 : 110;
            }
            p[3] = 255;
            const bool body = x >= 70 && x < 90 && y >= 30 && y < 100;
            const bool head = std::hypot(x - 80.0f, y - 22.0f) < 8.0f;
            if (body || head) p[0] = 200, p[1] = 30, p[2] = 40;
        }
    PhotoMask used{};
    const auto mask = photo_subject_mask(img, PhotoMask::Auto, 0.12f, 0.002f, &used);
    CHECK(used == PhotoMask::Segment);
    const std::size_t truth = 20 * 70 + 201; // body plus the head disc (about pi * 8^2)
    CHECK(std::abs(double(count(mask)) - double(truth)) < truth * 0.15);
    CHECK(mask[std::size_t{60} * W + 80] == 255); // the body
    CHECK(mask[std::size_t{10} * W + 20] == 0);   // sky
    CHECK(mask[std::size_t{100} * W + 30] == 0);  // floor
}
