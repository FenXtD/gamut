// SPDX-License-Identifier: Apache-2.0
// Path-traced reference view (ADR-2431): View > View Mode > Path Traced (Reference) shows the
// edited scene through the compute GpuPathTracer (ADR-2420, ADR-2424) from the editor camera.
// The scene is gathered and uploaded again when the undo revision, the scene or the size
// changes, the image restarts when the camera moves, and each frame adds samples until
// kReferenceMaxSamples, after which an idle view costs nothing. With denoising on (ADR-2443) the
// shown image is filtered on the CPU over first-hit AOVs traced once per upload or view, and only
// at the samples counts reference_denoise_due picks, so the filter's cost does not grow with them.
#include "gamut/editor/editor.hpp"

#include "gamut/gameplay/gameplay.hpp"
#include "gamut/render/path_tracer.hpp"
#include "gamut/runtime/scene_lightmap.hpp"

#include <algorithm>
#include <cmath>

namespace gamut::editor {

using namespace scene;

struct Editor::ReferenceView {
    rhi::Device* device{nullptr};
    std::unique_ptr<render::GpuPathTracer> tracer;
    std::optional<runtime::PreparedLightmapBake> prepared; // the uploaded scene's meshes
    bool uploaded{false};
    std::uint64_t revision{0};
    const Scene* scene{nullptr};
    std::uint32_t width{0}, height{0};
    render::PathTraceCamera camera{};
    float exposure{1.0f};
    rhi::TextureHandle shown_texture{};
    std::uint32_t shown_samples{0};
    bool shown_denoised{false};
    bool shown_mode{false}; // whether the shown image was meant to be denoised
    std::optional<render::PathTraceAovs> aovs; // for the current upload and view
    render::PathTraceSettings settings;
    std::string status;
};

void Editor::ReferenceViewDeleter::operator()(ReferenceView* p) const noexcept { delete p; }

std::uint32_t Editor::reference_view_samples() const noexcept {
    return reference_ && reference_->tracer ? reference_->tracer->samples() : 0;
}

const std::string& Editor::reference_view_status() const noexcept {
    static const std::string none;
    return reference_ ? reference_->status : none;
}

std::uint32_t Editor::reference_view_shown_samples() const noexcept { return reference_ ? reference_->shown_samples : 0; }

bool Editor::reference_view_shown_denoised() const noexcept { return reference_ && reference_->shown_denoised; }

void Editor::set_reference_view_denoise(bool on) {
    if (reference_denoise_ == on) return;
    reference_denoise_ = on;
    if (reference_) reference_->shown_samples = 0; // show the other image next frame
}

void Editor::set_reference_view(bool on) {
    if (reference_view_ == on) return;
    reference_view_ = on;
    if (!on) reference_.reset(); // frees the scene's GPU buffers
}

namespace {

bool same_camera(const render::PathTraceCamera& a, const render::PathTraceCamera& b) {
    return math::length(a.position - b.position) < 1e-6f && math::length(a.target - b.target) < 1e-6f &&
           math::length(a.up - b.up) < 1e-6f && std::fabs(a.fov_y - b.fov_y) < 1e-6f;
}

} // namespace

Status Editor::render_reference_view(rhi::CommandBuffer& cmd, Scene& s, std::uint32_t w, std::uint32_t h) {
    if (!reference_) {
        reference_.reset(new ReferenceView);
        reference_->device = &gpu_.device();
        auto t = render::GpuPathTracer::create(gpu_.device());
        if (!t) {
            reference_->status = "unavailable: " + t.error().message;
            return {};
        }
        reference_->tracer = std::move(t).value();
    }
    ReferenceView& rv = *reference_;
    if (!rv.tracer) return {};
    render::PathTraceSettings settings;
    settings.width = w;
    settings.height = h;
    settings.bounces = 4;
    const render::Camera3D cam = camera_.camera3d();
    settings.camera.position = cam.position;
    settings.camera.target = camera_.target;
    if (math::length(settings.camera.target - settings.camera.position) < 1e-4f)
        settings.camera.target = settings.camera.position + math::Vec3{0, 0, -1};
    settings.camera.fov_y = cam.fov_y;
    const std::uint64_t revision = undo_.revision();
    if (!rv.uploaded || rv.revision != revision || rv.scene != &s || rv.width != w || rv.height != h) {
        auto prepared = runtime::prepare_scene_path_trace(s, db_.get());
        if (!prepared) {
            rv.status = "scene: " + prepared.error().message;
            return {};
        }
        rv.prepared = std::move(prepared).value();
        const render::LightmapScene ls = runtime::prepared_lightmap_scene(*rv.prepared);
        if (auto st = rv.tracer->upload(ls, settings); !st) {
            rv.status = "upload: " + st.error().message;
            rv.uploaded = false;
            return {};
        }
        rv.exposure = 1.0f;
        s.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) {
            const float manual = std::isfinite(e.exposure) && e.exposure > 0.0f ? e.exposure : 1.0f;
            const float comp = std::isfinite(e.exposure_compensation) ? std::clamp(e.exposure_compensation, -16.0f, 16.0f) : 0.0f;
            rv.exposure = manual * std::exp2(comp);
        });
        rv.uploaded = true;
        rv.revision = revision;
        rv.scene = &s;
        rv.width = w;
        rv.height = h;
        rv.camera = settings.camera;
        rv.shown_samples = 0;
        rv.aovs.reset();
        rv.status.clear();
    } else if (!same_camera(rv.camera, settings.camera)) {
        if (auto st = rv.tracer->set_view(settings); !st) return st;
        rv.camera = settings.camera;
        rv.shown_samples = 0;
        rv.aovs.reset();
    }
    rv.settings = settings;
    if (rv.tracer->samples() < kReferenceMaxSamples)
        if (auto st = rv.tracer->accumulate(kReferenceSamplesPerFrame); !st) {
            rv.status = "trace: " + st.error().message;
            return {};
        }
    const std::uint32_t samples = rv.tracer->samples();
    // Denoised frames refresh only at the due counts (and when sampling stops) to bound the cost;
    // before the first one the raw estimate is shown every frame.
    const bool denoise = reference_denoise_ && samples >= 4;
    const bool fresh = rv.shown_samples == 0 || rv.shown_texture != viewport_tex_ || rv.shown_mode != denoise;
    if (!fresh && rv.shown_samples == samples) return {};
    if (denoise && !fresh && !reference_denoise_due(samples) && samples < kReferenceMaxSamples) return {};
    render::ImageF variance;
    auto img = rv.tracer->image(denoise ? &variance : nullptr);
    if (!img) return std::move(img).error();
    render::ImageF shown = std::move(img).value();
    bool denoised = false;
    if (denoise) {
        if (!rv.aovs) {
            const render::LightmapScene ls = runtime::prepared_lightmap_scene(*rv.prepared);
            auto aovs = render::path_trace_aovs(ls, rv.settings, &workers());
            if (aovs) rv.aovs = std::move(aovs).value();
            else rv.status = "denoise: " + aovs.error().message;
        }
        if (rv.aovs) {
            auto filtered = render::path_trace_denoise(shown, *rv.aovs, &variance, {}, &workers());
            if (filtered) {
                shown = std::move(filtered).value();
                denoised = true;
            } else {
                rv.status = "denoise: " + filtered.error().message;
            }
        }
    }
    const render::Image display = render::path_trace_display(shown, std::log2(rv.exposure), true);
    cmd.upload_texture(viewport_tex_, display.pixels);
    rv.shown_texture = viewport_tex_;
    rv.shown_samples = samples;
    rv.shown_denoised = denoised;
    rv.shown_mode = denoise;
    return {};
}

} // namespace gamut::editor
