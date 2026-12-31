// SPDX-License-Identifier: Apache-2.0
#include "gamut/xr/xr.hpp"

#include "gamut/core/log.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <thread>
#include <type_traits>

#if defined(GAMUT_HAS_OPENXR)
#include <openxr/openxr.h>
#endif

namespace gamut::xr {

using math::Mat4;
using math::Vec3;
using math::Vec4;

Mat4 pose_matrix(const Pose& pose) noexcept { return Mat4::trs(pose.position, pose.orientation, {1, 1, 1}); }

render::Camera3D eye_camera(const Pose& eye, const Fov& fov, float z_near, float z_far, const Mat4& origin) noexcept {
    render::Camera3D c;
    const Mat4 world = origin * pose_matrix(eye);
    c.view = inverse(world);
    c.position = world.transform_point({0, 0, 0});
    c.z_near = z_near;
    c.z_far = z_far;
    c.off_axis = Vec4(std::tan(fov.left), std::tan(fov.right), std::tan(fov.down), std::tan(fov.up));
    // The larger vertical half angle, so symmetric-frustum heuristics cover the whole eye.
    c.fov_y = 2.0f * std::max(std::fabs(fov.up), std::fabs(fov.down));
    return c;
}

Mat4 rig_origin(Vec3 position, Vec3 forward) noexcept {
    const float len = std::sqrt(forward.x * forward.x + forward.z * forward.z);
    // Straight up or down: no heading to keep, so tracking space faces the world's -Z.
    const float yaw = len > 1e-5f ? std::atan2(-forward.x, -forward.z) : 0.0f;
    return Mat4::trs(position, math::Quat::axis_angle({0, 1, 0}, yaw), {1, 1, 1});
}

render::Camera3D mirror_camera(const render::Camera3D& eye, float fov_y) noexcept {
    render::Camera3D c = eye;
    c.off_axis = {};
    c.fov_y = fov_y;
    return c;
}

std::string_view session_state_name(SessionState s) noexcept {
    switch (s) {
    case SessionState::Idle: return "idle";
    case SessionState::Ready: return "ready";
    case SessionState::Synchronized: return "synchronized";
    case SessionState::Visible: return "visible";
    case SessionState::Focused: return "focused";
    case SessionState::Stopping: return "stopping";
    case SessionState::LossPending: return "loss_pending";
    case SessionState::Exiting: return "exiting";
    default: return "unknown";
    }
}

SessionAction session_action(SessionState s) noexcept {
    switch (s) {
    case SessionState::Ready: return SessionAction::Begin;
    case SessionState::Stopping: return SessionAction::End;
    case SessionState::Exiting:
    case SessionState::LossPending: return SessionAction::Destroy;
    default: return SessionAction::None;
    }
}

bool session_submits_frames(SessionState s) noexcept {
    return s == SessionState::Ready || s == SessionState::Synchronized || s == SessionState::Visible || s == SessionState::Focused;
}

std::string_view reference_space_name(ReferenceSpace s) noexcept {
    switch (s) {
    case ReferenceSpace::View: return "view";
    case ReferenceSpace::Stage: return "stage";
    default: return "local";
    }
}

#if defined(GAMUT_HAS_OPENXR)

namespace {

template <class Handle> Handle to_handle(std::uint64_t v) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<Handle>(static_cast<std::uintptr_t>(v));
    else return static_cast<Handle>(v);
}
template <class Handle> std::uint64_t from_handle(Handle h) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<std::uintptr_t>(h);
    else return static_cast<std::uint64_t>(h);
}

Pose to_pose(const XrPosef& p) noexcept {
    return {{p.position.x, p.position.y, p.position.z}, {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}};
}
XrPosef to_xr(const Pose& p) noexcept {
    XrPosef r{};
    r.position = {p.position.x, p.position.y, p.position.z};
    r.orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    return r;
}
XrReferenceSpaceType to_xr(ReferenceSpace s) noexcept {
    switch (s) {
    case ReferenceSpace::View: return XR_REFERENCE_SPACE_TYPE_VIEW;
    case ReferenceSpace::Stage: return XR_REFERENCE_SPACE_TYPE_STAGE;
    default: return XR_REFERENCE_SPACE_TYPE_LOCAL;
    }
}
SessionState from_xr(XrSessionState s) noexcept {
    return s >= XR_SESSION_STATE_IDLE && s <= XR_SESSION_STATE_EXITING ? static_cast<SessionState>(s) : SessionState::Unknown;
}

