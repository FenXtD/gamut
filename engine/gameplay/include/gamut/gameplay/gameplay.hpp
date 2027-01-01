// SPDX-License-Identifier: Apache-2.0
// Gameplay framework core: a phase-ordered system scheduler that advances a Scene with a fixed
// or variable time step, plus built-in behaviour components usable without scripting.
// Scripting (Luau) and native game modules register their systems through the same scheduler.
#pragma once
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::gameplay {

struct FrameTime {
    double time{0};          // seconds since play started
    float dt{0};             // seconds for this update
    std::uint64_t frame{0};  // update counter
    float real_dt{0};        // unscaled seconds for this tick, also while paused (ADR-2412)
    double real_time{0};     // unscaled seconds since play started, also while paused
};

enum class Phase : std::uint8_t { PreUpdate, FixedUpdate, Update, PostUpdate };

// Gamepad controls in the standard (Xbox-like) layout, by position: South = A / Cross, East =
// B / Circle, West = X / Square, North = Y / Triangle. Indices match platform::GamepadButton and
// platform::GamepadAxis. Stick axes are -1..1 (+X right, +Y down), triggers 0..1.
inline constexpr int kGamepadButtonCount = 15;
inline constexpr int kGamepadAxisCount = 6;
inline constexpr int kMaxGamepads = 4;
// "South".."DpadRight" (also accepts "A", "B", "X", "Y", "LB", "RB", "Select"/"Menu"); -1 if unknown.
[[nodiscard]] int gamepad_button_index(std::string_view name) noexcept;
// "LeftX", "LeftY", "RightX", "RightY", "LeftTrigger"/"LT", "RightTrigger"/"RT"; -1 if unknown.
[[nodiscard]] int gamepad_axis_index(std::string_view name) noexcept;
[[nodiscard]] const char* gamepad_button_name(int index) noexcept;
[[nodiscard]] const char* gamepad_axis_name(int index) noexcept;

// Platform-independent input queries for gameplay code and scripts. Keys use the platform key
// names ("A".."Z", "0".."9", "Space", "Enter", "Left", "Right", "Up", "Down", "Escape",
// "LeftShift", "F1".., see platform::key_name). Mouse buttons:
// 0 left, 1 middle, 2 right. Gamepads 0..kMaxGamepads-1; `previous` asks for last frame's state
// (used for action edges). Headless runs and servers have no input source.
// One finger on a touch screen. `position` is normalized to the window ([0,1], origin top-left) so
// scripts work at any resolution; `id` stays the same while the finger is down.
struct Touch {
    std::uint64_t id{0};
    math::Vec2 position{};
    float pressure{0};
};

// Where a player looks, in degrees (ADR-2614): the view a client's own simulation produced for an
// input frame, sent with it like Unreal's control rotation. A server applies it instead of
// integrating the look input again, so holding a late frame cannot turn the view further.
struct ControlRotation {
    float yaw{0};
    float pitch{0};
};

// A VR headset and its controllers in world space (ADR-2450), for the `xr` script library. The
// player fills it each headset frame with tracking space placed in the world; `active` is false
// outside `gamut run --xr`.
struct XrPoseState {
    bool tracked{false};
    math::Vec3 position{};
    math::Quat rotation{};
};
struct XrHandState {
    bool active{false};       // a controller is bound to this hand
    XrPoseState grip;         // the palm: where a held object sits
    XrPoseState aim;          // along the controller: rays and pointing (-Z of the rotation)
    float trigger{0}, squeeze{0};
    math::Vec2 thumbstick{};  // -1..1, +Y forward
    bool thumbstick_click{false}, primary{false}, secondary{false}, menu{false};
};
struct XrState {
    bool active{false};
    XrPoseState head;
    XrHandState hands[2]; // left, right
};

class InputSource {
public:
    virtual ~InputSource() = default;
    [[nodiscard]] virtual bool key_down(std::string_view key) const = 0;
    [[nodiscard]] virtual bool key_pressed(std::string_view key) const = 0;
    [[nodiscard]] virtual bool key_released(std::string_view key) const = 0;
    [[nodiscard]] virtual bool mouse_down(int button) const = 0;
    [[nodiscard]] virtual bool mouse_pressed(int button) const = 0;
    [[nodiscard]] virtual math::Vec2 mouse_position() const = 0;
    [[nodiscard]] virtual math::Vec2 mouse_delta() const = 0;
    [[nodiscard]] virtual bool mouse_released(int /*button*/) const { return false; }
    // Wheel notches scrolled this frame (positive away from the user).
    [[nodiscard]] virtual float mouse_wheel() const { return 0; }
    [[nodiscard]] virtual bool gamepad_connected(int /*pad*/) const { return false; }
    [[nodiscard]] virtual bool gamepad_button(int /*pad*/, int /*button*/, bool /*previous*/ = false) const {
        return false;
    }
    [[nodiscard]] virtual float gamepad_axis(int /*pad*/, int /*axis*/, bool /*previous*/ = false) const { return 0; }
    // Fingers currently down, in the order they touched. Taps also arrive as left mouse clicks.
    [[nodiscard]] virtual int touch_count() const { return 0; }
    [[nodiscard]] virtual Touch touch(int /*index*/) const { return {}; }
    // UTF-8 text typed this frame (platform text input events; empty when text input is off).
    [[nodiscard]] virtual std::string_view text_input() const { return {}; }
    // Text an input method is still composing, shown in the field but not yet typed; empty when
    // nothing is being composed. The cursor is a byte offset into it.
    [[nodiscard]] virtual std::string_view text_composition() const { return {}; }
    [[nodiscard]] virtual std::size_t text_composition_cursor() const { return 0; }
    // System clipboard for text fields (Ctrl+C/X/V). Sources without one keep it empty and drop
    // writes; `set_clipboard_text` is const because UI systems only see a const InputSource.
    [[nodiscard]] virtual std::string clipboard_text() const { return {}; }
    virtual void set_clipboard_text(std::string_view /*utf8*/) const {}
    // The VR headset and controllers (ADR-2450); nullptr or inactive without one. Haptics are
    // const for the same reason as the clipboard: scripts only see a const InputSource.
    [[nodiscard]] virtual const XrState* xr() const { return nullptr; }
    virtual void xr_vibrate(int /*hand*/, float /*amplitude*/, float /*seconds*/) const {}
    // The view the player's own machine settled on for this frame (ADR-2614); empty for local
    // input, which integrates look from the mouse and sticks itself.
    [[nodiscard]] virtual std::optional<ControlRotation> control_rotation() const { return std::nullopt; }
};

// Programmatic input for tests, headless runs, bots and replays. `pressed`/`released` edges are
// derived from the previous call to end_frame(), so call it once after every Simulation::tick.
class ManualInput final : public InputSource {
public:
    void set_key(std::string_view key, bool down) {
        auto it = std::find(down_.begin(), down_.end(), key);
        if (down && it == down_.end()) down_.emplace_back(key);
        if (!down && it != down_.end()) down_.erase(it);
    }
    void set_mouse(int button, bool down) {
        if (button >= 0 && button < 8) mouse_[button] = down;
    }
    void set_mouse_position(math::Vec2 p) noexcept { mouse_pos_ = p; }
    void set_touches(std::vector<Touch> touches) { touches_ = std::move(touches); }
    // A scripted headset for tests (ADR-2450); vibrations are recorded in `vibrations`.
    void set_xr(const XrState& state) { xr_ = state; }
    [[nodiscard]] const XrState* xr() const override { return &xr_; }
    struct Vibration {
        int hand;
        float amplitude, seconds;
    };
    void xr_vibrate(int hand, float amplitude, float seconds) const override { vibrations.push_back({hand, amplitude, seconds}); }
    mutable std::vector<Vibration> vibrations;
    [[nodiscard]] int touch_count() const override { return static_cast<int>(touches_.size()); }
    [[nodiscard]] Touch touch(int i) const override {
        return i >= 0 && i < touch_count() ? touches_[static_cast<std::size_t>(i)] : Touch{};
    }
    void set_gamepad_connected(int pad, bool connected) {
        if (pad >= 0 && pad < kMaxGamepads) pads_[static_cast<std::size_t>(pad)].connected = connected;
    }
    // Pressing a button or moving an axis also marks the pad connected.
    void set_gamepad_button(int pad, int button, bool down) {
        if (pad < 0 || pad >= kMaxGamepads || button < 0 || button >= kGamepadButtonCount) return;
        Pad& p = pads_[static_cast<std::size_t>(pad)];
        p.connected = true;
        p.buttons[static_cast<std::size_t>(button)] = down;
    }
    void set_gamepad_axis(int pad, int axis, float value) {
        if (pad < 0 || pad >= kMaxGamepads || axis < 0 || axis >= kGamepadAxisCount) return;
        Pad& p = pads_[static_cast<std::size_t>(pad)];
        p.connected = true;
        p.axes[static_cast<std::size_t>(axis)] = std::clamp(value, -1.0f, 1.0f);
    }
    void end_frame() {
        prev_ = down_;
        prev_mouse_ = mouse_;
        prev_pos_ = mouse_pos_;
        prev_pads_ = pads_;
        wheel_ = 0;
        text_.clear();
    }
    // UTF-8 text typed this frame (cleared by end_frame).
    void add_text(std::string_view utf8) { text_ += utf8; }
    [[nodiscard]] std::string_view text_input() const override { return text_; }
    // IME composition (kept across end_frame, like a real IME's). `cursor` is a byte offset,
    // clamped to the text.
    void set_composition(std::string_view utf8, std::size_t cursor) {
        composition_.assign(utf8);
        composition_cursor_ = std::min(cursor, composition_.size());
    }
    void set_composition(std::string_view utf8) { set_composition(utf8, utf8.size()); }
    [[nodiscard]] std::string_view text_composition() const override { return composition_; }
    [[nodiscard]] std::size_t text_composition_cursor() const override { return composition_cursor_; }
    // An in-memory clipboard (kept across end_frame).
    [[nodiscard]] std::string clipboard_text() const override { return clipboard_; }
    void set_clipboard_text(std::string_view utf8) const override { clipboard_.assign(utf8); }
    // Wheel notches for this frame (cleared by end_frame).
    void add_mouse_wheel(float notches) noexcept { wheel_ += notches; }
    [[nodiscard]] float mouse_wheel() const override { return wheel_; }
    [[nodiscard]] bool key_down(std::string_view k) const override { return has(down_, k); }
    [[nodiscard]] bool key_pressed(std::string_view k) const override { return has(down_, k) && !has(prev_, k); }
    [[nodiscard]] bool key_released(std::string_view k) const override { return !has(down_, k) && has(prev_, k); }
    [[nodiscard]] bool mouse_down(int b) const override { return b >= 0 && b < 8 && mouse_[b]; }
    [[nodiscard]] bool mouse_pressed(int b) const override { return mouse_down(b) && !prev_mouse_[b]; }
    [[nodiscard]] math::Vec2 mouse_position() const override { return mouse_pos_; }
    [[nodiscard]] math::Vec2 mouse_delta() const override {
        return {mouse_pos_.x - prev_pos_.x, mouse_pos_.y - prev_pos_.y};
    }
    [[nodiscard]] bool mouse_released(int b) const override { return b >= 0 && b < 8 && !mouse_[b] && prev_mouse_[b]; }
    [[nodiscard]] bool gamepad_connected(int pad) const override {
        return pad >= 0 && pad < kMaxGamepads && pads_[static_cast<std::size_t>(pad)].connected;
    }
    [[nodiscard]] bool gamepad_button(int pad, int button, bool previous = false) const override {
        if (pad < 0 || pad >= kMaxGamepads || button < 0 || button >= kGamepadButtonCount) return false;
        return (previous ? prev_pads_ : pads_)[static_cast<std::size_t>(pad)].buttons[static_cast<std::size_t>(button)];
    }
    [[nodiscard]] float gamepad_axis(int pad, int axis, bool previous = false) const override {
        if (pad < 0 || pad >= kMaxGamepads || axis < 0 || axis >= kGamepadAxisCount) return 0;
        return (previous ? prev_pads_ : pads_)[static_cast<std::size_t>(pad)].axes[static_cast<std::size_t>(axis)];
    }

private:
    XrState xr_;
    std::string text_;
    std::string composition_;
    std::size_t composition_cursor_{0};
    mutable std::string clipboard_;
    struct Pad {
        bool connected{false};
        std::array<bool, kGamepadButtonCount> buttons{};
        std::array<float, kGamepadAxisCount> axes{};
    };
    static bool has(const std::vector<std::string>& v, std::string_view k) {
        return std::find(v.begin(), v.end(), k) != v.end();
    }
    std::vector<std::string> down_, prev_;
    std::array<bool, 8> mouse_{}, prev_mouse_{};
    math::Vec2 mouse_pos_{}, prev_pos_{};
    float wheel_{0};
    std::array<Pad, kMaxGamepads> pads_{}, prev_pads_{};
    std::vector<Touch> touches_;
};

// Per-entity input routing, published as a scene world resource by network sessions: scripts
// on `entity` read input from route(entity, fallback) instead of the simulation's input. A
// server routes each client's input to the entities that client owns; a client gives entities
// it does not own no input. Returning `fallback` keeps the default; null means "no input".
struct InputRouting {
    std::function<const InputSource*(scene::Entity entity, const InputSource* fallback)> route;
};

// Pauses the game: while a scene's world has this resource with `paused` set, Simulation::tick
// runs only PreUpdate (input, UI, networking) and PostUpdate with a zero delta, so physics,
// scripts, behaviours, animation and particles stand still and game time does not advance.
// `time_scale` multiplies the game's delta (slow motion; 0 freezes like a pause but keeps
// Update running with a zero delta); PreUpdate keeps the real delta (ADR-2412).
struct GamePause {
    bool paused{false};
    float time_scale{1.0f};
};
[[nodiscard]] bool game_paused(scene::Scene& scene) noexcept;
void set_game_paused(scene::Scene& scene, bool paused);
inline constexpr float kMaxGameTimeScale = 100.0f;
[[nodiscard]] float game_time_scale(scene::Scene& scene) noexcept;
// Clamped to 0..kMaxGameTimeScale; non-finite values are ignored.
void set_game_time_scale(scene::Scene& scene, float scale);

// Mouse capture for mouse-look games (ADR-0343). Gameplay asks for it (First-Person Movement
// sets `behaviours` every frame it is active, `input.capture_mouse(true)` sets `script`); the
// host that owns the window (player, Studio Play) hides and locks the cursor while it is wanted
// and the game has focus. The host sets `suspended` while the player has released the cursor
// with Escape or the window lost focus, so mouse look ignores cursor movement until the player
// clicks back in. Headless runs have no host: nothing is suspended and mouse deltas apply.
struct MouseCapture {
    bool behaviours{false};
    bool script{false};
    bool suspended{false};
};
[[nodiscard]] bool mouse_capture_wanted(scene::Scene& scene) noexcept;
[[nodiscard]] bool mouse_look_suspended(scene::Scene& scene) noexcept;
void set_mouse_capture_by_behaviours(scene::Scene& scene, bool wanted);
void set_mouse_capture_by_script(scene::Scene& scene, bool wanted);
void set_mouse_look_suspended(scene::Scene& scene, bool suspended);

// The latest view of each looking character (ADR-2614). Look behaviours record it every frame;
// a network client reads its own character's to send with its input.
void set_control_rotation(scene::Scene& scene, scene::Entity e, ControlRotation r);
[[nodiscard]] std::optional<ControlRotation> control_rotation(scene::Scene& scene, scene::Entity e);

// A character's movement velocity (m/s) as its movement behaviour saw it this frame (ADR-2615),
// recorded at the same point of the frame on every machine so a server's value for an input can
// be compared with a client's prediction for it. `correct_velocity` queues a change the
// behaviour applies at the start of its next step; `take_velocity_correction` hands it over.
void set_movement_velocity(scene::Scene& scene, scene::Entity e, math::Vec3 v);
[[nodiscard]] std::optional<math::Vec3> movement_velocity(scene::Scene& scene, scene::Entity e);
void correct_velocity(scene::Scene& scene, scene::Entity e, math::Vec3 dv);
[[nodiscard]] math::Vec3 take_velocity_correction(scene::Scene& scene, scene::Entity e);

// Display settings asked for by a game's own options screen (ADR-0404). Scripts write the
// `requested_*` fields (graphics.set_quality, graphics.set_render_scale, game.quit); the host that
// renders (the player) applies them between frames, clears them and reports what is in effect in
// the other fields. Headless runs have no host: requests stay pending and graphics.quality()
// reports the request, so a game's settings logic still runs under `gamut simulate`.
struct GraphicsSettings {
    std::string quality;              // in effect: low|medium|high|ultra ("" until a host reports)
    float render_scale{0.0f};         // in effect, before dynamic resolution lowers it (0 = unknown)
    float fps{0.0f};                  // frames per second measured by the host, smoothed (0 = unknown)
    std::string requested_quality;    // "" = none pending; low|medium|high|ultra|auto
    float requested_render_scale{0.0f}; // 0 = none pending; else 0.25..2
    bool quit_requested{false};
    // false: the host skips the 3D world and draws only the UI over black (graphics.set_draw_world),
    // for a title or loading screen that covers everything. No GPU time is spent on a hidden scene.
    bool draw_world{true};
};
[[nodiscard]] GraphicsSettings& graphics_settings(scene::Scene& scene);

using SystemFn = std::function<void(scene::Scene&, const FrameTime&)>;

// Scheduling constraints for one system (ADR-0165). `after`/`before` name other systems of the
// same phase; names that are not registered are ignored (optional modules) and reported by
// Simulation::schedule_diagnostics(). `interval` runs the system on every Nth pass of its phase
// (1 = every pass) with the summed delta of the skipped passes, so its total time is exact;
// `offset` (0..interval-1) staggers systems that share an interval across passes.
struct SystemOptions {
    std::vector<std::string> after;
    std::vector<std::string> before;
    std::uint32_t interval{1};
    std::uint32_t offset{0};
    // Parallel systems (ADR-0305). A system with `parallel` set may run on a worker thread at
    // the same time as neighbouring parallel systems of its phase whose access does not
    // conflict. `reads` and `writes` name what it touches: component names, resource names or
    // any shared key ("Transform", "physics", "audio"); "*" means everything. Two systems
    // conflict when one writes a key the other reads or writes. A parallel system must not
    // make structural changes (create or destroy entities, add or remove components, set
    // resources); queue them on scene.world().commands() instead. Each parallel member gets its
    // own buffer; they are applied in schedule order after the batch, and the world's buffer is
    // flushed after every batch (ADR-1265). Systems without `parallel` run alone, in order.
    bool parallel{false};
    std::vector<std::string> reads;
    std::vector<std::string> writes;
};

struct SystemInfo {
    std::string name;
    Phase phase{Phase::Update};
    SystemFn fn;
    bool enabled{true};
    const char* zone{nullptr}; // profiler scope "system.<name>"
    SystemOptions options;
    // Scheduler state.
    std::uint64_t passes{0};   // passes of its phase seen while enabled
    std::uint64_t runs{0};     // times it actually ran
    double pending_dt{0};      // delta accumulated since its last run (interval > 1)
    std::shared_ptr<ecs::AccessCheck> access;
    std::size_t access_reported{0};
};

// Runs registered systems over a scene. Fixed-update systems run 0..max_steps times per tick
// at `fixed_dt` (accumulator); other phases run once per tick with the frame delta. Within a
// phase systems run in registration order unless SystemOptions order them (stable topological
// sort; a cycle keeps the registration order of its members and is reported).
class Simulation {
public:
    explicit Simulation(float fixed_dt = 1.0f / 60.0f) : fixed_dt_(fixed_dt) {}
    void add_system(std::string name, Phase phase, SystemFn fn);
    void add_system(std::string name, Phase phase, SystemFn fn, SystemOptions options);
    [[nodiscard]] SystemInfo* find(std::string_view name);
    [[nodiscard]] const std::vector<SystemInfo>& systems() const noexcept { return systems_; }
    // Names of a phase's systems in the order they run.
    [[nodiscard]] std::vector<std::string> schedule(Phase phase);
    // Cycles and unknown `after`/`before` names found when the order was last built, parallel
    // batches that made structural changes, and undeclared parallel-system accesses (ADR-2303).
    [[nodiscard]] const std::vector<std::string>& schedule_diagnostics();
    // A phase's systems grouped into the batches that run together (ADR-0305): each inner list
    // runs at the same time when `jobs` has workers; batches run one after another.
    [[nodiscard]] std::vector<std::vector<std::string>> schedule_batches(Phase phase);
    // Worker threads for parallel systems; null (the default) or a pool without workers runs
    // every system on the calling thread in schedule order. Owned by the host.
    jobs::JobSystem* jobs{nullptr};
    // Parallel batches run and systems run in them on workers since construction.
    [[nodiscard]] std::uint64_t parallel_batches() const noexcept { return parallel_batches_; }

    // Advances by `dt` seconds (clamped to max_frame_dt). Updates world transforms at the end.
    void tick(scene::Scene& scene, float dt);
    void reset() noexcept;

    [[nodiscard]] const FrameTime& time() const noexcept { return time_; }
    [[nodiscard]] std::uint64_t fixed_steps() const noexcept { return fixed_steps_; }
    [[nodiscard]] float fixed_dt() const noexcept { return fixed_dt_; }
    float max_frame_dt{0.25f};
    std::uint32_t max_fixed_steps{8};
    // Optional input for systems/scripts; owned by the host (player, editor) and may be null.
    const InputSource* input{nullptr};

    // Fixed-step interpolation (ADR-0432). When on, entities whose Transform changed during the
    // last fixed step (physics bodies, characters, anything moved in FixedUpdate) are shown
    // between their poses before and after that step, by how far the frame is into the next
    // one, so motion is smooth when the display rate is not a multiple of the fixed rate (for
    // example 144 Hz against 60 Hz physics). The shown pose lags the simulated one by under one
    // fixed step. Fixed-update systems always see the simulated pose: it is put back before
    // each tick, unless something else moved the entity meanwhile (a teleport wins). Update and
    // PostUpdate systems, rendering and audio see the shown pose, as with Unity's Rigidbody
    // interpolation. Off by default; the player and Studio turn it on for real-time play and keep
    // it off for fixed-clock runs, recordings, replays and network sessions.
    bool interpolate{false};
    // Whole fixed frames (ADR-2613): every phase runs once per `fixed_dt` of elapsed time, with
    // `dt = fixed_dt` and exactly one FixedUpdate step, 0..max_fixed_steps frames per tick(). A
    // network session's server and clients then advance on the same tick at any frame rate, so
    // input frame N means the same thing to both. The input is latched per frame: a press seen
    // during a tick that runs no frame is reported by the next frame that runs, a tick that runs
    // several frames reports it once, and mouse motion, wheel and typed text are summed into the
    // first frame. With `interpolate`, everything the last frame moved is shown between its poses
    // before and after that frame. Off by default; the player and Studio turn it on for network
    // sessions. The game time scale changes how fast frames come, not their length.
    bool fixed_frames{false};
    // A step that moves an entity further than this (metres) is a teleport and is not smoothed.
    float interpolation_teleport_distance{5.0f};
    // Entities shown at an interpolated pose after the last tick.
    [[nodiscard]] std::size_t interpolated() const noexcept { return shown_.size(); }

private:
    struct InterpolatedPose {
        scene::Entity entity;
        scene::Transform before, after; // around the latest fixed step that moved it
        scene::Transform shown;         // written to the Transform for this frame
    };
    void restore_interpolated(scene::Scene& scene);
    void show_interpolated(scene::Scene& scene);
    std::vector<std::pair<scene::Entity, scene::Transform>> before_step_;
    std::vector<InterpolatedPose> moving_; // entities moved by the latest fixed step
    std::vector<std::size_t> shown_;       // indices into moving_ written this tick

    void run_phase(scene::Scene& scene, Phase phase, const FrameTime& t);
    void frame(scene::Scene& scene, float dt, bool whole);
    void tick_fixed_frames(scene::Scene& scene, float dt);
    void capture_before(scene::Scene& scene);
    void collect_moving(scene::Scene& scene);
    class FrameInput;
    std::shared_ptr<FrameInput> frame_input_; // latched input for fixed frames
    double frame_accumulator_{0};
    static void run_system(scene::Scene& scene, SystemInfo& s, const FrameTime& t);
    void report_access(SystemInfo& s);
    void build_order();
    std::vector<SystemInfo> systems_;
    std::array<std::vector<std::size_t>, 4> order_; // indices into systems_ per phase
    std::array<std::vector<std::vector<std::size_t>>, 4> batches_; // order_ grouped (ADR-0305)
    std::uint64_t parallel_batches_{0};
    std::vector<std::string> runtime_diagnostics_;
    std::vector<std::string> diagnostics_;
    bool order_dirty_{true};
    float fixed_dt_;
    double accumulator_{0};
    FrameTime time_;
    std::uint64_t fixed_steps_{0};
};

// ---- built-in behaviours -----------------------------------------------------------------------

// Spins the entity around a local axis.
struct RotatorComponent {
    math::Vec3 axis{0, 1, 0};
    float degrees_per_second{45.0f};
};

// Moves the entity sinusoidally around the position it had when play started.
struct OscillatorComponent {
    math::Vec3 amplitude{0, 0.5f, 0};
    float frequency{0.5f}; // Hz
    float phase{0.0f};     // radians
    // Runtime state (not serialized).
    math::Vec3 origin;
    bool has_origin{false};
};

// Per-entity adjustments applied on top of the entity's MeshRenderer material (its .vmat asset,
// the model's material or the built-in one), so one material can be shared by entities that
// scroll, pulse or glow differently. Serialized as "MaterialOverrides".
struct MaterialOverridesComponent {
    math::Vec2 uv_offset{0, 0};   // added to the material's UV offset
    math::Vec2 uv_scroll{0, 0};   // UV units per second (conveyor belts, water, lava)
    bool override_emissive{false};
    math::Color emissive{0, 0, 0, 1}; // linear; replaces the material's emissive colour when overridden
    float emissive_strength{1.0f};
    // Runtime state (not serialized): accumulated scroll in [0, 1).
    math::Vec2 scrolled{0, 0};
};

// Scene-wide look: sky/ambient lighting and post-processing controls. The first entity with
// this component drives the scene's environment; quality tiers decide which effects run.
struct EnvironmentComponent {
    enum class Tonemapper : std::uint8_t { None, Aces, Neutral, Reinhard, Agx };
    math::Color sky_zenith{0.18f, 0.36f, 0.75f, 1};
    math::Color sky_horizon{0.62f, 0.72f, 0.85f, 1};
    math::Color ground{0.22f, 0.2f, 0.18f, 1};
    float ambient_intensity{0.6f};
    bool draw_sky{true};
    math::Color clear_color{0.05f, 0.05f, 0.06f, 1};
    Tonemapper tonemapper{Tonemapper::Aces};
    float exposure{1.0f};
    float exposure_compensation{0.0f};
    bool auto_exposure{false};
    float auto_exposure_min_ev{-4.0f};
    float auto_exposure_max_ev{6.0f};
    float saturation{1.0f};
    float contrast{1.0f};
    float vignette{0.25f};
    float lens_distortion{0.0f};      // ADR-0146 camera-lens imperfections, all off by default
    float chromatic_aberration{0.0f};
    float film_grain{0.0f};
    float white_balance{6500.0f};     // ADR-0403: kelvin shown as white (6500 = off)
    float white_balance_tint{0.0f};   // -1..1, > 0 removes green
    float bloom_intensity{0.05f};
    float bloom_threshold{1.0f};
    float ao_intensity{1.0f};
    float ao_radius{0.6f};
    // Screen-space sun contact shadows (ADR-0183): metres marched towards the sun, 0 = off.
    float contact_shadow_length{0.0f};
    float contact_shadow_thickness{0.25f};
    float shadow_distance{40.0f};
    // Scene wind for vertex functions (ADR-0807): m/s, world space; zero = still air.
    math::Vec3 wind{0.0f, 0.0f, 0.0f};
    enum class Fog : std::uint8_t { None, Linear, Exponential, ExponentialSquared };
    Fog fog{Fog::None};
    math::Color fog_color{0.62f, 0.72f, 0.85f, 1};
    float fog_start{50.0f};
    float fog_end{400.0f};
    float fog_density{0.004f};
    float fog_max_opacity{1.0f};
    bool fog_from_sky{false}; // with an environment map: fog takes the sky's colour behind it, fog_color tints (ADR-0239)
    float coverage_amount{0.0f};
    math::Color coverage_color{0.86f, 0.89f, 0.95f, 1};
    float coverage_roughness{0.8f};
    float coverage_slope{0.55f};
    // Image-based lighting from an HDR (.hdr, equirectangular) texture asset; nil = analytic sky.
    // Project-relative baked lightmap (.vlightmap, ADR-0125) for this scene's lightmapped mesh
    // renderers; empty = no baked lighting. `gamut bake-lighting` writes it.
    std::string lightmap;
    Uuid environment_map;
    float environment_intensity{1.0f};
    float environment_rotation{0.0f}; // degrees about +Y
    float sky_blur{0.0f};             // 0 sharp background .. 1 fully blurred
    // Physically based atmosphere driven by the directional light (used when environment_map is
    // empty): sky, image-based lighting and, optionally, the sun colour follow time of day.
    bool physical_sky{false};
    float atmosphere_density{1.0f};   // Rayleigh (air) density, 1 = Earth
    float atmosphere_haze{1.0f};      // Mie (aerosol) density, 1 = clear day
    float atmosphere_intensity{1.0f}; // brightness of sky and IBL relative to the sun
    bool atmosphere_tints_sun{true};  // sun light colour = atmospheric transmittance (red sunsets)
    // Volumetric fog (ADR-0098): lit, shadowed height fog in a froxel grid (render::VolumetricFog).
    bool volumetric_fog{false};
    float volumetric_density{0.02f};       // extinction per metre at and below volumetric_height
    float volumetric_height{0.0f};         // world height where the falloff starts
    float volumetric_falloff{0.1f};        // per metre above it (0 = uniform)
    math::Color volumetric_albedo{1, 1, 1, 1};
    float volumetric_anisotropy{0.6f};     // forward scattering (glow towards lights)
    float volumetric_distance{80.0f};      // metres covered
    float volumetric_sun{1.0f};            // light source multipliers
    float volumetric_ambient{1.0f};
    float volumetric_local_lights{1.0f};
    float volumetric_temporal{0.9f};       // history weight (0 = no temporal filtering)
    float volumetric_noise{0.0f};          // ADR-0186: 0 uniform .. 1 drifting patches
    float volumetric_noise_scale{6.0f};    // metres per patch
    math::Vec3 volumetric_wind{0.6f, 0.0f, 0.25f}; // m/s the patches drift
    float volumetric_self_shadow{0.0f};    // fog dims the sun light behind it (1 = physical)
    // Volumetric clouds (ADR-0111): a ray-marched cloud layer lit by the directional light.
    bool clouds{false};
    float cloud_coverage{0.5f};            // 0 clear .. 1 overcast
    float cloud_density{0.03f};            // extinction per metre inside dense cloud
    float cloud_bottom{1500.0f};           // layer base height (m)
    float cloud_thickness{2000.0f};        // layer depth (m)
    float cloud_size{4000.0f};             // cloud shape size (m)
    float cloud_detail{0.35f};             // edge erosion 0..1
    math::Vec3 cloud_wind{10.0f, 0.0f, 4.0f}; // drift, m/s
    float cloud_anisotropy{0.6f};          // silver lining towards the sun
    float cloud_sun{1.0f};                 // light multipliers
    float cloud_ambient{1.0f};
    float cloud_distance{30000.0f};        // metres of view ray covered
    float cloud_shadows{1.0f};             // shadow strength on the ground 0..1 (ADR-0112)
    // Weather (ADR-0113): rain or snow around the camera and wet surfaces.
    enum class Precipitation : std::uint8_t { None, Rain, Snow };
    Precipitation precipitation{Precipitation::None};
    float precipitation_intensity{1.0f};    // 0..1 of the quality tier's drop budget
    math::Vec3 precipitation_wind{0.0f, 0.0f, 0.0f}; // m/s, slants rain and drifts snow
    float precipitation_radius{15.0f};      // metres around the camera
    float precipitation_size{0.0f};         // drop width / flake size (m); 0 = automatic
    float precipitation_speed{0.0f};        // fall speed (m/s); 0 = automatic
    math::Color precipitation_color{1, 1, 1, 1};
    float precipitation_opacity{0.0f};      // 0 = automatic
    float precipitation_brightness{1.0f};
    float wetness{0.0f};                    // 0 dry .. 1 soaked surfaces
    float puddles{0.0f};                    // 0 none .. 1 all flat ground under water (ADR-0117)
    float puddle_size{3.0f};                // metres across
    float precipitation_ripples{1.0f};      // rain ripple strength 0..1
    float precipitation_splashes{1.0f};     // rain splashes 0..1 (ADR-0118)
};

// A local wind source (ADR-0976), modelled on Unity's WindZone. Directional: adds `main` m/s along
// the entity's forward (-Z) to the scene wind everywhere and makes gusts roll across the world
// (pulse_magnitude = gust strength, pulse_frequency = gusts per second). Spherical: blows outward
// from the entity, fading to nothing at `radius`, pulsing on its own. The four spherical zones
// nearest the camera are active; vertex functions see the result as VertexInput.wind.
enum class WindZoneMode : std::uint8_t { Directional, Spherical };
struct WindZoneComponent {
    WindZoneMode mode{WindZoneMode::Directional};
    float radius{20.0f};           // spherical only, metres
    float main{1.0f};              // m/s
    float turbulence{1.0f};        // spherical: random variation 0..; directional: scales gust size down
    float pulse_magnitude{0.5f};   // 0..1
    float pulse_frequency{0.1f};   // per second
    bool enabled{true};
};

// Pushes grass and foliage aside around the entity's origin (its feet) (ADR-0976). The 16 benders
// nearest the camera are active; foliage whose vertex function calls gamut_bend() (the starter
// foliage material does) bends away and flattens under them.
struct FoliageBenderComponent {
    float radius{0.6f}; // metres
    bool enabled{true};
};

// Box of extra volumetric fog centred on the entity (ADR-0098), size scaled by the entity's
// transform; only visible while the scene's Environment has volumetric_fog on.
struct FogVolumeComponent {
    math::Vec3 size{4.0f, 4.0f, 4.0f}; // metres
    float density{0.1f};               // extinction per metre added inside
    math::Color albedo{1, 1, 1, 1};
    float edge_fade{0.1f};             // fade width as a fraction of the size (0 hard .. 0.5)
    bool visible{true};
};

// Post-process volume (ADR-0418), like Unity's Volume and Unreal's PostProcessVolume: while the
// camera is inside the box (size scaled by the entity's transform), or everywhere when `global`,
// the groups it overrides replace the scene Environment's values. Within `blend_distance` outside
// the box it fades in; `weight` scales it; higher `priority` volumes apply on top of lower ones.
// ADR-1053: `shape` Sphere uses `radius` (scaled by the entity) instead of the box.
enum class PostVolumeShape : std::uint8_t { Box, Sphere };
struct PostProcessVolumeComponent {
    bool enabled{true};
    bool global{false};
    PostVolumeShape shape{PostVolumeShape::Box};
    math::Vec3 size{10.0f, 4.0f, 10.0f}; // metres (Box)
    float radius{5.0f};                  // metres (Sphere)
    float blend_distance{2.0f};          // metres outside the box over which it fades in
    float weight{1.0f};                  // 0..1
    std::int32_t priority{0};
    bool override_exposure{false};
    float exposure_compensation{0.0f};   // EV
    bool override_color{false};          // colour grading
    float saturation{1.0f};
    float contrast{1.0f};
    float white_balance{6500.0f};
    float white_balance_tint{0.0f};
    bool override_vignette{false};
    float vignette{0.25f};
    bool override_bloom{false};
    float bloom_intensity{0.05f};
    float bloom_threshold{1.0f};
    bool override_lens{false};           // lens distortion, chromatic aberration, film grain
    float lens_distortion{0.0f};
    float chromatic_aberration{0.0f};
    float film_grain{0.0f};
    bool override_fog{false};            // distance fog colour and amount (the fog mode stays the Environment's)
    math::Color fog_color{0.62f, 0.72f, 0.85f, 1};
    float fog_start{50.0f};
    float fog_end{400.0f};
    float fog_density{0.004f};
    bool override_ao{false};
    float ao_intensity{1.0f};
    // ADR-1364: volumes also reach the sky, shadows, volumetric fog, clouds and weather. A volume
    // that turns on volumetric fog, clouds or precipitation the Environment has off fades it in
    // from nothing (density, coverage or intensity starts at 0).
    bool override_sky{false};            // analytic sky colours, ambient and image-based light strength
    math::Color sky_zenith{0.18f, 0.36f, 0.75f, 1};
    math::Color sky_horizon{0.62f, 0.72f, 0.85f, 1};
    math::Color ground{0.22f, 0.2f, 0.18f, 1};
    float ambient_intensity{0.6f};
    float environment_intensity{1.0f};
    bool override_shadows{false};        // sun shadow distance and contact shadows
    float shadow_distance{40.0f};
    float contact_shadow_length{0.0f};
    float contact_shadow_thickness{0.25f};
    bool override_volumetric_fog{false};
    bool volumetric_fog{true};           // off fades the Environment's volumetric fog out
    float volumetric_density{0.02f};
    float volumetric_height{0.0f};
    float volumetric_falloff{0.1f};
    math::Color volumetric_albedo{1, 1, 1, 1};
    float volumetric_anisotropy{0.6f};
    float volumetric_noise{0.0f};
    bool override_clouds{false};
    bool clouds{true};                   // off fades the Environment's clouds out
    float cloud_coverage{0.5f};
    float cloud_density{0.03f};
    float cloud_shadows{1.0f};
    bool override_weather{false};        // rain or snow and wet surfaces (a roofed area, a storm zone)
    EnvironmentComponent::Precipitation precipitation{EnvironmentComponent::Precipitation::None};
    float precipitation_intensity{1.0f};
    float wetness{0.0f};
    float puddles{0.0f};
};

// How much a volume applies at `eye` (0..1): weight x the fade by distance outside the shape. A
// sphere under a non-uniform scale is an ellipsoid; its distance is measured along the ray to its centre.
[[nodiscard]] float post_volume_factor(const PostProcessVolumeComponent& v, const math::Mat4& world, math::Vec3 eye);
// The scene's environment seen from `eye`: `base` with every enabled PostProcessVolume blended in,
// lowest priority first. Returns `base` unchanged when no volume applies.
[[nodiscard]] EnvironmentComponent blend_post_volumes(scene::Scene& scene, const EnvironmentComponent& base, math::Vec3 eye);

// Line renderer (ADR-0421), like Unity's LineRenderer: a camera-facing ribbon through `points`
// (entity space, or world space when `world_space`), drawn in the particle pass with soft depth
// fade. Width and colour run from start to end along the line's length; `loop` joins the last
// point back to the first. `intensity` scales the colour (above 1 glows with bloom). A texture,
// when set, runs across the ribbon (x) and once along the whole line (y).
struct LineRendererComponent {
    bool enabled{true};
    std::vector<math::Vec3> points{{0, 0, 0}, {0, 0, 1}};
    bool world_space{false};
    bool loop{false};
    float width_start{0.1f}; // metres
    float width_end{0.1f};
    math::Color color_start{1, 1, 1, 1};
    math::Color color_end{1, 1, 1, 1};
    float intensity{1.0f};
    Uuid texture;
    bool additive{false};
    float softness{0.05f}; // metres over which it fades into geometry
};
// One ribbon point; layout matches render::RibbonPoint and particles::RibbonPoint.
struct LinePoint {
    math::Vec3 position; // world space
    float width{0};
    math::Color color;
    float v{0};          // 0 at the first point, 1 at the last
    float reserved[3]{};
};
static_assert(sizeof(LinePoint) == 48);
// Appends the line's world-space ribbon points to `out` and grows `bounds` by them (widths
// included); returns how many were appended (0 when disabled, with fewer than two points or no
// visible width or alpha). Non-finite points are skipped.
std::size_t line_points(const LineRendererComponent& line, const math::Mat4& world, std::vector<LinePoint>& out,
                        math::Aabb& bounds);
// Total length of the line in world space (loop included).
[[nodiscard]] float line_length(const LineRendererComponent& line, const math::Mat4& world);

// Trail renderer (ADR-0970), like Unity's TrailRenderer: a camera-facing ribbon along the path
// the entity's origin has travelled over the last `time` seconds, drawn like a LineRenderer. A new
// point is kept each time the origin moves `min_vertex_distance` from the last one, and the head
// follows the entity every frame. Width and colour run from the head (start) to the tail (end) by
// age, so a trail fades out as it shortens. A jump longer than `teleport_distance` in one frame
// (respawns, portals) starts a new trail instead of drawing a streak across the level. Trails
// only grow while the simulation runs (play mode, the Player), not while editing.
struct TrailRendererComponent {
    bool enabled{true};
    bool emitting{true}; // false = stop adding points; the existing trail still fades away
    float time{1.0f};    // seconds a point lasts
    float min_vertex_distance{0.1f}; // metres
    float width_start{0.2f};         // metres at the head
    float width_end{0.0f};           // metres at the tail
    math::Color color_start{1, 1, 1, 1};
    math::Color color_end{1, 1, 1, 0};
    float intensity{1.0f};
    Uuid texture;
    bool additive{false};
    float softness{0.05f};
    float teleport_distance{10.0f}; // metres; 0 = never break the trail
    std::uint32_t max_points{256};
    // Runtime, not saved: kept points oldest first, and the trail's own clock.
    struct Sample {
        math::Vec3 position;
        double born{0};
    };
    std::vector<Sample> samples;
    double clock{0};
};
// Advances every TrailRenderer by `dt` seconds: ages and drops old points and adds a point where
// the entity's origin has moved far enough. Installed in Phase::PostUpdate by add_builtin_systems.
void update_trails(scene::Scene& scene, float dt);
// Appends the trail's ribbon points (oldest first, the head at `head`, usually the entity's
// current world origin) to `out` and grows `bounds`; returns how many were appended (0 when
// disabled or shorter than two points).
std::size_t trail_points(const TrailRendererComponent& trail, math::Vec3 head, std::vector<LinePoint>& out, math::Aabb& bounds);

// World-space text (ADR-0424), like Unreal's TextRender and TextMeshPro 3D: `text` (UTF-8, with
// '\n' for new lines; Latin, Cyrillic, Greek, Bengali and Arabic with the built-in fonts) drawn on
// a double-sided card in the entity's XY plane facing +Z, `size` metres per line, wrapped at
// `max_width` metres when > 0. `pivot` is the point of the text block at the entity's origin
// (0, 0 bottom left .. 1, 1 top right). Unlit by default so it reads like a sign or a label.
struct TextRenderComponent {
    enum class Align : std::uint8_t { Left, Center, Right };
    enum class Billboard : std::uint8_t { None, Upright, Full };
    // Same values as gameui::TextCount (ADR-1574 appended Range and Select).
    enum class Count : std::uint8_t { None, Cardinal, Ordinal, Range, Select };
    std::string text{"Text"};
    // Localization key (ADR-0426): when set and the scene's string tables have it, its translation
    // is shown instead of `text`; with plural != None the key's plural form is picked for `count`.
    std::string key;
    Count plural{Count::None};
    float count{0};
    float count_end{0}; // range mode: the range end, {end} (ADR-1574)
    std::string choice; // select mode: key.<choice>, then key.other (ADR-1574)
    std::string params; // placeholders for the key's text: `name=value; other=value` (ADR-1574)
    std::string font; // .ttf/.otf asset path under assets/; empty = built-in (Inter + Noto)
    float size{0.5f}; // metres per line
    math::Color color{1, 1, 1, 1};
    Align align{Align::Center};
    math::Vec2 pivot{0.5f, 0.5f};
    float max_width{0.0f}; // metres; 0 = no wrapping
    bool bold{false};
    Billboard billboard{Billboard::None};
    bool unlit{true};
    float intensity{1.0f}; // unlit brightness; above 1 glows with bloom
    bool cast_shadows{false};
    bool visible{true};
};

// Mirror (ADR-0282): a flat rectangle in the entity's local XY plane, reflecting towards local +Z,
// sized by `size` times the entity's scale. Place it a few millimetres in front of its backing.
// The nearest mirror in view takes the frame's planar reflection; others show fallback_color.
struct MirrorComponent {
    math::Vec2 size{0.6f, 0.9f};                // width, height (metres)
    math::Color tint{0.95f, 0.95f, 0.95f, 1};   // silvering colour
    float reflectance{0.9f};                    // 0..1 over the backing
    float haze{0.0f};                           // 0 clear .. 1 milky, dirty glass
    math::Color fallback_color{0.05f, 0.05f, 0.055f, 1}; // linear radiance without a planar view
    bool planar_reflection{true};
    bool visible{true};
};

// Local reflection probe: captures the scene around the entity once (and again when moved or
// when `revision` changes) into a prefiltered cubemap; objects whose centre is inside the
// world-aligned box get box-projected reflections and the probe's diffuse light.
struct ReflectionProbeComponent {
    math::Vec3 size{10.0f, 5.0f, 10.0f}; // box extents in metres, centred on the entity
    math::Vec3 capture_offset{};         // capture point relative to the entity (inside the box)
    float intensity{1.0f};
    std::uint32_t resolution{128};       // face size of the capture (16..512)
    std::uint32_t revision{0};           // change to force a recapture
};

// A box of irradiance probes centred on the entity (ADR-0056): baked progressively from scene captures,
// then lit surfaces inside take their diffuse ambient light from it instead of the sky.
struct IrradianceVolumeComponent {
    math::Vec3 size{20.0f, 8.0f, 20.0f}; // world-aligned box in metres, centred on the entity
    float spacing{2.5f};                 // target distance between probes (counts are capped per axis)
    float intensity{1.0f};
    float normal_offset{0.25f};          // lookup offset along the surface normal (reduces leaking)
    std::uint32_t resolution{16};        // capture face size per probe (16..128)
    std::uint32_t bounces{2};            // bake passes: 1 = direct light only, each extra pass adds a bounce
    std::uint32_t revision{0};           // change to force a rebake
    // Dynamic GI (ADR-0057, High/Ultra): after the bake, keep re-capturing probes round-robin so
    // the volume follows lighting changes. `dynamic_blend` is the weight of each new capture.
    bool dynamic{false};
    float dynamic_blend{0.5f};
};

// Projected decal (ADR-0064): a box centred on the entity (size scaled by the entity's scale)
// projects `texture` along the entity's local -Z axis onto the opaque surfaces inside it.
struct DecalComponent {
    enum class Blend : std::uint8_t { Multiply, Alpha, Additive }; // matches render::DecalBlend
    Uuid texture;                       // nil = solid colour
    math::Vec3 size{1.0f, 1.0f, 0.5f};  // box width, height, projection depth (metres)
    math::Color color{1, 1, 1, 1};      // linear tint; alpha = opacity
    Blend blend{Blend::Multiply};
    math::Vec2 uv_min{0, 0};            // texture region (top-left)
    math::Vec2 uv_max{1, 1};            // texture region (bottom-right)
    float angle_fade{0.3f};             // 0 = every surface .. 1 = only surfaces facing the axis
    float depth_fade{0.2f};             // fade over this fraction of the depth at the box ends
    std::int32_t sort_order{0};         // higher draws over lower
    bool visible{true};
};

// 2D light (ADR-0065). While a scene has an enabled Light2D, lit sprites, tilemaps and alpha 2D
// particles are multiplied by the sum of the Global lights (ambient) and the Point/Spot lights
// covering them; without any, 2D scenes stay unlit. Spots shine along the entity's local -Y axis.
struct Light2DComponent {
    enum class Type : std::uint8_t { Point, Spot, Global };
    Type type{Type::Point};
    math::Color color{1, 1, 1, 1};
    float intensity{1.0f};
    float radius{5.0f};               // world units (scaled by the entity's largest XY scale)
    float inner_angle_degrees{25.0f}; // spot half-angles: full light inside inner,
    float outer_angle_degrees{40.0f}; // none beyond outer
    float falloff{1.0f};              // < 1 broader, > 1 tighter
    float height{1.0f};               // above the sprite plane: shading of normal-mapped sprites (ADR-0255)
    bool shadows{false};              // ShadowCaster2D outlines block this light
    float shadow_strength{1.0f};      // 0 = no darkening, 1 = black in shadow
    float shadow_softness{0.0f};      // emitting radius in world units: 0 = hard edges (ADR-0422)
    bool enabled{true};
};

// Blocks 2D lights that have `shadows` on (ADR-0255). The outline is a simple polygon in the
// entity's local XY plane; empty = the entity's Sprite rectangle (its size and pivot), or a unit
// square without a sprite. The caster's own area stays lit unless `self_shadow`.
struct ShadowCaster2DComponent {
    std::vector<math::Vec2> outline;
    bool self_shadow{false};
    bool enabled{true};
};

// Registers serializers ("Rotator", "Oscillator", "Environment"). Idempotent; call once at startup before
// loading scenes so these components are not treated as unknown.
void register_components();
// Adds the built-in behaviour systems to a simulation.
void add_builtin_systems(Simulation& sim);

} // namespace gamut::gameplay
