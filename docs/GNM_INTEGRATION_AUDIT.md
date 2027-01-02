# GNM Head integration: audit and programme

This is the architectural audit behind the GNM Head integration work (ADR-2630 onward). It records
what Gamut had, what Google's GNM v4.0 offers, what is measured, and the order in which the gaps
are being closed. Every number here is from a test or a script named beside it; numbers measured
with GNM's own Python package say so.

## 1. What Gamut had (before ADR-2630)

| Area | State | Where |
|---|---|---|
| GNM model | OpenXR head variant only: 126 identity components, 68 FACS expressions, 4 joints, skinned GLB export with ARKit morphs | `engine/anatomy/src/gnm_head.cpp`, `gnm_head.bin` format 1 |
| MIMIC head shape | GNM skin offsets carried onto MIMIC's head through a nearest-surface correspondence: 5,749 MIMIC head positions, 95.5 % trusted, 1.44 mm RMS registration | `mimic_gnm.cpp`, `gnm_transfer_internal.hpp`, ADR-1361 |
| MIMIC expressions | GNM's 68 FACS shapes as an alternative FACS source through the same correspondence | ADR-1362 |
| Eyes, teeth, tongue | MIMIC's own procedural eyes, teeth, gums and tongue; GNM's are ignored on a MIMIC body | ADR-1361 |
| Capture | Live Link Face v6 UDP receiver, face performance layer, FaceTrack files | `live_face.hpp`, `capture.hpp`, ADR-1162, ADR-1165 |
| Studio | GNM head card: a flat list of 113 sliders named `head_000`..`head_112`, Random GNM head, Reset GNM, GNM expressions checkbox. Face panel: connect one character to the live receiver, no recording, no authored poses, no expression timeline | `editor/src/studio_character.cpp` |

## 2. What GNM v4.0 offers for the head

Measured with `gnm.shape` (GNM commit aa3c115, weights from huggingface.co/google/gnm-v4 `v4_0/`):

- Two head variants with identical topology (17,821 vertices, 35,324 triangles), template, skin
  weights, joints, joint regressor, mirror indices and 46 vertex groups:
  - OpenXR: 126 identity components (head_000..112, eyes_000..002, teeth_000..009), 68 FACS
    expressions. Each identity component is bit-identical to the HEAD variant's of the same name.
  - HEAD: 253 identity components (head_000..169, eyes_000..002, teeth_000..079), 383 PCA
    expression components (100 per eye region, 150 lower face, 32 tongue, 1 iris).
- Pose correctives: all zero in both variants.
- Semantic sampler: conditional-VAE decoders (identity: 64-d latent + gender[2] + ethnicity[4] ->
  253; expression: 64-d latent + 20 labels -> 383), small ReLU MLPs.
