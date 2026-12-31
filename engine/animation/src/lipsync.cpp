// SPDX-License-Identifier: Apache-2.0
// Lip sync, part 2: timing, voice analysis, coarticulation and the LipSync component (ADR-0349).
#include "gamut/animation/lipsync.hpp"
#include "gamut/animation/animation.hpp"
#include "face_channels.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <numbers>

namespace gamut::animation {

using scene::Entity;
using scene::Scene;

namespace {

constexpr std::array<std::string_view, kVisemeCount> kVisemeNames{"sil", "PP", "FF", "TH", "DD", "kk", "CH", "SS",
                                                                  "nn",  "RR", "aa", "E",  "ih", "oh", "ou"};
// Oculus / Ready Player Me blend shape suffixes ("viseme_aa"), same order.
constexpr std::array<std::string_view, kVisemeCount> kVisemeTargets{
    "viseme_sil", "viseme_PP", "viseme_FF", "viseme_TH", "viseme_DD", "viseme_kk", "viseme_CH", "viseme_SS",
    "viseme_nn",  "viseme_RR", "viseme_aa", "viseme_E",  "viseme_I",  "viseme_O",  "viseme_U"};

float clamp01(float v) noexcept { return std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f); }

// Diphthong second halves.
bool diphthong(Phoneme p, Viseme& second) noexcept {
    switch (p) {
    case Phoneme::AW: second = Viseme::OU; return true;
    case Phoneme::AY: second = Viseme::IH; return true;
    case Phoneme::OY: second = Viseme::IH; return true;
    case Phoneme::EY: second = Viseme::IH; return true;
    case Phoneme::OW: second = Viseme::OU; return true;
    default: return false;
    }
}

// Dominance of each viseme (Cohen-Massaro): magnitude and how far it spreads into neighbours.
struct Dominance {
    float strength, spread;
};
constexpr std::array<Dominance, kVisemeCount> kDominance{{
    {0.9f, 1.0f},  // sil
    {2.2f, 0.75f}, // PP: lips must close
    {1.7f, 0.8f},  // FF: lip to teeth
    {0.6f, 1.0f},  // TH
    {0.45f, 1.0f}, // DD
    {0.4f, 1.0f},  // kk
    {1.2f, 0.9f},  // CH
    {0.9f, 0.9f},  // SS
    {0.45f, 1.0f}, // nn
    {0.9f, 1.0f},  // RR
    {1.0f, 1.25f}, // aa
    {1.0f, 1.25f}, // E
    {1.0f, 1.25f}, // ih
    {1.1f, 1.3f},  // oh
    {1.3f, 1.35f}, // ou: rounding anticipates early
}};

using MS = MouthShape;
constexpr std::size_t ix(MS s) { return static_cast<std::size_t>(s); }
constexpr MouthWeights shape(std::initializer_list<std::pair<MS, float>> l) {
    MouthWeights w{};
    for (const auto& [s, v] : l) w[ix(s)] = v;
    return w;
}
const std::array<MouthWeights, kVisemeCount> kVisemeShapes{
    MouthWeights{},                                                                                           // sil
    shape({{MS::JawOpen, 0.03f}, {MS::MouthClose, 0.55f}, {MS::Press, 0.5f}, {MS::RollLower, 0.12f}, {MS::RollUpper, 0.12f}}), // PP
    shape({{MS::JawOpen, 0.1f}, {MS::RollLower, 0.65f}, {MS::UpperUp, 0.25f}, {MS::MouthClose, 0.1f}}),         // FF
    shape({{MS::JawOpen, 0.2f}, {MS::TongueOut, 0.35f}, {MS::LowerDown, 0.1f}}),                                // TH
    shape({{MS::JawOpen, 0.22f}, {MS::Stretch, 0.15f}, {MS::LowerDown, 0.15f}}),                                // DD
    shape({{MS::JawOpen, 0.3f}, {MS::Stretch, 0.15f}}),                                                         // kk
    shape({{MS::JawOpen, 0.18f}, {MS::Funnel, 0.5f}, {MS::Pucker, 0.25f}, {MS::UpperUp, 0.2f}, {MS::LowerDown, 0.2f}}), // CH
    shape({{MS::JawOpen, 0.08f}, {MS::Stretch, 0.35f}, {MS::Smile, 0.15f}, {MS::UpperUp, 0.1f}, {MS::LowerDown, 0.1f}}), // SS
    shape({{MS::JawOpen, 0.18f}, {MS::Stretch, 0.1f}}),                                                         // nn
    shape({{MS::JawOpen, 0.18f}, {MS::Funnel, 0.35f}, {MS::Pucker, 0.25f}}),                                    // RR
    shape({{MS::JawOpen, 0.7f}, {MS::LowerDown, 0.3f}, {MS::UpperUp, 0.1f}}),                                   // aa
    shape({{MS::JawOpen, 0.45f}, {MS::Stretch, 0.35f}, {MS::Smile, 0.15f}, {MS::LowerDown, 0.2f}}),             // E
    shape({{MS::JawOpen, 0.25f}, {MS::Stretch, 0.45f}, {MS::Smile, 0.25f}}),                                    // ih
    shape({{MS::JawOpen, 0.5f}, {MS::Funnel, 0.55f}, {MS::Pucker, 0.15f}}),                                     // oh
    shape({{MS::JawOpen, 0.2f}, {MS::Pucker, 0.75f}, {MS::Funnel, 0.35f}}),                                     // ou
};

// Sided shapes answer to both conventions: "_L"/"_R" (Ready Player Me, VRM) and ARKit's
// "Left"/"Right" (Apple ARKit, MIMIC, ADR-0730).
constexpr std::string_view kJaw[] = {"jawOpen"};
constexpr std::string_view kClose[] = {"mouthClose"};
constexpr std::string_view kFunnel[] = {"mouthFunnel"};
constexpr std::string_view kPucker[] = {"mouthPucker"};
constexpr std::string_view kStretch[] = {"mouthStretch_L", "mouthStretch_R", "mouthStretchLeft", "mouthStretchRight", "mouthStretch"};
constexpr std::string_view kSmile[] = {"mouthSmile_L", "mouthSmile_R", "mouthSmileLeft", "mouthSmileRight", "mouthSmile"};
constexpr std::string_view kRollLower[] = {"mouthRollLower"};
constexpr std::string_view kRollUpper[] = {"mouthRollUpper"};
constexpr std::string_view kUpperUp[] = {"mouthUpperUp_L", "mouthUpperUp_R", "mouthUpperUpLeft", "mouthUpperUpRight", "mouthUpperUp"};
constexpr std::string_view kLowerDown[] = {"mouthLowerDown_L", "mouthLowerDown_R", "mouthLowerDownLeft", "mouthLowerDownRight", "mouthLowerDown"};
constexpr std::string_view kPress[] = {"mouthPress_L", "mouthPress_R", "mouthPressLeft", "mouthPressRight", "mouthPress"};
constexpr std::string_view kTongue[] = {"tongueOut"};
constexpr std::array<std::span<const std::string_view>, kMouthShapeCount> kShapeTargets{
    kJaw, kClose, kFunnel, kPucker, kStretch, kSmile, kRollLower, kRollUpper, kUpperUp, kLowerDown, kPress, kTongue};

// Remaps every key of a track through a monotonic time warp.
template <class F>
void warp(LipSyncTrack& t, F&& f) {
    for (auto& k : t.phonemes) {
        k.start = f(k.start);
        k.end = std::max(k.start, f(k.end));
    }
}

void make_visemes(LipSyncTrack& t) {
    t.visemes.clear();
    t.visemes.reserve(t.phonemes.size() + t.phonemes.size() / 4 + 2);
    for (std::size_t i = 0; i < t.phonemes.size(); ++i) {
        const PhonemeKey& k = t.phonemes[i];
        if (k.end <= k.start) continue;
        if (is_pause(k.phoneme)) {
            t.visemes.push_back({Viseme::Sil, k.start, k.end, 1.0f});
            continue;
        }
        if (k.phoneme == Phoneme::HH) {
            // /h/ has no lip shape of its own: it pre-shapes the following vowel, weakly.
            Viseme next = Viseme::AA;
            if (i + 1 < t.phonemes.size() && !is_pause(t.phonemes[i + 1].phoneme)) next = viseme_of(t.phonemes[i + 1].phoneme);
            t.visemes.push_back({next, k.start, k.end, 0.35f});
            continue;
        }
        Viseme second{};
        if (diphthong(k.phoneme, second)) {
            const float mid = k.start + (k.end - k.start) * 0.55f;
            t.visemes.push_back({viseme_of(k.phoneme), k.start, mid, 1.0f});
            t.visemes.push_back({second, mid, k.end, 0.85f});
            continue;
        }
        t.visemes.push_back({viseme_of(k.phoneme), k.start, k.end, 1.0f});
    }
}

struct Segment {
    float start, end;
};

std::vector<Segment> voiced_segments(const VoiceEnvelope& v) {
    std::vector<Segment> segs;
    const float threshold = 0.06f;
    for (std::size_t i = 0; i < v.openness.size(); ++i) {
        if (v.openness[i] <= threshold) continue;
        const float t0 = v.hop * static_cast<float>(i);
        if (!segs.empty() && t0 - segs.back().end < 0.12f) segs.back().end = t0 + v.hop; // bridge stop closures
        else segs.push_back({t0, t0 + v.hop});
    }
    std::erase_if(segs, [](const Segment& s) { return s.end - s.start < 0.05f; });
    return segs;
}

float sample_frames(const std::vector<float>& f, float hop, float t) noexcept {
    if (f.empty() || !(hop > 0) || !std::isfinite(t) || t < 0) return 0.0f;
    const float x = t / hop - 0.5f; // frame centres
    if (x <= 0) return f.front();
    const auto i = static_cast<std::size_t>(x);
    if (i + 1 >= f.size()) return i < f.size() ? f[i] : 0.0f;
    const float a = x - static_cast<float>(i);
    return f[i] * (1 - a) + f[i + 1] * a;
}

} // namespace

