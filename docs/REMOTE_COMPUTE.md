# Remote compute

Some jobs, like texture upscaling and batch renders, want a bigger GPU than most of us have lying
around. This page covers sending them to a free remote one. The engine never requires it.

`gamut::compute` (engine/compute) runs expensive, self-contained jobs on whatever compute is available: this
machine, or a remote GPU provider. Kaggle (2× Tesla T4) is the first remote provider; Google Colab is designed
for but **not yet usable** (see "Colab" below). The engine never depends on a remote provider: every workload
that has a remote implementation also has a local one, and the normal editor/build workflow does not touch this
module at all.

Status: **Partial / beta.** What is verified and what is not is listed in "Evidence" and "Limitations".

## Concepts

| Piece | What it does |
|---|---|
| `JobSpec` | workload name, JSON parameters, input files, requirements (GPU, min VRAM, internet, max runtime), priority, attempts, preferred provider, whether local fallback is allowed |
| `Job` | a spec plus persistent state. The ID is a BLAKE2b content hash of the spec **and the input bytes**: submitting the same request twice returns the same job and its existing result |
| `JobStore` | one directory per job: `job.json` (written atomically), `log.txt`, `inputs/` (copies, so retries and audits are reproducible) and `outputs/` (downloaded results plus `result.json` with per-file hashes) |
| `Provider` | reports `Capabilities` (GPUs, VRAM, CUDA, Vulkan if probed, concurrent session limit, quota left and reset time, workloads) and implements submit / poll / cancel / fetch |
| `Scheduler` | assigns queued jobs by priority and capability within each provider's concurrency limit; polls; downloads and **verifies every output hash**; retries recoverable failures of idempotent jobs with backoff; falls back to the local provider when allowed |

Busy and quota errors ("Maximum batch GPU session count of 2 reached") are recoverable: the job stays queued and
is retried, it is not failed and it is not silently moved elsewhere unless local fallback is allowed. A fallback
is recorded in the job's `metrics.fallback` so results never pretend to come from a GPU they did not run on.

## Workloads

| Workload | Local (this machine) | Kaggle worker |
|---|---|---|
| `probe` | lists local GPUs (none in CI) | `nvidia-smi` GPUs/VRAM/driver, CUDA via PyTorch, Vulkan ICD presence and `vulkaninfo` result, CPU/RAM/disk, internet reachability |
| `texture.upscale` | bicubic (deterministic, CPU) | Real-ESRGAN x4plus (RRDB) or realesr-general-x4v3 (SRVGG), fp16 on each T4 in parallel, tiled; a consistency check downsamples the result and compares it with the original (SSIM/PSNR) and rejects outputs below `min_consistency_ssim` (default 0.85) |
| `image.compare` | SSIM/PSNR/max-diff between two images (visual QA) | - |
| `engine.test` |, (needs internet and a GPU) | fetches `--param commit=<sha>` of the public repo (`repo=` to override), installs the NVIDIA Vulkan user-space driver matching the kernel driver plus Xvfb, builds `targets` (default `gamut_gpu_tests gamut_editor_tests`) and runs `ctest -R <tests>` with `GAMUT_HEADLESS_GPU=1`; refuses to run if Vulkan does not see the NVIDIA GPU, so results are never from a software fallback. `sdl_preview=1` builds against the pinned SDL preview (`GAMUT_SDL_PREVIEW=ON`) for per-pass GPU timestamps and sets `GAMUT_REQUIRE_GPU_TIMING`, so the timing tests and the groom frame cost fail rather than skip. `verbose=1` runs `ctest -V`, so the output of passing tests (for example the groom frame cost per tier, which the test only prints) is kept in `engine_test.log`. Outputs `engine_test.log`, `ctest.xml` (JUnit), `ctest_tail.log`, `summary.json` (phase timings, vulkaninfo, pass/fail summary) |

AI upscaling is only allowed for colour textures (`--param kind=color`). Normal, roughness and other data maps are
refused: super-resolution invents plausible detail, which for data maps is wrong material information. The original
input is never modified; results are new files in the job's `outputs/`.

