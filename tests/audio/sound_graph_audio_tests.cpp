// SPDX-License-Identifier: Apache-2.0
// Sound graphs (ADR-2512) played by the audio engine like any other clip.
#include "doctest.h"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/graph/sound_graph.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <vector>

using namespace gamut;
namespace sfs = std::filesystem;

namespace {

sfs::path temp_dir(const char* name) {
    const auto d = sfs::temp_directory_path() / (std::string("gamut_sndgraph_") + name);
    std::error_code ec;
    sfs::remove_all(d, ec);
    sfs::create_directories(d);
    return d;
}

// A mono sine graph of `seconds` at `amplitude`.
void write_sine_graph(const sfs::path& file, double seconds, double amplitude, double hz = 440.0) {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Sound;
    const auto sine = g.add_node("snd.sine", 0, 0);
    g.node(sine)->inputs.set("frequency", json::Value(hz));
    g.node(sine)->inputs.set("amplitude", json::Value(amplitude));
    const auto out = g.add_node(std::string(graph::kSoundOutputNode), 200, 0);
    g.node(out)->inputs.set("duration", json::Value(seconds));
    REQUIRE(g.connect(sine, "signal", out, "left"));
    std::ofstream(file, std::ios::binary) << graph::serialize_graph(g);
}

float mix_rms(audio::AudioEngine& a, std::size_t frames) {
    std::vector<float> buf(frames * 2);
    REQUIRE(a.render(buf.data(), frames) == frames);
    double e = 0;
    for (float x : buf) e += double(x) * x;
    return static_cast<float>(std::sqrt(e / double(buf.size())));
}

std::unique_ptr<audio::AudioEngine> make_engine(const sfs::path& root) {
    audio::EngineOptions o;
    o.assets_root = root;
    o.null_device = true;
    auto a = audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    return std::move(a).value();
}

} // namespace