// ---- phonemes and visemes -----------------------------------------------------------------------

std::string_view viseme_name(Viseme v) noexcept {
    const auto i = static_cast<std::size_t>(v);
    return i < kVisemeNames.size() ? kVisemeNames[i] : std::string_view{"?"};
}

Viseme viseme_of(Phoneme p) noexcept {
    switch (p) {
    case Phoneme::P: case Phoneme::B: case Phoneme::M: return Viseme::PP;
    case Phoneme::F: case Phoneme::V: return Viseme::FF;
    case Phoneme::TH: case Phoneme::DH: return Viseme::TH;
    case Phoneme::T: case Phoneme::D: return Viseme::DD;
    case Phoneme::K: case Phoneme::G: case Phoneme::NG: case Phoneme::HH: return Viseme::KK;
    case Phoneme::CH: case Phoneme::JH: case Phoneme::SH: case Phoneme::ZH: return Viseme::CH;
    case Phoneme::S: case Phoneme::Z: return Viseme::SS;
    case Phoneme::N: case Phoneme::L: return Viseme::NN;
    case Phoneme::R: case Phoneme::ER: return Viseme::RR;
    case Phoneme::AA: case Phoneme::AE: case Phoneme::AH: case Phoneme::AY: case Phoneme::AW: return Viseme::AA;
    case Phoneme::EH: case Phoneme::EY: return Viseme::E;
    case Phoneme::IH: case Phoneme::IY: case Phoneme::Y: return Viseme::IH;
    case Phoneme::AO: case Phoneme::OW: case Phoneme::OY: return Viseme::OH;
    case Phoneme::UW: case Phoneme::UH: case Phoneme::W: return Viseme::OU;
    default: return Viseme::Sil;
    }
}

