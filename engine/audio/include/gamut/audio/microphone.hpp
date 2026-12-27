// SPDX-License-Identifier: Apache-2.0
// Opt-in microphone input with voice activity detection (ADR-0393).
//
// Nothing listens until a game asks: the capture device is opened only by Microphone::start, and
// closed by stop() or when the engine is destroyed. Captured samples are analysed in the device
// callback and thrown away; only levels and a speaking flag leave this class, so no recording is
// ever kept in memory or written anywhere.
#pragma once

#include "gamut/core/result.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace gamut::audio {

struct VoiceDetectorSettings {
    float margin_db{10.0f};   // a frame is speech when this far above the noise floor...
    float min_db{-50.0f};     // ...and at least this loud (dBFS)
    float onset{0.06f};       // seconds of speech frames before `speaking` turns on
    float hangover{0.30f};    // seconds of silence before it turns off again
    float floor_window{3.0f};     // seconds: the floor is the quietest frame in this window
    float floor_smoothing{0.5f};  // seconds (time constant) for the floor to rise to it
    float highpass{100.0f};   // Hz, removes rumble and handling noise before measuring
};

struct VoiceActivity {
    bool speaking{false};
    float level_db{-100.0f};           // last 10 ms frame, dBFS after the high-pass
    float floor_db{-100.0f};           // estimated room noise, dBFS
    float speech_seconds{0.0f};        // length of the utterance in progress (0 when silent)
    float last_utterance_seconds{0.0f};
    std::uint32_t utterances{0};       // utterances that have ended
    double seconds{0.0};               // audio analysed in total
};

// Energy-based voice activity detector over 10 ms frames. The noise floor is the quietest frame of
// the last `floor_window` seconds (minimum statistics): speech has gaps between words that keep it
// at the room's level, while a fan that switches on becomes the floor within the window. A frame is
// speech above floor + margin and `min_db`; onset and hangover timers keep breaths and clicks from
// toggling it. Deterministic; no allocation per call.
class VoiceDetector {
public:
    explicit VoiceDetector(VoiceDetectorSettings s = {});
    void reset();
    // Feeds mono samples at `sample_rate` (any rate from 8 to 192 kHz).
    void feed(const float* mono, std::size_t count, std::uint32_t sample_rate);
    [[nodiscard]] const VoiceActivity& activity() const noexcept { return a_; }
    [[nodiscard]] const VoiceDetectorSettings& settings() const noexcept { return s_; }

private:
    void frame_done(float seconds);
    VoiceDetectorSettings s_;
    VoiceActivity a_;
    std::uint32_t rate_{0};
    std::size_t frame_len_{0}, frame_fill_{0};
    double frame_energy_{0};
    float hp_x_{0}, hp_y_{0}, hp_a_{1};
    float above_{0}, below_{0};
    bool floor_set_{false};
    static constexpr int kBlocks = 6;
    float blocks_[kBlocks]{};
    int block_count_{0}, block_next_{0};
    float block_min_{0}, block_time_{0};
};

struct MicrophoneOptions {
    VoiceDetectorSettings detector{};
    std::uint32_t sample_rate{16000};
};

struct MicrophoneState {
    bool active{false};     // a capture device is open, or samples were fed since start/feed
    VoiceActivity voice{};
};

class Microphone {
public:
    Microphone();
    ~Microphone();
    Microphone(const Microphone&) = delete;
    Microphone& operator=(const Microphone&) = delete;

    // Opens the default capture device. Fails with DeviceError when there is none, permission is
    // refused or audio is disabled (GAMUT_NO_AUDIO / null device); the game should carry on
    // without voice. Starting again restarts the detector with the new settings.
    Status start(const MicrophoneOptions& options = {});
    void stop();
    [[nodiscard]] bool active() const;
    [[nodiscard]] MicrophoneState state() const;

    // Feeds samples from elsewhere (a platform capture API, a test, a recorded clip) through the
    // same detector, without a device. Marks the microphone active until stop().
    void feed(const float* mono, std::size_t count, std::uint32_t sample_rate);
    // Real-time variant of feed() for audio callbacks (the capture device uses it): never blocks
    // and never allocates. When the detector is busy (state() or configure() hold it on another
    // thread) the samples wait in a preallocated backlog of kRealtimeBacklog samples and are
    // analysed, in order, by the next call that gets the lock, so results match feed(). Samples
    // that do not fit are dropped and counted in realtime_dropped(). One real-time thread at a time.
    void feed_realtime(const float* mono, std::size_t count, std::uint32_t sample_rate) noexcept;
    [[nodiscard]] std::uint64_t realtime_dropped() const noexcept { return rt_dropped_.load(std::memory_order_relaxed); }
    static constexpr std::size_t kRealtimeBacklog = 48000; // 1 s at 48 kHz
    // Replaces the detector settings (and resets it) without touching the device.
    void configure(const VoiceDetectorSettings& s);

    void set_device_allowed(bool allowed) noexcept { allowed_ = allowed; }

    struct Device;

private:
    mutable std::mutex m_;
    VoiceDetector vad_;
    bool fed_{false};
    bool device_on_{false};  // guarded by m_
    bool allowed_{true};
    std::unique_ptr<Device> dev_;
    // Real-time backlog: only the feed_realtime thread touches it (ADR-1300).
    std::unique_ptr<float[]> rt_backlog_{new float[kRealtimeBacklog]};
    std::size_t rt_fill_{0};
    std::uint32_t rt_rate_{0};
    std::atomic<std::uint64_t> rt_dropped_{0};
};

} // namespace gamut::audio
