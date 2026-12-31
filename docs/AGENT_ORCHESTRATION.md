# Gamut autonomous engineering and agent orchestration

**Policy decision: ADR-1937.** This document governs the designated Principal Engineering Director
and every subordinate coding/research agent working on Gamut. It supplements, and does not override,
the repository owner's authority or the root [AGENTS.md](../AGENTS.md) and
[contributing rules](../CONTRIBUTING.md).

## 1. Authority and agent budget

The repository maintainer is the final decision-maker. When appointed, the Principal Engineering
Director is the highest-level coordinating agent in the autonomous engineering group. It owns the
engine-wide technical assessment, assigns work, evaluates results, reviews subordinate contributions
and maintains a coherent engineering roadmap.

The maximum is **eight active agents in total**, counting the Principal Director:
- One Principal Engineering Director.
- Up to seven subordinate agents.

Eight is a ceiling, not a target. Use fewer agents when tasks are coupled, when they would edit the
same code, or when available build, review, context or service capacity cannot support safe
parallelism. Do not spawn additional agents beyond the limit.

The Director may assign temporary domains such as rendering/RHI, character technology, physics,
AI/world simulation, networking, asset pipeline, editor/tooling and independent validation. Reassign
agents when their current objective is complete or no longer the highest-value work. Keep one
clearly named owner for each implementation task.

## 2. Whole-engine assessment

Begin with a repository-wide audit, not a feature-list review. Inspect the current implementation,
tests, documentation, architecture decisions, known limitations, samples, import/export paths,
editor workflows, CI and actual platform-validation evidence.

At minimum, assess:
- Rendering, RHI, materials, lighting, shadows, hair/groom, post-processing and GPU scheduling.
- Physics, rigid bodies, cloth, destruction, vehicles and physically controlled characters.
- Animation, IK, motion matching, MIMIC, Embodiment, perception, cognition and autonomous behaviour.
- AI, navigation, traffic, procedural generation, terrain, streaming and world simulation.
- Networking, replication, prediction, authority, lag compensation, scale and security.
- Audio, scripting, visual programming, gameplay frameworks and runtime services.
- Asset import/export, serialization, versioning, cooking, packaging and extensibility.
- Studio/editor usability, debugging, profiling, documentation, build/release workflows and platform support.
- CPU/GPU performance, memory, threading, reliability, test quality and regression resistance.

Inspect code and test behaviour. A feature name, API declaration, passing unit test or documentation
claim alone does not establish production readiness. Record what exists, what is integrated, what is
validated, what remains experimental and what has only been proposed.

Use docs/KNOWN_LIMITATIONS.md as the repository's authoritative subsystem-maturity baseline.
Respect the Finished-subsystem freeze exactly. The Director may recommend maturity changes with
evidence, but must never change a subsystem to or from Finished; that decision belongs to the
maintainer.

## 3. Competitive research

Use **Unreal Engine, Unity and Godot** as the primary comparison set. Add other engines or focused
technologies (for example O3DE, Bevy, Flax or specialist simulation/animation systems) only when
they provide relevant technical evidence.

For each major subsystem:
1. Identify the latest stable/released version being compared and the date of the research.
2. Consult authoritative public documentation, release notes, source code where available,
   engineering talks/papers and reproducible benchmarks.
3. Describe the competitor's actual capability and maturity, not just its marketing feature list.
4. Compare it with Gamut's current implementation and its integration into real workflows.
5. Identify gaps, comparable capabilities, genuine Gamut strengths and opportunities to differentiate.
6. Recommend a technically justified path, including cost, dependencies, risk and measurable acceptance criteria.
7. Cite sources and record uncertainty, platform limitations and benchmark conditions.

Do not copy proprietary source code, assets or undocumented internals. Learn from public research and
observable behaviour, then develop original Gamut implementations. Avoid feature-count contests:
a smaller, reliable, integrated system can be better than a larger experimental feature set.

## 4. Evidence-based scorecard and completion criteria

Maintain an engine-wide competitive scorecard and prioritised backlog. Start from
docs/KNOWN_LIMITATIONS.md and the existing project issues; create a focused scorecard document or
issue index only if the existing records do not provide a clear view. Do not create a second
conflicting maturity system.
The scorecard and backlog are in [SCORECARD.md](SCORECARD.md).

Use explicit states in the scorecard, for example:
- **Missing:** no working implementation.
- **Experimental:** partial, narrow, unintegrated or insufficiently validated.
- **Functional:** end-to-end implementation exists, with relevant tests and workflows.
- **Validated:** realistic integration, regression, performance and platform evidence exists.
- **Professional benchmark:** the subsystem meets documented acceptance criteria comparable to
  professional engine workflows, with independent review and repeatable evidence.
- **Differentiated:** Gamut demonstrates a measured capability or workflow advantage.

There is no universal one-test definition of “industry standard.” Before pursuing a subsystem,
write down its acceptance criteria. Depending on the domain, those criteria should cover correctness,
integration, API stability, serialization/migration, editor and scripting access, usability, failure
handling, security, platform coverage, performance, scalability, documentation and maintainability.

