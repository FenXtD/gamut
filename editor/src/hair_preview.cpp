// SPDX-License-Identifier: Apache-2.0
// Hair panel preview (ADR-2314): the selected Groom on a neutral procedural head in a private
// scene and view, like the Material Editor preview (ADR-1060). It re-renders when the hair, its
// groom file or the camera changes, plus a few frames after each change while the strands build,
// so an idle panel costs nothing. Drag turns the camera.
#include "gamut/editor/editor.hpp"

#include "gamut/gameplay/gameplay.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace gamut::editor {

using namespace scene;

namespace {
constexpr std::uint32_t kHairPreviewSize = 256;
constexpr int kSettleRenders = 12; // after a change: the head field and GPU strands build over a few frames
constexpr int kWaitRenders = 240;  // at most this many while no strands are drawn yet
} // namespace

struct Editor::HairPreview {
    render::GpuContext* gpu{nullptr};
    std::unique_ptr<runtime::SceneView> view;
    rhi::TextureHandle target;
    bool failed{false};
    Scene scene;
    Entity head{}, hair{};
    float yaw{20.0f}, pitch{-10.0f};
    // What the last render showed; any difference re-renders.
    std::optional<groom::GroomComponent> shown;
    std::filesystem::file_time_type stamp{};
    float shown_yaw{0}, shown_pitch{0};
    int pending{0};
    std::uint64_t renders{0};
    std::uint32_t strands{0};
};

void Editor::HairPreviewDeleter::operator()(HairPreview* p) const noexcept {
    if (!p) return;
    if (p->target && p->gpu) p->gpu->device().destroy(p->target);
    delete p;
}

std::uint64_t Editor::hair_preview_renders() const noexcept { return hair_preview_ ? hair_preview_->renders : 0; }
std::uint32_t Editor::hair_preview_strands() const noexcept { return hair_preview_ ? hair_preview_->strands : 0; }

rhi::TextureHandle Editor::hair_preview_texture() const noexcept {
    return hair_preview_ && hair_preview_->renders > 0 ? hair_preview_->target : rhi::TextureHandle{};
}

void Editor::orbit_hair_preview(float yaw_degrees, float pitch_degrees) {
    if (!hair_preview_) {
        hair_preview_.reset(new HairPreview());
        hair_preview_->gpu = &gpu_;
    }
    HairPreview& pv = *hair_preview_;
    pv.yaw = std::fmod(pv.yaw + yaw_degrees, 360.0f);
    pv.pitch = std::clamp(pv.pitch + pitch_degrees, -70.0f, 70.0f);
}

namespace {
// The component the preview draws for `c`: on the procedural head (a mesh-grown groom grows
// there from its regions), at rest, without rigs or caches, so a still image is the groom.
groom::GroomComponent hair_preview_component(const groom::GroomComponent& c) {
    groom::GroomComponent p = c;
    p.surface = groom::GroomSurface::Head;
    p.source_head = {};
    p.landmarks.clear();
    p.simulate = false;
    p.rig = groom::HairRigSource::None;
    p.play_cache = false;
    p.wind = {0, 0, 0};
    p.scene_wind = 0.0f;
    p.sim_pixels = 0.0f;
    p.quality = 4.0f; // full detail: the head is small in the preview
    return p;
}
} // namespace

