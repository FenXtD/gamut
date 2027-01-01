// SPDX-License-Identifier: Apache-2.0
#include "gamut/audio/audio.hpp"
#include "gamut/audio/microphone.hpp"

#include "acoustics.hpp"
#include "reverb.hpp"
#include "convolver.hpp"
#include "binaural.hpp"
#include "voice_fx.hpp"
#include "gamut/gameplay/queries.hpp"
#include "gamut/gameplay/water.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/graph/sound_graph.hpp"
#include "gamut/scene/reflect.hpp"

#include <miniaudio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamut::audio {

namespace {
constexpr std::array<std::string_view, kBusCount> kBusNames{"Master", "Music", "Sfx", "Ui", "Ambient", "Voice"};
} // namespace

std::string_view bus_name(Bus b) noexcept {
    const auto i = static_cast<std::size_t>(b);
    return i < kBusCount ? kBusNames[i] : std::string_view{"Sfx"};
}

std::optional<Bus> parse_bus(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kBusCount; ++i) {
        const auto n = kBusNames[i];
        if (n.size() == name.size() &&
            std::equal(n.begin(), n.end(), name.begin(), [](char a, char b) { return std::tolower(a) == std::tolower(b); }))
            return static_cast<Bus>(i);
    }
    return std::nullopt;
}

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<AudioSourceComponent>("AudioSource", "Audio")
            .field(&AudioSourceComponent::clip, "clip", {.tooltip = "Asset-relative path (.wav .ogg .mp3 .flac, or a .vsnd sound graph)", .hint = "audio"})
            .enumeration(&AudioSourceComponent::bus, "bus", {"master", "music", "sfx", "ui", "ambient", "voice"})
            .field(&AudioSourceComponent::volume, "volume", {.min = 0, .max = 4, .speed = 0.01f})
            .field(&AudioSourceComponent::pitch, "pitch", {.min = 0.05f, .max = 4, .speed = 0.01f})
            .field(&AudioSourceComponent::loop, "loop")
            .field(&AudioSourceComponent::play_on_start, "play_on_start")
            .field(&AudioSourceComponent::stream, "stream", {.tooltip = "Decode while playing (music, long ambience)", .advanced = true})
            .field(&AudioSourceComponent::spatial, "spatial", {.tooltip = "Position from the entity, attenuated relative to the listener"})
            .enumeration(&AudioSourceComponent::attenuation, "attenuation", {"none", "inverse", "linear", "exponential"})
            .field(&AudioSourceComponent::min_distance, "min_distance", {.min = 0.01f, .max = 1e5f, .speed = 0.05f})
            .field(&AudioSourceComponent::max_distance, "max_distance", {.min = 0.01f, .max = 1e6f, .speed = 0.1f})
            .field(&AudioSourceComponent::rolloff, "rolloff", {.min = 0, .max = 20, .speed = 0.01f, .advanced = true})
            .field(&AudioSourceComponent::priority, "priority",
                   {.min = 0, .max = 255, .tooltip = "0-255; higher keeps a real voice when more sounds play than the voice budget"})
            .field(&AudioSourceComponent::occlusion, "occlusion", {.tooltip = "Walls between listener and source attenuate and muffle it"})
            .field(&AudioSourceComponent::occlusion_radius, "occlusion_radius",
                   {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "> 0: five rays across this radius for partial occlusion"})
            .field(&AudioSourceComponent::highpass, "highpass",
                   {.min = 0, .max = 20000, .speed = 10, .tooltip = "Hz, 0 = none. Cuts the lows: a small speaker, a telephone"})
            .field(&AudioSourceComponent::lowpass, "lowpass",
                   {.min = 0, .max = 24000, .speed = 10, .tooltip = "Hz, 0 = none. Cuts the highs: a device, a muffled radio"})
            .field(&AudioSourceComponent::distortion, "distortion",
                   {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "Drive, 0-1: a cheap speaker overdriven; loudness is compensated"})
            .field(&AudioSourceComponent::binaural, "binaural",
                   {.tooltip = "Spatial: render through a head model (at the ear) instead of panning"})
            .commit();
        scene::Schema<AudioListenerComponent>("AudioListener", "Audio").field(&AudioListenerComponent::enabled, "enabled").commit();
        scene::Schema<AcousticMaterialComponent>("AcousticMaterial", "Audio")
            .enumeration(&AcousticMaterialComponent::preset, "preset",
                         {"generic", "brick", "concrete", "ceramic", "gravel", "carpet", "glass", "plaster", "wood", "metal", "rock",
                          "custom"})
            .field(&AcousticMaterialComponent::transmission, "transmission",
                   {.min = 0, .max = 1, .speed = 0.001f,
                    .tooltip = "Custom only: energy transmitted at 400 Hz / 2.5 kHz / 15 kHz (0-1)"})
            .field(&AcousticMaterialComponent::thickness, "thickness",
                   {.min = 0, .max = 100, .speed = 0.005f,
                    .tooltip = "> 0: metres the transmission is for; thicker paths through the collider block more (mass law)"})
            .commit();
        scene::Schema<ReverbZoneComponent>("ReverbZone", "Audio")
            .field(&ReverbZoneComponent::enabled, "enabled")
            .field(&ReverbZoneComponent::size, "size", {.min = 0, .max = 1e5f, .speed = 0.05f, .tooltip = "Box size in local space"})
            .field(&ReverbZoneComponent::fade, "fade", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Metres outside the box over which the zone fades"})
            .field(&ReverbZoneComponent::decay, "decay", {.min = 0, .max = 0.95f, .speed = 0.005f})
            .field(&ReverbZoneComponent::damping, "damping", {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "High-frequency absorption of the tail: 0 bright (tiles, stone), 1 dark (curtains, foliage)"})
            .field(&ReverbZoneComponent::wet, "wet", {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "Reverb send of the Sfx, Ambient and Voice buses"})
            .field(&ReverbZoneComponent::lowpass, "lowpass", {.min = 0, .max = 24000, .speed = 10, .tooltip = "Hz, 0 = none"})
            .field(&ReverbZoneComponent::priority, "priority", {.min = -1000, .max = 1000})
            .field(&ReverbZoneComponent::impulse, "impulse", {.tooltip = "Impulse response clip for a convolution reverb while the listener is mostly inside (empty = the algorithmic reverb)", .hint = "audio"})
            .commit();
    });
}

namespace {

// miniaudio node wrapping one source's filter chain (ADR-0390). `base` must stay the first member.
struct FxNode {
    ma_node_base base{};
    detail::VoiceFx dsp;
    detail::Binaural bin;            // ADR-0391, after the filters
    std::atomic<bool> bin_on{false};
};

void fx_process(ma_node* node, const float** in, ma_uint32* in_count, float** out, ma_uint32* out_count) {
    auto* n = static_cast<FxNode*>(node);
    const ma_uint32 frames = *out_count;
    if (in_count != nullptr) *in_count = frames;
    const ma_uint32 ch = ma_node_get_output_channels(node, 0);
    n->dsp.process(in != nullptr ? in[0] : nullptr, out[0], frames, ch);
    if (n->bin_on.load(std::memory_order_acquire)) n->bin.process(out[0], ch, out[0], ch, frames);
}

ma_node_vtable kFxVtable{fx_process, nullptr, 1, 1, MA_NODE_FLAG_ALLOW_NULL_INPUT};

struct Voice {
    std::unique_ptr<ma_sound> sound;
    std::string clip;
    bool stream{false};
    Bus bus{Bus::Sfx};
    std::uint64_t seen{0};
    std::int32_t priority{128};
    bool virt{false};             // logically playing, not mixed
    bool paused{false};           // held by set_paused (ADR-1608)
    ma_uint64 virt_cursor{0};     // sound frames at the moment it went virtual
    ma_uint64 virt_since{0};      // engine time (frames) at that moment
    // Occlusion (ADR-0096): sound -> lpf -> bus group while filtered.
    float base_volume{1.0f};      // component volume before occlusion
    bool occl{false};
    float occl_radius{0.0f};
    bool occl_traced{false};      // first trace snaps instead of smoothing
    float occl_blocked{0.0f};
    float occl_gain_target{1.0f}, occl_gain{1.0f};
    float occl_cut_target{detail::kNoFilterHz}, occl_cut{detail::kNoFilterHz}; // kNoFilterHz = none
    std::unique_ptr<ma_lpf_node> lpf;
    // Per-source filters (ADR-0390): sound -> fx -> (lpf ->) bus group, created on first use.
    std::unique_ptr<FxNode> fx;
    bool binaural{false};         // ADR-0391: spatial through the head model instead of panning
};

struct OneShotVoice {
    std::unique_ptr<ma_sound> sound;
    std::unique_ptr<FxNode> fx;   // per-source filters (ADR-0390) and binaural (ADR-0391)
    std::string clip;
    Bus bus{Bus::Sfx};
    std::int32_t priority{128};
    std::uint64_t order{0};
    bool dying{false};            // fading out; reaped once silent
    bool binaural{false};         // ADR-0391: re-aimed every update as the listener moves
};

// Restarts a sound that may have a fade-out stop scheduled (miniaudio keeps it otherwise).
void start_sound(ma_sound* s, bool fade_in) {
    ma_sound_reset_stop_time_and_fade(s);
    if (fade_in) ma_sound_set_fade_in_milliseconds(s, 0.0f, 1.0f, static_cast<ma_uint64>(kVoiceFadeMs));
    ma_sound_start(s);
}

// Playing, or started with a start time still ahead (ducking look-ahead, ADR-1234).
// ma_sound_is_playing reads the state at the engine's current time, so a sound scheduled to begin
// a few milliseconds from now would otherwise look stopped and be reaped or ignored.
bool sounding(const ma_sound* s) {
    if (ma_sound_is_playing(s)) return true;
    if (ma_node_get_state(s) != ma_node_state_started) return false;
    const ma_uint64 start = ma_node_get_state_time(s, ma_node_state_started);
    const ma_engine* engine = ma_sound_get_engine(s);
    return engine && start > ma_engine_get_time_in_pcm_frames(engine) && ma_node_get_state_time(s, ma_node_state_stopped) > start;
}

void fade_out(ma_sound* s) { ma_sound_stop_with_fade_in_milliseconds(s, static_cast<ma_uint64>(kVoiceFadeMs)); }

// miniaudio's distance models, evaluated on the CPU for voice ranking.
float distance_gain(const ma_sound* s, const ma_vec3f& listener, bool binaural = false) {
    if (!binaural && !ma_sound_is_spatialization_enabled(s)) return 1.0f;
    const ma_vec3f p = ma_sound_get_position(s);
    const float d = std::sqrt((p.x - listener.x) * (p.x - listener.x) + (p.y - listener.y) * (p.y - listener.y) +
                              (p.z - listener.z) * (p.z - listener.z));
    const float lo = std::max(1e-4f, ma_sound_get_min_distance(s));
    const float hi = std::max(lo, ma_sound_get_max_distance(s));
    const float r = ma_sound_get_rolloff(s);
    const float x = std::clamp(d, lo, hi);
    switch (ma_sound_get_attenuation_model(s)) {
    case ma_attenuation_model_none: return 1.0f;
    case ma_attenuation_model_linear: return hi > lo ? std::clamp(1.0f - r * (x - lo) / (hi - lo), 0.0f, 1.0f) : 1.0f;
    case ma_attenuation_model_exponential: return std::pow(x / lo, -r);
    default: return lo / (lo + r * (x - lo));
    }
}

ma_attenuation_model to_ma(Attenuation a) {
    switch (a) {
    case Attenuation::None: return ma_attenuation_model_none;
    case Attenuation::Linear: return ma_attenuation_model_linear;
    case Attenuation::Exponential: return ma_attenuation_model_exponential;
    default: return ma_attenuation_model_inverse;
    }
}

ma_vec3f world_pos(const math::Mat4& m) { return {m[3].x, m[3].y, m[3].z}; }

} // namespace

namespace {

// Resolves Sample and Granular clips (ADR-2601) relative to the .vsnd's folder: decoded to mono
// (packs first, then loose files); a clip may not be a sound graph itself.
graph::SoundSampleLoader clip_loader(fs::Path dir) {
    return [dir = std::move(dir)](std::string_view clip) -> Result<graph::SoundSample> {
        const fs::Path file = dir / fs::Path(std::string(clip));
        if (file.extension() == graph::kSoundGraphExtension)
            return make_error(ErrorCode::InvalidArgument, "a sound graph cannot play another sound graph as a clip");
        auto clip_bytes = fs::read_binary(file, 256ull << 20);
        if (!clip_bytes) return std::move(clip_bytes).error();
        auto mono = decode_clip_mono(*clip_bytes, 192000ull * 600);
        if (!mono) return std::move(mono).error();
        return graph::SoundSample{mono->sample_rate, std::move(mono->samples)};
    };
}

// A live sound graph voice (ADR-2605) as a miniaudio data source: the mixer pulls blocks from the
// SoundVoice, so parameters and triggers set by the game are heard at the next block.
struct GraphSource {
    ma_data_source_base base{}; // must be first: miniaudio casts ma_data_source* to it
    std::unique_ptr<graph::SoundVoice> voice;

    static GraphSource& self(ma_data_source* ds) { return *reinterpret_cast<GraphSource*>(ds); }
    static ma_result on_read(ma_data_source* ds, void* out, ma_uint64 frames, ma_uint64* read) {
        const std::size_t n = self(ds).voice->render(static_cast<float*>(out), static_cast<std::size_t>(frames));
        if (read) *read = n;
        return n == 0 && frames > 0 ? MA_AT_END : MA_SUCCESS;
    }
    static ma_result on_seek(ma_data_source* ds, ma_uint64 frame) {
        graph::SoundVoice& v = *self(ds).voice;
        v.restart();
        // Synthesis has no random access: seeking forward renders and drops the frames between.
        std::array<float, 2 * 512> scratch{};
        while (v.position() < frame && !v.finished()) {
            const auto step = static_cast<std::size_t>(std::min<ma_uint64>(frame - v.position(), 512));
            if (v.render(scratch.data(), step) == 0) break;
        }
        return MA_SUCCESS;
    }
    static ma_result on_format(ma_data_source* ds, ma_format* format, ma_uint32* channels, ma_uint32* rate, ma_channel* map,
                               size_t map_cap) {
        const graph::SoundVoice& v = *self(ds).voice;
        if (format) *format = ma_format_f32;
        if (channels) *channels = v.channels();
        if (rate) *rate = v.sample_rate();
        if (map) ma_channel_map_init_standard(ma_standard_channel_map_default, map, map_cap, v.channels());
        return MA_SUCCESS;
    }
    static ma_result on_cursor(ma_data_source* ds, ma_uint64* cursor) {
        if (cursor) *cursor = self(ds).voice->position();
        return MA_SUCCESS;
    }
    static ma_result on_length(ma_data_source* ds, ma_uint64* length) {
        const std::uint64_t n = self(ds).voice->length_frames();
        if (length) *length = n;
        return n ? MA_SUCCESS : MA_NOT_IMPLEMENTED; // endless
    }
};

const ma_data_source_vtable kGraphSourceVtable{GraphSource::on_read, GraphSource::on_seek, GraphSource::on_format,
                                               GraphSource::on_cursor, GraphSource::on_length, nullptr, 0};

} // namespace

