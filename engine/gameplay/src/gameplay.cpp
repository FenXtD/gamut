// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameplay/gameplay.hpp"

#include <unordered_map>
#include <utility>
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/gameplay/water.hpp"

#include "gamut/core/jobs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <cmath>

namespace gamut::gameplay {

using json::Value;

void Simulation::add_system(std::string name, Phase phase, SystemFn fn) {
    add_system(std::move(name), phase, std::move(fn), SystemOptions{});
}

void Simulation::add_system(std::string name, Phase phase, SystemFn fn, SystemOptions options) {
    const char* zone = profiler::intern("system." + name);
    options.interval = std::max<std::uint32_t>(options.interval, 1);
    options.offset %= options.interval;
    SystemInfo info;
    info.name = std::move(name);
    info.phase = phase;
    info.fn = std::move(fn);
    info.zone = zone;
    info.options = std::move(options);
    systems_.push_back(std::move(info));
    order_dirty_ = true;
}

SystemInfo* Simulation::find(std::string_view name) {
    for (auto& s : systems_)
        if (s.name == name) return &s;
    return nullptr;
}

// Input for fixed frames (ADR-2613): the host's source is sampled once per tick() and handed to
// the frames that tick runs, with edges taken against the last frame that ran rather than the
// last tick, so no press is lost or repeated when ticks and frames do not line up.
class Simulation::FrameInput final : public InputSource {
public:
    void capture(const InputSource& in) {
        inner_ = &in;
        InputState next = sample_input(in);
        if (!consumed_) {
            // No frame ran since the last sample: keep what it held, so a press and release
            // between two frames still reaches the next one (the release follows a frame later).
            for (auto& k : cur_.keys)
                if (!has(next, k)) next.keys.push_back(std::move(k));
            next.mouse |= cur_.mouse;
            for (std::size_t p = 0; p < next.pads.size(); ++p) {
                next.pads[p].buttons |= cur_.pads[p].buttons;
                next.pads[p].connected = next.pads[p].connected || cur_.pads[p].connected;
            }
        }
        cur_ = std::move(next);
        consumed_ = false;
        delta_ = delta_ + cur_.mouse_delta;
        wheel_ += in.mouse_wheel();
        text_ += in.text_input();
    }
    void end_frame() {
        prev_ = cur_;
        consumed_ = true;
        delta_ = {};
        wheel_ = 0;
        text_.clear();
    }
    void reset() {
        cur_ = prev_ = {};
        end_frame();
    }
    [[nodiscard]] bool key_down(std::string_view k) const override { return has(cur_, k); }
    [[nodiscard]] bool key_pressed(std::string_view k) const override { return has(cur_, k) && !has(prev_, k); }
    [[nodiscard]] bool key_released(std::string_view k) const override { return !has(cur_, k) && has(prev_, k); }
    [[nodiscard]] bool mouse_down(int b) const override { return bit(cur_, b); }
    [[nodiscard]] bool mouse_pressed(int b) const override { return bit(cur_, b) && !bit(prev_, b); }
    [[nodiscard]] bool mouse_released(int b) const override { return !bit(cur_, b) && bit(prev_, b); }
    [[nodiscard]] math::Vec2 mouse_position() const override { return cur_.mouse_position; }
    [[nodiscard]] math::Vec2 mouse_delta() const override { return delta_; }
    [[nodiscard]] float mouse_wheel() const override { return wheel_; }
    [[nodiscard]] bool gamepad_connected(int pad) const override {
        return pad >= 0 && pad < kMaxGamepads && cur_.pads[static_cast<std::size_t>(pad)].connected;
    }
    [[nodiscard]] bool gamepad_button(int pad, int button, bool previous = false) const override {
        if (pad < 0 || pad >= kMaxGamepads || button < 0 || button >= kGamepadButtonCount) return false;
        return ((previous ? prev_ : cur_).pads[static_cast<std::size_t>(pad)].buttons >> button) & 1u;
    }
    [[nodiscard]] float gamepad_axis(int pad, int axis, bool previous = false) const override {
        if (pad < 0 || pad >= kMaxGamepads || axis < 0 || axis >= kGamepadAxisCount) return 0;
        return (previous ? prev_ : cur_).pads[static_cast<std::size_t>(pad)].axes[static_cast<std::size_t>(axis)];
    }
    [[nodiscard]] int touch_count() const override { return inner_ ? inner_->touch_count() : 0; }
    [[nodiscard]] Touch touch(int i) const override { return inner_ ? inner_->touch(i) : Touch{}; }
    [[nodiscard]] std::string_view text_input() const override { return text_; }
    [[nodiscard]] std::string_view text_composition() const override { return inner_ ? inner_->text_composition() : std::string_view{}; }
    [[nodiscard]] std::size_t text_composition_cursor() const override { return inner_ ? inner_->text_composition_cursor() : 0; }
    [[nodiscard]] std::string clipboard_text() const override { return inner_ ? inner_->clipboard_text() : std::string{}; }
    void set_clipboard_text(std::string_view utf8) const override {
        if (inner_) inner_->set_clipboard_text(utf8);
    }
    [[nodiscard]] const XrState* xr() const override { return inner_ ? inner_->xr() : nullptr; }
    void xr_vibrate(int hand, float amplitude, float seconds) const override {
        if (inner_) inner_->xr_vibrate(hand, amplitude, seconds);
    }

private:
    static bool has(const InputState& s, std::string_view k) { return std::find(s.keys.begin(), s.keys.end(), k) != s.keys.end(); }
    static bool bit(const InputState& s, int b) { return b >= 0 && b < 8 && ((s.mouse >> b) & 1); }
    const InputSource* inner_{nullptr};
    InputState cur_, prev_;
    math::Vec2 delta_{};
    float wheel_{0};
    std::string text_;
    bool consumed_{true};
};

void Simulation::reset() noexcept {
    before_step_.clear();
    moving_.clear();
    shown_.clear();
    accumulator_ = 0;
    frame_accumulator_ = 0;
    if (frame_input_) frame_input_->reset();
    time_ = {};
    fixed_steps_ = 0;
    for (auto& s : systems_) {
        s.passes = 0;
        s.runs = 0;
        s.pending_dt = 0;
    }
}

// Stable topological sort per phase (Kahn's algorithm, ready systems taken in registration
// order). Members of a cycle are appended in registration order and reported.
void Simulation::build_order() {
    if (!order_dirty_) return;
    order_dirty_ = false;
    diagnostics_.clear();
    for (std::size_t p = 0; p < order_.size(); ++p) {
        auto& order = order_[p];
        order.clear();
        std::vector<std::size_t> members;
        for (std::size_t i = 0; i < systems_.size(); ++i)
            if (static_cast<std::size_t>(systems_[i].phase) == p) members.push_back(i);
        if (members.empty()) continue;
        const auto local = [&](std::string_view name) -> std::ptrdiff_t {
            for (std::size_t k = 0; k < members.size(); ++k)
                if (systems_[members[k]].name == name) return static_cast<std::ptrdiff_t>(k);
            return -1;
        };
        std::vector<std::vector<std::size_t>> edges(members.size()); // a -> b: a runs before b
        std::vector<std::size_t> indegree(members.size(), 0);
        const auto edge = [&](std::size_t a, std::size_t b) {
            if (a == b) return;
            if (std::find(edges[a].begin(), edges[a].end(), b) != edges[a].end()) return;
            edges[a].push_back(b);
            ++indegree[b];
        };
        for (std::size_t k = 0; k < members.size(); ++k) {
            const SystemInfo& s = systems_[members[k]];
            for (const auto& a : s.options.after) {
                const auto o = local(a);
                if (o < 0) diagnostics_.push_back("system '" + s.name + "': after '" + a + "' is not in its phase");
                else edge(static_cast<std::size_t>(o), k);
            }
            for (const auto& b : s.options.before) {
                const auto o = local(b);
                if (o < 0) diagnostics_.push_back("system '" + s.name + "': before '" + b + "' is not in its phase");
                else edge(k, static_cast<std::size_t>(o));
            }
        }
        // Members of cycles: whatever Kahn's algorithm cannot remove.
        std::vector<std::size_t> in = indegree;
        std::vector<bool> removed(members.size(), false);
        for (bool progress = true; progress;) {
            progress = false;
            for (std::size_t k = 0; k < members.size(); ++k)
                if (!removed[k] && in[k] == 0) {
                    removed[k] = true;
                    progress = true;
                    for (const std::size_t b : edges[k]) --in[b];
                }
        }
        // Each system is placed in registration order, right after the systems it must follow
        // (placed first, recursively), so constraints move as few systems as possible.
        std::vector<std::vector<std::size_t>> preds(members.size());
        for (std::size_t k = 0; k < members.size(); ++k)
            for (const std::size_t b : edges[k]) preds[b].push_back(k);
        for (auto& pr : preds) std::sort(pr.begin(), pr.end());
        std::vector<bool> placed(members.size(), false);
        const auto place = [&](auto&& self, std::size_t k) -> void {
            if (placed[k] || !removed[k]) return;
            placed[k] = true;
            for (const std::size_t q : preds[k]) self(self, q);
            order.push_back(members[k]);
        };
        // A system's predecessors are emitted before it, so mark-then-recurse is safe in a DAG.
        for (std::size_t k = 0; k < members.size(); ++k) {
            if (placed[k] || !removed[k]) continue;
            place(place, k);
        }
        std::string cycle;
        for (std::size_t k = 0; k < members.size(); ++k)
            if (!removed[k]) {
                if (!cycle.empty()) cycle += ", ";
                cycle += systems_[members[k]].name;
                order.push_back(members[k]);
            }
        if (!cycle.empty()) diagnostics_.push_back("ordering cycle among: " + cycle + " (registration order kept)");

        // Batches (ADR-0305): consecutive parallel systems join the current batch while they do
        // not conflict with, or have an ordering constraint against, any of its members.
        auto& batches = batches_[p];
        batches.clear();
        const auto touches = [](const std::vector<std::string>& keys, const std::string& k) {
            return std::find(keys.begin(), keys.end(), k) != keys.end() ||
                   std::find(keys.begin(), keys.end(), "*") != keys.end() || (k == "*" && !keys.empty());
        };
        const auto conflict = [&](const SystemOptions& a, const SystemOptions& b) {
            for (const auto& w : a.writes)
                if (touches(b.writes, w) || touches(b.reads, w)) return true;
            for (const auto& w : b.writes)
                if (touches(a.reads, w)) return true;
            return false;
        };
        const auto ordered = [&](const SystemInfo& a, const SystemInfo& b) {
            const auto names = [](const std::vector<std::string>& v, const std::string& n) {
                return std::find(v.begin(), v.end(), n) != v.end();
            };
            return names(a.options.after, b.name) || names(a.options.before, b.name) || names(b.options.after, a.name) ||
                   names(b.options.before, a.name);
        };
        for (const std::size_t i : order) {
            const SystemInfo& s = systems_[i];
            bool join = s.options.parallel && !batches.empty() && systems_[batches.back().front()].options.parallel;
            if (join)
                for (const std::size_t m : batches.back())
                    if (conflict(s.options, systems_[m].options) || ordered(s, systems_[m])) {
                        join = false;
                        break;
                    }
            if (join) batches.back().push_back(i);
            else batches.push_back({i});
        }
    }
}

std::vector<std::vector<std::string>> Simulation::schedule_batches(Phase phase) {
    build_order();
    std::vector<std::vector<std::string>> out;
    for (const auto& b : batches_[static_cast<std::size_t>(phase)]) {
        auto& names = out.emplace_back();
        for (const std::size_t i : b) names.push_back(systems_[i].name);
    }
    return out;
}

std::vector<std::string> Simulation::schedule(Phase phase) {
    build_order();
    std::vector<std::string> names;
    for (const std::size_t i : order_[static_cast<std::size_t>(phase)]) names.push_back(systems_[i].name);
    return names;
}

// Runs one system; a parallel one runs under its declared-access check when enabled (ADR-2303).
void Simulation::run_system(scene::Scene& scene, SystemInfo& s, const FrameTime& t) {
    profiler::ScopedZone zone(s.zone ? s.zone : "system");
    if constexpr (ecs::kAccessChecks) {
        if (s.options.parallel) {
            if (!s.access) {
                std::vector<std::string> keys = s.options.reads;
                keys.insert(keys.end(), s.options.writes.begin(), s.options.writes.end());
                s.access = std::make_shared<ecs::AccessCheck>(std::move(keys));
            }
            const ecs::World::AccessScope scope(scene.world(), *s.access);
            s.fn(scene, t);
            return;
        }
    }
    s.fn(scene, t);
}

// Reports new undeclared components once, after the system's batch has finished.
void Simulation::report_access(SystemInfo& s) {
    if (!s.access) return;
    const auto& undeclared = s.access->undeclared();
    if (undeclared.size() <= s.access_reported) return;
    std::string names;
    for (std::size_t i = s.access_reported; i < undeclared.size(); ++i)
        names += (names.empty() ? "" : ", ") + undeclared[i];
    s.access_reported = undeclared.size();
    std::string message = "parallel system " + s.name + " touches components its reads and writes do not name: " + names;
    GAMUT_LOG_WARN("gameplay", "{} (ADR-2303)", message);
    runtime_diagnostics_.push_back(std::move(message));
}

const std::vector<std::string>& Simulation::schedule_diagnostics() {
    build_order();
    if (!runtime_diagnostics_.empty()) {
        for (auto& d : runtime_diagnostics_)
            if (std::find(diagnostics_.begin(), diagnostics_.end(), d) == diagnostics_.end()) diagnostics_.push_back(std::move(d));
        runtime_diagnostics_.clear();
    }
    return diagnostics_;
}

void Simulation::run_phase(scene::Scene& scene, Phase phase, const FrameTime& t) {
    build_order();
    // Decides on the calling thread whether `s` runs this pass and with which delta.
    const auto due = [&](SystemInfo& s, FrameTime& st) {
        if (!s.enabled || !s.fn) return false;
        const std::uint32_t interval = s.options.interval;
        const std::uint64_t pass = s.passes++;
        st = t;
        if (interval > 1) {
            s.pending_dt += t.dt;
            if ((pass + s.options.offset) % interval != 0) return false;
            st.dt = static_cast<float>(s.pending_dt);
            s.pending_dt = 0;
        }
        ++s.runs;
        return true;
    };
    const bool workers = jobs && jobs->worker_count() > 0;
    struct Run {
        SystemInfo* system;
        FrameTime time;
    };
    std::vector<Run> runs;
    for (const auto& batch : batches_[static_cast<std::size_t>(phase)]) {
        runs.clear();
        for (const std::size_t i : batch) {
            FrameTime st;
            if (due(systems_[i], st)) runs.push_back({&systems_[i], st});
        }
        if (runs.size() < 2 || !workers) {
            for (const Run& r : runs) run_system(scene, *r.system, r.time);
            for (const Run& r : runs) report_access(*r.system);
            scene.world().flush(); // queued structural changes land before the next batch (ADR-1265)
            continue;
        }
        // Parallel batch (ADR-0305): every member but the first on a worker, the first here.
        const std::uint64_t version = scene.world().structural_version();
        const std::size_t alive = scene.world().alive_count();
        // Each member records onto its own buffer, applied in schedule order after the batch, so
        // the result does not depend on which worker finished first (ADR-1265).
        std::vector<std::unique_ptr<ecs::Commands>> queued(runs.size());
        for (auto& q : queued) q = std::make_unique<ecs::Commands>();
        jobs::Counter counter;
        for (std::size_t k = 1; k < runs.size(); ++k)
            jobs->submit(
                [&scene, r = runs[k], buffer = queued[k].get()] {
                    const ecs::World::CommandScope scope(scene.world(), *buffer);
                    run_system(scene, *r.system, r.time);
                },
                &counter);
        {
            const ecs::World::CommandScope scope(scene.world(), *queued[0]);
            run_system(scene, *runs[0].system, runs[0].time);
        }
        jobs->wait(counter);
        for (const Run& r : runs) report_access(*r.system);
        ++parallel_batches_;
        if (scene.world().structural_version() != version || scene.world().alive_count() != alive) {
            std::string names;
            for (const Run& r : runs) names += (names.empty() ? "" : ", ") + r.system->name;
            runtime_diagnostics_.push_back("parallel systems made structural changes (use Commands): " + names);
        }
        for (auto& q : queued) q->apply(scene.world());
        scene.world().flush();
    }
}

bool game_paused(scene::Scene& scene) noexcept {
    const auto* p = scene.world().resource<GamePause>();
    return p && p->paused;
}

void set_game_paused(scene::Scene& scene, bool paused) {
    if (auto* p = scene.world().resource<GamePause>()) p->paused = paused;
    else if (paused) scene.world().set_resource<GamePause>().paused = true;
}

float game_time_scale(scene::Scene& scene) noexcept {
    const auto* p = scene.world().resource<GamePause>();
    return p ? p->time_scale : 1.0f;
}

void set_game_time_scale(scene::Scene& scene, float scale) {
    if (!std::isfinite(scale)) return;
    scale = std::clamp(scale, 0.0f, kMaxGameTimeScale);
    if (auto* p = scene.world().resource<GamePause>()) p->time_scale = scale;
    else if (scale != 1.0f) scene.world().set_resource<GamePause>().time_scale = scale;
}

bool mouse_capture_wanted(scene::Scene& scene) noexcept {
    const auto* m = scene.world().resource<MouseCapture>();
    return m && (m->behaviours || m->script);
}

bool mouse_look_suspended(scene::Scene& scene) noexcept {
    const auto* m = scene.world().resource<MouseCapture>();
    return m && m->suspended;
}

namespace {
MouseCapture* mouse_capture_for(scene::Scene& scene, bool create) {
    if (auto* m = scene.world().resource<MouseCapture>()) return m;
    return create ? &scene.world().set_resource<MouseCapture>() : nullptr;
}
} // namespace

void set_mouse_capture_by_behaviours(scene::Scene& scene, bool wanted) {
    if (auto* m = mouse_capture_for(scene, wanted)) m->behaviours = wanted;
}

void set_mouse_capture_by_script(scene::Scene& scene, bool wanted) {
    if (auto* m = mouse_capture_for(scene, wanted)) m->script = wanted;
}

void set_mouse_look_suspended(scene::Scene& scene, bool suspended) {
    if (auto* m = mouse_capture_for(scene, suspended)) m->suspended = suspended;
}

namespace {
// Per-character state shared between movement behaviours and networking (ADR-2614, ADR-2615).
struct MovementRecord {
    std::optional<ControlRotation> rotation;
    std::optional<math::Vec3> velocity;
    math::Vec3 correction{};
};
struct MovementRecords {
    std::unordered_map<scene::Entity, MovementRecord, ecs::EntityHash> by_entity;
};

MovementRecord& movement_record(scene::Scene& scene, scene::Entity e) {
    auto* c = scene.world().resource<MovementRecords>();
    if (!c) c = &scene.world().set_resource<MovementRecords>();
    if (c->by_entity.size() > 4096) // drop destroyed characters now and then
        std::erase_if(c->by_entity, [&](const auto& kv) { return !scene.world().alive(kv.first); });
    return c->by_entity[e];
}

const MovementRecord* find_movement_record(scene::Scene& scene, scene::Entity e) {
    const auto* c = scene.world().resource<MovementRecords>();
    if (!c) return nullptr;
    const auto it = c->by_entity.find(e);
    return it == c->by_entity.end() ? nullptr : &it->second;
}
} // namespace

void set_control_rotation(scene::Scene& scene, scene::Entity e, ControlRotation r) { movement_record(scene, e).rotation = r; }

std::optional<ControlRotation> control_rotation(scene::Scene& scene, scene::Entity e) {
    const auto* r = find_movement_record(scene, e);
    return r ? r->rotation : std::nullopt;
}

void set_movement_velocity(scene::Scene& scene, scene::Entity e, math::Vec3 v) { movement_record(scene, e).velocity = v; }

std::optional<math::Vec3> movement_velocity(scene::Scene& scene, scene::Entity e) {
    const auto* r = find_movement_record(scene, e);
    return r ? r->velocity : std::nullopt;
}

void correct_velocity(scene::Scene& scene, scene::Entity e, math::Vec3 dv) {
    if (!std::isfinite(dv.x) || !std::isfinite(dv.y) || !std::isfinite(dv.z)) return;
    auto& r = movement_record(scene, e);
    r.correction = r.correction + dv;
}

math::Vec3 take_velocity_correction(scene::Scene& scene, scene::Entity e) {
    auto* c = scene.world().resource<MovementRecords>();
    if (!c) return {};
    const auto it = c->by_entity.find(e);
    if (it == c->by_entity.end()) return {};
    return std::exchange(it->second.correction, math::Vec3{});
}

GraphicsSettings& graphics_settings(scene::Scene& scene) {
    if (auto* g = scene.world().resource<GraphicsSettings>()) return *g;
    return scene.world().set_resource<GraphicsSettings>();
}

namespace {
bool same_pose(const scene::Transform& a, const scene::Transform& b) noexcept {
    return a.position == b.position && a.rotation == b.rotation && a.scale == b.scale;
}
} // namespace

// Puts the simulated pose back on every entity this tick's predecessor showed interpolated, so
// systems see the simulation. An entity whose Transform no longer holds the shown pose was moved
// by someone else (a script, the Inspector, a teleport); it keeps that pose and stops smoothing.
void Simulation::restore_interpolated(scene::Scene& scene) {
    auto& w = scene.world();
    std::vector<bool> keep(moving_.size(), true);
    for (const std::size_t i : shown_) {
        InterpolatedPose& m = moving_[i];
        auto* t = w.alive(m.entity) ? w.get<scene::Transform>(m.entity) : nullptr;
        if (t && same_pose(*t, m.shown)) {
            *t = m.after;
        } else {
            keep[i] = false;
        }
    }
    shown_.clear();
    std::size_t n = 0;
    for (std::size_t i = 0; i < moving_.size(); ++i)
        if (keep[i]) moving_[n++] = moving_[i];
    moving_.resize(n);
}

void Simulation::show_interpolated(scene::Scene& scene) {
    const float alpha = fixed_dt_ > 0.0f ? std::clamp(static_cast<float>(accumulator_ / fixed_dt_), 0.0f, 1.0f) : 1.0f;
    auto& w = scene.world();
    for (std::size_t i = 0; i < moving_.size(); ++i) {
        InterpolatedPose& m = moving_[i];
        auto* t = w.alive(m.entity) ? w.get<scene::Transform>(m.entity) : nullptr;
        if (!t || !same_pose(*t, m.after)) continue;
        scene::Transform s;
        s.position = math::lerp(m.before.position, m.after.position, alpha);
        s.rotation = math::slerp(m.before.rotation, m.after.rotation, alpha);
        s.scale = math::lerp(m.before.scale, m.after.scale, alpha);
        m.shown = s;
        *t = s;
        shown_.push_back(i);
    }
}

void Simulation::tick(scene::Scene& scene, float dt) {
    GAMUT_PROFILE_SCOPE("simulation.tick");
    if (fixed_frames) {
        tick_fixed_frames(scene, dt);
        return;
    }
    frame_accumulator_ = 0;
    frame(scene, dt, false);
}

void Simulation::capture_before(scene::Scene& scene) {
    before_step_.clear();
    scene.world().each<scene::Transform>([&](scene::Entity e, scene::Transform& tr) { before_step_.emplace_back(e, tr); });
}

void Simulation::collect_moving(scene::Scene& scene) {
    moving_.clear();
    const float teleport2 = interpolation_teleport_distance * interpolation_teleport_distance;
    auto& w = scene.world();
    for (const auto& [e, before] : before_step_) {
        const auto* now = w.alive(e) ? w.get<scene::Transform>(e) : nullptr;
        if (!now || same_pose(*now, before)) continue;
        const math::Vec3 d = now->position - before.position;
        if (math::dot(d, d) > teleport2) continue;
        moving_.push_back({e, before, *now, *now});
    }
    before_step_.clear();
}

// One frame of every phase. `whole`: a fixed frame (ADR-2613) of exactly one fixed step, with
// the time scale and interpolation handled by tick_fixed_frames.
void Simulation::frame(scene::Scene& scene, float dt, bool whole) {
    dt = std::clamp(dt, 0.0f, max_frame_dt);
    const bool smooth = interpolate && !whole;
    if (!whole) {
        if (!shown_.empty()) restore_interpolated(scene);
        if (!interpolate) moving_.clear();
    }
    const float real_dt = dt;
    FrameTime t = time_;
    t.dt = dt;
    t.real_dt = real_dt;
    t.real_time = time_.real_time + real_dt;
    time_.real_time = t.real_time;
    time_.real_dt = real_dt;
    run_phase(scene, Phase::PreUpdate, t); // input, UI and pause menus run on real time
    if (game_paused(scene)) {
        FrameTime still = t;
        still.dt = 0;
        run_phase(scene, Phase::PostUpdate, still);
        scene.update_transforms();
        ++time_.frame;
        return;
    }
    if (!whole) dt *= game_time_scale(scene); // read after PreUpdate, so a pause menu's change applies now
    t.dt = dt;
    if (whole) accumulator_ = 0;
    accumulator_ += dt;
    std::uint32_t steps = 0;
    const std::uint32_t max_steps = whole ? 1 : max_fixed_steps;
    // The pose of every entity before the last fixed step of this tick (only that step is
    // interpolated; earlier ones are already behind the frame).
    const auto planned = static_cast<std::uint32_t>(
        std::min<double>(std::floor(accumulator_ / fixed_dt_), static_cast<double>(max_steps)));
    while (accumulator_ >= fixed_dt_ && steps < max_steps) {
        if (smooth && steps + 1 == planned) capture_before(scene);
        FrameTime ft = t;
        ft.dt = fixed_dt_;
        ft.time = static_cast<double>(fixed_steps_) * fixed_dt_;
        run_phase(scene, Phase::FixedUpdate, ft);
        accumulator_ -= fixed_dt_;
        ++fixed_steps_;
        ++steps;
    }
    if (whole) accumulator_ = 0;
    else if (steps == max_fixed_steps) accumulator_ = std::min(accumulator_, static_cast<double>(fixed_dt_));
    if (smooth) {
        if (steps > 0 && !before_step_.empty()) collect_moving(scene);
        show_interpolated(scene); // before Update, so cameras following a body follow what is shown
    }
    run_phase(scene, Phase::Update, t);
    run_phase(scene, Phase::PostUpdate, t);
    scene.update_transforms();
    time_.time += dt;
    time_.dt = dt;
    ++time_.frame;
}

void Simulation::tick_fixed_frames(scene::Scene& scene, float dt) {
    dt = std::clamp(dt, 0.0f, max_frame_dt);
    if (!shown_.empty()) restore_interpolated(scene);
    if (!interpolate) moving_.clear();
    frame_accumulator_ += static_cast<double>(dt) * game_time_scale(scene);
    const InputSource* host = input;
    if (host) {
        if (!frame_input_) frame_input_ = std::make_shared<FrameInput>();
        frame_input_->capture(*host);
        input = frame_input_.get();
    }
    const auto frames = static_cast<std::uint32_t>(
        std::min<double>(std::floor(frame_accumulator_ / fixed_dt_), static_cast<double>(max_fixed_steps)));
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (interpolate && i + 1 == frames) capture_before(scene);
        frame(scene, fixed_dt_, true);
        frame_accumulator_ -= fixed_dt_;
        if (host) frame_input_->end_frame();
    }
    if (frames == max_fixed_steps) frame_accumulator_ = std::min(frame_accumulator_, static_cast<double>(fixed_dt_));
    input = host;
    if (interpolate) {
        if (frames > 0 && !before_step_.empty()) collect_moving(scene);
        const double saved = accumulator_;
        accumulator_ = frame_accumulator_; // show_interpolated reads how far into the next frame we are
        show_interpolated(scene);
        accumulator_ = saved;
        if (!shown_.empty()) scene.update_transforms();
    }
}

