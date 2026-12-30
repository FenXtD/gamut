# SPDX-License-Identifier: Apache-2.0
gamut_add_module(traffic
    SOURCES src/traffic.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Physics GAMUT::Core)
