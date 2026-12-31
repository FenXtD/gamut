// SPDX-License-Identifier: Apache-2.0
// OpenXR sessions on the SDL_GPU RHI (ADR-2421): session lifecycle, a reference space, the frame
// loop and one colour swapchain per eye, with cameras the SceneRenderer draws directly. OpenXR
// types stay out of this header; the runtime is loaded at run time through SDL.
#pragma once

#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/rhi/rhi.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::xr {

// A rigid transform in tracking space (OpenXR: right-handed, +Y up, -Z forward, metres; the same
// convention as Gamut's world and view space).
struct Pose {
    math::Vec3 position{};
    math::Quat orientation{};
};

// An eye's field of view as OpenXR reports it: half angles in radians, left and down negative.
struct Fov {
    float left{-0.785398f}, right{0.785398f}, up{0.785398f}, down{-0.785398f};
};

// Pure math (no runtime needed). `origin` places tracking space in the world: the player rig's
// transform, identity when tracking space is the world.
[[nodiscard]] math::Mat4 pose_matrix(const Pose& pose) noexcept;
[[nodiscard]] render::Camera3D eye_camera(const Pose& eye, const Fov& fov, float z_near, float z_far,
                                          const math::Mat4& origin = math::Mat4{}) noexcept;

// Where tracking space sits in the world for a game camera at `position` looking along
// `forward`: that position, turned about +Y only (pitch and roll would tilt the player's horizon).
// `gamut run --xr` puts the headset's local space at the scene's primary camera this way.
[[nodiscard]] math::Mat4 rig_origin(math::Vec3 position, math::Vec3 forward) noexcept;
// A tracking-space pose placed in the world by the same rig (what scripts read, ADR-2450).
[[nodiscard]] Pose rig_pose(const Pose& tracked, math::Vec3 position, math::Vec3 forward) noexcept;
// The desktop mirror of an eye: the eye's position and orientation with a symmetric `fov_y`, so
// it fills a window of any aspect without stretching.
[[nodiscard]] render::Camera3D mirror_camera(const render::Camera3D& eye, float fov_y) noexcept;

// XrSessionState, in OpenXR order.
enum class SessionState : std::uint8_t { Unknown, Idle, Ready, Synchronized, Visible, Focused, Stopping, LossPending, Exiting };
[[nodiscard]] std::string_view session_state_name(SessionState s) noexcept;
// What the application must do when the runtime moves the session to `s`: begin it (Ready), end
// it (Stopping) or tear it down (Exiting, LossPending).
enum class SessionAction : std::uint8_t { None, Begin, End, Destroy };
[[nodiscard]] SessionAction session_action(SessionState s) noexcept;
// Frames are submitted between Begin and End (Ready .. Stopping, exclusive of Stopping's end).
[[nodiscard]] bool session_submits_frames(SessionState s) noexcept;

// XrReferenceSpaceType: View follows the head, Local is seated (origin at the head's start pose),
// Stage is room-scale (origin on the floor).
enum class ReferenceSpace : std::uint8_t { View, Local, Stage };
[[nodiscard]] std::string_view reference_space_name(ReferenceSpace s) noexcept;

struct SessionDesc {
    ReferenceSpace space{ReferenceSpace::Local};
    // Falls back to Local when the runtime has no Stage space.
    bool stage_fallback{true};
    float z_near{0.05f};
    float z_far{500.0f};
    // Swapchain colour format; Invalid picks the runtime's first sRGB format the RHI knows.
    rhi::Format format{rhi::Format::Invalid};
    // Scale of the runtime's recommended per-eye resolution (clamped to its maximum).
    float resolution_scale{1.0f};
    // Also create the eye images with transfer-source usage so tests can read them back.
    bool readable{false};
};

