# SPDX-License-Identifier: Apache-2.0
add_library(gamut_doctest_main STATIC doctest_main.cpp)
target_include_directories(gamut_doctest_main PUBLIC ${PROJECT_SOURCE_DIR}/third_party/doctest)
target_compile_features(gamut_doctest_main PUBLIC cxx_std_20)
if(GAMUT_SANITIZE MATCHES "thread" AND NOT MSVC)
    # doctest's crash handler calls sigaction from inside the signal handler, which deadlocks in
    # ThreadSanitizer's interceptor: a crashing test hung the TSan lane until its 120-minute job
    # timeout instead of failing (ADR-1473). TSan's own handler reports the crash and exits.
    target_compile_definitions(gamut_doctest_main PRIVATE DOCTEST_CONFIG_NO_POSIX_SIGNALS)
endif()

gamut_add_test(gamut_core_tests
    SOURCES
        core/cli_tests.cpp
        core/cvar_tests.cpp
        core/crash_tests.cpp
        core/engine_clock_tests.cpp
        core/fs_tests.cpp
        core/hash_tests.cpp
        core/jobs_tests.cpp
        core/json_tests.cpp
        core/log_tests.cpp
        core/lru_tests.cpp
        core/migration_tests.cpp
        core/math_tests.cpp
        core/ocean_tests.cpp
        core/memory_tests.cpp
        core/memory_snapshot_tests.cpp
        core/pack_tests.cpp
        core/process_tests.cpp
        core/profiler_tests.cpp
        core/regex_tests.cpp
        core/text_search_tests.cpp
        core/unicode_case_tests.cpp
        core/text_diff_tests.cpp
        core/zip_tests.cpp
    DEPS GAMUT::Core
    LABELS core)

if(GAMUT_WITH_GRAPHICS)
gamut_add_test(gamut_platform_tests
    SOURCES
        platform/input_state_tests.cpp
        platform/gpu_capture_tests.cpp
    DEPS GAMUT::Platform
    LABELS platform)
target_include_directories(gamut_platform_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/renderdoc)
endif()

gamut_add_test(gamut_ecs_tests
    SOURCES
        ecs/world_tests.cpp
    DEPS GAMUT::Ecs
    LABELS ecs)

gamut_add_test(gamut_scene_tests
    SOURCES
        scene/merge_tests.cpp
        scene/migration_tests.cpp
        scene/prefab_nested_tests.cpp
        scene/prefab_removed_tests.cpp scene/prefab_element_tests.cpp
        scene/prefab_tests.cpp
        scene/scene_tests.cpp
    DEPS GAMUT::Scene
    LABELS scene)

# The node-graph document model alone: formats, pin rules, damaged files, and the procedural
# graph evaluator (ADR-2501). No Luau, no GPU.
gamut_add_test(gamut_graph_tests
    SOURCES
        graph/graph_format_tests.cpp
        graph/procedural_graph_tests.cpp
        graph/particle_graph_tests.cpp
        graph/sound_graph_tests.cpp
    DEPS GAMUT::Graph
    LABELS graph)

gamut_add_test(gamut_script_tests
    SOURCES
        script/script_tests.cpp
        script/api_tests.cpp
        script/procedural_bridge_tests.cpp
        script/input_map_tests.cpp
        script/save_tests.cpp
        script/capture_tests.cpp
        script/gameplay_framework_tests.cpp
        script/water_tests.cpp
        script/debugger_tests.cpp
        script/scene_transition_tests.cpp
        script/graph_tests.cpp
        script/localization_tests.cpp
        script/cvar_script_tests.cpp
        script/behaviour_tests.cpp
        script/analysis_tests.cpp
        script/navigation_tests.cpp
        script/reference_tests.cpp
        script/data_table_script_tests.cpp
        script/curve_script_tests.cpp
        script/procgen_script_tests.cpp
    DEPS GAMUT::Script GAMUT::Animation GAMUT::Tilemap GAMUT::Embody GAMUT::Project
    LABELS script)