float phoneme_duration(Phoneme p) noexcept {
    switch (p) {
    case Phoneme::AA: case Phoneme::AE: case Phoneme::AO: return 0.12f;
    case Phoneme::AW: case Phoneme::OY: return 0.16f;
    case Phoneme::AY: return 0.15f;
    case Phoneme::EY: case Phoneme::OW: return 0.13f;
    case Phoneme::ER: return 0.11f;
    case Phoneme::IY: case Phoneme::UW: return 0.10f;
    case Phoneme::EH: return 0.09f;
    case Phoneme::AH: case Phoneme::IH: case Phoneme::UH: return 0.07f;
    case Phoneme::P: case Phoneme::K: case Phoneme::M: case Phoneme::NG: case Phoneme::TH: case Phoneme::Z:
    case Phoneme::ZH: return 0.07f;
    case Phoneme::B: case Phoneme::G: case Phoneme::T: case Phoneme::N: case Phoneme::L: case Phoneme::R:
    case Phoneme::W: return 0.06f;
    case Phoneme::D: case Phoneme::HH: case Phoneme::V: case Phoneme::Y: return 0.05f;
    case Phoneme::DH: return 0.04f;
    case Phoneme::F: case Phoneme::JH: return 0.08f;
    case Phoneme::CH: case Phoneme::S: case Phoneme::SH: return 0.09f;
    case Phoneme::ShortPause: return 0.22f;
    case Phoneme::LongPause: return 0.45f;
    default: return 0.07f;
    }
}

LipSyncTrack build_track(std::span<const Phoneme> phonemes, const TrackOptions& options) {
    LipSyncTrack t;
    const float rate = std::clamp(std::isfinite(options.rate) ? options.rate : 1.0f, 0.25f, 4.0f);
    const float lead = std::clamp(std::isfinite(options.lead_in) ? options.lead_in : 0.0f, 0.0f, 5.0f);
    float at = lead;
    t.phonemes.reserve(phonemes.size());
    for (const Phoneme p : phonemes) {
        if (static_cast<std::size_t>(p) >= kPhonemeCount) continue;
        if (is_pause(p) && (t.phonemes.empty() || is_pause(t.phonemes.back().phoneme))) continue;
        const float d = phoneme_duration(p) / rate;
        t.phonemes.push_back({p, at, at + d});
        at += d;
    }
    while (!t.phonemes.empty() && is_pause(t.phonemes.back().phoneme)) {
        at = t.phonemes.back().start;
        t.phonemes.pop_back();
    }
    t.duration = t.phonemes.empty() ? 0.0f : at + 0.1f; // short release back to rest
    if (options.duration > 0 && std::isfinite(options.duration) && t.duration > 0) {
        const float k = options.duration / t.duration;
        warp(t, [k](float x) { return x * k; });
        t.duration = options.duration;
    }
    make_visemes(t);
    return t;
}

LipSyncTrack build_track(std::string_view text, const TrackOptions& options) {
    const auto ph = text_to_phonemes(text);
    return build_track(std::span<const Phoneme>(ph), options);
}

// ---- voice --------------------------------------------------------------------------------------

float VoiceEnvelope::openness_at(float t) const noexcept { return sample_frames(openness, hop, t); }
float VoiceEnvelope::fricative_at(float t) const noexcept { return sample_frames(fricative, hop, t); }

