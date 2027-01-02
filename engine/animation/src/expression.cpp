// SPDX-License-Identifier: Apache-2.0
// Expression: emotions, idle face motion and reactions (ADR-0364). See expression.hpp.
#include "gamut/animation/expression.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/animation/eyes.hpp"
#include "face_channels.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <mutex>
#include <numbers>
#include <string>
#include <vector>

namespace gamut::animation {

using scene::Entity;
using scene::Scene;

namespace {

constexpr float kPi = std::numbers::pi_v<float>;

float clamp01(float v) noexcept { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; }
float finite_or(float v, float d) noexcept { return std::isfinite(v) ? v : d; }

std::uint32_t next(std::uint32_t& s) noexcept {
    if (s == 0) s = 0x9E3779B9u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}
float uniform(std::uint32_t& s) noexcept { return static_cast<float>(next(s) >> 8) * (1.0f / 16777216.0f); }

// ---- channels: logical face controls, each with a left and right side ---------------------------

enum Ch : std::uint8_t {
    BrowDown, BrowInnerUp, BrowOuterUp, EyeWide, EyeSquint, CheekSquint, CheekPuff, NoseSneer, Nasolabial,
    MouthSmile, MouthFrown, MouthStretch, MouthPucker, MouthPress, MouthShrugLower, MouthUpperUp, MouthLowerDown,
    JawOpen, MouthRollLower, MouthSide, MouthPlatysma, JawForward, ChCount
};

struct ChDef {
    std::string_view base;
    bool sided;
    bool mouth; // lip sync owns it while speaking
};
constexpr std::array<ChDef, ChCount> kChannels{{
    {"browDown", true, false},     {"browInnerUp", true, false},   {"browOuterUp", true, false},
    {"eyeWide", true, false},      {"eyeSquint", true, false},     {"cheekSquint", true, false},
    {"cheekPuff", false, true},    {"noseSneer", true, false},     {"nasolabialDeepen", true, false},
    {"mouthSmile", true, true},    {"mouthFrown", true, true},     {"mouthStretch", true, true},
    {"mouthPucker", false, true},  {"mouthPress", true, true},     {"mouthShrugLower", false, true},
    {"mouthUpperUp", true, true},  {"mouthLowerDown", true, true}, {"jawOpen", false, true},
    {"mouthRollLower", false, true}, {"mouthSide", true, true},    {"mouthPlatysma", true, true},
    {"jawForward", false, true},
}};

std::string capitalized(std::string_view s) {
    std::string r(s);
    if (!r.empty()) r[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(r[0])));
    return r;
}

// Blend shape names a channel side answers to, best first. Unsided channels use side 0.
std::vector<std::string> target_names(Ch c, int side) {
    const ChDef& d = kChannels[c];
    if (c == MouthSide) return side == 0 ? std::vector<std::string>{"mouthLeft", "MouthLeft"} : std::vector<std::string>{"mouthRight", "MouthRight"};
    const std::string b(d.base);
    if (!d.sided) return {b, capitalized(b)};
    const char* s = side == 0 ? "_L" : "_R";
    const char* w = side == 0 ? "Left" : "Right";
    return {b + s, b + w, capitalized(b) + s, b}; // the unsided name serves both sides (once)
}

// ---- poses ------------------------------------------------------------------------------------

struct Pose {
    std::array<float, ChCount * 2> face{};      // [channel * 2 + side]
    float head_pitch{0}, head_yaw{0}, head_roll{0}; // degrees
    float eye_pitch{0}, eye_yaw{0}, lid{0};
    float blink{0}, wander{0};                  // multipliers minus one
    float aversion{0};                          // gaze-aversion multiplier minus one (ADR-0408)

