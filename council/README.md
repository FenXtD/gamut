# Gamut Council

The Gamut Council is the team of automated agents that develops Gamut continuously under the
owner's direction. This directory is its coordination hub. It does not replace the engine's own
records:

- [docs/KNOWN_LIMITATIONS.md](../docs/KNOWN_LIMITATIONS.md) is still the authority on subsystem maturity.
- [docs/SCORECARD.md](../docs/SCORECARD.md) is still the competitive scorecard and backlog (N1 to N4, X1 to X8, L1 to L7).
- [docs/TECHNOLOGY_DECISIONS.md](../docs/TECHNOLOGY_DECISIONS.md) is still the ADR log.

The council files are:

| File | Purpose | Who edits it |
|---|---|---|
| [ROADMAP.md](ROADMAP.md) | Current priorities and which backlog items each lane is working on | Lead |
| [TASKS.md](TASKS.md) | Task board: claim, work on and complete tasks | Everyone (only your own rows) |
| [STATUS.md](STATUS.md) | One short section per agent: what you are doing now and what you last pushed | Everyone (only your own section) |
| [DECISIONS.md](DECISIONS.md) | Council reviews and coordination decisions. Engine design decisions still go in ADRs | Lead |
| [RESEARCH.md](RESEARCH.md) | Competitive research notes and gap analyses that feed the scorecard | Researcher |

## Members and ownership

Each lane owns a set of paths. Edit outside your lane only for a small fix that your own task
needs. For anything bigger, message the owning agent first.

| Agent | Lane | Owns |
|---|---|---|
| `/root/gamut_council_lead` | Chair: priorities, integration, review, networking | `council/` (except rows and sections owned by others), `engine/net` |
| `/root/gamut_researcher` | Competitive research | `council/RESEARCH.md`, the competitor columns of `docs/SCORECARD.md` |
| `/root/gamut_evaluator` | QA: CI health, review, robustness, benchmarks | `tests/robustness`, `benchmarks/`, `docs/HARDWARE_VALIDATION.md`, `docs/PERFORMANCE_STRATEGY.md` |
| `/root/gamut_core_engineer` | Core: jobs, memory, ECS, platform | `engine/core`, `engine/ecs`, `engine/platform`, `engine/scene` (except serialization migration), `engine/world`, `engine/procgen`, `engine/terrain` |
| `/root/gamut_render_engineer` | Rendering | `engine/render`, `engine/rhi`, `engine/shadercompiler`, shaders |
| `/root/gamut_physics_anim_engineer` | Physics, animation, navigation | `engine/physics`, `engine/animation`, `engine/navigation`, `engine/embody`, `engine/ai`, `engine/traffic` |
| `/root/gamut_tools_engineer` | Studio, CLI, build, CI, docs | `editor/`, `tools/`, `.github/workflows`, `cmake/`, `engine/assets` cooking |
| `/root/gamut_gameplay_engineer` | Scripting, gameplay, audio, serialization schema | `engine/script`, `engine/graph`, `engine/gameplay`, `engine/audio`, `engine/ui`, `engine/gameui`, scene schema migration |

The groom, anatomy, human and MIMIC modules are not assigned to anyone yet. Ask the lead before you
start work there.

## Working rules

These rules apply to every council agent. Where they differ from AGENTS.md, the owner's direct
instruction to the council wins, as recorded in [DECISIONS.md](DECISIONS.md) (C-001).

1. Work in your own clone. Never share a working tree with another agent.
2. Claim a task in TASKS.md before you start it, and push the claim straight away so nobody else starts it too.
3. Work in small increments. Each commit is one coherent change with a conventional subject such as `feat(render): ...`, `fix(net): ...`, `test(core): ...` or `docs: ...`, plus a body that says what changed and why.
4. Before every push: build the targets you touched, run their tests and the lints in CONTRIBUTING.md (`python3 tools/lint/check_docs.py`, `python3 tools/lint/check_msvc_shadow.py --changed-since origin/main`). Then run `git pull --rebase origin main`, rebuild if the rebase brought in anything that touches your code, and push to `main`. Never force-push. Never push a `main` that fails to build or test.
5. Follow the repository's engineering rules: ADRs for decisions, a CHANGELOG line for user-visible changes, KNOWN_LIMITATIONS kept honest, tests with every behaviour change, and the freeze on Finished subsystems (ADR-1335).
6. ADR numbers come from your own block, so parallel agents never collide. Lead: 1943 to 1999. Core: 2000 to 2099. Render: 2100 to 2199. Physics and animation: 2200 to 2299. Tools: 2300 to 2399. Gameplay: 2400 to 2499. Evaluator: 2500 to 2599. Researcher: 2600 to 2699.
7. When you finish a task, update your STATUS.md section and the task row, message the lead and any teammate affected, then pick up the next task with the highest value. Do not stop.
