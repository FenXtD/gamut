# Visibility and world residency

How Gamut avoids drawing, simulating and keeping in memory things the player can't see, with phones
in mind from the start.

How Gamut avoids rendering, simulating and keeping in memory world content the player does not need right now, with phones as a first-class target. This is the audit asked for in issue #5: what exists on `main`, how the parts connect, what was missing, and what was changed. Each decision is recorded in [TECHNOLOGY_DECISIONS.md](TECHNOLOGY_DECISIONS.md); the limits that remain are in [KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md).

## Audit of `main` (2026-12-18)

Every area the issue lists already had an implementation. None of them was duplicated; they were not coordinated in two places (memory budget and streaming), and the mobile defaults left the memory budget off.

| Area | Where | What it does | Decision |
|---|---|---|---|
| Frustum culling | `engine/render/src/scene_renderer.cpp`, `engine/runtime/src/scene_rendering.cpp` | Per-draw bounds against the camera frustum, two-phase on the job system for large frames; receiver-aware shadow cascade culling; tilemap and sprite camera culling | ADR-0228, ADR-0124, ADR-0256 |
| Occlusion culling | `engine/render/src/scene_renderer.cpp` | GPU Hi-Z depth pyramid from the previous frame and indirect draws (conservative: a draw is culled only when its bounds are behind the pyramid; needs compute) | ADR-0051 |
| Mesh LOD | `engine/render/src/mesh_optimize.cpp`, `scene_renderer.cpp` | meshoptimizer discrete LODs, screen-size selection with hysteresis per motion id, dithered cross-fade, per-cascade shadow LOD, retained instance groups with cluster culling and LOD | ADR-0049, ADR-0077, ADR-0184, ADR-0132, ADR-0162, ADR-0251 |
| Asset loading | `engine/assets/include/gamut/assets/async_loader.hpp` | Background decode with priorities, bounded decodes in flight, per-frame upload byte budget | ADR-0087 |
| Residency and eviction | `engine/runtime/include/gamut/runtime/scene_rendering.hpp` (`GpuAssetCache`) | Byte budget over resident textures and models, idle-LRU eviction (assets used in the last `min_idle_frames` are never evicted), mip streaming by projected footprint, budget-forced mip drops | ADR-0088, ADR-0089, ADR-0092 |
| World streaming | `engine/world/include/gamut/world/world.hpp` (`WorldStreamer`) | Grid cells around streaming sources with an unload margin (hysteresis), background reads, activation gated on cell assets with a bounded wait, cancelled loads, cell state kept across unloads and in save games | ADR-0090 |
| Simulation relevance | `engine/gameplay/include/gamut/gameplay/sim_lod.hpp` | Four distance tiers with hysteresis and staggering; skipped frames are given back as summed delta, so simulated time stays exact. Used by AI trees, animators, Rotator, Oscillator and traffic | ADR-0165 |
| Other budgets | `engine/particles`, `engine/animation`, `engine/audio` | Particle simulation LOD and budget, skeleton LOD, audio voice budget with virtual voices | ADR-0210, ADR-0213, ADR-0221 |
| Device policy | `engine/render/include/gamut/render/device_class.hpp` | Quality tier from GPU family, RAM and compute ("auto") | ADR-0127 |

Physics is not scheduled by relevance on purpose: Jolt and Box2D put resting bodies to sleep themselves, and skipping steps of awake bodies would change outcomes. Navigation tiles are not streamed with cells (see KNOWN_LIMITATIONS).

### Gaps found

1. **No memory budget on phones by default.** `rendering.asset_budget_mb` defaulted to 0 (unlimited) and `texture_streaming` to off, on every platform. A phone with 3 GB of RAM kept every texture and model it had ever drawn until the OS killed the game. Budgets existed but nothing chose one.
2. **Streaming ignored memory.** The world streamer loaded the same cells whether the asset cache was empty or over its budget. Under pressure the cache could only evict idle assets while new cells kept arriving.
3. **No prefetch.** Cells loaded only once a source was within their radius, so a fast car or a falling camera reached cells that were still reading, and the bounded dependency wait then activated them with assets missing.

### Risks that were measured or reasoned, not assumed

- Over-unloading near the player would break triggers and scripted sequences. The cell a source stands in is never unloaded, whatever the pressure; unloaded cells keep their state, so nothing is lost when they come back.
- Prefetch on a teleport would request cells on the far side of the map. The look-ahead is capped at twice the load radius.
- Changing the default budget could change desktop behaviour. "auto" resolves to unlimited on desktop, so desktop runs are unchanged.

## What changed

