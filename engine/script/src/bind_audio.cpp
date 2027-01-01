// SPDX-License-Identifier: Apache-2.0
// Script bindings: audio.* and entity audio methods.
#include "script_internal.hpp"
#include "gamut/audio/microphone.hpp"
#include <cmath>
#include <optional>

namespace gamut::script::detail {


// ---- audio ----
// Audio calls are no-ops (returning false/0) when no audio engine runs for the scene, so the same
// scripts work in headless simulation and on servers.

audio::AudioEngine* audio_of(lua_State* L) { return audio::engine_of(scene_of(L)); }


audio::Bus check_bus(lua_State* L, int idx, audio::Bus fallback) {
    if (lua_isnoneornil(L, idx)) return fallback;
    const char* name = luaL_checkstring(L, idx);
    const auto b = audio::parse_bus(name);
    if (!b) luaL_error(L, "unknown audio bus '%s' (Master, Music, Sfx, Ui, Ambient, Voice)", name);
    return *b;
}


// audio.play(clip, { volume=, pitch=, bus=, position=, priority=, max_instances=, highpass=, lowpass=,
//                    distortion=, binaural= }) -> boolean
int audio_play(lua_State* L) {
    const char* clip = luaL_checkstring(L, 1);
    audio::OneShot o;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "volume");
        if (!lua_isnil(L, -1)) o.volume = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 2, "pitch");
        if (!lua_isnil(L, -1)) o.pitch = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 2, "bus");
        o.bus = check_bus(L, -1, audio::Bus::Sfx);
        lua_pop(L, 1);
        lua_getfield(L, 2, "position");
        if (!lua_isnil(L, -1)) o.position = check_vec3(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "priority");
        // NaN survives std::clamp and its integer cast is undefined: it keeps the default (ADR-1399).
        if (const double v = lua_isnil(L, -1) ? std::nan("") : luaL_checknumber(L, -1); v == v)
            o.priority = static_cast<std::int32_t>(std::clamp(v, 0.0, 255.0));
        lua_pop(L, 1);
        lua_getfield(L, 2, "max_instances");
        if (const double v = lua_isnil(L, -1) ? std::nan("") : luaL_checknumber(L, -1); v == v)
            o.max_instances = static_cast<std::uint32_t>(std::clamp(v, 0.0, 1024.0));
        lua_pop(L, 1);
        // Per-source filters (ADR-0390): Hz, Hz, drive 0..1; 0 or absent = off.
        lua_getfield(L, 2, "highpass");
        if (!lua_isnil(L, -1)) o.highpass = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 2, "lowpass");
        if (!lua_isnil(L, -1)) o.lowpass = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 2, "distortion");
        if (!lua_isnil(L, -1)) o.distortion = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        // Binaural (ADR-0391): needs a position.
        lua_getfield(L, 2, "binaural");
        if (!lua_isnil(L, -1)) o.binaural = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    } else if (!lua_isnoneornil(L, 2)) {
        luaL_typeerror(L, 2, "table");
    }
    auto* a = audio_of(L);
    lua_pushboolean(L, a && a->play_one_shot(clip, o).ok());
    return 1;
}

int audio_set_volume(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    const float v = static_cast<float>(luaL_checknumber(L, 2));
    if (auto* a = audio_of(L)) a->set_bus_volume(b, v);
    return 0;
}

int audio_volume(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->bus_volume(b) : 0.0);
    return 1;
}

int audio_set_muted(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    const bool m = lua_toboolean(L, 2) != 0;
    if (auto* a = audio_of(L)) a->set_bus_muted(b, m);
    return 0;
}

int audio_muted(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    auto* a = audio_of(L);
    lua_pushboolean(L, a && a->bus_muted(b));
    return 1;
}

// audio.set_lowpass(bus, hz): 0 turns the bus's low-pass filter off.
int audio_set_lowpass(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    const float hz = static_cast<float>(luaL_checknumber(L, 2));
    if (auto* a = audio_of(L)) a->set_bus_lowpass(b, hz);
    return 0;
}

int audio_lowpass(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Master);
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->bus_lowpass(b) : 0.0);
    return 1;
}

// audio.set_reverb_send(bus, amount 0..1); Master has no send.
int audio_set_reverb_send(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Sfx);
    const float v = static_cast<float>(luaL_checknumber(L, 2));
    if (auto* a = audio_of(L)) a->set_bus_reverb_send(b, v);
    return 0;
}

