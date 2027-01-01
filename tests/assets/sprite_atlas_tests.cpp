// SPDX-License-Identifier: Apache-2.0
// Building packed sprite atlases from loose images (ADR-0496).
#include "gamut/assets/sprite_atlas.hpp"

#include <doctest.h>

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;

namespace {

render::Image solid(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g) {
    render::Image img;
    img.width = w;
    img.height = h;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = 0;
        img.pixels[i + 3] = 255;
    }
    return img;
}

} // namespace

TEST_CASE("sprite atlas: images pack into one texture with extruded edges and a packed sheet") {
    std::vector<assets::AtlasInput> in;
    in.push_back({"run_01", solid(12, 20, 200, 10)});
    in.push_back({"run_02", solid(14, 20, 10, 200)});
    in.push_back({"run_03", solid(12, 18, 90, 90)});
    in.push_back({"icon", solid(8, 8, 255, 255)});
    assets::AtlasPackOptions o;
    o.padding = 2;
    o.fps = 12;
    o.pixels_per_unit = 16;
    auto atlas = assets::pack_sprite_atlas(in, o);
    REQUIRE(atlas.ok());
    const auto& sheet = atlas->sheet;
    CHECK(sheet.texture.is_nil()); // set by the caller once the image is an asset
    CHECK(sheet.width == atlas->image.width);
    CHECK(sheet.height == atlas->image.height);
    CHECK(sheet.pixels_per_unit == doctest::Approx(16));
    REQUIRE(sheet.frames.size() == 4);
    for (std::size_t i = 0; i < in.size(); ++i) {
        const auto& f = sheet.frames[i];
        CHECK(f.name == in[i].name);
        CHECK(f.w == in[i].image.width);
        CHECK(f.h == in[i].image.height);
        // Every pixel of the frame came from its image, and the edge is repeated into the padding.
        CHECK(atlas->image.pixel(f.x, f.y) == in[i].image.pixel(0, 0));
        CHECK(atlas->image.pixel(f.x + f.w - 1, f.y + f.h - 1) == in[i].image.pixel(0, 0));
        CHECK(atlas->image.pixel(f.x - 1, f.y) == in[i].image.pixel(0, 0));
        CHECK(atlas->image.pixel(f.x + f.w, f.y + f.h) == in[i].image.pixel(0, 0));
    }
    // Numbered names make a "run" clip at the requested rate; "icon" stays a plain frame.
    REQUIRE(sheet.find("run"));
    CHECK(sheet.find("run")->frames == std::vector<std::uint32_t>{0, 1, 2});
    CHECK(sheet.find("run")->fps == doctest::Approx(12.0f));
    CHECK(sheet.find_frame("icon") == 3u);

    // Without extrusion, padding pixels stay transparent.
    o.extrude = false;
    auto plain = assets::pack_sprite_atlas(in, o);
    REQUIRE(plain.ok());
    const auto& f0 = plain->sheet.frames[0];
    CHECK((plain->image.pixel(f0.x - 1, f0.y) >> 24) == 0);

    // Bad input is reported, not packed.
    std::vector<assets::AtlasInput> broken{{"x", render::Image{}}};
    CHECK_FALSE(assets::pack_sprite_atlas(broken, o).ok());
    CHECK_FALSE(assets::pack_sprite_atlas({}, o).ok());
}
