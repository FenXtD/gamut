// SPDX-License-Identifier: Apache-2.0
// WebP textures (ADR-0802): render::decode_image reads lossy, lossless and alpha WebP through
// libwebp's decoder, and glTF EXT_texture_webp textures import. Fixtures are encoded here with
// libwebp's own encoder (test-only library); the lossy conformance pair is libwebp's
// examples/test.webp, checked against upstream dwebp's decode.
#include "gltf_writer.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/render/image.hpp"

#include "doctest.h"
#include "webp/encode.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;

namespace {

// `checker`: a hard-edged 4-pixel blue checkerboard (lossless only; 4:2:0 lossy chroma blurs it).
render::Image pattern(std::uint32_t w, std::uint32_t h, bool checker = true) {
    render::Image img;
    img.width = w;
    img.height = h;
    img.pixels.resize(std::size_t{w} * h * 4);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = &img.pixels[(std::size_t{y} * w + x) * 4];
            p[0] = static_cast<std::uint8_t>(x * 255 / (w - 1));
            p[1] = static_cast<std::uint8_t>(y * 255 / (h - 1));
            p[2] = checker ? static_cast<std::uint8_t>(((x / 4) ^ (y / 4)) & 1 ? 200 : 40)
                           : static_cast<std::uint8_t>((x + y) * 255 / (w + h - 2));
            p[3] = static_cast<std::uint8_t>(x < w / 2 ? 255 : (y * 255 / (h - 1)));
        }
    return img;
}

// `exact`: keep the RGB of fully transparent pixels (the encoder otherwise discards it), so a
// lossless round trip can be compared byte for byte.
std::vector<std::uint8_t> encode(const render::Image& img, bool lossless) {
    WebPConfig config;
    REQUIRE(WebPConfigInit(&config));
    config.lossless = lossless ? 1 : 0;
    config.quality = lossless ? 75.0f : 90.0f;
    config.exact = 1;
    WebPPicture pic;
    REQUIRE(WebPPictureInit(&pic));
    pic.use_argb = lossless ? 1 : 0;
    pic.width = static_cast<int>(img.width);
    pic.height = static_cast<int>(img.height);
    REQUIRE(WebPPictureImportRGBA(&pic, img.pixels.data(), static_cast<int>(img.width * 4)));
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;
    const int ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    REQUIRE(ok);
    std::vector<std::uint8_t> v(writer.mem, writer.mem + writer.size);
    WebPMemoryWriterClear(&writer);
    return v;
}

double mean_abs_diff(const render::Image& a, const render::Image& b, int channel) {
    double sum = 0;
    for (std::size_t i = static_cast<std::size_t>(channel); i < a.pixels.size(); i += 4)
        sum += std::abs(int{a.pixels[i]} - int{b.pixels[i]});
    return sum / static_cast<double>(a.pixels.size() / 4);
}

} // namespace

TEST_CASE("webp: lossy decode of libwebp's examples/test.webp is bit-exact with upstream dwebp") {
    auto webp = fs::read_binary(fs::Path(GAMUT_LIBWEBP_EXAMPLES_DIR) / "test.webp");
    auto ref = render::load_image(fs::Path(GAMUT_LIBWEBP_EXAMPLES_DIR) / "test_ref.ppm");
    REQUIRE(webp.ok());
    REQUIRE_MESSAGE(ref.ok(), ref.error().message);
    CHECK(render::is_webp_image(webp.value()));
    auto img = render::decode_image(webp.value());
    REQUIRE_MESSAGE(img.ok(), img.error().message);
    REQUIRE(img->width == ref->width);
    REQUIRE(img->height == ref->height);
    // test_ref.ppm predates libwebp's current YUV->RGB rounding: upstream dwebp 1.6.0 itself
    // differs from it by at most 1 in 13,265 of 49,152 values. The exact check is against
    // dwebp 1.6.0's own output (FNV-1a 64 of its RGB bytes, from libwebp's CMake build); libwebp's
    // C, SSE2 and NEON decode paths are bit-exact with each other.
    int worst = 0;
    std::uint64_t fnv = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < img->pixels.size(); ++i) {
        if (i % 4 == 3) {
            CHECK(img->pixels[i] == 255);
            continue;
        }
        worst = std::max(worst, std::abs(int{img->pixels[i]} - int{ref->pixels[i]}));
        fnv = (fnv ^ img->pixels[i]) * 0x100000001b3ull;
    }
    CHECK(worst <= 1);
    CHECK(fnv == 0x3715e8a39ea13eb5ull);
}

TEST_CASE("webp: lossless RGBA round-trips exactly; lossy with alpha stays close") {
    const render::Image src = pattern(67, 45); // odd sizes exercise chroma subsampling edges
    auto lossless = render::decode_image(encode(src, true));
    REQUIRE_MESSAGE(lossless.ok(), lossless.error().message);
    CHECK(lossless->width == src.width);
    CHECK(lossless->height == src.height);
    CHECK(lossless->pixels == src.pixels);

    const render::Image smooth = pattern(67, 45, false);
    auto lossy = render::decode_image(encode(smooth, false));
    REQUIRE_MESSAGE(lossy.ok(), lossy.error().message);
    REQUIRE(lossy->pixels.size() == smooth.pixels.size());
    for (int c = 0; c < 3; ++c) CHECK(mean_abs_diff(*lossy, smooth, c) < 4.0);
    CHECK(mean_abs_diff(*lossy, smooth, 3) < 1.0); // alpha is coded losslessly by default
}

