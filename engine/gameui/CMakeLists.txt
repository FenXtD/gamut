# SPDX-License-Identifier: Apache-2.0
gamut_add_module(gameui
    SOURCES src/gameui.cpp src/accessibility.cpp src/localization.cpp src/localization_exchange.cpp src/localization_formats.cpp src/plural.cpp src/style.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay)