// miniaudio VFS that serves clips from mounted packs (exported games) and falls back to the
// default stdio VFS for loose files. Packed clips are read into memory once per open; streamed
// music therefore streams from memory (decoding stays incremental). Sound graphs (`.vsnd`,
// ADR-2512) are synthesised at the engine rate when opened and served as an in-memory WAV.
struct PackVfs {
    ma_vfs_callbacks cb{}; // must be first: miniaudio casts ma_vfs* to ma_vfs_callbacks*
    ma_default_vfs fallback{};
    std::uint32_t sound_rate{48000}; // rate sound graphs are synthesised at (the engine's)

    struct File {
        bool memory{false};
        std::vector<std::uint8_t> data;
        std::size_t pos{0};
        ma_vfs_file inner{nullptr};
    };

    static PackVfs& self(ma_vfs* v) { return *reinterpret_cast<PackVfs*>(v); }

    static ma_result open_path(ma_vfs* v, const fs::Path& path, ma_uint32 mode, ma_vfs_file* out, const char* narrow,
                               const wchar_t* wide) {
        if (!out) return MA_INVALID_ARGS;
        *out = nullptr;
        auto f = std::make_unique<File>();
        if (path.extension() == graph::kSoundGraphExtension) {
            if (mode & MA_OPEN_MODE_WRITE) return MA_ACCESS_DENIED;
            auto wav = synthesise(path, self(v).sound_rate);
            if (!wav) {
                GAMUT_LOG_WARN("audio", "sound graph '{}': {}", path.generic_string(), wav.error().message);
                return wav.error().code == ErrorCode::NotFound ? MA_DOES_NOT_EXIST : MA_INVALID_FILE;
            }
            f->memory = true;
            f->data = std::move(wav).value();
        } else if (fs::is_virtual(path)) {
            if (mode & MA_OPEN_MODE_WRITE) return MA_ACCESS_DENIED;
            auto bytes = fs::read_binary(path, 1ull << 31);
            if (!bytes) return MA_DOES_NOT_EXIST;
            f->memory = true;
            f->data = std::move(bytes).value();
        } else {
            ma_vfs* fb = reinterpret_cast<ma_vfs*>(&self(v).fallback);
            const ma_result r = wide ? ma_vfs_open_w(fb, wide, mode, &f->inner) : ma_vfs_open(fb, narrow, mode, &f->inner);
            if (r != MA_SUCCESS) return r;
        }
        *out = f.release();
        return MA_SUCCESS;
    }
    static Result<std::vector<std::uint8_t>> synthesise(const fs::Path& path, std::uint32_t rate) {
        auto bytes = fs::read_binary(path, 16ull << 20);
        if (!bytes) return std::move(bytes).error();
        const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        // Sample and Granular nodes (ADR-2601) name clips relative to the .vsnd; they are decoded
        // to mono here (packs first, then loose files) and may not be sound graphs themselves.
        auto sound = graph::render_sound_graph_text(text, rate, clip_loader(path.parent_path()));
        if (!sound) return std::move(sound).error();
        return encode_wav(sound->samples.data(), sound->frames(), sound->channels, sound->sample_rate);
    }
    static ma_result on_open(ma_vfs* v, const char* p, ma_uint32 mode, ma_vfs_file* out) {
        if (!p) return MA_INVALID_ARGS;
        return open_path(v, fs::Path(p), mode, out, p, nullptr);
    }
    static ma_result on_open_w(ma_vfs* v, const wchar_t* p, ma_uint32 mode, ma_vfs_file* out) {
        if (!p) return MA_INVALID_ARGS;
        return open_path(v, fs::Path(p), mode, out, nullptr, p);
    }
    static ma_result on_close(ma_vfs* v, ma_vfs_file h) {
        std::unique_ptr<File> f(static_cast<File*>(h));
        if (f && !f->memory && f->inner) return ma_vfs_close(reinterpret_cast<ma_vfs*>(&self(v).fallback), f->inner);
        return MA_SUCCESS;
    }
    static ma_result on_read(ma_vfs* v, ma_vfs_file h, void* dst, size_t n, size_t* read) {
        File& f = *static_cast<File*>(h);
        if (!f.memory) return ma_vfs_read(reinterpret_cast<ma_vfs*>(&self(v).fallback), f.inner, dst, n, read);
        const std::size_t avail = f.pos < f.data.size() ? f.data.size() - f.pos : 0;
        const std::size_t count = std::min(avail, n);
        if (count) std::memcpy(dst, f.data.data() + f.pos, count);
        f.pos += count;
        if (read) *read = count;
        return count == 0 && n > 0 ? MA_AT_END : MA_SUCCESS;
    }
    static ma_result on_write(ma_vfs* v, ma_vfs_file h, const void* src, size_t n, size_t* written) {
        File& f = *static_cast<File*>(h);
        if (f.memory) return MA_ACCESS_DENIED;
        return ma_vfs_write(reinterpret_cast<ma_vfs*>(&self(v).fallback), f.inner, src, n, written);
    }
    static ma_result on_seek(ma_vfs* v, ma_vfs_file h, ma_int64 offset, ma_seek_origin origin) {
        File& f = *static_cast<File*>(h);
        if (!f.memory) return ma_vfs_seek(reinterpret_cast<ma_vfs*>(&self(v).fallback), f.inner, offset, origin);
        ma_int64 base = 0;
        if (origin == ma_seek_origin_current) base = static_cast<ma_int64>(f.pos);
        else if (origin == ma_seek_origin_end) base = static_cast<ma_int64>(f.data.size());
        const ma_int64 target = base + offset;
        if (target < 0 || target > static_cast<ma_int64>(f.data.size())) return MA_BAD_SEEK;
        f.pos = static_cast<std::size_t>(target);
        return MA_SUCCESS;
    }
    static ma_result on_tell(ma_vfs* v, ma_vfs_file h, ma_int64* cursor) {
        File& f = *static_cast<File*>(h);
        if (!f.memory) return ma_vfs_tell(reinterpret_cast<ma_vfs*>(&self(v).fallback), f.inner, cursor);
        if (cursor) *cursor = static_cast<ma_int64>(f.pos);
        return MA_SUCCESS;
    }
    static ma_result on_info(ma_vfs* v, ma_vfs_file h, ma_file_info* info) {
        File& f = *static_cast<File*>(h);
        if (!f.memory) return ma_vfs_info(reinterpret_cast<ma_vfs*>(&self(v).fallback), f.inner, info);
        if (info) info->sizeInBytes = f.data.size();
        return MA_SUCCESS;
    }

    PackVfs() {
        cb.onOpen = on_open;
        cb.onOpenW = on_open_w;
        cb.onClose = on_close;
        cb.onRead = on_read;
        cb.onWrite = on_write;
        cb.onSeek = on_seek;
        cb.onTell = on_tell;
        cb.onInfo = on_info;
        ma_default_vfs_init(&fallback, nullptr);
    }
};

constexpr float kDefaultDamping = 0.25f;

// miniaudio node wrapping the shared reverb. `base` must stay the first member: miniaudio treats
// the node pointer as an ma_node_base.
//
// Convolution (ADR-1297): the node runs either the algorithmic reverb (`active` null) or a
// convolver, and crossfades over kSwapFrames when the impulse changes. The main thread hands a
// prepared Convolver over under `swap_mutex`; the audio thread only ever try_locks it (never
// blocks), takes `pending` and gives back the one it finished fading out in `retired`, which the
// main thread frees. Nothing is allocated or freed on the audio thread.
struct ReverbNode {
    ma_node_base base{};
    detail::Reverb dsp;
    static constexpr std::uint32_t kSwapFrames = 2400; // 50 ms at 48 kHz
    static constexpr std::uint32_t kChunk = 1024;
    std::mutex swap_mutex;
    std::unique_ptr<detail::Convolver> pending; // guarded by swap_mutex
    bool has_pending{false};                    // guarded by swap_mutex; pending may be null (algorithmic)
    std::array<std::unique_ptr<detail::Convolver>, 4> retired; // guarded by swap_mutex
    // Audio thread only.
    std::unique_ptr<detail::Convolver> active, previous;
    bool fading{false};
    std::uint32_t fade_done{0};
    std::vector<float> scratch; // kChunk * channels, sized at init
    std::atomic<bool> convolving{false}; // what the audio thread runs now (for tests and the Studio)

    void take_pending() noexcept {
        std::unique_lock lock(swap_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        if (fading && fade_done >= kSwapFrames) { // hand the faded-out one back
            for (auto& slot : retired)
                if (!slot) {
                    slot = std::move(previous);
                    fading = false;
                    break;
                }
        }
        if (!has_pending || fading) return; // one crossfade at a time
        previous = std::move(active);
        active = std::move(pending);
        has_pending = false;
        fading = true;
        fade_done = 0;
        if (!active) dsp.clear(); // the algorithmic reverb comes back from silence
        convolving.store(active != nullptr, std::memory_order_relaxed);
    }

    void run(detail::Convolver* c, const float* in, float* out, std::uint32_t frames, std::uint32_t ch) noexcept {
        if (c) c->process(in, out, frames, ch);
        else dsp.process(in, out, frames, ch);
    }

    void process(const float* in, float* out, std::uint32_t frames, std::uint32_t ch) noexcept {
        take_pending();
        for (std::uint32_t done = 0; done < frames;) {
            const std::uint32_t n = std::min(frames - done, kChunk);
            const float* src = in ? in + static_cast<std::size_t>(done) * ch : nullptr;
            float* dst = out + static_cast<std::size_t>(done) * ch;
            const bool mixing = fading && fade_done < kSwapFrames && scratch.size() >= static_cast<std::size_t>(n) * ch;
            if (mixing) run(previous.get(), src, scratch.data(), n, ch); // before dst: src may alias it
            run(active.get(), src, dst, n, ch);
            if (mixing) {
                for (std::uint32_t f = 0; f < n; ++f) {
                    const float t = std::min(1.0f, static_cast<float>(fade_done + f) / kSwapFrames);
                    const float gi = std::sin(t * 1.5707963f), go = std::cos(t * 1.5707963f); // equal power
                    for (std::uint32_t c = 0; c < ch; ++c) {
                        const std::size_t i = static_cast<std::size_t>(f) * ch + c;
                        dst[i] = dst[i] * gi + scratch[i] * go;
                    }
                }
                fade_done += n;
            } else if (fading) {
                fade_done = kSwapFrames;
            }
            done += n;
        }
    }
};

void reverb_process(ma_node* node, const float** in, ma_uint32* in_count, float** out, ma_uint32* out_count) {
    auto* n = static_cast<ReverbNode*>(node);
    const ma_uint32 frames = *out_count; // same rate in and out: miniaudio passes equal counts
    if (in_count != nullptr) *in_count = frames;
    const float* src = in != nullptr ? in[0] : nullptr;
    n->process(src, out[0], frames, ma_node_get_output_channels(node, 0));
}

// Continuous processing keeps the tail ringing after every send has gone quiet; null input is
// silence.
ma_node_vtable kReverbVtable{reverb_process, nullptr, 1, 1, MA_NODE_FLAG_CONTINUOUS_PROCESSING | MA_NODE_FLAG_ALLOW_NULL_INPUT};

// Impulse responses are scaled to this mean energy per channel: the algorithmic reverb's
// impulse energy at its default decay (0.7) and damping, so swapping one for the other keeps
// roughly the same loudness at the same send (ADR-1297).
constexpr double kImpulseEnergy = 0.17;

// Mixer profile (ADR-1617), written by the audio thread and read by stats(). Times in ns.
struct MixProfile {
    std::atomic<std::uint64_t> blocks{0}, frames{0}, total_ns{0}, last_ns{0}, peak_ns{0};
    std::atomic<std::uint32_t> last_frames{0};
    std::atomic<double> peak_load{0};
    void record(std::uint64_t ns, std::uint32_t n, std::uint32_t rate) noexcept {
        blocks.fetch_add(1, std::memory_order_relaxed);
        frames.fetch_add(n, std::memory_order_relaxed);
        total_ns.fetch_add(ns, std::memory_order_relaxed);
        last_ns.store(ns, std::memory_order_relaxed);
        last_frames.store(n, std::memory_order_relaxed);
        std::uint64_t p = peak_ns.load(std::memory_order_relaxed);
        while (ns > p && !peak_ns.compare_exchange_weak(p, ns, std::memory_order_relaxed)) {}
        if (n > 0 && rate > 0) {
            const double load = static_cast<double>(ns) * 1e-9 * rate / n;
            double pl = peak_load.load(std::memory_order_relaxed);
            while (load > pl && !peak_load.compare_exchange_weak(pl, load, std::memory_order_relaxed)) {}
        }
    }
};

// Reads one block from the engine and times it.
static ma_uint64 timed_read(ma_engine* engine, MixProfile& prof, void* out, ma_uint64 frames) {
    const auto t0 = std::chrono::steady_clock::now();
    ma_uint64 read = 0;
    const ma_result r = ma_engine_read_pcm_frames(engine, out, frames, &read);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    if (r == MA_SUCCESS)
        prof.record(static_cast<std::uint64_t>(std::max<std::int64_t>(ns, 0)), static_cast<std::uint32_t>(frames), ma_engine_get_sample_rate(engine));
    return r == MA_SUCCESS ? read : 0;
}

struct AudioEngine::Impl {
    EngineOptions options;
    MixProfile mix; // ADR-1617
    Microphone mic; // ADR-0393: opened only on request
    PackVfs vfs; // outlives `engine` (uninitialized explicitly in ~AudioEngine)
    ma_engine engine{};
    bool engine_ok{false};
    bool device{false};
    std::array<ma_sound_group, kBusCount> groups{};
    std::array<bool, kBusCount> group_ok{};
    std::array<float, kBusCount> volume{};
    std::array<DuckSettings, kBusCount> duck_cfg{};                 // per target bus (ADR-0281)
    std::array<float, kBusCount> duck_gain{1, 1, 1, 1, 1, 1};       // smoothed, applied in apply_bus
    std::array<float, kBusCount> duck_applied{1, 1, 1, 1, 1, 1};
    // Mix snapshots (ADR-1238): definitions, the active ones in start order, and what they add up to.
    std::map<std::string, MixSnapshot, std::less<>> snapshot_defs;
    struct ActiveSnapshot {
        std::string name;
        float weight{0}, target{1}, rate{0}; // rate: weight per second (inf = at once)
    };
    std::vector<ActiveSnapshot> snaps;
    std::array<float, kBusCount> snap_gain{1, 1, 1, 1, 1, 1};
    std::array<float, kBusCount> snap_lowpass{};      // Hz, 0 = none
    std::array<float, kBusCount> snap_send{};
    // Shared reverb targets of the snapshots (ADR-1647): value and weight of the strongest pull.
    float snap_decay{0}, snap_decay_w{0}, snap_damping{0}, snap_damping_w{0};
    std::array<bool, kBusCount> muted{};
    // Effect graph per bus: group -> splitter; splitter out 0 -> (lpf ->) parent, out 1 ->
    // reverb input (Master has no send: the reverb returns into Master).
    std::array<ma_splitter_node, kBusCount> splitters{};
    std::array<ma_lpf_node, kBusCount> lpfs{};
    std::array<bool, kBusCount> fx_ok{};
    std::array<float, kBusCount> lowpass{};
    std::array<float, kBusCount> send{};
    // The shared reverb (ADR-0273): one custom node running detail::Reverb. Every bus send
    // attaches to its single input bus (miniaudio mixes them) and it returns into Master.
    ReverbNode reverb_node{};
    bool reverb_ok{false};
    float decay{0.7f};
    float damping{kDefaultDamping};
    std::unordered_map<Entity, Voice, ecs::EntityHash> voices;
    std::unordered_map<const ma_sound*, std::unique_ptr<GraphSource>> graph_sources; // live sound graphs (ADR-2605)
    std::unordered_set<Entity, ecs::EntityHash> autostarted;
    std::deque<OneShotVoice> one_shots;
    std::uint64_t one_shot_order{0};
    std::uint64_t stolen{0}, virtualised{0};
    std::unordered_set<std::string> loaded, failed;
    // Decoded size of each clip opened without streaming (memory profiler, ADR-0565): frames x
    // channels x bytes per sample of the resource manager's decoded format.
    std::unordered_map<std::string, std::uint64_t> decoded_bytes;
    // ADR-1235: loudest 50 ms of each decoded clip relative to a full-scale sine, measured once
    // when it is first opened. Voice ranking multiplies it in; streamed clips are not measured.
    std::unordered_map<std::string, float> clip_levels;
    std::uint32_t load_errors{0};
    std::uint64_t frame{0};

