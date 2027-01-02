# SPDX-License-Identifier: Apache-2.0
# `gamut tilemap import` (ADR-2694): a Tiled map with an external tileset, copied into a new 2D
# project, becomes a .vtileset and a tilemap prefab. No GPU needed.
#   cmake -DGAMUT_CLI=<gamut> -DDATA=<tests/data/tiled> -DWORK=<dir> -P tiled_smoke.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run_ok)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "command failed (${rc}): ${ARGN}\n${out}\n${err}")
    endif()
    set(LAST_OUTPUT "${out}" PARENT_SCOPE)
endfunction()

set(proj "${WORK}/Tiles")
run_ok("${GAMUT_CLI}" new "${proj}" --template 2d --name "Tiles")
file(COPY "${DATA}/cave.tmj" "${DATA}/dungeon.tsj" "${DATA}/dungeon.png" DESTINATION "${proj}/assets/levels")

run_ok("${GAMUT_CLI}" tilemap import "${proj}/assets/levels/cave.tmj" --project "${proj}")
if(NOT LAST_OUTPUT MATCHES "imported 1 layers \\(5 tiles\\) and 1 tile sets into levels/cave.vprefab")
    message(FATAL_ERROR "unexpected import output:\n${LAST_OUTPUT}")
endif()
if(NOT LAST_OUTPUT MATCHES "warning: object layer \"Spawns\" was skipped")
    message(FATAL_ERROR "the skipped object layer was not reported:\n${LAST_OUTPUT}")
endif()
foreach(f levels/cave.vprefab levels/dungeon.vtileset)
    if(NOT EXISTS "${proj}/assets/${f}")
        message(FATAL_ERROR "import did not write assets/${f}")
    endif()
endforeach()
file(READ "${proj}/assets/levels/dungeon.vtileset" tileset)
if(NOT tileset MATCHES "\"columns\": 4" OR NOT tileset MATCHES "\"solid\"")
    message(FATAL_ERROR "unexpected tile set:\n${tileset}")
endif()
file(READ "${proj}/assets/levels/cave.vprefab" prefab)
if(NOT prefab MATCHES "\"Tilemap\"" OR NOT prefab MATCHES "\"Ground\"")
    message(FATAL_ERROR "the prefab lacks the Ground tilemap:\n${prefab}")
endif()

# Re-importing (project-relative path, JSON summary) rewrites the same files.
run_ok("${GAMUT_CLI}" tilemap import levels/cave.tmj --project "${proj}" --json)
if(NOT LAST_OUTPUT MATCHES "\"prefab\": \"levels/cave.vprefab\"" OR NOT LAST_OUTPUT MATCHES "\"cells\": 5")
    message(FATAL_ERROR "unexpected JSON summary:\n${LAST_OUTPUT}")
endif()

# Errors are reported, not crashes.
execute_process(COMMAND "${GAMUT_CLI}" tilemap import levels/cave.tmj RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
if(rc EQUAL 0)
    message(FATAL_ERROR "importing without --project succeeded")
endif()
execute_process(COMMAND "${GAMUT_CLI}" tilemap import "${DATA}/cave.tmj" --project "${proj}" RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
if(rc EQUAL 0)
    message(FATAL_ERROR "importing a map outside the project succeeded")
endif()
message(STATUS "gamut tilemap import OK")
