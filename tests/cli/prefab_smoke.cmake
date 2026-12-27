# SPDX-License-Identifier: Apache-2.0
# `gamut prefab` (ADR-1347): a Gamut Anatomy body dropped into an empty project becomes a prefab
# with its bones, an Idle Animator and natural eyes and expressions; bad inputs are refused.
# No GPU needed.
#   cmake -DGAMUT_CLI=<gamut> -DWORK=<dir> -P prefab_smoke.cmake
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
run_ok("${GAMUT_CLI}" body --preset slender --name Guide --out "${P}/assets/models/guide.glb")
run_ok("${GAMUT_CLI}" prefab "${P}" assets/models/guide.glb --out assets/prefabs/guide.vprefab --character)
if(NOT LAST_OUTPUT MATCHES "assets/prefabs/guide.vprefab: 7[0-9] entities from models/guide.glb")
    message(FATAL_ERROR "unexpected prefab output:\n${LAST_OUTPUT}")
endif()
file(READ "${P}/assets/prefabs/guide.vprefab" prefab)
foreach(pattern "\"format\": \"gamut.prefab\"" "\"name\": \"guide\"" "\"clip\": \"Idle\"" "\"Eyes\": {" "\"Expression\": {"
        "\"name\": \"Hand.R\"" "\"name\": \"Socket.Hand.R\"" "\"SkinnedMesh\": {")
    if(NOT prefab MATCHES "${pattern}")
        message(FATAL_ERROR "guide.vprefab lacks ${pattern}")
    endif()
endforeach()

# A named root and another clip, without the character set-up.
run_ok("${GAMUT_CLI}" prefab "${P}" models/guide.glb --out assets/prefabs/walker.vprefab --name Walker --clip Walk)
file(READ "${P}/assets/prefabs/walker.vprefab" walker)
if(NOT walker MATCHES "\"name\": \"Walker\"" OR NOT walker MATCHES "\"clip\": \"Walk\"" OR walker MATCHES "\"Eyes\": {")
    message(FATAL_ERROR "walker.vprefab is not a plain Walk prefab")
endif()

# The project still checks clean with both prefabs in it.
run_ok("${GAMUT_CLI}" check "${P}")
if(NOT LAST_OUTPUT MATCHES " 0 problems")
    message(FATAL_ERROR "gamut check found problems:\n${LAST_OUTPUT}")
endif()

run_fails("--out is required" "${GAMUT_CLI}" prefab "${P}" models/guide.glb)
run_fails("is not an asset of the project" "${GAMUT_CLI}" prefab "${P}" models/missing.glb --out assets/prefabs/x.vprefab)
run_fails("has no clip 'Dance'" "${GAMUT_CLI}" prefab "${P}" models/guide.glb --out assets/prefabs/x.vprefab --clip Dance)
if(EXISTS "${P}/assets/prefabs/x.vprefab")
    message(FATAL_ERROR "a failed prefab command wrote a file")
endif()
message(STATUS "gamut prefab smoke test passed")
