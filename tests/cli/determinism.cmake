# Fixed-step runs must repeat exactly: `gamut simulate` of a fresh 3D-template project (character
# controller, dynamic physics, navmesh following and a behaviour tree) three times from the same
# scene must print identical state.
# Regression test for scripts that were seeded from the clock (math.random) in fixed-frame runs.
foreach(v GAMUT_CLI SOURCE_DIR WORK)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "determinism.cmake: -D${v}= is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
# The 3D template: a CharacterController player shoving dynamic crates, a companion following it
# over the automatic navmesh and a behaviour-tree sentry. Holding W and Space keeps the player
# walking and jumping into the crates for the whole run.
set(project "${WORK}/determinism_3d")
execute_process(COMMAND "${GAMUT_CLI}" new "${project}" --template 3d --no-bake RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gamut new failed (${rc}):\n${out}")
endif()
set(previous "")
foreach(run 1 2 3)
    execute_process(COMMAND "${GAMUT_CLI}" simulate "${project}" --frames 240 --hold W,Space
                            --print "Player,Buddy,Sentry,Crate 1,Crate 2"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "gamut simulate run ${run} failed (${rc}):\n${out}\n${err}")
    endif()
    string(REGEX MATCHALL "(Player|Buddy|Sentry|Crate [12]): [^\n]*" state "${out}")
    if(NOT state OR state MATCHES "not found")
        message(FATAL_ERROR "gamut simulate printed no entity state:\n${out}")
    endif()
    if(run GREATER 1 AND NOT state STREQUAL previous)
        message(FATAL_ERROR "fixed-step simulation is not deterministic:\nrun 1: ${previous}\nrun ${run}: ${state}")
    endif()
    set(previous "${state}")
endforeach()
message(STATUS "deterministic over 3 runs: ${previous}")
