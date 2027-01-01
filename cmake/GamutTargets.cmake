# SPDX-License-Identifier: Apache-2.0
# Shared target configuration for Gamut-owned code (never applied to third-party code).
# Shared precompiled headers (docs/BUILDING.md). The standard headers most Gamut files include
# (counted over engine/, editor/, tests/); only system headers, so editing Gamut's own headers
# never invalidates them. A PCH is only valid with the code-generation options it was built with
# (GCC refuses one made without the -msse4.2 / -mcrc32 that Jolt gives every target linking
# physics, for example), so at the end of the configure Gamut targets are grouped by their
# effective compile options (own options, options inherited through linked libraries,
# position-independent code); the first target of each group builds the PCH and the rest reuse
# it. Before, each of the ~90 targets built an identical copy (113 MB each in a Debug build).
# Targets that add headers of their own (the Studio and its tests add editor.hpp) keep a
# private PCH.
set(GAMUT_PCH_HEADERS
    "$<$<COMPILE_LANGUAGE:CXX>:<algorithm>>" "$<$<COMPILE_LANGUAGE:CXX>:<array>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<atomic>>" "$<$<COMPILE_LANGUAGE:CXX>:<chrono>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<cmath>>" "$<$<COMPILE_LANGUAGE:CXX>:<cstdint>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<cstring>>" "$<$<COMPILE_LANGUAGE:CXX>:<filesystem>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<format>>" "$<$<COMPILE_LANGUAGE:CXX>:<functional>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<map>>" "$<$<COMPILE_LANGUAGE:CXX>:<memory>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<mutex>>" "$<$<COMPILE_LANGUAGE:CXX>:<optional>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<span>>" "$<$<COMPILE_LANGUAGE:CXX>:<string>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<string_view>>" "$<$<COMPILE_LANGUAGE:CXX>:<unordered_map>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<variant>>" "$<$<COMPILE_LANGUAGE:CXX>:<vector>>")
set(GAMUT_OWN_PCH_TARGETS gamut_editor_core gamut_editor_tests CACHE INTERNAL "Gamut targets that precompile headers of their own")

function(gamut_use_shared_pch target)
    if(target IN_LIST GAMUT_OWN_PCH_TARGETS)
        target_precompile_headers(${target} PRIVATE ${GAMUT_PCH_HEADERS})
        return()
    endif()
    get_property(_registered GLOBAL PROPERTY GAMUT_PCH_TARGETS)
    if(NOT _registered)
        # At the end of Gamut's own top-level directory, so it also works when Gamut is a subproject.
        cmake_language(DEFER DIRECTORY ${Gamut_SOURCE_DIR} CALL gamut_assign_shared_pch)
    endif()
    set_property(GLOBAL APPEND PROPERTY GAMUT_PCH_TARGETS ${target})
endfunction()

# Compile options `target` inherits from the libraries it links, directly or through others.
function(_gamut_inherited_options target out)
    set(_seen "")
    set(_queue "")
    get_target_property(_libs ${target} LINK_LIBRARIES)
    if(_libs)
        list(APPEND _queue ${_libs})
    endif()
    set(_options "")
    while(_queue)
        list(POP_FRONT _queue _lib)
        # $<LINK_ONLY:...> (a static library's private dependency) carries
        # no compile options to the consumer, so it is not followed.
        if(NOT TARGET "${_lib}" OR _lib IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen ${_lib})
        get_target_property(_real ${_lib} ALIASED_TARGET)
        if(_real)
            set(_lib ${_real})
        endif()
        get_target_property(_opts ${_lib} INTERFACE_COMPILE_OPTIONS)
        if(_opts)
            list(APPEND _options ${_opts})
        endif()
        get_target_property(_more ${_lib} INTERFACE_LINK_LIBRARIES)
        if(_more)
            list(APPEND _queue ${_more})
        endif()
    endwhile()
    list(REMOVE_DUPLICATES _options)
    list(SORT _options)
    set(${out} "${_options}" PARENT_SCOPE)
endfunction()

