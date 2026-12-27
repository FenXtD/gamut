# SPDX-License-Identifier: Apache-2.0
# Remote and local compute jobs (ADR-0508). Headless: no graphics dependency.
gamut_add_module(compute
    SOURCES src/job.cpp src/store.cpp src/scheduler.cpp src/local.cpp src/kaggle.cpp src/image_qa.cpp src/curl.cpp src/cli.cpp
    DEPS GAMUT::Core
    PRIVATE_DEPS gamut_monocypher)

# The Python worker is embedded as bytes (MSVC limits string literals to 64 KB).
set(_worker ${PROJECT_SOURCE_DIR}/tools/compute/worker/gamut_worker.py)
set(_embed ${CMAKE_CURRENT_BINARY_DIR}/generated/gamut_worker_embed.hpp)
# Also written at configure time: the clang-tidy CI job analyses a configured tree without
# building it, so every header the sources include must exist after configure.
if(NOT EXISTS ${_embed})
    execute_process(COMMAND ${CMAKE_COMMAND} -DINPUT=${_worker} -DOUTPUT=${_embed} -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_worker.cmake
        RESULT_VARIABLE _embed_result)
    if(NOT _embed_result EQUAL 0)
        message(FATAL_ERROR "Embedding the Gamut compute worker failed (${_embed_result})")
    endif()
endif()
add_custom_command(
    OUTPUT ${_embed}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_worker} -DOUTPUT=${_embed} -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_worker.cmake
    DEPENDS ${_worker} ${CMAKE_CURRENT_SOURCE_DIR}/embed_worker.cmake
    COMMENT "Embedding the Gamut compute worker")
add_custom_target(gamut_compute_worker_embed DEPENDS ${_embed})
add_dependencies(gamut_compute gamut_compute_worker_embed)
target_include_directories(gamut_compute PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_include_directories(gamut_compute SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
