// SPDX-License-Identifier: Apache-2.0
// Heightmap import and export: 16-bit PNG and raw round trips,
// resampling, row flipping, height remapping and malformed-input rejection.
#include "gamut/core/fs.hpp"
#include "gamut/core/zip.hpp"
#include "gamut/terrain/terrain.hpp"

#include <doctest.h>

#include <cmath>
#include <filesystem>
#include <ostream>

using namespace gamut;
using namespace gamut::terrain;

namespace {
Heightfield ramp(std::uint32_t res) {
    auto hf = make_flat(res);
    REQUIRE(hf);
    for (std::uint32_t z = 0; z < res; ++z)
        for (std::uint32_t x = 0; x < res; ++x)
            hf->heights[hf->index(x, z)] = 0.25f * static_cast<float>(x) / static_cast<float>(res - 1) +
                                           0.75f * static_cast<float>(z) / static_cast<float>(res - 1);
    return std::move(*hf);
}

float max_diff(const Heightfield& a, const Heightfield& b) {
    float m = 0.0f;
    for (std::size_t i = 0; i < a.heights.size(); ++i) m = std::max(m, std::abs(a.heights[i] - b.heights[i]));
    return m;
}

void be32(std::vector<std::uint8_t>& o, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) o.push_back(static_cast<std::uint8_t>(v >> s));
}
void chunk(std::vector<std::uint8_t>& o, const char* type, const std::vector<std::uint8_t>& d) {
    be32(o, static_cast<std::uint32_t>(d.size()));
    const auto start = o.size();
    o.insert(o.end(), type, type + 4);
    o.insert(o.end(), d.begin(), d.end());
    be32(o, zip::crc32(std::span<const std::uint8_t>(o.data() + start, o.size() - start)));
}
// A hand-built 8-bit greyscale PNG (stored deflate block), independent of the engine encoder.
std::vector<std::uint8_t> grey8_png(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& px) {
    std::vector<std::uint8_t> raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), px.begin() + y * w, px.begin() + (y + 1) * w);
    }
    std::vector<std::uint8_t> z{0x78, 0x01, 0x01};
    const auto n = static_cast<std::uint16_t>(raw.size());
    z.insert(z.end(), {static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(~n),
                       static_cast<std::uint8_t>(~n >> 8)});
    z.insert(z.end(), raw.begin(), raw.end());
    std::uint32_t a = 1, b = 0;
    for (auto c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    be32(z, (b << 16) | a);
    std::vector<std::uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<std::uint8_t> ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 0, 0, 0, 0});
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}
} // namespace

TEST_CASE("heightmap: 16-bit PNG and raw round trips are lossless to one 16-bit step") {
    const auto hf = ramp(65);
    for (auto fmt : {HeightmapFormat::Png, HeightmapFormat::Raw16}) {
        const auto bytes = encode_heightmap(hf, fmt);
        REQUIRE_FALSE(bytes.empty());
        if (fmt == HeightmapFormat::Raw16) CHECK(bytes.size() == 65u * 65u * 2u);
        auto img = decode_heightmap(bytes); // Auto sniffs the PNG signature
        REQUIRE(img);
        CHECK(img->width == 65);
        CHECK(img->height == 65);
        auto back = heightfield_from_heightmap(*img);
        REQUIRE(back);
        CHECK(back->resolution == 65);
        CHECK(max_diff(hf, *back) <= 1.0f / 65535.0f);
    }
    // the PNG is compressed (a smooth ramp deflates well)
    CHECK(encode_heightmap(hf, HeightmapFormat::Png).size() < 65u * 65u * 2u);
}

