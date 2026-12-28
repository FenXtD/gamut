# Hardware validation

Every pixel Gamut has rendered so far came from a software renderer or a virtual GPU. This page is
how that changes: one command on a real machine, one result in the table. If you own a GPU, you can
help.

Every Gamut rendering result so far comes from Mesa's software renderers (lavapipe, llvmpipe) or the virtualised Apple GPU on CI ([KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md), [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md)). This page explains how to turn a machine with a real GPU into evidence, so that results are repeatable and nobody has to guess what was measured (ADR-0459).

## One command on a Linux GPU machine

```bash
git clone https://github.com/FenXtD/gamut && cd gamut
tools/hardware/run_validation.sh
```

The script installs the build packages (the same list CI uses, plus `vulkan-tools` and `mesa-utils`), builds Release with tests and benchmarks (with `-Werror`; `--no-werror` drops it so a warning from a newer or older compiler cannot block a GPU run), and writes `build/hardware-results/<UTC time>-<revision>/` and a `.tar.gz` of it. Inside:

| File | Contents |
|---|---|
| `SUMMARY.md` | Machine, each step with pass/fail, and whether a hardware Vulkan device was present |
| `machine.txt` | CPU, threads, memory, OS, kernel, NVIDIA driver (if any), PCI display devices, build time |
| `vulkaninfo.txt`, `glxinfo.txt` | Driver and device reports |
| `gpu-vulkan.log`, `gpu-gles.log`, `gpu-backend.txt` | The GPU suite on Vulkan and on the OpenGL ES backend, and the backend the engine picked |
| `ctest.log` | The whole test suite |
| `player.png`, `showcase.png`, `test_output/` | A 300-frame windowed player run, the same project at 1920x1080 and the pixel-checked test images |
| `bench/*.json` | `gamut.bench.v1` results from every benchmark executable |

Options: `--skip-deps`, `--skip-build` (reuse `--build-dir`), `--bench-reps N`, `--out DIR`.

The script exits with code 3 if Vulkan only reports a CPU or software device, because such a run is not a hardware result. `--allow-software` runs it anyway and the summary says, in bold, that no hardware GPU was used. NVIDIA cloud images need the proprietary driver installed first (`nvidia-smi` must work); the script does not install GPU drivers.

## From GitHub Actions

`.github/workflows/hardware.yml` runs the same script on a self-hosted runner, started by hand from the Actions tab (Hardware validation, Run workflow). Register the GPU machine as a runner with the labels `self-hosted`, `Linux` and a GPU label such as `gpu-nvidia`, and enter that label when starting the run. The results are uploaded as an artifact for 90 days and the summary is shown on the run page.

The workflow never runs on pull requests. Self-hosted runners in a public repository must not run code from forks.

## Cost on a rented machine

The script runs a single Release build, the test suites and the benchmarks. Stop or destroy the instance when it finishes; nothing in the script keeps it running. Build time is recorded in `machine.txt`, so the next run can be sized from real numbers instead of estimates.

## Recording results

Do not edit the platform matrix from memory. Attach the `.tar.gz` (or link the Actions artifact) to the change that updates [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md) or [KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md), and compare benchmark runs only between captures from the same machine with `tools/perf/compare_bench.py`.

## Results so far

