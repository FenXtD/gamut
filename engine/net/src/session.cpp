// SPDX-License-Identifier: Apache-2.0
// Client/server sessions: handshake, input, spawn/despawn, snapshots, variables, messages.
#include "gamut/net/net.hpp"

#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/net/wire.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace gamut::net {

using scene::Scene;
using scene::Transform;

namespace {

// ---- protocol ---------------------------------------------------------------------------------

constexpr std::uint32_t kMagic = 0x54434956; // "VICT"
enum Msg : std::uint8_t {
    // client -> server
    kHello = 1,
    kInput = 2,
    kClientMessage = 3,
    kClientGoodbye = 4,
    // server -> client
    kWelcome = 10,
    kReject = 11,
    kSpawn = 12,
    kDespawn = 13,
    kVars = 14,
    kServerMessage = 15,
    kSnapshot = 16,
    kServerGoodbye = 17,
    kRoster = 18,
    kComponents = 19, // varuint net_id, varuint n, n x (str component, str json; null = removed)
    kTravel = 20,     // u32 level seq, str level, str params json (ADR-0259)
    kCull = 21,       // varuint net_id, u32 newest snapshot seq sent: left relevancy (ADR-0703)
};
constexpr std::size_t kMaxLevelBytes = 512;
constexpr std::size_t kMaxTravelParamsBytes = 16 * 1024;
constexpr std::size_t kMaxComponentBytes = 64 * 1024;
// kSpawned (ADR-0709): created at run time on the server (not in the level file); its spawn
// carries the entity subtree so clients can build it.
enum SpawnKind : std::uint8_t { kSceneEntity = 0, kPlayer = 1, kSpawned = 2 };
constexpr std::size_t kMaxSpawnSubtreeBytes = 192 * 1024;
constexpr std::size_t kMaxInputFrames = 8;
// Session time per server tick, exactly as clients stamp snapshot samples (tick * float(1/60)).
constexpr double kTickSeconds = static_cast<double>(1.0f / 60.0f);
constexpr std::size_t kMaxGameId = 256;
constexpr std::size_t kMaxPlayerName = 32;
constexpr float kResendInterval = 1.0f; // unchanged transforms are re-sent this often (loss recovery)

// Key names shared with platform::key_name (the net module has no platform dependency).
constexpr const char* kKeys[] = {
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X",
    "Y", "Z", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "Escape", "Enter", "Tab", "Backspace", "Space", "Delete",
    "Insert", "Home", "End", "PageUp", "PageDown", "Left", "Right", "Up", "Down", "LeftShift", "RightShift", "LeftCtrl",
    "RightCtrl", "LeftAlt", "RightAlt", "LeftSuper", "RightSuper", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9",
    "F10", "F11", "F12", "Minus", "Equals", "LeftBracket", "RightBracket", "Backslash", "Semicolon", "Apostrophe", "Grave",
    "Comma", "Period", "Slash"};
constexpr std::size_t kKeyCount = std::size(kKeys);
static_assert(kKeyCount <= 128);

int key_index(std::string_view name) {
    for (std::size_t i = 0; i < kKeyCount; ++i)
        if (name == kKeys[i]) return static_cast<int>(i);
    return -1;
}

struct KeyBits {
    std::uint64_t lo{0}, hi{0};
    [[nodiscard]] bool test(int i) const noexcept { return i >= 0 && (i < 64 ? (lo >> i) & 1 : (hi >> (i - 64)) & 1); }
    void set(int i) noexcept {
        if (i < 0) return;
        if (i < 64) lo |= 1ull << i;
        else hi |= 1ull << (i - 64);
    }
    KeyBits operator|(KeyBits o) const noexcept { return {lo | o.lo, hi | o.hi}; }
};

struct InputFrame {
    std::uint32_t seq{0};
    KeyBits keys;
    std::uint8_t mouse{0};
    // Gamepads merged into one: any pad's buttons, the strongest deflection per axis.
    bool pad{false};
    std::uint16_t pad_buttons{0};
    std::array<std::int16_t, gameplay::kGamepadAxisCount> pad_axes{};
    math::Vec2 mouse_delta{}; // pointer motion during this frame, in pixels (protocol 8, ADR-1272)
    float wheel{0};           // wheel notches scrolled this frame (protocol 9, ADR-1459)
    math::Vec2 pointer{};     // pointer position in the client's window pixels (protocol 9, ADR-1459)
    // Fingers down, in touch order, and UTF-8 text typed this frame (protocol 10, ADR-1465).
    std::uint8_t touch_count{0};
    std::array<gameplay::Touch, 10> touches{}; // kMaxNetTouches
    std::string text;
    // IME composition: the reading being composed and the bytes before its cursor (protocol 11,
    // ADR-1470). State, not an event: every frame carries it while it lasts.
    std::string composition;
    std::uint8_t composition_cursor{0};
    double view{-1}; // server: session time the client displayed when it sampled this frame
    // The view the client's simulation settled on after this frame (protocol 12, ADR-2614).
    bool rotated{false};
    gameplay::ControlRotation rotation{};
};

std::int16_t quantize_axis(float v) {
    return static_cast<std::int16_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
}
float axis_value(std::int16_t q) { return static_cast<float>(q) / 32767.0f; }

// Larger per-frame motion is not a real pointer; finite values are clamped rather than refused.
constexpr float kMaxMouseDelta = 16384.0f;
math::Vec2 clamp_mouse_delta(math::Vec2 d) {
    const auto c = [](float v) { return std::isfinite(v) ? std::clamp(v, -kMaxMouseDelta, kMaxMouseDelta) : 0.0f; };
    return {c(d.x), c(d.y)};
}
// A frame scrolls at most this many notches; the pointer stays within this many pixels.
constexpr float kMaxWheel = 1024.0f;
constexpr float kMaxPointer = 65536.0f;
float clamp_wheel(float v) { return std::isfinite(v) ? std::clamp(v, -kMaxWheel, kMaxWheel) : 0.0f; }
math::Vec2 clamp_pointer(math::Vec2 p) {
    const auto c = [](float v) { return std::isfinite(v) ? std::clamp(v, -kMaxPointer, kMaxPointer) : 0.0f; };
    return {c(p.x), c(p.y)};
}
// Touch and text limits (ADR-1465): ten fingers, 64 bytes of typed text per frame. Text past
// that waits on the client and goes out in the next frames (ADR-1469), up to kMaxQueuedText.
constexpr std::size_t kMaxNetTouches = 10;
constexpr std::size_t kMaxNetText = 64;
constexpr std::size_t kMaxQueuedText = 4096;
constexpr std::size_t kMaxNetComposition = 128; // a long reading; the cursor fits in a byte
// Length of the longest prefix of `s` that is whole, valid UTF-8 and at most `max` bytes. Returns
// s.size() when all of it is.
std::size_t utf8_prefix(std::string_view s, std::size_t max) {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t n = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > s.size() || i + n > max) break;
        bool ok = true;
        for (std::size_t k = 1; k < n; ++k) ok &= (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (!ok) break;
        // No overlong forms, surrogates or code points past U+10FFFF.
        std::uint32_t cp = n == 1 ? b : b & (0x7F >> n);
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        static constexpr std::uint32_t kMin[5]{0, 0, 0x80, 0x800, 0x10000};
        if (cp < kMin[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) break;
        i += n;
    }
    return i;
}
std::string clamp_text(std::string_view s, std::size_t max = kMaxNetText) { return std::string(s.substr(0, utf8_prefix(s, max))); }
gameplay::Touch clamp_touch(gameplay::Touch t) {
    t.position = clamp_pointer(t.position);
    t.pressure = std::isfinite(t.pressure) ? std::clamp(t.pressure, 0.0f, 1.0f) : 0.0f;
    return t;
}

// `queued` is the client's typed text not sent yet: this frame's typing joins it and the frame
// carries as much of the front as fits.
InputFrame sample(const gameplay::InputSource* in, std::uint32_t seq, std::string& queued) {
    InputFrame f;
    f.seq = seq;
    if (in) {
        const std::string_view typed = in->text_input();
        queued.append(typed.substr(0, utf8_prefix(typed, kMaxQueuedText - std::min(queued.size(), kMaxQueuedText))));
    }
    const std::size_t take = utf8_prefix(queued, kMaxNetText);
    f.text = queued.substr(0, take);
    queued.erase(0, take);
    if (!in) return f;
    {
        const std::string_view comp = in->text_composition();
        f.composition = std::string(comp.substr(0, utf8_prefix(comp, kMaxNetComposition)));
        f.composition_cursor = static_cast<std::uint8_t>(utf8_prefix(f.composition, std::min(in->text_composition_cursor(), f.composition.size())));
    }
    for (std::size_t i = 0; i < kKeyCount; ++i)
        if (in->key_down(kKeys[i])) f.keys.set(static_cast<int>(i));
    for (int b = 0; b < 8; ++b)
        if (in->mouse_down(b)) f.mouse |= static_cast<std::uint8_t>(1u << b);
    f.mouse_delta = clamp_mouse_delta(in->mouse_delta());
    f.wheel = clamp_wheel(in->mouse_wheel());
    f.pointer = clamp_pointer(in->mouse_position());
    const int touches = std::clamp(in->touch_count(), 0, static_cast<int>(kMaxNetTouches));
    for (int i = 0; i < touches; ++i) f.touches[static_cast<std::size_t>(i)] = clamp_touch(in->touch(i));
    f.touch_count = static_cast<std::uint8_t>(touches);
    std::array<float, gameplay::kGamepadAxisCount> axes{};
    for (int p = 0; p < gameplay::kMaxGamepads; ++p) {
        if (!in->gamepad_connected(p)) continue;
        f.pad = true;
        for (int b = 0; b < gameplay::kGamepadButtonCount; ++b)
            if (in->gamepad_button(p, b)) f.pad_buttons |= static_cast<std::uint16_t>(1u << b);
        for (int a = 0; a < gameplay::kGamepadAxisCount; ++a) {
            const float v = in->gamepad_axis(p, a);
            if (std::fabs(v) > std::fabs(axes[static_cast<std::size_t>(a)])) axes[static_cast<std::size_t>(a)] = v;
        }
    }
    for (std::size_t a = 0; a < axes.size(); ++a) f.pad_axes[a] = quantize_axis(axes[a]);
    return f;
}

// Input of one remote client as seen by the server's scripts.
class RemoteInput final : public gameplay::InputSource {
public:
    void apply(const InputFrame& f) {
        hold();
        cur_ = f.keys;
        mouse_ = f.mouse;
        pad_ = f.pad;
        buttons_ = f.pad_buttons;
        axes_ = f.pad_axes;
        delta_ = f.mouse_delta;
        wheel_ = f.wheel;
        pointer_ = f.pointer;
        touch_count_ = f.touch_count;
        touches_ = f.touches;
        text_ = f.text;
        composition_ = f.composition;
        composition_cursor_ = f.composition_cursor;
        if (f.rotated) rotation_ = f.rotation; // held through later holds, so the view stays put
    }
    // A tick without a fresh frame repeats the held keys but not the pointer motion: the late
    // frame still brings its own delta, so the total rotation matches the client's (ADR-1272).
    // The wheel works the same way; the pointer stays where it was (ADR-1459). Fingers stay down
    // and typed text is not typed again (ADR-1465).
    void hold() {
        delta_ = {};
        wheel_ = 0;
        text_.clear();
        prev_ = cur_;
        prev_mouse_ = mouse_;
        prev_buttons_ = buttons_;
        prev_axes_ = axes_;
    }
    [[nodiscard]] KeyBits keys() const noexcept { return cur_; }
    [[nodiscard]] std::uint8_t mouse_bits() const noexcept { return mouse_; }
    [[nodiscard]] std::uint16_t button_bits() const noexcept { return buttons_; }
    [[nodiscard]] bool key_down(std::string_view k) const override { return cur_.test(key_index(k)); }
    [[nodiscard]] bool key_pressed(std::string_view k) const override {
        const int i = key_index(k);
        return cur_.test(i) && !prev_.test(i);
    }
    [[nodiscard]] bool key_released(std::string_view k) const override {
        const int i = key_index(k);
        return !cur_.test(i) && prev_.test(i);
    }
    [[nodiscard]] bool mouse_down(int b) const override { return b >= 0 && b < 8 && ((mouse_ >> b) & 1); }
    [[nodiscard]] bool mouse_pressed(int b) const override { return mouse_down(b) && !((prev_mouse_ >> b) & 1); }
    [[nodiscard]] math::Vec2 mouse_position() const override { return pointer_; }
    [[nodiscard]] math::Vec2 mouse_delta() const override { return delta_; }
    [[nodiscard]] float mouse_wheel() const override { return wheel_; }
    [[nodiscard]] int touch_count() const override { return touch_count_; }
    [[nodiscard]] gameplay::Touch touch(int i) const override {
        return i >= 0 && i < touch_count_ ? touches_[static_cast<std::size_t>(i)] : gameplay::Touch{};
    }
    [[nodiscard]] std::string_view text_input() const override { return text_; }
    [[nodiscard]] std::string_view text_composition() const override { return composition_; }
    [[nodiscard]] std::size_t text_composition_cursor() const override { return composition_cursor_; }
    [[nodiscard]] std::optional<gameplay::ControlRotation> control_rotation() const override { return rotation_; }
    [[nodiscard]] bool mouse_released(int b) const override {
        return b >= 0 && b < 8 && !((mouse_ >> b) & 1) && ((prev_mouse_ >> b) & 1);
    }
    [[nodiscard]] bool gamepad_connected(int pad) const override { return pad == 0 && pad_; }
    [[nodiscard]] bool gamepad_button(int pad, int b, bool previous = false) const override {
        if (pad != 0 || b < 0 || b >= gameplay::kGamepadButtonCount) return false;
        return (((previous ? prev_buttons_ : buttons_) >> b) & 1u) != 0;
    }
    [[nodiscard]] float gamepad_axis(int pad, int a, bool previous = false) const override {
        if (pad != 0 || a < 0 || a >= gameplay::kGamepadAxisCount) return 0;
        return axis_value((previous ? prev_axes_ : axes_)[static_cast<std::size_t>(a)]);
    }

private:
    KeyBits cur_, prev_;
    std::uint8_t mouse_{0}, prev_mouse_{0};
    bool pad_{false};
    std::uint16_t buttons_{0}, prev_buttons_{0};
    std::array<std::int16_t, gameplay::kGamepadAxisCount> axes_{}, prev_axes_{};
    math::Vec2 delta_{};
    float wheel_{0};
    math::Vec2 pointer_{};
    std::optional<gameplay::ControlRotation> rotation_;
    std::string composition_; // held, like the keys, until a frame changes it
    std::size_t composition_cursor_{0};
    std::uint8_t touch_count_{0};
    std::array<gameplay::Touch, kMaxNetTouches> touches_{};
    std::string text_;
};

std::vector<std::uint8_t> encode_json(const json::Value& v) {
    const std::string s = json::stringify(v, false);
    return {s.begin(), s.end()};
}

Result<json::Value> decode_json(const std::string& text, std::size_t max_bytes) {
    json::ParseLimits limits;
    limits.max_depth = 16;
    limits.max_bytes = max_bytes;
    limits.max_string_bytes = max_bytes;
    return json::parse(text, limits);
}

bool valid_name(std::string_view n) {
    if (n.empty() || n.size() > kMaxNameBytes) return false;
    return std::all_of(n.begin(), n.end(), [](char c) { return c > 31 && c < 127; });
}

std::string clean_player_name(std::string n) {
    std::string out;
    for (const char c : n)
        if (c > 31 && c < 127 && out.size() < kMaxPlayerName && !(c == ' ' && out.empty())) out.push_back(c);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? std::string("player") : out;
}

void write_uuid(ByteWriter& w, Uuid u) {
    w.u64(u.hi);
    w.u64(u.lo);
}
Uuid read_uuid(ByteReader& r) {
    Uuid u;
    u.hi = r.u64();
    u.lo = r.u64();
    return u;
}

// ---- snapshot states ---------------------------------------------------------------------------
// Snapshots carry quantized transforms so server and client agree bit-for-bit on what a client
// knows: positions in millimetres, rotations as the wire's 16-bit components. Each snapshot is
// encoded against a baseline (an earlier snapshot the client acknowledged); entities equal to
// their baseline are omitted and the rest send small zigzag-varint deltas per component.

constexpr float kPosScale = 1000.0f; // 1 mm
constexpr std::size_t kServerViews = 32; // sent snapshots remembered per client (~1 s at 30 Hz)
constexpr std::size_t kClientViews = 64;

struct QState {
    std::array<std::int32_t, 3> p{};
    std::array<std::uint16_t, 4> q{32768, 32768, 32768, 65535}; // identity
    bool operator==(const QState&) const = default;
};

QState quantize(math::Vec3 p, math::Quat q) {
    QState s;
    const float in[3] = {p.x, p.y, p.z};
    for (int i = 0; i < 3; ++i)
        s.p[static_cast<std::size_t>(i)] = static_cast<std::int32_t>(std::clamp(std::llround(static_cast<double>(in[i]) * kPosScale), -1'000'000'000ll, 1'000'000'000ll));
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    const float c[4] = {q.x, q.y, q.z, q.w};
    for (int i = 0; i < 4; ++i) {
        const float k = std::clamp(c[i], -1.0f, 1.0f);
        s.q[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(static_cast<std::int32_t>(k * 32767.0f) + 32768);
    }
    return s;
}
math::Vec3 position_of(const QState& s) {
    return {static_cast<float>(s.p[0]) / kPosScale, static_cast<float>(s.p[1]) / kPosScale, static_cast<float>(s.p[2]) / kPosScale};
}
math::Quat rotation_of(const QState& s) {
    float c[4];
    for (int i = 0; i < 4; ++i) c[i] = (static_cast<float>(s.q[static_cast<std::size_t>(i)]) - 32768.0f) / 32767.0f;
    const float len = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2] + c[3] * c[3]);
    if (len < 1e-3f) return {};
    return {c[0] / len, c[1] / len, c[2] / len, c[3] / len};
}

