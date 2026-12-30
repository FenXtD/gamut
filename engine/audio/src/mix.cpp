// SPDX-License-Identifier: Apache-2.0
#include "gamut/audio/mix.hpp"
#include "gamut/core/log.hpp"

#include <cctype>
#include <cmath>
#include <string>

namespace gamut::audio {
namespace {

using json::Value;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

Error bad(std::string message) { return make_error(ErrorCode::ParseError, "audio mix: " + std::move(message)); }

bool finite_in(float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; }

} // namespace

Mix capture_mix(const AudioEngine& e) {
    Mix m;
    for (std::size_t i = 0; i < kBusCount; ++i) {
        const auto b = static_cast<Bus>(i);
        BusMix& bm = m.buses[i];
        bm.volume = e.bus_volume(b);
        bm.muted = e.bus_muted(b);
        bm.lowpass = e.bus_lowpass(b);
        if (b != Bus::Master) {
            bm.reverb_send = e.bus_reverb_send(b);
            bm.duck = e.bus_ducking(b);
        }
    }
    m.reverb_decay = e.reverb_decay();
    m.reverb_damping = e.reverb_damping();
    m.reverb_impulse = e.reverb_impulse();
    for (const std::string& n : e.snapshot_names())
        if (auto snap = e.snapshot(n)) m.snapshots.emplace(n, *snap);
    return m;
}

void apply_mix(AudioEngine& e, const Mix& m) {
    for (std::size_t i = 0; i < kBusCount; ++i) {
        const auto b = static_cast<Bus>(i);
        const BusMix& bm = m.buses[i];
        e.set_bus_volume(b, bm.volume);
        e.set_bus_muted(b, bm.muted);
        e.set_bus_lowpass(b, bm.lowpass);
        if (b != Bus::Master) {
            e.set_bus_reverb_send(b, bm.reverb_send);
            e.set_bus_ducking(b, bm.duck);
        }
    }
    e.set_reverb_decay(m.reverb_decay);
    e.set_reverb_damping(m.reverb_damping);
    if (m.reverb_impulse.empty()) e.clear_reverb_impulse();
    else if (auto st = e.set_reverb_impulse(m.reverb_impulse); !st)
        GAMUT_LOG_WARN("audio", "mix reverb impulse: {}", st.error().message);
    for (const auto& [name, snap] : m.snapshots) e.define_snapshot(name, snap);
}

Value mix_to_json(const Mix& m) {
    const Mix def;
    const DuckSettings dd;
    Value buses = Value::object();
    for (std::size_t i = 0; i < kBusCount; ++i) {
        const BusMix& bm = m.buses[i];
        Value o = Value::object();
        if (bm.volume != 1.0f) o.set("volume", bm.volume);
        if (bm.muted) o.set("muted", true);
        if (bm.lowpass > 0.0f) o.set("lowpass", bm.lowpass);
        if (i != 0 && bm.reverb_send > 0.0f) o.set("reverb_send", bm.reverb_send);
        if (i != 0 && bm.duck.enabled) {
            Value d = Value::object();
            d.set("trigger", lower(bus_name(bm.duck.trigger)));
            if (bm.duck.depth != dd.depth) d.set("depth", bm.duck.depth);
            if (bm.duck.attack != dd.attack) d.set("attack", bm.duck.attack);
            if (bm.duck.release != dd.release) d.set("release", bm.duck.release);
            if (bm.duck.lookahead != dd.lookahead) d.set("lookahead", bm.duck.lookahead);
            o.set("duck", std::move(d));
        }
        if (!o.as_object().empty()) buses.set(lower(bus_name(static_cast<Bus>(i))), std::move(o));
    }
    Value v = Value::object();
    if (!buses.as_object().empty()) v.set("buses", std::move(buses));
    if (m.reverb_decay != def.reverb_decay || m.reverb_damping != def.reverb_damping || !m.reverb_impulse.empty()) {
        Value r = Value::object();
        r.set("decay", m.reverb_decay);
        r.set("damping", m.reverb_damping);
        if (!m.reverb_impulse.empty()) r.set("impulse", m.reverb_impulse);
        v.set("reverb", std::move(r));
    }
    if (!m.snapshots.empty()) {
        Value snaps = Value::object();
        for (const auto& [name, snap] : m.snapshots) {
            Value o = Value::object();
            for (std::size_t i = 0; i < kBusCount; ++i) {
                const BusSnapshot& b = snap.buses[i];
                Value bo = Value::object();
                if (b.volume != 1.0f) bo.set("volume", b.volume);
                if (b.lowpass > 0.0f) bo.set("lowpass", b.lowpass);
                if (i != 0 && b.reverb_send >= 0.0f) bo.set("reverb_send", b.reverb_send);
                if (!bo.as_object().empty()) o.set(lower(bus_name(static_cast<Bus>(i))), std::move(bo));
            }
            if (snap.reverb_decay >= 0.0f || snap.reverb_damping >= 0.0f) { // ADR-1647
                Value r = Value::object();
                if (snap.reverb_decay >= 0.0f) r.set("decay", snap.reverb_decay);
                if (snap.reverb_damping >= 0.0f) r.set("damping", snap.reverb_damping);
                o.set("reverb", std::move(r));
            }
            snaps.set(name, std::move(o));
        }
        v.set("snapshots", std::move(snaps));
    }
    return v;
}

Result<Mix> mix_from_json(const Value& v) {
    Mix m;
    if (v.is_null()) return m;
    if (!v.is_object()) return bad("must be an object");
    if (const Value* buses = v.find("buses")) {
        if (!buses->is_object()) return bad("buses must be an object");
        for (const auto& [key, o] : buses->as_object()) {
            const auto b = parse_bus(key);
            if (!b) return bad("unknown bus \"" + key + "\" (master, music, sfx, ui, ambient, voice)");
            if (!o.is_object()) return bad("buses." + key + " must be an object");
            BusMix& bm = m.buses[static_cast<std::size_t>(*b)];
            bm.volume = o["volume"].as_float(1.0f);
            if (!finite_in(bm.volume, 0.0f, 4.0f)) return bad("buses." + key + ".volume must be between 0 and 4");
            bm.muted = o["muted"].as_bool(false);
            bm.lowpass = o["lowpass"].as_float(0.0f);
            if (!finite_in(bm.lowpass, 0.0f, 48000.0f)) return bad("buses." + key + ".lowpass must be between 0 and 48000 Hz");
            bm.reverb_send = o["reverb_send"].as_float(0.0f);
            if (!finite_in(bm.reverb_send, 0.0f, 1.0f)) return bad("buses." + key + ".reverb_send must be between 0 and 1");
            if (const Value* d = o.find("duck")) {
                if (*b == Bus::Master) return bad("master cannot be ducked");
                if (!d->is_object()) return bad("buses." + key + ".duck must be an object");
                bm.duck.enabled = (*d)["enabled"].as_bool(true);
                const auto trig = parse_bus((*d)["trigger"].as_string_or("voice"));
                if (!trig || *trig == Bus::Master || *trig == *b)
                    return bad("buses." + key + ".duck.trigger must be another bus than master and itself");
                bm.duck.trigger = *trig;
                bm.duck.depth = (*d)["depth"].as_float(bm.duck.depth);
                bm.duck.attack = (*d)["attack"].as_float(bm.duck.attack);
                bm.duck.release = (*d)["release"].as_float(bm.duck.release);
                bm.duck.lookahead = (*d)["lookahead"].as_float(bm.duck.lookahead);
                if (!finite_in(bm.duck.depth, 0.0f, 1.0f) || !finite_in(bm.duck.attack, 0.0f, 10.0f) ||
                    !finite_in(bm.duck.release, 0.0f, 10.0f) || !finite_in(bm.duck.lookahead, 0.0f, kMaxDuckLookahead))
                    return bad("buses." + key + ".duck: depth 0..1, attack and release 0..10 s, lookahead 0..0.25 s");
            }
        }
    }
    if (const Value* r = v.find("reverb")) {
        if (!r->is_object()) return bad("reverb must be an object");
        m.reverb_decay = (*r)["decay"].as_float(m.reverb_decay);
        m.reverb_damping = (*r)["damping"].as_float(m.reverb_damping);
        if (const Value* imp = r->find("impulse")) {
            if (!imp->is_string()) return bad("reverb.impulse must be a clip path");
            m.reverb_impulse = imp->as_string();
        }
        if (!finite_in(m.reverb_decay, 0.0f, 0.95f) || !finite_in(m.reverb_damping, 0.0f, 1.0f))
            return bad("reverb: decay 0..0.95, damping 0..1");
    }
    if (const Value* snaps = v.find("snapshots")) {
        if (!snaps->is_object()) return bad("snapshots must be an object");
        for (const auto& [name, o] : snaps->as_object()) {
            if (name.empty()) return bad("a snapshot needs a name");
            if (!o.is_object()) return bad("snapshots." + name + " must be an object of buses");
            MixSnapshot snap;
            for (const auto& [key, bo] : o.as_object()) {
                if (key == "reverb") { // the shared reverb's tail (ADR-1647)
                    if (!bo.is_object()) return bad("snapshots." + name + ".reverb must be an object");
                    if (const Value* d = bo.find("decay")) {
                        snap.reverb_decay = d->as_float(-1.0f);
                        if (!finite_in(snap.reverb_decay, 0.0f, 0.95f)) return bad("snapshots." + name + ".reverb.decay must be between 0 and 0.95");
                    }
                    if (const Value* d = bo.find("damping")) {
                        snap.reverb_damping = d->as_float(-1.0f);
                        if (!finite_in(snap.reverb_damping, 0.0f, 1.0f)) return bad("snapshots." + name + ".reverb.damping must be between 0 and 1");
                    }
                    continue;
                }
                const auto b = parse_bus(key);
                if (!b) return bad("snapshots." + name + ": unknown bus \"" + key + "\"");
                if (!bo.is_object()) return bad("snapshots." + name + "." + key + " must be an object");
                BusSnapshot& bs = snap.buses[static_cast<std::size_t>(*b)];
                bs.volume = bo["volume"].as_float(1.0f);
                bs.lowpass = bo["lowpass"].as_float(0.0f);
                bs.reverb_send = bo["reverb_send"].as_float(-1.0f);
                if (!finite_in(bs.volume, 0.0f, 4.0f) || !finite_in(bs.lowpass, 0.0f, 48000.0f) ||
                    (bo.find("reverb_send") && !finite_in(bs.reverb_send, 0.0f, 1.0f)))
                    return bad("snapshots." + name + "." + key + ": volume 0..4, lowpass 0..48000 Hz, reverb_send 0..1");
                if (*b == Bus::Master && bo.find("reverb_send")) return bad("snapshots." + name + ": master has no reverb send");
            }
            m.snapshots.emplace(name, snap);
        }
    }
    return m;
}

} // namespace gamut::audio
