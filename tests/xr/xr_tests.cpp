// SPDX-License-Identifier: Apache-2.0
// gamut_xr (ADR-2421): eye-camera math always; a live OpenXR session against Monado's simulated
// headset (monado-service, null compositor) when the build has OpenXR and the service exists.
#include "gamut/platform/platform.hpp"
#include "gamut/render/gpu_context.hpp"
#include "gamut/xr/xr.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ostream>
#include <string>

#if defined(__linux__)
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <spawn.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

using namespace gamut;
using math::Mat4;
using math::Vec3;
using math::Vec4;

namespace {

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

Vec4 clip(const Mat4& m, Vec3 p) { return m * Vec4(p, 1.0f); }

} // namespace

TEST_CASE("off-axis perspective matches the symmetric one and maps the frustum edges") {
    const float t = std::tan(0.5f);
    const Mat4 sym = Mat4::perspective(1.0f, 1.0f, 0.1f, 100.0f);
    const Mat4 off = Mat4::perspective_off_axis(-t, t, -t, t, 0.1f, 100.0f);
    for (int c = 0; c < 4; ++c) {
        CHECK(near(sym[c].x, off[c].x));
        CHECK(near(sym[c].y, off[c].y));
        CHECK(near(sym[c].z, off[c].z));
        CHECK(near(sym[c].w, off[c].w));
    }
    // Asymmetric: a point on the left edge (x/-z = left tangent) lands on NDC x = -1, the right
    // edge on +1, likewise down/up; near maps to depth 0 and far to 1.
    const float l = -0.9f, r = 0.6f, d = -0.8f, u = 0.7f;
    const Mat4 m = Mat4::perspective_off_axis(l, r, d, u, 0.1f, 100.0f);
    const float z = -5.0f;
    Vec4 p = clip(m, {l * 5.0f, 0, z});
    CHECK(near(p.x / p.w, -1.0f));
    p = clip(m, {r * 5.0f, 0, z});
    CHECK(near(p.x / p.w, 1.0f));
    p = clip(m, {0, d * 5.0f, z});
    CHECK(near(p.y / p.w, -1.0f));
    p = clip(m, {0, u * 5.0f, z});
    CHECK(near(p.y / p.w, 1.0f));
    p = clip(m, {0, 0, -0.1f});
    CHECK(near(p.z / p.w, 0.0f));
    p = clip(m, {0, 0, -100.0f});
    CHECK(near(p.z / p.w, 1.0f, 1e-3f));
}

TEST_CASE("eye cameras follow the OpenXR pose and field of view") {
    xr::Pose eye;
    eye.position = {0.03f, 1.6f, 0.0f};
    eye.orientation = math::Quat::axis_angle({0, 1, 0}, 1.5707963f); // looking down -X
    const xr::Fov fov{-0.8f, 0.7f, 0.75f, -0.85f};
    const render::Camera3D cam = xr::eye_camera(eye, fov, 0.05f, 200.0f);
    CHECK(cam.is_off_axis());
    CHECK(near(cam.position.x, 0.03f));
    CHECK(near(cam.position.y, 1.6f));
    CHECK(near(cam.fov_y, 1.7f)); // twice the larger vertical half angle
    CHECK(near(cam.off_axis.x, std::tan(-0.8f)));
    CHECK(near(cam.off_axis.w, std::tan(0.75f)));
    const Vec3 f = cam.forward();
    CHECK(near(f.x, -1.0f, 1e-3f));
    CHECK(near(f.z, 0.0f, 1e-3f));
    // A point straight ahead projects off-centre by the asymmetry of the frustum.
    const Mat4 vp = cam.projection(1.0f) * cam.view;
    const Vec4 c = clip(vp, eye.position + f * 3.0f);
    const float expect_x = (std::tan(0.7f) + std::tan(-0.8f)) / (std::tan(0.7f) - std::tan(-0.8f));
    CHECK(near(c.x / c.w, -expect_x, 1e-3f));
    // The containing symmetric half extent covers both sides.
    const math::Vec2 e = cam.half_extent(2.0f, 1.0f);
    CHECK(near(e.x, std::tan(0.8f) * 2.0f));
    CHECK(near(e.y, std::tan(0.85f) * 2.0f));
    // Tracking space placed in the world by the rig origin.
    const render::Camera3D moved = xr::eye_camera(eye, fov, 0.05f, 200.0f, Mat4::translation({10, 0, -4}));
    CHECK(near(moved.position.x, 10.03f));
    CHECK(near(moved.position.z, -4.0f));
}