    // Acoustic layer (ADR-0096): user settings above (lowpass/send/decay) plus zones and water
    // give the effective values below, which are what the graph runs.
    struct Acoustics {
        Entity zone;
        float zone_w{0}, zone_decay{0.7f}, zone_wet{0}, zone_log_lp{0};
        float underwater{0};
        std::array<float, kBusCount> send{}, lowpass{};
        float decay{0.7f};
        float zone_damping{kDefaultDamping}, damping{kDefaultDamping};
        std::array<float, kBusCount> applied_send{}, applied_lowpass{};
        float applied_decay{0.7f}, applied_damping{kDefaultDamping};
        std::uint32_t rays{0}, occluded{0};
        std::uint64_t cursor{0}; // round-robin position (entity bits) for the ray budget
        std::string zone_impulse; // impulse of the dominant zone (ADR-1297), empty = none
    } ac;

    // Convolution reverb (ADR-1297). `impulse` is the user's (set_reverb_impulse), `running` what
    // was last handed to the reverb node (a zone's impulse wins while the listener is mostly in it).
    struct Impulse {
        std::vector<float> left, right;
    };
    std::string impulse;
    std::shared_ptr<const Impulse> impulse_samples; // set_reverb_impulse(samples)
    std::string running{};
    const Impulse* running_samples{nullptr};
    std::unordered_map<std::string, std::shared_ptr<const Impulse>> impulse_cache;
    std::unordered_set<std::string> impulse_failed;
    std::vector<gameplay::SegmentHit> hits; // scratch
    std::vector<gameplay::SegmentHit> back; // scratch: the reversed segment's hits (ADR-1352)

    std::unordered_map<std::string, std::unique_ptr<ma_sound>> preloaded; // holds cached clip data

    // Releases every playing sound (used by stop_all and the destructor). Preloads are kept.
    void release_all() {
        for (auto& [e, v] : voices) destroy(v);
        voices.clear();
        for (auto& s : one_shots) release(s);
        one_shots.clear();
    }

    float bus_gain(Bus b) const {
        const auto i = static_cast<std::size_t>(b);
        float g = muted[i] ? 0.0f : volume[i] * duck_gain[i] * snap_gain[i];
        if (i != 0) g *= muted[0] ? 0.0f : volume[0] * snap_gain[0];
        return g;
    }

    float audibility(const ma_sound* s, Bus b, const ma_vec3f& listener, bool binaural = false) const {
        return ma_sound_get_volume(s) * bus_gain(b) * distance_gain(s, listener, binaural);
    }

    // The clip's own level for ranking (ADR-1235): 1 for streamed or unmeasured clips.
    float clip_level(const std::string& clip) const {
        if (!options.rank_by_clip_level) return 1.0f;
        const auto it = clip_levels.find(clip);
        return it == clip_levels.end() ? 1.0f : it->second;
    }

    // Loudest 50 ms window of a decoded, not yet started sound, as RMS x sqrt(2) (a full-scale
    // sine reads 1), clamped to [0, 1]. Reads the sound's own data buffer and rewinds it.
    static float measure_level(ma_sound* s) {
        ma_data_source* ds = ma_sound_get_data_source(s);
        ma_format fmt = ma_format_unknown;
        ma_uint32 ch = 0, rate = 0;
        if (!ds || ma_data_source_get_data_format(ds, &fmt, &ch, &rate, nullptr, 0) != MA_SUCCESS || ch == 0 || rate == 0)
            return 1.0f;
        const ma_uint64 window = std::max<ma_uint64>(1, rate / 20);
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(window * ch * ma_get_bytes_per_sample(fmt)));
        std::vector<float> pcm(static_cast<std::size_t>(window * ch));
        double loudest = 0.0;
        for (;;) {
            ma_uint64 got = 0;
            const ma_result r = ma_data_source_read_pcm_frames(ds, raw.data(), window, &got);
            if (got == 0) break;
            const ma_uint64 n = got * ch;
            if (fmt == ma_format_f32) std::memcpy(pcm.data(), raw.data(), static_cast<std::size_t>(n * sizeof(float)));
            else ma_pcm_convert(pcm.data(), ma_format_f32, raw.data(), fmt, n, ma_dither_mode_none);
            double sum = 0.0;
            for (ma_uint64 i = 0; i < n; ++i) sum += static_cast<double>(pcm[i]) * pcm[i];
            // A short tail is judged over a full window, so a click cannot outrank a whole clip.
            loudest = std::max(loudest, sum / static_cast<double>(window * ch));
            if (r != MA_SUCCESS || got < window) break;
        }
        ma_data_source_seek_to_pcm_frame(ds, 0);
        return static_cast<float>(std::min(1.0, std::sqrt(2.0 * loudest)));
    }

    // Where a virtual voice's playhead is now, or nullopt once a non-looping clip has ended.
    std::optional<ma_uint64> virtual_cursor(const Voice& v) {
        ma_sound* s = v.sound.get();
        ma_uint32 rate = 0;
        ma_sound_get_data_format(s, nullptr, nullptr, &rate, nullptr, 0);
        const double engine_rate = ma_engine_get_sample_rate(&engine);
        const double elapsed = static_cast<double>(ma_engine_get_time_in_pcm_frames(&engine) - v.virt_since);
        const double scale = rate && engine_rate > 0 ? rate / engine_rate : 1.0;
        ma_uint64 cursor = v.virt_cursor + static_cast<ma_uint64>(elapsed * ma_sound_get_pitch(s) * scale);
        ma_uint64 length = 0;
        if (ma_sound_get_length_in_pcm_frames(s, &length) == MA_SUCCESS && length > 0 && cursor >= length) {
            if (!ma_sound_is_looping(s)) return std::nullopt;
            cursor %= length;
        }
        return cursor;
    }

    void make_virtual(Voice& v) {
        ma_sound* s = v.sound.get();
        ma_sound_get_cursor_in_pcm_frames(s, &v.virt_cursor);
        v.virt_since = ma_engine_get_time_in_pcm_frames(&engine);
        fade_out(s);
        v.virt = true;
        ++virtualised;
    }

    // Leaves the virtual state: resumes in place (fading in) or, when the clip ended meanwhile, stops.
    void make_real(Voice& v, bool resume) {
        if (!v.virt) return;
        v.virt = false;
        const auto cursor = virtual_cursor(v);
        ma_sound* s = v.sound.get();
        if (!cursor) {
            ma_sound_stop(s);
            ma_sound_seek_to_pcm_frame(s, 0);
            return;
        }
        ma_sound_seek_to_pcm_frame(s, *cursor);
        if (resume) start_sound(s, true);
        else ma_sound_stop(s);
    }

    [[nodiscard]] static bool live(const Voice& v) {
        return v.sound && (v.virt || (sounding(v.sound.get()) && !ma_sound_at_end(v.sound.get())));
    }

    // Ranks every playing voice and decides which ones are mixed (see the header).
    void arbitrate() {
        const ma_vec3f listener = ma_engine_listener_get_position(&engine, 0);
        struct Candidate {
            std::int32_t priority;
            float gain;
            std::uint64_t order;
            Voice* voice;
            OneShotVoice* shot;
        };
        std::vector<Candidate> c;
        c.reserve(voices.size() + one_shots.size());
        for (auto& [e, v] : voices) {
            if (!live(v)) continue;
            c.push_back({v.priority, audibility(v.sound.get(), v.bus, listener, v.binaural) * clip_level(v.clip), e.bits(), &v, nullptr});
        }
        for (auto& o : one_shots) {
            if (o.dying || !sounding(o.sound.get()) || ma_sound_at_end(o.sound.get())) continue;
            c.push_back({o.priority, audibility(o.sound.get(), o.bus, listener, o.binaural) * clip_level(o.clip), o.order, nullptr, &o});
        }
        std::sort(c.begin(), c.end(), [](const Candidate& a, const Candidate& b) {
            if (a.priority != b.priority) return a.priority > b.priority;
            const bool ha = a.gain >= kInaudibleGain, hb = b.gain >= kInaudibleGain;
            if (ha != hb) return ha;
            if (a.gain != b.gain) return a.gain > b.gain;
            return a.order < b.order;
        });
        const std::size_t budget = std::max<std::uint32_t>(1, options.max_voices);
        std::size_t real = 0;
        for (Candidate& k : c) {
            if (k.voice) {
                const bool win = real < budget && k.gain >= kInaudibleGain;
                if (win) {
                    ++real;
                    make_real(*k.voice, true);
                } else if (!k.voice->virt) {
                    make_virtual(*k.voice);
                }
            } else if (real < budget) {
                ++real; // one-shots are short: they play while they win, even when quiet
            } else {
                fade_out(k.shot->sound.get());
                k.shot->dying = true;
                ++stolen;
            }
        }
    }

    void apply_bus(Bus b) {
        const auto i = static_cast<std::size_t>(b);
        duck_applied[i] = duck_gain[i];
        if (group_ok[i]) ma_sound_group_set_volume(&groups[i], muted[i] ? 0.0f : volume[i] * duck_gain[i] * snap_gain[i]);
    }

    // Advances snapshot fades and recombines them (ADR-1238). Returns true when the result moved.
    bool update_snapshots(float dt) {
        bool moving = false;
        for (ActiveSnapshot& a : snaps) {
            if (a.weight == a.target) continue;
            const float step = std::isinf(a.rate) ? 1.0f : a.rate * dt;
            a.weight = a.target > a.weight ? std::min(a.target, a.weight + step) : std::max(a.target, a.weight - step);
            moving = true;
        }
        std::erase_if(snaps, [](const ActiveSnapshot& a) { return a.target == 0.0f && a.weight == 0.0f; });
        return moving && combine_snapshots();
    }

    bool combine_snapshots() {
        const float none = std::log2(detail::kNoFilterHz);
        std::array<float, kBusCount> gain{}, lp{}, send_min{};
        for (std::size_t i = 0; i < kBusCount; ++i) {
            double db = 0.0;
            bool silent = false;
            float lp_log = none, sm = 0.0f;
            for (const ActiveSnapshot& a : snaps) {
                const auto it = snapshot_defs.find(a.name);
                if (it == snapshot_defs.end() || a.weight <= 0.0f) continue;
                const BusSnapshot& b = it->second.buses[i];
                if (b.volume <= 0.0f && a.weight >= 1.0f) silent = true;
                db += static_cast<double>(a.weight) * std::max(-80.0, 20.0 * std::log10(std::max(b.volume, 1e-6f)));
                if (b.lowpass > 0.0f) lp_log = std::min(lp_log, none + (std::log2(std::max(20.0f, b.lowpass)) - none) * a.weight);
                if (b.reverb_send >= 0.0f) sm = std::max(sm, a.weight * b.reverb_send);
            }
            gain[i] = silent ? 0.0f : static_cast<float>(std::pow(10.0, db / 20.0));
            lp[i] = lp_log >= none - 1e-4f ? 0.0f : std::exp2(lp_log);
            send_min[i] = i == 0 ? 0.0f : sm;
        }
        // Reverb (ADR-1647): the heaviest weight wins; at equal weight the longer, darker tail.
        float dv = 0, dw = 0, mv = 0, mw = 0;
        for (const ActiveSnapshot& a : snaps) {
            const auto it = snapshot_defs.find(a.name);
            if (it == snapshot_defs.end() || a.weight <= 0.0f) continue;
            const MixSnapshot& m = it->second;
            if (m.reverb_decay >= 0.0f && (a.weight > dw || (a.weight == dw && m.reverb_decay > dv))) dv = m.reverb_decay, dw = a.weight;
            if (m.reverb_damping >= 0.0f && (a.weight > mw || (a.weight == mw && m.reverb_damping > mv)))
                mv = m.reverb_damping, mw = a.weight;
        }
        const bool reverb_same = dv == snap_decay && dw == snap_decay_w && mv == snap_damping && mw == snap_damping_w;
        if (gain == snap_gain && lp == snap_lowpass && send_min == snap_send && reverb_same) return false;
        const bool gain_moved = gain != snap_gain;
        snap_gain = gain, snap_lowpass = lp, snap_send = send_min;
        snap_decay = dv, snap_decay_w = dw, snap_damping = mv, snap_damping_w = mw;
        if (gain_moved)
            for (std::size_t i = 0; i < kBusCount; ++i) apply_bus(static_cast<Bus>(i));
        return true;
    }

    // Ducking look-ahead (ADR-1234): sounds started on a bus that triggers ducking with a
    // look-ahead begin that much later, so the ducked bus is already on its way down when they
    // become audible. The longest look-ahead of the rules the bus triggers wins.
    [[nodiscard]] ma_uint64 trigger_delay_frames(Bus b) const {
        float secs = 0.0f;
        for (std::size_t i = 1; i < kBusCount; ++i)
            if (duck_cfg[i].enabled && duck_cfg[i].trigger == b && duck_cfg[i].depth > 0.0f) secs = std::max(secs, duck_cfg[i].lookahead);
        return static_cast<ma_uint64>(static_cast<double>(secs) * ma_engine_get_sample_rate(&engine) + 0.5);
    }

    void delay_start(ma_sound* s, Bus b) {
        if (const ma_uint64 d = trigger_delay_frames(b); d > 0)
            ma_sound_set_start_time_in_pcm_frames(s, ma_engine_get_time_in_pcm_frames(&engine) + d);
    }

    // Sidechain ducking (ADR-0281): a bus with a rule follows 1 - depth while any voice or one-shot
    // is audibly playing on its trigger bus (virtual, paused and silent voices and a muted trigger
    // bus do not count).
    void update_ducking(float dt) {
        std::array<bool, kBusCount> active{};
        for (const auto& [e, v] : voices)
            if (!v.virt && v.sound && sounding(v.sound.get()) && ma_sound_get_volume(v.sound.get()) > 0.0f)
                active[static_cast<std::size_t>(v.bus)] = true;
        for (const auto& o : one_shots)
            if (!o.dying && sounding(o.sound.get()) && ma_sound_get_volume(o.sound.get()) > 0.0f)
                active[static_cast<std::size_t>(o.bus)] = true;
        for (std::size_t i = 1; i < kBusCount; ++i) {
            const DuckSettings& d = duck_cfg[i];
            // A muted or silent trigger bus (the player turned voices off) does not duck.
            const bool on = d.enabled && active[static_cast<std::size_t>(d.trigger)] && bus_gain(d.trigger) > 0.0f;
            const float goal = on ? 1.0f - d.depth : 1.0f;
            float& g = duck_gain[i];
            if (g == goal) continue;
            g += (goal - g) * detail::smoothing(dt, goal < g ? d.attack : d.release);
            if (std::abs(goal - g) < 1e-3f) g = goal;
            // Small steps are batched; landing on the goal always applies.
            if (std::abs(g - duck_applied[i]) > 0.005f || g == goal) apply_bus(static_cast<Bus>(i));
        }
    }

