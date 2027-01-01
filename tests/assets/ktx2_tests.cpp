// SPDX-License-Identifier: Apache-2.0
// KTX2 / Basis Universal textures (ADR-0803): ETC1S, UASTC (Zstd, mips), XUASTC and UASTC HDR
// files decode through render::decode_image / decode_image_hdr, import as texture assets and as
// glTF KHR_texture_basisu textures. Fixtures: tests/data/ktx2 (see its README) and the pinned
// Basis Universal download's test_files.
#include "gltf_writer.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/texture_compression.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/render/image.hpp"

#include "doctest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <ostream>
#include <span>
#include <string>
#include <vector>

using namespace gamut;

namespace {

const fs::Path kDir{GAMUT_KTX2_DIR};
const fs::Path kUpstream{GAMUT_BASISU_TEST_FILES};

std::vector<std::uint8_t> bytes(const fs::Path& p) {
    auto b = fs::read_binary(p);
    REQUIRE_MESSAGE(b.ok(), p.string());
    return std::move(b).value();
}

// PSNR in dB over the channels [first, last].
double psnr(const render::Image& a, const render::Image& b, int first, int last) {
    double se = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) {
        const int c = static_cast<int>(i % 4);
        if (c < first || c > last) continue;
        const double d = static_cast<double>(a.pixels[i]) - static_cast<double>(b.pixels[i]);
        se += d * d;
        ++n;
    }
    if (se == 0) return 99.0;
    return 10.0 * std::log10(255.0 * 255.0 / (se / static_cast<double>(n)));
}

void check_ldr(const fs::Path& ktx2, const fs::Path& png, double rgb_db, double alpha_db) {
    CAPTURE(ktx2.string());
    const auto data = bytes(ktx2);
    CHECK(render::is_ktx2_image(data));
    CHECK_FALSE(render::is_hdr_image(data));
    auto img = render::decode_image(data);
    REQUIRE_MESSAGE(img.ok(), img.error().message);
    auto ref = render::load_image(png);
    REQUIRE(ref.ok());
    REQUIRE(img->width == ref->width);
    REQUIRE(img->height == ref->height);
    const double rgb = psnr(*img, *ref, 0, 2), a = psnr(*img, *ref, 3, 3);
    MESSAGE(ktx2.filename().string(), ": RGB PSNR ", rgb, " dB, alpha PSNR ", a, " dB");
    CHECK(rgb > rgb_db);
    CHECK(a > alpha_db);
}

} // namespace

TEST_CASE("ktx2: ETC1S, UASTC+Zstd and XUASTC files decode close to their source images") {
    check_ldr(kDir / "uastc_zstd_mips.ktx2", kDir / "pattern.png", 40.0, 40.0);
    check_ldr(kDir / "etc1s_alpha.ktx2", kDir / "pattern.png", 30.0, 30.0);
    check_ldr(kUpstream / "kodim23.ktx2", kUpstream / "kodim23.png", 28.0, 90.0);
    check_ldr(kUpstream / "kodim01.ktx2", kUpstream / "kodim01.png", 28.0, 45.0); // XUASTC codes opaque alpha near 255
    auto x = render::decode_image(bytes(kUpstream / "base_xuastc_zstd.ktx2"));
    REQUIRE_MESSAGE(x.ok(), x.error().message);
    CHECK(x->width == 512);
    CHECK(x->height == 512);
}

