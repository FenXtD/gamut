# SPDX-License-Identifier: Apache-2.0
find_package(Git QUIET)
set(GAMUT_GIT_REVISION "unknown")
if(GIT_FOUND)
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short=12 HEAD
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} OUTPUT_VARIABLE rev OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE rev_result ERROR_QUIET)
    if(rev_result EQUAL 0)
        set(GAMUT_GIT_REVISION ${rev})
    endif()
endif()
if(CMAKE_CONFIGURATION_TYPES)
    set(GAMUT_BUILD_TYPE_NAME "multi-config")
else()
    set(GAMUT_BUILD_TYPE_NAME "${CMAKE_BUILD_TYPE}")
endif()
configure_file(src/build_info.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/build_info.cpp @ONLY)

find_package(Threads REQUIRED)
gamut_add_module(core
    SOURCES
        src/cli.cpp
        src/cvar.cpp
        src/crash.cpp
        src/diagnostics.cpp
        src/engine_clock.cpp
        src/fs.cpp
        src/hash.cpp
        src/jobs.cpp
        src/json.cpp
        src/log.cpp
        src/migration.cpp
        src/math.cpp
        src/ocean.cpp
        src/os_random.cpp
        src/pack.cpp
        src/compress.cpp
        src/zip.cpp
        src/memory.cpp
        src/alloc_sites.cpp
        src/memory_snapshot.cpp
        src/process_memory.cpp
        src/process.cpp
        src/profiler.cpp
        src/regex.cpp
        src/text_search.cpp
        src/unicode_case.cpp
        src/unicode_category.cpp
        src/unicode_script.cpp
        src/text_diff.cpp
        ${CMAKE_CURRENT_BINARY_DIR}/build_info.cpp
    DEPS Threads::Threads ${CMAKE_DL_LIBS}
    PRIVATE_DEPS gamut_zstd gamut_monocypher)
if(WIN32)
    target_link_libraries(gamut_core PRIVATE bcrypt psapi) # BCryptGenRandom (os_random.cpp), GetProcessMemoryInfo
endif()

# Opt-in global operator new/delete tracking, linked only into executables that want it.
add_library(gamut_alloc_tracking OBJECT src/alloc_tracking.cpp)
target_link_libraries(gamut_alloc_tracking PRIVATE gamut_core)
gamut_configure_target(gamut_alloc_tracking)