Status Editor::render_hair_preview(rhi::CommandBuffer& cmd) {
    if (!show_hair_ || !cache_ || hair_preview_entity_.is_nil()) return {};
    Scene& es = active_scene();
    const Entity src = es.find(hair_preview_entity_);
    const auto* comp = src.is_null() ? nullptr : es.world().get<groom::GroomComponent>(src);
    if (!comp) return {};
    if (!hair_preview_) {
        hair_preview_.reset(new HairPreview());
        hair_preview_->gpu = &gpu_;
    }
    HairPreview& pv = *hair_preview_;
    if (pv.failed) return {};
    const groom::GroomComponent want = hair_preview_component(*comp);
    std::filesystem::file_time_type stamp{};
    if (!want.asset.empty() && db_)
        if (const assets::AssetRecord* rec = db_->find_path(want.asset)) {
            std::error_code ec;
            stamp = std::filesystem::last_write_time(db_->source_path(*rec), ec);
        }
    const bool changed = !pv.shown || !(*pv.shown == want) || pv.stamp != stamp || pv.shown_yaw != pv.yaw || pv.shown_pitch != pv.pitch;
    if (changed) pv.pending = kSettleRenders + kWaitRenders;
    if (pv.pending <= 0) return {};
    GAMUT_PROFILE_SCOPE("editor.hair_preview");
    if (!pv.view) {
        auto v = runtime::SceneView::create(gpu_, rhi::Format::RGBA8_UNORM);
        if (!v) {
            pv.failed = true;
            notify("hair preview unavailable: " + v.error().message, true);
            return {};
        }
        pv.view = std::move(v).value();
        render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::Medium);
        rs.taa = false;
        rs.auto_exposure = false;
        rs.ssao = false;
        rs.contact_shadows = false;
        rs.bloom = false;
        rs.fxaa = true;
        rs.shadow_cascades = 1;
        rs.shadow_resolution = 1024;
        rs.hair_card_pixels = 0.0f; // always strands
        pv.view->renderer().set_settings(rs);
    }
    if (!pv.target) {
        rhi::TextureDesc d;
        d.name = "hair_preview";
        d.format = rhi::Format::RGBA8_UNORM;
        d.width = kHairPreviewSize;
        d.height = kHairPreviewSize;
        d.usage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
        auto t = gpu_.device().create_texture(d);
        if (!t) {
            pv.failed = true;
            notify("hair preview unavailable: " + t.error().message, true);
            return {};
        }
        pv.target = *t;
    }
    const float radius = std::clamp(std::isfinite(want.head_radius) ? want.head_radius : 0.11f, 0.02f, 1.0f);
    if (pv.head.is_null()) {
        // One scene kept between renders: its Groom keeps its entity, so the grown hair stays
        // cached and only regrows when the component changes.
        pv.head = pv.scene.create("Preview Head");
        auto& mr = pv.scene.world().add<MeshRendererComponent>(pv.head);
        mr.primitive = "sphere";
        mr.base_color = {0.62f, 0.46f, 0.38f, 1}; // neutral skin
        pv.hair = pv.scene.create("Preview Hair");
        pv.scene.world().add<groom::GroomComponent>(pv.hair);
        const Entity sun = pv.scene.create("Preview Light");
        auto& l = pv.scene.world().add<LightComponent>(sun);
        l.type = LightComponent::Type::Directional;
        l.shadows = true;
        l.color = {1.0f, 0.97f, 0.92f, 1};
        l.intensity = 3.0f;
        pv.scene.world().get<Transform>(sun)->rotation = math::Quat::euler(math::radians(-45.0f), math::radians(35.0f), 0.0f);
        auto& env = pv.scene.world().add<gameplay::EnvironmentComponent>(pv.scene.create("Preview Environment"));
        env.bloom_intensity = 0.0f;
        env.vignette = 0.0f;
        env.ao_intensity = 0.0f;
        env.auto_exposure = false;
        env.sky_zenith = {0.32f, 0.34f, 0.38f, 1};
        env.sky_horizon = {0.5f, 0.52f, 0.56f, 1};
        env.ground = {0.16f, 0.16f, 0.17f, 1};
        env.ambient_intensity = 0.8f;
    }
    // The unit-diameter sphere scaled to the head, a hair's breadth inside the roots.
    pv.scene.world().get<Transform>(pv.head)->scale = math::Vec3{1, 1, 1} * (radius * 2.0f * 0.985f);
    *pv.scene.world().get<groom::GroomComponent>(pv.hair) = want;
    pv.scene.update_transforms();
    pv.shown = want;
    pv.stamp = stamp;
    pv.shown_yaw = pv.yaw;
    pv.shown_pitch = pv.pitch;

    // Orbit round the head, framing the longest hair below it too.
    const float yaw = math::radians(pv.yaw), pitch = math::radians(pv.pitch);
    const math::Vec3 back{std::sin(yaw) * std::cos(pitch), -std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    const float reach = radius * 2.0f + std::clamp(std::isfinite(want.length_scale) ? want.length_scale : 1.0f, 0.2f, 4.0f) * 0.12f;
    const math::Vec3 aim{0, -reach * 0.25f, 0};
    render::Camera3D cam = render::Camera3D::look_at(aim + back * (reach * 3.2f), aim);
    cam.fov_y = math::radians(35.0f);
    cam.z_near = 0.01f;
    cam.z_far = 20.0f;
    runtime::SceneViewOptions opt;
    opt.draw_ui = false;
    opt.mode = runtime::ViewMode::ThreeD;
    opt.camera_3d = &cam;
    opt.settings.fallback_camera = cam;
    pv.view->renderer().reset_adaptation();
    pv.view->renderer().reset_history();
    const bool was_capturing = cache_->capturing_probes();
    cache_->set_capturing_probes(true);
    cache_->set_grooms_in_capture(true); // ADR-2496: the preview is of the hair
    auto stats = pv.view->render(cmd, pv.scene, *cache_, pv.target, kHairPreviewSize, kHairPreviewSize, opt);
    cache_->set_grooms_in_capture(false);
    cache_->set_capturing_probes(was_capturing);
    if (!stats) {
        pv.failed = true;
        notify("hair preview failed: " + stats.error().message, true);
        return {};
    }
    ++pv.renders;
    pv.strands = stats->extract.groom_strands;
    // Settle a few frames once strands show; keep waiting (bounded) while none do yet.
    if (pv.strands > 0) pv.pending = std::min(pv.pending - 1, kSettleRenders);
    else --pv.pending;
    return {};
}

void Editor::set_hair_preview_entity(Entity e) {
    Scene& s = active_scene();
    hair_preview_entity_ = s.world().alive(e) ? s.uuid(e) : Uuid{};
}

void Editor::draw_hair_preview(Entity e) {
    set_hair_preview_entity(e);
    Scene& s = active_scene();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float w = std::min(avail, 220.0f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - w) * 0.5f);
    const rhi::TextureHandle tex = hair_preview_texture();
    if (tex) {
        ImGui::Image(ImTextureRef(ui::UiContext::texture_id(tex)), ImVec2(w, w));
    } else {
        ImGui::Dummy(ImVec2(w, w));
        ImGui::GetWindowDrawList()->AddText(ImGui::GetItemRectMin(), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                            hair_preview_ && hair_preview_->failed ? "Preview unavailable" : "Rendering...");
    }
    if (ImGui::IsItemHovered()) {
        const ImGuiIO& io = ImGui::GetIO();
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f) && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0))
            orbit_hair_preview(-io.MouseDelta.x * 0.5f, -io.MouseDelta.y * 0.4f);
        ImGui::SetTooltip("Drag to turn the preview");
    }
    const auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    if (g && g->surface == groom::GroomSurface::Mesh && g->asset.empty())
        ImGui::TextDisabled("Shown on the standard head: hair on the mesh grows from the same regions.");
}

} // namespace gamut::editor