TEST_CASE("ktx2: UASTC HDR decodes to linear float; as LDR it is clamped to sRGB") {
    const auto data = bytes(kDir / "uastc_hdr.ktx2");
    CHECK(render::is_hdr_image(data));
    auto hdr = render::decode_image_hdr(data);
    REQUIRE_MESSAGE(hdr.ok(), hdr.error().message);
    auto ref = render::decode_image_hdr(bytes(kDir / "pattern.hdr"));
    REQUIRE(ref.ok());
    REQUIRE(hdr->width == ref->width);
    REQUIRE(hdr->height == ref->height);
    // ASTC HDR blocks share endpoints across channels, so error is measured against each texel's
    // brightest channel (a dim channel beside a bright one is coded coarsely by design).
    double worst = 0, sum = 0;
    for (std::size_t p = 0; p < hdr->pixels.size(); p += 4) {
        const double peak = std::max({0.25, static_cast<double>(ref->pixels[p]), static_cast<double>(ref->pixels[p + 1]),
                                      static_cast<double>(ref->pixels[p + 2])});
        for (std::size_t c = 0; c < 3; ++c) {
            const double e = std::abs(static_cast<double>(hdr->pixels[p + c]) - static_cast<double>(ref->pixels[p + c])) / peak;
            worst = std::max(worst, e);
            sum += e;
        }
    }
    const double mean = sum / static_cast<double>(hdr->pixels.size() / 4 * 3);
    MESSAGE("uastc_hdr.ktx2: error relative to the texel peak: worst ", worst, ", mean ", mean);
    // Upstream's own unpack (basisu -unpack, RGBA_HALF) measures the same worst 0.358 / mean 0.0149:
    // the worst texel sits on a hard edge of the pattern, so this is codec error, not decoder error.
    CHECK(worst < 0.40);
    CHECK(mean < 0.02);
    // Bit-exact against the upstream reference unpack (half-float values, so exact in float).
    struct Texel { std::uint32_t x, y; float r, g, b; };
    constexpr Texel kRef[] = {
        {0, 0, 0.0017099380493164062F, 0.0014095306396484375F, 0.246337890625F},
        {1, 0, 0.0360107421875F, 0.026824951171875F, 0.279296875F},
        {3, 4, 0.10064697265625F, 0.198486328125F, 0.233642578125F},
        {29, 17, 1.8291015625F, 0.69775390625F, 0.243408203125F},
        {40, 23, 2.64453125F, 0.955078125F, 0.251708984375F},
        {63, 47, 3.884765625F, 1.9873046875F, 0.247802734375F},
    };
    for (const auto& t : kRef) {
        const std::size_t i = (static_cast<std::size_t>(t.y) * hdr->width + t.x) * 4;
        CAPTURE(t.x);
        CAPTURE(t.y);
        CHECK(hdr->pixels[i] == t.r);
        CHECK(hdr->pixels[i + 1] == t.g);
        CHECK(hdr->pixels[i + 2] == t.b);
    }
    auto ldr = render::decode_image(data);
    REQUIRE_MESSAGE(ldr.ok(), ldr.error().message);
    CHECK(ldr->pixel(ldr->width - 1, 0) != 0);
    // An LDR KTX2 read through the HDR path is sRGB-decoded to linear.
    auto lin = render::decode_image_hdr(bytes(kDir / "uastc_zstd_mips.ktx2"));
    REQUIRE(lin.ok());
    CHECK(lin->pixels.size() == std::size_t{64} * 48 * 4);
}

TEST_CASE("ktx2: corrupt, truncated and non-Basis files fail with a message, never crash") {
    for (const char* name : {"uastc_zstd_mips.ktx2", "etc1s_alpha.ktx2", "uastc_hdr.ktx2"}) {
        CAPTURE(name);
        const auto good = bytes(kDir / name);
        for (std::size_t cut = 0; cut < good.size(); cut += 7) {
            const std::span<const std::uint8_t> part(good.data(), cut);
            (void)render::decode_image(part);
            (void)render::decode_image_hdr(part);
        }
        for (std::size_t at = 12; at < good.size(); ++at) {
            std::vector<std::uint8_t> f = good;
            f[at] ^= 0x5a;
            auto r = render::decode_image(f);
            if (r.ok()) CHECK(r->pixels.size() == std::size_t{r->width} * r->height * 4);
        }
    }
    // A raw (non-Basis) KTX2: VK_FORMAT_R8G8B8A8_UNORM, 1x1, no supercompression.
    std::vector<std::uint8_t> raw = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'};
    const auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) raw.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    u32(37); u32(1); u32(1); u32(1); u32(0); u32(0); u32(1); u32(1); u32(0);
    for (int i = 0; i < 4; ++i) u32(0);                      // dfd/kvd offsets and lengths
    for (int i = 0; i < 2; ++i) u32(0);                      // sgd offset (u64)
    for (int i = 0; i < 2; ++i) u32(0);                      // sgd length (u64)
    const std::uint32_t level_offset = static_cast<std::uint32_t>(raw.size()) + 24;
    u32(level_offset); u32(0); u32(4); u32(0); u32(4); u32(0); // one level: offset, size, uncompressed size
    for (int i = 0; i < 4; ++i) raw.push_back(0x80);
    auto bad = render::decode_image(raw);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("Basis") != std::string::npos);
}