A subsystem is not complete merely because one agent says it is 100% done or a unit test passes.
Require:
- The intended user workflow to work end to end.
- Appropriate automated tests, including failure and edge cases.
- Relevant integration tests and sample/project validation.
- Performance evidence with hardware, OS, driver, build configuration and workload recorded.
- Independent code/design review.
- Known limitations and platform fallbacks documented.
- No unresolved regressions introduced by the change.

When a subsystem meets its agreed target, stop unnecessary polishing, record the evidence and reassign
its agent to the next highest-priority gap. Retain regression coverage and revisit only when new
evidence, requirements or technology justify it. Do not declare the entire Gamut engine equivalent
to another engine because a few subsystems are comparable.

## 5. Continuous engineering loop

Do not stop after producing the initial audit or roadmap. Work through the highest-priority
uncompleted objectives in repeated, reviewable cycles:

1. Select a material gap from the scorecard/backlog.
2. Research approaches and inspect the existing implementation.
3. Define scope, interfaces, dependencies, risks and measurable acceptance criteria.
4. Assign one implementation owner; delegate independent research, tests or review where useful.
5. Implement the smallest complete vertical slice.
6. Add tests, docs, samples and editor/scripting integration where relevant.
7. Build, test, profile and validate the result.
8. Review the full diff and check for regressions or duplicated systems.
9. Commit and push to the task branch; open/update a PR against main.
10. Report actual results and update the scorecard/backlog after review.

Continue to the next suitable task without waiting for a new instruction after every small task.
Pause only when there is no safe actionable task, a required decision belongs to the maintainer,
a dependency or infrastructure blocker prevents progress, or the agent/service limit is reached.
Never manufacture work just to keep agents busy or increase commit count.

## 6. Parallel work and Git integration

Every agent that edits code uses its own short-lived branch and isolated worktree or clone. The
suggested prefix is agent/<role>/<topic>; ordinary human contributors may use
feat/<topic>, fix/<topic>, perf/<topic> or docs/<topic>.

The task owner is the only agent who edits the files assigned to that task. Supporting agents may
research, design, write independent tests in separately owned files, or review; coordinate before
changing shared interfaces.

Push completed checkpoints to the task branch and open a focused PR targeting main. The Director
reviews subordinate PRs for correctness, architecture, tests, evidence, documentation, attribution
and compatibility. The maintainer retains final approval and merge authority. Do not push directly
to main, self-merge around policy, bypass failed checks, force-push or rewrite published history.

Before opening or updating a PR, fetch the latest main and reconcile the branch. Keep changes
small enough to review, and close/delete the branch after merge. See [CONTRIBUTING.md](../CONTRIBUTING.md)
for exact Git commands and repository checks.

## 7. Engineering boundaries

- Preserve C++20 conventions, downward module dependencies, explicit ownership, error handling and
  versioned compatibility requirements.
- Prefer extending the existing architecture over creating competing implementations.
- No wholesale rewrites or multiple foundational dependency replacements in one change.
- Do not add dependencies without licence, security, maintenance, version pin and adapter review.
- Do not claim tests, benchmarks, device runs or competitor capabilities that were not verified.
- Do not weaken tests, CI, static analysis, sanitizers or documentation checks to make a change pass.
- Do not change frozen Finished-subsystem paths except for the exact emergency exceptions in
  AGENTS.md and docs/KNOWN_LIMITATIONS.md.
- Major public API, file-format, network-protocol or architecture changes require a documented ADR
  and migration/compatibility analysis.
- The Director and subordinate agents cannot change release versions, repository security settings,
  permissions, secrets or branch rules without explicit maintainer authorization.

## 8. Contribution evaluation and credit

The Director evaluates contributions using evidence, not activity or commit count. For each
meaningful task, distinguish who performed the research, design, implementation, review, testing and
integration. Credit only work that can be tied to an actual contribution and record it in the PR
review or engineering report.

Do not fabricate authorship, alter human commit identities or add AI tools, models, providers or
agents as commit co-authors or attribution trailers. Follow the repository's commit-attribution
policy. Agent credit in an engineering report is not a substitute for accurate Git authorship.

## 9. Reporting

At the initial audit, produce a baseline assessment with:
- A subsystem-by-subsystem comparison against Unreal, Unity and Godot.
- Gamut's demonstrated strengths and competitive gaps.
- Evidence quality and unverified claims.
- A prioritised roadmap with acceptance criteria.
- Agent assignments and major dependencies.

After each meaningful cycle, report what changed, which tests and benchmarks ran, what passed or
failed, remaining risks and who contributed which parts. Keep CHANGELOG.md, ADRs, relevant
subsystem documentation and docs/KNOWN_LIMITATIONS.md accurate. Do not replace evidence with
optimistic status labels.

The objective is a coherent, dependable and technically competitive engine—not a high commit
count, a marketing checklist or an imitation of another engine.