// The OpenXR functions the session uses, loaded through SDL's xrGetInstanceProcAddr.
struct Api {
    PFN_xrGetInstanceProcAddr gpa{nullptr};
#define GAMUT_XR_FUNCTIONS(X)                                                                                          \
    X(xrGetInstanceProperties) X(xrGetSystemProperties) X(xrEnumerateViewConfigurationViews) X(xrEnumerateReferenceSpaces) \
    X(xrCreateReferenceSpace) X(xrDestroySpace) X(xrDestroySession) X(xrPollEvent) X(xrBeginSession) X(xrEndSession)   \
    X(xrRequestExitSession) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrAcquireSwapchainImage)   \
    X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrResultToString)
#define GAMUT_XR_DECLARE(name) PFN_##name name{nullptr};
    GAMUT_XR_FUNCTIONS(GAMUT_XR_DECLARE)
#undef GAMUT_XR_DECLARE

    Status load(XrInstance instance) {
#define GAMUT_XR_LOAD(name)                                                                                            \
    if (gpa(instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&name)) != XR_SUCCESS || !name)                      \
        return make_error(ErrorCode::Unsupported, "OpenXR runtime lacks " #name);
        GAMUT_XR_FUNCTIONS(GAMUT_XR_LOAD)
#undef GAMUT_XR_LOAD
        return {};
    }
};

} // namespace

struct Session::Impl {
    rhi::Device* device{nullptr};
    Api xr;
    XrInstance instance{XR_NULL_HANDLE};
    XrSystemId system{XR_NULL_SYSTEM_ID};
    XrSession session{XR_NULL_HANDLE};
    XrSpace space{XR_NULL_HANDLE};
    ReferenceSpace space_kind{ReferenceSpace::Local};
    SessionDesc desc;
    SessionState state{SessionState::Unknown};
    bool running{false};
    bool exit_requested{false};
    bool gone{false};
    std::string runtime_name, system_name;
    std::uint32_t width{0}, height{0};
    rhi::Format format{rhi::Format::Invalid};
    std::vector<rhi::XrSwapchainImages> swapchains; // one per eye
    std::vector<XrView> views;
    std::vector<std::uint32_t> acquired; // image index per eye, this frame
    bool frame_open{false};
    SessionStats stats;

    std::string result_text(XrResult r) const {
        char buf[XR_MAX_RESULT_STRING_SIZE] = {};
        if (xr.xrResultToString && xr.xrResultToString(instance, r, buf) == XR_SUCCESS) return buf;
        return std::to_string(static_cast<int>(r));
    }
    Error fail(const char* what, XrResult r) const {
        return make_error(ErrorCode::DeviceError, std::format("{} failed: {}", what, result_text(r)));
    }