TEST_CASE("the XR rig keeps the game camera's position and heading, not its pitch") {
    // A camera at (2, 1.7, 5) looking down at 45 degrees towards +X.
    const Vec3 fwd = math::normalize(Vec3{1, -1, 0});
    const Mat4 o = xr::rig_origin({2, 1.7f, 5}, fwd);
    const Vec3 p = o.transform_point({0, 0, 0});
    CHECK(near(p.x, 2.0f));
    CHECK(near(p.y, 1.7f));
    CHECK(near(p.z, 5.0f));
    const Vec3 ahead = o.transform_vector({0, 0, -1}); // tracking space's forward
    CHECK(near(ahead.x, 1.0f, 1e-4f));
    CHECK(near(ahead.y, 0.0f, 1e-4f));
    const Vec3 up = o.transform_vector({0, 1, 0});
    CHECK(near(up.y, 1.0f, 1e-4f));
    // Looking straight down: no heading, tracking space faces -Z.
    const Vec3 down_ahead = xr::rig_origin({}, {0, -1, 0}).transform_vector({0, 0, -1});
    CHECK(near(down_ahead.z, -1.0f, 1e-4f));
    // The mirror keeps the eye's view but a symmetric projection.
    const render::Camera3D eye = xr::eye_camera({}, xr::Fov{-0.9f, 0.6f, 0.7f, -0.8f}, 0.1f, 100.0f, o);
    const render::Camera3D m = xr::mirror_camera(eye, 1.0f);
    CHECK_FALSE(m.is_off_axis());
    CHECK(near(m.fov_y, 1.0f));
    CHECK(near(m.view[3].x, eye.view[3].x));
}

TEST_CASE("rig_pose places tracked poses in the world like rig_origin (ADR-2450)") {
    const Vec3 fwd = math::normalize(Vec3{1, -1, 0});
    const xr::Pose hand{{0.2f, -0.3f, -0.5f}, math::Quat::axis_angle({1, 0, 0}, 0.4f)};
    const xr::Pose w = xr::rig_pose(hand, {2, 1.7f, 5}, fwd);
    const Mat4 m = xr::rig_origin({2, 1.7f, 5}, fwd) * xr::pose_matrix(hand);
    const Vec3 p = m.transform_point({0, 0, 0});
    CHECK(near(w.position.x, p.x, 1e-4f));
    CHECK(near(w.position.y, p.y, 1e-4f));
    CHECK(near(w.position.z, p.z, 1e-4f));
    const Vec3 a = m.transform_vector({0, 0, -1});
    const Vec3 b = w.orientation.rotate({0, 0, -1});
    CHECK(near(a.x, b.x, 1e-4f));
    CHECK(near(a.y, b.y, 1e-4f));
    CHECK(near(a.z, b.z, 1e-4f));
}

TEST_CASE("session lifecycle actions follow the OpenXR state machine") {
    using xr::SessionAction;
    using xr::SessionState;
    CHECK(xr::session_action(SessionState::Idle) == SessionAction::None);
    CHECK(xr::session_action(SessionState::Ready) == SessionAction::Begin);
    CHECK(xr::session_action(SessionState::Focused) == SessionAction::None);
    CHECK(xr::session_action(SessionState::Stopping) == SessionAction::End);
    CHECK(xr::session_action(SessionState::Exiting) == SessionAction::Destroy);
    CHECK(xr::session_action(SessionState::LossPending) == SessionAction::Destroy);
    CHECK(xr::session_submits_frames(SessionState::Visible));
    CHECK_FALSE(xr::session_submits_frames(SessionState::Idle));
    CHECK_FALSE(xr::session_submits_frames(SessionState::Stopping));
    CHECK(xr::session_state_name(SessionState::Focused) == "focused");
    CHECK(xr::reference_space_name(xr::ReferenceSpace::Stage) == "stage");
}

TEST_CASE("controller bindings are suggested for the common interaction profiles") {
    const auto profiles = xr::interaction_profiles();
    CHECK(profiles.size() == 5);
    CHECK(std::find(profiles.begin(), profiles.end(), "/interaction_profiles/khr/simple_controller") != profiles.end());
    CHECK(std::find(profiles.begin(), profiles.end(), "/interaction_profiles/oculus/touch_controller") != profiles.end());
}

