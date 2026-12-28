#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs ctest with one test process per runner core (ADR-1312) and passes every argument on.
# Hosted runners have 4 cores on Linux and Windows and 3 on macOS arm64; a fixed --parallel 2
# left half of a Linux runner idle while the long GPU and Studio suites ran. GAMUT_CTEST_JOBS
# overrides the count. Frame-time gates stay RUN_SERIAL (tests/CMakeLists.txt), so they still
# run alone.
# Tests without their own TIMEOUT property get GAMUT_CTEST_TIMEOUT seconds (default 45 minutes,
# ADR-1473): a test that hangs fails with its name instead of running into the job limit.
set -u
jobs=${GAMUT_CTEST_JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)}
echo "ctest.sh: $jobs parallel test processes"
exec ctest --output-on-failure --parallel "$jobs" --timeout "${GAMUT_CTEST_TIMEOUT:-2700}" "$@"