target_compile_definitions(gamut_script_tests PRIVATE GAMUT_SCRIPT_API_DIR="${PROJECT_SOURCE_DIR}/engine/script/api"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

if(GAMUT_WITH_GRAPHICS)
gamut_add_test(gamut_project_tests
    SOURCES
        project/project_tests.cpp
        project/vcs_tests.cpp
        project/ci_tests.cpp
        project/test_runner_tests.cpp
    DEPS GAMUT::Project GAMUT::Assets GAMUT::Script GAMUT::Gameplay
    LABELS project)

gamut_add_test(gamut_asset_tests
    SOURCES
        assets/asset_tests.cpp
        assets/import_preset_tests.cpp
        assets/reference_tests.cpp
        assets/size_audit_tests.cpp
        assets/import_queue_tests.cpp
        assets/async_loader_tests.cpp
        assets/animation_asset_tests.cpp
        assets/template_character_tests.cpp
        assets/hand_pose_tests.cpp
        assets/body_shape_tests.cpp
        assets/texture_compression_tests.cpp
        assets/ies_tests.cpp
        assets/mesh_lod_asset_tests.cpp
        assets/morph_asset_tests.cpp
        assets/model_triangles_tests.cpp
        assets/model_scene_objects_tests.cpp
        assets/fbx_import_tests.cpp
        assets/blend_import_tests.cpp
        assets/skeleton_tests.cpp
        assets/reference_rig_tests.cpp
        assets/corrective_tests.cpp
        assets/skeleton_lod_tests.cpp
        assets/character_expression_tests.cpp
        assets/photo_mesh_tests.cpp
        assets/library_animation_tests.cpp
        assets/library_prop_tests.cpp
        assets/human_model_tests.cpp
        assets/gltf_extension_tests.cpp
        assets/sprite_atlas_tests.cpp
        assets/webp_tests.cpp
        assets/ktx2_tests.cpp
        assets/gltf_alignment_tests.cpp
    DEPS GAMUT::Assets GAMUT::Project gamut_meshoptimizer gamut_draco_encoder gamut_webp_encoder
    LABELS assets)
include(FetchContent)
FetchContent_GetProperties(libwebp) # libwebp_SOURCE_DIR: its examples/test.webp conformance file
FetchContent_GetProperties(basisu) # basisu_SOURCE_DIR: its test_files KTX2 samples
FetchContent_GetProperties(draco) # draco_SOURCE_DIR: its testdata Draco glTF files (fuzz seeds)
target_compile_definitions(gamut_asset_tests PRIVATE GAMUT_FBX_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/fbx"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    GAMUT_MAKEHUMAN_DIR="${PROJECT_SOURCE_DIR}/third_party/makehuman"
    GAMUT_LIBWEBP_EXAMPLES_DIR="${libwebp_SOURCE_DIR}/examples"
    GAMUT_KTX2_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/ktx2"
    GAMUT_BASISU_TEST_FILES="${basisu_SOURCE_DIR}/test_files")

gamut_add_test(gamut_robustness_tests
    SOURCES
        robustness/parser_fuzz_tests.cpp
    DEPS GAMUT::Project GAMUT::Assets GAMUT::Net GAMUT::Terrain GAMUT::Sequencer GAMUT::Ai
         GAMUT::Tilemap GAMUT::Animation GAMUT::Gameplay GAMUT::Graph GAMUT::Render GAMUT::Audio
         GAMUT::World GAMUT::Traffic GAMUT::Groom GAMUT::Human GAMUT::Text
    LABELS robustness)
target_compile_definitions(gamut_robustness_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    GAMUT_MINIAUDIO_DATA_DIR="${GAMUT_MINIAUDIO_DIR}/data"
    GAMUT_LIBWEBP_EXAMPLES_DIR="${libwebp_SOURCE_DIR}/examples"
    GAMUT_DRACO_TESTDATA_DIR="${draco_SOURCE_DIR}/testdata")

gamut_add_test(gamut_render_tests
    SOURCES
        render/render_graph_tests.cpp
        render/image_mesh_tests.cpp
        render/path_tracer_tests.cpp
        render/quality_settings_tests.cpp
        render/artifact_metrics_tests.cpp
        render/shader_compiler_tests.cpp
        render/environment_map_tests.cpp
        render/atmosphere_tests.cpp
        render/light_clusters_tests.cpp
        render/mesh_lod_tests.cpp
        render/virtual_geometry_tests.cpp
        render/image_compare_tests.cpp
        render/render_path_tests.cpp
        render/lightmap_tests.cpp
        render/device_class_tests.cpp
        render/skinning_tests.cpp
        render/planar_reflection_tests.cpp
        render/white_balance_tests.cpp
        render/impostor_tests.cpp
        render/wind_field_tests.cpp
        render/particle_texture_tests.cpp
    DEPS GAMUT::Render GAMUT::Shadercompiler
    LABELS render)
target_compile_definitions(gamut_render_tests PRIVATE GAMUT_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/engine/render/shaders")

# Splits one doctest binary into SHARDS ctest entries (<name>_<i>of<n>) that run in parallel
# (ADR-1312). Each shard runs a contiguous range of the test cases that pass FILTER, in source
# order (--order-by=file with --first/--last), so every case runs exactly once; the last shard has
# no upper bound, so cases added after configuring still run. The count only sizes the ranges.
# Every shard gets its own temporary and user-data directories, so two shards never share a fixed
# temp path or Studio's per-user files.
function(gamut_add_sharded_test name exe filter shards)
    set(_count 0)
    foreach(_src ${ARGN})
        file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/${_src}" _cases REGEX "^[ \t]*TEST_CASE")
        list(LENGTH _cases _n)
        math(EXPR _count "${_count} + ${_n}")
    endforeach()
    if(shards LESS 2 OR _count LESS shards)
        set(shards 1)
    endif()
    math(EXPR _per "(${_count} + ${shards} - 1) / ${shards}")
    set(_names "")
    foreach(_i RANGE 1 ${shards})
        if(shards EQUAL 1)
            set(_test ${name})
            set(_range "")
        else()
            set(_test ${name}_${_i}of${shards})
            math(EXPR _first "(${_i} - 1) * ${_per} + 1")
            math(EXPR _last "${_i} * ${_per}")
            set(_range --order-by=file --first=${_first})
            if(_i LESS shards)
                list(APPEND _range --last=${_last})
            endif()
        endif()
        # The sandbox is inside the build tree, often inside the source checkout: the git ceiling
        # keeps projects created in it from being seen as part of the checkout's repository.
        set(_box "${CMAKE_BINARY_DIR}/test_sandbox/${_test}")
        file(MAKE_DIRECTORY "${_box}/tmp" "${_box}/config")
        add_test(NAME ${_test} COMMAND ${exe} "-sf=${filter}" ${_range})
        set_tests_properties(${_test} PROPERTIES ENVIRONMENT
            "TMPDIR=${_box}/tmp;TMP=${_box}/tmp;TEMP=${_box}/tmp;XDG_CONFIG_HOME=${_box}/config;APPDATA=${_box}/config;GIT_CEILING_DIRECTORIES=${_box}")
        list(APPEND _names ${_test})
    endforeach()
    get_target_property(_stub ${exe} EXCLUDE_FROM_ALL) # gamut_add_test's stand-in for a partial build
    if(_stub)
        set_tests_properties(${_names} PROPERTIES DISABLED TRUE)
    endif()
    set(${name}_SHARDS ${_names} PARENT_SCOPE)
endfunction()

set(GAMUT_GPU_TEST_SOURCES
        render/gpu_fixture.cpp
        render/gpu_render_tests.cpp
        render/gpu_path_tracer_tests.cpp
        render/gpu_gles_tests.cpp
        render/gpu_device_loss_tests.cpp
        render/gpu_timing_tests.cpp
        render/gpu_frame_debug_tests.cpp
        render/gpu_quality_tests.cpp
        render/gpu_instancing_tests.cpp
        render/gpu_instance_group_tests.cpp
        render/gpu_skinning_tests.cpp
        render/gpu_scene_tests.cpp
        render/gpu_ui_tests.cpp
        render/gpu_particle_tests.cpp
        render/gpu_lit_particle_tests.cpp
        render/gpu_mesh_particle_tests.cpp
        render/gpu_game_ui_tests.cpp
        render/gpu_hot_reload_tests.cpp
        render/gpu_async_loading_tests.cpp
        render/gpu_shipped_preview_tests.cpp
        render/gpu_material_tests.cpp
        render/gpu_sprite3d_tests.cpp
        render/gpu_surface_shader_tests.cpp
        render/gpu_material_graph_tests.cpp
        render/gpu_sprite_sheet_tests.cpp
        render/gpu_tilemap_tests.cpp
        render/gpu_terrain_tests.cpp
        render/gpu_terrain_material_tests.cpp
        render/gpu_transparency_tests.cpp
        render/gpu_vertex_color_tests.cpp
        render/gpu_procedural_mesh_tests.cpp
        render/gpu_morph_tests.cpp
        render/gpu_environment_tests.cpp
        render/gpu_reflection_probe_tests.cpp
        render/gpu_irradiance_tests.cpp
        render/gpu_lightmap_tests.cpp
        render/gpu_scene_lightmap_tests.cpp
        render/gpu_taa_tests.cpp
        render/gpu_reactive_tests.cpp
        render/gpu_taa_scale_tests.cpp
        render/gpu_light_tests.cpp
        render/gpu_texture_compression_tests.cpp
        render/gpu_lod_tests.cpp
        render/gpu_virtual_geometry_tests.cpp
        render/gpu_compact_hdr_tests.cpp
        render/gpu_hdr_readback_tests.cpp
        render/gpu_fp16_tests.cpp
        render/gpu_orm_tests.cpp
        render/gpu_texture_mip_tests.cpp
    render/gpu_alpha_coverage_tests.cpp
    render/gpu_msaa_tests.cpp
    render/gpu_overdraw_tests.cpp
    render/gpu_anisotropy_tests.cpp
    render/gpu_subsurface_tests.cpp
    render/gpu_clearcoat_tests.cpp
    render/gpu_sheen_tests.cpp
    render/gpu_anisotropy_tests.cpp
    render/gpu_subsurface_tests.cpp
    render/gpu_thin_geometry_tests.cpp
    render/gpu_strand_tests.cpp
    render/gpu_hair_lookdev_tests.cpp
        render/gpu_character_lod_tests.cpp
        render/gpu_occlusion_tests.cpp
        render/gpu_local_shadow_tests.cpp
        render/gpu_motion_tests.cpp
        render/gpu_vertex_motion_tests.cpp
        render/gpu_triplanar_object_tests.cpp
        render/gpu_decal_tests.cpp
        render/gpu_water_tests.cpp
        render/gpu_ssr_tests.cpp
        render/gpu_ssgi_tests.cpp
        render/gpu_debug_view_tests.cpp
        render/gpu_volumetric_fog_tests.cpp
        render/gpu_volumetric_cloud_tests.cpp
        render/gpu_weather_tests.cpp
        render/gpu_texture_3d_tests.cpp
        render/gpu_effect_fog_tests.cpp
        render/gpu_light2d_tests.cpp
        render/gpu_city_tests.cpp
        render/gpu_tree_tests.cpp
        render/gpu_rig_deformation_tests.cpp
        render/gpu_corrective_tests.cpp
        render/gpu_expression_tests.cpp
        render/gpu_eye_shading_tests.cpp
)
gamut_add_test(gamut_gpu_tests
    SOURCES ${GAMUT_GPU_TEST_SOURCES}
    DEPS GAMUT::Runtime GAMUT::Platform GAMUT::Ui GAMUT::Procgen GAMUT::Project
    NO_TEST)
# Three shards that run in parallel (ADR-1312); each starts its own device.
gamut_add_sharded_test(gamut_gpu_tests gamut_gpu_tests "*" 3 ${GAMUT_GPU_TEST_SOURCES})
set(GAMUT_GPU_CTEST_NAMES ${gamut_gpu_tests_SHARDS})
set_tests_properties(${GAMUT_GPU_CTEST_NAMES} PROPERTIES LABELS gpu)
target_compile_definitions(gamut_gpu_tests PRIVATE GAMUT_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test_output"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# Rendering-artifact suite (docs/RENDERING_ARTIFACTS.md): ghosting, shimmer, aliasing, disocclusion,
# reflection and history metrics against supersampled references, per quality preset and render
# scale. Its own small target so the Kaggle T4 and CI build it without the whole GPU suite.
gamut_add_test(gamut_artifact_gpu_tests
    SOURCES
        render/gpu_fixture.cpp
        render/artifact/artifact_harness.cpp
        render/gpu_artifact_tests.cpp
    DEPS GAMUT::Runtime GAMUT::Platform
    LABELS gpu)
target_compile_definitions(gamut_artifact_gpu_tests PRIVATE GAMUT_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test_output"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# MIMIC through the engine renderer (M10): small so review runs and the Kaggle T4 build it fast.
if(TARGET GAMUT::Anatomy)
gamut_add_test(gamut_mimic_gpu_tests
    SOURCES
        render/gpu_fixture.cpp
        render/gpu_mimic_render_tests.cpp
    DEPS GAMUT::Runtime GAMUT::Platform GAMUT::Anatomy GAMUT::Project
    LABELS gpu)
target_compile_definitions(gamut_mimic_gpu_tests PRIVATE GAMUT_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test_output"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()


if(TARGET GAMUT::EditorCore)
gamut_add_test(gamut_editor_tests
    SOURCES
        render/gpu_fixture.cpp
        editor/editor_tests.cpp
        editor/editor_b_tests.cpp
        editor/gizmo_tests.cpp
        editor/studio_ux_tests.cpp
        editor/studio_ux_b_tests.cpp
        editor/studio_ux_c_tests.cpp
        editor/collab_studio_tests.cpp
        editor/studio2_tests.cpp
        editor/studio3_tests.cpp
        editor/asset_store_tests.cpp
        editor/code_editor_tests.cpp
        editor/shortcut_tests.cpp
        editor/viewport_tests.cpp
    DEPS GAMUT::EditorCore GAMUT::Platform gamut_stb
    NO_TEST)
if(GAMUT_PCH) # the editor suites include editor.hpp in every file (see editor/CMakeLists.txt)
    target_precompile_headers(gamut_editor_tests PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:${PROJECT_SOURCE_DIR}/editor/include/gamut/editor/editor.hpp>")
endif()
target_include_directories(gamut_editor_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/renderdoc) # ADR-0979 fake API table
target_compile_definitions(gamut_editor_tests PRIVATE GAMUT_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test_output"
    GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(MSVC)
    # The Studio UX test translation unit exceeds MSVC's default section limit in RelWithDebInfo.
    # /MP2: without it MSBuild hands every source of this target to one CL.exe process, which
    # crashed (exit -1073741819) in Release while generating code for all of them (ADR-1475);
    # with it each file gets its own compiler process, two at a time.
    target_compile_options(gamut_editor_tests PRIVATE /bigobj)
    # ADR-1481: even one file per process, CL.exe 18 (MSBuild 18.13 on windows-latest) crashes
    # optimising studio_ux_b_tests.cpp and editor_tests.cpp in Release, on the retry too. The same
    # files compile at /Od in Debug, and no editor test measures speed, so the target is not optimised.
    # ADR-1493: /Od alone kept the configuration's /Ob2, so the backend still inlined and CL.exe
    # moved on to crashing on studio_ux_c_tests.cpp; /Ob0 makes code generation match Debug's.
    target_compile_options(gamut_editor_tests PRIVATE "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:/Od;/Ob0>")
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        target_compile_options(gamut_editor_tests PRIVATE /MP2)
    endif()
    # ADR-1495: with /Od /Ob0 CL.exe 19.52 (windows-latest) still crashed in Release on every run,
    # each time while compiling against this target's precompiled header (D8040, the same stack in
    # CL!InvokeCompilerPassW). The identical build without a precompiled header compiles, so on
    # MSVC this target compiles every file from its headers.
    set_target_properties(gamut_editor_tests PROPERTIES DISABLE_PRECOMPILE_HEADERS ON)
endif()
# One process per source-file group, so the two long groups run in parallel under ctest -j2 and each
# starts from a fresh device. Before the RHI bounded headless submits in flight (ADR-0249), one
# process running every editor case reached Linux's default vm.max_map_count on lavapipe and
# crashed inside the driver; the split also keeps a margin below that limit.
# The groups are split further into shards (ADR-1312): on lavapipe the two long groups took 34 and
# 26 minutes as single processes and set the length of the whole Linux test step.
gamut_add_sharded_test(gamut_editor_tests gamut_editor_tests "*editor_tests.cpp,*editor_b_tests.cpp" 4 editor/editor_tests.cpp
    editor/editor_b_tests.cpp)
gamut_add_sharded_test(gamut_studio_tests gamut_editor_tests
    "*studio_ux_tests.cpp,*studio_ux_b_tests.cpp,*studio_ux_c_tests.cpp,*studio2_tests.cpp,*studio3_tests.cpp" 3
    editor/studio_ux_tests.cpp editor/studio_ux_b_tests.cpp editor/studio_ux_c_tests.cpp editor/studio2_tests.cpp editor/studio3_tests.cpp)
gamut_add_sharded_test(gamut_editor_tools_tests gamut_editor_tests
    "*gizmo_tests.cpp,*asset_store_tests.cpp,*code_editor_tests.cpp,*shortcut_tests.cpp,*viewport_tests.cpp" 1)
set(GAMUT_EDITOR_CTEST_NAMES ${gamut_editor_tests_SHARDS} ${gamut_studio_tests_SHARDS} ${gamut_editor_tools_tests_SHARDS})
set_tests_properties(${GAMUT_EDITOR_CTEST_NAMES} PROPERTIES LABELS "editor;gpu")
endif()
endif()

if(GAMUT_WITH_GRAPHICS AND GAMUT_BUILD_TOOLS)
gamut_add_test(gamut_library_tests
    SOURCES
        library/library_tests.cpp
        library/install_tests.cpp
    DEPS GAMUT::Library gamut_stb
    LABELS library)
target_compile_definitions(gamut_library_tests PRIVATE GAMUT_LIBRARY_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/library")
endif()

if(GAMUT_WITH_GRAPHICS)
gamut_add_test(gamut_export_tests
    SOURCES
        export/bake_lighting_tests.cpp
        export/diagnostics_tests.cpp
        export/export_tests.cpp
        export/migrate_tests.cpp
        export/mobile_tests.cpp
        export/dev_console_tests.cpp
        export/validate_tests.cpp
        export/world_hlod_tests.cpp
    DEPS GAMUT::Player
    NO_TEST)
# Four shards (ADR-1484): in one process the suite ran 15 minutes under ASan, the sanitizer
# lane's longest test by twice the next one.
gamut_add_sharded_test(gamut_export_tests gamut_export_tests "*" 4 export/bake_lighting_tests.cpp
    export/diagnostics_tests.cpp export/export_tests.cpp export/migrate_tests.cpp export/mobile_tests.cpp
    export/dev_console_tests.cpp export/validate_tests.cpp export/world_hlod_tests.cpp)
set_tests_properties(${gamut_export_tests_SHARDS} PROPERTIES LABELS export)

# The CLI, player and editor targets exist only when tools are built.
if(GAMUT_BUILD_TOOLS)
add_test(NAME gamut_cli_smoke
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DGAMUT_PLAYER=$<TARGET_FILE:gamut_player_app>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_smoke
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/cli_smoke.cmake)
set_tests_properties(gamut_cli_smoke PROPERTIES LABELS "cli;gpu")

# `gamut bake-lighting` on a fresh 3D template (ADR-0125); runs it on every tier with a GPU.
add_test(NAME gamut_cli_bake_lighting
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_bake_lighting
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/bake_lighting.cmake)
set_tests_properties(gamut_cli_bake_lighting PROPERTIES LABELS "cli;gpu")

# `gamut pathtrace` renders a 3D template to .png and .hdr (ADR-2423). CPU only.
add_test(NAME gamut_cli_pathtrace
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_pathtrace
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/pathtrace.cmake)
set_tests_properties(gamut_cli_pathtrace PROPERTIES LABELS cli)

# Crash handlers end to end (real SIGSEGV / std::terminate in a child process) and
# `gamut diagnose` bundling the reports (ADR-0072). No GPU needed.
add_test(NAME gamut_cli_diagnostics
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_diagnostics
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/diagnostics_smoke.cmake)
set_tests_properties(gamut_cli_diagnostics PROPERTIES LABELS "cli")

# `gamut prefab` (ADR-1347): a Gamut Anatomy body becomes a prefab in a new project. No GPU needed.
add_test(NAME gamut_cli_prefab
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_prefab
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/prefab_smoke.cmake)
set_tests_properties(gamut_cli_prefab PROPERTIES LABELS "cli")

# `gamut terrain` (ADR-1353): generated, flat and brushed terrains in a new project. No GPU needed.
add_test(NAME gamut_cli_terrain
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_terrain
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/terrain_smoke.cmake)
set_tests_properties(gamut_cli_terrain PROPERTIES LABELS "cli")

# ProceduralGraph components in `gamut check` and `gamut test` (ADR-2697). No GPU needed.
add_test(NAME gamut_cli_pcg
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_pcg
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/pcg_smoke.cmake)
set_tests_properties(gamut_cli_pcg PROPERTIES LABELS "cli")

# `gamut groom-import` (ADR-1935) on the Alembic fixtures. No GPU needed.
add_test(NAME gamut_cli_groom_import
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data/groom
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_groom_import
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/groom_import_smoke.cmake)
set_tests_properties(gamut_cli_groom_import PROPERTIES LABELS "cli")

# `gamut groom-fit` (ADR-2309): a groom fitted between two checked-in head meshes. No GPU needed.
add_test(NAME gamut_cli_groom_fit
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data/groom
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_groom_fit
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/groom_fit_smoke.cmake)
set_tests_properties(gamut_cli_groom_fit PROPERTIES LABELS "cli")

# `gamut sprites pack|import` (ADR-0496) on checked-in fixtures. No GPU needed.
add_test(NAME gamut_cli_sprites
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data/sprites
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_sprites
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/sprites_smoke.cmake)
set_tests_properties(gamut_cli_sprites PROPERTIES LABELS "cli")

# `gamut tilemap import` (ADR-2694) on a checked-in Tiled map. No GPU needed.
add_test(NAME gamut_cli_tiled
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data/tiled
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_tiled
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/tiled_smoke.cmake)
set_tests_properties(gamut_cli_tiled PROPERTIES LABELS "cli")

# `gamut merge` and `gamut merge install` (ADR-0578), including a real `git merge` through the
# driver when git is installed. No GPU needed.
add_test(NAME gamut_cli_merge
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_merge
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/merge_smoke.cmake)
set_tests_properties(gamut_cli_merge PROPERTIES LABELS "cli")

# `gamut test` (ADR-0850): project tests on the 2D template. No GPU needed.
add_test(NAME gamut_cli_test
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_test
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/test_smoke.cmake)
set_tests_properties(gamut_cli_test PROPERTIES LABELS "cli")

# `gamut ci` (ADR-0604): the game-project CI workflow. No GPU needed.
add_test(NAME gamut_cli_ci
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_ci
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/ci_smoke.cmake)
set_tests_properties(gamut_cli_ci PROPERTIES LABELS "cli")

# `gamut skeleton` on the embedded Mannequin M (ADR-0206): bone list, layout hash and the LBS/DQS
# deformation check. No GPU needed.
add_test(NAME gamut_cli_skeleton COMMAND gamut_cli skeleton mannequin_m --deformation)
set_tests_properties(gamut_cli_skeleton PROPERTIES LABELS "cli"
    PASS_REGULAR_EXPRESSION "mannequin_m: [0-9]+ bones, 60 joints, 8 sockets.*Hand\\.R  \\[hand\\] joint 12.*collapsed triangles LBS [0-9]+, DQS [0-9]+")

# Baking a forearm twist corrective on Mannequin M (ADR-0220): LBS with the corrective collapses no
# triangles beyond what dual-quaternion skinning (its target) collapses at 150 degrees.
add_test(NAME gamut_cli_skeleton_corrective COMMAND gamut_cli skeleton mannequin_m --corrective LowerArm.R:y:150)
set_tests_properties(gamut_cli_skeleton_corrective PROPERTIES LABELS "cli"
    PASS_REGULAR_EXPRESSION "corrective Corrective\\.LowerArm\\.R\\.150 \\(3 shapes\\).*LBS [1-9][0-9]*, LBS\\+corrective [0-9]+, DQS [0-9]+ \\(corrective matches DQS\\)")

# `gamut body` (ADR-0600, ADR-0601): a Gamut Anatomy preset builds, passes the character checks
# (sockets, clips) and reports its tape measurements.
add_test(NAME gamut_cli_body COMMAND gamut_cli body --preset heroic --set waist=0.2 --out ${CMAKE_BINARY_DIR}/test_output/heroic.glb --measure -)
set_tests_properties(gamut_cli_body PROPERTIES LABELS "cli"
    PASS_REGULAR_EXPRESSION "measurement,cm.*waist,[0-9]+.*heroic\\.glb: 60 joints, [0-9]+ triangles, 48 clips, 1\\.900 m tall")
set_tests_properties(gamut_cli_body PROPERTIES FIXTURES_SETUP anatomy_body)
# The importer reads the 43 ARKit-named face shapes (ADR-0606) and generates LODs for the body.
add_test(NAME gamut_cli_body_face COMMAND gamut_cli character-check ${CMAKE_BINARY_DIR}/test_output/heroic.glb --json)
set_tests_properties(gamut_cli_body_face PROPERTIES LABELS "cli" FIXTURES_REQUIRED anatomy_body
    PASS_REGULAR_EXPRESSION "\"ok\": true.*\"lods\": [1-9].*\"morph_targets\": 43")
# MIMIC Human (ADR-0610): the scan-derived body through the same writer, importer and checks.
# The triangle count depends on the design (refined skin patches, eyes, hair), so only the
# joints, clips and height are pinned; mesh topology has its own tests in gamut_anatomy_tests.
add_test(NAME gamut_cli_body_mimic COMMAND gamut_cli body --model mimic --identity body00=1,head02=-1
    --proportion uparms=0.3,r_hands=0.1,l_index2_length=-0.2 --slider frame=0.4,waist=-3,calf=2,index_length=0.3
    --height 181 --expression smile --out ${CMAKE_BINARY_DIR}/test_output/mimic.glb)
set_tests_properties(gamut_cli_body_mimic PROPERTIES LABELS "cli" FIXTURES_SETUP mimic_body
    PASS_REGULAR_EXPRESSION "mimic\\.glb: 60 joints, [0-9]+ triangles, 48 clips, 1\\.810 m tall"
    FAIL_REGULAR_EXPRESSION "warning|\\[error\\]|\\[warning\\]")
# At least the 52 ARKit face shapes (ADR-0427); body correctives add more.
add_test(NAME gamut_cli_body_mimic_check COMMAND gamut_cli character-check ${CMAKE_BINARY_DIR}/test_output/mimic.glb --json)
set_tests_properties(gamut_cli_body_mimic_check PROPERTIES LABELS "cli" FIXTURES_REQUIRED mimic_body
    PASS_REGULAR_EXPRESSION "\"ok\": true.*\"morph_targets\": (5[2-9]|[6-9][0-9])[,\n]")
# Baked skin/eye textures (ADR-0613) embed as PNGs and survive the importer round trip.
add_test(NAME gamut_cli_body_mimic_textures COMMAND gamut_cli body --model mimic --textures 256
    --look tone=0.6,warmth=0.4,freckles=0.3,seed=3 --no-clips --out ${CMAKE_BINARY_DIR}/test_output/mimic_tex.glb)
set_tests_properties(gamut_cli_body_mimic_textures PROPERTIES LABELS "cli"
    PASS_REGULAR_EXPRESSION "mimic_tex\\.glb: 60 joints, [0-9]+ triangles"
    FAIL_REGULAR_EXPRESSION "warning|\\[error\\]|\\[warning\\]")
add_test(NAME gamut_cli_body_mimic_bad_textures COMMAND gamut_cli body --model mimic --textures 300 --out x.glb)
set_tests_properties(gamut_cli_body_mimic_bad_textures PROPERTIES LABELS "cli" WILL_FAIL TRUE)
add_test(NAME gamut_cli_body_textures_need_mimic COMMAND gamut_cli body --textures 256 --out x.glb)
set_tests_properties(gamut_cli_body_textures_need_mimic PROPERTIES LABELS "cli" WILL_FAIL TRUE)
add_test(NAME gamut_cli_body_mimic_bad_identity COMMAND gamut_cli body --model mimic --identity body99=1 --out x.glb)
set_tests_properties(gamut_cli_body_mimic_bad_identity PROPERTIES LABELS "cli" WILL_FAIL TRUE)
add_test(NAME gamut_cli_body_mimic_bad_proportion COMMAND gamut_cli body --model mimic --proportion uparms=3 --out x.glb)
set_tests_properties(gamut_cli_body_mimic_bad_proportion PROPERTIES LABELS "cli" WILL_FAIL TRUE)
# Presets, seeded Generate and .gbody designs (the file selects the MIMIC model by itself).
add_test(NAME gamut_cli_body_mimic_design COMMAND gamut_cli body --model mimic --seed 42 --slider waist=-2
    --save-design ${CMAKE_BINARY_DIR}/test_output/mimic_seed.gbody --measure -)
set_tests_properties(gamut_cli_body_mimic_design PROPERTIES LABELS "cli" FIXTURES_SETUP mimic_design
    PASS_REGULAR_EXPRESSION "measurement,cm.*waist," FAIL_REGULAR_EXPRESSION "warning")
add_test(NAME gamut_cli_body_mimic_design_load COMMAND gamut_cli body ${CMAKE_BINARY_DIR}/test_output/mimic_seed.gbody
    --preset athletic_female --out ${CMAKE_BINARY_DIR}/test_output/mimic_design.glb)
set_tests_properties(gamut_cli_body_mimic_design_load PROPERTIES LABELS "cli" FIXTURES_REQUIRED mimic_design
    PASS_REGULAR_EXPRESSION "mimic_design\\.glb: 60 joints, [0-9]+ triangles" FAIL_REGULAR_EXPRESSION "warning:")
# Design tools (ADR-0794): a child of two designs, a blend and an exaggerated, re-rolled design.
add_test(NAME gamut_cli_body_mimic_parents COMMAND gamut_cli body --model mimic --parents ${CMAKE_BINARY_DIR}/test_output/mimic_seed.gbody,${CMAKE_BINARY_DIR}/test_output/mimic_seed.gbody
    --seed 7 --sex 1 --measure -)
set_tests_properties(gamut_cli_body_mimic_parents PROPERTIES LABELS "cli" FIXTURES_REQUIRED mimic_design
    PASS_REGULAR_EXPRESSION "measurement,cm.*waist," FAIL_REGULAR_EXPRESSION "warning")
add_test(NAME gamut_cli_body_mimic_design_tools COMMAND gamut_cli body --model mimic --blend ${CMAKE_BINARY_DIR}/test_output/mimic_seed.gbody=1
    --mirror symmetric --exaggerate 1.4 --features face --reroll 3,0.5 --measure -)
set_tests_properties(gamut_cli_body_mimic_design_tools PROPERTIES LABELS "cli" FIXTURES_REQUIRED mimic_design
    PASS_REGULAR_EXPRESSION "measurement,cm.*waist," FAIL_REGULAR_EXPRESSION "warning")
add_test(NAME gamut_cli_body_mimic_bad_mirror COMMAND gamut_cli body --model mimic --mirror sideways --measure -)
set_tests_properties(gamut_cli_body_mimic_bad_mirror PROPERTIES LABELS "cli" WILL_FAIL TRUE)
add_test(NAME gamut_cli_body_mimic_bad_slider COMMAND gamut_cli body --model mimic --slider waist=40 --out x.glb)
set_tests_properties(gamut_cli_body_mimic_bad_slider PROPERTIES LABELS "cli" WILL_FAIL TRUE)
# A design file's look lines and pose (ADR-2415): clothing and hair are grown, the pose becomes a
# clip and, with --pose custom, the shown pose; --no-look keeps the bare body.
set(GAMUT_LOOK_GBODY ${CMAKE_CURRENT_SOURCE_DIR}/cli/data/look_pose.gbody)
add_test(NAME gamut_cli_body_mimic_file_look COMMAND gamut_cli body ${GAMUT_LOOK_GBODY} --no-clips --pose custom
    --out ${CMAKE_BINARY_DIR}/test_output/look_pose.glb)
set_tests_properties(gamut_cli_body_mimic_file_look PROPERTIES LABELS "cli" FAIL_REGULAR_EXPRESSION "warning:"
    PASS_REGULAR_EXPRESSION "look with 1 garments, hair crop.*pose as clip 'Pose_Custom', also the shown pose.*look_pose\\.glb: [0-9]+ joints")
add_test(NAME gamut_cli_body_mimic_no_look COMMAND gamut_cli body ${GAMUT_LOOK_GBODY} --no-look --no-clips
    --out ${CMAKE_BINARY_DIR}/test_output/look_plain.glb)
set_tests_properties(gamut_cli_body_mimic_no_look PROPERTIES LABELS "cli" FAIL_REGULAR_EXPRESSION "look with|pose as clip"
    PASS_REGULAR_EXPRESSION "look_plain\\.glb: [0-9]+ joints")
add_test(NAME gamut_cli_body_mimic_pose_custom_needs_lines COMMAND gamut_cli body --model mimic --pose custom
    --out ${CMAKE_BINARY_DIR}/test_output/bad_custom.glb)
set_tests_properties(gamut_cli_body_mimic_pose_custom_needs_lines PROPERTIES LABELS "cli" WILL_FAIL TRUE)
# `--expression` sets the mesh's default blend-shape weights; an unknown shape or a weight
# outside 0..1 is an error, not a silently neutral face.
add_test(NAME gamut_cli_body_expression COMMAND gamut_cli body --preset average_female --expression jawOpen=0.4,mouthSmileLeft=1 --no-clips --out ${CMAKE_BINARY_DIR}/test_output/smile.glb)
set_tests_properties(gamut_cli_body_expression PROPERTIES LABELS "cli" PASS_REGULAR_EXPRESSION "smile\\.glb: 60 joints")
add_test(NAME gamut_cli_body_expression_bad COMMAND gamut_cli body --expression jawOpen=2 --out ${CMAKE_BINARY_DIR}/test_output/bad.glb)
set_tests_properties(gamut_cli_body_expression_bad PROPERTIES LABELS "cli" WILL_FAIL TRUE)

add_test(NAME gamut_cli_skeleton_quadruped COMMAND gamut_cli skeleton quadruped --deformation)
set_tests_properties(gamut_cli_skeleton_quadruped PROPERTIES LABELS "cli"
    PASS_REGULAR_EXPRESSION "quadruped: [0-9]+ bones, 38 joints, 2 sockets.*Tail7  \\[tail\\].*collapsed triangles LBS [0-9]+, DQS [0-9]+")

# Script debugging over the Debug Adapter Protocol end to end (ADR-0099). No GPU needed.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME gamut_cli_debug_adapter
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cli/dap_smoke.py
            $<TARGET_FILE:gamut_cli> ${CMAKE_BINARY_DIR}/test_output/cli_debug_adapter)
    set_tests_properties(gamut_cli_debug_adapter PROPERTIES LABELS "cli" TIMEOUT 300)
endif()

# Native plugins end to end (ADR-0078): scaffold, build, check, load, Luau call, export.
add_test(NAME gamut_cli_plugins
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DC_COMPILER=${CMAKE_C_COMPILER}
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_plugins
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/plugins_smoke.cmake)
set_tests_properties(gamut_cli_plugins PROPERTIES LABELS "cli" TIMEOUT 300)

# Fixed-step determinism of a full template project (headless; no GPU needed).
add_test(NAME gamut_cli_determinism
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_determinism
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/determinism.cmake)
set_tests_properties(gamut_cli_determinism PROPERTIES LABELS "cli" TIMEOUT 300)

# Perceptual capture/compare harness and render determinism (ADR-0102; skipped without a GPU).
add_test(NAME gamut_cli_render_compare
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_render_compare
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/render_compare.cmake)
set_tests_properties(gamut_cli_render_compare PROPERTIES LABELS "cli;gpu" SKIP_REGULAR_EXPRESSION "GAMUT_COMPARE_SKIPPED"
    TIMEOUT 600)

# HDR-FLIP on Radiance .hdr inputs through `gamut compare` (ADR-1644; no GPU needed).
add_test(NAME gamut_cli_compare_hdr
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data/hdr_compare
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_compare_hdr
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/compare_hdr.cmake)
set_tests_properties(gamut_cli_compare_hdr PROPERTIES LABELS "cli" TIMEOUT 120)

# Pre-tone-map HDR capture from `gamut run` scored with HDR-FLIP (ADR-1646; skipped without a GPU).
add_test(NAME gamut_cli_capture_hdr
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/cli_capture_hdr
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/capture_hdr.cmake)
set_tests_properties(gamut_cli_capture_hdr PROPERTIES LABELS "cli;gpu" SKIP_REGULAR_EXPRESSION "GAMUT_COMPARE_SKIPPED"
    TIMEOUT 600)

# Perceptual reference scenes vs committed software-renderer goldens (ADR-0104; skipped without a GPU).
add_test(NAME gamut_reference_scenes
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DWORK=${CMAKE_BINARY_DIR}/test_output/reference_scenes
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/reference_scenes.cmake)
set_tests_properties(gamut_reference_scenes PROPERTIES LABELS "cli;gpu" SKIP_REGULAR_EXPRESSION "GAMUT_REFERENCE_SKIPPED"
    TIMEOUT 600)
# Device loss: the player recreates the device and keeps running (ADR-0157); with recovery off
# it and the editor exit cleanly with a clear message when GPU operations keep failing
# (injected with GAMUT_GPU_FAIL); the editor autosaves unsaved edits first.
add_test(NAME gamut_device_loss
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DGAMUT_PLAYER=$<TARGET_FILE:gamut_player_app>
        -DGAMUT_EDITOR=$<TARGET_FILE:gamut_editor>
        -DWORK=${CMAKE_BINARY_DIR}/test_output/device_loss
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/device_loss.cmake)
set_tests_properties(gamut_device_loss PROPERTIES LABELS "cli;gpu" SKIP_REGULAR_EXPRESSION "GAMUT_DEVICE_LOSS_SKIPPED"
    TIMEOUT 300)

# Performance regression gate: deterministic per-frame counters of every template
# against tests/perf/budgets.json (skipped without a GPU; see docs/PERFORMANCE_STRATEGY.md).
add_test(NAME gamut_perf_budgets
    COMMAND ${CMAKE_COMMAND}
        -DGAMUT_CLI=$<TARGET_FILE:gamut_cli>
        -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DBUDGETS=${CMAKE_CURRENT_SOURCE_DIR}/perf/budgets.json
        -DWORK=${CMAKE_BINARY_DIR}/test_output/perf_budgets
        -P ${CMAKE_CURRENT_SOURCE_DIR}/perf/perf_budgets.cmake)
# RUN_SERIAL: frame-time ceilings are measured on the CPU (lavapipe renders there), so the gate must
# not share the machine with other tests under ctest -j (ADR-0249).
set_tests_properties(gamut_perf_budgets PROPERTIES LABELS "perf;gpu" SKIP_REGULAR_EXPRESSION "GAMUT_PERF_SKIPPED"
    TIMEOUT 900 RUN_SERIAL TRUE)
endif() # GAMUT_BUILD_TOOLS
endif()

gamut_add_test(gamut_physics_tests
    SOURCES
        physics/physics_tests.cpp
        physics/character_joint_tests.cpp
        physics/character_joint_2d_tests.cpp
        physics/mesh_collider_tests.cpp
        physics/convex_decomposition_tests.cpp
        physics/polygon_chain_2d_tests.cpp
        physics/ragdoll_tests.cpp
        physics/destruction_tests.cpp
        physics/water_buoyancy_tests.cpp
        physics/vehicle_tests.cpp
        physics/cloth_tests.cpp
        physics/physics_budget_tests.cpp
    DEPS GAMUT::Physics GAMUT::Core
    LABELS physics)

gamut_add_test(gamut_tilemap_tests
    SOURCES
        tilemap/tilemap_tests.cpp
        tilemap/tiled_tests.cpp
        tilemap/tiled_project_tests.cpp
    DEPS GAMUT::Tilemap GAMUT::Assets GAMUT::Physics GAMUT::Core
    LABELS tilemap)
target_compile_definitions(gamut_tilemap_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

gamut_add_test(gamut_world_tests
    SOURCES
        world/world_tests.cpp
    DEPS GAMUT::World GAMUT::Core
    LABELS world)

gamut_add_test(gamut_compute_tests
    SOURCES
        compute/compute_tests.cpp
    DEPS GAMUT::Compute GAMUT::Core
    LABELS compute)
target_compile_definitions(gamut_compute_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

gamut_add_test(gamut_terrain_tests
    SOURCES
        terrain/terrain_tests.cpp
        terrain/heightmap_io_tests.cpp
        terrain/heightmap_formats_tests.cpp
    DEPS GAMUT::Terrain GAMUT::Physics GAMUT::Core
    LABELS terrain)
target_compile_definitions(gamut_terrain_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

gamut_add_test(gamut_audio_tests
    SOURCES
        audio/audio_tests.cpp audio/acoustics_tests.cpp audio/reverb_tests.cpp audio/convolver_tests.cpp audio/voice_fx_tests.cpp audio/binaural_tests.cpp audio/microphone_tests.cpp audio/mix_tests.cpp audio/sound_graph_audio_tests.cpp
    DEPS GAMUT::Audio GAMUT::Physics GAMUT::Graph GAMUT::Core
    LABELS audio)
target_compile_definitions(gamut_audio_tests PRIVATE GAMUT_MINIAUDIO_DATA_DIR="${GAMUT_MINIAUDIO_DIR}/data")

# The animation suite runs headless; only foot placement drives the physics ground probe through
# runtime, so it joins the suite in graphical builds (ADR-0320).
set(_gamut_anim_extra_sources)
set(_gamut_anim_extra_deps)
# The clip pipeline tests read the shipped GLBs with cgltf (the graphical build already has it).
if(NOT TARGET gamut_cgltf AND EXISTS ${PROJECT_SOURCE_DIR}/engine/assets/src/cgltf_impl.c)
    add_library(gamut_cgltf STATIC ${PROJECT_SOURCE_DIR}/engine/assets/src/cgltf_impl.c)
    target_include_directories(gamut_cgltf PUBLIC ${PROJECT_SOURCE_DIR}/third_party/cgltf)
endif()
if(GAMUT_WITH_GRAPHICS)
    set(_gamut_anim_extra_sources animation/foot_placement_tests.cpp)
    set(_gamut_anim_extra_deps GAMUT::Runtime GAMUT::Physics)
endif()
gamut_add_test(gamut_animation_tests
    SOURCES animation/animation_tests.cpp animation/sprite_animation_tests.cpp animation/sprite_atlas_tests.cpp animation/controller_tests.cpp animation/ik_tests.cpp animation/layer_tests.cpp animation/retarget_tests.cpp animation/morph_tests.cpp animation/crowd_tests.cpp
        animation/spring_tests.cpp animation/clip_pipeline_tests.cpp animation/event_tests.cpp animation/lipsync_tests.cpp animation/eyes_tests.cpp animation/expression_tests.cpp animation/performer_tests.cpp animation/face_performance_tests.cpp animation/motion_matching_tests.cpp animation/sync_marker_tests.cpp ${_gamut_anim_extra_sources}
    DEPS GAMUT::Animation GAMUT::Core gamut_cgltf ${_gamut_anim_extra_deps}
    LABELS animation)
target_compile_definitions(gamut_animation_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

gamut_add_test(gamut_anatomy_tests
    SOURCES anatomy/anatomy_tests.cpp anatomy/mimic_tests.cpp anatomy/capture_tests.cpp anatomy/expression_eval_tests.cpp anatomy/tissue_tests.cpp anatomy/tissue_character_tests.cpp anatomy/tissue_jiggle_tests.cpp anatomy/mimic_appearance_tests.cpp anatomy/mimic_photo_fit_tests.cpp anatomy/mimic_makeup_tests.cpp anatomy/mimic_accessories_tests.cpp anatomy/mimic_wrinkle_tests.cpp anatomy/mimic_crease_tests.cpp anatomy/mimic_muscle_tests.cpp anatomy/mimic_age_tests.cpp anatomy/mimic_child_tests.cpp anatomy/mimic_face_side_tests.cpp anatomy/mimic_flexion_tests.cpp anatomy/mimic_glutes_tests.cpp anatomy/mimic_lid_tests.cpp anatomy/mimic_wardrobe_tests.cpp anatomy/mimic_fibre_tests.cpp anatomy/mimic_hair_dye_tests.cpp anatomy/mimic_hair_tie_tests.cpp anatomy/mimic_genitals_tests.cpp anatomy/mimic_heritage_tests.cpp anatomy/mimic_design_tools_tests.cpp anatomy/subdivide_tests.cpp anatomy/pose_edit_tests.cpp anatomy/mimic_face_joint_tests.cpp anatomy/gnm_head_tests.cpp anatomy/gnm_full_tests.cpp anatomy/gnm_capture_tests.cpp anatomy/gnm_expression_mapper_tests.cpp anatomy/mimic_gnm_tests.cpp anatomy/live_face_tests.cpp anatomy/mimic_conform_tests.cpp anatomy/mimic_texture_transfer_tests.cpp anatomy/mimic_studio_edit_tests.cpp
    DEPS GAMUT::Anatomy
    NO_TEST)
target_compile_definitions(gamut_anatomy_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
# The expression evaluator's per-frame budgets include a run on two job workers, which only means
# something when no other suite competes for the cores; like gamut_perf_budgets it runs alone
# (RUN_SERIAL) and the rest of the suite runs in parallel as usual. The generate() budget joins it
# (ADR-1480): beside other suites it missed 50 ms by half a millisecond on a CI runner.
set(_anatomy_timing "MIMIC: the expression evaluator*,MIMIC: generation and expressions fit the interactive budget")
# GAMUT_TEST_SKIP_SLOW_CASES (ADR-1331): CI's Debug jobs skip the anatomy and groom cases listed in
# tests/sanitizer_slow_cases.txt, as the sanitizer jobs already did; the Release jobs and the
# release build still run every case. They took 46 minutes of the Windows Debug test step.
option(GAMUT_TEST_SKIP_SLOW_CASES "Skip the slow anatomy and groom cases in tests/sanitizer_slow_cases.txt" OFF)
set(_gamut_slow_cases "")
if(GAMUT_TEST_SKIP_SLOW_CASES)
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_slow_cases.txt" _slow_lines REGEX "^[^#]")
    list(JOIN _slow_lines "," _gamut_slow_cases)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_slow_cases.txt")
endif()
if(_gamut_slow_cases)
    set(_anatomy_exclude "${_anatomy_timing},${_gamut_slow_cases}")
    set(_groom_args "-tce=${_gamut_slow_cases}")
else()
    set(_anatomy_exclude "${_anatomy_timing}")
    set(_groom_args "")
endif()
add_test(NAME gamut_anatomy_tests COMMAND gamut_anatomy_tests "-tce=${_anatomy_exclude}")
add_test(NAME gamut_anatomy_timing_tests COMMAND gamut_anatomy_tests "-tc=${_anatomy_timing}")
set_tests_properties(gamut_anatomy_tests gamut_anatomy_timing_tests PROPERTIES LABELS anatomy)
set_tests_properties(gamut_anatomy_timing_tests PROPERTIES RUN_SERIAL TRUE)
get_target_property(_anatomy_stub gamut_anatomy_tests EXCLUDE_FROM_ALL)
if(_anatomy_stub)
    set_tests_properties(gamut_anatomy_tests gamut_anatomy_timing_tests PROPERTIES DISABLED TRUE)
endif()
# MIMIC face rig contract (M4, ADR-0730): the engine's face layers drive a generated body.
gamut_add_test(gamut_mimic_face_rig_tests
    SOURCES anatomy/mimic_face_rig_tests.cpp anatomy/mimic_expression_clean_tests.cpp
    DEPS GAMUT::Anatomy GAMUT::Animation
    LABELS anatomy)
# MIMIC export round trip (M8) through the engine's own glTF importer.
if(TARGET GAMUT::Assets)
    gamut_add_test(gamut_mimic_export_tests
        SOURCES anatomy/mimic_export_tests.cpp
        DEPS GAMUT::Anatomy GAMUT::Assets
        LABELS anatomy)
endif()
# MSFT_lod levels at glTF import (ADR-1369); Assets only, so module-limited builds run it.
if(TARGET GAMUT::Assets)
    gamut_add_test(gamut_gltf_lod_tests
        SOURCES assets/gltf_msft_lod_tests.cpp
        DEPS GAMUT::Assets
        LABELS assets)
endif()

gamut_add_test(gamut_human_tests
    SOURCES human/human_tests.cpp human/rig_tests.cpp
    DEPS GAMUT::Human
    LABELS human)
target_compile_definitions(gamut_human_tests PRIVATE GAMUT_MAKEHUMAN_DIR="${PROJECT_SOURCE_DIR}/third_party/makehuman")

gamut_add_test(gamut_groom_tests
    SOURCES groom/groom_tests.cpp groom/groom_sim_tests.cpp groom/groom_binding_tests.cpp groom/groom_component_tests.cpp groom/groom_field_tests.cpp groom/groom_fibre_bsdf_tests.cpp groom/groom_edit_tests.cpp groom/groom_behaviour_tests.cpp groom/groom_curves_tests.cpp groom/groom_flyaway_tests.cpp groom/groom_structure_tests.cpp groom/groom_mimic_structure_tests.cpp groom/groom_mimic_tests.cpp groom/groom_mimic_review_tests.cpp groom/groom_mimic_body_tests.cpp groom/groom_rod_tests.cpp groom/groom_card_tests.cpp groom/groom_rig_tests.cpp groom/groom_alembic_tests.cpp groom/groom_authored_tests.cpp groom/groom_fit_tests.cpp groom/groom_raster_tests.cpp groom/groom_lookdev_tests.cpp groom/groom_hairstyle_tests.cpp
    DEPS GAMUT::Groom GAMUT::Anatomy GAMUT::Scene GAMUT::Core
    NO_TEST)
target_compile_definitions(gamut_groom_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}") # Alembic fixtures (ADR-1935)
add_test(NAME gamut_groom_tests COMMAND gamut_groom_tests ${_groom_args})
set_tests_properties(gamut_groom_tests PROPERTIES LABELS groom)
get_target_property(_groom_stub gamut_groom_tests EXCLUDE_FROM_ALL)
if(_groom_stub)
    set_tests_properties(gamut_groom_tests PROPERTIES DISABLED TRUE)
endif()

gamut_add_test(gamut_gameui_tests
    SOURCES gameui/gameui_tests.cpp gameui/localization_exchange_tests.cpp gameui/localization_formats_tests.cpp gameui/accessibility_tests.cpp gameui/style_tests.cpp
    DEPS GAMUT::Gameui GAMUT::Core
    LABELS gameui)

# OpenXR (ADR-2421): eye-camera math always; with GAMUT_SDL_PREVIEW=ON and monado-service
# installed, a live session on Monado's simulated headset (the test starts and stops the service).
gamut_add_test(gamut_xr_tests
    SOURCES xr/xr_tests.cpp
    DEPS GAMUT::Xr GAMUT::Platform GAMUT::Core
    LABELS xr)

gamut_add_test(gamut_text_tests
    SOURCES text/text_tests.cpp
    DEPS GAMUT::Text GAMUT::Core
    LABELS text)
target_compile_definitions(gamut_text_tests PRIVATE GAMUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# The physics particle collider (ADR-0306) lives in runtime: graphical builds only.
set(_gamut_particles_extra_sources)
set(_gamut_particles_extra_deps)
if(GAMUT_WITH_GRAPHICS)
    set(_gamut_particles_extra_sources particles/particle_physics_tests.cpp)
    set(_gamut_particles_extra_deps GAMUT::Runtime GAMUT::Physics)
endif()
gamut_add_test(gamut_particles_tests
    SOURCES particles/particles_tests.cpp particles/particle_graph_emitter_tests.cpp ${_gamut_particles_extra_sources}
    DEPS GAMUT::Particles GAMUT::Core ${_gamut_particles_extra_deps}
    LABELS particles)

gamut_add_test(gamut_navigation_tests
    SOURCES navigation/navigation_tests.cpp navigation/grid2d_tests.cpp
    DEPS GAMUT::Navigation GAMUT::Physics GAMUT::Core
    LABELS navigation)

# Embodiment controller (EXPERIMENTAL, ADR-1311): balance, stepping, falls, fatigue, injury.
gamut_add_test(gamut_embody_tests
    SOURCES embody/embody_tests.cpp
    DEPS GAMUT::Embody GAMUT::Physics GAMUT::Core
    LABELS embody)

gamut_add_test(gamut_ai_tests
    SOURCES ai/ai_tests.cpp
    DEPS GAMUT::Ai GAMUT::Animation GAMUT::Navigation GAMUT::Physics GAMUT::Core
    LABELS ai)

gamut_add_test(gamut_net_tests
    SOURCES net/net_tests.cpp net/noise_vector_tests.cpp
    DEPS GAMUT::Net GAMUT::Script GAMUT::Physics GAMUT::World gamut_noise_c
    LABELS net)

# Real-socket network soak (ADR-2617): its own main, run through tools/net/soak.py, which puts
# tools/net/udp_proxy.py in front of it. CI runs a 45-second variant; the 30-minute run is manual.
if(TARGET gamut_net AND TARGET gamut_script AND TARGET gamut_physics)
    add_executable(gamut_net_soak net/net_soak.cpp)
    target_link_libraries(gamut_net_soak PRIVATE GAMUT::Net GAMUT::Script GAMUT::Physics GAMUT::Gameplay)
    gamut_configure_target(gamut_net_soak)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    # Real time at 60 Hz: Linux only (Windows sleeps in 15 ms steps) and not under sanitizers,
    # whose slowdown would be measured as network error.
    if(Python3_Interpreter_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT GAMUT_SANITIZE)
        add_test(NAME gamut_net_soak_short
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/net/soak.py --soak $<TARGET_FILE:gamut_net_soak>
                         --minutes 0.75 --interval 15)
        set_tests_properties(gamut_net_soak_short PROPERTIES LABELS "net;soak" TIMEOUT 180 RUN_SERIAL TRUE)
    endif()
endif()

# Studio collaboration sessions (ADR-2607); the protocol header is internal to the module.
gamut_add_test(gamut_collab_tests
    SOURCES collab/collab_tests.cpp collab/session_tests.cpp
    DEPS GAMUT::Collab GAMUT::Net GAMUT::Scene
    LABELS collab net)
if(TARGET gamut_collab)
    target_include_directories(gamut_collab_tests PRIVATE ${PROJECT_SOURCE_DIR}/engine/collab/src)
endif()

gamut_add_test(gamut_sequencer_tests
    SOURCES sequencer/sequencer_tests.cpp
    DEPS GAMUT::Sequencer GAMUT::Animation GAMUT::Audio GAMUT::Core
    LABELS sequencer)

# Release tooling (tools/release/release.py, tools/crash/symbolize.py): version/changelog checks,
# packaging with split debug symbols (Linux only part), build-id-checked symbol lookup.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    # Sparse checkouts (tools/components/get_gamut.py) may leave out the tools and docs.
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/release_tests.py AND EXISTS ${PROJECT_SOURCE_DIR}/tools/release)
        add_test(NAME gamut_release_tools COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/release_tests.py)
        set_tests_properties(gamut_release_tools PROPERTIES LABELS "tools")
    endif()
    # clang-tidy result cache keys (ADR-2676).
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/clang_tidy_cache_tests.py AND EXISTS ${PROJECT_SOURCE_DIR}/tools/lint/run_clang_tidy.py)
        add_test(NAME gamut_clang_tidy_cache COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/clang_tidy_cache_tests.py)
        set_tests_properties(gamut_clang_tidy_cache PROPERTIES LABELS "tools")
    endif()
    # Documentation drift: module map, ADR numbering, ADR citations in CHANGELOG.md.
    if(EXISTS ${PROJECT_SOURCE_DIR}/tools/lint/check_docs.py AND EXISTS ${PROJECT_SOURCE_DIR}/docs)
        add_test(NAME gamut_docs_lint COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/lint/check_docs.py ${PROJECT_SOURCE_DIR})
        set_tests_properties(gamut_docs_lint PROPERTIES LABELS "tools")
    endif()
    # Locals hiding a namespace-scope name: MSVC C4459 breaks the Windows build, GCC never warns.
    if(EXISTS ${PROJECT_SOURCE_DIR}/tools/lint/check_msvc_shadow.py AND EXISTS ${PROJECT_SOURCE_DIR}/.git)
        add_test(NAME gamut_msvc_shadow_lint COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/lint/check_msvc_shadow.py
                 --root ${PROJECT_SOURCE_DIR})
        set_tests_properties(gamut_msvc_shadow_lint PROPERTIES LABELS "tools")
    endif()
    # Wall-clock budgets asserted in Debug or sanitizer builds (ADR-2677).
    if(EXISTS ${PROJECT_SOURCE_DIR}/tools/lint/check_timing_asserts.py)
        add_test(NAME gamut_timing_asserts_lint COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/lint/check_timing_asserts.py
                 --root ${PROJECT_SOURCE_DIR})
        add_test(NAME gamut_timing_asserts_lint_tests COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/timing_asserts_lint_tests.py)
        set_tests_properties(gamut_timing_asserts_lint gamut_timing_asserts_lint_tests PROPERTIES LABELS "tools")
    endif()
    # Module manifest (docs/MODULES.md) matches the gamut_add_module dependencies.
    add_test(NAME gamut_module_manifest COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/components/manifest.py check)
    set_tests_properties(gamut_module_manifest PROPERTIES LABELS "tools")
endif()

# Native plugin SDK (ADR-0078): one C source built as several plugin libraries.
if(TARGET GAMUT::PluginSdk)
foreach(mode IN ITEMS OK FAIL_INIT NEWER_API NO_ENTRY PARALLEL)
    string(TOLOWER ${mode} mode_lower)
    add_library(gamut_test_plugin_${mode_lower} MODULE plugin/test_plugin.c)
    target_link_libraries(gamut_test_plugin_${mode_lower} PRIVATE GAMUT::PluginSdk)
    target_compile_definitions(gamut_test_plugin_${mode_lower} PRIVATE TEST_PLUGIN_MODE=MODE_${mode})
    set_target_properties(gamut_test_plugin_${mode_lower} PROPERTIES C_VISIBILITY_PRESET hidden PREFIX "")
endforeach()
endif()
gamut_add_test(gamut_plugin_tests
    SOURCES
        plugin/plugin_tests.cpp
        plugin/abi_layout_tests.cpp
    DEPS GAMUT::Plugin
    LABELS plugin)
if(TARGET GAMUT::PluginSdk)
foreach(mode IN ITEMS OK FAIL_INIT NEWER_API NO_ENTRY PARALLEL)
    string(TOLOWER ${mode} mode_lower)
    add_dependencies(gamut_plugin_tests gamut_test_plugin_${mode_lower})
    target_compile_definitions(gamut_plugin_tests PRIVATE
        GAMUT_TEST_PLUGIN_${mode}="$<TARGET_FILE:gamut_test_plugin_${mode_lower}>")
endforeach()
endif()
if(TARGET gamut_editor_tests)
    # Studio plugin loading (ADR-0192) runs the same test library inside the editor.
    add_dependencies(gamut_editor_tests gamut_test_plugin_ok)
    target_compile_definitions(gamut_editor_tests PRIVATE GAMUT_TEST_PLUGIN_OK="$<TARGET_FILE:gamut_test_plugin_ok>")
endif()

gamut_add_test(gamut_gameplay_tests
    SOURCES gameplay/schedule_tests.cpp gameplay/dialogue_tests.cpp gameplay/post_volume_tests.cpp
    gameplay/line_renderer_tests.cpp gameplay/spline_tests.cpp gameplay/data_table_tests.cpp gameplay/curve_tests.cpp
    DEPS GAMUT::Gameplay GAMUT::Core
    LABELS gameplay)

gamut_add_test(gamut_traffic_tests
    SOURCES traffic/traffic_tests.cpp
    DEPS GAMUT::Traffic GAMUT::Scene GAMUT::Core
    LABELS traffic)

gamut_add_test(gamut_procgen_tests
    SOURCES procgen/city_tests.cpp procgen/tree_tests.cpp procgen/pcg_tests.cpp
    DEPS GAMUT::Procgen GAMUT::Traffic GAMUT::Animation GAMUT::Physics GAMUT::Scene GAMUT::Core
    LABELS procgen)

# Golden images must not depend on the fonts installed on the test machine (ADR-0498).
foreach(_gamut_fixed_fonts ${GAMUT_GPU_CTEST_NAMES} ${GAMUT_EDITOR_CTEST_NAMES})
    if(TEST ${_gamut_fixed_fonts})
        set_property(TEST ${_gamut_fixed_fonts} APPEND PROPERTY ENVIRONMENT GAMUT_SYSTEM_FONTS=0)
    endif()
endforeach()

# These MIMIC-owned test files keep helpers whose test cases were removed with the Orion and Nova
# starters (b1fd21b9); unused helpers must not break -Werror builds while the MIMIC session
# decides whether to delete or reuse them. Remove this once the files are cleaned up.
set_source_files_properties(
    assets/character_expression_tests.cpp
    render/gpu_expression_tests.cpp
    render/gpu_eye_shading_tests.cpp
    PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/wd4505,-Wno-unused-function>")

# Out-of-process minidumps (ADR-2620): a probe crashes inside a crash::Session; the separate
# handler process writes the dump and tools/crash/minidump.py symbolises it.
# Not under sanitizers: their runtimes own the fatal signals and ptrace-stopping them is untested.
if(TARGET gamut_crash_handler AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Darwin") AND Python3_Interpreter_FOUND AND NOT GAMUT_SANITIZE)
    add_executable(gamut_crash_probe core/crash_probe.cpp)
    target_link_libraries(gamut_crash_probe PRIVATE GAMUT::Core)
    gamut_configure_target(gamut_crash_probe)
    add_dependencies(gamut_crash_probe gamut_crash_handler)
    add_test(NAME gamut_minidump COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/core/minidump_test.py
             $<TARGET_FILE:gamut_crash_probe> $<TARGET_FILE:gamut_crash_handler> ${PROJECT_SOURCE_DIR})
    set_tests_properties(gamut_minidump PROPERTIES LABELS "core" TIMEOUT 180)
endif()