TEST_CASE("XR controllers play as a standard gamepad") {
    std::array<xr::Controller, 2> hands{};
    platform::GamepadState pad;
    xr::controllers_to_gamepad(hands, pad);
    CHECK_FALSE(pad.connected);
    hands[0].active = hands[1].active = true;
    hands[0].thumbstick = {0.25f, 1.0f}; // pushed forward
    hands[1].thumbstick = {-1.0f, 0.0f};
    hands[0].trigger = 0.3f;
    hands[1].trigger = 1.0f;
    hands[1].primary = true;
    hands[0].secondary = true;
    hands[0].squeeze = 0.9f;
    hands[1].squeeze = 0.2f;
    hands[0].menu = true;
    xr::controllers_to_gamepad(hands, pad);
    using A = platform::GamepadAxis;
    using B = platform::GamepadButton;
    const auto ax = [&](A a) { return pad.axes[static_cast<std::size_t>(a)]; };
    const auto bt = [&](B b) { return pad.buttons[static_cast<std::size_t>(b)]; };
    CHECK(pad.connected);
    CHECK(pad.name == "XR controllers");
    CHECK(ax(A::LeftX) == doctest::Approx(0.25f));
    CHECK(ax(A::LeftY) == doctest::Approx(-1.0f)); // forward is up: negative, as SDL reports sticks
    CHECK(ax(A::RightX) == doctest::Approx(-1.0f));
    CHECK(ax(A::LeftTrigger) == doctest::Approx(0.3f));
    CHECK(ax(A::RightTrigger) == doctest::Approx(1.0f));
    CHECK(bt(B::South));
    CHECK_FALSE(bt(B::East));
    CHECK(bt(B::North));
    CHECK_FALSE(bt(B::West));
    CHECK(bt(B::LeftShoulder));
    CHECK_FALSE(bt(B::RightShoulder));
    CHECK(bt(B::Start));
}

TEST_CASE("an XR device is refused without OpenXR support") {
    if (rhi::Device::xr_supported()) return;
    rhi::DeviceDesc dd;
    dd.headless = true;
    dd.xr.enable = true;
    auto d = rhi::Device::create(dd);
    REQUIRE_FALSE(d);
    CHECK(d.error().code == ErrorCode::Unsupported);
}

#if defined(__linux__)
namespace {

// GAMUT_REQUIRE_XR=1 (the SDL-preview CI lane): a missing runtime or device fails the test
// instead of skipping it.
bool xr_required() {
    const char* v = std::getenv("GAMUT_REQUIRE_XR");
    return v && v[0] == '1';
}

#define GAMUT_XR_SKIP(...)                                                                                             \
    do {                                                                                                               \
        std::printf("[gamut] XR session test skipped: " __VA_ARGS__);                                                  \
        std::printf("\n");                                                                                             \
        REQUIRE_FALSE_MESSAGE(xr_required(), "GAMUT_REQUIRE_XR=1 but the XR session test could not run");             \
        return;                                                                                                        \
    } while (0)

// The process listening on the Unix socket at `path`, or -1 while nothing accepts connections.
pid_t listener(const std::string& path) {
    sockaddr_un addr{};
    if (path.size() >= sizeof addr.sun_path) return -1;
    addr.sun_family = AF_UNIX;
    std::copy(path.begin(), path.end(), addr.sun_path);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    pid_t pid = -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0) {
        ucred cred{};
        socklen_t len = sizeof cred;
        pid = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 ? cred.pid : 0;
    }
    close(fd);
    return pid;
}

// A private XDG_RUNTIME_DIR for this process's Monado sockets, removed at exit. One directory
// for every test, so an OpenXR client that remembers the variable still finds the socket.
const std::string& private_runtime_dir() {
    static const struct Dir {
        std::string path;
        Dir() {
            char tmpl[] = "/tmp/gamut_xr_XXXXXX";
            if (mkdtemp(tmpl)) path = tmpl;
        }
        ~Dir() {
            std::error_code ec;
            if (!path.empty()) std::filesystem::remove_all(path, ec);
        }
    } dir;
    return dir.path;
}

