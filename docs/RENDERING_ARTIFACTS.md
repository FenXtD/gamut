# Rendering artifacts: audit, measurements and fixes

This page is about the things players complain about: ghost trails, shimmering fences, the last shot
bleeding into a camera cut. Everything here is measured by `gamut_artifact_gpu_tests`, and anything
we have not fixed is listed with its number.

Status: audit and suite in place (2026-12-25); fixes D1-D5 and D7-D9 merged, D10 behind a setting (ADR-1652); D6 (Medium fence coverage) open; open items in "Remaining".

## Running it

```
cmake --build build --target gamut_artifact_gpu_tests
GAMUT_REQUIRE_GPU=1 ./build/bin/gamut_artifact_gpu_tests             # CI pair: High native, Low half scale
GAMUT_ARTIFACT_CONFIGS=full ./build/bin/gamut_artifact_gpu_tests    # Low/Medium/High/Ultra x native/half
python3 tools/render/artifact_report.py build/test_output/artifacts/artifacts.json          # summary
python3 tools/render/artifact_report.py BASELINE.json CURRENT.json --fail-on-regression     # gate
```

Each run writes `test_output/artifacts/artifacts.json` (schema `gamut.artifacts.v1`: one record per scene,
variant, preset and render scale, with the device string and `GAMUT_REVISION`) and one PNG strip per case
(output frames next to the reference). Baselines are in `tests/render/artifact/baselines/`. The report refuses
to gate across devices. On the Kaggle T4: `gamut compute submit engine.test --param artifact_configs=full ...`
(the worker tags results with `nvidia-smi` GPU and driver and returns `artifacts.json`).

The suite is in `tests/render/gpu_artifact_tests.cpp` (scenes), `tests/render/artifact/artifact_harness.*`
(renderer rig, supersampled reference, recording) and `tests/render/artifact/artifact_metrics.hpp` (metrics,
unit-tested on synthetic images in `tests/render/artifact_metrics_tests.cpp`, part of `gamut_render_tests`).
It reuses the GPU test fixture (`GAMUT_REQUIRE_GPU_OR_SKIP`, `GAMUT_GPU_DRIVER`) and the real `SceneRenderer`;
no scene is rendered with a test-only path.

## Method

- **Reference.** Every scene is rendered a second time by a separate renderer at 4x the width and height,
  TAA and all temporal features off, and box-filtered 4x4 in linear light to the test size. Metrics are distances
  to that reference in display (sRGB, 0-255) units unless stated. The reference is not perfect (4x4 box filter,
  mip selection of the bigger target), so some metrics have a non-zero floor; before/after comparisons use the
  same reference.
- **Resolution.** 128x128 output (a quarter of 512x512 references), small enough for lavapipe CI and still
  several pixels per feature.
- **Configurations.** The engine's quality presets (`QualityTier` Low, Medium, High, Ultra) applied through the
  same settings the runtime uses, at render scale 1.0 and 0.5 (Low at 0.5 switches to TAAU). Only SSAO,
  bloom, auto exposure and contact shadows are turned off, so the numbers isolate anti-aliasing and history.
- **Legacy toggles.** Each fix that changes behaviour keeps the old path behind a setting
  (`taa_cut_detection`, `alpha_tested_motion`, `taa_lock_luma_ratio = 0`), and the suite runs both, so
  before/after is measured in the same binary. D4 and D5 (shader-only) are compared against the baseline run of
  the previous revision instead.
- **Performance.** Per-pass GPU time from SDL_GPU timestamps where the build has them (SDL preview builds,
 ; `perf.gpu_ms_median`, -1 when unavailable, as on lavapipe), CPU wall time per frame, and texture and
  buffer memory of the renderer (`mem.texture_mb`, `mem.buffer_mb`).

### Metrics

