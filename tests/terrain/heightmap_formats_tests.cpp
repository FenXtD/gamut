// SPDX-License-Identifier: Apache-2.0
// Floating-point and tiled heightmap interchange (ADR-1278): OpenEXR, TIFF/GeoTIFF, PFM and raw
// 32-bit decoding against files written by the reference encoders (OpenEXR 3.5, tifffile; see
// tests/data/heightmaps/README.md), encoder round trips, tile sets and malformed-input rejection.
#include "gamut/core/fs.hpp"
#include "gamut/terrain/terrain.hpp"

#include <doctest.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <ostream>
#include <random>
#include <string>

using namespace gamut;
using namespace gamut::terrain;

namespace {
const std::filesystem::path kData = std::filesystem::path(GAMUT_SOURCE_DIR) / "tests/data/heightmaps";

std::vector<std::uint8_t> load(const std::string& name) {
    auto bytes = fs::read_binary(kData / name);
    REQUIRE_MESSAGE(bytes, name);
    return std::move(*bytes);
}

HeightImage decode_file(const std::string& name) {
    const auto bytes = load(name);
    auto img = decode_heightmap(bytes); // Auto: every fixture is sniffed by its signature
    REQUIRE_MESSAGE(img, name << ": " << (img ? std::string() : img.error().message));
    return std::move(*img);
}

// The fixture pattern: 17 x 9, value 10x + 3y (+ 0.25 in float files).
void check_pattern(const HeightImage& img, float offset, const std::string& name, float scale = 1.0f) {
    INFO(name);
    REQUIRE(img.width == 17);
    REQUIRE(img.height == 9);
    for (std::uint32_t y = 0; y < 9; ++y)
        for (std::uint32_t x = 0; x < 17; ++x) {
            const float want = static_cast<float>(10 * x + 3 * y) * scale + offset;
            const std::size_t i = std::size_t{y} * 17 + x;
            const float got = img.is_float() ? img.values[i] : static_cast<float>(img.samples[i]);
            if (got != want) {
                FAIL_CHECK("pixel " << x << "," << y << " is " << got << ", want " << want);
                return;
            }
        }
}

std::vector<float> raw_floats(const std::string& name) {
    const auto bytes = load(name);
    std::vector<float> v(bytes.size() / 4);
    std::memcpy(v.data(), bytes.data(), v.size() * 4);
    return v;
}

Heightfield bumpy(std::uint32_t res) {
    auto hf = make_flat(res);
    REQUIRE(hf);
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> d(0.0f, 1.0f);
    for (float& h : hf->heights) h = d(rng);
    return std::move(*hf);
}
} // namespace

TEST_CASE("heightmap formats: OpenEXR from the reference encoder decodes exactly") {
    for (const char* c : {"none", "rle", "zips", "zip", "piz", "pxr24"}) {
        check_pattern(decode_file(std::string("f32_") + c + ".exr"), 0.25f, std::string("f32 ") + c);
        check_pattern(decode_file(std::string("f16_") + c + ".exr"), 0.25f, std::string("f16 ") + c);
    }
    check_pattern(decode_file("f32_tiled_zip.exr"), 0.25f, "tiled");
    check_pattern(decode_file("rgb_piz.exr"), 0.25f, "R channel of an RGB image");
    // Many distinct values: the PIZ Huffman table and wavelet are exercised for real.
    for (const char* name : {"noise_piz_80x64", "noise32_piz_80x64", "noise32_pxr24_80x64"}) {
        INFO(name);
        const HeightImage img = decode_file(std::string(name) + ".exr");
        const std::vector<float> want = raw_floats(std::string(name) + ".f32");
        REQUIRE(img.width == 80);
        REQUIRE(img.height == 64);
        REQUIRE(img.values.size() == want.size());
        std::size_t wrong = 0;
        for (std::size_t i = 0; i < want.size(); ++i) wrong += img.values[i] != want[i];
        CHECK(wrong == 0);
    }
    // B44 is lossy texture compression nobody uses for heights: refused by name.
    const auto b44 = decode_heightmap(load("f16_b44.exr"));
    REQUIRE_FALSE(b44);
    CHECK(b44.error().message.find("B44") != std::string::npos);
}

