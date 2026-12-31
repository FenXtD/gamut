// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the Alembic (Ogawa) groom importer, engine/groom/src/alembic.cpp
// (ADR-1935), under AddressSanitizer and UBSan. Built and run by tools/fuzz/run.sh; usage:
// alembic_fuzz <iterations per seed> <seed> <file.abc...>, or alembic_fuzz --replay alembic <file>
// (tools/fuzz/fuzz_harness.hpp). The seeds are the fixtures in tests/data/groom.
//
// Ogawa files are offset graphs, so besides byte flips and truncation the mutator overwrites
// aligned 64-bit words with offsets and counts that point past the end, back at the header, at
// data with the top bit set, or at huge sizes: the shapes a damaged or hostile file has.
#include "gamut/groom/alembic.hpp"
#include "fuzz_harness.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace gamut;

namespace {
bool run(std::string_view s) {
    std::uint32_t r = 2166136261u;
    for (const char c : s) r = (r ^ static_cast<unsigned char>(c)) * 16777619u;
    groom::AlembicImport opt;
    opt.segments = (r & 1) ? 0u : r % 80u;
    opt.strands_per_guide = 1u + (r >> 8) % 128u;
    opt.max_guides = 1u + (r >> 16) % 9000u;
    if ((r >> 28) == 0) opt.scale = 1e30f;
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    groom::AlembicReport rep;
    auto g = groom::import_alembic_groom(bytes, opt, &rep, "fuzz");
    if (g) { volatile std::size_t n = g->layers.size(); (void)n; }
    return g.ok();
}
std::string read_file(const char* path) { std::ifstream f(path, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
void put_u64(std::string& s, std::size_t at, std::uint64_t v) { if (at + 8 <= s.size()) std::memcpy(s.data() + at, &v, 8); }
} // namespace

int main(int argc, char** argv) {
    fuzz::Harness h("alembic_fuzz", argc, argv);
    if (h.replaying()) { (void)run(h.replay_data()); std::puts("ok"); return 0; }
    std::vector<std::string> seeds;
    for (int i = 3; i < argc; ++i) {
        std::string s = read_file(argv[i]);
        if (s.empty()) { std::fprintf(stderr, "alembic_fuzz: cannot read %s\n", argv[i]); return 2; }
        seeds.push_back(std::move(s));
    }
    if (seeds.empty()) { std::fprintf(stderr, "alembic_fuzz: give at least one .abc seed file\n"); return 2; }
    std::mt19937_64 rng(h.seed());
    unsigned long long imported = 0;
    for (const auto& seed : seeds) {
        if (!run(seed)) { std::fprintf(stderr, "alembic_fuzz: a seed file does not import\n"); return 2; }
        for (long k = 0, n = h.iterations(); k < n && !h.time_up(); ++k) {
            std::string s = seed;
            const std::uint64_t size = s.size();
            for (int f = 0, m = 1 + static_cast<int>(rng() % 4); f < m && !s.empty(); ++f) {
                const std::size_t at = rng() % s.size();
                const std::size_t word = at & ~std::size_t{7};
                switch (rng() % 8) {
                case 0: s[at] = static_cast<char>(rng()); break;
                case 1: s[at] = static_cast<char>(s[at] ^ (1 << (rng() % 8))); break;
                case 2: put_u64(s, word, rng() % (size + 64)); break;
                case 3: put_u64(s, word, 0x8000000000000000ULL | (rng() % (size + 64))); break;
                case 4: { const std::uint64_t huge[] = {~0ULL, 0x7fffffffffffffffULL, 1ULL << 32, size, size - 8, 16}; put_u64(s, word, huge[rng() % 6]); break; }
                case 5: s.resize(rng() % s.size()); break;
                case 6: { const std::size_t from = rng() % s.size(), len = 1 + rng() % 64; const std::string block = s.substr(from, len); s.replace(at, std::min(block.size(), s.size() - at), block); break; }
                default: s.insert(at, std::string(1 + rng() % 16, static_cast<char>(rng()))); break;
                }
            }
            h.input("alembic", s);
            imported += run(s) ? 1 : 0;
        }
    }
    std::printf("alembic_fuzz: %llu inputs, %llu still imported, no reports\n", static_cast<unsigned long long>(h.inputs_run()), imported);
    std::puts("ok");
}
