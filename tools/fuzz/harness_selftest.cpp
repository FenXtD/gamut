// SPDX-License-Identifier: Apache-2.0
// Checks that fuzz_harness.hpp leaves a reproducer when a sanitizer stops the process
// (tools/fuzz/selftest.sh, ADR-2300). The mutation loop reads one byte past a heap copy of the
// input when the input starts with "crash", which AddressSanitizer reports.
#include "fuzz_harness.hpp"

#include <cstdio>
#include <memory>
#include <string>

static int run(const std::string& s) {
    const auto copy = std::make_unique<char[]>(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) copy[i] = s[i];
    const std::size_t end = s.rfind("crash", 0) == 0 ? s.size() : s.size() - 1;
    return copy[end];
}

int main(int argc, char** argv) {
    gamut::fuzz::Harness h("harness_selftest", argc, argv);
    if (h.replaying()) {
        std::printf("harness_selftest: replay read %d\n", run(h.replay_data()));
        return 0;
    }
    const std::string inputs[] = {"fine", "also fine", "crash here"};
    int sum = 0;
    for (long k = 0; k < h.iterations() && !h.time_up(); ++k)
        for (const auto& s : inputs) {
            h.input("bytes", s);
            sum += run(s);
        }
    std::printf("harness_selftest: no report (%d)\n", sum);
    return 0;
}