// What a client knows after decoding one snapshot: net id -> state, sorted by id.
using View = std::vector<std::pair<std::uint32_t, QState>>;
const QState* find_state(const View& v, std::uint32_t id) {
    const auto it = std::lower_bound(v.begin(), v.end(), id, [](const auto& e, std::uint32_t k) { return e.first < k; });
    return it != v.end() && it->first == id ? &it->second : nullptr;
}
void put_state(View& v, std::uint32_t id, const QState& st) {
    const auto it = std::lower_bound(v.begin(), v.end(), id, [](const auto& e, std::uint32_t k) { return e.first < k; });
    if (it != v.end() && it->first == id) it->second = st;
    else v.insert(it, {id, st});
}
std::uint64_t zigzag(std::int64_t v) { return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63); }
// Largest delta a well-formed snapshot can carry: two int32 positions differ by less than 2^32,
// two 16-bit rotation components by at most 65535. Larger deltas fail the packet (ByteReader::svarint).
constexpr std::uint64_t kMaxPositionDelta = 0xFFFFFFFFull;
constexpr std::uint64_t kMaxRotationDelta = 0xFFFFull;

enum EntryFlags : std::uint32_t { kHasPosition = 1, kHasRotation = 2 };

void write_entry(ByteWriter& w, std::uint32_t id, const QState& st, const QState& base) {
    std::uint32_t flags = 0;
    if (st.p != base.p) flags |= kHasPosition;
    if (st.q != base.q) flags |= kHasRotation;
    w.varuint((static_cast<std::uint64_t>(id) << 2) | flags);
    if (flags & kHasPosition)
        for (std::size_t i = 0; i < 3; ++i) w.varuint(zigzag(static_cast<std::int64_t>(st.p[i]) - base.p[i]));
    if (flags & kHasRotation)
        for (std::size_t i = 0; i < 4; ++i) w.varuint(zigzag(static_cast<std::int64_t>(st.q[i]) - base.q[i]));
}

// ---- scene helpers ----------------------------------------------------------------------------

struct Template {
    Uuid uuid;
    json::Value snapshot; // save_subtree() of the template entity
    math::Vec3 position;
    math::Quat rotation;
};

// Removes the scene's player templates, keeping their snapshots for instantiation.
std::vector<Template> park_templates(Scene& scene) {
    std::vector<Template> out;
    std::vector<Entity> found;
    scene.world().each<NetworkIdentityComponent>([&](Entity e, NetworkIdentityComponent& id) {
        if (id.player_template) found.push_back(e);
    });
    for (const Entity e : found) {
        if (!scene.world().alive(e)) continue;
        Template t;
        t.uuid = scene.uuid(e);
        t.snapshot = scene.save_subtree(e);
        if (const auto* tr = scene.world().get<Transform>(e)) {
            t.position = tr->position;
            t.rotation = tr->rotation;
        }
        scene.destroy(e);
        out.push_back(std::move(t));
    }
    return out;
}

// Instantiates a parked template with fresh UUIDs. The copy is no longer a template.
Result<Entity> instantiate(Scene& scene, const Template& t, std::string_view name) {
    json::Value snaps = t.snapshot;
    std::unordered_map<std::string, std::string> remap;
    for (const auto& ev : snaps.as_array()) remap[ev["uuid"].as_string_or("")] = Uuid::generate().to_string();
    bool first = true;
    for (auto& ev : snaps.as_array()) {
        json::Value out = json::Value::object();
        for (const auto& [k, v] : ev.as_object()) {
            if (k == "uuid") out.set("uuid", remap[v.as_string_or("")]);
            else if (k == "parent" || k == "next") {
                const auto it = remap.find(v.as_string_or(""));
                if (it != remap.end()) out.set(k, it->second);
                else if (k == "parent") out.set(k, v); // the template's own parent
            } else if (k == "name" && first) out.set("name", std::string(name));
            else out.set(k, v);
        }
        ev = std::move(out);
        first = false;
    }
    GAMUT_TRY_STATUS(scene.restore_subtree(snaps));
    const Entity root = scene.find([&] {
        Uuid u;
        (void)Uuid::parse(snaps[0]["uuid"].as_string_or(""), u);
        return u;
    }());
    if (root.is_null()) return make_error(ErrorCode::Unknown, "player template instantiation failed");
    if (auto* id = scene.world().get<NetworkIdentityComponent>(root)) id->player_template = false;
    return root;
}

NetState& state_of(Scene& scene, Entity e) {
    if (auto* s = scene.world().get<NetState>(e)) return *s;
    return scene.world().add<NetState>(e);
}

// Clients do not simulate entities they do not own: dynamic bodies follow snapshots kinematically
// and characters stop falling between snapshot positions.
void make_proxy(Scene& scene, Entity e) {
    auto& w = scene.world();
    if (auto* rb = w.get<physics::RigidBodyComponent>(e); rb && rb->type == physics::BodyType::Dynamic) rb->type = physics::BodyType::Kinematic;
    if (auto* rb = w.get<physics::RigidBody2DComponent>(e); rb && rb->type == physics::BodyType::Dynamic) rb->type = physics::BodyType::Kinematic;
    if (auto* cc = w.get<physics::CharacterControllerComponent>(e)) cc->gravity_scale = 0;
    if (auto* cc = w.get<physics::CharacterController2DComponent>(e)) cc->gravity_scale = 0;
}

struct Binding {
    NetContext* context{nullptr};
};

// Rolling byte counters for kbps diagnostics.
struct Meter {
    double window_start{0};
    std::uint64_t window_bytes{0};
    float kbps{0};
    std::uint64_t total{0};
    void add(std::size_t n) {
        window_bytes += n;
        total += n;
    }
    void tick(double now) {
        if (now - window_start >= 1.0) {
            kbps = static_cast<float>(static_cast<double>(window_bytes) * 8.0 / 1000.0 / std::max(1e-6, now - window_start));
            window_bytes = 0;
            window_start = now;
        }
    }
};

} // namespace

// ---- components / context ---------------------------------------------------------------------

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<NetworkIdentityComponent>("NetworkIdentity", "Networking")
            .field(&NetworkIdentityComponent::player_template, "player_template",
                   {.tooltip = "Spawned once per connected client (who owns and controls the copy); offline it is the local player"})
            .field(&NetworkIdentityComponent::replicate_transform, "replicate_transform", {.tooltip = "Send position/rotation to clients"})
            .field(&NetworkIdentityComponent::relevancy_radius, "relevancy_radius",
                   {.min = 0, .max = 10000, .speed = 0.5f, .tooltip = "Only clients whose player is this close receive updates (0 = everyone)"})
            .field(&NetworkIdentityComponent::priority, "priority", {.min = 0.01f, .max = 100, .speed = 0.05f, .tooltip = "Share of the snapshot budget"})
            .commit();
    });
}

const char* to_string(Role r) noexcept {
    switch (r) {
    case Role::Offline: return "offline";
    case Role::Server: return "server";
    case Role::Client: return "client";
    }
    return "offline";
}

NetContext* context_of(Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->context : nullptr;
}

void bind(Scene& scene, NetContext* context) {
    if (auto* b = scene.world().resource<Binding>()) b->context = context;
    else scene.world().set_resource<Binding>().context = context;
}

Role role_of(Scene& scene) {
    const auto* c = context_of(scene);
    return c ? c->role() : Role::Offline;
}

std::uint16_t owner_of(Scene& scene, Entity e) {
    for (Entity x = e; !x.is_null() && scene.world().alive(x); x = scene.parent(x))
        if (const auto* s = scene.world().get<NetState>(x); s && s->net_id) return s->owner;
    return kServerId;
}

namespace {
// Nearest ancestor-or-self that a session tracks.
const NetState* tracked_state(Scene& scene, Entity e) {
    for (Entity x = e; !x.is_null() && scene.world().alive(x); x = scene.parent(x))
        if (const auto* s = scene.world().get<NetState>(x); s && s->net_id) return s;
    return nullptr;
}
} // namespace

bool has_authority(Scene& scene, Entity) { return role_of(scene) != Role::Client; }

bool is_local(Scene& scene, Entity e) {
    switch (role_of(scene)) {
    case Role::Offline: return true;
    case Role::Server: return owner_of(scene, e) == kServerId;
    case Role::Client: {
        const NetState* s = tracked_state(scene, e);
        return s && s->local;
    }
    }
    return false;
}

Status set_var(Scene& scene, Entity e, std::string_view key, const json::Value& value) {
    if (!scene.world().alive(e)) return make_error(ErrorCode::InvalidArgument, "set_net: entity is not alive");
    if (!has_authority(scene, e)) return make_error(ErrorCode::InvalidArgument, "set_net: only the server may change network variables");
    if (!valid_name(key)) return make_error(ErrorCode::InvalidArgument, "set_net: key must be 1-64 printable characters");
    if (value.is_array() || value.is_object()) {
        if (json::stringify(value, false).size() > kMaxVarBytes)
            return make_error(ErrorCode::LimitExceeded, "set_net: value larger than " + std::to_string(kMaxVarBytes) + " bytes");
    } else if (value.is_string() && value.as_string().size() > kMaxVarBytes) {
        return make_error(ErrorCode::LimitExceeded, "set_net: value larger than " + std::to_string(kMaxVarBytes) + " bytes");
    }
    NetState& s = state_of(scene, e);
    if (value.is_null()) {
        json::Value out = json::Value::object();
        for (const auto& [k, v] : s.vars.as_object())
            if (k != key) out.set(k, v);
        s.vars = std::move(out);
    } else {
        s.vars.set(key, value);
    }
    return {};
}

json::Value get_var(Scene& scene, Entity e, std::string_view key) {
    if (!scene.world().alive(e)) return {};
    const auto* s = scene.world().get<NetState>(e);
    if (!s) return {};
    const json::Value* v = s->vars.find(key);
    return v ? *v : json::Value{};
}

std::string make_game_id(std::string_view project, std::string_view scene_path) {
    return std::string(project) + "|" + std::string(scene_path);
}

// =================================================================================================
// Server
// =================================================================================================

struct NetServer::Impl {
    std::unique_ptr<Transport> transport;
    ServerOptions options;
    Scene* scene{nullptr};
    bool begun{false};
    std::vector<Template> templates;
    std::uint32_t tick{0};
    std::uint32_t next_net_id{1};
    std::uint16_t next_client_id{1};
    double now{0};
    Entity host_player; // listen server: the host's own character (owner kServerId)
    // Characters of clients whose connection dropped, kept for options.reconnect_grace seconds.
    struct Held {
        std::uint16_t id{0};
        std::string name;
        std::uint64_t token{0};
        Entity player;
        double deadline{0};
    };
    std::vector<Held> held;
    // Level travel (ADR-0259).
    std::uint32_t level_seq{0};
    std::string level;
    json::Value level_params;

    struct Tracked {
        Entity e;
        std::uint8_t kind{kSceneEntity};
        Uuid uuid; // scene entity uuid, or the template uuid for players
        std::uint16_t owner{kServerId};
        std::string name;
        json::Value sent_vars = json::Value::object();
        // Debugging counters (replication()).
        std::uint64_t updates{0}, bytes{0}, var_updates{0}, var_bytes{0}, deferred{0};
        std::uint64_t component_updates{0}, component_bytes{0};
        std::map<std::string, json::Value, std::less<>> sent_components; // replication keys
        double last_update{-1};
        std::set<std::uint16_t> relevant_to; // client ids whose latest snapshot considered it
        // Interest cache, refreshed once per tick by refresh_interest() (ADR-0594).
        math::Vec3 i_pos{};
        float i_radius{0}, i_priority{1};
        bool i_xf{false}, i_replicate{true};
    };
    std::map<std::uint32_t, Tracked> tracked;
    std::set<Uuid> level_entities; // networked entities of the level as begun (ADR-0709)

    std::uint64_t hello_timeouts{0}; // peers dropped by expire_silent (ADR-1269)
    double last_refill{-1}; // server time of the last message-token refill (ADR-1273)
    struct Client {
        PeerId peer{0};
        std::uint16_t id{0};
        std::string name;
        bool welcomed{false};
        Entity player;
        std::uint64_t token{0}; // presented by this client to reclaim its character after a drop
        std::deque<InputFrame> inputs;
        std::uint32_t last_received_seq{0}, last_processed_seq{0};
        bool fresh_input{false}; // this frame applied input last_processed_seq (not a hold)
        std::uint64_t holds{0}, merges{0};
        double view_time{-1}; // of the newest applied frame
        float view_lag_ms{0};
        std::uint64_t rewinds{0}, rewinds_clamped{0};
        RemoteInput input;
        double echo_time{0}, echo_received{0};
        float snapshot_accum{0};
        float tokens{0};
        std::uint32_t violations{0};
        double connected_at{0}; // server time of the transport connection (hello timeout)
        struct Sent {
            QState q; // last sent state (non-delta mode)
            double at{-1e9};
            float priority{0};
        };
        std::unordered_map<std::uint32_t, Sent> sent;
        // Delta snapshots: what each recent snapshot told the client, and the newest it confirmed.
        std::uint32_t snapshot_seq{0}, snapshot_ack{0};
        std::deque<std::pair<std::uint32_t, View>> views;
        // Interest management and bandwidth (ADR-0506). Sending is accounted through a const
        // reference (broadcasts), so the meters are mutable.
        mutable Meter meter;
        mutable double bandwidth_tokens{0}; // bytes it may still be sent; negative = overdrawn
        std::uint64_t throttled{0}, catchups{0};
        std::uint32_t relevant_count{0}, deferred_count{0};
        // State that changed while an entity was not relevant to this client, sent on re-entry:
        // variable keys per net id, and net ids whose components changed.
        std::unordered_map<std::uint32_t, std::set<std::string, std::less<>>> stale_vars;
        std::set<std::uint32_t> stale_components;
        // Interest cache (ADR-0594): the player's position this tick and the net ids the last
        // snapshot considered relevant (sorted), to clear relevant_to for those that left.
        math::Vec3 i_view{};
        bool i_viewer{false};
        std::vector<std::uint32_t> i_relevant;
        // Relevancy-scoped existence (ADR-0703): player characters spawned on this client.
        std::unordered_set<std::uint32_t> known;
        std::uint64_t scoped_spawns{0}, scoped_despawns{0};
    };
    std::map<PeerId, Client> clients;
    // Interest grid (ADR-0594): entities with a relevancy radius bucketed in a uniform xz hash
    // grid, so a client's snapshot only visits entities near its player instead of all of them.
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> interest_cells;
    std::vector<std::uint32_t> interest_always; // no radius or no transform: relevant to everyone
    std::vector<std::uint32_t> interest_wide;   // radius spans more than two cells: tested directly
    std::unordered_map<std::uint16_t, std::vector<std::uint32_t>> interest_owned;
    float interest_cell{1}, interest_reach{0};
    std::uint64_t interest_tests{0};
    std::vector<std::uint32_t> ids_scratch;
    std::vector<NetMessage> inbox;
    std::vector<TransportEvent> events;
    Meter out_meter, in_meter;
    std::uint64_t snapshots_sent{0}, delta_snapshots{0};
    std::uint32_t last_snapshot_bytes{0}, last_deferred{0};
    std::uint64_t rejected{0};
    NetServer* owner_ctx{nullptr};

