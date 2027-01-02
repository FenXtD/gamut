// SPDX-License-Identifier: Apache-2.0
#include "gamut/animation/animation.hpp"
#include "ik_internal.hpp"
#include "face_channels.hpp"
#include "motion_matching_run.hpp"
#include "gamut/animation/crowd.hpp"
#include "gamut/animation/hand_pose.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/animation/eyes.hpp"
#include "gamut/animation/lipsync.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/animation/spring.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <mutex>
#include <unordered_map>

namespace gamut::animation {

using namespace math;
using scene::Entity;
using scene::Scene;

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<AnimatorComponent>("Animator", "Animation")
            .field(&AnimatorComponent::model, "model", {.tooltip = "Model asset providing clips", .hint = "model"})
            .field(&AnimatorComponent::clip_source, "clip_source",
                   {.tooltip = "Optional model whose clips are retargeted onto this one by bone name", .hint = "model"})
            .field(&AnimatorComponent::bone_map, "bone_map",
                   {.tooltip = "Explicit retarget bones, 'Target=Source' pairs separated by ';' (checked before names)"})
            .field(&AnimatorComponent::clip, "clip", {.tooltip = "Clip to play (state with a controller); changing it cross-fades"})
            .field(&AnimatorComponent::controller, "controller",
                   {.tooltip = "Animation controller (.vanim) relative to the assets folder", .hint = "anim_controller"})
            .field(&AnimatorComponent::playing, "playing")
            .field(&AnimatorComponent::loop, "loop")
            .field(&AnimatorComponent::speed, "speed", {.min = -10, .max = 10, .speed = 0.01f})
            .field(&AnimatorComponent::crossfade, "crossfade", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "seconds"})
            .field(&AnimatorComponent::time, "time", {.min = 0, .max = 1e6f, .speed = 0.01f, .tooltip = "seconds"})
            .field(&AnimatorComponent::apply_root_motion, "apply_root_motion",
                   {.tooltip = "Root-motion states move this entity (off: scripts read entity:root_motion())"})
            .field(&AnimatorComponent::detail_lod_tier, "detail_lod_tier",
                   {.min = -1,
                    .max = 3,
                    .tooltip =
                        "Simulation LOD tier from which fingers, toes, face and secondary bones ease to rest and stop "
                        "animating (-1 never, 0 always)"})
            .field(&AnimatorComponent::detail_fade, "detail_fade",
                   {.min = 0, .max = 5, .speed = 0.01f, .tooltip = "seconds"})
            .commit();
        scene::Schema<SpriteAnimatorComponent>("SpriteAnimator", "Animation")
            .field(&SpriteAnimatorComponent::sheet, "sheet", {.tooltip = "Sprite sheet (.vsheet) asset", .hint = "spritesheet"})
            .field(&SpriteAnimatorComponent::clip, "clip", {.tooltip = "Clip to play; empty shows 'frame'"})
            .field(&SpriteAnimatorComponent::playing, "playing")
            .field(&SpriteAnimatorComponent::speed, "speed", {.min = -10, .max = 10, .speed = 0.01f})
            .field(&SpriteAnimatorComponent::time, "time", {.min = -1e6f, .max = 1e6f, .speed = 0.01f, .tooltip = "seconds"})
            .field(&SpriteAnimatorComponent::frame, "frame", {.min = 0, .max = 65535, .tooltip = "Sheet frame shown when no clip is set"})
            .commit();
        scene::Schema<SkinnedMeshComponent>("SkinnedMesh", "Animation")
            .field(&SkinnedMeshComponent::skeleton, "skeleton", {.tooltip = "Root entity of the skeleton", .hint = "entity"})
            .field(&SkinnedMeshComponent::skin, "skin", {.min = 0, .max = 1024})
            .enumeration(&SkinnedMeshComponent::method, "method", {"linear", "dual_quaternion"},
                         {.tooltip = "Linear blend skinning, or dual quaternion skinning that keeps volume at bent and "
                                     "twisted joints (elbows, knees, forearms)"})
            .commit();
    });
    register_ik_components();
    register_foot_placement_components();
    register_spring_bone_components();
    register_hand_pose_components();
    register_body_shape_components();
    register_lipsync_components();
    register_eyes_components();
    register_expression_components();
    register_face_performance_components();
    register_motion_matching_components();
    register_crowd_components();
}

