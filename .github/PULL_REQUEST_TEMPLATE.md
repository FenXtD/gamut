## What changed

<!-- State the outcome and the user/developer workflow affected. Link the issue and ADR, if applicable. -->

## Why and design

<!-- Explain the problem, the chosen approach, alternatives considered and important trade-offs. -->

## Scope and ownership

- Subsystem(s):
- Implementation owner:
- Independent reviewer/tester (if applicable):
- Related issue(s) / ADR(s):

## Validation evidence

- [ ] Relevant unit and integration tests pass.
- [ ] Full or targeted build/test commands and results are recorded below.
- [ ] Failure, boundary and fallback paths are covered where relevant.
- [ ] GPU changes: relevant Vulkan/lavapipe and GLES tests run where supported.
- [ ] Shader changes: python3 tools/shaders/compile_shaders.py --check is clean.
- [ ] Dependency changes: python3 tools/deps/gamut_deps.py check is clean and licence records are updated.
- [ ] Static analysis, sanitizers or fuzzing run where the change warrants them.
- [ ] Performance claims include hardware, OS, driver, build configuration, workload and before/after results.
- [ ] Documentation, samples and known limitations are updated where behaviour changed.

**Commands and results:**

<!-- Include exact commands, pass/fail counts, skipped tests and reasons. Do not claim unrun checks. -->

## Compatibility and risk

- [ ] No change to project/scene/asset/save formats, network protocol, script API or plugin ABI.
- [ ] Or: compatibility impact, versioning, migration and rollback are described below.
- [ ] No unrelated changes or duplicate implementation introduced.
- [ ] No frozen Finished-subsystem paths changed.

**Risks, limitations and rollback notes:**

## Integration checklist

- [ ] Branch is based on current main.
- [ ] PR targets main and contains one coherent objective.
- [ ] Commit attribution check passes; no AI co-author or attribution trailers.
- [ ] Required CI checks pass and all review conversations are resolved.