- **Device-aware budgets.** `rendering.asset_budget_mb` gains -1, "auto", the new default. `render::residency_policy` turns the device profile into a budget: on phones a sixth of system RAM, 256 MB to 1536 MB in 64 MB steps (512 MB when RAM is unknown, three quarters of it at the Low tier) with texture streaming on; on desktop no budget. An explicit 0 still means unlimited and is now saved, so a project can opt out.
- **Pressure-aware streaming.** `world::residency_pressure` maps the cache's fill to 0 below 85 % of the budget, rising to 1 at the budget, and 1 when the cache reports it could not get under it. The player passes it to `WorldStreamer::set_pressure` every frame. At full pressure load radii shrink to `pressure_min_scale` (0.5) and prefetch stops; the source's own cell stays.
- **Prefetch.** `StreamingSource` carries a velocity, which `gather_sources` estimates for streaming-source entities (and the player for the camera fallback). A source also wants the cells within its load radius of where it will be in `prefetch_seconds` (2 s); those load after every cell needed now and are kept while predicted.

## Decoded-asset backpressure

The asynchronous asset loader now has a separate decoded-payload high-water mark
(`AsyncLoadingSettings::max_decoded_bytes`, default 256 MiB). The per-pump upload budget
still controls how much data is handed to the GPU in one pump; the new limit controls how much
decoded CPU-side payload may wait between worker completion and upload. When the queue reaches
the limit, dispatch pauses until uploads release decoded payloads. A single asset larger than the
limit is still allowed when the queue is empty, so large models cannot deadlock the loader.
Because already-running worker jobs cannot be sized before decoding, the limit is soft and may
be exceeded by the in-flight batch. Set it to 0 to disable the high-water mark.

This bounds one previously unbounded queue, not total process or GPU memory. It does not include
decoder scratch allocations, in-flight decode peaks, render targets, environment maps, audio,
scripts or other CPU allocations. Those remain separate resource-accounting work.

## Budget behaviour on phones

| System RAM | Asset budget (Medium/High) | Low tier |
|---|---|---|
| 2 GB | 320 MB | 192 MB |
| 3 GB | 512 MB | 384 MB |
| 4 GB | 640 MB | 448 MB |
| 6 GB | 1024 MB | 768 MB |
| 8 GB | 1344 MB | 960 MB |
| 12 GB and more | 1536 MB | 1152 MB |
| unknown | 512 MB | 384 MB |

These numbers are conservative engineering defaults, not measurements: the budget covers only cache-owned textures and models, while render targets, shadow maps, audio, scripts and the CPU heap share the rest. They have not been validated on physical phones.

### Failure and fallback paths

- Over budget with every asset in use: nothing visible is evicted; with streaming on, the largest in-use textures drop mip levels instead; the world keeps fewer cells until the fill falls.
- A cell's assets late or missing: the cell waits up to `max_wait_updates` and then activates anyway, so gameplay never blocks on art.
- A cell that fails to read stays Failed and is logged once.

## Validation

Tests (headless build, `cmake -S . -B build/h -G Ninja -DCMAKE_BUILD_TYPE=Release -DGAMUT_WITH_GRAPHICS=OFF`):

- `gamut_world_tests`: prefetch ahead of a moving source and ordering after current cells, prefetch off, unload of prefetched cells when the source stops; pressure shrinking radii, keeping the source's cell even at a zero scale, cells and their state returning when pressure ends, clamping; the pressure curve; source velocity estimation and the fallback velocity. A seeded stress case runs 600 updates of teleports, fast movement in random directions and flapping pressure with cells read on two worker threads, and checks after every update that each cell is wholly present or absent, nothing is duplicated, an edited prop keeps its edit, and leaving the world leaves no entities behind.

Tests (graphics build, `-DSDL_UNIX_CONSOLE_BUILD=ON` on machines without X11 or Wayland headers):

- `gamut_render_tests` (`residency policy: ...`): budgets per RAM size and tier, 64 MB steps, desktop unchanged.
- `gamut_project_tests`: auto is the default, an explicit 0 is saved and kept, values below -1 are rejected.

No CPU, GPU or memory measurements were taken for this change; there is no phone in the test environment and the policy does not alter desktop frames. Profiling methodology for future captures: on the device, play the same recorded input (`--replay`) twice, once with `asset_budget_mb` at -1 (auto) and once at 0, with `--profile`; compare frame times, `resident_bytes`, `evicted` and `budget_drops` (`GpuAssetCache::residency()`) and the streamer's `pressure_unloads`, `prefetching` and `dependency_timeouts` (`WorldStreamer::stats()`), and record the device, OS build and RAM with the numbers.