TEST_CASE("sound graphs: a .vsnd source plays, ends, streams and is held as a decoded clip") {
    const auto dir = temp_dir("play");
    sfs::create_directories(dir / "sfx");
    write_sine_graph(dir / "sfx" / "tone.vsnd", 0.25, 0.5);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = s.create("Source");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "sfx/tone.vsnd";
    src.spatial = false;
    a->update(s);
    REQUIRE(a->is_playing(e));
    const float playing = mix_rms(*a, 4800);
    CHECK(playing > 0.2f); // a 0.5 sine is about 0.35 RMS
    CHECK(playing < 0.45f);
    CHECK(a->clip_level("sfx/tone.vsnd").value_or(0.0f) == doctest::Approx(0.5f).epsilon(0.05));
    (void)mix_rms(*a, 12000);
    a->update(s);
    CHECK_FALSE(a->is_playing(e));
    CHECK(mix_rms(*a, 4800) < 1e-4f);
    CHECK(a->stats().resident_clips >= 1);

    // Streamed: synthesised once per open and decoded as it plays.
    src.stream = true;
    REQUIRE(a->play(s, e).ok());
    a->update(s);
    CHECK(mix_rms(*a, 4800) > 0.2f);

    // One-shots and preload take the same path.
    REQUIRE(a->preload("sfx/tone.vsnd").ok());
    REQUIRE(a->play_one_shot("sfx/tone.vsnd").ok());
    CHECK(a->stats().one_shots == 1);
    a->stop_all();

    // inspect_clip and decode_clip_mono read sound graphs too (checks, lip sync).
    auto bytes = fs::read_binary(dir / "sfx" / "tone.vsnd");
    REQUIRE(bytes);
    auto info = audio::inspect_clip(*bytes);
    REQUIRE(info);
    CHECK(info->channels == 1);
    CHECK(info->sample_rate == 48000);
    CHECK(info->frames == 12000);
    auto mono = audio::decode_clip_mono(*bytes);
    REQUIRE(mono);
    CHECK(mono->samples.size() == 12000);
    CHECK_FALSE(audio::inspect_clip(*bytes, 1000));
    const std::string broken = R"({"format": "gamut.graph", "version": 1, "domain": "sound"})";
    CHECK_FALSE(audio::inspect_clip(std::span(reinterpret_cast<const std::uint8_t*>(broken.data()), broken.size())));
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("sound graphs: broken graphs are load errors and reload_clip re-synthesises a changed graph") {
    const auto dir = temp_dir("reload");
    {
        std::ofstream(dir / "bad.vsnd") << "{ \"format\": \"gamut.graph\", \"version\": 1, \"domain\": \"sound\", \"nodes\": [] }";
        std::ofstream(dir / "junk.vsnd") << "not a graph";
    }
    write_sine_graph(dir / "hum.vsnd", 2.0, 0.5, 110.0);
    auto a = make_engine(dir);
    CHECK_FALSE(a->play_one_shot("bad.vsnd").ok());
    CHECK_FALSE(a->play_one_shot("junk.vsnd").ok());
    CHECK_FALSE(a->play_one_shot("missing.vsnd").ok());
    CHECK(a->stats().load_errors >= 3);

    scene::Scene s;
    const auto e = s.create("Hum");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "hum.vsnd";
    src.spatial = false;
    src.loop = true;
    a->update(s);
    const float before = mix_rms(*a, 4800);
    CHECK(before > 0.2f);
    write_sine_graph(dir / "hum.vsnd", 2.0, 0.125, 110.0);
    CHECK(a->reload_clip("hum.vsnd") == 1);
    a->update(s);
    (void)mix_rms(*a, 960);
    CHECK(mix_rms(*a, 4800) == doctest::Approx(before * 0.25f).epsilon(0.1));
    a->stop_all();
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("sound graphs: a Sample node plays a clip next to the .vsnd (ADR-2601)") {
    const auto dir = temp_dir("sample");
    sfs::create_directories(dir / "sfx");
    std::vector<float> pcm(24000);
    for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<float>(0.5 * std::sin(6.283185307 * 330.0 * double(i) / 24000.0));
    REQUIRE(audio::write_wav(fs::Path((dir / "sfx" / "hum.wav").string()), pcm.data(), pcm.size(), 1, 24000).ok());

    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Sound;
    const auto smp = g.add_node("snd.sample", 0, 0);
    g.node(smp)->inputs.set("clip", json::Value(std::string("hum.wav")));
    const auto out = g.add_node(std::string(graph::kSoundOutputNode), 200, 0);
    g.node(out)->inputs.set("duration", json::Value(0.5));
    REQUIRE(g.connect(smp, "signal", out, "left"));
    std::ofstream(dir / "sfx" / "hum.vsnd", std::ios::binary) << graph::serialize_graph(g);
    // The same graph pointing at a clip that is not there fails to open instead of playing silence.
    g.node(smp)->inputs.set("clip", json::Value(std::string("gone.wav")));
    std::ofstream(dir / "sfx" / "gone.vsnd", std::ios::binary) << graph::serialize_graph(g);

    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = s.create("Source");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "sfx/hum.vsnd";
    src.spatial = false;
    a->update(s);
    REQUIRE(a->is_playing(e));
    const float level = mix_rms(*a, 4800);
    CHECK(level > 0.2f); // the 0.5 sine resampled from 24 kHz
    CHECK(level < 0.45f);
    CHECK_FALSE(a->preload("sfx/gone.vsnd").ok());
}

namespace {

// A live graph: sine(440) x parameter "level" (+ decay on trigger "hit" when `hit`), `seconds` long (0 = endless).
void write_live_graph(const sfs::path& file, double seconds, bool hit) {
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Sound;
    const auto sine = g.add_node("snd.sine", 0, 0);
    const auto level = g.add_node("snd.parameter", 0, 200);
    g.node(level)->inputs.set("name", json::Value(std::string("level")));
    g.node(level)->inputs.set("default", json::Value(0.0));
    g.node(level)->inputs.set("smooth", json::Value(0.0));
    const auto mul = g.add_node("snd.multiply", 200, 0);
    REQUIRE(g.connect(sine, "signal", mul, "a"));
    REQUIRE(g.connect(level, "value", mul, "b"));
    const auto out = g.add_node(std::string(graph::kSoundOutputNode), 600, 0);
    g.node(out)->inputs.set("duration", json::Value(seconds));
    if (hit) {
        const auto trig = g.add_node("snd.trigger", 0, 400);
        g.node(trig)->inputs.set("name", json::Value(std::string("hit")));
        const auto env = g.add_node("snd.decay", 200, 400);
        g.node(env)->inputs.set("time", json::Value(0.02));
        REQUIRE(g.connect(trig, "start", env, "start"));
        const auto both = g.add_node("snd.add", 400, 200);
        REQUIRE(g.connect(mul, "result", both, "a"));
        const auto tone = g.add_node("snd.sine", 200, 600);
        const auto hm = g.add_node("snd.multiply", 400, 400);
        REQUIRE(g.connect(tone, "signal", hm, "a"));
        REQUIRE(g.connect(env, "envelope", hm, "b"));
        REQUIRE(g.connect(hm, "result", both, "b"));
        REQUIRE(g.connect(both, "result", out, "left"));
    } else {
        REQUIRE(g.connect(mul, "result", out, "left"));
    }
    std::ofstream(file, std::ios::binary) << graph::serialize_graph(g);
}

} // namespace

TEST_CASE("sound graphs: live parameters and triggers change an AudioSource while it plays (ADR-2605)") {
    const auto dir = temp_dir("live");
    write_live_graph(dir / "engine.vsnd", 0.0, true);
    write_sine_graph(dir / "plain.vsnd", 0.25, 0.5);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = s.create("Engine");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "engine.vsnd";
    src.spatial = false;
    a->update(s);
    REQUIRE(a->is_playing(e));
    CHECK(a->is_live_sound(e));
    CHECK(a->sound_parameter(e, "level").value_or(-1.0f) == doctest::Approx(0.0f));
    CHECK(mix_rms(*a, 4800) < 1e-4f); // level 0, no hit yet

    CHECK(a->set_sound_parameter(e, "level", 0.5f));
    CHECK_FALSE(a->set_sound_parameter(e, "rpm", 1.0f));
    CHECK(a->sound_parameter(e, "level").value_or(0.0f) == doctest::Approx(0.5f));
    (void)mix_rms(*a, 1024); // the block that was already mixed
    const float half = mix_rms(*a, 4800);
    CHECK(half > 0.15f);
    CHECK(a->set_sound_parameter(e, "level", 0.0f));
    (void)mix_rms(*a, 1024);
    CHECK(mix_rms(*a, 4800) < 1e-3f);

    // A trigger plays the hit once; then it decays back to silence.
    CHECK(a->trigger_sound(e, "hit"));
    CHECK_FALSE(a->trigger_sound(e, "miss"));
    const float hit = mix_rms(*a, 2400);
    CHECK(hit > 0.05f);
    (void)mix_rms(*a, 9600);
    CHECK(mix_rms(*a, 4800) < 1e-3f);

    // Endless: still playing long after any clip would have ended.
    (void)mix_rms(*a, 48000 * 2);
    a->update(s);
    CHECK(a->is_playing(e));
    a->stop(e);
    CHECK_FALSE(a->is_playing(e));

    // A graph without live nodes is still a rendered clip; an endless one cannot be a one-shot.
    const auto p = s.create("Plain");
    auto& ps = s.world().add<audio::AudioSourceComponent>(p);
    ps.clip = "plain.vsnd";
    ps.spatial = false;
    a->update(s);
    REQUIRE(a->is_playing(p));
    CHECK_FALSE(a->is_live_sound(p));
    CHECK_FALSE(a->play_one_shot("engine.vsnd").ok());

    // Checks accept endless graphs with no length; analysis has nothing to read.
    const auto bytes = fs::read_binary(fs::Path(dir / "engine.vsnd"));
    REQUIRE(bytes);
    const auto info = audio::inspect_clip(*bytes);
    REQUIRE(info);
    CHECK(info->frames == 0);
    CHECK(info->channels == 1);
    CHECK_FALSE(audio::decode_clip_mono(*bytes));
}

TEST_CASE("sound graphs: finite live graphs end, loop and restart like clips (ADR-2605)") {
    const auto dir = temp_dir("live_finite");
    write_live_graph(dir / "blip.vsnd", 0.1, false);
    auto a = make_engine(dir);
    scene::Scene s;
    const auto e = s.create("Blip");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "blip.vsnd";
    src.spatial = false;
    a->update(s);
    REQUIRE(a->is_live_sound(e));
    CHECK(a->set_sound_parameter(e, "level", 1.0f));
    (void)mix_rms(*a, 48000 / 2);
    a->update(s);
    CHECK_FALSE(a->is_playing(e)); // 0.1 s long

    s.world().get<audio::AudioSourceComponent>(e)->loop = true;
    REQUIRE(a->play(s, e).ok());
    CHECK(a->set_sound_parameter(e, "level", 1.0f));
    (void)mix_rms(*a, 1024);
    const float looped = mix_rms(*a, 48000 / 2); // wraps round several times
    CHECK(looped > 0.5f);
    a->update(s);
    CHECK(a->is_playing(e));
    CHECK(a->play_one_shot("blip.vsnd").ok()); // finite: fine as a one-shot
}