    void send(const Client& c, Channel ch, const ByteWriter& w) {
        transport->send(c.peer, ch, w.data());
        out_meter.add(w.size());
        c.meter.add(w.size());
        c.bandwidth_tokens -= static_cast<double>(w.size());
    }
    // Bytes per second a client may be sent (0 = unlimited) and the burst it may bank.
    [[nodiscard]] double bandwidth_rate() const { return std::max(0.0f, options.client_bandwidth_kbps) * 1000.0 / 8.0; }
    [[nodiscard]] double bandwidth_burst() const {
        return std::max(bandwidth_rate() * 0.25, 2.0 * static_cast<double>(options.snapshot_budget));
    }
    // Whether `t` is of interest to `c` (ADR-0506): always for its owner and for entities without
    // a relevancy radius; otherwise while the client's player is within the radius. Transforms,
    // variables and components all follow this, so a far entity costs a client nothing but its
    // spawn message.
    [[nodiscard]] bool relevant(const Client& c, const Tracked& t) const {
        if (t.owner == c.id) return true;
        if (!t.i_xf || t.i_radius <= 0 || !c.i_viewer) return true;
        return math::length(t.i_pos - c.i_view) <= t.i_radius;
    }
    static std::uint64_t cell_key(std::int64_t x, std::int64_t z) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
    }
    // True when `v` maps to a cell index well inside int64 (|cell| < 2^30); positions beyond that
    // are handled by the brute-force paths instead of an out-of-range float cast (ADR-1406).
    [[nodiscard]] bool cellable(double v) const {
        return std::isfinite(v) && std::abs(v / static_cast<double>(interest_cell)) < 1073741824.0;
    }
    [[nodiscard]] std::int64_t cell_of(double v) const {
        return static_cast<std::int64_t>(std::floor(v / static_cast<double>(interest_cell)));
    }
    // Caches positions and radii for this tick and rebuilds the interest grid (ADR-0594). The
    // cell is ServerOptions::interest_cell, or the median relevancy radius when that is 0, so a
    // typical entity touches a handful of cells; much larger radii go to a short list instead.
    void refresh_interest() {
        auto& w = scene->world();
        interest_always.clear();
        interest_wide.clear();
        interest_owned.clear();
        if (interest_cells.size() > 4 * tracked.size() + 64) interest_cells.clear();
        for (auto& [k, v] : interest_cells) v.clear();
        std::vector<float> radii;
        for (auto& [id, tr] : tracked) {
            const bool alive = w.alive(tr.e);
            const auto* ni = alive ? w.get<NetworkIdentityComponent>(tr.e) : nullptr;
            const Transform* xf = alive ? w.get<Transform>(tr.e) : nullptr;
            tr.i_xf = xf != nullptr;
            tr.i_pos = xf ? xf->position : math::Vec3{};
            tr.i_radius = ni ? ni->relevancy_radius : 0.0f;
            tr.i_priority = ni ? ni->priority : 1.0f;
            tr.i_replicate = !ni || ni->replicate_transform;
            if (tr.owner != kServerId) interest_owned[tr.owner].push_back(id);
            if (tr.i_xf && tr.i_radius > 0 && std::isfinite(tr.i_radius)) radii.push_back(tr.i_radius);
        }
        if (options.interest_cell > 0) {
            interest_cell = options.interest_cell;
        } else if (!radii.empty()) {
            std::nth_element(radii.begin(), radii.begin() + static_cast<std::ptrdiff_t>(radii.size() / 2), radii.end());
            interest_cell = radii[radii.size() / 2];
        }
        interest_cell = std::max(1.0f, interest_cell);
        interest_reach = 0;
        for (auto& [id, tr] : tracked) {
            if (!tr.i_xf || tr.i_radius <= 0) {
                interest_always.push_back(id);
            } else if (!std::isfinite(tr.i_radius) || tr.i_radius > 2 * interest_cell ||
                       !cellable(tr.i_pos.x) || !cellable(tr.i_pos.z)) {
                interest_wide.push_back(id);
            } else {
                interest_cells[cell_key(cell_of(tr.i_pos.x), cell_of(tr.i_pos.z))].push_back(id);
                interest_reach = std::max(interest_reach, tr.i_radius);
            }
        }
        for (auto& [peer, c] : clients) {
            const Transform* viewer = w.alive(c.player) ? w.get<Transform>(c.player) : nullptr;
            c.i_viewer = viewer != nullptr;
            c.i_view = viewer ? viewer->position : math::Vec3{};
        }
    }
    // The net ids relevant to `c` this tick, ascending (the order `tracked` iterates in).
    void interest_query(const Client& c, std::vector<std::uint32_t>& out) {
        out.clear();
        const double reach = interest_reach;
        if (!c.i_viewer || !cellable(c.i_view.x - reach) || !cellable(c.i_view.x + reach) || !cellable(c.i_view.z - reach) ||
            !cellable(c.i_view.z + reach)) {
            for (const auto& [id, tr] : tracked)
                if (relevant(c, tr)) out.push_back(id);
            return;
        }
        out.insert(out.end(), interest_always.begin(), interest_always.end());
        if (auto it = interest_owned.find(c.id); it != interest_owned.end()) out.insert(out.end(), it->second.begin(), it->second.end());
        const auto test = [&](std::uint32_t id) {
            const Tracked& t = tracked.find(id)->second;
            ++interest_tests;
            if (t.owner != c.id && math::length(t.i_pos - c.i_view) <= t.i_radius) out.push_back(id);
        };
        for (const std::uint32_t id : interest_wide) test(id);
        if (interest_reach > 0) {
            const std::int64_t x0 = cell_of(c.i_view.x - reach), x1 = cell_of(c.i_view.x + reach);
            const std::int64_t z0 = cell_of(c.i_view.z - reach), z1 = cell_of(c.i_view.z + reach);
            for (std::int64_t x = x0; x <= x1; ++x)
                for (std::int64_t z = z0; z <= z1; ++z)
                    if (auto it = interest_cells.find(cell_key(x, z)); it != interest_cells.end())
                        for (const std::uint32_t id : it->second) test(id);
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
    // Sends `c` the state of `id` that changed while it was out of relevancy.
    void catch_up(Client& c, std::uint32_t id, Tracked& t) {
        const auto* st = scene->world().get<NetState>(t.e);
        if (auto it = c.stale_vars.find(id); it != c.stale_vars.end()) {
            json::Value diff = json::Value::object();
            for (const std::string& k : it->second) {
                const json::Value* v = st ? st->vars.find(k) : nullptr;
                diff.set(k, v ? *v : json::Value{});
            }
            c.stale_vars.erase(it);
            ByteWriter vw;
            write_vars(vw, id, diff);
            send(c, Channel::Reliable, vw);
            ++t.var_updates;
            t.var_bytes += vw.size();
            ++c.catchups;
        }
        if (c.stale_components.erase(id)) {
            ByteWriter cw;
            if (const std::size_t n = write_components(cw, id, t, true, true)) {
                send(c, Channel::Reliable, cw);
                t.component_updates += n;
                t.component_bytes += cw.size();
                ++c.catchups;
            }
        }
    }
    void broadcast(Channel ch, const ByteWriter& w) {
        for (const auto& [peer, c] : clients)
            if (c.welcomed) send(c, ch, w);
    }
    // Relevancy-scoped existence (ADR-0703). Whether `t`'s existence depends on the client.
    [[nodiscard]] bool scoped(const Tracked& t) const {
        return options.scoped_existence && (t.kind == kPlayer || t.kind == kSpawned);
    }
    // Whether client `c` has been told `t` exists (always, unless it is scoped).
    [[nodiscard]] bool knows(const Client& c, std::uint32_t id, const Tracked& t) const {
        return !scoped(t) || c.known.count(id) != 0;
    }
    // Whether scoped `t` should exist on `c` now, from live transforms: its owner always has it;
    // one without a radius or transform exists everywhere; otherwise while `c`'s player is within
    // the radius (stretched by the hysteresis while it is already known). A client without a
    // character sees no scoped entity with a radius.
    [[nodiscard]] bool should_know(const Client& c, const Tracked& t, bool known) const {
        if (t.owner == c.id) return true;
        const auto& w = scene->world();
        if (!w.alive(t.e)) return false;
        const auto* ni = w.get<NetworkIdentityComponent>(t.e);
        const Transform* xf = w.get<Transform>(t.e);
        if (!ni || !xf || !(ni->relevancy_radius > 0)) return true;
        const Transform* v = w.alive(c.player) ? w.get<Transform>(c.player) : nullptr;
        if (!v) return false;
        const float r = ni->relevancy_radius * (known ? 1.0f + std::max(0.0f, options.existence_hysteresis) : 1.0f);
        return math::length(xf->position - v->position) <= r;
    }
    // Spawn of `id` and its full state, to one client.
    void spawn_to(Client& c, std::uint32_t id, Tracked& t) {
        ByteWriter sw;
        write_spawn(sw, id, t);
        send(c, Channel::Reliable, sw);
        if (const auto* st = scene->world().get<NetState>(t.e); st && st->vars.size()) {
            ByteWriter vw;
            write_vars(vw, id, st->vars);
            send(c, Channel::Reliable, vw);
        }
        ByteWriter cw;
        if (write_components(cw, id, t, true)) send(c, Channel::Reliable, cw);
        c.stale_vars.erase(id);
        c.stale_components.erase(id);
        if (scoped(t)) c.known.insert(id);
    }
    // Announces a newly tracked entity: to everyone, or (scoped) to the clients it is relevant to.
    void announce(std::uint32_t id) {
        Tracked& t = tracked[id];
        ByteWriter sw;
        write_spawn(sw, id, t);
        for (auto& [peer, c] : clients) {
            if (!c.welcomed) continue;
            if (scoped(t)) {
                if (should_know(c, t, false)) spawn_to(c, id, t);
                continue;
            }
            send(c, Channel::Reliable, sw);
        }
    }
    // Spawns scoped characters on clients they became relevant to and culls those that left.
    void update_existence() {
        if (!options.scoped_existence) return;
        for (auto& [peer, c] : clients) {
            if (!c.welcomed) continue;
            for (auto& [id, t] : tracked) {
                if (!scoped(t) || !scene->world().alive(t.e)) continue;
                const bool known = c.known.count(id) != 0;
                const bool want = should_know(c, t, known);
                if (want && !known) {
                    spawn_to(c, id, t);
                    ++c.scoped_spawns;
                } else if (!want && known) {
                    ByteWriter w;
                    w.u8(kCull);
                    w.varuint(id);
                    w.u32(c.snapshot_seq);
                    send(c, Channel::Reliable, w);
                    c.known.erase(id);
                    c.sent.erase(id);
                    c.stale_vars.erase(id);
                    c.stale_components.erase(id);
                    t.relevant_to.erase(c.id);
                    // The id may come back: no snapshot up to now may serve as a delta baseline,
                    // since one the client decodes late could still carry it (ADR-0703).
                    c.views.clear();
                    ++c.scoped_despawns;
                }
            }
        }
    }
    void violation(Client& c, const char* what) {
        ++rejected;
        ++c.violations;
        GAMUT_LOG_WARN("net", "client {} ({}): {}", c.id, c.name, what);
        if (c.violations > options.max_violations) {
            GAMUT_LOG_WARN("net", "kicking client {} after {} violations", c.id, c.violations);
            ByteWriter w;
            w.u8(kServerGoodbye);
            w.str("too many invalid messages");
            send(c, Channel::Reliable, w);
            transport->disconnect(c.peer);
            drop_client(c.peer, true);
        }
    }

    static std::uint64_t new_token() {
        std::uint64_t t = 0;
        while (t == 0) {
            std::array<std::uint8_t, 8> b{};
            if (!random_bytes(b)) return 0; // no rejoin for this client
            for (const auto x : b) t = t << 8 | x;
        }
        return t;
    }

    void release_held(const Held& h) {
        GAMUT_LOG_INFO("net", "client {} '{}' did not come back", h.id, h.name);
        inbox.push_back({h.id, "client_left", json::Value(static_cast<double>(h.id))});
        for (auto& [nid, t] : tracked)
            if (t.owner == h.id && scene->world().alive(t.e)) scene->destroy(t.e);
    }
    // Peers that connected but never sent a hello in time are disconnected (ADR-1269).
    void expire_silent() {
        if (options.hello_timeout <= 0.0f) return;
        std::vector<PeerId> silent;
        for (const auto& [peer, c] : clients)
            if (!c.welcomed && now - c.connected_at > options.hello_timeout) silent.push_back(peer);
        for (const PeerId peer : silent) {
            GAMUT_LOG_WARN("net", "peer {} sent no hello within {:.0f} s; disconnecting", peer, options.hello_timeout);
            ++hello_timeouts;
            transport->disconnect(peer);
            drop_client(peer, false);
        }
    }
    void expire_held() {
        for (auto it = held.begin(); it != held.end();) {
            if (now < it->deadline) {
                ++it;
                continue;
            }
            release_held(*it);
            it = held.erase(it);
        }
    }

    void begin(Scene& s) {
        scene = &s;
        begun = true;
        templates = park_templates(s);
        // Everything networked that exists now came from the level file, which clients load
        // too; networked entities that appear later were spawned at run time (ADR-0709).
        level_entities.clear();
        s.world().each<NetworkIdentityComponent>([&](Entity e, NetworkIdentityComponent& ni) {
            if (!ni.player_template && !(options.streamed && options.streamed(s, e))) level_entities.insert(s.uuid(e));
        });
        lag_history.clear();
        auto& routing = s.world().set_resource<gameplay::InputRouting>();
        routing.route = [this](Entity e, const gameplay::InputSource* fallback) -> const gameplay::InputSource* {
            if (!scene || !scene->world().alive(e)) return fallback;
            const NetState* st = tracked_state(*scene, e);
            if (!st || st->owner == kServerId) return fallback;
            for (auto& [peer, c] : clients)
                if (c.id == st->owner) return &c.input;
            static const RemoteInput none;
            return &none;
        };
        if (options.host_player) spawn_host();
    }

    // Listen server: the host plays too. Its character is server-owned, so it reads the local
    // input (the routing fallback) and is simulated authoritatively with no prediction.
    void spawn_host() {
        const std::string name = clean_player_name(options.host_name);
        for (std::size_t i = 0; i < templates.size(); ++i) {
            const Template& tpl = templates[i];
            auto e = instantiate(*scene, tpl, name);
            if (!e) {
                GAMUT_LOG_ERROR("net", "cannot spawn the host's player: {}", e.error().message);
                continue;
            }
            if (auto* tr = scene->world().get<Transform>(*e)) tr->position = tpl.position;
            if (i == 0) host_player = *e;
            (void)track(*e, kPlayer, tpl.uuid, kServerId, name);
        }
    }
    [[nodiscard]] bool hosting() const { return options.host_player && scene && scene->world().alive(host_player); }

    void write_spawn(ByteWriter& w, std::uint32_t id, const Tracked& t) {
        w.u8(kSpawn);
        w.varuint(id);
        w.u8(t.kind);
        write_uuid(w, t.uuid);
        w.u16(t.owner);
        const auto* tr = scene->world().get<Transform>(t.e);
        w.vec3(tr ? tr->position : math::Vec3{});
        w.quat(tr ? tr->rotation : math::Quat{});
        w.str(t.name);
        if (t.kind == kSpawned) {
            // The subtree as it is now, so a late or re-entering client builds the current state.
            const auto bytes = encode_json(scene->save_subtree(t.e));
            if (bytes.size() > kMaxSpawnSubtreeBytes) {
                GAMUT_LOG_ERROR("net", "spawned entity '{}' (net id {}) is larger than {} bytes; clients cannot build it", t.name, id,
                                kMaxSpawnSubtreeBytes);
                w.str(std::string_view{});
            } else {
                w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
            }
        }
    }
    // Replicated component states of `t` (ADR-0258): all present ones when `full`, else only
    // those whose replication key changed since the last broadcast (updating the keys). Returns
    // the number written; nothing is written when it is 0.
    float component_accum{0};
    // full: every present component (join, catch-up). removals: with full, also null for the
    // allowed components the entity lacks, so a client that missed a removal drops its copy.
    std::size_t write_components(ByteWriter& w, std::uint32_t id, Tracked& t, bool full, bool removals = false) {
        const auto& reg = scene::SerializerRegistry::instance();
        std::vector<std::pair<const std::string*, json::Value>> out;
        for (const std::string& name : options.replicated_components) {
            const scene::ComponentSerializer* ser = reg.by_name(name);
            if (!ser) continue;
            const void* raw = scene->world().get_raw(t.e, ser->id);
            const auto sent = t.sent_components.find(name);
            if (!raw) {
                if (full && removals) {
                    out.emplace_back(&name, json::Value{});
                    continue;
                }
                if (full || sent == t.sent_components.end()) continue;
                t.sent_components.erase(sent);
                out.emplace_back(&name, json::Value{});
                continue;
            }
            json::Value state = ser->save(raw);
            if (full) {
                out.emplace_back(&name, std::move(state));
                continue;
            }
            json::Value key = gameplay::replication_key(name, state);
            if (sent != t.sent_components.end() && sent->second == key) continue;
            t.sent_components[name] = std::move(key);
            out.emplace_back(&name, std::move(state));
        }
        std::size_t n = 0;
        std::vector<std::pair<const std::string*, std::vector<std::uint8_t>>> encoded;
        for (auto& [name, state] : out) {
            auto bytes = encode_json(state);
            if (bytes.size() > kMaxComponentBytes) {
                GAMUT_LOG_WARN("net", "component {} of net id {} is larger than {} bytes; not replicated", *name, id, kMaxComponentBytes);
                continue;
            }
            encoded.emplace_back(name, std::move(bytes));
            ++n;
        }
        if (n == 0) return 0;
        w.u8(kComponents);
        w.varuint(id);
        w.varuint(n);
        for (const auto& [name, bytes] : encoded) {
            w.str(*name);
            w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
        return n;
    }

    void write_travel(ByteWriter& w) {
        w.u8(kTravel);
        w.u32(level_seq);
        w.str(level);
        const auto bytes = encode_json(level_params);
        w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }
    // Spawns client `c`'s characters from the level's player templates and announces them.
    void spawn_players(Client& c) {
        for (std::size_t i = 0; i < templates.size(); ++i) {
            const Template& tpl = templates[i];
            auto e = instantiate(*scene, tpl, c.name);
            if (!e) {
                GAMUT_LOG_ERROR("net", "cannot spawn player: {}", e.error().message);
                continue;
            }
            // Spread players on a ring around the template position.
            if (auto* tr = scene->world().get<Transform>(*e)) {
                const float a = static_cast<float>(c.id) * 2.39996f; // golden angle
                tr->position = tpl.position + math::Vec3{std::sin(a), 0, std::cos(a)} * options.spawn_spacing;
            }
            if (i == 0) c.player = *e;
            announce(track(*e, kPlayer, tpl.uuid, c.id, c.name));
        }
    }

    Status travel(Scene& s, std::string_view lvl, json::Value params) {
        if (lvl.empty() || lvl.size() > kMaxLevelBytes)
            return make_error(ErrorCode::InvalidArgument, "travel: the level path must be 1-" + std::to_string(kMaxLevelBytes) + " bytes");
        if (encode_json(params).size() > kMaxTravelParamsBytes)
            return make_error(ErrorCode::LimitExceeded, "travel: params larger than " + std::to_string(kMaxTravelParamsBytes) + " bytes");
        if (!begun || scene != &s) begin(s);
        auto& w = s.world();
        // Normally the level load removed every tracked entity. Ones that survived (the caller
        // kept them) are announced again as scene entities; old characters go.
        for (auto& [id, t] : tracked) {
            if (!w.alive(t.e)) continue;
            if (t.kind == kPlayer) s.destroy(t.e);
            else if (auto* st = w.get<NetState>(t.e)) st->net_id = 0;
        }
        tracked.clear();
        host_player = {};
        for (Held& h : held) h.player = {};
        for (auto& [peer, c] : clients) {
            c.player = {};
            c.sent.clear();
            c.known.clear(); // the travel message clears the client's networked entities
        }
        ++level_seq;
        level = std::string(lvl);
        level_params = std::move(params);
        ByteWriter tw;
        write_travel(tw);
        broadcast(Channel::Reliable, tw);
        begin(s); // the level's player templates and input routing; the host's new character
        std::vector<std::uint32_t> ids;
        for (const auto& [id, t] : tracked) ids.push_back(id);
        for (const std::uint32_t id : ids) announce(id);
        scan_new();
        for (auto& [peer, c] : clients)
            if (c.welcomed) spawn_players(c);
        ByteWriter rw;
        write_roster(rw);
        broadcast(Channel::Reliable, rw);
        inbox.push_back({kServerId, "level_changed", json::Value(level)});
        GAMUT_LOG_INFO("net", "travelled to {} ({} clients)", level, clients.size());
        return {};
    }

    void write_vars(ByteWriter& w, std::uint32_t id, const json::Value& vars) {
        w.u8(kVars);
        w.varuint(id);
        const auto bytes = encode_json(vars);
        w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }
    void write_roster(ByteWriter& w) {
        w.u8(kRoster);
        std::uint32_t n = hosting() ? 1 : 0;
        for (const auto& [p, c] : clients) n += c.welcomed;
        w.varuint(n);
        if (hosting()) {
            w.u16(kServerId);
            w.str(clean_player_name(options.host_name));
            const auto* st = scene->world().get<NetState>(host_player);
            w.varuint(st ? st->net_id : 0);
        }
        for (const auto& [p, c] : clients) {
            if (!c.welcomed) continue;
            w.u16(c.id);
            w.str(c.name);
            const auto* st = scene->world().alive(c.player) ? scene->world().get<NetState>(c.player) : nullptr;
            w.varuint(st ? st->net_id : 0);
        }
    }

    std::uint32_t track(Entity e, std::uint8_t kind, Uuid uuid, std::uint16_t owner, std::string name) {
        const std::uint32_t id = next_net_id++;
        NetState& st = state_of(*scene, e);
        st.net_id = id;
        st.owner = owner;
        tracked[id] = Tracked{e, kind, uuid, owner, std::move(name), json::Value::object()};
        return id;
    }

    // Tracks scene entities with a NetworkIdentity that have no net id yet and announces them.
    void scan_new() {
        auto& w = scene->world();
        std::vector<Entity> fresh;
        w.each<NetworkIdentityComponent>([&](Entity e, NetworkIdentityComponent& id) {
            if (id.player_template) return;
            const auto* st = w.get<NetState>(e);
            if (!st || st->net_id == 0) fresh.push_back(e);
        });
        // Parents before children: a spawned child is usually built with its parent's subtree.
        std::vector<std::pair<std::size_t, Entity>> ordered;
        ordered.reserve(fresh.size());
        for (const Entity e : fresh) {
            std::size_t depth = 0;
            for (Entity p = scene->parent(e); !p.is_null(); p = scene->parent(p)) ++depth;
            ordered.emplace_back(depth, e);
        }
        std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [depth, e] : ordered) {
            const auto* nm = w.get<scene::Name>(e);
            const Uuid uuid = scene->uuid(e);
            std::uint8_t kind = level_entities.count(uuid) ? kSceneEntity : kSpawned;
            // Parts of a player character are built with the character on clients.
            if (kind == kSpawned)
                for (Entity p = scene->parent(e); !p.is_null(); p = scene->parent(p))
                    if (const auto* st = w.get<NetState>(p); st && st->net_id)
                        if (const auto it = tracked.find(st->net_id); it != tracked.end() && it->second.kind == kPlayer) {
                            kind = kSceneEntity;
                            break;
                        }
            announce(track(e, kind, uuid, kServerId, nm ? nm->value : std::string()));
        }
    }

    void handle_hello(Client& c, ByteReader& r) {
        const std::uint32_t magic = r.u32();
        const std::uint32_t version = r.u32();
        const std::string game = r.str(kMaxGameId);
        const std::string name = r.str(kMaxPlayerName * 4);
        const std::uint64_t token = r.u64();
        auto reject = [&](const std::string& why) {
            ByteWriter w;
            w.u8(kReject);
            w.str(why);
            send(c, Channel::Reliable, w);
            GAMUT_LOG_INFO("net", "rejected connection: {}", why);
            ++rejected;
            const PeerId peer = c.peer;
            transport->disconnect(peer);
            clients.erase(peer); // `c` is gone: callers return right after
        };
        if (c.welcomed) return violation(c, "duplicate hello");
        if (!r.done() || magic != kMagic) return reject("not a Gamut client");
        if (version != kProtocolVersion)
            return reject("protocol version " + std::to_string(version) + " != server " + std::to_string(kProtocolVersion));
        if (game != options.game_id) return reject("different game or scene (server runs '" + options.game_id + "')");
        // A rejoin can arrive before the server noticed the old connection died: retire it first.
        if (token)
            for (auto& [p, other] : clients)
                if (other.peer != c.peer && other.welcomed && other.token == token) {
                    const PeerId old = other.peer;
                    transport->disconnect(old);
                    drop_client(old, false);
                    break;
                }
        const auto back = token ? std::find_if(held.begin(), held.end(), [&](const Held& h) { return h.token == token; }) : held.end();
        const bool rejoin = back != held.end();
        std::size_t active = held.size();
        for (const auto& [p, other] : clients) active += other.welcomed;
        if (!rejoin && active >= options.max_clients) return reject("server full");
        scan_new(); // so the new client receives every scene entity before the roster

        if (rejoin) {
            c.id = back->id;
            c.name = back->name;
            c.player = back->player;
            held.erase(back);
        } else {
            c.id = next_client_id++;
            if (next_client_id == kAllClients) next_client_id = 1;
            c.name = clean_player_name(name);
        }
        c.welcomed = true;
        c.bandwidth_tokens = bandwidth_rate() > 0 ? bandwidth_burst() : 0.0;
        c.tokens = options.message_rate;
        c.token = options.reconnect_grace > 0 ? new_token() : 0;
        ByteWriter w;
        w.u8(kWelcome);
        w.u16(c.id);
        w.u32(tick);
        w.u64(c.token);
        send(c, Channel::Reliable, w);
        if (level_seq) { // the session moved on from the starting scene: load its level first
            ByteWriter tw;
            write_travel(tw);
            send(c, Channel::Reliable, tw);
        }
        // Existing world state, then this client's player (announced to everyone).
        for (auto& [id, t] : tracked) {
            if (!scene->world().alive(t.e)) continue;
            if (scoped(t)) { // characters: only those relevant to it (ADR-0703)
                if (should_know(c, t, false)) spawn_to(c, id, t);
                continue;
            }
            const auto* ni = options.scoped_existence ? scene->world().get<NetworkIdentityComponent>(t.e) : nullptr;
            if (ni && ni->relevancy_radius > 0 && scene->world().get<Transform>(t.e)) {
                // A level entity with a radius: bound now, its state follows once relevant.
                ByteWriter sw;
                write_spawn(sw, id, t);
                send(c, Channel::Reliable, sw);
                if (const auto* st = scene->world().get<NetState>(t.e); st && st->vars.size()) {
                    auto& keys = c.stale_vars[id];
                    for (const auto& [k, v] : st->vars.as_object()) keys.insert(k);
                }
                if (!options.replicated_components.empty()) c.stale_components.insert(id);
                continue;
            }
            spawn_to(c, id, t);
        }
        if (rejoin && scene->world().alive(c.player)) {
            ByteWriter rw;
            write_roster(rw);
            broadcast(Channel::Reliable, rw);
            inbox.push_back({c.id, "client_rejoined", json::Value(static_cast<double>(c.id))});
            GAMUT_LOG_INFO("net", "client {} '{}' reconnected", c.id, c.name);
            return;
        }
        spawn_players(c); // new, or back after a level travel took its old character
        if (rejoin) {
            ByteWriter rw;
            write_roster(rw);
            broadcast(Channel::Reliable, rw);
            inbox.push_back({c.id, "client_rejoined", json::Value(static_cast<double>(c.id))});
            GAMUT_LOG_INFO("net", "client {} '{}' reconnected into {}", c.id, c.name, level);
            return;
        }
        ByteWriter rw;
        write_roster(rw);
        broadcast(Channel::Reliable, rw);
        inbox.push_back({c.id, "client_joined", json::Value(static_cast<double>(c.id))});
        GAMUT_LOG_INFO("net", "client {} '{}' joined ({} connected)", c.id, c.name, active + 1);
    }

    void handle_input(Client& c, ByteReader& r) {
        const std::uint32_t newest = r.u32();
        const std::uint8_t count = r.u8();
        if (count == 0 || count > kMaxInputFrames) return violation(c, "bad input frame count");
        std::array<InputFrame, kMaxInputFrames> frames{};
        for (std::uint8_t i = 0; i < count; ++i) {
            frames[i].seq = newest - i;
            frames[i].keys.lo = r.u64();
            frames[i].keys.hi = r.u64();
            frames[i].mouse = r.u8();
            // 1: gamepad, 2: mouse motion (protocol 8), 4: wheel, 8: pointer position (protocol 9),
            // 16: touches, 32: typed text (protocol 10), 64: composition (protocol 11), 128: the
            // view after the frame (protocol 12, ADR-2614)
            const std::uint8_t flags = r.u8();
            if (flags & 1) {
                frames[i].pad = true;
                frames[i].pad_buttons = static_cast<std::uint16_t>(r.u16() & ((1u << gameplay::kGamepadButtonCount) - 1));
                for (auto& a : frames[i].pad_axes) a = static_cast<std::int16_t>(r.u16());
            }
            if (flags & 2) {
                const float dx = r.f32(), dy = r.f32();
                if (!std::isfinite(dx) || !std::isfinite(dy)) return violation(c, "malformed input");
                frames[i].mouse_delta = clamp_mouse_delta({dx, dy});
            }
            if (flags & 4) {
                const float wheel = r.f32();
                if (!std::isfinite(wheel)) return violation(c, "malformed input");
                frames[i].wheel = clamp_wheel(wheel);
            }
            if (flags & 8) {
                const float px = r.f32(), py = r.f32();
                if (!std::isfinite(px) || !std::isfinite(py)) return violation(c, "malformed input");
                frames[i].pointer = clamp_pointer({px, py});
            }
            if (flags & 16) {
                const std::uint8_t n = r.u8();
                if (n == 0 || n > kMaxNetTouches) return violation(c, "malformed input");
                for (std::uint8_t t = 0; t < n; ++t) {
                    gameplay::Touch touch;
                    touch.id = r.u64();
                    const float tx = r.f32(), ty = r.f32(), pressure = r.f32();
                    if (!std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(pressure)) return violation(c, "malformed input");
                    touch.position = {tx, ty};
                    touch.pressure = pressure;
                    frames[i].touches[t] = clamp_touch(touch);
                }
                frames[i].touch_count = n;
            }
            if (flags & 32) {
                std::string text = r.str(kMaxNetText);
                if (text.empty() || utf8_prefix(text, kMaxNetText) != text.size()) return violation(c, "malformed input");
                frames[i].text = std::move(text);
            }
            if (flags & 64) {
                std::string comp = r.str(kMaxNetComposition);
                const std::uint8_t cursor = r.u8();
                if (comp.empty() || utf8_prefix(comp, kMaxNetComposition) != comp.size() || cursor > comp.size() ||
                    utf8_prefix(comp, cursor) != cursor)
                    return violation(c, "malformed input");
                frames[i].composition = std::move(comp);
                frames[i].composition_cursor = cursor;
            }
            if (flags & 128) {
                const float yaw = r.f32(), pitch = r.f32();
                if (!std::isfinite(yaw) || !std::isfinite(pitch)) return violation(c, "malformed input");
                frames[i].rotated = true;
                frames[i].rotation = {std::fmod(yaw, 360.0f), std::clamp(pitch, -90.0f, 90.0f)};
            }
        }
        const double client_time = r.f64();
        const std::uint32_t snapshot_ack = r.u32();
        const double view_time = r.f64();
        if (!r.done() || !std::isfinite(view_time)) return violation(c, "malformed input");
        for (std::uint8_t i = 0; i < count; ++i) frames[i].view = view_time > 0 ? view_time - i * kTickSeconds : -1;
        if (snapshot_ack > c.snapshot_seq) return violation(c, "acknowledged an unsent snapshot");
        c.snapshot_ack = std::max(c.snapshot_ack, snapshot_ack);
        constexpr std::uint64_t kValidHi = kKeyCount > 64 ? (1ull << (kKeyCount - 64)) - 1 : 0;
        if (newest <= c.last_received_seq) return; // stale or duplicated packet
        c.echo_time = client_time;
        c.echo_received = now;
        for (int i = count - 1; i >= 0; --i) {
            InputFrame f = frames[static_cast<std::size_t>(i)];
            if (f.seq <= c.last_received_seq) continue;
            f.keys.hi &= kValidHi;
            c.inputs.push_back(f);
        }
        c.last_received_seq = newest;
        while (c.inputs.size() > 64) c.inputs.pop_front();
    }

    void handle_message(Client& c, ByteReader& r) {
        const std::string name = r.str(kMaxNameBytes);
        const std::string text = r.str(kMaxMessageBytes);
        if (!r.done() || !valid_name(name)) return violation(c, "malformed message");
        if (c.tokens < 1.0f) return violation(c, "message rate limit exceeded");
        c.tokens -= 1.0f;
        auto v = decode_json(text, kMaxMessageBytes);
        if (!v) return violation(c, "message payload is not valid JSON");
        inbox.push_back({c.id, name, std::move(v).value()});
    }

    // `on_purpose`: the client said goodbye or was kicked, so its character goes at once;
    // otherwise (lost connection) it is held for a reconnect when the client has a token.
    void drop_client(PeerId peer, bool on_purpose) {
        const auto it = clients.find(peer);
        if (it == clients.end()) return;
        Client& c = it->second;
        if (c.welcomed && !on_purpose && c.token && options.reconnect_grace > 0) {
            GAMUT_LOG_INFO("net", "client {} '{}' lost its connection; holding its character for {} s", c.id, c.name,
                            options.reconnect_grace);
            held.push_back({c.id, c.name, c.token, c.player, now + options.reconnect_grace});
            inbox.push_back({c.id, "client_dropped", json::Value(static_cast<double>(c.id))});
        } else if (c.welcomed) {
            GAMUT_LOG_INFO("net", "client {} '{}' left", c.id, c.name);
            inbox.push_back({c.id, "client_left", json::Value(static_cast<double>(c.id))});
            // Its player entities go away (despawns are broadcast in replicate()).
            for (auto& [id, t] : tracked)
                if (t.owner == c.id && scene->world().alive(t.e)) scene->destroy(t.e);
        }
        const bool was_welcomed = c.welcomed;
        clients.erase(it);
        if (was_welcomed) {
            ByteWriter rw;
            write_roster(rw);
            broadcast(Channel::Reliable, rw);
        }
    }

    void handle_event(TransportEvent& ev) {
        switch (ev.type) {
        case TransportEvent::Type::Connected: {
            Client& c = clients[ev.peer];
            c.peer = ev.peer;
            c.connected_at = now;
            break;
        }
        case TransportEvent::Type::Disconnected: drop_client(ev.peer, false); break;
        case TransportEvent::Type::Received: {
            in_meter.add(ev.data.size());
            auto it = clients.find(ev.peer);
            if (it == clients.end()) break;
            Client& c = it->second;
            ByteReader r(ev.data);
            const std::uint8_t type = r.u8();
            if (type == kHello) handle_hello(c, r);
            else if (!c.welcomed) violation(c, "message before hello");
            else if (type == kInput && ev.channel == Channel::Unreliable) handle_input(c, r);
            else if (type == kClientMessage && ev.channel == Channel::Reliable) handle_message(c, r);
            else if (type == kClientGoodbye) {
                transport->disconnect(c.peer);
                drop_client(c.peer, true);
            } else violation(c, "unexpected message type");
            break;
        }
        }
    }

    // One server tick of client input. An empty queue repeats the last input; the frames that
    // arrive later then stay queued one tick longer, so the queue grows to absorb the link's
    // jitter (measured in ADR-0271: paying held ticks back drains it and costs more corrections).
    // Beyond input_buffer, frames are merged: the newest state plus every press of a skipped frame.
    void consume_input(Client& c) {
        if (c.inputs.empty()) {
            ++c.holds;
            c.input.hold();
            c.fresh_input = false;
            return;
        }
        InputFrame f = c.inputs.front();
        c.inputs.pop_front();
        KeyBits prev = c.input.keys();
        std::uint8_t prev_mouse = c.input.mouse_bits();
        std::uint16_t prev_buttons = c.input.button_bits();
        while (c.inputs.size() > options.input_buffer) {
            const InputFrame next = c.inputs.front();
            c.inputs.pop_front();
            ++c.merges;
            KeyBits pressed;
            pressed.lo = f.keys.lo & ~prev.lo;
            pressed.hi = f.keys.hi & ~prev.hi;
            const auto mouse_pressed = static_cast<std::uint8_t>(f.mouse & ~prev_mouse);
            const auto buttons_pressed = static_cast<std::uint16_t>(f.pad_buttons & ~prev_buttons);
            prev = f.keys;
            prev_mouse = f.mouse;
            prev_buttons = f.pad_buttons;
            InputFrame m = next;
            m.keys = next.keys | pressed;
            m.mouse = static_cast<std::uint8_t>(next.mouse | mouse_pressed);
            m.pad_buttons = static_cast<std::uint16_t>(next.pad_buttons | buttons_pressed);
            m.pad = next.pad || f.pad;
            m.mouse_delta = clamp_mouse_delta(f.mouse_delta + next.mouse_delta); // no rotation is lost
            m.wheel = clamp_wheel(f.wheel + next.wheel);                        // nor any scrolling
            m.text = clamp_text(f.text + next.text, kMaxQueuedText);            // nor typing
            if (!m.rotated) {
                m.rotated = f.rotated;
                m.rotation = f.rotation;
            }
            f = m;
        }
        c.input.apply(f);
        c.last_processed_seq = f.seq;
        c.fresh_input = true;
        if (f.view > 0) {
            c.view_time = f.view;
            c.view_lag_ms = static_cast<float>((static_cast<double>(tick) * kTickSeconds - f.view) * 1000.0);
        }
    }

    // ---- lag compensation (ADR-0271) ----
    // Local transforms of every replicated entity at each tick, as sent in that tick's snapshots,
    // kept for max_rewind (+ two ticks for interpolation). Sorted by entity for lookups.
    struct Pose {
        std::uint64_t key{0};
        Transform local;
    };
    struct LagFrame {
        double t{0};
        std::vector<Pose> poses;
    };
    std::deque<LagFrame> lag_history;
    std::uint64_t rewinds{0}, rewinds_clamped{0};

    void record_poses(Scene& s) {
        if (options.max_rewind <= 0) {
            lag_history.clear();
            return;
        }
        const double t = static_cast<double>(tick) * kTickSeconds;
        if (!lag_history.empty() && lag_history.back().t >= t) return;
        LagFrame f;
        // Reuse the oldest frame's storage once it falls out of the window.
        while (lag_history.size() > 1 && lag_history[1].t <= t - options.max_rewind - kTickSeconds) {
            f = std::move(lag_history.front());
            lag_history.pop_front();
        }
        f.t = t;
        f.poses.clear();
        for (const auto& [id, tr] : tracked)
            if (const auto* x = s.world().get<Transform>(tr.e)) f.poses.push_back({tr.e.bits(), *x});
        std::sort(f.poses.begin(), f.poses.end(), [](const Pose& a, const Pose& b) { return a.key < b.key; });
        lag_history.push_back(std::move(f));
    }

    static const Transform* pose_in(const LagFrame& f, Entity e) {
        const auto it = std::lower_bound(f.poses.begin(), f.poses.end(), e.bits(), [](const Pose& p, std::uint64_t k) { return p.key < k; });
        return it != f.poses.end() && it->key == e.bits() ? &it->local : nullptr;
    }

    std::optional<Transform> pose_at(Entity e, double t) const {
        if (lag_history.empty()) return std::nullopt;
        const auto after = std::lower_bound(lag_history.begin(), lag_history.end(), t, [](const LagFrame& f, double k) { return f.t < k; });
        if (after == lag_history.end()) return std::nullopt;
        const Transform* b = pose_in(*after, e);
        if (after == lag_history.begin()) return b ? std::optional<Transform>(*b) : std::nullopt;
        const LagFrame& fa = *(after - 1);
        const Transform* a = pose_in(fa, e);
        if (!a || !b) return a ? std::optional<Transform>(*a) : (b ? std::optional<Transform>(*b) : std::nullopt);
        const float u = static_cast<float>((t - fa.t) / std::max(1e-9, after->t - fa.t));
        Transform x;
        x.position = math::lerp(a->position, b->position, u);
        x.rotation = math::slerp(a->rotation, b->rotation, u);
        x.scale = math::lerp(a->scale, b->scale, u);
        return x;
    }

    std::optional<math::Mat4> rewind_delta(Entity root, double t) const {
        if (t < 0 || !scene || lag_history.empty() || t >= lag_history.back().t - 1e-9) return std::nullopt;
        if (!scene->world().alive(root)) return std::nullopt;
        const auto then = pose_at(root, t);
        if (!then) return std::nullopt;
        const Entity parent = scene->parent(root);
        const math::Mat4 parent_world = parent.is_null() ? math::Mat4::identity() : scene->world_matrix(parent);
        return parent_world * then->matrix() * math::inverse(scene->world_matrix(root));
    }

    LagView lag_view(Entity shooter) {
        if (options.max_rewind <= 0 || !scene || lag_history.empty() || !scene->world().alive(shooter)) return {};
        const std::uint16_t owner = owner_of(*scene, shooter);
        if (owner == kServerId) return {}; // the server's own (or the host's) shots see the present
        Client* c = nullptr;
        for (auto& [peer, cl] : clients)
            if (cl.welcomed && cl.id == owner) c = &cl;
        if (!c || c->view_time <= 0) return {};
        const double newest = lag_history.back().t;
        double back = newest - c->view_time;
        LagView v;
        // A view ahead of the server (beyond a tick of clock noise) or older than the window is a
        // claim the server does not honour: it is clamped and counted.
        v.clamped = back < -kTickSeconds || back > options.max_rewind + 1e-6;
        back = std::clamp(back, 0.0, static_cast<double>(options.max_rewind));
        v.time = newest - back;
        v.rewind_ms = static_cast<float>(back * 1000.0);
        ++c->rewinds;
        ++rewinds;
        if (v.clamped) {
            ++c->rewinds_clamped;
            ++rewinds_clamped;
        }
        return v;
    }

    void receive(Scene& s, double t) {
        GAMUT_PROFILE_SCOPE("net.server.receive");
        now = t;
        if (!begun || scene != &s) begin(s);
        events = std::move(pending);
        pending.clear();
        transport->poll(now, events);
        for (auto& ev : events) handle_event(ev);
        expire_held();
        expire_silent();
        // Message tokens refill by the time since the last tick, not per tick, so the allowed rate
        // holds whatever the server's frame rate (ADR-1273); a stall refills at most one burst.
        const float elapsed = last_refill < 0 ? 0.0f : static_cast<float>(std::clamp(now - last_refill, 0.0, 1.0));
        last_refill = now;
        // One input frame per client per tick; catch up (merging) when the buffer grows.
        for (auto& [peer, c] : clients) {
            if (!c.welcomed) continue;
            c.tokens = std::min(options.message_rate, c.tokens + options.message_rate * elapsed);
            consume_input(c);
        }
        ++tick;
        in_meter.tick(now);
    }

    void replicate(Scene& s, double t, float dt) {
        GAMUT_PROFILE_SCOPE("net.server.replicate");
        now = t;
        if (!begun || scene != &s) begin(s);
        auto& w = s.world();
        // Despawns.
        for (auto it = tracked.begin(); it != tracked.end();) {
            if (w.alive(it->second.e) && w.get<NetState>(it->second.e)) {
                ++it;
                continue;
            }
            ByteWriter dw;
            dw.u8(kDespawn);
            dw.varuint(it->first);
            const bool was_scoped = scoped(it->second);
            for (auto& [peer, c] : clients) {
                // Scoped characters despawn only where they were spawned (ADR-0703).
                if (c.welcomed && (!was_scoped || c.known.erase(it->first))) send(c, Channel::Reliable, dw);
                c.sent.erase(it->first);
                c.stale_vars.erase(it->first);
                c.stale_components.erase(it->first);
            }
            it = tracked.erase(it);
        }
        scan_new();
        refresh_interest();
        update_existence();
        // Variable changes (reliable, only changed keys; null = removed).
        for (auto& [id, tr] : tracked) {
            const auto* st = w.get<NetState>(tr.e);
            if (!st || st->vars == tr.sent_vars) continue;
            json::Value diff = json::Value::object();
            for (const auto& [k, v] : st->vars.as_object()) {
                const json::Value* old = tr.sent_vars.find(k);
                if (!old || !(*old == v)) diff.set(k, v);
            }
            for (const auto& [k, v] : tr.sent_vars.as_object())
                if (!st->vars.find(k)) diff.set(k, json::Value{});
            tr.sent_vars = st->vars;
            ByteWriter vw;
            write_vars(vw, id, diff);
            std::uint64_t receivers = 0;
            for (auto& [peer, c] : clients) {
                if (!c.welcomed || !knows(c, id, tr)) continue; // spawned later with its full state
                if (!relevant(c, tr)) { // remembered and sent when it becomes relevant (ADR-0506)
                    auto& keys = c.stale_vars[id];
                    for (const auto& [k, v] : diff.as_object()) keys.insert(k);
                    continue;
                }
                send(c, Channel::Reliable, vw);
                ++receivers;
            }
            tr.var_updates += receivers;
            tr.var_bytes += receivers * vw.size();
        }
        // Replicated components (ADR-0258): reliable, whole state of each changed component.
        component_accum += dt;
        const float component_interval = 1.0f / std::max(0.1f, options.component_rate);
        if (!options.replicated_components.empty() && component_accum + 1e-5f >= component_interval) {
            component_accum = std::fmod(component_accum, component_interval);
            for (auto& [id, tr] : tracked) {
                if (!w.alive(tr.e)) continue;
                ByteWriter cw;
                const std::size_t n = write_components(cw, id, tr, false);
                if (!n) continue;
                std::uint64_t receivers = 0;
                for (auto& [peer, c] : clients) {
                    if (!c.welcomed || !knows(c, id, tr)) continue;
                    if (!relevant(c, tr)) {
                        c.stale_components.insert(id);
                        continue;
                    }
                    send(c, Channel::Reliable, cw);
                    ++receivers;
                }
                tr.component_updates += receivers * n;
                tr.component_bytes += receivers * cw.size();
            }
        }
        // State that changed while out of relevancy, for entities that are relevant again.
        for (auto& [peer, c] : clients) {
            if (!c.welcomed || (c.stale_vars.empty() && c.stale_components.empty())) continue;
            std::vector<std::uint32_t> ids;
            if (c.stale_vars.size() + c.stale_components.size() > 256) {
                // Many entities wait (a scoped join, ADR-0703): visit only those relevant now.
                interest_query(c, ids);
                ids.erase(std::remove_if(ids.begin(), ids.end(), [&](std::uint32_t id) {
                    return !c.stale_vars.count(id) && !c.stale_components.count(id);
                }), ids.end());
            } else {
                for (const auto& [id, keys] : c.stale_vars) ids.push_back(id);
                ids.insert(ids.end(), c.stale_components.begin(), c.stale_components.end());
                std::sort(ids.begin(), ids.end());
                ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            }
            for (const std::uint32_t id : ids) {
                auto it = tracked.find(id);
                if (it == tracked.end()) {
                    c.stale_vars.erase(id);
                    c.stale_components.erase(id);
                } else if (w.alive(it->second.e) && relevant(c, it->second)) {
                    catch_up(c, id, it->second);
                }
            }
        }
        // Snapshots per client within the byte budget, highest accumulated priority first.
        const float interval = 1.0f / std::max(1.0f, options.snapshot_rate);
        const double rate = bandwidth_rate();
        constexpr std::size_t kSnapshotHeader = 1 + 4 + 4 + 8 + 8 + 4 + 4 + 2;
        constexpr std::size_t kEntryMax = 6 + 3 * 10 + 4 * 3;
        for (auto& [peer, c] : clients) {
            if (!c.welcomed) continue;
            if (rate > 0) c.bandwidth_tokens = std::min(bandwidth_burst(), c.bandwidth_tokens + rate * static_cast<double>(dt));
            c.snapshot_accum += dt;
            if (c.snapshot_accum + 1e-5f < interval) continue;
            c.snapshot_accum = std::fmod(c.snapshot_accum, interval);
            // Bytes this snapshot may use: the packet budget, and with a bandwidth cap what the
            // client's allowance has left after reliable traffic (ADR-0506).
            std::size_t budget = options.snapshot_budget;
            if (rate > 0) {
                const double left = c.bandwidth_tokens;
                if (left < static_cast<double>(kSnapshotHeader + kEntryMax)) {
                    ++c.throttled;
                    continue;
                }
                budget = std::min(budget, static_cast<std::size_t>(left));
            }
            const Transform* viewer = w.alive(c.player) ? w.get<Transform>(c.player) : nullptr;
            // Baseline: the newest snapshot the client acknowledged that we still remember.
            const View* baseline = nullptr;
            if (options.delta_snapshots && c.snapshot_ack)
                for (const auto& [seq, v] : c.views)
                    if (seq == c.snapshot_ack) baseline = &v;
            const std::uint32_t baseline_seq = baseline ? c.snapshot_ack : 0;
            static const View kEmpty;
            const View& base = baseline ? *baseline : kEmpty;
            struct Candidate {
                std::uint32_t id;
                QState q;
                float priority;
            };
            std::vector<Candidate> cands;
            std::uint32_t relevant_count = 0;
            std::vector<std::uint32_t> now_relevant;
            interest_query(c, ids_scratch);
            for (const std::uint32_t id : ids_scratch) {
                auto& tr = tracked.find(id)->second;
                if (!tr.i_xf || !tr.i_replicate || !knows(c, id, tr)) continue;
                const auto* xf = w.get<Transform>(tr.e);
                if (!xf) continue;
                tr.relevant_to.insert(c.id);
                now_relevant.push_back(id);
                ++relevant_count;
                auto& sent = c.sent[id];
                const QState q = quantize(xf->position, xf->rotation);
                if (options.delta_snapshots) {
                    // Anything the client has not confirmed yet is (re)sent until it is acknowledged.
                    const QState* known = find_state(base, id);
                    if (known && *known == q) continue;
                } else {
                    if (sent.q == q && now - sent.at < kResendInterval) continue; // unchanged, resent each second
                }
                float share = tr.i_priority * (tr.owner == c.id ? 4.0f : 1.0f);
                if (options.priority_distance > 0 && viewer && tr.owner != c.id)
                    share *= options.priority_distance / (options.priority_distance + math::length(xf->position - viewer->position));
                sent.priority += share;
                cands.push_back({id, q, sent.priority});
            }
            // Entities that left this client's interest since its last snapshot.
            {
                std::size_t j = 0;
                for (const std::uint32_t id : c.i_relevant) {
                    while (j < now_relevant.size() && now_relevant[j] < id) ++j;
                    if (j < now_relevant.size() && now_relevant[j] == id) continue;
                    if (auto it = tracked.find(id); it != tracked.end()) it->second.relevant_to.erase(c.id);
                }
                c.i_relevant = std::move(now_relevant);
            }
            std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
                return a.priority != b.priority ? a.priority > b.priority : a.id < b.id;
            });
            ByteWriter sw;
            sw.u8(kSnapshot);
            sw.u32(tick);
            sw.u32(c.last_processed_seq);
            sw.f64(c.echo_time);
            sw.f64(now - c.echo_received);
            const std::uint32_t seq = ++c.snapshot_seq;
            sw.u32(seq);
            sw.u32(baseline_seq);
            View view;
            if (options.delta_snapshots) {
                view.reserve(base.size() + cands.size());
                for (const auto& e : base)
                    if (tracked.count(e.first)) view.push_back(e); // despawned entities drop out
            }
            const std::size_t count_at = sw.size();
            sw.u16(0);
            std::uint16_t n = 0;
            std::uint32_t deferred = 0;
            for (const auto& cd : cands) {
                auto& tr = tracked[cd.id];
                if (sw.size() + kEntryMax > budget || n == 0xFFFF) {
                    ++deferred;
                    ++tr.deferred;
                    continue;
                }
                static const QState kZero{};
                const QState* known = find_state(base, cd.id);
                const std::size_t entry_at = sw.size();
                write_entry(sw, cd.id, cd.q, known ? *known : kZero);
                ++tr.updates;
                tr.bytes += sw.size() - entry_at;
                tr.last_update = now;
                if (options.delta_snapshots) put_state(view, cd.id, cd.q);
                auto& sent = c.sent[cd.id];
                sent.q = cd.q;
                sent.at = now;
                sent.priority = 0;
                ++n;
            }
            sw.patch_u16(count_at, n);
            // The client's own character's movement velocity for the acknowledged input (protocol
            // 13, ADR-2615), only when this frame ran that input: after a hold it would belong to
            // a later frame than the one acknowledged.
            const std::optional<math::Vec3> own_velocity =
                c.fresh_input && w.alive(c.player) ? gameplay::movement_velocity(s, c.player) : std::nullopt;
            sw.u8(own_velocity ? 1 : 0);
            if (own_velocity) {
                sw.f32(own_velocity->x);
                sw.f32(own_velocity->y);
                sw.f32(own_velocity->z);
            }
            send(c, Channel::Unreliable, sw);
            if (options.delta_snapshots) {
                c.views.emplace_back(seq, std::move(view));
                while (c.views.size() > kServerViews) c.views.pop_front();
            }
            ++snapshots_sent;
            delta_snapshots += baseline_seq != 0;
            last_snapshot_bytes = static_cast<std::uint32_t>(sw.size());
            last_deferred = deferred;
            c.relevant_count = relevant_count;
            c.deferred_count = deferred;
        }
        for (auto& [peer, c] : clients) c.meter.tick(now);
        record_poses(s);
        out_meter.tick(now);
        // Flush what this tick produced now; anything that arrives meanwhile is handled next tick.
        transport->poll(now, pending);
    }
    std::vector<TransportEvent> pending;
};

