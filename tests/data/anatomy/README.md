# Anatomy test data

- `gnm_head_reference.bin`, `gnm_head_full_reference.bin`: outputs of Google GNM's own NumPy/Keras
  code, written by `tools/anatomy/bake_gnm_head.py` (`--reference`, `--full-reference`); see
  ADR-2630 in `docs/TECHNOLOGY_DECISIONS.md`.
- `gnm_capture_clip01.gnmcap`: a real GNM Prediction take (ADR-2632), the first 90 frames of
  `gnm/prediction/fitter/sample_data/video/set_01/clip_01.mp4` from google/GNM commit
  aa3c1150a8b0ab75304cd8784a840accb5a47f0c (a synthetic, AI-generated face, Apache-2.0, Google
  LLC; 384 x 480, 10 fps; SHA-256 d956a3e2...cc9e3) run through
  `tools/anatomy/face_capture/gnm_capture.py` with GNM's own models from Hugging Face:
  GMR `google/gmr-v4` `v4_0/tflite/gmr_head` (ViT-Large, model.tflite SHA-256 6ad55f8c...e877) and
  the landmark tracker `google/glr-v4` `v4_0/tflite/glr_head_small` (EDGE_XXS, SHA-256
  3bc19356...b174), on CPU (LiteRT/XNNPACK). All 90 frames were tracked. The file was written
  before the tool recorded face boxes, so its `box` fields are `null` (readers ignore them).
