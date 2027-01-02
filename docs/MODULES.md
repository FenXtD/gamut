# Modules: download and build only what you need

Gamut is 36 engine modules plus Studio, content and docs. You do not need all of them.
If you work on physics, audio or the MIMIC human, you can download and build just that module and
the modules it depends on. ADR-1139 in [TECHNOLOGY_DECISIONS.md](TECHNOLOGY_DECISIONS.md) records the design.

## Download only some modules

`tools/components/get_gamut.py` makes a partial git clone: it downloads only the files of the
modules you name, their dependencies and the small build skeleton. It is a single Python file and
needs only git 2.27 or newer.

```sh
curl -LO https://raw.githubusercontent.com/FenXtD/gamut/main/tools/components/get_gamut.py
python3 get_gamut.py list                     # every module and component, with dependencies
python3 get_gamut.py clone physics audio      # ./gamut with physics, audio and their dependencies
cd gamut
python3 tools/components/get_gamut.py add net # add another module later
```

With `--depth 1` (no history) a physics checkout from GitHub is 4 MB in all, git data included, and takes a few seconds. Use `--depth 1` to skip history and `--ref v0.2.0-rc.1` for a tag. Components select larger parts:

| Component | Contents |
|---|---|
| `studio` | Gamut Studio, the player app and the `gamut` CLI (pulls every module) |
| `benchmarks` | benchmark programs (every module) |
| `content` | the bundled asset library |
| `docs` | documentation |
| `tests` | all integration tests and fixtures |
| `all` | everything, the same as a normal `git clone` |

## Build only some modules

```sh
cmake -S . -B build -G Ninja -DGAMUT_MODULES=physics,audio
cmake --build build
ctest --test-dir build
```

CMake adds the dependencies, fetches only the third-party libraries those modules use and prints
what it chose. Test suites for modules you did not select are listed as disabled. Leaving
`GAMUT_MODULES` empty builds everything, as before. This also works in a full checkout, if you only
want a faster build.

Measured on 2026-12-25 (2-core Linux VM, GCC 15, Release, tests on):

| Selection | Files | Ninja steps | Third-party libraries |
|---|---|---|---|
| everything | 224 MB (+420 MB history) | ~1,970 | 23 |
| `core` | 1.9 MB | 78 | 2 |
| `audio` | 3.4 MB | 124 | 3 |
| `anatomy` | 27 MB (body data) | 149 | 2 |
| `physics` | 2.6 MB (+3.7 MB history) | 315 | 5 |
| `script` | 11 MB | 611 | 10 |
| `render` | 22 MB | 577 | 7 |

Studio, the player and the CLI need every module, so `GAMUT_BUILD_TOOLS` is turned off for a
partial selection. Samples and benchmarks also need every module.

## The manifest

`cmake/gamut_modules.json` describes each module: `deps` (other modules), `fetch` (third-party
libraries from `cmake/GamutDependencies.cmake`), `paths` (folders it needs) and `tests`. CMake and
`get_gamut.py` both read it.

- `deps` is generated: run `python3 tools/components/manifest.py update` after changing a module's
  `gamut_add_module` DEPS. `manifest.py check` runs in CI and in ctest (`gamut_module_manifest`).
- If a module starts using a new folder (a `third_party/` library, data), add it to its `paths`.
  `manifest.py check` fails when a module's CMakeLists.txt reads a `${PROJECT_SOURCE_DIR}/...` path
  that neither it, its dependencies nor `always` download.
  It also fails when a module's test includes a file by a relative path (`#include
  "../timing_budget.hpp"`) outside its `tests`, a dependency's or `always`; shared test headers go
  in `always` (ADR-2695).
  The CI `modules` job builds a sparse physics checkout, so a missing path shows up as a build
  failure there.