| Metric | Meaning |
|---|---|
| `ghost_mae`, `ghost_max`, `ghost_energy` | Error in the **trail region** (pixels a moving object covered in recent frames but no longer covers, two-pixel dilation removed); energy is the residue relative to the object's own contrast |
| `object_mae` | Error on the moving object itself (smearing, or no reconstruction without motion vectors) |
| `static_mae` | Error on pixels nothing ever covered: the converged baseline of the scene |
| `revealed_mae`, `revealed_max` | Disocclusion residue: error where a moving occluder uncovered the background |
| `coverage_ratio`, `bar_coverage_ratio` | Energy of sub-pixel features (fence wires) relative to the reference; 1.0 is correct, below 1 thin features fade |
| `flicker_mean`, `flicker_p99`, `flicker_step` | Per-pixel standard deviation and mean frame-to-frame step on a still camera (shimmer) |
| `pan_edge_mae`, `pan_error_step(_p99)` | Error and frame-to-frame change of the error while the camera pans (temporal stair-stepping, popping) |
| `lock_excess_f1/f3/f6`, `lock_ghost_max_f3` | Extra error on thin-feature pixels 1, 3, 6 frames after the background behind them changed, over the converged error |
| `leak_f0/f1/f3` | After a camera cut: mean difference to a run with an explicit `reset_history()` where the two shots differ. 0 = no trace of the previous shot |
| `cut_mae_f0/f1/f3`, `converged_mae`, `prev_shot_f*` | Error after the cut; fraction of pixels closer to the previous shot's reference than to the new one's (aliasing in a history-less frame inflates it, so `leak` is the gate) |
| `detail_ratio_near/far` | Laplacian energy of a fine texture relative to the reference, near and far: below 1 = softness |
| `psnr`, `ssim` | Whole-image, converged |

## Audit

What was inspected: `engine/render/shaders/taa.frag`, `taa_upscale.frag` (TAA and TAAU), FXAA and MSAA selection
, the motion-vector pass and its batching in `scene_renderer.cpp`, the depth-history
disocclusion test, thin-feature locks, the reactive mask, the planar reflection and
SSR history, the runtime's camera extraction (`engine/runtime/src/scene_rendering.cpp`),
the existing GPU tests that cover TAA (`gpu: taa keeps sub-pixel wires`, the reference-scene FLIP tests) and
[KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md).

Confirmed by measurement (severity: High = visible in normal play on default presets; Medium = specific content
or camera; Low = minor or edge case):

| ID | Problem | Severity | Evidence before the fix | Status |
|---|---|---|---|---|
| D1 | Camera cuts blend the previous shot into the new one. The renderer had no cut detection; only an explicit `reset_history()` helped, and the runtime never called it when the active camera changed | High | `leak_f0` 9.6 (High) / 9.6 (Low half) of 255 mean on the changed pixels, still 6.5 / 7.8 three frames later | Fixed for camera-entity changes and large jumps; see D1 |
| D2 | Alpha-tested draws (foliage, fences, cut-outs) wrote no motion vectors, so moving alpha-tested geometry was reprojected with camera motion only and smeared | High | moving cut-out `object_mae` 60.1 (High) / 60.6 (Low half) vs 3.3 / 5.2 for the same object opaque | Fixed |
| D3 | Thin-feature locks keep unclipped history even when the scene behind the wire changes (light off, untracked object leaving), so the old background ghosts on the wire for the lock's lifetime | Medium | `lock_excess_f3` 30.8 / 30.3, `lock_ghost_max_f3` 155 / 167 | Reduced |
| D4 | Depth disocclusion was disabled for orthographic cameras (the linear-depth decode assumed perspective), so surfaces uncovered by a moving occluder kept the occluder's history | Medium (2D/isometric/CAD views) | ortho `revealed_mae` 4.8 / 9.3, `revealed_max` 109-127, vs perspective 0.37 / 2.5 | Reduced |
| D7 | Background pixels beside a moving object take its dilated motion and fetch history from another part of the background; D5's footprint did not cover them, so the wrong value stayed inside the clip box and faded at the blend rate | High | tracked `ghost_mae` 23.4 / 38.3, `ghost_max` 114 / 129 (after D5) | Reduced |
| D5 | Behind moving objects the 3x3 farthest-depth disocclusion footprint finds background beside the object's trailing edge and keeps its history: a striped trail along the whole path on high-contrast backgrounds | High | tracked `ghost_mae` 29.1 / 46.8, `ghost_energy` 0.24 / 0.41 | Reduced; residual in "Remaining" |
| D9 | Under slow camera motion every frame resamples the history at a fractional offset; the filter's loss at Nyquist compounds and fine texture settles towards grey inside the clip box | Medium | dolly `dolly_mae` 7.57 at High vs 4.57 without TAA (near band 22.5 vs 12) | Reduced |
| D10 | Standard depth (1 at the far plane) in a 32-bit float buffer with a 0.1 m near plane: float precision is spent near the camera, so a layer 1 cm in front of a surface (road, decal, poster) is lost at a few hundred metres | Medium (open worlds, decals) | `depth_precision/coplanar_1cm` `fight_250m` 1.0 (every pixel shows the back layer) at Medium and High; 25 m and 100 m clean; 450 m correct only by draw-order tie | Fixed behind a setting (ADR-1652): `SceneRendererOptions::reversed_z` / `gamut run --depth reversed`; `coplanar_1cm_reversed_z` `fight_*` 0 at 25-450 m on lavapipe (High, Low); off by default until validated on hardware |
| D11 | A scope or aim-down-sights zoom snap (field of view past 1.5x in one frame) counted as a camera cut, so the zoomed image restarted with no history: an aliased, shimmering first second of every scope-in | Medium (shooters) | `zoom/snap_cut` 60 to 20 degrees: `zoom_mae_f0` 8.52, `f7` 3.90, zoomed `flicker_p99` 4.97 (High); 20.33, 15.10, 8.10 (Low@0.5) | Fixed (ADR-1654): `snap` 7.65, 3.29, 3.43 (High); 16.93, 12.12, 4.44 (Low@0.5) |

