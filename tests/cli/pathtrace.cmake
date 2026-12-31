# SPDX-License-Identifier: Apache-2.0
# `gamut pathtrace` end to end (ADR-2423): a 3D template rendered to .png and .hdr from its
# camera and from --camera, and bad arguments refused; --gpu runs when a GPU device exists.
#   cmake -DGAMUT_CLI=<gamut> -DWORK=<dir> -P pathtrace.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run_ok)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "command failed (${rc}): ${ARGN}\n${out}\n${err}")
    endif()
    set(LAST_OUTPUT "${out}" PARENT_SCOPE)
    set(LAST_ERROR "${err}" PARENT_SCOPE)
endfunction()

function(run_fails pattern)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_VARIABLE err)
    if(rc EQUAL 0 OR NOT err MATCHES "${pattern}")
        message(FATAL_ERROR "expected failure matching '${pattern}' (${rc}): ${ARGN}\n${err}")
    endif()
endfunction()

set(dir "${WORK}/scene")
run_ok("${GAMUT_CLI}" new "${dir}" --template 3d --name "Traced" --no-bake)
set(fast --width 48 --height 27 --samples 2 --bounces 1 --threads 2)

run_ok("${GAMUT_CLI}" pathtrace "${dir}" ${fast} --out "${WORK}/view.png")
if(NOT LAST_OUTPUT MATCHES "traced [1-9][0-9]* meshes" OR NOT EXISTS "${WORK}/view.png")
    message(FATAL_ERROR "pathtrace did not render: ${LAST_OUTPUT}")
endif()
if(LAST_ERROR MATCHES "no perspective camera")
    message(FATAL_ERROR "the 3D template's camera was not used: ${LAST_ERROR}")
endif()
file(READ "${WORK}/view.png" png LIMIT 8 HEX)
if(NOT png STREQUAL "89504e470d0a1a0a")
    message(FATAL_ERROR "view.png is not a PNG: ${png}")
endif()

run_ok("${GAMUT_CLI}" pathtrace "${dir}" ${fast} --camera 6,4,6 --target 0,0.5,0 --fov 50 --out "${WORK}/orbit.hdr")
file(READ "${WORK}/orbit.hdr" hdr LIMIT 10)
if(NOT hdr MATCHES "^#\\?RADIANCE")
    message(FATAL_ERROR "orbit.hdr is not a Radiance file: ${hdr}")
endif()

run_ok("${GAMUT_CLI}" pathtrace "${dir}" ${fast} --denoise --out "${WORK}/denoised.png")
if(NOT LAST_OUTPUT MATCHES "denoised" OR NOT EXISTS "${WORK}/denoised.png")
    message(FATAL_ERROR "pathtrace --denoise did not denoise: ${LAST_OUTPUT}")
endif()

run_fails("--out must end" "${GAMUT_CLI}" pathtrace "${dir}" ${fast} --out "${WORK}/view.jpg")
run_fails("--camera must be" "${GAMUT_CLI}" pathtrace "${dir}" ${fast} --camera 1,2 --out "${WORK}/x.png")
run_fails("--tonemap must be" "${GAMUT_CLI}" pathtrace "${dir}" ${fast} --tonemap filmic --out "${WORK}/x.png")
run_fails("must be numbers" "${GAMUT_CLI}" pathtrace "${dir}" --samples lots --out "${WORK}/x.png")
run_fails("." "${GAMUT_CLI}" pathtrace "${dir}" ${fast} --scene scenes/missing.vscene --out "${WORK}/x.png")

# --gpu (ADR-2425): the compute tracer when a device exists; skipped without one unless
# GAMUT_REQUIRE_GPU=1, and with GAMUT_NO_GPU=1 (sanitizer lanes: the Mesa driver is not
# instrumented and LeakSanitizer reports its allocations).
if("$ENV{GAMUT_NO_GPU}" STREQUAL "1")
    message(STATUS "pathtrace --gpu skipped: GAMUT_NO_GPU=1")
    return()
endif()
execute_process(COMMAND "${GAMUT_CLI}" pathtrace "${dir}" ${fast} --gpu --out "${WORK}/gpu.hdr"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0)
    if(NOT out MATCHES "on the GPU" OR NOT EXISTS "${WORK}/gpu.hdr")
        message(FATAL_ERROR "--gpu did not trace on the GPU: ${out}")
    endif()
elseif(err MATCHES "--gpu:" AND NOT "$ENV{GAMUT_REQUIRE_GPU}" STREQUAL "1")
    message(STATUS "pathtrace --gpu skipped: ${err}")
else()
    message(FATAL_ERROR "pathtrace --gpu failed (${rc}): ${out}\n${err}")
endif()