Model weights are pinned by URL and BLAKE2b-256 in `tools/compute/worker/gamut_worker.py` (`MODELS`); a mismatch
fails the job. Real-ESRGAN code and weights are BSD-3-Clause (Xintao Wang et al.).

## Command line

`gamut-compute` is built with the headless tools (no graphics needed); the main CLI runs the same commands as
`gamut compute ...` (one shared implementation, `compute::run_cli`):

```
gamut-compute providers --refresh                 # GPUs, concurrency, quota
gamut-compute submit probe --gpu --provider kaggle --max-runtime 600 --wait 1800
gamut-compute submit texture.upscale --gpu --internet --input brick_albedo.png \
    --param model="realesrgan-x4plus" --param scale=4 --wait 3600
gamut-compute list | status <id> | log <id> | wait <id> | tick | script <id>
```

Options: `--store DIR` (default `~/.gamut/compute`, or `GAMUT_COMPUTE_STORE`), `--local-only` (never contact a
remote provider), `--direct-downloads` (fetch signed output URLs without the HTTP proxy). `script <id>` prints the
exact kernel source that would be uploaded, so it can be reviewed before anything runs remotely.

## Kaggle setup

1. Create a Kaggle account, verify the phone number (required for GPU), and create an API token.
2. Provide it in one of these ways (checked in this order): `KAGGLE_API_TOKEN`; `~/.kaggle/access_token` (or
   `$KAGGLE_CONFIG_DIR/access_token`); `KAGGLE_USERNAME` + `KAGGLE_KEY`; `~/.kaggle/kaggle.json`. Tokens are read at
   request time and sent only as an HTTP header through a private temporary curl config file, never on the command
   line, in job manifests, logs or kernel metadata.
3. `gamut-compute providers --refresh` must show `kaggle available`.

How it runs: each job becomes a private Kaggle script kernel `gamut-job-<id>` containing the worker plus the
job manifest and inputs embedded inline (up to 24 MB). The kernel runs on `NvidiaTeslaT4` with a session timeout of
`max(max_runtime, 300)` seconds, which bounds GPU cost even if the editor is closed. Outputs are listed with
`ListKernelSessionOutput`, downloaded and hash-verified. The free tier allows 30 GPU hours per week and two
concurrent GPU sessions per account, shared with the user's own notebooks; Gamut never cancels kernels it did
not create.

Kaggle's API has no "cancel session" call, so `cancel` on a running Kaggle job returns `Unsupported` and the job
ends at its session timeout. Keep `--max-runtime` small.

## Colab

Two official routes exist, neither usable unattended:

- **Colab MCP server** (`https://colaboratory.googleapis.com/mcp`). `tools/list` answers without auth and exposes
  `create_runtime`, `create_session`, `delete_session`, `execute_code`, `get_subscription`, `list_sessions`,
  `delete_runtime`, `get_runtime`, `list_runtimes`, `list_runtime_specs`. Calls need a Google OAuth token with the
  `https://www.googleapis.com/auth/colaboratory` scope (authorisation server `accounts.google.com`; no dynamic client
  registration) **and** `x-goog-user-project` naming a Google Cloud project with the Colab API enabled. Files move
  through the runtime's `connectionInfo.url` with the `X-Colab-Runtime-Proxy-Token` header (GET `/files/<path>`,
  PUT `/api/contents/<path>` base64, under 50 MB per request; the token lasts about an hour). `execute_code` returns
  after 600 s and can be reattached by execution ID.
- **`google-colab-cli`** (pip, 0.8.1 tested): a copy-paste OAuth code flow; its default tunnel needs no Cloud project.

Both need a one-time interactive Google sign-in by the account owner. That consent cannot be automated, and
Gamut will not handle Google passwords. Until it is given, Colab is **blocked**: no provider is registered and
nothing has been verified live. A Colab provider would implement the same `Provider` interface: `create_runtime`
(free T4 only, after `get_subscription` confirms no paid tier is used), upload with the runtime proxy, run the
same `gamut_worker.py` through `execute_code`, download outputs, then `delete_runtime`.