Measured and not (yet) fixed, see "Remaining": sub-pixel fence coverage, pan stair-stepping, reflections of moving objects, glass and rain residue at low presets.

## Fixes

### D1: camera cuts

- `RenderSettings::taa_cut_detection` (default on) resets history when the projection switches between
  perspective and orthographic, the camera moves more than `taa_cut_distance` (10 m) or turns more than
  `taa_cut_angle` (60 degrees) in one frame, or the field of view / ortho height changes by more than 1.5x
  while the camera also moves or turns (a zoom in place keeps its history since D11, ADR-1654).
- `SceneRenderer::set_camera_source(id)`: a change of source id is a cut. The runtime passes the primary camera
  entity, so switching cameras in a game or sequence is a cut without game code. `SceneStats::camera_cut` reports it.
- Result: `cut_camera_source` leaks 0.000 at every configuration (bit-identical to an explicit reset);
  `projection_switch` 0.000 (was 0.02 / 0.001: history was already mostly rejected).
- Not caught automatically: a cut between two nearby shots with the same camera entity (the test's 41-degree,
  3.8 m jump). Thresholds stay conservative because fast mouse turns reach that in one frame and must keep their
  history; such cuts need `reset_history()` or a separate camera entity. This is the same contract FSR 2 and DLSS
  have (a reset flag), with the common case automated.

### D2: alpha-tested motion vectors

Alpha-tested draws are now part of the motion-vector pass (`RenderSettings::alpha_tested_motion`, default on),
batched separately with depth test Equal against the prepass so the cut-out's holes get no motion. Result in the
table below: moving cut-out `object_mae` 60.1 to 26.4 (High), 60.6 to 40.4 (Low half). Its trail metric is higher
than the legacy path (`ghost_mae` about 18 to 29 at High), partly because the legacy object was never reconstructed
in the first place (a smeared object's smear counts as object error, not trail). This is a real trade, stated as
such: the object itself improves by about 34 levels, the area behind it worsens by about 11. The residual trail is
the D5 residual below.

### D3: lock shading check

A locked pixel keeps its unclipped history only while the history's luma stays within
`taa_lock_luma_ratio` (1.5) of the current 3x3 range, and only while the ridge is visible this frame, so jitter
phases that miss a sub-pixel wire keep the lock (FSR 2's "shading change" kill, reformulated without an extra lock
luma target). The visibility condition matters: without it, any ratio cost 25 % of converged accuracy on the fence.
Ratio sweep (High, `thin_lock`): 0 (off) `lock_excess_f3` 30.8 / converged 14.7; 4: 29.7 / 13.4; 2: 25.8 / 12.6;
1.5: 19.4 / 9.4; 1.25: 18.5 / 9.1. 1.5 was chosen for margin against HDR specular noise.

### D4: orthographic disocclusion

The resolve's linear-depth decode now has an orthographic form (depth is linear in window depth), flagged by the
sign of the tolerance uniform, with a fixed 1 % relative tolerance (the perspective FOV term does not apply).

### D5: trailing edges of moving objects

The depth history marks texels a moving object covered (negative lock channel). When the texel a surface
reprojects to was one, the disocclusion footprint counts only the moving taps, so the background beside the object
no longer vetoes the test. Locks read the lifetime as `max(g, 0)`.

### D7: the dilated ring behind moving objects

A pixel trace through the trail (row 64, High) showed it is not slow convergence of the object's own history: at
the trailing edge, each frame, the background pixel next to the object takes the object's motion (closest-depth
dilation) and fetches history 5.5 pixels back, where the checker has the other colour (121 where 195 is correct).
D5 already records the object's depth there, but the next frame's footprint did not treat the texel as moving, found
plain background around it and kept the value; the box accepted it and it faded at about 10 % per frame. Pixels
that took a dilated object motion longer than `taa_ring_rejection_px` (1 history pixel) are now marked like covered
texels. `tracked_ring_legacy` (threshold 0) is measured in the same run.

