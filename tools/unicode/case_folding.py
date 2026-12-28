#!/usr/bin/env python3
"""Print the simple case folding table of engine/core/src/text_search.cpp (ADR-1443).

Reads a Unicode CaseFolding.txt (https://www.unicode.org/Public/16.0.0/ucd/CaseFolding.txt),
keeps the C (common) and S (simple) mappings, and packs them into ranges {first, last, delta,
step}: every code point first, first + step, ... last folds to itself + delta. Paste the output
over kCaseFoldRanges when Unicode adds letters.

Usage: python3 tools/unicode/case_folding.py CaseFolding.txt
"""
import sys


def load(path):
    folds = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0].strip()
            if not line:
                continue
            code, status, target = (x.strip() for x in line.split(";")[:3])
            if status in ("C", "S"):
                folds[int(code, 16)] = int(target, 16)
    return folds


def pack(folds):
    items = sorted(folds.items())
    ranges = []
    i = 0
    while i < len(items):
        first, target = items[i]
        delta = target - first
        best_step, best_end = 1, i
        for step in (1, 2):
            j = i
            while j + 1 < len(items) and items[j + 1][0] == items[j][0] + step and items[j + 1][1] - items[j + 1][0] == delta:
                j += 1
            if j > best_end:
                best_step, best_end = step, j
        ranges.append((first, items[best_end][0], delta, best_step))
        i = best_end + 1
    return ranges


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    ranges = pack(load(sys.argv[1]))
    cells = [f"{{0x{a:X}, 0x{b:X}, {d}, {s}}}" for a, b, d, s in ranges]
    line = "   "
    for cell in cells:
        if len(line) + len(cell) + 2 > 130:
            print(line)
            line = "   "
        line += " " + cell + ","
    print(line)
    print(f"// {len(ranges)} ranges, {len(load(sys.argv[1]))} code points", file=sys.stderr)


if __name__ == "__main__":
    main()