## Adding a provider

1. Implement `compute::Provider` (`capabilities`, `submit`, `poll`, `cancel`, `fetch`). Map busy/quota responses to
   `ErrorCode::Pending` and transient network failures to `NetworkError` so the scheduler retries them.
2. Report honest capabilities: unknown values stay unknown (e.g. `vulkan` is `std::nullopt` until a probe ran).
3. Reuse `tools/compute/worker/gamut_worker.py` (protocol 1: `run(job_dir, out_dir)` writes outputs plus
   `result.json` with BLAKE2b hashes) so results are identical across providers.
4. Read credentials at request time from the provider's own config; never write them to the store.
5. Add fake-transport tests next to the Kaggle ones in `tests/compute/compute_tests.cpp`.

## Evidence

- `tests/compute/compute_tests.cpp`: hashing, job IDs, store round trips, scheduler priority/limits/retry/backoff/
  fallback, local workloads, Kaggle request building, status mapping, output listing with unsafe names, quota
  parsing, and that a token is only sent when configured and never written to request bodies or the job store
  (fake transport).
- Worker on a local CPU (PyTorch 2.x CPU, 2 cores): Real-ESRGAN x4plus upscaled the 320×180 photoreal golden
  frame to 1280×720 in 13.3 s, consistency SSIM 0.958 (accepted); realesr-general-x4v3 on a 64×64 synthetic
  pattern took 0.10 s (SSIM 0.927); x4plus on the same synthetic stripes scored SSIM 0.792 and was **rejected** by the
  guard, as intended. Model files matched the pinned hashes and upstream SHA-256.
- Live, 2026-12-20: `gamut-compute providers --refresh` authenticated against Kaggle and reported 2× Tesla T4
  (15,360 MB each), two concurrent sessions and 29.4 GPU hours left this week. A GPU `probe` submission was
  correctly held in the queue while both GPU slots were in use by the account's own notebooks.
- Live GPU `probe`, 2026-12-20 (job `f0837910…`): succeeded on Kaggle. 2× Tesla T4 (driver 580.178, compute 7.5,
  14,911 MB usable each), CUDA 13.0, PyTorch 2.11.0+cu130, Python 3.13, 4 CPUs, 32 GB RAM, 20 GB disk. FP16 matmul
  measured 9.2 and 21.5 TFLOPS on the two GPUs (the first number includes warm-up). No NVIDIA Vulkan ICD ships in
  the image (`/etc/vulkan/icd.d` empty, no `vulkaninfo`); see "Vulkan rendering on Kaggle" for how it was added.
- Live GPU `texture.upscale`, 2026-12-20 (job `bfb799a4…`): Real-ESRGAN x4plus on `cuda:0` upscaled the same
  320×180 golden frame to 1280×720 in 4.46 s (5.9 s wall in the worker, 516 MB peak VRAM), consistency SSIM 0.994 /
  PSNR 37.6 dB (accepted), model BLAKE2b matched the pinned hash, and the output's hash was verified on download.
  The whole job took about 27 minutes from submit to download: Kaggle's queue, container start and package setup
  dominate, so remote GPU only pays off for batches, not single textures.
- Long waits: a `pplx credentials run` session used for `wait` can expire after a few minutes, after which polls
  fail with `CONNECT tunnel failed, response 407`. The job is unaffected; run `wait`/`tick` again in a fresh session
  (polling in short sessions is what was used here).

## Queue time

Kaggle GPU sessions can wait in Kaggle's queue for a long time (more than 40 minutes was observed for a T4 on
2026-12-22). `gamut-compute status` shows the remote phase as `metrics.remote_status` (`queued`, then `running`) and the log
records each change. Once a session seen queued starts running, the scheduler stores `remote_running_unix` and
`queue_seconds`, and `--max-runtime` counts from then, so queue time is never mistaken for run time. A session that was
never seen queued is timed from submission.

## Downloads behind a proxy