TEST_CASE("webp: corrupt, truncated and oversized files fail with a message, never crash") {
    const std::vector<std::uint8_t> good = encode(pattern(32, 32), false);
    const std::vector<std::uint8_t> good_ll = encode(pattern(32, 32), true);
    std::vector<std::uint8_t> header(good.begin(), good.begin() + 12);
    auto bad = render::decode_image(header);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("WebP") != std::string::npos);
    for (const auto* stream : {&good, &good_ll}) {
        for (std::size_t cut = 12; cut < stream->size(); ++cut)
            (void)render::decode_image(std::span(stream->data(), cut));
        for (std::size_t at = 12; at < stream->size(); ++at) {
            std::vector<std::uint8_t> f = *stream;
            f[at] ^= 0x5a;
            auto r = render::decode_image(f);
            if (r.ok()) CHECK(r->pixels.size() == std::size_t{r->width} * r->height * 4);
        }
    }
    // Every byte after the header garbage: rejected.
    std::vector<std::uint8_t> garbage = good;
    for (std::size_t i = 20; i < garbage.size(); ++i) garbage[i] = 0xff;
    CHECK_FALSE(render::decode_image(garbage).ok());
}

TEST_CASE("webp: .webp files are texture assets") {
    CHECK(assets::kind_for_extension(".webp") == assets::AssetKind::Texture);
    CHECK(assets::kind_for_extension(".WEBP") == assets::AssetKind::Texture);
}

namespace {

// A one-triangle glTF whose base colour texture has an EXT_texture_webp source and, optionally, a
// PNG fallback `source` of a different size (so the test can tell which one was used).
std::string webp_gltf(const std::vector<std::uint8_t>& webp, const std::vector<std::uint8_t>* png_fallback, bool required) {
    std::vector<float> pos = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    std::vector<std::uint8_t> bin(reinterpret_cast<const std::uint8_t*>(pos.data()),
                                  reinterpret_cast<const std::uint8_t*>(pos.data()) + pos.size() * 4);
    const std::string images = png_fallback
                                   ? std::format(R"([{{"uri": "data:image/png;base64,{}"}}, {{"uri": "data:image/webp;base64,{}"}}])",
                                                 test::base64(*png_fallback), test::base64(webp))
                                   : std::format(R"([{{"uri": "data:image/webp;base64,{}"}}])", test::base64(webp));
    const std::string texture = png_fallback ? R"({"source": 0, "extensions": {"EXT_texture_webp": {"source": 1}}})"
                                             : R"({"extensions": {"EXT_texture_webp": {"source": 0}}})";
    return std::format(R"({{
  "asset": {{"version": "2.0"}},
  "extensionsUsed": ["EXT_texture_webp"]{0},
  "buffers": [{{"byteLength": 36, "uri": "data:application/octet-stream;base64,{1}"}}],
  "bufferViews": [{{"buffer": 0, "byteOffset": 0, "byteLength": 36}}],
  "accessors": [{{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0,0,0], "max": [1,1,0]}}],
  "images": {2},
  "textures": [{3}],
  "materials": [{{"pbrMetallicRoughness": {{"baseColorTexture": {{"index": 0}}}}}}],
  "meshes": [{{"primitives": [{{"attributes": {{"POSITION": 0}}, "material": 0}}]}}],
  "nodes": [{{"mesh": 0}}], "scenes": [{{"nodes": [0]}}], "scene": 0
}})",
                       required ? R"(, "extensionsRequired": ["EXT_texture_webp"])" : "", test::base64(bin), images, texture);
}

assets::ModelImportSettings texture_settings() {
    assets::ModelImportSettings s;
    s.optimize_meshes = false;
    s.lods = 0;
    s.generate_tangents = false;
    return s;
}

} // namespace

TEST_CASE("gltf import: EXT_texture_webp textures import, preferred over the fallback source") {
    const render::Image src = pattern(16, 8);
    const std::vector<std::uint8_t> webp = encode(src, true);
    auto png = render::encode_png(pattern(4, 4));
    REQUIRE(png.ok());
    for (const bool with_fallback : {false, true}) {
        CAPTURE(with_fallback);
        assets::ImportResult res;
        const std::string text = webp_gltf(webp, with_fallback ? &png.value() : nullptr, !with_fallback);
        auto model = assets::import_gltf_memory(std::vector<std::uint8_t>(text.begin(), text.end()), "webp.gltf",
                                                texture_settings(), &res);
        REQUIRE_MESSAGE(model.ok(), model.error().message);
        for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("not supported") == std::string::npos, w);
        for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("unsupported image") == std::string::npos, w);
        REQUIRE(model->textures.size() == 1);
        REQUIRE_FALSE(model->textures[0].mips.empty());
        CHECK(model->textures[0].mips[0].width == 16);
        CHECK(model->textures[0].mips[0].height == 8);
        CHECK(model->textures[0].mips[0].pixels == src.pixels);
        REQUIRE(model->materials.size() == 1);
        CHECK(model->materials[0].base_color_texture == 0);
    }
}
