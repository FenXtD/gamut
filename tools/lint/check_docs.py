#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Documentation drift checks.

1. Every engine module (engine/<name>/CMakeLists.txt) is named as `<name>` in the module map of
   docs/ARCHITECTURE.md.
2. Every ADR from ADR-0149 on (when CHANGELOG.md started tracking ADRs) is cited in CHANGELOG.md,
   unless it is listed in INTERNAL_ADRS below with the reason it is not user-visible.
3. No ADR number is used twice in docs/TECHNOLOGY_DECISIONS.md except the known historical
   duplicates (cite those with their topic).
4. Every relative Markdown link in the top-level and docs/ Markdown files points at a file that exists.
5. docs/SCRIPT_REFERENCE.md documents every symbol of the newest Luau API snapshot
   (engine/script/api/gamut_script_api_*.json) and names no symbol the snapshot lacks.
6. docs/SCORECARD.md agrees with the KNOWN_LIMITATIONS labels and its own ranking formula
   (tools/lint/check_scorecard.py).

Usage: check_docs.py [repo_root]. Exits 1 and lists every problem when a check fails.
"""
from __future__ import annotations

import re
import sys
from collections import Counter
from pathlib import Path
import json

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_scorecard  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "audit"))
import engine_audit  # noqa: E402

FIRST_TRACKED_ADR = 149
INTERNAL_ADRS = {
    653: "chest refinement measured and rejected; nothing shipped, so no user-visible change",
    663: "MIMIC lip-corner sliver relaxation measured and rejected; nothing shipped",
    731: "MIMIC per-limb flexion cross-section regression test; measurement only, no shipped change",
    664: "MIMIC review-inspector metric and the acceptance of foundation D5; review tooling only, no shipped change",
    153: "FP32 Lambert/environment-BRDF terms in the FP16 variant; CI threshold fix, no user-visible change",
    198: "retired Orion/Nova starter-character art; the characters were removed",
    204: "retired Orion/Nova starter-character art; the characters were removed",
    223: "retired Orion/Nova starter-character art; the characters were removed",
    225: "retired Orion/Nova starter-character art; the characters were removed",
    247: "retired Orion/Nova starter-character art; the characters were removed",
    252: "retired Orion/Nova starter-character art; the characters were removed",
    253: "retired Orion/Nova starter-character art; the characters were removed",
    254: "retired Orion/Nova starter-character art; the characters were removed",
}
KNOWN_DUPLICATE_ADRS = {8, 37, 38}

ADR_HEADING = re.compile(r"^#{2,3} ?ADR-(\d{4})", re.MULTILINE)


def module_map(architecture: str) -> str:
    start = architecture.find("## Module map")
    if start < 0:
        return ""
    end = architecture.find("\n## ", start + 1)
    return architecture[start:end if end >= 0 else len(architecture)]


def check(root: Path) -> list[str]:
    problems: list[str] = []

    arch = module_map((root / "docs/ARCHITECTURE.md").read_text(encoding="utf-8"))
    if not arch:
        problems.append("docs/ARCHITECTURE.md has no '## Module map' section")
    for cmake in sorted((root / "engine").glob("*/CMakeLists.txt")):
        name = cmake.parent.name
        if f"`{name}`" not in arch:
            problems.append(f"engine module '{name}' is missing from the ARCHITECTURE.md module map")

    decisions = (root / "docs/TECHNOLOGY_DECISIONS.md").read_text(encoding="utf-8")
    numbers = [int(n) for n in ADR_HEADING.findall(decisions)]
    for number, count in sorted(Counter(numbers).items()):
        if count > 1 and number not in KNOWN_DUPLICATE_ADRS:
            problems.append(f"ADR-{number:04d} is used by {count} headings in TECHNOLOGY_DECISIONS.md")

    changelog = (root / "CHANGELOG.md").read_text(encoding="utf-8")
    cited = {int(n) for n in re.findall(r"ADR-(\d{4})", changelog)}
    for number in sorted(set(numbers)):
        if number < FIRST_TRACKED_ADR or number in INTERNAL_ADRS or number in cited:
            continue
        problems.append(
            f"ADR-{number:04d} is not cited in CHANGELOG.md (add it to the matching entry, or to "
            "INTERNAL_ADRS in tools/lint/check_docs.py with the reason it is not user-visible)")

    link = re.compile(r"\]\(([^)#\s]+)(?:#[^)]*)?\)")
    for md in sorted(list(root.glob("*.md")) + list((root / "docs").glob("*.md"))
                     + list((root / "docs" / "journey").glob("*.md"))):
        for target in link.findall(md.read_text(encoding="utf-8")):
            if "://" in target or target.startswith("mailto:"):
                continue
            if not (md.parent / target).exists():
                problems.append(f"{md.relative_to(root)} links to missing {target}")
    problems += check_script_reference(root)
    return problems


# A reference entry is a list item starting with the symbol in backticks: `scene.find(name)`,
# `entity:get(c)`, `entity.position`, `bridge:request(...)`, `M:start()` or `require(path)`.
REFERENCE_ENTRY = re.compile(r"^- `([A-Za-z_][A-Za-z0-9_]*)(?:([.:])([A-Za-z_][A-Za-z0-9_]*))?", re.MULTILINE)


def api_version(path: Path) -> tuple[int, ...]:
    return tuple(int(p) for p in path.stem.rsplit("_", 1)[1].split("."))


def check_script_reference(root: Path) -> list[str]:
    snapshots = sorted((root / "engine/script/api").glob("gamut_script_api_*.json"), key=api_version)
    reference = root / "docs/SCRIPT_REFERENCE.md"
    if not snapshots:
        return []
    if not reference.exists():
        return ["docs/SCRIPT_REFERENCE.md is missing"]
    api = json.loads(snapshots[-1].read_text(encoding="utf-8"))
    expected: set[str] = set()
    for name, members in api["globals"].items():
        if isinstance(members, dict):
            expected |= {f"{name}.{m}" for m in members}
        else:
            expected.add(name)
    entity = api["types"]["Entity"]
    expected |= {f"entity:{m}" for m in entity.get("methods", [])}
    expected |= {f"entity.{p}" for p in entity.get("properties", [])}
    expected |= {f"bridge:{m}" for m in api["types"].get("Bridge", {}).get("methods", [])}
    expected |= {f"M:{c}" for c in api["callbacks"]}

    documented: set[str] = set()
    for head, sep, member in REFERENCE_ENTRY.findall(reference.read_text(encoding="utf-8")):
        # `T` (a test file's table) and `t` (a test case's context) belong to the project-test
        # harness (ADR-0850), which only test files see; it is not part of the game script API.
        if head in ("T", "t"):
            continue
        documented.add(f"{head}{sep}{member}" if sep else head)
    snap = snapshots[-1].relative_to(root)
    problems = [f"docs/SCRIPT_REFERENCE.md does not document `{s}` from {snap}"
                for s in sorted(expected - documented)]
    problems += [f"docs/SCRIPT_REFERENCE.md documents `{s}`, which is not in {snap}"
                 for s in sorted(documented - expected)]
    return problems


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
    problems = check(root) + [f"docs/SCORECARD.md: {p}" for p in check_scorecard.check(root)]
    problems += [f"docs/ENGINE_AUDIT.md: {p}" for p in engine_audit.check(root)]
    for p in problems:
        print(f"check_docs: {p}")
    if problems:
        return 1
    print("check_docs: module map, ADR numbering, CHANGELOG citations, links, the Luau reference, the scorecard and the engine audit are consistent")
    return 0


if __name__ == "__main__":
    sys.exit(main())
