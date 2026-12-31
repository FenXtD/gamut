// SPDX-License-Identifier: Apache-2.0
// KTX2 / Basis Universal textures (ADR-0803): ETC1S (BasisLZ), UASTC and XUASTC LDR files are
// transcoded to RGBA8, UASTC HDR and ASTC HDR files to linear RGBA float, on the CPU with the
// Basis Universal transcoder. The result is cooked like any other image (mips, block compression,
// streaming), so no GPU transcode target is needed at run time.
#include "ktx2_image.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>

#include "basisu_transcoder.h"

namespace gamut::render::detail {

namespace {

constexpr std::uint8_t kKtx2Identifier[12] = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'};
// Largest texture side Gamut cooks (assets kMaxTextureDim).
constexpr std::uint32_t kMaxSide = 16384;

void init_once() {
    static std::once_flag once;
    std::call_once(once, [] { basist::basisu_transcoder_init(); });
}

} // namespace

// Opens `encoded` and checks the parts Gamut can import: a Basis Universal payload, one 2D image
// (no cube map, array or video), a sane size. On success the transcoder is ready for level 0.
Result<void> open(basist::ktx2_transcoder& t, std::span<const std::uint8_t> encoded) {
    init_once();
    if (encoded.size() > 0xffffffffu) return make_error(ErrorCode::ParseError, "KTX2 decode failed: file is larger than 4 GiB");
    if (!t.init(encoded.data(), static_cast<std::uint32_t>(encoded.size())))
        return make_error(ErrorCode::ParseError,
                          "KTX2 decode failed: corrupt file, or not Basis Universal (only ETC1S, UASTC and XUASTC "
                          "KTX2 files are supported, not raw GPU formats)");
    if (t.get_width() == 0 || t.get_height() == 0 || t.get_width() > kMaxSide || t.get_height() > kMaxSide)
        return make_error(ErrorCode::ParseError,
                          std::format("KTX2 decode failed: unsupported size {}x{}", t.get_width(), t.get_height()));
    if (t.get_faces() != 1) return make_error(ErrorCode::ParseError, "KTX2 decode failed: cube maps are not supported as textures");
    if (t.get_layers() > 1) return make_error(ErrorCode::ParseError, "KTX2 decode failed: texture arrays and videos are not supported");
    // Levels stored without supercompression are read in place as 16-byte UASTC blocks, which
    // the transcoder accesses as 4-byte words. The KTX2 specification aligns such levels to
    // lcm(block size, 4); a file that does not is corrupt (found by the KTX2 libFuzzer target,
    // ADR-2497). The buffer itself is aligned by the callers (aligned_source).
    if (t.get_header().m_supercompression_scheme == basist::KTX2_SS_NONE) {
        const auto base = reinterpret_cast<std::uintptr_t>(encoded.data());
        for (const auto& level : t.get_level_index())
            if ((base + level.m_byte_offset.get_uint64()) % 4 != 0)
                return make_error(ErrorCode::ParseError, "KTX2 decode failed: a mip level is not 4-byte aligned in the file");
    }
    if (!t.start_transcoding()) return make_error(ErrorCode::ParseError, "KTX2 decode failed: corrupt Basis Universal data");
    return {};
}

std::span<const std::uint8_t> aligned_source(std::span<const std::uint8_t> encoded, std::vector<std::uint8_t>& storage) {
    if (reinterpret_cast<std::uintptr_t>(encoded.data()) % 16 == 0) return encoded;
    storage.assign(encoded.begin(), encoded.end()); // e.g. an image in a .glb buffer view at an odd offset
    return storage;
}

bool is_ktx2(std::span<const std::uint8_t> encoded) noexcept {
    return encoded.size() >= sizeof kKtx2Identifier && std::memcmp(encoded.data(), kKtx2Identifier, sizeof kKtx2Identifier) == 0;
}

bool ktx2_is_hdr(std::span<const std::uint8_t> encoded) noexcept {
    if (!is_ktx2(encoded) || encoded.size() > 0xffffffffu) return false;
    init_once();
    basist::ktx2_transcoder t;
    return t.init(encoded.data(), static_cast<std::uint32_t>(encoded.size())) && t.is_hdr();
}

Result<Image> decode_ktx2(std::span<const std::uint8_t> encoded) {
    std::vector<std::uint8_t> storage;
    encoded = aligned_source(encoded, storage);
    basist::ktx2_transcoder t;
    if (auto opened = open(t, encoded); !opened) return std::move(opened).error();
    if (t.is_hdr())
        return make_error(ErrorCode::ParseError, "KTX2 decode failed: HDR file where an LDR image was expected");
    Image img;
    img.width = t.get_width();
    img.height = t.get_height();
    img.pixels.resize(std::size_t{img.width} * img.height * 4);
    if (!t.transcode_image_level(0, 0, 0, img.pixels.data(), img.width * img.height,
                                 basist::transcoder_texture_format::cTFRGBA32, 0, img.width, img.height))
        return make_error(ErrorCode::ParseError, "KTX2 decode failed: corrupt Basis Universal image data");
    return img;
}

Result<ImageF> decode_ktx2_hdr(std::span<const std::uint8_t> encoded) {
    std::vector<std::uint8_t> storage;
    encoded = aligned_source(encoded, storage);
    basist::ktx2_transcoder t;
    if (auto opened = open(t, encoded); !opened) return std::move(opened).error();
    const std::uint32_t w = t.get_width(), h = t.get_height();
    ImageF img;
    img.width = w;
    img.height = h;
    img.pixels.resize(std::size_t{w} * h * 4);
    if (!t.is_hdr()) {
        // An LDR file read as HDR: sRGB-decode it like stb_image does for LDR sources.
        auto ldr = decode_ktx2(encoded);
        if (!ldr) return std::move(ldr).error();
        const bool srgb = t.is_srgb();
        for (std::size_t i = 0; i < img.pixels.size(); ++i) {
            const float v = static_cast<float>(ldr->pixels[i]) / 255.0f;
            img.pixels[i] = (i % 4 == 3 || !srgb) ? v : std::pow(v, 2.2f);
        }
        return img;
    }
    std::vector<std::uint16_t> half(std::size_t{w} * h * 4);
    if (!t.transcode_image_level(0, 0, 0, half.data(), w * h, basist::transcoder_texture_format::cTFRGBA_HALF, 0, w, h))
        return make_error(ErrorCode::ParseError, "KTX2 decode failed: corrupt Basis Universal HDR image data");
    for (std::size_t i = 0; i < half.size(); ++i) {
        const float f = half_to_float(half[i]);
        // Untrusted input, as for .hdr files: no NaN, infinity or negative texels.
        img.pixels[i] = !std::isfinite(f) || f < 0.0f ? 0.0f : std::min(f, 65000.0f);
    }
    return img;
}

} // namespace gamut::render::detail

