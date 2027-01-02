// SPDX-License-Identifier: Apache-2.0
// Eyes: blinking, saccadic gaze, lids and head-eye coordination (ADR-0362). See eyes.hpp.
#include "gamut/animation/eyes.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/animation/lipsync.hpp"
#include "face_channels.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <numbers>
#include <string_view>
#include <vector>

namespace gamut::animation {

using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDeg = kPi / 180.0f;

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
float normal(std::uint32_t& s) noexcept {
    const float u1 = std::max(uniform(s), 1e-7f), u2 = uniform(s);
    return std::sqrt(-2.0f * std::log(u1)) * std::cos(2.0f * kPi * u2);
}
// Log-normal sample with the given mean and log-space spread.
float lognormal(std::uint32_t& s, float mean, float sigma) noexcept {
    return mean * std::exp(sigma * normal(s) - 0.5f * sigma * sigma);
}

// Shortest rotation taking unit vector a to unit vector b.
Quat from_to(Vec3 a, Vec3 b) noexcept {
    const float d = math::dot(a, b);
    if (d < -0.99999f) {
        Vec3 axis = math::cross(Vec3{1, 0, 0}, a);
        if (math::length(axis) < 1e-4f) axis = math::cross(Vec3{0, 1, 0}, a);
        return Quat::axis_angle(axis, kPi);
    }
    const Vec3 c = math::cross(a, b);
    return math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

Vec3 position_of(const Scene& scene, Entity e) { return scene.world_matrix(e).transform_point({}); }
Quat rotation_of(const Scene& scene, Entity e) {
    if (e.is_null()) return {};
    Vec3 t, s;
    Quat r;
    math::decompose(scene.world_matrix(e), t, r, s);
    return math::normalize(r);
}

Entity find_named(Scene& scene, Entity root, std::string_view name) {
    if (name.empty() || root.is_null()) return {};
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        if (const auto* n = scene.world().get<scene::Name>(e); n && n->value == name && e != root) return e;
        for (const Entity c : scene.children(e)) stack.push_back(c);
    }
    return {};
}

// A joint we rotate: its rest frame (forward and up in its local space) and what we wrote.
struct EyeJoint {
    Entity e;
    Vec3 fwd{0, 0, 1}, up{0, 1, 0};
    bool written{false};
    Quat written_rotation{}, base{};
    bool posed{false}; // rest frame taken from the pose (no model); kept across rescans
    // The rotation the Animator left this frame (or our base when it did not rewrite it).
    Quat animated(const scene::Transform& t) const noexcept { return written && t.rotation == written_rotation ? base : t.rotation; }
};

// Face lids: target indices for each channel on one mesh.
// ADR-1366: the eight eyeLook channels, left eye then right, Up, Down, In, Out.
enum Lid : std::uint8_t {
    BlinkL, BlinkR, WideL, WideR,
    LookUpL, LookDownL, LookInL, LookOutL, LookUpR, LookDownR, LookInR, LookOutR,
    LidCount
};
constexpr std::uint8_t kFirstLook = LookUpL;
constexpr std::array<std::array<std::string_view, 3>, LidCount> kLidTargets{{
    {"eyeBlink_L", "eyeBlinkLeft", "EyeBlink_L"},
    {"eyeBlink_R", "eyeBlinkRight", "EyeBlink_R"},
    {"eyeWide_L", "eyeWideLeft", "EyeWide_L"},
    {"eyeWide_R", "eyeWideRight", "EyeWide_R"},
    {"eyeLookUp_L", "eyeLookUpLeft", "EyeLookUp_L"},
    {"eyeLookDown_L", "eyeLookDownLeft", "EyeLookDown_L"},
    {"eyeLookIn_L", "eyeLookInLeft", "EyeLookIn_L"},
    {"eyeLookOut_L", "eyeLookOutLeft", "EyeLookOut_L"},
    {"eyeLookUp_R", "eyeLookUpRight", "EyeLookUp_R"},
    {"eyeLookDown_R", "eyeLookDownRight", "EyeLookDown_R"},
    {"eyeLookIn_R", "eyeLookInRight", "EyeLookIn_R"},
    {"eyeLookOut_R", "eyeLookOutRight", "EyeLookOut_R"},
}};

struct LidMesh {
    Entity mesh, holder;
    std::vector<std::pair<std::uint32_t, std::uint8_t>> targets; // index -> Lid
};

struct Saccade {
    bool active{false};
    float time{0}, duration{0};
    Vec3 from, to; // world points
};

} // namespace

// Runtime state, not serialized.
struct EyesState {
    bool scanned{false};
    std::uint32_t rescan{0};
    Uuid model;
    EyeJoint eye[2], head, neck;
    std::vector<LidMesh> lids;
    bool look_targets{false}; // some face mesh has eyeLook* shapes (ADR-1366)
    float look_yaw[2]{}, look_pitch[2]{}; // each eye's gaze this frame, radians (+yaw = character's left)
    BlinkTimer blink;
    bool force_blink{false};
    bool seeded{false};
    std::uint32_t seeded_with{0}; // EyesComponent::seed at seeding (0: from the UUID)
    std::uint32_t rng{1};
    // gaze
    bool has_gaze{false};
    Vec3 gaze;
    Saccade saccade;
    std::uint32_t saccades{0};
    float glance_wait{0}, micro_wait{0}, attention_wait{0};
    float glance_yaw{0}, glance_pitch{0}, micro_yaw{0}, micro_pitch{0};
    bool force_saccade{false};
    // social gaze (ADR-0408)
    bool averted{false};
    float avert_wait{-1};     // seconds to the next look-away or look-back (< 0: not scheduled)
    float avert_yaw{0}, avert_pitch{0};
    std::uint32_t aversions{0};
    Entity attended;          // from attend_tag
    Entity focus_entity, focus_head;
    float head_yaw{0}, head_pitch{0};
    float lid_blink{0}, yaw{0}, pitch{0};
    float fade{0};
    EyeBias bias;           // from Expression this frame
    std::uint32_t bias_frame{0}, frame{0};
};