    void destroy() {
        // xrEndSession is only valid once the runtime says Stopping (Session::~Session waits for
        // that); xrDestroySession is valid in any state.
        running = false;
        for (auto& sc : swapchains) device->destroy_xr_swapchain(sc);
        swapchains.clear();
        if (space != XR_NULL_HANDLE) xr.xrDestroySpace(space);
        space = XR_NULL_HANDLE;
        if (session != XR_NULL_HANDLE) xr.xrDestroySession(session);
        session = XR_NULL_HANDLE;
    }
};

Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Session::~Session() {
    if (!impl_) return;
    // A clean exit: ask the runtime to stop and let it walk the session through Stopping (where
    // poll_events ends it), for up to half a second; then destroy, which is valid in any state.
    if (impl_->running) {
        request_exit();
        for (int i = 0; i < 50 && impl_->running && poll_events(); ++i)
            if (impl_->running) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    impl_->destroy();
}

Result<std::unique_ptr<Session>> Session::create(rhi::Device& device, const SessionDesc& desc) {
    const rhi::XrDeviceInfo& info = device.xr();
    if (!info.valid()) return make_error(ErrorCode::InvalidArgument, "the GPU device was not created with DeviceDesc::xr.enable");
    auto impl = std::make_unique<Impl>();
    Impl& s = *impl;
    s.device = &device;
    s.desc = desc;
    s.instance = to_handle<XrInstance>(info.instance);
    s.system = static_cast<XrSystemId>(info.system);
    s.xr.gpa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(info.get_instance_proc_addr);
    GAMUT_TRY_STATUS(s.xr.load(s.instance));
    // Wrapped in a Session right away so every early return below releases what was created.
    auto session = std::unique_ptr<Session>(new Session(std::move(impl)));

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (s.xr.xrGetInstanceProperties(s.instance, &ip) == XR_SUCCESS)
        s.runtime_name = std::format("{} {}.{}.{}", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
                                     XR_VERSION_PATCH(ip.runtimeVersion));
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    if (s.xr.xrGetSystemProperties(s.instance, s.system, &sp) == XR_SUCCESS) s.system_name = sp.systemName;

    std::uint32_t view_count = 0;
    if (XrResult r = s.xr.xrEnumerateViewConfigurationViews(s.instance, s.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &view_count, nullptr);
        r != XR_SUCCESS || view_count == 0)
        return make_error(ErrorCode::Unsupported, "the XR system has no primary stereo view configuration");
    std::vector<XrViewConfigurationView> config(view_count, XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (XrResult r = s.xr.xrEnumerateViewConfigurationViews(s.instance, s.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, view_count, &view_count,
                                                            config.data());
        r != XR_SUCCESS)
        return s.fail("xrEnumerateViewConfigurationViews", r);

    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.systemId = s.system;
    auto created = device.create_xr_session(&sci);
    if (!created) return std::move(created).error();
    s.session = to_handle<XrSession>(created.value());

    // Reference space, with the Stage -> Local fallback for seated-only runtimes.
    std::uint32_t space_count = 0;
    (void)s.xr.xrEnumerateReferenceSpaces(s.session, 0, &space_count, nullptr);
    std::vector<XrReferenceSpaceType> spaces(space_count);
    if (space_count) (void)s.xr.xrEnumerateReferenceSpaces(s.session, space_count, &space_count, spaces.data());
    s.space_kind = desc.space;
    if (std::find(spaces.begin(), spaces.end(), to_xr(desc.space)) == spaces.end()) {
        if (desc.space != ReferenceSpace::Stage || !desc.stage_fallback)
            return make_error(ErrorCode::Unsupported, std::format("the XR runtime has no {} reference space", reference_space_name(desc.space)));
        GAMUT_LOG_WARN("xr", "no stage reference space; using local");
        s.space_kind = ReferenceSpace::Local;
    }
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = to_xr(s.space_kind);
    rs.poseInReferenceSpace = to_xr(Pose{});
    if (XrResult r = s.xr.xrCreateReferenceSpace(s.session, &rs, &s.space); r != XR_SUCCESS) return s.fail("xrCreateReferenceSpace", r);

    // Swapchain format: the requested one if offered, else the runtime's first sRGB one (the
    // compositor treats UNORM images as linear, so sRGB keeps SceneRenderer's output correct).
    const std::vector<rhi::Format> formats = device.xr_swapchain_formats(created.value());
    if (desc.format != rhi::Format::Invalid) {
        if (std::find(formats.begin(), formats.end(), desc.format) == formats.end())
            return make_error(ErrorCode::Unsupported, "the XR runtime does not offer the requested swapchain format");
        s.format = desc.format;
    } else {
        for (rhi::Format f : formats)
            if (f == rhi::Format::RGBA8_SRGB || f == rhi::Format::BGRA8_SRGB) {
                s.format = f;
                break;
            }
        if (s.format == rhi::Format::Invalid && !formats.empty()) s.format = formats.front();
    }
    if (s.format == rhi::Format::Invalid) return make_error(ErrorCode::Unsupported, "the XR runtime offers no colour format the RHI supports");

    const float scale = std::isfinite(desc.resolution_scale) && desc.resolution_scale > 0 ? desc.resolution_scale : 1.0f;
    for (const auto& v : config) {
        const auto size = [scale](std::uint32_t rec, std::uint32_t max) {
            const auto n = static_cast<std::uint32_t>(std::lround(static_cast<float>(rec) * scale));
            return std::clamp<std::uint32_t>(n, 1, std::max<std::uint32_t>(max, 1));
        };
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | (desc.readable ? XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT : 0);
        ci.sampleCount = 1;
        ci.width = size(v.recommendedImageRectWidth, v.maxImageRectWidth);
        ci.height = size(v.recommendedImageRectHeight, v.maxImageRectHeight);
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        auto sc = device.create_xr_swapchain(created.value(), &ci, s.format);
        if (!sc) return std::move(sc).error();
        s.swapchains.push_back(std::move(sc).value());
    }
    s.width = s.swapchains.front().width;
    s.height = s.swapchains.front().height;
    s.views.assign(view_count, XrView{XR_TYPE_VIEW});
    for (auto& v : s.views) v.pose.orientation.w = 1.0f;
    s.acquired.assign(view_count, 0);
    s.state = SessionState::Idle;
    GAMUT_LOG_INFO("xr", "OpenXR session on {} ({}): {} views {}x{}, {} space", s.system_name, s.runtime_name, view_count, s.width, s.height,
                   reference_space_name(s.space_kind));
    return session;
}

bool Session::poll_events() {
    Impl& s = *impl_;
    if (s.gone) return false;
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (s.xr.xrPollEvent(s.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(ev);
            s.state = from_xr(changed.state);
            ++s.stats.state_changes;
            GAMUT_LOG_INFO("xr", "session {}", session_state_name(s.state));
            switch (session_action(s.state)) {
            case SessionAction::Begin: {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XrResult r = s.xr.xrBeginSession(s.session, &bi); r == XR_SUCCESS) s.running = true;
                else GAMUT_LOG_ERROR("xr", "xrBeginSession failed: {}", s.result_text(r));
                break;
            }
            case SessionAction::End:
                (void)s.xr.xrEndSession(s.session);
                s.running = false;
                break;
            case SessionAction::Destroy:
                s.running = false;
                s.gone = true;
                break;
            case SessionAction::None: break;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            s.running = false;
            s.gone = true;
        }
        ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
    }
    return !s.gone;
}

SessionState Session::state() const noexcept { return impl_->state; }
bool Session::running() const noexcept { return impl_->running; }
bool Session::exit_requested() const noexcept { return impl_->exit_requested; }

void Session::request_exit() {
    Impl& s = *impl_;
    if (s.exit_requested || !s.running) return;
    if (s.xr.xrRequestExitSession(s.session) == XR_SUCCESS) s.exit_requested = true;
}

Result<Frame> Session::begin_frame() {
    Impl& s = *impl_;
    if (!s.running) return make_error(ErrorCode::InvalidArgument, "begin_frame() needs a running session (poll_events() first)");
    if (s.frame_open) return make_error(ErrorCode::InvalidArgument, "begin_frame() called twice without end_frame()");
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    if (XrResult r = s.xr.xrWaitFrame(s.session, &wi, &fs); XR_FAILED(r)) return s.fail("xrWaitFrame", r);
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XrResult r = s.xr.xrBeginFrame(s.session, &bi); XR_FAILED(r)) return s.fail("xrBeginFrame", r);
    s.frame_open = true;
    ++s.stats.frames_begun;

    Frame frame;
    frame.display_time = fs.predictedDisplayTime;
    frame.should_render = fs.shouldRender == XR_TRUE;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = fs.predictedDisplayTime;
    li.space = s.space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    std::vector<XrView> located(s.views.size(), XrView{XR_TYPE_VIEW});
    std::uint32_t n = 0;
    if (s.xr.xrLocateViews(s.session, &li, &vs, static_cast<std::uint32_t>(located.size()), &n, located.data()) == XR_SUCCESS &&
        n == located.size() && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) && (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
        s.views = located;
        frame.tracked = true;
    }
    if (!frame.should_render) return frame;

    for (std::size_t e = 0; e < s.swapchains.size(); ++e) {
        auto& sc = s.swapchains[e];
        const auto handle = to_handle<XrSwapchain>(sc.swapchain);
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XrResult r = s.xr.xrAcquireSwapchainImage(handle, &ai, &s.acquired[e]); XR_FAILED(r)) return s.fail("xrAcquireSwapchainImage", r);
        XrSwapchainImageWaitInfo wsi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wsi.timeout = XR_INFINITE_DURATION;
        if (XrResult r = s.xr.xrWaitSwapchainImage(handle, &wsi); XR_FAILED(r)) return s.fail("xrWaitSwapchainImage", r);
        Eye eye;
        eye.target = sc.images.at(s.acquired[e]);
        eye.width = sc.width;
        eye.height = sc.height;
        eye.format = sc.format;
        eye.pose = to_pose(s.views[e].pose);
        eye.fov = {s.views[e].fov.angleLeft, s.views[e].fov.angleRight, s.views[e].fov.angleUp, s.views[e].fov.angleDown};
        eye.camera = eye_camera(eye.pose, eye.fov, s.desc.z_near, s.desc.z_far);
        frame.eyes.push_back(eye);
    }
    return frame;
}

