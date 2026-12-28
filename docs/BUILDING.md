# Building Gamut quickly

The first build is slow. I know. This page explains where the time goes and what keeps every build
after it short.

Quick start: [GETTING_STARTED.md](GETTING_STARTED.md). This page explains why a first build takes a while and what the build does to keep later builds short.

## Where the time goes

All numbers below were measured on 2026-12-23 on a 2-core Linux VM with GCC 15, using a Release build of everything (engine, Studio, tests, samples). The source for the numbers is `.ninja_log`.

| Part | CPU time | Share |
|---|---|---|
| Gamut engine and Studio code | ~2,230 s | 55% |
| Gamut tests | ~920 s | 23% |
| Third-party code (glslang, SPIRV-Cross, HarfBuzz, Basis Universal, Jolt, Luau, ...) | ~880 s | 22% |
| Linking | ~15 s | <1% |

That is about 4,050 CPU-seconds, or roughly 35 minutes on 2 cores and 9 minutes on 8 cores. Third-party code is built once per build directory. Linking was never the problem.

Most of Gamut's own compile time is spent parsing headers, not compiling the file itself. For example, `editor/src/component_clipboard.cpp` has 132 lines, but after preprocessing it is 168,000 lines: 84% is the C++ standard library and most of the rest is `editor.hpp` and the engine headers it pulls in. Template instantiation accounts for 71% of the time spent parsing that file. Nearly all of it comes from the `Editor` class, whose several hundred `std::vector`, `std::unique_ptr` and `std::unordered_map` members are instantiated again in each of the 83 files that include `editor.hpp`.

## What the build does about it

| Setting | Default | Effect |
|---|---|---|
| `GAMUT_PCH` | ON (OFF on CI lanes that use a compiler cache) | Precompiles the 20 most-used standard headers. Gamut targets with the same effective compile options share one PCH (3 groups for 92 targets on Linux: most targets, those that inherit Jolt's `-msse4.2`, and `gamut_groom` with `-fno-math-errno`); the Studio and its tests build their own with `editor.hpp` and `imgui.h`. The configure prints how many are shared. A typical Studio file compiles 2.4x faster (5.0 s down to 2.1 s). |
| `GAMUT_DEBUG_INFO` | `full` | Debug information in Debug and RelWithDebInfo builds: `full` (`-g`), `lines` (`-g1`: file and line for stack traces and profilers) or `none` (`-g0`). See "Disk space" below. |
| `GAMUT_CCACHE` | ON | Uses `ccache` or `sccache` automatically if it is installed. Rebuilding after a clean, a branch switch or a touched header becomes cache hits. |
| `GAMUT_FAST_LINKER` | ON | Links with `mold`, or `lld` if mold is missing, when either is installed (Linux). This matters most for Debug builds with debug info. |

Notes:

- GCC's `.gch` files are not byte-identical between builds, so after a clean the cache misses every file that uses a PCH. On CI the cache is the bigger win, which is why `GAMUT_PCH` turns itself off when `CI` is set and a cache launcher is configured.
- If you pass `-DCMAKE_CXX_COMPILER_LAUNCHER=ccache` yourself, also run `ccache --set-config sloppiness=pch_defines,time_macros,include_file_mtime,include_file_ctime`, or ccache will never hit on PCH files. The automatic launcher sets this for you.
- The clang-tidy lane configures with `GAMUT_PCH=OFF`, so a file that forgets an include still fails there.

## Disk space

Measured on 2026-12-24 (2-core Linux VM, GCC 15, Debug):

- Before precompiled headers were shared, each of the 92 Gamut targets built its own copy of the same standard-library PCH: 113 MB and 3.4 s each with `-g`, so about 10 GB and 5 CPU-minutes for a full build (5.5 GB of them were on disk when a build ran out of space). Sharing leaves three, plus the Studio's two and Jolt's own.
- Debug information is most of a Debug build directory. `engine/gameui/src/gameui.cpp` compiles to 4.3 MB with `-g`, 2.1 MB with `-g1` and 1.3 MB with `-g0` (4.0 s, 3.5 s and 3.6 s). A Debug build with `-g` and per-target PCH had filled about 11 GB two-thirds of the way through, and a linked player or test binary was about 390 MB.
- On a small disk, configure with `-DGAMUT_DEBUG_INFO=lines` (stack traces still name files and lines) or `none`. Switching recompiles everything once.

## Build less

- `cmake --preset studio && cmake --build --preset studio` builds only the Studio, the player and the CLI: no tests, samples or benchmarks. That skips about a third of a full build: on 2026-12-25, tests were 1,660 of about 5,030 compile CPU-seconds, the Studio 900, third-party code 850 and the engine libraries about 1,600.
- `cmake --preset engine && cmake --build --preset engine` builds the engine libraries only, which is what a game that links Gamut needs: 1,346 build steps instead of 1,982, with no Studio, player, CLI, tests, samples or benchmarks.
- Test sources compile at `-O1` in optimised GCC and Clang builds (`GAMUT_TEST_OPTIMIZATION`, empty for the build type's own flags). Test files are mostly straight-line `CHECK` code, and at `-O3` most of their compile time is spent in the optimiser: `project_tests.cpp` took 20.7 s at `-O3`, 19.4 s at `-O2` and 12.5 s at `-O1`. The engine libraries the tests link keep the build type's flags, so the code under test is the code that ships.
- Building one module and what it depends on: `-DGAMUT_MODULES=physics`, or a sparse checkout of just that module (see [MODULES.md](MODULES.md)).
- Build only the target you are working on, for example `cmake --build build/release --target gamut_editor` or `--target gamut_physics_tests`.
- Use the `dev` preset (Debug, `-O0`) while iterating. At `-O3`, the optimiser accounts for most of the time in large files such as `panels.cpp`; `-O2` saves almost nothing there.

## Using Gamut from your own CMake project

A game can add Gamut as a subproject instead of building it separately:

```cmake
add_subdirectory(path/to/gamut gamut)        # or FetchContent_MakeAvailable(gamut)
target_link_libraries(my_game PRIVATE GAMUT::Runtime)
```

As a subproject, Gamut builds its libraries only. `GAMUT_BUILD_TESTS`, `GAMUT_BUILD_SAMPLES`, `GAMUT_BUILD_BENCHMARKS` and `GAMUT_BUILD_TOOLS` default to OFF; set any of them to ON before `add_subdirectory` to get them back. `GAMUT_MODULES` works the same way, so `set(GAMUT_MODULES physics)` builds core, ecs, scene, gameplay and physics: 266 build steps instead of about 1,980 for a full top-level build (2-core VM, 2026-12-25). Without `GAMUT_MODULES`, the default subproject build is about 1,350 steps. [tests/embed](../tests/embed/CMakeLists.txt) is a minimal example, and CI builds and runs it.

## Known remaining costs

1. **`editor.hpp` is one 3,400-line header.** Every change to it recompiles the whole Studio (about 125 files). Splitting it by panel would make most Studio edits recompile one or two files. This is the biggest remaining win for Studio work.
2. **Generated shader library.** `engine/render/generated/builtin_shaders.cpp` is about 105,000 lines and is rebuilt whenever a shader changes.
3. **Large test files.** `studio_ux_tests.cpp` and `editor_tests.cpp` took about 55 s each and crashed MSVC's compiler in about one Windows Release run in three; they are now five files of under 3,300 lines (ADR-1475) that build in parallel.