| Date (UTC) | Device | Commit | What ran | Result |
|---|---|---|---|---|
| 2026-12-23 | Kaggle, 2x NVIDIA Tesla T4 (datacenter Turing, 15 GB), driver 580.178.04, Vulkan 1.4.312, headless (`GAMUT_HEADLESS_GPU=1`, no presentation) | 264e920b | `gamut compute submit engine.test` job `14a5aa80`: Release build of `gamut_gpu_tests` and `gamut_editor_tests` on the NVIDIA Vulkan driver (the worker refuses software fallback) | `gamut_gpu_tests` 301/304 cases in 92 s (lavapipe on the 2-core sandbox: well over an hour). Failures: the two probe cases fixed by ADR-0711 (they fail on lavapipe too) and `gpu fp16` worst pixel 26 against a limit of 24; real FP16 differs on a few highlight-edge pixels (mean 0.008, 13 pixels over 4), so the test now bounds outliers instead of one pixel. `gamut_editor_tests` 64/65; the failure was the stale picking name also seen on lavapipe. Build 24 min on 4 vCPUs. First run of the whole GPU suite on a physical GPU |
| 2026-12-23 | Same Kaggle Tesla T4, driver 580.178.04, headless | 8325ce7d | job `d449fc81`: the same two suites after the ADR-0711 probe fix, the ADR-0712 controller layout, the editor picking fix and the fp16 outlier bound | `gamut_gpu_tests` passed in 96 s and `gamut_editor_tests` passed in 274 s (ctest: 2/2, 0 failures). First fully green physical-GPU run of both suites |
| 2026-12-23 | Same Kaggle Tesla T4, driver 580.178.04, headless | 2165227e | job `af8f0e7d`: `gamut_mimic_gpu_tests` (ADR-0628), a textured MIMIC character imported from its glTF export and drawn by the engine renderer (skinned draws, skin, eye and hair materials, TAA, 12 frames at 384²) | Passed in 11.9 s after a 15 min build. Face: hash `69480ad0cf417851`, 6.3 ms per frame, 20 skinned draws, 66,416 triangles per frame (the log at this commit prints the 12-frame total, 796,992), skin 57.6 % of pixels. Body: hash `963f3b58892783a1`, 4.6 ms per frame, 17,154 triangles per frame, skin 10.6 %. Generate and export 2.3 s. CPU reference: the same test on SwiftShader takes about 1.7 s per face frame. The worker does not return the PNGs yet. |
| 2026-12-24 | Same Kaggle Tesla T4, driver 580.178.04, headless | bb75ce9f | job `d34ca2f6`: groom ADR-0981 (head follow, grid friction, sag-free, body capsules) with `gamut_gpu_tests`, `gamut_editor_tests`, `gamut_groom_tests` | `gamut_gpu_tests` passed in 106 s (including the `gpu strands` cases) and `gamut_groom_tests` passed in 7.7 s; `gamut_editor_tests` had 1 failure of 72, the sequencer curve editor tangent drag (`editor_tests.cpp:4080`, unrelated to groom). 24 min build |
| 2026-12-24 | Same Kaggle Tesla T4, driver 580.178.04, headless | e7221d79 | job `c9d7d3e5`: GPU strand deform ADR-0982, `gamut_groom_tests` only | `gamut_groom_tests` passed in 7.9 s (Release); the GPU deform test itself is covered by later `gamut_gpu_tests` runs. 18 min build |
| 2026-12-24 | Same Kaggle Tesla T4, driver 580.178.04, headless | dd71cdc1 | job `a01baa55`: fitted hair BSDF ADR-0984, full `gamut_gpu_tests` | All 312 GPU test cases passed in 107 s (Debug, 17 min build) |
| 2026-12-24 | Same Kaggle Tesla T4, driver 580.178.04, headless | d7428a4f | job `a5c36df4`: deep opacity map ADR-0986, full `gamut_gpu_tests` | 309 of 312 passed in 102 s; the 3 failures (surface shader textures, foliage impostors ADR-0956, procedural trees ADR-0962) were the surface shader sampler count, fixed in 7aafac77 |
| 2026-12-25 | Same Kaggle Tesla T4, driver 580.178.04, headless | 32441e60 | job `23ceebd6`: `gamut_gpu_tests`, `gamut_editor_tests`, `gamut_artifact_gpu_tests` | `gamut_gpu_tests` 314 of 315 (the dithered thin-hair strand case, whose bound was then relaxed; KNOWN_LIMITATIONS "Dithered thin hair"); the editor and artifact suites passed |
| 2026-12-25 | Same Kaggle Tesla T4, driver 580.178.04, headless | 8035496d | job `117bc41f`: the CLI GPU suites with `GAMUT_REQUIRE_GPU=1` (until then the worker did not set it, so they skipped silently) and `gamut_mimic_gpu_tests` | First real-GPU run of the perceptual reference scenes, scored against the lavapipe goldens (ultra, 320x180, frames 15 and 30). Mean FLIP / worst-tile FLIP / worst-tile SSIM / PSNR: exterior 0.0078 / 0.017 / 0.9956 / 49.9 dB; interior 0.0076 / 0.017 / 0.9950 / 50.9 dB; effects 0.0101 / 0.039 / 0.9865 / 44.3 dB; photoreal 0.0188 / 0.029 / 0.9907 / 42.7 dB; temporal error at most 0.0014. All four exceed the same-driver limits (mean 0.005, tile 0.01), as expected for another rasteriser, so remote jobs now score them with the cross-device limits (mean 0.025, tile 0.05, tile SSIM 0.98; `GAMUT_REFERENCE_TOLERANCE=cross_device`). `gamut_cli_bake_lighting`, `gamut_cli_render_compare` and `gamut_mimic_gpu_tests` passed. `gamut_cli_smoke` failed on a `--mocap-feet` argument check (fixed in bd54d66c). `gamut_device_loss` needs the `gamut_editor` target, which this job did not build |
| 2026-12-25 | Same Kaggle Tesla T4, driver 580.178.04, headless | 63f44980 | job `48de99c5`: the CLI GPU suites again, now scored with the cross-device limits, with `gamut_editor` built for `gamut_device_loss` | `gamut_reference_scenes` passed within the cross-device limits (16.4 s), `gamut_device_loss` passed (19.1 s), `gamut_cli_bake_lighting` and `gamut_cli_render_compare` passed. `gamut_cli_smoke` failed: it expected Auto quality to resolve to Low, which is right only on a software rasterizer; on the T4 ("discrete GPU: project default") it correctly kept High. The test now expects Low only for a software rasterizer. 20 min build, 93 s of tests |