namespace {

// Playback of one controller state: accumulated normalized time (1 = one cycle).
struct Playback {
    std::int32_t state{-1};
    float norm{0};
    bool finished{false};
    float last{0}; // norm before the latest advance (exit-time crossings of looping states)
    bool fresh{true}; // entered since events were last collected: a marker at the start fires (ADR-0321)
};

// A clip marker resolved for one blend point: normalized phase in the clip (ADR-0321).
struct PhaseMarker {
    std::string name;
    float phase{0}; // 0..1
    float time{0};  // seconds
};

// Controller runtime (ADR-0068). Parameters live here, not in the component: they are game
// state the scripts drive every frame, and a saved scene restarts in the default state.
struct ControllerRun {
    std::shared_ptr<const Controller> ctrl;
    std::string path, error;
    std::vector<float> params;
    const AnimationSet* resolved_for{nullptr};
    std::vector<std::vector<std::int32_t>> clips; // state -> point -> set clip index (-1 missing)
    std::vector<std::uint8_t> loops; // state -> loops (ADR-0588: the state's flag or its clip's)
    std::vector<std::vector<std::vector<PhaseMarker>>> markers; // state -> point -> markers by phase
    // Sync markers (ADR-1456), per state: empty unless the state lines its clips up by markers.
    struct SyncTable {
        // point -> phases of the K shared markers in sync order, unwrapped (strictly increasing,
        // within one cycle of the first), so sync segment j of point k runs phases[k][j] -> [j + 1].
        std::vector<std::vector<float>> phases;
        float origin{0}; // sync position (cycles) where point 0's clip is at time 0
        // Names of the K shared markers in sync order (point 0's), for cross-fades (ADR-1462).
        std::vector<std::string> names;
        // A single-clip state (ADR-1462): the table only lines up cross-fades; the state still
        // plays and samples by its clip's own phase (phases[0] are the clip's marker phases).
        bool cross_only{false};
        // A one-shot state (ADR-1466): every clip's start is an extra marker named "" at phase 0,
        // the single pass runs norm 0 -> 1 through the K segments, and it never wraps.
        bool one_shot{false};
    };
    std::vector<SyncTable> sync;
    std::vector<std::vector<float>> thresholds;   // Blend1D states
    std::vector<std::vector<Vec2>> points;        // Blend2D states
    Playback cur, prev;
    bool fading{false}, frozen{false};
    float fade_duration{0}, fade_elapsed{0};
    std::vector<NodePose> frozen_pose, scratch;
    std::vector<float> weights;
    std::uint8_t max_lod{0xff}; // skeleton LOD: highest Node::lod sampled (ADR-0221)
    std::int32_t root{-1};      // root-motion node index in the set (-1 = none)
    struct Twist {
        std::int32_t joint{-1}, source{-1};
        bool from_parent{false}; // source is the joint's parent (else a sibling)
        Vec3 axis;               // bone axis in the frame the source's twist is measured in
        float weight{0};
    };
    std::vector<Twist> twists; // resolved ControllerTwist drivers (ADR-0182)
    // Inertialized transitions (ADR-0262): the base output of the last two frames feeds the
    // offsets when an inertial transition fires; kept only by controllers that have one.
    Inertializer inertia;
    bool inertial_pending{false};
    float inertial_duration{0};
    std::vector<NodePose> hist_last, hist_prev;
    float hist_dt{0};
};

// One extra controller layer (ADR-0074): its own state machine over the shared parameters.
struct LayerRun {
    ControllerRun run;            // run.ctrl = the layer's machine; params copied from the base each step
    float weight{1};              // runtime weight (starts at the authored weight)
    std::vector<float> influence; // node -> mask (1 = affected) times "a layer clip animates it"
    std::vector<NodePose> out, ref, out_b, ref_b; // layer pose (additive: delta), references
};

// Runtime playback state, not serialized: rebuilt from AnimatorComponent after loading.
struct AnimatorState {
    Entity owner;
    Uuid model, source; // source: AnimatorComponent::clip_source the set was retargeted from
    std::string bone_map; // AnimatorComponent::bone_map the set was retargeted with
    std::shared_ptr<const AnimationSet> set;
    std::string clip_name;      // clip name last applied (compared with the component)
    std::int32_t current{-1};
    std::int32_t previous{-1};
    float previous_time{0};
    float fade_duration{0}, fade_elapsed{0};
    float pending_fade{-1};     // fade requested by play(); < 0 = component crossfade
    bool finished{false};
    std::vector<Entity> bindings; // node index -> entity
    std::vector<std::uint8_t> animated; // node index -> written by current or previous clip
    std::vector<NodePose> pose, pose_b;
    std::uint32_t bound{0};
    std::size_t scene_size{0}; // entity count when bound: retry missing nodes after it changes
    ControllerRun ctl;
    std::vector<LayerRun> layers;
    std::vector<NodePose> base_out; // base layer output before layers (frozen-fade source)
    RootMotion motion; // latest update
    std::vector<AnimationEvent> events; // markers passed by the latest update (ADR-0321)
    bool clip_fresh{true}; // plain clip mode: clip (re)started since events were last collected
    float detail{1.0f}; // skeleton LOD (ADR-0221): weight of the detail nodes' animation (0 = at rest, not sampled)
    struct Hands {
        const AnimationSet* set{nullptr}; // the set `rig` was built for
        HandRig rig;
        std::array<HandShape, 2> shape{};
        std::array<bool, 2> active{};
    } hands; // HandPose (hand_pose.hpp)
    struct Body {
        const AnimationSet* set{nullptr}; // the set `rig` was built for
        BodyRig rig;
        std::vector<math::Mat4> skin; // per node, for BodySkinComponent
        std::vector<float> girth;     // per node, across the bone (ADR-1601)
        bool active{false};           // reshaped this update
    } body; // BodyShape (body_shape.hpp)
    std::shared_ptr<MotionMatchRun> mm; // MotionMatching runtime (motion_matching.hpp), while it has one
    bool mm_active{false};              // motion matching wrote the latest pose
};

struct SystemBinding {
    AnimationSystem* system{nullptr};
};

Entity find_child(Scene& scene, Entity parent, std::string_view name) {
    for (const Entity c : scene.children(parent)) {
        const auto* n = scene.world().get<scene::Name>(c);
        if (n && n->value == name) return c;
    }
    return {};
}

Entity find_in_subtree(Scene& scene, Entity root, std::string_view name) {
    std::vector<Entity> stack = scene.children(root);
    std::size_t head = 0;
    while (head < stack.size()) { // breadth-first so the shallowest match wins
        const Entity e = stack[head++];
        const auto* n = scene.world().get<scene::Name>(e);
        if (n && n->value == name) return e;
        for (const Entity c : scene.children(e)) stack.push_back(c);
    }
    return {};
}

bool bindings_valid(Scene& scene, const AnimatorState& s, Entity owner) {
    if (s.owner != owner || s.bindings.size() != (s.set ? s.set->nodes.size() : 0)) return false;
    if (s.bound < s.bindings.size() && s.scene_size != scene.size()) return false;
    for (const Entity e : s.bindings)
        if (e != Entity{} && !scene.world().alive(e)) return false;
    return true;
}

void bind_state(Scene& scene, AnimatorState& s, Entity owner) {
    s.owner = owner;
    s.scene_size = scene.size();
    s.bindings = s.set ? bind_nodes(scene, owner, s.set->nodes) : std::vector<Entity>{};
    s.bound = 0;
    for (std::size_t i = 0; i < s.bindings.size(); ++i)
        if (s.bindings[i] != Entity{} || s.set->nodes[i].is_morph()) ++s.bound; // weight nodes never bind
}

void mark_animated(AnimatorState& s) {
    s.animated.assign(s.set ? s.set->nodes.size() : 0, 0);
    if (!s.set) return;
    for (const std::int32_t ci : {s.current, s.previous}) {
        if (ci < 0) continue;
        for (const Channel& ch : s.set->clips[static_cast<std::size_t>(ci)].channels)
            if (ch.node < s.animated.size()) s.animated[ch.node] = 1;
    }
}

// Applies a clip change on the component to the state (cross-fade from the current clip).
void sync_clip(AnimatorState& s, AnimatorComponent& a) {
    if (s.clip_name == a.clip && (s.current >= 0 || !s.set || s.set->find_clip(a.clip) < 0)) return;
    const std::int32_t next = s.set ? s.set->find_clip(a.clip) : -1;
    const float fade = s.pending_fade >= 0 ? s.pending_fade : a.crossfade;
    s.pending_fade = -1;
    if (s.current >= 0 && next >= 0 && next != s.current && fade > 0.0f) {
        s.previous = s.current;
        s.previous_time = a.time;
        s.fade_duration = fade;
        s.fade_elapsed = 0;
    } else {
        s.previous = -1;
    }
    if (next != s.current) a.time = a.speed < 0.0f && next >= 0 ? s.set->clips[static_cast<std::size_t>(next)].duration : 0.0f;
    if (next != s.current) s.clip_fresh = true;
    s.current = next;
    s.clip_name = a.clip;
    s.finished = false;
    mark_animated(s);
}

struct Work {
    Entity entity;
    AnimatorComponent* a;
    AnimatorState* s;
    std::uint32_t channels{0}, written{0}, transitions{0};
    bool mm{false}, mm_searched{false}, mm_switched{false}; // motion matching this update
    float dt{0}; // this animator's delta (simulation LOD may sum skipped frames)
    int tier{0}; // SimulationLod tier (0 without the component)
    // Set by evaluation, applied by commit (ADR-2618): evaluation writes no Transform, so it can
    // run beside systems that read them.
    bool pose_ready{false}; // s->pose holds this update's pose
    bool move_root{false};  // s->motion is to be applied to the entity's Transform
};

// ---- controller runtime ----

float frac(float v) noexcept { return v - std::floor(v); }

// Blend-space tables and the default state of one state machine.
void init_run(ControllerRun& r) {
    const Controller& ctrl = *r.ctrl;
    r.thresholds.assign(ctrl.states.size(), {});
    r.points.assign(ctrl.states.size(), {});
    for (std::size_t i = 0; i < ctrl.states.size(); ++i) {
        for (const BlendPoint& bp : ctrl.states[i].points) {
            r.thresholds[i].push_back(bp.at.x);
            r.points[i].push_back(bp.at);
        }
    }
    r.cur = {ctrl.default_state, 0, false};
}

void init_controller(AnimatorState& s, std::shared_ptr<const Controller> c, const std::string& path, std::string error) {
    ControllerRun old = std::move(s.ctl);
    std::vector<LayerRun> old_layers = std::move(s.layers);
    s.ctl = ControllerRun{};
    s.layers.clear();
    s.ctl.path = path;
    s.ctl.error = std::move(error);
    s.ctl.ctrl = std::move(c);
    if (!s.ctl.ctrl) return;
    const Controller& ctrl = *s.ctl.ctrl;
    for (const ControllerLayer& l : ctrl.layers) {
        LayerRun& lr = s.layers.emplace_back();
        lr.run.ctrl = l.machine;
        lr.run.path = path;
        lr.weight = l.weight;
        if (old.ctrl) // hot reload keeps weights scripts set, by layer name
            if (const std::int32_t o = old.ctrl->find_layer(l.name); o >= 0 && static_cast<std::size_t>(o) < old_layers.size())
                lr.weight = old_layers[static_cast<std::size_t>(o)].weight;
        init_run(lr.run);
    }
    s.ctl.params.resize(ctrl.parameters.size());
    for (std::size_t i = 0; i < ctrl.parameters.size(); ++i) {
        s.ctl.params[i] = ctrl.parameters[i].default_value;
        if (old.ctrl) // hot reload keeps the values the game set, by name and type
            if (const std::int32_t o = old.ctrl->find_parameter(ctrl.parameters[i].name);
                o >= 0 && old.ctrl->parameters[static_cast<std::size_t>(o)].type == ctrl.parameters[i].type)
                s.ctl.params[i] = old.params[static_cast<std::size_t>(o)];
    }
    init_run(s.ctl);
}

// Markers of one clip: its own and those `owner` (the base controller) adds by clip name, as
// normalized phases sorted ascending.
std::vector<PhaseMarker> resolve_markers(const Clip& clip, const Controller& owner) {
    std::vector<PhaseMarker> out;
    const float d = clip.duration;
    auto add = [&](const std::string& name, float time) {
        time = std::clamp(time, 0.0f, std::max(d, 0.0f));
        out.push_back({name, d > 0 ? time / d : 0.0f, time});
    };
    for (const ClipMarker& m : clip.markers) add(m.name, m.time);
    for (const ControllerMarker& m : owner.markers)
        if (m.clip == clip.name) add(m.name, m.at >= 0 ? m.at * d : m.time);
    std::stable_sort(out.begin(), out.end(), [](const PhaseMarker& a, const PhaseMarker& b) { return a.phase < b.phase; });
    return out;
}

// ---- sync markers (ADR-1456) ----

// Phase (unwrapped cycles) of the clip whose sync table is `t` at sync position `n` (cycles):
// sync segment j covers n in [j/K, (j+1)/K) of each cycle and maps linearly onto the clip's
// phases t[j] -> t[j+1] (t[K] = t[0] + 1). Monotonic in n, so differences stay continuous.
float sync_phase(const std::vector<float>& t, float n) noexcept {
    const std::size_t k = t.size();
    const float cycles = std::floor(n);
    const float s = (n - cycles) * static_cast<float>(k);
    const std::size_t j = std::min(static_cast<std::size_t>(std::max(s, 0.0f)), k - 1);
    const float f = s - static_cast<float>(j);
    const float a = t[j], b = j + 1 < k ? t[j + 1] : t[0] + 1.0f;
    return cycles + a + (b - a) * f;
}

// Sync table for one state: the markers every clip of the blend shares, in the same cyclic
// order and count, become the sync segments. Anything else falls back to phase sync (logged).
void resolve_sync(ControllerRun& r, std::size_t i, const ControllerState& st) {
    ControllerRun::SyncTable& out = r.sync[i];
    out = {};
    if (!st.sync_markers || r.loops[i] == 2) return;
    const bool one_shot = r.loops[i] == 0;
    // One-shots (ADR-1466): the start and end of every clip already line up, so markers there do
    // not steer the sync; the start becomes the first marker, named "".
    std::vector<std::vector<PhaseMarker>> trimmed;
    if (one_shot) {
        trimmed = r.markers[i];
        for (auto& ms : trimmed)
            std::erase_if(ms, [](const PhaseMarker& m) { return !(m.phase > 1e-4f && m.phase < 1.0f - 1e-4f) || m.name.empty(); });
    }
    const auto& points = one_shot ? trimmed : r.markers[i];
    const auto& clips = r.clips[i];
    const auto fallback = [&](std::string_view why) {
        GAMUT_LOG_WARN("animation", "controller {}: state '{}': sync markers off ({}); clips blend by phase", r.path, st.name, why);
    };
    if (st.motion == MotionType::Clip) {
        // One clip (ADR-1462): its markers in phase order line up cross-fades with other states.
        if (points.size() != 1 || clips.empty() || clips[0] < 0 || points[0].empty()) return;
        static const std::string kStart;
        std::vector<std::pair<float, const std::string*>> seq;
        if (one_shot) seq.push_back({0.0f, &kStart});
        for (const PhaseMarker& m : points[0]) seq.push_back({m.phase >= 1.0f ? 0.0f : m.phase, &m.name});
        std::stable_sort(seq.begin(), seq.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (std::size_t j = 0; j + 1 < seq.size(); ++j)
            if (!(seq[j + 1].first - seq[j].first > 1e-4f)) return fallback("the clip has two markers at the same time");
        if (seq.size() > 1 && !(seq.front().first + 1.0f - seq.back().first > 1e-4f))
            return fallback("the clip has two markers at the same time");
        out.cross_only = true;
        out.one_shot = one_shot;
        out.phases.assign(1, {});
        for (const auto& [ph, name] : seq) {
            out.phases[0].push_back(ph);
            out.names.push_back(*name);
        }
        return;
    }
    if (points.size() < 2) return;
    for (const std::int32_t ci : clips)
        if (ci < 0) return; // a missing clip was logged already
    // Names every clip has, each the same number of times in every clip.
    std::vector<std::string> shared;
    for (const PhaseMarker& m : points[0]) {
        if (std::find(shared.begin(), shared.end(), m.name) != shared.end()) continue;
        const auto count = [&](const std::vector<PhaseMarker>& ms) {
            return std::count_if(ms.begin(), ms.end(), [&](const PhaseMarker& x) { return x.name == m.name; });
        };
        const auto n0 = count(points[0]);
        bool everywhere = true;
        for (std::size_t k = 1; k < points.size() && everywhere; ++k) everywhere = count(points[k]) == n0;
        if (everywhere) shared.push_back(m.name);
    }
    if (shared.empty()) return fallback("the clips share no marker name the same number of times");
    // Each clip's shared markers in phase order (a marker at the very end of a loop is its start).
    std::vector<std::vector<std::pair<float, const std::string*>>> seq(points.size());
    static const std::string kStart;
    for (std::size_t k = 0; k < points.size(); ++k) {
        if (one_shot) seq[k].push_back({0.0f, &kStart});
        for (const PhaseMarker& m : points[k])
            if (std::find(shared.begin(), shared.end(), m.name) != shared.end())
                seq[k].push_back({m.phase >= 1.0f ? 0.0f : m.phase, &m.name});
        std::stable_sort(seq[k].begin(), seq[k].end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    const std::size_t K = seq[0].size();
    out.phases.assign(points.size(), {});
    for (std::size_t k = 0; k < points.size(); ++k) {
        // The rotation of clip k's sequence that names the same markers as clip 0's, preferring
        // the one whose first marker lies closest in phase (repeated patterns such as L R L R).
        std::size_t best = K;
        float best_gap = 2.0f;
        for (std::size_t rot = 0; rot < K; ++rot) {
            bool same = true;
            for (std::size_t j = 0; j < K && same; ++j) same = *seq[k][(j + rot) % K].second == *seq[0][j].second;
            if (!same) continue;
            float gap = std::fabs(seq[k][rot].first - seq[0][0].first);
            gap = std::min(gap, 1.0f - gap);
            if (gap < best_gap) {
                best_gap = gap;
                best = rot;
            }
        }
        if (best == K) {
            out = {};
            return fallback(std::format("clip {} has the shared markers in a different order", k));
        }
        std::vector<float>& t = out.phases[k];
        t.reserve(K);
        if (k == 0)
            for (std::size_t j = 0; j < K; ++j) out.names.push_back(*seq[0][j].second);
        for (std::size_t j = 0; j < K; ++j) {
            float p = seq[k][(j + best) % K].first;
            while (!t.empty() && p < t.back()) p += 1.0f;
            t.push_back(p);
        }
        constexpr float kMinGap = 1e-4f;
        for (std::size_t j = 0; j < K; ++j) {
            const float next = j + 1 < K ? t[j + 1] : t[0] + 1.0f;
            if (!(next - t[j] > kMinGap)) {
                out = {};
                return fallback(std::format("clip {} has two shared markers at the same time", k));
            }
        }
    }
    out.one_shot = one_shot; // every clip starts with the "" marker at 0, so the origin is 0
    // Origin: the sync position where point 0's clip is at time 0, so entering the state at
    // normalized time 0 starts its first clip from the beginning as without sync.
    const std::vector<float>& t0 = out.phases[0];
    const float x = t0[0] > 0.0f ? 1.0f : 0.0f; // phase 0 inside [t0[0], t0[0] + 1)
    for (std::size_t j = 0; j < K; ++j) {
        const float a = t0[j], b = j + 1 < K ? t0[j + 1] : t0[0] + 1.0f;
        if (x >= a && x < b) {
            out.origin = (static_cast<float>(j) + (x - a) / (b - a)) / static_cast<float>(K);
            break;
        }
    }
}

// The sync table of a playback's state, or null when it blends by phase.
const ControllerRun::SyncTable* sync_of(const ControllerRun& r, std::int32_t state) noexcept {
    const auto i = static_cast<std::size_t>(state);
    if (state < 0 || i >= r.sync.size() || r.sync[i].phases.empty() || r.sync[i].cross_only) return nullptr;
    return &r.sync[i];
}

// ---- marker sync across states (ADR-1462) ----

// The marker table of a state for cross-fades (blend spaces and single clips), or null.
const ControllerRun::SyncTable* markers_of(const ControllerRun& r, std::int32_t state) noexcept {
    const auto i = static_cast<std::size_t>(state);
    if (state < 0 || i >= r.sync.size() || r.sync[i].phases.empty() || r.sync[i].names.empty()) return nullptr;
    return &r.sync[i];
}

float wrap01(float x) noexcept {
    const float f = x - std::floor(x);
    return f >= 1.0f ? 0.0f : f;
}

// Where a playback at normalized time `norm` is between its markers: segment j (from marker j
// to the next) and the fraction u through it.
std::pair<std::size_t, float> marker_position(const ControllerRun::SyncTable& sy, float norm) noexcept {
    const std::size_t K = sy.names.size();
    if (!sy.cross_only) {
        const float pos = wrap01(norm + sy.origin) * static_cast<float>(K);
        const std::size_t j = std::min(static_cast<std::size_t>(std::max(pos, 0.0f)), K - 1);
        return {j, std::clamp(pos - static_cast<float>(j), 0.0f, 1.0f)};
    }
    const std::vector<float>& t = sy.phases[0];
    float p = wrap01(norm);
    if (p < t[0]) p += 1.0f;
    std::size_t j = K - 1;
    for (std::size_t k = 0; k + 1 < K; ++k)
        if (p < t[k + 1]) {
            j = k;
            break;
        }
    const float a = t[j], b = j + 1 < K ? t[j + 1] : t[0] + 1.0f;
    return {j, std::clamp((p - a) / (b - a), 0.0f, 1.0f)};
}

// Normalized time (0..1) of the point u through marker segment j.
float norm_at_marker(const ControllerRun::SyncTable& sy, std::size_t j, float u) noexcept {
    const std::size_t K = sy.names.size();
    if (!sy.cross_only) return wrap01((static_cast<float>(j) + u) / static_cast<float>(K) - sy.origin);
    const std::vector<float>& t = sy.phases[0];
    const float a = t[j], b = j + 1 < K ? t[j + 1] : t[0] + 1.0f;
    return wrap01(a + (b - a) * u);
}

// Normalized time (0..1) in state `to` at the same place between the same two markers as state
// `from` at `from_norm`: the segment of `to` that starts with the same marker, preferring one
// that also ends with the same marker, and among those the one nearest `near` (cyclic). Empty
// when either state has no marker table or `to` has no marker of that name.
std::optional<float> align_by_markers(const ControllerRun& r, std::int32_t from, float from_norm, std::int32_t to,
                                      float near) noexcept {
    const ControllerRun::SyncTable* a = markers_of(r, from);
    const ControllerRun::SyncTable* b = markers_of(r, to);
    if (!a || !b) return std::nullopt;
    const auto [ja, u] = marker_position(*a, from_norm);
    const std::string& start = a->names[ja];
    const std::string& end = a->names[(ja + 1) % a->names.size()];
    const std::size_t KB = b->names.size();
    std::optional<float> best;
    int best_rank = -1;
    float best_gap = 2.0f;
    for (std::size_t j = 0; j < KB; ++j) {
        if (b->names[j] != start) continue;
        const int rank = b->names[(j + 1) % KB] == end ? 1 : 0;
        const float n = norm_at_marker(*b, j, u);
        float gap = std::fabs(n - wrap01(near));
        gap = std::min(gap, 1.0f - gap);
        if (rank > best_rank || (rank == best_rank && gap < best_gap)) {
            best_rank = rank;
            best_gap = gap;
            best = n;
        }
    }
    return best;
}

// During a cross-fade between two marker-synced states, the fading-out playback follows the
// incoming one, so their feet stay together for the whole fade (ADR-1462).
bool state_loops(const ControllerRun& r, std::int32_t state) noexcept;

void follow_markers(const ControllerRun& r, const Playback& leader, Playback& follower, float step) noexcept {
    const auto m = align_by_markers(r, leader.state, leader.norm, follower.state, follower.norm);
    if (!m) return;
    // The cycle nearest where the follower's own advance put it, never moving against the step.
    float n = *m + std::round(follower.norm - *m);
    if (step > 0) n = std::max(n, follower.last);
    else if (step < 0) n = std::min(n, follower.last);
    if (!state_loops(r, follower.state)) n = std::clamp(n, 0.0f, 1.0f); // a one-shot never wraps (ADR-1466)
    follower.norm = n;
}

// Unwrapped phase of point `k` of a playback at normalized time `norm`: its sync-marker phase,
// or `norm` itself without sync.
float point_cycle(const ControllerRun& r, std::int32_t state, std::size_t k, float norm) noexcept {
    const ControllerRun::SyncTable* sy = sync_of(r, state);
    if (!sy || k >= sy->phases.size()) return norm;
    return sync_phase(sy->phases[k], norm + sy->origin);
}

// Resolves clip names against the model (serial: logs each missing clip once per binding).
// Resolves one machine's clip names; marks the nodes its clips animate in `animated`. Markers come
// from the clips and from `owner` (the base controller, whose markers layers share).
void resolve_run_clips(ControllerRun& r, const AnimationSet* set, std::vector<std::uint8_t>& animated,
                       const Controller& owner) {
    const Controller& c = *r.ctrl;
    r.clips.assign(c.states.size(), {});
    r.markers.assign(c.states.size(), {});
    r.loops.assign(c.states.size(), 1);
    for (std::size_t i = 0; i < c.states.size(); ++i) {
        const ControllerState& st = c.states[i];
        auto add = [&](const std::string& name) {
            const std::int32_t ci = set ? set->find_clip(name) : -1;
            if (ci < 0 && set)
                GAMUT_LOG_WARN("animation", "controller {}: state '{}': model has no clip '{}' (rest pose used)",
                                r.path, st.name, name);
            if (ci >= 0)
                for (const Channel& ch : set->clips[static_cast<std::size_t>(ci)].channels)
                    if (ch.node < animated.size()) animated[ch.node] = 1;
            r.clips[i].push_back(ci);
            r.markers[i].push_back(ci >= 0 ? resolve_markers(set->clips[static_cast<std::size_t>(ci)], owner)
                                           : std::vector<PhaseMarker>{});
        };
        if (st.motion == MotionType::Clip && !st.clip.empty()) add(st.clip);
        for (const BlendPoint& bp : st.points) add(bp.clip);
        // A state without an explicit "loop" takes its clip's import flag (blend spaces keep looping).
        bool loop = st.loop;
        if (st.loop && !st.loop_explicit && st.motion == MotionType::Clip && !r.clips[i].empty() && r.clips[i][0] >= 0)
            loop = clip_loops(set->clips[static_cast<std::size_t>(r.clips[i][0])], true);
        // ADR-1052: a looping single-clip state on a ping-pong clip goes there and back (2).
        const bool ping_pong = loop && st.motion == MotionType::Clip && !r.clips[i].empty() && r.clips[i][0] >= 0 &&
                               set->clips[static_cast<std::size_t>(r.clips[i][0])].loop == ClipLoop::PingPong;
        r.loops[i] = ping_pong ? 2 : loop ? 1 : 0;
    }
    r.sync.assign(c.states.size(), {});
    for (std::size_t i = 0; i < c.states.size(); ++i) resolve_sync(r, i, c.states[i]);
}

// Whether state `state` of run `r` loops: resolved per model by resolve_run_clips (ADR-0588).
bool state_loops(const ControllerRun& r, std::int32_t state) noexcept {
    const auto i = static_cast<std::size_t>(state);
    if (i < r.loops.size()) return r.loops[i] != 0;
    return r.ctrl->states[i].loop;
}

// Whether state `state` of run `r` plays its clip forward then backward (ADR-1052).
bool state_ping_pong(const ControllerRun& r, std::int32_t state) noexcept {
    const auto i = static_cast<std::size_t>(state);
    return i < r.loops.size() && r.loops[i] == 2;
}

// Phase 0..1 a playback samples at normalized clock `norm`.
float state_phase(const ControllerRun& r, std::int32_t state, float norm) noexcept {
    if (state_ping_pong(r, state)) return ping_pong_phase(norm);
    return state_loops(r, state) ? norm - std::floor(norm) : std::clamp(norm, 0.0f, 1.0f);
}

// Layer influence per node: inside the mask (a listed node or its descendants; empty mask = all),
// outside `exclude` subtrees (the nearest listed ancestor decides), and animated by a layer clip.
void resolve_layer(LayerRun& lr, const ControllerLayer& def, const AnimationSet& set, std::vector<std::uint8_t>& animated,
                   const std::string& path, const Controller& owner) {
    const std::size_t n = set.nodes.size();
    std::vector<std::uint8_t> mine(n, 0);
    resolve_run_clips(lr.run, &set, mine, owner);
    lr.run.resolved_for = &set;
    auto listed = [&](const std::vector<std::string>& names, std::size_t node) {
        return std::find(names.begin(), names.end(), set.nodes[node].name) != names.end();
    };
    auto warn_missing = [&](const std::string& nm) {
        if (std::none_of(set.nodes.begin(), set.nodes.end(), [&](const AnimationSet::Node& nd) { return nd.name == nm; }))
            GAMUT_LOG_WARN("animation", "controller {}: layer '{}': model has no node '{}' (ignored)", path, def.name, nm);
    };
    for (const auto* names : {&def.mask, &def.exclude})
        for (const std::string& nm : *names) warn_missing(nm);
    for (const auto& [nm, w] : def.mask_weights) warn_missing(nm);
    auto weighted = [&](std::size_t node) -> const float* {
        for (const auto& [nm, w] : def.mask_weights)
            if (nm == set.nodes[node].name) return &w;
        return nullptr;
    };
    lr.influence.assign(n, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        if (!mine[i]) continue;
        // The nearest listed ancestor (or the node itself) decides; nothing listed above the node
        // means "inside" only when no mask of either kind exists.
        float in = def.mask.empty() && def.mask_weights.empty() ? 1.0f : 0.0f;
        for (std::int32_t k = static_cast<std::int32_t>(i), hops = 0; k >= 0 && hops <= static_cast<std::int32_t>(n);
             k = set.nodes[static_cast<std::size_t>(k)].parent, ++hops) {
            const auto ku = static_cast<std::size_t>(k);
            if (ku >= n) break;
            if (listed(def.exclude, ku)) {
                in = 0.0f;
                break;
            }
            if (listed(def.mask, ku)) {
                in = 1.0f;
                break;
            }
            if (const float* w = weighted(ku)) {
                in = *w;
                break;
            }
        }
        if (in > 0.0f) {
            lr.influence[i] = in;
            animated[i] = 1;
        }
    }
}

void resolve_controller_clips(AnimatorState& s) {
    ControllerRun& r = s.ctl;
    if (!r.ctrl || r.resolved_for == s.set.get()) return;
    r.resolved_for = s.set.get();
    const Controller& c = *r.ctrl;
    s.animated.assign(s.set ? s.set->nodes.size() : 0, 0);
    resolve_run_clips(r, s.set.get(), s.animated, c);
    if (s.set)
        for (std::size_t i = 0; i < s.layers.size() && i < c.layers.size(); ++i)
            resolve_layer(s.layers[i], c.layers[i], *s.set, s.animated, r.path, c);
    r.twists.clear();
    for (const ControllerTwist& t : c.twists) {
        if (!s.set) break;
        std::int32_t j = -1, src = -1;
        for (std::size_t i = 0; i < s.set->nodes.size(); ++i) {
            if (s.set->nodes[i].name == t.joint) j = static_cast<std::int32_t>(i);
            if (s.set->nodes[i].name == t.source) src = static_cast<std::int32_t>(i);
        }
        if (j < 0 || src < 0) continue; // drivers for joints this model lacks are skipped silently
        const auto& jn = s.set->nodes[static_cast<std::size_t>(j)];
        const auto& sn = s.set->nodes[static_cast<std::size_t>(src)];
        ControllerRun::Twist tw;
        tw.joint = j;
        tw.source = src;
        tw.weight = t.weight;
        tw.from_parent = jn.parent == src;
        if (!tw.from_parent && jn.parent != sn.parent) {
            GAMUT_LOG_WARN("animation", "controller {}: twist source '{}' is neither the parent nor a sibling of '{}'",
                            r.path, t.source, t.joint);
            continue;
        }
        // Bone axis: the joint's rest offset (in its parent's frame) for a parent source; for a
        // sibling, the sibling's offset (the segment between the shared parent and the sibling).
        const Vec3 off = tw.from_parent ? jn.rest.translation : sn.rest.translation;
        if (math::length(off) < 1e-6f) continue;
        tw.axis = math::normalize(off);
        r.twists.push_back(tw);
        s.animated[static_cast<std::size_t>(j)] = 1;
    }
    r.root = -1;
    const bool wants_root = std::any_of(c.states.begin(), c.states.end(), [](const ControllerState& st) { return st.root_motion; });
    if (s.set && wants_root) {
        for (std::size_t i = 0; i < s.set->nodes.size() && r.root < 0; ++i)
            if (c.root_node.empty() ? s.set->nodes[i].parent < 0 : s.set->nodes[i].name == c.root_node)
                r.root = static_cast<std::int32_t>(i);
        if (r.root < 0)
            GAMUT_LOG_WARN("animation", "controller {}: model has no root node '{}' (root motion disabled)", r.path,
                            c.root_node);
    }
}

float state_weights(ControllerRun& r, const AnimationSet* set, std::int32_t state);

// ---- root motion ----
// A root-motion state keeps the root node's horizontal position and yaw at their clip-start
// values in the pose and reports how far they travelled instead. Travel is measured on the
// unwrapped cycle: P(n) = floor(n) * (end - start) + value(frac(n)), so looping clips move on
// forever and blends that share a normalized time stay consistent.

float yaw_of(Quat q) noexcept { return 2.0f * std::atan2(q.y, q.w); }

float wrap_angle(float a) noexcept {
    a = std::fmod(a + kPi, 2.0f * kPi);
    if (a < 0) a += 2.0f * kPi;
    return a - kPi;
}

struct RootSample {
    Vec3 pos;
    float yaw{0};
};

RootSample root_at(const Clip& clip, const NodePose& rest, std::uint32_t root, float time) noexcept {
    RootSample out{rest.translation, yaw_of(rest.rotation)};
    for (const Channel& ch : clip.channels) {
        if (ch.node != root) continue;
        if (ch.path == Path::Translation) out.pos = sample_vec3(ch, time);
        else if (ch.path == Path::Rotation) out.yaw = yaw_of(sample_quat(ch, time));
    }
    return out;
}

// Unwrapped root travel of a clip at normalized time `n` (cycles).
RootSample root_cycle(const Clip& clip, const NodePose& rest, std::uint32_t root, float n, bool loop, bool ping_pong = false) noexcept {
    // Ping-pong walks there and back: travel is the root's place at the mirrored time (ADR-1052).
    if (ping_pong && clip.duration > 0) return root_at(clip, rest, root, ping_pong_phase(n) * clip.duration);
    if (!loop || clip.duration <= 0) return root_at(clip, rest, root, std::clamp(n, 0.0f, 1.0f) * clip.duration);
    const float cycles = std::floor(n);
    const RootSample a = root_at(clip, rest, root, 0), b = root_at(clip, rest, root, clip.duration);
    const RootSample v = root_at(clip, rest, root, (n - cycles) * clip.duration);
    const float per_yaw = wrap_angle(b.yaw - a.yaw);
    return {v.pos + (b.pos - a.pos) * cycles, a.yaw + wrap_angle(v.yaw - a.yaw) + per_yaw * cycles};
}

// Adds `scale` x the state's root travel between pb.last and pb.norm (in the frame the
// character faced at pb.last) to `delta`/`yaw`, and returns whether the state extracts motion.
bool accumulate_root(ControllerRun& r, const AnimationSet& set, const Playback& pb, float scale, Vec3& delta,
                     float& yaw) {
    if (pb.state < 0 || r.root < 0 || scale <= 0) return false;
    const ControllerState& st = r.ctrl->states[static_cast<std::size_t>(pb.state)];
    if (!st.root_motion) return false;
    (void)state_weights(r, &set, pb.state);
    const auto& clips = r.clips[static_cast<std::size_t>(pb.state)];
    const auto root = static_cast<std::uint32_t>(r.root);
    const NodePose& rest = set.nodes[root].rest;
    for (std::size_t k = 0; k < r.weights.size() && k < clips.size(); ++k) {
        const float w = r.weights[k] * scale;
        if (w <= 0 || clips[k] < 0) continue;
        const Clip& clip = set.clips[static_cast<std::size_t>(clips[k])];
        const RootSample start = root_at(clip, rest, root, 0);
        const bool pp = state_ping_pong(r, pb.state);
        const RootSample p0 = root_cycle(clip, rest, root, point_cycle(r, pb.state, k, pb.last), state_loops(r, pb.state), pp);
        const RootSample p1 = root_cycle(clip, rest, root, point_cycle(r, pb.state, k, pb.norm), state_loops(r, pb.state), pp);
        Vec3 d = p1.pos - p0.pos;
        d.y = 0; // vertical motion stays in the pose
        // Express the travel relative to where the character faced at p0 (its yaw so far has
        // already turned the entity).
        d = Quat::axis_angle({0, 1, 0}, -(p0.yaw - start.yaw)).rotate(d);
        delta = delta + d * w;
        yaw += (p1.yaw - p0.yaw) * w;
    }
    return true;
}

// Pins a root-motion state's root node to its clip-start horizontal position and yaw.
void pin_root(ControllerRun& r, const AnimationSet& set, const Playback& pb, std::vector<NodePose>& pose) {
    if (pb.state < 0 || r.root < 0 || static_cast<std::size_t>(r.root) >= pose.size()) return;
    const ControllerState& st = r.ctrl->states[static_cast<std::size_t>(pb.state)];
    if (!st.root_motion) return;
    (void)state_weights(r, &set, pb.state);
    const auto& clips = r.clips[static_cast<std::size_t>(pb.state)];
    const auto root = static_cast<std::uint32_t>(r.root);
    const NodePose& rest = set.nodes[root].rest;
    float x = 0, z = 0, start_yaw = 0, total = 0;
    for (std::size_t k = 0; k < r.weights.size() && k < clips.size(); ++k) {
        const float w = r.weights[k];
        if (w <= 0) continue;
        const RootSample s0 = clips[k] >= 0 ? root_at(set.clips[static_cast<std::size_t>(clips[k])], rest, root, 0)
                                            : RootSample{rest.translation, yaw_of(rest.rotation)};
        x += s0.pos.x * w;
        z += s0.pos.z * w;
        start_yaw += s0.yaw * w;
        total += w;
    }
    if (total <= 0) return;
    NodePose& p = pose[root];
    p.translation.x = x / total;
    p.translation.z = z / total;
    p.rotation = normalize(Quat::axis_angle({0, 1, 0}, wrap_angle(start_yaw / total - yaw_of(p.rotation))) * p.rotation);
}

float param_or(const ControllerRun& r, std::string_view name, float fallback) {
    const std::int32_t i = r.ctrl->find_parameter(name);
    return i >= 0 ? r.params[static_cast<std::size_t>(i)] : fallback;
}

float clip_duration(const AnimationSet* set, std::int32_t ci) {
    return set && ci >= 0 ? set->clips[static_cast<std::size_t>(ci)].duration : 0.0f;
}

// Blend weights of `state` (into r.weights) and its effective cycle duration in seconds:
// sum of weight * clip duration / clip speed, so a blended cycle stays phase-synced.
float state_weights(ControllerRun& r, const AnimationSet* set, std::int32_t state) {
    const ControllerState& st = r.ctrl->states[static_cast<std::size_t>(state)];
    const auto si = static_cast<std::size_t>(state);
    const auto& clips = r.clips[si];
    r.weights.assign(clips.size(), 0.0f);
    switch (st.motion) {
    case MotionType::Clip: r.weights.assign(1, 1.0f); break;
    case MotionType::Blend1D: blend_weights_1d(r.thresholds[si], param_or(r, st.param_x, 0), r.weights); break;
    case MotionType::Blend2D:
        blend_weights_2d(r.points[si], {param_or(r, st.param_x, 0), param_or(r, st.param_y, 0)}, r.weights);
        break;
    }
    float d = 0;
    for (std::size_t i = 0; i < clips.size() && i < r.weights.size(); ++i) {
        const float speed = st.points.empty() ? 1.0f : st.points[i].speed;
        const float cd = clip_duration(set, clips[i]);
        d += r.weights[i] * (speed > 0 ? cd / speed : cd);
    }
    return d;
}

// Moves a synced playback (ADR-1456) by `seconds` of state time (negative: backward). Sync
// segment j lasts the weighted sum of every clip's time between shared markers j and j + 1, so
// the blend steps from one footfall to the next at the speed its weights give, and each clip
// covers its own stretch between the same two markers. r.weights must be current.
float advance_synced(const ControllerRun& r, const AnimationSet* set, std::int32_t state, const ControllerRun::SyncTable& sy,
                     float norm, float seconds) {
    const std::size_t K = sy.phases[0].size();
    const ControllerState& st = r.ctrl->states[static_cast<std::size_t>(state)];
    const auto& clips = r.clips[static_cast<std::size_t>(state)];
    std::array<float, 64> seg_buf{};
    std::vector<float> seg_heap;
    float* seg = seg_buf.data();
    if (K > seg_buf.size()) {
        seg_heap.assign(K, 0.0f);
        seg = seg_heap.data();
    }
    float cycle = 0;
    for (std::size_t j = 0; j < K; ++j) {
        float dj = 0;
        for (std::size_t k = 0; k < r.weights.size() && k < clips.size() && k < sy.phases.size(); ++k) {
            const float w = r.weights[k];
            if (!(w > 0)) continue;
            const std::vector<float>& t = sy.phases[k];
            const float span = (j + 1 < K ? t[j + 1] : t[0] + 1.0f) - t[j];
            const float speed = st.points.empty() ? 1.0f : st.points[k].speed;
            const float cd = clip_duration(set, clips[k]);
            dj += w * span * (speed > 0 ? cd / speed : cd);
        }
        seg[j] = dj;
        cycle += dj;
    }
    if (K == 0 || !(cycle > 0) || !std::isfinite(seconds) || seconds == 0.0f) return norm;
    // Position as a whole sync segment index g and the fraction u through it.
    const double pos = (static_cast<double>(norm) + sy.origin) * static_cast<double>(K);
    auto g = static_cast<std::int64_t>(std::floor(pos));
    double u = pos - static_cast<double>(g);
    double rem = seconds;
    if (std::fabs(rem) >= cycle) { // whole cycles first
        const double whole = std::trunc(rem / cycle);
        g += static_cast<std::int64_t>(whole) * static_cast<std::int64_t>(K);
        rem -= whole * cycle;
    }
    const auto seg_of = [&](std::int64_t gi) {
        const std::int64_t m = gi % static_cast<std::int64_t>(K);
        return seg[static_cast<std::size_t>(m < 0 ? m + static_cast<std::int64_t>(K) : m)];
    };
    for (std::size_t guard = 0; rem != 0.0 && guard < 4 * K + 4; ++guard) {
        const double dj = seg_of(g);
        if (rem > 0) {
            const double need = (1.0 - u) * dj;
            if (dj <= 0 || rem >= need) {
                rem -= need;
                ++g;
                u = 0;
            } else {
                u += rem / dj;
                rem = 0;
            }
        } else {
            if (u <= 0) {
                --g;
                u = 1;
                continue;
            }
            const double need = u * dj;
            if (dj <= 0 || -rem >= need) {
                rem += need;
                u = 0;
            } else {
                u += rem / dj;
                rem = 0;
            }
        }
    }
    return static_cast<float>((static_cast<double>(g) + u) / static_cast<double>(K) - sy.origin);
}

void advance_playback(ControllerRun& r, const AnimationSet* set, const AnimatorComponent& a, Playback& pb, float dt) {
    if (pb.state < 0) return;
    pb.last = pb.norm;
    const ControllerState& st = r.ctrl->states[static_cast<std::size_t>(pb.state)];
    const float d = state_weights(r, set, pb.state);
    float rate = st.speed * a.speed;
    if (!st.speed_parameter.empty()) rate *= param_or(r, st.speed_parameter, 1.0f);
    if (!std::isfinite(rate)) rate = 0;
    const float delta = d > 0 ? dt * rate / d : 0.0f;
    if (const ControllerRun::SyncTable* sy = sync_of(r, pb.state)) {
        pb.norm = advance_synced(r, set, pb.state, *sy, pb.norm, dt * rate);
        if (sy->one_shot) { // one pass through the markers, then hold (ADR-1466)
            const float step = pb.norm - pb.last;
            pb.norm = std::clamp(pb.norm, 0.0f, 1.0f);
            if ((step > 0 && pb.norm >= 1.0f) || (step < 0 && pb.norm <= 0.0f) || d <= 0) pb.finished = true;
            return;
        }
        if (std::fabs(pb.norm) > 1024.0f) {
            pb.norm = frac(pb.norm);
            pb.last = pb.norm;
        }
        return;
    }
    if (state_loops(r, pb.state)) {
        pb.norm += delta;
        if (std::fabs(pb.norm) > 1024.0f) { // keep float precision (an even count keeps a ping-pong's direction)
            pb.norm = state_ping_pong(r, pb.state) ? pb.norm - 2.0f * std::floor(pb.norm * 0.5f) : frac(pb.norm);
            pb.last = pb.norm;
        }
        return;
    }
    if (d <= 0) {
        pb.finished = true;
        pb.norm = 1;
        return;
    }
    pb.norm = std::clamp(pb.norm + delta, 0.0f, 1.0f);
    if ((delta > 0 && pb.norm >= 1.0f) || (delta < 0 && pb.norm <= 0.0f)) pb.finished = true;
}

// ---- animation events (ADR-0321) ----

// Where playback moving from `a` to `b` (normalized, unwrapped for loops) passes `phase`: the first
// k + phase (loops) or phase itself (one-shots) in (a, b], or [a, b] when `inclusive` (just
// entered); mirrored for backward playback. NaN when it is not passed.
float marker_crossing(float a, float b, float phase, bool loop, bool inclusive) noexcept {
    if (!loop) {
        if (b >= a) return ((inclusive ? phase >= a : phase > a) && phase <= b) ? phase : NAN;
        return ((inclusive ? phase <= a : phase < a) && phase >= b) ? phase : NAN;
    }
    // On a loop a marker at the very end is the wrap point: entering at 0 has not reached it (and,
    // backwards, entering at the end has not reached a marker at 0).
    if (b >= a) {
        float x = std::ceil(a - phase) + phase;
        if (x <= a && !(inclusive && x == a && phase < 1.0f)) x += 1.0f;
        return x <= b ? x : NAN;
    }
    float x = std::floor(a - phase) + phase;
    if (x >= a && !(inclusive && x == a && phase > 0.0f)) x -= 1.0f;
    return x >= b ? x : NAN;
}

// Adds an event; one per marker name and layer per update, keeping the highest weight.
void push_event(std::vector<AnimationEvent>& out, AnimationEvent ev) {
    for (AnimationEvent& e : out)
        if (e.name == ev.name && e.layer == ev.layer) {
            if (ev.weight > e.weight) e = std::move(ev);
            return;
        }
    if (out.size() < kMaxEventsPerUpdate) out.push_back(std::move(ev));
}

// Fires the markers of `markers` passed between normalized times a and b, in the order passed.
void fire_markers(std::span<const PhaseMarker> markers, float a, float b, bool loop, bool inclusive, float weight,
                  const std::string& clip, std::string_view state, std::string_view layer, std::vector<AnimationEvent>& out) {
    if (markers.empty() || !(weight > 0.0f) || (a == b && !inclusive)) return;
    if (!loop) {
        a = std::clamp(a, 0.0f, 1.0f);
        b = std::clamp(b, 0.0f, 1.0f);
    }
    std::array<std::pair<float, std::size_t>, kMaxEventsPerUpdate> hits{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < markers.size() && count < hits.size(); ++i)
        if (const float x = marker_crossing(a, b, markers[i].phase, loop, inclusive); !std::isnan(x)) hits[count++] = {x, i};
    std::sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(count),
              [&](const auto& l, const auto& r) { return b >= a ? l.first < r.first : l.first > r.first; });
    for (std::size_t h = 0; h < count; ++h) {
        const PhaseMarker& m = markers[hits[h].second];
        push_event(out, {.name = m.name, .clip = clip, .state = std::string(state), .layer = std::string(layer),
                         .weight = std::min(weight, 1.0f), .time = m.time});
    }
}

// Markers over a ping-pong clock a -> b (one pass per unit, odd passes backward): each pass fires
// as a one-shot over its mirrored phases, so a marker fires on the way out and on the way back.
void fire_markers_ping_pong(std::span<const PhaseMarker> markers, float a, float b, bool inclusive, float weight, const std::string& clip,
                            std::string_view state, std::string_view layer, std::vector<AnimationEvent>& out) {
    if (markers.empty() || !(weight > 0.0f) || (a == b && !inclusive)) return;
    const float dir = b >= a ? 1.0f : -1.0f;
    float x = a;
    for (int guard = 0; guard < 8; ++guard) {
        // End of the pass x lies in, in the direction of travel.
        const float pass = dir > 0 ? std::floor(x) : std::ceil(x) - 1.0f;
        const float edge = dir > 0 ? pass + 1.0f : pass;
        const float y = dir > 0 ? std::min(b, edge) : std::max(b, edge);
        const bool forward = (static_cast<long long>(pass) % 2 + 2) % 2 == 0;
        const float u0 = forward ? x - pass : 1.0f - (x - pass), u1 = forward ? y - pass : 1.0f - (y - pass);
        fire_markers(markers, u0, u1, false, inclusive && guard == 0, weight, clip, state, layer, out);
        if (y == b) return;
        x = y;
    }
}

// Point of the state's blend with the largest weight among resolved clips (r.weights must be
// current), or -1. Its markers stand for the whole blend, so a walk/run blend steps once per foot.
std::int32_t leader_point(const ControllerRun& r, std::size_t state) {
    std::int32_t lead = -1;
    float best = 0.0f;
    const auto& clips = r.clips[state];
    for (std::size_t k = 0; k < r.weights.size() && k < clips.size(); ++k)
        if (clips[k] >= 0 && r.weights[k] > best) {
            best = r.weights[k];
            lead = static_cast<std::int32_t>(k);
        }
    return lead;
}

// Events of one controller playback over its latest advance (pb.last -> pb.norm): from the
// leading clip of its blend, from every weighted clip, or none, as the state asks. Clears pb.fresh.
void collect_events(ControllerRun& r, const AnimationSet& set, Playback& pb, float weight, std::string_view layer,
                    std::vector<AnimationEvent>& out) {
    const bool inclusive = pb.fresh;
    pb.fresh = false;
    if (pb.state < 0 || !(weight > 0.0f)) return;
    const auto si = static_cast<std::size_t>(pb.state);
    if (si >= r.markers.size() || si >= r.clips.size()) return;
    const ControllerState& st = r.ctrl->states[si];
    if (st.events == MarkerEvents::None) return;
    (void)state_weights(r, &set, pb.state);
    const bool ping_pong = state_ping_pong(r, pb.state);
    auto fire_point = [&](std::size_t k, float w) {
        if (k >= r.markers[si].size() || k >= r.clips[si].size() || r.clips[si][k] < 0) return;
        const Clip& clip = set.clips[static_cast<std::size_t>(r.clips[si][k])];
        if (ping_pong) {
            fire_markers_ping_pong(r.markers[si][k], pb.last, pb.norm, inclusive, w, clip.name, st.name, layer, out);
            return;
        }
        // Each clip's markers at its own phases; on a synced blend a shared footfall lands in
        // the same update for every clip, and push_event keeps one per name.
        fire_markers(r.markers[si][k], point_cycle(r, pb.state, k, pb.last), point_cycle(r, pb.state, k, pb.norm),
                     state_loops(r, pb.state), inclusive, w, clip.name, st.name, layer, out);
    };
    if (st.events == MarkerEvents::All) {
        for (std::size_t k = 0; k < r.weights.size(); ++k)
            if (r.weights[k] > 0.0f) fire_point(k, weight * r.weights[k]);
        return;
    }
    const std::int32_t lead = leader_point(r, si);
    if (lead >= 0) fire_point(static_cast<std::size_t>(lead), weight);
}

// Plain clip playback: the clip's own markers passed while its time moved by `delta` from `t0`.
void collect_clip_events(const Clip& clip, float t0, float delta, bool loop, bool inclusive, float weight,
                         std::vector<AnimationEvent>& out) {
    if (clip.markers.empty()) return;
    const float d = clip.duration;
    std::vector<PhaseMarker> ms;
    ms.reserve(clip.markers.size());
    for (const ClipMarker& m : clip.markers) ms.push_back({m.name, d > 0 ? std::clamp(m.time / d, 0.0f, 1.0f) : 0.0f, m.time});
    const float a = d > 0 ? t0 / d : 0.0f, b = d > 0 ? (t0 + delta) / d : 0.0f;
    if (clip.loop == ClipLoop::PingPong && loop && d > 0) {
        fire_markers_ping_pong(ms, a, b, inclusive, weight, clip.name, {}, {}, out);
        return;
    }
    fire_markers(ms, a, b, loop && d > 0, inclusive, weight, clip.name, {}, {}, out);
}

// Samples a state's (blended) pose into `out` (sized to the node count).
// Nodes no clip animates keep `init` (the base pose for override layers), else the rest pose.
// `phase_override` >= 0 samples that normalized time instead (additive references).
void sample_state(ControllerRun& r, const AnimationSet& set, const Playback& pb, std::vector<NodePose>& out,
                  std::uint32_t& channels, const std::vector<NodePose>* init = nullptr, float phase_override = -1.0f) {
    const std::size_t n = set.nodes.size();
    out.resize(n);
    auto base = [&](std::size_t i) -> const NodePose& {
        return init && i < init->size() ? (*init)[i] : set.nodes[i].rest;
    };
    for (std::size_t i = 0; i < n; ++i) out[i] = base(i);
    if (pb.state < 0) return;
    (void)state_weights(r, &set, pb.state);
    const auto& clips = r.clips[static_cast<std::size_t>(pb.state)];
    if (clips.empty()) return; // empty layer state
    const float phase =
        phase_override >= 0 ? phase_override : state_phase(r, pb.state, pb.norm);
    std::size_t contributors = 0, only = 0;
    for (std::size_t i = 0; i < r.weights.size(); ++i)
        if (r.weights[i] > 0) {
            ++contributors;
            only = i;
        }
    // Synced blends (ADR-1456): each clip at its own phase between the shared markers.
    const bool synced = phase_override < 0 && sync_of(r, pb.state) != nullptr;
    const bool synced_once = synced && sync_of(r, pb.state)->one_shot; // 1 is the last frame, not the first
    const auto clip_phase = [&](std::size_t k) {
        if (!synced) return phase;
        const float c = point_cycle(r, pb.state, k, pb.norm);
        return synced_once ? std::clamp(c, 0.0f, 1.0f) : frac(c);
    };
    if (contributors == 1) {
        if (const std::int32_t ci = clips[only]; ci >= 0) {
            const Clip& clip = set.clips[static_cast<std::size_t>(ci)];
            channels += sample(clip, clip_phase(only) * clip.duration, out, set.nodes, r.max_lod);
        }
        return;
    }
    // N-way: weighted sum of translation/scale, sign-aligned quaternion sum, renormalized.
    std::vector<NodePose>& tmp = r.scratch;
    tmp.resize(n);
    bool first = true;
    for (std::size_t k = 0; k < r.weights.size(); ++k) {
        const float w = r.weights[k];
        if (w <= 0) continue;
        for (std::size_t i = 0; i < n; ++i) tmp[i] = base(i);
        if (const std::int32_t ci = clips[k]; ci >= 0) {
            const Clip& clip = set.clips[static_cast<std::size_t>(ci)];
            channels += sample(clip, clip_phase(k) * clip.duration, tmp, set.nodes, r.max_lod);
        }
        for (std::size_t i = 0; i < n; ++i) {
            NodePose& o = out[i];
            const NodePose& p = tmp[i];
            Quat q = p.rotation;
            if (first) {
                o.translation = p.translation * w;
                o.scale = p.scale * w;
                o.rotation = {q.x * w, q.y * w, q.z * w, q.w * w};
                continue;
            }
            if (o.rotation.x * q.x + o.rotation.y * q.y + o.rotation.z * q.z + o.rotation.w * q.w < 0.0f)
                q = {-q.x, -q.y, -q.z, -q.w};
            o.translation = o.translation + p.translation * w;
            o.scale = o.scale + p.scale * w;
            o.rotation = {o.rotation.x + q.x * w, o.rotation.y + q.y * w, o.rotation.z + q.z * w, o.rotation.w + q.w * w};
        }
        first = false;
    }
    for (std::size_t i = 0; i < n; ++i) out[i].rotation = normalize(out[i].rotation);
}

// Enters `to` with a cross-fade. A transition fired mid-fade freezes the last output pose as the
// fade source (so the blend never pops), then fades from that snapshot.
void enter_run(ControllerRun& r, const std::vector<NodePose>& last_out, std::size_t n, std::int32_t to, float fade,
               float offset, bool inertial = false) {
    r.inertial_pending = false;
    if (inertial && fade > 0 && r.cur.state >= 0 && r.hist_last.size() == n && n > 0) {
        // Only the destination is sampled from now on; the offsets are taken once its first pose exists.
        r.fading = r.frozen = false;
        r.frozen_pose.clear();
        r.inertial_pending = true;
        r.inertial_duration = fade;
    } else if (fade > 0 && r.cur.state >= 0) {
        if (r.fading || r.inertia.active()) {
            r.frozen = last_out.size() == n && n > 0;
            if (r.frozen) r.frozen_pose = last_out;
            r.fading = r.frozen;
        } else {
            r.prev = r.cur;
            r.frozen = false;
            r.fading = true;
        }
        r.inertia.reset(); // an inertializing pose is frozen above and cross-faded from instead
        r.fade_duration = fade;
        r.fade_elapsed = 0;
    } else {
        r.fading = r.frozen = false;
        r.inertia.reset();
    }
    // Marker-synced states (ADR-1462) enter where the state they leave is between its markers,
    // unless the transition sets its own offset.
    float start = offset;
    if (offset == 0.0f && r.cur.state >= 0 && r.cur.state != to)
        if (const auto m = align_by_markers(r, r.cur.state, r.cur.norm, to, 0.0f)) start = *m;
    r.cur = {to, start, false, start};
}

void enter_state(AnimatorState& s, AnimatorComponent& a, std::int32_t to, float fade, float offset,
                 bool inertial = false) {
    ControllerRun& r = s.ctl;
    const std::size_t n = s.set ? s.set->nodes.size() : 0;
    enter_run(r, s.layers.empty() ? s.pose : s.base_out, n, to, fade, offset, inertial);
    a.clip = r.ctrl->states[static_cast<std::size_t>(to)].name;
    s.clip_name = a.clip;
    s.finished = false;
}

bool condition_holds(const ControllerRun& r, const Condition& c) {
    const float v = r.params[static_cast<std::size_t>(c.index)];
    switch (c.op) {
    case ConditionOp::True:
    case ConditionOp::Trigger: return v != 0.0f;
    case ConditionOp::False: return v == 0.0f;
    case ConditionOp::Greater: return v > c.value;
    case ConditionOp::GreaterEqual: return v >= c.value;
    case ConditionOp::Less: return v < c.value;
    case ConditionOp::LessEqual: return v <= c.value;
    case ConditionOp::Equal: return v == c.value;
    case ConditionOp::NotEqual: return v != c.value;
    }
    return false;
}

// First transition that can fire: any-state ones, then the current state's, in authored order.
const ControllerTransition* pick_transition(const ControllerRun& r) {
    const Controller& c = *r.ctrl;
    for (int pass = 0; pass < 2; ++pass) {
        for (const ControllerTransition& t : c.transitions) {
            if (pass == 0 ? t.from >= 0 : t.from != r.cur.state) continue;
            if (t.from < 0 && t.to == r.cur.state && !t.allow_self) continue;
            if (t.exit_time >= 0) {
                const bool loop = state_loops(r, r.cur.state);
                if (loop && t.exit_time < 1.0f) {
                    // Evaluated every cycle, on the frame its point in the cycle is crossed (as Unity).
                    if (std::floor(r.cur.norm - t.exit_time) == std::floor(r.cur.last - t.exit_time)) continue;
                } else if (r.cur.norm < t.exit_time) {
                    continue; // reached once; stays satisfied while the conditions are pending
                }
            }
            bool ok = true;
            for (const Condition& cond : t.conditions)
                if (!condition_holds(r, cond)) {
                    ok = false;
                    break;
                }
            if (ok) return &t;
        }
    }
    return nullptr;
}

float advance(float time, float delta, float duration, bool loop, bool& finished) {
    const float t = time + delta;
    if (loop) return wrap_time(t, duration, true);
    if (duration <= 0.0f) {
        finished = true;
        return 0.0f;
    }
    if (t >= duration && delta > 0.0f) finished = true;
    if (t <= 0.0f && delta < 0.0f) finished = true;
    return std::clamp(t, 0.0f, duration);
}

// Twist part of `q` about unit `axis` (swing-twist decomposition), identity when q is a pure swing.
Quat twist_about(Quat q, Vec3 axis) {
    const float d = q.x * axis.x + q.y * axis.y + q.z * axis.z;
    Quat t{axis.x * d, axis.y * d, axis.z * d, q.w};
    const float l2 = t.x * t.x + t.y * t.y + t.z * t.z + t.w * t.w;
    if (l2 < 1e-12f) return {};
    t = math::normalize(t);
    return t.w < 0 ? Quat{-t.x, -t.y, -t.z, -t.w} : t;
}

void apply_twists(AnimatorState& s) {
    for (const ControllerRun::Twist& t : s.ctl.twists) {
        const auto j = static_cast<std::size_t>(t.joint), src = static_cast<std::size_t>(t.source);
        if (j >= s.pose.size() || src >= s.pose.size()) continue;
        const Quat rest_s = s.set->nodes[src].rest.rotation;
        const Quat q = s.pose[src].rotation;
        // Parent source: its rotation relative to rest, in its own frame (the joint's parent
        // frame). Sibling source: the rotation it adds in the shared parent's frame.
        const Quat delta = t.from_parent ? rest_s.conjugate() * q : q * rest_s.conjugate();
        Quat tw = math::slerp(Quat{}, twist_about(math::normalize(delta), t.axis), std::abs(t.weight));
        if (t.weight < 0) tw = tw.conjugate();
        s.pose[j].rotation = math::normalize(tw * s.pose[j].rotation); // the joint's own pose, usually rest
    }
}

// Skeleton LOD (ADR-0221): moves the animator's detail weight towards its target for this tier
// and eases detail nodes towards rest by it. At 0 they are not sampled at all.
void update_detail(Work& w, float dt) {
    AnimatorState& s = *w.s;
    const AnimatorComponent& a = *w.a;
    const bool reduce = a.detail_lod_tier >= 0 && w.tier >= a.detail_lod_tier;
    const float target = reduce ? 0.0f : 1.0f;
    const float step = a.detail_fade > 0.0f ? std::abs(dt) / a.detail_fade : 1.0f;
    s.detail = s.detail < target ? std::min(target, s.detail + step) : std::max(target, s.detail - step);
    s.ctl.max_lod = s.detail > 0.0f ? std::uint8_t{0xff} : std::uint8_t{0};
    for (LayerRun& lr : s.layers) lr.run.max_lod = s.ctl.max_lod;
}

// BodyShape (body_shape.hpp): stretches the body joints' offsets and computes the skin-only
// girth scales; sync_body_skins() hands them to the renderer after the parallel pass.
void apply_body(Scene& scene, Work& w) {
    AnimatorState& s = *w.s;
    s.body.active = false;
    const auto* bs = scene.world().get<BodyShapeComponent>(w.entity);
    if (!bs || !bs->enabled || !s.set || body_is_neutral(*bs)) return;
    if (s.body.set != s.set.get()) {
        s.body.rig = build_body_rig(*s.set);
        s.body.set = s.set.get();
    }
    if (!s.body.rig.valid) return;
    s.body.active = apply_body_shape(s.body.rig, *s.set, *bs, s.pose, s.body.skin, &s.animated, &s.body.girth) > 0;
}

// HandPose (hand_pose.hpp): bends the fingers toward each hand's preset, easing between presets.
void apply_hands(Scene& scene, Work& w, float dt) {
    AnimatorState& s = *w.s;
    if (!s.set) return;
    const auto* hp = scene.world().get<HandPoseComponent>(w.entity);
    if (!hp || !hp->enabled) return;
    if (s.hands.set != s.set.get()) {
        s.hands = {};
        s.hands.set = s.set.get();
        s.hands.rig = build_hand_rig(*s.set);
    }
    if (!s.hands.rig.valid()) return;
    for (int side = 0; side < 2; ++side) {
        const std::string& name = side == 0 ? hp->left : hp->right;
        const float weight = side == 0 ? hp->left_weight : hp->right_weight;
        const std::optional<HandShape> target = name == "custom" ? std::optional(custom_hand_shape(*hp)) : hand_preset(name);
        const auto i = static_cast<std::size_t>(side);
        if (!target) {
            s.hands.active[i] = false;
            continue;
        }
        if (!s.hands.active[i]) {
            s.hands.shape[i] = *target;
            s.hands.active[i] = true;
        } else {
            const float k = hp->transition > 0.0f ? std::min(1.0f, std::abs(dt) / hp->transition) : 1.0f;
            s.hands.shape[i] = blend(s.hands.shape[i], *target, k);
        }
        (void)apply_hand_shape(s.hands.rig, *s.set, side, s.hands.shape[i], weight, s.pose, &s.animated);
    }
}

void ease_detail(AnimatorState& s) {
    if (s.detail >= 1.0f || !s.set) return;
    const std::size_t n = std::min(s.pose.size(), s.set->nodes.size());
    for (std::size_t i = 0; i < n; ++i)
        if (s.set->nodes[i].lod > 0)
            s.pose[i] = s.detail > 0.0f ? blend(s.set->nodes[i].rest, s.pose[i], s.detail) : s.set->nodes[i].rest;
}

void write_pose(Scene& scene, Work& w) {
    AnimatorState& s = *w.s;
    const std::size_t n = std::min({s.pose.size(), s.animated.size(), s.bindings.size()});
    for (std::size_t i = 0; i < n; ++i) {
        if (!s.animated[i]) continue;
        if (s.bindings[i] == Entity{}) {
            // Weight nodes write the morph weight of the entity bound to their mesh node.
            const AnimationSet::Node& node = s.set->nodes[i];
            if (!node.is_morph() || static_cast<std::size_t>(node.morph_node) >= s.bindings.size()) continue;
            const Entity me = s.bindings[static_cast<std::size_t>(node.morph_node)];
            auto* mw = me != Entity{} ? scene.world().get<MorphWeightsComponent>(me) : nullptr;
            if (!mw) continue;
            if (mw->weights.size() <= node.morph_index) mw->weights.resize(node.morph_index + 1u, 0.0f);
            mw->weights[node.morph_index] = s.pose[i].translation.x;
            ++w.written;
            continue;
        }
        auto* t = scene.world().get<scene::Transform>(s.bindings[i]);
        if (!t) continue;
        t->position = s.pose[i].translation;
        t->rotation = s.pose[i].rotation;
        t->scale = s.pose[i].scale;
        ++w.written;
    }
}

// Applies what evaluation produced: root motion to the entity's Transform, then the pose to the
// bound nodes' Transforms and morph weights (ADR-2618).
void commit(Scene& scene, Work& w) {
    if (w.move_root) {
        w.move_root = false;
        if (auto* t = scene.world().get<scene::Transform>(w.entity)) {
            t->position = t->position + w.s->motion.position;
            t->rotation = normalize(t->rotation * Quat::axis_angle({0, 1, 0}, w.s->motion.yaw));
        }
    }
    if (!w.pose_ready) return;
    w.pose_ready = false;
    write_pose(scene, w);
}

// Additive delta of `pose` against `ref`, in place: translation difference, local rotation
// ref^-1 * pose, scale ratio. Identity is {0, identity, 1}.
void to_delta(std::vector<NodePose>& pose, const std::vector<NodePose>& ref) {
    for (std::size_t i = 0; i < pose.size() && i < ref.size(); ++i) {
        NodePose& p = pose[i];
        const NodePose& r = ref[i];
        p.translation = p.translation - r.translation;
        p.rotation = normalize(r.rotation.conjugate() * p.rotation);
        auto ratio = [](float a, float b) { return std::fabs(b) > 1e-8f ? a / b : 1.0f; };
        p.scale = {ratio(p.scale.x, r.scale.x), ratio(p.scale.y, r.scale.y), ratio(p.scale.z, r.scale.z)};
    }
}

// Samples a layer state, as a delta for additive layers.
void sample_layer_state(LayerRun& lr, const ControllerLayer& def, const AnimationSet& set, const Playback& pb,
                        const std::vector<NodePose>& base, std::vector<NodePose>& out, std::vector<NodePose>& ref,
                        std::uint32_t& channels) {
    if (def.blend == LayerBlend::Override) {
        sample_state(lr.run, set, pb, out, channels, &base);
        return;
    }
    sample_state(lr.run, set, pb, out, channels);
    if (def.reference == AdditiveReference::FirstFrame) sample_state(lr.run, set, pb, ref, channels, nullptr, 0.0f);
    else sample_state(lr.run, set, Playback{}, ref, channels); // state -1: the rest pose
    to_delta(out, ref);
}

// Weight of a state entered this frame in this frame's pose: one step into its cross-fade.
float entry_weight(const ControllerRun& r, float dt) noexcept {
    if (!r.fading || !(r.fade_duration > 0.0f)) return 1.0f;
    return std::clamp(std::abs(dt) / r.fade_duration, 0.0f, 1.0f);
}

void evaluate_layer(AnimatorState& s, LayerRun& lr, const ControllerLayer& def, AnimatorComponent& a, float dt, Work& w) {
    ControllerRun& r = lr.run;
    ControllerRun& base = s.ctl;
    const AnimationSet& set = *s.set;
    const std::size_t n = set.nodes.size();
    if (!r.ctrl || r.cur.state < 0) return;
    r.params = base.params; // shared parameters
    const float step = a.playing ? dt : 0.0f;
    advance_playback(r, &set, a, r.cur, step);
    if (r.fading && !r.frozen) advance_playback(r, &set, a, r.prev, step);
    // Synced layers: looping states follow the base layer's phase (the base already advanced).
    const auto follow_base = [&](Playback& pb) {
        if (!def.sync || pb.state < 0 || base.cur.state < 0) return;
        if (!state_loops(r, pb.state)) return;
        pb.last = base.cur.last;
        pb.norm = base.cur.norm;
    };
    follow_base(r.cur);
    if (r.fading && !r.frozen) follow_base(r.prev);
    if (r.fading && !r.frozen && !def.sync) follow_markers(r, r.cur, r.prev, step);
    float weight = std::clamp(lr.weight, 0.0f, 1.0f);
    if (!def.weight_parameter.empty()) weight *= std::clamp(param_or(base, def.weight_parameter, 1.0f), 0.0f, 1.0f);
    if (a.playing) {
        const float pre = r.fading && r.fade_duration > 0.0f
                              ? std::clamp((r.fade_elapsed + std::abs(dt)) / r.fade_duration, 0.0f, 1.0f)
                              : 1.0f;
        collect_events(r, set, r.cur, weight * pre, def.name, s.events);
        if (r.fading && !r.frozen) collect_events(r, set, r.prev, weight * (1.0f - pre), def.name, s.events);
    }
    bool entered = false;
    if (a.playing) {
        if (const ControllerTransition* t = pick_transition(r)) {
            for (const Condition& cond : t->conditions)
                if (cond.op == ConditionOp::Trigger) {
                    r.params[static_cast<std::size_t>(cond.index)] = 0;
                    base.params[static_cast<std::size_t>(cond.index)] = 0; // consumed for every layer
                }
            enter_run(r, lr.out, n, t->to, t->duration, t->offset);
            follow_base(r.cur); // a synced looping state enters in step, not at its offset
            ++w.transitions;
            entered = true;
        }
    }
    if (entered) // markers at the entry point of the new state
        collect_events(r, set, r.cur, weight * entry_weight(r, dt), def.name, s.events);
    sample_layer_state(lr, def, set, r.cur, s.base_out, lr.out, lr.ref, w.channels);
    if (r.fading) {
        const std::vector<NodePose>* src = &r.frozen_pose;
        if (!r.frozen) {
            sample_layer_state(lr, def, set, r.prev, s.base_out, lr.out_b, lr.ref_b, w.channels);
            src = &lr.out_b;
        }
        r.fade_elapsed += std::abs(dt);
        const float fw = r.fade_duration > 0.0f ? std::clamp(r.fade_elapsed / r.fade_duration, 0.0f, 1.0f) : 1.0f;
        for (std::size_t i = 0; i < lr.out.size() && i < src->size(); ++i) lr.out[i] = blend((*src)[i], lr.out[i], fw);
        if (fw >= 1.0f) {
            r.fading = r.frozen = false;
            r.frozen_pose.clear();
        }
    }
    if (!(weight > 0.0f)) return;
    const NodePose identity{{0, 0, 0}, {}, {1, 1, 1}};
    for (std::size_t i = 0; i < n && i < s.pose.size() && i < lr.out.size() && i < lr.influence.size(); ++i) {
        const float k = weight * lr.influence[i];
        if (k <= 0.0f) continue;
        if (def.blend == LayerBlend::Override) {
            s.pose[i] = blend(s.pose[i], lr.out[i], k);
            continue;
        }
        const NodePose d = k >= 1.0f ? lr.out[i] : blend(identity, lr.out[i], k);
        NodePose& p = s.pose[i];
        p.translation = p.translation + d.translation;
        p.rotation = normalize(p.rotation * d.rotation);
        p.scale = {p.scale.x * d.scale.x, p.scale.y * d.scale.y, p.scale.z * d.scale.z};
    }
}

void evaluate_controller(Scene& scene, Work& w, float dt) {
    AnimatorState& s = *w.s;
    AnimatorComponent& a = *w.a;
    ControllerRun& r = s.ctl;
    const AnimationSet& set = *s.set;
    const float step = a.playing ? dt : 0.0f;
    advance_playback(r, &set, a, r.cur, step);
    if (r.fading && !r.frozen) {
        advance_playback(r, &set, a, r.prev, step);
        follow_markers(r, r.cur, r.prev, step);
    }
    if (a.playing) {
        const float pre = r.fading && r.fade_duration > 0.0f
                              ? std::clamp((r.fade_elapsed + std::abs(dt)) / r.fade_duration, 0.0f, 1.0f)
                              : 1.0f;
        collect_events(r, set, r.cur, pre, {}, s.events);
        if (r.fading && !r.frozen) collect_events(r, set, r.prev, 1.0f - pre, {}, s.events);
    }
    if (a.playing) {
        if (const ControllerTransition* t = pick_transition(r)) {
            for (const Condition& cond : t->conditions)
                if (cond.op == ConditionOp::Trigger) r.params[static_cast<std::size_t>(cond.index)] = 0;
            enter_state(s, a, t->to, t->duration, t->offset, t->inertial);
            ++w.transitions;
            collect_events(r, set, r.cur, entry_weight(r, dt), {}, s.events); // markers at the entry point
        }
    }
    sample_state(r, set, r.cur, s.pose, w.channels);
    pin_root(r, set, r.cur, s.pose);
    if (r.inertial_pending) {
        r.inertial_pending = false;
        r.inertia.begin(r.hist_prev, r.hist_last, r.hist_dt, s.pose, r.inertial_duration);
    }
    float fade_weight = 1.0f;
    if (r.fading)
        fade_weight = r.fade_duration > 0.0f ? std::clamp((r.fade_elapsed + std::abs(dt)) / r.fade_duration, 0.0f, 1.0f) : 1.0f;
    // Root motion of this step: the current state (and the fading-out one, unless frozen), weighted
    // by the cross-fade. A state entered by a transition this step starts at its offset (no travel).
    {
        Vec3 delta{};
        float yaw = 0;
        bool active = !w.transitions && accumulate_root(r, set, r.cur, fade_weight, delta, yaw);
        if (r.fading && !r.frozen) active = accumulate_root(r, set, r.prev, 1.0f - fade_weight, delta, yaw) || active;
        s.motion = {};
        s.motion.active = active;
        if (active) {
            auto* t = scene.world().get<scene::Transform>(w.entity);
            const Quat rot = t ? t->rotation : Quat{};
            const Vec3 scl = t ? t->scale : Vec3{1, 1, 1};
            s.motion.position = rot.rotate(Vec3{delta.x * scl.x, delta.y * scl.y, delta.z * scl.z});
            s.motion.yaw = yaw;
            if (a.apply_root_motion && t) {
                w.move_root = true;
                s.motion.applied = true;
            }
        }
    }
    if (r.fading) {
        const std::vector<NodePose>* src = &r.frozen_pose;
        if (!r.frozen) {
            sample_state(r, set, r.prev, s.pose_b, w.channels);
            pin_root(r, set, r.prev, s.pose_b);
            src = &s.pose_b;
        }
        r.fade_elapsed += std::abs(dt);
        const float weight = fade_weight;
        for (std::size_t i = 0; i < s.pose.size() && i < src->size(); ++i)
            s.pose[i] = blend((*src)[i], s.pose[i], weight);
        if (weight >= 1.0f) {
            r.fading = r.frozen = false;
            r.frozen_pose.clear();
        }
    }
    if (r.inertia.active()) r.inertia.apply(s.pose, dt);
    if (r.ctrl->has_inertial_transitions()) {
        std::swap(r.hist_prev, r.hist_last);
        r.hist_last = s.pose;
        r.hist_dt = std::abs(dt);
    }
    s.finished = r.cur.finished;
    a.time = (state_ping_pong(r, r.cur.state) ? r.cur.norm - 2.0f * std::floor(r.cur.norm * 0.5f)
              : state_loops(r, r.cur.state)    ? frac(r.cur.norm)
                                               : r.cur.norm) *
             state_weights(r, &set, r.cur.state);
    if (!s.layers.empty()) {
        s.base_out = s.pose;
        for (std::size_t i = 0; i < s.layers.size() && i < r.ctrl->layers.size(); ++i)
            evaluate_layer(s, s.layers[i], r.ctrl->layers[i], a, dt, w);
    }
    apply_twists(s);
    apply_hands(scene, w, dt);
    apply_body(scene, w);
    ease_detail(s);
    w.pose_ready = true;
}

// Motion matching (ADR-0366) replaces the clip or controller while its component is enabled.
// False when it does not apply (no component, disabled, or the database cannot be built).
bool evaluate_motion_matching(Scene& scene, Work& w, float dt) {
    AnimatorState& s = *w.s;
    const auto* c = scene.world().get<MotionMatchingComponent>(w.entity);
    if (!c || !c->enabled || !s.set) {
        if (s.mm && !c) s.mm.reset();
        return false;
    }
    if (!s.mm) s.mm = std::make_shared<MotionMatchRun>();
    MotionMatchRun& run = *s.mm;
    const MotionDatabase* before = run.db.get();
    if (!attach_motion_database(run, *c, s.set)) return false;
    if (!s.mm_active || before != run.db.get()) {
        const auto nodes = run.db->animated_nodes();
        s.animated.assign(nodes.begin(), nodes.end());
        s.animated.resize(s.set->nodes.size(), 0);
    }
    const MotionStep step = step_motion_matching(run, *c, *s.set, scene.world_matrix(w.entity), dt, s.pose,
                                                 s.detail > 0.0f ? std::uint8_t{0xff} : std::uint8_t{0});
    w.channels += step.channels;
    w.mm = true;
    w.mm_searched = step.searched;
    w.mm_switched = step.switched;
    s.mm_active = true;
    s.motion = {};
    if (step.root_active) { // root motion from the database (ADR-1589)
        s.motion.active = true;
        auto* t = scene.world().get<scene::Transform>(w.entity);
        const Quat rot = t ? t->rotation : Quat{};
        const Vec3 scl = t ? t->scale : Vec3{1, 1, 1};
        const Vec3 d = step.root_delta;
        s.motion.position = rot.rotate(Vec3{d.x * scl.x, d.y * scl.y, d.z * scl.z});
        s.motion.yaw = step.root_yaw;
        if (w.a->apply_root_motion && t) {
            w.move_root = true;
            s.motion.applied = true;
        }
    }
    s.finished = false;
    w.a->time = run.time;
    apply_hands(scene, w, dt);
    apply_body(scene, w);
    ease_detail(s);
    w.pose_ready = true;
    return true;
}

void evaluate_work(Scene& scene, Work& w, float dt) {
    AnimatorState& s = *w.s;
    AnimatorComponent& a = *w.a;
    s.events.clear();
    update_detail(w, dt);
    if (evaluate_motion_matching(scene, w, dt)) return;
    if (s.mm_active) { // motion matching just stopped: the clip or controller takes over again
        s.mm_active = false;
        mark_animated(s);
    }
    if (s.set && s.ctl.ctrl && s.ctl.cur.state >= 0) {
        evaluate_controller(scene, w, dt);
        return;
    }
    s.motion = {};
    if (!s.set || s.current < 0) return;
    const Clip& clip = s.set->clips[static_cast<std::size_t>(s.current)];
    const float delta = a.playing ? dt * a.speed : 0.0f;
    const bool loop = clip_loops(clip, a.loop); // the clip's import flag wins (ADR-0588)
    if (a.playing) {
        const float cur_weight = s.previous >= 0 && s.fade_duration > 0.0f
                                     ? std::clamp((s.fade_elapsed + std::abs(dt)) / s.fade_duration, 0.0f, 1.0f)
                                     : 1.0f;
        collect_clip_events(clip, a.time, delta, loop, s.clip_fresh, cur_weight, s.events);
        if (s.previous >= 0)
            collect_clip_events(s.set->clips[static_cast<std::size_t>(s.previous)], s.previous_time, delta,
                                clip_loops(s.set->clips[static_cast<std::size_t>(s.previous)], a.loop), false,
                                1.0f - cur_weight, s.events);
        s.clip_fresh = false;
        s.finished = false;
        a.time = advance(a.time, delta, clip_period(clip), loop, s.finished); // ping-pong: 0..2 x duration (ADR-1052)
    } else {
        a.time = wrap_time(a.time, clip_period(clip), loop);
    }

    const std::size_t n = s.set->nodes.size();
    s.pose.resize(n);
    for (std::size_t i = 0; i < n; ++i) s.pose[i] = s.set->nodes[i].rest;
    w.channels += sample(clip, clip_sample_time(clip, a.time), s.pose, s.set->nodes, s.detail > 0.0f ? std::uint8_t{0xff} : std::uint8_t{0});

    if (s.previous >= 0) {
        const Clip& prev = s.set->clips[static_cast<std::size_t>(s.previous)];
        bool prev_done = false;
        if (a.playing) s.previous_time = advance(s.previous_time, delta, clip_period(prev), clip_loops(prev, a.loop), prev_done);
        s.pose_b.resize(n);
        for (std::size_t i = 0; i < n; ++i) s.pose_b[i] = s.set->nodes[i].rest;
        w.channels += sample(prev, clip_sample_time(prev, s.previous_time), s.pose_b, s.set->nodes,
                             s.detail > 0.0f ? std::uint8_t{0xff} : std::uint8_t{0});
        s.fade_elapsed += std::abs(dt);
        const float weight = s.fade_duration > 0.0f ? std::clamp(s.fade_elapsed / s.fade_duration, 0.0f, 1.0f) : 1.0f;
        for (std::size_t i = 0; i < n; ++i)
            if (s.animated[i]) s.pose[i] = blend(s.pose_b[i], s.pose[i], weight);
        if (weight >= 1.0f) {
            s.previous = -1;
            mark_animated(s);
        }
    }

    apply_hands(scene, w, dt);
    apply_body(scene, w);
    ease_detail(s);
    w.pose_ready = true;
}

// Publishes the BodyShape skin scales to the renderer (BodySkinComponent on the Animator
// entity) and drops them when the shape is gone. Runs after evaluation: adding is structural.
void sync_body_skins(Scene& scene, std::span<const Work> work) {
    auto& world = scene.world();
    for (const Work& w : work) {
        const Entity e = w.entity;
        const auto* s = world.get<AnimatorState>(e);
        if (!s || !s->body.active) {
            if (world.has<BodySkinComponent>(e)) world.remove<BodySkinComponent>(e);
            continue;
        }
        auto* out = world.get<BodySkinComponent>(e);
        if (!out) out = &world.add<BodySkinComponent>(e);
        s = world.get<AnimatorState>(e); // the add may have moved columns
        out->joints = s->bindings;
        out->skin = s->body.skin;
        out->girth = s->body.girth;
    }
}

// Adds MorphWeights (rest weights) to bound mesh entities of weight nodes that lack it. True
// when anything was added.
bool add_morph_components(Scene& scene, std::span<const Work> work) {
    std::vector<std::pair<Entity, std::vector<float>>> add;
    for (const Work& w : work) {
        const AnimatorState& s = *w.s;
        if (!s.set) continue;
        for (std::size_t i = 0; i < s.set->nodes.size(); ++i) {
            const AnimationSet::Node& n = s.set->nodes[i];
            if (!n.is_morph() || static_cast<std::size_t>(n.morph_node) >= s.bindings.size()) continue;
            const Entity me = s.bindings[static_cast<std::size_t>(n.morph_node)];
            if (me == Entity{} || scene.world().has<MorphWeightsComponent>(me)) continue;
            auto it = std::find_if(add.begin(), add.end(), [&](const auto& p) { return p.first == me; });
            if (it == add.end()) it = add.insert(add.end(), {me, {}});
            if (it->second.size() <= n.morph_index) it->second.resize(n.morph_index + 1u, 0.0f);
            it->second[n.morph_index] = n.rest.translation.x;
        }
    }
    for (auto& [e, weights] : add) scene.world().add<MorphWeightsComponent>(e).weights = std::move(weights);
    return !add.empty();
}

} // namespace

std::vector<Entity> bind_nodes(Scene& scene, Entity root, std::span<const AnimationSet::Node> nodes) {
    std::vector<Entity> out(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = nodes[i];
        if (node.is_morph()) continue; // weight nodes have no entity
        Entity e;
        const bool parent_known = node.parent >= 0 && static_cast<std::size_t>(node.parent) < i;
        const Entity parent = node.parent < 0 ? root : (parent_known ? out[static_cast<std::size_t>(node.parent)] : Entity{});
        if (parent != Entity{}) e = find_child(scene, parent, node.name);
        if (e == Entity{}) e = find_in_subtree(scene, root, node.name);
        out[i] = e;
    }
    return out;
}

struct AnimationSystem::Impl {
    AnimationSettings settings;
    std::unordered_map<Uuid, std::shared_ptr<const AnimationSet>, UuidHash> sets;     // explicit
    std::unordered_map<Uuid, std::shared_ptr<const AnimationSet>, UuidHash> cache;    // from provider
    struct Retargeted {
        Uuid model, source;
        std::string bone_map;
        std::shared_ptr<const AnimationSet> set;
    };
    std::vector<Retargeted> retargeted; // model + clip_source -> merged set (ADR-0075)
    std::vector<Work> work;
    enum class Stage { Idle, Begun, Evaluated };
    Stage stage{Stage::Idle}; // where update's stages are (ADR-2618)
    std::unordered_map<Uuid, std::shared_ptr<const SpriteSheet>, UuidHash> explicit_sheets;
    std::unordered_map<Uuid, std::shared_ptr<const SpriteSheet>, UuidHash> sheet_cache;
    struct CachedController {
        std::shared_ptr<const Controller> ctrl;
        std::string error;
    };
    std::unordered_map<std::string, std::shared_ptr<const Controller>> explicit_controllers;
    std::unordered_map<std::string, CachedController> controller_cache;

    std::shared_ptr<const Controller> resolve_controller(const std::string& path, std::string& error) {
        error.clear();
        if (path.empty()) return nullptr;
        if (const auto it = explicit_controllers.find(path); it != explicit_controllers.end()) return it->second;
        auto it = controller_cache.find(path);
        if (it == controller_cache.end()) {
            CachedController c;
            if (!settings.controllers) {
                c.error = std::format("{}: no animation controller loader", path);
            } else if (auto text = settings.controllers(path); !text) {
                c.error = std::format("{}: {}", path, text.error().message);
            } else if (auto ctrl = Controller::parse(*text, path); !ctrl) {
                c.error = std::format("{}: {}", path, ctrl.error().message);
            } else {
                c.ctrl = std::move(*ctrl);
            }
            if (!c.error.empty()) GAMUT_LOG_ERROR("animation", "{}", c.error);
            it = controller_cache.emplace(path, std::move(c)).first;
        }
        error = it->second.error;
        return it->second.ctrl;
    }

    std::shared_ptr<const SpriteSheet> resolve_sheet(const Uuid& id) {
        if (id.is_nil()) return nullptr;
        if (const auto it = explicit_sheets.find(id); it != explicit_sheets.end()) return it->second;
        if (const auto it = sheet_cache.find(id); it != sheet_cache.end()) return it->second;
        auto s = settings.sheets ? settings.sheets(id) : nullptr;
        sheet_cache.emplace(id, s);
        return s;
    }

    std::shared_ptr<const AnimationSet> resolve(const Uuid& model) {
        if (const auto it = sets.find(model); it != sets.end()) return it->second;
        if (const auto it = cache.find(model); it != cache.end()) return it->second;
        std::shared_ptr<const AnimationSet> set = settings.provider ? settings.provider(model) : nullptr;
        if (set) {
            for (const Clip& clip : set->clips) {
                if (auto st = validate(clip, set->nodes.size()); !st) {
                    GAMUT_LOG_WARN("animation", "model {}: {}", model.to_string(), st.error().message);
                    set = nullptr;
                    break;
                }
            }
        }
        cache.emplace(model, set);
        return set;
    }

    // The model's set, with `clip_source`'s clips retargeted onto it when set (cached per pair).
    std::shared_ptr<const AnimationSet> resolve_for(const AnimatorComponent& a) {
        auto target = resolve(a.model);
        if (a.clip_source.is_nil() || a.clip_source == a.model || !target) return target;
        for (const Retargeted& r : retargeted)
            if (r.model == a.model && r.source == a.clip_source && r.bone_map == a.bone_map) return r.set;
        std::shared_ptr<const AnimationSet> result = target;
        if (auto src = resolve(a.clip_source); !src) {
            GAMUT_LOG_WARN("animation", "model {}: clip source {} has no animation data (own clips only)",
                            a.model.to_string(), a.clip_source.to_string());
        } else {
            RetargetReport rep;
            const RetargetOptions options{.bone_map = parse_bone_map(a.bone_map)};
            if (auto merged = retarget_set(*src, *target, options, &rep)) {
                GAMUT_LOG_INFO("animation", "retargeted {} clips from {} onto {} ({}/{} bones mapped)", rep.clips,
                                a.clip_source.to_string(), a.model.to_string(), rep.mapped_bones, rep.target_bones);
                result = std::move(merged);
            } else {
                GAMUT_LOG_WARN("animation", "model {}: no bone of clip source {} matches by name (own clips only)",
                                a.model.to_string(), a.clip_source.to_string());
            }
        }
        retargeted.push_back({a.model, a.clip_source, a.bone_map, result});
        return result;
    }

    void forget_retargets(const Uuid& model) {
        std::erase_if(retargeted, [&](const Retargeted& r) { return r.model == model || r.source == model; });
    }

    // Ensures `s` reflects the component (model, bindings, clip). Serial: may read the hierarchy.
    void prepare(Scene& scene, Entity e, AnimatorComponent& a, AnimatorState& s) {
        if (s.model != a.model || s.source != a.clip_source || s.bone_map != a.bone_map || !s.set) {
            auto set = resolve_for(a);
            if (set != s.set || s.model != a.model || s.source != a.clip_source || s.bone_map != a.bone_map) {
                s = AnimatorState{};
                s.model = a.model;
                s.source = a.clip_source;
                s.bone_map = a.bone_map;
                s.set = std::move(set);
            }
        }
        if (!bindings_valid(scene, s, e)) bind_state(scene, s, e);
        if (!a.controller.empty()) {
            std::string error;
            auto ctrl = resolve_controller(a.controller, error);
            if (ctrl != s.ctl.ctrl || s.ctl.path != a.controller) {
                init_controller(s, ctrl, a.controller, std::move(error));
                if (s.ctl.ctrl) {
                    // Start in the state the clip field names (saved scenes, hot reload), else the default.
                    if (const std::int32_t st = s.ctl.ctrl->find_state(a.clip); st >= 0) s.ctl.cur.state = st;
                    a.clip = s.ctl.ctrl->states[static_cast<std::size_t>(s.ctl.cur.state)].name;
                    s.previous = -1;
                    s.current = -1;
                    s.clip_name = a.clip;
                    a.time = 0;
                }
            }
        } else if (!s.ctl.path.empty()) {
            s.ctl = ControllerRun{}; // controller removed: back to plain clip playback
            s.layers.clear();
            s.clip_name.clear();
            s.current = -1;
            mark_animated(s);
        }
        if (s.ctl.ctrl && s.set) {
            resolve_controller_clips(s);
            ControllerRun& r = s.ctl;
            const std::string& cur = r.ctrl->states[static_cast<std::size_t>(r.cur.state)].name;
            if (a.clip != cur) { // the clip field names the state to enter
                const std::int32_t to = r.ctrl->find_state(a.clip);
                const float fade = s.pending_fade >= 0 ? s.pending_fade : a.crossfade;
                if (to >= 0 && !a.clip.empty() && s.clip_name == cur) enter_state(s, a, to, fade, 0.0f);
                else a.clip = cur;
            }
            s.clip_name = a.clip;
            s.pending_fade = -1;
            return;
        }
        sync_clip(s, a);
    }

    // Ensures the entity has an Animator state prepared this frame; null without an Animator.
    AnimatorState* ensure(Scene& scene, Entity e, AnimatorComponent*& a) {
        a = scene.world().alive(e) ? scene.world().get<AnimatorComponent>(e) : nullptr;
        if (!a) return nullptr;
        auto* s = scene.world().get<AnimatorState>(e);
        if (!s) {
            scene.world().add<AnimatorState>(e);
            a = scene.world().get<AnimatorComponent>(e);
            s = scene.world().get<AnimatorState>(e);
        }
        prepare(scene, e, *a, *s);
        return s;
    }
};

AnimationSystem::AnimationSystem(AnimationSettings settings) : impl_(std::make_unique<Impl>()) {
    register_components();
    impl_->settings = std::move(settings);
}
AnimationSystem::~AnimationSystem() = default;

void AnimationSystem::add_set(const Uuid& model, std::shared_ptr<const AnimationSet> set) { impl_->sets[model] = std::move(set); }
void AnimationSystem::invalidate(const Uuid& model) {
    impl_->cache.erase(model);
    impl_->forget_retargets(model);
}
void AnimationSystem::clear_cache() {
    impl_->cache.clear();
    impl_->retargeted.clear();
}
std::shared_ptr<const AnimationSet> AnimationSystem::set(const Uuid& model) { return impl_->resolve(model); }

namespace {
// Morph targets of the mesh `e` addresses (own MeshRenderer, else the first child's with targets).
const AnimationSet::MeshMorphs* morphs_of(Scene& scene, Entity e, const std::function<std::shared_ptr<const AnimationSet>(const Uuid&)>& resolve,
                                          std::shared_ptr<const AnimationSet>& keep) {
    const auto lookup = [&](Entity x) -> const AnimationSet::MeshMorphs* {
        const auto* mr = scene.world().get<scene::MeshRendererComponent>(x);
        if (!mr || mr->mesh_asset.is_nil()) return nullptr;
        auto set = resolve(mr->mesh_asset);
        if (!set || mr->mesh_index >= set->mesh_morphs.size() || set->mesh_morphs[mr->mesh_index].names.empty()) return nullptr;
        keep = std::move(set);
        return &keep->mesh_morphs[mr->mesh_index];
    };
    if (!scene.world().alive(e)) return nullptr;
    if (const auto* m = lookup(e)) return m;
    for (const Entity c : scene.children(e))
        if (const auto* m = lookup(c)) return m;
    return nullptr;
}
} // namespace

std::vector<std::string> AnimationSystem::morph_targets(Scene& scene, Entity e) {
    std::shared_ptr<const AnimationSet> keep;
    const auto* m = morphs_of(scene, e, [&](const Uuid& u) { return impl_->resolve(u); }, keep);
    return m ? m->names : std::vector<std::string>{};
}

bool AnimationSystem::set_morph_weight(Scene& scene, Entity e, std::size_t target, float weight) {
    std::shared_ptr<const AnimationSet> keep;
    const auto* m = morphs_of(scene, e, [&](const Uuid& u) { return impl_->resolve(u); }, keep);
    if (!m || target >= m->names.size() || !std::isfinite(weight)) return false;
    auto* mw = scene.world().get<MorphWeightsComponent>(e);
    if (!mw) {
        mw = &scene.world().add<MorphWeightsComponent>(e);
        mw->weights = m->defaults;
    }
    if (mw->weights.size() < m->names.size()) mw->weights.resize(m->names.size(), 0.0f);
    mw->weights[target] = weight;
    return true;
}

bool AnimationSystem::set_morph_weight(Scene& scene, Entity e, std::string_view target, float weight) {
    const std::vector<std::string> names = morph_targets(scene, e);
    const auto it = std::find(names.begin(), names.end(), target);
    return it != names.end() && set_morph_weight(scene, e, static_cast<std::size_t>(it - names.begin()), weight);
}

float AnimationSystem::detail(const Scene& scene, Entity e) const {
    if (!scene.world().alive(e)) return 1.0f;
    const auto* s = scene.world().get<AnimatorState>(e);
    return s ? s->detail : 1.0f;
}

std::optional<float> AnimationSystem::morph_weight(Scene& scene, Entity e, std::size_t target) {
    std::shared_ptr<const AnimationSet> keep;
    const auto* m = morphs_of(scene, e, [&](const Uuid& u) { return impl_->resolve(u); }, keep);
    if (!m || target >= m->names.size()) return std::nullopt;
    const auto* mw = scene.world().get<MorphWeightsComponent>(e);
    if (mw && target < mw->weights.size()) return mw->weights[target];
    return target < m->defaults.size() ? m->defaults[target] : 0.0f;
}

std::optional<float> AnimationSystem::morph_weight(Scene& scene, Entity e, std::string_view target) {
    const std::vector<std::string> names = morph_targets(scene, e);
    const auto it = std::find(names.begin(), names.end(), target);
    if (it == names.end()) return std::nullopt;
    return morph_weight(scene, e, static_cast<std::size_t>(it - names.begin()));
}

void AnimationSystem::update(Scene& scene, float dt) {
    begin_update(scene, dt);
    evaluate(scene);
    finish_update(scene, dt);
}

void AnimationSystem::begin_update(Scene& scene, float dt) {
    update_sprites(scene, dt);
    update_crowd(scene.world(), dt);
    ecs::World& world = scene.world();
    // Structural changes first: add state to new animators, drop state of removed ones.
    std::vector<Entity> missing, orphans;
    world.each<AnimatorComponent>([&](Entity e, AnimatorComponent&) {
        if (!world.has<AnimatorState>(e)) missing.push_back(e);
    });
    world.each_excluding<AnimatorState>(ecs::World::Exclude<AnimatorComponent>{}, [&](Entity e, AnimatorState&) { orphans.push_back(e); });
    for (const Entity e : missing) world.add<AnimatorState>(e);
    for (const Entity e : orphans) world.remove<AnimatorState>(e);

    auto& work = impl_->work;
    work.clear();
    std::uint32_t lod_skipped = 0;
    world.each<AnimatorComponent, AnimatorState>([&](Entity e, AnimatorComponent& a, AnimatorState& s) {
        // Simulation LOD (ADR-0165): an animator that is not due keeps its last pose this frame.
        const gameplay::LodTick lod = gameplay::simulation_lod_tick(world.get<gameplay::SimulationLodComponent>(e), dt);
        if (!lod.due) {
            ++lod_skipped;
            s.events.clear(); // events belong to the update that fired them
            return;
        }
        Work w{e, &a, &s};
        w.dt = lod.dt;
        if (const auto* sl = world.get<gameplay::SimulationLodComponent>(e)) w.tier = sl->tier;
        work.push_back(w);
    });

    stats_ = {};
    stats_.animators = static_cast<std::uint32_t>(work.size()) + lod_skipped;
    stats_.lod_skipped = lod_skipped;
    for (Work& w : work) {
        impl_->prepare(scene, w.entity, *w.a, *w.s);
        if (!w.s->set) ++stats_.missing_models;
    }
    // Mesh entities whose weights the clips animate need a MorphWeights component; adding it is
    // a structural change, so it happens here, before evaluation.
    (void)add_morph_components(scene, work);
    impl_->stage = Impl::Stage::Begun;
}

// Column pointers of the picked animators, fetched again: other systems may have made
// structural changes between the stages. Animators that went away are dropped.
static void refresh_work(Scene& scene, std::vector<Work>& work) {
    ecs::World& world = scene.world();
    std::erase_if(work, [&](Work& w) {
        w.a = world.alive(w.entity) ? world.get<AnimatorComponent>(w.entity) : nullptr;
        w.s = w.a ? world.get<AnimatorState>(w.entity) : nullptr;
        return !w.a || !w.s;
    });
}

void AnimationSystem::evaluate(Scene& scene) {
    if (impl_->stage != Impl::Stage::Begun) return;
    impl_->stage = Impl::Stage::Evaluated;
    auto& work = impl_->work;
    refresh_work(scene, work);
    jobs::JobSystem* js = impl_->settings.jobs;
    if (js && work.size() >= impl_->settings.parallel_threshold) {
        js->parallel_for(0, work.size(), 8, [&](std::size_t b, std::size_t end) {
            for (std::size_t i = b; i < end; ++i) evaluate_work(scene, work[i], work[i].dt);
        });
    } else {
        for (Work& w : work) evaluate_work(scene, w, w.dt);
    }
}

void AnimationSystem::finish_update(Scene& scene, float dt) {
    if (impl_->stage == Impl::Stage::Idle) return;
    if (impl_->stage == Impl::Stage::Begun) evaluate(scene);
    impl_->stage = Impl::Stage::Idle;
    auto& work = impl_->work;
    refresh_work(scene, work);
    for (Work& w : work) commit(scene, w);
    for (const Work& w : work) {
        stats_.channels_sampled += w.channels;
        stats_.nodes_written += w.written;
        stats_.transitions += w.transitions;
        stats_.events += static_cast<std::uint32_t>(w.s->events.size());
        if (w.s->ctl.ctrl) ++stats_.controlled;
        else if (!w.a->controller.empty()) ++stats_.controller_errors;
        if (w.s->detail < 1.0f) ++stats_.detail_reduced;
        if (w.mm) ++stats_.motion_matching.characters;
        if (w.mm_searched) ++stats_.motion_matching.searches;
        if (w.mm_switched) ++stats_.motion_matching.switches;
    }
    sync_body_skins(scene, work);
    // IK post-processes the pose every animator just wrote (and procedural rigs without one);
    // foot placement sets the foot targets first and tilts the feet after.
    detail::restore_body_ik(scene); // before foot placement reads the pelvis it also moves
    stats_.feet = prepare_foot_placement(scene, impl_->settings.ground, dt);
    stats_.ik = apply_ik(scene, dt);
    finish_foot_placement(scene);
    // Face layers compose through the shared channels (ADR-0363): expression, eyes, a captured
    // performance, then speech.
    const std::uint32_t face = begin_face_frame();
    stats_.expression = apply_expressions(scene, *this, dt, face);
    stats_.eyes = apply_eyes(scene, *this, dt, face);
    stats_.face_performance = apply_face_performance(scene, *this, dt, face); // ADR-1165
    stats_.springs = apply_spring_bones(scene, dt);
    stats_.lipsync = apply_lip_sync(scene, *this, dt, face);
    finish_face_channels(scene.world(), face);
}

bool AnimationSystem::update_entity(Scene& scene, Entity e, float dt) {
    AnimatorComponent* a = nullptr;
    AnimatorState* s = impl_->ensure(scene, e, a);
    if (!s) return false;
    Work w{e, a, s};
    if (std::vector<Work> one{w}; add_morph_components(scene, one)) {
        w.a = scene.world().get<AnimatorComponent>(e);
        w.s = scene.world().get<AnimatorState>(e);
    }
    evaluate_work(scene, w, dt);
    commit(scene, w);
    sync_body_skins(scene, std::span<const Work>(&w, 1));
    s = scene.world().get<AnimatorState>(e);
    a = scene.world().get<AnimatorComponent>(e);
    stats_ = {};
    stats_.animators = 1;
    stats_.missing_models = s->set ? 0 : 1;
    stats_.channels_sampled = w.channels;
    stats_.nodes_written = w.written;
    stats_.transitions = w.transitions;
    stats_.events = static_cast<std::uint32_t>(s->events.size());
    stats_.motion_matching = {w.mm ? 1u : 0u, w.mm_searched ? 1u : 0u, w.mm_switched ? 1u : 0u};
    if (s->ctl.ctrl) stats_.controlled = 1;
    else if (!a->controller.empty()) stats_.controller_errors = 1;
    detail::restore_body_ik(scene); // before foot placement reads the pelvis it also moves
    stats_.feet = prepare_foot_placement(scene, impl_->settings.ground, dt);
    stats_.ik = apply_ik(scene, dt);
    finish_foot_placement(scene);
    // Face layers compose through the shared channels (ADR-0363): expression, eyes, a captured
    // performance, then speech.
    const std::uint32_t face = begin_face_frame();
    stats_.expression = apply_expressions(scene, *this, dt, face);
    stats_.eyes = apply_eyes(scene, *this, dt, face);
    stats_.face_performance = apply_face_performance(scene, *this, dt, face); // ADR-1165
    stats_.springs = apply_spring_bones(scene, dt);
    stats_.lipsync = apply_lip_sync(scene, *this, dt, face);
    finish_face_channels(scene.world(), face);
    return true;
}

std::vector<AnimationEvent> AnimationSystem::events(Scene& scene, Entity e) {
    if (!scene.world().alive(e)) return {};
    const auto* s = scene.world().get<AnimatorState>(e);
    return s ? s->events : std::vector<AnimationEvent>{};
}

RootMotion AnimationSystem::root_motion(Scene& scene, Entity e) {
    if (!scene.world().alive(e)) return {};
    const auto* s = scene.world().get<AnimatorState>(e);
    return s ? s->motion : RootMotion{};
}

bool AnimationSystem::play(Scene& scene, Entity e, std::string_view clip, float fade, bool restart) {
    auto* a = scene.world().alive(e) ? scene.world().get<AnimatorComponent>(e) : nullptr;
    if (!a) return false;
    // Controller mode: `clip` names a state. A controller that failed to load falls back to
    // plain clip playback below, as evaluation does.
    if (AnimatorState* s = a->controller.empty() ? nullptr : impl_->ensure(scene, e, a); s && s->ctl.ctrl) {
        const std::int32_t to = s->ctl.ctrl->find_state(clip);
        if (to < 0 || !s->set) return false;
        a->playing = true;
        if (to == s->ctl.cur.state && !restart) return true;
        enter_state(*s, *a, to, fade < 0 ? a->crossfade : fade, 0.0f);
        return true;
    }
    auto set = impl_->resolve_for(*a);
    if (!set || set->find_clip(clip) < 0) return false;
    auto* s = scene.world().get<AnimatorState>(e);
    if (!s) {
        scene.world().add<AnimatorState>(e);
        a = scene.world().get<AnimatorComponent>(e);
        s = scene.world().get<AnimatorState>(e);
    }
    a->playing = true;
    if (a->clip == clip) {
        if (restart) {
            a->time = a->speed < 0.0f ? set->clips[static_cast<std::size_t>(set->find_clip(clip))].duration : 0.0f;
            s->finished = false;
            s->clip_fresh = true;
        }
        return true;
    }
    a->clip = std::string(clip);
    s->pending_fade = fade;
    impl_->prepare(scene, e, *a, *s);
    if (!restart && s->previous >= 0) a->time = wrap_time(s->previous_time, set->clips[static_cast<std::size_t>(s->current)].duration, a->loop);
    return true;
}

AnimatorStatus AnimationSystem::status(Scene& scene, Entity e) {
    AnimatorStatus st;
    auto* a = scene.world().alive(e) ? scene.world().get<AnimatorComponent>(e) : nullptr;
    if (!a) return st;
    if (auto* s = scene.world().get<AnimatorState>(e); s && s->ctl.ctrl && s->set && s->ctl.cur.state >= 0) {
        ControllerRun& r = s->ctl;
        st.valid = true;
        st.controlled = true;
        st.state = r.ctrl->states[static_cast<std::size_t>(r.cur.state)].name;
        st.clip = st.state;
        st.normalized_time = r.cur.norm;
        st.time = a->time;
        st.duration = state_weights(r, s->set.get(), r.cur.state);
        st.playing = a->playing;
        st.looping = state_loops(r, r.cur.state);
        st.finished = r.cur.finished;
        st.bound_nodes = s->bound;
        for (const auto v : s->animated) st.animated_nodes += v;
        if (r.fading && r.fade_duration > 0.0f) st.blend = std::clamp(r.fade_elapsed / r.fade_duration, 0.0f, 1.0f);
        else if (r.inertia.active()) st.blend = r.inertia.progress();
        return st;
    }
    st.clip = a->clip;
    st.time = a->time;
    st.playing = a->playing;
    st.looping = a->loop;
    auto set = impl_->resolve_for(*a);
    st.valid = set != nullptr;
    if (set) {
        if (const std::int32_t ci = set->find_clip(a->clip); ci >= 0) {
            st.duration = set->clips[static_cast<std::size_t>(ci)].duration;
            st.looping = clip_loops(set->clips[static_cast<std::size_t>(ci)], a->loop);
        }
    }
    if (const auto* s = scene.world().get<AnimatorState>(e)) {
        st.finished = s->finished;
        st.bound_nodes = s->bound;
        for (const auto v : s->animated) st.animated_nodes += v;
        if (s->previous >= 0 && s->fade_duration > 0.0f) st.blend = std::clamp(s->fade_elapsed / s->fade_duration, 0.0f, 1.0f);
    }
    return st;
}

std::vector<std::string> AnimationSystem::clips(Scene& scene, Entity e) {
    std::vector<std::string> out;
    const auto* a = scene.world().get<AnimatorComponent>(e);
    if (!a) return out;
    if (auto set = impl_->resolve_for(*a))
        for (const Clip& c : set->clips) out.push_back(c.name);
    return out;
}

void AnimationSystem::add_controller(std::string path, std::shared_ptr<const Controller> controller) {
    impl_->explicit_controllers[std::move(path)] = std::move(controller);
}
void AnimationSystem::reload_controllers() { impl_->controller_cache.clear(); }
std::shared_ptr<const Controller> AnimationSystem::controller(std::string_view path, std::string* error) {
    std::string err;
    auto c = impl_->resolve_controller(std::string(path), err);
    if (error) *error = std::move(err);
    return c;
}

namespace {
ControllerRun* run_of(AnimatorState* s) { return s && s->ctl.ctrl ? &s->ctl : nullptr; }
} // namespace

bool AnimationSystem::set_parameter(Scene& scene, Entity e, std::string_view name, float value) {
    AnimatorComponent* a = nullptr;
    ControllerRun* r = run_of(impl_->ensure(scene, e, a));
    if (!r) return false;
    const std::int32_t i = r->ctrl->find_parameter(name);
    if (i < 0) return false;
    if (!std::isfinite(value)) value = 0;
    switch (r->ctrl->parameters[static_cast<std::size_t>(i)].type) {
    case ParamType::Float: break;
    case ParamType::Int: value = std::round(value); break;
    case ParamType::Bool:
    case ParamType::Trigger: value = value != 0.0f ? 1.0f : 0.0f; break;
    }
    r->params[static_cast<std::size_t>(i)] = value;
    return true;
}

bool AnimationSystem::set_trigger(Scene& scene, Entity e, std::string_view name) {
    AnimatorComponent* a = nullptr;
    ControllerRun* r = run_of(impl_->ensure(scene, e, a));
    if (!r) return false;
    const std::int32_t i = r->ctrl->find_parameter(name);
    if (i < 0 || r->ctrl->parameters[static_cast<std::size_t>(i)].type != ParamType::Trigger) return false;
    r->params[static_cast<std::size_t>(i)] = 1;
    return true;
}

bool AnimationSystem::reset_trigger(Scene& scene, Entity e, std::string_view name) {
    AnimatorComponent* a = nullptr;
    ControllerRun* r = run_of(impl_->ensure(scene, e, a));
    if (!r) return false;
    const std::int32_t i = r->ctrl->find_parameter(name);
    if (i < 0 || r->ctrl->parameters[static_cast<std::size_t>(i)].type != ParamType::Trigger) return false;
    r->params[static_cast<std::size_t>(i)] = 0;
    return true;
}

bool AnimationSystem::set_layer_weight(Scene& scene, Entity e, std::string_view layer, float weight) {
    AnimatorComponent* a = nullptr;
    AnimatorState* s = impl_->ensure(scene, e, a);
    ControllerRun* r = run_of(s);
    if (!r) return false;
    const std::int32_t i = r->ctrl->find_layer(layer);
    if (i < 0 || static_cast<std::size_t>(i) >= s->layers.size()) return false;
    s->layers[static_cast<std::size_t>(i)].weight = std::isfinite(weight) ? std::clamp(weight, 0.0f, 1.0f) : 0.0f;
    return true;
}

std::optional<float> AnimationSystem::layer_weight(Scene& scene, Entity e, std::string_view layer) {
    AnimatorComponent* a = nullptr;
    AnimatorState* s = impl_->ensure(scene, e, a);
    ControllerRun* r = run_of(s);
    if (!r) return std::nullopt;
    const std::int32_t i = r->ctrl->find_layer(layer);
    if (i < 0 || static_cast<std::size_t>(i) >= s->layers.size()) return std::nullopt;
    return s->layers[static_cast<std::size_t>(i)].weight;
}

std::optional<float> AnimationSystem::parameter(Scene& scene, Entity e, std::string_view name) {
    AnimatorComponent* a = nullptr;
    ControllerRun* r = run_of(impl_->ensure(scene, e, a));
    if (!r) return std::nullopt;
    const std::int32_t i = r->ctrl->find_parameter(name);
    if (i < 0) return std::nullopt;
    return r->params[static_cast<std::size_t>(i)];
}

MotionMatchingStatus AnimationSystem::motion_matching_status(Scene& scene, Entity e) {
    MotionMatchingStatus out;
    AnimatorComponent* a = nullptr;
    AnimatorState* s = impl_->ensure(scene, e, a);
    if (!s || !scene.world().has<MotionMatchingComponent>(e) || !s->mm) return out;
    const MotionMatchRun& run = *s->mm;
    out.error = run.error;
    out.active = s->mm_active && run.db && run.frame >= 0;
    if (!run.db) return out;
    out.database_frames = static_cast<std::uint32_t>(run.db->frames());
    if (run.frame >= 0 && s->set) {
        const auto& r = run.db->range_of(static_cast<std::size_t>(run.frame));
        out.clip = s->set->clips[static_cast<std::size_t>(r.clip)].name;
        out.mirrored = r.mirrored;
    }
    out.time = run.time;
    out.cost = run.cost;
    out.speed = run.speed;
    out.rate = run.rate;
    out.switches = run.switches;
    return out;
}

ControllerStatus AnimationSystem::controller_status(Scene& scene, Entity e) {
    ControllerStatus out;
    AnimatorComponent* a = nullptr;
    AnimatorState* s = impl_->ensure(scene, e, a);
    if (!s) return out;
    out.controller = a->controller;
    out.error = s->ctl.error;
    ControllerRun* r = run_of(s);
    if (!r) return out;
    const Controller& c = *r->ctrl;
    out.valid = true;
    for (const ControllerState& st : c.states) {
        out.states.push_back(st.name);
        out.root_motion_states.push_back(st.root_motion ? 1 : 0);
    }
    if (s->set && r->root >= 0 && static_cast<std::size_t>(r->root) < s->set->nodes.size())
        out.root_node = s->set->nodes[static_cast<std::size_t>(r->root)].name;
    for (std::size_t i = 0; i < c.parameters.size(); ++i)
        out.parameters.push_back({c.parameters[i].name, c.parameters[i].type, r->params[i]});
    if (r->cur.state < 0) return out;
    out.state = c.states[static_cast<std::size_t>(r->cur.state)].name;
    out.normalized_time = r->cur.norm;
    if (r->fading) {
        out.blend = r->fade_duration > 0 ? std::clamp(r->fade_elapsed / r->fade_duration, 0.0f, 1.0f) : 1.0f;
        out.previous_state = r->frozen ? std::string("(blend)") : c.states[static_cast<std::size_t>(r->prev.state)].name;
    } else if (r->inertia.active()) {
        out.blend = r->inertia.progress();
        out.previous_state = "(inertial)";
    }
    for (std::size_t i = 0; i < c.layers.size() && i < s->layers.size(); ++i) {
        const LayerRun& lr = s->layers[i];
        ControllerStatus::Layer l;
        l.name = c.layers[i].name;
        l.blend = c.layers[i].blend;
        l.weight = lr.weight;
        l.effective_weight = std::clamp(lr.weight, 0.0f, 1.0f);
        if (!c.layers[i].weight_parameter.empty())
            l.effective_weight *= std::clamp(r->params[static_cast<std::size_t>(c.find_parameter(c.layers[i].weight_parameter))], 0.0f, 1.0f);
        if (lr.run.ctrl && lr.run.cur.state >= 0) {
            const Controller& m = *lr.run.ctrl;
            l.state = m.states[static_cast<std::size_t>(lr.run.cur.state)].name;
            l.normalized_time = lr.run.cur.norm;
            if (lr.run.fading) {
                l.blend_progress = lr.run.fade_duration > 0 ? std::clamp(lr.run.fade_elapsed / lr.run.fade_duration, 0.0f, 1.0f) : 1.0f;
                l.previous_state = lr.run.frozen ? std::string("(blend)") : m.states[static_cast<std::size_t>(lr.run.prev.state)].name;
            }
            for (const ControllerState& st : m.states) l.states.push_back(st.name);
        }
        for (const float v : lr.influence) l.affected_nodes += v > 0 ? 1u : 0u;
        out.layers.push_back(std::move(l));
    }
    if (!s->set) return out;
    resolve_controller_clips(*s);
    (void)state_weights(*r, s->set.get(), r->cur.state);
    const ControllerState& st = c.states[static_cast<std::size_t>(r->cur.state)];
    const auto& clips = r->clips[static_cast<std::size_t>(r->cur.state)];
    for (std::size_t i = 0; i < clips.size() && i < r->weights.size(); ++i)
        out.weights.push_back({st.motion == MotionType::Clip ? st.clip : st.points[i].clip, r->weights[i], clips[i] < 0});
    return out;
}

ControllerLoader directory_loader(std::filesystem::path assets_root) {
    return [root = std::move(assets_root)](std::string_view path) -> Result<std::string> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        return fs::read_text(root / *clean, 16u * 1024u * 1024u);
    };
}

void bind(Scene& scene, AnimationSystem* system) {
    if (auto* b = scene.world().resource<SystemBinding>()) b->system = system;
    else scene.world().set_resource<SystemBinding>().system = system;
}

AnimationSystem* system_of(Scene& scene) {
    const auto* b = scene.world().resource<SystemBinding>();
    return b ? b->system : nullptr;
}

static gameplay::SystemOptions animation_evaluate_options() {
    gameplay::SystemOptions o;
    o.parallel = true;
    o.after = {"animation.begin"};
    o.reads = {"Transform", "Hierarchy", "SimulationLodComponent", "BodyShapeComponent", "HandPoseComponent",
               "MotionMatchingComponent"};
    o.writes = {"AnimatorComponent", "AnimatorState", "animation"};
    return o;
}

void add_animation_systems(gameplay::Simulation& sim, AnimationSystem& system) {
    AnimationSystem* sys = &system;
    sim.add_system("animation.begin", gameplay::Phase::Update, [sys](Scene& scene, const gameplay::FrameTime& t) {
        if (system_of(scene) != sys) bind(scene, sys);
        sys->begin_update(scene, static_cast<float>(t.dt));
    });
    sim.add_system(
        "animation.evaluate", gameplay::Phase::Update, [sys](Scene& scene, const gameplay::FrameTime&) { sys->evaluate(scene); },
        animation_evaluate_options());
    gameplay::SystemOptions finish;
    finish.after = {"animation.evaluate"};
    sim.add_system(
        "animation.update", gameplay::Phase::Update,
        [sys](Scene& scene, const gameplay::FrameTime& t) { sys->finish_update(scene, static_cast<float>(t.dt)); }, finish);
}

void skeleton_lines(Scene& scene, const std::function<void(Vec3, Vec3)>& emit) {
    scene.world().each<AnimatorState>([&](Entity, AnimatorState& s) {
        if (!s.set) return;
        for (std::size_t i = 0; i < s.bindings.size() && i < s.set->nodes.size(); ++i) {
            const std::int32_t p = s.set->nodes[i].parent;
            if (p < 0 || static_cast<std::size_t>(p) >= s.bindings.size()) continue;
            const Entity a = s.bindings[i], b = s.bindings[static_cast<std::size_t>(p)];
            if (a == Entity{} || b == Entity{}) continue;
            const auto* wa = scene.world().get<scene::WorldTransform>(a);
            const auto* wb = scene.world().get<scene::WorldTransform>(b);
            if (!wa || !wb) continue;
            emit(wb->matrix.transform_point({}), wa->matrix.transform_point({}));
        }
    });
}

} // namespace gamut::animation

