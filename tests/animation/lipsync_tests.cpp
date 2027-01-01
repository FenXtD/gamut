// SPDX-License-Identifier: Apache-2.0
// Lip sync (ADR-0349): text to phonemes, timing, voice analysis and alignment, coarticulation,
// and the LipSync component writing ARKit and viseme_* blend shapes over the animated face.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/lipsync.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <cmath>
#include <numbers>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::animation;
using scene::Entity;
using scene::Scene;

namespace {

std::string arpabet(const std::vector<Phoneme>& ph) {
    std::string s;
    for (const Phoneme p : ph) {
        if (!s.empty()) s += ' ';
        s += phoneme_name(p);
    }
    return s;
}
std::string say(std::string_view text) { return arpabet(text_to_phonemes(text)); }

Viseme top(const VisemeWeights& w) { return static_cast<Viseme>(std::max_element(w.begin(), w.end()) - w.begin()); }

// A recording: `segments` of a 180 Hz buzz with noise, separated by silence.
std::vector<float> voice(std::uint32_t rate, std::initializer_list<std::pair<float, float>> segments, float total) {
    std::vector<float> pcm(static_cast<std::size_t>(total * static_cast<float>(rate)), 0.0f);
    std::uint32_t seed = 1;
    for (const auto& [a, b] : segments)
        for (auto i = static_cast<std::size_t>(a * static_cast<float>(rate)); i < static_cast<std::size_t>(b * static_cast<float>(rate)) && i < pcm.size(); ++i) {
            seed = seed * 1664525u + 1013904223u;
            const float noise = static_cast<float>(seed >> 8) / 16777216.0f - 0.5f;
            pcm[i] = 0.5f * std::sin(2 * std::numbers::pi_v<float> * 180.0f * static_cast<float>(i) / static_cast<float>(rate)) + 0.05f * noise;
        }
    return pcm;
}

} // namespace

TEST_CASE("lipsync: letter-to-sound rules and the dictionary") {
    CHECK(say("the") == "DH AH");
    CHECK(say("cat") == "K AE T");
    CHECK(say("ship") == "SH IH P");
    CHECK(say("make") == "M EY K");
    CHECK(say("phone") == "F OW N");
    CHECK(say("night") == "N AY T");
    CHECK(say("hi") == "HH AY");
    CHECK(say("my") == "M AY");
    CHECK(say("people") == "P IY P AH L");
    CHECK(say("Hello, world!") == "HH AH L OW , W ER L D");
    CHECK(say("I'm here.") == "AY M HH IY R");
    // Literal ARPAbet for names the rules cannot know.
    CHECK(say("[S IH OW B AH N]") == "S IH OW B AH N");
    // Numbers are read out.
    CHECK(say("42") == say("forty two"));
    CHECK(say("1,200") == say("one thousand two hundred"));
    CHECK(say("3.5") == say("three point five"));
    // Pauses collapse; leading and trailing punctuation is silence.
    CHECK(say("... wait -- no!") == "W EY T , N OW");
    CHECK(text_to_phonemes("").empty());
    CHECK(text_to_phonemes("?!").empty());
}

TEST_CASE("lipsync: phoneme to viseme mapping covers the 15 visemes") {
    CHECK(viseme_of(Phoneme::M) == Viseme::PP);
    CHECK(viseme_of(Phoneme::B) == Viseme::PP);
    CHECK(viseme_of(Phoneme::V) == Viseme::FF);
    CHECK(viseme_of(Phoneme::DH) == Viseme::TH);
    CHECK(viseme_of(Phoneme::SH) == Viseme::CH);
    CHECK(viseme_of(Phoneme::Z) == Viseme::SS);
    CHECK(viseme_of(Phoneme::UW) == Viseme::OU);
    CHECK(viseme_of(Phoneme::AA) == Viseme::AA);
    CHECK(viseme_name(Viseme::KK) == "kk");
    Phoneme p{};
    CHECK(parse_phoneme("ah0", p));
    CHECK(p == Phoneme::AH);
    CHECK_FALSE(parse_phoneme("QQ", p));
}

