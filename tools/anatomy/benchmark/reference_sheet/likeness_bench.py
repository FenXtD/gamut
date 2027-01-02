#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""MIMIC reference-sheet likeness benchmark (ADR-2631, docs/MIMIC_ASSESSMENT.md).

The reference sheet (reference_sheet.jpg, an illustrative "average Asian female" character sheet,
not calibrated multi-view ground truth) is cut into fixed crops: the front portrait, the profile,
ten expression tiles and four full-body views. A MIMIC design is rendered with mimic_look and
scored by measures that do not share one model's bias:

  identity   ArcFace (insightface buffalo_l) cosine similarity between the render and each crop.
             Tiles of the same sheet score 0.55 .. 0.77 against each other, the profile 0.41 .. 0.45;
             unrelated faces score near 0. Train crops (front, neutral) drive `optimise`; the other
             tiles are held out, so a gain there is likeness, not an adversarial fit to two images.
  ratios     MediaPipe Face Mesh proportions in units of the inter-pupil distance (face width and
             height, eye width and opening, nose and mouth width, lip height, ...), render vs front.
             Landmark RMS alone saturates: MediaPipe's face prior puts a generic mesh on both images
             (a render with an obviously different face scored 1.8 % of eye spacing).

    python3 likeness_bench.py crops OUT_DIR
    python3 likeness_bench.py score DESIGN.gbody [--look /path/mimic_look] [--sheet out.png]
    python3 likeness_bench.py optimise START.gbody BEST.gbody [--gens 60] [--gnm 30]

