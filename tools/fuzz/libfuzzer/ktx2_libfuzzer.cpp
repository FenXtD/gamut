// SPDX-License-Identifier: Apache-2.0
// Coverage-guided fuzzing (libFuzzer, ADR-2497) of the KTX2 reader: render::ktx2_info,
// render::decode_image and render::transcode_ktx2_levels, with engine/render/src/ktx2_image.cpp,
// image.cpp and the Basis Universal transcoder instrumented. Built and run by
// tools/fuzz/libfuzzer.sh; the stored corpus is tools/fuzz/corpus/ktx2 (tests/data/ktx2).
#include "gamut/render/image.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

using namespace gamut;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    if (!render::is_ktx2_image(bytes)) return -1; // keep only KTX2 inputs in the corpus
    auto info = render::ktx2_info(bytes);
    if (!info) {
        (void)render::decode_image(bytes); // must fail cleanly as well
        return 0;
    }
    // A well-formed header may claim 16384 x 16384; the decode would then legitimately allocate
    // a gigabyte, which is not a bug. Decode the claim only when it is small.
    if (static_cast<std::uint64_t>(info->width) * info->height > (1u << 20)) return 0;
    (void)render::decode_image(bytes);
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 16777619u;
    const auto target = static_cast<render::Ktx2Target>(h % 6);
    const std::uint32_t first = info->levels ? (h >> 8) % info->levels : 0;
    (void)render::transcode_ktx2_levels(bytes, first, 1 + (h >> 16) % 3, target);
    return 0;
}
