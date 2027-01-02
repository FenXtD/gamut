#!/usr/bin/env python3
"""Renders docs/ENGINE_AUDIT.md's score table and docs/images/engine_audit.png from
docs/engine_audit.json, the area-by-area comparison of Gamut with Godot, Unity and Unreal.

    python3 tools/audit/engine_audit.py          # rewrite the table and the chart
    python3 tools/audit/engine_audit.py --check  # fail if the table is stale (no matplotlib needed)
"""
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
DATA = ROOT / "docs" / "engine_audit.json"
DOC = ROOT / "docs" / "ENGINE_AUDIT.md"
CHART = ROOT / "docs" / "images" / "engine_audit.png"
BEGIN, END = "<!-- audit-table:begin -->", "<!-- audit-table:end -->"


def gap(r):
    return max(r["godot"], r["unity"], r["unreal"]) - r["gamut"]


def ranked(rows):
    # The lowest tier first: the largest distance to the best engine, then the lowest Gamut score.
    return sorted(rows, key=lambda r: (-gap(r), r["gamut"], r["area"]))


def cite(feats):
    if not feats:
        return "-"
    return "; ".join(f"[{f['feature']}]({f['url']})" for f in feats[:2])


def table(rows):
    out = ["| Rank | Area | Group | Gamut | Godot | Unity | Unreal | Gap to best | Gamut today | Biggest missing piece | Competitor reference |",
           "|---|---|---|---|---|---|---|---|---|---|---|"]
    for i, r in enumerate(ranked(rows), 1):
        best = max(("godot", "unity", "unreal"), key=lambda e: r[e])
        out.append(f"| {i} | {r['area']} | {r['group']} | {r['gamut']:g} | {r['godot']:g} | {r['unity']:g} | {r['unreal']:g} | "
                   f"{gap(r):g} | {r['gamut_evidence']} | {r['gap']} | {cite(r[best + '_features'])} |")
    n = len(rows)
    mean = lambda k: sum(r[k] for r in rows) / n
    out.append("")
    out.append(f"Mean over {n} areas: Gamut {mean('gamut'):.2f}, Godot {mean('godot'):.2f}, Unity {mean('unity'):.2f}, Unreal {mean('unreal'):.2f}.")
    return "\n".join(out)


def chart(rows, reviewed=""):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    rs = ranked(rows)[::-1]
    fig, ax = plt.subplots(figsize=(10, 0.32 * len(rs) + 1.4), dpi=120)
    y = range(len(rs))
    h = 0.2
    colours = {"gamut": "#e4572e", "godot": "#478cbf", "unity": "#7a7a7a", "unreal": "#222222"}
    for k, (name, off) in enumerate([("unreal", 1.5), ("unity", 0.5), ("godot", -0.5), ("gamut", -1.5)]):
        ax.barh([v + off * h for v in y], [r[name] for r in rs], height=h, color=colours[name], label=name.capitalize())
    ax.set_yticks(list(y))
    ax.set_yticklabels([r["area"] for r in rs], fontsize=8)
    ax.set_xlim(0, 5)
    ax.set_xlabel("Score (0 none .. 5 industry-leading)")
    mean = lambda k: sum(r[k] for r in rows) / len(rows)
    sub = f"Reviewed {reviewed}. " if reviewed else ""
    sub += f"Mean over {len(rows)} areas: Gamut {mean('gamut'):.2f}, Godot {mean('godot'):.2f}, Unity {mean('unity'):.2f}, Unreal {mean('unreal'):.2f}"
    ax.set_title("Gamut against Godot, Unity and Unreal, largest gap at the top\n" + sub, fontsize=10)
    ax.grid(axis="x", alpha=0.3)
    ax.legend(loc="lower right", fontsize=8)
    fig.tight_layout()
    CHART.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(CHART)


def render(root=ROOT):
    """(rows, current document, document with a fresh table, problems)."""
    rows = json.loads((root / "docs" / "engine_audit.json").read_text())["rows"]
    problems = [f"{r['id']}.{k} = {r[k]} is outside 0..5" for r in rows
                for k in ("gamut", "godot", "unity", "unreal") if not 0 <= r[k] <= 5]
    doc = (root / "docs" / "ENGINE_AUDIT.md").read_text()
    if BEGIN not in doc or END not in doc:
        return rows, doc, doc, problems + ["the audit-table markers are missing"]
    a, b = doc.index(BEGIN) + len(BEGIN), doc.index(END)
    return rows, doc, doc[:a] + "\n" + table(rows) + "\n" + doc[b:], problems


def check(root=ROOT):
    """Problems for the docs lint: bad scores or a table that does not match the data."""
    _, doc, new, problems = render(root)
    if new != doc:
        problems.append("the table is stale; run python3 tools/audit/engine_audit.py")
    return problems


def main():
    rows, doc, new, problems = render()
    if "--check" in sys.argv or problems:
        problems = check()
        for p in problems:
            print(f"engine_audit: {p}")
        if problems:
            sys.exit(1)
        print("engine_audit: the table matches docs/engine_audit.json")
        return
    DOC.write_text(new)
    chart(rows, json.loads(DATA.read_text()).get("reviewed", ""))
    print(f"engine_audit: wrote {DOC.relative_to(ROOT)} and {CHART.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
