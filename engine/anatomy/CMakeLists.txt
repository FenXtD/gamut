# SPDX-License-Identifier: Apache-2.0
# Gamut Anatomy: Gamut's own parametric human generator (ADR-0600). The template mesh
# (data/template.bin, baked by tools/anatomy/bake_template.py) is embedded at build time.
if(MSVC)
    set(_gamut_anatomy_embed hex)
else()
    set(_gamut_anatomy_embed incbin)
endif()
set(_gamut_anatomy_template ${CMAKE_CURRENT_SOURCE_DIR}/data/template.bin)
set(_gamut_anatomy_embedded ${CMAKE_CURRENT_BINARY_DIR}/generated/anatomy_template.cpp)
add_custom_command(OUTPUT ${_gamut_anatomy_embedded}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_anatomy_template} -DOUTPUT=${_gamut_anatomy_embedded}
            -DSYMBOL=kAnatomyTemplate -DNAMESPACE=gamut::anatomy::embedded -DMODE=${_gamut_anatomy_embed}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_anatomy_template} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding the anatomy template"
    VERBATIM)
set_source_files_properties(${_gamut_anatomy_embedded} PROPERTIES OBJECT_DEPENDS ${_gamut_anatomy_template})

# MIMIC Human (ADR-0610): the MHR-derived base model (data/mimic_lod1.bin, baked by
# tools/anatomy/bake_mimic.py; MHR is Apache-2.0, see third_party/mhr).
set(_gamut_mimic_asset ${CMAKE_CURRENT_SOURCE_DIR}/data/mimic_lod1.bin)
set(_gamut_mimic_embedded ${CMAKE_CURRENT_BINARY_DIR}/generated/anatomy_mimic_lod1.cpp)
add_custom_command(OUTPUT ${_gamut_mimic_embedded}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_mimic_asset} -DOUTPUT=${_gamut_mimic_embedded}
            -DSYMBOL=kMimicLod1 -DNAMESPACE=gamut::anatomy::embedded -DMODE=${_gamut_anatomy_embed}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_mimic_asset} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding the MIMIC Human base model"
    VERBATIM)
set_source_files_properties(${_gamut_mimic_embedded} PROPERTIES OBJECT_DEPENDS ${_gamut_mimic_asset})

# MIMIC pose correctives (ADR-0621): MHR's corrective network and blendshapes carried to the
# starter skeleton (data/mimic_correctives.bin, baked by tools/anatomy/bake_mimic_correctives.py).
set(_gamut_corr_asset ${CMAKE_CURRENT_SOURCE_DIR}/data/mimic_correctives.bin)
set(_gamut_corr_embedded ${CMAKE_CURRENT_BINARY_DIR}/generated/anatomy_mimic_correctives.cpp)
add_custom_command(OUTPUT ${_gamut_corr_embedded}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_corr_asset} -DOUTPUT=${_gamut_corr_embedded}
            -DSYMBOL=kMimicCorrectives -DNAMESPACE=gamut::anatomy::embedded -DMODE=${_gamut_anatomy_embed}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_corr_asset} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding the MIMIC pose correctives"
    VERBATIM)
set_source_files_properties(${_gamut_corr_embedded} PROPERTIES OBJECT_DEPENDS ${_gamut_corr_asset})

# GNM Head (ADR-1138): Google's GNM v4.0 OpenXR head (Apache-2.0, see third_party/gnm), baked by
# tools/anatomy/bake_gnm_head.py into data/gnm_head.bin.
set(_gamut_gnm_asset ${CMAKE_CURRENT_SOURCE_DIR}/data/gnm_head.bin)
set(_gamut_gnm_embedded ${CMAKE_CURRENT_BINARY_DIR}/generated/anatomy_gnm_head.cpp)
add_custom_command(OUTPUT ${_gamut_gnm_embedded}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_gnm_asset} -DOUTPUT=${_gamut_gnm_embedded}
            -DSYMBOL=kGnmHead -DNAMESPACE=gamut::anatomy::embedded -DMODE=${_gamut_anatomy_embed}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_gnm_asset} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding the GNM Head model"
    VERBATIM)
set_source_files_properties(${_gamut_gnm_embedded} PROPERTIES OBJECT_DEPENDS ${_gamut_gnm_asset})

# GNM's learned PCA -> OpenXR expression mapper (ADR-2633): google/gnm-expression-mapper-v4
# (Apache-2.0, see third_party/gnm), baked by tools/anatomy/bake_gnm_expression_mapper.py.
set(_gamut_gnmx_asset ${CMAKE_CURRENT_SOURCE_DIR}/data/gnm_expression_mapper.bin)
set(_gamut_gnmx_embedded ${CMAKE_CURRENT_BINARY_DIR}/generated/anatomy_gnm_expression_mapper.cpp)
add_custom_command(OUTPUT ${_gamut_gnmx_embedded}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_gnmx_asset} -DOUTPUT=${_gamut_gnmx_embedded}
            -DSYMBOL=kGnmExpressionMapper -DNAMESPACE=gamut::anatomy::embedded -DMODE=${_gamut_anatomy_embed}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_gnmx_asset} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding the GNM expression mapper"
    VERBATIM)
set_source_files_properties(${_gamut_gnmx_embedded} PROPERTIES OBJECT_DEPENDS ${_gamut_gnmx_asset})

# ufbx (FBX/OBJ loader, ADR-0173) is third-party C code: built without Gamut warning flags.
# Used here for FBX motion capture (ADR-1140); engine/assets defines and links the same target.
if(NOT TARGET gamut_ufbx)
    add_library(gamut_ufbx STATIC ${PROJECT_SOURCE_DIR}/third_party/ufbx/ufbx.c)
    target_include_directories(gamut_ufbx SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/ufbx)
    set_target_properties(gamut_ufbx PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

gamut_add_module(anatomy
    SOURCES src/anatomy.cpp src/face.cpp src/glb.cpp src/measure.cpp src/pose.cpp src/mimic.cpp src/mimic_mouth.cpp src/mimic_solve.cpp src/mimic_creator.cpp src/mimic_heritage.cpp src/mimic_design_tools.cpp src/mimic_skin.cpp src/mimic_lashes.cpp src/mimic_adnexa.cpp src/mimic_brows.cpp src/mimic_lod.cpp src/mimic_correctives.cpp src/mimic_hair.cpp src/mimic_beard.cpp src/mimic_appearance.cpp src/mimic_photo_fit.cpp src/mimic_conform.cpp src/mimic_texture_transfer.cpp src/mimic_accessories.cpp src/mimic_wrinkles.cpp src/mimic_creases.cpp src/mimic_face_joints.cpp
    src/mimic_muscles.cpp src/mimic_age.cpp
    src/mimic_toes.cpp src/mimic_nails.cpp src/mimic_body_detail.cpp src/mimic_genitals.cpp src/subdivide.cpp src/capture.cpp src/capture_fbx.cpp src/capture_contacts.cpp src/capture_root.cpp src/live_face.cpp
        src/tissue.cpp src/tissue_character.cpp src/tissue_jiggle.cpp src/mimic_wardrobe.cpp src/mimic_drape.cpp src/gnm_head.cpp src/gnm_capture.cpp src/gnm_expression_mapper.cpp src/mimic_gnm.cpp src/mimic_nose.cpp
            ${_gamut_anatomy_embedded} ${_gamut_mimic_embedded} ${_gamut_corr_embedded} ${_gamut_gnm_embedded} ${_gamut_gnmx_embedded}
    DEPS GAMUT::Core
    PRIVATE_DEPS gamut_ufbx gamut_enet)
target_include_directories(gamut_anatomy PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