### D8: upscaler sample weighting

The half-resolution trail trace showed the whole background, moved over or not, converging to grey: the upscaler
let every frame in at no less than 30 % of the blend, so samples about an output pixel away averaged fine detail
out. Frames now count by their nearest sample's kernel weight (5 % floor), normalised to the old mean weight so the
response to change is unchanged. `perspective_spatial_legacy` is measured in the same run.

### D9: history resampling under sub-pixel motion

The dolly's per-band trace showed the near and mid ground two times worse than without TAA, and the frames a
washed-out checker. Locks, disocclusion and depth dilation had no effect; a full 16-tap Catmull-Rom filter measured
the same. Resampling at a half-texel offset passes nothing at Nyquist, and the loss repeats each frame. The current
weight now rises towards `taa_resample_weight` (0.5) with the filter's Nyquist attenuation at the pixel's offset:
`dolly_mae` 7.57 to 5.31, fence `pan_error_step_p99` 169 to 147. `ground_resample_legacy` is measured in the same
run.

### D11: zoom snaps

A field-of-view change past 1.5x with the camera in place (within 2 cm and 2 degrees) no longer resets history
(`RenderSettings::taa_zoom_history`, default on). The reprojection matrix already maps the history through both
projections; the magnified history is anti-aliased where a fresh start aliases. The current-frame weight restarts at
1/2 and decays as 1/(n+2), as after a render-resolution rise (ADR-1292), so the softer magnified history clears in a
few frames. Keeping the history without the ramp (`snap_keep_history`) was better than the cut on the first frame but
worse by frame 7 (High `zoom_mae_f7` 4.46). With a move or a turn as well, a zoom change is still a cut. At High,
`converged_mae` (frame 23) reads 3.00 against the cut's 2.80, which is within the jitter-phase noise of one frame.

### Tried and rejected

- D9's weight in the upscaler (`taa_upscale.frag`), peak 0.5 or 0.8 scaled by the nearest sample's weight: Low@0.5
  `dolly_mae` 9.65 to 8.73 / 8.50 and fence `pan_edge_mae` 43.8 to 40.7 / 39.9, but fence `pan_error_step` 18.9 to
  20.7 / 22.1 and orthographic 19.6 to 21.3 / 22.9: a half-resolution frame is too aliased to take more weight
  without more shimmer under motion.
- Tent-filtering uncovered pixels (FSR 2-style spatial fallback for history-less pixels): tracked `ghost_mae`
  23.3 to 34.6 (High), because the 4-texel checker is resolvable and the filter blurs it.
- Jitter-aware reconstruction of history-less pixels (a 3x3 Gaussian at the pixel centre, as the upscaler does):
  tracked `ghost_mae` 23.4 to 24.7, `static_mae` 6.0 to 7.7 (High).
- Rectification-driven current weight (more weight the further history was clipped): no change, the wrong ring
  value lies inside the box.
- A per-pixel sample count (1/n accumulation for young history) packed into the depth history: no change on the
  trail (23.3 to 23.1), converged `static_mae` 6.0 to 6.3. Diagnostics showed the trail is not stale history: forcing
  full rejection wherever a mover was last frame left `ghost_mae` unchanged (23.37).

## Results

Lavapipe, 128 x 128, `baselines/lavapipe_6001301a_full.json` (after D1-D5) and the D7 and D8 runs. Before / after per fix
are in the sections above; the main gates now read:

