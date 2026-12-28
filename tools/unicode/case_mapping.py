#!/usr/bin/env python3
"""Print the simple case mapping tables of engine/core/src/unicode_case.cpp (ADR-1479).

Reads a Unicode UnicodeData.txt (https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt),
keeps the simple uppercase, lowercase and titlecase mappings (fields 12, 13 and 14) and packs
each into ranges {first, last, delta, step} the way tools/unicode/case_folding.py does: every
code point first, first + step, ... last maps to itself + delta. Paste the three outputs over
kUpperRanges, kLowerRanges and kTitleRanges when Unicode adds letters.

Usage: python3 tools/unicode/case_mapping.py UnicodeData.txt
"""
import sys


def load(path):
    maps = ({}, {}, {})
    with open(path, encoding="utf-8") as f:
        for line in f:
            fields = line.rstrip("\n").split(";")
            if len(fields) < 15:
                continue
            code = int(fields[0], 16)
            for k, field in enumerate(fields[12:15]):
                if field:
                    maps[k][code] = int(field, 16)
    upper, lower, title = maps
    # A titlecase field left empty means "same as uppercase".
    for code, target in upper.items():
        title.setdefault(code, target)
    return upper, lower, title


def pack(mapping):
    items = sorted(mapping.items())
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


def emit(name, ranges):
    print(f"constexpr CaseRange {name}[] = {{")
    line = "   "
    for a, b, d, s in ranges:
        cell = f"{{0x{a:X}, 0x{b:X}, {d}, {s}}}"
        if len(line) + len(cell) + 2 > 130:
            print(line)
            line = "   "
        line += " " + cell + ","
    print(line)
    print("};")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    upper, lower, title = load(sys.argv[1])
    emit("kUpperRanges", pack(upper))
    emit("kLowerRanges", pack(lower))
    emit("kTitleRanges", pack(title))


if __name__ == "__main__":
    main()