TEST_CASE("ktx2: unaligned levels are rejected and unaligned buffers decode (ADR-2497)") {
    const auto good = bytes(kDir / "uastc_zstd_mips.ktx2");
    const auto ref = render::decode_image(good);
    REQUIRE(ref.ok());
    // Found by the KTX2 libFuzzer target: clearing the Zstandard scheme makes the transcoder read
    // the compressed bytes in place as UASTC blocks, at odd offsets (UBSan: misaligned access).
    std::vector<std::uint8_t> raw = good;
    raw[44] = 0;
    auto bad = render::decode_image(raw);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("aligned") != std::string::npos);
    CHECK_FALSE(render::ktx2_info(raw).ok());
    CHECK_FALSE(render::transcode_ktx2_levels(raw, 0, 1, render::Ktx2Target::BC7).ok());
    // A valid file at an odd address (an image in a .glb buffer view) decodes as when aligned.
    std::vector<std::uint8_t> shifted(good.size() + 1);
    std::copy(good.begin(), good.end(), shifted.begin() + 1);
    const std::span<const std::uint8_t> odd(shifted.data() + 1, good.size());
    const auto moved = render::decode_image(odd);
    REQUIRE(moved.ok());
    CHECK(moved->pixels == ref->pixels);
    const auto levels = render::transcode_ktx2_levels(odd, 0, 2, render::Ktx2Target::BC7);
    REQUIRE(levels.ok());
    CHECK(levels->size() == 2);
}

TEST_CASE("ktx2: .ktx2 files are texture assets and import with mips (LDR) or as HDR") {
    CHECK(assets::kind_for_extension(".ktx2") == assets::AssetKind::Texture);
    auto ldr = assets::import_texture(kDir / "uastc_zstd_mips.ktx2", {});
    REQUIRE_MESSAGE(ldr.ok(), ldr.error().message);
    CHECK_FALSE(ldr->hdr);
    REQUIRE_FALSE(ldr->mips.empty());
    CHECK(ldr->mips[0].width == 64);
    CHECK(ldr->mips[0].height == 48);
    CHECK(ldr->mips.size() > 1);
    auto hdr = assets::import_texture(kDir / "uastc_hdr.ktx2", {});
    REQUIRE_MESSAGE(hdr.ok(), hdr.error().message);
    CHECK(hdr->hdr);
    CHECK(hdr->hdr_width == 64);
}

