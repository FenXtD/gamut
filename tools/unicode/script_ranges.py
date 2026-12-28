#!/usr/bin/env python3
"""Print the script tables of engine/core/src/unicode_script.cpp (ADR-1491).

Reads Unicode's Scripts.txt and PropertyValueAliases.txt
(https://www.unicode.org/Public/16.0.0/ucd/) and prints the script names (short and long alias,
in short-name order) and the sorted {first, last, script} ranges, adjacent ranges of one script
merged. Code points in no range are Unknown (Zzzz). Paste the output over the tables when Unicode
adds scripts.

Usage: python3 tools/unicode/script_ranges.py Scripts.txt PropertyValueAliases.txt
"""
import sys


def main():
    names = []  # (short, long, extra aliases)
    with open(sys.argv[2], encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0].strip()
            if not line.startswith("sc "):
                continue
            fields = [x.strip() for x in line.split(";")]
            names.append((fields[1], fields[2], fields[3:]))
    names.sort()
    index = {}
    for i, (short, long, _) in enumerate(names):
        index[long] = i
    rows = []
    with open(sys.argv[1], encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0].strip()
            if not line:
                continue
            cps, script = [x.strip() for x in line.split(";")]
            first, _, last = cps.partition("..")
            rows.append([int(first, 16), int(last or first, 16), index[script]])
    rows.sort()
    merged = []
    for r in rows:
        if merged and merged[-1][2] == r[2] and merged[-1][1] + 1 == r[0]:
            merged[-1][1] = r[1]
        else:
            merged.append(r)
    print(f"// {len(names)} scripts")
    print("constexpr ScriptName kScripts[] = {")
    for short, long, extra in names:
        alias = f'"{extra[0]}"' if extra else '""'
        print(f'    {{"{short}", "{long}", {alias}}},')
    print("};")
    print(f"// {len(merged)} ranges")
    print("constexpr ScriptRange kScriptRanges[] = {")
    line = "   "
    for a, b, s in merged:
        item = f" {{0x{a:X}, 0x{b:X}, {s}}},"
        if len(line) + len(item) > 100:
            print(line)
            line = "   "
        line += item
    print(line)
    print("};")


if __name__ == "__main__":
    main()