int audio_reverb_send(lua_State* L) {
    const audio::Bus b = check_bus(L, 1, audio::Bus::Sfx);
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->bus_reverb_send(b) : 0.0);
    return 1;
}

int audio_set_reverb_decay(lua_State* L) {
    const float v = static_cast<float>(luaL_checknumber(L, 1));
    if (auto* a = audio_of(L)) a->set_reverb_decay(v);
    return 0;
}

int audio_reverb_decay(lua_State* L) {
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->reverb_decay() : 0.0);
    return 1;
}

// audio.set_reverb_damping(0..1): high-frequency absorption of the reverb tail (ADR-0273).
int audio_set_reverb_damping(lua_State* L) {
    const float v = static_cast<float>(luaL_checknumber(L, 1));
    if (auto* a = audio_of(L)) a->set_reverb_damping(v);
    return 0;
}

int audio_reverb_damping(lua_State* L) {
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->reverb_damping() : 0.0);
    return 1;
}

// audio.set_reverb_impulse(clip) -> boolean, error?: convolution reverb with an impulse response
// clip ("" = the algorithmic reverb again, ADR-1297).
int audio_set_reverb_impulse(lua_State* L) {
    const char* clip = luaL_checkstring(L, 1);
    auto* a = audio_of(L);
    if (!a) {
        lua_pushboolean(L, false);
        lua_pushstring(L, "no audio");
        return 2;
    }
    if (auto st = a->set_reverb_impulse(clip); !st) {
        lua_pushboolean(L, false);
        lua_pushstring(L, st.error().message.c_str());
        return 2;
    }
    lua_pushboolean(L, true);
    return 1;
}

// audio.reverb_impulse() -> string: the impulse clip, "" for the algorithmic reverb.
int audio_reverb_impulse(lua_State* L) {
    auto* a = audio_of(L);
    const std::string clip = a ? a->reverb_impulse() : std::string{};
    lua_pushlstring(L, clip.data(), clip.size());
    return 1;
}

int audio_available(lua_State* L) {
    lua_pushboolean(L, audio_of(L) != nullptr);
    return 1;
}

int entity_play_audio(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = audio::engine_of(s);
    lua_pushboolean(L, a && a->play(s, e).ok());
    return 1;
}

int entity_stop_audio(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (auto* a = audio::engine_of(s)) a->stop(e);
    return 0;
}

int entity_pause_audio(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const bool paused = lua_isnoneornil(L, 2) ? true : lua_toboolean(L, 2) != 0;
    if (auto* a = audio::engine_of(s)) a->set_paused(e, paused);
    return 0;
}

int entity_audio_playing(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = audio::engine_of(s);
    lua_pushboolean(L, a && a->is_playing(e));
    return 1;
}

// Live sound graphs (ADR-2605): entity:set_sound_parameter(name, value) -> boolean,
// entity:sound_parameter(name) -> number?, entity:trigger_sound(name) -> boolean.
int entity_set_sound_parameter(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    const auto value = static_cast<float>(luaL_checknumber(L, 3));
    auto* a = audio::engine_of(s);
    lua_pushboolean(L, a && a->set_sound_parameter(e, name, value));
    return 1;
}

int entity_sound_parameter(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    auto* a = audio::engine_of(s);
    const auto v = a ? a->sound_parameter(e, name) : std::nullopt;
    if (v) lua_pushnumber(L, *v);
    else lua_pushnil(L);
    return 1;
}

int entity_trigger_sound(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    auto* a = audio::engine_of(s);
    lua_pushboolean(L, a && a->trigger_sound(e, name));
    return 1;
}

// entity:audio_occlusion() -> { blocked, gain, cutoff } or nil (no voice / occlusion off)
int entity_audio_occlusion(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = audio::engine_of(s);
    const auto o = a ? a->occlusion(e) : std::nullopt;
    if (!o) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, o->blocked);
    lua_setfield(L, -2, "blocked");
    lua_pushnumber(L, o->gain);
    lua_setfield(L, -2, "gain");
    lua_pushnumber(L, o->cutoff);
    lua_setfield(L, -2, "cutoff");
    return 1;
}