    float& at(Ch c, int side) noexcept { return face[static_cast<std::size_t>(c) * 2 + static_cast<std::size_t>(side)]; }
    void add(const Pose& o, float k) noexcept {
        for (std::size_t i = 0; i < face.size(); ++i) face[i] += o.face[i] * k;
        head_pitch += o.head_pitch * k;
        head_yaw += o.head_yaw * k;
        head_roll += o.head_roll * k;
        eye_pitch += o.eye_pitch * k;
        eye_yaw += o.eye_yaw * k;
        lid += o.lid * k;
        blink += o.blink * k;
        wander += o.wander * k;
        aversion += o.aversion * k;
    }
    void approach(const Pose& o, float k) noexcept {
        Pose d = o;
        d.add(*this, -1.0f);
        add(d, k);
    }
};

struct Entry {
    Ch ch;
    float l, r;
};
constexpr Entry S(Ch c, float v) noexcept { return {c, v, v}; }

struct ProfileDef {
    std::string_view name;
    std::vector<Entry> face;
    float head_pitch, head_yaw, head_roll;
    float eye_pitch, eye_yaw, lid, blink, wander; // blink/wander: multipliers
};

// How much an emotion makes a character look away from the person it attends to (ADR-0408), as
// a multiplier of EyesComponent::gaze_aversion. Shame, sadness, fear and thought increase gaze
// aversion; anger, determination and contempt hold the stare (Argyle and Cook, "Gaze and Mutual
// Gaze"; Doherty-Sneddon on aversion while thinking).
float aversion_scale(std::string_view name) noexcept {
    if (name == "shy") return 2.4f;
    if (name == "thinking") return 2.0f;
    if (name == "sad") return 1.7f;
    if (name == "afraid") return 1.5f;
    if (name == "worried") return 1.4f;
    if (name == "tired") return 1.3f;
    if (name == "confused") return 1.2f;
    if (name == "listening") return 0.6f;
    if (name == "contempt") return 0.6f;
    if (name == "determined") return 0.4f;
    if (name == "angry") return 0.3f;
    return 1.0f;
}

Pose to_pose(const ProfileDef& p) {
    Pose r;
    for (const Entry& e : p.face) {
        r.at(e.ch, 0) += e.l;
        r.at(e.ch, 1) += e.r;
    }
    r.head_pitch = p.head_pitch;
    r.head_yaw = p.head_yaw;
    r.head_roll = p.head_roll;
    r.eye_pitch = p.eye_pitch;
    r.eye_yaw = p.eye_yaw;
    r.lid = p.lid;
    r.blink = p.blink - 1.0f;
    r.wander = p.wander - 1.0f;
    r.aversion = aversion_scale(p.name) - 1.0f;
    return r;
}

// FACS-style profiles (Ekman's action units mapped to ARKit shapes). Head: + pitch up, + yaw to
// the character's left, + roll to its left shoulder. Eyes: degrees, lid closure, rate multipliers.
const std::vector<ProfileDef>& profiles() {
    static const std::vector<ProfileDef> p{
        {"neutral", {}, 0, 0, 0, 0, 0, 0, 1, 1},
        {"happy", {S(MouthSmile, 0.7f), S(CheekSquint, 0.5f), S(EyeSquint, 0.25f), S(BrowOuterUp, 0.1f), S(Nasolabial, 0.3f), S(MouthUpperUp, 0.1f)},
         3, 0, 2, 2, 0, 0, 1.0f, 1.1f},
        {"amused", {S(MouthSmile, 0.9f), S(CheekSquint, 0.7f), S(EyeSquint, 0.45f), S(JawOpen, 0.15f), S(MouthLowerDown, 0.2f), S(Nasolabial, 0.4f), S(MouthUpperUp, 0.2f)},
         6, 0, 4, 3, 0, 0, 1.1f, 1.2f},
        {"sad", {S(BrowInnerUp, 0.7f), S(BrowDown, 0.2f), S(MouthFrown, 0.55f), S(MouthShrugLower, 0.3f), S(MouthPress, 0.2f), S(EyeSquint, 0.1f)},
         -8, 0, -3, -8, 0, 0.2f, 0.8f, 0.6f},
        {"angry", {S(BrowDown, 0.85f), S(EyeSquint, 0.4f), S(EyeWide, 0.15f), S(NoseSneer, 0.3f), S(MouthPress, 0.5f), S(MouthFrown, 0.2f), S(MouthRollLower, 0.1f), S(JawForward, 0.1f)},
         -5, 0, 0, 0, 0, 0, 0.6f, 0.3f},
        {"surprised", {S(BrowInnerUp, 0.8f), S(BrowOuterUp, 0.8f), S(EyeWide, 0.7f), S(JawOpen, 0.35f), S(MouthLowerDown, 0.15f)},
         4, 0, 0, 2, 0, 0, 0.4f, 0.5f},
        {"afraid", {S(BrowInnerUp, 0.8f), S(BrowOuterUp, 0.4f), S(BrowDown, 0.3f), S(EyeWide, 0.65f), S(MouthStretch, 0.5f), S(MouthPlatysma, 0.3f), S(JawOpen, 0.1f)},
         -3, 0, 0, 0, 0, 0, 1.4f, 1.8f},
        {"disgusted", {S(NoseSneer, 0.7f), S(MouthUpperUp, 0.5f), S(BrowDown, 0.45f), S(EyeSquint, 0.35f), S(CheekSquint, 0.3f), S(MouthFrown, 0.3f), S(MouthShrugLower, 0.2f), S(Nasolabial, 0.4f)},
         -2, -6, -2, 0, -6, 0, 1.0f, 0.8f},
        {"contempt", {{MouthSmile, 0.45f, 0.05f}, {MouthSide, 0.15f, 0}, S(EyeSquint, 0.1f), S(BrowDown, 0.1f), {MouthPress, 0.15f, 0}},
         4, -4, -4, 0, 0, 0.05f, 0.9f, 0.5f},
        {"thinking", {{BrowDown, 0.35f, 0.1f}, {BrowOuterUp, 0, 0.2f}, S(MouthPress, 0.2f), {MouthSide, 0, 0.2f}, S(MouthPucker, 0.1f), S(EyeSquint, 0.15f)},
         2, 0, 6, 10, 12, 0, 0.7f, 0.4f},
        {"confused", {{BrowInnerUp, 0.5f, 0.1f}, {BrowDown, 0.05f, 0.4f}, {BrowOuterUp, 0.3f, 0}, {MouthSide, 0.15f, 0}, S(MouthShrugLower, 0.1f), S(MouthFrown, 0.1f)},
         0, 3, 8, 0, 0, 0, 1.1f, 1.2f},
        {"worried", {S(BrowInnerUp, 0.75f), S(BrowDown, 0.15f), S(MouthStretch, 0.2f), S(MouthPress, 0.3f), S(MouthFrown, 0.15f)},
         -3, 0, 0, -4, 0, 0, 1.3f, 1.5f},
        {"determined", {S(BrowDown, 0.5f), S(EyeSquint, 0.3f), S(MouthPress, 0.5f), S(JawForward, 0.1f), S(MouthRollLower, 0.1f)},
         -4, 0, 0, 0, 0, 0, 0.7f, 0.2f},
        {"tired", {S(BrowInnerUp, 0.2f), S(EyeSquint, 0.1f), S(MouthFrown, 0.1f), S(JawOpen, 0.05f)},
         -6, 0, 3, -5, 0, 0.35f, 0.7f, 0.5f},
        {"shy", {S(MouthSmile, 0.3f), S(BrowInnerUp, 0.3f), S(MouthPress, 0.3f), S(CheekSquint, 0.15f)},
         -8, 6, 5, -10, -8, 0.1f, 1.2f, 1.5f},
        {"listening", {S(BrowOuterUp, 0.15f), S(BrowInnerUp, 0.1f), S(MouthSmile, 0.08f)},
         1, 0, 4, 0, 0, 0, 1.0f, 0.4f},
        {"skeptical", {{BrowOuterUp, 0.45f, 0}, {BrowDown, 0, 0.4f}, {EyeSquint, 0, 0.3f}, S(MouthPress, 0.3f), {MouthSide, 0, 0.15f}, {MouthSmile, 0.1f, 0}},
         -2, 4, -5, 0, 0, 0, 0.9f, 0.5f},
    };
    return p;
}

constexpr std::array<std::pair<std::string_view, std::string_view>, 34> kSynonyms{{
    {"joy", "happy"},         {"joyful", "happy"},      {"glad", "happy"},       {"pleased", "happy"},
    {"smile", "happy"},       {"smiling", "happy"},     {"laugh", "amused"},     {"laughing", "amused"},
    {"upset", "sad"},         {"hurt", "sad"},          {"sorrow", "sad"},       {"mad", "angry"},
    {"annoyed", "angry"},     {"stern", "angry"},       {"anger", "angry"},      {"shock", "surprised"},
    {"shocked", "surprised"}, {"startled", "surprised"}, {"scared", "afraid"},   {"fear", "afraid"},
    {"nervous", "afraid"},    {"smirk", "contempt"},    {"smug", "contempt"},    {"ponder", "thinking"},
    {"curious", "thinking"},  {"puzzled", "confused"},  {"anxious", "worried"},  {"concerned", "worried"},
    {"serious", "determined"}, {"sleepy", "tired"},     {"bored", "tired"},      {"embarrassed", "shy"},
    {"doubt", "skeptical"},   {"suspicious", "skeptical"},
}};

std::string lower(std::string_view s) {
    std::string r(s);
    for (char& ch : r) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return r;
}

const ProfileDef* profile(std::string_view canonical) {
    for (const ProfileDef& p : profiles())
        if (p.name == canonical) return &p;
    return nullptr;
}

// ---- reactions ----------------------------------------------------------------------------------

enum class Reaction : std::uint8_t { None, Nod, Shake, BrowFlash, Think, Hesitate, Wince, Laugh, Gasp, Listen };
struct ReactionDef {
    std::string_view name;
    Reaction id;
    float duration;
};
constexpr std::array<ReactionDef, 9> kReactions{{
    {"nod", Reaction::Nod, 0.9f},       {"shake", Reaction::Shake, 1.0f}, {"brow_flash", Reaction::BrowFlash, 0.45f},
    {"think", Reaction::Think, 2.0f},   {"hesitate", Reaction::Hesitate, 1.2f}, {"wince", Reaction::Wince, 0.6f},
    {"laugh", Reaction::Laugh, 1.6f},   {"gasp", Reaction::Gasp, 0.8f},   {"listen", Reaction::Listen, 1.5f},
}};

const ReactionDef* reaction_def(std::string_view name) {
    const std::string n = lower(name);
    for (const ReactionDef& r : kReactions)
        if (r.name == n) return &r;
    if (n == "yes") return &kReactions[0];
    if (n == "no") return &kReactions[1];
    return nullptr;
}

// Pose of a reaction `t` seconds into `duration` (before intensity).
Pose reaction_pose(Reaction id, float t, float duration) {
    Pose p;
    const float attack = std::min(0.12f, duration * 0.3f), release = std::min(0.25f, duration * 0.4f);
    const float env = std::clamp(std::min(t / std::max(attack, 1e-3f), (duration - t) / std::max(release, 1e-3f)), 0.0f, 1.0f);
    const auto osc = [&](float hz) { return std::sin(2.0f * kPi * hz * t); };
    const auto profile_pose = [&](std::string_view name) {
        if (const ProfileDef* d = profile(name)) p = to_pose(*d);
    };
    switch (id) {
    case Reaction::None: return p;
    case Reaction::Nod: p.head_pitch = -9.0f * std::max(0.0f, osc(2.2f)) + 2.0f * std::min(0.0f, osc(2.2f)); p.at(BrowOuterUp, 0) = p.at(BrowOuterUp, 1) = 0.1f; break;
    case Reaction::Shake: p.head_yaw = 12.0f * osc(2.5f); p.at(BrowDown, 0) = p.at(BrowDown, 1) = 0.2f; p.at(MouthPress, 0) = p.at(MouthPress, 1) = 0.2f; break;
    case Reaction::BrowFlash: p.at(BrowInnerUp, 0) = p.at(BrowInnerUp, 1) = 0.7f; p.at(BrowOuterUp, 0) = p.at(BrowOuterUp, 1) = 0.8f;
        p.at(EyeWide, 0) = p.at(EyeWide, 1) = 0.2f; p.head_pitch = 3.0f; break;
    case Reaction::Think: profile_pose("thinking"); break;
    case Reaction::Hesitate: p.at(MouthPress, 0) = p.at(MouthPress, 1) = 0.4f; p.at(MouthSide, 0) = 0.2f;
        p.at(BrowInnerUp, 0) = p.at(BrowInnerUp, 1) = 0.3f; p.head_roll = 4; p.head_yaw = -4; p.eye_yaw = -10; p.eye_pitch = -6; break;
    case Reaction::Wince: p.at(EyeSquint, 0) = p.at(EyeSquint, 1) = 0.8f; p.at(BrowDown, 0) = p.at(BrowDown, 1) = 0.6f;
        p.at(NoseSneer, 0) = p.at(NoseSneer, 1) = 0.4f; p.at(MouthStretch, 0) = p.at(MouthStretch, 1) = 0.5f;
        p.at(CheekSquint, 0) = p.at(CheekSquint, 1) = 0.5f; p.head_pitch = -6; p.head_roll = 3; p.head_yaw = -5; p.blink = 0.5f; break;
    case Reaction::Laugh: profile_pose("amused"); p.at(JawOpen, 0) += 0.3f * (0.5f + 0.5f * osc(5.0f));
        p.head_pitch += 3.0f * osc(5.0f); break;
    case Reaction::Gasp: profile_pose("surprised"); p.at(JawOpen, 0) += 0.2f; p.head_pitch += 3; break;
    case Reaction::Listen: profile_pose("listening"); p.head_pitch -= 4.0f * std::max(0.0f, osc(1.1f)); break;
    }
    Pose out;
    out.add(p, env);
    return out;
}

// ---- runtime state ----------------------------------------------------------------------------

struct FaceTarget {
    std::uint32_t index;
    Ch ch;
    std::uint8_t side;
    float scale{1.0f}; // share of the channel (ADR-1366 fallbacks drive several shapes)
};

// ADR-1366: ARKit faces have no nasolabial or platysma shape. Where a mesh lacks the channel's own
// target, it drives the ARKit shapes that make up the action, by these shares: the nasolabial
// fold deepens as the cheek lifts and the upper lip rises (zygomaticus minor, levator labii,
// FACS AU11), and the platysma draws the mouth corners and lower lip down and out (AU20 + AU25
// with a little AU15).
struct Fallback {
    Ch ch, from;
    float scale;
};
constexpr Fallback kFallbacks[] = {
    {Nasolabial, CheekSquint, 0.5f},     {Nasolabial, MouthUpperUp, 0.35f},  {Nasolabial, NoseSneer, 0.15f},
    {MouthPlatysma, MouthStretch, 0.6f}, {MouthPlatysma, MouthLowerDown, 0.4f}, {MouthPlatysma, MouthFrown, 0.3f},
};
struct ExprMesh {
    Entity mesh, holder;
    std::vector<FaceTarget> targets;
};

} // namespace

