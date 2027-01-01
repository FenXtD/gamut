// SPDX-License-Identifier: Apache-2.0
// Sound graphs (ADR-2512) played by the audio engine like any other clip.
#include "doctest.h"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/graph/sound_graph.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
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
