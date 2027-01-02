# SPDX-License-Identifier: Apache-2.0
# cgltf is third-party C code: built without Gamut warning flags.
add_library(gamut_cgltf STATIC src/cgltf_impl.c)
target_include_directories(gamut_cgltf PUBLIC ${PROJECT_SOURCE_DIR}/third_party/cgltf)
set_target_properties(gamut_cgltf PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ufbx (FBX/OBJ loader, ADR-0173) is third-party C code: built without Gamut warning flags.
# engine/anatomy defines the same target for FBX motion capture (ADR-1140) when it is selected.
if(NOT TARGET gamut_ufbx)
    add_library(gamut_ufbx STATIC ${PROJECT_SOURCE_DIR}/third_party/ufbx/ufbx.c)
    target_include_directories(gamut_ufbx SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/ufbx)
    set_target_properties(gamut_ufbx PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

gamut_add_module(assets
    SOURCES
        src/async_loader.cpp
        src/material_maps.cpp
        src/cooked.cpp
        src/model_file.cpp
        src/skeleton.cpp
        src/clip_import.cpp
        src/correctives.cpp
        src/pose_network.cpp
        src/wrinkles.cpp
        src/reference_rigs.cpp
        src/database.cpp
        src/import_presets.cpp
        src/importers.cpp
        src/instantiate.cpp
        src/tiled_import.cpp
        src/gltf_export.cpp
        src/fbx_import.cpp
        src/blend_import.cpp
        src/material.cpp
        src/texture_compression.cpp
        src/ies.cpp
        src/export_profile.cpp
        src/shipped_textures.cpp
        src/references.cpp
        src/size_audit.cpp
        src/import_queue.cpp
        src/import_cancel.cpp
        src/photo_mesh.cpp
        src/sprite_atlas.cpp
        src/photo_segment.cpp
        src/human_model.cpp
    DEPS GAMUT::Render GAMUT::Animation GAMUT::Physics GAMUT::Tilemap GAMUT::Terrain GAMUT::Human
    PRIVATE_DEPS gamut_cgltf gamut_ufbx gamut_bc7enc gamut_astcenc gamut_meshoptimizer gamut_draco)
# Development builds find the vendored MakeHuman CC0 data for .mhm imports in the source tree;
# release archives ship it as data/makehuman (ADR-0431).
target_compile_definitions(gamut_assets PRIVATE GAMUT_MAKEHUMAN_SOURCE_DIR="${PROJECT_SOURCE_DIR}/third_party/makehuman")