Status Session::end_frame(const Frame& frame) {
    Impl& s = *impl_;
    if (!s.frame_open) return make_error(ErrorCode::InvalidArgument, "end_frame() without begin_frame()");
    s.frame_open = false;
    const bool layer = frame.should_render && frame.eyes.size() == s.swapchains.size();
    std::vector<XrCompositionLayerProjectionView> views(s.swapchains.size(), XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    if (frame.should_render) {
        for (std::size_t e = 0; e < s.swapchains.size(); ++e) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (XrResult r = s.xr.xrReleaseSwapchainImage(to_handle<XrSwapchain>(s.swapchains[e].swapchain), &ri); XR_FAILED(r))
                return s.fail("xrReleaseSwapchainImage", r);
            views[e].pose = s.views[e].pose;
            views[e].fov = s.views[e].fov;
            views[e].subImage.swapchain = to_handle<XrSwapchain>(s.swapchains[e].swapchain);
            views[e].subImage.imageRect.extent = {static_cast<std::int32_t>(s.swapchains[e].width), static_cast<std::int32_t>(s.swapchains[e].height)};
        }
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.space = s.space;
    projection.viewCount = static_cast<std::uint32_t>(views.size());
    projection.views = views.data();
    const auto* header = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = frame.display_time;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layer ? 1 : 0;
    ei.layers = layer ? &header : nullptr;
    if (XrResult r = s.xr.xrEndFrame(s.session, &ei); XR_FAILED(r)) return s.fail("xrEndFrame", r);
    ++(layer ? s.stats.frames_submitted : s.stats.frames_skipped);
    return {};
}

#else // !GAMUT_HAS_OPENXR

struct Session::Impl {
    std::string empty;
    SessionStats stats;
};
Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Session::~Session() = default;
Result<std::unique_ptr<Session>> Session::create(rhi::Device&, const SessionDesc&) {
    return make_error(ErrorCode::Unsupported, "OpenXR needs SDL 3.6: configure with -DGAMUT_SDL_PREVIEW=ON");
}
bool Session::poll_events() { return false; }
SessionState Session::state() const noexcept { return SessionState::Unknown; }
bool Session::running() const noexcept { return false; }
bool Session::exit_requested() const noexcept { return false; }
void Session::request_exit() {}
Result<Frame> Session::begin_frame() { return make_error(ErrorCode::Unsupported, "OpenXR is not built in"); }
Status Session::end_frame(const Frame&) { return make_error(ErrorCode::Unsupported, "OpenXR is not built in"); }

#endif

#if defined(GAMUT_HAS_OPENXR)
const std::string& Session::runtime_name() const noexcept { return impl_->runtime_name; }
const std::string& Session::system_name() const noexcept { return impl_->system_name; }
ReferenceSpace Session::space() const noexcept { return impl_->space_kind; }
std::uint32_t Session::eye_width() const noexcept { return impl_->width; }
std::uint32_t Session::eye_height() const noexcept { return impl_->height; }
rhi::Format Session::format() const noexcept { return impl_->format; }
#else
const std::string& Session::runtime_name() const noexcept { return impl_->empty; }
const std::string& Session::system_name() const noexcept { return impl_->empty; }
ReferenceSpace Session::space() const noexcept { return ReferenceSpace::Local; }
std::uint32_t Session::eye_width() const noexcept { return 0; }
std::uint32_t Session::eye_height() const noexcept { return 0; }
rhi::Format Session::format() const noexcept { return rhi::Format::Invalid; }
#endif
const SessionStats& Session::stats() const noexcept { return impl_->stats; }

} // namespace gamut::xr
