// SPDX-License-Identifier: Apache-2.0
// KTX2 / Basis Universal decoding behind render::decode_image and decode_image_hdr (ADR-0803).
#pragma once

#include "gamut/render/image.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace basist {
class ktx2_transcoder;
}

namespace gamut::render::detail {

[[nodiscard]] bool is_ktx2(std::span<const std::uint8_t> encoded) noexcept;
// A KTX2 file holding UASTC HDR / ASTC HDR data (decode with decode_ktx2_hdr).
[[nodiscard]] bool ktx2_is_hdr(std::span<const std::uint8_t> encoded) noexcept;
[[nodiscard]] Result<Image> decode_ktx2(std::span<const std::uint8_t> encoded);
// Opens a Basis Universal KTX2 file Gamut can import (one 2D image, sane size) and starts transcoding.
[[nodiscard]] Result<void> open(basist::ktx2_transcoder& t, std::span<const std::uint8_t> encoded);
// `encoded` when it is 16-byte aligned, else a copy of it in `storage` (open() needs the levels
// stored in place to be 4-byte aligned in memory).
[[nodiscard]] std::span<const std::uint8_t> aligned_source(std::span<const std::uint8_t> encoded,
                                                           std::vector<std::uint8_t>& storage);
[[nodiscard]] Result<ImageF> decode_ktx2_hdr(std::span<const std::uint8_t> encoded);

} // namespace gamut::render::detail