// The performer: emotion easing, idle motion and reactions, independent of any scene (ADR-2634).
// The Expression component and ExpressionPerformer both run it, so the Studio's Creator preview
// and characters in a game move the same way.
struct PerformerCore {
    bool seeded{false};
    std::uint32_t rng{1};
    float side{0};               // this face's asymmetry direction, +-0.5..1
    // emotion
    std::string parsed_text;
    float parsed_intensity{-1};
    std::vector<EmotionWeight> mix;
    Pose target, current;
    float since_change{0}, blend_time{0.35f};
    bool initialized{false};
    // idle
    float time{0}, breath_period{4.2f};
    float micro_wait{-1}, micro_time{-1}, micro_duration{0.5f};
    Pose micro;
    // reaction
    Reaction reaction{Reaction::None};
    std::string reaction_name;
    float reaction_time{0}, reaction_duration{0}, reaction_intensity{1};
};

struct ExpressionState {
    bool scanned{false};
    std::uint32_t rescan{0};
    Uuid model;
    std::vector<ExprMesh> meshes;
    PerformerCore core;
    float fade{0};
};

namespace {

void scan(Scene& scene, AnimationSystem& sys, Entity root, ExpressionState& st) {
    st.meshes.clear();
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity ch : scene.children(e)) stack.push_back(ch);
        const auto* mr = scene.world().get<scene::MeshRendererComponent>(e);
        if (!mr || mr->mesh_asset.is_nil()) continue;
        const auto ms = sys.set(mr->mesh_asset);
        if (!ms || mr->mesh_index >= ms->mesh_morphs.size()) continue;
        const auto& names = ms->mesh_morphs[mr->mesh_index].names;
        ExprMesh m;
        m.mesh = e;
        for (std::size_t c = 0; c < ChCount; ++c)
            for (int s = 0; s < (kChannels[c].sided ? 2 : 1); ++s) {
                const auto index_of = [&](Ch ch, int side) -> std::int64_t {
                    for (const std::string& want : target_names(ch, side))
                        for (std::uint32_t i = 0; i < names.size(); ++i)
                            if (names[i] == want) return i;
                    return -1;
                };
                if ((c == Nasolabial || c == MouthPlatysma) && index_of(static_cast<Ch>(c), s) < 0) {
                    for (const Fallback& f : kFallbacks)
                        if (f.ch == c)
                            if (const std::int64_t i = index_of(f.from, s); i >= 0)
                                m.targets.push_back({static_cast<std::uint32_t>(i), f.ch, static_cast<std::uint8_t>(s), f.scale});
                    continue;
                }
                bool found = false;
                for (const std::string& want : target_names(static_cast<Ch>(c), s)) {
                    for (std::uint32_t i = 0; i < names.size() && !found; ++i) {
                        if (names[i] != want) continue;
                        found = true;
                        const bool taken = std::any_of(m.targets.begin(), m.targets.end(), [&](const FaceTarget& t) { return t.index == i; });
                        if (!taken) m.targets.push_back({i, static_cast<Ch>(c), static_cast<std::uint8_t>(s)});
                    }
                    if (found) break;
                }
            }
        if (m.targets.empty()) continue;
        const auto* h = scene.world().get<scene::Hierarchy>(e);
        const Entity parent = h ? h->parent : Entity{};
        m.holder = e;
        if (!scene.world().has<MorphWeightsComponent>(e) && !parent.is_null() && scene.world().has<MorphWeightsComponent>(parent) &&
            !scene.world().has<scene::MeshRendererComponent>(parent))
            m.holder = parent;
        // Issue #38 (ADR-2416): the primitives of one glTF mesh are sibling entities that share
        // their parent's morph weights (the importer gives each primitive a child, and the
        // Animator's weight channels land on the parent). Driving each of them would add every
        // channel once per primitive (15 times on a MIMIC body, saturating the face), so a holder
        // already driven only gains the targets it does not have yet.
        if (const auto same = std::find_if(st.meshes.begin(), st.meshes.end(), [&](const ExprMesh& o) { return o.holder == m.holder; });
            same != st.meshes.end()) {
            for (const FaceTarget& t : m.targets)
                if (std::none_of(same->targets.begin(), same->targets.end(), [&](const FaceTarget& o) { return o.index == t.index && o.ch == t.ch; }))
                    same->targets.push_back(t);
            continue;
        }
        st.meshes.push_back(std::move(m));
    }
    const auto* a = scene.world().get<AnimatorComponent>(root);
    st.model = a ? a->model : Uuid{};
    st.scanned = true;
}

