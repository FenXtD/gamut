# Pre-tone-map HDR capture end to end (ADR-1646): `gamut run --capture-dir --capture-hdr` writes
# frame_NNNNN.hdr beside each PNG, and `gamut compare` scores those frames with HDR-FLIP.
#  1. Two fixed-frame runs at the same quality must write identical HDR frames.
#  2. Low vs ultra quality must differ under HDR-FLIP and the JSON report says it was HDR.
foreach(v GAMUT_CLI WORK)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "capture_hdr.cmake: -D${v}= is required")
    endif()
endforeach()
if(NOT "$ENV{GAMUT_REQUIRE_GPU}" STREQUAL "1" OR "$ENV{GAMUT_NO_GPU}" STREQUAL "1")
    message(STATUS "GAMUT_COMPARE_SKIPPED: needs GAMUT_REQUIRE_GPU=1")
    return()
endif()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
set(project "${WORK}/game")
execute_process(COMMAND "${GAMUT_CLI}" new "${project}" --template 3d RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gamut new failed (${rc}):\n${out}")
endif()

function(capture name quality)
    execute_process(COMMAND "${GAMUT_CLI}" run "${project}" --frames 20 --capture-dir "${WORK}/${name}" --capture-every 10
                            --capture-hdr --quality ${quality} --width 320 --height 180 ${ARGN}
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0 OR NOT out MATCHES "captured 2 HDR frames")
        message(FATAL_ERROR "gamut run ${name} failed (${rc}):\n${out}\n${err}")
    endif()
    foreach(f frame_00010.hdr frame_00020.hdr frame_00010.png frame_00020.png)
        if(NOT EXISTS "${WORK}/${name}/${f}")
            message(FATAL_ERROR "${name}: ${f} was not written")
        endif()
    endforeach()
endfunction()
capture(ultra_a ultra)
capture(ultra_b ultra)
# HDR frames are at the render size, so low (render scale 0.75) is pinned to full size.
capture(low low --render-scale 1)

execute_process(COMMAND "${GAMUT_CLI}" run "${project}" --capture-hdr --frames 2
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0 OR NOT err MATCHES "--capture-hdr needs --capture-dir")
    message(FATAL_ERROR "--capture-hdr without --capture-dir should fail (${rc}):\n${out}\n${err}")
endif()

# Single .hdr files compare as HDR; folders holding PNGs too need --hdr.
execute_process(COMMAND "${GAMUT_CLI}" compare "${WORK}/ultra_a/frame_00020.hdr" "${WORK}/ultra_b/frame_00020.hdr"
                        --max-flip 0 --json "${WORK}/same.json"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "two identical fixed-frame runs captured different HDR frames (${rc}):\n${out}\n${err}")
endif()
execute_process(COMMAND "${GAMUT_CLI}" compare "${WORK}/ultra_a" "${WORK}/ultra_b" --hdr --max-flip 0 --max-temporal 0
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "two identical fixed-frame runs captured different HDR frames (${rc}):\n${out}\n${err}")
endif()
file(READ "${WORK}/same.json" report)
string(JSON hdr GET "${report}" hdr)
if(NOT hdr)
    message(FATAL_ERROR "the HDR capture did not compare as HDR:\n${report}")
endif()

execute_process(COMMAND "${GAMUT_CLI}" compare "${WORK}/ultra_a" "${WORK}/low" --hdr --json "${WORK}/low.json"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
file(READ "${WORK}/low.json" report)
string(JSON flip GET "${report}" flip_mean)
string(JSON frames LENGTH "${report}" frames)
string(JSON hdr GET "${report}" hdr)
if(NOT hdr OR NOT frames EQUAL 2 OR NOT flip GREATER 0)
    message(FATAL_ERROR "low vs ultra HDR frames should differ under HDR-FLIP (${rc}):\n${out}\n${err}\n${report}")
endif()
message(STATUS "HDR capture: ultra vs low HDR-FLIP mean ${flip}")