// ---- sprite animation ------------------------------------------------------------------------

namespace gamut::animation {

namespace {
// Runtime state: the clip last applied, to restart time when the component's clip changes.
struct SpriteAnimatorState {
    std::string clip;
    bool started{false};
};
} // namespace

void AnimationSystem::add_sheet(const Uuid& id, std::shared_ptr<const SpriteSheet> data) { impl_->explicit_sheets[id] = std::move(data); }
void AnimationSystem::clear_sheets() { impl_->sheet_cache.clear(); }
std::shared_ptr<const SpriteSheet> AnimationSystem::sheet(const Uuid& id) { return impl_->resolve_sheet(id); }

void AnimationSystem::update_sprites(Scene& scene, float dt) {
    auto& w = scene.world();
    std::vector<Entity> fresh;
    w.each<SpriteAnimatorComponent>([&](Entity e, SpriteAnimatorComponent& a) {
        auto* sp = w.get<scene::SpriteComponent>(e);
        if (!sp) return;
        const auto sheet = impl_->resolve_sheet(a.sheet);
        if (!sheet) return;
        auto* st = w.get<SpriteAnimatorState>(e);
        if (!st) {
            fresh.push_back(e);
        } else if (st->clip != a.clip) {
            if (st->started) a.time = 0; // a clip change restarts; a loaded time is kept
            st->clip = a.clip;
        }
        if (st) st->started = true;
        if (!sheet->texture.is_nil()) sp->texture_asset = sheet->texture;
        const SpriteClip* clip = a.clip.empty() ? nullptr : sheet->find(a.clip);
        if (!clip) {
            apply_sprite_frame(*sheet, a.frame, *sp);
            return;
        }
        if (a.playing && dt != 0) {
            a.time += dt * a.speed;
            // Keep looping clocks small so float precision never degrades.
            const float dur = clip->duration();
            if (clip->loop && dur > 0 && std::fabs(a.time) > dur * 1024) a.time = std::fmod(a.time, dur);
            if (!clip->loop && dur > 0) a.time = std::clamp(a.time, 0.0f, dur);
        }
        apply_sprite_frame(*sheet, clip->frames[clip_frame_at(*clip, a.time)], *sp);
    });
    for (const Entity e : fresh) {
        auto& st = w.add<SpriteAnimatorState>(e);
        st.clip = w.get<SpriteAnimatorComponent>(e)->clip;
        st.started = true;
    }
}

bool AnimationSystem::play_sprite(Scene& scene, Entity e, std::string_view clip, bool restart) {
    auto& w = scene.world();
    auto* a = w.alive(e) ? w.get<SpriteAnimatorComponent>(e) : nullptr;
    if (!a) return false;
    const auto sheet = impl_->resolve_sheet(a->sheet);
    if (!sheet || !sheet->find(clip)) return false;
    if (a->clip != clip || restart) a->time = 0;
    a->clip = std::string(clip);
    a->playing = true;
    if (auto* st = w.get<SpriteAnimatorState>(e)) st->clip = a->clip; // time already reset
    return true;
}

SpriteAnimatorStatus AnimationSystem::sprite_status(Scene& scene, Entity e) {
    SpriteAnimatorStatus out;
    auto& w = scene.world();
    const auto* a = w.alive(e) ? w.get<SpriteAnimatorComponent>(e) : nullptr;
    if (!a) return out;
    const auto sheet = impl_->resolve_sheet(a->sheet);
    if (!sheet) return out;
    out.valid = true;
    out.playing = a->playing;
    out.time = a->time;
    const SpriteClip* clip = a->clip.empty() ? nullptr : sheet->find(a->clip);
    if (!clip) {
        out.frame = std::min(a->frame, sheet->frame_count() - 1);
        return out;
    }
    out.clip = clip->name;
    out.duration = clip->duration();
    out.looping = clip->loop;
    out.clip_frame = clip_frame_at(*clip, a->time);
    out.frame = clip->frames[out.clip_frame];
    out.finished = !clip->loop && (a->speed >= 0 ? a->time >= out.duration : a->time <= 0);
    return out;
}

std::vector<std::string> AnimationSystem::sprite_clips(Scene& scene, Entity e) {
    std::vector<std::string> out;
    auto& w = scene.world();
    const auto* a = w.alive(e) ? w.get<SpriteAnimatorComponent>(e) : nullptr;
    if (!a) return out;
    if (const auto sheet = impl_->resolve_sheet(a->sheet))
        for (const auto& c : sheet->clips) out.push_back(c.name);
    return out;
}

} // namespace gamut::animation
