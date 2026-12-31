# Contributing to Gamut

Thank you for even opening this file. Gamut is mostly built by one person right now, so every bug
report, typo fix and "why does this work like that?" genuinely helps. The rules below look strict.
They exist because a game engine that silently breaks your save files is worse than no engine at
all.

Before you change anything, skim the [architecture](docs/ARCHITECTURE.md)
and the decision records ([TECHNOLOGY_DECISIONS.md](docs/TECHNOLOGY_DECISIONS.md)) for the area you
are touching. Fetch and read the latest main, then create a short-lived task branch before editing.
Extend or replace what is there instead of adding a second implementation next to it; the engine
already has enough of those in its past.

Good changes are small vertical slices: the runtime part, serialisation, the Studio UI, scripting
access, tests and docs, together in one go. Each independent contributor or agent uses its own
branch and isolated worktree; see [Agent orchestration](docs/AGENT_ORCHESTRATION.md).

Not sure where to start? Docs fixes are always welcome, and so are bug reports with steps that
reproduce the problem. Questions go to [Discussions](https://github.com/FenXtD/gamut/discussions).

## Setup

~~~bash
tools/setup/install_deps.sh        # Linux (apt/dnf) or macOS (brew); --dry-run prints the commands, --tidy adds clang-tidy
python3 tools/setup/check_env.py   # reports missing tools
~~~

Windows: Visual Studio 2022 with the C++ workload, Python 3 and Git; see [Getting started](docs/GETTING_STARTED.md).

## Build and test

~~~bash
cmake --preset dev && cmake --build --preset dev      # Debug, -Werror (MSVC: /W4 /WX)
ctest --preset dev -j2                                 # full suite
ctest --preset dev -L editor                           # one label
./build/dev/bin/gamut_physics_tests -tc="*joint*"     # one doctest case
~~~

On a headless Linux machine use `SDL_VIDEO_DRIVER=offscreen` and install Mesa's Vulkan driver so GPU suites run; set `GAMUT_REQUIRE_GPU=1` to make a missing device a failure instead of a skip. Run the `asan` or `tsan` preset for memory or threading changes and the `release` preset before performance claims (record hardware, OS, driver and build as described in [PERFORMANCE_STRATEGY.md](docs/PERFORMANCE_STRATEGY.md)).

## Checks CI runs

Run these before you push. CI will run them anyway, but it takes about an hour to tell you. Its Debug jobs leave the GPU, editor and Studio suites to the Release jobs and skip the slow anatomy and groom cases (ADR-1331); configure with `-DGAMUT_TEST_SKIP_SLOW_CASES=ON` to do the same locally.

| Check | Command | Notes |
|---|---|---|
| Shader library up to date | `python3 tools/shaders/compile_shaders.py --check` | After editing `engine/render/shaders/*`, regenerate with `python3 tools/shaders/compile_shaders.py` (needs glslang and SPIRV-Cross). |
| Dependency manifest | `python3 tools/deps/gamut_deps.py check` | Every `FetchContent` pin in `cmake/GamutDependencies.cmake` is pinned by URL + SHA-256 and listed with its exact version in the licence register; `sbom` writes a CycloneDX SBOM. |
| Known vulnerabilities | `python3 tools/deps/gamut_deps.py osv` | Queries [OSV](https://osv.dev) for every pinned component; an ignored advisory needs a written mitigation in the manifest. CI also runs it weekly. |
| GCC warnings | `python3 tools/lint/check_gcc_warnings.py -p build/dev --changed-since origin/main` | Re-runs each file's compile command with `g++ -fsyntax-only` and CI's GCC flags (`-Wshadow=local -Werror` and the rest), so a Clang-only build catches the warnings the Linux CI jobs fail on before pushing. |
| MSVC shadowing | `python3 tools/lint/check_msvc_shadow.py --changed-since origin/main` | A local that hides a namespace-scope name in the same file is C4459, an error in the Windows build, and GCC never reports it (not even for anonymous-namespace names with full `-Wshadow`). A text check, no build needed, about 10 s for the whole tree; CTest runs it as `gamut_msvc_shadow_lint`. |
| Static analysis | `python3 tools/lint/run_clang_tidy.py -p build/dev -j2` | Uses `.clang-tidy` (bugprone, clang-analyzer, selected performance/misc checks; warnings are errors). Pass file filters to lint a subset, e.g. `... engine/physics`. `--require-complete` (used by CI) also fails if a tracked source is missing from the compile database. |
| Parser robustness | `GAMUT_FUZZ_ITERATIONS=1000 ./build/dev/bin/gamut_robustness_tests` | Deterministic mutation fuzzing of every untrusted-input loader (see below). CI's ASan+UBSan lane runs 1 000 mutations per target. |
| Warnings | build with `-Werror` / `/WX` | GCC `-Wshadow=local` and MSVC C4458 differ; shadowing a member breaks the Windows build. |

### Parser fuzz suite

`tests/robustness/parser_fuzz_tests.cpp` starts from valid documents written by the engine (template scenes, sample prefabs/materials/tilesets, the sample glTF robot, cooked caches, packs, saves, captures, images, terrain, WAV clips and truncated copies of miniaudio's Ogg Vorbis and FLAC test files) and applies byte-level and JSON-structure mutations. Every input must either load or fail with a non-empty error; crashes and sanitizer reports fail the suite. `GAMUT_FUZZ_SEED` changes the mutation stream, and `GAMUT_FUZZ_TRACE=1` writes each input to `<temp>/gamut_fuzz_failures/last-<target>.bin` before running it so a crashing input can be recovered. Corrupted network packets are covered by the `session fuzz:` cases in `gamut_net_tests`. When you add a loader for untrusted data, add a target with a valid seed.

### GPU failure injection

`GAMUT_GPU_FAIL=<commandbuffer|swapchain|submit>[@frame]` makes every GPU operation of that kind fail from the given frame, as a driver error would; `rhi::Device::inject_failure` does the same in tests. After 30 consecutive failures the device reports lost (`Device::lost()`, `lost_reason()`), and the player and editor exit with code 3. `gamut_device_loss` (tests/cli/device_loss.cmake) runs both apps with each kind; set `GAMUT_NO_DIALOGS=1` to suppress the error dialog when running by hand.

Suppress a clang-tidy finding only with `// NOLINT(check-name): reason` on the line, and only when the code is correct; prefer fixing it. Disabling a check globally needs a comment in `.clang-tidy`.

## Updating GitHub Actions

Workflow and dependency updates follow the same branch-and-PR process as engine changes. Review action versions in .github/workflows/ when GitHub announces a runtime deprecation, and verify every update in a CI run. Do not bypass review for generated or automated update changes.

## Adding a dependency

Follow [THIRD_PARTY_AND_LICENSES.md](docs/THIRD_PARTY_AND_LICENSES.md): justify it against writing the code, check the licence, pin a release archive by SHA-256 in `cmake/`, record it in `tools/deps/dependencies.json` and the licence register, and run `gamut_deps.py check`. Never copy proprietary engine code or assets.

## Engineering rules

- No wholesale rewrites, and never replace several foundational dependencies at once.
- Never copy proprietary source, assets or undocumented internals from other engines. Learn from public research and observable behaviour and write original code.
- Never write homegrown cryptography or security-sensitive protocols.
- Keep project, asset, save, plugin and export files compatible, with versioned migrations.
- Keep dependencies pinned, hash-verified, licensed and documented, behind Gamut-owned adapters.
- Back changes with before/after correctness and performance evidence. Never claim a test, benchmark or device run that did not happen.
- Record architectural choices as ADRs in [docs/TECHNOLOGY_DECISIONS.md](docs/TECHNOLOGY_DECISIONS.md) and keep [Known limitations](docs/KNOWN_LIMITATIONS.md), the roadmap and the changelog current.

## Finished subsystems

A subsystem labelled **Finished** in [Known limitations](docs/KNOWN_LIMITATIONS.md) is frozen until at least half of the subsystems there are Finished: leave its listed paths alone and improve something unfinished instead. Security, crash and data-loss fixes and compiler or dependency build breaks are the only exceptions, each with a test and an ADR (ADR-1335).

## Code expectations

C++20; RAII and explicit ownership; no hidden global mutable state; return `Result`/error values with context instead of crashing on bad input; validate everything read from disk or the network; keep module dependencies pointing downward (see ARCHITECTURE.md); add tests with every behaviour change; note platform fallbacks. Do not commit build output, credentials, private data or unlicensed assets.

## Commits

Use focused Conventional Commits, e.g. feat(physics): add hinge motors, fix(assets): reject
overflowing accessors, test(net): cover reconnect or docs: update platform matrix. Each commit must
build and pass the tests it touches. Commit coherent checkpoints on your task branch; do not commit
directly to main. After a verified user-visible unit of work, add a CHANGELOG.md entry and cite its
ADR. Update docs/KNOWN_LIMITATIONS.md when actual limitations change, respecting the
Finished-subsystem freeze below.

User-visible changes also add a line under ## [Unreleased] in CHANGELOG.md. CTest
gamut_docs_lint (python3 tools/lint/check_docs.py) verifies that every tracked ADR is cited in
CHANGELOG.md and that every new engine/ module appears in the ARCHITECTURE.md module map. Releases
are cut by tagging vX.Y.Z; see docs/RELEASE_PROCESS.md.

## Branches and pull requests

- main is the sole long-lived integration branch. It is not an agent workspace.
- All normal changes, including documentation, dependency updates, agent work and fixes, must be
  developed on a short-lived branch and submitted through a pull request targeting main. This
  supersedes the direct-to-main delivery policy recorded in ADR-0002; see ADR-1937.
- Never commit or push directly to main during normal development. Emergency recovery is the only
  exception and must be explicitly authorised by the repository owner and documented afterwards.
- Use one branch per coherent task and one isolated Git worktree or clone per agent that edits files.
  Suggested names: feat/<topic>, fix/<topic>, perf/<topic>, docs/<topic>, or agent/<role>/<topic>.
  Do not share a branch between concurrently active agents.
- Start from current main: git fetch origin, git switch main, git pull --ff-only origin main, then
  git switch -c <branch-name>.
- Push only your task branch with git push -u origin HEAD. Open a focused PR to main; include the
  problem, design, changed areas, compatibility risks, tests, benchmark conditions and known
  limitations. Link relevant issues and ADRs.
- Keep PRs reviewable. Split unrelated work. A principal agent may coordinate and review subordinate
  PRs, but the repository maintainer retains final approval and merge authority.
- Before updating an open PR, fetch the latest main and reconcile the branch. Prefer a normal merge
  from main or additional commits after publication; do not rewrite published history or force-push.
- Do not bypass failed or pending checks. Fix failures or document a genuine infrastructure blocker
  and obtain maintainer direction before merging.
- Delete short-lived branches after their PR is merged. Never delete or force-push main.
- Release and pre-release builds continue to come from main as described in docs/RELEASE_PROCESS.md.
  ci.yml and the commit-attribution workflow run on pull requests.

## Main-branch enforcement

This written policy does not technically prevent a direct push by itself. The repository maintainer
should configure and verify an active GitHub branch ruleset for main that:

- Requires a pull request before merging.
- Requires the Commit attribution check and the relevant Gamut CI build/test checks to pass.
- Blocks force pushes and deletion of main.
- Requires PR conversations to be resolved before merging.
- Restricts bypass permissions to explicitly trusted maintainers; agents should not receive bypass
  permission.

Choose an approval requirement that fits the actual maintainer team. Regardless of the configured
approval count, the maintainer must inspect the PR diff and validation evidence before merging.
Verify these settings in GitHub repository settings; do not assume documentation alone enforces them.

## Commit authorship

Commits must preserve accurate human authorship. Keep genuine human co-authors and required human
sign-offs. Do not add an AI assistant, coding agent, model, provider or automated service as a
co-author or contributor. This includes Perplexity and every other AI tool, including
`Co-authored-by`, `Assisted-by`, `Generated-by`, `AI-Generated-By` and equivalent trailers.
Never alter a human author's or committer's identity to conceal or misrepresent who made a change.

The hook in `.githooks/commit-msg` rejects known AI-tool attribution trailers before local commits
are created. Install it with:

~~~bash
chmod +x .githooks/commit-msg && git config --local core.hooksPath .githooks
~~~

If you use [pre-commit](https://pre-commit.com), `pre-commit install` enables
[`.pre-commit-config.yaml`](.pre-commit-config.yaml) instead: the same attribution check plus the
docs lint and the dependency audit, which also keeps [`COPYRIGHT.txt`](COPYRIGHT.txt) current.

The `Commit attribution` workflow checks all commits introduced by each push and pull request.
GitHub web/API commits skip local hooks, so the workflow is the server-side check. To make it
merge-blocking, require the `Commit attribution` status check in the repository's branch protection
or ruleset settings. Without a required check, a failing workflow reports a violation but does not
prevent a direct push to an unprotected branch.
