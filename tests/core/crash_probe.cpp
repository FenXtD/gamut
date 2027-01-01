// SPDX-License-Identifier: Apache-2.0
// Crashes on purpose inside a diagnostics session, for tests/core/minidump_test.py (ADR-2620):
// crash_probe <directory> <handler> segv|abort|terminate
#include "gamut/core/crash.hpp"

#include <cstdio>

int main(int argc, char** argv) {
    if (argc < 4) return 64;
    gamut::crash::Options o;
    o.directory = argv[1];
    o.app = "crash_probe";
    o.log_file = false;
    o.handler = argv[2];
    auto session = gamut::crash::Session::start(o);
    if (!session) return 65;
    std::printf("minidumps_active: %d\n", (*session)->minidumps_active() ? 1 : 0);
    std::fflush(stdout);
    gamut::crash::trigger(argv[3]);
    return 66;
}