// Starts monado-service with Monado's null compositor and a simulated HMD for the test's lifetime.
// The service exits when its stdin closes, so it is fed from a pipe kept open until shutdown.
//
// The service and this process use a private XDG_RUNTIME_DIR for the IPC socket. Ubuntu's
// monado-service package also installs a systemd user socket (monado.socket) on
// /run/user/<uid>/monado_comp_ipc; on the SDL-preview CI lane (run 53271129778) the Qwerty test
// connected to a "Simulated HMD" without controllers there, which is not the service it had
// started, and no SDL_GPU device came up. The service is ready when its own process accepts a
// connection on the socket; its output goes to a log file that a failing test prints.
struct Monado {
    pid_t pid{-1};
    int stdin_write{-1};
    std::string skip;
    std::string runtime_dir, log, saved_runtime_dir;
    bool had_runtime_dir{false};
    // `qwerty`: Monado's keyboard-driven "Qwerty HMD" with two simple controllers instead of the
    // controller-less simulated HMD.
    explicit Monado(bool qwerty = false) {
        const char* forced = std::getenv("GAMUT_XR_RUNTIME_EXTERNAL"); // a runtime is already running
        if (forced && forced[0] == '1') return;
        std::string path;
        for (const char* dir : {"/usr/bin", "/usr/local/bin"})
            if (const std::string p = std::string(dir) + "/monado-service"; access(p.c_str(), X_OK) == 0) path = p;
        if (path.empty()) {
            skip = "monado-service not installed";
            return;
        }
        runtime_dir = private_runtime_dir();
        if (runtime_dir.empty()) {
            skip = "mkdtemp failed";
            return;
        }
        if (const char* run = std::getenv("XDG_RUNTIME_DIR")) {
            had_runtime_dir = true;
            saved_runtime_dir = run;
        }
        setenv("XDG_RUNTIME_DIR", runtime_dir.c_str(), 1);
        int fds[2];
        if (pipe(fds) != 0) {
            skip = "pipe failed";
            return;
        }
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, fds[0], 0);
        posix_spawn_file_actions_addclose(&fa, fds[1]);
        log = runtime_dir + (qwerty ? "/monado-qwerty.log" : "/monado.log");
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        setenv("XRT_COMPOSITOR_NULL", "1", 1);
        if (qwerty) setenv("QWERTY_ENABLE", "1", 1);
        char* argv[] = {path.data(), nullptr};
        const int rc = posix_spawn(&pid, path.c_str(), &fa, nullptr, argv, environ);
        unsetenv("QWERTY_ENABLE");
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        stdin_write = fds[1];
        if (rc != 0) {
            pid = -1;
            skip = "could not start monado-service";
            return;
        }
        const std::string sock = runtime_dir + "/monado_comp_ipc";
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (pid_t owner = listener(sock); owner != pid; owner = listener(sock)) {
            if (owner >= 0) {
                skip = sock + " belongs to process " + std::to_string(owner) + ", not the monado-service started here";
                return;
            }
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid) {
                pid = -1;
                skip = "monado-service exited before opening " + sock + "\n" + output();
                return;
            }
            if (std::chrono::steady_clock::now() > until) {
                skip = "monado-service did not open " + sock + " within 20 s\n" + output();
                return;
            }
            usleep(20 * 1000);
        }
    }
    // The service's output so far, for a failure message.
    std::string output() const {
        std::ifstream f(log);
        std::ostringstream o;
        o << "monado-service output (" << log << "):\n" << f.rdbuf();
        return o.str();
    }
    ~Monado() {
        if (stdin_write >= 0) close(stdin_write);
        if (pid > 0) {
            kill(pid, SIGTERM);
            int status = 0;
            waitpid(pid, &status, 0);
        }
        if (had_runtime_dir) setenv("XDG_RUNTIME_DIR", saved_runtime_dir.c_str(), 1);
        else if (!runtime_dir.empty()) unsetenv("XDG_RUNTIME_DIR");
        if (!log.empty()) unlink(log.c_str());
    }
};

} // namespace

