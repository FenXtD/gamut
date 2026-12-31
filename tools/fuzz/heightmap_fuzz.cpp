// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the hand-written heightmap decoders (EXR, TIFF, PFM; engine/terrain) under
// AddressSanitizer and UBSan. Seeds are the files in tests/data/heightmaps. Built and run by
// tools/fuzz/run.sh; usage: heightmap_fuzz <iterations per file> <seed> <files...>, or
// heightmap_fuzz --replay heightmap <file> (tools/fuzz/fuzz_harness.hpp).
// inflate_zlib is the same stb_image call heightmap_io.cpp makes, so only the decoders are linked.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"
#include "heightmap_formats.hpp"
#include "fuzz_harness.hpp"
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <array>
#include <fstream>
#include <iterator>
#include <random>
#include <limits>
namespace gamut { const char* to_string(ErrorCode) noexcept { return "e"; } }
namespace gamut::terrain::detail {
Result<std::vector<std::uint8_t>> inflate_zlib(std::span<const std::uint8_t> in, std::size_t expected) {
    if (in.size() > (std::size_t)std::numeric_limits<int>::max() || expected > (std::size_t)std::numeric_limits<int>::max() - 1)
        return make_error(ErrorCode::ParseError, "big");
    std::vector<std::uint8_t> out(expected + 1);
#ifdef __clang_analyzer__
    const int n = -1; // see inflate_zlib in engine/terrain/src/heightmap_io.cpp
#else
    const int n = stbi_zlib_decode_buffer((char*)out.data(), (int)out.size(), (const char*)in.data(), (int)in.size());
#endif
    if (n < 0 || (std::size_t)n != expected) return make_error(ErrorCode::ParseError, "z");
    out.resize(expected);
    return out;
}
std::vector<std::uint8_t> deflate_zlib(std::span<const std::uint8_t>) { return {}; }
}
using namespace gamut::terrain::detail;
static void run(std::span<const std::uint8_t> b) {
    if (looks_like_exr(b)) (void)decode_exr(b);
    else if (looks_like_tiff(b)) (void)decode_tiff(b);
    else if (looks_like_pfm(b)) (void)decode_pfm(b);
}
int main(int argc, char** argv) {
    gamut::fuzz::Harness h("heightmap_fuzz", argc, argv);
    if (h.replaying()) {
        const auto& d = h.replay_data();
        run(std::span(reinterpret_cast<const std::uint8_t*>(d.data()), d.size()));
        std::puts("ok");
        return 0;
    }
    const long iters = h.iterations();
    std::mt19937 rng(static_cast<unsigned>(h.seed()));
    for (int a = 3; a < argc; ++a) {
        std::ifstream f(argv[a], std::ios::binary);
        std::vector<std::uint8_t> seed((std::istreambuf_iterator<char>(f)), {});
        for (long k = 0; k < iters && !h.time_up(); ++k) {
            auto bad = seed;
            const int mode = rng() % 4;
            const int flips = 1 + rng() % 8;
            for (int i = 0; i < flips; ++i) {
                const std::size_t at = rng() % bad.size();
                if (mode == 0) bad[at] ^= 1 + rng() % 255;
                else if (mode == 1) bad[at] = std::array<std::uint8_t,6>{0,1,0x7f,0x80,0xfe,0xff}[rng() % 6];
                else if (mode == 2 && at + 4 <= bad.size()) { std::uint32_t v = std::array<std::uint32_t,6>{0,1,0x7fffffff,0x80000000u,0xffffffffu,(std::uint32_t)bad.size()}[rng()%6]; std::memcpy(&bad[at], &v, 4); }
                else bad[at] = rng();
            }
            if (rng() % 8 == 0) bad.resize(rng() % bad.size() + 1);
            h.input("heightmap", bad.data(), bad.size());
            run(bad);
        }
        std::printf("%s ok\n", argv[a]);
    }
}