- Landmarks: head_sparse_68 (three vertices and barycentric weights per point).
- OpenXR -> PCA converter: (P'P + 1e-4 I)^-1 P'O.
- GNM Prediction: GMR (ViT-L, TFLite, about 1.87 GB) predicting HEAD identity, PCA expression, joint
  rotations and translation from an image; GLR landmarks plus a fitter. All in HEAD space.
- A body model (gnm_body.npz), not audited here.

## 3. Gap audit

1. Identity space. Gamut held 126 of 253 identity components. Dropping the HEAD-only components of a
   1-sigma random identity moves the head 0.29 mm on average, 3.2 mm at worst (GNM NumPy). Every
   GNM tool that produces identities (prediction, fitter, sampler) produces all 253.
   Closed by ADR-2630.
2. Expression space. Prediction and the expression sampler output 383 PCA coefficients; Gamut's rig
   is 68 FACS shapes. Closed by conversion (ADR-2630): GNM's own OpenXR -> PCA matrix, and a
   bounded least-squares PCA -> FACS fit on GNM's expression mask with a reported residual. One rig
   (FACS) remains the single source of truth.
3. Semantic control. No population-aware sampling (Random GNM head drew independent normals).
   Closed in the engine by ADR-2630 (`sample_identity`, `sample_expression`) and in the Studio's
   GNM card (sex, population and seed; Phase D).
4. Symmetry. No mirror or symmetrise for GNM identities; GNM's identity basis is not closed under
   mirroring (per-component residual 15 % mean, 52 % worst), so a mirror needs a least-squares
   operator, not an index swap. Closed by ADR-2630.
5. Anatomy validation. No automated checks of GNM geometry under expression. ADR-2630 adds
   `check_anatomy` and tests every FACS shape on two heads; findings below.
6. Capture and retargeting. Live Link Face only; no GNM Prediction, MediaPipe, recording, takes or
   calibration. Partly closed by ADR-2632: GNM Prediction runs out of process and its tracks solve
   onto the FACS and ARKit rigs with filtering, tracking-loss handling and a consensus identity.
   Open: live capture in the Studio, MediaPipe, calibration UI, recording into the timeline.
7. Studio authoring. No facial animation workspace, timeline, expression library or capture UI.
   Open (later slices).

## 4. Architecture decision: one head, correspondence onto MIMIC

MIMIC keeps its own head mesh and face systems (lids fitted to eyeballs, lashes, brows, mouth
interior, hair). GNM is the shape and expression space, carried onto it through the existing
correspondence. Replacing MIMIC's head mesh with GNM's would discard those systems and the
neck-to-body seam MIMIC already solves, for no measured gain; a second, parallel GNM head on the
body would be two sources of truth. The standalone `gnm::` head stays the exact reference
implementation that every conversion is validated against.

## 5. Measured findings (ADR-2630)

From `gamut_anatomy_tests -tc="gnm full*"` (Linux, Release, GCC 15.2, Xeon 2.9 GHz, 2 vCPU):

| Check | Result |
|---|---|
| HEAD forward pass, 1 sigma on all 253 | mean 0.035 mm, max 0.085 mm from GNM NumPy |
| HEAD forward pass, 2 sigma + joint rotations | mean 0.107 mm, max 0.258 mm (8-bit identity bases) |
| 68 landmarks | within 0.18 mm |
| Identity / expression decoders | within 4.8e-6 / 6e-7 of GNM's Keras outputs |
| OpenXR -> PCA | within 1.2e-5 of GNM's converter |
| PCA -> FACS, sampled "happy" | 1.13 mm RMS residual, 0.47 ms |
| FACS -> PCA -> FACS, all 68 weights random | 1.6-2.1 mm RMS on the skin |
| Mirror of a random 1-sigma identity | 0.31 mm RMS left (0.99 mm unmirrored) |
| Folded skin at full weight (GNM's own shapes) | 19 shapes, 205 triangles, equal to GNM NumPy counts |
| Lid into eyeball | 0.24 mm at rest, 1.04 mm with eyes_closed (1.46 mm on a 2-sigma head) |

Timings from `gnm full: timings` (single thread, not asserted): `evaluate` 2.5 ms with 126 identity
components, 3.9 ms with 253; `generate` 5.1 ms; `sample_identity` 0.04 ms; `sample_expression`
0.47 ms; `check_anatomy` 4.1 ms.

## 5b. Capture findings (ADR-2632)

From `gamut_anatomy_tests -tc="gnm capture*"` on a real GMR take (90 frames of GNM's synthetic
sample clip `set_01`, all tracked):

| Check | Result |
|---|---|
| GMR ViT-Large + GLR EDGE_XXS on CPU (2 vCPU, shared with a compile) | 6.1 s per frame (offline only) |
| PCA -> FACS residual, GNM's mapper (default, ADR-2633) | mean 1.64 mm, max 3.07 mm RMS over GNM's expression mask |
| PCA -> FACS residual, geometric fit | mean 1.44 mm, max 2.28 mm |
| C++ mapper vs Google's LiteRT, 123 inputs | max difference 2.35e-6 |
| FACS -> ARKit residual | mean 0.48 mm, max 1.65 mm |
| ARKit jitter, RMS second difference per frame | 0.101 raw, 0.046 after One Euro |
| GMR per-frame identity | std 1.94 against mean magnitude 3.34: one consensus identity per take |
| Solve cost | 1.2 ms per frame |

## 6. Programme

Each phase lands on `main` with its own tests before the next starts.

- A-C (ADR-2630, done): full identity, sampler, PCA <-> FACS, landmarks, groups, mirror, anatomy checks.
- D (done): Studio GNM card: semantic sampling by sex and population with seeds, region-grouped
  components, mirror and symmetrise; GNM values range -20 .. 20 (`mimic::kGnmLimit`).
- E (ADR-2632, offline part done): the `gamut.gnm_capture` track format, the out-of-process GNM
  Prediction tool, PCA -> FACS (GNM's own learned mapper in C++, ADR-2633, or the geometric fit) -> ARKit solving with gaze from the eye joints, One Euro filtering,
  tracking-loss hold and fade, consensus identity. Still open: a live provider panel in the Studio,
  MediaPipe as a lighter provider, and Live Link Face on the same provider interface.
- F: facial animation workspace: expression timeline with per-channel curves, layers and takes,
  recording from live capture, non-destructive editing, GLB morph-animation export.
- G: retargeting and calibration (neutral capture, per-channel gain and offset).
- H: performance (carried-offset precomputation for MIMIC's GNM identity, crowd budgets) and
  rendered visual regression.