Needs: numpy, opencv-python, pillow, insightface, onnxruntime, mediapipe (and libEGL), cma, and a
mimic_look binary (tools/anatomy/review/mimic_look.cpp). MediaPipe's face_landmarker.task is passed
with --model (default /tmp/face_landmarker.task).
"""
import argparse
import os
import subprocess
import sys
import tempfile
import warnings

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
SHEET = os.path.join(HERE, "reference_sheet.jpg")
# Crop boxes as fractions of the sheet (x0, y0, x1, y1); measured on the 1313 x 876 layout.
W0, H0 = 1313.0, 876.0
CROPS = {
    "face": (765, 15, 1045, 395), "profile": (1050, 15, 1300, 395),
    "neutral": (770, 418, 870, 552), "smile": (877, 418, 978, 552), "frown": (985, 418, 1085, 552),
    "surprised": (1092, 418, 1192, 552), "angry": (1200, 418, 1300, 552),
    "sad": (770, 573, 870, 705), "blink": (877, 573, 978, 705), "wink": (985, 573, 1085, 705),
    "laugh": (1092, 573, 1192, 705), "pout": (1200, 573, 1300, 705),
    "body_front": (10, 60, 235, 800), "body_side": (245, 60, 400, 800),
    "body_back": (400, 60, 600, 800), "body_three": (600, 60, 760, 800),
}
TRAIN = ("face", "neutral")
HELD_OUT = ("sad", "blink", "pout", "smile", "profile")
FACE_SHAPES = ("nose_width nose_length nose_projection nose_bridge cheekbones cheek_fullness jaw_width chin_projection "
               "chin_height chin_width upper_lip lower_lip mouth_width brow_ridge forehead eye_spacing eye_height eye_depth "
               "eye_tilt eye_size eye_open nose_size lower_face jaw_taper eye_scale ear_size ear_protrusion lid_fold "
               "nostril_flare nose_tip nose_hump mouth_corners mouth_height philtrum cheek_hollow chin_cleft temples "
               "double_chin face_age lid_crease").split()
RENDER = ["hair=ponytail", "hair_rgb=0.02,0.018,0.016", "light=portrait", "w=360", "h=480", "dist=0.62",
          "size=512", "ss=1", "tone=0.1"]


def crops(out):
    from PIL import Image
    os.makedirs(out, exist_ok=True)
    im = Image.open(SHEET).convert("RGB")
    sx, sy = im.width / W0, im.height / H0
    for name, (x0, y0, x1, y1) in CROPS.items():
        c = im.crop((int(x0 * sx), int(y0 * sy), int(x1 * sx), int(y1 * sy)))
        if c.width < 200 and not name.startswith("body_"):  # expression tiles: upsample so the detectors find the face
            c = c.resize((c.width * 3, c.height * 3), Image.LANCZOS)
        c.save(os.path.join(out, name + ".png"))
    return out


_app = None


def embed(img):
    global _app
    import cv2
    if _app is None:
        import contextlib, io
        warnings.filterwarnings("ignore")
        from insightface.app import FaceAnalysis
        with contextlib.redirect_stdout(io.StringIO()):
            _app = FaceAnalysis(name="buffalo_l", providers=["CPUExecutionProvider"], allowed_modules=["detection", "recognition"])
            _app.prepare(ctx_id=-1, det_size=(640, 640))
    f = _app.get(img)
    if not f:
        f = _app.get(cv2.copyMakeBorder(img, 160, 160, 160, 160, cv2.BORDER_CONSTANT, value=(60, 60, 60)))
    return f[0].normed_embedding if f else None


class Bench:
    def __init__(self, look, crop_dir=None):
        import cv2
        self.look = look
        self.dir = crop_dir or crops(os.path.join(tempfile.gettempdir(), "mimic_sheet_crops"))
        self.ref = {n: embed(cv2.imread(os.path.join(self.dir, n + ".png"))) for n in TRAIN + HELD_OUT}

    def render(self, text, args=(), out=None):
        import cv2
        fd, gp = tempfile.mkstemp(suffix=".gbody")
        os.write(fd, text.encode())
        os.close(fd)
        o = out or gp[:-6] + ".ppm"
        a = {x.split("=")[0]: x for x in RENDER}
        for x in args:
            a[x.split("=")[0]] = x
        r = subprocess.run([self.look, o, "gbody=" + gp] + list(a.values()), capture_output=True, text=True)
        os.unlink(gp)
        img = cv2.imread(o) if r.returncode == 0 else None
        if out is None and os.path.exists(o):
            os.unlink(o)
        return img

    def identity(self, img, names):
        e = None if img is None else embed(img)
        return {n: (float(np.dot(e, self.ref[n])) if e is not None and self.ref[n] is not None else -1.0) for n in names}


def ratios(path, model):
    os.environ.setdefault("GLOG_minloglevel", "2")
    import mediapipe as mp
    from mediapipe.tasks import python as mpt
    from mediapipe.tasks.python import vision
    det = vision.FaceLandmarker.create_from_options(vision.FaceLandmarkerOptions(
        base_options=mpt.BaseOptions(model_asset_path=model), num_faces=1))
    im = mp.Image.create_from_file(path)
    r = det.detect(im)
    if not r.face_landmarks:
        return None
    P = np.array([[q.x * im.width, q.y * im.height] for q in r.face_landmarks[0]])
    d = lambda a, b: float(np.linalg.norm(P[a] - P[b]))
    ipd = d(468, 473)
    return {"face_w": d(234, 454) / ipd, "face_h": d(10, 152) / ipd, "jaw_w": d(172, 397) / ipd,
            "eye_w": (d(33, 133) + d(362, 263)) / 2 / ipd, "eye_open": (d(159, 145) + d(386, 374)) / 2 / ipd,
            "inner_canthi": d(133, 362) / ipd, "nose_w": d(64, 294) / ipd, "mouth_w": d(61, 291) / ipd,
            "lip_h": d(0, 17) / ipd, "nose_mouth": d(2, 0) / ipd, "mouth_chin": d(17, 152) / ipd,
            "brow_eye": (d(105, 159) + d(334, 386)) / 2 / ipd}


def cmd_score(a):
    import cv2
    b = Bench(a.look)
    text = open(a.design).read()
    out = os.path.join(tempfile.gettempdir(), "likeness_front.png")
    img = b.render(text)
    cv2.imwrite(out, img)
    ids = b.identity(img, TRAIN + tuple(n for n in HELD_OUT if n != "profile"))
    side = b.render(text, ["yaw=90"])
    ids.update(b.identity(side, ("profile",)))
    print("identity (ArcFace cosine; same-sheet tiles score 0.55-0.77):")
    for n, v in ids.items():
        print(f"  {n:10s} {v:6.3f}  {'train' if n in TRAIN else 'held out'}")
    r0, r1 = ratios(os.path.join(b.dir, "face.png"), a.model), ratios(out, a.model)
    if r0 and r1:
        print("proportions (units of inter-pupil distance): reference / render / error %")
        for k in r0:
            print(f"  {k:12s} {r0[k]:6.3f} {r1[k]:6.3f} {100 * (r1[k] - r0[k]) / r0[k]:+6.1f}")
    if a.sheet:
        from PIL import Image
        ref = Image.open(os.path.join(b.dir, "face.png")).resize((360, 480))
        c = Image.new("RGB", (720, 480))
        c.paste(ref, (0, 0))
        c.paste(Image.open(out), (360, 0))
        c.save(a.sheet)


def design_keys(gnm):
    return ([("face." + f, 1.0) for f in FACE_SHAPES] + [("identity.head%02d" % i, 2.5) for i in range(20)] +
            [("gnm.head_%03d" % i, 3.0) for i in range(gnm)])


_bench = None


def _objective(args):
    x, text_base, keys, look, crop_dir = args
    global _bench
    if _bench is None:
        _bench = Bench(look, crop_dir)
    text = text_base + "".join("%s %.5f\n" % (k, float(np.clip(v, -1, 1)) * s) for (k, s), v in zip(keys, x))
    s = _bench.identity(_bench.render(text), TRAIN)
    return -float(np.mean(list(s.values()))) + 0.02 * float(np.mean(np.asarray(x) ** 2))


def cmd_optimise(a):
    import cma
    import multiprocessing as mpc
    keys = design_keys(a.gnm)
    names = {k for k, _ in keys}
    lines = [l for l in open(a.start).read().splitlines() if l.strip() and not l.startswith("#")]
    vals = {}
    for l in lines:
        p = l.split()
        if len(p) == 2 and p[0] in names:
            vals[p[0]] = float(p[1])
    base = "\n".join(l for l in lines if l.split()[0] not in names) + "\n"
    crop_dir = crops(os.path.join(tempfile.gettempdir(), "mimic_sheet_crops"))
    x0 = [float(np.clip(vals.get(k, 0.0) / s, -1, 1)) for k, s in keys]
    es = cma.CMAEvolutionStrategy(x0, a.sigma, {"bounds": [-1, 1], "popsize": a.pop, "seed": a.seed, "verbose": -9})
    best = 1e9
    with mpc.Pool(a.jobs) as pool:
        for g in range(a.gens):
            X = es.ask()
            F = pool.map(_objective, [(x, base, keys, a.look, crop_dir) for x in X])
            es.tell(X, F)
            i = int(np.argmin(F))
            if F[i] < best:
                best = F[i]
                with open(a.out, "w") as f:
                    f.write(base + "".join("%s %.5f\n" % (k, float(np.clip(v, -1, 1)) * s) for (k, s), v in zip(keys, X[i])))
            print(f"gen {g} best {-best:.3f} gen best {-F[i]:.3f} median {-float(np.median(F)):.3f}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("crops")
    c.add_argument("out")
    s = sub.add_parser("score")
    s.add_argument("design")
    s.add_argument("--sheet")
    o = sub.add_parser("optimise")
    o.add_argument("start")
    o.add_argument("out")
    o.add_argument("--gens", type=int, default=60)
    o.add_argument("--gnm", type=int, default=30)
    o.add_argument("--pop", type=int, default=12)
    o.add_argument("--sigma", type=float, default=0.2)
    o.add_argument("--seed", type=int, default=7)
    o.add_argument("--jobs", type=int, default=2)
    for p in (s, o):
        p.add_argument("--look", default="/tmp/mimic_look")
        p.add_argument("--model", default="/tmp/face_landmarker.task")
    a = ap.parse_args()
    if a.cmd == "crops":
        print(crops(a.out))
    elif a.cmd == "score":
        cmd_score(a)
    else:
        cmd_optimise(a)


if __name__ == "__main__":
    main()