    ma_node* bus_parent(std::size_t i) {
        return i == 0 ? ma_engine_get_endpoint(&engine) : static_cast<ma_node*>(&groups[0]);
    }

    // Routes the bus's dry path through its low-pass filter when one is set.
    void apply_lowpass(std::size_t i) {
        if (!fx_ok[i]) return;
        const auto rate = ma_engine_get_sample_rate(&engine);
        const float hz = ac.lowpass[i];
        ac.applied_lowpass[i] = hz;
        if (hz > 0.0f && hz < 0.5f * static_cast<float>(rate)) {
            const ma_lpf_config c = ma_lpf_config_init(ma_format_f32, ma_engine_get_channels(&engine), rate, hz, 2);
            ma_lpf_node_reinit(&c, &lpfs[i]);
            ma_node_attach_output_bus(&splitters[i], 0, &lpfs[i], 0);
        } else {
            ma_node_attach_output_bus(&splitters[i], 0, bus_parent(i), 0);
        }
    }

    void apply_send(std::size_t i) {
        if (!fx_ok[i] || i == 0 || !reverb_ok) return;
        ac.applied_send[i] = ac.send[i];
        ma_node_set_output_bus_volume(&splitters[i], 1, ac.send[i]);
        if (ac.send[i] > 0.0f) ma_node_attach_output_bus(&splitters[i], 1, &reverb_node, 0);
        else ma_node_detach_output_bus(&splitters[i], 1);
    }

    // Builds the per-bus splitters/filters and the shared reverb. Failure leaves effects off
    // (sound still plays through the groups' default routing).
    void init_effects() {
        ma_node_graph* graph = ma_engine_get_node_graph(&engine);
        const ma_uint32 ch = ma_engine_get_channels(&engine);
        const ma_uint32 rate = ma_engine_get_sample_rate(&engine);
        if (reverb_node.dsp.init(rate)) {
            reverb_node.scratch.assign(static_cast<std::size_t>(ReverbNode::kChunk) * ch, 0.0f);
            reverb_node.dsp.set_decay(decay);
            reverb_node.dsp.set_damping(damping);
            ma_node_config nc = ma_node_config_init();
            nc.vtable = &kReverbVtable;
            nc.pInputChannels = &ch;
            nc.pOutputChannels = &ch;
            reverb_ok = ma_node_init(graph, &nc, nullptr, &reverb_node) == MA_SUCCESS;
            if (reverb_ok) ma_node_attach_output_bus(&reverb_node, 0, &groups[0], 0);
        }
        for (std::size_t i = 0; i < kBusCount; ++i) {
            const ma_splitter_node_config sc = ma_splitter_node_config_init(ch);
            if (ma_splitter_node_init(graph, &sc, nullptr, &splitters[i]) != MA_SUCCESS) continue;
            const ma_lpf_node_config lc = ma_lpf_node_config_init(ch, rate, 0.25 * rate, 2);
            if (ma_lpf_node_init(graph, &lc, nullptr, &lpfs[i]) != MA_SUCCESS) {
                ma_splitter_node_uninit(&splitters[i], nullptr);
                continue;
            }
            fx_ok[i] = true;
            ma_node_attach_output_bus(&lpfs[i], 0, bus_parent(i), 0);
            ma_node_detach_output_bus(&splitters[i], 1);
            apply_lowpass(i);
            ma_node_attach_output_bus(&groups[i], 0, &splitters[i], 0);
        }
    }

    void uninit_effects() {
        for (std::size_t i = kBusCount; i-- > 0;) {
            if (!fx_ok[i]) continue;
            if (group_ok[i]) ma_node_detach_output_bus(&groups[i], 0);
            ma_splitter_node_uninit(&splitters[i], nullptr);
            ma_lpf_node_uninit(&lpfs[i], nullptr);
            fx_ok[i] = false;
        }
        if (reverb_ok) ma_node_uninit(&reverb_node, nullptr);
        reverb_ok = false;
    }

    Result<fs::Path> resolve(std::string_view clip) const {
        auto p = fs::resolve_under(options.assets_root, clip);
        if (!p) return make_error(ErrorCode::InvalidArgument, "invalid audio clip path '" + std::string(clip) + "'");
        return std::move(p).value();
    }

    // Creates (does not start) a sound for `clip` on `bus`. Decoded clips are cached by the
    // resource manager, so repeated sounds of the same clip share one decoded buffer.
    Result<std::unique_ptr<ma_sound>> open(std::string_view clip, Bus bus, bool stream) {
        auto path = resolve(clip);
        if (!path) return path.error();
        auto sound = std::make_unique<ma_sound>();
        const ma_uint32 flags = stream ? MA_SOUND_FLAG_STREAM : MA_SOUND_FLAG_DECODE;
        ma_sound_group* group = group_ok[static_cast<std::size_t>(bus)] ? &groups[static_cast<std::size_t>(bus)] : nullptr;
        if (path->extension() == graph::kSoundGraphExtension) {
            auto live = open_live(clip, *path, group, *sound);
            if (!live) return std::move(live).error();
            if (*live) return sound;
        }
#if defined(_WIN32)
        const ma_result r = ma_sound_init_from_file_w(&engine, path->wstring().c_str(), flags, group, nullptr, sound.get());
#else
        const ma_result r = ma_sound_init_from_file(&engine, path->string().c_str(), flags, group, nullptr, sound.get());
#endif
        if (r != MA_SUCCESS) {
            ++load_errors;
            const std::string key(clip);
            if (failed.insert(key).second)
                GAMUT_LOG_WARN("audio", "cannot open clip '{}': {}", key, ma_result_description(r));
            return make_error(ErrorCode::IoError, "cannot open audio clip '" + key + "': " + ma_result_description(r));
        }
        loaded.insert(std::string(clip));
        if (!stream && !decoded_bytes.contains(std::string(clip))) {
            ma_format fmt = ma_format_unknown;
            ma_uint32 ch = 0;
            ma_uint64 frames = 0;
            if (ma_sound_get_data_format(sound.get(), &fmt, &ch, nullptr, nullptr, 0) == MA_SUCCESS &&
                ma_sound_get_length_in_pcm_frames(sound.get(), &frames) == MA_SUCCESS)
                decoded_bytes.emplace(std::string(clip), frames * ch * ma_get_bytes_per_sample(fmt));
        }
        if (!stream && !clip_levels.contains(std::string(clip))) clip_levels.emplace(std::string(clip), measure_level(sound.get()));
        return sound;
    }

    // A sound graph with Parameter or Trigger nodes, or an endless one (ADR-2605), plays through a
    // SoundVoice; true when `sound` was made that way, false for a graph the VFS renders as a clip.
    Result<bool> open_live(std::string_view clip, const fs::Path& path, ma_sound_group* group, ma_sound& sound) {
        const std::string key(clip);
        const auto fail = [&](Error e) -> Result<bool> {
            ++load_errors;
            if (failed.insert(key).second) GAMUT_LOG_WARN("audio", "sound graph '{}': {}", key, e.message);
            return e;
        };
        auto bytes = fs::read_binary(path, 16ull << 20);
        if (!bytes) return fail(std::move(bytes).error());
        auto program = graph::compile_sound_graph_text(
            std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
        if (!program) return fail(std::move(program).error());
        if (!(*program)->live()) return false;
        const std::uint32_t rate = engine_ok ? ma_engine_get_sample_rate(&engine) : 48000;
        auto voice = graph::SoundVoice::create(std::move(program).value(), std::clamp<std::uint32_t>(rate, 8000, 192000),
                                               clip_loader(path.parent_path()));
        if (!voice) return fail(std::move(voice).error());
        auto src = std::make_unique<GraphSource>();
        src->voice = std::move(voice).value();
        ma_data_source_config cfg = ma_data_source_config_init();
        cfg.vtable = &kGraphSourceVtable;
        if (ma_data_source_init(&cfg, &src->base) != MA_SUCCESS)
            return fail(Error{ErrorCode::Unknown, "cannot create the sound graph voice"});
        const ma_result r = ma_sound_init_from_data_source(&engine, &src->base, 0, group, &sound);
        if (r != MA_SUCCESS) {
            ma_data_source_uninit(&src->base);
            return fail(Error{ErrorCode::IoError, std::string("cannot play the sound graph: ") + ma_result_description(r)});
        }
        loaded.insert(key);
        graph_sources.emplace(&sound, std::move(src));
        return true;
    }

    // Every ma_sound is released here so a live graph's voice goes with it.
    void uninit_sound(ma_sound* s) {
        ma_sound_uninit(s);
        if (const auto it = graph_sources.find(s); it != graph_sources.end()) {
            ma_data_source_uninit(&it->second->base);
            graph_sources.erase(it);
        }
    }

    [[nodiscard]] graph::SoundVoice* live_voice(Entity e) const {
        const auto it = voices.find(e);
        if (it == voices.end() || !it->second.sound) return nullptr;
        const auto g = graph_sources.find(it->second.sound.get());
        return g == graph_sources.end() ? nullptr : g->second->voice.get();
    }

    void configure(Voice& v, const AudioSourceComponent& c, const math::Mat4* world) {
        ma_sound* s = v.sound.get();
        v.base_volume = std::max(0.0f, c.volume);
        v.occl = c.occlusion && c.spatial;
        v.occl_radius = std::isfinite(c.occlusion_radius) ? std::max(0.0f, c.occlusion_radius) : 0.0f;
        ma_sound_set_volume(s, v.base_volume * (v.occl && v.occl_traced ? v.occl_gain : 1.0f));
        ma_sound_set_pitch(s, std::max(0.01f, c.pitch));
        ma_sound_set_looping(s, c.loop ? MA_TRUE : MA_FALSE);
        // Binaural sources keep their position and distance model on the sound, but miniaudio's
        // panner is off; the head model renders direction and distance (ADR-0391).
        v.binaural = c.binaural && c.spatial && ma_engine_get_channels(&engine) == 2;
        set_voice_fx(v, {c.highpass, c.lowpass, c.distortion});
        if (!v.fx) v.binaural = false; // no node, no head model: plain panning
        if (v.fx) v.fx->bin_on.store(v.binaural, std::memory_order_release);
        ma_sound_set_spatialization_enabled(s, c.spatial && !v.binaural ? MA_TRUE : MA_FALSE);
        if (c.spatial) {
            // miniaudio's spatializer bypasses master volume and panning entirely for
            // ma_attenuation_model_none, so "no attenuation" runs as linear with zero rolloff
            // (gain 1 at every distance) to keep the source's volume, occlusion and panning.
            const bool none = c.attenuation == Attenuation::None;
            ma_sound_set_attenuation_model(s, none ? ma_attenuation_model_linear : to_ma(c.attenuation));
            ma_sound_set_min_distance(s, std::max(0.0f, c.min_distance));
            ma_sound_set_max_distance(s, std::max(c.min_distance, c.max_distance));
            ma_sound_set_rolloff(s, none ? 0.0f : std::max(0.0f, c.rolloff));
            if (world) {
                const ma_vec3f p = world_pos(*world);
                ma_sound_set_position(s, p.x, p.y, p.z);
            }
            if (v.binaural && v.fx) aim(*v.fx, s);
        }
    }

    // The source in the listener's head frame, for the binaural node.
    void aim(FxNode& fx, const ma_sound* s) {
        const ma_vec3f lp = ma_engine_listener_get_position(&engine, 0);
        const ma_vec3f f = ma_engine_listener_get_direction(&engine, 0);
        const ma_vec3f u0 = ma_engine_listener_get_world_up(&engine, 0);
        const ma_vec3f p = ma_sound_get_position(s);
        const math::Vec3 fwd = math::normalize(math::Vec3{f.x, f.y, f.z});
        math::Vec3 right = math::cross(fwd, math::Vec3{u0.x, u0.y, u0.z});
        if (math::length(right) < 1e-5f) right = {1.0f, 0.0f, 0.0f};
        right = math::normalize(right);
        const math::Vec3 up = math::cross(right, fwd);
        const math::Vec3 d{p.x - lp.x, p.y - lp.y, p.z - lp.z};
        fx.bin.set({math::dot(d, right), math::dot(d, up), math::dot(d, fwd), distance_gain(s, lp, true)});
    }

    void destroy(Voice& v) {
        if (v.sound) uninit_sound(v.sound.get());
        v.sound.reset();
        if (v.lpf) ma_lpf_node_uninit(v.lpf.get(), nullptr);
        v.lpf.reset();
        if (v.fx) ma_node_uninit(v.fx.get(), nullptr);
        v.fx.reset();
    }

    // ---- acoustics (ADR-0096) ----

    static bool world_bus(std::size_t i) {
        const auto b = static_cast<Bus>(i);
        return b == Bus::Sfx || b == Bus::Ambient || b == Bus::Voice;
    }

    // Combines the user's bus settings with the smoothed zone/water state and pushes changes to
    // the graph. With no zone and no water the effective values equal the user's exactly.
    void refresh_effects() {
        const float rate = static_cast<float>(ma_engine_get_sample_rate(&engine));
        const float none = std::log2(detail::kNoFilterHz);
        for (std::size_t i = 0; i < kBusCount; ++i) {
            float eff_send = send[i];
            float eff_lp = lowpass[i];
            if (world_bus(i) && (ac.zone_w > 0.0f || ac.underwater > 0.0f)) {
                eff_send = std::max(send[i], ac.zone_w * ac.zone_wet);
                const float user_log = lowpass[i] > 0.0f && lowpass[i] < 0.5f * rate ? std::log2(lowpass[i]) : none;
                const float zone_log = none + (ac.zone_log_lp - none) * ac.zone_w;
                const float uw_log = none + (std::log2(std::max(20.0f, options.underwater_cutoff)) - none) * ac.underwater;
                const float hz = std::exp2(std::min({user_log, zone_log, uw_log}));
                eff_lp = hz >= std::min(20000.0f, 0.45f * rate) ? 0.0f : hz;
            }
            // Snapshots (ADR-1238): the lowest cutoff and the highest send win, as with zones.
            if (snap_lowpass[i] > 0.0f) eff_lp = eff_lp > 0.0f ? std::min(eff_lp, snap_lowpass[i]) : snap_lowpass[i];
            if (i != 0) eff_send = std::max(eff_send, snap_send[i]);
            ac.send[i] = eff_send;
            ac.lowpass[i] = eff_lp;
            const auto moved = [](float a, float b) { return (a == 0.0f) != (b == 0.0f) || std::abs(a - b) > 0.005f * std::max(a, b); };
            // Small drifts are batched; landing exactly on the user's value always applies.
            if (ac.applied_lowpass[i] != eff_lp && (moved(ac.applied_lowpass[i], eff_lp) || eff_lp == lowpass[i])) apply_lowpass(i);
            if (ac.applied_send[i] != eff_send && (moved(ac.applied_send[i], eff_send) || eff_send == send[i])) apply_send(i);
        }
        ac.decay = decay + (ac.zone_decay - decay) * ac.zone_w;
        if (snap_decay_w > 0.0f) ac.decay += (snap_decay - ac.decay) * snap_decay_w; // ADR-1647
        if (ac.decay != ac.applied_decay && (std::abs(ac.decay - ac.applied_decay) > 0.002f || ac.decay == decay)) {
            ac.applied_decay = ac.decay;
            if (reverb_ok) reverb_node.dsp.set_decay(ac.decay);
        }
        ac.damping = damping + (ac.zone_damping - damping) * ac.zone_w;
        if (snap_damping_w > 0.0f) ac.damping += (snap_damping - ac.damping) * snap_damping_w;
        if (ac.damping != ac.applied_damping) {
            ac.applied_damping = ac.damping;
            if (reverb_ok) reverb_node.dsp.set_damping(ac.damping);
        }
    }

    void reset_acoustics() {
        ac.zone = {};
        ac.zone_impulse.clear();
        ac.zone_w = 0.0f;
        ac.underwater = 0.0f;
        refresh_effects();
    }

    // Decodes `clip` to stereo at the engine rate and scales it to kImpulseEnergy.
    Result<std::shared_ptr<const Impulse>> load_impulse(std::string_view clip) {
        if (auto it = impulse_cache.find(std::string(clip)); it != impulse_cache.end()) return it->second;
        auto path = resolve(clip);
        if (!path) return path.error();
        const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 2, ma_engine_get_sample_rate(&engine));
        ma_decoder decoder;
#if defined(_WIN32)
        const ma_result r = ma_decoder_init_vfs_w(reinterpret_cast<ma_vfs*>(&vfs), path->wstring().c_str(), &config, &decoder);
#else
        const ma_result r = ma_decoder_init_vfs(reinterpret_cast<ma_vfs*>(&vfs), path->string().c_str(), &config, &decoder);
#endif
        if (r != MA_SUCCESS)
            return make_error(ErrorCode::IoError, "cannot open impulse '" + std::string(clip) + "': " + ma_result_description(r));
        auto imp = std::make_shared<Impulse>();
        std::vector<float> chunk(4096 * 2);
        Status status{};
        for (;;) {
            ma_uint64 got = 0;
            const ma_result rr = ma_decoder_read_pcm_frames(&decoder, chunk.data(), 4096, &got);
            for (ma_uint64 f = 0; f < got; ++f) {
                imp->left.push_back(chunk[2 * f]);
                imp->right.push_back(chunk[2 * f + 1]);
            }
            if (imp->left.size() > detail::Convolver::kMaxLength) {
                status = make_error(ErrorCode::LimitExceeded, "impulse '" + std::string(clip) + "' is longer than 10 s at 96 kHz");
                break;
            }
            if (rr == MA_AT_END || got == 0) break;
            if (rr != MA_SUCCESS) {
                status = make_error(ErrorCode::ParseError, "cannot decode impulse '" + std::string(clip) + "': " + ma_result_description(rr));
                break;
            }
        }
        ma_decoder_uninit(&decoder);
        if (!status.ok()) return std::move(status).error();
        if (auto st = normalise_impulse(*imp); !st) return st.error();
        impulse_cache.emplace(std::string(clip), imp);
        return std::shared_ptr<const Impulse>(imp);
    }

