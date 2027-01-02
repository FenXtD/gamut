#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run clang-tidy (profile: .clang-tidy) over Gamut-owned sources.

Usage:
  tools/lint/run_clang_tidy.py [-p BUILD_DIR] [-j N] [--clang-tidy EXE] [--changed-since REF] [--require-complete]
                               [--cache DIR] [PATH_FILTER...]

BUILD_DIR must contain compile_commands.json (every Gamut CMake configure writes one). Only
translation units under engine/, editor/, tools/ and apps/ are analysed; fetched and vendored
third-party code, generated shader blobs and tests are skipped. PATH_FILTER restricts the run to
files whose repository-relative path contains one of the strings. Exit status is non-zero when any
diagnostic is reported. Uses only the Python standard library.

Sources the host build does not compile (the Android entry point) are analysed with the compile
command of a host source that has the same includes (HOST_PROXIES). --require-complete (used by
CI) fails when a git-tracked engine/editor/tools/apps .cpp file is neither in the compile
database nor proxied, so new platform-specific files cannot escape the gate unnoticed.

--cache DIR (ADR-2676) skips translation units whose clean result is already recorded there. A
result's key hashes the clang-tidy version, every .clang-tidy file, the file's compile arguments
and the file preprocessed with comments kept (`-E -C`), so an edit to the file, to any header it
includes or to a NOLINT comment analyses it again. Only clean results are recorded: a file with
diagnostics, or one that does not preprocess, is always analysed. A full run (no filters, no
--changed-since) removes the entries it did not use, so the folder stays the size of one run.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OWNED = ("engine/", "editor/", "tools/", "apps/")
SKIP = ("/generated/", "/third_party/", "_deps/")
# Not built on desktop hosts -> analysed with the flags of a host file with the same dependencies.
# The first file's command is used; include paths of the others are added (SDL is a private
# dependency of the platform module, so no single host file sees both it and the player headers).
HOST_PROXIES = {
    "apps/web/main.cpp": ["apps/player/main.cpp", "engine/platform/src/platform.cpp"],  # Emscripten build only
    # MIMIC fitting tools built by hand, same includes as the anatomy module.
    "tools/anatomy/fit/landmark_rays.cpp": ["engine/anatomy/src/mimic.cpp"],
    "tools/anatomy/fit/photo_fit.cpp": ["engine/anatomy/src/mimic.cpp"],
    "tools/anatomy/review/mimic_inspect.cpp": ["engine/anatomy/src/mimic.cpp"],
    # MIMIC review helper built by hand (tools/anatomy/review/README.md), same includes as the anatomy module.
    "tools/anatomy/review/mimic_dump.cpp": ["engine/anatomy/src/mimic.cpp"],
    "tools/anatomy/review/mimic_look.cpp": ["engine/anatomy/src/mimic.cpp", "engine/groom/src/groom.cpp"],  # + groom (fibre_render.hpp)
    "tools/anatomy/review/mimic_rest_export.cpp": ["engine/anatomy/src/mimic.cpp"],
    "tools/anatomy/review/mimic_tissue.cpp": ["engine/anatomy/src/mimic.cpp"],
    "tools/anatomy/review/mimic_wardrobe.cpp": ["engine/anatomy/src/mimic.cpp"],
    # MIMIC reference-sheet body benchmark server built by hand (ADR-2651), same includes as the anatomy module.
    "tools/anatomy/benchmark/reference_sheet/mimic_silhouette.cpp": ["engine/anatomy/src/mimic.cpp"],
    # Sanitizer fuzzers built by hand (tools/fuzz/run.sh, ADR-1317), same includes as the decoders they drive.
    "tools/fuzz/heightmap_fuzz.cpp": ["engine/terrain/src/heightmap_io.cpp"],
    "tools/fuzz/ies_fuzz.cpp": ["engine/assets/src/ies.cpp"],
    "tools/fuzz/alembic_fuzz.cpp": ["engine/groom/src/alembic.cpp"],  # Alembic groom reader (ADR-2312)
    "tools/fuzz/json_zip_fuzz.cpp": ["engine/core/src/zip.cpp"],
    "tools/fuzz/collab_fuzz.cpp": ["engine/collab/src/host.cpp"],  # Studio collaboration protocol (ADR-2616)
    # Coverage-guided libFuzzer targets built by tools/fuzz/libfuzzer.sh (ADR-2497).
    "tools/fuzz/libfuzzer/gltf_libfuzzer.cpp": ["engine/assets/src/importers.cpp"],
    "tools/fuzz/libfuzzer/ktx2_libfuzzer.cpp": ["engine/render/src/ktx2_image.cpp"],
    "tools/fuzz/libfuzzer/vpak_libfuzzer.cpp": ["engine/core/src/pack.cpp"],
    "tools/fuzz/libfuzzer/make_vpak_seeds.cpp": ["engine/core/src/pack.cpp"],
    # Reproducer self-test of fuzz_harness.hpp (tools/fuzz/selftest.sh, ADR-2300); standard library only.
    "tools/fuzz/harness_selftest.cpp": ["engine/core/src/zip.cpp"],
    # text_formats_fuzz drives the gameplay and gameui text parsers (ADR-1336).
    "tools/fuzz/text_formats_fuzz.cpp": ["engine/gameplay/src/curve.cpp", "engine/gameui/src/gameui.cpp"],
    # character_formats_fuzz drives the anatomy, human, traffic, gameplay and animation parsers (ADR-1424).
    "tools/fuzz/character_formats_fuzz.cpp": [
        "engine/anatomy/src/capture.cpp", "engine/human/src/human.cpp", "engine/traffic/src/traffic.cpp",
        "engine/gameplay/src/framework.cpp", "engine/animation/src/retarget.cpp",
    ],
}
# Extra include folders for proxied files whose platform SDK headers are missing on hosts.
PROXY_STUB_INCLUDES = {
    "apps/web/main.cpp": ["tools/lint/stubs"],  # <emscripten.h>
    "tools/anatomy/review/mimic_rest_export.cpp": ["engine/anatomy/src"],  # "mimic_internal.hpp"
    "tools/fuzz/heightmap_fuzz.cpp": ["engine/terrain/src"],  # "heightmap_formats.hpp"
}