function(gamut_assign_shared_pch)
    get_property(_targets GLOBAL PROPERTY GAMUT_PCH_TARGETS)
    set(_keys "")
    set(_owners "")
    foreach(t ${_targets})
        _gamut_inherited_options(${t} _inherited)
        get_target_property(_own ${t} COMPILE_OPTIONS)
        get_target_property(_pic ${t} POSITION_INDEPENDENT_CODE)
        get_target_property(_type ${t} TYPE)
        if(_type STREQUAL "SHARED_LIBRARY" OR _type STREQUAL "MODULE_LIBRARY")
            set(_pic ON)
        endif()
        string(SHA1 _key "pic=${_pic};own=${_own};inherited=${_inherited}")
        list(FIND _keys ${_key} _i)
        if(_i EQUAL -1)
            list(APPEND _keys ${_key})
            list(APPEND _owners ${t})
            target_precompile_headers(${t} PRIVATE ${GAMUT_PCH_HEADERS})
        else()
            list(GET _owners ${_i} _owner)
            target_precompile_headers(${t} REUSE_FROM ${_owner})
        endif()
    endforeach()
    list(LENGTH _targets _n)
    list(LENGTH _owners _m)
    message(STATUS "Gamut: ${_m} precompiled headers shared by ${_n} targets")
endfunction()

