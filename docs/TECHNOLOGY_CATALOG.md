# Gamut technology catalog

This page lists which modules make up each named Gamut technology, what they depend on, how mature
they are and what evidence backs them (ADR-1304). The names are umbrella identities for documentation and
communication. They do not rename folders, namespaces, classes or public APIs. Code keeps using
`engine/<module>` and `gamut::<module>`.

Rules for every entry:

- A Gamut technology is what Gamut implements. External libraries are listed as dependencies,
  never as part of the name. "Gamut Simulation Core" is Gamut's physics layer. Jolt and Box2D do the solving.
- Maturity uses the labels of [KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md) (Finished, Usable, Experimental). Finished subsystems are frozen; see "Finished subsystems are frozen" there (ADR-1335).
  Platform evidence is in [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md). Only the Vulkan backend has run on a
  physical GPU, headless on one datacenter NVIDIA Tesla T4 ([HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md));
  everything else ran on lavapipe, llvmpipe, WARP, SwiftShader and a virtualised Apple GPU.
- "Evidence" names the tests and benchmarks that exist, not a guarantee of zero defects.
- Name status: **adopted** (checked, no conflict found in game or graphics tooling), **provisional**
  (an unrelated product in a nearby field uses the name; always write it in full, "Gamut ..."),
  **not adopted**. These checks are web searches on 2026-12-27, not a trademark search; a name is
  cleared only when the maintainer says so.
- A new module must be added here, either to a technology or to the foundations list.

## Technologies

