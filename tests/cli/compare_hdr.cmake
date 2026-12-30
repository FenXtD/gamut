# `gamut compare` on Radiance .hdr inputs runs HDR-FLIP (ADR-1644); no GPU needed.
#  1. An image against itself scores zero, within a zero tolerance.
#  2. A brighter sky (6 vs 12, both white once clamped to LDR) fails a tight limit with exit 4,
#     and the JSON report records the HDR exposure sweep.
#  3. Folders of .hdr frames compare as a sequence.
#  4. Mixing a PNG with an .hdr, and a reversed exposure range, are refused.
foreach(v GAMUT_CLI DATA WORK)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "compare_hdr.cmake: -D${v}= is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

execute_process(COMMAND "${GAMUT_CLI}" compare "${DATA}/sky_6.hdr" "${DATA}/sky_6.hdr" --max-flip 0 --max-tile-flip 0
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "HDR-FLIP over [0-9]+ exposures")
    message(FATAL_ERROR "an HDR image against itself should pass with zero FLIP (${rc}):\n${out}\n${err}")
endif()

execute_process(COMMAND "${GAMUT_CLI}" compare "${DATA}/sky_6.hdr" "${DATA}/sky_12.hdr" --json "${WORK}/sky.json"
                        --heatmap "${WORK}/sky_heat.png" --max-flip 0.0001
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 4 OR NOT err MATCHES "outside tolerance: mean FLIP")
    message(FATAL_ERROR "a brighter sky should exceed a 0.0001 mean FLIP limit with exit 4 (${rc}):\n${out}\n${err}")
endif()
if(NOT EXISTS "${WORK}/sky_heat.png")
    message(FATAL_ERROR "no heatmap written")
endif()
file(READ "${WORK}/sky.json" report)
string(JSON hdr GET "${report}" hdr)
string(JSON exposures GET "${report}" frames 0 exposures)
string(JSON flip GET "${report}" flip_mean)
if(NOT hdr OR exposures LESS 2 OR NOT flip GREATER 0)
    message(FATAL_ERROR "unexpected HDR compare report:\n${report}")
endif()

foreach(side ref test)
    file(MAKE_DIRECTORY "${WORK}/${side}")
    configure_file("${DATA}/sky_6.hdr" "${WORK}/${side}/frame_00000.hdr" COPYONLY)
endforeach()
configure_file("${DATA}/sky_6.hdr" "${WORK}/ref/frame_00001.hdr" COPYONLY)
configure_file("${DATA}/sky_12.hdr" "${WORK}/test/frame_00001.hdr" COPYONLY)
execute_process(COMMAND "${GAMUT_CLI}" compare "${WORK}/ref" "${WORK}/test" --threads 1
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "sequence: 2 frames" OR NOT out MATCHES "worst frame frame_00001.hdr")
    message(FATAL_ERROR "an HDR frame folder should compare as a two-frame sequence (${rc}):\n${out}\n${err}")
endif()

execute_process(COMMAND "${GAMUT_CLI}" compare "${DATA}/sky_6.hdr" "${WORK}/sky_heat.png"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0 OR NOT err MATCHES "both be .hdr")
    message(FATAL_ERROR "mixing .hdr and PNG inputs should be refused (${rc}):\n${out}\n${err}")
endif()
execute_process(COMMAND "${GAMUT_CLI}" compare "${DATA}/sky_6.hdr" "${DATA}/sky_12.hdr" --start-exposure 2 --stop-exposure -2
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0 OR NOT err MATCHES "start exposure")
    message(FATAL_ERROR "a reversed exposure range should be refused (${rc}):\n${out}\n${err}")
endif()
message(STATUS "HDR compare: brighter sky mean FLIP ${flip} over ${exposures} exposures")
