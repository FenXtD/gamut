# SPDX-License-Identifier: Apache-2.0
gamut_add_module(rhi
    SOURCES src/rhi_sdl.cpp src/rhi_gles.cpp
    DEPS GAMUT::Core GAMUT::Platform
    PRIVATE_DEPS SDL3::SDL3)
if(TARGET gamut_openxr_headers)
    target_link_libraries(gamut_rhi PRIVATE gamut_openxr_headers)
endif()