VoiceEnvelope analyse_voice(std::span<const float> mono, std::uint32_t sample_rate, float hop) {
    VoiceEnvelope v;
    v.hop = std::isfinite(hop) && hop >= 0.002f ? std::min(hop, 0.1f) : 0.01f;
    if (mono.empty() || sample_rate == 0) return v;
    const auto hop_n = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(v.hop * static_cast<float>(sample_rate))));
    const std::size_t win = hop_n * 2;
    const std::size_t frames = (mono.size() + hop_n - 1) / hop_n;
    std::vector<float> rms(frames, 0.0f);
    v.fricative.assign(frames, 0.0f);
    std::vector<float> window(win);
    for (std::size_t i = 0; i < win; ++i)
        window[i] = 0.5f - 0.5f * std::cos(2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(win - 1));
    for (std::size_t f = 0; f < frames; ++f) {
        const std::ptrdiff_t centre = static_cast<std::ptrdiff_t>(f * hop_n + hop_n / 2);
        const std::ptrdiff_t begin = centre - static_cast<std::ptrdiff_t>(win / 2);
        double e = 0, d = 0, wsum = 0;
        float prev = 0;
        bool have_prev = false;
        for (std::size_t k = 0; k < win; ++k) {
            const std::ptrdiff_t s = begin + static_cast<std::ptrdiff_t>(k);
            if (s < 0 || static_cast<std::size_t>(s) >= mono.size()) continue;
            float x = mono[static_cast<std::size_t>(s)];
            if (!std::isfinite(x)) x = 0;
            const double w = window[k];
            e += w * x * x;
            if (have_prev) d += w * (x - prev) * (x - prev);
            prev = x;
            have_prev = true;
            wsum += w;
        }
        rms[f] = wsum > 0 ? static_cast<float>(std::sqrt(e / wsum)) : 0.0f;
        // A pure low tone has a first-difference energy near 0; white noise has 2x the energy.
        v.fricative[f] = e > 1e-12 ? clamp01(static_cast<float>(d / (2.0 * e))) : 0.0f;
    }
    std::vector<float> sorted = rms;
    std::sort(sorted.begin(), sorted.end());
    const float floor = sorted[static_cast<std::size_t>(0.10f * static_cast<float>(sorted.size() - 1))];
    const float loud = sorted[static_cast<std::size_t>(0.95f * static_cast<float>(sorted.size() - 1))];
    const float range = loud - floor;
    v.openness.assign(frames, 0.0f);
    if (loud < 1e-4f || range < 1e-5f) {
        // Silence, or a constant level: a constant non-silent signal is "open", silence is not.
        if (loud >= 1e-4f) std::fill(v.openness.begin(), v.openness.end(), 0.6f);
        return v;
    }
    for (std::size_t f = 0; f < frames; ++f) {
        const float x = (rms[f] - floor) / range;
        v.openness[f] = x <= 0.05f ? 0.0f : std::pow(clamp01(x), 0.6f);
    }
    return v;
}

VoiceEnvelope analyse_voice_interleaved(std::span<const float> samples, std::uint32_t channels, std::uint32_t sample_rate,
                                        float hop) {
    if (channels <= 1) return analyse_voice(samples, sample_rate, hop);
    std::vector<float> mono(samples.size() / channels);
    for (std::size_t i = 0; i < mono.size(); ++i) {
        float s = 0;
        for (std::uint32_t c = 0; c < channels; ++c) s += samples[i * channels + c];
        mono[i] = s / static_cast<float>(channels);
    }
    return analyse_voice(mono, sample_rate, hop);
}

LipSyncTrack build_track(const VoiceEnvelope& voice) {
    LipSyncTrack t;
    t.duration = voice.duration();
    const std::size_t n = voice.openness.size();
    auto classify = [&](std::size_t f) {
        const float o = voice.openness[f];
        const float fr = f < voice.fricative.size() ? voice.fricative[f] : 0.0f;
        if (o <= 0.05f) return Viseme::Sil;
        if (fr > 0.55f && o < 0.6f) return Viseme::SS;
        // Short dip between louder frames within 40 ms on both sides: a lip closure.
        const std::size_t r = std::max<std::size_t>(1, static_cast<std::size_t>(0.04f / voice.hop));
        float left = 0, right = 0;
        for (std::size_t k = 1; k <= r; ++k) {
            if (f >= k) left = std::max(left, voice.openness[f - k]);
            if (f + k < n) right = std::max(right, voice.openness[f + k]);
        }
        if (o < 0.45f * left && o < 0.45f * right) return Viseme::PP;
        if (o > 0.6f) return Viseme::AA;
        if (fr < 0.15f) return Viseme::OH;
        if (fr < 0.35f) return Viseme::E;
        return Viseme::IH;
    };
    for (std::size_t f = 0; f < n; ++f) {
        const Viseme v = classify(f);
        const float t0 = voice.hop * static_cast<float>(f);
        const float s = v == Viseme::Sil ? 1.0f : std::clamp(0.5f + voice.openness[f], 0.0f, 1.0f);
        if (!t.visemes.empty() && t.visemes.back().viseme == v && std::abs(t.visemes.back().end - t0) < 1e-5f) {
            auto& k = t.visemes.back();
            const float len = static_cast<float>(std::lround((k.end - k.start) / voice.hop));
            k.strength = (k.strength * len + s) / (len + 1);
            k.end = t0 + voice.hop;
        } else {
            t.visemes.push_back({v, t0, t0 + voice.hop, s});
        }
    }
    return t;
}