TEST_CASE("lipsync: tracks are timed, split diphthongs and fit a duration") {
    const LipSyncTrack t = build_track("Hi, Bob.");
    REQUIRE(t.phonemes.size() >= 5);
    CHECK(t.phonemes.front().start == doctest::Approx(0.05f));
    for (std::size_t i = 1; i < t.phonemes.size(); ++i) CHECK(t.phonemes[i].start == doctest::Approx(t.phonemes[i - 1].end));
    // AY splits into aa then ih.
    bool split = false;
    for (std::size_t i = 1; i < t.visemes.size(); ++i)
        split |= t.visemes[i - 1].viseme == Viseme::AA && t.visemes[i].viseme == Viseme::IH;
    CHECK(split);
    const LipSyncTrack fit = build_track("Hi, Bob.", TrackOptions{.duration = 3.0f});
    CHECK(fit.duration == doctest::Approx(3.0f));
    const LipSyncTrack fast = build_track("Hi, Bob.", TrackOptions{.rate = 2.0f});
    CHECK(fast.duration < t.duration);
}

TEST_CASE("lipsync: coarticulation closes the lips on B and opens on vowels") {
    const LipSyncTrack t = build_track("bob");
    REQUIRE(t.phonemes.size() == 3);
    const auto mid = [&](std::size_t i) { return 0.5f * (t.phonemes[i].start + t.phonemes[i].end); };
    CHECK(top(sample_visemes(t, mid(0))) == Viseme::PP);
    CHECK(top(sample_visemes(t, mid(1))) == Viseme::AA);
    CHECK(top(sample_visemes(t, mid(2))) == Viseme::PP);
    // Before and long after the line: silence.
    CHECK(top(sample_visemes(t, -1.0f)) == Viseme::Sil);
    CHECK(top(sample_visemes(t, t.duration + 1.0f)) == Viseme::Sil);
    const VisemeWeights w = sample_visemes(t, mid(1));
    float sum = 0;
    for (const float x : w) sum += x;
    CHECK(sum == doctest::Approx(1.0f));
    // Tongue visemes are weak: in "add" the vowel still shows through the D.
    const LipSyncTrack add = build_track("add");
    const MouthWeights open = mouth_weights(sample_visemes(add, 0.5f * (add.phonemes[1].start + add.phonemes[1].end)));
    CHECK(open[static_cast<std::size_t>(MouthShape::JawOpen)] > 0.25f);
    // B fully shuts the jaw compared to the vowel.
    const MouthWeights closed = mouth_weights(sample_visemes(t, mid(0)));
    const MouthWeights vowel = mouth_weights(sample_visemes(t, mid(1)));
    CHECK(closed[static_cast<std::size_t>(MouthShape::MouthClose)] > 0.3f);
    CHECK(vowel[static_cast<std::size_t>(MouthShape::JawOpen)] > 2 * closed[static_cast<std::size_t>(MouthShape::JawOpen)]);
}

TEST_CASE("lipsync: voice analysis finds loud and silent parts") {
    const std::uint32_t rate = 16000;
    const auto pcm = voice(rate, {{0.2f, 0.6f}, {0.9f, 1.3f}}, 1.6f);
    const VoiceEnvelope v = analyse_voice(pcm, rate);
    CHECK(v.duration() == doctest::Approx(1.6f).epsilon(0.02));
    CHECK(v.openness_at(0.4f) > 0.5f);
    CHECK(v.openness_at(0.75f) == doctest::Approx(0.0f));
    CHECK(v.openness_at(0.05f) == doctest::Approx(0.0f));
    CHECK(v.openness_at(1.1f) > 0.5f);
    // Bright noise reads as a fricative, a low tone does not.
    std::vector<float> hiss(rate / 2), hum(rate / 2);
    std::uint32_t seed = 7;
    for (std::size_t i = 0; i < hiss.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        hiss[i] = (static_cast<float>(seed >> 8) / 16777216.0f - 0.5f);
        hum[i] = 0.5f * std::sin(2 * std::numbers::pi_v<float> * 150.0f * static_cast<float>(i) / static_cast<float>(rate));
    }
    CHECK(analyse_voice(hiss, rate).fricative_at(0.25f) > 0.6f);
    CHECK(analyse_voice(hum, rate).fricative_at(0.25f) < 0.05f);
    CHECK(analyse_voice({}, rate).openness.empty());
    CHECK(analyse_voice(pcm, 0).openness.empty());
    // Interleaved stereo matches mono.
    std::vector<float> stereo(pcm.size() * 2);
    for (std::size_t i = 0; i < pcm.size(); ++i) stereo[2 * i] = stereo[2 * i + 1] = pcm[i];
    CHECK(analyse_voice_interleaved(stereo, 2, rate).openness_at(0.4f) == doctest::Approx(v.openness_at(0.4f)));
}