    static Status normalise_impulse(Impulse& imp) {
        double e = 0.0;
        for (std::size_t i = 0; i < imp.left.size(); ++i) {
            if (!std::isfinite(imp.left[i]) || !std::isfinite(imp.right[i]))
                return make_error(ErrorCode::InvalidArgument, "impulse contains non-finite samples");
            e += 0.5 * (double(imp.left[i]) * imp.left[i] + double(imp.right[i]) * imp.right[i]);
        }
        if (imp.left.empty() || !(e > 1e-12)) return make_error(ErrorCode::InvalidArgument, "impulse is silent");
        const auto k = static_cast<float>(std::sqrt(kImpulseEnergy / e));
        for (std::size_t i = 0; i < imp.left.size(); ++i) {
            imp.left[i] *= k;
            imp.right[i] *= k;
        }
        return {};
    }

    // Hands `imp` (null = the algorithmic reverb) to the audio thread.
    void submit_impulse(const Impulse* imp) {
        if (!reverb_ok) return;
        std::unique_ptr<detail::Convolver> c;
        if (imp) {
            c = std::make_unique<detail::Convolver>();
            if (!c->prepare(imp->left, imp->right)) c.reset();
        }
        std::unique_ptr<detail::Convolver> dropped;
        {
            const std::lock_guard lock(reverb_node.swap_mutex);
            dropped = std::move(reverb_node.pending); // a newer change replaces one not yet taken
            reverb_node.pending = std::move(c);
            reverb_node.has_pending = true;
        }
    }

    // Frees convolvers the audio thread has finished with, and switches to the impulse that should
    // run now: the dominant zone's while the listener is at least half in it, else the user's.
    void update_impulse() {
        std::array<std::unique_ptr<detail::Convolver>, 4> freed;
        {
            const std::lock_guard lock(reverb_node.swap_mutex);
            freed = std::move(reverb_node.retired);
        }
        const bool zone = !ac.zone_impulse.empty() && ac.zone_w >= 0.5f;
        const std::string& want = zone ? ac.zone_impulse : impulse;
        const Impulse* samples = !zone && impulse.empty() ? impulse_samples.get() : nullptr;
        if (want == running && samples == running_samples) return;
        running = want;
        running_samples = samples;
        if (samples) return submit_impulse(samples);
        if (want.empty()) return submit_impulse(nullptr);
        auto imp = load_impulse(want);
        if (!imp) {
            ++load_errors;
            if (impulse_failed.insert(want).second) GAMUT_LOG_WARN("audio", "{}", imp.error().message);
            return submit_impulse(nullptr);
        }
        submit_impulse(imp->get());
    }

    void update_zones(scene::Scene& s, math::Vec3 listener, float dt) {
        Entity best;
        float best_w = 0.0f, best_vol = 0.0f;
        std::int32_t best_pri = 0;
        const ReverbZoneComponent* best_z = nullptr;
        s.world().each<ReverbZoneComponent>([&](Entity e, ReverbZoneComponent& z) {
            if (!z.enabled) return;
            float vol = 0.0f;
            const float w = detail::zone_weight(s.world_matrix(e), z, listener, &vol);
            if (w <= 0.0f) return;
            const bool better = !best_z || z.priority > best_pri || (z.priority == best_pri && (vol < best_vol || (vol == best_vol && e.bits() < best.bits())));
            if (!better) return;
            best = e;
            best_w = w;
            best_vol = vol;
            best_pri = z.priority;
            best_z = &z;
        });
        const float k = detail::smoothing(dt, options.zone_smoothing);
        if (best_z) {
            const float zd = std::clamp(std::isfinite(best_z->decay) ? best_z->decay : 0.7f, 0.0f, 0.95f);
            const float zw = std::clamp(std::isfinite(best_z->wet) ? best_z->wet : 0.0f, 0.0f, 1.0f);
            const float zdamp = std::clamp(std::isfinite(best_z->damping) ? best_z->damping : kDefaultDamping, 0.0f, 1.0f);
            const float zl = best_z->lowpass > 0.0f && std::isfinite(best_z->lowpass) ? std::log2(std::max(20.0f, best_z->lowpass))
                                                                                        : std::log2(detail::kNoFilterHz);
            if (ac.zone_w <= 1e-3f) { // entering from silence: take the zone's character directly
                ac.zone_decay = zd;
                ac.zone_damping = zdamp;
                ac.zone_wet = zw;
                ac.zone_log_lp = zl;
            } else {
                ac.zone_decay += (zd - ac.zone_decay) * k;
                ac.zone_damping += (zdamp - ac.zone_damping) * k;
                ac.zone_wet += (zw - ac.zone_wet) * k;
                ac.zone_log_lp += (zl - ac.zone_log_lp) * k;
            }
            ac.zone = best;
            ac.zone_impulse = best_z->impulse;
        }
        const float target = best_z ? best_w : 0.0f;
        ac.zone_w += (target - ac.zone_w) * k;
        if (target == 0.0f && ac.zone_w < 1e-3f) {
            ac.zone_w = 0.0f;
            ac.zone = {};
            ac.zone_impulse.clear();
        }
        if (std::abs(target - ac.zone_w) < 1e-4f) ac.zone_w = target;

        float uw_target = 0.0f;
        if (options.underwater_filter)
            if (const auto q = gameplay::query_water(s, listener); q && q->depth > 0.0f) {
                const float t = std::clamp(q->depth / 0.3f, 0.0f, 1.0f);
                uw_target = t * t * (3.0f - 2.0f * t);
            }
        ac.underwater += (uw_target - ac.underwater) * detail::smoothing(dt, 0.4f * options.zone_smoothing);
        if (std::abs(uw_target - ac.underwater) < 1e-3f) ac.underwater = uw_target;
    }

    ma_node* group_node(Bus b) {
        return group_ok[static_cast<std::size_t>(b)] ? static_cast<ma_node*>(&groups[static_cast<std::size_t>(b)])
                                                     : ma_engine_get_endpoint(&engine);
    }

    // Creates a filter node for a sound's output, or nullptr when it cannot be made.
    std::unique_ptr<FxNode> make_fx(ma_sound* snd, const detail::VoiceFxParams& p) {
        auto node = std::make_unique<FxNode>();
        const ma_uint32 ch = ma_node_get_output_channels(snd, 0);
        node->dsp.init(ma_engine_get_sample_rate(&engine));
        node->dsp.set(p);
        node->bin.init(ma_engine_get_sample_rate(&engine));
        ma_node_config nc = ma_node_config_init();
        nc.vtable = &kFxVtable;
        nc.pInputChannels = &ch;
        nc.pOutputChannels = &ch;
        if (ma_node_init(ma_engine_get_node_graph(&engine), &nc, nullptr, node.get()) != MA_SUCCESS) return nullptr;
        return node;
    }

    // Wires sound -> (fx ->) (occlusion lpf ->) bus group for an entity voice.
    void route(Voice& v) {
        if (!v.sound) return;
        ma_node* down = v.lpf ? static_cast<ma_node*>(v.lpf.get()) : group_node(v.bus);
        if (v.lpf) ma_node_attach_output_bus(v.lpf.get(), 0, group_node(v.bus), 0);
        if (v.fx) {
            ma_node_attach_output_bus(v.fx.get(), 0, down, 0);
            ma_node_attach_output_bus(v.sound.get(), 0, v.fx.get(), 0);
        } else {
            ma_node_attach_output_bus(v.sound.get(), 0, down, 0);
        }
    }

    // Applies the component's filters: the node is made the first time any stage is on and then
    // kept (set to pass-through when they are all off again), so toggling never rewires the graph.
    void set_voice_fx(Voice& v, const detail::VoiceFxParams& p) {
        if (!v.sound) return;
        if (v.fx) {
            if (!(v.fx->dsp.params() == detail::sanitize(p, v.fx->dsp.sample_rate()))) v.fx->dsp.set(p);
            return;
        }
        if (!v.binaural && !detail::active(p, ma_engine_get_sample_rate(&engine))) return;
        v.fx = make_fx(v.sound.get(), p);
        if (v.fx) route(v);
    }

    void release(OneShotVoice& o) {
        if (o.sound) uninit_sound(o.sound.get());
        if (o.fx) ma_node_uninit(o.fx.get(), nullptr);
        o.sound.reset();
        o.fx.reset();
    }

    // Routes the voice through its own first-order low-pass (created on first use).
    void set_voice_filter(Voice& v, float cutoff) {
        ma_sound* snd = v.sound.get();
        ma_node* head = v.fx ? static_cast<ma_node*>(v.fx.get()) : static_cast<ma_node*>(snd);
        ma_node* group = group_ok[static_cast<std::size_t>(v.bus)] ? static_cast<ma_node*>(&groups[static_cast<std::size_t>(v.bus)])
                                                                    : ma_engine_get_endpoint(&engine);
        const auto rate = ma_engine_get_sample_rate(&engine);
        const bool want = cutoff > 0.0f && cutoff < 18000.0f && cutoff < 0.45f * static_cast<float>(rate);
        if (!want) {
            if (v.lpf) {
                ma_node_attach_output_bus(head, 0, group, 0);
                ma_lpf_node_uninit(v.lpf.get(), nullptr);
                v.lpf.reset();
            }
            return;
        }
        const ma_uint32 ch = ma_engine_get_channels(&engine);
        if (!v.lpf) {
            auto node = std::make_unique<ma_lpf_node>();
            const ma_lpf_node_config c = ma_lpf_node_config_init(ch, rate, cutoff, 1);
            if (ma_lpf_node_init(ma_engine_get_node_graph(&engine), &c, nullptr, node.get()) != MA_SUCCESS) return;
            ma_node_attach_output_bus(node.get(), 0, group, 0);
            ma_node_attach_output_bus(head, 0, node.get(), 0);
            v.lpf = std::move(node);
            return;
        }
        const ma_lpf_config c = ma_lpf_config_init(ma_format_f32, ch, rate, cutoff, 1);
        ma_lpf_node_reinit(&c, v.lpf.get());
    }

    static bool chain_contains(const scene::Scene& s, Entity e, Entity target) {
        for (int guard = 0; !e.is_null() && guard < 256; ++guard, e = s.parent(e))
            if (e == target) return true;
        return false;
    }

    // Energy transmission (low, mid, high) of the segment listener -> point.
    math::Vec3 trace(scene::Scene& s, math::Vec3 from, math::Vec3 to, Entity listener, Entity source, bool& blocked) {
        blocked = false;
        math::Vec3 t{1, 1, 1};
        if (!gameplay::segment_hits(s, from, to, 8, hits)) return t;
        const float len = math::length(to - from);
        Entity last;
        float last_d = -1.0f;
        bool traced_back = false;
        for (const auto& h : hits) {
            if (h.distance >= len - 1e-3f) continue;
            if (!listener.is_null() && (chain_contains(s, h.entity, listener) || chain_contains(s, listener, h.entity))) continue;
            if (chain_contains(s, h.entity, source) || chain_contains(s, source, h.entity)) continue;
            if (h.entity == last && std::abs(h.distance - last_d) < 0.01f) continue; // duplicate sub-shape hit
            last = h.entity;
            last_d = h.distance;
            AcousticMaterialComponent m;
            for (Entity e = h.entity; !e.is_null(); e = s.parent(e))
                if (const auto* c = s.world().get<AcousticMaterialComponent>(e)) {
                    m = *c;
                    break;
                }
            float path = 0.0f; // metres inside the collider (ADR-1352), 0 = unknown
            if (m.thickness > 0.0f) {
                if (!traced_back) { // exits = entries of the reversed segment
                    traced_back = true;
                    back.clear();
                    (void)gameplay::segment_hits(s, to, from, 16, back);
                }
                // Nearest exit of the same collider beyond this entry; none (the far end lies
                // inside it) = up to the segment's end.
                float exit = len;
                for (const auto& b : back) {
                    const float at = len - b.distance;
                    if (b.entity == h.entity && at > h.distance + 1e-4f && at < exit) exit = at;
                }
                path = exit - h.distance;
            }
            const math::Vec3 tr = acoustic_transmission(m, path);
            t = {t.x * tr.x, t.y * tr.y, t.z * tr.z};
            blocked = true;
        }
        return t;
    }