LipSyncTrack build_track(std::string_view text, const VoiceEnvelope& voice) {
    const auto ph = text_to_phonemes(text);
    if (ph.empty()) return build_track(voice);
    LipSyncTrack t = build_track(std::span<const Phoneme>(ph), TrackOptions{.rate = 1.0f, .duration = 0.0f, .lead_in = 0.0f});
    const std::vector<Segment> segs = voiced_segments(voice);
    const float total = voice.duration();
    if (segs.empty() || t.phonemes.empty()) {
        if (total > 0 && t.duration > 0) {
            const float k = total / t.duration;
            warp(t, [k](float x) { return x * k; });
            t.duration = total;
        }
        make_visemes(t);
        return t;
    }
    // Phrases: runs of speech between pauses.
    std::vector<Segment> phrases;
    for (const PhonemeKey& k : t.phonemes) {
        if (is_pause(k.phoneme)) continue;
        if (!phrases.empty() && std::abs(phrases.back().end - k.start) < 1e-5f) phrases.back().end = k.end;
        else phrases.push_back({k.start, k.end});
    }
    std::vector<std::pair<float, float>> knots; // (nominal, audio), increasing in both
    if (phrases.size() == segs.size()) {
        for (std::size_t i = 0; i < phrases.size(); ++i) {
            knots.emplace_back(phrases[i].start, segs[i].start);
            knots.emplace_back(phrases[i].end, segs[i].end);
        }
    } else {
        // Speech time with pauses removed, spread over the voiced time of the recording.
        float speech = 0, voiced_total = 0;
        for (const Segment& p : phrases) speech += p.end - p.start;
        for (const Segment& s : segs) voiced_total += s.end - s.start;
        const float k = speech > 0 ? voiced_total / speech : 1.0f;
        auto voiced_to_audio = [&](float v) {
            for (const Segment& s : segs) {
                const float len = s.end - s.start;
                if (v <= len) return s.start + v;
                v -= len;
            }
            return segs.back().end;
        };
        float acc = 0;
        for (const Segment& p : phrases) {
            knots.emplace_back(p.start, voiced_to_audio(acc * k));
            // Knots at every voiced boundary inside the phrase keep phonemes out of the gaps.
            const float a0 = acc * k, a1 = (acc + p.end - p.start) * k;
            float boundary = 0;
            for (const Segment& s : segs) {
                const float b0 = boundary, b1 = boundary + (s.end - s.start);
                if (b0 > a0 && b0 < a1) knots.emplace_back(p.start + (b0 / k - acc), s.start);
                if (b1 > a0 && b1 < a1) knots.emplace_back(p.start + (b1 / k - acc), s.end);
                boundary = b1;
            }
            acc += p.end - p.start;
            knots.emplace_back(p.end, voiced_to_audio(acc * k));
        }
        std::sort(knots.begin(), knots.end());
    }
    auto f = [&](float x) {
        if (x <= knots.front().first) return knots.front().second - (knots.front().first - x);
        for (std::size_t i = 1; i < knots.size(); ++i) {
            if (x > knots[i].first) continue;
            const auto [n0, a0] = knots[i - 1];
            const auto [n1, a1] = knots[i];
            return n1 > n0 ? a0 + (x - n0) / (n1 - n0) * (a1 - a0) : a1;
        }
        return knots.back().second + (x - knots.back().first);
    };
    warp(t, f);
    for (auto& k : t.phonemes) {
        k.start = std::max(0.0f, k.start);
        k.end = std::max(k.start, k.end);
    }
    t.duration = std::max(total, t.phonemes.back().end);
    make_visemes(t);
    return t;
}

// ---- sampling -----------------------------------------------------------------------------------

VisemeWeights sample_visemes(const LipSyncTrack& track, float t, const VoiceEnvelope* voice) {
    VisemeWeights w{};
    const auto& keys = track.visemes;
    constexpr float kReach = 0.3f; // seconds a key can influence
    float sum = 0;
    if (std::isfinite(t) && !keys.empty() && t >= keys.front().start - kReach && t <= keys.back().end + kReach) {
        auto it = std::lower_bound(keys.begin(), keys.end(), t - kReach, [](const VisemeKey& k, float x) { return k.end < x; });
        for (; it != keys.end() && it->start <= t + kReach; ++it) {
            const Dominance& dm = kDominance[static_cast<std::size_t>(it->viseme)];
            const float half = 0.5f * (it->end - it->start);
            const float centre = it->start + half;
            const float d = std::max(0.0f, std::abs(t - centre) - 0.35f * half);
            const float width = dm.spread * (0.65f * half + 0.03f);
            const float x = d / width;
            const float dom = it->strength * dm.strength * std::exp(-x * x);
            w[static_cast<std::size_t>(it->viseme)] += dom;
            sum += dom;
        }
    }
    // Rest between and around keys: a weak silence that wins only far from every key.
    constexpr float kRest = 0.02f;
    w[0] += kRest;
    sum += kRest;
    for (float& x : w) x /= sum;
    if (voice && !voice->openness.empty()) {
        const float o = voice->openness_at(t);
        const float gate = std::clamp((o - 0.03f) / 0.12f, 0.0f, 1.0f);
        const float open = std::clamp(0.6f + 0.6f * o, 0.0f, 1.2f);
        float speech = 0;
        for (std::size_t i = 1; i < kVisemeCount; ++i) {
            const bool vowel_like = i >= static_cast<std::size_t>(Viseme::AA);
            w[i] *= gate * (vowel_like ? open : 1.0f);
            speech += w[i];
        }
        w[0] = std::max(0.0f, 1.0f - std::min(speech, 1.0f));
    }
    return w;
}

std::span<const std::string_view> mouth_shape_targets(MouthShape s) noexcept {
    const auto i = static_cast<std::size_t>(s);
    return i < kShapeTargets.size() ? kShapeTargets[i] : std::span<const std::string_view>{};
}