void resolve_emotion(std::string_view emotion, float intensity_in, PerformerCore& st) {
    const float intensity = std::clamp(finite_or(intensity_in, 1.0f), 0.0f, 2.0f);
    if (st.initialized && st.parsed_text == emotion && st.parsed_intensity == intensity) return;
    st.parsed_text = std::string(emotion);
    st.parsed_intensity = intensity;
    st.mix = parse_emotion(emotion);
    st.target = {};
    for (const EmotionWeight& w : st.mix)
        if (const ProfileDef* p = profile(w.name)) st.target.add(to_pose(*p), w.weight * intensity);
    st.since_change = 0;
}

// A brief micro expression: one of a few small, natural movements.
Pose pick_micro(std::uint32_t& rng) {
    Pose p;
    const auto both = [&](Ch c, float v) { p.at(c, 0) = p.at(c, 1) = v; };
    switch (next(rng) % 5u) {
    case 0: both(BrowOuterUp, 0.2f); both(BrowInnerUp, 0.15f); break;
    case 1: both(EyeSquint, 0.15f); both(CheekSquint, 0.1f); break;
    case 2: both(MouthPress, 0.2f); break;
    case 3: p.at(MouthSmile, next(rng) % 2u) = 0.15f; break;
    default: both(NoseSneer, 0.12f); both(BrowDown, 0.1f); break;
    }
    return p;
}

