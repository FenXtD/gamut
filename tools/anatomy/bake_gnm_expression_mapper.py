#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Bakes Google's GNM OpenXR expression mapper (ADR-2633) into engine/anatomy/data/gnm_expression_mapper.bin.

The mapper is GNM's own learned conversion from the HEAD variant's 383 PCA expression coefficients
to its 68 OpenXR FACS weights (63 face, 5 tongue, each in [0, 1]); it is what GNM Prediction uses to
animate OpenXR rigs. Source: https://huggingface.co/google/gnm-expression-mapper-v4,
v4_0/tflite/gnm_head_pca_to_openxr (Apache-2.0). This tool reads the TFLite file's weights with
LiteRT (needed only here, never by Gamut), checks its own NumPy forward pass against LiteRT, and
writes every weight as float32 so Gamut's C++ forward pass (gnm::facs_from_pca_mapper) reproduces
it to float rounding.

Graph (checked op by op against the file): face branch: PCA[0:50] ++ PCA[100:150] ++
PCA[200:350] -> linear 250 -> 1149 (GNM's landmark projection) -> dense 256, LayerNorm, GELU (tanh) ->
  upper: dense 64, LayerNorm, GELU, dense 20
  lower: dense 128, LayerNorm, GELU, dense 64, LayerNorm, GELU, dense 43
-> concat 63, gather into output order, sigmoid * 1.5 * scale, clip [0, 1].
Tongue branch: PCA[350:362] -> dense 128 ReLU -> 128 ReLU -> 64 ReLU -> 5, sigmoid.
LayerNorm epsilon is 1e-6.

File format (little-endian): "GNMXMAP1", u32 version (1), u32 input dim, u32 output dim,
  then output names (u32 count, each u16 length + UTF-8), then tensors until end:
  u16 name length, name, u32 dtype (0 float32, 1 int32), u32 ndim, u32 dims[ndim], data.

Usage:
  python3 tools/anatomy/bake_gnm_expression_mapper.py --mapper-dir <dir with model.tflite, metadata.json> \
      --out engine/anatomy/data/gnm_expression_mapper.bin \
      --reference tests/data/anatomy/gnm_expression_mapper_reference.bin \
      --reference-track tests/data/anatomy/gnm_capture_clip01.gnmcap
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
from pathlib import Path

import numpy as np

FACE_FC = [4, 5, 20, 35, 36, 51, 66]
FACE_NAMES = ["proj", "dense_0", "upper_0", "upper_out", "lower_0", "lower_1", "lower_out"]
TONGUE_FC = [76, 77, 78, 79]
NORMS = [("norm_0", 15), ("upper_norm", 30), ("lower_norm_0", 46), ("lower_norm_1", 61)]
EPS = 1e-6


def extract(model: Path) -> dict[str, np.ndarray]:
    from ai_edge_litert.interpreter import Interpreter  # noqa: PLC0415 (bake-time only)

    it = Interpreter(model_path=str(model))
    it.allocate_tensors()
    ops = {o["index"]: o for o in it._get_ops_details()}  # noqa: SLF001

    def t(i):
        return it.get_tensor(i).copy()

    expect = {4: "FULLY_CONNECTED", 69: "GATHER_ND", 70: "LOGISTIC", 71: "MUL", 73: "MUL", 74: "RELU_0_TO_1",
              80: "LOGISTIC", 81: "CONCATENATION"}
    for k, name in expect.items():
        if ops[k]["op_name"] != name:
            raise SystemExit(f"unexpected graph: op {k} is {ops[k]['op_name']}, expected {name}")
    w: dict[str, np.ndarray] = {}
    for n, k in zip(FACE_NAMES + [f"tongue_{i}" for i in range(4)], FACE_FC + TONGUE_FC):
        o = ops[k]
        if o["op_name"] != "FULLY_CONNECTED":
            raise SystemExit(f"op {k} is not FULLY_CONNECTED")
        w[n + ".w"] = t(o["inputs"][1]).astype(np.float32)
        if len(o["inputs"]) > 2 and o["inputs"][2] >= 0:
            w[n + ".b"] = t(o["inputs"][2]).astype(np.float32)
    for n, r in NORMS:
        if ops[r]["op_name"] != "RSQRT":
            raise SystemExit(f"op {r} is not RSQRT")
        w[n + ".gamma"] = t(ops[r + 1]["inputs"][1]).astype(np.float32).ravel()
        w[n + ".beta"] = t(ops[r + 3]["inputs"][1]).astype(np.float32).ravel()
    w["gather"] = t(ops[69]["inputs"][1]).astype(np.int32).ravel()
    w["scale"] = (t(ops[73]["inputs"][1]).ravel() * float(t(ops[71]["inputs"][1]).ravel()[0])).astype(np.float32)
    w["slices"] = np.array([[t(ops[k]["inputs"][1])[1], t(ops[k]["inputs"][2])[1]] for k in (0, 1, 2, 75)], np.int32)
    return w


def forward(w: dict[str, np.ndarray], p: np.ndarray) -> np.ndarray:
    p = np.asarray(p, np.float64)

    def fc(x, n, relu=False):
        y = w[n + ".w"].astype(np.float64) @ x + (w[n + ".b"] if n + ".b" in w else 0)
        return np.maximum(y, 0) if relu else y

    def ln(x, n):
        m = x.mean()
        v = (x * x).mean() - m * m
        return (x - m) / np.sqrt(v + EPS) * w[n + ".gamma"] + w[n + ".beta"]

    def gelu(x):
        return 0.5 * x * (1 + np.tanh(math.sqrt(2 / math.pi) * (x + 0.044715 * x**3)))

    s = w["slices"]
    x = np.concatenate([p[s[0, 0]:s[0, 1]], p[s[1, 0]:s[1, 1]], p[s[2, 0]:s[2, 1]]])
    h = gelu(ln(fc(fc(x, "proj"), "dense_0"), "norm_0"))
    u = fc(gelu(ln(fc(h, "upper_0"), "upper_norm")), "upper_out")
    lo = gelu(ln(fc(h, "lower_0"), "lower_norm_0"))
    lo = fc(gelu(ln(fc(lo, "lower_1"), "lower_norm_1")), "lower_out")
    z = np.concatenate([u, lo])[w["gather"]]
    face = np.clip(w["scale"] / (1 + np.exp(-z)), 0, 1)
    q = p[s[3, 0]:s[3, 1]]
    for k in range(3):
        q = fc(q, f"tongue_{k}", relu=True)
    tongue = 1 / (1 + np.exp(-fc(q, "tongue_3")))
    return np.concatenate([face, tongue])


def tflite_outputs(model: Path, inputs: np.ndarray) -> np.ndarray:
    from ai_edge_litert.interpreter import Interpreter  # noqa: PLC0415

    it = Interpreter(model_path=str(model))
    it.allocate_tensors()
    i, o = it.get_input_details()[0]["index"], it.get_output_details()[0]["index"]
    out = []
    for p in inputs:
        it.set_tensor(i, p[None].astype(np.float32))
        it.invoke()
        out.append(it.get_tensor(o)[0].copy())
    return np.asarray(out, np.float32)


def write_bin(path: Path, w: dict[str, np.ndarray], meta: dict) -> None:
    b = bytearray(b"GNMXMAP1")
    b += struct.pack("<III", 1, meta["input_dimension"], meta["output_dimension"])
    names = meta["output_expression_names"]
    b += struct.pack("<I", len(names))
    for n in names:
        e = n.encode()
        b += struct.pack("<H", len(e)) + e
    for k in sorted(w):
        a = w[k]
        e = k.encode()
        dt = 1 if a.dtype == np.int32 else 0
        a = a.astype(np.int32 if dt else np.float32)
        b += struct.pack("<H", len(e)) + e + struct.pack("<II", dt, a.ndim) + struct.pack(f"<{a.ndim}I", *a.shape)
        b += a.tobytes()
    path.write_bytes(bytes(b))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mapper-dir", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--reference", type=Path, help="also write inputs and LiteRT outputs for the tests")
    ap.add_argument("--reference-track", type=Path, help="gamut.gnm_capture track whose PCA frames join the reference")
    args = ap.parse_args()
    model = args.mapper_dir / "model.tflite"
    meta = json.loads((args.mapper_dir / "metadata.json").read_text())
    if meta["input_dimension"] != 383 or meta["output_dimension"] != 68:
        raise SystemExit("unexpected mapper dimensions")
    w = extract(model)

    rng = np.random.default_rng(2632)
    inputs = [rng.normal(0, s, 383).astype(np.float32) for s in (0.5, 1, 2, 3) for _ in range(8)]
    inputs.append(np.zeros(383, np.float32))
    if args.reference_track:
        for line in args.reference_track.read_text().splitlines()[1:]:
            f = json.loads(line)
            if f.get("tracked"):
                inputs.append(np.asarray(f["expression"], np.float32))
    inputs = np.asarray(inputs, np.float32)
    ref = tflite_outputs(model, inputs)
    mine = np.asarray([forward(w, p) for p in inputs])
    err = float(np.abs(mine - ref).max())
    print(f"NumPy port vs LiteRT over {len(inputs)} inputs: max |diff| {err:.2e}")
    if err > 1e-4:
        raise SystemExit("the NumPy port does not reproduce the TFLite model")
    write_bin(args.out, w, meta)
    print(f"wrote {args.out} ({args.out.stat().st_size} bytes), model.tflite SHA-256 "
          f"{hashlib.sha256(model.read_bytes()).hexdigest()}")
    if args.reference:
        b = bytearray(b"GNMXREF1") + struct.pack("<III", len(inputs), 383, 68)
        b += inputs.tobytes() + ref.astype(np.float32).tobytes()
        args.reference.write_bytes(bytes(b))
        print(f"wrote {args.reference} ({len(inputs)} cases)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
