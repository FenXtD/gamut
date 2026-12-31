#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Checks the reproducer path of tools/fuzz/fuzz_harness.hpp (ADR-2300): a fuzzer that
# AddressSanitizer stops must leave <fuzzer>-<target>-seed<seed>.bin holding the failing input,
# a .txt with the replay command, and the replay must fail the same way. CI runs it before the
# campaign, so a broken reproducer path fails the job instead of leaving nothing to upload.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cxx=${CXX:-g++}
"$cxx" -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    "$root/tools/fuzz/harness_selftest.cpp" -o "$out/harness_selftest"
mkdir -p "$out/artifacts"
if GAMUT_FUZZ_ARTIFACTS="$out/artifacts" ASAN_OPTIONS=handle_abort=1 "$out/harness_selftest" 3 7 2> "$out/log"; then
    echo "selftest: the overflow was not reported" >&2
    exit 1
fi
bin="$out/artifacts/harness_selftest-bytes-seed7.bin"
[[ -f "$bin" && -f "${bin%.bin}.txt" ]] || { echo "selftest: no reproducer written" >&2; cat "$out/log" >&2; exit 1; }
[[ "$(cat "$bin")" == "crash here" ]] || { echo "selftest: the reproducer holds the wrong input: $(cat "$bin")" >&2; exit 1; }
grep -q "replay: harness_selftest --replay bytes" "${bin%.bin}.txt" || { echo "selftest: no replay command" >&2; exit 1; }
if "$out/harness_selftest" --replay bytes "$bin" 2> /dev/null; then
    echo "selftest: the replay did not fail" >&2
    exit 1
fi
echo "selftest: reproducer written and replayed"