| Scene / metric | High@1 (TAA) | Low@0.5 (TAAU) | Medium@1 (FXAA) |
|---|---|---|---|
| `camera_cut/cut_camera_source` `leak_f0` | 0.000 | 0.000 | - |
| `moving_object/tracked` `ghost_mae` (D5, D7) | 29.1 -> 23.4 -> 18.4 | 46.8 -> 38.3 -> 37.0 | 13.3 (no history) |
| `moving_object/alpha_tested` `object_mae` (D2) | 60.1 -> 26.3 | 60.6 -> 44.9 | - |
| `thin_lock` `lock_excess_f3` (D3) | 30.8 -> 19.4 | 30.3 -> 23.3 | - |
| `disocclusion/orthographic` `revealed_max` (D4, D7) | 109 -> 51 -> 21 | 127 -> 49 -> 19 | - |
| `thin_fence` `coverage_ratio` (D8) | 0.755 | 0.604 -> 0.624 | 0.414 |
| `thin_fence` `edge_mae` (D8) | 7.9 | 27.3 -> 24.8 | - |
| `fine_texture` `detail_ratio_near` (D8) | 0.858 | 0.298 -> 0.348 | 0.706 |
| `fine_texture` `detail_ratio_far` | 0.235 | 0.121 | 0.519 |
| `fine_texture` `dolly_mae` (D9) | 7.57 -> 5.31 | 9.65 | 4.57 |

## Remaining

Measured, not fixed (numbers from the same baseline):

- Trail behind moving objects under TAAU at half resolution: tracked `ghost_mae` 36.8 (High native 18.4). Most of it
  is the upscaler's resolving limit on the test's 4-pixel checker (one render texel per cell; D8 narrowed it) plus the
  short history of freshly uncovered pixels.
- Still-camera shimmer percentiles under TAAU rose slightly with D8 (fence `flicker_p99` 27.3 -> 29.0, means equal).
- Moving cut-out at Low@0.5: `object_mae` 44.9 (40.4 before D7, which restarts its holes from the current frame).
- D6, sub-pixel fence coverage without TAA: Medium (FXAA) `coverage_ratio` 0.41, Low (MSAA 4x) 0.59; TAA 0.76.
  Medium with 4x MSAA was measured (same suite, lavapipe): fence `coverage_ratio` 0.41 to 0.59, `edge_mae` 29.3 to
  16.9, PSNR 15.5 to 21.0, SSIM 0.64 to 0.90, pan `pan_error_step_p99` 188 to 72, specular edge 8.5 to 5.9. The
  default is unchanged: the cost falls on every Medium user and cannot be judged on a software rasteriser (lavapipe's
  specular frame rose from 5.9 to 43 ms, which says nothing about a real GPU). Open until a hardware cost measurement
  or an explicit preset decision.
- Pan stair-stepping: `pan_error_step_p99` 147 at High (169 before D9), 188 at Medium, 171-253 at half resolution.
- `detail_ratio_far` reads 0.235 at High vs 0.519 at Medium, but this is not softness: the Laplacian ratio counts
  aliasing as detail, and against the supersampled reference High is the more accurate (`far_mae` 3.39 vs 3.91).
  The ratio is only meaningful together with the error. Half resolution (0.08-0.12) is genuinely softer.
- Dynamic resolution at High: the upscaler at 0.7 settles at a mean error of 17.2 (8.3 native). The recovery after
  the scale rises is fixed (`mae_restore_f0` 15.7 to 11.8, `mae_restore_f5` 12.2 to 8.9). Low and Medium at
  0.7 have no TAA and upscale bilinearly: 27.7 and 28.8.
- Dolly over fine texture: High `dolly_mae` 5.31 after D9, still above Medium without TAA (4.57); half resolution
  9.65.
- D10, depth precision: standard-Z D32F with near 0.1 m / far 500 m resolves about 1.6e-8 of window depth for 1 cm at
  250 m, below the float spacing near 1.0 (6e-8), so both layers round to the same depth. Reversed-Z (ADR-1652)
  resolves it (`fight_250m` 1.0 to 0 on lavapipe) but is opt-in: it is off by default until a hardware GPU run
  confirms it, and OpenGL ES and D16/D24 depth keep standard depth.
- Glass over a moving background at half-resolution TAAU: `ghost_max` 33-38 (2.5 native).
- Specular shimmer from minified normal maps: Toksvig roughening (variance from the filtered normal's length, only
  on minified footprints) was tried on a Gaussian-bump glossy metal floor against a 4x supersampled reference with an
  unmipped normal map. It made the mid-band error worse (MAE 12.8 to 38.7 at High, 17.5 to 43.8 at Low; even 0.1
  strength gave 27.6) by over-brightening grazing glints, as the geometric specular AA rejected in ADR-0150 did, so it
  was not shipped.
- Reflections of moving objects and rain residue at low presets (see the reflection and weather rows of the suite).