TEST_CASE("gltf import: KHR_texture_basisu textures import, with or without a fallback source") {
    const auto ktx2 = bytes(kDir / "uastc_zstd_mips.ktx2");
    auto png = render::encode_png(render::Image{2, 2, std::vector<std::uint8_t>(16, 255)});
    REQUIRE(png.ok());
    std::vector<float> pos = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    std::vector<std::uint8_t> bin(reinterpret_cast<const std::uint8_t*>(pos.data()),
                                  reinterpret_cast<const std::uint8_t*>(pos.data()) + pos.size() * 4);
    for (const bool with_fallback : {false, true}) {
        CAPTURE(with_fallback);
        const std::string images =
            with_fallback ? std::format(R"([{{"uri": "data:image/png;base64,{}"}}, {{"uri": "data:image/ktx2;base64,{}"}}])",
                                        test::base64(png.value()), test::base64(ktx2))
                          : std::format(R"([{{"uri": "data:image/ktx2;base64,{}"}}])", test::base64(ktx2));
        const std::string texture = with_fallback ? R"({"source": 0, "extensions": {"KHR_texture_basisu": {"source": 1}}})"
                                                  : R"({"extensions": {"KHR_texture_basisu": {"source": 0}}})";
        const std::string text = std::format(R"({{
  "asset": {{"version": "2.0"}},
  "extensionsUsed": ["KHR_texture_basisu"]{0},
  "buffers": [{{"byteLength": 36, "uri": "data:application/octet-stream;base64,{1}"}}],
  "bufferViews": [{{"buffer": 0, "byteOffset": 0, "byteLength": 36}}],
  "accessors": [{{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0,0,0], "max": [1,1,0]}}],
  "images": {2},
  "textures": [{3}],
  "materials": [{{"pbrMetallicRoughness": {{"baseColorTexture": {{"index": 0}}}}}}],
  "meshes": [{{"primitives": [{{"attributes": {{"POSITION": 0}}, "material": 0}}]}}],
  "nodes": [{{"mesh": 0}}], "scenes": [{{"nodes": [0]}}], "scene": 0
}})",
                                             with_fallback ? "" : R"(, "extensionsRequired": ["KHR_texture_basisu"])",
                                             test::base64(bin), images, texture);
        assets::ModelImportSettings s;
        s.optimize_meshes = false;
        s.lods = 0;
        s.generate_tangents = false;
        s.texture_compression = "astc4x4";
        assets::ImportResult res;
        auto model = assets::import_gltf_memory(std::vector<std::uint8_t>(text.begin(), text.end()), "basisu.gltf", s, &res);
        REQUIRE_MESSAGE(model.ok(), model.error().message);
        for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("not supported") == std::string::npos, w);
        for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("skipped") == std::string::npos, w);
        REQUIRE(model->textures.size() == 1);
        CHECK(model->textures[0].mips.at(0).width == 64);
        CHECK(model->textures[0].mips.at(0).height == 48);
        // The file's 7 stored levels are used, and ASTC 4x4 is transcoded from them (ADR-0805).
        const auto& t = model->textures[0];
        REQUIRE(t.mips.size() == 7);
        REQUIRE(t.compressed.size() == 1);
        CHECK(t.compressed[0].codec == assets::TextureCodec::ASTC4x4);
        CHECK(t.compressed[0].levels.size() == 7);
        auto level1 = render::transcode_ktx2_levels(ktx2, 1, 1, render::Ktx2Target::RGBA8);
        REQUIRE(level1.ok());
        CHECK(t.mips[1].pixels == (*level1)[0]);
        auto astc1 = render::transcode_ktx2_levels(ktx2, 1, 1, render::Ktx2Target::ASTC4x4);
        REQUIRE(astc1.ok());
        CHECK(t.compressed[0].levels[1] == (*astc1)[0]);
    }
}

// ---- Direct Basis transcodes in the cook (ADR-0805) ----------------------------------------------

namespace {

assets::TextureImportSettings with_compression(const char* setting) {
    assets::TextureImportSettings s;
    s.compression = setting;
    return s;
}

// Every variant covers every cooked level with correctly sized block data.
void check_variants(const assets::CookedTexture& t) {
    for (const auto& v : t.compressed) {
        CAPTURE(assets::to_string(v.codec));
        REQUIRE(v.levels.size() == t.mips.size());
        for (std::size_t i = 0; i < t.mips.size(); ++i)
            CHECK(v.levels[i].size() ==
                  rhi::mip_size_bytes(assets::codec_format(v.codec, t.srgb), t.mips[i].width, t.mips[i].height));
    }
}

const assets::CompressedMips& variant(const assets::CookedTexture& t, assets::TextureCodec codec) {
    const auto it = std::ranges::find_if(t.compressed, [&](const auto& v) { return v.codec == codec; });
    REQUIRE(it != t.compressed.end());
    return *it;
}

} // namespace

