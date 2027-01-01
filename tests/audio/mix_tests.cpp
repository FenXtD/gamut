// SPDX-License-Identifier: Apache-2.0
// Saved audio mixes (ADR-0458): JSON round trip, validation, and capture/apply on a real engine.
#include "doctest.h"
#include "gamut/audio/mix.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;

TEST_CASE("audio mix: default mix writes an empty object and reads back") {
    const audio::Mix def;
    const json::Value v = audio::mix_to_json(def);
    CHECK(v.is_object());
    CHECK(v.as_object().empty());
    auto back = audio::mix_from_json(v);
    REQUIRE(back.ok());
    CHECK(audio::mix_to_json(*back) == v);
    CHECK(audio::mix_from_json(json::Value{}).ok()); // a project without "audio"
}

TEST_CASE("audio mix: JSON round trip keeps every bus setting") {
    audio::Mix m;
    auto& music = m.buses[static_cast<std::size_t>(audio::Bus::Music)];
    music.volume = 0.5f;
    music.reverb_send = 0.25f;
    music.duck = {.enabled = true, .trigger = audio::Bus::Voice, .depth = 0.75f, .attack = 0.1f, .release = 1.0f, .lookahead = 0.05f};
    m.buses[static_cast<std::size_t>(audio::Bus::Ui)].muted = true;
    m.buses[static_cast<std::size_t>(audio::Bus::Ambient)].lowpass = 800.0f;
    m.reverb_decay = 0.5f;
    const json::Value v = audio::mix_to_json(m);
    CHECK(v["buses"]["music"]["duck"]["trigger"].as_string_or("") == "voice");
    auto back = audio::mix_from_json(v);
    REQUIRE(back.ok());
    const auto& bm = back->buses[static_cast<std::size_t>(audio::Bus::Music)];
    CHECK(bm.volume == doctest::Approx(0.5f));
    CHECK(bm.reverb_send == doctest::Approx(0.25f));
    CHECK(bm.duck.enabled);
    CHECK(bm.duck.trigger == audio::Bus::Voice);
    CHECK(bm.duck.depth == doctest::Approx(0.75f));
    CHECK(bm.duck.lookahead == doctest::Approx(0.05f)); // ADR-1234
    CHECK(back->buses[static_cast<std::size_t>(audio::Bus::Ui)].muted);
    CHECK(back->buses[static_cast<std::size_t>(audio::Bus::Ambient)].lowpass == doctest::Approx(800.0f));
    CHECK(back->reverb_decay == doctest::Approx(0.5f));
    CHECK(audio::mix_to_json(*back) == v);
}

TEST_CASE("audio mix: invalid mixes are rejected with a reason") {
    auto parse = [](std::string_view text) {
        auto v = json::parse(text);
        REQUIRE(v.ok());
        return audio::mix_from_json(*v);
    };
    CHECK_FALSE(parse(R"({"buses": {"drums": {}}})").ok());
    CHECK_FALSE(parse(R"({"buses": {"music": {"volume": -1}}})").ok());
    CHECK_FALSE(parse(R"({"buses": {"music": {"reverb_send": 2}}})").ok());
    CHECK_FALSE(parse(R"({"buses": {"master": {"duck": {"trigger": "voice"}}}})").ok());
    CHECK_FALSE(parse(R"({"buses": {"music": {"duck": {"trigger": "music"}}}})").ok());
    CHECK_FALSE(parse(R"({"reverb": {"decay": 1.5}})").ok());
    CHECK_FALSE(parse(R"({"buses": {"music": {"duck": {"trigger": "voice", "lookahead": 0.5}}}})").ok());
    CHECK(parse(R"({"buses": {"SFX": {"volume": 0.8}}})").ok()); // bus names are case-insensitive
}

TEST_CASE("audio mix: capture and apply on an engine, and stop_all only clears effects") {
    audio::EngineOptions o;
    o.null_device = true;
    auto a = audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    audio::Mix m;
    m.buses[static_cast<std::size_t>(audio::Bus::Music)].volume = 0.4f;
    m.buses[static_cast<std::size_t>(audio::Bus::Sfx)].reverb_send = 0.3f;
    m.buses[static_cast<std::size_t>(audio::Bus::Music)].duck = {.enabled = true, .trigger = audio::Bus::Voice};
    audio::apply_mix(**a, m);
    CHECK(audio::mix_to_json(audio::capture_mix(**a)) == audio::mix_to_json(m));

    (*a)->stop_all(); // a scene change: effects go, volumes stay
    const audio::Mix after = audio::capture_mix(**a);
    CHECK(after.buses[static_cast<std::size_t>(audio::Bus::Music)].volume == doctest::Approx(0.4f));
    CHECK(after.buses[static_cast<std::size_t>(audio::Bus::Sfx)].reverb_send == 0.0f);
    CHECK_FALSE(after.buses[static_cast<std::size_t>(audio::Bus::Music)].duck.enabled);
    audio::apply_mix(**a, m); // what the player does after stop_all
    CHECK(audio::mix_to_json(audio::capture_mix(**a)) == audio::mix_to_json(m));
}