namespace gamut::render {

Result<Ktx2Info> ktx2_info(std::span<const std::uint8_t> encoded) {
    if (!detail::is_ktx2(encoded)) return make_error(ErrorCode::ParseError, "not a KTX2 file");
    std::vector<std::uint8_t> storage;
    encoded = detail::aligned_source(encoded, storage);
    basist::ktx2_transcoder t;
    if (auto opened = detail::open(t, encoded); !opened) return std::move(opened).error();
    Ktx2Info info;
    info.width = t.get_width();
    info.height = t.get_height();
    info.levels = std::max(1u, t.get_levels());
    info.block_width = t.get_block_width();
    info.block_height = t.get_block_height();
    info.hdr = t.is_hdr();
    info.alpha = t.get_has_alpha() != 0;
    info.srgb = t.is_srgb();
    return info;
}

Result<std::vector<std::vector<std::uint8_t>>> transcode_ktx2_levels(std::span<const std::uint8_t> encoded, std::uint32_t first,
                                                                    std::uint32_t count, Ktx2Target target) {
    std::vector<std::uint8_t> storage;
    encoded = detail::aligned_source(encoded, storage);
    basist::ktx2_transcoder t;
    if (auto opened = detail::open(t, encoded); !opened) return std::move(opened).error();
    if (t.is_hdr()) return make_error(ErrorCode::Unsupported, "KTX2 transcode: HDR files have no LDR block targets");
    const std::uint32_t levels = std::max(1u, t.get_levels());
    if (count == 0 || first >= levels || count > levels - first)
        return make_error(ErrorCode::InvalidArgument, std::format("KTX2 transcode: levels {}..{} of {}", first, first + count, levels));
    basist::transcoder_texture_format fmt = basist::transcoder_texture_format::cTFRGBA32;
    std::uint32_t block = 0, bytes = 4;
    switch (target) {
        case Ktx2Target::RGBA8: break;
        case Ktx2Target::BC1: fmt = basist::transcoder_texture_format::cTFBC1_RGB, block = 4, bytes = 8; break;
        case Ktx2Target::BC3: fmt = basist::transcoder_texture_format::cTFBC3_RGBA, block = 4, bytes = 16; break;
        case Ktx2Target::BC7: fmt = basist::transcoder_texture_format::cTFBC7_RGBA, block = 4, bytes = 16; break;
        case Ktx2Target::ASTC4x4: fmt = basist::transcoder_texture_format::cTFASTC_LDR_4x4_RGBA, block = 4, bytes = 16; break;
        case Ktx2Target::ASTC6x6: fmt = basist::transcoder_texture_format::cTFASTC_LDR_6x6_RGBA, block = 6, bytes = 16; break;
    }
    if (!basist::basis_is_format_supported(fmt, t.get_basis_tex_format()))
        return make_error(ErrorCode::Unsupported, "KTX2 transcode: the transcoder cannot produce this format from this file");
    std::vector<std::vector<std::uint8_t>> out;
    out.reserve(count);
    for (std::uint32_t level = first; level < first + count; ++level) {
        basist::ktx2_image_level_info li{};
        if (!t.get_image_level_info(li, level, 0, 0))
            return make_error(ErrorCode::ParseError, std::format("KTX2 transcode: level {} is missing", level));
        const std::uint32_t w = std::max(1u, t.get_width() >> level), h = std::max(1u, t.get_height() >> level);
        if (li.m_orig_width != w || li.m_orig_height != h)
            return make_error(ErrorCode::ParseError, std::format("KTX2 transcode: level {} is {}x{}, expected {}x{}", level,
                                                                 li.m_orig_width, li.m_orig_height, w, h));
        std::vector<std::uint8_t> data;
        bool ok = false;
        if (block == 0) {
            data.resize(std::size_t{w} * h * 4);
            ok = t.transcode_image_level(level, 0, 0, data.data(), w * h, fmt, 0, w, h);
        } else {
            const std::uint32_t bx = (w + block - 1) / block, by = (h + block - 1) / block;
            data.resize(std::size_t{bx} * by * bytes);
            ok = t.transcode_image_level(level, 0, 0, data.data(), bx * by, fmt);
        }
        if (!ok) return make_error(ErrorCode::ParseError, std::format("KTX2 transcode: corrupt Basis Universal data in level {}", level));
        out.push_back(std::move(data));
    }
    return out;
}

} // namespace gamut::render