TEST_CASE("heightmap formats: TIFF and GeoTIFF variants decode exactly") {
    check_pattern(decode_file("f32_none.tif"), 0.25f, "f32 uncompressed");
    check_pattern(decode_file("f32_lzw_pred3.tif"), 0.25f, "f32 LZW + float predictor");
    check_pattern(decode_file("f16_deflate.tif"), 0.25f, "f16 deflate + float predictor");
    check_pattern(decode_file("f64_strips.tif"), 0.25f, "f64 in 4-row strips");
    const HeightImage u16 = decode_file("u16_lzw_pred2_be.tif");
    CHECK_FALSE(u16.is_float()); // 16-bit unsigned stays integer: full precision, PNG-like range
    check_pattern(u16, 0.0f, "u16 big-endian LZW + horizontal predictor");
    check_pattern(decode_file("u8_packbits.tif"), 0.0f, "u8 PackBits (scaled to 16 bits like 8-bit PNG)", 257.0f);
    check_pattern(decode_file("u16_planar_rgb.tif"), 0.0f, "first plane of planar RGB");
    // Signed 16-bit in 16 x 16 deflate tiles with a GDAL no-data value at (0, 0).
    const HeightImage nd = decode_file("i16_deflate_tiled_nodata.tif");
    REQUIRE(nd.is_float());
    CHECK(std::isnan(nd.values[0]));
    HeightImage fixed = nd;
    fixed.values[0] = 0.0f;
    check_pattern(fixed, 0.0f, "i16 tiled");
    // The no-data pixel does not drag the range down to -9999.
    const auto [lo, hi] = heightmap_value_range(nd);
    CHECK(lo == 3.0f);
    CHECK(hi == 184.0f);
}

TEST_CASE("heightmap formats: PFM and non-square raw") {
    check_pattern(decode_file("f32_ref.pfm"), 0.25f, "PFM (bottom-up rows are flipped)");
    std::vector<std::uint8_t> raw(17 * 9 * 4);
    for (std::uint32_t i = 0; i < 17 * 9; ++i) {
        const float v = static_cast<float>(10 * (i % 17) + 3 * (i / 17)) + 0.25f;
        std::memcpy(raw.data() + 4 * i, &v, 4);
    }
    check_pattern(*decode_heightmap(raw, HeightmapFormat::Raw32, 17), 0.25f, "raw32 with a width");
    CHECK_FALSE(decode_heightmap(raw, HeightmapFormat::Raw32)); // not square without the width
    CHECK_FALSE(decode_heightmap(raw, HeightmapFormat::Raw32, 16)); // does not divide
    std::vector<std::uint8_t> r16(17 * 9 * 2, 0);
    r16[2] = 0xff;
    r16[3] = 0xff;
    const auto img = decode_heightmap(r16, HeightmapFormat::Raw16, 17);
    REQUIRE(img);
    CHECK(img->height == 9);
    CHECK(img->samples[1] == 65535);
}

TEST_CASE("heightmap formats: float import maps a source range onto the height range") {
    const HeightImage img = decode_file("f32_none.tif"); // 0.25 .. 184.25
    HeightmapImport s;
    s.resolution = 33;
    auto auto_range = heightfield_from_heightmap(img, s);
    REQUIRE(auto_range);
    CHECK(auto_range->heights.front() == doctest::Approx(0.0f));
    CHECK(auto_range->heights.back() == doctest::Approx(1.0f));
    s.source_low = 0.0f;
    s.source_high = 368.5f; // the image spans the lower half
    s.min_height = 0.2f;
    s.max_height = 0.6f;
    auto fixed = heightfield_from_heightmap(img, s);
    REQUIRE(fixed);
    CHECK(fixed->heights.back() == doctest::Approx(0.4f).epsilon(1e-4));
    CHECK(fixed->heights.front() == doctest::Approx(0.2f + 0.4f * 0.25f / 368.5f).epsilon(1e-4));
    // A non-square image lands on the nearest valid resolution of its longer side.
    auto def = heightfield_from_heightmap(img);
    REQUIRE(def);
    CHECK(def->resolution == 33);
    // Stamps take float images too.
    auto stamp = stamp_from_heightmap(img);
    REQUIRE(stamp);
    CHECK(stamp->values.front() == doctest::Approx(0.0f));
    CHECK(stamp->values.back() == doctest::Approx(1.0f));
}