namespace {

// Rest frame of a joint from the model: +Z forward, +Y up in model space, into joint space.
bool rest_frame(const AnimationSet* set, std::string_view name, EyeJoint& j) {
    if (!set) return false;
    for (std::size_t i = 0; i < set->nodes.size(); ++i) {
        if (set->nodes[i].name != name || set->nodes[i].is_morph()) continue;
        Quat g{};
        for (std::int32_t n = static_cast<std::int32_t>(i); n >= 0 && static_cast<std::size_t>(n) < set->nodes.size();
             n = set->nodes[static_cast<std::size_t>(n)].parent)
            g = set->nodes[static_cast<std::size_t>(n)].rest.rotation * g;
        g = math::normalize(g);
        j.fwd = math::normalize(g.conjugate().rotate(Vec3{0, 0, 1}));
        j.up = math::normalize(g.conjugate().rotate(Vec3{0, 1, 0}));
        return true;
    }
    return false;
}

void release_joint(Scene& scene, EyeJoint& j) {
    if (j.written && !j.e.is_null() && scene.world().alive(j.e))
        if (auto* t = scene.world().get<scene::Transform>(j.e); t && t->rotation == j.written_rotation) t->rotation = j.base;
    j.written = false;
}

void release(Scene& scene, EyesState& st) {
    // Lid weights go back through the face channels once nothing writes them.
    for (EyeJoint* j : {&st.eye[0], &st.eye[1], &st.head, &st.neck}) release_joint(scene, *j);
}

void bind_joint(Scene& scene, Entity root, std::string_view name, const AnimationSet* set, EyeJoint& j) {
    const Entity e = find_named(scene, root, name);
    if (e != j.e) {
        release_joint(scene, j);
        j = EyeJoint{};
        j.e = e;
    }
    if (e.is_null()) return;
    if (!rest_frame(set, name, j)) {
        // No model: take the pose as rest, looking along the root's +Z. Only once per joint: on a
        // rescan the pose already carries this component's own turn, and re-reading it made the
        // gaze creep off its target every rescan.
        if (j.posed) return;
        j.posed = true;
        const Quat g = rotation_of(scene, root).conjugate() * rotation_of(scene, e);
        j.fwd = math::normalize(g.conjugate().rotate(Vec3{0, 0, 1}));
        j.up = math::normalize(g.conjugate().rotate(Vec3{0, 1, 0}));
    }
}

void scan(Scene& scene, AnimationSystem& sys, Entity root, const EyesComponent& c, EyesState& st) {
    std::shared_ptr<const AnimationSet> set;
    if (const auto* a = scene.world().get<AnimatorComponent>(root); a && !a->model.is_nil()) set = sys.set(a->model);
    bind_joint(scene, root, c.eye_left, set.get(), st.eye[0]);
    bind_joint(scene, root, c.eye_right, set.get(), st.eye[1]);
    bind_joint(scene, root, c.head_bone, set.get(), st.head);
    bind_joint(scene, root, c.neck_bone, set.get(), st.neck);
    st.lids.clear();
    st.look_targets = false;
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
        LidMesh m;
        m.mesh = e;
        for (std::uint32_t i = 0; i < names.size(); ++i)
            for (std::size_t l = 0; l < LidCount; ++l)
                for (const std::string_view n : kLidTargets[l])
                    if (names[i] == n) {
                        m.targets.emplace_back(i, static_cast<std::uint8_t>(l));
                        st.look_targets = st.look_targets || l >= kFirstLook;
                    }
        if (m.targets.empty()) continue;
        const auto* h = scene.world().get<scene::Hierarchy>(e);
        const Entity parent = h ? h->parent : Entity{};
        m.holder = e;
        if (!scene.world().has<MorphWeightsComponent>(e) && !parent.is_null() && scene.world().has<MorphWeightsComponent>(parent) &&
            !scene.world().has<scene::MeshRendererComponent>(parent))
            m.holder = parent;
        // Issue #38 (ADR-2416): sibling primitives of one glTF mesh share their parent's weights;
        // drive a shared holder once (see expression.cpp's scan).
        if (const auto same = std::find_if(st.lids.begin(), st.lids.end(), [&](const LidMesh& o) { return o.holder == m.holder; });
            same != st.lids.end()) {
            for (const auto& t : m.targets)
                if (std::find(same->targets.begin(), same->targets.end(), t) == same->targets.end()) same->targets.push_back(t);
            continue;
        }
        st.lids.push_back(std::move(m));
    }
    st.model = set ? scene.world().get<AnimatorComponent>(root)->model : Uuid{};
    st.scanned = true;
}

// Rotates joint `j` so the world rotation `q` is applied over its animated pose, scaled by `w`.
void turn_joint(Scene& scene, EyeJoint& j, Quat q) {
    auto* t = scene.world().get<scene::Transform>(j.e);
    if (!t) return;
    const Quat base = j.animated(*t);
    const Quat parent = rotation_of(scene, scene.parent(j.e));
    const Quat out = math::normalize(parent.conjugate() * q * parent * base);
    j.base = base;
    j.written_rotation = out;
    j.written = true;
    t->rotation = out;
}

// World frame of joint `j` in its animated pose (parent as it is now): forward, up, left.
struct Frame {
    Vec3 pos, fwd, up, left;
};
Frame frame_of(Scene& scene, const EyeJoint& j) {
    Frame f;
    const auto* t = scene.world().get<scene::Transform>(j.e);
    const Quat parent = rotation_of(scene, scene.parent(j.e));
    const Quat r = math::normalize(parent * (t ? j.animated(*t) : Quat{}));
    f.pos = position_of(scene, j.e);
    f.fwd = math::normalize(r.rotate(j.fwd));
    f.up = math::normalize(r.rotate(j.up));
    f.left = math::normalize(math::cross(f.up, f.fwd));
    return f;
}

