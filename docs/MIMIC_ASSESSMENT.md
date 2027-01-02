# MIMIC engineering assessment

A living list of what MIMIC actually does, measured against the reference-character benchmark, and
of its known deficiencies in priority order. Update it with every change that moves a number. The
benchmark is the illustrative "Average Asian Female" character sheet in
`tools/anatomy/benchmark/reference_sheet/` (it is not calibrated multi-view ground truth). The goal
is better general reconstruction, not a model tuned to this one person.

## Benchmark measures

`tools/anatomy/benchmark/reference_sheet/likeness_bench.py` (ADR-2631) renders a design with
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

## Baseline (2027-01-02, before ADR-2631)

| Design | Identity vs front | Notes |
|---|---|---|
| `photo_fit` from `average_female` (MHR head 20 + face shapes) | 0.056 | landmark RMS 2.97 % |
| same, with 60 GNM head components (ADR-2631) | 0.052 | landmark RMS 2.76 % |

The landmark fit reaches a low landmark error, yet the identity model reads it as a different
person. Measured proportions of that fit against the reference: eye opening 0.132 against 0.170
(22 % less open), eye width 0.398 against 0.438, mouth width 0.678 against 0.723 and lip height
0.298 against 0.328, all in units of the inter-pupil distance.

## Deficiencies, highest priority first

1. Face identity. A landmark fit does not produce the person. The rendered face reads as wider and
   fleshier (full cheeks and jowls) than the reference's narrow oval, and its eyes are smaller,
   with no visible upper-lid crease. The nose has a wide, round tip and visible nostrils; the
   reference nose is narrow. The lips are wide and flat. ADR-2631 adds identity-driven refinement;
   see the results table once it lands. Since ADR-2666 `lid_crease` can draw a defined upper-lid
   crease; the reference fit does not set it yet.
2. Body proportions. Since ADR-2651 `body_fit.py` compares orthographic silhouettes with the
   sheet's front and side views, and its slider fit
   (`designs/reference_fit_2027-01-02.gbody`) is within -1 to +5 % on leg widths, -5 to +3 % on
   torso depth, -9 to 0 % on leg depth, and +4.4 % on shoulder width. The feminine face character
   no longer shrinks the head (182 mm vertex to menton at -1, now 201 mm). Still wrong: the bust is
   flatter than the sheet's, because no front torso width can be measured while the arms touch the
   torso. The crown-to-neck height is 21 % below the sheet's, which includes her hair. The model's
   relaxed arms hang further from the body. The back, three-quarter and profile views are not
   fitted, and the ankles and feet are hidden by the sneakers on the sheet.
3. Hair. Since ADR-2650 `hair=ponytail` takes `tie_height`, `tie_part` and `loose`, the tail
   stands off the skull, and `groom=tie_height:0.8,tie_part:1,loose:1,volume:0.5,wisp:0.6` gives
   a high, parted ponytail with face-framing locks. Still wrong: the hairline is hard, the cards
   read as ribbons rather than strands at portrait distance, and in profile the loose locks cross
   in front of the cheek.
4. Skin and eye appearance. Default skin is warmer and more saturated than the reference's pale,
   pink-neutral skin. The iris is lighter amber against a dark brown, and the lashes are sparse.
5. Clothing (ADR-2631). Camisole, pleats, tartan and laced sneakers now exist, but the pleats are
   not simulated, a crease remains under the bust, and soles do not lift the body.
6. Creator. Wardrobe and Accessories cards and a character undo history landed with ADR-2662; there is still no likeness or benchmark view in the Studio.

## Images

Renders are dated and regenerated from the commands in the ADRs they cite; none is touched up by
hand. The left column of each likeness image is the reference sheet.

- 2027-01-02, ADR-2651: reference body views, the fitted design
  (`designs/reference_fit_2027-01-02.gbody`: `photo_fit` face and `body_fit.py` body sliders) and
  `average_female`, each in the `summer` outfit in the relaxed pose (untextured; the heads are bald
  as the silhouettes are). The fitted camisole ripples over the flatter bust.

  ![Body fit](images/mimic/likeness/body_fit_2027-01-02.jpg)

- 2027-01-02, ADR-2650: reference front and profile, the ponytail before ADR-2650, and the tied
  groom `tie_height:0.8,tie_part:1,loose:1,volume:0.5,wisp:0.6`.

  ![Tied hair before and after](images/mimic/likeness/tied_hair_before_after.jpg)

- 2027-01-02, face status: the reference, the landmark `photo_fit`, the same fit with `eye_open 1`,
  and the ArcFace CMA-ES result. The ArcFace result scores higher but looks less like her (it
  games the metric with full cheeks and narrow eyes), so it is not used.

  ![Face status](images/mimic/likeness/face_status_2027-01-02.jpg)

- 2027-01-02, ADR-2631: the `summer` outfit on `average_female` (untextured review render; the
  tartan is a texture and does not show). It shows the body gap: the preset is much heavier than
  the reference.

  ![Summer outfit](images/mimic/likeness/summer_outfit_average_female_2027-01-02.jpg)

## How to reproduce

```
python3 tools/anatomy/benchmark/reference_sheet/likeness_bench.py score DESIGN.gbody --look build/mimic_look
python3 tools/anatomy/benchmark/reference_sheet/likeness_bench.py optimise START.gbody BEST.gbody --gens 60
# Body (ADR-2651): compile mimic_silhouette.cpp as its header says, then
python3 tools/anatomy/benchmark/reference_sheet/body_fit.py compare DESIGN.gbody --server build/mimic_silhouette
python3 tools/anatomy/benchmark/reference_sheet/body_fit.py fit START.gbody --server build/mimic_silhouette --iterations 20 --out BEST.gbody
# Dressed review render of a design
mimic_wardrobe OUT_DIR presets=DESIGN.gbody outfits=summer poses=relaxed dump=1
python3 tools/anatomy/review/render.py '{"dir":"OUT_DIR","names":["DESIGN_summer_relaxed"],"out":"OUT.png","views":["front","side","three","back"],"W":260,"H":520}'
```
