# SPDX-License-Identifier: Apache-2.0
gamut_add_module(tilemap
    SOURCES src/tilemap.cpp src/tiled.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Physics)
# tiled.cpp keeps a file-local (static) stb_image copy for zlib tile data (ADR-2689).
target_include_directories(gamut_tilemap SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
