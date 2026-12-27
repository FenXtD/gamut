# SPDX-License-Identifier: Apache-2.0
add_executable(gamut_render_showcase render_showcase/main.cpp)
target_link_libraries(gamut_render_showcase PRIVATE GAMUT::Render GAMUT::Platform)
gamut_configure_target(gamut_render_showcase)

# Sample games are plain projects (open them with gamut_editor or run them with `gamut run`).
# Each one is validated headless: `gamut check`, then a scripted play-through.
if(GAMUT_BUILD_TESTS)
    # Dungeon Crawler: the autoplay scene's hero clears all three generated floors by itself.
    add_test(NAME gamut_sample_dungeon_crawler
        COMMAND ${CMAKE_COMMAND}
            -DGAMUT=$<TARGET_FILE:gamut_cli>
            -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/dungeon_crawler
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/sample_dungeon_crawler
            -DSCENE=scenes/autoplay.vscene
            -DFRAMES=36000
            -DSEED=1
            "-DEXPECT=Dungeon cleared!;Floor 3 / 3;The Keeper briefed you on 3 / 3 floors;Keeper lines heard: 5;O: colours .deuteranopia.   T: text 125%"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_sample_test.cmake)
    set_tests_properties(gamut_sample_dungeon_crawler PROPERTIES LABELS samples TIMEOUT 300)

    # Robot Arena: the autoplay scene's fighter clears all five waves of navmesh-driven robots; the
    # Gamut Anatomy announcer ends the run happy, and the player keeps its hand IK rig.
    add_test(NAME gamut_sample_arena
        COMMAND ${CMAKE_COMMAND}
            -DGAMUT=$<TARGET_FILE:gamut_cli>
            -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/arena
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/sample_arena
            -DSCENE=scenes/autoplay.vscene
            -DFRAMES=12000
            -DSEED=1
            "-DEXPECT=Arena cleared!;Wave 5 / 5    Robots 0;IK Target Hand.R;\"Announcer\",[^}]*\"Animator\": {[^}]*},[^}]*\"emotion\": \"happy\""
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_sample_test.cmake)
    set_tests_properties(gamut_sample_arena PROPERTIES LABELS samples TIMEOUT 300)
    # The arena's own project tests (tests/*.test.luau, ADR-1348): robots, hand rigs, the
    # announcer, movement and quick save/load, through `gamut test`.
    add_test(NAME gamut_sample_arena_tests
        COMMAND gamut_cli test ${CMAKE_CURRENT_SOURCE_DIR}/arena --junit ${CMAKE_CURRENT_BINARY_DIR}/sample_arena_tests.xml)
    set_tests_properties(gamut_sample_arena_tests PROPERTIES LABELS samples TIMEOUT 300
        PASS_REGULAR_EXPRESSION "9 passed, 0 failed, 0 skipped, 0 errors")

    # Ridge Run: the autoplay hiker climbs the generated highlands and lights all five beacons
    # (terrain heightfield collision, `terrain.height` placement, particles, ADR-1354).
    add_test(NAME gamut_sample_ridge_run
        COMMAND ${CMAKE_COMMAND}
            -DGAMUT=$<TARGET_FILE:gamut_cli>
            -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/ridge_run
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/sample_ridge_run
            -DSCENE=scenes/autoplay.vscene
            -DFRAMES=7200
            -DSEED=1
            "-DEXPECT=All beacons lit in;Beacons 5 / 5"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_sample_test.cmake)
    set_tests_properties(gamut_sample_ridge_run PROPERTIES LABELS samples TIMEOUT 300)
    # Ridge Run as a co-op session over real UDP on loopback (ADR-1359): a dedicated server and
    # two autopilot clients, one over a lossy, delayed link; both clients' final scenes must show
    # the five beacons the server lit.
    add_test(NAME gamut_sample_ridge_run_multiplayer
        COMMAND ${CMAKE_COMMAND}
            -DGAMUT=$<TARGET_FILE:gamut_cli>
            -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/ridge_run
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/sample_ridge_run_multiplayer
            -DSCENE=scenes/autoplay.vscene
            -DSERVER_FRAMES=2700
            -DCLIENT_FRAMES=2400
            "-DEXPECT=All beacons lit in;Beacons 5 / 5"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_multiplayer_sample_test.cmake)
    set_tests_properties(gamut_sample_ridge_run_multiplayer PROPERTIES LABELS samples TIMEOUT 300 RUN_SERIAL TRUE)
    add_test(NAME gamut_sample_ridge_run_tests
        COMMAND gamut_cli test ${CMAKE_CURRENT_SOURCE_DIR}/ridge_run --junit ${CMAKE_CURRENT_BINARY_DIR}/sample_ridge_run_tests.xml)
    set_tests_properties(gamut_sample_ridge_run_tests PROPERTIES LABELS samples TIMEOUT 300
        PASS_REGULAR_EXPRESSION "4 passed, 0 failed, 0 skipped, 0 errors")

    # Ruin Runner: the autoplay scene's hero runs and jumps through all three platformer levels.
    add_test(NAME gamut_sample_platformer
        COMMAND ${CMAKE_COMMAND}
            -DGAMUT=$<TARGET_FILE:gamut_cli>
            -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/platformer
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/sample_platformer
            -DSCENE=scenes/autoplay.vscene
            -DFRAMES=6000
            -DSEED=1
            "-DEXPECT=Ruins cleared!;Level 3 / 3    Coins [0-9]+    Lives 9[0-9]"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_sample_test.cmake)
    set_tests_properties(gamut_sample_platformer PROPERTIES LABELS samples TIMEOUT 300)

endif()