void seed_core(PerformerCore& st, std::uint32_t seed) {
    if (st.seeded) return;
    st.rng = seed;
    st.rng = st.rng * 2246822519u + 3u;
    // Half to full strength towards a random side: a direction near zero would make the
    // Asymmetry slider do nothing on that face.
    const float u = uniform(st.rng) * 2.0f - 1.0f;
    st.side = (u < 0.0f ? -1.0f : 1.0f) * (0.5f + 0.5f * std::abs(u));
    st.breath_period = 3.6f + uniform(st.rng) * 1.4f;
    st.seeded = true;
}

// The clock and the playing reaction advance even while the layer is faded out.
void advance_core(PerformerCore& st, float dt) {
    st.time += dt;
    if (st.reaction != Reaction::None) {
        st.reaction_time += dt;
        if (st.reaction_time >= st.reaction_duration) {
            st.reaction = Reaction::None;
            st.reaction_name.clear();
        }
    }
}

// The pose this frame: the emotion eased over blend_time, idle motion, then the reaction.
Pose perform_core(PerformerCore& st, std::string_view emotion, float intensity, float blend_time, bool idle_motion, float dt) {
    resolve_emotion(emotion, intensity, st);
    st.blend_time = std::clamp(finite_or(blend_time, 0.35f), 0.0f, 5.0f);
    if (!st.initialized) {
        st.current = st.target;
        st.since_change = st.blend_time;
        st.initialized = true;
    } else {
        const float k = st.blend_time <= 0 || dt <= 0 ? (dt > 0 || st.blend_time <= 0 ? 1.0f : 0.0f)
                                                      : 1.0f - std::exp(-dt * 3.0f / st.blend_time);
        st.current.approach(st.target, k);
        st.since_change += dt;
    }
    Pose pose = st.current;

    // ---- idle: breathing and micro expressions ----
    if (idle_motion) {
        const float br = std::sin(2.0f * kPi * st.time / st.breath_period);
        for (int s = 0; s < 2; ++s) {
            pose.at(BrowInnerUp, s) += 0.025f * (0.5f + 0.5f * br);
            pose.at(NoseSneer, s) += 0.02f * std::max(0.0f, br);
        }
        pose.head_pitch += 0.6f * br;
        if (st.micro_wait < 0) st.micro_wait = 4.0f + uniform(st.rng) * 6.0f;
        if (st.micro_time >= 0) {
            st.micro_time += dt;
            const float u = st.micro_time / st.micro_duration;
            if (u >= 1) st.micro_time = -1;
            else pose.add(st.micro, std::sin(kPi * u));
        } else {
            st.micro_wait -= dt;
            if (st.micro_wait <= 0) {
                st.micro = pick_micro(st.rng);
                st.micro_duration = 0.35f + uniform(st.rng) * 0.3f;
                st.micro_time = 0;
                st.micro_wait = 4.0f + uniform(st.rng) * 6.0f;
            }
        }
    }

    // ---- reaction over the emotion ----
    if (st.reaction != Reaction::None)
        pose.add(reaction_pose(st.reaction, st.reaction_time, st.reaction_duration), st.reaction_intensity);
    return pose;
}

