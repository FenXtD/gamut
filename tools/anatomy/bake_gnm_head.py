#!/usr/bin/env python3
"""Bake the GNM Head (OpenXR variant) into Gamut's engine-native head model.

GNM (Generative aNthropometric Model, https://github.com/google/GNM) is Google's
parametric 3D head and body model, learned from consented 3D scans. Code and
weights are Apache-2.0 (third_party/gnm/NOTICE). This tool is the only place
that reads GNM data; the engine consumes the baked
`engine/anatomy/data/gnm_head.bin` and never runs GNM code or depends on its
file layout at run time (ADR-1138).

The OpenXR variant is used because its 68 expression shapes are named FACS
action units (the same set as MHR's, so MIMIC's ARKit recipes apply) instead of
the 383 unnamed localized components of the research variant.

Modifications relative to GNM v4.0 `gnm_openxr_head.npz`:
  * vertices split at UV seams (GNM stores UVs per triangle corner);
  * triangles grouped by mesh component (skin, eyes, teeth and gums, tongue);
  * identity shapes quantised to 8 bits per (component, axis) scale;
  * expression shapes stored sparse (vertices moving more than 2 um) as 16-bit deltas;
  * the all-zero pose-corrective regressor and the vertex groups are dropped;
  * joints renamed to Gamut's layout names (Neck, Head, Eye.L, Eye.R).

Format 2 (ADR-2630) also reads GNM's full `HEAD` variant (`gnm_head.npz`, same topology) and
the semantic-sampler decoders from a GNM source checkout, and adds:
  * the 127 identity components the OpenXR variant leaves out (head_113..169, teeth_010..079),
    which are bit-identical continuations of the same PCA (head_000..112, eyes_* and
    teeth_000..009 are equal in both files), so GNM Prediction, the fitter and the semantic
    sampler's 253-coefficient identities evaluate exactly; identity shapes are stored sparse
    when they move fewer than 60 % of the vertices (teeth and eyes);
  * GNM's mirror_indices and a baked 253 x 253 identity mirror operator (least squares);
  * GNM's head_sparse_68 landmarks (barycentric on source vertices);
  * GNM's 46 vertex groups as bit sets (regions, lips, lids, sclera, cornea, sockets);
  * the PCA-expression <-> FACS conversion: GNM's own regularised least squares
    (openxr_to_pca_converter, lambda 1e-4) for FACS -> PCA, and the Gram matrices over the same
    masked vertices for a bounded FACS solve of PCA expressions (GNM's learned LiteRT mapper is
    not used: it would add a TFLite runtime);
  * the semantic sampler's two CVAE decoders (identity: gender x ethnicity; expression: 20 labels).

Usage:
  bake_gnm_head.py --weights gnm_openxr_head.npz --head-weights gnm_head.npz --gnm-source <GNM checkout>
                   [--out engine/anatomy/data/gnm_head.bin]
                   [--reference tests/data/anatomy/gnm_head_reference.bin]
                   [--full-reference tests/data/anatomy/gnm_head_full_reference.bin]
Download the weights from https://huggingface.co/google/gnm-v4 (v4_0/). The file is
checked against a pinned SHA-256. `--reference` needs the `gnm` Python package
(`pip install -e <GNM checkout>`) and writes GNM's own outputs for a few parameter
sets, which gamut_anatomy_tests compare the C++ evaluator against. Output is
byte-for-byte deterministic.
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import struct
import sys

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
GNM_VERSION = "4.0"
PINNED_SHA256 = "92b12b276fa9612c529ff58ff68847691ba31ec3551f498f8f7e32a5dc544229"  # v4_0/gnm_openxr_head.npz
PINNED_HEAD_SHA256 = "89bfb586614cf9baf7afbbe552877d6e96ea9d1877117fb8d01ebca0b0a2fc44"  # v4_0/gnm_head.npz
GNM_SOURCE_COMMIT = "aa3c115"  # semantic_sampler/*.npz and landmarks/head_sparse_68.txt read from here
FORMAT_MAGIC = b"GGNM"
FORMAT_VERSION = 2
DENSE_FRACTION = 0.6  # identity shapes moving more vertices than this are stored dense
PCA_LAMBDA = 1e-4  # GNM openxr_to_pca_converter default
FULL_REFERENCE_MAGIC = b"GGNF"
SPARSE_THRESHOLD = 2e-6  # metres: expression deltas below this are dropped
JOINT_NAMES = {"neck": "Neck", "head": "Head", "left_eye": "Eye.L", "right_eye": "Eye.R"}
COMPONENTS = ("skin", "left_eye", "right_eye", "upper_teeth_and_gums", "lower_teeth_and_gums", "tongue")
REFERENCE_MAGIC = b"GGNR"
REFERENCE_STRIDE = 7  # every 7th source vertex is stored in the reference


def sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class Writer:
    def __init__(self) -> None:
        self.parts: list[bytes] = []

    def u32(self, v: int) -> None:
        self.parts.append(struct.pack("<I", int(v)))

    def i32(self, v: int) -> None:
        self.parts.append(struct.pack("<i", int(v)))

    def f32(self, v: float) -> None:
        self.parts.append(struct.pack("<f", float(v)))

    def name(self, s: str) -> None:
        b = s.encode("ascii")
        assert len(b) < 256
        self.parts.append(struct.pack("<B", len(b)) + b)

    def array(self, a: np.ndarray, dtype: str) -> None:
        self.parts.append(np.ascontiguousarray(a, dtype=np.dtype(dtype).newbyteorder("<")).tobytes())

    def bytes(self) -> bytes:
        return b"".join(self.parts)


def split_seams(triangles: np.ndarray, triangle_uvs: np.ndarray):
    """One render vertex per distinct (source vertex, uv) pair, in first-use order."""
    key_to_render: dict[tuple[int, int, int], int] = {}
    render_src: list[int] = []
    render_uv: list[tuple[float, float]] = []
    out = np.empty_like(triangles, dtype=np.uint32)
    q = np.round(triangle_uvs.astype(np.float64) * (1 << 20)).astype(np.int64)
    for t in range(triangles.shape[0]):
        for c in range(3):
            v = int(triangles[t, c])
            key = (v, int(q[t, c, 0]), int(q[t, c, 1]))
            r = key_to_render.get(key)
            if r is None:
                r = len(render_src)
                key_to_render[key] = r
                render_src.append(v)
                render_uv.append((float(triangle_uvs[t, c, 0]), float(triangle_uvs[t, c, 1])))
            out[t, c] = r
    return out, np.asarray(render_src, np.uint32), np.asarray(render_uv, np.float32)


def bake(weights: pathlib.Path, head_weights: pathlib.Path, gnm_source: pathlib.Path) -> tuple[bytes, dict]:
    d = np.load(weights)
    full = np.load(head_weights)
    assert str(full["version"]) == GNM_VERSION and str(full["variant"]) == "head", "unexpected GNM HEAD file"
    for k in ("template_vertex_positions", "triangles", "skinning_weights", "template_joint_positions",
              "joint_regressor", "mirror_indices", "vertex_groups"):
        assert np.array_equal(d[k], full[k]), f"HEAD and OPENXR_HEAD differ in {k}"
    assert float(np.abs(full["pose_correctives_regressor"]).max()) == 0.0
    id_order, _ = identity_order(d, full)
    assert str(d["version"]) == GNM_VERSION and str(d["variant"]) == "openxr_head", "unexpected GNM file"
    assert float(np.abs(d["pose_correctives_regressor"]).max()) == 0.0, "pose correctives are not baked"
    tv = d["template_vertex_positions"].astype(np.float32)
    nsrc = tv.shape[0]
    tris = d["triangles"].astype(np.int64)
    tuv = d["triangle_uvs"].astype(np.float32)

    # Component of each triangle: the component every corner belongs to.
    groups = list(d["vertex_group_names"])
    comp_of_vertex = np.full(nsrc, -1, np.int64)
    for ci, name in enumerate(COMPONENTS):
        mask = d["vertex_groups"][groups.index(name)] > 0.5
        assert np.all(comp_of_vertex[mask] == -1), "overlapping components"
        comp_of_vertex[mask] = ci
    assert np.all(comp_of_vertex >= 0), "vertex outside every component"
    tri_comp = comp_of_vertex[tris[:, 0]]
    assert np.all(comp_of_vertex[tris] == tri_comp[:, None]), "triangle spans components"
    order = np.argsort(tri_comp, kind="stable")
    tris, tuv, tri_comp = tris[order], tuv[order], tri_comp[order]
    # glTF/Gamut: v = 0 at the top of the image; GNM UVs have v = 0 at the bottom.
    tuv = tuv.copy()
    tuv[..., 1] = 1.0 - tuv[..., 1]
    render_tris, render_src, render_uv = split_seams(tris, tuv)

    # Winding: Gamut wants counter-clockwise from outside. Check on the skin at the face front.
    skin = tri_comp == 0
    a, b, c = tv[tris[skin, 0]], tv[tris[skin, 1]], tv[tris[skin, 2]]
    n = np.cross(b - a, c - a)
    centre = tv[comp_of_vertex == 0].mean(0)
    outward = float(np.sum(np.einsum("ij,ij->i", n, (a + b + c) / 3 - centre)))
    flipped = outward < 0
    if flipped:
        render_tris = render_tris[:, [0, 2, 1]]

    w = Writer()
    w.parts.append(FORMAT_MAGIC)
    nid = len(id_order)
    nex = d["expression_basis"].shape[0]
    nj = d["template_joint_positions"].shape[0]
    for v in (FORMAT_VERSION, nsrc, render_src.size, render_tris.shape[0], nid, nex, nj, len(COMPONENTS)):
        w.u32(v)
    w.array(tv, "f4")
    w.array(render_src, "u4")
    w.array(render_uv, "f4")
    w.array(render_tris, "u4")
    for ci, name in enumerate(COMPONENTS):
        idx = np.nonzero(tri_comp == ci)[0]
        w.name(name)
        w.u32(int(idx[0]))
        w.u32(int(idx.size))
    for j in range(nj):
        w.name(JOINT_NAMES[str(d["joint_names"][j])])
        w.i32(int(d["joint_parent_indices"][j]))
    w.array(d["template_joint_positions"], "f4")
    w.array(full["joint_identity_basis"][id_order], "f4")  # [nid][nj][3], Gamut order
    sw = d["skinning_weights"].astype(np.float32)  # [nj][nsrc]
    w.array(sw.T, "f4")  # [nsrc][nj]

    # Identity (format 2): the OpenXR variant's 126 components first, in its order, then the HEAD
    # variant's other 127; int8 with one scale per (component, axis), sparse (u16 indices) when
    # the shape moves fewer than DENSE_FRACTION of the vertices.
    assert nsrc < 65536
    basis = full["vertex_identity_basis"].astype(np.float64)
    worst = 0.0
    sparse_count = 0
    for hi in id_order:
        w.name(str(full["identity_names"][hi]))
        w.u32(int(hi))  # index in GNM's HEAD variant
        b = basis[hi]
        scale = np.maximum(np.abs(b).max(axis=0), 1e-12) / 127.0
        q = np.clip(np.round(b / scale), -127, 127).astype(np.int8)
        worst = max(worst, float(np.abs(q * scale - b).max()))
        support = np.nonzero(np.any(q != 0, axis=1))[0]
        w.array(scale, "f4")
        if support.size >= DENSE_FRACTION * nsrc:
            w.u32(nsrc)
            w.array(q, "i1")
        else:
            sparse_count += 1
            w.u32(support.size)
            w.array(support, "u2")
            w.array(q[support], "i1")

    # Expressions: sparse int16 with one scale per shape.
    ebasis = d["expression_basis"].astype(np.float64)
    kept = 0
    for e in range(nex):
        w.name(str(d["expression_names"][e]))
        idx = np.nonzero(np.linalg.norm(ebasis[e], axis=1) > SPARSE_THRESHOLD)[0].astype(np.uint32)
        delta = ebasis[e][idx]
        scale = max(float(np.abs(delta).max()) if idx.size else 0.0, 1e-12) / 32767.0
        w.f32(scale)
        w.u32(idx.size)
        w.array(idx, "u4")
        w.array(np.clip(np.round(delta / scale), -32767, 32767).astype(np.int16), "i2")
        kept += idx.size
    nsec = extra_sections(w, d, full, id_order, gnm_source)
    stats = {
        "sections": nsec,
        "sparse_identity_shapes": sparse_count,
        "source_vertices": nsrc,
        "render_vertices": int(render_src.size),
        "triangles": int(render_tris.shape[0]),
        "identity": nid,
        "expressions": nex,
        "identity_quantisation_max_m": worst,
        "expression_entries": kept,
        "winding_flipped": flipped,
    }
    return w.bytes(), stats


def identity_order(d, full):
    """Gamut's identity order: the OpenXR variant's components (head_000..112, eyes_000..002,
    teeth_000..009, checked bit-identical in the HEAD variant), then the HEAD variant's others
    (head_113..169, teeth_010..079) in HEAD order."""
    hn = [str(x) for x in full["identity_names"]]
    on = [str(x) for x in d["identity_names"]]
    order = []
    for i, n in enumerate(on):
        h = hn.index(n)
        assert np.array_equal(d["vertex_identity_basis"][i], full["vertex_identity_basis"][h]), n
        assert np.array_equal(d["joint_identity_basis"][i], full["joint_identity_basis"][h]), n
        order.append(h)
    order += [h for h in range(len(hn)) if h not in order]
    return np.asarray(order, np.int64), {n: i for i, n in enumerate(hn)}


def mirror_field(field, mirror):
    """A displacement field (..., V, 3) seen in the mirror x -> -x (GNM's mirror_indices)."""
    m = field[..., mirror, :].copy()
    m[..., 0] *= -1.0
    return m


def expression_mask(full):
    """GNM's get_masked_expression_basis default groups for the HEAD variant."""
    names = [str(x) for x in full["vertex_group_names"]]
    vg = full["vertex_groups"] > 0.5
    m = vg[names.index("skin")] | vg[names.index("lower_teeth_and_gums")] | vg[names.index("tongue")]
    return m & ~vg[names.index("upper_teeth_and_gums")]


def section(w: Writer, tag: str, body: Writer) -> None:
    payload = body.bytes()
    w.name(tag)
    w.u32(len(payload))
    w.parts.append(payload)


def decoder(body: Writer, path: pathlib.Path) -> None:
    z = np.load(path)
    acts = [a.decode() if isinstance(a, bytes) else str(a) for a in z["activations"]]
    body.u32(int(z["latent_dim"]))
    body.u32(int(z["condition_dim"]))
    body.u32(len(acts))
    for i, a in enumerate(acts):
        k, b = z[f"kernel_{i}"].astype(np.float32), z[f"bias_{i}"].astype(np.float32)
        assert a in ("relu", "linear")
        body.u32(k.shape[0])
        body.u32(k.shape[1])
        body.u32(1 if a == "relu" else 0)
        body.array(k, "f4")  # [in][out], row-major as stored
        body.array(b, "f4")


def extra_sections(w: Writer, d, full, order, gnm_source: pathlib.Path) -> int:
    nsrc = d["template_vertex_positions"].shape[0]
    mirror = full["mirror_indices"].astype(np.int64)
    assert np.array_equal(mirror[mirror], np.arange(nsrc)), "mirror_indices is not an involution"
    sections = 0

    # mirror: GNM's vertex mirror, and the identity mirror operator M (Gamut order): the
    # coefficients c' = M c whose shape is the least-squares best match of the mirrored shape of c.
    B = full["vertex_identity_basis"][order].reshape(len(order), -1).T.astype(np.float64)
    MB = mirror_field(full["vertex_identity_basis"][order], mirror).reshape(len(order), -1).T
    M = np.linalg.lstsq(B, MB, rcond=None)[0]
    body = Writer()
    body.array(mirror, "u4")
    body.u32(len(order))
    body.array(M, "f4")  # M[i][j]: coefficient i of the mirror of unit component j
    section(w, "mirror", body)
    sections += 1

    # landmarks: head_sparse_68 (three source vertices and barycentric weights each).
    lm = np.loadtxt(gnm_source / "gnm/shape/data/landmarks/head_sparse_68.txt")
    body = Writer()
    body.u32(lm.shape[0])
    body.array(lm[:, ::2].astype(np.uint32), "u4")
    body.array(lm[:, 1::2].astype(np.float32), "f4")
    section(w, "landmarks", body)
    sections += 1

    # groups: GNM's vertex groups as bit sets (little-endian bit order).
    body = Writer()
    names = [str(x) for x in full["vertex_group_names"]]
    body.u32(len(names))
    for gi, n in enumerate(names):
        body.name(n)
        body.array(np.packbits(full["vertex_groups"][gi] > 0.5, bitorder="little"), "u1")
    section(w, "groups", body)
    sections += 1

    # pca_expression: GNM HEAD's 383 PCA expressions <-> the 68 FACS shapes.
    mask = expression_mask(full)
    P = full["expression_basis"][:, mask].reshape(full["expression_basis"].shape[0], -1).T.astype(np.float64)
    O = d["expression_basis"][:, mask].reshape(d["expression_basis"].shape[0], -1).T.astype(np.float64)
    o2p = np.linalg.inv(P.T @ P + PCA_LAMBDA * np.eye(P.shape[1])) @ P.T @ O  # [383][68]
    body = Writer()
    body.u32(P.shape[1])
    body.u32(O.shape[1])
    for n in full["expression_names"]:
        body.name(str(n))
    body.array(O.T @ O, "f4")  # Gram [68][68]
    body.array(O.T @ P, "f4")  # [68][383]
    body.array(o2p, "f4")      # [383][68]
    body.array(P.T @ P, "f4")  # [383][383], for the conversion residual
    body.u32(int(mask.sum()))
    section(w, "pca_expression", body)
    sections += 1

    for tag, f in (("sampler.identity", "identity_decoder_model.npz"), ("sampler.expression", "expression_decoder_model.npz")):
        body = Writer()
        decoder(body, gnm_source / "gnm/shape/data/semantic_sampler" / f)
        section(w, tag, body)
        sections += 1
    w.u32(0xFFFFFFFF)  # end of sections
    return sections


def full_reference(weights: pathlib.Path, head_weights: pathlib.Path) -> bytes:
    """GNM's own outputs the format-2 data is checked against: HEAD-variant forward passes
    (253-coefficient identities, HEAD order), the semantic decoders for fixed latents, GNM's
    OpenXR -> PCA converter and the head_sparse_68 landmarks."""
    from gnm.shape import gnm_numpy, gnm_landmarks, semantic_sampler  # noqa: PLC0415
    from gnm.shape.conversion.openxr.openxr_to_pca import openxr_to_pca_converter  # noqa: PLC0415

    head = gnm_numpy.GNM.from_custom_file(str(head_weights))
    oxr = gnm_numpy.GNM.from_custom_file(str(weights))
    rng = np.random.default_rng(2630)
    w = Writer()
    w.parts.append(FULL_REFERENCE_MAGIC)
    nid, nj = head.identity_dim, head.num_joints
    lm = gnm_landmarks.load_landmarks(gnm_landmarks.GNMLandmarksType.HEAD_SPARSE_68)
    cases = [(rng.normal(0, 1, nid), np.zeros((nj, 3))), (rng.normal(0, 2, nid), rng.normal(0, 0.2, (nj, 3)))]
    w.u32(len(cases))
    w.u32(nid)
    w.u32(REFERENCE_STRIDE)
    for identity, rot in cases:
        v = np.asarray(head(identity=identity.astype(np.float32), rotations=rot.astype(np.float32)))
        marks = np.einsum("lk,lkc->lc", lm.weights, v[lm.indices])
        w.array(identity, "f4")
        w.array(rot, "f4")
        w.array(v[::REFERENCE_STRIDE], "f4")
        w.array(marks, "f4")
    ids = semantic_sampler.IdentitySampler()
    exs = semantic_sampler.ExpressionSampler()
    z = rng.normal(size=(3, 64)).astype(np.float32)
    idc = np.zeros((3, 6), np.float32)
    idc[0, [0, 2]] = 1
    idc[1, [1, 5]] = 1
    idc[2, :] = [0.3, 0.7, 0.25, 0.25, 0.25, 0.25]
    exc = np.zeros((3, 20), np.float32)
    exc[0, 5] = 1
    exc[1, 0] = 1
    exc[2, [5, 6]] = 0.5
    w.u32(3)
    w.array(z, "f4")
    w.array(idc, "f4")
    w.array(ids._decoder.predict([z, idc]), "f4")
    w.array(exc, "f4")
    w.array(exs._decoder.predict([z, exc]), "f4")
    conv = openxr_to_pca_converter.OpenXRToPCAConverter(head, oxr)
    facs = rng.uniform(0, 1, (2, oxr.expression_dim)).astype(np.float32)
    w.u32(2)
    w.array(facs, "f4")
    w.array(conv(facs), "f4")
    return w.bytes()


def reference(weights: pathlib.Path) -> bytes:
    from gnm.shape import gnm_numpy  # noqa: PLC0415  (optional dependency)

    model = gnm_numpy.GNM.from_custom_file(str(weights))
    rng = np.random.default_rng(1138)
    cases = []
    nid, nex, nj = model.identity_dim, model.expression_dim, model.num_joints
    cases.append((np.zeros(nid), np.zeros(nex), np.zeros((nj, 3)), np.zeros(3)))
    cases.append((rng.normal(0, 1, nid), np.zeros(nex), np.zeros((nj, 3)), np.zeros(3)))
    cases.append((rng.normal(0, 1.5, nid), rng.uniform(0, 1, nex), np.zeros((nj, 3)), np.zeros(3)))
    rot = rng.normal(0, 0.25, (nj, 3))
    cases.append((rng.normal(0, 1, nid), rng.uniform(0, 0.6, nex), rot, np.array([0.01, -0.02, 0.03])))
    w = Writer()
    w.parts.append(REFERENCE_MAGIC)
    w.u32(len(cases))
    w.u32(nid)
    w.u32(nex)
    w.u32(nj)
    w.u32(REFERENCE_STRIDE)
    for identity, expression, rotations, translation in cases:
        verts = np.asarray(model(identity=identity.astype(np.float32), expression=expression.astype(np.float32),
                                 rotations=rotations.astype(np.float32), translation=translation.astype(np.float32)))
        w.array(identity, "f4")
        w.array(expression, "f4")
        w.array(rotations, "f4")
        w.array(translation, "f4")
        w.array(verts[::REFERENCE_STRIDE], "f4")
    return w.bytes()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--weights", type=pathlib.Path, required=True, help="gnm_openxr_head.npz (GNM v4.0)")
    ap.add_argument("--head-weights", type=pathlib.Path, required=True, help="gnm_head.npz (GNM v4.0 HEAD variant)")
    ap.add_argument("--gnm-source", type=pathlib.Path, required=True, help="GNM source checkout (semantic sampler, landmarks)")
    ap.add_argument("--full-reference", type=pathlib.Path, help="also write the format-2 reference (HEAD variant, sampler, conversion)")
    ap.add_argument("--out", type=pathlib.Path, default=ROOT / "engine/anatomy/data/gnm_head.bin")
    ap.add_argument("--reference", type=pathlib.Path, help="also write GNM's own outputs for the C++ tests")
    ap.add_argument("--no-verify", action="store_true", help="skip the pinned SHA-256 check")
    args = ap.parse_args()
    if not args.no_verify:
        got = sha256(args.weights)
        if got != PINNED_SHA256:
            print(f"error: {args.weights} has SHA-256 {got}, expected {PINNED_SHA256}", file=sys.stderr)
            return 1
        got = sha256(args.head_weights)
        if got != PINNED_HEAD_SHA256:
            print(f"error: {args.head_weights} has SHA-256 {got}, expected {PINNED_HEAD_SHA256}", file=sys.stderr)
            return 1
    data, stats = bake(args.weights, args.head_weights, args.gnm_source)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    print(f"wrote {args.out} ({len(data):,} bytes)")
    for k, v in stats.items():
        print(f"  {k}: {v}")
    if args.reference:
        ref = reference(args.weights)
        args.reference.parent.mkdir(parents=True, exist_ok=True)
        args.reference.write_bytes(ref)
        print(f"wrote {args.reference} ({len(ref):,} bytes)")
    if args.full_reference:
        ref = full_reference(args.weights, args.head_weights)
        args.full_reference.parent.mkdir(parents=True, exist_ok=True)
        args.full_reference.write_bytes(ref)
        print(f"wrote {args.full_reference} ({len(ref):,} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
