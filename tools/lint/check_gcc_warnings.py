#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Syntax-check Gamut sources with GCC's warnings as errors, from a Clang compile database.

Usage:
  tools/lint/check_gcc_warnings.py [-p BUILD_DIR] [-j N] [--gcc EXE] [--changed-since REF] [PATH_FILTER...]

CI builds Linux with GCC and -Werror (GAMUT_WARNINGS_AS_ERRORS), and GCC warns about things Clang
does not (-Wshadow=local above all). A Clang-only machine would only learn about those from a red
CI run. This reruns each translation unit's compile command with g++ -fsyntax-only and the GCC
flags of cmake/GamutTargets.cmake (-Wall -Wextra -Wpedantic -Wshadow=local -Werror). That is fast,
because nothing is code-generated or linked. --changed-since limits the run to .cpp files changed
since a git ref; PATH_FILTER keeps files whose path contains one of the strings. The exit status
is non-zero when any file fails. Uses only the Python standard library.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OWNED = ("engine/", "editor/", "tools/", "apps/", "tests/")
SKIP = ("/generated/", "/third_party/", "_deps/")
# Clang-only options that GCC rejects or that change its diagnostics.
DROP_PREFIXES = ("-Wno-shadow-field", "-Wno-gnu-zero", "-fcolor-diagnostics", "-fdiagnostics-color")
GCC_FLAGS = ["-fsyntax-only", "-Wall", "-Wextra", "-Wpedantic", "-Wno-missing-field-initializers", "-Wshadow=local", "-Werror"]


def gcc_command(entry: dict, gcc: str) -> list[str]:
    args = shlex.split(entry["command"]) if "command" in entry else list(entry["arguments"])
    out = [gcc]
    skip = False
    for a in args[1:]:
        if skip:
            skip = False
            continue
        if a == "-o":
            skip = True
            continue
        if a == "-c" or a.startswith(DROP_PREFIXES):
            continue
        out.append(a)
    return out + GCC_FLAGS


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--build-dir", default="build", help="directory with compile_commands.json")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--gcc", default=shutil.which("g++") or "g++")
    ap.add_argument("--changed-since", help="only .cpp files changed since this git ref")
    ap.add_argument("filters", nargs="*")
    args = ap.parse_args()

    db_path = Path(args.build_dir) / "compile_commands.json"
    if not db_path.is_file():
        print(f"check_gcc_warnings: {db_path} not found (configure the build first)", file=sys.stderr)
        return 2
    entries: dict[str, dict] = {}
    for e in json.loads(db_path.read_text()):
        rel = os.path.relpath(os.path.join(e["directory"], e["file"]), ROOT).replace(os.sep, "/")
        if rel.startswith(OWNED) and not any(s in "/" + rel for s in SKIP):
            entries.setdefault(rel, e)
    wanted = set(entries)
    if args.changed_since:
        out = subprocess.run(["git", "diff", "--name-only", args.changed_since, "--", "*.cpp"], cwd=ROOT,
                             capture_output=True, text=True, check=True).stdout
        wanted &= {l.strip() for l in out.splitlines() if l.strip()}
    if args.filters:
        wanted = {f for f in wanted if any(x in f for x in args.filters)}
    files = sorted(wanted)
    print(f"check_gcc_warnings: checking {len(files)} files with {args.jobs} jobs", flush=True)

    def run(rel: str) -> tuple[str, int, str]:
        e = entries[rel]
        r = subprocess.run(gcc_command(e, args.gcc), cwd=e["directory"], capture_output=True, text=True)
        return rel, r.returncode, r.stderr

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as ex:
        for i, (rel, rc, err) in enumerate(ex.map(run, files), 1):
            if rc:
                failed += 1
                print(f"[{i}/{len(files)}] FAIL {rel}\n{err.rstrip()}", flush=True)
            else:
                print(f"[{i}/{len(files)}] ok {rel}", flush=True)
    print(f"check_gcc_warnings: {failed} of {len(files)} files failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
