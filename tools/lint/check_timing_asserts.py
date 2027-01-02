#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Find wall-clock performance budgets in tests that are asserted in Debug or sanitizer builds.

Usage:
  tools/lint/check_timing_asserts.py [--root DIR] [--changed-since REF] [PATH_FILTER...]

ADR-2677: a test asserts a wall-clock budget with GAMUT_CHECK_BUDGET (tests/timing_budget.hpp),
which checks it only in optimised builds without sanitizers and reports it elsewhere. Debug and
sanitizer builds run 2 to 40 times slower by a factor nobody can predict, and every guessed
factor (kTimeScale, kNavTimeScale, a Debug budget ten times the Release one) failed CI at least
once.

This is a text check. In each test source it collects the variables assigned from a clock or a
duration (steady_clock, duration<...>, duration_cast, ms_since(...) and similar helpers), then
reports a CHECK, REQUIRE or WARN that compares one of them with `<`, `<=`, _LT or _LE, unless the
assertion sits in an `#if` branch that requires NDEBUG (`#ifdef NDEBUG`,
`#if defined(NDEBUG) && ...`) or the statement or the line before it carries the marker
`termination bound:` with a reason. The marker is for bounds that prove something stops at all
(a script time budget ending an endless loop, a cancelled job returning), with a margin far
above every CI lane. It does not follow values through functions or structs, so a budget kept in
a member is not seen. Uses only the Python standard library; the exit status is non-zero on a
finding.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OWNED = ("tests/",)
SKIP = ("tests/timing_budget.hpp", "/generated/", "third_party/", "_deps/")
EXTS = (".cpp", ".hpp", ".h", ".cc", ".inl")
MARKER = "termination bound:"

CLOCK = re.compile(r"steady_clock|high_resolution_clock|system_clock|duration\s*<|duration_cast|\b\w*_since\s*\(|"
                   r"\bms\s*\(\s*t\d?\s*\)|\belapsed\w*\s*\(")
ASSIGN = re.compile(r"(?:^|[;{}(,]|\b(?:const|constexpr|double|float|auto|long|int|std::int64_t|std::uint64_t))\s*"
                    r"([A-Za-z_]\w*)\s*(?:\+|-)?=(?!=)\s*([^;]*)")
ASSERT = re.compile(r"\b(?:CHECK|REQUIRE|WARN)(?:_MESSAGE|_LT|_LE|_FALSE)?\s*\(")
LESS = re.compile(r"(?<![<\-])<(?![<])|\b(?:CHECK|REQUIRE|WARN)_L[TE]\s*\(")
TEMPLATE = re.compile(r"\b(?:std::)?(?:chrono::)?(?:duration|time_point|vector|array|span|optional|numeric_limits|"
                      r"static_cast|reinterpret_cast|const_cast|bit_cast|function|pair|tuple|size_t)\s*<[^<>;]*(?:<[^<>;]*>[^<>;]*)*>")


def strip_comments(src: str) -> str:
    """Blank comments and string literals, keeping newlines and offsets."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j])); i = j
        elif c == "R" and src.startswith('R"', i) and (i == 0 or not (src[i - 1].isalnum() or src[i - 1] == "_")):
            k = src.find("(", i + 2)
            delim = src[i + 2:k] if k >= 0 else ""
            end = src.find(")" + delim + '"', k + 1) if k >= 0 else -1
            j = n if end < 0 else end + len(delim) + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j])); i = j
        elif c in "\"'" and not (c == "'" and i > 0 and src[i - 1].isalnum()):
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + (src[j - 1] if j - i >= 2 else "")); i = j
        else:
            out.append(c); i += 1
    return "".join(out)


def optimised_only(lines: list[str]) -> list[bool]:
    """For each line: is it inside an #if branch that requires NDEBUG?"""
    stack: list[bool] = []  # per open #if: does the active branch require NDEBUG?
    conds: list[str] = []
    res = []
    for line in lines:
        s = line.strip()
        m = re.match(r"#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", s)
        if m:
            kw, rest = m.group(1), m.group(2)
            if kw in ("if", "ifdef", "ifndef"):
                cond = rest if kw == "if" else ("defined(NDEBUG)" if kw == "ifdef" and "NDEBUG" in rest
                                                else ("!defined(NDEBUG)" if "NDEBUG" in rest else rest))
                conds.append(cond)
                stack.append(requires_ndebug(cond))
            elif kw == "elif" and stack:
                stack[-1] = requires_ndebug(rest)
            elif kw == "else" and stack:
                stack[-1] = negation_requires_ndebug(conds[-1])
            elif kw == "endif" and stack:
                stack.pop(); conds.pop()
        res.append(any(stack))
    return res