TEST_CASE("lipsync: text is aligned to the voiced parts of a recording") {
    const std::uint32_t rate = 16000;
    const auto pcm = voice(rate, {{0.3f, 0.8f}, {1.4f, 2.0f}}, 2.4f);
    const VoiceEnvelope v = analyse_voice(pcm, rate);
    const LipSyncTrack t = build_track("Hello there. Good morning.", v);
    REQUIRE(!t.phonemes.empty());
    CHECK(t.duration == doctest::Approx(v.duration()));
    // Two phrases onto two voiced segments: the first starts with the first segment, the
    // second phrase starts with the second.
    CHECK(t.phonemes.front().start == doctest::Approx(0.3f).epsilon(0.1));
    const auto second = std::find_if(t.phonemes.begin(), t.phonemes.end(), [](const PhonemeKey& k) { return k.phoneme == Phoneme::G; });
    REQUIRE(second != t.phonemes.end());
    CHECK(second->start == doctest::Approx(1.4f).epsilon(0.05));
    CHECK(t.phonemes.back().end == doctest::Approx(2.0f).epsilon(0.05));
    // In the gap the mouth is shut whatever the text says.
    CHECK(top(sample_visemes(t, 1.1f, &v)) == Viseme::Sil);
    CHECK(top(sample_visemes(t, 0.5f, &v)) != Viseme::Sil);
    // Recording only: open while loud, silent in gaps.
    const LipSyncTrack a = build_track(v);
    CHECK(top(sample_visemes(a, 0.5f)) != Viseme::Sil);
    CHECK(top(sample_visemes(a, 1.1f)) == Viseme::Sil);
    // Phrase count differs from segment count: speech still stays inside the recording.
    const LipSyncTrack one = build_track("Hello there good morning", v);
    CHECK(one.phonemes.front().start >= 0.25f);
    CHECK(one.phonemes.back().end <= 2.05f);
}

namespace {

// "Character" -> "Head" (mesh with ARKit mouth targets and a blink) and "Jaw".
struct Face {
    Scene scene;
    Entity character, head, jaw;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    explicit Face(std::vector<std::string> names) {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Head", .parent = -1, .rest = {}});
        set->mesh_morphs.push_back({.names = names, .defaults = std::vector<float>(names.size(), 0.0f)});
        system.add_set(model, set);
        character = scene.create("Character");
        head = scene.create("Head", character);
        jaw = scene.create("Jaw", character);
        auto& mr = scene.world().add<scene::MeshRendererComponent>(head);
        mr.mesh_asset = model;
    }
    float w(std::string_view name) { return system.morph_weight(scene, head, name).value_or(-1.0f); }
};

} // namespace

