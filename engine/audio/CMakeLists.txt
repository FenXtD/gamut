# SPDX-License-Identifier: Apache-2.0
gamut_add_module(audio
    SOURCES src/audio.cpp src/mix.cpp src/acoustics.cpp src/reverb.cpp src/convolver.cpp src/voice_fx.cpp src/binaural.cpp src/microphone.cpp
    DEPS GAMUT::Scene GAMUT::Gameplay
    PRIVATE_DEPS gamut_miniaudio GAMUT::Graph)
