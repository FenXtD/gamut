// SPDX-License-Identifier: Apache-2.0
// Live Link Face v6 packets, recording and a UDP receiver (ADR-1162). The packet layout is in
// live_face.hpp; this is an original implementation from that layout.
#include "gamut/anatomy/live_face.hpp"

#include "gamut/anatomy/anatomy.hpp"

#include <enet/enet.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace gamut::anatomy::capture {
namespace {

constexpr std::array<std::string_view, kLiveFaceShapes + kLiveFaceRotations> kWireNames = {
    "EyeBlinkLeft",      "EyeLookDownLeft",   "EyeLookInLeft",       "EyeLookOutLeft",     "EyeLookUpLeft",
    "EyeSquintLeft",     "EyeWideLeft",       "EyeBlinkRight",       "EyeLookDownRight",   "EyeLookInRight",
    "EyeLookOutRight",   "EyeLookUpRight",    "EyeSquintRight",      "EyeWideRight",       "JawForward",
    "JawLeft",           "JawRight",          "JawOpen",             "MouthClose",         "MouthFunnel",
    "MouthPucker",       "MouthLeft",         "MouthRight",          "MouthSmileLeft",     "MouthSmileRight",
    "MouthFrownLeft",    "MouthFrownRight",   "MouthDimpleLeft",     "MouthDimpleRight",   "MouthStretchLeft",
    "MouthStretchRight", "MouthRollLower",    "MouthRollUpper",      "MouthShrugLower",    "MouthShrugUpper",
    "MouthPressLeft",    "MouthPressRight",   "MouthLowerDownLeft",  "MouthLowerDownRight", "MouthUpperUpLeft",
    "MouthUpperUpRight", "BrowDownLeft",      "BrowDownRight",       "BrowInnerUp",        "BrowOuterUpLeft",
    "BrowOuterUpRight",  "CheekPuff",         "CheekSquintLeft",     "CheekSquintRight",   "NoseSneerLeft",
    "NoseSneerRight",    "TongueOut",
    "HeadYaw",           "HeadPitch",         "HeadRoll",            "LeftEyeYaw",         "LeftEyePitch",
    "LeftEyeRoll",       "RightEyeYaw",       "RightEyePitch",       "RightEyeRoll",
};
constexpr std::size_t kMaxString = 256;

bool iequal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lo = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
        if (lo(a[i]) != lo(b[i])) return false;
    }
    return true;
}

// wire index -> expression_names() index, built once.
const std::array<std::size_t, kLiveFaceShapes>& wire_to_expression() {
    static const std::array<std::size_t, kLiveFaceShapes> map = [] {
        std::array<std::size_t, kLiveFaceShapes> m{};
        const auto names = expression_names();
        for (std::size_t w = 0; w < kLiveFaceShapes; ++w) {
            m[w] = names.size();
            for (std::size_t e = 0; e < names.size(); ++e)
                if (iequal(kWireNames[w], names[e])) m[w] = e;
        }
        return m;
    }();
    return map;
}

struct Reader {
    std::span<const std::uint8_t> b;
    std::size_t at{0};
    bool ok{true};
    [[nodiscard]] bool has(std::size_t n) const { return ok && at <= b.size() && b.size() - at >= n; }
    std::uint32_t u32() {
        if (!has(4)) {
            ok = false;
            return 0;
        }
        const std::uint32_t v = (std::uint32_t(b[at]) << 24) | (std::uint32_t(b[at + 1]) << 16) |
                                (std::uint32_t(b[at + 2]) << 8) | std::uint32_t(b[at + 3]);
        at += 4;
        return v;
    }
    std::uint8_t u8() {
        if (!has(1)) {
            ok = false;
            return 0;
        }
        return b[at++];
    }
    float f32() {
        const std::uint32_t u = u32();
        float f = 0;
        std::memcpy(&f, &u, sizeof f);
        return f;
    }
    std::string str() {
        const auto n = std::int32_t(u32());
        if (!ok || n < 0 || std::size_t(n) > kMaxString || !has(std::size_t(n))) {
            ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(b.data() + at), std::size_t(n));
        at += std::size_t(n);
        return s;
    }
};

// Writes into a buffer sized up front (no reallocation while encoding).
struct Writer {
    std::vector<std::uint8_t>& o;
    std::size_t at{0};
    void u8(std::uint8_t v) { o[at++] = v; }
    void u32(std::uint32_t v) {
        o[at] = std::uint8_t(v >> 24);
        o[at + 1] = std::uint8_t(v >> 16);
        o[at + 2] = std::uint8_t(v >> 8);
        o[at + 3] = std::uint8_t(v);
        at += 4;
    }
    void f32(float f) {
        std::uint32_t u = 0;
        std::memcpy(&u, &f, sizeof u);
        u32(u);
    }
    void str(std::string_view s) {
        u32(std::uint32_t(s.size()));
        if (!s.empty()) std::memcpy(o.data() + at, s.data(), s.size());
        at += s.size();
    }
};

} // namespace