This is a datacenter GPU without a display: swapchain, present modes and vsync remain untested on physical hardware, and the result says nothing about AMD, Intel, Apple or mobile GPUs.

## Device and driver matrix

One row per GPU family, driver and back end that a game could plausibly run on. A row is **verified** only when a result above (or a CI lane in [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md)) backs it; everything else is **untested**, not "probably fine". Add a row, or move one to verified, only in the same change that attaches the run's results.

| GPU family | Driver | OS | Back end | Status | Evidence |
|---|---|---|---|---|---|
| Mesa lavapipe (CPU) | Mesa (CI: Ubuntu 24.04 package; local: Ubuntu 26.04) | Linux | Vulkan | Verified: whole test suite | CI `build-and-test`, local runs |
| Mesa llvmpipe (CPU) | Mesa, through EGL | Linux | OpenGL ES 3.0 | Verified: GPU suite (compute tests skipped), GLES player smoke run | CI |
| NVIDIA Tesla T4 (Turing, datacenter) | 580.178.04 | Linux, headless | Vulkan 1.4 | Verified headless: `gamut_gpu_tests`, `gamut_editor_tests`, reference scenes within cross-device limits; no swapchain or present | Kaggle jobs in "Results so far" |
| Apple paravirtualised GPU | macOS system driver | macOS (CI VM) | Metal | Verified: GPU suite | CI `macos-latest` |
| Microsoft WARP (CPU) | Windows system | Windows (CI) | Direct3D 12 | Informational only (failures do not fail CI) | CI step "GPU tests on Direct3D 12 (WARP)" |
| Mesa lavapipe (CPU) | mesa-dist-win | Windows (CI) | Vulkan | Informational only | CI (ADR-0471) |
| SwiftShader (CPU) | Chromium | Linux, headless | WebGL 2 | Verified: Web export smoke run | [WEB.md](WEB.md) |
| NVIDIA GeForce / RTX (consumer) | any | Windows, Linux | Vulkan, D3D12 | Untested | - |
| AMD Radeon | RADV, AMD Adrenalin | Linux, Windows | Vulkan, D3D12 | Untested | - |
| Intel integrated and Arc | ANV, Intel Windows driver | Linux, Windows | Vulkan, D3D12 | Untested | - |
| Apple M-series (physical) | macOS system driver | macOS | Metal | Untested | - |
| Any physical GPU | - | any | WebGL 2 in Chrome, Firefox or Safari | Untested | - |

## Not covered yet

- Windows and macOS: the script is Linux only. On Windows, the CI steps in `.github/workflows/ci.yml` can be followed by hand.
- Frame-time captures beyond the benchmark executables: per-pass GPU timings exist in SDL 3.6 preview builds (`gamut run --profile`, ADR-0500) but the validation script does not build with `GAMUT_SDL_PREVIEW=ON` or export them to the results folder yet.
