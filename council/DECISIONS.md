# Council decisions and reviews

These are coordination decisions. Engine design decisions still go in ADRs in
[docs/TECHNOLOGY_DECISIONS.md](../docs/TECHNOLOGY_DECISIONS.md).

## C-001: Council agents push directly to main (2026-12-31)

AGENTS.md and ADR-1937 send every change through a pull request. The owner has instructed the
Gamut Council directly to push small commits straight to `main`, after building and testing
locally and rebasing on the latest `main`, and never to force-push. That instruction comes from the
final authority over the repository, so it applies to council agents. Everything else in
AGENTS.md, CONTRIBUTING.md and ADR-1937 still applies. That includes the freeze on Finished
subsystems, ADRs, the changelog, honest maturity labels, and the ceiling of eight agents (the
council has exactly eight).

## C-002: Consolidate onto one branch (2026-12-31)

The owner asked for `main` to be the only branch. On review:

- `agent/audit/core-hardening` (ADR-1940 to ADR-1942), `agent/director/ci-green-gles` and `agent/research/scorecard` had work that was not on main. It was cherry-picked onto main.
- `policy/agent-orchestration` was already on main as #25.
- `fix/regenerate-stale-shaders` had no commits that main lacked.
- `feat/curve-easing-segments` (341 commits behind) was superseded by the easing segments already on main (ADR-1391, ADR-1417 and ADR-1440), and its ADR number 1388 is used by something else.

After that, every other branch is deleted.

## C-003: ADR number blocks (2026-12-31)

To stop parallel agents taking the same ADR number, each lane takes numbers from its own block.
The blocks are listed in [README.md](README.md).

## Council review 1 (2026-12-31)

Inputs: KNOWN_LIMITATIONS (57 subsystems: 2 Finished, 44 Usable, 9 Experimental, 2 Missing), the
scorecard backlog, and CI on main (green apart from the open GLES hair-shadow item in N1, fixed
by the cherry-picked `ci-green-gles` commit).

Decisions:

- Wave 1 is reliability: N1 to N4. It runs alongside wave 2 because each lane owns separate paths.
- Wave 2 is the competitive gaps that a 2-core machine without a GPU can verify: see [ROADMAP.md](ROADMAP.md).
- Rendering work needs reference images and lavapipe evidence. It does not claim physical-GPU performance.

## C-004: No AI-attribution trailers, and one history fix (2026-12-31)

The owner decided that no commit in this repository carries a `Co-authored-by: Perplexity`
trailer or any other AI-attribution line, matching AGENTS.md and the `Commit attribution` check.
Seven council claim commits had already landed with the trailer. With the owner's one-time
authorisation, the lead rewrote only those commit messages and pushed once with
`--force-with-lease` (`9c8385a9` became `f82cc094`; the tree did not change). There are no more
force-pushes.

Agents whose platform rules require the trailer do not push. They deliver `git format-patch`
files under `/home/user/workspace/patches/<agent>/`, with build and test evidence, and the lead
reviews, checks and lands them.

## C-005: Shared-machine build rules (2026-12-31)

All eight agents share one machine (2 cores, 7 GB RAM, a 20 GB disk). Builds go through a lock
(`/home/user/workspace/council-bin/gbuild`) so only one compile runs at a time. Each agent keeps
at most one build directory. Builds are configured with `GAMUT_MODULES` set to the agent's own
modules, `GAMUT_PCH=OFF` (so the shared ccache hits across clones) and `GAMUT_DEBUG_INFO=none`.
The lead's clone holds the full integration build.