// audio.set_ducking(target, trigger, { depth =, attack =, release =, lookahead = }): turns bus `target` down
// while `trigger` plays (ADR-0281); audio.set_ducking(target, nil) removes it.
int audio_set_ducking(lua_State* L) {
    const audio::Bus target = check_bus(L, 1, audio::Bus::Music);
    audio::DuckSettings d;
    if (!lua_isnoneornil(L, 2)) {
        d.enabled = true;
        d.trigger = check_bus(L, 2, audio::Bus::Voice);
        if (target == audio::Bus::Master || d.trigger == audio::Bus::Master) luaL_error(L, "the Master bus cannot duck or trigger ducking");
        if (d.trigger == target) luaL_error(L, "a bus cannot duck itself");
        if (lua_istable(L, 3)) {
            const auto number = [&](const char* key, float& out) {
                lua_getfield(L, 3, key);
                if (!lua_isnil(L, -1)) out = static_cast<float>(luaL_checknumber(L, -1));
                lua_pop(L, 1);
            };
            number("depth", d.depth);
            number("attack", d.attack);
            number("release", d.release);
            number("lookahead", d.lookahead); // ADR-1234
        }
    }
    if (auto* a = audio_of(L)) a->set_bus_ducking(target, d);
    return 0;
}

// audio.ducking(target) -> { trigger, depth, attack, release, lookahead, gain } or nil when not ducked.
int audio_ducking(lua_State* L) {
    const audio::Bus target = check_bus(L, 1, audio::Bus::Music);
    auto* a = audio_of(L);
    const audio::DuckSettings d = a ? a->bus_ducking(target) : audio::DuckSettings{};
    if (!d.enabled) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 6);
    const std::string_view trig = audio::bus_name(d.trigger);
    lua_pushlstring(L, trig.data(), trig.size());
    lua_setfield(L, -2, "trigger");
    lua_pushnumber(L, d.depth);
    lua_setfield(L, -2, "depth");
    lua_pushnumber(L, d.attack);
    lua_setfield(L, -2, "attack");
    lua_pushnumber(L, d.release);
    lua_setfield(L, -2, "release");
    lua_pushnumber(L, d.lookahead);
    lua_setfield(L, -2, "lookahead");
    lua_pushnumber(L, a->acoustics().duck[static_cast<std::size_t>(target)]);
    lua_setfield(L, -2, "gain");
    return 1;
}

// audio.define_snapshot(name, { music = { volume =, lowpass =, reverb_send = }, ...,
//                              reverb = { decay =, damping = } }) (ADR-1238, ADR-1647):
// defines or replaces a mix snapshot; buses and reverb fields not listed are left unchanged by it.
int audio_define_snapshot(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    audio::MixSnapshot snap;
    lua_pushnil(L);
    while (lua_next(L, 2) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) luaL_error(L, "audio.define_snapshot: keys are bus names");
        if (const std::string_view key = lua_tostring(L, -2); key == "reverb" || key == "Reverb") {
            if (!lua_istable(L, -1)) luaL_error(L, "audio.define_snapshot: reverb takes a table { decay, damping }");
            lua_getfield(L, -1, "decay");
            if (!lua_isnil(L, -1)) snap.reverb_decay = static_cast<float>(luaL_checknumber(L, -1));
            lua_pop(L, 1);
            lua_getfield(L, -1, "damping");
            if (!lua_isnil(L, -1)) snap.reverb_damping = static_cast<float>(luaL_checknumber(L, -1));
            lua_pop(L, 2);
            continue;
        }
        const audio::Bus b = check_bus(L, -2, audio::Bus::Master);
        if (!lua_istable(L, -1)) luaL_error(L, "audio.define_snapshot: each bus takes a table { volume, lowpass, reverb_send }");
        audio::BusSnapshot& bs = snap.buses[static_cast<std::size_t>(b)];
        const auto number = [&](const char* key, float& out) {
            lua_getfield(L, -1, key);
            if (!lua_isnil(L, -1)) out = static_cast<float>(luaL_checknumber(L, -1));
            lua_pop(L, 1);
        };
        number("volume", bs.volume);
        number("lowpass", bs.lowpass);
        number("reverb_send", bs.reverb_send);
        lua_pop(L, 1);
    }
    if (auto* a = audio_of(L)) a->define_snapshot(name, snap);
    return 0;
}

// audio.start_snapshot(name, fade = 0.5) -> boolean (false when it is not defined)
int audio_start_snapshot(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const auto fade = static_cast<float>(luaL_optnumber(L, 2, 0.5));
    auto* a = audio_of(L);
    lua_pushboolean(L, a && a->start_snapshot(name, fade));
    return 1;
}

