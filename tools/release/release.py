#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Gamut release helper (docs/RELEASE_PROCESS.md). Standard library only.

  release.py prepare 0.3.0                 set CMake VERSION, date the [Unreleased] CHANGELOG section as
                                           [0.3.0], update the compare links, then print the commit,
                                           tag and push commands (ADR-1312; pushes nothing itself)
  release.py check --tag v0.3.0            tag, CMake project VERSION and CHANGELOG agree
  release.py notes 0.3.0                   print that version's CHANGELOG section
  release.py prerelease --run 42           print the pre-release version of a branch build,
                                           e.g. 0.3.0-pre.20261227.42 (docs/RELEASE_PROCESS.md)
  release.py prerelease --run 42 --notes   print its notes: the [Unreleased] CHANGELOG section
  release.py package --build build --config RelWithDebInfo --version 0.3.0 --platform linux-x86_64 --out dist
                                           stage binaries + docs, split debug symbols into a
                                           separate archive, write SHA256SUMS.txt

Packaging produces, in --out:
  gamut-<version>-<platform>.tar.gz|zip          bin/ (stripped), samples/ (with --demos), data/makehuman/, LICENSE, COPYRIGHT.txt, notices, docs
  gamut-<version>-<platform>-symbols.tar.gz|zip  Linux: .build-id/aa/rest.debug
                                                  macOS: <exe>.dSYM, Windows: <exe>.pdb
  SHA256SUMS.txt (appended, one line per archive)
