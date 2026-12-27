# SPDX-License-Identifier: Apache-2.0
# Starter characters (docs/CHARACTERS.md): the committed GLBs are embedded at build time so
# templates can write them into new projects (ADR-0069).
set(_gamut_characters ${CMAKE_CURRENT_SOURCE_DIR}/data/characters)
set(_gamut_character_sources)
# .incbin keeps multi-megabyte GLBs fast to compile; MSVC falls back to a byte-array literal.
if(MSVC)
    set(_gamut_embed_mode hex)
else()
    set(_gamut_embed_mode incbin)
endif()
foreach(_v mannequin_m)
    string(SUBSTRING ${_v} 0 1 _first)
    string(TOUPPER ${_first} _first)
    string(SUBSTRING ${_v} 1 -1 _rest)
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/character_${_v}_glb.cpp)
    add_custom_command(OUTPUT ${_out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_characters}/gamut_${_v}.glb -DOUTPUT=${_out}
                -DSYMBOL=k${_first}${_rest}Glb -DNAMESPACE=gamut::project::embedded -DMODE=${_gamut_embed_mode}
                -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        DEPENDS ${_gamut_characters}/gamut_${_v}.glb ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        COMMENT "Embedding gamut_${_v}.glb"
        VERBATIM)
    set_source_files_properties(${_out} PROPERTIES OBJECT_DEPENDS ${_gamut_characters}/gamut_${_v}.glb)
    list(APPEND _gamut_character_sources ${_out})
endforeach()

# Starter materials and sky (data/materials/LICENSE.md, ADR-0197): CC0 texture sets and an HDR sky
# the 3D templates write into new projects. Symbols are kStarter_<folder>_<file>.
set(_gamut_starter_data ${CMAKE_CURRENT_SOURCE_DIR}/data)
set(_gamut_starter_files
    materials/grass/color.jpg materials/grass/normal.jpg materials/grass/orm.jpg
    materials/rock/color.jpg materials/rock/normal.jpg materials/rock/orm.jpg
    materials/planks/color.jpg materials/planks/normal.jpg materials/planks/orm.jpg
    materials/metal/color.jpg materials/metal/normal.jpg materials/metal/orm.jpg
    materials/paving/color.jpg materials/paving/normal.jpg materials/paving/orm.jpg
    sky/partly_cloudy.hdr)
foreach(_f ${_gamut_starter_files})
    string(REGEX REPLACE "^(materials|sky)/" "" _sym ${_f})
    string(REGEX REPLACE "[/.]" "_" _sym ${_sym})
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/starter_${_sym}.cpp)
    add_custom_command(OUTPUT ${_out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_starter_data}/${_f} -DOUTPUT=${_out}
                -DSYMBOL=kStarter_${_sym} -DNAMESPACE=gamut::project::embedded -DMODE=${_gamut_embed_mode}
                -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        DEPENDS ${_gamut_starter_data}/${_f} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        COMMENT "Embedding ${_f}"
        VERBATIM)
    set_source_files_properties(${_out} PROPERTIES OBJECT_DEPENDS ${_gamut_starter_data}/${_f})
    list(APPEND _gamut_character_sources ${_out})
endforeach()

gamut_add_module(project
    SOURCES src/project.cpp src/templates.cpp src/sprite_art.cpp src/characters.cpp src/character_validate.cpp
            src/starter_materials.cpp src/vcs.cpp src/vcs_conflicts.cpp src/ci.cpp src/tests.cpp ${_gamut_character_sources}
    DEPS GAMUT::Assets GAMUT::Scene GAMUT::Gameplay GAMUT::Script GAMUT::Physics GAMUT::Audio GAMUT::Animation GAMUT::Particles GAMUT::Gameui GAMUT::Navigation GAMUT::Embody GAMUT::Traffic GAMUT::Procgen GAMUT::Ai GAMUT::Sequencer GAMUT::Net GAMUT::Tilemap GAMUT::Terrain GAMUT::World GAMUT::Groom)