TEST_CASE("heightmap: files by extension, atomic export, import into a terrain") {
    const auto dir = std::filesystem::temp_directory_path() / "gamut_heightmap_io";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto hf = ramp(129);
    for (const char* name : {"h.png", "h.r16", "h.RAW"}) {
        REQUIRE(export_heightmap_file(dir / name, hf));
        auto back = import_heightmap_file(dir / name);
        REQUIRE(back);
        CHECK(back->resolution == 129);
        CHECK(max_diff(hf, *back) <= 1.0f / 65535.0f);
    }
    CHECK_FALSE(export_heightmap_file(dir / "h.tga", hf));
    CHECK(heightmap_format_for("a.R16") == HeightmapFormat::Raw16);
    CHECK(heightmap_format_for("a.exr") == HeightmapFormat::Exr);
    CHECK(heightmap_format_for("a.TIFF") == HeightmapFormat::Tiff);
    CHECK(heightmap_format_for("a.tga") == HeightmapFormat::Auto);
    CHECK_FALSE(import_heightmap_file(dir / "missing.png"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("heightmap: resampling, nearest resolution, flips and height ranges") {
    CHECK(nearest_resolution(100) == 129);
    CHECK(nearest_resolution(90) == 65);
    CHECK(nearest_resolution(1) == 33);
    CHECK(nearest_resolution(1024) == 1025);
    CHECK(nearest_resolution(100000) == 4097);
    CHECK(nearest_resolution(49) == 65); // tie between 33 and 65 picks the larger

    // 100 x 100 raw ramp along x: imports at 129, endpoints and monotonicity preserved
    HeightImage img{100, 100, {}};
    img.samples.resize(100 * 100);
    for (std::uint32_t y = 0; y < 100; ++y)
        for (std::uint32_t x = 0; x < 100; ++x) img.samples[y * 100 + x] = static_cast<std::uint16_t>(x * 65535 / 99);
    auto hf = heightfield_from_heightmap(img);
    REQUIRE(hf);
    CHECK(hf->resolution == 129);
    CHECK(hf->heights[hf->index(0, 5)] == doctest::Approx(0.0f));
    CHECK(hf->heights[hf->index(128, 5)] == doctest::Approx(1.0f));
    CHECK(hf->heights[hf->index(64, 5)] == doctest::Approx(0.5f).epsilon(0.01));
    for (std::uint32_t x = 1; x < 129; ++x) CHECK(hf->heights[hf->index(x, 7)] >= hf->heights[hf->index(x - 1, 7)]);

    // explicit resolution, height range and row flip
    HeightImage rows{33, 33, std::vector<std::uint16_t>(33 * 33, 0)};
    for (std::uint32_t x = 0; x < 33; ++x) rows.samples[x] = 65535; // image row 0 is high
    HeightmapImport s;
    s.resolution = 65;
    s.min_height = 0.2f;
    s.max_height = 0.6f;
    auto a = heightfield_from_heightmap(rows, s);
    REQUIRE(a);
    CHECK(a->resolution == 65);
    CHECK(a->heights[a->index(10, 0)] == doctest::Approx(0.6f));
    CHECK(a->heights[a->index(10, 64)] == doctest::Approx(0.2f));
    s.flip_rows = true;
    auto b = heightfield_from_heightmap(rows, s);
    REQUIRE(b);
    CHECK(b->heights[b->index(10, 0)] == doctest::Approx(0.2f));
    CHECK(b->heights[b->index(10, 64)] == doctest::Approx(0.6f));
    s.resolution = 50; // invalid
    CHECK_FALSE(heightfield_from_heightmap(rows, s));
}

TEST_CASE("heightmap: apply keeps paint, foliage and holes and touches every chunk") {
    auto hf = make_flat(33, 0.1f);
    REQUIRE(hf);
    hf->splat[5] = pack_weights({0, 1, 0, 0});
    const auto splat = hf->splat;
    const auto holes = hf->holes;
    const auto rev = hf->revision;
    HeightImage img{2, 2, {0, 65535, 0, 65535}};
    apply_heightmap(*hf, img);
    CHECK(hf->splat == splat);
    CHECK(hf->holes == holes);
    CHECK(hf->revision != rev);
    CHECK(hf->heights[hf->index(32, 0)] == doctest::Approx(1.0f));
    CHECK(hf->heights[hf->index(16, 0)] == doctest::Approx(0.5f));
}

TEST_CASE("heightmap: 8-bit PNGs decode and scale to the full 16-bit range") {
    const auto png = grey8_png(3, 2, {0, 128, 255, 255, 128, 0});
    auto img = decode_heightmap(png, HeightmapFormat::Png);
    REQUIRE(img);
    CHECK(img->width == 3);
    CHECK(img->height == 2);
    CHECK(img->samples[0] == 0);
    CHECK(img->samples[2] == 65535);
    CHECK(img->samples[1] == 128 * 257);
}

TEST_CASE("heightmap: malformed input is rejected with a message, never crashes") {
    CHECK_FALSE(decode_heightmap({}));
    const std::vector<std::uint8_t> odd(33 * 33 * 2 + 1, 0);
    CHECK_FALSE(decode_heightmap(odd, HeightmapFormat::Raw16));
    const std::vector<std::uint8_t> rect(10 * 20 * 2, 0);
    auto r = decode_heightmap(rect, HeightmapFormat::Raw16);
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("square") != std::string::npos);
    auto png = encode_heightmap(ramp(33), HeightmapFormat::Png);
    // truncations at every length and single-byte corruptions
    for (std::size_t n = 0; n + 12 < png.size(); n += 7) // anything short of the IEND chunk
        CHECK_FALSE(decode_heightmap(std::span<const std::uint8_t>(png.data(), n), HeightmapFormat::Png));
    for (std::size_t i = 8; i < png.size(); i += 5) {
        auto bad = png;
        bad[i] ^= 0xa5;
        (void)decode_heightmap(bad, HeightmapFormat::Png); // must not crash or hang
    }
    // a header that claims an enormous image is refused before allocation
    auto huge = grey8_png(2, 2, {0, 0, 0, 0});
    huge[16] = 0x00; huge[17] = 0x01; huge[18] = 0x00; huge[19] = 0x00; // width 65536
    const std::span<std::uint8_t> ihdr(huge.data() + 12, 17);
    const auto crc = zip::crc32(ihdr);
    huge[29] = static_cast<std::uint8_t>(crc >> 24); huge[30] = static_cast<std::uint8_t>(crc >> 16);
    huge[31] = static_cast<std::uint8_t>(crc >> 8); huge[32] = static_cast<std::uint8_t>(crc);
    auto h = decode_heightmap(huge, HeightmapFormat::Png);
    CHECK_FALSE(h);
}