    void update_occlusion(scene::Scene& s, Entity listener_e, math::Vec3 listener, float dt) {
        ac.rays = 0;
        ac.occluded = 0;
        const bool provider = gameplay::has_segment_query(s);
        std::vector<std::pair<Entity, Voice*>> list;
        for (auto& [e, v] : voices) {
            if (!v.sound) continue;
            const bool on = v.occl && provider && (v.binaural || ma_sound_is_spatialization_enabled(v.sound.get())) && live(v);
            if (!on) {
                if (v.occl_traced || v.lpf || v.occl_gain != 1.0f) { // turned off: restore at once
                    v.occl_traced = false;
                    v.occl_blocked = 0.0f;
                    v.occl_gain = v.occl_gain_target = 1.0f;
                    v.occl_cut = v.occl_cut_target = detail::kNoFilterHz;
                    set_voice_filter(v, 0.0f);
                    ma_sound_set_volume(v.sound.get(), v.base_volume);
                }
                continue;
            }
            list.emplace_back(e, &v);
        }
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first.bits() < b.first.bits(); });
        // Round-robin: never-traced voices first, then from the cursor onwards.
        std::stable_partition(list.begin(), list.end(), [](const auto& p) { return !p.second->occl_traced; });
        const auto first_traced = std::find_if(list.begin(), list.end(), [](const auto& p) { return p.second->occl_traced; });
        const auto pivot = std::find_if(first_traced, list.end(), [&](const auto& p) { return p.first.bits() > ac.cursor; });
        std::rotate(first_traced, pivot, list.end());
        std::uint32_t budget = options.max_occlusion_rays;
        for (auto& [e, vp] : list) {
            Voice& v = *vp;
            const std::uint32_t n = v.occl_radius > 0.0f ? 5u : 1u;
            if (budget < n) break;
            budget -= n;
            ac.rays += n;
            if (v.occl_traced) ac.cursor = e.bits();
            const ma_vec3f sp = ma_sound_get_position(v.sound.get());
            const math::Vec3 src{sp.x, sp.y, sp.z};
            std::array<math::Vec3, 5> pts{src, src, src, src, src};
            if (n == 5) {
                math::Vec3 dir = src - listener;
                dir = math::length(dir) > 1e-6f ? math::normalize(dir) : math::Vec3{0, 0, -1};
                const math::Vec3 ref = std::abs(dir.y) < 0.9f ? math::Vec3{0, 1, 0} : math::Vec3{1, 0, 0};
                const math::Vec3 u = math::normalize(math::cross(dir, ref));
                const math::Vec3 w = math::cross(dir, u);
                pts[1] = src + u * v.occl_radius;
                pts[2] = src - u * v.occl_radius;
                pts[3] = src + w * v.occl_radius;
                pts[4] = src - w * v.occl_radius;
            }
            math::Vec3 energy{0, 0, 0};
            std::uint32_t blocked = 0;
            for (std::uint32_t r = 0; r < n; ++r) {
                bool b = false;
                const math::Vec3 t = trace(s, listener, pts[r], listener_e, e, b);
                energy = energy + t;
                blocked += b ? 1u : 0u;
            }
            energy = energy * (1.0f / static_cast<float>(n));
            const float a_lo = std::sqrt(energy.x), a_mid = std::sqrt(energy.y);
            const float cut = a_lo > 1e-6f ? detail::tilt_cutoff(a_mid / a_lo) : detail::kMinOcclusionCutoffHz;
            v.occl_blocked = static_cast<float>(blocked) / static_cast<float>(n);
            // Gain matches the low band; the filter's own loss at 400 Hz is compensated.
            v.occl_gain_target = std::min(1.0f, a_lo / detail::lowpass1_gain(detail::kBandLowHz, cut));
            v.occl_cut_target = cut > 0.0f ? cut : detail::kNoFilterHz;
            if (!v.occl_traced) {
                v.occl_gain = v.occl_gain_target;
                v.occl_cut = v.occl_cut_target;
                v.occl_traced = true;
            }
        }
        if (!list.empty() && ac.rays > 0 && ac.cursor >= list.back().first.bits()) ac.cursor = 0;
        const float k = detail::smoothing(dt, options.occlusion_smoothing);
        for (auto& [e, vp] : list) {
            Voice& v = *vp;
            if (!v.occl_traced) continue;
            v.occl_gain += (v.occl_gain_target - v.occl_gain) * k;
            const float lc = std::log2(v.occl_cut), lt = std::log2(v.occl_cut_target);
            v.occl_cut = std::exp2(lc + (lt - lc) * k);
            if (std::abs(v.occl_gain - v.occl_gain_target) < 1e-4f) v.occl_gain = v.occl_gain_target;
            if (std::abs(lc - lt) < 1e-3f) v.occl_cut = v.occl_cut_target;
            set_voice_filter(v, v.occl_cut >= detail::kNoFilterHz * 0.99f ? 0.0f : v.occl_cut);
            ma_sound_set_volume(v.sound.get(), v.base_volume * v.occl_gain);
            if (v.occl_gain < 0.99f || v.lpf) ++ac.occluded;
        }
    }

    Status start_voice(Entity e, const AudioSourceComponent& c, const math::Mat4& world) {
        auto it = voices.find(e);
        if (it != voices.end() && (it->second.clip != c.clip || it->second.stream != c.stream || it->second.bus != c.bus)) {
            destroy(it->second);
            voices.erase(it);
            it = voices.end();
        }
        if (it == voices.end()) {
            if (c.clip.empty()) return make_error(ErrorCode::InvalidArgument, "audio source has no clip");
            auto s = open(c.clip, c.bus, c.stream);
            if (!s) return s.error();
            Voice v;
            v.sound = std::move(s).value();
            v.clip = c.clip;
            v.stream = c.stream;
            v.bus = c.bus;
            v.seen = frame;
            it = voices.emplace(e, std::move(v)).first;
        }
        it->second.priority = std::clamp(c.priority, 0, 255);
        it->second.virt = false;
        ma_sound* snd = it->second.sound.get();
        configure(it->second, c, &world);
        ma_sound_seek_to_pcm_frame(snd, 0);
        delay_start(snd, it->second.bus);
        start_sound(snd, false);
        return {};
    }

    Entity update_listener(scene::Scene& s) {
        Entity listener;
        bool found = false;
        math::Mat4 m;
        s.world().each<AudioListenerComponent>([&](Entity e, AudioListenerComponent& l) {
            if (found || !l.enabled) return;
            m = s.world_matrix(e);
            listener = e;
            found = true;
        });
        if (!found) {
            Entity best;
            bool best_primary = false;
            s.world().each<scene::CameraComponent>([&](Entity e, scene::CameraComponent& c) {
                if (best.is_null() || (c.primary && !best_primary)) {
                    best = e;
                    best_primary = c.primary;
                }
            });
            if (!best.is_null()) {
                m = s.world_matrix(best);
                listener = best;
                found = true;
            }
        }
        if (!found) m = math::Mat4::identity();
        const math::Vec3 fwd = math::normalize(-m[2].xyz());
        const math::Vec3 up = math::normalize(m[1].xyz());
        ma_engine_listener_set_position(&engine, 0, m[3].x, m[3].y, m[3].z);
        ma_engine_listener_set_direction(&engine, 0, fwd.x, fwd.y, fwd.z);
        ma_engine_listener_set_world_up(&engine, 0, up.x, up.y, up.z);
        return listener;
    }

    void update(scene::Scene& s, float dt) {
        ++frame;
        const Entity listener_e = update_listener(s);
        s.world().each<AudioSourceComponent>([&](Entity e, AudioSourceComponent& c) {
            const math::Mat4 world = s.world_matrix(e);
            auto it = voices.find(e);
            if (it != voices.end()) {
                Voice& v = it->second;
                if (v.clip != c.clip || v.stream != c.stream || v.bus != c.bus) {
                    const bool was_playing = v.sound && sounding(v.sound.get());
                    destroy(v);
                    voices.erase(it);
                    if (was_playing && !c.clip.empty()) (void)start_voice(e, c, world);
                    if (auto again = voices.find(e); again != voices.end()) again->second.seen = frame;
                    return;
                }
                v.seen = frame;
                v.priority = std::clamp(c.priority, 0, 255);
                configure(v, c, &world);
                return;
            }
            if (c.play_on_start && !c.clip.empty() && autostarted.insert(e).second) {
                if (start_voice(e, c, world)) voices[e].seen = frame;
            }
        });
        for (auto it = voices.begin(); it != voices.end();) {
            if (it->second.seen != frame) {
                destroy(it->second);
                it = voices.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = autostarted.begin(); it != autostarted.end();) {
            if (!s.world().alive(*it) || !s.world().has<AudioSourceComponent>(*it)) it = autostarted.erase(it);
            else ++it;
        }
        reap_one_shots();
        for (auto& o : one_shots)
            if (o.binaural && o.fx && o.sound) aim(*o.fx, o.sound.get());
        const ma_vec3f lp = ma_engine_listener_get_position(&engine, 0);
        const math::Vec3 listener{lp.x, lp.y, lp.z};
        dt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 1.0f) : 0.0f;
        update_occlusion(s, listener_e, listener, dt);
        update_zones(s, listener, dt);
        update_impulse();
        update_snapshots(dt);
        refresh_effects();
        update_ducking(dt);
        arbitrate();
    }

    void reap_one_shots() {
        for (auto it = one_shots.begin(); it != one_shots.end();) {
            ma_sound* snd = it->sound.get();
            if (ma_sound_at_end(snd) || !sounding(snd)) {
                release(*it);
                it = one_shots.erase(it);
            } else {
                ++it;
            }
        }
        // Fades only progress while audio is mixed; without a device or render() calls, dying
        // one-shots would pile up, so the oldest are released outright past a hard limit.
        const std::size_t hard = 2 * static_cast<std::size_t>(std::max<std::uint32_t>(1, options.max_one_shots)) +
                                 std::max<std::uint32_t>(1, options.max_voices);
        for (auto it = one_shots.begin(); one_shots.size() > hard && it != one_shots.end();) {
            if (it->dying) {
                release(*it);
                it = one_shots.erase(it);
            } else {
                ++it;
            }
        }
    }

    void steal(OneShotVoice& o) {
        fade_out(o.sound.get());
        o.dying = true;
        ++stolen;
    }
};