NetServer::NetServer(std::unique_ptr<Transport> transport, ServerOptions options) : impl_(std::make_unique<Impl>()) {
    register_components();
    impl_->transport = std::move(transport);
    impl_->options = std::move(options);
    impl_->owner_ctx = this;
}

NetServer::~NetServer() {
    if (impl_->scene) {
        if (context_of(*impl_->scene) == this) bind(*impl_->scene, nullptr);
        if (auto* r = impl_->scene->world().resource<gameplay::InputRouting>()) r->route = nullptr;
    }
}

void NetServer::install(gameplay::Simulation& sim) {
    NetServer* self = this;
    sim.add_system("net.receive", gameplay::Phase::PreUpdate, [self](Scene& s, const gameplay::FrameTime& t) {
        if (context_of(s) != self) bind(s, self);
        self->receive(s, t.time);
    });
    sim.add_system("net.send", gameplay::Phase::PostUpdate,
                   [self](Scene& s, const gameplay::FrameTime& t) { self->replicate(s, t.time, t.dt); });
}

void NetServer::receive(Scene& scene, double now) {
    if (context_of(scene) != this) bind(scene, this);
    impl_->receive(scene, now);
}

void NetServer::replicate(Scene& scene, double now, float dt) { impl_->replicate(scene, now, dt); }

