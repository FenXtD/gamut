# Release process

The first tag is a release candidate, 0.2.0-rc.1. The process is written and tested so that cutting
one stays boring. Boring is the goal.

How Gamut versions are numbered, what a release contains, and the exact steps to cut one. Tooling: `tools/release/release.py` (tested by `ctest -R gamut_release_tools`) and `.github/workflows/release.yml`. Related: [CHANGELOG.md](../CHANGELOG.md), SECURITY.md, [DIAGNOSTICS.md](DIAGNOSTICS.md).

## Versions and compatibility

- Versions follow [Semantic Versioning 2.0.0](https://semver.org/spec/v2.0.0.html). The single source is `project(Gamut VERSION x.y.z)` in CMakeLists.txt; `gamut version`, crash reports and diagnostics bundles print it with the git revision.
- Tags are `vX.Y.Z` (pre-releases `vX.Y.Z-rc.N`, published as GitHub pre-releases). Every tag is cut from `main`.
- Before 1.0.0: a minor version (0.3.0) may change public C++ headers and the Lua API; a patch version (0.2.1) only fixes bugs and never changes file formats incompatibly.
- File formats (`gamut.project`, `.vscene`, `.vmat`, `.vpak`, save games, network protocol) carry their own version numbers. A release must open everything the previous release wrote (migrations on load, tested); anything that cannot be migrated is listed under "Changed" with the manual step. Exported games embed the player they were exported with, so shipped games never change underneath their players.
- Native plugins use a versioned C ABI (`engine/plugin/include/gamut/plugin/gamut_plugin.h`). It is at `GAMUT_PLUGIN_API_MAJOR 1`, `MINOR 1`, and the host loads a plugin only when the majors match and the plugin's minor is no higher than the host's (see [PLUGINS.md](PLUGINS.md)). Binary compatibility is promised for that C ABI, not for the C++ engine headers.

## Changelog rules

- Every user-visible change adds a line under `## [Unreleased]` in CHANGELOG.md in the same commit, in one of Added, Changed, Deprecated, Removed, Fixed, Security ([Keep a Changelog 1.1.0](https://keepachangelog.com/en/1.1.0/)).
- Write for game developers, not engine developers: what they can do now, what they must change. Do not claim more than the tests verify; name unverified platforms.
- At release time the Unreleased section becomes `## [X.Y.Z] - YYYY-MM-DD` and a new empty Unreleased section goes on top. `release.py check` refuses tags whose section is missing, undated or empty; `release.py notes X.Y.Z` prints the section, which becomes the GitHub release text.

## What a release contains

Per platform (linux-x86_64, windows-x86_64, macos-arm64), built as RelWithDebInfo (optimised, `NDEBUG`, with debug information) after the test suite passes on that runner (the GPU and editor suites are skipped there when CI already passed them on the same commit; see Cutting a release, step 5):

| Archive | Contents |
|---|---|
| `gamut-X.Y.Z-<platform>.tar.gz` (Windows: `.zip`) | `bin/gamut`, `bin/gamut_editor`, `bin/gamut_player` without debug information; `samples/arena`, `samples/dungeon_crawler`, `samples/platformer`, `samples/ridge_run` from a checkout of [gamut-demo-projects](https://github.com/FenXtD/gamut-demo-projects) (`release.py package --demos`); README, LICENSE, COPYRIGHT.txt, THIRD_PARTY_NOTICES.txt, CHANGELOG, SECURITY, RELEASE_NOTES.md; `docs/` (getting started, user guide, diagnostics, known limitations, platform support) |
| `gamut-X.Y.Z-<platform>-symbols.tar.gz` (Windows: `.zip`) | Linux: `.build-id/aa/rest.debug` (objcopy `--only-keep-debug`; the stripped binaries carry a `.gnu_debuglink`); macOS: `<exe>.dSYM`; Windows: `<exe>.pdb` |

Plus `gamut-X.Y.Z-sbom.cdx.json` (CycloneDX SBOM from `tools/deps/gamut_deps.py sbom`) and `SHA256SUMS.txt` covering every file.

Symbol archives are what turn crash-report frames into function names (`tools/crash/symbolize.py crash.txt --symbols <unpacked symbols folder>`; it matches GNU build-ids, so the wrong build's symbols are refused). Never delete the symbol archive of a release that is still in use; GitHub release assets are the archive of record.

## Cutting a release

Three commands:

```sh
python3 tools/release/release.py prepare 0.3.0     # or 0.3.0-rc.1
git commit -am "chore(release): Gamut 0.3.0" && git push origin main
# then tag; the release workflow waits for Gamut CI on that commit:
git tag -a v0.3.0 -m "Gamut 0.3.0" && git push origin v0.3.0
```

1. On an up-to-date `main`: choose the version (see Versions above) and read docs/KNOWN_LIMITATIONS.md for anything the notes must mention.
2. `release.py prepare X.Y.Z` sets `project(Gamut VERSION ...)` in CMakeLists.txt, turns the Unreleased entries into `## [X.Y.Z] - <today, UTC>` under a new empty `## [Unreleased]`, updates the compare links at the bottom of CHANGELOG.md and runs `release.py check`. It refuses (and changes nothing) when the Unreleased section is empty, the version already has a section or the version is not SemVer. It never commits, tags or pushes.
3. Commit (`chore(release): Gamut X.Y.Z`) and push to `main`. Waiting for Gamut CI is optional: the release workflow waits for it (step 5).
4. Tag and push the tag.
5. The release workflow checks the tag again and runs the shader, dependency and advisory gates. It builds on Linux, Windows and macOS while the web player builds (they no longer wait for it), packages each platform and smoke-runs the packaged CLI (`version`, `new`, `check`). It drafts the GitHub release.
   - **Tests on the release build:** when a green Gamut CI or pre-release run exists for the tagged commit, those runs have already passed the GPU, editor and Studio suites on the same three runners, so the release build runs every other suite (`ctest -LE gpu`) instead of the whole hour again.
   - **CI still running:** `ci.yml` also runs on `v*` tags, so the tagged commit always gets a run that a later push to `main` cannot supersede. After its build, the release waits up to 100 minutes for a queued or running CI or pre-release run on the commit and takes the short path if it passes. You can push the tag right after the release commit.
   - **No green run found:** the run failed or was cancelled, or none finished in time. The full suite runs, as before.
   - **Forcing the full suite:** set the repository variable `RELEASE_FULL_TESTS=1`.
   - **A runner that never starts:** hosted macOS arm64 runners are sometimes not assigned at all, and the job is cancelled after 15 minutes with no step run (this stopped v0.3.0). The draft is still created from the platforms that built, and its notes name the missing one. Re-run that job; its archives are added to the draft. A build or test failure still blocks the draft (ADR-1473).
   - **Compiler cache:** Linux and macOS builds use ccache, sharing the pre-release pipeline's cache, so a release no longer compiles everything from scratch (ADR-1473).
   - **Limitation:** in the short path the GPU suites ran on CI's Release and Debug builds, not on the RelWithDebInfo binaries that are packaged.
6. The maintainer downloads at least one archive per platform, verifies `sha256sum -c SHA256SUMS.txt`, starts the editor from the archive, and publishes the draft.
7. Afterwards: record in the release notes what was verified and on which machines.

Dry run: Actions → "Gamut release" → Run workflow with a tag name builds and packages without creating a release (an unreleased version only warns in the check job); the archives are attached to the run as artifacts.

## Pre-release builds

`.github/workflows/prerelease.yml` gives testers packaged builds of work that is not on `main` yet. `ci.yml` and `release.yml` are not involved.

- **When it runs:** by hand from `main` (Actions → "Gamut pre-release" → Run workflow; untick publish for a build-only run), or on a push to a `prerelease/**` branch. Until 2026-12-27 it also ran on every push to `systems-excellence`, which has since been merged into `main`.
- **Version:** `python3 tools/release/release.py prerelease --run <N>` gives `<next minor>-pre.<YYYYMMDD>.<run>`, for example `0.3.0-pre.20261227.4`. This is a SemVer pre-release of the next minor, so it sorts before 0.3.0 and after every 0.2.x.
- **Tag:** `pre-<version>`. It never starts with `v`, so `release.yml` does not run.
- **Sanitizers:** the same ASan+UBSan and TSan runs as `ci.yml`. Publishing waits for them.
- **Contents:** the same archives, symbols, SBOM and `SHA256SUMS.txt` as a release, after the full test suite on each runner and a packaged CLI smoke run. A WebAssembly build is checked as well.
- **Notes:** the Unreleased section of CHANGELOG.md, truncated.
- **Retention:** only the five newest `pre-*` pre-releases and their tags are kept; older ones are deleted.
- **Gate:** commit attribution on the branch's own commits (`origin/main..HEAD`), release-tool tests, docs lint, shader and dependency checks.
- **Caveat:** pre-releases are unsigned and validated only on hosted runners (no physical GPU). Do not announce them as releases.

## Release history

0.2.0-rc.1 (2026-12-25) is the first tag: a release candidate cut from the `release/0.2.0` branch, built by run [51805499151](https://github.com/FenXtD/gamut/actions/runs/51805499151) (all jobs passed) and published as a [GitHub pre-release](https://github.com/FenXtD/gamut/releases/tag/v0.2.0-rc.1) with Windows, macOS, Linux and web archives, symbols, an SBOM and `SHA256SUMS.txt`. Before it, a dry run on 2026-12-24 ([51629694162](https://github.com/FenXtD/gamut/actions/runs/51629694162)) failed on a MIMIC timing budget on the Windows runner, fixed in 9e20954. Earlier, two dry runs were made on 2026-11-18: [44313240171](https://github.com/FenXtD/gamut/actions/runs/44313240171) found the Windows crash-log and exception-reason problems fixed in 25314ce. In [44321781036](https://github.com/FenXtD/gamut/actions/runs/44321781036) the check job and the Linux and Windows packaging jobs passed, but the macOS job was cancelled after 15 minutes with no failing step.

## Not done by the pipeline

- Code signing and notarization: Windows Authenticode and macOS Developer ID signing + notarization need certificates and Apple credentials only the maintainer can provide. Until then, Windows SmartScreen and macOS Gatekeeper warn on first launch (macOS: right-click → Open, or `xattr -d com.apple.quarantine`).
- Installers (MSI, DMG, .deb/AppImage) and auto-update; archives only.
- Universal macOS binaries (arm64 only; Intel Macs are not built).

## Security response

SECURITY.md describes private reporting. Process for maintainers:

1. Acknowledge a private report within 3 working days; reproduce it on `main` and the latest release.
2. Fix privately (a GitHub security advisory draft keeps the discussion private), add a regression test, and prepare a patch release (X.Y.Z+1) from `main`.
3. Release, then publish the advisory with affected versions, the fix version, credit (if the reporter wants it) and a CHANGELOG "Security" entry.
4. Only the latest release receives security fixes before 1.0.0.

## Dependency updates

- Pins live in cmake/GamutDependencies.cmake (URL + SHA-256 for every fetched dependency); licences and reviewed advisories in tools/deps/dependencies.json; versions in docs/THIRD_PARTY_AND_LICENSES.md.
- Gamut CI runs `gamut_deps.py check` and `osv` on every push and weekly, so a new advisory against an unchanged pin fails the weekly run.
- To update a dependency: change the URL and SHA-256, update THIRD_PARTY_AND_LICENSES.md, run the full test suite (and the sanitizer jobs in CI), add a CHANGELOG line ("Changed" or "Security"). A security update of a dependency is handled like a Gamut vulnerability above.
- An advisory that cannot be fixed upstream goes into `osv_ignore` with the mitigation Gamut applies, and into KNOWN_LIMITATIONS.md.