// Controllers through OpenXR actions (ADR-2440). One set of actions with suggested bindings for
// the Khronos simple controller, Oculus Touch, Valve Index, HTC Vive and Windows Mixed Reality
// controllers; the runtime maps whichever is in use (and remaps others it knows).
enum class Hand : std::uint8_t { Left, Right };
struct Controller {
    // The runtime has a device bound to this hand's actions (inactive hands keep zeros).
    bool active{false};
    // Poses in tracking space, valid when the matching flag is set: grip is the palm (where a
    // held object sits), aim points along the controller (for rays and pointing).
    bool grip_tracked{false}, aim_tracked{false};
    Pose grip, aim;
    float trigger{0}, squeeze{0}; // 0..1 (click-only buttons read 0 or 1)
    math::Vec2 thumbstick{};      // -1..1, +Y forward; a Vive trackpad reports here too
    bool thumbstick_click{false};
    // A/X (primary) and B/Y (secondary) on Touch and Index; menu where the controller has one.
    bool primary{false}, secondary{false}, menu{false};
};
// The two controllers as one standard gamepad (ADR-2440), so games made for gamepads play in a
// headset unchanged: thumbsticks to the sticks (+Y forward becomes SDL's up = negative), triggers
// to the triggers, squeezes to the shoulders, right A/B to South/East, left X/Y to West/North,
// stick clicks to the stick buttons and menu to Start. `pad.connected` follows either hand.
void controllers_to_gamepad(const std::array<Controller, 2>& hands, platform::GamepadState& pad) noexcept;
// The interaction profiles Gamut suggests bindings for, e.g. "/interaction_profiles/khr/simple_controller".
[[nodiscard]] std::vector<std::string_view> interaction_profiles();

// One eye of a frame: the swapchain image to draw into this frame and its camera.
struct Eye {
    rhi::TextureHandle target;
    std::uint32_t width{0}, height{0};
    rhi::Format format{rhi::Format::Invalid};
    Pose pose;
    Fov fov;
    render::Camera3D camera;
};

struct Frame {
    // False when the runtime does not want pixels this frame (session not visible): skip drawing
    // and still call end_frame().
    bool should_render{false};
    std::int64_t display_time{0}; // XrTime, nanoseconds
    // Views located with valid poses; when false the eyes carry the last good poses.
    bool tracked{false};
    std::vector<Eye> eyes;
    // Controller state synced for this frame and located at its display time (Left, Right).
    std::array<Controller, 2> hands{};
};

struct SessionStats {
    std::uint64_t frames_begun{0};
    std::uint64_t frames_submitted{0}; // xrEndFrame calls that carried a projection layer
    std::uint64_t frames_skipped{0};   // xrEndFrame calls without layers (should_render false)
    std::uint32_t state_changes{0};
};

class Session {
public:
    // `device` must have been created with rhi::DeviceDesc::xr.enable and must outlive the session.
    [[nodiscard]] static Result<std::unique_ptr<Session>> create(rhi::Device& device, const SessionDesc& desc = {});
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Drains runtime events and begins or ends the session as the runtime asks. Returns false
    // once the session has exited or was lost: leave XR (or recreate the session).
    bool poll_events();
    [[nodiscard]] SessionState state() const noexcept;
    // Between xrBeginSession and xrEndSession: frames must be driven with begin_frame/end_frame.
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool exit_requested() const noexcept;
    // Ask the runtime to end the session (xrRequestExitSession); poll_events() then winds it down.
    void request_exit();

    // xrWaitFrame (blocks to pace the app to the display) + xrBeginFrame + xrLocateViews, then
    // acquires each eye's swapchain image when the frame should render. Only while running().
    [[nodiscard]] Result<Frame> begin_frame();
    // Releases the eye images and submits them as one projection layer (none when the frame
    // was not rendered). Record and submit the eye command buffers before calling this.
    [[nodiscard]] Status end_frame(const Frame& frame);

    // Rumble on a hand: amplitude 0..1 for `seconds` (OpenXR picks the frequency). Ignored when the
    // hand has no haptic output or the session is not focused.
    void vibrate(Hand hand, float amplitude, float seconds);
    // The interaction profile bound to a hand ("" until the runtime reports one).
    [[nodiscard]] const std::string& interaction_profile(Hand hand) const noexcept;

    [[nodiscard]] const std::string& runtime_name() const noexcept;
    [[nodiscard]] const std::string& system_name() const noexcept;
    [[nodiscard]] ReferenceSpace space() const noexcept;
    [[nodiscard]] std::uint32_t eye_width() const noexcept;
    [[nodiscard]] std::uint32_t eye_height() const noexcept;
    [[nodiscard]] rhi::Format format() const noexcept;
    [[nodiscard]] const SessionStats& stats() const noexcept;

    struct Impl;

private:
    explicit Session(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace gamut::xr
