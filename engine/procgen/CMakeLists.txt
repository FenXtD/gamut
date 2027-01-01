# SPDX-License-Identifier: Apache-2.0
gamut_add_module(procgen
    SOURCES src/city.cpp src/city_mesh.cpp src/city_scene.cpp src/tree.cpp src/pcg.cpp
    DEPS GAMUT::Graph GAMUT::Scene GAMUT::Gameplay GAMUT::Traffic GAMUT::Animation GAMUT::Physics GAMUT::Core)
