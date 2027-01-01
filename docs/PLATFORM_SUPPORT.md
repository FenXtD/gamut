# Platform support matrix

A table of what has been built and what has actually run, per platform. Those are different columns
on purpose.

What has actually been executed on each platform. The rows were first checked against `.github/workflows/ci.yml` on 2026-11-22 and have been updated row by row since. "CI" means the GitHub-hosted runners in `.github/workflows/ci.yml`; none of them has a physical GPU. "Local" means the maintainer's Ubuntu 26.04 machine (GCC 15.2, Mesa lavapipe software Vulkan). No physical Apple device has been used. The platform backlog is in [SCORECARD.md](SCORECARD.md). To add a physical-GPU row, run `tools/hardware/run_validation.sh` on the machine and attach its results ([HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md)).

| | Linux x64 | Windows x64 | macOS arm64 | Web / iOS / consoles |
|---|---|---|---|---|
| Compiler | GCC 13+ (CI: Ubuntu 24.04 GCC 13, local GCC 15.2), Clang 18+ | MSVC 2022 `/W4 /WX` | Apple Clang (CI `macos-latest`) | - |
| Engine, editor, CLI, player build | CI Debug + Release, local | CI Debug + Release (broken 2026-12-22 to 2026-12-24 by an MSVC 14.52 compiler crash, see KNOWN_LIMITATIONS.md) | CI Debug + Release | Not started |
| Non-GPU test suites | CI + local, all pass | CI; not run 2026-12-22 to 2026-12-24 while the build failed | CI, all pass | - |
| GPU test suites (rendered output pixel-probed) | Vulkan via lavapipe, CI + local; the whole GPU suite also runs on the OpenGL ES 3.0 backend (Mesa llvmpipe through EGL, compute tests skipped) plus a GLES player smoke run | Vulkan on Mesa lavapipe (mesa-dist-win 26.3.2) in a CI step added 2026-12-19, informational and since ADR-2517 run only weekly or when a manual CI run asks for it: the Vulkan loader finds no driver (`vkCreateInstance: Found no drivers!`), so every test that needs a device fails (2026-12-31 Release runs: 43 of about 340 cases pass). D3D12 on WARP, informational: the first GPU test case (`gpu_alpha_coverage_tests.cpp`) crashes with SIGSEGV and the remaining cases are skipped | Metal on CI's Apple GPU (paravirtualised), pass | - |
| Sanitizers | ASan + UBSan, TSan on non-GPU suites (CI, local) | - | - | - |
| Graphics backend | Vulkan; OpenGL ES 3.0 fallback | Vulkan by default; Direct3D 12 with `GAMUT_GPU_DRIVER=direct3d12` or, with `GAMUT_GPU_D3D12_FALLBACK=1`, when no Vulkan driver exists (the first WARP runs crashed in the first draw test; precompiled shaders only, so no terrain, eye or custom surface shading yet; CI runs it on WARP, informational) | Metal | - |
| Editor | Used daily (local, Xvfb in tests) | Builds; never launched interactively | Builds; never launched interactively | - |
| `gamut export` | Verified (smoke test runs the export) | Builds; export path exercised by tests | Builds; export path exercised by tests | - |
| Audio output | miniaudio; tests mix with no device (`GAMUT_NO_AUDIO=1`) | Same | Same | - |
| Gamepad / touch | SDL3 gamepad tested via injected events | Same code path | Same code path | - |
| Headless core (`-DGAMUT_WITH_GRAPHICS=OFF`: no SDL, no GPU) | CI `headless` job builds with warnings as errors and runs its tests (since 6b7b9cc1) | - | - | - |
| Physical hardware validation | Headless only: one datacenter NVIDIA Tesla T4 on Vulkan through Kaggle (2026-12-23 to 2026-12-25), GPU, editor and reference-scene suites pass; no swapchain or presentation ([HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md)). The maintainer's desktop uses a software rasteriser | None | None | - |

Status labels used in docs: **verified** (executed and checked on that platform), **builds** (compiles and links, possibly runs non-GPU tests), **untested** (code exists, never executed), **not supported**.

Pre-release builds (RELEASE_PROCESS.md) run on the same hosted runners as releases, so they add no hardware coverage. The systems-excellence work of 2026-12-27 (ADR-1299 to ADR-1302) was tested locally in a 2-core Linux build machine (Debug, GCC). No GPU suite was run there, and no physical GPU was used.

## Known platform gaps

- Windows rendering has never been executed: CI runners have no GPU driver, and no Windows machine with a GPU was available. Treat the Windows editor and player as **builds, untested**.
- macOS rendering runs in CI on a virtualised Apple GPU; results differ slightly from lavapipe, so GPU test thresholds were measured on both.
- GPU device loss: SDL_GPU 3.4 exposes no device-lost or device-reset notification, so the RHI infers loss. The RHI counts failed command-buffer acquisitions, swapchain acquisitions and submissions; 30 consecutive failures of one kind (about half a second) mark the device lost. The player then recreates the device, its GPU context, cached assets and scene view on the same window and keeps the game running; after `--device-recoveries` losses (default 3), or when recreation fails, it stops with `GPU device lost: <operation> failed N times in a row (<driver message>)`, exit code 3 and an error dialog; the editor first writes unsaved scene edits to the autosave slot, which the next session offers to recover. Detection is verified with injected failures (`GAMUT_GPU_FAIL`) only; no real driver reset has been tested. On suspend/resume the player pauses the simulation and avoids a time jump; nothing is recreated.
- Per-pass GPU timings need SDL 3.6 timestamp queries: builds with `-DGAMUT_SDL_PREVIEW=ON` have them on Vulkan (verified on lavapipe only); Metal and D3D12 are untested; the stable SDL 3.4 build and OpenGL ES have none (CPU timings are always available).
- Web/WebAssembly: **builds**, and runs in headless Chromium on SwiftShader only (docs/WEB.md). Real GPUs, Firefox, Safari and mobile browsers are untested.
- iOS, XR and consoles: not started.