TEST_CASE("heightmap formats: float exports round trip in metres through every format") {
    const auto dir = std::filesystem::temp_directory_path() / "gamut_heightmap_formats";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const Heightfield hf = bumpy(65);
    for (const char* name : {"h.exr", "h.tif", "h.tiff", "h.pfm", "h.r32"}) {
        INFO(name);
        REQUIRE(export_heightmap_file(dir / name, hf, 512.0f));
        auto bytes = fs::read_binary(dir / name);
        REQUIRE(bytes);
        auto img = decode_heightmap(*bytes, heightmap_format_for(dir / name));
        REQUIRE(img);
        REQUIRE(img->is_float());
        REQUIRE(img->values.size() == hf.heights.size());
        std::size_t wrong = 0;
        for (std::size_t i = 0; i < hf.heights.size(); ++i) wrong += img->values[i] != hf.heights[i] * 512.0f;
        CHECK(wrong == 0); // bit exact: no 16-bit quantization
        HeightmapImport s;
        s.source_low = 0.0f;
        s.source_high = 512.0f;
        auto back = import_heightmap_file(dir / name, s);
        REQUIRE(back);
        float diff = 0.0f;
        for (std::size_t i = 0; i < hf.heights.size(); ++i) diff = std::max(diff, std::abs(back->heights[i] - hf.heights[i]));
        CHECK(diff < 1e-6f);
    }
    // The EXR writer's output is small (ZIP) and the TIFF one too (Deflate + float predictor)
    // on a smooth terrain with 8-bit steps (full-precision float mantissas do not compress, for
    // OpenEXR's own writer either).
    auto smooth = make_flat(65);
    REQUIRE(smooth);
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x)
            smooth->heights[smooth->index(x, z)] =
                std::round(64.0f + 32.0f * std::sin(0.1f * static_cast<float>(x)) * std::cos(0.07f * static_cast<float>(z))) / 128.0f;
    const auto raw = encode_heightmap(*smooth, HeightmapFormat::Raw32);
    CHECK(encode_heightmap(*smooth, HeightmapFormat::Exr).size() < raw.size());
    CHECK(encode_heightmap(*smooth, HeightmapFormat::Tiff).size() < raw.size());
    std::filesystem::remove_all(dir);
}