| Technology | Responsibilities | Modules | External dependencies (not Gamut's) | Maturity | Evidence | Main limitations | Name status |
|---|---|---|---|---|---|---|---|
| Gamut Studio | The editor: scenes, inspectors, graph editors, debuggers, Asset Store window | `editor/` | Dear ImGui, SDL3 | Usable on Linux | `tests/editor`, Xvfb UI tests | Windows and macOS builds never launched interactively | Adopted (existing) |
| Gamut RHI | Devices, resources, pipelines, swapchain, device-loss recovery | `rhi` | SDL_GPU (SDL3), which drives Vulkan, Metal, Direct3D 12 and OpenGL ES; Gamut does not own those APIs | Usable on the tested Vulkan path | GPU suites on lavapipe, llvmpipe (GLES), WARP (informational), CI's virtualised Apple GPU | No physical-GPU validation; device loss tested with injected failures only | Adopted (existing) |
| Gamut RenderFlow | Render graph, 3D and 2D pipelines, materials and surface shaders, scene extraction, VFX | `render`, `runtime`, `shadercompiler`, `particles` | glslang, SPIRV-Cross, meshoptimizer, KTX/Basis Universal, stb | Usable for tested paths; physical-device readiness unproven | `tests/render` pixel-probed GPU tests, reference-image metrics in RENDERING_ARTIFACTS.md, `benchmarks/render_bench.cpp` | See the rendering rows of KNOWN_LIMITATIONS.md | Provisional: Pulze sells a render-farm manager called [RenderFlow](https://www.pulze.io/products/renderflow), and an [arXiv paper](https://arxiv.org/html/2601.06928) uses the name for a rendering method |
| Gamut Asset Pipeline | Asset database, importers, cooker, packs, Asset Store installs | `assets`, `library`, `.vpak` in `core` | cgltf, meshoptimizer, Basis Universal, stb, zstd | Usable | `tests/assets`, `tests/library`, parser fuzz suite (`tests/robustness`) | See the Asset pipeline and Asset Store rows | Adopted. "Gamut Asset Forge" was not adopted: Kenney ships a game-asset tool called [Asset Forge](https://kenney.nl/tools/asset-forge), and the Asset Store already lists Kenney's kits |
| Gamut Worldstream | Large-world streaming: `.vworld` cells loaded around streaming sources, cell state persistence, terrain chunks and LOD | `world`, `terrain` | stb | Usable (terrain, ADR-1354; world cells) | `tests/world`, `tests/terrain` | See the Terrain and foliage row | Provisional, low risk: [Worldstream](https://www.worldstream.com/en) is a hosting provider (different field) |
| Gamut Simulation Core | Fixed-step simulation, Gamut's physics contract (components, queries, collision matrix, checkpoints), destruction, ragdolls, cloth, vehicles, convex decomposition | `gameplay` (Simulation), `physics` | [Jolt Physics](https://github.com/jrouwe/JoltPhysics) 5.7.0 and [Box2D](https://box2d.org/) 3.2.0 are the solvers; V-HACD for decomposition. Kept on purpose: no Gamut solver has shown an advantage over them | Usable | `tests/physics` (130 cases), `tests/gameplay`, `benchmarks/physics_bench.cpp`, budgets in ADR-0476 | See the Physics row | Adopted |
| Gamut Motion System | Clips, skinning, blend graphs, IK rig, foot placement, motion matching; physically controlled characters and creatures on powered ragdolls (balance, stepping, protective falls, fatigue, injury; ADR-1311) | `animation`, `embody` | none beyond core; `embody` drives ragdolls through Gamut Simulation Core, whose solver is Jolt | Usable (motion matching too, ADR-1360; the IK rig since ADR-1344; `embody` Experimental) | `tests/animation`, `benchmarks/animation_bench.cpp`, `tests/embody` (13 cases), `gamut_bench_embody` | See the Animation and Embodiment rows | Adopted |
| Gamut Audio Runtime | Mixer, buses, voices, reverb and convolution, acoustics, microphone voice detection | `audio` | miniaudio for device input and output only | Usable | `tests/audio` (64 cases), `benchmarks/audio_bench.cpp` | See the Audio and Acoustics rows; the capture callback no longer blocks (ADR-1300) | Adopted |
| Gamut Intelligence | Behaviour trees, blackboard, perception | `ai` | none | Usable | `tests/ai` (22 cases) | See the Gameplay AI row | Adopted as a full name only. Never "GI", which means global illumination in the renderer |
| Gamut Navigation System | Navmesh (single or tiled), agents, crowd steering, road-traffic lane graph | `navigation`, `traffic` | Recast/Detour | Usable (traffic too, ADR-2621) | `tests/navigation` (41 cases), `tests/traffic`, `benchmarks/navigation_bench.cpp`, `gamut_bench_traffic` | See the Navigation and Traffic rows | Adopted |
| Gamut Network Runtime | Sessions, replication, snapshot deltas, prediction, interpolation, relevancy, rate limits | `net` | ENet for the UDP transport | Usable (ADR-1359) | `tests/net` (59 cases), the Ridge Run co-op CTest `gamut_sample_ridge_run_multiplayer`, including hostile-packet tests (ADR-1299) | See the Networking row | Adopted |
| Gamut Logic Framework | Luau scripting API, visual graphs compiled to Luau, no-code behaviours | `script`, `graph` | Luau VM | Usable (visual scripting too, ADR-1338) | `tests/script`, `tests/graph`, API snapshot lint, `benchmarks/script_bench.cpp` | See the Scripting row | Adopted |
| Gamut Extension Framework | Native plugins: `.vplugin` manifests, C ABI, dependency order, load and init failure handling, Studio plugins | `plugin` | none | Usable for trusted native code | `tests/plugin` (13 cases) | Native plugins are trusted code. There is no sandbox and no capability permissions, so it is not for untrusted mods | Adopted |
| Gamut Compute Fabric | Task graph and job system; remote and local compute jobs (job store, scheduler, local and Kaggle providers) | `core` (jobs), `compute` | libcurl, stb | Usable (jobs), Experimental (remote compute) | `tests/core` jobs cases, `tests/compute` (9 cases), `benchmarks/schedule_bench.cpp` | See REMOTE_COMPUTE.md; Kaggle needs the user's credentials | Provisional: Cornelis Networks' [Active Compute Fabric](https://www.cornelis.com/technology/active-compute-fabric), [ComputeFabric Ltd](https://www.computefabric.co.uk/) and [CapIX](https://www.capix.network/) use the name in computing |
| Gamut Diagnostics Suite | Profiler zones, crash reports and symbolisation, `gamut diagnose` bundles, Studio Frame Debugger, memory snapshots | `core` (profiler, crash), `player` (diagnose), `editor` (debuggers), `tools/crash` | RenderDoc (optional, external capture) | Usable for CPU | `tests/core`, `tests/export` | See the Debugging and profiling row | Adopted. It covers real tools, not loose helpers |
| Gamut Build Pipeline | Export, `.vpak` packaging, project validation (`gamut check`), release and pre-release tooling | `player` (export, check), `tools/release`, `.github/workflows/release.yml`, `prerelease.yml` | CMake, compilers, GitHub Actions | Usable on the host platform | `tests/export`, `tests/tools/release_tests.py`, CI smoke runs; sharded CI suites and `release.py prepare` (ADR-1312) | No signing, notarisation or installers (RELEASE_PROCESS.md) | Adopted |
| Gamut Anatomy | Parametric bodies, sockets, measurements, GLB writer | `anatomy` | ufbx (FBX motion capture), ENet, stb | Usable (the Robot Arena announcer, ADR-1347) | `tests/anatomy` | See the Gamut Anatomy row | Adopted (existing) |
| Gamut MIMIC | Human generator and strand hair (MIMIC Human, MIMIC Groom) | `human`, `groom` | none at run time (MakeHuman-compatible data) | Experimental to Usable by feature | `tests/human`, `tests/groom`, `benchmarks/groom_bench.cpp` | See the MIMIC, Human generator and Groom rows | Adopted (existing) |

## Foundations without a product name

These modules are shared infrastructure, or small enough that a brand would add nothing. They keep
their module names:

- `core`: errors, logging, JSON, file system, memory, math, hashing. Its jobs, profiler and packs belong to the technologies above.
- `platform`: SDL3 windows, input, lifecycle.
- `ecs`: the archetype world, queries and command buffers.
- `scene`: entities with UUIDs, hierarchy, reflection, serialisation.
- `project`: manifest, templates, component registration.
- `text`: shaping (HarfBuzz) and layout.
- `ui`: Dear ImGui on the RHI.
- `gameui`: in-game UI.
- `tilemap`, `sequencer`, `procgen`: feature modules. They are documented in their own rows of KNOWN_LIMITATIONS.md.

## Dependencies

Versions, licences and reviewed advisories for every dependency named above are in
[THIRD_PARTY_AND_LICENSES.md](THIRD_PARTY_AND_LICENSES.md), pinned in `cmake/GamutDependencies.cmake`.