const MouthWeights& viseme_shape(Viseme v) noexcept {
    const auto i = static_cast<std::size_t>(v);
    return kVisemeShapes[i < kVisemeShapes.size() ? i : 0];
}

MouthWeights mouth_weights(const VisemeWeights& visemes, float intensity) noexcept {
    MouthWeights out{};
    for (std::size_t v = 0; v < kVisemeCount; ++v) {
        if (visemes[v] <= 0) continue;
        const MouthWeights& s = kVisemeShapes[v];
        for (std::size_t m = 0; m < kMouthShapeCount; ++m) out[m] += visemes[v] * s[m];
    }
    const float k = std::isfinite(intensity) ? std::max(0.0f, intensity) : 1.0f;
    for (float& x : out) x = clamp01(x * k);
    return out;
}

// ---- component ----------------------------------------------------------------------------------

namespace {

// One face mesh: which of its targets each mouth shape / viseme drives.
struct FaceMesh {
    Entity mesh;    // the MeshRenderer entity (names come from its mesh)
    Entity holder;  // where its weights live (itself, or the node entity above a primitive)
    std::vector<std::pair<std::uint32_t, std::uint8_t>> shapes;  // target index -> MouthShape
    std::vector<std::pair<std::uint32_t, std::uint8_t>> visemes; // target index -> Viseme (viseme_* targets)
};

// Runtime state, not serialized.
struct LipSyncState {
    std::string text;
    float rate{-1}, duration{-1};
    std::shared_ptr<const VoiceEnvelope> voice;
    bool voice_dirty{false};
    LipSyncTrack track;
    std::string phonemes;
    std::vector<FaceMesh> faces;
    bool scanned{false};
    std::uint32_t rescan{0};
    MouthWeights smoothed{};
    VisemeWeights smoothed_visemes{};
    float fade{0}; // 0..1 blend of the lip sync over the animated face (eases on stop)
    Entity jaw;
    bool jaw_written{false};
    math::Quat jaw_written_rotation{}, jaw_delta{};
};

std::vector<std::string> mesh_targets(Scene& scene, AnimationSystem& sys, Entity e) {
    const auto* mr = scene.world().get<scene::MeshRendererComponent>(e);
    if (!mr || mr->mesh_asset.is_nil()) return {};
    const auto set = sys.set(mr->mesh_asset);
    if (!set || mr->mesh_index >= set->mesh_morphs.size()) return {};
    return set->mesh_morphs[mr->mesh_index].names;
}

Entity find_named(Scene& scene, Entity root, std::string_view name) {
    if (name.empty()) return {};
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        if (const auto* n = scene.world().get<scene::Name>(e); n && n->value == name && e != root) return e;
        for (const Entity c : scene.children(e)) stack.push_back(c);
    }
    return {};
}

void scan(Scene& scene, AnimationSystem& sys, Entity root, const LipSyncComponent& c, LipSyncState& st) {
    st.faces.clear();
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity ch : scene.children(e)) stack.push_back(ch);
        const auto names = mesh_targets(scene, sys, e);
        if (names.empty()) continue;
        FaceMesh fm;
        fm.mesh = e;
        for (std::uint32_t i = 0; i < names.size(); ++i) {
            for (std::size_t s = 0; s < kMouthShapeCount; ++s)
                for (const std::string_view n : kShapeTargets[s])
                    if (names[i] == n) fm.shapes.emplace_back(i, static_cast<std::uint8_t>(s));
            for (std::size_t v = 0; v < kVisemeCount; ++v)
                if (names[i] == kVisemeTargets[v]) fm.visemes.emplace_back(i, static_cast<std::uint8_t>(v));
        }
        if (fm.shapes.empty() && fm.visemes.empty()) continue;
        // A mesh with viseme targets uses them; its ARKit mouth targets stay with the Animator.
        if (!fm.visemes.empty()) fm.shapes.clear();
        const auto* h = scene.world().get<scene::Hierarchy>(e);
        const Entity parent = h ? h->parent : Entity{};
        fm.holder = e;
        if (!scene.world().has<MorphWeightsComponent>(e) && parent != Entity{} && scene.world().has<MorphWeightsComponent>(parent) &&
            !scene.world().has<scene::MeshRendererComponent>(parent))
            fm.holder = parent;
        // Issue #38 (ADR-2416): sibling primitives of one glTF mesh share their parent's weights;
        // drive a shared holder once (see expression.cpp's scan).
        if (std::any_of(st.faces.begin(), st.faces.end(), [&](const FaceMesh& o) { return o.holder == fm.holder; })) continue;
        st.faces.push_back(std::move(fm));
    }
    const Entity jaw = find_named(scene, root, c.jaw_bone);
    if (jaw != st.jaw) {
        if (st.jaw_written && st.jaw != Entity{} && scene.world().alive(st.jaw))
            if (auto* t = scene.world().get<scene::Transform>(st.jaw); t && t->rotation == st.jaw_written_rotation)
                t->rotation = normalize(t->rotation * st.jaw_delta.conjugate());
        st.jaw = jaw;
        st.jaw_written = false;
    }
    st.scanned = true;
}