bool start_reaction(PerformerCore& st, std::string_view reaction, float intensity, float duration) {
    const ReactionDef* d = reaction_def(reaction);
    if (!d) return false;
    st.reaction = d->id;
    st.reaction_name = std::string(d->name);
    st.reaction_time = 0;
    st.reaction_duration = duration > 0 && std::isfinite(duration) ? std::min(duration, 30.0f) : d->duration;
    st.reaction_intensity = std::isfinite(intensity) ? std::clamp(intensity, 0.0f, 2.0f) : 1.0f;
    return true;
}

} // namespace

// ---- models ------------------------------------------------------------------------------------

const std::vector<std::string_view>& emotion_names() {
    static const std::vector<std::string_view> names = [] {
        std::vector<std::string_view> r;
        for (const ProfileDef& p : profiles()) r.push_back(p.name);
        return r;
    }();
    return names;
}

std::string_view canonical_emotion(std::string_view name) {
    const std::string n = lower(name);
    for (const ProfileDef& p : profiles())
        if (p.name == n) return p.name;
    for (const auto& [syn, canon] : kSynonyms)
        if (syn == n) return canon;
    return {};
}

std::vector<EmotionWeight> parse_emotion(std::string_view text) {
    std::vector<EmotionWeight> out;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && !std::isalpha(static_cast<unsigned char>(text[i]))) ++i;
        const std::size_t a = i;
        while (i < text.size() && (std::isalpha(static_cast<unsigned char>(text[i])) || text[i] == '_')) ++i;
        if (a == i) break;
        const std::string_view name = text.substr(a, i - a);
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == ':' || text[i] == '=')) ++i;
        float w = 1.0f;
        if (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) || text[i] == '.')) {
            const char* b = text.data() + i;
            const char* e = text.data() + text.size();
            float v = 1.0f;
            const auto [p, ec] = std::from_chars(b, e, v);
            if (ec == std::errc{}) {
                w = std::isfinite(v) ? std::clamp(v, 0.0f, 2.0f) : 1.0f;
                i = static_cast<std::size_t>(p - text.data());
            } else {
                ++i;
            }
        }
        const std::string_view canon = canonical_emotion(name);
        if (canon.empty() || w <= 0) continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const EmotionWeight& x) { return x.name == canon; });
        if (it != out.end()) it->weight = std::min(2.0f, it->weight + w);
        else out.push_back({std::string(canon), w});
    }
    return out;
}

const std::vector<std::string_view>& reaction_names() {
    static const std::vector<std::string_view> names = [] {
        std::vector<std::string_view> r;
        for (const ReactionDef& d : kReactions) r.push_back(d.name);
        return r;
    }();
    return names;
}

float emotion_shape(std::string_view emotion, std::string_view shape) {
    const ProfileDef* p = profile(canonical_emotion(emotion));
    if (!p) return 0.0f;
    Pose pose = to_pose(*p);
    for (std::size_t c = 0; c < ChCount; ++c)
        for (int s = 0; s < (kChannels[c].sided ? 2 : 1); ++s)
            for (const std::string& n : target_names(static_cast<Ch>(c), s))
                if (n == shape) return pose.at(static_cast<Ch>(c), s);
    return 0.0f;
}

// ---- runtime -----------------------------------------------------------------------------------

void register_expression_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<ExpressionComponent>("Expression", "Animation")
            .field(&ExpressionComponent::enabled, "enabled")
            .field(&ExpressionComponent::emotion, "emotion", {.tooltip = "happy, sad, angry, surprised, afraid, disgusted, contempt, thinking, confused, worried, determined, tired, shy, listening, skeptical; or a mix: \"happy 0.6, surprised 0.3\""})
            .field(&ExpressionComponent::intensity, "intensity", {.min = 0, .max = 2, .speed = 0.01f})
            .field(&ExpressionComponent::blend_time, "blend_time", {.min = 0, .max = 5, .speed = 0.01f, .tooltip = "seconds to settle into a new emotion"})
            .field(&ExpressionComponent::asymmetry, "asymmetry", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Left/right difference"})
            .field(&ExpressionComponent::idle_motion, "idle_motion", {.tooltip = "Breathing and micro expressions"})
            .field(&ExpressionComponent::speech_mouth, "speech_mouth", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of the emotion's mouth kept while speaking"})
            .field(&ExpressionComponent::head, "head", {.tooltip = "Pose the head (needs Eyes)"})
            .field(&ExpressionComponent::gaze, "gaze", {.tooltip = "Steer the Eyes: rest direction, lids, blink rate"})
            .field(&ExpressionComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&ExpressionComponent::seed, "seed", {.tooltip = "Random seed (0 = from the entity)"})
            .commit();
    });
}

