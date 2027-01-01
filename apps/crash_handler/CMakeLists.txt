# SPDX-License-Identifier: Apache-2.0
# Out-of-process crash handler (ADR-2620). Standalone: it only shares the plain-data protocol
# header with engine/core, so a damaged game cannot take it down with it.
add_executable(gamut_crash_handler main.cpp)
target_include_directories(gamut_crash_handler PRIVATE ${PROJECT_SOURCE_DIR}/engine/core/include)
target_compile_features(gamut_crash_handler PRIVATE cxx_std_20)
gamut_configure_target(gamut_crash_handler)
set_target_properties(gamut_crash_handler PROPERTIES DISABLE_PRECOMPILE_HEADERS ON)
if(WIN32)
    target_link_libraries(gamut_crash_handler PRIVATE dbghelp shell32)
endif()
