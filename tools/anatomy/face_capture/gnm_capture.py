#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""GNM face capture sidecar (ADR-2632): runs Google GNM's own prediction models on a video (or a
webcam) outside Gamut and writes a Gamut GNM capture track, one JSON object per line.

Gamut never loads TensorFlow, LiteRT or GNM's Python stack: this tool runs in its own process
(optionally streaming lines to stdout while it reads a camera), and Gamut reads the lines
(gamut::anatomy::gnm::parse_capture_track / CaptureLineReader). GNM's models and code are Apache-2.0
(https://github.com/google/GNM, https://huggingface.co/google/gmr-v4, google/glr-v4).

Track format "gamut.gnm_capture" version 1:
  line 1: {"format": "gamut.gnm_capture", "version": 1, "source": "gmr", "model": ..., "fps": f,
           "width": w, "height": h, "identity_order": "gnm_head", "expression_space": "pca"}
  then one line per input frame, in order:
    {"frame": i, "t": seconds, "tracked": false}
    {"frame": i, "t": seconds, "tracked": true, "box": [x0, y0, x1, y1],
     "identity": [253 floats, GNM HEAD order], "expression": [383 floats, GNM HEAD PCA],
     "rotations": [[ax, ay, az] x 4 joints, axis-angle, GNM joint order], "translation": [x, y, z]}
  "box" is the tracker's face box in pixels (x0, y0, x1, y1). GMR reports no per-frame
  confidence, so none is written; a frame the landmark tracker lost is written untracked.

Usage:
  pip install google-gnm ai-edge-litert opencv-python-headless mediapy   # outside Gamut
  python3 tools/anatomy/face_capture/gnm_capture.py --input clip.mp4 --out clip.gnmcap \
      --gmr-dir <dir with model.tflite + metadata.json> --landmarks-dir <glr dir>
  python3 tools/anatomy/face_capture/gnm_capture.py --camera 0 --out -     # stream to stdout
"""

from __future__ import annotations

import argparse
import json
import sys
import time

import numpy as np

FORMAT = "gamut.gnm_capture"
VERSION = 1


def _models(args):
    from gnm.prediction.predictors import gmr, landmarks  # noqa: PLC0415 (optional dependency)
    from gnm.prediction.predictors.detectors import sliding_window_detector  # noqa: PLC0415
    from gnm.prediction.predictors.trackers import landmark_tracker  # noqa: PLC0415

    lm = landmarks.LandmarkModel.from_custom_dir(args.landmarks_dir)
    model = gmr.GMRModel.from_custom_dir(args.gmr_dir, signature="inference_with_camera_to_image")
    detector = sliding_window_detector.SlidingWindowDetector(model=lm)
    tracker = landmark_tracker.LandmarkTracker(model=lm, detector=detector, verbose=False)
    return model, tracker


def _frames(args):
    import cv2  # noqa: PLC0415

    cap = cv2.VideoCapture(args.camera if args.camera is not None else args.input)
    if not cap.isOpened():
        raise SystemExit(f"cannot open {'camera ' + str(args.camera) if args.camera is not None else args.input}")
    fps = cap.get(cv2.CAP_PROP_FPS) or args.fps
    frames = []
    while args.max_frames is None or len(frames) < args.max_frames:
        ok, bgr = cap.read()
        if not ok:
            break
        frames.append(cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB))
    return np.asarray(frames, np.uint8), float(fps)


def _round(a, digits=5):
    return [round(float(x), digits) for x in np.asarray(a).reshape(-1)]


def run(args) -> int:
    from gnm.prediction.predictors.core import camera  # noqa: PLC0415

    model, tracker = _models(args)
    frames, fps = _frames(args)
    if len(frames) == 0:
        raise SystemExit("no frames read")
    n, h, w = frames.shape[:3]
    out = sys.stdout if args.out == "-" else open(args.out, "w", encoding="utf-8")  # noqa: SIM115
    header = {"format": FORMAT, "version": VERSION, "source": "gmr", "model": "gmr_head_v4_0",
              "fps": fps, "width": int(w), "height": int(h), "identity_order": "gnm_head",
              "expression_space": "pca"}
    out.write(json.dumps(header) + "\n")
    t0 = time.perf_counter()
    tubes = tracker.track_in_video(frames)
    tube = tubes[0] if tubes else None
    boxes = tube.boxes if tube is not None else [None] * n
    tracked = [i for i, b in enumerate(boxes) if b is not None]
    pred = None
    if tracked:
        rois = [model.roi_from_box(boxes[i]) for i in tracked]
        intr = camera.PinholeIntrinsics.from_image_sizes([(w, h)] * len(tracked))
        pred = model.predict_from_rois([frames[i] for i in tracked], rois, camera_to_image=intr.crop(rois))
    slot = {f: k for k, f in enumerate(tracked)}
    for i in range(n):
        rec = {"frame": i, "t": round(i / fps, 6), "tracked": i in slot}
        if i in slot:
            k = slot[i]
            rec["box"] = _round(tube.boxes_xyxy[i], 2)
            rec["identity"] = _round(pred.identity[k])
            rec["expression"] = _round(pred.expression[k])
            rec["rotations"] = [_round(r) for r in pred.rotations[k]]
            rec["translation"] = _round(pred.translation[k])
        out.write(json.dumps(rec, separators=(",", ":")) + "\n")
    if out is not sys.stdout:
        out.close()
    dt = time.perf_counter() - t0
    print(f"{n} frames, {len(tracked)} tracked, {dt:.1f} s ({dt / max(1, n) * 1e3:.0f} ms per frame)", file=sys.stderr)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--input", help="video file")
    src.add_argument("--camera", type=int, help="camera index (reads --max-frames frames, then predicts)")
    ap.add_argument("--out", required=True, help="track file, or - for stdout")
    ap.add_argument("--gmr-dir", required=True, help="GMR checkpoint dir (model.tflite, metadata.json)")
    ap.add_argument("--landmarks-dir", required=True, help="GLR checkpoint dir (model.tflite, metadata.json)")
    ap.add_argument("--max-frames", type=int, default=None)
    ap.add_argument("--fps", type=float, default=30.0, help="frame rate when the source reports none")
    return run(ap.parse_args())


if __name__ == "__main__":
    raise SystemExit(main())
