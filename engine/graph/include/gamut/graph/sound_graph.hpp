// SPDX-License-Identifier: Apache-2.0
// Sound graphs (ADR-2512).
//
// A `.vsnd` asset is a node graph (the shared document model with "domain": "sound") that
// describes a sound as a signal flow: oscillators, noise, envelopes, filters, a delay and drive,
// combined with math nodes into the left and right inputs of one Output node. The audio engine
// synthesises the graph into PCM when it opens the clip, so a `.vsnd` plays anywhere a `.wav`
// does (AudioSource, one-shots, preload, hot reload, spatialisation, buses). This is the
// MetaSounds / procedural sound-design idea in the engine's own graph editor, rendered offline
// (per clip open), not a live graph with parameters changed while it plays.
//
// Sample and Granular nodes (ADR-2601) play a recorded clip inside the graph. Their `clip` pin is
// a text literal naming the clip relative to the `.vsnd` file; render() asks a SoundSampleLoader
// for the decoded (mono) samples, so the graph module stays free of decoders. The audio engine
// passes a loader that decodes .wav/.ogg/.mp3/.flac through miniaudio.
//
// - Every pin is a Number: an audio-rate signal evaluated once per sample. Unlinked inputs use the
//   literal on the node, so a constant frequency is just a number in the node. The one exception
//   is the Text `clip` pin of the Sample and Granular nodes.
// - The Output node's `duration` (seconds, 0.01..30) and `seed` (for noise) must be literals; its
//   `right` input left unlinked and unset makes a mono sound.
// - compile_sound_graph checks the graph and turns it into a SoundProgram: a flat list of
//   instructions in dependency order with per-node state (oscillator phases, filter memories,
//   the delay line, noise generators). render() runs it for every sample; the same program, rate
//   and seed always give the same samples.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/graph/graph.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::graph {

inline constexpr std::string_view kSoundGraphExtension = ".vsnd";
inline constexpr std::string_view kSoundOutputNode = "snd.output";
inline constexpr std::size_t kMaxSoundInstructions = 1024;
inline constexpr double kMaxSoundSeconds = 30.0;
inline constexpr double kMaxSoundDelaySeconds = 2.0;
inline constexpr std::size_t kMaxSoundSamples = 16;   // distinct clips one graph may load
inline constexpr std::size_t kMaxSoundGrains = 64;    // grains sounding at once per Granular node

// Every sound node type, in palette order.
[[nodiscard]] std::span<const NodeDesc> sound_node_library();
[[nodiscard]] std::vector<GraphDiagnostic> validate_sound_graph(const ScriptGraph& graph);

// Synthesised samples, interleaved when stereo, clamped to [-1, 1].
struct RenderedSound {
    std::uint32_t sample_rate{0};
    std::uint32_t channels{1};
    std::vector<float> samples;
    float peak{0};             // largest |sample| before clamping
    std::uint64_t clipped{0};  // samples that were clamped
    [[nodiscard]] std::uint64_t frames() const noexcept { return channels ? samples.size() / channels : 0; }
};

// A decoded clip handed to render(): mono samples at `sample_rate`.
struct SoundSample {
    std::uint32_t sample_rate{0};
    std::vector<float> samples;
};
// Resolves a Sample/Granular node's `clip` text to decoded samples.
using SoundSampleLoader = std::function<Result<SoundSample>(std::string_view clip)>;

class SoundProgram {
public:
    struct Instr {
        std::uint16_t op{0};
        std::uint16_t dst{0};
        std::uint32_t node{0};  // graph node id (seeds noise)
        std::array<std::uint16_t, 6> src{};
        std::uint16_t sample{0xFFFF}; // index into sample_clips() (Sample and Granular)
    };
    // Synthesises the sound at `sample_rate` (8 000..192 000 Hz). A graph with Sample or Granular
    // nodes needs `loader`; without one (or when it fails) render() returns the error.
    [[nodiscard]] Result<RenderedSound> render(std::uint32_t sample_rate = 48000, const SoundSampleLoader& loader = {}) const;
    // The clip names the Sample and Granular nodes reference, without duplicates.
    [[nodiscard]] const std::vector<std::string>& sample_clips() const noexcept { return clips_; }
    [[nodiscard]] double duration() const noexcept { return duration_; }
    [[nodiscard]] std::uint32_t channels() const noexcept { return stereo_ ? 2u : 1u; }
    [[nodiscard]] std::size_t instruction_count() const noexcept { return code_.size(); }

private:
    friend class SoundCompiler;
    std::vector<Instr> code_;
    std::vector<float> constants_;
    std::vector<std::string> clips_;
    double duration_{1.0};
    std::uint64_t seed_{0};
    bool stereo_{false};
    std::uint16_t left_{0}, right_{0};
};

struct SoundGraphCompiled {
    std::shared_ptr<const SoundProgram> program; // null when there are errors
    std::vector<GraphDiagnostic> diagnostics;
    [[nodiscard]] bool ok() const noexcept { return program != nullptr; }
    [[nodiscard]] std::string error_text() const;
};

[[nodiscard]] SoundGraphCompiled compile_sound_graph(const ScriptGraph& graph);
// Parses `.vsnd` text and compiles it; errors name the first problem.
[[nodiscard]] Result<std::shared_ptr<const SoundProgram>> compile_sound_graph_text(std::string_view text);
// Parses, compiles and renders in one go (what the audio engine does when it opens a .vsnd).
[[nodiscard]] Result<RenderedSound> render_sound_graph_text(std::string_view text, std::uint32_t sample_rate = 48000,
                                                           const SoundSampleLoader& loader = {});

// A small starter: a laser "pew" (a saw sweeping down through a resonant low-pass, silent after 0.26 s).
[[nodiscard]] ScriptGraph starter_sound_graph();

} // namespace gamut::graph