void angles(const Frame& f, Vec3 d, float& yaw, float& pitch) noexcept {
    yaw = std::atan2(math::dot(d, f.left), math::dot(d, f.fwd));
    pitch = std::asin(std::clamp(math::dot(d, f.up), -1.0f, 1.0f));
}
Vec3 direction(const Frame& f, float yaw, float pitch) noexcept {
    return math::normalize((f.fwd * std::cos(yaw) + f.left * std::sin(yaw)) * std::cos(pitch) + f.up * std::sin(pitch));
}

float smooth(float current, float target, float tau, float dt) noexcept {
    if (!(tau > 0) || !(dt > 0)) return target;
    return current + (target - current) * (1.0f - std::exp(-dt / tau));
}

// Where the character wants to look this frame (world), before saccade dynamics.
// Social gaze aversion (ADR-0408): while attending to someone, alternate between holding their
// gaze and brief look-aways, so the share of time away matches `share`. Look-aways average about
// 1.1 s; the holds are as long as that share needs. Away is mostly down and to one side, up and
// aside when the emotion lifts the eyes (thinking). Returns true when the phase changed.
bool step_aversion(const EyesComponent&, EyesState& st, float dt, float share, const EyeBias& bias) {
    if (!(share > 0.0f)) {
        const bool was = st.averted;
        st.averted = false;
        st.avert_wait = -1;
        return was;
    }
    share = std::min(share, 0.9f);
    constexpr float kAway = 1.1f;
    const float hold = std::clamp(kAway * (1.0f - share) / share, 0.4f, 20.0f);
    if (st.avert_wait < 0) {
        st.averted = false; // a new partner is looked at first
        st.avert_wait = std::clamp(lognormal(st.rng, hold, 0.5f), 0.3f, 30.0f);
        return false;
    }
    st.avert_wait -= dt;
    if (st.avert_wait > 0) return false;
    st.averted = !st.averted;
    if (st.averted) {
        st.avert_wait = std::clamp(lognormal(st.rng, kAway, 0.45f), 0.35f, 4.0f);
        const float side = uniform(st.rng) < 0.5f ? -1.0f : 1.0f;
        st.avert_yaw = side * (9.0f + 13.0f * uniform(st.rng)) * kDeg;
        const bool up = finite_or(bias.pitch, 0.0f) > 3.0f && uniform(st.rng) < 0.8f;
        st.avert_pitch = (up ? (6.0f + 7.0f * uniform(st.rng)) : -(4.0f + 9.0f * uniform(st.rng))) * kDeg;
        ++st.aversions;
    } else {
        st.avert_wait = std::clamp(lognormal(st.rng, hold, 0.5f), 0.3f, 30.0f);
    }
    return true;
}

Vec3 fixation(Scene& scene, Entity root, const EyesComponent& c, EyesState& st, const Frame& view, float dt, const EyeBias& bias,
              bool speaking) {
    ecs::World& world = scene.world();
    // Explicit target, then the nearest attended entity in front.
    Entity focus = c.target.is_nil() ? Entity{} : scene.find(c.target);
    if (focus.is_null() && !c.attend_tag.empty()) {
        st.attention_wait -= dt;
        if (st.attention_wait <= 0 || (!st.attended.is_null() && !world.alive(st.attended))) {
            st.attention_wait = 0.25f;
            st.attended = {};
            float best = std::max(0.1f, finite_or(c.attention_range, 6.0f));
            for (const Entity e : gameplay::find_tagged(scene, c.attend_tag)) {
                if (e == root) continue;
                bool own = false;
                for (Entity p = e; !p.is_null(); p = scene.parent(p))
                    if (p == root) own = true;
                if (own) continue;
                const Vec3 d = position_of(scene, e) - view.pos;
                const float dist = math::length(d);
                if (dist >= best || dist < 1e-3f) continue;
                if (math::dot(d * (1.0f / dist), view.fwd) < -0.35f) continue; // behind (about 110 degrees)
                best = dist;
                st.attended = e;
            }
        }
        focus = st.attended;
    } else {
        st.attended = {};
    }
    if (focus != st.focus_entity) {
        st.focus_entity = focus;
        st.focus_head = find_named(scene, focus, "Head");
        st.force_saccade = true;
        st.averted = false;
        st.avert_wait = -1;
    }
    {
        const float base = focus.is_null() ? 0.0f : clamp01(speaking ? c.speaking_aversion : c.gaze_aversion);
        const float share = base * std::clamp(finite_or(bias.aversion, 1.0f), 0.0f, 4.0f);
        if (step_aversion(c, st, dt, share, bias)) st.force_saccade = true;
    }
    // Idle glances and fixation micro-saccades, both as angle offsets from the view.
    const float wander = finite_or(c.wander, 0.0f) * std::clamp(finite_or(bias.wander, 1.0f), 0.0f, 4.0f);
    if (wander > 0 && focus.is_null()) {
        st.glance_wait -= dt;
        if (st.glance_wait <= 0) {
            st.glance_wait = std::clamp(lognormal(st.rng, 2.4f, 0.6f), 0.6f, 8.0f);
            const float w = std::min(wander, 60.0f) * kDeg;
            if (uniform(st.rng) < 0.35f) st.glance_yaw = st.glance_pitch = 0; // back to straight ahead
            else {
                st.glance_yaw = (uniform(st.rng) * 2 - 1) * w;
                st.glance_pitch = (uniform(st.rng) * 0.7f - 0.4f) * w;
            }
            st.force_saccade = true;
        }
    } else {
        st.glance_yaw = st.glance_pitch = 0;
    }
    if (c.micro_saccades) {
        st.micro_wait -= dt;
        if (st.micro_wait <= 0) {
            st.micro_wait = std::clamp(lognormal(st.rng, 0.9f, 0.5f), 0.25f, 3.0f);
            st.micro_yaw = (uniform(st.rng) * 2 - 1) * 0.6f * kDeg;
            st.micro_pitch = (uniform(st.rng) * 2 - 1) * 0.4f * kDeg;
            st.force_saccade = true;
        }
    } else {
        st.micro_yaw = st.micro_pitch = 0;
    }
    Vec3 point;
    float distance = 3.0f;
    if (!focus.is_null()) {
        point = position_of(scene, st.focus_head.is_null() ? focus : st.focus_head);
        distance = std::max(0.05f, math::length(point - view.pos));
    }
    // The root's frame for idle looks keeps glances level while the head bobs.
    const Quat rr = rotation_of(scene, root);
    Frame body = view;
    body.fwd = math::normalize(rr.rotate(Vec3{0, 0, 1}));
    body.up = math::normalize(rr.rotate(Vec3{0, 1, 0}));
    body.left = math::normalize(math::cross(body.up, body.fwd));
    float yaw = st.glance_yaw, pitch = st.glance_pitch;
    if (!focus.is_null()) {
        angles(body, math::normalize(point - view.pos), yaw, pitch);
        if (st.averted) {
            yaw += st.avert_yaw;
            pitch += st.avert_pitch;
        }
    }
    // Emotion: a sad character looks down, a thinking one up and aside; less so at a target.
    const float hold = focus.is_null() ? 1.0f : 0.4f;
    yaw += st.micro_yaw + finite_or(bias.yaw, 0.0f) * kDeg * hold;
    pitch += st.micro_pitch + finite_or(bias.pitch, 0.0f) * kDeg * hold;
    return view.pos + direction(body, yaw, pitch) * distance;
}