// audio.stop_snapshot(name, fade = 0.5)
int audio_stop_snapshot(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const auto fade = static_cast<float>(luaL_optnumber(L, 2, 0.5));
    if (auto* a = audio_of(L)) a->stop_snapshot(name, fade);
    return 0;
}

// audio.snapshot_weight(name) -> number in [0, 1] (0 when not active)
int audio_snapshot_weight(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    auto* a = audio_of(L);
    lua_pushnumber(L, a ? a->snapshot_weight(name) : 0.0f);
    return 1;
}

// audio.acoustics() -> { zone = entity|nil, zone_weight, underwater, decay, rays, occluded } or nil
int audio_acoustics(lua_State* L) {
    auto* a = audio_of(L);
    if (!a) {
        lua_pushnil(L);
        return 1;
    }
    const audio::AcousticState st = a->acoustics();
    lua_createtable(L, 0, 6);
    if (st.zone.is_null()) lua_pushnil(L);
    else push_entity(L, st.zone);
    lua_setfield(L, -2, "zone");
    lua_pushnumber(L, st.zone_weight);
    lua_setfield(L, -2, "zone_weight");
    lua_pushnumber(L, st.underwater);
    lua_setfield(L, -2, "underwater");
    lua_pushnumber(L, st.decay);
    lua_setfield(L, -2, "decay");
    lua_pushnumber(L, st.damping);
    lua_setfield(L, -2, "damping");
    lua_pushnumber(L, st.rays);
    lua_setfield(L, -2, "rays");
    lua_pushnumber(L, st.occluded);
    lua_setfield(L, -2, "occluded");
    return 1;
}

// ---- microphone (ADR-0393) ----
// Opt-in: nothing listens until audio.microphone_start. Only levels and a speaking flag reach
// scripts; samples are analysed and discarded inside the engine.

namespace {
void opt_float(lua_State* L, int idx, const char* key, float& out) {
    lua_getfield(L, idx, key);
    if (!lua_isnil(L, -1)) out = static_cast<float>(luaL_checknumber(L, -1));
    lua_pop(L, 1);
}
} // namespace

// audio.microphone_start({ margin_db=, min_db=, onset=, hangover=, floor_window=, highpass= }) -> ok, error
int audio_microphone_start(lua_State* L) {
    auto* a = audio_of(L);
    if (!a) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "no audio engine");
        return 2;
    }
    audio::MicrophoneOptions o;
    if (lua_istable(L, 1)) {
        opt_float(L, 1, "margin_db", o.detector.margin_db);
        opt_float(L, 1, "min_db", o.detector.min_db);
        opt_float(L, 1, "onset", o.detector.onset);
        opt_float(L, 1, "hangover", o.detector.hangover);
        opt_float(L, 1, "floor_window", o.detector.floor_window);
        opt_float(L, 1, "highpass", o.detector.highpass);
    }
    const Status st = a->microphone().start(o);
    if (!st.ok()) {
        // Keep the settings so samples fed by the host still use them.
        a->microphone().configure(o.detector);
        lua_pushboolean(L, 0);
        lua_pushstring(L, st.error().message.c_str());
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

// audio.microphone_stop()
int audio_microphone_stop(lua_State* L) {
    if (auto* a = audio_of(L)) a->microphone().stop();
    return 0;
}

// audio.microphone() -> { active, speaking, level_db, floor_db, speech_seconds, last_utterance_seconds,
//                         utterances } or nil without an audio engine
int audio_microphone(lua_State* L) {
    auto* a = audio_of(L);
    if (!a) {
        lua_pushnil(L);
        return 1;
    }
    const audio::MicrophoneState st = a->microphone().state();
    lua_createtable(L, 0, 7);
    lua_pushboolean(L, st.active);
    lua_setfield(L, -2, "active");
    lua_pushboolean(L, st.voice.speaking);
    lua_setfield(L, -2, "speaking");
    lua_pushnumber(L, st.voice.level_db);
    lua_setfield(L, -2, "level_db");
    lua_pushnumber(L, st.voice.floor_db);
    lua_setfield(L, -2, "floor_db");
    lua_pushnumber(L, st.voice.speech_seconds);
    lua_setfield(L, -2, "speech_seconds");
    lua_pushnumber(L, st.voice.last_utterance_seconds);
    lua_setfield(L, -2, "last_utterance_seconds");
    lua_pushnumber(L, st.voice.utterances);
    lua_setfield(L, -2, "utterances");
    return 1;
}

} // namespace gamut::script::detail