LagView NetServer::lag_view(Entity shooter) { return impl_->lag_view(shooter); }
std::optional<math::Mat4> NetServer::rewind_delta(Entity root, double time) const { return impl_->rewind_delta(root, time); }

void NetServer::shutdown(double now) {
    Impl& m = *impl_;
    ByteWriter w;
    w.u8(kServerGoodbye);
    w.str("server shutting down");
    for (auto& [peer, c] : m.clients) {
        m.send(c, Channel::Reliable, w);
        m.transport->disconnect(peer);
    }
    m.clients.clear();
    m.events.clear();
    m.transport->poll(now, m.events);
}

Status NetServer::send(std::string_view name, const json::Value& value, std::uint16_t to) {
    if (!valid_name(name)) return make_error(ErrorCode::InvalidArgument, "net.send: name must be 1-64 printable characters");
    const auto bytes = encode_json(value);
    if (bytes.size() > kMaxMessageBytes) return make_error(ErrorCode::LimitExceeded, "net.send: payload larger than 1024 bytes");
    ByteWriter w;
    w.u8(kServerMessage);
    w.u16(kServerId);
    w.str(name);
    w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    for (auto& [peer, c] : impl_->clients)
        if (c.welcomed && (to == kAllClients || c.id == to)) impl_->send(c, Channel::Reliable, w);
    return {};
}

