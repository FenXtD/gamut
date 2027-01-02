#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""MIMIC reference-sheet body silhouette benchmark and slider fit (ADR-2651, docs/MIMIC_ASSESSMENT.md).

The sheet's front and side full-body views (crops `body_front` and `body_side` from
likeness_bench.py) are segmented against their backdrop, and the model's orthographic masks come
from mimic_silhouette (compile it as its header says). Both are reduced to widths and depths at
fixed fractions of S = ankle row - neck row, so the sheet's unknown pixel scale cancels:

    head            crown to the narrowest neck row
    shoulder        widest row across the shoulders
    torso_w@t, arm_w@t, torso_d@t     torso width, arm width, torso depth at neck + t S
    leg_w@t, leg_d@t                  mean leg width and depth below the skirt hem

Clothing widens the sheet's torso (camisole) and hides the thighs (skirt), so the fit weights the
torso rows by 1.5 and the shoulders by 3, and `head` (hair) is reported but not fitted.

    python3 body_fit.py compare START.gbody --server ./mimic_silhouette
    python3 body_fit.py fit START.gbody --server ./mimic_silhouette [--iterations 40] [--out best.gbody]

`fit` runs CMA-ES (pip package `cma`) over the body sliders below, from START's own values, with a
weak prior towards them; it needs numpy, scipy and Pillow as well. An illustrative sheet is not
calibrated ground truth: treat the result as a starting point, not as measurements.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from likeness_bench import crops  # noqa: E402

SLIDERS = {
    "frame": (-1, 1), "fullness": (-1, 1), "muscle": (-1, 1), "bust": (-1, 1), "seat": (-1, 1),
    "torso_depth": (-1, 1), "knees": (-1, 1), "chest": (-15, 15), "waist": (-15, 15), "hips": (-15, 15),
    "neck": (-5, 5), "shoulder_width": (-4, 4), "upper_arm": (-8, 8), "thigh": (-10, 10), "calf": (-6, 6),
    "ankle": (-4, 4), "arm_length": (-8, 8), "inside_leg": (-8, 8), "torso_length": (-6, 6), "belly": (-1, 1),
    "forearm": (-20, 20),
}
LEG_ROWS = np.round(np.arange(0.62, 0.93, 0.025), 3)


def sheet_mask(path, threshold=24):
    """Foreground of a sheet crop. The backdrop darkens and warms towards the floor, so each row's
    background is the median of the crop's outer 6 columns on both sides, smoothed over 15 rows."""
    from PIL import Image
    a = np.asarray(Image.open(path).convert("RGB")).astype(float)
    bg = np.median(np.concatenate([a[:, :6], a[:, -6:]], 1), 1)
    k = np.ones(15) / 15
    bg = np.stack([np.convolve(np.pad(bg[:, c], 7, mode="edge"), k, "valid") for c in range(3)], 1)
    return np.linalg.norm(a - bg[:, None, :], axis=2) > threshold


def model_mask(path):
    from PIL import Image
    return np.asarray(Image.open(path)) > 127


def runs(row, min_len=3):
    d = np.diff(np.concatenate([[0], row.astype(np.int8), [0]]))
    out = []
    for a, b in zip(np.where(d == 1)[0], np.where(d == -1)[0]):
        if out and a - out[-1][1] <= 2:
            out[-1] = (out[-1][0], b)
        else:
            out.append((a, b))
    return [(a, b) for a, b in out if b - a >= min_len]


def extent(m):
    rows = np.where(m.any(1))[0]
    return rows[0], rows[-1]


def clean(m):
    from scipy.ndimage import binary_fill_holes, binary_opening
    m = binary_opening(m, np.ones((3, 3)))
    top, bot = extent(m)
    cut = top + int(0.6 * (bot - top))  # fill the skirt's dark pleats, never the gap between the legs
    f = m.copy()
    f[:cut] = binary_fill_holes(m[:cut])
    return f


def central(rs, c):
    return min(rs, key=lambda ab: 0 if ab[0] <= c < ab[1] else min(abs(ab[0] - c), abs(ab[1] - c)))


def frame(front):
    top, bot = extent(front)
    H = bot - top
    c = int(np.median(np.where(front[top + int(0.3 * H)])[0]))
    neck = min(((lambda ab: ab[1] - ab[0])(central(runs(front[y]), c)), y)
               for y in range(top + int(0.08 * H), top + int(0.25 * H)))[1]
    ws = []
    for y in range(top + int(0.82 * H), top + int(0.97 * H)):
        legs = sorted(runs(front[y]), key=lambda ab: -(ab[1] - ab[0]))[:2]
        if len(legs) == 2:
            ws.append((np.mean([b - a for a, b in legs]), y))
    return top, neck, min(ws)[1], c


