#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prints the preprocessor flags (-D, -I, -isystem) and -std the CMake build used for one source.

Usage: flags.py <compile_commands.json> <source suffix>. tools/fuzz/libfuzzer.sh recompiles each
parser with clang and libFuzzer instrumentation using exactly the flags the plain build gave it,
so a fuzz target sees the same configuration (BASISD_* switches, FetchContent include paths) as
the engine (ADR-2497).
"""
import json
import shlex
import sys


def main() -> int:
    db, suffix = sys.argv[1], sys.argv[2]
    for entry in json.load(open(db)):
        if not entry["file"].endswith(suffix):
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        out = []
        i = 0
        while i < len(args):
            a = args[i]
            if a in ("-I", "-isystem", "-D") and i + 1 < len(args):
                out += [a, args[i + 1]]
                i += 2
                continue
            if a.startswith(("-I", "-D", "-std=")) or a.startswith("-isystem"):
                out.append(a)
            i += 1
        print(entry["file"])
        print(shlex.join(out))
        return 0
    print(f"flags.py: no compile command for *{suffix} in {db}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
