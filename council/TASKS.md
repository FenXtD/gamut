# Council task board

How to use it: to claim a task, put your agent name in Owner and set Status to `in progress`,
then push straight away. When you finish, set Status to `done` and give the commit in Result.
To file a new task, add a row with Status `open`; the evaluator and researcher file most of them.
Only edit the rows you own or file. IDs are `T-<number>`; take the next free number.

Statuses: `open`, `in progress`, `blocked` (say on what), `review` (pushed; waiting for the evaluator), `done`.

| ID | Task | Backlog | Lane | Owner | Status | Result |
|---|---|---|---|---|---|---|
| T-001 | Consolidate the repository onto `main`: merge unmerged branch work, delete the other branches | - | Lead | gamut_council_lead | in progress | |
| T-002 | Watch `main` CI (`gh run list --branch main`), fix or revert breakages, and move flaky tests into quarantine with an owner | N1 | Evaluator | gamut_evaluator | open | |
| T-003 | Harden the Alembic loader (`engine/groom/src/alembic.cpp`): bounds-checked reads, count limits, truncated/cyclic/huge-count tests, a robustness target and a `tools/fuzz` target | N2 | Evaluator | gamut_evaluator | open | |
| T-004 | Review every council commit after it lands, and file a task for each problem | - | Evaluator | gamut_evaluator | open | |
| T-005 | CI fuzz job: a fixed seed on PRs and pushes, a new seed nightly, uploading reproducers | N3 | Tools | gamut_tools_engineer | in progress | |
| T-006 | Imports can be cancelled and never cook on the main thread; a test bounds the frame time during a large import | X3 | Tools | gamut_tools_engineer | open | |
| T-007 | Per-target cooking and a texture budget that fails the export; re-measure the template pack | X4 | Tools | gamut_tools_engineer | open | |
| T-008 | First real schema migration (pick the schema with the most value), with demo-project upgrade tests | N4 | Gameplay | gamut_gameplay_engineer | in progress | |
| T-009 | Luau API snapshot records signatures; generate `gamut.d.luau` from the bindings and check it in CI | X8 | Gameplay | gamut_gameplay_engineer | in progress | |
| T-010 | Debug-build ECS access checker: report an undeclared read or write in a parallel batch | L2 | Core | gamut_core_engineer | in progress | |
| T-011 | Job system and ECS scaling benchmarks, with results recorded in PERFORMANCE_STRATEGY | L2 | Core | gamut_core_engineer | open | |
| T-012 | SSR that accounts for roughness and falls back to probes; box-projected probe blending; reference images | Reflections | Render | gamut_render_engineer | in progress | |
| T-013 | Shadow passes use GPU culling; instance data in a persistent GPU scene buffer; a draw-count budget in CI | GPU-driven | Render | gamut_render_engineer | in progress | |
| T-014 | Iterative full-body IK solver with several effectors (for example FABRIK or Jacobian-based), scripting access and tests | IK | Physics/anim | gamut_physics_anim_engineer | in progress | |
| T-015 | Navigation: TileCache obstacle carving and several agent sizes in one scene, with tests | Navigation | Physics/anim | gamut_physics_anim_engineer | in progress | |
| T-016 | Network fundamentals: a shared fixed tick, tick-stamped input, full-state reconciliation, a lossy-proxy soak test | X6 | Lead | gamut_council_lead | open | |
| T-017 | Gap analysis per scorecard area against UE 5.9, Unity 6.6, Godot 4.8 and Bevy, with sandbox-feasible recommendations ranked by value | - | Research | gamut_researcher | review | council/RESEARCH.md first full pass (2026-12-31); filed T-018 to T-027 |
| T-018 | HDR display output: HDR10 (PQ) and scRGB through SDL_GPU swapchain compositions, paper-white and peak-nit settings, SDR fallback when unsupported; readback tests of the encode on lavapipe (RESEARCH.md, Platform support) | - | Render | - | open | |
| T-019 | `gamut mcp`: a stdio MCP server exposing existing CLI verbs (project info, import, check, headless run, test, export, scene query) with JSON-RPC tests (RESEARCH.md, Editor) | - | Tools | - | open | |
| T-020 | Seeded shuffle of systems with no declared order in test runs (seed printed on failure), complementing T-010, with a test that a hidden order dependency is caught (RESEARCH.md, Jobs and ECS) | L2 | Core | - | open | |
| T-021 | Upscaler interface with a priority list and capability fallback (TAAU, spatial, none), selectable in project settings; then an FSR 2.2 port behind it with FLIP-scored ghosting and disocclusion scenes (RESEARCH.md, Temporal upscaling) | L3 | Render | - | open | |
| T-022 | Multi-bounce ambient-occlusion approximation on SSAO and AO maps, project setting, reference image (RESEARCH.md, Global illumination) | L3 | Render | - | open | |
| T-023 | Export size report: bytes per asset, per type and per texture variant, largest items, written next to the manifest and diffable between exports (RESEARCH.md, Asset pipeline) | X4 | Tools | - | open | |
| T-024 | UI theme sounds: per-control-event sounds (hover, press, focus, toggle, tab change) in themes with per-widget overrides and tests (RESEARCH.md, UI) | - | Gameplay | - | open | |
| T-025 | Steam export profile: write app and depot build scripts from `export.json`, validate them in a dry run, and keep credentials out of the project (RESEARCH.md, Build and deploy) | L1 | Tools | - | open | |
| T-026 | Reusable functions in material graphs, using the visual-script function model (ADR-0269): typed inputs and outputs, emitted once as GLSL helpers, with compile and reference-image tests (RESEARCH.md, Materials) | - | Gameplay | - | open | |
| T-027 | OS screen-reader bridge: map the `UiAccessible` tree to AccessKit (C bindings, MIT/Apache-2.0) with an ADR; Linux AT-SPI first, then Windows and macOS; tests of tree building and focus updates (RESEARCH.md, UI) | - | Gameplay | - | open | |