std::span<const std::string_view> live_face_channel_names() noexcept { return kWireNames; }

double LiveFaceFrame::seconds() const noexcept {
    if (rate_numerator <= 0 || rate_denominator <= 0) return 0;
    return (double(frame) + double(sub_frame)) * double(rate_denominator) / double(rate_numerator);
}

LiveFaceParse parse_live_face(std::span<const std::uint8_t> bytes) {
    LiveFaceParse out;
    if (bytes.empty()) {
        out.error = "empty packet";
        return out;
    }
    if (bytes.size() > kLiveFaceMaxPacket) {
        out.error = std::format("packet of {} bytes is larger than {}", bytes.size(), kLiveFaceMaxPacket);
        return out;
    }
    Reader r{bytes};
    const std::uint8_t version = r.u8();
    if (version != kLiveLinkFaceVersion) {
        out.error = std::format("packet version {} (only {} is supported)", version, kLiveLinkFaceVersion);
        return out;
    }
    LiveFaceFrame f;
    f.device_id = r.str();
    f.subject = r.str();
    if (!r.ok) {
        out.error = "bad device or subject string";
        return out;
    }
    if (r.at == bytes.size()) { // no face in view
        out.frame = std::move(f);
        return out;
    }
    f.frame = std::int32_t(r.u32());
    f.sub_frame = r.f32();
    f.rate_numerator = std::int32_t(r.u32());
    f.rate_denominator = std::int32_t(r.u32());
    const std::uint8_t count = r.u8();
    if (!r.ok) {
        out.error = "truncated frame time";
        return out;
    }
    // A sub-frame is a fraction of one frame. NaN or a huge value would make seconds() NaN or far
    // in the future, and the smoother and recorder would then drop every later frame (ADR-1400).
    if (!(f.sub_frame >= 0.0f && f.sub_frame <= 1.0f)) {
        out.error = std::format("sub-frame {} is not between 0 and 1", f.sub_frame);
        return out;
    }
    if (count != kLiveFaceShapes && count != kLiveFaceShapes + kLiveFaceRotations) {
        out.error = std::format("{} channels (expected {} or {})", count, kLiveFaceShapes, kLiveFaceShapes + kLiveFaceRotations);
        return out;
    }
    if (bytes.size() - r.at != std::size_t(count) * 4) {
        out.error = std::format("{} channels need {} bytes, packet has {}", count, std::size_t(count) * 4, bytes.size() - r.at);
        return out;
    }
    const auto& map = wire_to_expression();
    for (std::size_t c = 0; c < count; ++c) {
        float v = r.f32();
        if (!std::isfinite(v)) v = 0;
        if (c < kLiveFaceShapes) {
            if (map[c] < f.weights.size()) f.weights[map[c]] = std::clamp(v, 0.0f, 1.0f);
        } else {
            f.rotations[c - kLiveFaceShapes] = v;
        }
    }
    f.tracked = true;
    out.frame = std::move(f);
    return out;
}

std::vector<std::uint8_t> encode_live_face(const LiveFaceFrame& f) {
    const std::string_view device = std::string_view(f.device_id).substr(0, kMaxString);
    const std::string_view subject = std::string_view(f.subject).substr(0, kMaxString);
    const std::size_t channels = kLiveFaceShapes + kLiveFaceRotations;
    std::vector<std::uint8_t> o(1 + 4 + device.size() + 4 + subject.size() + (f.tracked ? 16 + 1 + 4 * channels : 0));
    Writer w{o};
    w.u8(kLiveLinkFaceVersion);
    w.str(device);
    w.str(subject);
    if (!f.tracked) return o;
    w.u32(std::uint32_t(f.frame));
    w.f32(f.sub_frame);
    w.u32(std::uint32_t(f.rate_numerator));
    w.u32(std::uint32_t(f.rate_denominator));
    w.u8(std::uint8_t(channels));
    const auto& map = wire_to_expression();
    for (std::size_t c = 0; c < kLiveFaceShapes; ++c) w.f32(map[c] < f.weights.size() ? f.weights[map[c]] : 0.0f);
    for (const float v : f.rotations) w.f32(v);
    return o;
}

// ---- Recorder --------------------------------------------------------------------------------