void write_lids(Scene& scene, const EyesComponent& c, EyesState& st, const std::array<float, LidCount>& v, float blend,
                std::uint32_t frame, EyesStats& stats, bool looks) {
    for (LidMesh& m : st.lids) {
        for (const auto& [index, lid] : m.targets) {
            if (lid >= kFirstLook && !looks) continue; // eyeLook* is left to other layers unless look_shapes
            const FaceChannel ch = face_channel(scene.world(), m.holder, index, frame);
            if (!ch) continue;
            float& out = *ch.weight;
            const float value = v[lid];
            if (lid == BlinkL || lid == BlinkR) {
                if (c.own_blinks) {
                    // Replace the animated blink; keep what the Expression layer added (tired lids).
                    const float added = std::max(0.0f, out - ch.base);
                    out += (clamp01(value + added * (1.0f - value)) - out) * blend;
                } else {
                    out = std::max(out, value * blend);
                }
            } else {
                out = clamp01(out + value * blend);
            }
            ++stats.weights;
        }
    }
}

} // namespace

float blink_profile(float u) noexcept {
    if (!(u > 0) || !(u < 1)) return 0.0f;
    if (u < 0.3f) return std::sin(u / 0.3f * kPi * 0.5f); // fast close
    if (u < 0.4f) return 1.0f;                               // lids meet
    const float s = (u - 0.4f) / 0.6f;                        // slower open
    return 1.0f - s * s * (3.0f - 2.0f * s);
}

float saccade_duration(float amplitude_degrees) noexcept {
    const float a = std::isfinite(amplitude_degrees) ? std::max(0.0f, amplitude_degrees) : 0.0f;
    return std::clamp(0.021f + 0.0022f * a, 0.02f, 0.25f);
}

float minimum_jerk(float u) noexcept {
    const float x = clamp01(u);
    return x * x * x * (10.0f - 15.0f * x + 6.0f * x * x);
}

float step_blink(BlinkTimer& t, const EyesComponent& c, float dt, bool force, float rate_scale) noexcept {
    if (!c.blink) {
        t.phase = -1;
        return 0.0f;
    }
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    const float rate = finite_or(c.blink_rate, 17.0f) * std::clamp(finite_or(rate_scale, 1.0f), 0.1f, 10.0f);
    const float mean = 60.0f / std::clamp(rate, 0.5f, 120.0f);
    auto schedule = [&] { t.wait = std::max(0.45f, lognormal(t.rng, mean, 0.55f)); };
    auto start = [&](float into) {
        t.phase = into;
        t.duration = std::clamp(finite_or(c.blink_duration, 0.24f), 0.05f, 2.0f) * (0.8f + 0.45f * uniform(t.rng));
        const bool partial = !t.chained && uniform(t.rng) < clamp01(c.partial_blinks);
        t.amount = partial ? 0.4f + 0.4f * uniform(t.rng) : 1.0f;
        t.again = !t.chained && uniform(t.rng) < clamp01(c.double_blinks);
        ++t.count;
    };
    if (t.wait < 0 && t.phase < 0) {
        schedule();
        t.wait *= uniform(t.rng); // first blink somewhere in the first interval
    }
    if (t.phase >= 0) {
        t.phase += dt;
        if (t.phase >= t.duration) {
            t.phase = -1;
            t.chained = false;
            if (t.again) {
                t.again = false;
                t.chained = true;
                t.wait = 0.04f + 0.06f * uniform(t.rng);
            } else {
                schedule();
            }
        }
    } else {
        t.wait -= dt;
        if (t.wait <= 0 || force) start(t.wait <= 0 ? std::min(-t.wait, 0.02f) : 0.0f);
    }
    return t.phase >= 0 ? t.amount * blink_profile(t.phase / t.duration) : 0.0f;
}


// ---- gaze performer ----------------------------------------------------------------------------

GazePerformer::GazePerformer(std::uint32_t seed) {
    rng_ = seed ? seed : 1u;
    blink_.rng = rng_ * 2654435761u + 1u;
}

void GazePerformer::look_at(float yaw_degrees, float pitch_degrees) noexcept {
    const float y = finite_or(yaw_degrees, 0.0f), p = finite_or(pitch_degrees, 0.0f);
    if (!has_target_ || std::abs(y - target_yaw_) > 2.0f || std::abs(p - target_pitch_) > 2.0f) force_saccade_ = true;
    has_target_ = true;
    target_yaw_ = y;
    target_pitch_ = p;
}

