#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Find locals that hide a namespace-scope name in the same file: MSVC C4459, an error under /WX.

Usage:
  tools/lint/check_msvc_shadow.py [--root DIR] [--changed-since REF] [PATH_FILTER...]

The Windows CI jobs build with /W4 /WX, and MSVC warns when a local variable hides a global or
namespace-scope name (C4459). GCC's -Wshadow=local never reports that, and even GCC's full
-Wshadow ignores names in an anonymous namespace, so on Linux the mistake is invisible until the
Windows job fails about forty minutes in. It happened on 2026-12-29: a test case in
tests/render/gpu_strand_tests.cpp declared `constexpr std::uint32_t W = 64, H = 64;` while the file
already had `W` and `H` in its anonymous namespace, and main stayed red on Windows.

This is a text check, not a compiler: it strips comments and literals, tracks namespace, class and
code braces, collects variables declared at namespace scope (named or anonymous namespaces, before
the use), and reports a variable declared inside a function body, lambda or for-statement with the
same name when the namespace-scope one is visible from there. It does not see names from other
headers, function parameters, structured bindings or using-directives; those still reach the
Windows build. Uses only the Python standard library; the exit status is non-zero on a finding.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OWNED = ("engine/", "editor/", "tools/", "apps/", "tests/", "benchmarks/", "library/")
SKIP = ("/generated/", "third_party/", "_deps/", "/stubs/")
EXTS = (".cpp", ".hpp", ".h", ".cc", ".inl")

KEYWORDS = {"return", "case", "goto", "delete", "throw", "co_return", "co_yield", "else", "do", "using",
            "typedef", "friend", "public", "private", "protected", "default", "operator", "template",
            "static_assert", "namespace", "new", "sizeof", "decltype", "requires", "concept", "export"}
TYPE_WORDS = {"struct", "class", "enum", "union"}
# A declaration: optional specifiers, a type (identifiers, ::, template arguments, *, &), the name,
# then an initialiser, a brace, an array bound or the end of the statement.
DECL = re.compile(r"^\s*(?:(?:static|inline|constexpr|constinit|const|volatile|extern|thread_local|mutable|register)\s+)*"
                  r"(?P<type>[A-Za-z_][\w:]*(?:\s*<[^;{}()]*>)?(?:\s*::\s*\w+)*(?:\s+const)?[\s*&]*?)\s+[*&]*\s*"
                  r"(?P<name>[A-Za-z_]\w*)\s*(?:=|\{|\[|:(?!:)|$)", re.S)
MORE = re.compile(r",\s*[*&]*\s*([A-Za-z_]\w*)\s*(?:=|\{|\[)")


