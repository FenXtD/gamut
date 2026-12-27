# SPDX-License-Identifier: Apache-2.0
gamut_add_module(terrain
    SOURCES src/heightfield.cpp src/heightmap_io.cpp src/heightmap_formats.cpp src/terrain.cpp src/brush.cpp src/foliage.cpp src/runtime_edit.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Physics)
# heightmap_io.cpp keeps file-local (static) stb_image/stb_image_write copies.
target_include_directories(gamut_terrain SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