void rebuild(LipSyncComponent& c, LipSyncState& st) {
    if (st.voice && !st.voice->openness.empty()) st.track = build_track(c.text, *st.voice);
    else st.track = build_track(c.text, TrackOptions{.rate = c.rate, .duration = c.duration});
    st.text = c.text;
    st.rate = c.rate;
    st.duration = c.duration;
    st.voice_dirty = false;
    st.phonemes.clear();
    for (const PhonemeKey& k : st.track.phonemes) {
        if (!st.phonemes.empty()) st.phonemes += ' ';
        st.phonemes += phoneme_name(k.phoneme);
    }
}

float smooth_step(float current, float target, float tau, float dt) {
    if (!(tau > 0) || !(dt > 0)) return target;
    return current + (target - current) * (1.0f - std::exp(-dt / tau));
}

} // namespace

void register_lipsync_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<LipSyncComponent>("LipSync", "Animation")
            .field(&LipSyncComponent::text, "text", {.tooltip = "Line to speak; [V IH K S] spells a word in ARPAbet"})
            .field(&LipSyncComponent::playing, "playing")
            .field(&LipSyncComponent::loop, "loop")
            .field(&LipSyncComponent::time, "time", {.min = 0, .max = 1e6f, .speed = 0.01f, .tooltip = "seconds"})
            .field(&LipSyncComponent::rate, "rate", {.min = 0.25f, .max = 4, .speed = 0.01f, .tooltip = "Speaking-rate multiplier"})
            .field(&LipSyncComponent::duration, "duration",
                   {.min = 0, .max = 600, .speed = 0.01f, .tooltip = "Fit the line into this many seconds (0 = natural pace)"})
            .field(&LipSyncComponent::intensity, "intensity", {.min = 0, .max = 2, .speed = 0.01f, .tooltip = "Articulation strength"})
            .field(&LipSyncComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Blend over the animated face"})
            .field(&LipSyncComponent::smoothing, "smoothing", {.min = 0, .max = 0.5f, .speed = 0.001f, .tooltip = "seconds"})
            .field(&LipSyncComponent::jaw_bone, "jaw_bone", {.tooltip = "Joint rotated with the jaw (empty = none)"})
            .field(&LipSyncComponent::jaw_angle, "jaw_angle", {.min = -60, .max = 60, .speed = 0.1f, .tooltip = "degrees at full jawOpen"})
            .field(&LipSyncComponent::jaw_axis, "jaw_axis", {.tooltip = "Jaw rotation axis in the bone's local space"})
            .commit();
    });
}

bool speak(Scene& scene, Entity e, std::string_view text, const VoiceEnvelope* voice, float duration) {
    if (!scene.world().alive(e)) return false;
    auto* c = scene.world().get<LipSyncComponent>(e);
    if (!c) c = &scene.world().add<LipSyncComponent>(e);
    c->text = std::string{text};
    c->duration = voice ? 0.0f : std::max(0.0f, std::isfinite(duration) ? duration : 0.0f);
    c->time = 0;
    c->playing = true;
    auto* st = scene.world().get<LipSyncState>(e);
    if (!st) {
        scene.world().add<LipSyncState>(e);
        c = scene.world().get<LipSyncComponent>(e);
        st = scene.world().get<LipSyncState>(e);
    }
    st->voice = voice ? std::make_shared<const VoiceEnvelope>(*voice) : nullptr;
    rebuild(*c, *st);
    return true;
}

void stop_speaking(Scene& scene, Entity e) {
    if (auto* c = scene.world().alive(e) ? scene.world().get<LipSyncComponent>(e) : nullptr) c->playing = false;
}

LipSyncStatus lipsync_status(Scene& scene, Entity e) {
    LipSyncStatus s;
    if (!scene.world().alive(e)) return s;
    const auto* c = scene.world().get<LipSyncComponent>(e);
    if (!c) return s;
    s.valid = true;
    s.playing = c->playing;
    s.time = c->time;
    if (const auto* st = scene.world().get<LipSyncState>(e)) {
        s.duration = st->track.duration;
        s.meshes = static_cast<std::uint32_t>(st->faces.size());
        s.has_voice = st->voice != nullptr;
        s.phonemes = st->phonemes;
        const VisemeWeights w = sample_visemes(st->track, c->time, st->voice.get());
        s.viseme = static_cast<Viseme>(std::max_element(w.begin(), w.end()) - w.begin());
    } else {
        const LipSyncTrack t = build_track(c->text, TrackOptions{.rate = c->rate, .duration = c->duration});
        s.duration = t.duration;
    }
    return s;
}