def include_flags(args: list[str]) -> list[str]:
    out, i = [], 0
    while i < len(args):
        a = args[i]
        if a in ("-I", "-isystem") and i + 1 < len(args):
            out += [a, args[i + 1]]
            i += 2
            continue
        if a.startswith("-I") and len(a) > 2:
            out.append(a)
        i += 1
    return out


def tracked_sources() -> list[str]:
    out = subprocess.run(["git", "ls-files", "--", *(o + "*.cpp" for o in OWNED), *(o + "*.cc" for o in OWNED)],
                         cwd=ROOT, capture_output=True, text=True, check=True).stdout.split()
    return sorted(f for f in out if not any(s in "/" + f for s in SKIP))


def find_clang_tidy(explicit: str | None) -> str:
    if explicit:
        return explicit
    for name in ["clang-tidy"] + [f"clang-tidy-{v}" for v in range(30, 14, -1)]:
        path = shutil.which(name)
        if path:
            return path
    sys.exit("error: clang-tidy not found (install clang-tidy or pass --clang-tidy)")


# Compile-command options that only name outputs or dependency files: dropped when preprocessing.
_OUTPUT_OPTS_WITH_VALUE = {"-o", "-MF", "-MT", "-MQ"}
_OUTPUT_OPTS = {"-c", "-MD", "-MMD", "-M", "-MM"}
_LAUNCHERS = {"ccache", "sccache", "distcc"}


def entry_argv(entry: dict) -> list[str]:
    return list(entry["arguments"]) if "arguments" in entry else shlex.split(entry["command"])


