// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the JSON parser and the ZIP reader (engine/core) under AddressSanitizer and
// UBSan. json.cpp and zip.cpp are compiled with the sanitizers; the rest of gamut_core comes from
// a normal build. Built and run by tools/fuzz/run.sh; usage: json_zip_fuzz <iterations> <seed>,
// or json_zip_fuzz --replay json|zip <file> (tools/fuzz/fuzz_harness.hpp).
#include "gamut/core/json.hpp"
#include "gamut/core/zip.hpp"
#include "fuzz_harness.hpp"
#include <cstdlib>
#include <cstdio>
#include <random>
#include <string>
using namespace gamut;
static void run_json(std::string_view s) {
    auto v = json::parse(s, {.max_depth = 64});
    if (v) (void)json::stringify(*v);
}
// Whether directories are skipped comes from the input's last byte, so a saved input replays exactly.
static void run_zip(std::span<const std::uint8_t> bad) {
    (void)zip::read(bad, {.inflate = [](std::span<const std::uint8_t> c, std::size_t e) -> Result<std::vector<std::uint8_t>> {
        if (e > (1u << 20)) return make_error(ErrorCode::LimitExceeded, "big");
        return std::vector<std::uint8_t>(e, c.empty() ? 0 : c[0]);
    }, .max_total_bytes = 1u << 24, .skip_directories = !bad.empty() && (bad.back() & 1)});
}
int main(int argc, char** argv) {
    fuzz::Harness h("json_zip_fuzz", argc, argv);
    if (h.replaying()) {
        const auto& d = h.replay_data();
        if (h.replay_target() == "json") run_json(d);
        else run_zip(std::span(reinterpret_cast<const std::uint8_t*>(d.data()), d.size()));
        std::puts("ok");
        return 0;
    }
    const long n = h.iterations();
    std::mt19937 rng(static_cast<unsigned>(h.seed()));
    // JSON
    const std::string js[] = {R"({"a":[1,2.5e3,-0.0,true,null,"x\u00e9\ud83d\ude00"],"b":{"c":"\n\t\\"}})", R"([[[[{"k":1e308}]]]])", R"({"format":"gamut.scene","version":3,"entities":[{"id":"abc","components":{"Transform":{"p":[0,1,2]}}}]})"};
    const char* toks[] = {"\"", "\\", "\\u", "\\ud800", "{", "}", "[", "]", ",", ":", "1e999", "-", "0x", "\xff", "\xc0\x80", "/*", "//", "nul"};
    for (const auto& seed : js)
        for (long k = 0; k < n && !h.time_up(); ++k) {
            std::string s = seed;
            for (int f = 0, m = 1 + rng() % 5; f < m; ++f) {
                const std::size_t at = rng() % (s.size() + 1);
                switch (rng() % 3) {
                case 0: if (at < s.size()) s[at] = static_cast<char>(rng()); break;
                case 1: s.insert(at, toks[rng() % 18]); break;
                default: if (at < s.size()) s.erase(at, 1 + rng() % 3); break;
                }
            }
            h.input("json", s);
            run_json(s);
        }
    std::puts("json ok");
    // ZIP (stored)
    zip::Writer w;
    (void)w.add("a.txt", std::string_view("hello world hello world"), 1700000000);
    (void)w.add("dir/b.bin", std::string_view("\x01\x02\x03\x04\x05"), 1700000000);
    (void)w.add("c.json", std::string_view("{}"), 1700000000);
    const auto seed = w.finish();
    for (long k = 0; k < n * 3 && !h.time_up(); ++k) {
        auto bad = seed;
        for (int f = 0, m = 1 + rng() % 6; f < m; ++f) {
            const std::size_t at = rng() % bad.size();
            switch (rng() % 3) {
            case 0: bad[at] ^= 1 + rng() % 255; break;
            case 1: bad[at] = (std::uint8_t[]){0, 0xff, 0x7f, 0x80, 1}[rng() % 5]; break;
            default: for (std::size_t i = at; i < std::min(bad.size(), at + 4); ++i) bad[i] = 0xff; break;
            }
        }
        if (rng() % 6 == 0) bad.resize(rng() % bad.size());
        h.input("zip", bad.data(), bad.size());
        run_zip(bad);
    }
    std::puts("zip ok");
}
