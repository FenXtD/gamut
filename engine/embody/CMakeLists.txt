# SPDX-License-Identifier: Apache-2.0
# Embodiment (EXPERIMENTAL, ADR-1300): balance, reflexes, fatigue and injury for powered ragdolls.
gamut_add_module(embody
    SOURCES src/morphology.cpp src/controller.cpp src/components.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay GAMUT::Physics)
