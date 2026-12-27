# SPDX-License-Identifier: Apache-2.0
# Plays a sample game as a multiplayer session over real UDP on loopback:
#   1. copies the project to WORK,
#   2. `gamut serve` hosts SCENE for SERVER_FRAMES and must see two clients,
#   3. two headless clients (`gamut simulate --connect`, one over an emulated lossy, delayed
#      link) play CLIENT_FRAMES and save their final scenes,
#   4. each client's saved scene must match every regular expression in EXPECT (a ;-list), so
#      the game state the server decided reached both players.
# Usage: cmake -DGAMUT=<cli> -DSOURCE=<project> -DWORK=<dir> -DSCENE=.. [-DSERVER_FRAMES=..]
#              [-DCLIENT_FRAMES=..] [-DEXPECT=..] -P run_multiplayer_sample_test.cmake
foreach(v GAMUT SOURCE WORK SCENE)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "${v} is required")
    endif()
endforeach()
if(NOT DEFINED SERVER_FRAMES)
    set(SERVER_FRAMES 2700)
endif()
if(NOT DEFINED CLIENT_FRAMES)
    set(CLIENT_FRAMES 2400)
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
file(COPY "${SOURCE}/" DESTINATION "${WORK}/project" PATTERN ".gamut" EXCLUDE)
set(project "${WORK}/project")

string(RANDOM LENGTH 3 ALPHABET 0123456789 port_suffix)
math(EXPR port "28100 + ${port_suffix}")
execute_process(
    COMMAND "${GAMUT}" serve "${project}" --scene "${SCENE}" --port ${port} --frames ${SERVER_FRAMES} --expect-clients 2
    COMMAND "${GAMUT}" simulate "${project}" --scene "${SCENE}" --connect 127.0.0.1:${port} --name ann
            --frames ${CLIENT_FRAMES} --expect-players 2 --save "${WORK}/ann.vscene"
    COMMAND "${GAMUT}" simulate "${project}" --scene "${SCENE}" --connect 127.0.0.1:${port} --name ben
            --frames ${CLIENT_FRAMES} --expect-players 2 --conditions latency=40,jitter=10,loss=0.05
            --save "${WORK}/ben.vscene"
    RESULTS_VARIABLE rcs OUTPUT_VARIABLE out ERROR_VARIABLE err)
message(STATUS "${out}${err}")
if(NOT rcs STREQUAL "0;0;0")
    message(FATAL_ERROR "multiplayer session failed (exit codes ${rcs})")
endif()
if(err MATCHES "script error")
    message(FATAL_ERROR "script errors during the session")
endif()

foreach(client ann ben)
    file(READ "${WORK}/${client}.vscene" saved)
    foreach(pattern IN LISTS EXPECT)
        if(NOT saved MATCHES "${pattern}")
            message(FATAL_ERROR "${client}'s final scene does not match '${pattern}'")
        endif()
    endforeach()
endforeach()
message(STATUS "both clients match: ${EXPECT}")