def features(front, side):
    front, side = clean(front), clean(side)
    top, neck, ankle, c = frame(front)
    S = float(ankle - neck)
    row = lambda t: int(neck + t * S)  # noqa: E731
    F = {"head": (neck - top) / S}
    F["shoulder"] = max(runs(front[row(t)])[-1][1] - runs(front[row(t)])[0][0] for t in np.arange(0.0, 0.12, 0.01)) / S
    for t in (0.14, 0.18, 0.22, 0.26, 0.30):
        r = runs(front[row(t)])
        if len(r) >= 3:
            a, b = central(r, c)
            F[f"torso_w@{t}"] = (b - a) / S
            arms = [ab for ab in r if ab != (a, b)]
            F[f"arm_w@{t}"] = np.mean([y - x for x, y in (arms[0], arms[-1])]) / S
    for t in LEG_ROWS:
        legs = sorted(runs(front[row(t)]), key=lambda ab: abs((ab[0] + ab[1]) / 2 - c))[:2]
        if len(legs) == 2 and legs[0][1] - legs[0][0] > 3:
            F[f"leg_w@{t}"] = np.mean([b - a for a, b in legs]) / S
    # The side view shares the front's rows: the same scale and floor on the sheet and in the masks.
    for t in (0.22, 0.26, 0.30):
        r = runs(side[row(t)])
        if r:
            a, b = max(r, key=lambda ab: ab[1] - ab[0])
            F[f"torso_d@{t}"] = (b - a) / S
    for t in LEG_ROWS:
        r = runs(side[row(t)])
        if r:
            F[f"leg_d@{t}"] = (r[-1][1] - r[0][0]) / S
    return F


def weight(k):
    return 0 if k == "head" else 3 if k == "shoulder" else 1.5 if k.startswith("torso") else 1


def error(M, R):
    keys = [k for k in R if k in M and weight(k) > 0]
    missing = sum(1 for k in R if weight(k) > 0 and k not in M)
    return sum(weight(k) * ((M[k] - R[k]) / R[k]) ** 2 for k in keys) / sum(weight(k) for k in keys) + 0.05 * missing


class Model:
    def __init__(self, start, server):
        lines = open(start).read().splitlines()
        self.base = [l for l in lines if not any(l.startswith(f"slider.{n} ") for n in SLIDERS)]
        own = {l.split()[0][7:]: float(l.split()[1]) for l in lines if l.startswith("slider.") and len(l.split()) == 2}
        self.x0 = np.array([own.get(n, 0.0) for n in SLIDERS])
        self.tmp = tempfile.mkdtemp(prefix="mimic_body_fit_")
        self.srv = subprocess.Popen([server], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    def design(self, v):
        v = np.clip(v, [lo for lo, _ in SLIDERS.values()], [hi for _, hi in SLIDERS.values()])
        return "\n".join(self.base + [f"slider.{n} {x:.4g}" for n, x in zip(SLIDERS, v) if x != 0]) + "\n"

    def features(self, v, tag="m"):
        g = os.path.join(self.tmp, tag + ".gbody")
        open(g, "w").write(self.design(v))
        self.srv.stdin.write(f"{g} {os.path.join(self.tmp, tag)}\n")
        reply = self.srv.stdout.readline()
        if not reply.startswith("ok"):
            raise RuntimeError(reply)
        p = os.path.join(self.tmp, tag)
        return features(model_mask(p + "_front.pgm"), model_mask(p + "_side.pgm"))


def reference():
    d = crops(os.path.join(tempfile.gettempdir(), "mimic_sheet_crops"))
    return features(sheet_mask(os.path.join(d, "body_front.png")), sheet_mask(os.path.join(d, "body_side.png")))


def report(M, R):
    for k in R:
        if k in M:
            print(f"{k:14s} sheet {R[k]:.4f} model {M[k]:.4f} {100 * (M[k] / R[k] - 1):+6.1f} %")
    print(f"error {error(M, R):.5f}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=("compare", "fit"))
    ap.add_argument("start")
    ap.add_argument("--server", required=True, help="the compiled mimic_silhouette")
    ap.add_argument("--iterations", type=int, default=40)
    ap.add_argument("--out", default="body_fit.gbody")
    a = ap.parse_args()
    R = reference()
    m = Model(a.start, a.server)
    if a.cmd == "compare":
        report(m.features(m.x0), R)
        return
    import cma
    span = np.array([hi - lo for lo, hi in SLIDERS.values()]) / 2
    # Search in slider-range units around the start: y = (v - v0) / span.
    es = cma.CMAEvolutionStrategy(np.zeros(len(SLIDERS)), 0.3, {"popsize": 12, "maxiter": a.iterations, "verbose": -9, "seed": 1})
    best = (error(m.features(m.x0), R), m.x0)
    print(f"start error {best[0]:.5f}", flush=True)
    while not es.stop():
        Y = es.ask()
        E = []
        for y in Y:
            v = m.x0 + np.asarray(y) * span
            e = error(m.features(v), R)
            E.append(e + 0.002 * float(np.sum(np.square(y))))  # prior: stay near the start
            if e < best[0]:
                best = (e, v)
        es.tell(Y, E)
        print(es.countiter, f"best {best[0]:.5f}", flush=True)
    open(a.out, "w").write(m.design(best[1]))
    report(m.features(best[1]), R)
    print("wrote", a.out)


if __name__ == "__main__":
    main()
