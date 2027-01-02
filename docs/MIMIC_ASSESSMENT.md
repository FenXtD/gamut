# MIMIC engineering assessment

A living list of what MIMIC actually does, measured against the reference-character benchmark, and
of its known deficiencies in priority order. Update it with every change that moves a number. The
benchmark is the illustrative "Average Asian Female" character sheet in
`tools/anatomy/benchmark/reference_sheet/` (it is not calibrated multi-view ground truth). The goal
is better general reconstruction, not a model tuned to this one person.

## Benchmark measures

`tools/anatomy/benchmark/reference_sheet/likeness_bench.py` (ADR-2625) renders a design with
`mimic_look` and reports:

- Identity: ArcFace cosine similarity (insightface `buffalo_l`) to the front portrait and the
  Neutral tile (train), and to the Sad, Blink, Pout and Smile tiles and the profile (held out).
  Calibration on the sheet itself: tiles of the same woman score 0.55 to 0.77 against each other,
  and the profile scores 0.41 to 0.45 against the front views. Unrelated faces score about 0.
- Proportions: MediaPipe Face Mesh ratios in units of the inter-pupil distance, render against
  the front portrait.
- Landmark RMS (`photo_fit`, `likeness.py`) is still reported but does not measure likeness on its
  own. MediaPipe's face prior fits a generic mesh to both images, so a render of an obviously
  different face scored 1.77 % of eye spacing.

## Baseline (2027-01-02, before ADR-2625)

| Design | Identity vs front | Notes |
|---|---|---|
| `photo_fit` from `average_female` (MHR head 20 + face shapes) | 0.056 | landmark RMS 2.97 % |
| same, with 60 GNM head components (ADR-2625) | 0.052 | landmark RMS 2.76 % |

The landmark fit reaches a low landmark error, yet the identity model reads it as a different
person. Measured proportions of that fit against the reference: eye opening 0.132 against 0.170
(22 % less open), eye width 0.398 against 0.438, mouth width 0.678 against 0.723 and lip height
0.298 against 0.328, all in units of the inter-pupil distance.

## Deficiencies, highest priority first

1. Face identity. A landmark fit does not produce the person. The rendered face reads as wider and
   fleshier (full cheeks and jowls) than the reference's narrow oval, and its eyes are smaller,
   with no visible upper-lid crease. The nose has a wide, round tip and visible nostrils; the
   reference nose is narrow. The lips are wide and flat. ADR-2625 adds identity-driven refinement;
   see the results table once it lands.
2. Body proportions. `average_female` is much heavier than the reference (wider waist, thicker
   arms and thighs) and has a larger head relative to the body. The reference is about 7.5 heads
   tall, with long legs. There is no silhouette fit to the four body views yet.
3. Hair. `hair=ponytail` renders as a dense helmet cap with a hard hairline. There are no
   face-framing loose strands, no ponytail volume comparable to the reference, and no centre
   parting. Cards do not yet read as individual strands at portrait distance.
4. Skin and eye appearance. Default skin is warmer and more saturated than the reference's pale,
   pink-neutral skin. The iris is lighter amber against a dark brown, and the lashes are sparse.
5. Clothing (ADR-2631). Camisole, pleats, tartan and laced sneakers now exist, but the pleats are
   not simulated, a crease remains under the bust, and soles do not lift the body.
6. Creator. There is no wardrobe card, and no likeness or benchmark view in the Studio.

## How to reproduce

```
python3 tools/anatomy/benchmark/reference_sheet/likeness_bench.py score DESIGN.gbody --look build/mimic_look
python3 tools/anatomy/benchmark/reference_sheet/likeness_bench.py optimise START.gbody BEST.gbody --gens 60
```