ExpressionStats apply_expressions(Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame) {
    ExpressionStats stats;
    ecs::World& world = scene.world();
    std::vector<Entity> missing, orphans;
    world.each<ExpressionComponent>([&](Entity e, ExpressionComponent&) {
        if (!world.has<ExpressionState>(e)) missing.push_back(e);
    });
    world.each_excluding<ExpressionState>(ecs::World::Exclude<ExpressionComponent>{}, [&](Entity e, ExpressionState&) { orphans.push_back(e); });
    for (const Entity e : missing) world.add<ExpressionState>(e);
    for (const Entity e : orphans) world.remove<ExpressionState>(e);
    if (!std::isfinite(dt) || dt < 0) dt = 0;

    std::vector<std::pair<Entity, std::vector<float>>> add_weights;
    world.each<ExpressionComponent, ExpressionState>([&](Entity e, ExpressionComponent&, ExpressionState& st) {
        ++st.rescan;
        const auto* a = world.get<AnimatorComponent>(e);
        const bool model_changed = a && a->model != st.model;
        if (!st.scanned || model_changed || (st.meshes.empty() && st.rescan % 10 == 0) || st.rescan >= 120) {
            st.rescan = 1;
            scan(scene, sys, e, st);
        }
        for (const ExprMesh& m : st.meshes)
            if (!world.has<MorphWeightsComponent>(m.holder)) {
                std::vector<float> defaults;
                if (const auto* mr = world.get<scene::MeshRendererComponent>(m.mesh); mr && !mr->mesh_asset.is_nil())
                    if (const auto ms = sys.set(mr->mesh_asset); ms && mr->mesh_index < ms->mesh_morphs.size())
                        defaults = ms->mesh_morphs[mr->mesh_index].defaults;
                add_weights.emplace_back(m.holder, std::move(defaults));
            }
    });
    for (auto& [h, w] : add_weights)
        if (!world.has<MorphWeightsComponent>(h)) world.add<MorphWeightsComponent>(h).weights = std::move(w);
    std::vector<Entity> holders;
    world.each<ExpressionComponent, ExpressionState>([&](Entity, ExpressionComponent&, ExpressionState& st) {
        for (const ExprMesh& m : st.meshes)
            if (!world.has<FaceChannelsState>(m.holder)) holders.push_back(m.holder);
    });
    for (const Entity h : holders) ensure_face_channels(world, h);

    struct Bias {
        Entity e;
        EyeBias bias;
    };
    std::vector<Bias> biases;
    world.each<ExpressionComponent, ExpressionState>([&](Entity e, ExpressionComponent& c, ExpressionState& st) {
        seed_core(st.core, c.seed ? c.seed : static_cast<std::uint32_t>(UuidHash{}(scene.uuid(e)) | 1u));
        const float target_fade = c.enabled ? std::clamp(sys.detail(scene, e), 0.0f, 1.0f) : 0.0f;
        st.fade = dt > 0 && target_fade < 1.0f && target_fade > 0.0f ? target_fade
                  : dt > 0                                           ? st.fade + (target_fade - st.fade) * (1.0f - std::exp(-dt / 0.1f))
                                                                     : target_fade;
        advance_core(st.core, dt);
        if (target_fade <= 0.0f && st.fade < 1e-3f) {
            st.fade = 0;
            return; // the face channels hand the weights back
        }
        ++stats.characters;

        if (st.core.reaction != Reaction::None) ++stats.reactions;
        Pose pose = perform_core(st.core, c.emotion, c.intensity, c.blend_time, c.idle_motion, dt);

        const float blend = clamp01(c.weight) * st.fade;
        const float asym = clamp01(c.asymmetry) * 0.5f * st.core.side;
        const float speech = clamp01(c.speech_mouth);
        for (const ExprMesh& m : st.meshes) {
            for (const FaceTarget& t : m.targets) {
                float v = pose.at(t.ch, t.side) * t.scale;
                if (kChannels[t.ch].sided && t.ch != MouthSide) v *= t.side == 0 ? 1.0f + asym : 1.0f - asym;
                v = clamp01(v) * blend;
                if (v <= 0.0f) continue;
                const FaceChannel ch = face_channel(world, m.holder, t.index, frame);
                if (!ch) continue;
                *ch.weight = clamp01(*ch.weight + v);
                if (kChannels[t.ch].mouth) *ch.keep = clamp01(*ch.keep + v * speech);
                ++stats.weights;
            }
        }

        if (c.gaze || c.head) {
            EyeBias b;
            if (c.gaze) {
                b.pitch = pose.eye_pitch * blend;
                b.yaw = pose.eye_yaw * blend;
                b.lid = clamp01(pose.lid) * blend;
                b.blink_rate = std::clamp(1.0f + pose.blink * blend, 0.1f, 4.0f);
                b.wander = std::clamp(1.0f + pose.wander * blend, 0.0f, 4.0f);
                b.aversion = std::clamp(1.0f + pose.aversion * blend, 0.0f, 4.0f);
            }
            if (c.head) {
                b.head_pitch = pose.head_pitch * blend;
                b.head_yaw = pose.head_yaw * blend;
                b.head_roll = pose.head_roll * blend;
            }
            biases.push_back({e, b});
        }
    });
    for (const Bias& b : biases) set_eye_bias(scene, b.e, b.bias, frame);
    return stats;
}


// ---- performer ---------------------------------------------------------------------------------

struct ExpressionPerformer::Impl {
    PerformerCore core;
    // Name -> (channel, side, share) targets, resolved once per names list.
    std::vector<std::string> names;
    std::vector<std::vector<std::pair<std::uint16_t, float>>> targets; // per name: face index, share
};

