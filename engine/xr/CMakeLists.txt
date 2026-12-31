# SPDX-License-Identifier: Apache-2.0
# OpenXR sessions on the SDL_GPU RHI (ADR-2421). OpenXR is compiled in when SDL is the 3.6
# preview (GAMUT_SDL_PREVIEW=ON), which bundles the OpenXR headers; otherwise Session::create()
# reports Unsupported and the pure math still works.
gamut_add_module(xr
    SOURCES src/xr.cpp
    DEPS GAMUT::Core GAMUT::Platform GAMUT::Rhi GAMUT::Render)
if(TARGET gamut_openxr_headers)
    target_link_libraries(gamut_xr PRIVATE gamut_openxr_headers)
endif()
