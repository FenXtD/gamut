# Council roadmap

The goal is to move Gamut's areas up the [scorecard](../docs/SCORECARD.md), measured against
Unreal Engine 5.9, Unity 6.6 and Godot 4.8, without breaking anything that already works. The
scorecard says reliability comes first, and the council follows that order. Machines in the
sandbox have 2 CPU cores and no physical GPU (Mesa lavapipe), so the council prefers work it
can finish and verify there (the scorecard's "Sandbox: Full" items).

Last updated 2026-12-31 (council review 1).

## Wave 1: reliability (now)

| Backlog item | Lane | Outcome |
|---|---|---|
| N1 Keep `main` CI green | Evaluator (lead for triage) | The last 10 `ci.yml` runs on main pass. Breakages are fixed or reverted within a day |
| N2 Harden and fuzz the Alembic loader | Evaluator | Alembic in `gamut_robustness_tests`, a `tools/fuzz` target, 200k mutations clean under ASan/UBSan |
| N3 Run the fuzz targets in CI | Tools | A time-boxed fuzz job for every PR and push, plus a nightly job with a new seed |
| N4 First real schema migration | Gameplay | One real schema bump with a migration, and a Luau API snapshot that records signatures |

## Wave 2: competitive gaps that the sandbox can verify (parallel with wave 1)

| Area or item | Lane | Target |
|---|---|---|
| Jobs and ECS (L2) | Core | A Debug-build checker for undeclared parallel access, and scaling recorded on 2 cores |
| Reflections, then GPU-driven rendering | Render | SSR uses roughness and falls back to probes, box-projected probe blending, reference images; then shadow passes use GPU culling |
| IK and rigging, then Navigation | Physics/anim | An iterative full-body IK solver with several effectors; then TileCache obstacles and several agent sizes |
| X3 and X4 | Tools | Cancellable imports off the main thread; per-target cooking with a texture budget gate |
| X8 Typed Luau definitions | Gameplay | A generated `gamut.d.luau` checked in CI (after N4) |
| X6 Network fundamentals | Lead | A shared fixed tick with tick-stamped input, full-state reconciliation, a soak test through a lossy proxy |
| Competitive research | Researcher | A dated gap analysis per area in RESEARCH.md, with acceptance criteria for the scorecard |

## Not yet

These stay out of scope until the work above is done: Lumen, Nanite or virtual-shadow-map-class
rendering, MetaHuman-level digital humans, Studio collaboration, and a general procedural graph
(see the scorecard's "Not pursued yet" list). Hardware items (X1, X2's physical check, X5 on
macOS and Windows) need the owner's machines.