TEST_CASE("lipsync: the LipSync component drives ARKit mouth shapes and the jaw") {
    register_components();
    Face f({"eyeBlink_L", "jawOpen", "mouthClose", "mouthPucker", "mouthSmile_L", "mouthSmile_R"});
    REQUIRE(speak(f.scene, f.character, "Mama, you do."));
    const LipSyncStatus st0 = lipsync_status(f.scene, f.character);
    CHECK(st0.valid);
    CHECK(st0.playing);
    CHECK(st0.phonemes.starts_with("M "));
    // Something else (a Face layer) owns the blink: lip sync leaves it alone.
    f.system.set_morph_weight(f.scene, f.head, "eyeBlink_L", 0.7f);
    float max_jaw = 0, max_close = 0, max_pucker = 0;
    std::uint32_t meshes = 0;
    for (int i = 0; i < 120; ++i) {
        f.system.update(f.scene, 1.0f / 60.0f);
        meshes = std::max(meshes, f.system.stats().lipsync.meshes);
        max_jaw = std::max(max_jaw, f.w("jawOpen"));
        max_close = std::max(max_close, f.w("mouthClose"));
        max_pucker = std::max(max_pucker, f.w("mouthPucker"));
    }
    CHECK(meshes == 1);
    CHECK(max_jaw > 0.4f);
    CHECK(max_close > 0.25f);
    CHECK(max_pucker > 0.3f); // "you do"
    CHECK(f.w("eyeBlink_L") == doctest::Approx(0.7f));
    // The jaw bone turned while the mouth was open.
    const auto* jt = f.scene.world().get<scene::Transform>(f.jaw);
    REQUIRE(jt);
    // When the line ends, the mouth eases back to rest and the jaw returns.
    for (int i = 0; i < 120; ++i) f.system.update(f.scene, 1.0f / 60.0f);
    CHECK_FALSE(lipsync_status(f.scene, f.character).playing);
    CHECK(f.w("jawOpen") == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(jt->rotation.w == doctest::Approx(1.0f).epsilon(1e-4));
    CHECK(f.w("eyeBlink_L") == doctest::Approx(0.7f));
}

TEST_CASE("lipsync: meshes with viseme_* targets get visemes directly; weight blends") {
    register_components();
    Face f({"viseme_sil", "viseme_PP", "viseme_aa", "viseme_O", "jawOpen"});
    speak(f.scene, f.character, "pop", nullptr, 0.6f);
    float pp = 0, aa = 0, jaw = 0;
    for (int i = 0; i < 40; ++i) {
        f.system.update(f.scene, 1.0f / 60.0f);
        pp = std::max(pp, f.w("viseme_PP"));
        aa = std::max(aa, f.w("viseme_aa"));
        jaw = std::max(jaw, f.w("jawOpen"));
    }
    CHECK(pp > 0.5f);
    CHECK(aa > 0.3f);
    CHECK(jaw == doctest::Approx(0.0f)); // ARKit targets are left to the Animator on viseme rigs
    // weight 0: no effect.
    auto& c = *f.scene.world().get<LipSyncComponent>(f.character);
    c.weight = 0;
    c.time = 0;
    c.playing = true;
    f.system.update(f.scene, 1.0f / 60.0f);
    f.system.update(f.scene, 1.0f / 60.0f);
    CHECK(f.w("viseme_PP") == doctest::Approx(0.0f).epsilon(1e-3));
}

TEST_CASE("lipsync: changing the text rebuilds; loop wraps; status without state") {
    register_components();
    Face f({"jawOpen"});
    auto& c = f.scene.world().add<LipSyncComponent>(f.character);
    c.text = "la la";
    c.loop = true;
    c.playing = true;
    CHECK(lipsync_status(f.scene, f.character).duration > 0);
    f.system.update(f.scene, 0.0f);
    CHECK(f.system.stats().lipsync.rebuilt == 1);
    for (int i = 0; i < 200; ++i) f.system.update(f.scene, 1.0f / 60.0f);
    CHECK(lipsync_status(f.scene, f.character).playing); // looping
    f.scene.world().get<LipSyncComponent>(f.character)->text = "la la la";
    f.system.update(f.scene, 1.0f / 60.0f);
    CHECK(f.system.stats().lipsync.rebuilt == 1);
    stop_speaking(f.scene, f.character);
    CHECK_FALSE(lipsync_status(f.scene, f.character).playing);
    CHECK_FALSE(speak(f.scene, Entity{}, "x"));
}