void GazePerformer::clear_target() noexcept {
    if (has_target_) force_saccade_ = true;
    has_target_ = false;
}

GazePerformerFrame GazePerformer::step(float dt, const EyeBias& bias) {
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    const EyesComponent& c = settings;
    GazePerformerFrame out;
    // Where the eyes want to be: the target or an idle glance, plus micro-saccades and the
    // emotion's steer (as fixation() does, in degrees).
    const float wander = finite_or(c.wander, 0.0f) * std::clamp(finite_or(bias.wander, 1.0f), 0.0f, 4.0f);
    if (c.look && wander > 0 && !has_target_) {
        glance_wait_ -= dt;
        if (glance_wait_ <= 0) {
            glance_wait_ = std::clamp(lognormal(rng_, 2.4f, 0.6f), 0.6f, 8.0f);
            const float w = std::min(wander, 60.0f);
            if (uniform(rng_) < 0.35f) glance_yaw_ = glance_pitch_ = 0;
            else {
                glance_yaw_ = (uniform(rng_) * 2 - 1) * w;
                glance_pitch_ = (uniform(rng_) * 0.7f - 0.4f) * w;
            }
            force_saccade_ = true;
        }
    } else {
        glance_yaw_ = glance_pitch_ = 0;
    }
    if (c.look && c.micro_saccades) {
        micro_wait_ -= dt;
        if (micro_wait_ <= 0) {
            micro_wait_ = std::clamp(lognormal(rng_, 0.9f, 0.5f), 0.25f, 3.0f);
            micro_yaw_ = (uniform(rng_) * 2 - 1) * 0.6f;
            micro_pitch_ = (uniform(rng_) * 2 - 1) * 0.4f;
            force_saccade_ = true;
        }
    } else {
        micro_yaw_ = micro_pitch_ = 0;
    }
    const float hold = has_target_ ? 0.4f : 1.0f;
    float want_yaw = (has_target_ ? target_yaw_ : glance_yaw_) + micro_yaw_ + finite_or(bias.yaw, 0.0f) * hold;
    float want_pitch = (has_target_ ? target_pitch_ : glance_pitch_) + micro_pitch_ + finite_or(bias.pitch, 0.0f) * hold;
    if (!c.look) want_yaw = want_pitch = 0;
    if (!started_) {
        yaw_ = want_yaw, pitch_ = want_pitch;
        started_ = true;
    }
    if (in_saccade_) {
        sac_time_ += dt;
        const float u = sac_duration_ > 0 ? sac_time_ / sac_duration_ : 1.0f;
        const float s = minimum_jerk(u);
        yaw_ = sac_from_yaw_ + (sac_to_yaw_ - sac_from_yaw_) * s;
        pitch_ = sac_from_pitch_ + (sac_to_pitch_ - sac_from_pitch_) * s;
        if (u >= 1) in_saccade_ = false;
    } else {
        const float amp = std::hypot(want_yaw - yaw_, want_pitch - pitch_);
        if (amp > 2.0f || (force_saccade_ && amp > 0.2f)) {
            in_saccade_ = true;
            sac_time_ = 0;
            sac_duration_ = saccade_duration(amp);
            sac_from_yaw_ = yaw_, sac_from_pitch_ = pitch_, sac_to_yaw_ = want_yaw, sac_to_pitch_ = want_pitch;
            ++saccades_;
            if (amp > 20.0f && uniform(rng_) < clamp01(c.gaze_blinks)) force_blink_ = true;
        } else {
            const float k = dt > 0 ? 1.0f - std::exp(-dt / 0.08f) : 1.0f; // smooth pursuit
            yaw_ += (want_yaw - yaw_) * k;
            pitch_ += (want_pitch - pitch_) * k;
        }
    }
    force_saccade_ = false;

    // The head takes head_follow of the fixation, more slowly; the eyes keep the rest.
    const float k = clamp01(c.head_follow);
    head_yaw_ = smooth(head_yaw_, std::clamp(want_yaw * k, -60.0f, 60.0f), c.head_speed, dt);
    head_pitch_ = smooth(head_pitch_, std::clamp(want_pitch * k, -30.0f, 30.0f), c.head_speed, dt);
    const float yl = std::clamp(finite_or(c.eye_yaw_limit, 32.0f), 0.0f, 60.0f);
    const float pl = std::clamp(finite_or(c.eye_pitch_limit, 24.0f), 0.0f, 60.0f);
    out.yaw = std::clamp(yaw_ - head_yaw_, -yl, yl);
    out.pitch = std::clamp(pitch_ - head_pitch_, -pl, pl);
    out.head_yaw = head_yaw_ + finite_or(bias.head_yaw, 0.0f);
    out.head_pitch = head_pitch_ + finite_or(bias.head_pitch, 0.0f);
    out.saccade = in_saccade_;

    out.blink = step_blink(blink_, c, dt, force_blink_, bias.blink_rate);
    force_blink_ = false;
    const float down = std::max(0.0f, -out.pitch / std::max(1.0f, pl)), up = std::max(0.0f, out.pitch / std::max(1.0f, pl));
    const float follow = c.look_shapes ? 0.0f : clamp01(c.lids_follow);
    out.lid = clamp01(follow * down * 0.35f + std::max(0.0f, finite_or(bias.lid, 0.0f)));
    out.wide = clamp01(follow * up * 0.4f * (1.0f - out.blink));
    const float upd = std::max(1.0f, finite_or(c.look_up_degrees, 22.0f));
    const float dnd = std::max(1.0f, finite_or(c.look_down_degrees, 25.0f));
    const float sdd = std::max(1.0f, finite_or(c.look_side_degrees, 28.0f));
    for (std::size_t e = 0; e < 2; ++e) {
        const float left = clamp01(out.yaw / sdd), right = clamp01(-out.yaw / sdd);
        out.look[e * 4 + 0] = clamp01(-out.pitch / dnd);  // Down
        out.look[e * 4 + 1] = e == 0 ? right : left;       // In (left eye turns in to the right)
        out.look[e * 4 + 2] = e == 0 ? left : right;       // Out
        out.look[e * 4 + 3] = clamp01(out.pitch / upd);    // Up
    }
    return out;
}