Symbols are what tools/crash/symbolize.py needs to name frames in crash reports.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# gamut_crash_handler: the out-of-process minidump writer the others start (ADR-2620).
EXECUTABLES = ["gamut", "gamut_editor", "gamut_player", "gamut_crash_handler"]
DOCS = ["README.md", "LICENSE", "COPYRIGHT.txt", "CHANGELOG.md", ".github/SECURITY.md"]
GUIDES = ["GETTING_STARTED.md", "USER_GUIDE.md", "DIAGNOSTICS.md", "KNOWN_LIMITATIONS.md", "PLATFORM_SUPPORT.md", "WEB.md"]
# Demo projects shipped in samples/ when --demos points at a gamut-demo-projects checkout.
SAMPLES = ["arena", "dungeon_crawler", "platformer", "ridge_run"]
SEMVER = re.compile(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(?:-([0-9A-Za-z.-]+))?$")


class ReleaseError(Exception):
    pass


def cmake_version(root: Path = ROOT) -> str:
    text = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\(\s*Gamut\s+VERSION\s+([0-9.]+)", text)
    if not m:
        raise ReleaseError("CMakeLists.txt has no project(Gamut VERSION x.y.z)")
    return m.group(1)


def changelog_section(version: str, root: Path = ROOT) -> tuple[str, str]:
    """(date, body) of `## [version] - YYYY-MM-DD` in CHANGELOG.md."""
    path = root / "CHANGELOG.md"
    if not path.is_file():
        raise ReleaseError("CHANGELOG.md is missing")
    lines = path.read_text(encoding="utf-8").splitlines()
    head = re.compile(r"^## \[" + re.escape(version) + r"\](?: - (\d{4}-\d{2}-\d{2}))?\s*$")
    for i, line in enumerate(lines):
        m = head.match(line)
        if not m:
            continue
        body = []
        for nxt in lines[i + 1:]:
            if nxt.startswith("## ") or re.match(r"^\[[^\]]+\]: ", nxt):
                break
            body.append(nxt)
        return (m.group(1) or "", "\n".join(body).strip())
    raise ReleaseError(f"CHANGELOG.md has no '## [{version}] - YYYY-MM-DD' section")


# GitHub refuses release bodies over 125,000 characters; stay well under it.
NOTES_LIMIT = 100_000
REPO_URL = "https://github.com/FenXtD/gamut"


def release_notes(version: str, root: Path = ROOT, limit: int = NOTES_LIMIT) -> str:
    """The changelog section as GitHub release text, cut at a whole entry when it is too long."""
    tag = f"v{version}"
    full = f"{REPO_URL}/blob/{tag}/CHANGELOG.md"
    body = changelog_section(version, root)[1]
    if len(body) <= limit:
        return body
    kept, size, lines = [], 0, body.splitlines()
    for line in lines:
        if size + len(line) + 1 > limit:
            break
        kept.append(line)
        size += len(line) + 1
    # Do not end on a heading or half an entry: drop trailing headings and blank lines.
    while kept and (not kept[-1].strip() or kept[-1].startswith("#")):
        kept.pop()
    left = sum(1 for l in lines[len(kept):] if l.startswith("- "))
    return "\n".join(kept) + (f"\n\n... and {left} more entries. The full list is in "
                              f"[CHANGELOG.md]({full}).")


def next_minor(version: str) -> str:
    """0.2.0 -> 0.3.0: the version a development build of main or a branch leads towards."""
    m = SEMVER.match(version)
    if not m:
        raise ReleaseError(f"'{version}' is not a semantic version")
    major, minor = int(m.group(1)), int(m.group(2))
    return f"{major}.{minor + 1}.0"


PRERELEASE_TAG_PREFIX = "pre-"


def prerelease_version(run: int, date: str, base: str | None = None, root: Path = ROOT) -> str:
    """Version of a pre-release build: <base>-pre.<YYYYMMDD>.<run>.

    base defaults to the minor version after CMakeLists.txt's, so a pre-release always sorts after
    the last tagged release candidate and before the release it leads to (SemVer 11.4). Pre-release
    tags are `pre-<version>`, never `v...`, so release.yml (on: tags v*) does not start for them.
    """
    if run < 1:
        raise ReleaseError(f"run number must be positive, got {run}")
    if not re.fullmatch(r"\d{8}", date):
        raise ReleaseError(f"date must be YYYYMMDD, got '{date}'")
    core = base or next_minor(cmake_version(root))
    m = SEMVER.match(core)
    if not m or m.group(4):
        raise ReleaseError(f"pre-release base must be a plain x.y.z version, got '{core}'")
    version = f"{core}-pre.{date}.{run}"
    if not SEMVER.match(version):
        raise ReleaseError(f"'{version}' is not a semantic version")
    return version


def prerelease_notes(root: Path = ROOT, limit: int = NOTES_LIMIT) -> str:
    """The [Unreleased] changelog section, cut like release_notes, for a pre-release body."""
    body = changelog_section("Unreleased", root)[1] or "(no entries under [Unreleased] yet)"
    if len(body) <= limit:
        return body
    kept, size = [], 0
    for line in body.splitlines():
        if size + len(line) + 1 > limit:
            break
        kept.append(line)
        size += len(line) + 1
    while kept and (not kept[-1].strip() or kept[-1].startswith("#")):
        kept.pop()
    return "\n".join(kept) + "\n\n... the full list is in CHANGELOG.md."


def check(tag: str, root: Path = ROOT) -> str:
    if not tag.startswith("v"):
        raise ReleaseError(f"release tags look like v1.2.3, got '{tag}'")
    version = tag[1:]
    m = SEMVER.match(version)
    if not m:
        raise ReleaseError(f"'{version}' is not a semantic version")
    core = ".".join(m.groups()[:3])
    have = cmake_version(root)
    if have != core:
        raise ReleaseError(f"tag {tag} but CMakeLists.txt says VERSION {have}")
    date, body = changelog_section(version, root)
    if not date:
        raise ReleaseError(f"CHANGELOG.md section [{version}] has no release date")
    if not body:
        raise ReleaseError(f"CHANGELOG.md section [{version}] is empty")
    return version


def prepare(version: str, date: str, root: Path = ROOT) -> str:
    """Turns the [Unreleased] CHANGELOG section into `## [version] - date` (with a new empty
    [Unreleased] above it), sets project(Gamut VERSION <x.y.z>) and updates the compare links.
    Returns the tag. Changes nothing when any check fails."""
    m = SEMVER.match(version)
    if not m:
        raise ReleaseError(f"'{version}' is not a semantic version")
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date):
        raise ReleaseError(f"date must be YYYY-MM-DD, got '{date}'")
    core = ".".join(m.groups()[:3])
    log_path, cmake_path = root / "CHANGELOG.md", root / "CMakeLists.txt"
    text = log_path.read_text(encoding="utf-8")
    try:
        changelog_section(version, root)
        raise ReleaseError(f"CHANGELOG.md already has a [{version}] section")
    except ReleaseError as e:
        if "already" in str(e):
            raise
    if not changelog_section("Unreleased", root)[1]:
        raise ReleaseError("the [Unreleased] section of CHANGELOG.md is empty: nothing to release")
    lines = text.split("\n")
    head = next((i for i, l in enumerate(lines) if re.match(r"^## \[Unreleased\]\s*$", l)), None)
    if head is None:
        raise ReleaseError("CHANGELOG.md has no '## [Unreleased]' heading")
    # The newest released version below [Unreleased] is what this release is compared against.
    prev = next((mm.group(1) for l in lines[head + 1:] if (mm := re.match(r"^## \[([^\]]+)\] - \d{4}-\d{2}-\d{2}", l))), None)
    lines[head:head + 1] = ["## [Unreleased]", "", f"## [{version}] - {date}"]
    refs = [i for i, l in enumerate(lines) if l.startswith("[Unreleased]: ")]
    if refs:
        i = refs[0]
        lines[i] = f"[Unreleased]: {REPO_URL}/compare/v{version}...main"
        link = f"{REPO_URL}/compare/v{prev}...v{version}" if prev else f"{REPO_URL}/commits/v{version}"
        lines.insert(i + 1, f"[{version}]: {link}")
    cmake = cmake_path.read_text(encoding="utf-8")
    new_cmake, n = re.subn(r"(project\(\s*Gamut\s+VERSION\s+)[0-9.]+", lambda mm: mm.group(1) + core, cmake, count=1)
    if n != 1:
        raise ReleaseError("CMakeLists.txt has no project(Gamut VERSION x.y.z)")
    old_log = text
    log_path.write_text("\n".join(lines), encoding="utf-8")
    cmake_path.write_text(new_cmake, encoding="utf-8")
    try:
        return "v" + check("v" + version, root)
    except ReleaseError:
        log_path.write_text(old_log, encoding="utf-8")
        cmake_path.write_text(cmake, encoding="utf-8")
        raise


def find_binary(build: Path, config: str, name: str, windows: bool) -> Path | None:
    exe = name + (".exe" if windows else "")
    for d in (build / "bin" / config, build / "bin"):
        if (d / exe).is_file():
            return d / exe
    return None


def run(cmd: list[str]) -> None:
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise ReleaseError(f"{' '.join(cmd)} failed:\n{r.stdout}{r.stderr}")


def elf_build_id(path: Path) -> str | None:
    sys.path.insert(0, str(ROOT / "tools" / "crash"))
    sys.dont_write_bytecode = True
    try:
        from symbolize import elf_build_id as read_id  # type: ignore
    finally:
        sys.path.pop(0)
    return read_id(str(path))


def split_symbols(exe: Path, staged: Path, symbols: Path, kind: str) -> list[str]:
    """Copy `exe` to `staged` without debug info; debug info goes under `symbols`."""
    produced = []
    if kind == "linux":
        objcopy = shutil.which("objcopy")
        if not objcopy:
            raise ReleaseError("objcopy is required to split Linux symbols")
        # One copy, in the .build-id layout GDB, LLDB and tools/crash/symbolize.py search;
        # <exe>.debug only when the binary has no build-id.
        bid = elf_build_id(exe)
        debug = symbols / ".build-id" / bid[:2] / (bid[2:] + ".debug") if bid and len(bid) > 2 else symbols / (exe.name + ".debug")
        debug.parent.mkdir(parents=True, exist_ok=True)
        run([objcopy, "--only-keep-debug", str(exe), str(debug)])
        run([objcopy, "--strip-debug", "--add-gnu-debuglink=" + str(debug), str(exe), str(staged)])
        produced.append(f"{debug.relative_to(symbols).as_posix()} ({exe.name})")
        os.chmod(staged, 0o755)
    elif kind == "macos":
        dsym = symbols / (exe.name + ".dSYM")
        run(["dsymutil", str(exe), "-o", str(dsym)])
        shutil.copy2(exe, staged)
        run(["strip", "-S", str(staged)])
        produced.append(dsym.name)
    else:
        shutil.copy2(exe, staged)
        pdb = exe.with_suffix(".pdb")
        if pdb.is_file():
            shutil.copy2(pdb, symbols / pdb.name)
            produced.append(pdb.name)
    return produced


def archive(src: Path, out_dir: Path, use_zip: bool) -> Path:
    if use_zip:
        dest = out_dir / (src.name + ".zip")
        with zipfile.ZipFile(dest, "w", zipfile.ZIP_DEFLATED) as z:
            for p in sorted(src.rglob("*")):
                z.write(p, Path(src.name) / p.relative_to(src))
    else:
        dest = out_dir / (src.name + ".tar.gz")
        with tarfile.open(dest, "w:gz") as t:
            t.add(src, arcname=src.name)
    return dest


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def package(build: Path, config: str, version: str, platform: str, out: Path, executables: list[str],
            require_all: bool, root: Path = ROOT, web_player: Path | None = None,
            demos: Path | None = None) -> list[Path]:
    kind = "windows" if platform.startswith("windows") else "macos" if platform.startswith("macos") else "linux"
    name = f"gamut-{version}-{platform}"
    stage = out / name
    syms = out / (name + "-symbols")
    for d in (stage, syms):
        if d.exists():
            shutil.rmtree(d)
    (stage / "bin").mkdir(parents=True)
    syms.mkdir(parents=True)

    found = 0
    symbol_files: list[str] = []
    for exe_name in executables:
        exe = find_binary(build, config, exe_name, kind == "windows")
        if exe is None:
            if require_all:
                raise ReleaseError(f"{exe_name} not found under {build}/bin")
            print(f"release: skipping {exe_name} (not built)")
            continue
        symbol_files += split_symbols(exe, stage / "bin" / exe.name, syms, kind)
        found += 1
    if found == 0:
        raise ReleaseError(f"no executables found under {build}/bin")
    if kind == "windows":  # runtime DLLs next to the executables (SDL3 when linked shared)
        exe_dir = find_binary(build, config, executables[0], True)
        for dll in (exe_dir.parent.glob("*.dll") if exe_dir else []):
            shutil.copy2(dll, stage / "bin" / dll.name)

    # The WebAssembly player (ADR-0902) beside the executables: `gamut export --target web` and
    # Studio's Export > Web browsers look for bin/web/gamut_web.{html,js,wasm}.
    if web_player is not None:
        files = ["gamut_web.html", "gamut_web.js", "gamut_web.wasm"]
        missing = [f for f in files if not (web_player / f).is_file()]
        if missing:
            raise ReleaseError(f"web player incomplete in {web_player}: missing {', '.join(missing)}")
        (stage / "bin" / "web").mkdir()
        for f in files:
            shutil.copy2(web_player / f, stage / "bin" / "web" / f)

    for doc in DOCS:
        if (root / doc).is_file():
            shutil.copy2(root / doc, stage / Path(doc).name)
    (stage / "docs").mkdir()
    for g in GUIDES:
        if (root / "docs" / g).is_file():
            shutil.copy2(root / "docs" / g, stage / "docs" / g)
    notices = build / "engine" / "player" / "THIRD_PARTY_NOTICES.txt"
    if notices.is_file():
        shutil.copy2(notices, stage / "THIRD_PARTY_NOTICES.txt")
    elif require_all:
        raise ReleaseError(f"{notices} is missing (configure the build first)")
    # The demo projects live in https://github.com/FenXtD/gamut-demo-projects; the release
    # workflows check it out and pass it as --demos so Studio's Samples page has them.
    for s in SAMPLES if demos is not None else []:
        if (demos / s).is_dir():
            shutil.copytree(demos / s, stage / "samples" / s,
                            ignore=shutil.ignore_patterns(".gamut", "*.vpak", "build"))
    # MakeHuman CC0 character data for .mhm assets and `gamut human` (ADR-0431).
    makehuman = root / "third_party" / "makehuman"
    if makehuman.is_dir():
        shutil.copytree(makehuman, stage / "data" / "makehuman")
    elif require_all:
        raise ReleaseError(f"{makehuman} is missing")
    try:
        _, notes = changelog_section(version, root)
    except ReleaseError:
        notes = "(no CHANGELOG section for this version)"
    (stage / "RELEASE_NOTES.md").write_text(f"# Gamut {version} ({platform})\n\n{notes}\n\n"
                                            "Samples: the editor lists the samples folder on its Samples page (opening one makes a copy).\n"
                                            f"Debug symbols for crash reports: {name}-symbols archive "
                                            "(see docs/DIAGNOSTICS.md).\n", encoding="utf-8")
    (syms / "README.txt").write_text(
        f"Debug symbols for Gamut {version} ({platform}). Keep them for as long as this build is in use.\n"
        "Resolve a crash report: python3 tools/crash/symbolize.py crash.txt --symbols <this folder>\n"
        "Resolve a minidump: python3 tools/crash/minidump.py crash.dmp --symbols <this folder>\n"
        "Files: " + ", ".join(symbol_files) + "\n", encoding="utf-8")

    use_zip = kind == "windows"
    made = [archive(stage, out, use_zip), archive(syms, out, use_zip)]
    with open(out / "SHA256SUMS.txt", "a", encoding="utf-8") as f:
        for a in made:
            f.write(f"{sha256(a)}  {a.name}\n")
    return made


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Gamut release helper")
    sub = ap.add_subparsers(dest="cmd", required=True)
    pp = sub.add_parser("prepare")
    pp.add_argument("version", help="x.y.z or x.y.z-rc.N")
    pp.add_argument("--date", help="release date YYYY-MM-DD (default: today, UTC)")
    c = sub.add_parser("check")
    c.add_argument("--tag", required=True)
    n = sub.add_parser("notes")
    n.add_argument("version")
    pr = sub.add_parser("prerelease")
    pr.add_argument("--run", required=True, type=int, help="CI run number (github.run_number)")
    pr.add_argument("--date", help="build date YYYYMMDD (default: today, UTC)")
    pr.add_argument("--base", help="x.y.z the pre-release leads to (default: next minor after CMakeLists.txt)")
    pr.add_argument("--notes", action="store_true", help="print the [Unreleased] notes instead of the version")
    p = sub.add_parser("package")
    p.add_argument("--build", required=True, type=Path)
    p.add_argument("--config", default="RelWithDebInfo")
    p.add_argument("--version", required=True)
    p.add_argument("--platform", required=True, help="e.g. linux-x86_64, windows-x86_64, macos-arm64")
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--exe", action="append", help="executable to ship (default: gamut, gamut_editor, gamut_player, gamut_crash_handler)")
    p.add_argument("--allow-missing", action="store_true", help="skip executables that were not built")
    p.add_argument("--web-player", type=Path, help="folder with gamut_web.{html,js,wasm} to ship as bin/web (ADR-0902)")
    p.add_argument("--demos", type=Path, help="gamut-demo-projects checkout whose projects ship in samples/")
    args = ap.parse_args(argv)
    try:
        if args.cmd == "prepare":
            import datetime
            date = args.date or datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")
            tag = prepare(args.version, date)
            v = tag[1:]
            print(f"CMakeLists.txt and CHANGELOG.md now describe {v}. Next:")
            print(f'  git commit -am "chore(release): Gamut {v}" && git push origin main')
            print("  wait for Gamut CI on that commit to pass (the release then skips the GPU and editor suites)")
            print(f'  git tag -a {tag} -m "Gamut {v}" && git push origin {tag}')
        elif args.cmd == "check":
            print(f"release {check(args.tag)}: tag, CMakeLists.txt and CHANGELOG.md agree")
        elif args.cmd == "notes":
            print(release_notes(args.version))
        elif args.cmd == "prerelease":
            if args.notes:
                print(prerelease_notes())
            else:
                import datetime
                date = args.date or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d")
                print(prerelease_version(args.run, date, args.base))
        else:
            args.out.mkdir(parents=True, exist_ok=True)
            for a in package(args.build, args.config, args.version, args.platform, args.out,
                             args.exe or EXECUTABLES, not args.allow_missing, web_player=args.web_player,
                             demos=args.demos):
                print(f"wrote {a} ({a.stat().st_size} bytes)")
    except ReleaseError as e:
        print(f"release: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
