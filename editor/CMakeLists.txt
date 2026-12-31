# SPDX-License-Identifier: Apache-2.0
# Editor core is a library so tests and tools can drive it without a window.
add_library(gamut_editor_core STATIC
    src/undo.cpp
    src/redraw.cpp
    src/code_editor.cpp
    src/code_editor_actions.cpp
    src/script_editor_panel.cpp
    src/gpu_capture_panel.cpp
    src/editor.cpp
    src/panels.cpp
    src/network_panel.cpp
    src/profiler_panel.cpp
    src/remote_inspector.cpp
    src/command_palette.cpp
    src/autosave.cpp
    src/selection.cpp
    src/component_clipboard.cpp
    src/material_panel.cpp
    src/graph_panel.cpp
    src/sprite_sheets.cpp
    src/model_import.cpp
    src/tilemaps.cpp
    src/terrain_tools.cpp
    src/ai_debugger.cpp
    src/animation_panel.cpp
    src/effect_preview.cpp src/ik_tools.cpp src/controller_editor.cpp
    src/sequencer_panel.cpp
    src/video_export.cpp
    src/editor_clients.cpp
    src/gizmo.cpp
    src/gizmo_tool.cpp
    src/vertex_snap.cpp
    src/surface_snap.cpp
    src/spline_edit.cpp
    src/joint_gizmo.cpp
    src/thumbnails.cpp
    src/widgets.cpp
    src/widgets_v2.cpp
    src/studio_shell.cpp
    src/studio_place.cpp
    src/studio_systems.cpp
    src/studio_environment.cpp
    src/studio_audio.cpp
    src/studio_world.cpp
    src/studio_character.cpp
    src/hair_panel.cpp
    src/hair_brush.cpp
    src/hair_preview.cpp
    src/face_panel.cpp
    src/navigation_panel.cpp
    src/prefab_stage.cpp
    src/embodiment_panel.cpp
    src/physics_drop.cpp
    src/physics_mass.cpp
    src/viewport_drop.cpp
    src/physics_panel.cpp
    src/gameplay_panel.cpp
    src/vcs_panel.cpp
    src/test_runner_panel.cpp
    src/frame_debugger.cpp
    src/shortcuts.cpp
    src/glossary.cpp
    src/shortcut_editor.cpp
    src/launcher.cpp
    src/workspace.cpp
    src/problems.cpp
    src/script_debugger.cpp
    src/camera_bookmarks.cpp
    src/selection_sets.cpp
    src/selection_history.cpp
    src/entity_clipboard.cpp
    src/transform_tools.cpp
    src/play_settings.cpp
    src/theme.cpp
    src/extra_viewports.cpp
    src/retarget_panel.cpp
    src/clip_keys_panel.cpp
    src/material_preview.cpp
    src/scene_visibility.cpp
    src/string_tables_panel.cpp
    src/preferences_window.cpp
    src/hierarchy_search.cpp
    src/game_view.cpp
    src/console_commands.cpp
    src/export_dialog.cpp
    src/scene_versions.cpp
    src/lighting_bake.cpp
    src/reference_view.cpp
    src/diagnostics_dialog.cpp
    src/console.cpp
    src/assets_panel.cpp
    src/import_presets_ui.cpp
    src/import_files.cpp
    src/import_queue_panel.cpp
    src/find_in_files_panel.cpp
    src/asset_audit_panel.cpp
    src/reference_viewer_panel.cpp
    src/data_table_panel.cpp
    src/curve_editor_panel.cpp
    src/viewport_icons.cpp
    src/background_tasks.cpp
    src/notifications.cpp
    src/plugins_panel.cpp
    src/plugin_ui.cpp
    src/ui_editor.cpp
    src/add_component.cpp
    src/roles.cpp
    src/lessons.cpp
    src/demo_script.cpp
    src/guide.cpp
    src/ragdoll_tools.cpp
    src/foot_tools.cpp
    src/skeleton_tools.cpp
    src/vehicle_tools.cpp
    src/safe_mode.cpp
    src/asset_store.cpp
    src/asset_refs.cpp
    src/asset_selection.cpp
    src/asset_labels.cpp
    src/bt_document.cpp
    src/bt_editor.cpp)
add_library(GAMUT::EditorCore ALIAS gamut_editor_core)
if(MSVC)
    # editor.cpp outgrew the default 65,279 COFF sections (C1128 on windows-latest).
    set_source_files_properties(src/editor.cpp PROPERTIES COMPILE_OPTIONS /bigobj)
endif()

# Template preview pictures for the New Project page (captured with `gamut run --screenshot`,
# see editor/data/template_previews/README.md), embedded like the starter characters (ADR-0069).
if(MSVC)
    set(_gamut_preview_mode hex)
else()
    set(_gamut_preview_mode incbin)
