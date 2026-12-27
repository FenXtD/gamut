// SPDX-License-Identifier: Apache-2.0
// Opt-in microphone capture and voice activity detection (ADR-0393).
#include "gamut/audio/microphone.hpp"

#include "gamut/core/log.hpp"

#include <miniaudio.h>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace gamut::audio {

namespace {
constexpr float kFrameSeconds = 0.010f;
constexpr float kSilentDb = -100.0f;
} // namespace

VoiceDetector::VoiceDetector(VoiceDetectorSettings s) : s_(s) {
    s_.onset = std::max(0.0f, s_.onset);
    s_.hangover = std::max(0.0f, s_.hangover);
    s_.floor_window = std::max(0.06f, s_.floor_window);
    s_.floor_smoothing = std::max(0.001f, s_.floor_smoothing);
    s_.highpass = std::max(0.0f, s_.highpass);
}

void VoiceDetector::reset() {
    a_ = {};
    rate_ = 0;
    frame_len_ = frame_fill_ = 0;
    frame_energy_ = 0;
    hp_x_ = hp_y_ = 0;
    above_ = below_ = 0;
    floor_set_ = false;
    block_count_ = block_next_ = 0;
    block_min_ = 0;
    block_time_ = 0;
}

void VoiceDetector::feed(const float* mono, std::size_t count, std::uint32_t sample_rate) {
    if (!mono || count == 0) return;
    sample_rate = std::clamp<std::uint32_t>(sample_rate, 8000, 192000);
    if (sample_rate != rate_) {
        rate_ = sample_rate;
        frame_len_ = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(kFrameSeconds * sample_rate)));
        frame_fill_ = 0;
        frame_energy_ = 0;
        // One-pole high-pass: y = a * (y + x - x_prev).
        const float rc = s_.highpass > 0 ? 1.0f / (2.0f * std::numbers::pi_v<float> * s_.highpass) : 1e9f;
        const float dt = 1.0f / static_cast<float>(sample_rate);
        hp_a_ = rc / (rc + dt);
    }
    for (std::size_t i = 0; i < count; ++i) {
        float x = mono[i];
        if (!std::isfinite(x)) x = 0;
        const float y = hp_a_ * (hp_y_ + x - hp_x_);
        hp_x_ = x;
        hp_y_ = y;
        frame_energy_ += static_cast<double>(y) * y;
        if (++frame_fill_ >= frame_len_) frame_done(static_cast<float>(frame_len_) / static_cast<float>(rate_));
    }
}

void VoiceDetector::frame_done(float seconds) {
    const double mean = frame_energy_ / static_cast<double>(std::max<std::size_t>(1, frame_fill_));
    frame_energy_ = 0;
    frame_fill_ = 0;
    const float db = mean > 1e-10 ? std::max(kSilentDb, static_cast<float>(10.0 * std::log10(mean))) : kSilentDb;
    a_.level_db = db;
    a_.seconds += seconds;

    if (!floor_set_) {
        a_.floor_db = db;
        block_min_ = db;
        floor_set_ = true;
    }
    // Minimum statistics: the quietest frame in the current block and the last kBlocks - 1 blocks.
    block_min_ = std::min(block_min_, db);
    block_time_ += seconds;
    float target = block_min_;
    for (int i = 0; i < block_count_; ++i) target = std::min(target, blocks_[i]);
    if (block_time_ >= s_.floor_window / kBlocks) {
        blocks_[block_next_] = block_min_;
        block_next_ = (block_next_ + 1) % (kBlocks - 1);
        block_count_ = std::min(block_count_ + 1, kBlocks - 1);
        block_min_ = db;
        block_time_ = 0;
    }
    if (target < a_.floor_db) a_.floor_db = target;
    else a_.floor_db += (target - a_.floor_db) * (1.0f - std::exp(-seconds / s_.floor_smoothing));

    const bool speech = db >= a_.floor_db + s_.margin_db && db >= s_.min_db;
    if (speech) {
        above_ += seconds;
        below_ = 0;
    } else {
        below_ += seconds;
        if (!a_.speaking) above_ = 0;
    }
    if (!a_.speaking && above_ >= s_.onset) {
        a_.speaking = true;
        a_.speech_seconds = above_;
    } else if (a_.speaking) {
        a_.speech_seconds += seconds;
        if (below_ >= s_.hangover) {
            a_.speaking = false;
            a_.last_utterance_seconds = std::max(0.0f, a_.speech_seconds - below_);
            a_.speech_seconds = 0;
            ++a_.utterances;
            above_ = 0;
        }
    }
}