def preprocess_argv(argv: list[str]) -> list[str]:
    """The compile command turned into `-E -C` to standard output (comments kept for NOLINT)."""
    while argv and Path(argv[0]).name in _LAUNCHERS:
        argv = argv[1:]
    out, i = [], 0
    while i < len(argv):
        a = argv[i]
        i += 1
        if a in _OUTPUT_OPTS_WITH_VALUE:
            i += 1  # and its value
        elif a in _OUTPUT_OPTS or a[:3] in ("-MF", "-MT", "-MQ") or (a.startswith("-o") and not a.startswith("-obj")):
            pass
        else:
            out.append(a)
    return out[:1] + ["-E", "-C", "-o", "-"] + out[1:]


def config_fingerprint(exe: str) -> str:
    """clang-tidy's version and every .clang-tidy profile in the repository."""
    h = hashlib.sha256()
    ver = subprocess.run([exe, "--version"], capture_output=True, text=True)
    h.update(ver.stdout.encode())
    configs = subprocess.run(["git", "ls-files", "--", ".clang-tidy", "*/.clang-tidy"], cwd=ROOT,
                             capture_output=True, text=True).stdout.split()
    for c in sorted(configs):
        h.update(c.encode() + b"\0")
        try:
            h.update((ROOT / c).read_bytes())
        except OSError:
            pass
    return h.hexdigest()


def result_key(config: str, rel: str, entry: dict, extra_args: list[str]) -> str | None:
    """Key of a file's clang-tidy result, or None when it does not preprocess."""
    argv = entry_argv(entry)
    pre = subprocess.run(preprocess_argv(argv), cwd=entry.get("directory", ROOT), capture_output=True)
    if pre.returncode != 0:
        return None
    h = hashlib.sha256()
    h.update(config.encode() + b"\0" + rel.encode() + b"\0")
    h.update(json.dumps([argv, extra_args]).encode() + b"\0")
    h.update(pre.stdout)
    return h.hexdigest()


