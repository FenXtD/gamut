# Competitive scorecard and backlog

This page compares each area of Gamut with Unreal Engine, Unity and Godot. It also lists the work that comes next. It is the scorecard asked for in section 4 of [AGENT_ORCHESTRATION.md](AGENT_ORCHESTRATION.md) (ADR-1937).

[KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md) stays the authority on what works. This page does not grade subsystems. It grades areas against other engines, using that page's labels as its input. If the two disagree, believe KNOWN_LIMITATIONS and fix this page.

Last reviewed on 2026-12-31. It was checked against:

- Unreal Engine 5.9 ([release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Unity 6.6 ([what's new](https://docs.unity.com/en-us/engine/6000.6/manual/whats-new/unity66)).
- Unity 6.7 LTS, for competitor references only ([what's new](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)).
- Godot 4.8 ([release page](https://godotengine.org/releases/4.8/)).

Bevy, Open 3D Engine and Defold are not graded per row. They are tracked under [Other engines](#other-engines) for the workflow lessons they offer, against:

- Bevy 0.20 ([release notes](https://bevy.org/news/bevy-0-20/)).
- Open 3D Engine 26.10 ([release notes](https://docs.o3de.org/docs/release-notes/2610-0-release-notes/)).
- Defold 1.14.2 ([release notes](https://forum.defold.com/t/defold-1-14-2-has-been-released/83657)).

Competitor capability is taken from their own documentation. We have not benchmarked any of them.

## Scorecard states

| State | Meaning | Evidence needed to enter it |
|---|---|---|
| Missing | No working implementation. | None. |
| Experimental | Partial, narrow, unintegrated or not validated enough. | Code on `main`, automated tests in CI, a KNOWN_LIMITATIONS row. |
| Functional | Works end to end, with tests and a workflow. | Every subsystem in the area is Usable. That means a template or [demo project](https://github.com/FenXtD/gamut-demo-projects) uses it with a play-through test, and its untrusted inputs are in the parser fuzz suite. |
| Validated | Realistic integration, regression, performance and platform evidence exists. | Everything in the area's acceptance criteria below. Performance is recorded with hardware, OS, driver, build and workload ([PERFORMANCE_STRATEGY.md](PERFORMANCE_STRATEGY.md)). Rendering areas also need a physical-GPU run with presentation on each claimed platform ([HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md)). Someone other than the author has reviewed the code and design. |
| Professional benchmark | Meets written criteria comparable to professional engine workflows, with independent review and repeatable evidence. | Validated, plus a published side-by-side against the current Unreal, Unity and Godot releases: same scenario, method and docs links. Every documented capability of the best competitor is present, or an ADR records it as a non-goal. |
| Differentiated | Gamut shows a measured capability or workflow advantage. | Professional benchmark, plus a measurement a third party can repeat, showing Gamut ahead on a stated axis against a named competitor version. A feature that is absent from competitors' docs is not enough. |

The competitive-research brief used a seven-level scale. It maps onto these states like this:

- Missing stays Missing.
- Experimental and Partially implemented become Experimental.
- Functional but below professional expectations becomes Functional.
- Professionally implemented and validated becomes Validated.
- Industry-standard becomes Professional benchmark.
- Technically differentiated becomes Differentiated.

### No second maturity system

A scorecard state can never be better than the KNOWN_LIMITATIONS labels of the subsystems in that area allow.

| Weakest maturity label in the area | Highest scorecard state |
|---|---|
| Missing | Missing |
| Incomplete or Experimental | Experimental |
| Usable or Finished | Validated |
| Production-ready | Any state, if its evidence exists |

Production-ready needs a released game, and no subsystem has one. So no area is above Validated today. An area may be marked as a candidate for a higher state. That is a note, not a state. The maintainer may relax this cap, for example to allow Professional benchmark on independent review alone; until then it stays tied to Production-ready.

Moving an area up never changes a maturity label. Label changes go through a maturity review in KNOWN_LIMITATIONS. Only the maintainer moves a subsystem to or from Finished.

## Scorecard

Each row gives the current state, the target state we are pursuing, and the acceptance criteria that define reaching it. When the criteria are met, record the evidence here and stop polishing (AGENT_ORCHESTRATION section 4). Links in the Evidence column go to the KNOWN_LIMITATIONS tables (category name) or its cross-cutting limits ("limits").

| Area | State | Target | Acceptance criteria for the target | Evidence, and competitor reference |
|---|---|---|---|---|
| Global illumination | Functional | Validated | Probe visibility removes the leak in a thin-wall reference scene (FLIP-scored). The lightmapper samples `.vmat` textures and an HDRI sky. Frame time on at least two physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Lumen](https://dev.epicgames.com/documentation/unreal-engine/lumen-technical-details-in-unreal-engine?application_version=5.7), [Godot SDFGI](https://docs.godotengine.org/en/stable/tutorials/3d/global_illumination/using_sdfgi.html), [UE 5.8 Lumen Lite](https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.8), [Unity 6.7 Surface Cache GI](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Virtualised geometry | Experimental | Functional | Used by a demo project with a play-through test. The cut is selected on the GPU. Shadow passes use the cut, culled. A Release timing is recorded for 1M+ triangles. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Nanite](https://dev.epicgames.com/documentation/unreal-engine/nanite-virtualized-geometry-in-unreal-engine?lang=en-US) |
| Shadows | Functional | Validated | Contact-hardening soft shadows for sun and local lights, with a reference image. Shadow pass cost is recorded per quality preset on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Virtual Shadow Maps](https://dev.epicgames.com/documentation/unreal-engine/virtual-shadow-maps-in-unreal-engine?lang=en-US), [Godot 4.8 PCSS and contact shadows](https://docs.godotengine.org/en/4.8/about/list_of_features.html) |
| Reflections | Functional | Validated | SSR accounts for roughness and falls back to probes, with a reference image. Box-projected probe blending. Timing on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Unity 6.7 URP SSR](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Temporal upscaling | Experimental | Functional | FSR 2 or 3 is behind the RHI and selectable in project settings. FLIP-scored ghosting and disocclusion scenes. Works on every backend that runs the GPU suite. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Godot FSR 2.2](https://docs.godotengine.org/en/latest/tutorials/3d/resolution_scaling.html), [Unity STP](https://docs.unity3d.com/6000.1/Documentation/Manual/urp/stp/stp-upscaler.html), [Unity 6.7 upscaler priority list](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| GPU-driven rendering | Experimental | Functional | Shadow passes use GPU culling. Instance data lives in a persistent GPU scene buffer. A counter budget in CI shows CPU draw submission falling on the 3D template. | [Rendering](KNOWN_LIMITATIONS.md#rendering-and-effects); [Unity GPU Resident Drawer](https://docs.unity3d.com/Packages/com.unity.render-pipelines.high-definition@17.0/manual/gpu-resident-drawer.html), [Bevy 0.19 GPU-driven rendering](https://bevy.org/news/bevy-0-19/) |
| Hair and groom | Experimental | Functional | Groom row Usable: a demo project uses a groom with a play-through test. The Alembic loader is fuzzed (N2). Sorted or resolved transparency passes the hair reference scenes. Tracked in issue #12. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [UE groom](https://dev.epicgames.com/documentation/unreal-engine/hair-rendering-and-simulation-in-unreal-engine?lang=en-US) |
| Volumetrics | Functional | Validated | Local lights shadow the froxel fog. Temporal reprojection has a FLIP-scored camera-cut test. Timing on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Godot volumetric fog](https://docs.godotengine.org/en/latest/tutorials/3d/volumetric_fog.html) |
| Materials | Functional | Validated | Runtime surface and graph shaders compile to DXIL and pass on D3D12 (X2). glTF coat, sheen, anisotropy and transmission textures import. Reference images on Vulkan, Metal and D3D12. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [UE 5.7 Substrate](https://www.unrealengine.com/news/unreal-engine-5-7-is-now-available) |
| Animation graph | Functional | Validated | Imported clip keys and a pose gizmo can be edited in Studio with undo. FBX/glTF markers import. A 100-character Release timing is recorded. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Godot AnimationTree](https://docs.godotengine.org/en/stable/classes/class_animationtree.html) |
| Motion matching | Functional | Validated | Benchmarked on a full skeleton with a real motion-capture locomotion set, not the synthetic 3-joint rig. Per-frame tag tracks. Search time is recorded for 64 and 256 characters. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [UE Motion Matching](https://dev.epicgames.com/documentation/unreal-engine/motion-matching-in-unreal-engine?lang=en-US) |
| IK and rigging | Experimental | Functional | IK rig row Usable through a demo use. An iterative full-body solver with several effectors. A bone-map editor, so bones are not found by name only. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Control Rig](https://dev.epicgames.com/documentation/unreal-engine/rigging-with-control-rig-in-unreal-engine?lang=en-US) |
| Physics-based characters | Experimental | Functional | Embodiment row Usable: a demo uses hit reactions with a play-through test. Its state is replicated. Cost per controller is recorded in Release. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Physics Control](https://dev.epicgames.com/documentation/unreal-engine/API/PluginIndex/PhysicsControl?lang=en-US) |
| Facial and digital humans | Experimental | Experimental (not pursued now) | No target until the reliability items below are done. Progress is tracked in [MIMIC_VS_METAHUMAN.md](MIMIC_VS_METAHUMAN.md). | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation) |
| Rigid bodies and controllers | Functional | Validated | The convex-decomposition cache ships in exports. Queries respect the collision matrix by default. The physics budgets (ADR-0476) are re-run on a 4+ core machine, and the replay is deterministic between GCC and Clang builds. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [Jolt](https://github.com/jrouwe/JoltPhysics), [Godot 4.6](https://godotengine.org/releases/4.6/) |
| Cloth, destruction, vehicles | Functional | Validated | Cloth runs on imported or skinned meshes. Fractured pieces keep their textures. Vehicles replicate. Each is used in a demo project. | [limits](KNOWN_LIMITATIONS.md#simulation-and-world-limits); [Chaos destruction](https://dev.epicgames.com/documentation/unreal-engine/geometry-collections-user-guide?lang=en-US) |
| AI decision-making | Functional | Validated | Reservable smart-object slots with tests. Time-sliced cost is recorded for 500 agents. Debugger workflow is checked in a demo. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [StateTree](https://dev.epicgames.com/documentation/unreal-engine/overview-of-state-tree-in-unreal-engine?lang=en-US) |
| Navigation | Functional | Validated | TileCache obstacle carving. Several agent sizes per scene. Navmesh tiles stream with `.vworld` cells. Tests cover all three. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [Recast](https://recastnav.com/) |
| World streaming and PCG | Experimental | Functional | Procedural city row Usable. Auto-generated HLOD proxies. Cells can be edited in Studio. A streaming soak test checks memory bounds. Tracked in issue #5. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [World Partition](https://dev.epicgames.com/documentation/unreal-engine/world-partition-in-unreal-engine?lang=en-US) |
| Traffic and crowds | Experimental | Functional | Traffic row Usable: a demo project with a play-through test. Simulation cost is recorded for 1 000 cars. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [MassEntity](https://dev.epicgames.com/documentation/unreal-engine/overview-of-mass-entity-in-unreal-engine?lang=en-US) |
| Networking | Functional | Validated | Backlog item X6 done. The Noise channel composition has had an outside security review. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [Netcode for Entities](https://docs.unity3d.com/Packages/com.unity.netcode@1.4/manual/prediction-n4e.html) |
| Editor | Functional (collaboration Missing) | Validated | Backlog item L5 done, and Studio launches and runs the getting-started flow on Windows and macOS. Collaboration stays Missing by choice for now. | [Studio](KNOWN_LIMITATIONS.md#studio-the-editor); [UE Multi-User](https://dev.epicgames.com/documentation/unreal-engine/multi-user-editing-overview-for-unreal-engine?application_version=5.7) |
| Scripting and visual scripting | Functional | Validated | Backlog item X8 done. A visual script used in two demos. Hot-reload time is measured. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [Unity Visual Scripting](https://docs.unity3d.com/Packages/com.unity.visualscripting@1.9/manual/) |
| Debugging and profiling | Experimental on GPU work; Functional on CPU | Functional | Backlog item L6 done. | [limits](KNOWN_LIMITATIONS.md#profiling-and-remote-work); [Unreal Insights](https://dev.epicgames.com/documentation/unreal-engine/unreal-insights-in-unreal-engine?lang=en-US), [UE 5.9 Insights MCP](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US) |
| Asset pipeline | Functional | Validated | Backlog items N2, N3, X3 and X4 done. Coverage-guided fuzzing of glTF and KTX2 in CI. | [limits](KNOWN_LIMITATIONS.md#assets-and-content); [Unity 6.6 content builds](https://docs.unity.com/en-us/engine/6000.6/manual/whats-new/unity66) |
| Build and deploy | Experimental | Functional | Backlog items X5 and L1 done. | [Shipping](KNOWN_LIMITATIONS.md#shipping-testing-and-extending); [Unity 6.7 Steam build profile](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Jobs and ECS | Functional | Validated | Backlog item L2 done. Scaling is recorded on 2, 4 and 8 cores. | [Foundation](KNOWN_LIMITATIONS.md#foundation); [UE Tasks](https://dev.epicgames.com/documentation/unreal-engine/tasks-systems-in-unreal-engine?lang=en-US), [Bevy 0.20 schedule randomization](https://bevy.org/news/bevy-0-20/) |
| Determinism and test tooling | Functional (candidate for Differentiated) | Validated | Replay matches across GCC, Clang and MSVC builds, and between Linux and Windows, or the differences are documented. Backlog item N3 done. | [limits](KNOWN_LIMITATIONS.md#foundation-and-platform); [Jolt determinism](https://jrouwe.github.io/JoltPhysics/) |
| Platform support | Missing for mobile, XR and consoles; Experimental for desktop | Functional for desktop | Backlog items X1 and X2 done, and a macOS physical-device run is recorded. | [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md), [HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md); [Godot consoles](https://godotengine.org/consoles/) |

## Other engines

These engines are smaller than Unreal and Unity, but each has a workflow Gamut can learn from. Each line names the Gamut backlog item it informs, or records that Gamut already has it.

| Engine | What it does well | What it means for Gamut |
|---|---|---|
| Bevy 0.20 | Solari, a real-time path tracer, runs on Metal and supports DLSS. BSN, a text scene format, composes scenes from code and files, and scene entities fire a `Ready` event when their children have spawned ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)) | Path-traced GI stays under "Not pursued yet". A ready event for prefab instances is a small, useful scene-workflow improvement |
| Open 3D Engine 26.10 | The Editor moved to Qt 6, Apple Silicon support is experimental, and ROS 2 robotics simulation is a first-class use ([O3DE 26.10](https://docs.o3de.org/docs/release-notes/2610-0-release-notes/)) | Gamut Studio uses Dear ImGui rather than Qt. Its Windows and macOS check is L5, and Apple Silicon already has a CI build target |
| Defold 1.13–1.14.2 | An editor HTTP API with `/eval`, `/ref` and `/preview` endpoints, a headless editor mode in the 1.14.3 beta, and archive manifests that split a game into named downloadable packages ([1.14.2](https://forum.defold.com/t/defold-1-14-2-has-been-released/83657), [1.14.3 beta](https://forum.defold.com/t/defold-1-14-3-beta/83715)) | Gamut already has a Luau DAP debugger (ADR-0099) and headless CLI. Downloadable packages belong to L1's patch packs; synthetic-input editor tests in L5 cover automation |

## Backlog

Reliability comes first. Feature work waits until the items before it are done.

Sandbox feasibility describes the usual agent machine (2 cores, CPU only, Linux, Mesa lavapipe):

- Full: it can be finished and verified there.
- Partial: it can be built and tested there, but the final check needs other hardware.
- Needs hardware or people.

### Now

Progress on 2026-12-31:

- N2 implementation is in main: the Alembic reader has a sanitizer fuzzer wired into the existing CI workflow (ADR-2302). The first main-branch CI campaign is still pending.
- N3's CI job runs with a fixed seed on pull requests and pushes, a new seed nightly, and failing-input reproducers (ADR-2300). Coverage-guided targets for glTF, KTX2 and `.vpak` remain.
- N4 has its signature half: the Luau API snapshot records signatures and `gamut.d.luau` is typed (ADR-2400). The real schema migration remains.
- L2 has its checker: Debug builds report a component a parallel system touches without declaring it, and the built-in parallel systems are clean (ADR-2303). It found two missing declarations, in `particles.update` and `audio.update`. Animation and AI in parallel batches under TSan remain.

### Now

| # | Item | Why | Depends on | Sandbox | Done when |
|---|---|---|---|---|---|
| N1 | Keep `main` CI green | Reliability. On 2026-12-31 `main` failed on four things: `-Wunused-lambda-capture` on macOS (fixed in `898812eb`), the clang-tidy DivideZero report in groom (`6d04cec9`), a Debug-build timing assert in the groom rod tests (`21d2dd2d`), and GLES hair-shadow tests that assume Vulkan behaviour (open) | - | Full (macOS through CI) | All four are fixed, each with a test or lint rule. The last 10 `ci.yml` runs on `main` are green on every job. No timing asserts in Debug or sanitizer builds. A flaky test is fixed or quarantined, with an owner, within one working day. clang-tidy is a required check (owner setting) |
| N2 | Harden and fuzz the Alembic loader (`engine/groom/src/alembic.cpp`) | Reliability. It reads untrusted files and is not in the fuzz suite | - (in progress) | Full | Bounds-checked reads. Counts are limited before allocation. Tests for truncated, cyclic and huge-count files. The loader is in `gamut_robustness_tests` and has a `tools/fuzz` target. A campaign of at least 200 000 mutations runs clean under ASan/UBSan, and the KNOWN_LIMITATIONS row records it |
| N3 | Run the `tools/fuzz` targets in CI | Reliability. [run.sh](../tools/fuzz/run.sh) runs by hand only (KNOWN_LIMITATIONS "Fuzzing of untrusted input") | N2 | Full | A time-boxed CI job runs a fixed seed on every pull request and a new seed nightly. It fails on any report and uploads the reproducer. The KNOWN_LIMITATIONS line is updated. Coverage-guided libFuzzer targets with a stored corpus follow, for glTF, KTX2 and `.vpak` |
| N4 | Run a real schema migration | Reliability. Every document is still at version 1 | - | Full | One real schema change ships with its migration. Demo projects upgrade from the previous version and pass their play-through tests. The Luau API snapshot records signatures, not just names |

### Next

| # | Item | Why | Depends on | Sandbox | Done when |
|---|---|---|---|---|---|
| X1 | Consumer-GPU validation | Competitive gap. The only physical GPU so far is a headless datacenter T4 | N1 | Needs hardware | Results rows for one consumer NVIDIA, one AMD and one Intel GPU, covering present, vsync and resize, with frame times per preset |
| X2 | Direct3D 12 parity | Platform gap. Runtime shaders have no DXIL | X1 for the hardware check | Partial (DXC runs on Linux) | DXIL is compiled and cached. The GPU suite on WARP is a required check. A Windows physical-GPU row is recorded |
| X3 | Keep the editor responsive during imports | Developer experience | - | Full | Imports can be cancelled. No cooking on the main thread in the viewport or the import dialog. Previews are compressed. A test bounds the frame time during a large import |
| X4 | Per-target cooking and a texture budget gate | Shipping. The cooker keeps every texture variant; in the last measurement (2026-11-22) each starter character's 20 MB `.glb` cooked to about 178 MB | - | Full | Exports cook only the target's variants. The template pack is re-measured. Going over budget fails the export. The budget is editable in Studio |
| X5 | Out-of-process crash reports | Reliability | - | Partial | A separate process writes a minidump for an injected crash on all three desktop OSes. Symbols are stored per release. A test symbolises the dump |
| X6 | Network fundamentals | Competitive gap. Validation so far uses loopback or an in-memory transport | - | Full | A shared fixed tick with tick-stamped input. Full-state reconciliation. A 30-minute real-socket soak through a delay, loss and reorder proxy stays within published bounds |
| X7 | Pipeline warm-up | Player experience (first-use hitches) | X1 | Partial | Recorded pipeline lists are replayed at load. The cache key is content-based. A hardware run shows no pipeline creation during play |
| X8 | Typed Luau definitions | Developer experience | N4 | Full | `gamut.d.luau` is generated from the bindings and checked in CI. luau-lsp type-checks the demo projects without errors |

### Later

| # | Item | Why | Depends on | Sandbox | Done when |
|---|---|---|---|---|---|
| L1 | Deploy pipeline | Shipping | X2, X4 | Partial; certificates need the owner | Cross-export of data packs from Linux. Patch packs. The trusted key is not stored in `export.json`. Signing and notarisation hooks with dry-run tests |
| L2 | Checked parallel ECS | Performance and correctness | - | Full for correctness | A Debug-build checker fails on undeclared access. Animation and AI run in parallel batches with no TSan reports |
| L3 | Rendering fundamentals | Competitive gap: Godot ships FSR 2.2 | X1 | Partial | The scorecard targets for GI, shadows, reflections and upscaling are met |
| L4 | Promote Experimental areas through use | Breadth without use is unvalidated | N1 | Full | The scorecard targets for groom, Embodiment, traffic and the IK rig are met |
| L5 | Editor use by people on Windows and macOS | Developer experience | X2 | Needs people | Recorded sessions on both OSes with issues filed. Synthetic-input UI tests run under Xvfb in CI |
| L6 | Profiling depth | Developer experience | X1 | Partial | Per-frame remote zone streaming. GPU timings on stable SDL builds. Live-heap tracking. A RenderDoc capture test on lavapipe in CI |
| L7 | More platforms | Competitive gap | X1, L1, licences | Needs hardware | A PLATFORM_SUPPORT row backed by a physical-device run |

Not pursued yet:

- Lumen, Nanite or virtual-shadow-map-class rendering.
- MetaHuman-level digital humans.
- Studio collaboration.
- A general procedural-content graph.

These are real gaps. Each needs hardware validation first and costs far more than the fundamentals. Finished subsystems stay frozen under ADR-1335.