// ---- capture device ----

struct Microphone::Device {
    ma_device device{};
    bool ok{false};
};

namespace {
// pUserData is the Microphone, which outlives the device (stop() uninitialises it first). The
// callback must not block: feed_realtime only try_locks the detector (ADR-1300).
void capture_cb(ma_device* d, void*, const void* input, ma_uint32 frames) {
    auto* self = static_cast<Microphone*>(d->pUserData);
    if (self && input) self->feed_realtime(static_cast<const float*>(input), frames, d->sampleRate);
}
} // namespace

Microphone::Microphone() = default;

Microphone::~Microphone() { stop(); }

Status Microphone::start(const MicrophoneOptions& options) {
    stop();
    {
        std::lock_guard lock(m_);
        vad_ = VoiceDetector(options.detector);
    }
    if (!allowed_)
        return make_error(ErrorCode::DeviceError, "microphone unavailable: audio runs without devices");
    auto dev = std::make_unique<Device>();
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = 1;
    cfg.sampleRate = std::clamp<std::uint32_t>(options.sample_rate, 8000, 48000);
    cfg.dataCallback = capture_cb;
    cfg.pUserData = this;
    ma_result r = ma_device_init(nullptr, &cfg, &dev->device);
    if (r != MA_SUCCESS)
        return make_error(ErrorCode::DeviceError, std::string("no microphone: ") + ma_result_description(r));
    dev->ok = true;
    r = ma_device_start(&dev->device);
    if (r != MA_SUCCESS) {
        ma_device_uninit(&dev->device);
        return make_error(ErrorCode::DeviceError, std::string("microphone did not start: ") + ma_result_description(r));
    }
    dev_ = std::move(dev);
    {
        std::lock_guard lock(m_);
        device_on_ = true;
    }
    GAMUT_LOG_INFO("audio", "microphone on ({} Hz); audio is analysed and discarded", dev_->device.sampleRate);
    return {};
}

void Microphone::stop() {
    if (dev_) {
        if (dev_->ok) ma_device_uninit(&dev_->device); // stops the callback before returning
        dev_.reset();
        GAMUT_LOG_INFO("audio", "microphone off");
    }
    std::lock_guard lock(m_);
    device_on_ = false;
    fed_ = false;
    vad_.reset();
    rt_fill_ = 0; // the capture callback has stopped (ma_device_uninit above)
}

bool Microphone::active() const {
    std::lock_guard lock(m_);
    return device_on_ || fed_;
}

MicrophoneState Microphone::state() const {
    std::lock_guard lock(m_);
    return {device_on_ || fed_, vad_.activity()};
}

void Microphone::feed(const float* mono, std::size_t count, std::uint32_t sample_rate) {
    std::lock_guard lock(m_);
    fed_ = true;
    vad_.feed(mono, count, sample_rate);
}

void Microphone::feed_realtime(const float* mono, std::size_t count, std::uint32_t sample_rate) noexcept {
    if (!mono || count == 0) return;
    // A backlog recorded at another rate cannot be analysed with the new one: drop it.
    if (rt_fill_ && rt_rate_ != sample_rate) {
        rt_dropped_.fetch_add(rt_fill_, std::memory_order_relaxed);
        rt_fill_ = 0;
    }
    std::unique_lock lock(m_, std::try_to_lock);
    if (lock.owns_lock()) {
        fed_ = true;
        if (rt_fill_) vad_.feed(rt_backlog_.get(), rt_fill_, rt_rate_);
        rt_fill_ = 0;
        vad_.feed(mono, count, sample_rate);
        return;
    }
    const std::size_t room = kRealtimeBacklog - rt_fill_;
    const std::size_t keep = std::min(room, count);
    std::copy_n(mono, keep, rt_backlog_.get() + rt_fill_);
    rt_fill_ += keep;
    rt_rate_ = sample_rate;
    if (keep < count) rt_dropped_.fetch_add(count - keep, std::memory_order_relaxed);
}

void Microphone::configure(const VoiceDetectorSettings& s) {
    std::lock_guard lock(m_);
    vad_ = VoiceDetector(s);
}

} // namespace gamut::audio