TEST_CASE("ktx2 cook: the file's mips are kept and BC7 / ASTC 4x4 are transcoded from the Basis blocks") {
    const auto file = bytes(kDir / "uastc_zstd_mips.ktx2");
    auto info = render::ktx2_info(file);
    REQUIRE_MESSAGE(info.ok(), info.error().message);
    CHECK(info->levels == 7);
    auto stored = render::transcode_ktx2_levels(file, 0, 7, render::Ktx2Target::RGBA8);
    REQUIRE(stored.ok());

    auto t = assets::import_texture(kDir / "uastc_zstd_mips.ktx2", with_compression("bc7+astc4x4"));
    REQUIRE_MESSAGE(t.ok(), t.error().message);
    REQUIRE(t->mips.size() == 7);
    for (std::size_t i = 0; i < 7; ++i) CHECK(t->mips[i].pixels == (*stored)[i]); // the file's own levels
    check_variants(*t);
    // UASTC is a subset of ASTC 4x4: the transcode is lossless, so the ASTC variant decodes to the
    // same texels as the UASTC decode (linear profile; the sRGB profile rounds differently).
    const auto& astc = variant(*t, assets::TextureCodec::ASTC4x4);
    auto astc0 = assets::decode_texture(astc.levels[0], 64, 48, assets::TextureCodec::ASTC4x4, false);
    REQUIRE(astc0.ok());
    const double astc_db = assets::image_psnr(*astc0, t->mips[0], true);
    // BC7 from UASTC is near-lossless; re-encoding the decoded texels with bc7enc is the baseline.
    const auto& bc7 = variant(*t, assets::TextureCodec::BC7);
    auto bc7_0 = assets::decode_texture(bc7.levels[0], 64, 48, assets::TextureCodec::BC7, true);
    REQUIRE(bc7_0.ok());
    const double bc7_db = assets::image_psnr(*bc7_0, t->mips[0], true);
    auto reencoded = assets::compress_mips(std::span(t->mips).first(1), assets::TextureCodec::BC7, true);
    REQUIRE(reencoded.ok());
    auto re0 = assets::decode_texture(reencoded->levels[0], 64, 48, assets::TextureCodec::BC7, true);
    REQUIRE(re0.ok());
    const double re_db = assets::image_psnr(*re0, t->mips[0], true);
    MESSAGE("vs the UASTC decode: ASTC 4x4 transcode ", astc_db, " dB, BC7 transcode ", bc7_db, " dB, BC7 re-encode ", re_db, " dB");
    CHECK(astc_db == std::numeric_limits<double>::infinity());
    CHECK(bc7_db > 50.0);
}