def strip(src: str) -> str:
    """Blank comments, string and char literals and preprocessor lines; keep newlines and offsets."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == "/" and src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        elif c == "/" and src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j])); i = j
        elif c == "R" and src.startswith('R"', i) and (i == 0 or not (src[i - 1].isalnum() or src[i - 1] == "_")):
            m = re.match(r'R"([^(\s]{0,16})\(', src[i:])
            if not m:
                out.append(c); i += 1; continue
            end = src.find(")" + m.group(1) + '"', i)
            j = n if end < 0 else end + len(m.group(1)) + 2
            out.append('""' + re.sub(r"[^\n]", " ", src[i + 2:j])); i = j
        elif c in "\"'":
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            j = min(j + 1, n)
            if c == "'" and j - i > 6 and i > 0 and src[i - 1].isalnum():  # digit separator: 1'000'000
                out.append(" "); i += 1; continue
            out.append(c + " " * (j - i - 2) + c if j - i >= 2 else c); i = j
        elif c == "#" and (i == 0 or src.rfind("\n", 0, i) == i - 1 or src[src.rfind("\n", 0, i) + 1:i].strip() == ""):
            j = i
            while True:  # a preprocessor line, with its backslash continuations
                k = src.find("\n", j)
                k = n if k < 0 else k
                if k > 0 and src[k - 1] == "\\" and k < n:
                    j = k + 1; continue
                break
            out.append(re.sub(r"[^\n]", " ", src[i:k])); i = k
        else:
            out.append(c); i += 1
    return "".join(out)


def declared(stmt: str) -> list[tuple[str, int]]:
    """Variable names a statement declares, with their offsets in the statement."""
    s = stmt
    m0 = re.match(r"\s*for\s*\(", s)
    if m0:
        s = " " * m0.end() + s[m0.end():]
    first = re.match(r"\s*([A-Za-z_]\w*)", s)
    if not first or first.group(1) in KEYWORDS or first.group(1) in TYPE_WORDS:
        return []
    m = DECL.match(s)
    if not m:
        return []
    t = m.group("type").strip()
    if not t or t.split()[0] in KEYWORDS or re.fullmatch(r"\d.*", t):
        return []
    names = [(m.group("name"), m.start("name"))]
    rest_start = m.end("name")
    depth = 0
    # names after top-level commas: `int a = 1, b = 2;`
    for i in range(rest_start, len(s)):
        ch = s[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
        elif ch == "," and depth == 0:
            mm = MORE.match(s, i)
            if mm:
                names.append((mm.group(1), mm.start(1)))
    return names


def scan(text: str):
    """Yield (kind, name, offset, ns_path) for namespace-scope and code-scope declarations."""
    stack: list[tuple[str, str]] = []  # (kind, namespace name) for every open brace
    start = 0
    paren = 0

    def ns_path() -> tuple[str, ...]:
        return tuple(name for kind, name in stack if kind == "ns")

    def scope() -> str:
        if all(k == "ns" for k, _ in stack):
            return "ns"
        return stack[-1][0] if stack[-1][0] != "ns" else "ns"

    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "(":
            paren += 1
        elif c == ")":
            paren = max(0, paren - 1)
        elif c == ";" and paren == 0:
            sc = scope()
            if sc in ("ns", "code"):
                for name, off in declared(text[start:i]):
                    yield sc, name, start + off, ns_path()
            start = i + 1
        elif c == "{":
            head = text[start:i]
            tail = head[-200:]
            if re.search(r"\bnamespace\s*([\w:]*)\s*$", tail):
                name = re.search(r"\bnamespace\s*([\w:]*)\s*$", tail).group(1) or "(anon)"
                stack.append(("ns", name))
            elif re.search(r'\bextern\s*""\s*$', tail):
                stack.append(("ns", "(extern)"))
            elif re.search(r"\b(class|struct|union|enum)\b[^(){};=]*$", tail) and paren == 0:
                stack.append(("class", ""))
            else:
                # `T name{...}` / `T name = {...}` initialisers are part of the statement
                if paren == 0 and re.search(r"[=\w>\]]\s*$", tail) and not re.search(r"\)\s*(const|noexcept|override|final|mutable|->[^{]*)?\s*$|\b(else|do|try)\s*$|\]\s*$", tail) \
                        and scope() in ("ns", "code") and declared(head + "{"):
                    # brace initialiser: skip to its matching close brace
                    depth, j = 0, i
                    while j < n:
                        if text[j] == "{":
                            depth += 1
                        elif text[j] == "}":
                            depth -= 1
                            if depth == 0:
                                break
                        j += 1
                    i = j + 1
                    continue
                # a statement header such as `for (int i = 0; ...)` or `if (auto x = f())` declares too
                if scope() == "code" and head.lstrip().startswith("for"):
                    for name, off in declared(head):
                        yield "code", name, start + off, ns_path()
                stack.append(("code", ""))
            start = i + 1
            paren = 0
        elif c == "}":
            if stack:
                stack.pop()
            start = i + 1
            paren = 0
        i += 1


def visible(global_path: tuple[str, ...], local_path: tuple[str, ...]) -> bool:
    g = [p for p in global_path if p not in ("(anon)", "(extern)")]
    l = [p for p in local_path if p not in ("(anon)", "(extern)")]
    return l[: len(g)] == g


def check_file(path: Path, rel: str) -> list[str]:
    try:
        src = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    text = strip(src)
    globals_: dict[str, list[tuple[int, tuple[str, ...]]]] = {}
    found = []
    events = list(scan(text))
    for kind, name, off, path_ in events:
        if kind == "ns":
            globals_.setdefault(name, []).append((off, path_))
    for kind, name, off, path_ in events:
        if kind != "code" or name not in globals_:
            continue
        for goff, gpath in globals_[name]:
            if goff < off and visible(gpath, path_):
                line = text.count("\n", 0, off) + 1
                gline = text.count("\n", 0, goff) + 1
                found.append(f"{rel}:{line}: local '{name}' hides the namespace-scope '{name}' declared on line {gline} "
                             f"(MSVC C4459, an error in the Windows build; rename the local)")
                break
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--changed-since", help="only files changed since this git ref")
    ap.add_argument("filters", nargs="*")
    args = ap.parse_args()
    root = Path(args.root).resolve()
    out = subprocess.run(["git", "ls-files"], cwd=root, capture_output=True, text=True, check=True).stdout
    files = [f for f in out.splitlines() if f.startswith(OWNED) and f.endswith(EXTS) and not any(s in f for s in SKIP)]
    if args.changed_since:
        ch = subprocess.run(["git", "diff", "--name-only", args.changed_since], cwd=root, capture_output=True, text=True,
                            check=True).stdout
        files = [f for f in files if f in set(ch.split())]
    if args.filters:
        files = [f for f in files if any(x in f for x in args.filters)]
    found = []
    for f in files:
        found += check_file(root / f, f)
    for line in found:
        print(line)
    print(f"check_msvc_shadow: {len(found)} finding(s) in {len(files)} files")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
