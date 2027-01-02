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
    """A dot plot: one row per area (largest gap at the top), a marker per competitor, Gamut as a
    labelled dot and a line from Gamut to the best competitor showing the gap."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D
    rs = ranked(rows)[::-1]
    n = len(rs)
    fig, ax = plt.subplots(figsize=(10, 0.3 * n + 2.0), dpi=130)
    style = {"unreal": ("D", "#1f1f1f", 46), "unity": ("s", "#8a8a8a", 40), "godot": ("o", "#478cbf", 42)}
    gamut_colour = "#e4572e"
    for i, r in enumerate(rs):
        if i % 2 == 0:
            ax.axhspan(i - 0.5, i + 0.5, color="#f3f3f3", zorder=0, lw=0)
        best = max(r["godot"], r["unity"], r["unreal"])
        lo, hi = sorted((r["gamut"], best))
        ax.plot([lo, hi], [i, i], color=gamut_colour if r["gamut"] < best else "#4caf50", alpha=0.35, lw=3,
                solid_capstyle="round", zorder=1)
        # competitors sharing a score sit side by side so every marker stays visible
        for name in ("godot", "unity", "unreal"):
            marker, colour, size = style[name]
            same = [m for m in ("godot", "unity", "unreal") if r[m] == r[name]]
            dx = (same.index(name) - (len(same) - 1) / 2) * 0.09
            ax.scatter(r[name] + dx, i, marker=marker, s=size, color=colour, zorder=2, edgecolors="white", linewidths=0.6)
        ax.scatter(r["gamut"], i, s=90, color=gamut_colour, zorder=3, edgecolors="white", linewidths=0.8)
        ax.annotate(f"{r['gamut']:g}", (r["gamut"], i), xytext=(0, 7), textcoords="offset points", ha="center",
                    fontsize=6.5, color=gamut_colour, fontweight="bold", zorder=4)
    ax.set_yticks(range(n))
    ax.set_yticklabels([r["area"] for r in rs], fontsize=8.5)
    ax.set_ylim(-0.7, n - 0.3)
    ax.set_xlim(-0.15, 5.25)
    ax.set_xticks(range(6))
    ax.set_xticklabels(["0\nnone", "1\nminimal", "2\nbasic", "3\nindie", "4\nAA", "5\nAAA"], fontsize=8)
    ax.grid(axis="x", color="#dddddd", lw=0.8, zorder=0)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.tick_params(axis="y", length=0)
    mean = lambda k: sum(r[k] for r in rows) / len(rows)
    sub = f"Reviewed {reviewed}. " if reviewed else ""
    sub += (f"Mean over {len(rows)} areas: Gamut {mean('gamut'):.2f}, Godot {mean('godot'):.2f}, "
            f"Unity {mean('unity'):.2f}, Unreal {mean('unreal'):.2f}.\nLargest gap to the best engine at the top; "
            "engines with the same score sit side by side.")
    fig.suptitle("Gamut against Godot, Unity and Unreal", fontsize=13, fontweight="bold", x=0.02, ha="left", y=0.995)
    ax.set_title(sub, fontsize=8.5, loc="left", color="#444444", pad=24)
    handles = [Line2D([], [], marker="o", ls="", color=gamut_colour, markersize=8, label="Gamut")]
    handles += [Line2D([], [], marker=style[k][0], ls="", color=style[k][1], markersize=6, label=k.capitalize())
                for k in ("godot", "unity", "unreal")]
    handles.append(Line2D([], [], color=gamut_colour, alpha=0.35, lw=3, label="Gap to the best"))
    ax.legend(handles=handles, loc="lower left", bbox_to_anchor=(0, 1.0), ncol=5, frameon=False, fontsize=8,
              handletextpad=0.3, columnspacing=1.2, borderaxespad=0.2)
    fig.tight_layout()
    CHART.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(CHART)
    plt.close(fig)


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
