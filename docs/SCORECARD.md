# Competitive scorecard and backlog

This page compares each area of Gamut with Unreal Engine, Unity and Godot. It also lists the work that comes next.

[KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md) stays the authority on what works. This page does not grade subsystems. It grades areas against other engines, using that page's labels as its input. If the two disagree, believe KNOWN_LIMITATIONS and fix this page.

Last reviewed on 2027-01-01. It was checked against:

- Unreal Engine 5.9 ([release notes](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US)).
- Unity 6.7 LTS ([what's new](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67)). Unity 6.6 is now unsupported; the Unity 7 beta is not graded.
- Godot 4.8 ([release page](https://godotengine.org/releases/4.8/)). The 4.9 dev snapshots are not graded.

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

Each row names the KNOWN_LIMITATIONS subsystems it is graded from, the current state, the target state we are pursuing, and the acceptance criteria that define reaching it. When the criteria are met, record the evidence here and stop polishing. Links in the Evidence column go to the KNOWN_LIMITATIONS tables (category name) or its cross-cutting limits ("limits").

A row whose subsystems would allow a higher state but which stays at Missing or Experimental says why after `held:`. `tools/lint/check_scorecard.py` (run by `gamut_docs_lint` and `check_docs.py`) recomputes the cap from the current labels, checks every named subsystem exists and every subsystem is graded somewhere, and fails when a row drifts.

| Area | Subsystems | State | Target | Acceptance criteria for the target | Evidence, and competitor reference |
|---|---|---|---|---|---|
| Global illumination | 3D rendering | Functional | Validated | Probe visibility removes the leak in a thin-wall reference scene (FLIP-scored). The lightmapper samples `.vmat` textures and an HDRI sky (met: ADR-2602, ADR-2603). Frame time on at least two physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Lumen](https://dev.epicgames.com/documentation/unreal-engine/lumen-technical-details-in-unreal-engine?application_version=5.7), [Godot SDFGI](https://docs.godotengine.org/en/stable/tutorials/3d/global_illumination/using_sdfgi.html), [UE 5.8 Lumen Lite](https://dev.epicgames.com/documentation/unreal-engine/lumen-performance-guide-for-unreal-engine?application_version=5.8), [Unity 6.7 Surface Cache GI](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Virtualised geometry | 3D rendering | Experimental (held: the cut is selected on the CPU and no demo project uses it) | Functional | Used by a demo project with a play-through test. The cut is selected on the GPU. Shadow passes use the cut, culled. A Release timing is recorded for 1M+ triangles. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Nanite](https://dev.epicgames.com/documentation/unreal-engine/nanite-virtualized-geometry-in-unreal-engine?lang=en-US) |
| Shadows | 3D rendering | Functional | Validated | Contact-hardening soft shadows for sun and local lights, with a reference image. Shadow pass cost is recorded per quality preset on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Virtual Shadow Maps](https://dev.epicgames.com/documentation/unreal-engine/virtual-shadow-maps-in-unreal-engine?lang=en-US), [Godot 4.8 PCSS and contact shadows](https://docs.godotengine.org/en/4.8/about/list_of_features.html) |
| Reflections | 3D rendering | Functional | Validated | Overlapping box-projected probes blend, instead of one probe per draw. SSR fades into the probes by roughness, with a reference image. Timing on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Unity 6.7 URP SSR](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Temporal upscaling | 3D rendering | Experimental (held: no FSR-class upscaler behind the RHI yet) | Functional | FSR 2 or 3 is behind the RHI and selectable in project settings. FLIP-scored ghosting and disocclusion scenes. Works on every backend that runs the GPU suite. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Godot FSR 2.2](https://docs.godotengine.org/en/latest/tutorials/3d/resolution_scaling.html), [Unity STP](https://docs.unity3d.com/6000.1/Documentation/Manual/urp/stp/stp-upscaler.html), [Unity 6.7 upscaler priority list](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| GPU-driven rendering | 3D rendering; RHI on SDL_GPU | Experimental (held: shadow passes are culled on the CPU and instance data is re-uploaded each frame) | Functional | Shadow passes use GPU culling. Instance data lives in a persistent GPU scene buffer. A counter budget in CI shows CPU draw submission falling on the 3D template. | [Rendering](KNOWN_LIMITATIONS.md#rendering-and-effects); [Unity GPU Resident Drawer](https://docs.unity3d.com/Packages/com.unity.render-pipelines.high-definition@17.0/manual/gpu-resident-drawer.html), [Bevy 0.19 GPU-driven rendering](https://bevy.org/news/bevy-0-19/) |
| Hair and groom | Groom | Experimental | Functional | Groom row Usable: a demo project uses a groom with a play-through test. Backlog item N2 done. Sorted or resolved transparency passes the hair reference scenes. Tracked in issue #12. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [UE groom](https://dev.epicgames.com/documentation/unreal-engine/hair-rendering-and-simulation-in-unreal-engine?lang=en-US) |
| Volumetrics | 3D rendering | Functional | Validated | Local lights, including rect lights, light and shadow the froxel fog. Temporal reprojection has a FLIP-scored camera-cut test. Timing on physical GPUs. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [Godot volumetric fog](https://docs.godotengine.org/en/latest/tutorials/3d/volumetric_fog.html) |
| Materials | Materials and shaders | Functional | Validated | Runtime surface and graph shaders compile to DXIL and pass on D3D12 (Backlog item X2). glTF coat, sheen, anisotropy and transmission textures import. Reference images on Vulkan, Metal and D3D12. | [limits](KNOWN_LIMITATIONS.md#rendering-and-effects-limits); [UE 5.7 Substrate](https://www.unrealengine.com/news/unreal-engine-5-7-is-now-available) |
| Animation graph | Animation | Functional | Validated | Imported clip keys and a pose gizmo can be edited in Studio with undo. FBX/glTF markers import. A 100-character Release timing is recorded. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Godot AnimationTree](https://docs.godotengine.org/en/stable/classes/class_animationtree.html) |
| Motion matching | Motion matching | Functional | Validated | Benchmarked on a full skeleton with a real motion-capture locomotion set, not the synthetic 3-joint rig. Per-frame tag tracks. Search time is recorded for 64 and 256 characters. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [UE Motion Matching](https://dev.epicgames.com/documentation/unreal-engine/motion-matching-in-unreal-engine?lang=en-US). Candidate set: the [CMU motion capture database](http://mocap.cs.cmu.edu/faqs.php) (ASF/AMC walk and run takes, free to copy, modify and redistribute); Kaggle mirrors were checked on 2027-01-01 and rejected, because their licences are either NoDerivatives or contradict the source (the PhysioNet actors set is restricted access) |
| IK and rigging | Animation: IK rig | Functional | Validated | An iterative full-body solver with several effectors and a balance term. A bone-map editor, so bones are not found by name only. A Release timing for 64 rigged characters. The IK rig row is Usable and the Robot Arena demo uses it (player and robots reach), which met the old Functional target. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Control Rig](https://dev.epicgames.com/documentation/unreal-engine/rigging-with-control-rig-in-unreal-engine?lang=en-US) |
| Physics-based characters | Embodiment | Experimental | Functional | Embodiment row Usable: a demo uses hit reactions with a play-through test. Its state is replicated. Cost per controller is recorded in Release. | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation); [Physics Control](https://dev.epicgames.com/documentation/unreal-engine/API/PluginIndex/PhysicsControl?lang=en-US) |
| Facial and digital humans | Gamut Anatomy; Body shape; Eyes; Expression; MIMIC Human; GNM Head; Human generator | Experimental | Experimental (not pursued now) | No target until the reliability items in the Now tier are done. Progress is tracked in [MIMIC_VS_METAHUMAN.md](MIMIC_VS_METAHUMAN.md). | [Characters](KNOWN_LIMITATIONS.md#characters-and-animation) |
| Rigid bodies and controllers | Physics | Functional | Validated | The convex-decomposition cache ships in exports. Queries respect the collision matrix by default (raycasts made for an entity do since ADR-2691; overlaps do not yet). The physics budgets (ADR-0476) are re-run on a 4+ core machine, and the replay is deterministic between GCC and Clang builds. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [Jolt](https://github.com/jrouwe/JoltPhysics), [Godot 4.6](https://godotengine.org/releases/4.6/) |
| Cloth, destruction, vehicles | Physics | Functional | Validated | Cloth runs on imported or skinned meshes. Fractured pieces keep their textures. Vehicles replicate. Each is used in a demo project. | [limits](KNOWN_LIMITATIONS.md#simulation-and-world-limits); [Chaos destruction](https://dev.epicgames.com/documentation/unreal-engine/geometry-collections-user-guide?lang=en-US) |
| AI decision-making | Gameplay AI | Functional | Validated | Reservable smart-object slots with tests (met: ADR-2683). Time-sliced cost is recorded for 500 agents (met: ADR-2684). Debugger workflow is checked in a demo. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [StateTree](https://dev.epicgames.com/documentation/unreal-engine/overview-of-state-tree-in-unreal-engine?lang=en-US) |
| Navigation | Navigation | Functional | Validated | TileCache obstacle carving (met: ADR-2604). Several agent sizes per scene (met: ADR-2699). Navmesh tiles stream with `.vworld` cells (met: ADR-2706). Tests cover all three. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [Recast](https://recastnav.com/) |
| World streaming and PCG | Procedural city; Procedural graphs; Terrain and foliage; Scene and serialization | Experimental | Functional | Procedural city row Usable. Cells can be edited in Studio. HLOD proxies (ADR-2452) gain textures or impostors. Tracked in issue #5. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [World Partition](https://dev.epicgames.com/documentation/unreal-engine/world-partition-in-unreal-engine?lang=en-US) |
| Traffic and crowds | Traffic | Functional | Validated | Met for Functional (ADR-2621): the Traffic row is Usable, the Rush Hour demo project has a play-through test, and 1 000 cars cost about 0.33 ms a tick. For Validated: traffic and sidewalk crowds in the procedural city demo with a play-through test, coordinated (green-wave) signals, and the 1 000-car cost re-run on a 4+ core machine. | [Simulation](KNOWN_LIMITATIONS.md#simulation-and-world); [MassEntity](https://dev.epicgames.com/documentation/unreal-engine/overview-of-mass-entity-in-unreal-engine?lang=en-US) |
| Networking | Networking | Functional | Validated | Backlog item X6 done. The Noise channel composition has had an outside security review. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [Netcode for Entities](https://docs.unity3d.com/Packages/com.unity.netcode@1.4/manual/prediction-n4e.html) |
| Editor | Editor; Studio keyboard shortcuts; Studio level-editing helpers; Studio Version Control panel; Version control merge; Git LFS file locks | Functional | Validated | Backlog item L5 done, and Studio launches and runs the getting-started flow on Windows and macOS. | [Studio](KNOWN_LIMITATIONS.md#studio-the-editor) |
| Editor collaboration | Studio collaboration | Experimental | Functional | Studio collaboration row Usable: a demo project edited by two Studios on two machines, with a play-through test (the session protocol is in the sanitizer fuzz suite, ADR-2616). | [Studio](KNOWN_LIMITATIONS.md#studio-the-editor); [UE Multi-User](https://dev.epicgames.com/documentation/unreal-engine/multi-user-editing-overview-for-unreal-engine?application_version=5.7) |
| Scripting and visual scripting | Scripting; Behaviours; Visual scripting; Dialogue; In-game UI | Functional | Validated | Backlog item X8 done. A visual script used in two demos. Hot-reload time is measured. | [Gameplay](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui); [Unity Visual Scripting](https://docs.unity3d.com/Packages/com.unity.visualscripting@1.9/manual/) |
| CPU debugging and profiling | Debugging and profiling; Studio Frame Debugger | Functional | Validated | Backlog item L6 done for its CPU half: per-frame remote zone streaming and live-heap tracking. Profiler overhead is recorded in Release. | [limits](KNOWN_LIMITATIONS.md#profiling-and-remote-work); [Unreal Insights](https://dev.epicgames.com/documentation/unreal-engine/unreal-insights-in-unreal-engine?lang=en-US), [UE 5.9 Insights MCP](https://dev.epicgames.com/documentation/unreal-engine/unreal-engine-5-9-release-notes?lang=en-US) |
| GPU debugging and capture | Studio GPU capture with RenderDoc | Experimental | Functional | Backlog item L6 done for its GPU half: GPU timings on stable SDL builds and a RenderDoc capture test on lavapipe in CI. | [limits](KNOWN_LIMITATIONS.md#profiling-and-remote-work) |
| Asset pipeline | Asset pipeline; Asset Store | Functional | Validated | Backlog items N2, N5, X3 and X4 done. | [limits](KNOWN_LIMITATIONS.md#assets-and-content); [Unity 6.7 content directory builds](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Build and deploy | Packaging; Game CI recipe; Web | Experimental | Functional | Backlog items X5 and L1 done. The Web row is Usable. | [Shipping](KNOWN_LIMITATIONS.md#shipping-testing-and-extending); [Unity 6.7 Steam build profile](https://docs.unity.com/en-us/engine/6000.7/manual/whats-new/unity67) |
| Jobs and ECS | Core; ECS | Functional | Validated | Backlog item L2 done. Scaling is recorded on 2, 4 and 8 cores. | [Foundation](KNOWN_LIMITATIONS.md#foundation); [UE Tasks](https://dev.epicgames.com/documentation/unreal-engine/tasks-systems-in-unreal-engine?lang=en-US), [Bevy 0.20 schedule randomization](https://bevy.org/news/bevy-0-20/) |
| Determinism and test tooling | Project tests; Save history | Functional (candidate for Differentiated) | Validated | Replay matches across GCC, Clang and MSVC builds, and between Linux and Windows, or the differences are documented. Backlog item N1 done. | [limits](KNOWN_LIMITATIONS.md#foundation-and-platform); [Jolt determinism](https://jrouwe.github.io/JoltPhysics/) |
| Desktop platforms | Platform; RHI on SDL_GPU; Plugins / modding SDK | Experimental (held: no consumer-GPU or macOS physical-device run yet) | Functional | Backlog items X1 and X2 done, and a macOS physical-device run is recorded. | [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md), [HARDWARE_VALIDATION.md](HARDWARE_VALIDATION.md) |
| Mobile, XR and consoles | iOS, consoles; XR | Missing | Experimental | Backlog item L7 done for one platform. XR alone is Experimental: OpenXR sessions, `gamut run --xr` and controllers (as a gamepad and through the Luau `xr` library) on Monado's simulated headsets, SDL 3.6 preview builds only (ADR-2421, ADR-2432, ADR-2440, ADR-2450). | [PLATFORM_SUPPORT.md](PLATFORM_SUPPORT.md); [Godot consoles](https://godotengine.org/consoles/) |

Not graded: Save games; 2D rendering; Particles / VFX; Audio; Sequencer; Game accessibility kit; Localization

These subsystems are graded in KNOWN_LIMITATIONS only. They have no competitor comparison here yet, and `check_scorecard.py` fails when a new subsystem is neither graded nor listed above.

## Other engines

These engines are smaller than Unreal and Unity, but each has a workflow Gamut can learn from. Each line names the Gamut backlog item it informs, or records that Gamut already has it.

| Engine | What it does well | What it means for Gamut |
|---|---|---|
| Bevy 0.20 | Solari, a real-time path tracer, runs on Metal and supports DLSS. BSN, a text scene format, composes scenes from code and files, and scene entities fire a `Ready` event when their children have spawned ([Bevy 0.20](https://bevy.org/news/bevy-0-20/)) | Path-traced GI stays under "Not pursued yet". A ready event for prefab instances is a small, useful scene-workflow improvement |
| Open 3D Engine 26.10 | The Editor moved to Qt 6, Apple Silicon support is experimental, and ROS 2 robotics simulation is a first-class use ([O3DE 26.10](https://docs.o3de.org/docs/release-notes/2610-0-release-notes/)) | Gamut Studio uses Dear ImGui rather than Qt. Its Windows and macOS check is L5, and Apple Silicon already has a CI build target |
| Defold 1.13–1.14.2 | An editor HTTP API with `/eval`, `/ref` and `/preview` endpoints, a headless editor mode in the 1.14.3 beta, and archive manifests that split a game into named downloadable packages ([1.14.2](https://forum.defold.com/t/defold-1-14-2-has-been-released/83657), [1.14.3 beta](https://forum.defold.com/t/defold-1-14-3-beta/83715)) | Gamut already has a Luau DAP debugger (ADR-0099) and headless CLI. Downloadable packages belong to L1's patch packs; synthetic-input editor tests in L5 cover automation |

## Backlog

The backlog is one ranked list. Each item's rank comes from its score, not from where it was written down:

\[ \text{Score} = \text{Impact} \times \text{Readiness} \times \text{Feasibility} \]

- Impact, 1 to 5: 5 keeps `main` and user data safe (CI, untrusted input), 4 blocks shipping a game or validating a claim, 3 closes a competitive gap or promotes an Experimental area, 2 is developer experience, 1 is breadth.
- Readiness: 1.0 when everything in Depends on is in the Done table (or it depends on nothing), otherwise 0.5. External dependencies such as licences count as open.
- Feasibility, from the Local column, on the usual development machine (2 cores, CPU only, Linux, Mesa lavapipe): Full 1.0 (it can be finished and verified there), Partial 0.6 (it can be built and tested there, but the final check needs other hardware), Needs hardware or people 0.3.
- Tier: Now at a score of 3.0 or more, Next from 1.5, Later below. Ties are broken by ID (N, then X, then L).

Work starts at rank 1. When an item is done, move it to the Done table with its commit or ADR; the items that depended on it then rank higher on their own. `tools/lint/check_scorecard.py` recomputes Readiness, Score, Tier and the order, so editing an impact, a dependency or the Done table without re-ranking fails `gamut_docs_lint`.

| Rank | # | Item | Why | Impact | Depends on | Readiness | Local | Score | Tier | Done when |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | N1 | Keep `main` CI green | Reliability. The December reds are fixed, each with a test or lint rule: macOS `-Wunused-lambda-capture` (`898812eb`), the groom clang-tidy DivideZero report (`6d04cec9`), a Debug-build timing assert in the groom rod tests (`21d2dd2d`), GLES hair-shadow tests that assumed Vulkan (`f84c774e`), the fuzz runner's lost executable bit and MSVC folding `as_float` overflow (`5eabbc52`, `0311b9f9`). Runs on `main` are often cancelled by the next push, so a full green streak is not recorded yet | 5 | - | 1.0 | Full (macOS through CI) | 5.00 | Now | The last 10 completed `ci.yml` runs on `main` are green on every job. No timing asserts in Debug or sanitizer builds. A flaky test is fixed or quarantined, with an owner, within one working day. clang-tidy is a required check (owner setting) |
| 2 | L4 | Promote Experimental areas through use | Breadth without use is unvalidated. The IK rig already made it (Robot Arena) | 3 | - | 1.0 | Full | 3.00 | Now | The scorecard targets for groom, Embodiment, traffic and the procedural city are met, each with a demo project and a play-through test |
| 3 | X1 | Consumer-GPU validation | Competitive gap. The only physical GPU so far is a headless datacenter T4 | 4 | - | 1.0 | Needs hardware | 1.20 | Later | Results rows for one consumer NVIDIA, one AMD and one Intel GPU, covering present, vsync and resize, with frame times per preset |
| 4 | X2 | Direct3D 12 parity | Platform gap. Runtime shaders have no DXIL | 4 | X1 | 0.5 | Partial (DXC runs on Linux) | 1.20 | Later | DXIL is compiled and cached. The GPU suite on WARP is a required check. A Windows physical-GPU row is recorded |
| 5 | L1 | Deploy pipeline | Shipping | 4 | X2, X4 | 0.5 | Partial; certificates need the owner | 1.20 | Later | Cross-export of data packs from Linux: done (ADR-2623, `--platform` and another OS's `--player`). Patch packs: done (ADR-2451, patch and DLC layers). The trusted key is not stored in `export.json`: done (ADR-2622, a key slot in the player that the export fills). Signing and notarisation hooks with dry-run tests: done (ADR-2622, `--sign-command`, `--notarize-command`, `--dry-run-hooks`) |
| 6 | X7 | Pipeline warm-up | Player experience (first-use hitches) | 3 | X1 | 0.5 | Partial | 0.90 | Later | Recorded pipeline lists are replayed at load. The cache key is content-based. A hardware run shows no pipeline creation during play |
| 7 | L3 | Rendering fundamentals | Competitive gap: Godot ships FSR 2.2 | 3 | X1 | 0.5 | Partial | 0.90 | Later | The scorecard targets for GI, shadows, reflections and upscaling are met |
| 8 | L6 | Profiling depth | Developer experience | 2 | X1 | 0.5 | Partial | 0.60 | Later | Per-frame remote zone streaming. GPU timings on stable SDL builds. Live-heap tracking. A RenderDoc capture test on lavapipe in CI |
| 9 | L5 | Editor use by people on Windows and macOS | Developer experience | 3 | X2 | 0.5 | Needs people | 0.45 | Later | Recorded sessions on both OSes with issues filed. Synthetic-input UI tests run under Xvfb in CI |
| 10 | L7 | More platforms | Competitive gap | 3 | X1, L1, licences | 0.5 | Needs hardware | 0.45 | Later | A PLATFORM_SUPPORT row backed by a physical-device run |

### Done

| # | Item | Done in | Evidence |
|---|---|---|---|
| X5 | Out-of-process crash reports | ADR-2620, ADR-2669 | `gamut_crash_handler` writes the minidump from a separate process on Linux (ptrace), macOS (the task's Mach exception port) and Windows (MiniDumpWriteDump, also for crashes the CRT routes to a signal handler, ADR-2669). `gamut_minidump` crashes a probe and reads its dump with `tools/crash/minidump.py`; it passed on ubuntu-latest, macos-latest and windows-latest in CI run 53281421618, and on Linux it symbolises the crashing frame to `crash::trigger`. `tools/release/release.py` stores each release's symbols in a separate archive (.build-id `.debug`, `.dSYM`, `.pdb`) |
| L2 | Checked parallel ECS | ADR-2303, ADR-2618 | The Debug-build access checker reports undeclared component use by parallel systems. Animation is split into `animation.begin` (structural changes), `animation.evaluate` (parallel: reads Transform, writes only animator state) and `animation.update` (writes poses and root motion, IK, faces); AI perception is the parallel `ai.perceive`. They share one batch, with results identical to the serial run and no checker findings (`gamut_ai_tests` "perception shares a parallel batch"; the CI TSan lane runs it) |
| X6 | Network fundamentals | ADR-2613, ADR-2614, ADR-2615, ADR-2617 | Server and clients step whole fixed 60 Hz frames with tick-stamped input; input carries the client's view; clients reconcile movement velocity as well as position. A 30-minute soak of four clients over real UDP through a 50 ms, 10 ms jitter, 2 % loss, 1 % reorder, 0.5 % duplicate proxy stayed within every published bound: 0.24 corrections per client per second, 0.0097 m p99 error, 0 disconnects, 4.6 MB memory growth, 1.58 ms server p99 ([results](NETWORKING.md#results)) |
| X3 | Keep the editor responsive during imports | ADR-2523, ADR-2608, ADR-2609, ADR-2610, ADR-2611, ADR-2612 | Texture and model import settings are queued and cancellable. The asset watcher hands stale sources, queued or edited outside Studio, to the background queue instead of cooking them on the main thread, the model import dialog reads its summary on a worker, the workers encode the shipped-texture preview, and the viewport waits for queued imports. Studio tests bound the frame time during a batch of four 256² BC7/ASTC re-encodes (worst frame 2.1 s of 30.2 s over 32 frames in Debug, against one 83.7 s frame before ADR-2608) and show an outside texture edit cooked by the queue and swapped in |
| X8 | Type-check projects against `gamut.d.luau` | ADR-2400, ADR-2522 | The `luau-types` CI job type-checks every demo project in FenXtD/gamut-demo-projects with luau-lsp against the generated definitions and passed on `main` (run 53119131229) after the demo scripts' type fixes were merged |
| N5 | Coverage-guided fuzzing for glTF, KTX2 and `.vpak` | ADR-2497 | `tools/fuzz/libfuzzer.sh` runs libFuzzer targets for the glTF importer, the KTX2 reader and the `.vpak` reader from the stored corpus in `tools/fuzz/corpus`, 60 s per target on every pull request and push and 600 s nightly, and uploads each failing input with its replay command. The `libfuzzer` job of the fuzz workflow passed on `main` (run 53094021030). Its first local runs found the two misaligned reads and the oversized glTF `data:` buffer fixed in 0.5.0 |
| N2 | Finish the Alembic loader campaign (`engine/groom/src/alembic.cpp`) | ADR-2302, ADR-2521 | On 2027-01-01, 210 000 mutations (70 000 per seed file, seed 20270101) ran clean under ASan/UBSan in 669 s on the 2-core build machine. It first needed ADR-2521: the nearest-guide search cost about 4.6 million cell lookups per far strand root, so a mutated 25 KB file took 20 s and the fuzzer ran about 30 inputs a second |
| X4 | Per-target cooking and a texture budget gate | ADR-2499 | Exports ship only the variants their target samples (ADR-0149, ADR-0429). Over `rendering.texture_budget_mb` the export fails and lists the five largest assets, unless `--allow-over-budget` or the Studio Advanced option is used. Project Settings > Performance edits the budget. The 3D template was re-measured on 2027-01-01: 20.1 MB desktop pack, 56.4 MB for `--target all` |
| N4 | Run a real schema migration | ADR-2498 | `gamut.project` version 2 stores the collision matrix as named `physics.ignore` pairs, with a 1 to 2 step on raw JSON. `gamut_project_tests` covers the round trip, the upgrade of a version 1 matrix (one-sided entries, unknown fields kept) and refusals. The six demo projects were upgraded with `gamut migrate --write` and all 7 demo play-through tests passed on them |
| N3 | Run the `tools/fuzz` targets in CI | ADR-2300, ADR-2302 | The fuzz workflow runs a fixed seed on every pull request and push to `main`, a new seed nightly, fails on any report and uploads the reproducer; the Alembic reader joined it. Coverage-guided targets continue as N5 |

Not pursued yet:

- Lumen, Nanite or virtual-shadow-map-class rendering.
- MetaHuman-level digital humans.

These are real gaps. Each needs hardware validation first and costs far more than the fundamentals. Finished subsystems stay frozen under ADR-1335.
