// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the IES (LM-63) parser, sampling and cookie bake (engine/assets) under
// AddressSanitizer and UBSan. Built and run by tools/fuzz/run.sh; usage: ies_fuzz <iterations per
// seed> <seed>, or ies_fuzz --replay ies <file> (tools/fuzz/fuzz_harness.hpp). linear_to_srgb is stubbed so only ies.cpp is linked.
#include "gamut/assets/ies.hpp"
#include "fuzz_harness.hpp"
#include <cstdlib>
#include <cstdio>
#include <random>
#include <string>
namespace gamut { const char* to_string(ErrorCode) noexcept { return "e"; } namespace math { float linear_to_srgb(float v) noexcept { return v; } } }
using namespace gamut::assets;
// The sample point comes from a hash of the input, so a saved input replays exactly.
static void run(std::string_view s) {
    unsigned r = 2166136261u;
    for (const char c : s) r = (r ^ static_cast<unsigned char>(c)) * 16777619u;
    auto p = parse_ies(s);
    if (p) {
        volatile float x = p->sample(static_cast<float>(r % 200) - 10, static_cast<float>((r >> 8) % 800) - 200);
        (void)x;
        (void)ies_cookie_image(*p, 16);
    }
}
int main(int argc, char** argv) {
    gamut::fuzz::Harness h("ies_fuzz", argc, argv);
    if (h.replaying()) { run(h.replay_data()); std::puts("ok"); return 0; }
    const std::string seeds[] = {
        "IESNA:LM-63-2002\r\n[TEST] d\r\nTILT=NONE\r\n1 1200 2.0 4 1 1 2 0.1 0.1 0.05\r\n1.0 1.0 15\r\n0 30 60 90\r\n0\r\n500 400 100 0\r\n",
        "IESNA91\nTILT=NONE\n1 -1 1 2 3 1 2 0 0 0\n1 1 10\n0 180\n0 45 90\n100 100\n200 200\n300 300\n",
        "TILT=NONE\n1 -1 1 2 4 1 2 0 0 0\n1 1 10\n0 180\n0 90 180 270\n10 10\n400 400\n10 10\n10 10\n",
        "IESNA:LM-63-1995\nTILT=INCLUDE\n1\n4\n0 30 60 90\n1 1 1 1\n1 1200 1 3 2 1 2 0 0 0\n1 1 10\n0 45 90\n0 360\n1 2 3\n4 5 6\n"};
    std::mt19937 rng(static_cast<unsigned>(h.seed()));
    const char* toks[] = {" ", "\n", "-", "0", "9", "1e38", "nan", "inf", "-1", "999999999", "1e-45", ",", "."};
    for (const auto& seed : seeds)
        for (long k = 0, n = h.iterations(); k < n && !h.time_up(); ++k) {
            std::string s = seed;
            for (int f = 0, m = 1 + rng() % 6; f < m; ++f) {
                const std::size_t at = rng() % s.size();
                switch (rng() % 3) {
                case 0: s[at] = static_cast<char>(rng()); break;
                case 1: s.insert(at, toks[rng() % 13]); break;
                default: s.erase(at, 1 + rng() % 4); break;
                }
                if (s.empty()) s = "T";
            }
            h.input("ies", s);
            run(s);
        }
    std::puts("ok");
}