def requires_ndebug(cond: str) -> bool:
    """A condition that can only hold when NDEBUG is defined: `defined(NDEBUG)` in a top-level conjunction."""
    if "||" in cond:
        return False
    return bool(re.search(r"(?<!!)(?<!!\s)defined\s*\(?\s*NDEBUG\b", cond))


def negation_requires_ndebug(cond: str) -> bool:
    """The #else of `!defined(NDEBUG)` (alone or in a disjunction) requires NDEBUG."""
    if "&&" in cond:
        return False
    return bool(re.search(r"!\s*defined\s*\(?\s*NDEBUG\b", cond))


def statement_at(text: str, start: int) -> str:
    """The balanced argument text of the assertion call opening at `start`."""
    i = text.index("(", start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if depth == 0:
                return text[i + 1:j]
    return text[i + 1:]


def check_file(path: Path, rel: str) -> list[str]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    text = strip_comments(raw)
    raw_lines = raw.split("\n")
    guarded = optimised_only(raw_lines)
    timed: set[str] = set()
    for m in ASSIGN.finditer(text):
        if CLOCK.search(m.group(2)) or any(re.search(rf"\b{re.escape(t)}\b", m.group(2)) for t in timed):
            timed.add(m.group(1))
    if not timed:
        return []
    found = []
    for m in ASSERT.finditer(text):
        args = TEMPLATE.sub(" ", statement_at(text, m.start()))
        comparison = args.split(",")[0] if "_MESSAGE" in m.group(0) else args
        named = m.group(0).rstrip("( ").endswith(("_LT", "_LE"))
        if not (named or LESS.search(comparison)):
            continue
        hit = [t for t in sorted(timed) if re.search(rf"\b{re.escape(t)}\b", comparison)]
        if not hit or m.group(0).startswith("CHECK_FALSE") or "REQUIRE_FALSE" in m.group(0):
            continue
        line = text.count("\n", 0, m.start())
        if guarded[line]:
            continue
        end = line + args.count("\n")
        context = "\n".join(raw_lines[max(0, line - 1):end + 1])
        if MARKER in context:
            continue
        found.append(f"{rel}:{line + 1}: wall-clock budget on {', '.join(hit)} is asserted in Debug and sanitizer "
                     f"builds; use GAMUT_CHECK_BUDGET from tests/timing_budget.hpp, or mark a bound that proves "
                     f"termination with `// {MARKER} <reason>` (ADR-2677)")
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--changed-since", help="only files changed since this git ref")
    ap.add_argument("filters", nargs="*")
    args = ap.parse_args()
    root = Path(args.root).resolve()
    files = sorted(p for p in (root / "tests").rglob("*") if p.suffix in EXTS and p.is_file())
    rels = {p: p.relative_to(root).as_posix() for p in files}
    files = [p for p in files if rels[p].startswith(OWNED) and not any(s in rels[p] for s in SKIP)]
    if args.changed_since:
        ch = subprocess.run(["git", "diff", "--name-only", args.changed_since], cwd=root, capture_output=True, text=True,
                            check=False)
        if ch.returncode != 0:
            print(ch.stderr.strip(), file=sys.stderr)
            return 2
        changed = set(ch.stdout.split())
        files = [p for p in files if rels[p] in changed]
    if args.filters:
        files = [p for p in files if any(f in rels[p] for f in args.filters)]
    found = [f for p in files for f in check_file(p, rels[p])]
    for line in found:
        print(line)
    print(f"check_timing_asserts: {len(found)} finding(s) in {len(files)} files")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
