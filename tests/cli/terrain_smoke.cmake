# SPDX-License-Identifier: Apache-2.0
# `gamut terrain` (ADR-1353): generated, flat and brushed terrains are written into a project,
# the same arguments give the same bytes, the project checks clean and bad inputs are refused.
# No GPU needed.
#   cmake -DGAMUT_CLI=<gamut> -DWORK=<dir> -P terrain_smoke.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run_ok)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "command failed (${rc}): ${ARGN}\n${out}\n${err}")
    endif()
    set(LAST_OUTPUT "${out}" PARENT_SCOPE)
endfunction()

function(run_fails expect)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(rc EQUAL 0)
        message(FATAL_ERROR "command should have failed: ${ARGN}\n${out}")
    endif()
    if(NOT "${out}${err}" MATCHES "${expect}")
        message(FATAL_ERROR "expected '${expect}' from ${ARGN}, got:\n${out}${err}")
    endif()
endfunction()

set(P "${WORK}/project")
run_ok("${GAMUT_CLI}" new "${P}" --template empty)

# Hills from noise, auto-painted: some rock on the slopes.
run_ok("${GAMUT_CLI}" terrain "${P}" --out assets/terrain/hills.vterrain --resolution 129 --seed 7 --ridge 0.4)
if(NOT LAST_OUTPUT MATCHES "assets/terrain/hills.vterrain: 129 x 129 samples from noise, 0 operations, heights [0-9.]+ .. [0-9.]+ m; layer 0 [0-9.]+%, layer 1")
    message(FATAL_ERROR "unexpected terrain output:\n${LAST_OUTPUT}")
endif()
run_ok("${GAMUT_CLI}" terrain "${P}" --out assets/terrain/hills2.vterrain --resolution 129 --seed 7 --ridge 0.4)
file(SHA256 "${P}/assets/terrain/hills.vterrain" a)
file(SHA256 "${P}/assets/terrain/hills2.vterrain" b)
if(NOT a STREQUAL b)
    message(FATAL_ERROR "the same arguments wrote different terrains")
endif()

# A flat start shaped by brush operations: a plateau, a stamped mountain, a painted path.
file(WRITE "${WORK}/ops.json" [=[
{ "ops": [
  { "mode": "flatten", "x": 0, "z": 0, "radius": 30, "height": 0.4, "amount": 3 },
  { "mode": "stamp", "shape": "mountain", "x": -60, "z": -60, "radius": 40, "stamp_height": 20 },
  { "mode": "auto_paint" },
  { "mode": "paint", "layer": 2, "x": 50, "z": 50, "radius": 12, "amount": 5 },
  { "mode": "clear", "x": 0, "z": 0, "radius": 10 }
] }
]=])
run_ok("${GAMUT_CLI}" terrain "${P}" --out assets/terrain/shaped.vterrain --flat 0.1 --resolution 65 --ops "${WORK}/ops.json" --json)
foreach(pattern "\"source\": \"flat\"" "\"ops\": 5" "\"max_height\": 2[0-9]" "\"layer\": 2")
    if(NOT LAST_OUTPUT MATCHES "${pattern}")
        message(FATAL_ERROR "shaped terrain JSON lacks ${pattern}:\n${LAST_OUTPUT}")
    endif()
endforeach()

run_ok("${GAMUT_CLI}" check "${P}")
if(NOT LAST_OUTPUT MATCHES " 0 problems")
    message(FATAL_ERROR "gamut check found problems:\n${LAST_OUTPUT}")
endif()

file(WRITE "${WORK}/bad.json" [=[ [ { "mode": "dig" } ] ]=])
file(WRITE "${WORK}/bad_stamp.json" [=[ [ { "mode": "stamp", "shape": "pyramid" } ] ]=])
run_fails("--out is required" "${GAMUT_CLI}" terrain "${P}")
run_fails("must be 2\\^n \\+ 1" "${GAMUT_CLI}" terrain "${P}" --out assets/terrain/x.vterrain --resolution 100)
run_fails("--size needs" "${GAMUT_CLI}" terrain "${P}" --out assets/terrain/x.vterrain --size 10,0,10)
run_fails("unknown mode 'dig'" "${GAMUT_CLI}" terrain "${P}" --out assets/terrain/x.vterrain --ops "${WORK}/bad.json")
run_fails("unknown stamp shape 'pyramid'" "${GAMUT_CLI}" terrain "${P}" --out assets/terrain/x.vterrain --ops "${WORK}/bad_stamp.json")
run_fails("must end in .vterrain" "${GAMUT_CLI}" terrain "${P}" --out assets/terrain/x.png)
if(EXISTS "${P}/assets/terrain/x.vterrain")
    message(FATAL_ERROR "a failed terrain command wrote a file")
endif()
message(STATUS "gamut terrain smoke test passed")