void register_components() {
    register_framework_components();
    register_water_components();
    register_simulation_lod_components();
    register_spline_components();
    auto& r = scene::SerializerRegistry::instance();
    r.add<RotatorComponent>(
        "Rotator",
        [](const RotatorComponent& c) {
            Value v = Value::object();
            v.set("axis", scene::to_json(c.axis));
            v.set("degrees_per_second", c.degrees_per_second);
            return v;
        },
        [](RotatorComponent& c, const Value& v) -> Status {
            if (const Value* a = v.find("axis")) scene::from_json(*a, c.axis);
            c.degrees_per_second = v["degrees_per_second"].as_float(c.degrees_per_second);
            return {};
        });
    r.add<OscillatorComponent>(
        "Oscillator",
        [](const OscillatorComponent& c) {
            Value v = Value::object();
            v.set("amplitude", scene::to_json(c.amplitude));
            v.set("frequency", c.frequency);
            v.set("phase", c.phase);
            return v;
        },
        [](OscillatorComponent& c, const Value& v) -> Status {
            if (const Value* a = v.find("amplitude")) scene::from_json(*a, c.amplitude);
            c.frequency = v["frequency"].as_float(c.frequency);
            c.phase = v["phase"].as_float(c.phase);
            return {};
        });
    static std::once_flag once;
    std::call_once(once, [] {
        using O = MaterialOverridesComponent;
        scene::Schema<O>("MaterialOverrides", "Rendering")
            .field(&O::uv_offset, "uv_offset", {.speed = 0.01f, .label = "UV Offset", .tooltip = "Added to the material's texture offset"})
            .field(&O::uv_scroll, "uv_scroll", {.min = -100, .max = 100, .speed = 0.01f, .label = "UV Scroll", .tooltip = "Texture scroll in UV units per second while playing"})
            .field(&O::override_emissive, "override_emissive", {.label = "Override Emissive", .tooltip = "Replace the material's emissive colour"})
            .field(&O::emissive, "emissive", {.label = "Emissive", .hint = "color_hdr"})
            .field(&O::emissive_strength, "emissive_strength", {.min = 0, .max = 1000, .speed = 0.05f, .label = "Emissive Strength"})
            .commit();
        using P = ReflectionProbeComponent;
        scene::Schema<P>("ReflectionProbe", "Rendering")
            .field(&P::size, "size", {.min = 0.1f, .max = 10000, .speed = 0.05f, .tooltip = "World-aligned box (metres) that receives this probe and corrects its parallax"})
            .field(&P::capture_offset, "capture_offset", {.speed = 0.05f, .tooltip = "Capture point relative to the entity; keep it inside the box"})
            .field(&P::intensity, "intensity", {.min = 0, .max = 64, .speed = 0.01f})
            .field(&P::resolution, "resolution", {.min = 16, .max = 512, .tooltip = "Cubemap face size of the capture"})
            .field(&P::revision, "revision", {.tooltip = "Change to recapture (also recaptured when the probe moves)"})
            .commit();
        using G = IrradianceVolumeComponent;
        scene::Schema<G>("IrradianceVolume", "Rendering")
            .field(&G::size, "size", {.min = 0.1f, .max = 10000, .speed = 0.05f, .tooltip = "World-aligned box (metres) filled with irradiance probes"})
            .field(&G::spacing, "spacing", {.min = 0.25f, .max = 100, .speed = 0.05f, .tooltip = "Distance between probes; at most 32 per axis (16 vertically)"})
            .field(&G::intensity, "intensity", {.min = 0, .max = 64, .speed = 0.01f})
            .field(&G::normal_offset, "normal_offset", {.min = 0, .max = 4, .speed = 0.01f, .tooltip = "Pushes lookups off surfaces to reduce light leaking through walls"})
            .field(&G::resolution, "resolution", {.min = 16, .max = 128, .tooltip = "Capture face size per probe"})
            .field(&G::bounces, "bounces", {.min = 1, .max = 4, .tooltip = "Bake passes; each pass after the first adds one light bounce"})
            .field(&G::revision, "revision", {.tooltip = "Change to rebake (also rebaked when the volume moves or resizes)"})
            .field(&G::dynamic, "dynamic", {.tooltip = "Keep re-capturing probes so lighting changes propagate (High/Ultra quality)"})
            .field(&G::dynamic_blend, "dynamic_blend", {.min = 0.01f, .max = 1, .speed = 0.01f, .tooltip = "Weight of each new capture: higher reacts faster, lower is steadier"})
            .commit();
        using L2 = Light2DComponent;
        scene::Schema<L2>("Light2D", "Rendering")
            .enumeration(&L2::type, "type", {"point", "spot", "global"})
            .field(&L2::color, "color", {.hint = "color_hdr"})
            .field(&L2::intensity, "intensity", {.min = 0, .max = 64, .speed = 0.01f})
            .field(&L2::radius, "radius", {.min = 0.01f, .max = 10000, .speed = 0.05f, .tooltip = "Reach in world units; light fades smoothly to zero here"})
            .field(&L2::inner_angle_degrees, "inner_angle_degrees", {.min = 0, .max = 180, .speed = 0.5f, .label = "Inner Angle", .tooltip = "Spot: full light inside this half-angle", .hint = "degrees"})
            .field(&L2::outer_angle_degrees, "outer_angle_degrees", {.min = 0.1f, .max = 180, .speed = 0.5f, .label = "Outer Angle", .tooltip = "Spot: no light beyond this half-angle (spots shine along local -Y)", .hint = "degrees"})
            .field(&L2::falloff, "falloff", {.min = 0.05f, .max = 16, .speed = 0.01f, .tooltip = "Below 1 spreads light further, above 1 concentrates it at the centre"})
            .field(&L2::height, "height", {.min = 0.001f, .max = 1000, .speed = 0.01f, .tooltip = "Height above the sprites: lower values light normal-mapped sprites at grazing angles"})
            .field(&L2::shadows, "shadows", {.tooltip = "ShadowCaster2D outlines block this light"})
            .field(&L2::shadow_strength, "shadow_strength", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How dark the shadows are (1 = no light)"})
            .field(&L2::shadow_softness, "shadow_softness", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Size of the light source: 0 gives hard shadow edges, larger values soft edges that widen away from the caster"})
            .field(&L2::enabled, "enabled")
            .commit();
        using SC = ShadowCaster2DComponent;
        scene::Schema<SC>("ShadowCaster2D", "Rendering")
            .field(&SC::outline, "outline", {.tooltip = "Local XY polygon; empty uses the Sprite rectangle"})
            .field(&SC::self_shadow, "self_shadow", {.tooltip = "The caster darkens itself instead of staying lit"})
            .field(&SC::enabled, "enabled")
            .commit();
        using D = DecalComponent;
        scene::Schema<D>("Decal", "Rendering")
            .field(&D::texture, "texture", {.tooltip = "Projected texture (alpha = coverage); empty = solid colour", .hint = "texture"})
            .field(&D::size, "size", {.min = 0.01f, .max = 1000, .speed = 0.01f, .tooltip = "Box width, height and projection depth in metres (local -Z projects)"})
            .field(&D::color, "color", {.tooltip = "Linear tint; alpha is the opacity", .hint = "color_hdr"})
            .enumeration(&D::blend, "blend", {"multiply", "alpha", "additive"})
            .field(&D::uv_min, "uv_min", {.min = 0, .max = 1, .speed = 0.005f, .label = "UV Min", .tooltip = "Top-left of the texture region"})
            .field(&D::uv_max, "uv_max", {.min = 0, .max = 1, .speed = 0.005f, .label = "UV Max", .tooltip = "Bottom-right of the texture region"})
            .field(&D::angle_fade, "angle_fade", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Fades surfaces facing away from the projection axis (0 = none)"})
            .field(&D::depth_fade, "depth_fade", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Fraction of the box depth over which the decal fades at its ends"})
            .field(&D::sort_order, "sort_order", {.min = -1000, .max = 1000, .tooltip = "Higher values draw over lower ones"})
            .field(&D::visible, "visible")
            .commit();
        using E = EnvironmentComponent;
        scene::Schema<E>("Environment", "Rendering")
            .field(&E::sky_zenith, "sky_zenith", {.hint = "color_hdr"})
            .field(&E::sky_horizon, "sky_horizon", {.hint = "color_hdr"})
            .field(&E::ground, "ground", {.hint = "color_hdr"})
            .field(&E::ambient_intensity, "ambient_intensity", {.min = 0, .max = 16, .speed = 0.01f})
            .field(&E::draw_sky, "draw_sky")
            .field(&E::clear_color, "clear_color", {.tooltip = "Background when the sky is not drawn"})
            .enumeration(&E::tonemapper, "tonemapper", {"none", "aces", "neutral", "reinhard", "agx"})
            .field(&E::exposure, "exposure", {.min = 0.001f, .max = 1000, .speed = 0.01f, .tooltip = "Manual exposure multiplier"})
            .field(&E::exposure_compensation, "exposure_compensation", {.min = -10, .max = 10, .speed = 0.05f, .tooltip = "EV stops"})
            .field(&E::auto_exposure, "auto_exposure", {.tooltip = "Eye adaptation to the scene's average brightness"})
            .field(&E::auto_exposure_min_ev, "auto_exposure_min_ev", {.min = -16, .max = 16, .speed = 0.05f})
            .field(&E::auto_exposure_max_ev, "auto_exposure_max_ev", {.min = -16, .max = 16, .speed = 0.05f})
            .field(&E::saturation, "saturation", {.min = 0, .max = 2, .speed = 0.01f})
            .field(&E::contrast, "contrast", {.min = 0.5f, .max = 2, .speed = 0.01f})
            .field(&E::vignette, "vignette", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&E::lens_distortion, "lens_distortion", {.min = -1, .max = 1, .speed = 0.01f, .tooltip = "Barrel (> 0) or pincushion (< 0) lens distortion"})
            .field(&E::chromatic_aberration, "chromatic_aberration", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Lateral colour fringing toward the frame edges"})
            .field(&E::film_grain, "film_grain", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Animated sensor noise, strongest in the shadows"})
            .field(&E::white_balance, "white_balance", {.min = 1667, .max = 25000, .speed = 10.0f, .tooltip = "Colour temperature shown as white, in kelvin (6500 = daylight, no change; 3200 = tungsten film)"})
            .field(&E::white_balance_tint, "white_balance_tint", {.min = -1, .max = 1, .speed = 0.01f, .tooltip = "Green-magenta balance; positive removes green"})
            .field(&E::bloom_intensity, "bloom_intensity", {.min = 0, .max = 4, .speed = 0.005f})
            .field(&E::bloom_threshold, "bloom_threshold", {.min = 0, .max = 64, .speed = 0.01f})
            .field(&E::ao_intensity, "ao_intensity", {.min = 0, .max = 4, .speed = 0.01f})
            .field(&E::ao_radius, "ao_radius", {.min = 0.01f, .max = 10, .speed = 0.01f})
            .field(&E::contact_shadow_length, "contact_shadow_length", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Screen-space sun shadows for small details the shadow map misses (feet, cracks, grass); metres, 0 = off"})
            .field(&E::contact_shadow_thickness, "contact_shadow_thickness", {.min = 0.01f, .max = 10, .speed = 0.01f, .tooltip = "How thick on-screen occluders are assumed to be (larger = fewer light leaks, more false shadows)"})
            .field(&E::shadow_distance, "shadow_distance", {.min = 1, .max = 5000, .speed = 0.5f})
            .field(&E::wind, "wind", {.min = -50, .max = 50, .speed = 0.05f, .tooltip = "Wind for swaying foliage and other vertex effects: direction and speed in metres per second (0 = still air)"})
            .enumeration(&E::fog, "fog", {"none", "linear", "exponential", "exponential_squared"})
            .field(&E::fog_color, "fog_color", {.hint = "color_hdr"})
            .field(&E::fog_start, "fog_start", {.min = 0, .max = 100000, .speed = 0.5f, .tooltip = "Metres from the camera with no fog"})
            .field(&E::fog_end, "fog_end", {.min = 0, .max = 100000, .speed = 0.5f, .tooltip = "Linear fog: fully fogged at this distance"})
            .field(&E::fog_density, "fog_density", {.min = 0, .max = 1, .speed = 0.0005f, .tooltip = "Exponential fog, per metre"})
            .field(&E::fog_max_opacity, "fog_max_opacity", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&E::fog_from_sky, "fog_from_sky", {.label = "Fog From Sky", .tooltip = "With an environment map, fog takes the colour of the sky behind it (fog colour tints it), so distant ground fades into the horizon"})
            .field(&E::coverage_amount, "coverage_amount", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Snow/dust layer on upward faces"})
            .field(&E::coverage_color, "coverage_color")
            .field(&E::coverage_roughness, "coverage_roughness", {.min = 0.05f, .max = 1, .speed = 0.01f})
            .field(&E::coverage_slope, "coverage_slope", {.min = -1, .max = 1, .speed = 0.01f, .tooltip = "Surface normal Y where coverage starts"})
            .field(&E::lightmap, "lightmap", {.label = "Lightmap", .tooltip = "Project-relative baked lightmap (.vlightmap) for Lightmapped mesh renderers; written by Bake Lighting", .hint = "file"})
            .field(&E::environment_map, "environment_map", {.label = "Environment Map", .tooltip = "HDR (.hdr) equirectangular image for image-based lighting, reflections and the sky; empty = analytic sky", .hint = "texture"})
            .field(&E::environment_intensity, "environment_intensity", {.min = 0, .max = 64, .speed = 0.01f, .tooltip = "Scales environment lighting, reflections and background"})
            .field(&E::environment_rotation, "environment_rotation", {.min = -360, .max = 360, .speed = 0.5f, .tooltip = "Degrees about the up axis"})
            .field(&E::sky_blur, "sky_blur", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Blurs the environment background (0 sharp .. 1 rough)"})
            .field(&E::physical_sky, "physical_sky", {.label = "Physical Sky", .tooltip = "Atmospheric scattering sky lit by the directional light; also lights the scene (used when no environment map is set)"})
            .field(&E::atmosphere_density, "atmosphere_density", {.min = 0, .max = 20, .speed = 0.01f, .tooltip = "Air density (1 = Earth): bluer sky, redder sunsets"})
            .field(&E::atmosphere_haze, "atmosphere_haze", {.min = 0, .max = 50, .speed = 0.05f, .tooltip = "Aerosol density (1 = clear): whiter sky, larger sun halo"})
            .field(&E::atmosphere_intensity, "atmosphere_intensity", {.min = 0, .max = 64, .speed = 0.01f, .tooltip = "Sky and ambient brightness relative to the sun"})
            .field(&E::atmosphere_tints_sun, "atmosphere_tints_sun", {.tooltip = "Colour the sun light by the atmosphere (warm, dim sunsets)"})
            .field(&E::volumetric_fog, "volumetric_fog", {.label = "Volumetric Fog", .tooltip = "Lit, shadowed fog with light shafts (off on the Low quality tier)"})
            .field(&E::volumetric_density, "volumetric_density", {.min = 0, .max = 2, .speed = 0.001f, .tooltip = "Extinction per metre at and below the fog height"})
            .field(&E::volumetric_height, "volumetric_height", {.min = -10000, .max = 10000, .speed = 0.1f, .tooltip = "World height where the fog starts thinning"})
            .field(&E::volumetric_falloff, "volumetric_falloff", {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Thinning per metre above the fog height (0 = uniform)"})
            .field(&E::volumetric_albedo, "volumetric_albedo", {.tooltip = "Scattered fraction of the light the fog absorbs (colour of lit fog)"})
            .field(&E::volumetric_anisotropy, "volumetric_anisotropy", {.min = -0.95f, .max = 0.95f, .speed = 0.01f, .tooltip = "0 scatters evenly, towards 1 glows around lights seen through the fog"})
            .field(&E::volumetric_distance, "volumetric_distance", {.min = 8, .max = 1000, .speed = 0.5f, .tooltip = "Metres of view depth the fog covers"})
            .field(&E::volumetric_sun, "volumetric_sun", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Sun light scattered by the fog"})
            .field(&E::volumetric_ambient, "volumetric_ambient", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Sky light scattered by the fog"})
            .field(&E::volumetric_local_lights, "volumetric_local_lights", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Point and spot light scattered by the fog"})
            .field(&E::volumetric_temporal, "volumetric_temporal", {.min = 0, .max = 0.98f, .speed = 0.01f, .tooltip = "Blend with previous frames: smoother but slower to react"})
            .field(&E::volumetric_noise, "volumetric_noise", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Breaks the fog into drifting patches (0 = even fog)"})
            .field(&E::volumetric_noise_scale, "volumetric_noise_scale", {.min = 0.25f, .max = 1000, .speed = 0.05f, .tooltip = "Size of the fog patches in metres"})
            .field(&E::volumetric_wind, "volumetric_wind", {.speed = 0.05f, .tooltip = "Metres per second the fog patches drift"})
            .field(&E::volumetric_self_shadow, "volumetric_self_shadow", {.min = 0, .max = 4, .speed = 0.01f, .tooltip = "Thick fog shades the sun light behind it (1 = physical, 0 = off)"})
            .field(&E::clouds, "clouds", {.label = "Volumetric Clouds", .tooltip = "Ray-marched cloud layer lit by the sun (off on the Low quality tier)"})
            .field(&E::cloud_coverage, "cloud_coverage", {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "0 clear sky .. 1 overcast"})
            .field(&E::cloud_density, "cloud_density", {.min = 0, .max = 1, .speed = 0.001f, .tooltip = "Extinction per metre inside dense cloud (thicker, darker clouds)"})
            .field(&E::cloud_bottom, "cloud_bottom", {.min = -10000, .max = 20000, .speed = 10.0f, .tooltip = "World height of the cloud base (m)"})
            .field(&E::cloud_thickness, "cloud_thickness", {.min = 10, .max = 20000, .speed = 10.0f, .tooltip = "Depth of the cloud layer (m)"})
            .field(&E::cloud_size, "cloud_size", {.min = 10, .max = 100000, .speed = 10.0f, .tooltip = "Size of the cloud shapes (m)"})
            .field(&E::cloud_detail, "cloud_detail", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Erodes cloud edges into wisps"})
            .field(&E::cloud_wind, "cloud_wind", {.tooltip = "Cloud drift in metres per second"})
            .field(&E::cloud_anisotropy, "cloud_anisotropy", {.min = 0, .max = 0.95f, .speed = 0.01f, .tooltip = "Bright silver lining when looking towards the sun"})
            .field(&E::cloud_sun, "cloud_sun", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Sun light scattered by the clouds"})
            .field(&E::cloud_ambient, "cloud_ambient", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Sky light scattered by the clouds"})
            .field(&E::cloud_distance, "cloud_distance", {.min = 100, .max = 200000, .speed = 100.0f, .tooltip = "Metres of view ray covered; the layer fades out towards it"})
            .field(&E::cloud_shadows, "cloud_shadows", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How strongly the clouds shade the sun light on the ground (0 = no cloud shadows)"})
            .enumeration(&E::precipitation, "precipitation", {"none", "rain", "snow"})
            .field(&E::precipitation_intensity, "precipitation_intensity", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "0 none .. 1 the quality tier's full drop count"})
            .field(&E::precipitation_wind, "precipitation_wind", {.tooltip = "Wind in metres per second: slants rain, drifts snow"})
            .field(&E::precipitation_radius, "precipitation_radius", {.min = 2, .max = 100, .speed = 0.1f, .tooltip = "Metres around the camera that rain or snow fills"})
            .field(&E::precipitation_size, "precipitation_size", {.min = 0, .max = 1, .speed = 0.001f, .tooltip = "Drop width or flake size in metres (0 = automatic)"})
            .field(&E::precipitation_speed, "precipitation_speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Fall speed in metres per second (0 = 9 for rain, 1.2 for snow)"})
            .field(&E::precipitation_color, "precipitation_color", {.tooltip = "Tint of the drops or flakes"})
            .field(&E::precipitation_opacity, "precipitation_opacity", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Opacity of each drop (0 = automatic)"})
            .field(&E::precipitation_brightness, "precipitation_brightness", {.min = 0, .max = 16, .speed = 0.01f, .tooltip = "Light on the drops or flakes"})
            .field(&E::wetness, "wetness", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Wet surfaces: rough materials darken, everything facing up gets glossier"})
            .field(&E::puddles, "puddles", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How much flat ground holds standing water (0 none, 1 all)"})
            .field(&E::puddle_size, "puddle_size", {.min = 0.25f, .max = 100, .speed = 0.05f, .tooltip = "Typical puddle size in metres"})
            .field(&E::precipitation_ripples, "precipitation_ripples", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Rain ripples on puddles and wet ground"})
            .field(&E::precipitation_splashes, "precipitation_splashes", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Rain splashes where drops land"})
            .commit();
        using WZ = WindZoneComponent;
        scene::Schema<WZ>("WindZone", "Rendering")
            .enumeration(&WZ::mode, "mode", {"directional", "spherical"},
                         {.tooltip = "Directional adds to the scene wind everywhere along the entity's forward (-Z); spherical blows outward within its radius"})
            .field(&WZ::radius, "radius", {.min = 0.1f, .max = 10000, .speed = 0.1f, .tooltip = "Spherical zones: metres to where the wind fades out"})
            .field(&WZ::main, "main", {.min = -100, .max = 100, .speed = 0.05f, .tooltip = "Wind speed in metres per second"})
            .field(&WZ::turbulence, "turbulence", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Random variation (directional zones: smaller, choppier gusts)"})
            .field(&WZ::pulse_magnitude, "pulse_magnitude", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How strongly the wind pulses; directional zones roll gusts across the world"})
            .field(&WZ::pulse_frequency, "pulse_frequency", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Pulses (gusts) per second"})
            .field(&WZ::enabled, "enabled")
            .commit();
        using FB = FoliageBenderComponent;
        scene::Schema<FB>("FoliageBender", "Rendering")
            .field(&FB::radius, "radius", {.min = 0.05f, .max = 20, .speed = 0.01f, .tooltip = "Metres around the entity's origin in which grass and foliage bend away"})
            .field(&FB::enabled, "enabled")
            .commit();
        using FV = FogVolumeComponent;
        scene::Schema<FV>("FogVolume", "Rendering")
            .field(&FV::size, "size", {.min = 0.01f, .max = 10000, .speed = 0.05f, .tooltip = "Box size in metres (scaled by the entity)"})
            .field(&FV::density, "density", {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Extinction per metre added inside the box"})
            .field(&FV::albedo, "albedo", {.tooltip = "Colour of the light the box scatters"})
            .field(&FV::edge_fade, "edge_fade", {.min = 0, .max = 0.5f, .speed = 0.005f, .tooltip = "Soft edge width as a fraction of the box size"})
            .field(&FV::visible, "visible")
            .commit();
        using PV = PostProcessVolumeComponent;
        scene::Schema<PV>("PostProcessVolume", "Rendering")
            .field(&PV::enabled, "enabled")
            .field(&PV::global, "global", {.tooltip = "Applies everywhere, not only inside the shape"})
            .enumeration(&PV::shape, "shape", {"box", "sphere"}, {.tooltip = "Box uses size, Sphere uses radius (ADR-1053)"})
            .field(&PV::size, "size", {.min = 0.01f, .max = 100000, .speed = 0.05f, .tooltip = "Box size in metres (scaled by the entity)"})
            .field(&PV::radius, "radius", {.min = 0.01f, .max = 100000, .speed = 0.05f, .tooltip = "Sphere radius in metres (scaled by the entity)"})
            .field(&PV::blend_distance, "blend_distance", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Metres outside the shape over which it fades in"})
            .field(&PV::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How strongly it applies at full strength"})
            .field(&PV::priority, "priority", {.min = -1000, .max = 1000, .tooltip = "Higher volumes apply on top of lower ones"})
            .field(&PV::override_exposure, "override_exposure", {.label = "Override Exposure"})
            .field(&PV::exposure_compensation, "exposure_compensation", {.min = -10, .max = 10, .speed = 0.01f, .tooltip = "Stops brighter (+) or darker (-)"})
            .field(&PV::override_color, "override_color", {.label = "Override Colour Grading"})
            .field(&PV::saturation, "saturation", {.min = 0, .max = 2, .speed = 0.01f})
            .field(&PV::contrast, "contrast", {.min = 0, .max = 2, .speed = 0.01f})
            .field(&PV::white_balance, "white_balance", {.min = 1500, .max = 15000, .speed = 10, .tooltip = "Kelvin shown as white (6500 = neutral)"})
            .field(&PV::white_balance_tint, "white_balance_tint", {.min = -1, .max = 1, .speed = 0.01f})
            .field(&PV::override_vignette, "override_vignette", {.label = "Override Vignette"})
            .field(&PV::vignette, "vignette", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::override_bloom, "override_bloom", {.label = "Override Bloom"})
            .field(&PV::bloom_intensity, "bloom_intensity", {.min = 0, .max = 2, .speed = 0.005f})
            .field(&PV::bloom_threshold, "bloom_threshold", {.min = 0, .max = 20, .speed = 0.01f})
            .field(&PV::override_lens, "override_lens", {.label = "Override Lens Effects"})
            .field(&PV::lens_distortion, "lens_distortion", {.min = -1, .max = 1, .speed = 0.01f})
            .field(&PV::chromatic_aberration, "chromatic_aberration", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::film_grain, "film_grain", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::override_fog, "override_fog", {.label = "Override Fog", .tooltip = "Distance fog colour and amount; the fog mode stays the Environment's"})
            .field(&PV::fog_color, "fog_color")
            .field(&PV::fog_start, "fog_start", {.min = 0, .max = 100000, .speed = 0.5f})
            .field(&PV::fog_end, "fog_end", {.min = 0, .max = 100000, .speed = 0.5f})
            .field(&PV::fog_density, "fog_density", {.min = 0, .max = 1, .speed = 0.0005f})
            .field(&PV::override_ao, "override_ao", {.label = "Override Ambient Occlusion"})
            .field(&PV::ao_intensity, "ao_intensity", {.min = 0, .max = 4, .speed = 0.01f})
            .field(&PV::override_sky, "override_sky", {.label = "Override Sky", .tooltip = "Sky colours, ambient and environment light strength (ADR-1364)"})
            .field(&PV::sky_zenith, "sky_zenith")
            .field(&PV::sky_horizon, "sky_horizon")
            .field(&PV::ground, "ground")
            .field(&PV::ambient_intensity, "ambient_intensity", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&PV::environment_intensity, "environment_intensity", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&PV::override_shadows, "override_shadows", {.label = "Override Shadows", .tooltip = "Sun shadow distance and contact shadows"})
            .field(&PV::shadow_distance, "shadow_distance", {.min = 1, .max = 10000, .speed = 0.5f})
            .field(&PV::contact_shadow_length, "contact_shadow_length", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&PV::contact_shadow_thickness, "contact_shadow_thickness", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&PV::override_volumetric_fog, "override_volumetric_fog",
                   {.label = "Override Volumetric Fog", .tooltip = "Lit height fog; fades in from nothing when the Environment has none"})
            .field(&PV::volumetric_fog, "volumetric_fog", {.tooltip = "Off fades the Environment's volumetric fog out inside"})
            .field(&PV::volumetric_density, "volumetric_density", {.min = 0, .max = 10, .speed = 0.001f})
            .field(&PV::volumetric_height, "volumetric_height", {.min = -100000, .max = 100000, .speed = 0.1f})
            .field(&PV::volumetric_falloff, "volumetric_falloff", {.min = 0, .max = 10, .speed = 0.005f})
            .field(&PV::volumetric_albedo, "volumetric_albedo")
            .field(&PV::volumetric_anisotropy, "volumetric_anisotropy", {.min = -0.95f, .max = 0.95f, .speed = 0.01f})
            .field(&PV::volumetric_noise, "volumetric_noise", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::override_clouds, "override_clouds", {.label = "Override Clouds", .tooltip = "Cloud cover; fades in from clear sky when the Environment has none"})
            .field(&PV::clouds, "clouds", {.tooltip = "Off clears the Environment's clouds inside"})
            .field(&PV::cloud_coverage, "cloud_coverage", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::cloud_density, "cloud_density", {.min = 0, .max = 1, .speed = 0.001f})
            .field(&PV::cloud_shadows, "cloud_shadows", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::override_weather, "override_weather", {.label = "Override Weather", .tooltip = "Rain or snow and wet surfaces; None stops the Environment's rain inside"})
            .enumeration(&PV::precipitation, "precipitation", {"none", "rain", "snow"})
            .field(&PV::precipitation_intensity, "precipitation_intensity", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::wetness, "wetness", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&PV::puddles, "puddles", {.min = 0, .max = 1, .speed = 0.01f})
            .commit();
        using LR = LineRendererComponent;
        scene::Schema<LR>("LineRenderer", "Rendering")
            .field(&LR::enabled, "enabled")
            .field(&LR::points, "points", {.speed = 0.05f, .tooltip = "Points the line passes through, in order (entity space unless World Space)"})
            .field(&LR::world_space, "world_space", {.tooltip = "Points are world positions and ignore the entity's transform"})
            .field(&LR::loop, "loop", {.tooltip = "Join the last point back to the first (three or more points)"})
            .field(&LR::width_start, "width_start", {.min = 0, .max = 1000, .speed = 0.005f, .tooltip = "Width in metres at the first point"})
            .field(&LR::width_end, "width_end", {.min = 0, .max = 1000, .speed = 0.005f, .tooltip = "Width in metres at the last point"})
            .field(&LR::color_start, "color_start")
            .field(&LR::color_end, "color_end")
            .field(&LR::intensity, "intensity", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Brightness; above 1 glows with bloom"})
            .field(&LR::texture, "texture", {.hint = "texture"})
            .field(&LR::additive, "additive", {.tooltip = "Add light (lasers, beams) instead of blending over the scene"})
            .field(&LR::softness, "softness", {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Metres over which it fades where it meets geometry"})
            .commit();
        using TRL = TrailRendererComponent;
        scene::Schema<TRL>("TrailRenderer", "Rendering")
            .field(&TRL::enabled, "enabled")
            .field(&TRL::emitting, "emitting", {.tooltip = "Keep adding to the trail; off lets the existing trail fade away"})
            .field(&TRL::time, "time", {.min = 0, .max = 600, .speed = 0.01f, .tooltip = "Seconds the trail lasts behind the entity"})
            .field(&TRL::min_vertex_distance, "min_vertex_distance",
                   {.min = 0, .max = 100, .speed = 0.005f, .tooltip = "Metres moved before a new point is kept; smaller is smoother"})
            .field(&TRL::width_start, "width_start", {.min = 0, .max = 1000, .speed = 0.005f, .tooltip = "Width in metres at the entity"})
            .field(&TRL::width_end, "width_end", {.min = 0, .max = 1000, .speed = 0.005f, .tooltip = "Width in metres at the tail"})
            .field(&TRL::color_start, "color_start")
            .field(&TRL::color_end, "color_end", {.tooltip = "Colour at the tail; a clear alpha fades the trail out"})
            .field(&TRL::intensity, "intensity", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Brightness; above 1 glows with bloom"})
            .field(&TRL::texture, "texture", {.hint = "texture"})
            .field(&TRL::additive, "additive", {.tooltip = "Add light (sparks, magic) instead of blending over the scene"})
            .field(&TRL::softness, "softness", {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Metres over which it fades where it meets geometry"})
            .field(&TRL::teleport_distance, "teleport_distance",
                   {.min = 0, .max = 100000, .speed = 0.1f, .tooltip = "A jump longer than this in one frame starts a new trail (0 = never)"})
            .field(&TRL::max_points, "max_points", {.min = 2, .max = 4096, .tooltip = "Most points kept; the oldest go first"})
            .commit();
        using TR = TextRenderComponent;
        scene::Schema<TR>("TextRender", "Rendering")
            .field(&TR::text, "text", {.tooltip = "What it says; a line break or \\n starts a new line"})
            .field(&TR::key, "key", {.tooltip = "Localization key (assets/localization/<locale>.vstrings); empty = show text"})
            .enumeration(&TR::plural, "plural", {"none", "cardinal", "ordinal", "range", "select"},
                         {.tooltip = "Pick the key's form: plural for count (\"1 coin\" / \"5 coins\", \"1st\" / \"2nd\"), "
                                     "a plural range for count..count_end ({start}-{end}) or select for choice"})
            .field(&TR::count, "count", {.speed = 1.0f, .tooltip = "Number for the plural form and {count}; the range start ({start})"})
            .field(&TR::count_end, "count_end", {.speed = 1.0f, .tooltip = "Range mode: the range end ({end})"})
            .field(&TR::choice, "choice", {.tooltip = "Select mode: picks key.<choice>, then key.other (e.g. female, male, other)"})
            .field(&TR::params, "params", {.tooltip = "Placeholders for the key's text: name=value; other=value (\\; for a literal ;)"})
            .field(&TR::font, "font", {.tooltip = "Font asset path under assets/ (.ttf/.otf); empty = built-in"})
            .field(&TR::size, "size", {.min = 0.001f, .max = 1000, .speed = 0.01f, .tooltip = "Line height in metres"})
            .field(&TR::color, "color")
            .enumeration(&TR::align, "align", {"left", "center", "right"})
            .field(&TR::pivot, "pivot", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Point of the text at the entity (0,0 bottom left .. 1,1 top right)"})
            .field(&TR::max_width, "max_width", {.min = 0, .max = 10000, .speed = 0.05f, .tooltip = "Wrap lines longer than this many metres (0 = never)"})
            .field(&TR::bold, "bold")
            .enumeration(&TR::billboard, "billboard", {"none", "upright", "full"}, {.tooltip = "Turn to face the camera (upright keeps it vertical)"})
            .field(&TR::unlit, "unlit", {.tooltip = "Ignore scene lighting, like a sign or a label"})
            .field(&TR::intensity, "intensity", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Brightness when unlit; above 1 glows with bloom"})
            .field(&TR::cast_shadows, "cast_shadows")
            .field(&TR::visible, "visible")
            .commit();
        using MI = MirrorComponent;
        scene::Schema<MI>("Mirror", "Rendering")
            .field(&MI::size, "size", {.min = 0.01f, .max = 1000, .speed = 0.01f, .tooltip = "Width and height in metres (scaled by the entity); reflects towards local +Z"})
            .field(&MI::tint, "tint", {.tooltip = "Silvering colour multiplied into the reflection"})
            .field(&MI::reflectance, "reflectance", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How much of the reflection covers the backing"})
            .field(&MI::haze, "haze", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Milky haze of old or dirty glass"})
            .field(&MI::fallback_color, "fallback_color", {.tooltip = "Shown when another surface owns the frame's planar reflection", .hint = "color_hdr"})
            .field(&MI::planar_reflection, "planar_reflection", {.tooltip = "May take the frame's planar reflection (nearest mirror or water wins)"})
            .field(&MI::visible, "visible")
            .commit();
    });
}

namespace {
SystemOptions parallel_access(std::vector<std::string> reads, std::vector<std::string> writes) {
    SystemOptions o;
    o.parallel = true;
    o.reads = std::move(reads);
    o.writes = std::move(writes);
    return o;
}
} // namespace

void add_builtin_systems(Simulation& sim) {
    sim.add_system("gameplay.events", Phase::PreUpdate, [](scene::Scene& s, const FrameTime&) { begin_event_tick(s); });
    sim.add_system("simlod.assign", Phase::PreUpdate, [](scene::Scene& s, const FrameTime& t) { update_simulation_lod(s, t); });
    sim.add_system("builtin.spline_build", Phase::PreUpdate, [](scene::Scene& s, const FrameTime&) { (void)build_spline_geometry(s); });
    sim.add_system("gameplay.water", Phase::FixedUpdate, [](scene::Scene& s, const FrameTime& t) { advance_water_time(s, t.dt); });
    sim.add_system("gameplay.timers", Phase::FixedUpdate, [](scene::Scene& s, const FrameTime& t) { update_timers(s, static_cast<float>(t.dt)); });
    sim.add_system("gameplay.attributes", Phase::FixedUpdate,
                   [](scene::Scene& s, const FrameTime& t) { update_attributes(s, static_cast<float>(t.dt)); });
    sim.add_system("builtin.rotator", Phase::Update, [](scene::Scene& s, const FrameTime& t) {
        GAMUT_PROFILE_SCOPE("gameplay.rotator");
        auto& w = s.world();
        w.each<RotatorComponent, scene::Transform>([&](scene::Entity e, const RotatorComponent& r, scene::Transform& tr) {
            if (math::length(r.axis) <= 0) return;
            const LodTick lt = simulation_lod_tick(w.get<SimulationLodComponent>(e), t.dt);
            if (!lt.due) return;
            const math::Quat dq = math::Quat::axis_angle(r.axis, math::radians(r.degrees_per_second) * lt.dt);
            tr.rotation = math::normalize(tr.rotation * dq);
        });
    }, parallel_access({"RotatorComponent", "SimulationLodComponent"}, {"Transform"}));
    sim.add_system("builtin.uv_scroll", Phase::Update, [](scene::Scene& s, const FrameTime& t) {
        s.world().each<MaterialOverridesComponent>([&](MaterialOverridesComponent& o) {
            if (o.uv_scroll.x == 0 && o.uv_scroll.y == 0) return;
            o.scrolled.x += o.uv_scroll.x * t.dt;
            o.scrolled.y += o.uv_scroll.y * t.dt;
            o.scrolled.x -= std::floor(o.scrolled.x); // stay in [0, 1) so precision never degrades
            o.scrolled.y -= std::floor(o.scrolled.y);
        });
    }, parallel_access({}, {"MaterialOverridesComponent"}));
    sim.add_system("builtin.oscillator", Phase::Update, [](scene::Scene& s, const FrameTime& t) {
        GAMUT_PROFILE_SCOPE("gameplay.oscillator");
        const double now = t.time + t.dt;
        auto& w = s.world();
        w.each<OscillatorComponent, scene::Transform>([&](scene::Entity e, OscillatorComponent& o, scene::Transform& tr) {
            if (o.has_origin && !simulation_lod_tick(w.get<SimulationLodComponent>(e), t.dt).due) return;
            if (!o.has_origin) {
                o.origin = tr.position;
                o.has_origin = true;
            }
            const float k = static_cast<float>(std::sin(2.0 * 3.14159265358979 * o.frequency * now + o.phase));
            tr.position = o.origin + o.amplitude * k;
        });
    }, parallel_access({"SimulationLodComponent"}, {"OscillatorComponent", "Transform"}));
    // After the other movers: followers read their spline's (and parents') world matrices.
    sim.add_system("builtin.spline_follow", Phase::Update, [](scene::Scene& s, const FrameTime& t) {
        update_spline_followers(s, static_cast<float>(t.dt));
    });
    // After everything that moves entities (ADR-0970).
    sim.add_system("builtin.trails", Phase::PostUpdate, [](scene::Scene& s, const FrameTime& t) { update_trails(s, static_cast<float>(t.dt)); });
}

} // namespace gamut::gameplay
