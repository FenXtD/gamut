// SPDX-License-Identifier: Apache-2.0
// Gamut audio: sound sources and a listener as scene components, mixed by miniaudio.
// - Clips are project assets (.wav, .ogg, .mp3, .flac, or .vsnd sound graphs synthesised when opened,
//   ADR-2512) addressed by asset-relative path. Short clips are decoded once and cached;
//   `stream` sources decode on the fly (music, ambience).
// - Every sound plays through one of the fixed buses below; each bus has its own volume and mute
//   and all of them feed Master. Bus volumes are per AudioEngine (game settings), not per scene.
// - Bus effects: each bus has an optional low-pass filter (2nd-order Butterworth, e.g. muffled
//   sound under water or behind a pause menu), and every bus except Master has a reverb send into
//   one shared stereo reverb that returns into Master (ADR-0273): early reflections, eight damped
//   comb filters per side and four all-pass diffusers in the Freeverb arrangement. Both are off by
//   default (a bypassed filter is not in the signal path; an unused reverb still runs on silence).
// - Spatial sources follow their entity's world transform and are attenuated/panned relative to
//   the active listener: the first enabled AudioListener, else the primary camera, else the origin.
// - The engine can run without an output device (`null_device`, or automatically when no device
//   opens): sounds still advance and `render()` pulls mixed frames, which is how tests and servers
//   run audio deterministically.
// - Voice management: entity sources and one-shots share a budget of `max_voices` real voices,
//   ranked by priority, then audibility (volume x bus gain x distance attenuation x the clip's
//   measured level, ADR-1235). Entity sources that lose, or that are inaudible (below -60 dB),
//   become virtual: silent and not mixed, but their playhead keeps advancing, so they resume in
//   place with a short fade-in when they win again. One-shots that lose are faded out (stolen). Every stop caused by the voice manager or
//   an instance limit fades over a few milliseconds instead of cutting (no clicks).
// - Acoustics (ADR-0096): sources with `occlusion` are traced against scene geometry (the segment
//   query physics installs, see gameplay/queries.hpp) from the listener; each surface between
//   them transmits a fraction of the energy per frequency band taken from its AcousticMaterial
//   (Steam Audio's material table), so walls attenuate and muffle (a per-voice low-pass). Optional
//   volumetric occlusion traces five rays across `occlusion_radius` for partial blocking. A
//   material with a `thickness` scales by the path through the collider (mass law, ADR-1352), and
//   2D (Box2D) colliders occlude like 3D ones.
//   ReverbZone boxes drive the reverb (decay, wet send, low-pass) from the listener's position with
//   a fade margin, and a listener under water (gameplay/water.hpp) muffles the world buses. All
//   acoustic changes are smoothed over time and layered on top of the user's bus settings.
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::audio {

class Microphone;

using scene::Entity;

enum class Bus : std::uint8_t { Master, Music, Sfx, Ui, Ambient, Voice };
inline constexpr std::size_t kBusCount = 6;
[[nodiscard]] std::string_view bus_name(Bus b) noexcept;
[[nodiscard]] std::optional<Bus> parse_bus(std::string_view name) noexcept;

enum class Attenuation : std::uint8_t { None, Inverse, Linear, Exponential };

struct AudioSourceComponent {
    std::string clip;              // asset-relative path, e.g. "audio/jump.wav"
    Bus bus{Bus::Sfx};
    float volume{1.0f};            // linear gain
    float pitch{1.0f};             // playback rate multiplier
    bool loop{false};
    bool play_on_start{true};      // start automatically when the source first appears
    bool stream{false};            // decode while playing instead of up front
    bool spatial{true};            // follow the entity and attenuate relative to the listener
    Attenuation attenuation{Attenuation::Inverse};
    float min_distance{1.0f};      // full volume inside this distance
    float max_distance{50.0f};     // no further attenuation beyond this distance
    float rolloff{1.0f};
    std::int32_t priority{128};    // 0..255, higher keeps a real voice when over the budget
    bool occlusion{false};         // trace geometry between listener and source (spatial only)
    float occlusion_radius{0.0f};  // > 0: five rays across this radius (partial occlusion)
    // Per-source filters (ADR-0390), in this order: high-pass, low-pass, drive. 0 turns each off.
    // A device heard in the room: a baby monitor is roughly highpass 300, lowpass 3400, distortion 0.3.
    float highpass{0.0f};          // Hz
    float lowpass{0.0f};           // Hz
    float distortion{0.0f};        // drive [0, 1], loudness-compensated soft clip
    // Binaural (ADR-0391, spatial only): a spherical-head model (time and level difference, head
    // shadow, near field) instead of level panning, for voices close to the listener's ears.
    bool binaural{false};
    friend bool operator==(const AudioSourceComponent&, const AudioSourceComponent&) = default;
};

struct AudioListenerComponent {
    bool enabled{true};
    friend bool operator==(const AudioListenerComponent&, const AudioListenerComponent&) = default;
};

// Sound transmission of a surface. Presets carry Steam Audio's per-band energy transmission
// coefficients (bands centred at 400 Hz, 2.5 kHz and 15 kHz); Custom uses `transmission`.
// Entities without the component (and without one on an ancestor) occlude as Generic.
enum class AcousticPreset : std::uint8_t { Generic, Brick, Concrete, Ceramic, Gravel, Carpet, Glass, Plaster, Wood, Metal, Rock, Custom };
struct AcousticMaterialComponent {
    AcousticPreset preset{AcousticPreset::Generic};
    math::Vec3 transmission{0.100f, 0.050f, 0.030f}; // energy fractions low/mid/high (Custom)
    // Thickness the transmission is given for (ADR-1352), metres. 0 = every surface counts once
    // whatever its thickness. > 0: occlusion measures how far each ray travels inside the collider
    // and scales the transmission by the mass law (double the thickness, a quarter of the energy:
    // 6 dB), so a thick wall blocks more than a thin sheet of the same material.
    float thickness{0.0f};
    friend bool operator==(const AcousticMaterialComponent&, const AcousticMaterialComponent&) = default;
};
// Energy transmission (low, mid, high) of a material, each in [0, 1].
[[nodiscard]] math::Vec3 acoustic_transmission(const AcousticMaterialComponent& m) noexcept;
// Transmission of `m` through `path` metres of it (ADR-1352): acoustic_transmission() scaled by
// (thickness / path)^2 and capped at 1; unchanged when m.thickness is 0 or `path` is not positive
// and finite.
[[nodiscard]] math::Vec3 acoustic_transmission(const AcousticMaterialComponent& m, float path) noexcept;

// A box (centred on the entity, `size` in its local space, so rotation and scale apply) that sets
// the reverb while the listener is inside, fading out over `fade` metres beyond the box. When zones
// overlap the highest priority wins, then the smallest box.
struct ReverbZoneComponent {
    bool enabled{true};
    math::Vec3 size{10.0f, 4.0f, 10.0f};
    float fade{2.0f};      // metres
    float decay{0.8f};     // reverb comb feedback, [0, 0.95]
    float damping{0.25f};  // high-frequency absorption of the tail, [0, 1]
    float wet{0.35f};      // reverb send for the Sfx, Ambient and Voice buses, [0, 1]
    float lowpass{0.0f};   // Hz on the same buses, 0 = none
    std::int32_t priority{0};
    // Impulse response clip (ADR-1297): while the listener is at least half inside (weight >= 0.5)
    // the shared reverb convolves with it instead of running the algorithmic one (decay and damping
    // then do not apply; wet and lowpass still do). Empty = the algorithmic reverb.
    std::string impulse;
    friend bool operator==(const ReverbZoneComponent&, const ReverbZoneComponent&) = default;
};

// Registers serializers/schemas for "AudioSource", "AudioListener", "AcousticMaterial" and
// "ReverbZone". Idempotent.
void register_components();

struct EngineOptions {
    fs::Path assets_root;          // clips resolve under this directory
    bool null_device{false};       // never open an output device
    std::uint32_t sample_rate{48000};
    std::uint32_t channels{2};
    std::uint32_t max_one_shots{64}; // oldest one-shot is faded out when exceeded
    std::uint32_t max_voices{96};    // real (mixed) voices; the rest are virtual or stolen
    // ADR-1235: rank voices by their clip's measured level too (loudest 50 ms of a decoded clip,
    // 1 = full-scale sine), so a quiet clip yields to a loud one at the same volume and priority
    // and a silent one goes virtual. Streamed clips count as 1.
    bool rank_by_clip_level{true};
    std::uint32_t max_occlusion_rays{64}; // per update, shared round-robin across occluded sources
    float occlusion_smoothing{0.08f};     // seconds (time constant) for occlusion changes
    float zone_smoothing{0.25f};          // seconds for reverb zone / underwater transitions
    bool underwater_filter{true};         // muffle world buses while the listener is under water
    float underwater_cutoff{600.0f};      // Hz
};

inline constexpr float kVoiceFadeMs = 10.0f;        // fade used when virtualising/stealing/resuming
inline constexpr float kInaudibleGain = 0.001f;     // -60 dB: entity sources below this go virtual

struct OneShot {
    Bus bus{Bus::Sfx};
    float volume{1.0f};
    float pitch{1.0f};
    std::optional<math::Vec3> position; // spatial when set
    std::int32_t priority{128};         // 0..255, see AudioSourceComponent::priority
    std::uint32_t max_instances{0};     // > 0: at most this many of this clip; the oldest fades out
    float highpass{0.0f};               // per-source filters (ADR-0390), see AudioSourceComponent
    float lowpass{0.0f};
    float distortion{0.0f};
    bool binaural{false};               // ADR-0391, with a position only
};

struct AudioStats {
    std::uint32_t voices{0};       // entity sources with a live sound
    std::uint32_t playing{0};      // of which currently playing (real or virtual)
    std::uint32_t real{0};         // voices being mixed (entity sources + one-shots)
    std::uint32_t virtual_voices{0}; // entity sources playing silently, waiting for a voice
    std::uint64_t stolen{0};       // one-shots faded out by the budget or instance limits (total)
    std::uint64_t virtualised{0};  // real -> virtual transitions (total)
    std::uint32_t one_shots{0};
    std::uint32_t clips_loaded{0}; // distinct clips opened so far
    std::uint32_t load_errors{0};
    bool device{false};            // an output device is open
    // ADR-0565: decoded (non-streamed) clips held by a voice, one-shot or preload, and their size.
    std::uint32_t resident_clips{0};
    std::uint64_t decoded_bytes{0};
    // ADR-1617: mixer profiling. Time spent mixing each block on the audio thread (or in
    // render() without a device): the last block, the mean and the peak since reset_mix_profile(),
    // in milliseconds, and `mix_load`, the last block's mix time over its play time (1 = the mixer
    // only just keeps up; above 1 the output glitches).
    std::uint64_t mix_blocks{0};
    std::uint64_t mix_frames{0};
    double mix_ms_last{0};
    double mix_ms_mean{0};
    double mix_ms_peak{0};
    double mix_load{0};
    double mix_load_peak{0};
};

// One decoded clip held in memory (AudioEngine::clip_memory, ADR-0565).
struct ClipMemory {
    std::string clip;
    std::uint64_t bytes{0};
};

// Result of the latest occlusion trace for one source (smoothed values as applied).
struct OcclusionState {
    float blocked{0};   // fraction of rays that hit geometry, [0, 1]
    float gain{1};      // linear gain applied to the voice
    float cutoff{0};    // per-voice low-pass in Hz, 0 = unfiltered
};

// What the acoustic layer currently applies (effective values, user settings combined with zones
// and water); the bus_* getters keep returning the user's own settings.
struct AcousticState {
    Entity zone;                         // dominant reverb zone (invalid when none)
    float zone_weight{0};                // smoothed, [0, 1]
    float underwater{0};                 // smoothed weight, [0, 1]
    float decay{0.7f};
    float damping{0.25f};
    std::array<float, kBusCount> send{};
    std::array<float, kBusCount> lowpass{}; // 0 = bypassed
    std::array<float, kBusCount> duck{1, 1, 1, 1, 1, 1}; // current ducking gain per bus (ADR-0281), 1 = none
    std::array<float, kBusCount> snapshot_gain{1, 1, 1, 1, 1, 1}; // combined snapshot volume (ADR-1238)
    std::uint32_t rays{0};               // occlusion rays traced in the latest update
    std::uint32_t occluded{0};           // sources currently attenuated by occlusion
};

// Sidechain ducking (ADR-0281): while any sound is audibly playing on `trigger`, the bus it is set
// on is turned down to `1 - depth` of its volume, reaching it with time constant `attack` seconds
// and recovering with `release` once the trigger bus is silent (e.g. music under dialogue).
struct DuckSettings {
    bool enabled{false};
    Bus trigger{Bus::Voice};
    float depth{0.5f};    // fraction removed, [0, 1] (0.5 is about -6 dB)
    float attack{0.08f};  // seconds
    float release{0.6f};  // seconds
    // Look-ahead (ADR-1234): sounds that start on `trigger` are held back this many seconds while
    // the ducking already begins, so a line of dialogue never starts over full-volume music.
    // 0 = off; at most kMaxDuckLookahead. Voices resumed from pause or virtualisation are not held.
    float lookahead{0.0f};
};
inline constexpr float kMaxDuckLookahead = 0.25f;

// Mix snapshots (ADR-1238), like FMOD's blending snapshots and Wwise states: a named set of bus
// changes that fades in and out on top of the mix (a pause menu muffling the world, a slow-motion
// moment, an interior). Every active snapshot applies at its current weight, and they combine in
// any order: volumes multiply (blended in decibels, so half way is half the dB change), the lowest
// low-pass cutoff wins and the highest reverb send wins. A snapshot can also move the shared
// reverb's decay and damping (ADR-1647): each pulls them from the mix's own value (after reverb
// zones) towards its target by its weight, and with several the strongest pull wins, so the order
// they started in does not matter. The user's bus and reverb settings are left alone, so
// bus_volume(), reverb_decay() and an options menu keep working while a snapshot plays.
struct BusSnapshot {
    float volume{1.0f};       // multiplies the bus volume, [0, 4]; 1 = no change
    float lowpass{0.0f};      // Hz; 0 = no change, else the bus is filtered at least this much
    float reverb_send{-1.0f}; // < 0 = no change, else the bus sends at least this much ([0, 1])
    friend bool operator==(const BusSnapshot&, const BusSnapshot&) = default;
};
struct MixSnapshot {
    std::array<BusSnapshot, kBusCount> buses{};
    float reverb_decay{-1.0f};   // < 0 = no change, else the tail decay to move to ([0, 0.95])
    float reverb_damping{-1.0f}; // < 0 = no change, else the tail damping to move to ([0, 1])
    friend bool operator==(const MixSnapshot&, const MixSnapshot&) = default;
};
struct SnapshotState {
    std::string name;
    float weight{0}; // current, [0, 1]
    float target{0}; // 1 while started, 0 while fading out
};

class AudioEngine {
public:
    static Result<std::unique_ptr<AudioEngine>> create(const EngineOptions& options = {});
    ~AudioEngine();
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    [[nodiscard]] bool has_device() const noexcept;
    // Opt-in microphone with voice activity detection (ADR-0393). Never opened unless a game
    // calls start(); with a null device or GAMUT_NO_AUDIO it refuses to open but still accepts
    // fed samples.
    [[nodiscard]] Microphone& microphone() noexcept;
    [[nodiscard]] const Microphone& microphone() const noexcept;
    [[nodiscard]] std::uint32_t sample_rate() const noexcept;
    [[nodiscard]] std::uint32_t channels() const noexcept;

    // Matches sounds to the scene's AudioSource components (start/stop/update/destroy), moves
    // spatial sounds and the listener, and reaps finished one-shots. Call once per frame.
    // `dt` (seconds) drives the acoustic smoothing.
    void update(scene::Scene& scene, float dt = 1.0f / 60.0f);
    // Stops and releases every sound (e.g. when a play session ends or the scene changes) and
    // turns the bus effects off (low-pass, reverb sends, ducking, decay back to 0.7): they belong to the
    // scene being left. Bus volumes and mutes (game settings) and clip caches are kept.
    void stop_all();

    // ---- entity sources ----
    Status play(scene::Scene& scene, Entity e); // (re)starts the entity's source from the beginning
    void stop(Entity e);
    void set_paused(Entity e, bool paused);
    [[nodiscard]] bool is_playing(Entity e) const;   // real or virtual
    // ADR-1608: a voice held by set_paused(e, true) (not stopped, not finished): set_paused(e,
    // false) resumes it where it was.
    [[nodiscard]] bool is_paused(Entity e) const;
    // ADR-1608: seconds into the entity's clip (virtual voices included); 0 without a voice.
    [[nodiscard]] double playback_seconds(Entity e) const;
    [[nodiscard]] bool is_virtual(Entity e) const;
    // ---- live sound graphs (ADR-2605) ----
    // A `.vsnd` with Parameter or Trigger nodes (or an Output duration of 0, endless) is synthesised
    // while it plays. These reach the entity's voice of it; false (nullopt) when the entity has no
    // such voice or the graph has no parameter / trigger of that name. Values take effect at the
    // next mixer block. A restart (play, a loop wrapping round, hot reload) forgets earlier fires;
    // play() and hot reload also reset the parameters to their defaults.
    bool set_sound_parameter(Entity e, std::string_view name, float value);
    [[nodiscard]] std::optional<float> sound_parameter(Entity e, std::string_view name) const;
    bool trigger_sound(Entity e, std::string_view name);
    [[nodiscard]] bool is_live_sound(Entity e) const;
    // ---- one-shots ----
    Status play_one_shot(std::string_view clip, const OneShot& options = {});
    // Decodes and caches a clip ahead of first use.
    Status preload(std::string_view clip);
    // Hot reload: forgets the decoded clip so the file is read again, and restarts entity
    // sources that were playing it (from the beginning, with the new data). One-shots already
    // playing finish with the old data. Returns the number of sources restarted.
    std::size_t reload_clip(std::string_view clip);

    // ---- buses (Master scales everything) ----
    void set_bus_volume(Bus b, float volume);
    [[nodiscard]] float bus_volume(Bus b) const;
    void set_bus_muted(Bus b, bool muted);
    [[nodiscard]] bool bus_muted(Bus b) const;
    // Low-pass cutoff in Hz; 0 (or anything at or above half the sample rate) bypasses the filter.
    void set_bus_lowpass(Bus b, float cutoff_hz);
    [[nodiscard]] float bus_lowpass(Bus b) const;
    // Fraction of the bus sent to the shared reverb, clamped to [0, 1]; ignored for Master.
    void set_bus_reverb_send(Bus b, float send);
    [[nodiscard]] float bus_reverb_send(Bus b) const;
    // Feedback of the reverb's comb filters, clamped to [0, 0.95]: higher rings longer.
    void set_reverb_decay(float decay);
    [[nodiscard]] float reverb_decay() const;
    // High-frequency damping of the reverb tail, clamped to [0, 1] (default 0.25): 0 rings bright,
    // 1 dark. Reset by stop_all like the other effects.
    void set_reverb_damping(float damping);
    [[nodiscard]] float reverb_damping() const;
    // Convolution reverb (ADR-1297): the shared reverb convolves with a recorded or generated impulse
    // response instead of running the algorithmic one, crossfading over 50 ms. The clip (.wav, .flac,
    // ...; mono or stereo, at most 10 s at 96 kHz) is decoded to stereo at the engine rate and scaled to
    // the algorithmic reverb's impulse energy, so the same send sounds about as loud. A zone with an
    // `impulse` overrides it while the listener is mostly inside. Empty = back to the algorithmic
    // reverb. stop_all clears it like the other effects.
    Status set_reverb_impulse(std::string_view clip);
    // The same from samples at `rate` (resampled linearly to the engine rate); `right` empty = mono.
    Status set_reverb_impulse(std::span<const float> left, std::span<const float> right, std::uint32_t rate);
    void clear_reverb_impulse();
    [[nodiscard]] std::string reverb_impulse() const; // the clip, empty for samples or none
    // True once the audio thread runs a convolution (any zone or user impulse), false for the algorithmic reverb.
    [[nodiscard]] bool reverb_convolving() const noexcept;

    // Ducks bus `target` while `d.trigger` plays (see DuckSettings); `d.enabled` false removes it.
    // Master cannot be ducked or trigger, and a bus cannot duck itself (ignored). Like the low-pass and
    // reverb sends, rules are scene effects: stop_all clears them and lifts any ducking in progress.
    void set_bus_ducking(Bus target, const DuckSettings& d);
    [[nodiscard]] DuckSettings bus_ducking(Bus target) const;

    // ---- mix snapshots (ADR-1238) ----
    // Defines or replaces a snapshot; an active one changes at once to the new values. Definitions
    // survive stop_all (the project mix defines them, see mix.hpp); active snapshots do not.
    void define_snapshot(std::string_view name, const MixSnapshot& snapshot);
    void remove_snapshot(std::string_view name); // also stops it at once
    [[nodiscard]] std::optional<MixSnapshot> snapshot(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> snapshot_names() const; // sorted
    // Fades a defined snapshot in over `fade` seconds (0 = at once); restarting one that is fading
    // out turns it back from where it is. False when no snapshot has that name.
    bool start_snapshot(std::string_view name, float fade = 0.5f);
    void stop_snapshot(std::string_view name, float fade = 0.5f);
    [[nodiscard]] float snapshot_weight(std::string_view name) const; // 0 when not active
    [[nodiscard]] std::vector<SnapshotState> active_snapshots() const; // in start order

    // Pulls mixed interleaved float frames (only without a device). Returns frames written.
    std::size_t render(float* out, std::size_t frames);

    [[nodiscard]] AudioStats stats() const;
    // Clears the mixer profile counters and peaks in stats() (ADR-1617).
    void reset_mix_profile() noexcept;
    // Decoded clips currently held, largest first (memory profiler, ADR-0565).
    [[nodiscard]] std::vector<ClipMemory> clip_memory() const;
    // ADR-1235: the level measured for a decoded clip once it has been opened (loudest 50 ms as
    // RMS x sqrt 2, so a full-scale sine is 1); nullopt for streamed or never-opened clips.
    [[nodiscard]] std::optional<float> clip_level(std::string_view clip) const;
    [[nodiscard]] AcousticState acoustics() const;
    // Occlusion of an entity source, or nullopt when it has no live voice or occlusion is off.
    [[nodiscard]] std::optional<OcclusionState> occlusion(Entity e) const;

    struct Impl;

private:
    explicit AudioEngine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Installs "audio.update" in Phase::PostUpdate (after scripts moved things) and binds the engine
// to the scene so scripts can reach it. The engine must outlive the simulation's use of it.
// "audio.update" is a parallel system (ADR-0502): it may run on a worker at the same time as
// other parallel PostUpdate systems (particles.update) whose access does not conflict.
void add_audio_systems(gameplay::Simulation& sim, AudioEngine& engine);
// The access audio.update declares to the scheduler.
[[nodiscard]] gameplay::SystemOptions audio_update_options();
[[nodiscard]] AudioEngine* engine_of(scene::Scene& scene);
void bind(scene::Scene& scene, AudioEngine* engine);

// True when GAMUT_NO_AUDIO is set to a non-empty value other than "0": apps then mix without
// opening an output device (CI, servers, silent runs).
[[nodiscard]] bool audio_disabled_by_env() noexcept;

// Encodes interleaved float samples (clamped to [-1, 1]) as a 16-bit PCM WAV file image, and
// writes one (tests, tools, procedurally generated sounds).
[[nodiscard]] std::vector<std::uint8_t> encode_wav(const float* interleaved, std::size_t frames, std::uint32_t channels,
                                                   std::uint32_t sample_rate);
Status write_wav(const fs::Path& path, const float* interleaved, std::size_t frames, std::uint32_t channels,
                 std::uint32_t sample_rate);

// Format of a decoded clip.
struct ClipInfo {
    std::uint32_t channels{0};
    std::uint32_t sample_rate{0};
    std::uint64_t frames{0};  // PCM frames actually decoded
};

// Decodes a clip file image (WAV, Ogg Vorbis, MP3, FLAC) from memory with the same decoders the
// engine plays it with, without an AudioEngine or output device. Fails with ParseError for data no
// decoder accepts or that decodes to nothing, and with LimitExceeded once more than `max_frames`
// frames come out. Used to validate clips before shipping and by the robustness fuzz suite. An
// endless sound graph (ADR-2605) is valid with 0 frames.
[[nodiscard]] Result<ClipInfo> inspect_clip(std::span<const std::uint8_t> bytes,
                                            std::uint64_t max_frames = 48000ull * 60 * 30);

// A clip decoded to mono float PCM (channels averaged), at its own sample rate.
struct MonoClip {
    std::uint32_t sample_rate{0};
    std::vector<float> samples;
};
// Decodes a clip file image like inspect_clip and mixes it down to mono, for analysis (voice
// lines feeding lip sync, ADR-0353). Same errors and frame limit as inspect_clip.
[[nodiscard]] Result<MonoClip> decode_clip_mono(std::span<const std::uint8_t> bytes,
                                                std::uint64_t max_frames = 48000ull * 60 * 10);

} // namespace gamut::audio