endif()
set(_gamut_previews ${CMAKE_CURRENT_SOURCE_DIR}/data/template_previews)
foreach(_t 3d 2d nocode nocode3d simulation multiplayer horror firstperson bodycam)
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/template_preview_${_t}.cpp)
    add_custom_command(OUTPUT ${_out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_previews}/${_t}.jpg -DOUTPUT=${_out}
                -DSYMBOL=kPreview_${_t} -DNAMESPACE=gamut::editor::embedded -DMODE=${_gamut_preview_mode}
                -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        DEPENDS ${_gamut_previews}/${_t}.jpg ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        COMMENT "Embedding template preview ${_t}.jpg"
        VERBATIM)
    set_source_files_properties(${_out} PROPERTIES OBJECT_DEPENDS ${_gamut_previews}/${_t}.jpg)
    target_sources(gamut_editor_core PRIVATE ${_out})
endforeach()
# The mark beside the wordmark on the start screen (written by tools/brand/build.py).
set(_gamut_brand_mark ${CMAKE_CURRENT_SOURCE_DIR}/data/brand/gamut_mark.png)
set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/brand_mark.cpp)
add_custom_command(OUTPUT ${_out}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_gamut_brand_mark} -DOUTPUT=${_out}
            -DSYMBOL=kBrandMark -DNAMESPACE=gamut::editor::embedded -DMODE=${_gamut_preview_mode}
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    DEPENDS ${_gamut_brand_mark} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
    COMMENT "Embedding brand mark gamut_mark.png"
    VERBATIM)
set_source_files_properties(${_out} PROPERTIES OBJECT_DEPENDS ${_gamut_brand_mark})
target_sources(gamut_editor_core PRIVATE ${_out})
# JetBrains Mono (SIL OFL 1.1, third_party/fonts/jetbrains-mono): Studio's code and data font
# (ADR-1160). Editor only, so exported games do not carry it.
foreach(_sub "" -latin-ext -cyrillic -greek)
    string(REPLACE "-" "_" _sym "kMono${_sub}")
    set(_font ${PROJECT_SOURCE_DIR}/third_party/fonts/jetbrains-mono/JetBrainsMono-Regular${_sub}.ttf)
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/mono_font${_sub}.cpp)
    add_custom_command(OUTPUT ${_out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_font} -DOUTPUT=${_out}
                -DSYMBOL=${_sym} -DNAMESPACE=gamut::editor::embedded -DMODE=${_gamut_preview_mode}
                -P ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        DEPENDS ${_font} ${PROJECT_SOURCE_DIR}/cmake/EmbedBinary.cmake
        COMMENT "Embedding JetBrainsMono-Regular${_sub}.ttf"
        VERBATIM)
    set_source_files_properties(${_out} PROPERTIES OBJECT_DEPENDS ${_font})
    target_sources(gamut_editor_core PRIVATE ${_out})
endforeach()
# ImGuiColorTextEdit (MIT, third_party/imgui_color_text_edit) for the Script Editor
# (ADR-0978): third-party code, built without Gamut warning flags.
set(GAMUT_TEXT_EDIT_DIR ${PROJECT_SOURCE_DIR}/third_party/imgui_color_text_edit)
add_library(gamut_text_edit STATIC ${GAMUT_TEXT_EDIT_DIR}/TextEditor.cpp)
target_include_directories(gamut_text_edit SYSTEM PUBLIC ${GAMUT_TEXT_EDIT_DIR})
target_link_libraries(gamut_text_edit PUBLIC gamut_imgui)
set_target_properties(gamut_text_edit PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(gamut_editor_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(gamut_editor_core PRIVATE gamut_text_edit)
target_link_libraries(gamut_editor_core PUBLIC GAMUT::Scene GAMUT::Project GAMUT::Runtime GAMUT::Ui GAMUT::Gameplay GAMUT::Player GAMUT::Script GAMUT::Physics GAMUT::Audio GAMUT::Net GAMUT::Tilemap GAMUT::Library GAMUT::Anatomy)
gamut_configure_target(gamut_editor_core)
# Nearly every Studio file includes editor.hpp, and parsing it (the Editor class instantiates
# hundreds of member templates) is most of each file's compile time. Precompiling it once per
# target makes the ~120 Studio files several times faster to compile (docs/BUILDING.md).
if(GAMUT_PCH)
    target_precompile_headers(gamut_editor_core PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:<imgui.h$<ANGLE-R>>"
        "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/gamut/editor/editor.hpp>")
endif()

add_executable(gamut_editor app/main.cpp)
target_link_libraries(gamut_editor PRIVATE gamut_editor_core GAMUT::Platform)
# Development builds find a gamut-demo-projects checkout cloned next to the source tree
# (GAMUT_SAMPLES_DIR overrides).
target_compile_definitions(gamut_editor PRIVATE GAMUT_SOURCE_SAMPLES_DIR="${PROJECT_SOURCE_DIR}/../gamut-demo-projects")
gamut_configure_target(gamut_editor)
gamut_windows_gui_app(gamut_editor "Gamut Studio")