bool LiveFaceRecorder::add(const LiveFaceFrame& f) {
    const std::string& want = subject_filter.empty() ? subject_ : subject_filter;
    if (!f.tracked || f.rate_numerator <= 0 || f.rate_denominator <= 0 || (!want.empty() && f.subject != want)) {
        ++dropped_;
        return false;
    }
    const double s = f.seconds();
    if (times_.empty()) {
        t0_ = s;
        subject_ = f.subject;
    }
    const double t = s - t0_;
    if (!std::isfinite(t) || (!times_.empty() && t <= times_.back())) {
        ++dropped_;
        return false;
    }
    times_.push_back(t);
    weights_.insert(weights_.end(), f.weights.begin(), f.weights.end());
    rotations_.insert(rotations_.end(), f.rotations.begin(), f.rotations.end());
    return true;
}

FaceTrack LiveFaceRecorder::track() const {
    FaceTrack t;
    const std::size_t E = expression_names().size();
    t.format = "live_link_udp";
    t.present.assign(E, false);
    for (const std::size_t e : wire_to_expression())
        if (e < E) {
            t.present[e] = true;
            ++t.matched;
        }
    t.times.reserve(times_.size());
    for (const double s : times_) t.times.push_back(float(s));
    t.weights.assign(times_.size() * E, 0.0f);
    for (std::size_t i = 0; i < times_.size(); ++i)
        std::copy_n(weights_.begin() + std::ptrdiff_t(i * kLiveFaceShapes), std::min(E, kLiveFaceShapes),
                    t.weights.begin() + std::ptrdiff_t(i * E));
    return t;
}

std::string LiveFaceRecorder::csv() const {
    std::string s = "Timecode,BlendShapeCount";
    for (const std::string_view n : kWireNames) s += std::format(",{}", n);
    s += '\n';
    const auto& map = wire_to_expression();
    for (std::size_t i = 0; i < times_.size(); ++i) {
        const double T = std::max(0.0, t0_ + times_[i]);
        const double whole = std::floor(T);
        const auto secs = static_cast<long long>(whole);
        const double ff = std::min((T - whole) * 30.0, 29.999);
        s += std::format("{:02}:{:02}:{:02}:{:06.3f},{}", secs / 3600, (secs / 60) % 60, secs % 60, ff, kWireNames.size());
        for (std::size_t c = 0; c < kLiveFaceShapes; ++c)
            s += std::format(",{:.6g}", map[c] < kLiveFaceShapes ? weights_[i * kLiveFaceShapes + map[c]] : 0.0f);
        for (std::size_t c = 0; c < kLiveFaceRotations; ++c) s += std::format(",{:.6g}", rotations_[i * kLiveFaceRotations + c]);
        s += '\n';
    }
    return s;
}

void LiveFaceRecorder::clear() {
    subject_.clear();
    times_.clear();
    weights_.clear();
    rotations_.clear();
    t0_ = 0;
    dropped_ = 0;
}

// ---- One Euro filter -------------------------------------------------------------------------

namespace {
float smoothing_alpha(float cutoff, double dt) {
    const double tau = 1.0 / (2.0 * 3.14159265358979323846 * double(std::max(cutoff, 1e-4f)));
    return float(1.0 / (1.0 + tau / dt));
}
} // namespace

float OneEuroFilter::operator()(float x, double dt) noexcept {
    if (!primed_) {
        primed_ = true;
        x_ = x;
        dx_ = 0;
        return x;
    }
    if (!(dt > 0)) return x_;
    const float raw_dx = float(double(x - x_) / dt);
    dx_ += smoothing_alpha(options_.d_cutoff, dt) * (raw_dx - dx_);
    const float cutoff = options_.min_cutoff + options_.beta * std::abs(dx_);
    x_ += smoothing_alpha(cutoff, dt) * (x - x_);
    return x_;
}

LiveFaceSmoother::LiveFaceSmoother(const OneEuroOptions& options) : options_(options) { reset(); }

void LiveFaceSmoother::reset() noexcept {
    for (OneEuroFilter& f : filters_) f = OneEuroFilter(options_);
    primed_ = false;
    last_ = 0;
}

void LiveFaceSmoother::apply(LiveFaceFrame& frame) noexcept {
    if (!frame.tracked) return;
    const double t = frame.seconds();
    if (!std::isfinite(t) || (primed_ && t <= last_)) return;
    const double dt = primed_ ? t - last_ : 0.0;
    primed_ = true;
    last_ = t;
    for (std::size_t i = 0; i < kLiveFaceShapes; ++i) frame.weights[i] = std::clamp(filters_[i](frame.weights[i], dt), 0.0f, 1.0f);
    for (std::size_t i = 0; i < kLiveFaceRotations; ++i)
        frame.rotations[i] = filters_[kLiveFaceShapes + i](frame.rotations[i], dt);
}

