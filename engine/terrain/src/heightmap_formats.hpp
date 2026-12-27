// SPDX-License-Identifier: Apache-2.0
// Private to gamut_terrain: decoders and encoders for the floating-point heightmap formats
// (OpenEXR, TIFF/GeoTIFF, PFM, raw 32-bit float) behind decode_heightmap / encode_heightmap.
// Every decoder takes untrusted bytes: sizes and offsets are checked before use.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/terrain/terrain.hpp"
#include <cstdint>
#include <span>
#include <vector>

namespace gamut::terrain::detail {

// zlib streams through the file-local stb copies in heightmap_io.cpp. `inflate_zlib` fails unless
// the stream expands to exactly `expected` bytes.
[[nodiscard]] Result<std::vector<std::uint8_t>> inflate_zlib(std::span<const std::uint8_t> in, std::size_t expected);
[[nodiscard]] std::vector<std::uint8_t> deflate_zlib(std::span<const std::uint8_t> in);

[[nodiscard]] float half_to_float(std::uint16_t h) noexcept;

[[nodiscard]] bool looks_like_exr(std::span<const std::uint8_t> b) noexcept;
[[nodiscard]] bool looks_like_tiff(std::span<const std::uint8_t> b) noexcept;
[[nodiscard]] bool looks_like_pfm(std::span<const std::uint8_t> b) noexcept;

[[nodiscard]] Result<HeightImage> decode_exr(std::span<const std::uint8_t> b);
[[nodiscard]] Result<HeightImage> decode_tiff(std::span<const std::uint8_t> b);
[[nodiscard]] Result<HeightImage> decode_pfm(std::span<const std::uint8_t> b);
// Raw little-endian samples of `bytes_per_sample` (2 = uint16, 4 = float32); width 0 = square.
[[nodiscard]] Result<HeightImage> decode_raw(std::span<const std::uint8_t> b, std::uint32_t bytes_per_sample, std::uint32_t width);

// Single-channel float images of `values` (row major, width x height).
[[nodiscard]] std::vector<std::uint8_t> encode_exr(std::span<const float> values, std::uint32_t width, std::uint32_t height);
[[nodiscard]] std::vector<std::uint8_t> encode_tiff(std::span<const float> values, std::uint32_t width, std::uint32_t height);
[[nodiscard]] std::vector<std::uint8_t> encode_pfm(std::span<const float> values, std::uint32_t width, std::uint32_t height);
[[nodiscard]] std::vector<std::uint8_t> encode_raw32(std::span<const float> values);

} // namespace gamut::terrain::detail
