# Competitive research

Owner: `gamut_researcher`. These notes are dated gap analyses of Gamut against Unreal Engine,
Unity, Godot and, where it helps, Bevy and other engines. Conclusions go into
[docs/SCORECARD.md](../docs/SCORECARD.md) and become tasks in [TASKS.md](TASKS.md). Cite a source
for every claim about a competitor, and give the version and the date you checked it.

Last full pass: 2026-12-31 (T-017). Gamut's own state comes from
[docs/KNOWN_LIMITATIONS.md](../docs/KNOWN_LIMITATIONS.md) and the scorecard rows. Competitor
capability comes from each vendor's own release notes and manuals. None of it has been benchmarked
by us, so read "has X" as "documents X".

## Competitor versions checked

| Engine | Version checked (2026-12-31) | Direction | Sources |
|---|---|---|---|
| Unreal Engine | 5.9 (released 2026-12-10); 5.8 (June 2026); UE6 Early Access planned for end of 2027 | Verse and Scene Graph, MCP-based agent tooling, web and XR targets | [UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US), [UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8), [The road to UE6](https://www.unrealengine.com/news/the-road-to-ue-6) |
| Unity | 6.7 LTS (2026-12-09); 6.6; Unity 7 in early 2027 | CoreCLR, ECS and Input System in core, URP as the one renderer, CLI for agents | [Unity 6.7 LTS blog](https://unity.com/blog/unity-6.7-lts-is-now-available), [New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67), [New in Unity 6.6](https://docs.unity.com/en-us/engine/6000.6/manual/whats-new/unity66) |
| Godot | 4.8 (December 2026); 4.9 in development | Polish, QoL, performance, XR and Android | [Godot 4.8](https://godotengine.org/releases/4.8/), [Godot 4.7](https://godotengine.org/releases/4.7/), [Godot 4.6](https://godotengine.org/releases/4.6/), [4.8 feature list](https://docs.godotengine.org/en/4.8/about/list_of_features.html) |
| Bevy | 0.20 (2026-10-08) | Rust ECS, GPU-driven renderer, editor still forming | [Bevy 0.20](https://bevy.org/news/bevy-0-20/), [Bevy 0.19](https://bevy.org/news/bevy-0-19/) |

The scorecard compares against Unity 6.6. Unity 6.7 LTS shipped three weeks later and is the version
studios will adopt, so this pass also notes 6.7 changes.

## How to read the rows

Each row of the scorecard gets: Gamut today, what the competitors document, the gap, and a
recommendation that a 2-core, CPU-only Linux sandbox (Mesa lavapipe) can build and verify.
"Filed" names the TASKS.md row. Reliability work (backlog N1 to N4) still comes first, as the
scorecard says; the tasks filed here are sized to run beside it, not ahead of it.

## Gap analysis by scorecard row (2026-12-31)

### Rendering

**Global illumination** (Functional, target Validated)
- Gamut: probes and irradiance volumes, baked lightmaps, screen-space GI. No world-space dynamic GI.
- UE 5.8 added Lumen Lite: irradiance-field probes with probe occlusion, about twice as fast as Lumen high quality, the default on handhelds and at 60 fps on Switch 2 ([UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8), [Lumen Performance Guide](https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.8)).
- Unity 6.7 adds real-time indirect lighting with Surface Cache GI in URP and deprecates Enlighten, plus an API to add and remove light probes at runtime ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Godot 4.8 ships VoxelGI, SDFGI, SSIL and LightmapGI, and 4.8 added multi-bounce ambient-occlusion approximation (on by default in new projects) and directional lightmap specular ([Godot 4.8](https://godotengine.org/releases/4.8/), [4.8 feature list](https://docs.godotengine.org/en/4.8/about/list_of_features.html)).
- Gap: world-space dynamic GI is out of scope for now (scorecard "not pursued"), but Lumen Lite shows the cheap tier is probes plus probe occlusion, which is exactly the scorecard's "probe visibility removes the leak" criterion. Multi-bounce AO is a small, cheap win.
- Recommendation: (1) probe visibility (per-probe depth moments, Chebyshev test) scored with FLIP on a thin-wall scene; (2) multi-bounce AO term. Both are Full in the sandbox. Filed: T-022 (multi-bounce AO). Probe visibility is already a scorecard criterion; render should take it after T-012.

**Virtualised geometry** (Experimental, target Functional)
- UE 5.9 reworked Nanite culling into multiple passes that split simple and complex work and adapt traversal fanout ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Bevy 0.20 adds mesh shaders beside its meshlet path ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)).
- Gap: GPU cut selection and culled shadow passes, as the scorecard says. Unity and Godot have no equivalent, so this is a UE/Bevy comparison only.
- Recommendation: keep it behind T-013 (GPU scene buffer), since GPU cut selection needs it. No new row.

**Shadows** (Functional, target Validated)
- Godot 4.8 supports PCSS-like blur for all light types in Forward+ and added screen-space contact shadows for directional lights ([4.8 feature list](https://docs.godotengine.org/en/4.8/about/list_of_features.html), [Godot 4.8](https://godotengine.org/releases/4.8/)). Unity 6.7 adds slope-scale depth bias for URP shadows ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)). UE 5.9 deprecates legacy ray-traced shadows in favour of MegaLights ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Gap: contact-hardening (PCSS) for sun and local lights is the scorecard criterion and Godot already ships it on every light type.
- Recommendation: PCSS with a lavapipe reference image (Full). It sits with the render lane's existing shadow work (T-013); I raised it with render rather than filing a duplicate.

**Reflections** (Functional, target Validated)
- Unity 6.7 adds SSR to URP ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)); Godot 4.6 reworked SSR ([Godot 4.6](https://godotengine.org/releases/4.6/)); UE 5.8 Lumen Lite falls back to SSR plus rough specular from GI at medium quality ([Lumen Performance Guide](https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.8)).
- Gap and recommendation: covered by T-012 (roughness-aware SSR with probe fallback). The UE medium tier confirms that SSR-to-probe fallback is the industry's low tier too.

**Temporal upscaling** (Experimental, target Functional)
- Gamut: TAAU, plus a Catmull-Rom spatial upscale with RCAS-style sharpening (`upscale_sharpen.frag`, ADR-0066). No FSR 2/3, DLSS or XeSS.
- Unity 6.7 replaces the single upscaling filter with an Upscaler Priority list on an `IUpscaler` framework: STP, FSR 1 to 4, DLSS 4.5, MetalFX, PSSR, and the first one the device supports wins ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67), [Unity upscaling framework post](https://discussions.unity.com/t/upscaling-improvements-a-new-framework-and-more-upscalers-than-ever/1743195)).
- Godot 4.8 offers FSR 1, FSR 2.2 and MetalFX; its FSR 2.2 is implemented on top of its RenderingDevice abstraction rather than AMD's reference backend ([Godot rendering architecture](https://docs.godotengine.org/en/4.8/engine_details/architecture/internal_rendering_architecture.html), [Godot Viewport docs](https://docs.godotengine.org/en/4.8/classes/class_viewport.html)).
- Gap: the scorecard target (FSR 2 or 3 behind the RHI) is proven feasible by Godot's port onto an RHI, which answers our earlier open question about SDL_GPU. A plain FSR 1 port adds little, because Gamut's spatial path already has RCAS.
- Recommendation: an upscaler interface with a priority list and capability fallback first (Full), then an FSR 2.2 port behind it with FLIP-scored ghosting and disocclusion scenes. Filed: T-021.

**GPU-driven rendering** (Experimental, target Functional)
- Bevy 0.19 cut `many_cubes` from 49.47 ms to 18.77 ms with GPU-driven rendering ([Bevy 0.19](https://bevy.org/news/bevy-0-19/)). Unity 6.7 adds tools to analyse the GPU Resident Drawer and turns static batching off by default in new projects ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Gap and recommendation: covered by T-013. Suggest render reports a `many_cubes`-style counter budget so the result can be compared against Bevy's published numbers.

**Hair and groom** (Experimental, target Functional)
- UE 5.9 only fixes groom bugs this cycle ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)); Unity and Godot have no built-in strand system.
- Gap: Gamut's gap is reliability (N2 Alembic fuzzing), not features. Groom is unassigned; no task filed.

**Volumetrics** (Functional, target Validated)
- UE 5.8 added Fog Screen Space Scattering (Experimental) ([UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8)); Godot has global volumetric fog reacting to lights and shadows ([4.8 feature list](https://docs.godotengine.org/en/4.8/about/list_of_features.html)).
- Gap: local-light shadows in the froxel fog (scorecard criterion). Sandbox Full with a reference image. Left to render after T-012/T-013; not filed now to avoid overloading the lane.

**Materials** (Functional, target Validated)
- UE 5.7 made Substrate production-ready ([UE 5.7](https://www.unrealengine.com/news/unreal-engine-5-7-is-now-available)); Godot 4.8 added visual-shader node groups ([Godot 4.8](https://godotengine.org/releases/4.8/)); Unity 6.7 adds stencil and depth overrides in Shader Graph and global shader debug-symbol settings ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)); Bevy 0.20 moved to WESL shaders ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)).
- Gamut: material graphs (ADR-0062) compile to a GLSL surface function, but they have no reusable functions or subgraphs. User functions (ADR-0269) exist only in the visual-script domain (`engine/graph/include/gamut/graph/graph.hpp`), so every material repeats shared node chains.
- Gap: DXIL (X2) blocks the scorecard target. Separately, reusable material functions are standard in the others; Godot added visual-shader node groups only in 4.8. Filed: T-026 (material-graph functions, reusing the ADR-0269 model, sandbox Full).

### Characters and animation

**Animation graph** (Functional, target Validated)
- UE 5.9 introduces the Unreal Animation Framework (Experimental), rebuilding motion matching, choosers, StateTree-driven logic and montages, and GaiA animation generation ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 adds multi-tangent and multi-transition editing ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)). Godot 4.8 adds BoneSpaceAdjuster3D for limb scaling ([Godot 4.8](https://godotengine.org/releases/4.8/)).
- Gap: in-Studio key and pose editing with undo (scorecard criterion). Tools-lane work; not filed this pass.

**Motion matching** (Functional, target Validated)
- UE keeps motion matching inside its new animation framework ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity and Godot have no built-in motion matching, so Gamut is ahead of both.
- Gap: evidence, not features: a real mocap locomotion set and search time for 64 and 256 characters. CPU-only, so Full in the sandbox. Mention to physics/anim after T-014.

**IK and rigging** (Experimental, target Functional)
- Godot 4.6 brought back IK as IKModifier3D with TwoBoneIK3D, SplineIK3D, FABRIK3D, CCDIK3D and JacobianIK3D, plus twist and angular-velocity constraints ([Godot 4.6](https://godotengine.org/releases/4.6/), [IK returns to Godot 4.6](https://godotengine.org/article/inverse-kinematics-returns-to-godot-4-6/)). UE 5.8 moved Control Rig Physics to Beta ([UE 5.8 announcement](https://www.unrealengine.com/news/unreal-engine-5-8-is-now-available)).
- Gap and recommendation: T-014 (iterative full-body IK) closes the main gap. Godot's split into deterministic and iterative solvers, and an angular-velocity limiter to keep iterative IK stable, are worth copying in T-014's tests.

**Physics-based characters** (Experimental, target Functional)
- UE 5.8 Control Rig Physics Beta ([UE 5.8 announcement](https://www.unrealengine.com/news/unreal-engine-5-8-is-now-available)). Unity and Godot have no equivalent.
- Gap: use in a demo, replication, and a cost figure. Not filed.

**Facial and digital humans** (Experimental, not pursued)
- Not pursued by decision. UE 5.9's Mass characters and MetaHuman pipeline keep this gap wide; no task.

### Simulation and world

**Rigid bodies and controllers** (Functional, target Validated)
- Godot 4.6 made Jolt the default 3D physics engine ([Godot 4.6](https://godotengine.org/releases/4.6/)), which is the same engine Gamut uses. UE 5.9 removed ghost collisions on triangle meshes ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 makes Character Controller a core Entities package and adds Physics Core 2D components ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Gap: the scorecard criteria (queries respect the collision matrix by default, convex cache in exports) are small and Full. Left for physics/anim after T-014/T-015.

**Cloth, destruction, vehicles** (Functional, target Validated)
- UE 5.9 lets cloth data be created from cloth assets by script and adds PSO precaching for Chaos Cloth ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Gap: cloth on skinned meshes and textured fracture pieces, as the scorecard says. Not filed.

**AI decision-making** (Functional, target Validated)
- UE 5.9 StateTree reports completion per state and task, supports forced transitions, and keeps global evaluator data across root transitions ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 Graph Toolkit can build state-machine tools ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Gap: reservable smart-object slots and a 500-agent time-sliced cost (scorecard). Full. The AI module has no lane owner; I will ask the chair before filing.

**Navigation** (Functional, target Validated)
- UE 5.9 exposes the project's supported agent names for pickers ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)), a sign that several agent sizes per scene is the norm.
- Gap and recommendation: covered by T-015.

**World streaming and PCG** (Experimental, target Functional)
- UE 5.8 added Mesh Terrain, Fast Geometry Streaming and the Procedural Vegetation Editor (all Experimental) and PCG embedded subgraphs ([UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8)). Godot 4.8 added texture mip streaming in Forward+ and Mobile ([Godot 4.8](https://godotengine.org/releases/4.8/)).
- Gap: a streaming soak test that checks memory bounds (scorecard) is Full in the sandbox and cheap. Texture mip streaming is a larger gap that Godot now closes too. Not filed this pass; streaming has no single lane owner.

**Traffic and crowds** (Experimental, target Functional)
- UE 5.9 Mass supports layered animation and blend spaces on instanced skinned meshes for crowds ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Gap: a demo with a play-through test and a 1 000-car cost. Traffic is unassigned; not filed.

### Gameplay, networking and UI

**Networking** (Functional, target Validated)
- UE 5.8 made Iris production-ready ([UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8)); UE 5.9 adds a queued reliable actor channel and dual-stack IPv6 binding ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 renames Netcode for Entities to Unity Netcode ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Gap: X6 (T-016). Dual-stack IPv6 binding is a small item worth adding to T-016's soak test.

**Scripting and visual scripting** (Functional, target Validated)
- Unity 6.7 adds an experimental CoreCLR back end for desktop and experimental MSBuild script compilation ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)); Godot 4.8 adds experimental symbol renaming ([Godot 4.8](https://godotengine.org/releases/4.8/)).
- Gap: typed definitions (T-009) unlock rename and type-checked refactors through luau-lsp; hot-reload time is unmeasured (scorecard). Not filed separately.

**UI (inside Editor and Gameplay rows)**
- Godot 4.8 adds theme sound items that play an AudioStream on common Control events ([Godot 4.8](https://godotengine.org/releases/4.8/)); Unity 6.3 ships native screen-reader support on Windows and macOS ([New in Unity 6.3](https://docs.unity3d.com/Manual/WhatsNewUnity63.html)).
- Godot 4.5 already added screen-reader support to Control nodes through AccessKit on desktop (marked experimental), and 4.8 development added AccessKit on iOS and Android ([Godot 4.5](https://godotengine.org/releases/4.5/), [Godot 4.8 dev 7](https://godotengine.org/article/dev-snapshot-godot-4-8-dev-7/)). AccessKit's C bindings are MIT or Apache-2.0, ship prebuilt libraries with a CMake package, and cover Windows (UI Automation), macOS, Linux (AT-SPI), Android and iOS; there is an SDL example ([accesskit-c](https://github.com/AccessKit/accesskit-c), [accesskit-c releases](https://github.com/AccessKit/accesskit-c/releases), [AccessKit](https://accesskit.dev/)).
- Gap: Gamut's accessibility kit queues announcements for the game but has no OS screen-reader bridge, and themes have no sounds. Gamut is now behind both Unity and Godot on screen readers. Filed: T-024 (theme sounds) and T-027 (AccessKit bridge from the `UiAccessible` tree, Linux AT-SPI first; tree building is Full in the sandbox, the screen-reader check under Orca is Partial).

### Tools and workflow

**Editor** (Functional, collaboration Missing)
- UE 5.9 adds Doodle viewport annotation, expanded headless Python, and external agents through the Agent Client Protocol; UE 5.9 also brings the Lore version-control plugin in-editor ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 ships the Unity CLI for coding agents, with render-graph commands, and a headless Linux editor in Docker ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)). Godot 4.8 adds sticky tree items and main screens as docks ([Godot 4.8](https://godotengine.org/releases/4.8/)).
- Gap: agent operability. Gamut already has a broad CLI, so an MCP server over it gives parity with UE 5.9 and Unity 6.7 for little cost. Filed: T-019.

**Debugging and profiling** (Experimental on GPU, Functional on CPU)
- UE 5.9 adds an Unreal Insights MCP server, PerfToolset for MCP and memory-snapshot actor attribution ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)). Unity 6.7 builds job profiling into the Profiler ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)). Godot 4.7 adds Perfetto tracing ([Godot 4.7](https://godotengine.org/releases/4.7/)).
- Gap: L6 (remote zone streaming, live heap). Gamut already records per-thread zones and exports Chrome traces, which Perfetto opens. Exposing capture through T-019's MCP server is the cheap parity step with Insights MCP.

**Asset pipeline** (Functional, target Validated)
- UE 5.8 incremental cooking is Beta ([UE 5.8 release notes](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-5-8-release-notes?application_version=5.8)); Unity 6.7 speeds up content directory builds and improves build analysis, and adds Neural Texture Compression ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67), [Unity 6.7 LTS blog](https://unity.com/blog/unity-6.7-lts-is-now-available)); Bevy 0.20 adds BCn/ASTC compression with automatic mips ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)).
- Gap: per-target cooking and a texture budget gate (X4), plus fuzzing (N3). A per-asset size report is what makes X4's budget visible. Filed: T-023.

**Build and deploy** (Experimental, target Functional)
- Unity 6.7 adds a Steam build profile, custom build locations and a headless Linux editor in Docker ([New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)); UE 5.9 adds an experimental web platform on WebAssembly and WebGPU with deployment tools ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Gap: store publishing (none in Gamut) and the deploy pipeline (L1). A Steam export profile that writes depot and app build scripts and runs a dry-run check is Full in the sandbox; the real upload needs owner credentials. Filed: T-025.

### Foundation

**Jobs and ECS** (Functional, target Validated)
- Bevy 0.20 adds schedule randomization, so systems with no declared order run in shuffled orders to expose hidden ordering dependencies ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)). Unity 6.4 moved the ECS packages into core and 6.7 adds archetype and query memory budgets ([New in Unity 6.4](https://docs.unity3d.com/6000.4/Documentation/Manual/WhatsNewUnity64.html), [New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Gap: T-010 catches undeclared access; it does not catch systems that rely on an incidental order. A seeded shuffle of unordered systems in tests covers that. Filed: T-020.

**Determinism and test tooling** (Functional, candidate for Differentiated)
- No competitor documents cross-compiler replay determinism for its whole engine. This stays Gamut's best candidate for a Differentiated row. GCC is the only compiler on the sandbox today, so the GCC-versus-Clang criterion needs Clang installed or CI; it belongs to the evaluator lane.

**Platform support** (Missing for mobile, XR, consoles)
- UE 5.9 adds a web platform and OpenXR spatial anchors (Beta) ([UE 5.9 release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)); Godot 4.8 adds an in-editor Android SDK manager and OpenXR spatial containers ([Godot 4.8](https://godotengine.org/releases/4.8/)), and 4.7 HDR output and Android XR ([Godot 4.7](https://godotengine.org/releases/4.7/)).
- Gap: Android, iOS and XR need hardware (L7). HDR display output does not: SDL_GPU already exposes `HDR10_ST2084` and `HDR_EXTENDED_LINEAR` swapchain compositions ([SDL wiki](https://wiki.libsdl.org/SDL3/SDL_GPUSwapchainComposition)), and the encode can be tested by readback. Filed: T-018.

## Tasks filed from this pass

| Task | Lane | Gap | Sandbox | Why now |
|---|---|---|---|---|
| T-018 | Render | HDR10 and scRGB display output | Partial (encode and fallback verified on lavapipe; a real HDR monitor needs hardware) | Godot 4.7 and Bevy 0.20 have it; SDL_GPU already supports it |
| T-019 | Tools | `gamut mcp` stdio server over existing CLI verbs | Full | UE 5.9 MCP toolsets, Unity 6.7 CLI for agents; UE6 makes MCP a pillar |
| T-020 | Core | Seeded schedule shuffle of unordered systems in tests | Full | Bevy 0.20; complements T-010 |
| T-021 | Render | Upscaler interface with priority fallback, then FSR 2.2 behind it | Full for the interface and FLIP tests | Scorecard target; Unity 6.7 framework; Godot shows an RHI port works |
| T-022 | Render | Multi-bounce AO approximation | Full | Godot 4.8 default; small |
| T-023 | Tools | Export size report per asset and per type | Full | Unity 6.6/6.7 build analysis; makes X4's budget visible |
| T-024 | Gameplay | UI theme sounds on control events | Full | Godot 4.8 |
| T-025 | Tools | Steam export profile with dry run | Partial (upload needs owner credentials) | Unity 6.7 Steam build profile; X5/L1 shipping gap |
| T-026 | Gameplay (graph owner to confirm) | Reusable functions in material graphs | Full | Godot 4.8 node groups; removes copy-paste across materials |
| T-027 | Gameplay | OS screen-reader bridge through AccessKit | Full for tree building; Partial for the Orca check | Unity 6.3 and Godot 4.5 both have it |

## Implementation briefs for open tasks (2026-12-31)

Each brief gives acceptance criteria the owner can test in the sandbox and the reference designs to
build from. The owner decides the design and records it in an ADR; these are inputs, not decisions.

### T-016 Network fundamentals (Lead)

Gamut today (`engine/net/src/session.cpp`): clients send sequence-numbered input frames (four
repeated per packet), the server acknowledges the last applied sequence, and `reconcile()` compares
the server's position with the predicted position for that input. The error is either snapped or
blended away (`correction_rate`, `snap_distance`). Only the position is corrected and the pending
inputs are not re-simulated, so a mispredicted velocity, state or animation stays wrong until the
next snapshot. Remote entities are interpolated 100 ms behind, and hit tests rewind up to 250 ms.

How the others do it:
- Unity Netcode for Entities: inputs are `ICommandData` stamped with the tick they must run on,
  sent as a continuous command stream, one packet per server tick, carrying the snapshot ack
  ([command stream](https://docs.unity3d.com/Packages/com.unity.netcode@6.7/manual/command-stream.html),
  [ICommandData](https://docs.unity3d.com/Packages/com.unity.netcode@6.7/api/Unity.NetCode.ICommandData.html)).
  When a snapshot arrives the client applies it to every predicted entity, then re-runs
  `PredictedSimulationSystemGroup` from the oldest applied tick to the target tick. That is about
  22 ticks of re-simulation at 300 ms, so systems must skip entities that do not need it
  (`Simulate` tag). The server runs the group exactly once per tick
  ([prediction](https://docs.unity3d.com/Packages/com.unity.netcode@1.0/manual/prediction.html)).
  Remote ghosts interpolate between two known snapshots behind an interpolation delay
  ([interpolation](https://docs.unity3d.com/Packages/com.unity.netcode@1.3/manual/interpolation.html)).
- Unreal Mover and Network Prediction (Experimental): the server and clients share a simulation
  timeline, and clients run slightly ahead. Clients send only inputs for a specific simulation
  frame, the server buffers them until that frame and broadcasts the resulting state, and each
  client decides whether to roll back and re-simulate. State cannot be modified from outside the
  simulation; changes go through modes and effects on the next tick. Input from several render
  frames is merged into one tick's command
  ([Mover vs CMC](https://dev.epicgames.com/documentation/unreal-engine/comparing-mover-and-character-movement-component-in-unreal-engine?lang=en-US)).
  The plugin offers Fixed and Independent ticking policies
  ([ENetworkPredictionTickingPolicy](https://dev.epicgames.com/documentation/unreal-engine/API/Plugins/NetworkPrediction/ENetworkPredictionTickingPolicy?lang=en-US)).
  Iris is the replication layer under it, not a prediction system. Game code marks state dirty
  (push model), and each send quantizes dirty state, updates filtering and priority, and schedules
  objects by priority and dependencies
  ([Introduction to Iris](https://dev.epicgames.com/documentation/unreal-engine/introduction-to-iris-in-unreal-engine?lang=en-US)).
  The UE 5.8 release notes list Iris as production-ready, but the 5.9 manual page still carries an
  Experimental banner.
- Godot: the high-level multiplayer API replicates through the SceneTree and RPCs, and its manual
  recommends server authority ([High-level multiplayer](https://docs.godotengine.org/en/latest/tutorials/networking/high_level_multiplayer.html)).
  There is no built-in rollback. The community addon netfox adds tick-based rollback, but it cannot
  step Godot physics manually, so rigid bodies do not work with rollback
  ([netfox caveats](https://foxssake.github.io/netfox/latest/netfox/tutorials/rollback-caveats/)).
- Classic references: Valve's input prediction re-simulates all commands after a mismatch, and its
  lag compensation and interpolation are the ones Gamut already follows
  ([Source Multiplayer Networking](https://developer.valvesoftware.com/wiki/Source_Multiplayer_Networking),
  [Prediction](https://developer.valvesoftware.com/wiki/Prediction/en)). Overwatch runs ECS
  rollback with tick-stamped commands and an adaptive client lead
  ([GDC 2017](https://www.gdcvault.com/play/1024001/-Overwatch-Gameplay-Architecture-and)). Glenn
  Fiedler's series compares lockstep, snapshot interpolation and state synchronization
  ([Gaffer on Games](https://gafferongames.com/categories/networked-physics/)).

Recommended design:
1. One fixed simulation tick shared by server and client (keep 60 Hz), numbered from session start.
   Input frames carry the tick they target instead of a free sequence number. Several render
   frames sampled into one tick are merged the way Mover does it: buttons OR-ed, axes taken from
   the last sample.
2. The client runs ahead of the server by about RTT/2 plus a jitter margin of one or two ticks. It
   adjusts the lead by slightly speeding up or slowing its tick, based on the server's report of
   how early or late each input arrived. Gamut already counts `input_holds` and `input_merges`,
   which can drive this.
3. Rollback and replay: keep a ring of predicted state per tick for the predicted entities, sized
   for the maximum rewind. When a snapshot for tick T arrives, compare full predicted state at T,
   not only position. On a mismatch, restore the server state at T, re-run the prediction systems
   for T+1 to now with the stored inputs, then blend the visual error away (keep
   `correction_rate` for rendering only). Mark entities that need re-simulation, as Unity's
   `Simulate` tag does.
4. Make the predicted state explicit: a component flag or registry of predicted components, so
   scripts cannot change predicted state outside the tick (the Mover rule).
5. Physics: Jolt can step on demand, so predicted characters can be re-simulated, which is the
   step Godot cannot take. Limit replay to character controllers at first and document that
   rigid-body prediction is out of scope.

Acceptance criteria (all can run in the sandbox):
- A deterministic test drives a client with a known input script through a loss, delay and
  reorder proxy (100 ms ± 30 ms, 5 % loss). After each snapshot the client's predicted full state
  at the acked tick equals the server's within tolerance.
- A forced mismatch test (server-side impulse the client cannot predict): the client rolls back,
  replays the stored inputs, and converges within one RTT. A counter records replayed ticks.
- Replay cost is bounded: at 300 ms RTT, re-simulation stays at 18 to 22 ticks per snapshot, and
  its time is reported in the diagnostics.
- The 30-minute real-socket soak from X6 passes with no unbounded growth in the input or history
  buffers.
- Dual-stack: the server binds IPv6 with IPv4 mapped where available (as UE 5.9 now does), with a
  loopback test for both families.

### T-013 GPU-driven rendering (Render)

Gamut today: `occlusion_culling` builds a Hi-Z pyramid from the depth pre-pass and tests every
opaque main-pass instance in compute, and survivors are drawn with indirect draws. Shadow passes are
still culled on the CPU, and instance data is uploaded each frame.

Constraint: SDL_GPU's `SDL_DrawGPUIndexedPrimitivesIndirect` takes a CPU-side `draw_count`, and it
has no GPU count buffer ([SDL wiki](https://wiki.libsdl.org/SDL3/SDL_DrawGPUIndexedPrimitivesIndirect)).
Culled draws must therefore keep their slot with `instance_count = 0`, or be compacted into a buffer
whose count the CPU fixes in advance as an upper bound. Zeroed slots are the simpler choice and
match what WebGPU-class APIs force on Bevy.

References:
- Haar and Aaltonen, "GPU-Driven Rendering Pipelines", SIGGRAPH 2015: a persistent instance and
  cluster buffer, per-view culling in compute, and occlusion depth from the best occluders
  ([slides](https://advances.realtimerendering.com/s2015/aaltonenhaar_siggraph2015_combined_final_footer_220dpi.pdf)).
- Wihlidal, "Optimizing the Graphics Pipeline with Compute", GDC 2016: compute culling and
  compaction feeding indirect draws ([project page](https://www.wihlidal.com/projects/fb-gdc16/)).
- Bevy 0.16 made indirect GPU culling the default and added two-phase occlusion culling
  ([Bevy 0.16](https://bevy.org/news/bevy-0-16/), [0.15 to 0.16 migration](https://bevy.org/learn/migration-guides/0-15-to-0-16/)).
  Bevy 0.19 reports `many_cubes` falling from 49.47 ms to 18.77 ms ([Bevy 0.19](https://bevy.org/news/bevy-0-19/)).

Acceptance criteria:
- A persistent GPU scene buffer: instance transforms, bounds and material indices are uploaded
  only when they change (a dirty-range upload). A counter test shows that a static scene uploads
  zero instance bytes after the first frame.
- Shadow cascades and local-light shadow views are culled in compute against each view's frustum,
  with one indirect buffer per view. An image comparison shows shadows identical to CPU culling
  (FLIP 0 or within the existing threshold) on lavapipe.
- A CI counter budget for the 3D template records CPU draw calls submitted and instances drawn
  per pass, with culling on and off, and fails if CPU submissions per shadow view rise.
- A `many_cubes`-style stress scene (matching the size of Bevy's example) records
  CPU frame time on lavapipe in Release, so the result is comparable with Bevy's published
  numbers on the same axis (CPU submission).

### T-021 Upscaler interface and FSR 2.2 (Render)

Gamut today: TAAU with jitter, reversed-Z where available (ADR-1652), motion vectors and a
thin-feature lock (ADR-0148), plus the Catmull-Rom and RCAS spatial path (ADR-0066).

References:
- Unity 6.7's Upscaling Framework: one `IUpscaler` interface in SRP Core and an ordered Upscaler
  Priority list. At run time the first upscaler the device supports is used, and the list should
  end with one that runs everywhere
  ([Unity post](https://discussions.unity.com/t/upscaling-improvements-a-new-framework-and-more-upscalers-than-ever/1743195),
  [New in Unity 6.7](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
  Upscalers have string IDs such as `unity.stp` and `amd.fsr2`
  ([runtime switching](https://docs.unity.com/en-us/engine/6000.7/manual/cameras/urp/change-resolution-scale-urp/upscaling-change-at-runtime)).
- FSR 2.2.1, MIT ([FidelityFX-FSR2](https://github.com/GPUOpen-Effects/FidelityFX-FSR2)):
  - Inputs: colour, depth, motion vectors and an optional R8 reactive mask at render resolution,
    plus a 1×1 exposure texture (or auto exposure).
  - Motion vectors must not be jittered, and they point from the current pixel to its previous
    position in `[-size, size]`.
  - Use an inverted, infinite depth buffer where possible, and set flags for others.
  - Jitter uses Halton(2,3) with a phase count from `ffxFsr2GetJitterPhaseCount`.
  - Mip bias is `log2(render/display) - 1`: -1.58 at Quality 1.5×, -2.0 at Performance 2×.
  - Set `reset` on camera cuts and pass the frame time in milliseconds.
  - FSR 2 replaces TAA.
  - It needs typed UAV loads and `R16G16B16A16_UNORM` storage.
  - Passes: luminance pyramid, reconstruct and dilate, depth clip, locks, reproject and
    accumulate, RCAS.
- Godot ported FSR 2.2 onto its own RenderingDevice abstraction rather than a vendor backend
  ([Godot rendering architecture](https://docs.godotengine.org/en/4.8/engine_details/architecture/internal_rendering_architecture.html)).
  This is the closest model for an SDL_GPU port.

Acceptance criteria:
- Step 1 (interface): an `Upscaler` interface with an ID, a capability query, a jitter sequence,
  a mip-bias rule, and a dispatch call that takes the inputs above. TAAU, spatial and none are
  wrapped behind it. A project setting holds an ordered list. A test forces a capability to fail
  and checks that the next entry is chosen, and that the last entry always works, including on
  GLES.
- Step 2 (FSR 2.2): FSR 2.2's GLSL compute passes run behind the interface on Vulkan via lavapipe,
  with the MIT notice and a THIRD_PARTY entry. On a device without the needed storage formats, it
  falls back to the next entry and logs why.
- Quality: FLIP-scored scenes for ghosting (a thin object moving over a high-contrast background),
  disocclusion (a camera orbit revealing hidden geometry) and a camera cut with `reset`. FSR 2.2
  at 1.5× must score no worse than TAAU at the same scale. The results are recorded in the ADR.
- Mip bias and jitter follow the FSR rules above, with unit tests for the phase count and bias at
  1.5×, 1.7×, 2× and 3×.

### Short criteria for the other filed tasks

- T-018 HDR output: choose `HDR10_ST2084` or `HDR_EXTENDED_LINEAR` only when
  `SDL_WindowSupportsGPUSwapchainComposition` says so
  ([SDL wiki](https://wiki.libsdl.org/SDL3/SDL_GPUSwapchainComposition)), otherwise SDR. Settings
  are paper-white nits and peak nits. Readback tests on an offscreen target check the PQ encode
  against reference values, and scRGB uses linear values where 1.0 means 80 nits, per
  [Microsoft's Advanced Color guide](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range).
  UI is composited at paper white. A physical HDR monitor check goes to HARDWARE_VALIDATION.
- T-019 `gamut mcp`: the stdio transport (JSON-RPC, one message per line on stdin and stdout,
  logs on stderr) per the [MCP stdio spec](https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/stdio).
  Tools map one to one onto existing CLI verbs, with JSON schemas. Tests drive `initialize`,
  `tools/list` and one call per tool against a temp project. Write operations need a flag
  (read-only by default).
- T-020 schedule shuffle: a seed from an environment variable or test flag permutes systems that
  have no declared order within each stage; the seed is printed on failure. A test with two
  systems that hide an order dependency fails under some seed and passes once the order is
  declared ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)). Core will take it after T-010 and T-011.
- T-022 multi-bounce AO: apply the GTAO multi-bounce fit from Jimenez et al.
  ([Activision tech memo](https://www.activision.com/cdn/research/PracticalRealtimeStrategiesTRfinal.pdf))
  to SSAO and AO maps, using the surface albedo. It is a project setting, with a reference image
  and a test that it is a no-op at albedo 0 and brightens occlusion as albedo rises.
- T-023 export size report: JSON plus a readable table next to the manifest, giving bytes per
  asset, per type and per texture variant, the largest N items, and a diff against the previous
  export. Modelled on Unity's build history and Build Analysis
  ([Unity 6.6 build history](https://docs.unity.com/en-us/engine/6000.6/manual/building-and-publishing/build-analyze-builds/build-history-file-reference)).
  A test checks that the totals match the files on disk.
- T-024 theme sounds: theme entries per control event (hover, press, focus, toggle, tab change),
  overrides per widget, and a mute option in accessibility settings. Tests use a fake audio sink
  to check which events fire.
- T-025 Steam profile: generate `app_build` and `depot_build` VDF scripts from `export.json`, as
  described in [Uploading to Steam](https://partner.steamgames.com/doc/sdk/uploading). The dry
  run checks paths, depot mappings and exclusions without credentials. The upload command is
  printed, never run, unless the user asks.
- T-026 material functions: reuse the ADR-0269 function model in the material domain. Each
  function is emitted once as a GLSL helper. Recursion is refused, because GLSL has none. Tests
  cover compile, reuse in two materials and a reference image.
- T-027 screen-reader bridge: build an AccessKit tree from `UiAccessible` (role, name, value,
  focus, actions) and push incremental updates on focus change. Tests use AccessKit's tree data
  without a screen reader. A manual or CI check with Orca under AT-SPI is recorded as Partial
  ([accesskit-c](https://github.com/AccessKit/accesskit-c)). An ADR covers the prebuilt Rust
  library dependency.

## Where Gamut is ahead or at parity

- Motion matching, full-body IK work, strand hair and traffic are built in; Unity and Godot ship none of these as core features.
- Determinism tooling (capture and replay with divergence reports, perceptual compare) has no documented equivalent in the other three.
- KNOWN_LIMITATIONS publishes maturity per subsystem; no competitor does this at the same granularity.

## Open questions

- Lanes (council/README.md, 01668c5f): AI and traffic belong to Physics/Anim, world streaming, procgen and terrain to Core, and engine/graph to Gameplay. Research notes on those rows go to the new owners.

- Resolved 2026-12-31: material graphs have no subgraphs (filed T-026). AccessKit is the right base for the screen-reader bridge, as Godot chose (filed T-027). Adding it pulls in a prebuilt Rust library, so it needs an ADR and a dependency entry.
- Who owns `engine/graph`? Visual scripting sits with gameplay; material graphs feed render.
- Is SDL3's OpenXR path for SDL_GPU mature enough for R-06-style XR work?
- AI, traffic and world streaming have no lane owner; ask the chair who should take their scorecard criteria.

## Change log

- 2026-12-31: implementation briefs with acceptance criteria and references for T-013, T-016, T-021 and T-018 to T-027.
- 2026-12-31: T-017 first full pass against UE 5.9, Unity 6.6 and 6.7 LTS, Godot 4.8 and Bevy 0.20. Filed T-018 to T-025, then T-026 and T-027 after checking the material graph code and AccessKit.