def changed_files(ref: str) -> set[str]:
    out = subprocess.run(["git", "diff", "--name-only", ref, "--"], cwd=ROOT, check=True, capture_output=True, text=True)
    return {line.strip() for line in out.stdout.splitlines() if line.strip()}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--build-dir", default="build/dev")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--clang-tidy")
    ap.add_argument("--changed-since", help="only analyse files changed since this git ref")
    ap.add_argument("--require-complete", action="store_true",
                    help="fail if a tracked owned source is missing from the compile database")
    ap.add_argument("--cache", help="skip files whose clean result is recorded in this folder (ADR-2676)")
    ap.add_argument("filters", nargs="*")
    args = ap.parse_args()

    db_path = (ROOT / args.build_dir / "compile_commands.json")
    if not db_path.exists():
        sys.exit(f"error: {db_path} not found; configure CMake first (e.g. cmake --preset dev)")
    with db_path.open(encoding="utf-8") as f:
        db = json.load(f)
    files: list[str] = []
    for entry in db:
        path = Path(entry["file"])
        if not path.is_absolute():
            path = Path(entry["directory"]) / path
        try:
            rel = path.resolve().relative_to(ROOT).as_posix()
        except ValueError:
            continue
        if not rel.startswith(OWNED) or any(s in "/" + rel for s in SKIP) or not rel.endswith((".cpp", ".cc")):
            continue
        if args.filters and not any(flt in rel for flt in args.filters):
            continue
        files.append(rel)
    files = sorted(set(files))
    by_file = {}
    for entry in db:
        path = Path(entry["file"])
        if not path.is_absolute():
            path = Path(entry["directory"]) / path
        try:
            by_file[path.resolve().relative_to(ROOT).as_posix()] = entry
        except ValueError:
            pass
    proxied: list[dict] = []
    for target, proxies in HOST_PROXIES.items():
        proxy = proxies[0]
        if target in by_file or any(p not in by_file for p in proxies) or not (ROOT / target).is_file():
            continue
        base = entry_argv(by_file[proxy])
        src = str((ROOT / proxy).resolve())
        dst = str((ROOT / target).resolve())
        extra = [f for p in proxies[1:] for f in include_flags(entry_argv(by_file[p]))]
        extra += [f"-I{(ROOT / d).resolve()}" for d in PROXY_STUB_INCLUDES.get(target, [])]
        cmd = [dst if (a == src or a.endswith("/" + proxy) or a == proxy) else a for a in base]
        cmd = cmd[:1] + extra + cmd[1:]
        entry = {"directory": by_file[proxy]["directory"], "file": dst, "arguments": cmd}
        entry.pop("output", None)
        proxied.append(entry)
        by_file[target] = entry
        if not args.filters or any(flt in target for flt in args.filters):
            files.append(target)
    files = sorted(set(files))
    if args.require_complete:
        missing = [f for f in tracked_sources() if f not in by_file]
        if missing:
            print("error: tracked sources not in the compile database (configure with every module "
                  "enabled, or add a HOST_PROXIES entry):\n  " + "\n  ".join(missing), file=sys.stderr)
            return 1
    if proxied:
        # clang-tidy reads flags from a compile database: write one that adds the proxied entries.
        tidy_dir = ROOT / args.build_dir / "clang-tidy-db"
        tidy_dir.mkdir(exist_ok=True)
        with (tidy_dir / "compile_commands.json").open("w", encoding="utf-8") as f:
            json.dump(db + proxied, f)
        db_path = tidy_dir / "compile_commands.json"
    if args.changed_since:
        changed = changed_files(args.changed_since)
        files = [f for f in files if f in changed]
    if not files:
        print("no files to analyse")
        return 0

    exe = find_clang_tidy(args.clang_tidy)
    print(f"{Path(exe).name}: analysing {len(files)} files with {args.jobs} jobs", flush=True)
    extra_args = ["--quiet", "--extra-arg=-Wno-unknown-warning-option"]
    cache_dir = Path(args.cache).resolve() if args.cache else None
    config = ""
    if cache_dir:
        cache_dir.mkdir(parents=True, exist_ok=True)
        config = config_fingerprint(exe)

    def run(rel: str) -> tuple[str, int, str, str | None, bool]:
        key = result_key(config, rel, by_file[rel], extra_args) if cache_dir and rel in by_file else None
        if key and (cache_dir / key).is_file():
            return rel, 0, "", key, True
        proc = subprocess.run([exe, "-p", str(db_path.parent), *extra_args, rel], cwd=ROOT, capture_output=True, text=True)
        out = "\n".join(l for l in (proc.stdout + proc.stderr).splitlines()
                        if l and not l.endswith("warnings generated.") and "Suppressed" not in l
                        and "Use -header-filter" not in l and "non-user code" not in l)
        if key and proc.returncode == 0:
            (cache_dir / key).write_bytes(b"")  # clean result of exactly this input
        return rel, proc.returncode, out, key, False

    failed = cached = 0
    used: set[str] = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for i, (rel, code, out, key, hit) in enumerate(pool.map(run, files), 1):
            status = "ok (cached)" if hit else "ok" if code == 0 else "FAIL"
            print(f"[{i}/{len(files)}] {status} {rel}", flush=True)
            cached += hit
            if key:
                used.add(key)
            if code != 0:
                failed += 1
                if out:
                    print(out, flush=True)
    if cache_dir and not args.filters and not args.changed_since:
        for stale in cache_dir.iterdir():
            if stale.is_file() and stale.name not in used:
                stale.unlink(missing_ok=True)
    note = f" ({cached} clean results reused from {args.cache})" if cache_dir else ""
    print(f"clang-tidy: {failed} of {len(files)} files with diagnostics{note}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