Kaggle output files are served from pre-signed `www.kaggleusercontent.com` URLs that need no credentials. If the
process that runs `gamut-compute` has `HTTPS_PROXY` set to a proxy that only allows the Kaggle API host, downloads fail
with `CONNECT tunnel failed, response 403`. Exempt the file host with `NO_PROXY=.kaggleusercontent.com,kaggleusercontent.com`
(curl honours it). A failed download never starts a new session: the job stays `running`, `metrics.fetch_failures`
counts the attempts and the next `tick` fetches again. After six failed downloads the job is retried, if attempts
remain, and otherwise fails.

## Vulkan rendering on Kaggle

Live, 2026-12-21 (MARY notebook `mary-gpu-stills` v9): the full Vulkan renderer ran on a Kaggle T4 and wrote eight
1920×1080 `ultra` stills of MARY's house (TAA, 4-cascade sun shadows, local shadows, SSAO, SSR, volumetric fog,
GPU occlusion culling). What it takes:

1. **The NVIDIA user-space driver.** The container has the kernel module (driver 580.178.04, `/dev/nvidia0..1`,
   `nvidiactl`, `nvidia-uvm`) but no Vulkan ICD. Download the matching `NVIDIA-Linux-x86_64-<ver>.run` from
   `us.download.nvidia.com/tesla/<ver>/`, extract it with `-x` (no install), copy `libGLX_nvidia`, `libnvidia-glcore`,
   `libnvidia-glvkspirv`, `libnvidia-gpucomp`, `libnvidia-tls`, `libEGL_nvidia`, `libnvidia-eglcore` and
   `libnvidia-glsi` to a directory on `LD_LIBRARY_PATH`, write an ICD JSON pointing at `libGLX_nvidia.so.<ver>` and
   remove the Mesa ICDs so nothing falls back to lavapipe. `vulkaninfo` then lists both T4s (Vulkan 1.4.312).
2. **An X display** for SDL's window: Xorg with the NVIDIA DDX (`nvidia_drv.so`, `libglxserver_nvidia`, `BusID`,
   `AllowEmptyInitialConfiguration`, `Virtual 1920 1080`) starts; Xvfb also works for the window itself.
3. **`GAMUT_HEADLESS_GPU=1`.** Presentation does not work there: `vkGetPhysicalDeviceSurfacePresentModesKHR` fails
   with `VK_ERROR_UNKNOWN` on both Xvfb and the NVIDIA Xorg (no `/dev/nvidia-modeset`; creating the node with `mknod`
   does not help), and NVIDIA has no `VK_EXT_headless_surface`, so `SDL_VIDEO_DRIVER=offscreen` fails too. With the
   variable set, `Device::attach_window` does not claim the window, `CommandBuffer::acquire_swapchain` returns an
   internal RGBA8 colour target of the window's pixel size, and presenting is a no-op. Screenshots, `--capture` and
   video read the player frame as before, so every capture path works.
4. **A binary for the container's glibc.** Release tarballs built against a newer glibc than Kaggle's Ubuntu 24.04
   need a bundled loader (`patchelf --set-interpreter`); building `gamut_cli` and `gamut_player_app` in the
   session instead (Release, tests, samples and benchmarks off) takes about 15 minutes on its 4 CPUs.

Wall time for the eight stills, including the build, the driver download and `gamut import` of MARY: about 45
minutes of one T4 session.

## Limitations

- Vulkan rendering on Kaggle needs the steps above (driver user-space libraries, an X display, `GAMUT_HEADLESS_GPU=1`);
  it is not a `gamut-compute` workload yet. Presentation itself (swapchain, present modes, vsync) cannot be tested there.
- Each Kaggle job carries roughly 20-30 minutes of queue and start-up overhead.
- T4 timings are desktop datacenter numbers and are not a substitute for mobile-device profiling.
- Inline inputs are limited to 24 MB per job (Kaggle datasets for larger inputs are not implemented).
- No cancel for running Kaggle sessions (API limitation); bounded by the session timeout.
- The Studio Compute panel is not done yet (command line only).