ExpressionPerformer::ExpressionPerformer(std::uint32_t seed) : impl_(std::make_unique<Impl>()) { seed_core(impl_->core, seed); }
ExpressionPerformer::~ExpressionPerformer() = default;
ExpressionPerformer::ExpressionPerformer(ExpressionPerformer&&) noexcept = default;
ExpressionPerformer& ExpressionPerformer::operator=(ExpressionPerformer&&) noexcept = default;

bool ExpressionPerformer::react(std::string_view r, float k, float duration) { return start_reaction(impl_->core, r, k, duration); }
std::string_view ExpressionPerformer::reaction() const noexcept { return impl_->core.reaction_name; }

ExpressionPerformerFrame ExpressionPerformer::step(float dt, std::span<const std::string_view> names) {
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    Impl& m = *impl_;
    // The same target resolution the component does on a mesh's morph names (fallbacks included).
    bool same = m.names.size() == names.size();
    for (std::size_t i = 0; same && i < names.size(); ++i) same = m.names[i] == names[i];
    if (!same) {
        m.names.assign(names.begin(), names.end());
        m.targets.assign(names.size(), {});
        const auto index_of = [&](Ch ch, int side) -> std::int64_t {
            for (const std::string& want : target_names(ch, side))
                for (std::size_t i = 0; i < names.size(); ++i)
                    if (names[i] == want) return std::int64_t(i);
            return -1;
        };
        std::vector<bool> taken(names.size(), false);
        for (std::size_t c = 0; c < ChCount; ++c)
            for (int sd = 0; sd < (kChannels[c].sided ? 2 : 1); ++sd) {
                const auto face = std::uint16_t(c * 2 + std::size_t(sd));
                if ((c == Nasolabial || c == MouthPlatysma) && index_of(static_cast<Ch>(c), sd) < 0) {
                    for (const Fallback& f : kFallbacks)
                        if (f.ch == c)
                            if (const std::int64_t i = index_of(f.from, sd); i >= 0) m.targets[std::size_t(i)].push_back({face, f.scale});
                    continue;
                }
                const std::int64_t i = index_of(static_cast<Ch>(c), sd);
                if (i >= 0 && !taken[std::size_t(i)]) {
                    taken[std::size_t(i)] = true;
                    m.targets[std::size_t(i)].push_back({face, 1.0f});
                }
            }
    }
    advance_core(m.core, dt);
    const Pose pose = perform_core(m.core, emotion, intensity, blend_time, idle_motion, dt);
    ExpressionPerformerFrame f;
    f.weights.assign(names.size(), 0.0f);
    const float asym = clamp01(asymmetry) * 0.5f * m.core.side;
    for (std::size_t i = 0; i < names.size(); ++i) {
        float sum = 0;
        for (const auto& [face, share] : m.targets[i]) {
            const Ch ch = static_cast<Ch>(face / 2);
            const int side = face % 2;
            float v = pose.face[face] * share;
            if (kChannels[ch].sided && ch != MouthSide) v *= side == 0 ? 1.0f + asym : 1.0f - asym;
            sum += clamp01(v);
        }
        f.weights[i] = clamp01(sum);
    }
    f.head_pitch = pose.head_pitch;
    f.head_yaw = pose.head_yaw;
    f.head_roll = pose.head_roll;
    f.eye_pitch = pose.eye_pitch;
    f.eye_yaw = pose.eye_yaw;
    f.lid = clamp01(pose.lid);
    f.blink_rate = std::clamp(1.0f + pose.blink, 0.1f, 4.0f);
    f.wander = std::clamp(1.0f + pose.wander, 0.0f, 4.0f);
    return f;
}

bool set_emotion(Scene& scene, Entity e, std::string_view emotion, float intensity) {
    if (!scene.world().alive(e)) return false;
    auto* c = scene.world().get<ExpressionComponent>(e);
    if (!c) return false;
    c->emotion = std::string(emotion);
    if (intensity >= 0 && std::isfinite(intensity)) c->intensity = std::min(intensity, 2.0f);
    return true;
}

bool react(Scene& scene, Entity e, std::string_view reaction, float intensity, float duration) {
    if (!scene.world().alive(e) || !scene.world().has<ExpressionComponent>(e)) return false;
    if (!reaction_def(reaction)) return false;
    if (!scene.world().has<ExpressionState>(e)) scene.world().add<ExpressionState>(e);
    return start_reaction(scene.world().get<ExpressionState>(e)->core, reaction, intensity, duration);
}

ExpressionStatus expression_status(Scene& scene, Entity e) {
    ExpressionStatus s;
    if (!scene.world().alive(e)) return s;
    const auto* c = scene.world().get<ExpressionComponent>(e);
    if (!c) return s;
    s.emotion = c->emotion;
    const auto mix = parse_emotion(c->emotion);
    s.dominant = "neutral";
    float best = 0;
    for (const EmotionWeight& w : mix)
        if (w.weight > best) {
            best = w.weight;
            s.dominant = w.name;
        }
    const auto* st = scene.world().get<ExpressionState>(e);
    if (!st) return s;
    s.active = c->enabled && st->scanned && st->fade > 0;
    const PerformerCore& core = st->core;
    s.settle = core.blend_time <= 0 ? 1.0f : clamp01(1.0f - std::exp(-core.since_change * 3.0f / core.blend_time));
    s.reaction = core.reaction_name;
    s.meshes = static_cast<std::uint32_t>(st->meshes.size());
    return s;
}

} // namespace gamut::animation
