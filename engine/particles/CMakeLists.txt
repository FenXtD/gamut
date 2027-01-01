# SPDX-License-Identifier: Apache-2.0
gamut_add_module(particles
    SOURCES src/particles.cpp src/effects.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Graph)