TEST_CASE("ktx2 cook: missing levels are filtered, BC1 is promoted for alpha, max_size skips levels") {
    // etc1s_alpha.ktx2 stores level 0 only: the rest of the chain is box-filtered from it.
    auto info = render::ktx2_info(bytes(kDir / "etc1s_alpha.ktx2"));
    REQUIRE(info.ok());
    REQUIRE(info->levels == 1);
    REQUIRE(info->alpha);
    auto t = assets::import_texture(kDir / "etc1s_alpha.ktx2", with_compression("bc1+astc6x6"));
    REQUIRE_MESSAGE(t.ok(), t.error().message);
    CHECK(t->mips.size() == 7);
    check_variants(*t);
    CHECK(t->compressed[0].codec == assets::TextureCodec::BC3); // not opaque
    CHECK(t->compressed[1].codec == assets::TextureCodec::ASTC6x6); // 4x4 Basis data: encoded by astcenc

    // max_size 32 on a 64x48 file: the cook starts at the stored 32x24 level.
    auto capped_settings = with_compression("bc7");
    capped_settings.max_size = 32;
    auto capped = assets::import_texture(kDir / "uastc_zstd_mips.ktx2", capped_settings);
    REQUIRE(capped.ok());
    REQUIRE(capped->mips.size() == 6);
    CHECK(capped->mips[0].width == 32);
    CHECK(capped->mips[0].height == 24);
    auto stored = render::transcode_ktx2_levels(bytes(kDir / "uastc_zstd_mips.ktx2"), 1, 1, render::Ktx2Target::RGBA8);
    REQUIRE(stored.ok());
    CHECK(capped->mips[0].pixels == (*stored)[0]);
    check_variants(*capped);

    // No mipmaps: one level. flip_y and alpha coverage take the generic decode path.
    auto single_settings = with_compression("astc4x4");
    single_settings.mipmaps = false;
    auto single = assets::import_texture(kDir / "uastc_zstd_mips.ktx2", single_settings);
    REQUIRE(single.ok());
    CHECK(single->mips.size() == 1);
    check_variants(*single);
    CHECK_FALSE(assets::cook_ktx2_texture(bytes(kDir / "uastc_zstd_mips.ktx2"), "t", true, true, 4096, 0.5f, "bc7").has_value());
    auto flipped_settings = with_compression("bc7");
    flipped_settings.flip_y = true;
    auto flipped = assets::import_texture(kDir / "uastc_zstd_mips.ktx2", flipped_settings);
    REQUIRE(flipped.ok());
    CHECK(flipped->mips[0].pixels != single->mips[0].pixels);
    check_variants(*flipped);
    // HDR files and non-KTX2 bytes are not handled here.
    CHECK_FALSE(assets::cook_ktx2_texture(bytes(kDir / "uastc_hdr.ktx2"), "t", false, true, 4096, 0.0f, "bc7").has_value());
    CHECK_FALSE(assets::cook_ktx2_texture(bytes(kDir / "pattern.png"), "t", true, true, 4096, 0.0f, "bc7").has_value());
}

TEST_CASE("ktx2 cook: upstream ETC1S and XUASTC files transcode their variants") {
    for (const char* name : {"kodim23.ktx2", "kodim01.ktx2", "base_xuastc_zstd.ktx2"}) {
        CAPTURE(name);
        const std::string n = name;
        auto info = render::ktx2_info(bytes(kUpstream / name));
        REQUIRE(info.ok());
        MESSAGE(n, ": ", info->width, "x", info->height, ", ", info->levels, " levels, block ", info->block_width, "x",
                info->block_height);
        auto t = assets::import_texture(kUpstream / name, with_compression("bc7+astc4x4"));
        REQUIRE_MESSAGE(t.ok(), t.error().message);
        check_variants(*t);
        auto bc7 = assets::decode_texture(variant(*t, assets::TextureCodec::BC7).levels[0], t->mips[0].width, t->mips[0].height,
                                          assets::TextureCodec::BC7, true);
        REQUIRE(bc7.ok());
        const double db = assets::image_psnr(*bc7, t->mips[0]);
        auto re = assets::compress_mips(std::span(t->mips).first(1), assets::TextureCodec::BC7, true);
        REQUIRE(re.ok());
        auto re0 = assets::decode_texture(re->levels[0], t->mips[0].width, t->mips[0].height, assets::TextureCodec::BC7, true);
        auto src = render::load_image(kUpstream / (n.substr(0, n.find('.')) + ".png"));
        if (src.ok() && src->width == t->mips[0].width) {
            // Against the original image the transcode is never worse than re-encoding the decode.
            CHECK(assets::image_psnr(*bc7, *src) >= assets::image_psnr(*re0, *src) - 0.05);
            MESSAGE(n, ": vs source PNG: decode ", assets::image_psnr(t->mips[0], *src), " dB, BC7 transcode ",
                    assets::image_psnr(*bc7, *src), " dB, BC7 re-encode ", assets::image_psnr(*re0, *src), " dB");
        }
        MESSAGE(n, ": BC7 variant vs decoded level 0: ", db, " dB (re-encode ", assets::image_psnr(*re0, t->mips[0]), " dB)");
        CHECK(db > 40.0);
    }
}