LipSyncStats apply_lip_sync(Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame) {
    LipSyncStats stats;
    ecs::World& world = scene.world();
    // Structural changes first.
    std::vector<Entity> missing, orphans;
    world.each<LipSyncComponent>([&](Entity e, LipSyncComponent&) {
        if (!world.has<LipSyncState>(e)) missing.push_back(e);
    });
    world.each_excluding<LipSyncState>(ecs::World::Exclude<LipSyncComponent>{}, [&](Entity e, LipSyncState&) { orphans.push_back(e); });
    for (const Entity e : missing) world.add<LipSyncState>(e);
    for (const Entity e : orphans) world.remove<LipSyncState>(e);
    if (!std::isfinite(dt) || dt < 0) dt = 0;

    std::vector<std::pair<Entity, std::vector<float>>> add_weights;
    world.each<LipSyncComponent, LipSyncState>([&](Entity e, LipSyncComponent& c, LipSyncState& st) {
        ++st.rescan;
        // Rescan the face now and then: models load asynchronously and prefabs change.
        if (!st.scanned || (st.faces.empty() && st.rescan % 10 == 0) || st.rescan >= 60) {
            st.rescan = 1;
            scan(scene, sys, e, c, st);
        }
        for (FaceMesh& fm : st.faces)
            if (!world.has<MorphWeightsComponent>(fm.holder)) {
                const auto* mr = world.get<scene::MeshRendererComponent>(fm.mesh);
                std::vector<float> defaults;
                if (mr && !mr->mesh_asset.is_nil())
                    if (const auto set = sys.set(mr->mesh_asset); set && mr->mesh_index < set->mesh_morphs.size())
                        defaults = set->mesh_morphs[mr->mesh_index].defaults;
                add_weights.emplace_back(fm.holder, std::move(defaults));
            }
    });
    for (auto& [h, w] : add_weights)
        if (!world.has<MorphWeightsComponent>(h)) world.add<MorphWeightsComponent>(h).weights = std::move(w);
    std::vector<Entity> holders;
    world.each<LipSyncComponent, LipSyncState>([&](Entity, LipSyncComponent&, LipSyncState& st) {
        for (const FaceMesh& fm : st.faces)
            if (!world.has<FaceChannelsState>(fm.holder)) holders.push_back(fm.holder);
    });
    for (const Entity h : holders) ensure_face_channels(world, h);

    world.each<LipSyncComponent, LipSyncState>([&](Entity, LipSyncComponent& c, LipSyncState& st) {
        if (c.text != st.text || c.rate != st.rate || c.duration != st.duration || st.voice_dirty) {
            rebuild(c, st);
            ++stats.rebuilt;
        }
        if (c.playing) {
            ++stats.speakers;
            c.time += dt;
            if (c.time >= st.track.duration) {
                if (c.loop && st.track.duration > 0) c.time = std::fmod(c.time, st.track.duration);
                else {
                    c.time = st.track.duration;
                    c.playing = false;
                }
            }
        }
        const float target_fade = c.playing ? 1.0f : 0.0f;
        st.fade = smooth_step(st.fade, target_fade, 0.08f, dt);
        if (dt <= 0) st.fade = target_fade;
        if (st.fade < 1e-3f && !c.playing) {
            // Fully released: hand the face back. Undo our jaw rotation once.
            if (st.jaw_written && st.jaw != Entity{})
                if (auto* t = world.get<scene::Transform>(st.jaw); t && t->rotation == st.jaw_written_rotation)
                    t->rotation = normalize(t->rotation * st.jaw_delta.conjugate());
            st.jaw_written = false;
            st.smoothed = {};
            st.smoothed_visemes = {};
            return; // the face channels hand the weights back

        }
        const VisemeWeights vw = c.playing ? sample_visemes(st.track, c.time, st.voice.get()) : VisemeWeights{1.0f};
        const MouthWeights mw = mouth_weights(vw, c.intensity);
        for (std::size_t i = 0; i < kMouthShapeCount; ++i) st.smoothed[i] = smooth_step(st.smoothed[i], mw[i], c.smoothing, dt);
        for (std::size_t i = 0; i < kVisemeCount; ++i)
            st.smoothed_visemes[i] = smooth_step(st.smoothed_visemes[i], clamp01(vw[i] * c.intensity), c.smoothing, dt);
        const float blend = clamp01(c.weight) * st.fade;
        for (FaceMesh& fm : st.faces) {
            if (!world.has<MorphWeightsComponent>(fm.holder)) continue;
            ++stats.meshes;
            auto write = [&](std::uint32_t index, float value) {
                // Over the Animator and the Expression layer; the expression's kept mouth share
                // (a smile through a sentence) rides on top of the speech shape (ADR-0363).
                const FaceChannel ch = face_channel(world, fm.holder, index, frame);
                if (!ch) return;
                const float target = clamp01(value + *ch.keep);
                *ch.weight += (target - *ch.weight) * blend;
                ++stats.weights;
            };
            for (const auto& [index, s] : fm.shapes) write(index, st.smoothed[s]);
            for (const auto& [index, v] : fm.visemes) write(index, st.smoothed_visemes[v]);
        }
        if (st.jaw != Entity{} && c.jaw_angle != 0)
            if (auto* t = world.get<scene::Transform>(st.jaw)) {
                // Animator-written rotation this frame, or our previous output to undo.
                math::Quat base = t->rotation;
                if (st.jaw_written && t->rotation == st.jaw_written_rotation) base = normalize(t->rotation * st.jaw_delta.conjugate());
                const float angle = c.jaw_angle * std::numbers::pi_v<float> / 180.0f * st.smoothed[ix(MS::JawOpen)] * blend;
                const math::Vec3 axis = math::length(c.jaw_axis) > 1e-6f ? c.jaw_axis : math::Vec3{-1, 0, 0};
                st.jaw_delta = math::Quat::axis_angle(axis, angle);
                t->rotation = normalize(base * st.jaw_delta);
                st.jaw_written_rotation = t->rotation;
                st.jaw_written = true;
            }
    });
    return stats;
}

} // namespace gamut::animation