AudioEngine::AudioEngine(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

AudioEngine::~AudioEngine() {
    if (!impl_) return;
    impl_->release_all();
    for (auto& [k, snd] : impl_->preloaded) impl_->uninit_sound(snd.get());
    impl_->preloaded.clear();
    impl_->uninit_effects();
    for (std::size_t i = kBusCount; i-- > 0;)
        if (impl_->group_ok[i]) ma_sound_group_uninit(&impl_->groups[i]);
    if (impl_->engine_ok) ma_engine_uninit(&impl_->engine);
}

Result<std::unique_ptr<AudioEngine>> AudioEngine::create(const EngineOptions& options) {
    auto impl = std::make_unique<Impl>();
    impl->options = options;
    impl->mic.set_device_allowed(!options.null_device && !audio_disabled_by_env());
    impl->volume.fill(1.0f);
    ma_engine_config cfg = ma_engine_config_init();
    cfg.pResourceManagerVFS = reinterpret_cast<ma_vfs*>(&impl->vfs);
    // The device callback times each block (ADR-1617). miniaudio passes the engine as the
    // device's user data; the profile is found through the engine's process user data, which
    // is otherwise unused (no onProcess callback is set).
    cfg.pProcessUserData = &impl->mix;
    cfg.dataCallback = [](ma_device* dev, void* out, const void*, ma_uint32 frames) {
        auto* engine = static_cast<ma_engine*>(dev->pUserData);
        (void)timed_read(engine, *static_cast<MixProfile*>(engine->pProcessUserData), out, frames);
    };
    cfg.channels = std::clamp<std::uint32_t>(options.channels, 1, 8);
    cfg.sampleRate = std::clamp<std::uint32_t>(options.sample_rate, 8000, 192000);
    impl->vfs.sound_rate = cfg.sampleRate; // sound graphs render at the mix rate (ADR-2512)
    ma_result r = MA_ERROR;
    if (!options.null_device) {
        r = ma_engine_init(&cfg, &impl->engine);
        if (r == MA_SUCCESS) impl->device = true;
        else GAMUT_LOG_WARN("audio", "no audio output device ({}); mixing without output", ma_result_description(r));
    }
    if (r != MA_SUCCESS) {
        cfg.noDevice = MA_TRUE;
        r = ma_engine_init(&cfg, &impl->engine);
        if (r != MA_SUCCESS)
            return make_error(ErrorCode::DeviceError, std::string("audio engine init failed: ") + ma_result_description(r));
    }
    impl->engine_ok = true;
    for (std::size_t i = 0; i < kBusCount; ++i) {
        ma_sound_group* parent = i == 0 ? nullptr : (impl->group_ok[0] ? &impl->groups[0] : nullptr);
        impl->group_ok[i] = ma_sound_group_init(&impl->engine, 0, parent, &impl->groups[i]) == MA_SUCCESS;
        if (!impl->group_ok[i]) return make_error(ErrorCode::DeviceError, "audio bus creation failed");
    }
    impl->init_effects();
    return std::unique_ptr<AudioEngine>(new AudioEngine(std::move(impl)));
}

bool AudioEngine::has_device() const noexcept { return impl_->device; }
Microphone& AudioEngine::microphone() noexcept { return impl_->mic; }
const Microphone& AudioEngine::microphone() const noexcept { return impl_->mic; }
std::uint32_t AudioEngine::sample_rate() const noexcept { return ma_engine_get_sample_rate(&impl_->engine); }
std::uint32_t AudioEngine::channels() const noexcept { return ma_engine_get_channels(&impl_->engine); }

void AudioEngine::update(scene::Scene& scene, float dt) { impl_->update(scene, dt); }

void AudioEngine::stop_all() {
    impl_->release_all();
    impl_->autostarted.clear();
    for (std::size_t i = 0; i < kBusCount; ++i) {
        set_bus_lowpass(static_cast<Bus>(i), 0.0f);
        set_bus_reverb_send(static_cast<Bus>(i), 0.0f);
    }
    set_reverb_decay(0.7f);
    set_reverb_damping(kDefaultDamping);
    impl_->reset_acoustics();
    clear_reverb_impulse(); // an effect like the others (ADR-1297)
    impl_->snaps.clear(); // snapshots stop at once; their definitions stay (ADR-1238)
    if (impl_->combine_snapshots()) impl_->refresh_effects();
    for (std::size_t i = 0; i < kBusCount; ++i) { // ducking is an effect too: rules cleared, gain lifted
        impl_->duck_cfg[i] = DuckSettings{};
        impl_->duck_gain[i] = 1.0f;
        impl_->apply_bus(static_cast<Bus>(i));
    }
}

void AudioEngine::set_bus_ducking(Bus target, const DuckSettings& d) {
    const auto i = static_cast<std::size_t>(target);
    if (i == 0 || i >= kBusCount) return;
    DuckSettings c = d;
    const auto finite = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    c.depth = std::clamp(finite(c.depth, 0.5f), 0.0f, 1.0f);
    c.attack = std::clamp(finite(c.attack, 0.08f), 0.0f, 10.0f);
    c.release = std::clamp(finite(c.release, 0.6f), 0.0f, 30.0f);
    c.lookahead = std::clamp(finite(c.lookahead, 0.0f), 0.0f, kMaxDuckLookahead);
    if (c.trigger == Bus::Master || c.trigger == target || static_cast<std::size_t>(c.trigger) >= kBusCount) c.enabled = false;
    impl_->duck_cfg[i] = c;
}

DuckSettings AudioEngine::bus_ducking(Bus target) const {
    const auto i = static_cast<std::size_t>(target);
    return i < kBusCount ? impl_->duck_cfg[i] : DuckSettings{};
}

void AudioEngine::define_snapshot(std::string_view name, const MixSnapshot& snapshot) {
    MixSnapshot c = snapshot;
    for (BusSnapshot& b : c.buses) {
        b.volume = std::isfinite(b.volume) ? std::clamp(b.volume, 0.0f, 4.0f) : 1.0f;
        b.lowpass = std::isfinite(b.lowpass) ? std::max(0.0f, b.lowpass) : 0.0f;
        b.reverb_send = std::isfinite(b.reverb_send) ? (b.reverb_send < 0.0f ? -1.0f : std::min(b.reverb_send, 1.0f)) : -1.0f;
    }
    c.buses[0].reverb_send = -1.0f; // Master has no send
    c.reverb_decay = std::isfinite(c.reverb_decay) && c.reverb_decay >= 0.0f ? std::min(c.reverb_decay, 0.95f) : -1.0f;
    c.reverb_damping = std::isfinite(c.reverb_damping) && c.reverb_damping >= 0.0f ? std::min(c.reverb_damping, 1.0f) : -1.0f;
    impl_->snapshot_defs.insert_or_assign(std::string(name), c);
    if (impl_->combine_snapshots()) impl_->refresh_effects();
}

void AudioEngine::remove_snapshot(std::string_view name) {
    if (const auto it = impl_->snapshot_defs.find(name); it != impl_->snapshot_defs.end()) impl_->snapshot_defs.erase(it);
    std::erase_if(impl_->snaps, [&](const Impl::ActiveSnapshot& a) { return a.name == name; });
    if (impl_->combine_snapshots()) impl_->refresh_effects();
}

std::optional<MixSnapshot> AudioEngine::snapshot(std::string_view name) const {
    const auto it = impl_->snapshot_defs.find(name);
    if (it == impl_->snapshot_defs.end()) return std::nullopt;
    return it->second;
}

std::vector<std::string> AudioEngine::snapshot_names() const {
    std::vector<std::string> out;
    for (const auto& [k, v] : impl_->snapshot_defs) out.push_back(k);
    return out;
}

namespace {
float fade_rate(float fade) {
    return std::isfinite(fade) && fade > 0.0f ? 1.0f / std::min(fade, 600.0f) : std::numeric_limits<float>::infinity();
}
} // namespace

bool AudioEngine::start_snapshot(std::string_view name, float fade) {
    if (!impl_->snapshot_defs.contains(name)) return false;
    auto it = std::find_if(impl_->snaps.begin(), impl_->snaps.end(), [&](const Impl::ActiveSnapshot& a) { return a.name == name; });
    if (it == impl_->snaps.end()) {
        impl_->snaps.push_back({std::string(name), 0.0f, 1.0f, fade_rate(fade)});
        it = std::prev(impl_->snaps.end());
    }
    it->target = 1.0f;
    it->rate = fade_rate(fade);
    if (std::isinf(it->rate)) it->weight = 1.0f; // at once, without waiting for an update
    if (impl_->combine_snapshots()) impl_->refresh_effects();
    return true;
}

void AudioEngine::stop_snapshot(std::string_view name, float fade) {
    for (auto& a : impl_->snaps) {
        if (a.name != name) continue;
        a.target = 0.0f;
        a.rate = fade_rate(fade);
        if (std::isinf(a.rate)) a.weight = 0.0f;
    }
    std::erase_if(impl_->snaps, [](const Impl::ActiveSnapshot& a) { return a.target == 0.0f && a.weight == 0.0f; });
    if (impl_->combine_snapshots()) impl_->refresh_effects();
}

float AudioEngine::snapshot_weight(std::string_view name) const {
    for (const auto& a : impl_->snaps)
        if (a.name == name) return a.weight;
    return 0.0f;
}

std::vector<SnapshotState> AudioEngine::active_snapshots() const {
    std::vector<SnapshotState> out;
    for (const auto& a : impl_->snaps) out.push_back({a.name, a.weight, a.target});
    return out;
}

Status AudioEngine::play(scene::Scene& scene, Entity e) {
    scene::Scene* s = &scene;
    if (!s->world().alive(e)) return make_error(ErrorCode::NotFound, "entity is not in the audio scene");
    const auto* c = s->world().get<AudioSourceComponent>(e);
    if (!c) return make_error(ErrorCode::NotFound, "entity has no AudioSource");
    impl_->autostarted.insert(e);
    auto st = impl_->start_voice(e, *c, s->world_matrix(e));
    if (st) {
        impl_->voices[e].seen = impl_->frame;
        impl_->voices[e].paused = false;
    }
    return st;
}

void AudioEngine::stop(Entity e) {
    if (auto it = impl_->voices.find(e); it != impl_->voices.end() && it->second.sound) {
        it->second.virt = false;
        it->second.paused = false;
        ma_sound_stop(it->second.sound.get());
    }
}

void AudioEngine::set_paused(Entity e, bool paused) {
    auto it = impl_->voices.find(e);
    if (it == impl_->voices.end() || !it->second.sound) return;
    Voice& v = it->second;
    v.paused = paused && (v.paused || Impl::live(v));
    if (paused) {
        if (v.virt) impl_->make_real(v, false); // keep the virtual playhead
        else ma_sound_stop(v.sound.get());
    } else if (!v.virt && !ma_sound_at_end(v.sound.get())) {
        start_sound(v.sound.get(), false); // the next update decides whether it stays real
    }
}

bool AudioEngine::is_playing(Entity e) const {
    const auto it = impl_->voices.find(e);
    return it != impl_->voices.end() && Impl::live(it->second);
}

bool AudioEngine::set_sound_parameter(Entity e, std::string_view name, float value) {
    graph::SoundVoice* v = impl_->live_voice(e);
    return v && v->set_parameter(name, value);
}

std::optional<float> AudioEngine::sound_parameter(Entity e, std::string_view name) const {
    const graph::SoundVoice* v = impl_->live_voice(e);
    if (!v) return std::nullopt;
    const auto i = v->program().parameter_index(name);
    if (!i) return std::nullopt;
    return v->parameter(*i);
}

bool AudioEngine::trigger_sound(Entity e, std::string_view name) {
    graph::SoundVoice* v = impl_->live_voice(e);
    return v && v->trigger(name);
}

bool AudioEngine::is_live_sound(Entity e) const { return impl_->live_voice(e) != nullptr; }

bool AudioEngine::is_paused(Entity e) const {
    const auto it = impl_->voices.find(e);
    return it != impl_->voices.end() && it->second.sound && it->second.paused && !ma_sound_at_end(it->second.sound.get());
}

double AudioEngine::playback_seconds(Entity e) const {
    const auto it = impl_->voices.find(e);
    if (it == impl_->voices.end() || !it->second.sound) return 0.0;
    ma_sound* s = it->second.sound.get();
    ma_uint64 frames = 0;
    if (it->second.virt) frames = impl_->virtual_cursor(it->second).value_or(0);
    else ma_sound_get_cursor_in_pcm_frames(s, &frames);
    ma_uint32 rate = 0;
    ma_sound_get_data_format(s, nullptr, nullptr, &rate, nullptr, 0);
    return rate ? static_cast<double>(frames) / rate : 0.0;
}

bool AudioEngine::is_virtual(Entity e) const {
    const auto it = impl_->voices.find(e);
    return it != impl_->voices.end() && it->second.sound && it->second.virt;
}

Status AudioEngine::play_one_shot(std::string_view clip, const OneShot& o) {
    impl_->reap_one_shots();
    auto s = impl_->open(clip, o.bus, false);
    if (!s) return s.error();
    ma_sound* snd = s->get();
    // A one-shot cannot be reached to stop it: an endless sound graph (ADR-2605) would never end.
    if (const auto g = impl_->graph_sources.find(snd); g != impl_->graph_sources.end() && g->second->voice->length_frames() == 0) {
        impl_->uninit_sound(snd);
        return make_error(ErrorCode::InvalidArgument, "'" + std::string(clip) +
                                                           "' is an endless sound graph (duration 0); play it on an AudioSource");
    }
    ma_sound_set_volume(snd, std::max(0.0f, o.volume));
    ma_sound_set_pitch(snd, std::max(0.01f, o.pitch));
    const bool binaural = o.binaural && o.position && ma_engine_get_channels(&impl_->engine) == 2;
    ma_sound_set_spatialization_enabled(snd, o.position && !binaural ? MA_TRUE : MA_FALSE);
    if (o.position) ma_sound_set_position(snd, o.position->x, o.position->y, o.position->z);
    const std::string key(clip);
    if (o.max_instances > 0) {
        // Same-clip limit: the oldest live instances fade out to make room.
        std::size_t same = 0;
        for (const auto& x : impl_->one_shots) same += !x.dying && x.clip == key;
        for (auto& x : impl_->one_shots) {
            if (same < o.max_instances) break;
            if (x.dying || x.clip != key) continue;
            impl_->steal(x);
            --same;
        }
    }
    OneShotVoice v;
    v.binaural = binaural;
    if (const detail::VoiceFxParams fx{o.highpass, o.lowpass, o.distortion}; binaural || detail::active(fx, ma_engine_get_sample_rate(&impl_->engine))) {
        v.fx = impl_->make_fx(snd, fx);
        if (v.fx && binaural) {
            impl_->aim(*v.fx, snd);
            v.fx->bin_on.store(true, std::memory_order_release);
        }
        if (!v.fx) v.binaural = false;
        if (v.fx) {
            ma_node_attach_output_bus(v.fx.get(), 0, impl_->group_node(o.bus), 0);
            ma_node_attach_output_bus(snd, 0, v.fx.get(), 0);
        }
    }
    impl_->delay_start(snd, o.bus);
    ma_sound_start(snd);
    v.sound = std::move(s).value();
    v.clip = key;
    v.bus = o.bus;
    v.priority = std::clamp(o.priority, 0, 255);
    v.order = impl_->one_shot_order++;
    impl_->one_shots.push_back(std::move(v));
    const std::size_t cap = std::max<std::uint32_t>(1, impl_->options.max_one_shots);
    std::size_t alive = 0;
    for (const auto& x : impl_->one_shots) alive += !x.dying;
    for (auto& x : impl_->one_shots) {
        if (alive <= cap) break;
        if (x.dying) continue;
        impl_->steal(x);
        --alive;
    }
    impl_->reap_one_shots();
    impl_->arbitrate();
    return {};
}

Status AudioEngine::preload(std::string_view clip) {
    const std::string key(clip);
    if (impl_->preloaded.contains(key)) return {};
    // The resource manager reference-counts decoded data; keeping one idle sound alive keeps the
    // clip resident so later sounds of it start without decoding.
    auto s = impl_->open(clip, Bus::Sfx, false);
    if (!s) return s.error();
    impl_->preloaded.emplace(key, std::move(s).value());
    return {};
}

std::size_t AudioEngine::reload_clip(std::string_view clip) {
    const std::string key(clip);
    if (auto it = impl_->preloaded.find(key); it != impl_->preloaded.end()) {
        impl_->uninit_sound(it->second.get());
        impl_->preloaded.erase(it);
    }
    impl_->failed.erase(key);
    impl_->decoded_bytes.erase(key);
    impl_->clip_levels.erase(key);
    // Release every voice of the clip first: decoded data is shared and reference-counted, so
    // it is only read again once nothing holds it.
    struct Restart {
        Entity e;
        std::unique_ptr<ma_sound> old;
        bool stream;
        Bus bus;
        bool playing;
        float volume, pitch;
        bool looping, spatial;
        ma_vec3f position;
        float min_d, max_d, rolloff;
        ma_attenuation_model model;
    };
    std::vector<Restart> restarts;
    for (auto& [e, v] : impl_->voices) {
        if (v.clip != key || !v.sound) continue;
        ma_sound* s = v.sound.get();
        restarts.push_back({e, std::move(v.sound), v.stream, v.bus,
                            sounding(s) && ma_sound_at_end(s) != MA_TRUE, ma_sound_get_volume(s),
                            ma_sound_get_pitch(s), ma_sound_is_looping(s) == MA_TRUE,
                            ma_sound_is_spatialization_enabled(s) == MA_TRUE, ma_sound_get_position(s),
                            ma_sound_get_min_distance(s), ma_sound_get_max_distance(s), ma_sound_get_rolloff(s),
                            ma_sound_get_attenuation_model(s)});
        impl_->uninit_sound(s);
    }
    std::size_t restarted = 0;
    for (auto& r : restarts) {
        auto& v = impl_->voices[r.e];
        auto s = impl_->open(key, r.bus, r.stream);
        if (!s) {
            impl_->voices.erase(r.e); // the new file is broken; the source stays silent
            continue;
        }
        v.sound = std::move(s).value();
        ma_sound* n = v.sound.get();
        ma_sound_set_volume(n, r.volume);
        ma_sound_set_pitch(n, r.pitch);
        ma_sound_set_looping(n, r.looping ? MA_TRUE : MA_FALSE);
        ma_sound_set_spatialization_enabled(n, r.spatial ? MA_TRUE : MA_FALSE);
        ma_sound_set_position(n, r.position.x, r.position.y, r.position.z);
        ma_sound_set_min_distance(n, r.min_d);
        ma_sound_set_max_distance(n, r.max_d);
        ma_sound_set_rolloff(n, r.rolloff);
        ma_sound_set_attenuation_model(n, r.model);
        impl_->route(v); // through its filters again (ADR-0390, ADR-0096)
        if (r.playing) {
            ma_sound_start(n);
            ++restarted;
        }
    }
    return restarted;
}

void AudioEngine::set_bus_volume(Bus b, float v) {
    const auto i = static_cast<std::size_t>(b);
    if (i >= kBusCount) return;
    impl_->volume[i] = std::max(0.0f, v);
    impl_->apply_bus(b);
}
float AudioEngine::bus_volume(Bus b) const {
    const auto i = static_cast<std::size_t>(b);
    return i < kBusCount ? impl_->volume[i] : 0.0f;
}
void AudioEngine::set_bus_muted(Bus b, bool m) {
    const auto i = static_cast<std::size_t>(b);
    if (i >= kBusCount) return;
    impl_->muted[i] = m;
    impl_->apply_bus(b);
}
bool AudioEngine::bus_muted(Bus b) const {
    const auto i = static_cast<std::size_t>(b);
    return i < kBusCount && impl_->muted[i];
}

void AudioEngine::set_bus_lowpass(Bus b, float cutoff_hz) {
    const auto i = static_cast<std::size_t>(b);
    if (i >= kBusCount) return;
    impl_->lowpass[i] = std::isfinite(cutoff_hz) ? std::max(0.0f, cutoff_hz) : 0.0f;
    impl_->refresh_effects();
}
float AudioEngine::bus_lowpass(Bus b) const {
    const auto i = static_cast<std::size_t>(b);
    return i < kBusCount ? impl_->lowpass[i] : 0.0f;
}
void AudioEngine::set_bus_reverb_send(Bus b, float send) {
    const auto i = static_cast<std::size_t>(b);
    if (i == 0 || i >= kBusCount) return;
    impl_->send[i] = std::isfinite(send) ? std::clamp(send, 0.0f, 1.0f) : 0.0f;
    impl_->refresh_effects();
}
float AudioEngine::bus_reverb_send(Bus b) const {
    const auto i = static_cast<std::size_t>(b);
    return i < kBusCount ? impl_->send[i] : 0.0f;
}
void AudioEngine::set_reverb_decay(float decay) {
    impl_->decay = std::isfinite(decay) ? std::clamp(decay, 0.0f, 0.95f) : 0.7f;
    impl_->refresh_effects();
}
float AudioEngine::reverb_decay() const { return impl_->decay; }
void AudioEngine::set_reverb_damping(float damping) {
    impl_->damping = std::isfinite(damping) ? std::clamp(damping, 0.0f, 1.0f) : kDefaultDamping;
    impl_->refresh_effects();
}
float AudioEngine::reverb_damping() const { return impl_->damping; }

Status AudioEngine::set_reverb_impulse(std::string_view clip) {
    if (!clip.empty()) {
        auto imp = impl_->load_impulse(clip);
        if (!imp) return imp.error();
    }
    impl_->impulse = std::string(clip);
    impl_->impulse_samples.reset();
    impl_->update_impulse();
    return {};
}

Status AudioEngine::set_reverb_impulse(std::span<const float> left, std::span<const float> right, std::uint32_t rate) {
    if (right.empty()) right = left;
    if (left.empty() || left.size() != right.size() || rate == 0)
        return make_error(ErrorCode::InvalidArgument, "reverb impulse: left and right need the same non-zero length and a rate");
    const std::uint32_t out_rate = sample_rate();
    const double step = static_cast<double>(rate) / out_rate;
    const auto frames = static_cast<std::size_t>(std::ceil(static_cast<double>(left.size()) / step));
    if (frames > detail::Convolver::kMaxLength) return make_error(ErrorCode::LimitExceeded, "reverb impulse is longer than 10 s at 96 kHz");
    auto imp = std::make_shared<Impl::Impulse>();
    imp->left.resize(frames);
    imp->right.resize(frames);
    for (std::size_t i = 0; i < frames; ++i) { // linear resampling to the engine rate
        const double t = static_cast<double>(i) * step;
        const auto a = std::min(static_cast<std::size_t>(t), left.size() - 1), b = std::min(a + 1, left.size() - 1);
        const auto w = static_cast<float>(t - static_cast<double>(a));
        imp->left[i] = left[a] + (left[b] - left[a]) * w;
        imp->right[i] = right[a] + (right[b] - right[a]) * w;
    }
    if (auto st = Impl::normalise_impulse(*imp); !st) return st;
    impl_->impulse.clear();
    impl_->impulse_samples = std::move(imp);
    impl_->update_impulse();
    return {};
}

void AudioEngine::clear_reverb_impulse() {
    impl_->impulse.clear();
    impl_->impulse_samples.reset();
    impl_->update_impulse();
}

std::string AudioEngine::reverb_impulse() const { return impl_->impulse; }
bool AudioEngine::reverb_convolving() const noexcept { return impl_->reverb_node.convolving.load(std::memory_order_relaxed); }

std::size_t AudioEngine::render(float* out, std::size_t frames) {
    if (impl_->device || !out || frames == 0) return 0;
    return static_cast<std::size_t>(timed_read(&impl_->engine, impl_->mix, out, frames));
}

void AudioEngine::reset_mix_profile() noexcept {
    auto& m = impl_->mix;
    for (auto* a : {&m.blocks, &m.frames, &m.total_ns, &m.last_ns, &m.peak_ns}) a->store(0, std::memory_order_relaxed);
    m.last_frames.store(0, std::memory_order_relaxed);
    m.peak_load.store(0, std::memory_order_relaxed);
}

AudioStats AudioEngine::stats() const {
    AudioStats st;
    st.device = impl_->device;
    st.voices = static_cast<std::uint32_t>(impl_->voices.size());
    for (const auto& [e, v] : impl_->voices) {
        if (!Impl::live(v)) continue;
        ++st.playing;
        if (v.virt) ++st.virtual_voices;
        else ++st.real;
    }
    for (const auto& o : impl_->one_shots) {
        if (o.dying) continue;
        ++st.one_shots;
        if (sounding(o.sound.get()) && !ma_sound_at_end(o.sound.get())) ++st.real;
    }
    st.stolen = impl_->stolen;
    st.virtualised = impl_->virtualised;
    st.clips_loaded = static_cast<std::uint32_t>(impl_->loaded.size());
    st.load_errors = impl_->load_errors;
    {
        const auto& m = impl_->mix;
        st.mix_blocks = m.blocks.load(std::memory_order_relaxed);
        st.mix_frames = m.frames.load(std::memory_order_relaxed);
        st.mix_ms_last = static_cast<double>(m.last_ns.load(std::memory_order_relaxed)) * 1e-6;
        st.mix_ms_peak = static_cast<double>(m.peak_ns.load(std::memory_order_relaxed)) * 1e-6;
        st.mix_ms_mean = st.mix_blocks ? static_cast<double>(m.total_ns.load(std::memory_order_relaxed)) * 1e-6 / static_cast<double>(st.mix_blocks) : 0.0;
        const std::uint32_t lf = m.last_frames.load(std::memory_order_relaxed);
        const std::uint32_t rate = ma_engine_get_sample_rate(&impl_->engine);
        st.mix_load = lf && rate ? st.mix_ms_last * 1e-3 * rate / lf : 0.0;
        st.mix_load_peak = m.peak_load.load(std::memory_order_relaxed);
    }
    for (const auto& c : clip_memory()) {
        ++st.resident_clips;
        st.decoded_bytes += c.bytes;
    }
    return st;
}

std::optional<float> AudioEngine::clip_level(std::string_view clip) const {
    const auto it = impl_->clip_levels.find(std::string(clip));
    if (it == impl_->clip_levels.end()) return std::nullopt;
    return it->second;
}

std::vector<ClipMemory> AudioEngine::clip_memory() const {
    // A decoded clip stays in the resource manager while a sound references it: a voice, a live
    // one-shot or a preload. Streamed voices hold only their stream buffers and are not listed.
    std::unordered_set<std::string> held;
    for (const auto& [e, v] : impl_->voices)
        if (v.sound && !v.stream) held.insert(v.clip);
    for (const auto& o : impl_->one_shots)
        if (o.sound) held.insert(o.clip);
    for (const auto& [k, snd] : impl_->preloaded) held.insert(k);
    std::vector<ClipMemory> out;
    for (const auto& c : held)
        if (const auto it = impl_->decoded_bytes.find(c); it != impl_->decoded_bytes.end()) out.push_back({c, it->second});
    std::sort(out.begin(), out.end(), [](const ClipMemory& a, const ClipMemory& b) {
        return a.bytes != b.bytes ? a.bytes > b.bytes : a.clip < b.clip;
    });
    return out;
}

AcousticState AudioEngine::acoustics() const {
    const auto& ac = impl_->ac;
    AcousticState st;
    st.zone = ac.zone;
    st.zone_weight = ac.zone_w;
    st.underwater = ac.underwater;
    st.decay = ac.decay;
    st.damping = ac.damping;
    st.send = ac.send;
    st.lowpass = ac.lowpass;
    st.duck = impl_->duck_gain;
    st.snapshot_gain = impl_->snap_gain;
    st.rays = ac.rays;
    st.occluded = ac.occluded;
    return st;
}

std::optional<OcclusionState> AudioEngine::occlusion(Entity e) const {
    const auto it = impl_->voices.find(e);
    if (it == impl_->voices.end() || !it->second.sound || !it->second.occl_traced) return std::nullopt;
    const Voice& v = it->second;
    return OcclusionState{v.occl_blocked, v.occl_gain, v.lpf ? v.occl_cut : 0.0f};
}

// ---- systems and binding ------------------------------------------------------------------------

namespace {
struct Binding {
    AudioEngine* engine{nullptr};
};
} // namespace

void bind(scene::Scene& scene, AudioEngine* engine) {
    if (auto* b = scene.world().resource<Binding>()) b->engine = engine;
    else scene.world().set_resource<Binding>().engine = engine;
}

AudioEngine* engine_of(scene::Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->engine : nullptr;
}

void add_audio_systems(gameplay::Simulation& sim, AudioEngine& engine) {
    AudioEngine* a = &engine;
    sim.add_system("audio.bind", gameplay::Phase::PreUpdate, [a](scene::Scene& scene, const gameplay::FrameTime&) {
        if (engine_of(scene) != a) bind(scene, a);
    });
    // Parallel (ADR-0502): reads the scene and physics queries, writes only the audio engine.
    // audio.bind has set the binding resource in PreUpdate, so the check below does not make a
    // structural change in a normal frame; if it ever does, the scheduler reports it.
    sim.add_system(
        "audio.update", gameplay::Phase::PostUpdate,
        [a](scene::Scene& scene, const gameplay::FrameTime& t) {
            if (engine_of(scene) != a) bind(scene, a);
            a->update(scene, t.dt);
        },
        audio_update_options());
}

gameplay::SystemOptions audio_update_options() {
    gameplay::SystemOptions o;
    o.parallel = true;
    o.reads = {"Transform", "Hierarchy", "AudioSourceComponent", "AudioListenerComponent", "ReverbZoneComponent", "AcousticMaterialComponent", "WaterComponent", "CameraComponent", "physics"};
    o.writes = {"audio"};
    return o;
}

bool audio_disabled_by_env() noexcept {
    const char* v = std::getenv("GAMUT_NO_AUDIO");
    return v && *v && std::strcmp(v, "0") != 0;
}

// ---- WAV writer ----------------------------------------------------------------------------------

std::vector<std::uint8_t> encode_wav(const float* data, std::size_t frames, std::uint32_t channels, std::uint32_t rate) {
    const std::uint64_t samples = static_cast<std::uint64_t>(frames) * channels;
    const std::uint64_t bytes = samples * 2;
    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(44 + bytes));
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    auto u16 = [&](std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v));
        out.push_back(static_cast<std::uint8_t>(v >> 8));
    };
    auto tag = [&](const char* t) { out.insert(out.end(), t, t + 4); };
    tag("RIFF");
    u32(static_cast<std::uint32_t>(36 + bytes));
    tag("WAVE");
    tag("fmt ");
    u32(16);
    u16(1); // PCM
    u16(static_cast<std::uint16_t>(channels));
    u32(rate);
    u32(rate * channels * 2);
    u16(static_cast<std::uint16_t>(channels * 2));
    u16(16);
    tag("data");
    u32(static_cast<std::uint32_t>(bytes));
    for (std::uint64_t i = 0; i < samples; ++i) {
        const float v = std::clamp(data[i], -1.0f, 1.0f);
        u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lrint(v * 32767.0f))));
    }
    return out;
}