void register_eyes_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<EyesComponent>("Eyes", "Animation")
            .field(&EyesComponent::enabled, "enabled")
            .field(&EyesComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Blend over the animated eyes, head and lids"})
            .field(&EyesComponent::blink, "blink")
            .field(&EyesComponent::blink_rate, "blink_rate", {.min = 0.5f, .max = 120, .speed = 0.1f, .tooltip = "Mean blinks per minute"})
            .field(&EyesComponent::blink_duration, "blink_duration", {.min = 0.05f, .max = 2, .speed = 0.005f, .tooltip = "seconds per blink"})
            .field(&EyesComponent::partial_blinks, "partial_blinks", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of blinks that close part way"})
            .field(&EyesComponent::double_blinks, "double_blinks", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of blinks followed by a second"})
            .field(&EyesComponent::gaze_blinks, "gaze_blinks", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Chance of a blink with a large gaze shift"})
            .field(&EyesComponent::own_blinks, "own_blinks", {.tooltip = "Replace animated blinks (off: keep the larger)"})
            .field(&EyesComponent::look, "look")
            .field(&EyesComponent::target, "target", {.tooltip = "Entity to look at; empty = attend_tag, then idle glances", .hint = "entity"})
            .field(&EyesComponent::attend_tag, "attend_tag", {.tooltip = "Look at the nearest entity with this tag (e.g. Player)"})
            .field(&EyesComponent::attention_range, "attention_range", {.min = 0.1f, .max = 100, .speed = 0.05f, .tooltip = "metres"})
            .field(&EyesComponent::wander, "wander", {.min = 0, .max = 60, .speed = 0.1f, .tooltip = "Degrees of idle glances (0 = none)"})
            .field(&EyesComponent::micro_saccades, "micro_saccades")
            .field(&EyesComponent::eye_yaw_limit, "eye_yaw_limit", {.min = 0, .max = 60, .speed = 0.1f, .tooltip = "degrees"})
            .field(&EyesComponent::eye_pitch_limit, "eye_pitch_limit", {.min = 0, .max = 60, .speed = 0.1f, .tooltip = "degrees"})
            .field(&EyesComponent::head_follow, "head_follow", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of the gaze turn taken by neck and head"})
            .field(&EyesComponent::head_speed, "head_speed", {.min = 0, .max = 3, .speed = 0.01f, .tooltip = "seconds for the head to settle"})
            .field(&EyesComponent::lids_follow, "lids_follow", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Eyelids follow vertical gaze"})
            .field(&EyesComponent::look_shapes, "look_shapes", {.tooltip = "Aim the eyes with eyeLook* blend shapes, not the eye joints (MIMIC)"})
            .field(&EyesComponent::look_up_degrees, "look_up_degrees", {.min = 1, .max = 60, .speed = 0.1f, .tooltip = "Eyeball turn of eyeLookUp at 1"})
            .field(&EyesComponent::look_down_degrees, "look_down_degrees", {.min = 1, .max = 60, .speed = 0.1f, .tooltip = "Eyeball turn of eyeLookDown at 1"})
            .field(&EyesComponent::look_side_degrees, "look_side_degrees", {.min = 1, .max = 60, .speed = 0.1f, .tooltip = "Eyeball turn of eyeLookIn/Out at 1"})
            .field(&EyesComponent::gaze_aversion, "gaze_aversion",
                   {.min = 0, .max = 0.9f, .speed = 0.01f, .tooltip = "Share of time looking away from the person it attends to (0 = stare)"})
            .field(&EyesComponent::speaking_aversion, "speaking_aversion",
                   {.min = 0, .max = 0.9f, .speed = 0.01f, .tooltip = "The same share while this character speaks"})
            .field(&EyesComponent::eye_left, "eye_left")
            .field(&EyesComponent::eye_right, "eye_right")
            .field(&EyesComponent::head_bone, "head_bone")
            .field(&EyesComponent::neck_bone, "neck_bone")
            .field(&EyesComponent::seed, "seed", {.tooltip = "Random seed (0 = from the entity)"})
            .commit();
    });
}

EyesStats apply_eyes(Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame) {
    EyesStats stats;
    ecs::World& world = scene.world();
    std::vector<Entity> missing, orphans;
    world.each<EyesComponent>([&](Entity e, EyesComponent&) {
        if (!world.has<EyesState>(e)) missing.push_back(e);
    });
    world.each_excluding<EyesState>(ecs::World::Exclude<EyesComponent>{}, [&](Entity e, EyesState& st) {
        release(scene, st);
        orphans.push_back(e);
    });
    for (const Entity e : missing) world.add<EyesState>(e);
    for (const Entity e : orphans) world.remove<EyesState>(e);
    if (!std::isfinite(dt) || dt < 0) dt = 0;

    std::vector<std::pair<Entity, std::vector<float>>> add_weights;
    world.each<EyesComponent, EyesState>([&](Entity e, EyesComponent& c, EyesState& st) {
        ++st.rescan;
        const auto* a = world.get<AnimatorComponent>(e);
        const bool model_changed = a && a->model != st.model;
        if (!st.scanned || model_changed || ((st.lids.empty() || st.eye[0].e.is_null()) && st.rescan % 10 == 0) || st.rescan >= 120) {
            st.rescan = 1;
            scan(scene, sys, e, c, st);
        }
        for (const LidMesh& m : st.lids)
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
    world.each<EyesComponent, EyesState>([&](Entity, EyesComponent&, EyesState& st) {
        for (const LidMesh& m : st.lids)
            if (!world.has<FaceChannelsState>(m.holder)) holders.push_back(m.holder);
    });
    for (const Entity h : holders) ensure_face_channels(world, h);

    world.each<EyesComponent, EyesState>([&](Entity e, EyesComponent& c, EyesState& st) {
        st.frame = frame;
        const EyeBias bias = st.bias_frame == frame ? st.bias : EyeBias{};
        // A changed seed (Inspector, script, or set after the first update) restarts the random
        // streams, so a fixed seed always gives the same blinks and glances.
        if (!st.seeded || st.seeded_with != c.seed) {
            st.rng = c.seed ? c.seed : static_cast<std::uint32_t>(UuidHash{}(scene.uuid(e)) | 1u);
            const std::uint32_t blinks = st.blink.count;
            st.blink = {};
            st.blink.count = blinks;
            st.blink.rng = st.rng * 2654435761u + 1u;
            st.seeded = true;
            st.seeded_with = c.seed;
        }
        // Distant characters (skeleton LOD easing detail joints out) drop their eyes with it.
        const float target_fade = c.enabled ? std::clamp(sys.detail(scene, e), 0.0f, 1.0f) : 0.0f;
        st.fade = dt > 0 && target_fade < 1.0f && target_fade > 0.0f ? target_fade
                  : dt > 0                                           ? smooth(st.fade, target_fade, 0.1f, dt)
                                                                     : target_fade;
        if (target_fade <= 0.0f && st.fade < 1e-3f) {
            release(scene, st);
            st.fade = 0;
            st.has_gaze = false;
            return;
        }
        ++stats.characters;
        const float blend = clamp01(c.weight) * st.fade;

        const bool shape_gaze = c.look_shapes && st.look_targets;
        // ---- gaze target and saccades ----
        const bool have_eyes = !st.eye[0].e.is_null() || !st.eye[1].e.is_null();
        const EyeJoint& view_joint = !st.head.e.is_null() ? st.head : (!st.eye[0].e.is_null() ? st.eye[0] : st.eye[1]);
        if (c.look && have_eyes && !view_joint.e.is_null()) {
            const Frame view = frame_of(scene, view_joint);
            const bool speaking = lipsync_status(scene, e).playing;
            const Vec3 want = fixation(scene, e, c, st, view, dt, bias, speaking);
            if (!st.has_gaze) {
                st.gaze = want;
                st.has_gaze = true;
                st.saccade = {};
            }
            const auto dir = [&](Vec3 p) { return math::normalize(p - view.pos); };
            if (st.saccade.active) {
                st.saccade.time += dt;
                const float u = st.saccade.duration > 0 ? st.saccade.time / st.saccade.duration : 1.0f;
                const float s = minimum_jerk(u);
                const Vec3 d = math::normalize(dir(st.saccade.from) * (1 - s) + dir(st.saccade.to) * s);
                const float dist = math::length(st.saccade.from - view.pos) * (1 - s) + math::length(st.saccade.to - view.pos) * s;
                st.gaze = view.pos + d * dist;
                if (u >= 1) st.saccade.active = false;
            } else {
                const float amp = std::acos(std::clamp(math::dot(dir(st.gaze), dir(want)), -1.0f, 1.0f)) / kDeg;
                if (amp > 2.0f || (st.force_saccade && amp > 0.2f)) {
                    st.saccade = {true, 0.0f, saccade_duration(amp), st.gaze, want};
                    ++st.saccades;
                    ++stats.saccades;
                    if (amp > 20.0f && uniform(st.rng) < clamp01(c.gaze_blinks)) st.force_blink = true;
                } else {
                    st.gaze = st.gaze + (want - st.gaze) * (dt > 0 ? 1.0f - std::exp(-dt / 0.08f) : 1.0f); // smooth pursuit
                }
            }
            st.force_saccade = false;

            // ---- head and neck follow the fixation, slower than the eyes ----
            const bool head_bias = bias.head_pitch != 0 || bias.head_yaw != 0 || bias.head_roll != 0;
            if (!st.head.e.is_null() && (c.head_follow > 0 || head_bias)) {
                const Frame hf = frame_of(scene, !st.neck.e.is_null() ? st.neck : st.head);
                float yaw = 0, pitch = 0;
                angles(hf, math::normalize(want - hf.pos), yaw, pitch);
                const float k = clamp01(c.head_follow);
                const float gy = std::clamp(yaw * k, -60.0f * kDeg, 60.0f * kDeg);
                const float gp = std::clamp(pitch * k, -30.0f * kDeg, 30.0f * kDeg);
                st.head_yaw = smooth(st.head_yaw, gy, c.head_speed, dt);
                st.head_pitch = smooth(st.head_pitch, gp, c.head_speed, dt);
                const float hy = st.head_yaw * blend, hp = st.head_pitch * blend;
                Quat q = Quat::axis_angle(hf.up, hy) * Quat::axis_angle(hf.left, -hp);
                if (head_bias) {
                    const auto deg = [&](float v) { return std::clamp(finite_or(v, 0.0f), -45.0f, 45.0f) * kDeg * blend; };
                    const Vec3 up = q.rotate(hf.up), left = q.rotate(hf.left), fwd = q.rotate(hf.fwd);
                    q = Quat::axis_angle(fwd, -deg(bias.head_roll)) * Quat::axis_angle(left, -deg(bias.head_pitch)) *
                        Quat::axis_angle(up, deg(bias.head_yaw)) * q;
                }
                if (!st.neck.e.is_null()) {
                    turn_joint(scene, st.neck, math::slerp(Quat{}, q, 0.4f));
                    turn_joint(scene, st.head, math::slerp(Quat{}, q, 0.6f));
                } else {
                    turn_joint(scene, st.head, q);
                }
            } else {
                release_joint(scene, st.neck);
                release_joint(scene, st.head);
            }

            // ---- each eye aims at the gaze point (they converge on near targets) ----
            const float yl = std::clamp(finite_or(c.eye_yaw_limit, 32.0f), 0.0f, 60.0f) * kDeg;
            const float pl = std::clamp(finite_or(c.eye_pitch_limit, 24.0f), 0.0f, 60.0f) * kDeg;
            bool first = true;
            for (EyeJoint& j : st.eye) {
                if (j.e.is_null()) continue;
                const Frame f = frame_of(scene, j);
                float yaw = 0, pitch = 0;
                angles(f, math::normalize(st.gaze - f.pos), yaw, pitch);
                yaw = std::clamp(yaw, -yl, yl) * blend;
                pitch = std::clamp(pitch, -pl, pl) * blend;
                if (first) {
                    st.yaw = yaw / kDeg;
                    st.pitch = pitch / kDeg;
                    first = false;
                }
                const std::size_t k = static_cast<std::size_t>(&j - st.eye);
                st.look_yaw[k] = yaw, st.look_pitch[k] = pitch;
                // ADR-1366: the eyeLook shapes turn the eyeball; turning the joint too would double it.
                if (shape_gaze) release_joint(scene, j);
                else turn_joint(scene, j, from_to(f.fwd, direction(f, yaw, pitch)));
            }
            // An eye without a joint looks like the other one.
            if (st.eye[0].e.is_null()) st.look_yaw[0] = st.look_yaw[1], st.look_pitch[0] = st.look_pitch[1];
            if (st.eye[1].e.is_null()) st.look_yaw[1] = st.look_yaw[0], st.look_pitch[1] = st.look_pitch[0];
        } else {
            for (EyeJoint* j : {&st.eye[0], &st.eye[1], &st.head, &st.neck}) release_joint(scene, *j);
            st.has_gaze = false;
            st.yaw = st.pitch = 0;
            st.look_yaw[0] = st.look_yaw[1] = st.look_pitch[0] = st.look_pitch[1] = 0;
        }

        // ---- blinks and lids ----
        const std::uint32_t before = st.blink.count;
        st.lid_blink = step_blink(st.blink, c, dt, st.force_blink, bias.blink_rate);
        st.force_blink = false;
        stats.blinks += st.blink.count - before;
        if (!st.lids.empty()) {
            const float pl = std::max(1.0f, finite_or(c.eye_pitch_limit, 24.0f));
            const float down = std::max(0.0f, -st.pitch / pl), up = std::max(0.0f, st.pitch / pl);
            // With shape gaze the eyeLook shapes carry the lids, so the generic follow is off.
            const float follow = shape_gaze ? 0.0f : clamp01(c.lids_follow);
            const float droop = clamp01(follow * down * 0.35f + std::max(0.0f, finite_or(bias.lid, 0.0f)));
            const float lid = clamp01(st.lid_blink + droop * (1.0f - st.lid_blink));
            const float wide = clamp01(follow * up * 0.4f * (1.0f - st.lid_blink));
            std::array<float, LidCount> v{lid, lid, wide, wide};
            if (shape_gaze) {
                // Angles already carry `blend`; write_lids blends again, so undo it here.
                const float inv = blend > 1e-4f ? 1.0f / blend : 0.0f;
                const float upd = std::max(1.0f, finite_or(c.look_up_degrees, 22.0f)) * kDeg;
                const float dnd = std::max(1.0f, finite_or(c.look_down_degrees, 25.0f)) * kDeg;
                const float sdd = std::max(1.0f, finite_or(c.look_side_degrees, 28.0f)) * kDeg;
                for (std::size_t k = 0; k < 2; ++k) {
                    const float y = st.look_yaw[k] * inv, p = st.look_pitch[k] * inv;
                    const std::size_t o = kFirstLook + 4 * k;
                    v[o + 0] = clamp01(p / upd);
                    v[o + 1] = clamp01(-p / dnd);
                    // + yaw is the character's left: outward for the left eye, inward for the right.
                    const float left = clamp01(y / sdd), right = clamp01(-y / sdd);
                    v[o + 2] = k == 0 ? right : left; // In
                    v[o + 3] = k == 0 ? left : right; // Out
                }
            }
            write_lids(scene, c, st, v, blend, frame, stats, shape_gaze);
        }
    });
    return stats;
}

void set_eye_bias(Scene& scene, Entity e, const EyeBias& bias, std::uint32_t frame) {
    if (!scene.world().alive(e)) return;
    if (auto* st = scene.world().get<EyesState>(e)) {
        st->bias = bias;
        st->bias_frame = frame;
    }
}

bool look_at(Scene& scene, Entity e, Uuid target) {
    if (!scene.world().alive(e)) return false;
    auto* c = scene.world().get<EyesComponent>(e);
    if (!c) return false;
    c->target = target;
    return true;
}

bool blink_now(Scene& scene, Entity e) {
    if (!scene.world().alive(e)) return false;
    if (!scene.world().has<EyesComponent>(e)) return false;
    if (auto* st = scene.world().get<EyesState>(e)) st->force_blink = true;
    else scene.world().add<EyesState>(e).force_blink = true;
    return true;
}

EyesStatus eyes_status(Scene& scene, Entity e) {
    EyesStatus s;
    if (!scene.world().alive(e)) return s;
    const auto* c = scene.world().get<EyesComponent>(e);
    const auto* st = scene.world().get<EyesState>(e);
    if (!c || !st) return s;
    s.active = c->enabled && st->scanned;
    s.blink = st->lid_blink;
    s.saccade = st->saccade.active;
    s.gaze = st->gaze;
    s.yaw = st->yaw;
    s.pitch = st->pitch;
    s.blinks = st->blink.count;
    s.saccades = st->saccades;
    s.averted = st->averted;
    s.aversions = st->aversions;
    return s;
}

} // namespace gamut::animation