std::vector<NetMessage> NetServer::take_messages() { return std::exchange(impl_->inbox, {}); }

Entity NetServer::local_player() const noexcept { return impl_->hosting() ? impl_->host_player : Entity{}; }

Status NetServer::travel(scene::Scene& scene, std::string_view level, json::Value params) {
    return impl_->travel(scene, level, std::move(params));
}
const std::string& NetServer::level() const noexcept { return impl_->level; }
std::uint32_t NetServer::level_changes() const noexcept { return impl_->level_seq; }

std::vector<ClientInfo> NetServer::clients() const {
    std::vector<ClientInfo> out;
    if (impl_->hosting()) out.push_back({kServerId, clean_player_name(impl_->options.host_name), impl_->host_player, 0.0f});
    for (const auto& [peer, c] : impl_->clients) {
        if (!c.welcomed) continue;
        out.push_back({c.id, c.name, c.player, impl_->transport->stats(peer).rtt_ms});
    }
    return out;
}

NetDiagnostics NetServer::diagnostics() const {
    const Impl& m = *impl_;
    NetDiagnostics d;
    d.role = Role::Server;
    d.connected = true;
    d.tick = m.tick;
    for (const auto& [p, c] : m.clients) {
        d.clients += c.welcomed;
        d.pending_peers += !c.welcomed;
    }
    d.hello_timeouts = m.hello_timeouts;
    d.entities = static_cast<std::uint32_t>(m.tracked.size());
    d.send_kbps = m.out_meter.kbps;
    d.receive_kbps = m.in_meter.kbps;
    d.bytes_sent = m.out_meter.total;
    d.bytes_received = m.in_meter.total;
    d.snapshots_sent = m.snapshots_sent;
    d.delta_snapshots = m.delta_snapshots;
    d.snapshot_bytes = m.last_snapshot_bytes;
    d.entities_deferred = m.last_deferred;
    d.rejected_messages = m.rejected;
    d.rewinds = m.rewinds;
    d.rewinds_clamped = m.rewinds_clamped;
    d.held_players = static_cast<std::uint32_t>(m.held.size());
    d.interest_cell = m.interest_cell;
    d.interest_tests = m.interest_tests;
    d.encrypted = m.transport->encrypted();
    d.status = "serving " + std::to_string(d.clients) + " client(s) over " + std::string(m.transport->name());
    return d;
}

namespace {
std::string entity_name(Scene* scene, Entity e) {
    if (!scene || !scene->world().alive(e)) return {};
    const auto* n = scene->world().get<scene::Name>(e);
    return n ? n->value : std::string();
}
std::uint32_t var_count(Scene* scene, Entity e) {
    if (!scene || !scene->world().alive(e)) return 0;
    const auto* st = scene->world().get<NetState>(e);
    return st && st->vars.is_object() ? static_cast<std::uint32_t>(st->vars.size()) : 0u;
}
} // namespace

