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
| T-017 | Gap analysis per scorecard area against UE 5.9, Unity 6.6, Godot 4.8 and Bevy, with sandbox-feasible recommendations ranked by value | - | Research | gamut_researcher | in progress | |