void smooth_face(FaceTrack& track, const OneEuroOptions& options) {
    const std::size_t n = track.times.size();
    if (n == 0 || track.weights.size() % n != 0) return;
    const std::size_t E = track.weights.size() / n;
    for (std::size_t e = 0; e < E; ++e) {
        OneEuroFilter f(options);
        for (std::size_t i = 0; i < n; ++i) {
            const double dt = i == 0 ? 0.0 : double(track.times[i]) - double(track.times[i - 1]);
            float& w = track.weights[i * E + e];
            w = std::clamp(f(w, dt), 0.0f, 1.0f);
        }
    }
}

// ---- UDP receiver (ENet's portable socket layer; no ENet protocol) ----------------------------

struct LiveFaceReceiver::Impl {
    ENetSocket socket{ENET_SOCKET_NULL};
    std::uint16_t port{0};
    std::uint64_t received{0};
    std::uint64_t rejected{0};
    std::string last_error;
    ~Impl() {
        if (socket != ENET_SOCKET_NULL) enet_socket_destroy(socket);
        enet_deinitialize();
    }
};

LiveFaceReceiver::LiveFaceReceiver(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LiveFaceReceiver::~LiveFaceReceiver() = default;

std::unique_ptr<LiveFaceReceiver> LiveFaceReceiver::open(const LiveFaceReceiverOptions& options, std::string* error) {
    const auto fail = [&](std::string message) -> std::unique_ptr<LiveFaceReceiver> {
        if (error) *error = std::move(message);
        return nullptr;
    };
    if (enet_initialize() != 0) return fail("could not initialise sockets");
    auto impl = std::make_unique<Impl>(); // from here Impl's destructor balances enet_initialize
    impl->socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    if (impl->socket == ENET_SOCKET_NULL) return fail("could not create a UDP socket");
    enet_socket_set_option(impl->socket, ENET_SOCKOPT_NONBLOCK, 1);
    enet_socket_set_option(impl->socket, ENET_SOCKOPT_RCVBUF, 256 * 1024);
    ENetAddress address{};
    address.host = ENET_HOST_ANY;
    address.port = options.port;
    if (enet_socket_bind(impl->socket, &address) < 0) return fail(std::format("could not listen on UDP port {}", options.port));
    ENetAddress bound{};
    if (enet_socket_get_address(impl->socket, &bound) == 0) impl->port = bound.port;
    else impl->port = options.port;
    return std::unique_ptr<LiveFaceReceiver>(new LiveFaceReceiver(std::move(impl)));
}

std::size_t LiveFaceReceiver::poll(std::vector<LiveFaceFrame>& out, std::size_t limit) {
    std::array<std::uint8_t, 2048> data{};
    std::size_t added = 0;
    for (std::size_t i = 0; i < limit; ++i) {
        ENetBuffer buffer{};
        buffer.data = data.data();
        buffer.dataLength = data.size();
        ENetAddress from{};
        const int n = enet_socket_receive(impl_->socket, &from, &buffer, 1);
        if (n == 0) break;
        if (n < 0) {
            if (n == -2) { // truncated datagram
                ++impl_->rejected;
                continue;
            }
            impl_->last_error = "UDP receive failed";
            break;
        }
        ++impl_->received;
        LiveFaceParse p = parse_live_face(std::span<const std::uint8_t>(data.data(), std::size_t(n)));
        if (!p.frame) {
            ++impl_->rejected;
            impl_->last_error = std::move(p.error);
            continue;
        }
        out.push_back(std::move(*p.frame));
        ++added;
    }
    return added;
}

std::uint16_t LiveFaceReceiver::port() const noexcept { return impl_->port; }
std::uint64_t LiveFaceReceiver::received() const noexcept { return impl_->received; }
std::uint64_t LiveFaceReceiver::rejected() const noexcept { return impl_->rejected; }
const std::string& LiveFaceReceiver::last_error() const noexcept { return impl_->last_error; }

bool send_live_face(std::string_view host, std::uint16_t port, std::span<const std::uint8_t> bytes) {
    if (enet_initialize() != 0) return false;
    bool ok = false;
    const ENetSocket s = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    if (s != ENET_SOCKET_NULL) {
        ENetAddress to{};
        const std::string h(host);
        to.port = port;
        if (enet_address_set_host_ip(&to, h.c_str()) == 0) {
            ENetBuffer buffer{};
            buffer.data = const_cast<std::uint8_t*>(bytes.data());
            buffer.dataLength = bytes.size();
            ok = enet_socket_send(s, &to, &buffer, 1) == int(bytes.size());
        }
        enet_socket_destroy(s);
    }
    enet_deinitialize();
    return ok;
}

} // namespace gamut::anatomy::capture
