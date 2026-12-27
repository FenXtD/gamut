// SPDX-License-Identifier: Apache-2.0
// A saved audio mix (ADR-0458): every bus's volume, mute, low-pass, reverb send and ducking plus
// the shared reverb, as the Studio's Audio Mixer shows them. Projects keep one in the "audio"
// section of gamut.project; the player applies it at start and after every scene change (where
// AudioEngine::stop_all clears the bus effects), and the Studio applies it on open and after Play.
#pragma once
#include "gamut/audio/audio.hpp"
#include "gamut/core/json.hpp"

#include <array>
#include <map>
#include <string>

namespace gamut::audio {

struct BusMix {
    float volume{1.0f};
    bool muted{false};
    float lowpass{0.0f};     // Hz, 0 = off
    float reverb_send{0.0f}; // ignored for Master
    DuckSettings duck{};
};

struct Mix {
    std::array<BusMix, kBusCount> buses{};
    float reverb_decay{0.7f};
    float reverb_damping{0.25f};
    std::string reverb_impulse; // ADR-1297: clip for the convolution reverb, empty = algorithmic
    // ADR-1238: named snapshots the game starts and stops (AudioEngine::start_snapshot).
    std::map<std::string, MixSnapshot, std::less<>> snapshots;
};

[[nodiscard]] Mix capture_mix(const AudioEngine& engine);
// Sets every bus and defines the mix's snapshots (others the engine has are left defined).
void apply_mix(AudioEngine& engine, const Mix& mix);
// {"buses": {"music": {"volume": 0.8, "duck": {"trigger": "voice", "depth": 0.5}}, ...},
//  "reverb": {"decay": 0.7, "damping": 0.25, "impulse": "sfx/hall_ir.wav"},
//  "snapshots": {"pause": {"music": {"volume": 0.5, "lowpass": 900}, "sfx": {"volume": 0}}}}. Only values that differ from the defaults are
// written; missing keys read as defaults, so an empty object is the default mix.
[[nodiscard]] json::Value mix_to_json(const Mix& mix);
[[nodiscard]] Result<Mix> mix_from_json(const json::Value& v);

} // namespace gamut::audio