function(gamut_configure_target target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
        # Portable C APIs (fopen/getenv) are used deliberately; silence MSVC's *_s deprecation.
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
        if(GAMUT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target} PRIVATE -Wshadow=local)
        endif()
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target} PRIVATE -Wno-shadow-field-in-constructor -Wno-gnu-zero-variadic-macro-arguments)
        endif()
        if(GAMUT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
    if(GAMUT_SANITIZE AND NOT MSVC)
        target_compile_options(${target} PRIVATE -fsanitize=${GAMUT_SANITIZE} -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=${GAMUT_SANITIZE})
    endif()
    if(GAMUT_PCH)
        gamut_use_shared_pch(${target})
    endif()
    if(GAMUT_LTO AND GAMUT_LTO_SUPPORTED)
        set_target_properties(${target} PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE ON
                                                   INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
    endif()
endfunction()

# Engine module layers (docs/ARCHITECTURE.md, "Module map"). A module may link only modules on a
# strictly lower layer, so dependencies always point down and cycles cannot form. Adding a module
# means adding it here; gamut_add_module fails the configure for an unknown module or an upward
# or sideways dependency.
set(GAMUT_MODULE_LAYERS
    core=0
    platform=1 ecs=1 shadercompiler=1 graph=1 text=1 human=1 anatomy=1 compute=1
    rhi=2 scene=2
    render=3 gameplay=3 world=3
    ui=4 xr=4 physics=4 plugin=4 animation=4 particles=4 audio=4 gameui=4 groom=4
    navigation=5 embody=5 traffic=5 tilemap=5 terrain=5 sequencer=5 net=5
    ai=6 assets=6 procgen=6 collab=6
    script=7 library=7
    runtime=8 project=8
    player=9)

function(gamut_module_layer name out)
    foreach(entry ${GAMUT_MODULE_LAYERS})
        string(REPLACE "=" ";" kv "${entry}")
        list(GET kv 0 key)
        if(key STREQUAL "${name}")
            list(GET kv 1 value)
            set(${out} ${value} PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} "" PARENT_SCOPE)
endfunction()

function(gamut_check_module_deps name)
    gamut_module_layer(${name} own)
    if(own STREQUAL "")
        message(FATAL_ERROR "engine module '${name}' has no layer in GAMUT_MODULE_LAYERS (cmake/GamutTargets.cmake)")
    endif()
    foreach(dep ${ARGN})
        if(dep MATCHES "^GAMUT::(.+)$")
            string(TOLOWER "${CMAKE_MATCH_1}" dep_name)
            gamut_module_layer(${dep_name} dep_layer)
            if(dep_layer STREQUAL "")
                message(FATAL_ERROR "engine module '${name}' links unknown module ${dep}")
            elseif(NOT dep_layer LESS own)
                message(FATAL_ERROR "engine module '${name}' (layer ${own}) must not link ${dep} (layer ${dep_layer}): "
                    "dependencies must point to a lower layer (docs/ARCHITECTURE.md, Module map)")
            endif()
        endif()
    endforeach()
endfunction()

# gamut_add_module(<name> SOURCES ... [DEPS ...] [PRIVATE_DEPS ...])
# Creates gamut_<name> with alias GAMUT::<Name>, public include dir engine/<name>/include.
function(gamut_add_module name)
    cmake_parse_arguments(ARG "" "" "SOURCES;DEPS;PRIVATE_DEPS" ${ARGN})
    gamut_check_module_deps(${name} ${ARG_DEPS} ${ARG_PRIVATE_DEPS})
    add_library(gamut_${name} STATIC ${ARG_SOURCES})
    string(SUBSTRING ${name} 0 1 first)
    string(TOUPPER ${first} first)
    string(SUBSTRING ${name} 1 -1 rest)
    add_library(GAMUT::${first}${rest} ALIAS gamut_${name})
    target_include_directories(gamut_${name} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_features(gamut_${name} PUBLIC cxx_std_20)
    if(ARG_DEPS)
        target_link_libraries(gamut_${name} PUBLIC ${ARG_DEPS})
    endif()
    if(ARG_PRIVATE_DEPS)
        target_link_libraries(gamut_${name} PRIVATE ${ARG_PRIVATE_DEPS})
    endif()
    gamut_configure_target(gamut_${name})
endfunction()

# gamut_add_test(<name> SOURCES ... DEPS ... [NO_TEST])
# NO_TEST builds the executable without registering a CTest test (the caller registers filtered
# runs of it itself).
function(gamut_add_test name)
    cmake_parse_arguments(ARG "NO_TEST" "" "SOURCES;DEPS;LABELS" ${ARGN})
    # A partial build (GAMUT_MODULES, docs/MODULES.md) keeps the name of a suite whose modules
    # or sources are missing, as a disabled test, so later properties still apply.
    set(_missing "")
    foreach(_d ${ARG_DEPS})
        if(NOT TARGET ${_d})
            list(APPEND _missing ${_d})
        endif()
    endforeach()
    foreach(_s ${ARG_SOURCES})
        if(NOT IS_ABSOLUTE "${_s}")
            set(_s "${CMAKE_CURRENT_SOURCE_DIR}/${_s}")
        endif()
        if(NOT EXISTS "${_s}")
            list(APPEND _missing "${_s}")
        endif()
    endforeach()
    if(_missing)
        add_executable(${name} EXCLUDE_FROM_ALL ${PROJECT_SOURCE_DIR}/tests/skipped_test.cpp)
        if(NOT ARG_NO_TEST)
            add_test(NAME ${name} COMMAND ${name})
            set_tests_properties(${name} PROPERTIES DISABLED TRUE)
        endif()
        return()
    endif()
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE gamut_doctest_main ${ARG_DEPS})
    if(GAMUT_TEST_OPTIMIZATION AND NOT MSVC)
        # After the build type's -O3/-O2, so it wins; before the PCH grouping, so the suites
        # share a precompiled header built with the same level.
        target_compile_options(${name} PRIVATE "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:${GAMUT_TEST_OPTIMIZATION}>")
    endif()
    gamut_configure_target(${name})
    if(ARG_NO_TEST)
        return()
    endif()
    add_test(NAME ${name} COMMAND ${name})
    if(ARG_LABELS)
        set_tests_properties(${name} PROPERTIES LABELS "${ARG_LABELS}")
    endif()
endfunction()

# Windows: a GUI-subsystem executable (no console window when double-clicked; the console is
# re-attached when started from a terminal) with the Gamut icon (ADR-0433).
function(gamut_windows_gui_app target description)
    if(NOT WIN32)
        return()
    endif()
    set(_rc "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc")
    file(TO_CMAKE_PATH "${PROJECT_SOURCE_DIR}/assets/brand/gamut.ico" _ico)
    file(WRITE "${_rc}" "1 ICON \"${_ico}\"\n1 VERSIONINFO\nFILEVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0\nPRODUCTVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0\nBEGIN\n BLOCK \"StringFileInfo\"\n BEGIN\n  BLOCK \"040904B0\"\n  BEGIN\n   VALUE \"FileDescription\", \"${description}\"\n   VALUE \"ProductName\", \"Gamut\"\n   VALUE \"ProductVersion\", \"${PROJECT_VERSION}\"\n  END\n END\n BLOCK \"VarFileInfo\"\n BEGIN\n  VALUE \"Translation\", 0x409, 1200\n END\nEND\n")
    target_sources(${target} PRIVATE "${_rc}")
    set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE ON)
    if(MSVC)
        target_link_options(${target} PRIVATE /ENTRY:mainCRTStartup) # keep int main()
    endif()
endfunction()