TEST_CASE("audio mix: snapshots round-trip, validate and are defined by apply_mix (ADR-1238)") {
    audio::Mix m;
    audio::MixSnapshot pause;
    pause.buses[static_cast<std::size_t>(audio::Bus::Music)] = {.volume = 0.5f, .lowpass = 900.0f};
    pause.buses[static_cast<std::size_t>(audio::Bus::Sfx)] = {.volume = 0.0f, .reverb_send = 0.4f};
    m.snapshots.emplace("pause", pause);
    m.snapshots.emplace("empty", audio::MixSnapshot{});
    const json::Value v = audio::mix_to_json(m);
    CHECK(v["snapshots"]["pause"]["music"]["lowpass"].as_float(0) == doctest::Approx(900.0f));
    CHECK(v["snapshots"]["empty"].is_object());
    auto back = audio::mix_from_json(v);
    REQUIRE(back.ok());
    REQUIRE(back->snapshots.size() == 2);
    CHECK(back->snapshots.at("pause") == pause);
    CHECK(audio::mix_to_json(*back) == v);

    for (const char* bad : {R"({"snapshots": []})", R"({"snapshots": {"p": {"radio": {}}}})",
                            R"({"snapshots": {"p": {"music": {"volume": 5}}}})", R"({"snapshots": {"p": {"music": {"reverb_send": 2}}}})",
                            R"({"snapshots": {"p": {"master": {"reverb_send": 0.5}}}})"}) {
        CAPTURE(bad);
        auto j = json::parse(bad);
        REQUIRE(j.ok());
        CHECK_FALSE(audio::mix_from_json(*j).ok());
    }

    audio::EngineOptions o;
    o.null_device = true;
    auto e = audio::AudioEngine::create(o);
    REQUIRE(e.ok());
    audio::apply_mix(**e, *back);
    CHECK((*e)->snapshot_names() == std::vector<std::string>{"empty", "pause"});
    CHECK(audio::capture_mix(**e).snapshots == back->snapshots);
}

TEST_CASE("audio mix: a snapshot's reverb tail round-trips and validates (ADR-1647)") {
    audio::Mix m;
    audio::MixSnapshot cave;
    cave.reverb_decay = 0.9f;
    cave.reverb_damping = 0.6f;
    audio::MixSnapshot dry;
    dry.reverb_decay = 0.1f; // damping left alone
    m.snapshots.emplace("cave", cave);
    m.snapshots.emplace("dry", dry);
    const json::Value v = audio::mix_to_json(m);
    CHECK(v["snapshots"]["cave"]["reverb"]["decay"].as_float(0) == doctest::Approx(0.9f));
    CHECK(v["snapshots"]["dry"]["reverb"].find("damping") == nullptr);
    auto back = audio::mix_from_json(v);
    REQUIRE(back.ok());
    CHECK(back->snapshots.at("cave") == cave);
    CHECK(back->snapshots.at("dry") == dry);
    CHECK(audio::mix_to_json(*back) == v);
    for (const char* bad : {R"({"snapshots": {"p": {"reverb": 1}}})", R"({"snapshots": {"p": {"reverb": {"decay": 0.99}}}})",
                            R"({"snapshots": {"p": {"reverb": {"damping": -0.5}}}})"}) {
        CAPTURE(bad);
        auto j = json::parse(bad);
        REQUIRE(j.ok());
        CHECK_FALSE(audio::mix_from_json(*j).ok());
    }
}

TEST_CASE("audio mix: the reverb impulse round-trips and rejects a non-string (ADR-1297)") {
    audio::Mix m;
    m.reverb_impulse = "sfx/hall_ir.wav";
    const json::Value v = audio::mix_to_json(m);
    CHECK(v["reverb"]["impulse"].as_string_or("") == "sfx/hall_ir.wav");
    auto back = audio::mix_from_json(v);
    REQUIRE(back.ok());
    CHECK(back->reverb_impulse == "sfx/hall_ir.wav");
    CHECK(audio::mix_from_json(audio::mix_to_json(audio::Mix{}))->reverb_impulse.empty());
    auto bad = json::parse(R"({"reverb": {"impulse": 3}})");
    REQUIRE(bad.ok());
    CHECK_FALSE(audio::mix_from_json(*bad).ok());
}