Status write_wav(const fs::Path& path, const float* data, std::size_t frames, std::uint32_t channels, std::uint32_t rate) {
    if (channels == 0 || rate == 0) return make_error(ErrorCode::InvalidArgument, "write_wav: channels and rate must be > 0");
    if (static_cast<std::uint64_t>(frames) * channels * 2 > 0xFFFFFFFFull - 44)
        return make_error(ErrorCode::LimitExceeded, "write_wav: file too large");
    return fs::write_atomic(path, encode_wav(data, frames, channels, rate));
}

namespace {
// Decodes `bytes` to f32; `mono`, when given, receives the channel-averaged samples.
Result<ClipInfo> decode_clip(std::span<const std::uint8_t> bytes, std::uint64_t max_frames, std::vector<float>* mono) {
    if (bytes.empty()) return make_error(ErrorCode::ParseError, "audio clip is empty");
    // A sound graph (ADR-2512) is JSON text: synthesise it at 48 kHz like the engine would.
    std::size_t lead = 0;
    while (lead < bytes.size() && (bytes[lead] == ' ' || bytes[lead] == '\t' || bytes[lead] == '\n' || bytes[lead] == '\r')) ++lead;
    if (lead < bytes.size() && bytes[lead] == '{') {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        // An endless live graph (ADR-2605) is valid but has no length to report or analyse.
        if (auto program = graph::compile_sound_graph_text(text); program && (*program)->endless()) {
            if (mono) return make_error(ErrorCode::InvalidArgument, "sound graph: an endless graph (duration 0) has no samples to analyse");
            return ClipInfo{(*program)->channels(), 48000, 0};
        }
        auto sound = graph::render_sound_graph_text(text, 48000);
        if (!sound) return make_error(ErrorCode::ParseError, "sound graph: " + sound.error().message);
        ClipInfo info{sound->channels, sound->sample_rate, sound->frames()};
        if (info.frames > max_frames) return make_error(ErrorCode::LimitExceeded, "audio clip is longer than the allowed length");
        if (mono) {
            mono->resize(static_cast<std::size_t>(info.frames));
            for (std::size_t f = 0; f < mono->size(); ++f) {
                float sum = 0;
                for (std::uint32_t c = 0; c < info.channels; ++c) sum += sound->samples[f * info.channels + c];
                (*mono)[f] = sum / static_cast<float>(info.channels);
            }
        }
        return info;
    }
    // f32 output so every decoder goes through the same conversion path the engine uses.
    const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 0, 0);
    ma_decoder decoder;
    const ma_result r = ma_decoder_init_memory(bytes.data(), bytes.size(), &config, &decoder);
    if (r != MA_SUCCESS)
        return make_error(ErrorCode::ParseError, std::string("unrecognised audio data: ") + ma_result_description(r));
    ClipInfo info;
    info.channels = decoder.outputChannels;
    info.sample_rate = decoder.outputSampleRate;
    Status status{};
    if (info.channels == 0 || info.channels > MA_MAX_CHANNELS || info.sample_rate == 0) {
        status = make_error(ErrorCode::ParseError, "audio clip has no channels or no sample rate");
    } else {
        constexpr ma_uint64 kChunk = 4096;
        std::vector<float> scratch(static_cast<std::size_t>(kChunk) * info.channels);
        for (;;) {
            ma_uint64 got = 0;
            const ma_result rr = ma_decoder_read_pcm_frames(&decoder, scratch.data(), kChunk, &got);
            info.frames += got;
            if (mono && info.frames <= max_frames) {
                const std::size_t base = mono->size();
                mono->resize(base + static_cast<std::size_t>(got));
                const float k = 1.0f / static_cast<float>(info.channels);
                for (std::size_t f = 0; f < static_cast<std::size_t>(got); ++f) {
                    float sum = 0;
                    for (std::uint32_t c = 0; c < info.channels; ++c) sum += scratch[f * info.channels + c];
                    (*mono)[base + f] = sum * k;
                }
            }
            if (info.frames > max_frames) {
                status = make_error(ErrorCode::LimitExceeded, "audio clip is longer than the allowed length");
                break;
            }
            if (rr == MA_AT_END || got == 0) break;
            if (rr != MA_SUCCESS) {
                status = make_error(ErrorCode::ParseError, std::string("audio decode failed: ") + ma_result_description(rr));
                break;
            }
        }
        if (status.ok() && info.frames == 0) status = make_error(ErrorCode::ParseError, "audio clip contains no samples");
    }
    ma_decoder_uninit(&decoder);
    if (!status.ok()) return std::move(status).error();
    return info;
}
} // namespace

Result<ClipInfo> inspect_clip(std::span<const std::uint8_t> bytes, std::uint64_t max_frames) {
    return decode_clip(bytes, max_frames, nullptr);
}

Result<MonoClip> decode_clip_mono(std::span<const std::uint8_t> bytes, std::uint64_t max_frames) {
    MonoClip out;
    auto info = decode_clip(bytes, max_frames, &out.samples);
    if (!info) return std::move(info).error();
    out.sample_rate = info->sample_rate;
    return out;
}

} // namespace gamut::audio
