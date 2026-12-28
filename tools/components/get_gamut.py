#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Downloads only the parts of Gamut you need (docs/MODULES.md).

Uses a partial, sparse git clone: only the files of the selected modules (plus their
dependencies and the small build skeleton in "always") are downloaded. The module graph comes
from cmake/gamut_modules.json, the same file CMake reads for -DGAMUT_MODULES.

  python3 get_gamut.py list                       # modules and components
  python3 get_gamut.py clone physics audio        # ./gamut with physics, audio and their deps
  python3 get_gamut.py clone studio --dest work   # the editor (every module + Studio)
  python3 get_gamut.py add net --dest work        # widen an existing sparse checkout
  python3 get_gamut.py configure-args --dest work # the -DGAMUT_MODULES=... for that checkout

Run it standalone (curl it from the repository) or from inside a checkout. Needs git 2.27+.
"""
import argparse
import json
import pathlib
import subprocess
import sys
import urllib.request

DEFAULT_REPO = "https://github.com/FenXtD/gamut.git"
RAW_MANIFEST = "https://raw.githubusercontent.com/FenXtD/gamut/{ref}/cmake/gamut_modules.json"
MANIFEST_PATH = "cmake/gamut_modules.json"
STATE_FILE = ".gamut-modules"  # inside .git: the names the user asked for


def git(*args, cwd=None, capture=False):
    cmd = ["git", *args]
    if capture:
        return subprocess.run(cmd, cwd=cwd, check=True, text=True, stdout=subprocess.PIPE).stdout
    subprocess.run(cmd, cwd=cwd, check=True)
    return ""


def load_manifest(dest=None, ref="main"):
    if dest is not None and (dest / MANIFEST_PATH).exists():
        return json.loads((dest / MANIFEST_PATH).read_text())
    # Inside a checkout (tools/components/get_gamut.py); standalone copies fetch it.
    here = pathlib.Path(__file__).resolve()
    if len(here.parents) > 2 and (here.parents[2] / MANIFEST_PATH).exists():
        return json.loads((here.parents[2] / MANIFEST_PATH).read_text())
    with urllib.request.urlopen(RAW_MANIFEST.format(ref=ref), timeout=30) as r:
        return json.loads(r.read().decode())


def resolve(manifest, names):
    """Returns (modules in build order, extra component paths) for module/component names."""
    modules = manifest["modules"]
    components = manifest.get("components", {})
    wanted, extra = set(), []
    for name in names:
        if name in ("all", "everything"):
            wanted |= set(modules)
            for c in components.values():
                extra += c.get("paths", [])
        elif name in modules:
            wanted.add(name)
        elif name in components:
            c = components[name]
            sel = c.get("modules", [])
            wanted |= set(modules) if sel == "all" else set(sel)
            extra += c.get("paths", [])
        else:
            known = ", ".join(sorted(set(modules) | set(components)))
            raise SystemExit(f"unknown module or component '{name}' (known: {known})")
    stack = list(wanted)
    while stack:
        for d in modules[stack.pop()].get("deps", []):
            if d not in wanted:
                wanted.add(d)
                stack.append(d)
    ordered = [m for m in manifest["order"] if m in wanted]
    return ordered, extra


def sparse_paths(manifest, modules, extra):
    paths = list(manifest.get("always", []))
    for m in modules:
        paths += manifest["modules"][m].get("paths", [])
        paths += manifest["modules"][m].get("tests", [])
    paths += extra
    seen, out = set(), []
    for p in paths:
        if p not in seen:
            seen.add(p)
            out.append(p)
    return out


def apply(dest, manifest, names):
    modules, extra = resolve(manifest, names)
    paths = sparse_paths(manifest, modules, extra)
    # Non-cone patterns: a directory pattern pulls the folder, a file pattern just the file.
    # Trees are always present in a blob-less clone, so the type lookup is local.
    patterns = []
    for p in paths:
        p = p.rstrip("/")
        kind = subprocess.run(["git", "cat-file", "-t", f"HEAD:{p}"], cwd=dest, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.strip()
        if kind:
            patterns.append("/" + p + ("/" if kind == "tree" else ""))
    subprocess.run(["git", "sparse-checkout", "set", "--no-cone", "--stdin"], cwd=dest, check=True,
                   text=True, input="\n".join(patterns) + "\n")
    (dest / ".git" / STATE_FILE).write_text("\n".join(names) + "\n")
    return modules


def configure_hint(manifest, modules):
    if len(modules) == len(manifest["modules"]):
        return "cmake --preset release"
    return f"cmake -S . -B build -G Ninja -DGAMUT_MODULES={','.join(modules)}"


def cmd_list(args):
    manifest = load_manifest(ref=args.ref)
    print("Modules (deps are pulled in automatically):")
    for name in manifest["order"]:
        m = manifest["modules"][name]
        deps = ", ".join(m.get("deps", [])) or "-"
        gfx = " [graphics]" if m.get("graphics") else ""
        print(f"  {name:15} {m.get('summary', '')}{gfx}\n  {'':15} deps: {deps}")
    print("\nComponents:")
    for name, c in manifest.get("components", {}).items():
        print(f"  {name:15} {c.get('summary', '')}")
    return 0


def cmd_clone(args):
    dest = pathlib.Path(args.dest).resolve()
    if dest.exists() and any(dest.iterdir()):
        raise SystemExit(f"{dest} exists and is not empty (use 'add' to widen a checkout)")
    clone = ["clone", "--filter=blob:none", "--sparse", "--no-checkout"]
    if args.depth:
        clone += ["--depth", str(args.depth)]
    if args.ref:
        clone += ["--branch", args.ref]
    git(*clone, args.repo, str(dest))
    git("checkout", cwd=dest)  # the root files only, so the manifest is present
    manifest = load_manifest(dest)
    modules = apply(dest, manifest, args.names)
    print(f"\nGamut checkout with {len(modules)} of {len(manifest['modules'])} modules: {', '.join(modules)}")
    print(f"Next:\n  cd {dest}\n  {configure_hint(manifest, modules)}")
    return 0


def current_names(dest):
    state = dest / ".git" / STATE_FILE
    return state.read_text().split() if state.exists() else []


def cmd_add(args):
    dest = pathlib.Path(args.dest).resolve()
    manifest = load_manifest(dest)
    names = current_names(dest) + [n for n in args.names if n not in current_names(dest)]
    modules = apply(dest, manifest, names)
    print(f"Checkout now has {len(modules)} modules: {', '.join(modules)}")
    print(f"Reconfigure with:\n  {configure_hint(manifest, modules)}")
    return 0


def cmd_configure_args(args):
    dest = pathlib.Path(args.dest).resolve()
    manifest = load_manifest(dest)
    modules, _ = resolve(manifest, current_names(dest) or ["all"])
    print(f"-DGAMUT_MODULES={','.join(modules)}")
    return 0


def main(argv):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("list", help="show modules and components")
    s.add_argument("--ref", default="main")
    s.set_defaults(fn=cmd_list)
    s = sub.add_parser("clone", help="sparse-clone the selected modules")
    s.add_argument("names", nargs="+", help="modules or components (studio, content, docs, all...)")
    s.add_argument("--dest", default="gamut")
    s.add_argument("--repo", default=DEFAULT_REPO)
    s.add_argument("--ref", default=None, help="branch or tag (default: the repository default)")
    s.add_argument("--depth", type=int, default=0, help="shallow history (e.g. 1)")
    s.set_defaults(fn=cmd_clone)
    s = sub.add_parser("add", help="add modules or components to an existing checkout")
    s.add_argument("names", nargs="+")
    s.add_argument("--dest", default=".")
    s.set_defaults(fn=cmd_add)
    s = sub.add_parser("configure-args", help="print -DGAMUT_MODULES for a checkout")
    s.add_argument("--dest", default=".")
    s.set_defaults(fn=cmd_configure_args)
    args = p.parse_args(argv[1:])
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
