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

## Where Gamut is ahead or at parity

- Motion matching, full-body IK work, strand hair and traffic are built in; Unity and Godot ship none of these as core features.
- Determinism tooling (capture and replay with divergence reports, perceptual compare) has no documented equivalent in the other three.
- KNOWN_LIMITATIONS publishes maturity per subsystem; no competitor does this at the same granularity.

## Open questions

- Resolved 2026-12-31: material graphs have no subgraphs (filed T-026). AccessKit is the right base for the screen-reader bridge, as Godot chose (filed T-027). Adding it pulls in a prebuilt Rust library, so it needs an ADR and a dependency entry.
- Who owns `engine/graph`? Visual scripting sits with gameplay; material graphs feed render.
- Is SDL3's OpenXR path for SDL_GPU mature enough for R-06-style XR work?
- AI, traffic and world streaming have no lane owner; ask the chair who should take their scorecard criteria.

## Change log

- 2026-12-31: T-017 first full pass against UE 5.9, Unity 6.6 and 6.7 LTS, Godot 4.8 and Bevy 0.20. Filed T-018 to T-025, then T-026 and T-027 after checking the material graph code and AccessKit.
