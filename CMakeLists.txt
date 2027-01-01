# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.24)
project(Gamut VERSION 0.5.0 DESCRIPTION "Independent cross-platform game engine" LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Gamut uses no C++20 modules. Without this, CMake scans every C++20 source for module
# dependencies with whatever clang-scan-deps it finds; on Android CI it picked the host's
# clang-scan-deps-21, which cannot read the NDK compiler's precompiled headers (SDL3).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

# A game that adds Gamut with add_subdirectory or FetchContent gets the engine only: Gamut's own
# tests and benchmarks are a third of a full build's compile time (docs/BUILDING.md).
option(GAMUT_BUILD_TESTS "Build Gamut automated tests" ${PROJECT_IS_TOP_LEVEL})
# No effect since the demo projects moved to https://github.com/FenXtD/gamut-demo-projects;
# kept so existing -DGAMUT_BUILD_SAMPLES=OFF command lines and generated CI files still configure.
option(GAMUT_BUILD_SAMPLES "No effect (the samples moved to gamut-demo-projects)" OFF)
option(GAMUT_BUILD_BENCHMARKS "Build Gamut benchmark executables" ${PROJECT_IS_TOP_LEVEL})
option(GAMUT_WARNINGS_AS_ERRORS "Treat project warnings as errors" OFF)
option(GAMUT_WITH_GRAPHICS "Build platform, RHI, renderer and graphical tools (requires SDL3)" ON)
# The editor, standalone player and `gamut` CLI are host tools; cross builds (the Web) ship only the engine
# libraries and the player.
# A parent project that embeds Gamut links its libraries; it can turn the tools back on.
if(ANDROID OR IOS OR EMSCRIPTEN OR NOT PROJECT_IS_TOP_LEVEL)
    set(_gamut_tools_default OFF)
else()
    set(_gamut_tools_default ON)
endif()
option(GAMUT_BUILD_TOOLS "Build the editor, the standalone player and the gamut CLI" ${_gamut_tools_default})
# Link-time optimisation of Gamut-owned targets in optimised builds. Third-party libraries keep their own settings.
option(GAMUT_LTO "Interprocedural (link-time) optimisation for Gamut targets in Release builds" OFF)
if(GAMUT_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT GAMUT_LTO_SUPPORTED OUTPUT _gamut_ipo_error LANGUAGES CXX)
    if(NOT GAMUT_LTO_SUPPORTED)
        message(WARNING "GAMUT_LTO requested but not supported by this toolchain: ${_gamut_ipo_error}")
    endif()
endif()
# Build speed (docs/BUILDING.md, "Why the build is slow and what makes it faster").
# 84% of what the compiler parses in a typical Gamut file is the C++ standard library, so the
# common standard headers are precompiled once per target. Off for include-hygiene checks
# (clang-tidy), where every file must include what it uses.
# On CI a compiler cache outlives the build directory, and GCC's .gch files differ byte for byte
# between builds, so every file would miss the cache: there the cache wins and PCH is off.
# Cross builds (Android, iOS, Web) keep it off until measured on those toolchains.
set(_gamut_pch_default ON)
if((DEFINED ENV{CI} AND CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache|sccache") OR ANDROID OR IOS OR EMSCRIPTEN)
    set(_gamut_pch_default OFF)
endif()
option(GAMUT_PCH "Precompile common headers (C++ standard library; editor.hpp for the Studio)" ${_gamut_pch_default})
# Optimisation of the test sources themselves (docs/BUILDING.md, "Build less"). Test files are
# mostly straight-line CHECK code, where -O3 spends most of the compile in the optimiser for no
# benefit: -O1 compiles them about 40% faster. Only the test files change; the engine libraries
# they test keep the build type's flags, so the code under test is the code that ships. Empty
# keeps the build type's flags. GCC and Clang only, in optimised build types.
set(GAMUT_TEST_OPTIMIZATION "-O1" CACHE STRING "Optimisation flag for test sources in optimised builds (empty: same as the build type)")
# Debug information (docs/BUILDING.md, "Disk space"). Full -g makes a Debug build directory
# several times larger than the code it holds; "lines" (-g1) keeps file and line for stack
# traces, crash reports and profilers, "none" drops it. Applies to Debug and RelWithDebInfo.
set(GAMUT_DEBUG_INFO "full" CACHE STRING "Debug information: full (-g), lines (-g1) or none (-g0)")
set_property(CACHE GAMUT_DEBUG_INFO PROPERTY STRINGS full lines none)
if(NOT GAMUT_DEBUG_INFO MATCHES "^(full|lines|none)$")
    message(FATAL_ERROR "GAMUT_DEBUG_INFO must be full, lines or none, not '${GAMUT_DEBUG_INFO}'")
endif()
if(NOT MSVC AND NOT GAMUT_DEBUG_INFO STREQUAL "full")
    if(GAMUT_DEBUG_INFO STREQUAL "lines")
        set(_gamut_g "-g1")
    else()
        set(_gamut_g "-g0")
    endif()
    foreach(_lang C CXX)
        foreach(_cfg DEBUG RELWITHDEBINFO)
            string(REGEX REPLACE "(^| )-g[0-9a-z]*" "" _flags "${CMAKE_${_lang}_FLAGS_${_cfg}}")
            set(CMAKE_${_lang}_FLAGS_${_cfg} "${_flags} ${_gamut_g}")
        endforeach()
    endforeach()
endif()
# A compiler cache makes rebuilds after a branch switch, a clean or a header touch nearly free.
# Used automatically when ccache (or sccache) is installed and no launcher was given.
option(GAMUT_CCACHE "Use ccache or sccache automatically when found" ON)
if(GAMUT_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER AND NOT CMAKE_GENERATOR MATCHES "Visual Studio|Xcode")
    find_program(GAMUT_CCACHE_PROGRAM NAMES ccache sccache)
    if(GAMUT_CCACHE_PROGRAM)
        # PCH needs these sloppiness flags or ccache never hits (ccache manual, "Precompiled headers").
        set(_gamut_launcher ${CMAKE_COMMAND} -E env
            "CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime" ${GAMUT_CCACHE_PROGRAM})
        set(CMAKE_C_COMPILER_LAUNCHER ${_gamut_launcher})
        set(CMAKE_CXX_COMPILER_LAUNCHER ${_gamut_launcher})
        message(STATUS "Gamut: compiler cache ${GAMUT_CCACHE_PROGRAM}")
    endif()
endif()
# A faster linker when one is installed (mold, then lld); the big test and editor binaries link
# in a fraction of the time of GNU ld.
option(GAMUT_FAST_LINKER "Link with mold or lld when available" ON)
if(GAMUT_FAST_LINKER AND NOT MSVC AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN AND NOT CMAKE_LINKER_TYPE)
    find_program(GAMUT_MOLD mold)
    find_program(GAMUT_LLD NAMES ld.lld lld)
    if(GAMUT_MOLD)
        set(CMAKE_LINKER_TYPE MOLD)
    elseif(GAMUT_LLD)
        set(CMAKE_LINKER_TYPE LLD)
    endif()
    if(CMAKE_LINKER_TYPE)
        message(STATUS "Gamut: linker ${CMAKE_LINKER_TYPE}")
    endif()
endif()
set(GAMUT_SANITIZE "" CACHE STRING "Sanitizers for Gamut targets: '', 'address,undefined', 'thread'")
# Sanitized Debug builds compile at -O1 (ADR-1484), as the AddressSanitizer and ThreadSanitizer
# documentation recommends: at -O0 every math helper stays an instrumented call and the CI lanes
# ran 60-120 minutes. Asserts stay on (Debug keeps NDEBUG undefined); GAMUT_SANITIZE_OPT=-O0
# restores the old flags for stepping through a report in a debugger.
set(GAMUT_SANITIZE_OPT "-O1" CACHE STRING "Optimization level for sanitized Debug builds (non-MSVC)")
if(GAMUT_SANITIZE AND NOT MSVC AND GAMUT_SANITIZE_OPT)
    foreach(_lang C CXX)
        string(REGEX REPLACE "(^| )-O[0-9sgz]*" "" _flags "${CMAKE_${_lang}_FLAGS_DEBUG}")
        set(CMAKE_${_lang}_FLAGS_DEBUG "${_flags} ${GAMUT_SANITIZE_OPT}")
    endforeach()
endif()

include(GamutTargets)
include(GamutDependencies)

if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
endif()

# Engine modules (docs/MODULES.md): GAMUT_MODULES picks a subset; only the third-party
# libraries those modules need are fetched. Core packs (`.vpak`) are compressed with zstd and
# signed with Monocypher's Ed25519 (ADR-0154).
include(GamutModules)
gamut_select_modules()
if(NOT GAMUT_ANY_GRAPHICS)
    set(GAMUT_WITH_GRAPHICS OFF)
endif()
if(NOT GAMUT_ALL_MODULES AND GAMUT_BUILD_TOOLS)
    message(STATUS "Gamut: Studio, the player app and the CLI need every module; not built")
    set(GAMUT_BUILD_TOOLS OFF)
endif()
foreach(_dep ${GAMUT_SELECTED_FETCHES})
    cmake_language(CALL gamut_fetch_${_dep})
endforeach()
foreach(_module ${GAMUT_SELECTED_MODULES})
    add_subdirectory(engine/${_module})
endforeach()
if(TARGET gamut_anatomy)
    # engine/anatomy/src/anatomy.cpp (MIMIC-owned) keeps an unused `kPi`, which stops -Werror clang
    # builds (macOS CI and release). Silenced here without editing the file; remove once it is fixed.
    set_source_files_properties(engine/anatomy/src/anatomy.cpp DIRECTORY engine/anatomy
        PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-unused-const-variable>")
endif()
# Remote and local compute jobs (ADR-0508); headless, with its own CLI.
if(TARGET gamut_compute AND GAMUT_BUILD_TOOLS AND EXISTS ${PROJECT_SOURCE_DIR}/tools/compute/CMakeLists.txt)
    add_subdirectory(tools/compute)
endif()
# Out-of-process crash handler (ADR-2620): started by crash::Session on desktop platforms.
if(TARGET gamut_core AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT IOS AND EXISTS ${PROJECT_SOURCE_DIR}/apps/crash_handler/CMakeLists.txt)
    add_subdirectory(apps/crash_handler)
endif()
if(GAMUT_ALL_MODULES AND GAMUT_WITH_GRAPHICS)
    if(GAMUT_BUILD_TOOLS)
        add_subdirectory(editor)
        add_subdirectory(apps/player)
        add_subdirectory(tools/cli)
    endif()
    if(EMSCRIPTEN)
        add_subdirectory(apps/web)
    endif()
endif()
# The apps start gamut_crash_handler from their own folder (ADR-2620): build it with them.
foreach(_app gamut_player_app gamut_editor gamut_cli)
    if(TARGET ${_app} AND TARGET gamut_crash_handler)
        add_dependencies(${_app} gamut_crash_handler)
    endif()
endforeach()

if(GAMUT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
# Sparse checkouts (docs/MODULES.md) may leave out the benchmarks.
if(GAMUT_BUILD_BENCHMARKS AND GAMUT_ALL_MODULES AND EXISTS ${PROJECT_SOURCE_DIR}/benchmarks/CMakeLists.txt)
    add_subdirectory(benchmarks)
endif()