// Opens a headless XR device and session; empty skip on success.
struct XrRig {
    std::unique_ptr<platform::Platform> platform;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<xr::Session> session;
    std::string skip;
    explicit XrRig(const xr::SessionDesc& sd) {
        if (!std::getenv("SDL_VIDEO_DRIVER") && !std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
        platform::PlatformDesc pd;
        pd.gamepad = false;
        auto p = platform::Platform::create(pd);
        if (!p) {
            skip = p.error().message;
            return;
        }
        platform = std::move(p).value();
        rhi::DeviceDesc dd;
        dd.headless = true;
        dd.xr.enable = true;
        dd.xr.application_name = "gamut_xr_tests";
        auto created = rhi::Device::create(dd);
        if (!created) {
            skip = created.error().message;
            return;
        }
        device = std::move(created).value();
        auto s = xr::Session::create(*device, sd);
        if (!s) {
            skip = s.error().message;
            return;
        }
        session = std::move(s).value();
    }
    ~XrRig() {
        session.reset(); // before the device that owns its swapchains
        device.reset();
    }
};

TEST_CASE("OpenXR actions read both controllers of Monado's Qwerty headset") {
    if (!rhi::Device::xr_supported()) GAMUT_XR_SKIP("build without OpenXR (GAMUT_SDL_PREVIEW=OFF)");
    if (const char* v = std::getenv("GAMUT_NO_GPU"); v && v[0] == '1') GAMUT_XR_SKIP("GAMUT_NO_GPU=1");
    if (const char* v = std::getenv("GAMUT_XR_RUNTIME_EXTERNAL"); v && v[0] == '1') GAMUT_XR_SKIP("external runtime: controllers unknown");
    Monado monado(true);
    if (!monado.skip.empty()) GAMUT_XR_SKIP("%s", monado.skip.c_str());
    XrRig rig(xr::SessionDesc{});
    if (!rig.skip.empty()) GAMUT_XR_SKIP("%s\n%s", rig.skip.c_str(), monado.output().c_str());
    xr::Session& session = *rig.session;
    INFO(session.system_name());

    std::array<xr::Controller, 2> hands{};
    int frames = 0;
    for (int i = 0; i < 4000 && frames < 30; ++i) {
        REQUIRE(session.poll_events());
        if (!session.running()) {
            usleep(2000);
            continue;
        }
        auto f = session.begin_frame();
        REQUIRE_MESSAGE(f, (f ? "" : f.error().message));
        if (session.state() == xr::SessionState::Focused) {
            hands = f->hands;
            ++frames;
        }
        REQUIRE(session.end_frame(f.value()));
    }
    REQUIRE(frames == 30);
    for (std::size_t h = 0; h < 2; ++h) {
        CAPTURE(h);
        const xr::Controller& c = hands[h];
        CHECK(c.active);
        CHECK(c.grip_tracked);
        CHECK(c.aim_tracked);
        CHECK(c.trigger >= 0.0f);
        CHECK(c.trigger <= 1.0f);
        CHECK_FALSE(c.menu); // nobody is pressing keys
        CHECK(std::fabs(c.grip.orientation.x * c.grip.orientation.x + c.grip.orientation.y * c.grip.orientation.y +
                        c.grip.orientation.z * c.grip.orientation.z + c.grip.orientation.w * c.grip.orientation.w - 1.0f) < 1e-3f);
    }
    // Qwerty holds the controllers in front of the head, left hand to the left.
    CHECK(hands[0].grip.position.x < hands[1].grip.position.x);
    CHECK(hands[0].grip.position.z < 0.0f);
    // The runtime binds one of the suggested profiles (Monado's Qwerty controllers emulate several).
    const auto profiles = xr::interaction_profiles();
    for (xr::Hand hand : {xr::Hand::Left, xr::Hand::Right}) {
        const std::string& bound = session.interaction_profile(hand);
        CAPTURE(bound);
        CHECK(std::find(profiles.begin(), profiles.end(), bound) != profiles.end());
    }
    session.vibrate(xr::Hand::Right, 0.5f, 0.1f); // accepted without error on a simulated device
}

TEST_CASE("an OpenXR session renders stereo frames on Monado's simulated headset") {
    if (!rhi::Device::xr_supported()) GAMUT_XR_SKIP("build without OpenXR (GAMUT_SDL_PREVIEW=OFF)");
    if (const char* v = std::getenv("GAMUT_NO_GPU"); v && v[0] == '1') GAMUT_XR_SKIP("GAMUT_NO_GPU=1");
    Monado monado;
    if (!monado.skip.empty()) GAMUT_XR_SKIP("%s", monado.skip.c_str());
    if (!std::getenv("SDL_VIDEO_DRIVER") && !std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
    platform::PlatformDesc pd;
    pd.gamepad = false;
    auto p = platform::Platform::create(pd);
    REQUIRE(p);
    rhi::DeviceDesc dd;
    dd.headless = true;
    dd.xr.enable = true;
    dd.xr.application_name = "gamut_xr_tests";
    auto created = rhi::Device::create(dd);
    // No Vulkan device that the runtime accepts (for example no lavapipe): not a code failure.
    if (!created) GAMUT_XR_SKIP("%s\n%s", created.error().message.c_str(), monado.output().c_str());
    auto device = std::move(created).value();
    REQUIRE(device->xr().valid());

    xr::SessionDesc sd;
    sd.space = xr::ReferenceSpace::Stage; // Monado's simulated HMD has one; Local otherwise
    sd.readable = true;
    auto s = xr::Session::create(*device, sd);
    REQUIRE_MESSAGE(s, (s ? "" : s.error().message));
    auto& session = *s.value();
    INFO(session.system_name());
    CHECK(session.eye_width() > 0);
    CHECK(session.eye_height() > 0);
    CHECK((session.format() == rhi::Format::RGBA8_SRGB || session.format() == rhi::Format::BGRA8_SRGB));

    auto ctx = render::GpuContext::create(*device);
    REQUIRE(ctx);
    auto made = render::SceneRenderer::create(*ctx.value());
    REQUIRE(made);
    render::SceneRenderer& renderer = *made.value();
    const render::DirectionalLight sun{};
    const render::Environment env{};

    int rendered = 0;
    bool focused = false;
    std::vector<std::uint8_t> left_pixels;
    for (int i = 0; i < 4000 && rendered < 12; ++i) {
        REQUIRE(session.poll_events());
        focused = focused || session.state() == xr::SessionState::Focused;
        if (!session.running()) {
            usleep(2000);
            continue;
        }
        auto f = session.begin_frame();
        REQUIRE_MESSAGE(f, (f ? "" : f.error().message));
        xr::Frame& frame = f.value();
        if (frame.should_render) {
            REQUIRE(frame.eyes.size() == 2);
            // The two eyes sit apart horizontally (interpupillary distance).
            CHECK(std::fabs(frame.eyes[0].pose.position.x - frame.eyes[1].pose.position.x) > 0.01f);
            for (std::size_t e = 0; e < frame.eyes.size(); ++e) {
                const xr::Eye& eye = frame.eyes[e];
                auto cmd = device->begin_commands();
                renderer.begin(eye.camera, sun, env);
                // A bright box ahead of the head so the eye images are not just the sky.
                renderer.box(math::Aabb{{-0.5f, 0.5f, -3.5f}, {0.5f, 1.5f, -2.5f}}, math::Color{1, 0.2f, 0.1f, 1});
                REQUIRE(renderer.render(cmd, eye.target, eye.width, eye.height, eye.format));
                if (e == 0 && rendered == 11) {
                    cmd.submit_and_wait();
                    auto px = device->read_texture(eye.target);
                    REQUIRE_MESSAGE(px, (px ? "" : px.error().message));
                    left_pixels = std::move(px).value();
                } else {
                    cmd.submit();
                }
            }
            ++rendered;
        }
        REQUIRE(session.end_frame(frame));
    }
    CHECK(rendered == 12);
    CHECK(focused);
    CHECK(session.stats().frames_submitted >= 12);
    REQUIRE(left_pixels.size() == std::size_t{session.eye_width()} * session.eye_height() * 4);
    // Rendered content (not the cleared swapchain): some variation across the image.
    std::uint8_t lo = 255, hi = 0;
    for (std::size_t i = 0; i < left_pixels.size(); i += 4) {
        lo = std::min(lo, left_pixels[i]);
        hi = std::max(hi, left_pixels[i]);
    }
    CHECK(hi > lo);

    session.request_exit();
    for (int i = 0; i < 2000 && session.poll_events(); ++i) {
        if (session.running()) {
            auto f = session.begin_frame();
            if (f) (void)session.end_frame(f.value());
        } else {
            usleep(2000);
        }
    }
    CHECK_FALSE(session.running());
}
#endif