TEST_CASE("heightmap formats: tile sets are found, ordered and joined") {
    auto set = find_heightmap_tiles(kData / "tiles/hm_x1_y1.tif");
    REQUIRE(set);
    CHECK(set->columns == 3);
    CHECK(set->rows == 2);
    REQUIRE(set->files.size() == 6);
    CHECK(set->files[0].filename() == "hm_x0_y0.tif");
    CHECK(set->files[5].filename() == "hm_x2_y1.tif"); // "other_x0_y0" is not part of the set
    auto joined = load_heightmap_tiles(kData / "tiles/hm_x0_y0.tif", true);
    REQUIRE(joined);
    REQUIRE(joined->width == 13);
    REQUIRE(joined->height == 7);
    std::size_t wrong = 0;
    for (std::uint32_t y = 0; y < 7; ++y)
        for (std::uint32_t x = 0; x < 13; ++x) wrong += joined->samples[std::size_t{y} * 13 + x] != 10 * x + 3 * y;
    CHECK(wrong == 0);
    auto apart = load_heightmap_tiles(kData / "tiles/hm_x0_y0.tif", false);
    REQUIRE(apart);
    CHECK(apart->width == 15);
    CHECK(apart->height == 8);

    // In memory: float and integer tiles mix; mismatched tiles and incomplete grids fail.
    HeightImage a, b;
    a.width = b.width = 3;
    a.height = b.height = 2;
    a.samples = {1, 2, 3, 4, 5, 6};
    b.values = {3.5f, 7, 8, 6.5f, 9, 10};
    const HeightImage pair[] = {a, b};
    auto j = join_heightmap_tiles(pair, 2, true);
    REQUIRE(j);
    REQUIRE(j->is_float());
    CHECK(j->width == 5);
    CHECK(j->values[2] == 3.5f); // the right tile's shared column wins
    CHECK(j->values[4] == 8.0f);
    CHECK_FALSE(join_heightmap_tiles(pair, 3, false));
    HeightImage tall = b;
    tall.height = 3;
    tall.values.resize(9, 0.0f);
    const HeightImage bad_row[] = {a, tall};
    CHECK_FALSE(join_heightmap_tiles(bad_row, 2, false));

    const auto dir = std::filesystem::temp_directory_path() / "gamut_heightmap_tiles";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const Heightfield hf = bumpy(33);
    for (const char* name : {"t_y0_x0.r16", "t_y0_x1.r16", "t_y1_x1.r16"}) REQUIRE(export_heightmap_file(dir / name, hf));
    auto missing = find_heightmap_tiles(dir / "t_y0_x0.r16");
    REQUIRE_FALSE(missing);
    CHECK(missing.error().message.find("missing") != std::string::npos);
    REQUIRE(export_heightmap_file(dir / "t_y1_x0.r16", hf));
    auto grid = load_heightmap_tiles(dir / "t_y1_x1.r16", true);
    REQUIRE(grid);
    CHECK(grid->width == 65);
    CHECK(grid->height == 65);
    for (const char* name : {"L3DT_x0y0.r16", "L3DT_x1y0.r16"}) REQUIRE(export_heightmap_file(dir / name, hf));
    auto l3dt = find_heightmap_tiles(dir / "L3DT_x1y0.r16");
    REQUIRE(l3dt);
    CHECK(l3dt->columns == 2);
    CHECK_FALSE(find_heightmap_tiles(dir / "plain.r16"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("heightmap formats: malformed files are rejected, never crash") {
    std::vector<std::vector<std::uint8_t>> seeds;
    for (const char* name : {"f32_zip.exr", "f16_piz.exr", "f32_pxr24.exr", "f32_rle.exr", "f32_tiled_zip.exr", "f32_lzw_pred3.tif",
                             "i16_deflate_tiled_nodata.tif", "u8_packbits.tif", "f32_ref.pfm"})
        seeds.push_back(load(name));
    const Heightfield hf = bumpy(33);
    seeds.push_back(encode_heightmap(hf, HeightmapFormat::Exr));
    seeds.push_back(encode_heightmap(hf, HeightmapFormat::Tiff));
    std::mt19937 rng(11);
    for (const auto& seed : seeds) {
        for (std::size_t n = 0; n < seed.size(); n += std::max<std::size_t>(1, seed.size() / 61))
            (void)decode_heightmap(std::span<const std::uint8_t>(seed.data(), n)); // truncations
        for (int k = 0; k < 300; ++k) {
            auto bad = seed;
            const int flips = 1 + static_cast<int>(rng() % 4);
            for (int f = 0; f < flips; ++f) bad[rng() % bad.size()] ^= static_cast<std::uint8_t>(1 + rng() % 255);
            auto r = decode_heightmap(bad);
            if (r) CHECK(r->valid()); // whatever decodes is self-consistent
        }
    }
    // Headers that claim enormous images are refused before allocating.
    std::string pfm = "Pf\n100000 100000\n-1.0\n";
    std::vector<std::uint8_t> p(pfm.begin(), pfm.end());
    p.resize(p.size() + 64, 0);
    CHECK_FALSE(decode_heightmap(p));
    CHECK_FALSE(decode_heightmap(std::vector<std::uint8_t>{'I', 'I', 43, 0, 8, 0, 0, 0})); // BigTIFF
}
