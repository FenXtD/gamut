#!/usr/bin/env python3
"""Print the general category tables of engine/core/src/unicode_category.cpp (ADR-1486).

Reads a Unicode UnicodeData.txt (https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt) and
prints, for the general categories L (every letter), Lu, Ll, Lt and Nd, the sorted code point
ranges as C++ {first, last} rows. Paste the output over the tables when Unicode adds letters.

Usage: python3 tools/unicode/letter_ranges.py UnicodeData.txt
"""
import sys

CLASSES = {
    "kLetter": lambda c: c.startswith("L"),
    "kUppercaseLetter": lambda c: c == "Lu",
    "kLowercaseLetter": lambda c: c == "Ll",
    "kTitlecaseLetter": lambda c: c == "Lt",
    "kDecimalNumber": lambda c: c == "Nd",
}


def load(path):
    cats = {}
    first = None
    with open(path, encoding="utf-8") as f:
        for line in f:
            fields = line.rstrip("\n").split(";")
            if len(fields) < 3:
                continue
            code, name, cat = int(fields[0], 16), fields[1], fields[2]
            if name.endswith(", First>"):
                first = code
                continue
            if name.endswith(", Last>") and first is not None:
                for c in range(first, code + 1):
                    cats[c] = cat
                first = None
                continue
            cats[code] = cat
    return cats


def ranges(cats, keep):
    out = []
    for code in sorted(cats):
        if not keep(cats[code]):
            continue
        if out and out[-1][1] + 1 == code:
            out[-1][1] = code
        else:
            out.append([code, code])
    return out


def main():
    cats = load(sys.argv[1])
    for name, keep in CLASSES.items():
        rows = ranges(cats, keep)
        print(f"// {len(rows)} ranges")
        print(f"constexpr Range {name}[] = {{")
        line = "   "
        for a, b in rows:
            item = f" {{0x{a:X}, 0x{b:X}}},"
            if len(line) + len(item) > 100:
                print(line)
                line = "   "
            line += item
        print(line)
        print("};")


if __name__ == "__main__":
    main()