std::vector<ReplicationInfo> NetServer::replication() const {
    const Impl& m = *impl_;
    std::vector<ReplicationInfo> out;
    out.reserve(m.tracked.size());
    for (const auto& [id, t] : m.tracked) {
        ReplicationInfo r;
        r.net_id = id;
        r.entity = t.e;
        r.name = entity_name(m.scene, t.e);
        if (r.name.empty()) r.name = t.name;
        r.owner = t.owner;
        r.player = t.kind == kPlayer;
        r.local = r.player && t.owner == kServerId; // the listen-server host's character
        r.updates = t.updates;
        r.bytes = t.bytes;
        r.var_updates = t.var_updates;
        r.var_bytes = t.var_bytes;
        r.component_updates = t.component_updates;
        r.component_bytes = t.component_bytes;
        r.last_update = t.last_update;
        r.deferred = t.deferred;
        for (const std::uint16_t c : t.relevant_to)
            for (const auto& [peer, cl] : m.clients)
                if (cl.welcomed && cl.id == c) ++r.relevant_clients;
        r.vars = var_count(m.scene, t.e);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<ClientDiagnostics> NetServer::client_diagnostics() const {
    const Impl& m = *impl_;
    std::vector<ClientDiagnostics> out;
    for (const auto& [peer, c] : m.clients) {
        if (!c.welcomed) continue;
        const PeerStats ps = m.transport->stats(peer);
        ClientDiagnostics d;
        d.id = c.id;
        d.name = c.name;
        d.player = c.player;
        d.rtt_ms = ps.rtt_ms;
        d.bytes_sent = ps.bytes_sent;
        d.bytes_received = ps.bytes_received;
        d.packets_dropped = ps.packets_dropped;
        d.packets_rejected = ps.packets_rejected;
        d.snapshot_seq = c.snapshot_seq;
        d.snapshot_ack = c.snapshot_ack;
        d.input_queue = static_cast<std::uint32_t>(c.inputs.size());
        d.input_holds = c.holds;
        d.input_merges = c.merges;
        d.view_lag_ms = c.view_lag_ms;
        d.rewinds = c.rewinds;
        d.rewinds_clamped = c.rewinds_clamped;
        d.violations = c.violations;
        d.encrypted = ps.encrypted;
        d.send_kbps = c.meter.kbps;
        d.relevant_entities = c.relevant_count;
        d.entities_deferred = c.deferred_count;
        d.snapshots_throttled = c.throttled;
        d.scoped_spawns = c.scoped_spawns;
        d.scoped_despawns = c.scoped_despawns;
        if (m.options.scoped_existence)
            for (const auto& [id, t] : m.tracked)
                if (t.kind == kPlayer && t.owner != c.id && !c.known.count(id)) ++d.hidden_players;
        d.state_catchups = c.catchups;
        out.push_back(std::move(d));
    }
    for (const auto& h : m.held) {
        ClientDiagnostics d;
        d.id = h.id;
        d.name = h.name;
        d.player = h.player;
        d.held = true;
        out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(), [](const ClientDiagnostics& a, const ClientDiagnostics& b) { return a.id < b.id; });
    return out;
}

// =================================================================================================
// Client
// =================================================================================================

struct NetClient::Impl {
    std::unique_ptr<Transport> transport;
    ClientOptions options;
    Scene* scene{nullptr};
    bool begun{false};
    std::vector<Template> templates;
    enum class State { Idle, Connecting, Handshake, Connected, Reconnecting, Failed } state{State::Idle};
    std::uint64_t token{0};      // from the welcome; presented when rejoining
    bool rejoining{false};       // the current connection attempt is a rejoin
    bool resync{false};          // after a rejoin: entities not re-announced are stale
    double rejoin_deadline{0}, next_attempt{0};
    std::uint32_t reconnects{0};
    std::string status{"not connected"};
    std::string server_key; // verified public key of an encrypted server (hex)
    PeerId server{0};
    std::uint16_t id{0};
    double now{0}, last_heard{0};
    std::uint32_t seq{0};
    std::uint32_t server_tick{0};
    std::string queued_text; // typed but not sent yet (more than one frame holds)

    struct Sample {
        double t;
        math::Vec3 p;
        math::Quat q;
    };
    struct Remote {
        Entity e;
        std::uint16_t owner{kServerId};
        bool local{false};
        std::deque<Sample> samples;
        // Newest snapshot time that left this entity out (unchanged since its baseline, so it was
        // still at its last sample then); -1 = none since the last sample.
        double still_at{-1};
        bool confirmed{true}; // re-announced by the server since the last rejoin
        bool player{false};
        std::uint64_t updates{0}, bytes{0}, var_updates{0}, var_bytes{0}; // replication()
        std::uint64_t component_updates{0}, component_bytes{0};
        double last_update{-1};
    };
    std::map<std::uint32_t, Remote> entities;
    Entity local_player;

    struct History {
        std::uint32_t seq;
        InputFrame frame;
        math::Vec3 predicted;
        bool recorded{false};
        bool has_velocity{false};
        math::Vec3 velocity; // movement velocity the prediction used (ADR-2615)
    };
    std::deque<History> history;
    float last_velocity_error{0};
    std::uint64_t velocity_corrections{0};
    bool input_unsent{false}; // sampled in receive(), sent by replicate() after the frame ran
    math::Vec3 pending_correction;
    float last_error{0};
    std::uint64_t corrections{0};

    double render_time{0};  // server time remote entities were last shown at (sent with input)
    double clock_offset{0}; // estimated server time - local time
    bool clock_valid{false};
    float rtt_ms{0};
    std::uint32_t last_snapshot_tick{0};
    std::uint64_t snapshots_received{0}, delta_snapshots{0}, undecodable_snapshots{0};
    std::deque<std::pair<std::uint32_t, View>> views; // decoded snapshots usable as baselines
    std::uint32_t snapshot_ack{0};                     // newest decoded snapshot (sent with input)
    std::uint32_t last_snapshot_bytes{0};
    std::vector<ClientInfo> roster;
    // Characters culled by relevancy (ADR-0703): net id -> newest snapshot sent before the cull.
    // Snapshots up to it that arrive late must not bring the id back into a baseline.
    std::unordered_map<std::uint32_t, std::uint32_t> culled_at;
    std::uint32_t level_seq{0}, level_changes{0}; // level travel (ADR-0259)
    std::string level;
    bool synced{false};
    std::vector<NetMessage> inbox;
    std::vector<TransportEvent> events;
    Meter out_meter, in_meter;
    static constexpr float kTickDt = 1.0f / 60.0f;

    void send(Channel ch, const ByteWriter& w) {
        if (!server) return;
        transport->send(server, ch, w.data());
        out_meter.add(w.size());
    }
    void fail(std::string why) {
        if (state == State::Failed) return;
        state = State::Failed;
        status = std::move(why);
        GAMUT_LOG_WARN("net", "{}", status);
    }

    // An established connection was lost: try to rejoin (and keep the world as it is) while the
    // window lasts, then fail.
    void lost(std::string why) {
        if (state == State::Failed) return;
        const bool was_established = state == State::Connected || rejoining;
        if (!was_established || token == 0 || options.reconnect_window <= 0) return fail(std::move(why));
        if (!rejoining) {
            rejoin_deadline = now + options.reconnect_window;
            GAMUT_LOG_WARN("net", "{}; reconnecting", why);
        }
        rejoining = true;
        state = State::Reconnecting;
        status = "reconnecting (" + why + ")";
        next_attempt = std::max(next_attempt, now + 0.25);
    }
    void try_rejoin() {
        if (now > rejoin_deadline) return fail("could not reconnect within " + std::to_string(static_cast<int>(options.reconnect_window)) + " s");
        if (now < next_attempt) return;
        next_attempt = now + std::max(0.1, options.reconnect_interval);
        auto peer = transport->connect(options.host, options.port);
        if (!peer) return; // try again later
        server = *peer;
        state = State::Connecting;
        status = "reconnecting to " + options.host + ":" + std::to_string(options.port);
        last_heard = now;
    }
    // The server accepted the rejoin: baselines, prediction history and timing restart, and every
    // entity must be re-announced (ones that are not are pruned when the roster arrives).
    void restart_after_rejoin() {
        views.clear();
        snapshot_ack = 0;
        history.clear();
        pending_correction = {};
        clock_valid = false;
        for (auto& [nid, rm] : entities) {
            rm.confirmed = false;
            rm.samples.clear();
        }
        resync = true;
        ++reconnects;
    }

    void begin(Scene& s) {
        scene = &s;
        begun = true;
        templates = park_templates(s);
        auto& routing = s.world().set_resource<gameplay::InputRouting>();
        routing.route = [this](Entity e, const gameplay::InputSource* fallback) -> const gameplay::InputSource* {
            if (!scene || !scene->world().alive(e)) return fallback;
            const NetState* st = tracked_state(*scene, e);
            if (!st || st->local) return fallback;
            return nullptr; // remote players and server objects get no local input
        };
        if (state == State::Idle) {
            auto peer = transport->connect(options.host, options.port);
            if (!peer) return fail("cannot connect: " + peer.error().message);
            server = *peer;
            state = State::Connecting;
            status = "connecting to " + options.host + ":" + std::to_string(options.port);
            last_heard = now;
        }
    }

    const Template* find_template(Uuid u) const {
        for (const auto& t : templates)
            if (t.uuid == u) return &t;
        return nullptr;
    }

    void handle_spawn(ByteReader& r) {
        const auto net_id = static_cast<std::uint32_t>(r.varuint());
        const std::uint8_t kind = r.u8();
        const Uuid uuid = read_uuid(r);
        const std::uint16_t owner = r.u16();
        const math::Vec3 p = r.vec3();
        const math::Quat q = r.quat();
        const std::string name = r.str(kMaxNameBytes * 2);
        const std::string subtree = kind == kSpawned ? r.str(kMaxSpawnSubtreeBytes) : std::string();
        if (!r.done() || net_id == 0) return;
        if (const auto known = entities.find(net_id); known != entities.end()) {
            known->second.confirmed = true; // re-announced after a rejoin
            if (known->second.local && scene->world().alive(known->second.e)) {
                if (auto* tr = scene->world().get<Transform>(known->second.e)) {
                    tr->position = p; // the server's position after the gap
                    tr->rotation = q;
                }
            }
            return;
        }
        Entity e;
        if (kind == kSceneEntity) {
            e = scene->find(uuid);
            if (e.is_null()) {
                GAMUT_LOG_WARN("net", "server entity {} ('{}') is not in the local scene", uuid.to_string(), name);
                return;
            }
        } else if (kind == kPlayer) {
            const Template* t = find_template(uuid);
            if (!t) {
                GAMUT_LOG_WARN("net", "unknown player template {}", uuid.to_string());
                return;
            }
            auto made = instantiate(*scene, *t, name);
            if (!made) return;
            e = *made;
        } else if (kind == kSpawned) {
            e = scene->find(uuid); // already here (e.g. the client loaded the same content)
            if (e.is_null()) {
                e = build_spawned(uuid, subtree);
                if (e.is_null()) {
                    GAMUT_LOG_WARN("net", "cannot build spawned entity {} ('{}')", uuid.to_string(), name);
                    return;
                }
            }
        } else {
            return;
        }
        if (auto* tr = scene->world().get<Transform>(e)) {
            tr->position = p;
            tr->rotation = q;
        }
        NetState& st = state_of(*scene, e);
        st.net_id = net_id;
        st.owner = owner;
        st.local = owner == id && owner != kServerId;
        st.proxy = !st.local;
        if (st.proxy) make_proxy(*scene, e);
        if (st.local) {
            local_player = e;
            history.clear();
            pending_correction = {};
        }
        Remote rm{e, owner, st.local, {}};
        rm.player = kind == kPlayer;
        // Snapshots may have carried this entity before its (reliable, possibly retransmitted)
        // spawn arrived. They were acknowledged, so the server will not repeat an unchanged state:
        // start from the newest one instead of the position in the spawn message.
        if (!st.local && !views.empty())
            if (const QState* known = find_state(views.back().second, net_id)) {
                if (auto* tr = scene->world().get<Transform>(e)) {
                    tr->position = position_of(*known);
                    tr->rotation = rotation_of(*known);
                }
                rm.samples.push_back({static_cast<double>(last_snapshot_tick) * kTickDt, position_of(*known), rotation_of(*known)});
            }
        if (kind == kPlayer) // a character that was hidden when the roster came (ADR-0703)
            for (auto& c : roster)
                if (c.id == owner && c.player.is_null()) c.player = e;
        entities[net_id] = std::move(rm);
    }

    // A character left this client's relevancy (ADR-0703): like a despawn, but its id comes back.
    // Builds a run-time spawned entity from the subtree in its spawn message (ADR-0709). The
    // root keeps its parent when the client has it, else becomes a root. Every built entity is a
    // proxy: the server simulates it.
    Entity build_spawned(const Uuid& uuid, const std::string& text) {
        if (text.empty()) return {};
        json::ParseLimits limits;
        limits.max_depth = 64;
        limits.max_bytes = kMaxSpawnSubtreeBytes;
        limits.max_string_bytes = kMaxSpawnSubtreeBytes;
        auto doc = json::parse(text, limits);
        if (!doc || !doc->is_array() || doc->size() == 0) return {};
        json::Value& root = doc->as_array()[0];
        if (!root.is_object() || root["uuid"].as_string_or("") != uuid.to_string()) return {};
        if (const json::Value* parent = root.find("parent"); parent && parent->is_string()) {
            Uuid pu;
            if (!Uuid::parse(parent->as_string_or(""), pu) || scene->find(pu).is_null()) {
                json::Value copy = json::Value::object();
                for (const auto& [k, v] : root.as_object())
                    if (k != "parent") copy.set(k, v);
                root = std::move(copy);
            }
        }
        std::vector<Uuid> made;
        for (std::size_t i = 0; i < doc->size(); ++i) {
            Uuid u;
            if (!Uuid::parse((*doc)[i]["uuid"].as_string_or(""), u) || !scene->find(u).is_null()) continue; // never overwrite

            auto r = scene->restore_entity((*doc)[i]);
            if (!r) {
                GAMUT_LOG_WARN("net", "spawned entity {}: {}", uuid.to_string(), r.error().message);
                if (i == 0) return {};
                continue;
            }
            made.push_back(u);
        }
        for (const Uuid& u : made)
            if (const Entity m = scene->find(u); !m.is_null()) make_proxy(*scene, m);
        return scene->find(uuid);
    }

    void handle_cull(ByteReader& r) {
        const auto net_id = static_cast<std::uint32_t>(r.varuint());
        const std::uint32_t cull_seq = r.u32();
        if (!r.done() || net_id == 0) return;
        culled_at[net_id] = cull_seq;
        for (auto& [s, v] : views)
            if (s <= cull_seq) v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& e) { return e.first == net_id; }), v.end());
        const auto it = entities.find(net_id);
        if (it == entities.end() || it->second.local) return; // never our own
        for (auto& c : roster)
            if (c.player == it->second.e) c.player = {};
        if (scene->world().alive(it->second.e)) scene->destroy(it->second.e);
        entities.erase(it);
    }

    void handle_despawn(ByteReader& r) {
        const auto net_id = static_cast<std::uint32_t>(r.varuint());
        if (!r.done()) return;
        // Net ids are never reused, so the id can leave every baseline (the server drops it too).
        for (auto& [s, v] : views)
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& e) { return e.first == net_id; }), v.end());
        const auto it = entities.find(net_id);
        if (it == entities.end()) return;
        for (auto& c : roster)
            if (c.player == it->second.e) c.player = {};
        if (scene->world().alive(it->second.e)) scene->destroy(it->second.e);
        if (it->second.e == local_player) local_player = {};
        entities.erase(it);
    }

    void handle_vars(ByteReader& r) {
        const std::size_t size = r.remaining() + 1; // + message type byte
        const auto net_id = static_cast<std::uint32_t>(r.varuint());
        const std::string text = r.str(64 * 1024);
        if (!r.done()) return;
        const auto it = entities.find(net_id);
        if (it == entities.end() || !scene->world().alive(it->second.e)) return;
        ++it->second.var_updates;
        it->second.var_bytes += size;
        auto v = decode_json(text, 64 * 1024);
        if (!v || !v->is_object()) return;
        NetState& st = state_of(*scene, it->second.e);
        json::Value merged = json::Value::object();
        for (const auto& [k, val] : st.vars.as_object())
            if (!v->find(k)) merged.set(k, val);
        for (const auto& [k, val] : v->as_object())
            if (!val.is_null()) merged.set(k, val);
        st.vars = std::move(merged);
    }

    void handle_travel(ByteReader& r) {
        const std::uint32_t travel_seq = r.u32();
        std::string lvl = r.str(kMaxLevelBytes);
        const std::string text = r.str(kMaxTravelParamsBytes);
        if (!r.done() || lvl.empty()) return;
        if (travel_seq == level_seq) return; // already there (a rejoin within the same level)
        auto params = decode_json(text, kMaxTravelParamsBytes);
        level_seq = travel_seq;
        level = std::move(lvl);
        ++level_changes;
        // The old level's entities go with it; the server announces the new level's.
        entities.clear();
        local_player = {};
        history.clear();
        pending_correction = {};
        if (options.on_travel) {
            if (Status st = options.on_travel(level, params ? *params : json::Value{}); !st.ok())
                return fail("cannot load level " + level + ": " + st.error().message);
        } else {
            GAMUT_LOG_WARN("net", "server travelled to {}, but this client has no on_travel handler", level);
        }
        begin(*scene); // the level's player templates and input routing
        inbox.push_back({kServerId, "level_changed", json::Value(level)});
        GAMUT_LOG_INFO("net", "travelled to {}", level);
    }

    void handle_components(ByteReader& r) {
        const std::size_t size = r.remaining() + 1; // + message type byte
        const auto net_id = static_cast<std::uint32_t>(r.varuint());
        const std::uint64_t n = r.varuint();
        if (!r.ok() || n > 64) return;
        std::vector<std::pair<std::string, std::string>> list;
        for (std::uint64_t i = 0; i < n && r.ok(); ++i) {
            std::string name = r.str(256);
            std::string text = r.str(kMaxComponentBytes);
            list.emplace_back(std::move(name), std::move(text));
        }
        if (!r.done()) return;
        const auto it = entities.find(net_id);
        if (it == entities.end() || !scene->world().alive(it->second.e)) return;
        it->second.component_bytes += size;
        for (const auto& [name, text] : list) {
            const auto& allowed = options.replicated_components;
            if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) continue;
            auto v = decode_json(text, kMaxComponentBytes);
            if (!v) continue;
            ++it->second.component_updates;
            if (Status st = gameplay::apply_replicated(*scene, it->second.e, name, *v); !st.ok())
                GAMUT_LOG_WARN("net", "replicated component {}: {}", name, st.error().message);
        }
    }

    void handle_roster(ByteReader& r) {
        const std::uint64_t n = r.varuint();
        if (n > 4096) return;
        std::vector<ClientInfo> list;
        for (std::uint64_t i = 0; i < n && r.ok(); ++i) {
            ClientInfo c;
            c.id = r.u16();
            c.name = r.str(kMaxPlayerName * 4);
            const auto net_id = static_cast<std::uint32_t>(r.varuint());
            if (const auto it = entities.find(net_id); it != entities.end()) c.player = it->second.e;
            list.push_back(std::move(c));
        }
        if (!r.done()) return;
        roster = std::move(list);
        if (resync) {
            // The roster follows the re-sent world: whatever the server did not re-announce is gone.
            resync = false;
            for (auto it = entities.begin(); it != entities.end();) {
                if (it->second.confirmed) {
                    ++it;
                    continue;
                }
                if (scene->world().alive(it->second.e)) scene->destroy(it->second.e);
                if (it->second.e == local_player) local_player = {};
                it = entities.erase(it);
            }
            for (auto& c : roster)
                if (!c.player.is_null() && !scene->world().alive(c.player)) c.player = {};
        }
        if (!synced) {
            // The first roster follows the server's full world state: networked scene entities the
            // server did not announce no longer exist there (e.g. destroyed before we joined).
            synced = true;
            std::vector<Entity> stale;
            scene->world().each<NetworkIdentityComponent>([&](Entity e, NetworkIdentityComponent&) {
                const auto* st = scene->world().get<NetState>(e);
                if (!st || st->net_id == 0) stale.push_back(e);
            });
            for (const Entity e : stale)
                if (scene->world().alive(e)) scene->destroy(e);
        }
    }

    void handle_snapshot(ByteReader& r) {
        const std::uint32_t tick = r.u32();
        const std::uint32_t ack = r.u32();
        const double echo = r.f64();
        const double held = r.f64();
        const std::uint32_t snap_seq = r.u32();
        const std::uint32_t baseline_seq = r.u32();
        const std::uint16_t n = r.u16();
        if (!r.ok()) return;
        static const View kEmpty;
        const View* base = &kEmpty;
        if (baseline_seq) {
            base = nullptr;
            for (const auto& [s, v] : views)
                if (s == baseline_seq) base = &v;
            if (!base) { // baseline forgotten (should not happen): wait for a decodable snapshot
                ++undecodable_snapshots;
                return;
            }
        }
        struct Entry {
            std::uint32_t id;
            math::Vec3 p;
            math::Quat q;
            std::size_t bytes;
        };
        std::vector<Entry> list;
        list.reserve(n);
        View view = *base;
        static const QState kZero{};
        for (std::uint16_t i = 0; i < n && r.ok(); ++i) {
            const std::size_t entry_at = r.remaining();
            const std::uint64_t head = r.varuint();
            if (head >> 34) r.fail(); // id beyond 32 bits
            const auto eid = static_cast<std::uint32_t>(head >> 2);
            const QState* known = find_state(*base, eid);
            QState st = known ? *known : kZero;
            if (head & kHasPosition)
                for (std::size_t k = 0; k < 3; ++k)
                    st.p[k] = static_cast<std::int32_t>(std::clamp<std::int64_t>(st.p[k] + r.svarint(kMaxPositionDelta), INT32_MIN, INT32_MAX));
            if (head & kHasRotation)
                for (auto& c : st.q) c = static_cast<std::uint16_t>(std::clamp<std::int64_t>(c + r.svarint(kMaxRotationDelta), 0, 65535));
            if (!culled_at.empty())
                if (const auto ct = culled_at.find(eid); ct != culled_at.end() && snap_seq <= ct->second) continue; // late
            put_state(view, eid, st);
            list.push_back({eid, position_of(st), rotation_of(st), entry_at - r.remaining()});
        }
        std::optional<math::Vec3> own_velocity; // protocol 13 (ADR-2615)
        if (r.ok() && r.u8() == 1) {
            const float vx = r.f32(), vy = r.f32(), vz = r.f32();
            if (std::isfinite(vx) && std::isfinite(vy) && std::isfinite(vz)) own_velocity = math::Vec3{vx, vy, vz};
        }
        if (!r.done()) return;
        ++snapshots_received;
        delta_snapshots += baseline_seq != 0;
        if (snap_seq > snapshot_ack) {
            snapshot_ack = snap_seq;
            for (auto it = culled_at.begin(); it != culled_at.end();) // older snapshots are not kept
                it = it->second < snapshot_ack ? culled_at.erase(it) : std::next(it);
            views.emplace_back(snap_seq, std::move(view));
            while (views.size() > kClientViews) views.pop_front();
        }
        if (echo > 0) {
            const float sample_rtt = static_cast<float>(std::max(0.0, (now - echo - held)) * 1000.0);
            rtt_ms = rtt_ms == 0 ? sample_rtt : rtt_ms + (sample_rtt - rtt_ms) * 0.1f;
        }
        if (tick < last_snapshot_tick) return; // reordered: older than what we have
        last_snapshot_tick = tick;
        server_tick = tick;
        const double server_time = static_cast<double>(tick) * kTickDt;
        const double target = server_time + rtt_ms * 0.5e-3 - now;
        if (!clock_valid || std::abs(target - clock_offset) > 0.5) clock_offset = target;
        else clock_offset += (target - clock_offset) * 0.05;
        clock_valid = true;
        for (const Entry& en : list) {
            const auto it = entities.find(en.id);
            if (it == entities.end()) continue;
            Remote& rm = it->second;
            ++rm.updates;
            rm.bytes += en.bytes;
            rm.last_update = now;
            if (rm.local) {
                reconcile(ack, en.p, own_velocity);
                continue;
            }
            // Resuming after a pause: it stood at its last sample until `still_at`, so it starts
            // moving from there instead of sliding over the whole pause.
            if (!rm.samples.empty() && rm.still_at > rm.samples.back().t + 1e-9) {
                const Sample last = rm.samples.back();
                rm.samples.push_back({rm.still_at, last.p, last.q});
            }
            rm.still_at = -1;
            rm.samples.push_back({server_time, en.p, en.q});
            while (rm.samples.size() > 32) rm.samples.pop_front();
        }
        // Entities a decoded snapshot leaves out did not change since its baseline: still there.
        if (list.size() < entities.size()) {
            std::vector<std::uint32_t> sent;
            sent.reserve(list.size());
            for (const Entry& en : list) sent.push_back(en.id);
            std::sort(sent.begin(), sent.end());
            for (auto& [eid, rm] : entities)
                if (!rm.local && !rm.samples.empty() && !std::binary_search(sent.begin(), sent.end(), eid)) rm.still_at = server_time;
        }
    }

    // Compares the server's state after input `ack` with what we predicted for that input: the
    // position, and the movement velocity when the server sent it (ADR-2615). A velocity error
    // would otherwise keep reopening the position error every acknowledgement (a server-only
    // push, a launch): it is applied to the character at once, and to every later prediction.
    void reconcile(std::uint32_t ack, math::Vec3 server_pos, std::optional<math::Vec3> server_velocity) {
        const auto it = std::find_if(history.begin(), history.end(), [&](const History& h) { return h.seq == ack && h.recorded; });
        if (it == history.end()) return;
        if (server_velocity && it->has_velocity && options.reconcile_velocity) {
            const math::Vec3 dv = *server_velocity - it->velocity;
            last_velocity_error = math::length(dv);
            if (last_velocity_error > options.velocity_tolerance) {
                ++velocity_corrections;
                gameplay::correct_velocity(*scene, local_player, dv);
                for (auto h = it + 1; h != history.end(); ++h)
                    if (h->has_velocity) h->velocity = h->velocity + dv;
            }
        }
        const math::Vec3 error = server_pos - it->predicted;
        last_error = math::length(error);
        history.erase(history.begin(), it + 1);
        if (last_error < 0.01f) {
            pending_correction = {};
            return;
        }
        ++corrections;
        if (last_error > options.snap_distance) {
            if (auto* tr = scene->world().get<Transform>(local_player)) tr->position = tr->position + error;
            for (auto& h : history) h.predicted = h.predicted + error;
            pending_correction = {};
            return;
        }
        pending_correction = error; // blended in over the next frames
    }

    void handle(const TransportEvent& ev) {
        switch (ev.type) {
        case TransportEvent::Type::Connected: {
            if (ev.peer != server) return;
            state = State::Handshake;
            status = "handshaking";
            server_key = transport->stats(server).remote_key;
            ByteWriter w;
            w.u8(kHello);
            w.u32(kMagic);
            w.u32(kProtocolVersion);
            w.str(options.game_id);
            w.str(options.name);
            w.u64(rejoining ? token : 0);
            send(Channel::Reliable, w);
            break;
        }
        case TransportEvent::Type::Disconnected: {
            if (ev.peer != server) return;
            server = 0;
            const bool transient = ev.reason.find("timed out") != std::string::npos;
            if (!ev.reason.empty() && !(rejoining && transient)) fail(ev.reason); // a refusal: retrying cannot help
            else if (state == State::Connected || rejoining) lost(ev.reason.empty() ? "disconnected from server" : ev.reason);
            else if (state != State::Failed) fail("could not reach the server");
            break;
        }
        case TransportEvent::Type::Received: {
            if (ev.peer != server) return;
            in_meter.add(ev.data.size());
            last_heard = now;
            ByteReader r(ev.data);
            const std::uint8_t type = r.u8();
            switch (type) {
            case kWelcome: {
                const std::uint16_t new_id = r.u16();
                server_tick = r.u32();
                const std::uint64_t new_token = r.u64();
                if (!r.done()) break;
                if (rejoining) {
                    restart_after_rejoin();
                    if (new_id != id) { // the server no longer held our character: we are a new player
                        for (auto& [nid, rm] : entities)
                            if (rm.local) rm.confirmed = false;
                        local_player = {};
                    }
                    rejoining = false;
                }
                id = new_id;
                token = new_token;
                state = State::Connected;
                status = "connected as client " + std::to_string(id) + (reconnects ? " (reconnected)" : "");
                GAMUT_LOG_INFO("net", "{}", status);
                break;
            }
            case kReject: fail("rejected by server: " + r.str(512)); break;
            case kServerGoodbye: fail("server closed the connection: " + r.str(512)); break;
            case kSpawn: handle_spawn(r); break;
            case kDespawn: handle_despawn(r); break;
            case kCull: handle_cull(r); break;
            case kVars: handle_vars(r); break;
            case kComponents: handle_components(r); break;
            case kTravel: handle_travel(r); break;
            case kRoster: handle_roster(r); break;
            case kSnapshot:
                last_snapshot_bytes = static_cast<std::uint32_t>(ev.data.size());
                handle_snapshot(r);
                break;
            case kServerMessage: {
                const std::uint16_t sender = r.u16();
                const std::string name = r.str(kMaxNameBytes);
                const std::string text = r.str(kMaxMessageBytes);
                if (!r.done()) break;
                if (auto v = decode_json(text, kMaxMessageBytes)) inbox.push_back({sender, name, std::move(v).value()});
                break;
            }
            default: break; // newer server feature or garbage: ignore
            }
            break;
        }
        }
    }

    void receive(Scene& s, double t, const gameplay::InputSource* input) {
        GAMUT_PROFILE_SCOPE("net.client.receive");
        now = t;
        if (!begun || scene != &s) begin(s);
        events.clear();
        transport->poll(now, events);
        for (const auto& ev : events) handle(ev);
        if (state != State::Failed && state != State::Idle && state != State::Reconnecting && now - last_heard > options.timeout) {
            if (server) transport->disconnect(server);
            server = 0;
            lost("connection timed out");
        }
        if (state == State::Reconnecting) try_rejoin();
        if (state != State::Connected) return;
        // Sample this tick's input and remember it for reconciliation; replicate() sends it once
        // the simulation has run the frame, with the view it produced (ADR-2614).
        const InputFrame f = sample(input, ++seq, queued_text);
        history.push_back({seq, f, {}, false});
        while (history.size() > 256) history.pop_front();
        input_unsent = true;
    }

    void send_input() {
        input_unsent = false;
        if (state != State::Connected || history.empty()) return;
        ByteWriter w;
        w.u8(kInput);
        w.u32(seq);
        const std::size_t count = std::min<std::size_t>(
            history.size(), std::clamp<std::size_t>(static_cast<std::size_t>(options.input_redundancy), 1, kMaxInputFrames));
        w.u8(static_cast<std::uint8_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            const InputFrame& h = history[history.size() - 1 - i].frame;
            w.u64(h.keys.lo);
            w.u64(h.keys.hi);
            w.u8(h.mouse);
            const bool moved = h.mouse_delta.x != 0 || h.mouse_delta.y != 0;
            const bool scrolled = h.wheel != 0;
            const bool pointed = h.pointer.x != 0 || h.pointer.y != 0; // absent = (0, 0)
            const bool touched = h.touch_count > 0;
            const bool typed = !h.text.empty();
            const bool composing = !h.composition.empty();
            w.u8(static_cast<std::uint8_t>((h.pad ? 1 : 0) | (moved ? 2 : 0) | (scrolled ? 4 : 0) | (pointed ? 8 : 0) |
                                           (touched ? 16 : 0) | (typed ? 32 : 0) | (composing ? 64 : 0) |
                                           (h.rotated ? 128 : 0)));
            if (h.pad) {
                w.u16(h.pad_buttons);
                for (const auto a : h.pad_axes) w.u16(static_cast<std::uint16_t>(a));
            }
            if (moved) {
                w.f32(h.mouse_delta.x);
                w.f32(h.mouse_delta.y);
            }
            if (scrolled) w.f32(h.wheel);
            if (pointed) {
                w.f32(h.pointer.x);
                w.f32(h.pointer.y);
            }
            if (touched) {
                w.u8(h.touch_count);
                for (std::size_t k = 0; k < h.touch_count; ++k) {
                    w.u64(h.touches[k].id);
                    w.f32(h.touches[k].position.x);
                    w.f32(h.touches[k].position.y);
                    w.f32(h.touches[k].pressure);
                }
            }
            if (typed) w.str(h.text);
            if (composing) {
                w.str(h.composition);
                w.u8(h.composition_cursor);
            }
            if (h.rotated) {
                w.f32(h.rotation.yaw);
                w.f32(h.rotation.pitch);
            }
        }
        w.f64(now);
        w.u32(snapshot_ack);
        w.f64(render_time); // what remote entities looked like on screen (lag compensation)
        send(Channel::Unreliable, w);
    }

    void replicate(Scene& s, double t, float dt) {
        GAMUT_PROFILE_SCOPE("net.client.replicate");
        now = t;
        if (!begun || scene != &s) begin(s);
        auto& w = s.world();
        // Local player: blend away the prediction error and record the prediction for this input.
        if (w.alive(local_player)) {
            if (auto* tr = w.get<Transform>(local_player)) {
                if (math::length(pending_correction) > 0) {
                    const float k = 1.0f - std::exp(-options.correction_rate * std::max(dt, 1e-4f));
                    const math::Vec3 step = pending_correction * k;
                    tr->position = tr->position + step;
                    for (auto& h : history)
                        if (h.recorded) h.predicted = h.predicted + step;
                    pending_correction = pending_correction - step;
                    if (math::length(pending_correction) < 1e-3f) pending_correction = {};
                }
                if (!history.empty() && !history.back().recorded) {
                    history.back().predicted = tr->position;
                    history.back().recorded = true;
                    if (const auto v = gameplay::movement_velocity(s, local_player)) {
                        history.back().has_velocity = true;
                        history.back().velocity = *v;
                    }
                }
            }
        }
        if (input_unsent) {
            if (!history.empty() && w.alive(local_player))
                if (const auto r = gameplay::control_rotation(s, local_player)) {
                    history.back().frame.rotated = true;
                    history.back().frame.rotation = *r;
                }
            send_input();
        }
        // Everything else: interpolate between snapshots `interpolation_delay` in the past.
        const double render = now + clock_offset - options.interpolation_delay;
        if (clock_valid) render_time = render;
        for (auto& entry : entities) {
            auto& rm = entry.second;
            if (rm.local || rm.samples.empty() || !w.alive(rm.e)) continue;
            auto* tr = w.get<Transform>(rm.e);
            if (!tr) continue;
            const auto& sm = rm.samples;
            if (render <= sm.front().t) {
                tr->position = sm.front().p;
                tr->rotation = sm.front().q;
                continue;
            }
            std::size_t i = 1;
            while (i < sm.size() && sm[i].t < render) ++i;
            if (i == sm.size()) {
                // Past the newest sample: extrapolate for up to 0.1 s (a late packet), then ease
                // back onto the newest sample over the next 0.2 s. Entities stop being sent
                // when they stop changing, so a lasting gap means "it stopped there".
                const Sample& b = sm.back();
                if (sm.size() >= 2 && rm.still_at < b.t) { // not known to have stopped there
                    const Sample& a = sm[sm.size() - 2];
                    const double span = b.t - a.t;
                    const double late = render - b.t;
                    const double ahead = late <= 0.1 ? late : std::max(0.0, 0.1 - (late - 0.1) * 0.5);
                    if (span > 1e-6 && ahead > 0) {
                        tr->position = b.p + (b.p - a.p) * static_cast<float>(ahead / span);
                        tr->rotation = b.q;
                        continue;
                    }
                }
                tr->position = b.p;
                tr->rotation = b.q;
                continue;
            }
            const Sample& a = sm[i - 1];
            const Sample& b = sm[i];
            const float u = static_cast<float>(std::clamp((render - a.t) / std::max(1e-6, b.t - a.t), 0.0, 1.0));
            tr->position = math::lerp(a.p, b.p, u);
            tr->rotation = math::slerp(a.q, b.q, u);
        }
        out_meter.tick(now);
        in_meter.tick(now);
        events.clear();
        transport->poll(now, events); // flush the input sent this tick
        for (const auto& ev : events) handle(ev);
    }
};

