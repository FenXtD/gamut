#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Checks or regenerates the module graph in cmake/gamut_modules.json (docs/MODULES.md).

The module dependencies are read from each engine/<module>/CMakeLists.txt (`gamut_add_module`
DEPS and PRIVATE_DEPS), so the manifest cannot drift from the build. Everything else in the
manifest (third-party fetches, extra folders, components) is maintained by hand.

  python3 tools/components/manifest.py check     # CI: fails when the graph is stale
  python3 tools/components/manifest.py update    # rewrite the "deps" lists in place
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "cmake" / "gamut_modules.json"


def declared_deps(module):
    text = (ROOT / "engine" / module / "CMakeLists.txt").read_text()
    m = re.search(r"gamut_add_module\(\s*(\w+)(.*?)\)\s*$", text, re.S | re.M)
    if not m or m.group(1) != module:
        raise SystemExit(f"engine/{module}/CMakeLists.txt: no gamut_add_module({module} ...)")
    names = re.findall(r"GAMUT::(\w+)", text)
    deps = sorted({n.lower() for n in names} - {module, "pluginsdk"})
    return deps


def is_sparse():
    """True in a sparse checkout (tools/components/get_gamut.py), where modules may be absent."""
    try:
        out = subprocess.run(["git", "config", "--bool", "core.sparseCheckout"], cwd=ROOT, text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.strip()
    except OSError:
        return False
    return out == "true"


def main(argv):
    mode = argv[1] if len(argv) > 1 else "check"
    data = json.loads(MANIFEST.read_text())
    modules = data["modules"]
    on_disk = sorted(p.parent.name for p in (ROOT / "engine").glob("*/CMakeLists.txt"))
    errors = []
    sparse = is_sparse()
    if sparse:
        for name in on_disk:
            if name not in modules:
                errors.append(f"engine/{name} is not in the manifest")
    elif sorted(modules) != on_disk:
        errors.append(f"modules in manifest {sorted(set(modules) ^ set(on_disk))} differ from engine/")
    for name in on_disk:
        if name not in modules:
            continue
        deps = declared_deps(name)
        for d in deps:
            if d not in modules:
                errors.append(f"{name}: unknown dependency {d}")
        if modules[name].get("deps") != deps:
            if mode == "update":
                modules[name]["deps"] = deps
            else:
                errors.append(f"{name}: manifest deps {modules[name].get('deps')} != CMake {deps}")
    order = data["order"]
    if sorted(order) != sorted(modules):
        errors.append("'order' must list every module exactly once")
    seen = set()
    for name in order:
        for d in modules.get(name, {}).get("deps", []):
            if d not in seen:
                errors.append(f"order: {name} comes before its dependency {d}")
        seen.add(name)
    for name, m in modules.items():
        if sparse and name not in on_disk:
            continue
        for p in m.get("paths", []) + m.get("tests", []):
            if not (ROOT / p).exists():
                errors.append(f"{name}: path {p} does not exist")
    # Files a module's CMakeLists.txt reads from outside engine/<module> must be in a folder the
    # module, one of its dependencies or "always" downloads, or a sparse checkout cannot build it.
    always = data.get("always", [])
    for name in on_disk:
        if name not in modules:
            continue
        closure, stack = set(), [name]
        while stack:
            m = stack.pop()
            if m in closure or m not in modules:
                continue
            closure.add(m)
            stack += modules[m].get("deps", [])
        covered = list(always) + [p for m in closure for p in modules[m].get("paths", []) + modules[m].get("tests", [])]
        text = (ROOT / "engine" / name / "CMakeLists.txt").read_text()
        for ref in sorted(set(re.findall(r"\$\{PROJECT_SOURCE_DIR\}/([A-Za-z0-9_./-]+)", text))):
            ref = ref.rstrip("/")
            if not any(ref == c or ref.startswith(c.rstrip("/") + "/") for c in covered):
                errors.append(f"{name}: CMakeLists.txt uses {ref}, which is not in its 'paths' (or a dependency's)")
        # The same for relative includes in the module's tests (`#include "../timing_budget.hpp"`):
        # a shared test header outside the downloaded folders breaks the module's sparse build.
        for t in modules[name].get("tests", []):
            tdir = ROOT / t
            files = [tdir] if tdir.is_file() else sorted(tdir.rglob("*")) if tdir.is_dir() else []
            for f in files:
                if f.suffix not in (".cpp", ".hpp", ".h", ".inl") or not f.is_file():
                    continue
                for inc in re.findall(r'^\s*#\s*include\s+"([^"]+)"', f.read_text(errors="replace"), re.M):
                    target = (f.parent / inc).resolve()
                    if not target.exists():
                        continue  # a header found through the include path, not next to the test
                    try:
                        rel = target.relative_to(ROOT).as_posix()
                    except ValueError:
                        continue
                    if not any(rel == c.rstrip("/") or rel.startswith(c.rstrip("/") + "/") for c in covered):
                        errors.append(f"{name}: {f.relative_to(ROOT).as_posix()} includes {rel}, which is not in its 'tests' or 'always'")
    if mode == "update":
        MANIFEST.write_text(json.dumps(data, indent=2) + "\n")
        print(f"updated {MANIFEST.relative_to(ROOT)}")
        return 0
    for e in errors:
        print("error:", e)
    if not errors:
        checked = f"{len(on_disk)} of {len(modules)} modules present, sparse checkout" if sparse else f"{len(modules)} modules"
        print(f"module manifest OK ({checked})")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
