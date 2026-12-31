#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Scorecard drift checks for docs/SCORECARD.md.

The scorecard grades areas against other engines from the maturity labels in
docs/KNOWN_LIMITATIONS.md, and ranks the backlog by a written formula. Both drift
silently when only the code or KNOWN_LIMITATIONS changes, so this check recomputes them:

1. Every scorecard row names the KNOWN_LIMITATIONS subsystems it is graded from, and each
   named subsystem exists. Every KNOWN_LIMITATIONS subsystem is graded by some row or listed
   under "Not graded".
2. No state is higher than the weakest mapped label allows (the "No second maturity system"
   cap). A row whose subsystems would allow Validated but which is held at Missing or
   Experimental says why, with "held:" in its State cell.
3. Each target is above the state, or says "not pursued".
4. Every "Backlog item(s) ..." reference names an item that exists in the ranked backlog or
   the Done table.
5. Backlog IDs are unique, every Score equals Impact x Readiness x Feasibility, Readiness and
   Tier follow from the Depends on and Score columns, and the ranked table is sorted.
6. No heading appears twice.

Usage: check_scorecard.py [repo_root]. Exits 1 and lists every problem when a check fails.
"""
from __future__ import annotations

import re
import sys
from collections import Counter
from pathlib import Path

STATES = ["Missing", "Experimental", "Functional", "Validated", "Professional benchmark",
          "Differentiated"]
LABELS = ["Missing", "Incomplete", "Experimental", "Usable", "Finished", "Production-ready"]
# Highest scorecard state each weakest maturity label allows.
CAP = {"Missing": "Missing", "Incomplete": "Experimental", "Experimental": "Experimental",
       "Usable": "Validated", "Finished": "Validated", "Production-ready": "Differentiated"}
FEASIBILITY = {"Full": 1.0, "Partial": 0.6, "Needs": 0.3}
READY, BLOCKED = 1.0, 0.5
TIERS = [(3.0, "Now"), (1.5, "Next"), (0.0, "Later")]
ID_ORDER = {"N": 0, "X": 1, "L": 2}


def cells(line: str) -> list[str]:
    return [c.strip() for c in line.strip().strip("|").split("|")]


def tables(text: str) -> list[tuple[list[str], list[list[str]]]]:
    """Every Markdown table as (header, rows)."""
    out, lines, i = [], text.splitlines(), 0
    while i < len(lines):
        if lines[i].startswith("|") and i + 1 < len(lines) and lines[i + 1].startswith("|---"):
            header, rows, i = cells(lines[i]), [], i + 2
            while i < len(lines) and lines[i].startswith("|"):
                rows.append(cells(lines[i]))
                i += 1
            out.append((header, rows))
        else:
            i += 1
    return out


def subsystems(known: str) -> dict[str, str]:
    """KNOWN_LIMITATIONS subsystem name (without its ADR list) -> first word of its label."""
    found = {}
    for header, rows in tables(known):
        if header[:2] != ["Subsystem", "Maturity"]:
            continue
        for row in rows:
            name = re.sub(r"\s*\(.*$", "", row[0]).strip()
            label = next((l for l in LABELS if row[1].startswith(l)), None)
            if label:
                found[name] = label
    return found


def state_of(cell: str) -> str | None:
    return next((s for s in sorted(STATES, key=len, reverse=True) if cell.startswith(s)), None)


def id_key(item: str) -> tuple[int, int]:
    return (ID_ORDER.get(item[:1], 9), int(item[1:]) if item[1:].isdigit() else 0)


def check(root: Path) -> list[str]:
    problems: list[str] = []
    page = (root / "docs/SCORECARD.md").read_text(encoding="utf-8")
    labels = subsystems((root / "docs/KNOWN_LIMITATIONS.md").read_text(encoding="utf-8"))
    if not labels:
        return ["no subsystem rows found in docs/KNOWN_LIMITATIONS.md"]

    for heading, n in Counter(re.findall(r"^#{2,4} .+$", page, re.MULTILINE)).items():
        if n > 1:
            problems.append(f"heading `{heading}` appears {n} times")

    all_tables = tables(page)
    score = next((r for h, r in all_tables if h[:3] == ["Area", "Subsystems", "State"]), None)
    ranked = next((r for h, r in all_tables if h[:3] == ["Rank", "#", "Item"]), None)
    done = next((r for h, r in all_tables if h[:3] == ["#", "Item", "Done in"]), None)
    if score is None or ranked is None or done is None:
        return problems + ["SCORECARD.md needs the scorecard (Area | Subsystems | State ...), "
                           "ranked backlog (Rank | # | Item ...) and Done (# | Item | Done in ...) tables"]

    # Backlog.
    done_ids = {r[0] for r in done}
    ranked_ids = [r[1] for r in ranked]
    for item, n in Counter(ranked_ids + list(done_ids)).items():
        if n > 1:
            problems.append(f"backlog item {item} is listed {n} times")
    known_ids = set(ranked_ids) | done_ids
    header = next(h for h, r in all_tables if r is ranked)
    col = {name: header.index(name) for name in
           ("Rank", "#", "Impact", "Depends on", "Readiness", "Local", "Score", "Tier")}
    keys = []
    for pos, row in enumerate(ranked, 1):
        item = row[col["#"]]
        if row[col["Rank"]] != str(pos):
            problems.append(f"{item}: Rank is {row[col['Rank']]}, expected {pos}")
        try:
            impact = int(row[col["Impact"]])
        except ValueError:
            impact = 0
        if not 1 <= impact <= 5:
            problems.append(f"{item}: Impact must be 1 to 5")
        deps = [d for d in re.split(r"[,;]\s*", row[col["Depends on"]]) if d and d != "-"]
        blocked = [d for d in deps if re.sub(r"\s.*", "", d) not in done_ids]
        readiness = BLOCKED if blocked else READY
        if row[col["Readiness"]] != f"{readiness:.1f}":
            problems.append(f"{item}: Readiness is {row[col['Readiness']]}, expected {readiness:.1f} "
                            f"({'waits on ' + ', '.join(blocked) if blocked else 'nothing open'})")
        for d in deps:
            ref = re.sub(r"\s.*", "", d)
            if re.fullmatch(r"[NXL]\d+", ref) and ref not in known_ids:
                problems.append(f"{item}: depends on unknown backlog item {ref}")
        local = row[col["Local"]].split()[0] if row[col["Local"]] else ""
        feas = FEASIBILITY.get(local.rstrip(";,"))
        if feas is None:
            problems.append(f"{item}: Local must start with Full, Partial or Needs")
            feas = 0.0
        expected = round(impact * readiness * feas, 2)
        try:
            actual = float(row[col["Score"]])
        except ValueError:
            actual = -1.0
        if abs(actual - expected) > 1e-9:
            problems.append(f"{item}: Score is {row[col['Score']]}, expected {expected:.2f}")
        tier = next(t for floor, t in TIERS if expected >= floor)
        if row[col["Tier"]] != tier:
            problems.append(f"{item}: Tier is {row[col['Tier']]}, expected {tier}")
        keys.append((-expected, id_key(item), item))
    if [k[2] for k in keys] != [k[2] for k in sorted(keys)]:
        problems.append("ranked backlog is not sorted by Score (ties by ID): expected "
                        + ", ".join(k[2] for k in sorted(keys)))

    # Scorecard rows.
    graded: set[str] = set()
    for row in score:
        area, mapped, state_cell, target_cell = row[0], row[1], row[2], row[3]
        names = [n.strip() for n in mapped.split(";") if n.strip()]
        if not names:
            problems.append(f"{area}: names no KNOWN_LIMITATIONS subsystem")
            continue
        missing = [n for n in names if n not in labels]
        for n in missing:
            problems.append(f"{area}: subsystem `{n}` is not a KNOWN_LIMITATIONS row")
        present = [labels[n] for n in names if n in labels]
        graded.update(n for n in names if n in labels)
        state, target = state_of(state_cell), state_of(target_cell)
        if state is None:
            problems.append(f"{area}: State `{state_cell}` does not start with a scorecard state")
            continue
        if present:
            weakest = min(present, key=LABELS.index)
            cap = CAP[weakest]
            if STATES.index(state) > STATES.index(cap):
                problems.append(f"{area}: {state} is above the {cap} cap set by its weakest "
                                f"subsystem label ({weakest})")
            if (STATES.index(state) < STATES.index("Functional") and cap != state
                    and "held:" not in state_cell):
                problems.append(f"{area}: subsystems allow {cap} but the area is {state}; "
                                "say why with `held:` in the State cell, or move it up")
        if "not pursued" not in target_cell.lower():
            if target is None:
                problems.append(f"{area}: Target `{target_cell}` does not start with a scorecard state")
            elif STATES.index(target) <= STATES.index(state):
                problems.append(f"{area}: target {target} is not above state {state}")
        for ref_list in re.findall(r"Backlog items? ([NXL]\d+(?:(?:, | and )[NXL]\d+)*)", row[4]):
            for ref in re.findall(r"[NXL]\d+", ref_list):
                if ref not in known_ids:
                    problems.append(f"{area}: refers to backlog item {ref}, which does not exist")

    not_graded = re.search(r"^Not graded: (.+)$", page, re.MULTILINE)
    skipped = {n.strip().rstrip(".") for n in not_graded.group(1).split(";")} if not_graded else set()
    for n in skipped - set(labels):
        problems.append(f"Not graded lists `{n}`, which is not a KNOWN_LIMITATIONS row")
    for n in sorted(set(labels) - graded - skipped):
        problems.append(f"KNOWN_LIMITATIONS subsystem `{n}` is neither graded by an area nor "
                        "listed under Not graded")
    return problems


def main() -> int:
    root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
    problems = check(root)
    for p in problems:
        print(f"check_scorecard: {p}")
    if problems:
        return 1
    print("check_scorecard: states, caps, targets and the backlog ranking are consistent")
    return 0


if __name__ == "__main__":
    sys.exit(main())
