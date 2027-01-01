# SPDX-License-Identifier: Apache-2.0
gamut_add_module(sequencer
    SOURCES src/property.cpp src/sequence.cpp src/sequencer.cpp src/take.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Animation GAMUT::Audio)