NetClient::NetClient(std::unique_ptr<Transport> transport, ClientOptions options) : impl_(std::make_unique<Impl>()) {
    register_components();
    impl_->transport = std::move(transport);
    impl_->options = std::move(options);
    impl_->options.name = clean_player_name(impl_->options.name);
}

NetClient::~NetClient() {
    if (impl_->server) impl_->transport->disconnect(impl_->server);
    std::vector<TransportEvent> ignore;
    impl_->transport->poll(impl_->now, ignore);
    if (impl_->scene) {
        if (context_of(*impl_->scene) == this) bind(*impl_->scene, nullptr);
        if (auto* r = impl_->scene->world().resource<gameplay::InputRouting>()) r->route = nullptr;
    }
}

void NetClient::install(gameplay::Simulation& sim) {
    NetClient* self = this;
    gameplay::Simulation* simp = &sim;
    sim.add_system("net.receive", gameplay::Phase::PreUpdate, [self, simp](Scene& s, const gameplay::FrameTime& t) {
        if (context_of(s) != self) bind(s, self);
        self->receive(s, t.time, simp->input);
    });
    sim.add_system("net.send", gameplay::Phase::PostUpdate,
                   [self](Scene& s, const gameplay::FrameTime& t) { self->replicate(s, t.time, t.dt); });
}

void NetClient::receive(Scene& scene, double now, const gameplay::InputSource* input) {
    if (context_of(scene) != this) bind(scene, this);
    impl_->receive(scene, now, input);
}
void NetClient::replicate(Scene& scene, double now, float dt) { impl_->replicate(scene, now, dt); }

void NetClient::disconnect(double now) {
    Impl& m = *impl_;
    if (m.server) {
        ByteWriter w;
        w.u8(kClientGoodbye);
        m.send(Channel::Reliable, w);
        m.transport->disconnect(m.server);
        m.server = 0;
    }
    m.events.clear();
    m.transport->poll(now, m.events);
    if (m.state != Impl::State::Failed) {
        m.state = Impl::State::Failed;
        m.status = "disconnected";
    }
}

std::uint16_t NetClient::local_id() const noexcept { return impl_->id; }
bool NetClient::connected() const noexcept { return impl_->state == Impl::State::Connected; }
bool NetClient::failed() const noexcept { return impl_->state == Impl::State::Failed; }
Entity NetClient::local_player() const noexcept { return impl_->local_player; }

Status NetClient::send(std::string_view name, const json::Value& value, std::uint16_t) {
    if (!connected()) return make_error(ErrorCode::NetworkError, "net.send: not connected");
    if (!valid_name(name)) return make_error(ErrorCode::InvalidArgument, "net.send: name must be 1-64 printable characters");
    const auto bytes = encode_json(value);
    if (bytes.size() > kMaxMessageBytes) return make_error(ErrorCode::LimitExceeded, "net.send: payload larger than 1024 bytes");
    ByteWriter w;
    w.u8(kClientMessage);
    w.str(name);
    w.str(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    impl_->send(Channel::Reliable, w);
    return {};
}

std::vector<NetMessage> NetClient::take_messages() { return std::exchange(impl_->inbox, {}); }

const std::string& NetClient::level() const noexcept { return impl_->level; }
std::uint32_t NetClient::level_changes() const noexcept { return impl_->level_changes; }

std::vector<ClientInfo> NetClient::clients() const {
    auto list = impl_->roster;
    for (auto& c : list)
        if (c.id == impl_->id) c.rtt_ms = impl_->rtt_ms;
    return list;
}

NetDiagnostics NetClient::diagnostics() const {
    const Impl& m = *impl_;
    NetDiagnostics d;
    d.role = Role::Client;
    d.connected = connected();
    d.tick = m.server_tick;
    d.clients = static_cast<std::uint32_t>(m.roster.size());
    d.entities = static_cast<std::uint32_t>(m.entities.size());
    d.rtt_ms = m.rtt_ms;
    d.send_kbps = m.out_meter.kbps;
    d.receive_kbps = m.in_meter.kbps;
    d.bytes_sent = m.out_meter.total;
    d.bytes_received = m.in_meter.total;
    d.snapshots_received = m.snapshots_received;
    d.delta_snapshots = m.delta_snapshots;
    d.snapshot_bytes = m.last_snapshot_bytes;
    d.prediction_error = m.last_error;
    d.corrections = m.corrections;
    d.velocity_corrections = m.velocity_corrections;
    d.velocity_error = m.last_velocity_error;
    d.view_time = m.render_time;
    d.reconnects = m.reconnects;
    d.encrypted = m.transport->encrypted();
    d.server_key = m.server_key;
    d.status = m.status;
    return d;
}

std::vector<ReplicationInfo> NetClient::replication() const {
    const Impl& m = *impl_;
    std::vector<ReplicationInfo> out;
    out.reserve(m.entities.size());
    for (const auto& [id, rm] : m.entities) {
        ReplicationInfo r;
        r.net_id = id;
        r.entity = rm.e;
        r.name = entity_name(m.scene, rm.e);
        r.owner = rm.owner;
        r.player = rm.player;
        r.local = rm.local;
        r.updates = rm.updates;
        r.bytes = rm.bytes;
        r.var_updates = rm.var_updates;
        r.var_bytes = rm.var_bytes;
        r.component_updates = rm.component_updates;
        r.component_bytes = rm.component_bytes;
        r.last_update = rm.last_update;
        r.vars = var_count(m.scene, rm.e);
        out.push_back(std::move(r));
    }
    return out;
}

} // namespace gamut::net
