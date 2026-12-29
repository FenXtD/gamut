// SPDX-License-Identifier: Apache-2.0
// Extra viewports and Quad View (ADR-1065): up to three more views of the open scene
// next to the main Viewport, each with its own camera (perspective or one of the six
// orthographic sides), like Unreal's four-pane layout, Unity's several Scene views or Godot's
// 2/3/4-viewport split. Each view has a private SceneView (its own temporal history and
// exposure) and colour target, is navigated with the main viewport's mouse and keyboard rules,
// selects with a left click and frames the selection with F. Their cameras are remembered per
// project in .gamut/viewports.json (local, not part of the game).
//
// The main viewport keeps everything that needs the game: Play renders the game camera there,
// and spline and plugin handles and the terrain and tile brushes work only in the main
// viewport. Box selection and asset drops work in every view (ADR-1516). Extra views always show the editor camera. The transform gizmo (ADR-1514) is
// drawn and dragged in every view: each view hit-tests its own camera, and a drag follows the
// view whose click started it while the others show it moving.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <utility>

namespace gamut::editor {

using namespace scene;

namespace {

constexpr const char* kWindowIds[Editor::kExtraViewports] = {"Viewport 2###ExtraViewport1", "Viewport 3###ExtraViewport2",
                                                             "Viewport 4###ExtraViewport3"};
// Quad View's defaults, the three orthographic panes of Unreal's four-pane layout.
constexpr ViewportView kQuadViews[Editor::kExtraViewports] = {ViewportView::Top, ViewportView::Front, ViewportView::Right};
constexpr std::uint32_t kDefaultW = 480, kDefaultH = 270; // until the panel reports its size
constexpr std::uint32_t kMaxSide = 8192;

fs::Path viewports_file(const project::Project& p) { return p.root() / ".gamut" / "viewports.json"; }

bool valid(int i) noexcept { return i >= 0 && i < Editor::kExtraViewports; }

} // namespace

struct Editor::ExtraViewports {
    struct View {
        bool open{false};
        EditorCamera camera;
        float ortho_saved_distance{0.0f};
        std::unique_ptr<runtime::SceneView> scene_view;
        rhi::TextureHandle target;
        std::uint32_t tex_w{0}, tex_h{0};       // the target's size
        std::uint32_t want_w{kDefaultW}, want_h{kDefaultH}; // the panel's size (or the override)
        bool size_forced{false};
        std::uint64_t renders{0};
        std::uint64_t settings_revision{0}; // the main view's render settings it last copied
        bool failed{false};
        math::Vec2 screen_origin{}, screen_size{}; // the image's screen rectangle (last drawn)
        bool drawn{false};
        bool gizmo_click{false}; // the current left click started a gizmo drag here
        bool box_selecting{false}; // a left drag here is drawing a selection box (ADR-1516)
    };
    render::GpuContext* gpu{nullptr};
    View views[kExtraViewports];
    bool quad{false};
    bool dock_pending{false}; // Quad View asked to split the main viewport's dock node
};

void Editor::ExtraViewportsDeleter::operator()(ExtraViewports* p) const noexcept {
    if (!p) return;
    for (auto& v : p->views)
        if (v.target && p->gpu) p->gpu->device().destroy(v.target);
    delete p;
}

Editor::ExtraViewports& Editor::extra_viewports() {
    if (!extra_viewports_) {
        extra_viewports_.reset(new ExtraViewports());
        extra_viewports_->gpu = &gpu_;
    }
    return *extra_viewports_;
}

// Runs `fn` with the extra view's camera in camera_, so picking, framing, view keys and
// navigation reuse the main viewport's code unchanged.
template <typename Fn> decltype(auto) Editor::with_extra_camera(int i, Fn&& fn) {
    ExtraViewports::View& v = extra_viewports().views[i];
    std::swap(camera_, v.camera);
    std::swap(ortho_saved_distance_, v.ortho_saved_distance);
    struct Restore {
        Editor* ed;
        ExtraViewports::View* v;
        ~Restore() {
            std::swap(ed->camera_, v->camera);
            std::swap(ed->ortho_saved_distance_, v->ortho_saved_distance);
        }
    } restore{this, &v};
    return fn();
}

void Editor::set_extra_viewport_open(int i, bool open) {
    if (!valid(i)) return;
    ExtraViewports& x = extra_viewports();
    ExtraViewports::View& v = x.views[i];
    if (v.open == open) return;
    if (!open && gizmo_click_view_ == i) gizmo_cancel(); // its drag has no pointer to follow
    if (open) {
        // A view opened for the first time starts on the main camera's focus point and zoom.
        if (v.renders == 0 && v.camera.target == EditorCamera{}.target && v.camera.distance == EditorCamera{}.distance) {
            v.camera.target = camera_.target;
            v.camera.distance = camera_.distance;
            v.camera.cam2d = camera_.cam2d;
            v.camera.view_height = camera_.view_height;
        }
    } else {
        x.quad = false;
    }
    v.open = open;
    save_extra_viewports();
}

bool Editor::extra_viewport_open(int i) const noexcept {
    return valid(i) && extra_viewports_ && extra_viewports_->views[i].open;
}

int Editor::extra_viewports_open() const noexcept {
    int n = 0;
    for (int i = 0; i < kExtraViewports; ++i) n += extra_viewport_open(i) ? 1 : 0;
    return n;
}

void Editor::set_extra_viewport_view(int i, ViewportView view) {
    if (!valid(i) || view >= ViewportView::Count) return;
    with_extra_camera(i, [&] { set_viewport_view(view); });
    save_extra_viewports();
}

ViewportView Editor::extra_viewport_view(int i) const noexcept {
    return valid(i) && extra_viewports_ ? extra_viewports_->views[i].camera.view : ViewportView::Perspective;
}

const EditorCamera* Editor::extra_viewport_camera(int i) const noexcept {
    return valid(i) && extra_viewports_ ? &extra_viewports_->views[i].camera : nullptr;
}

void Editor::set_extra_viewport_camera(int i, const EditorCamera& c) {
    if (!valid(i)) return;
    extra_viewports().views[i].camera = c;
    save_extra_viewports();
}

void Editor::set_quad_view(bool on) {
    ExtraViewports& x = extra_viewports();
    if (on) {
        for (int i = 0; i < kExtraViewports; ++i) {
            ExtraViewports::View& v = x.views[i];
            v.open = true;
            v.camera.target = camera_.target;
            v.camera.cam2d = camera_.cam2d;
            v.camera.view_height = camera_.view_height;
            v.camera.view = ViewportView::Perspective;
            v.ortho_saved_distance = 0.0f;
            v.camera.distance = camera_.distance;
            with_extra_camera(i, [&] { set_viewport_view(kQuadViews[i]); });
            // Orthographic zoom is the height in world units: show about what the main view frames.
            x.views[i].camera.distance = std::clamp(camera_.distance, 1.0f, 2000.0f);
        }
        x.dock_pending = true;
    } else {
        for (auto& v : x.views) v.open = false;
    }
    x.quad = on;
    save_extra_viewports();
}

bool Editor::quad_view() const noexcept { return extra_viewports_ && extra_viewports_->quad; }

void Editor::match_extra_viewport_to_main(int i) {
    if (!valid(i)) return;
    ExtraViewports::View& v = extra_viewports().views[i];
    v.camera.target = camera_.target;
    v.camera.cam2d = camera_.cam2d;
    if (!v.camera.orthographic() && !camera_.orthographic()) {
        v.camera.yaw = camera_.yaw;
        v.camera.pitch = camera_.pitch;
        v.camera.distance = camera_.distance;
    }
    save_extra_viewports();
}

void Editor::frame_selected_in_extra_viewport(int i) {
    if (!valid(i)) return;
    with_extra_camera(i, [&] { frame_selected(); });
}

Entity Editor::pick_in_extra_viewport(int i, math::Vec2 pixel, math::Vec2 size) {
    if (!valid(i)) return kNullEntity;
    return with_extra_camera(i, [&] { return pick(pixel, size); });
}

std::optional<math::Vec2> Editor::extra_viewport_project(int i, math::Vec3 world, math::Vec2 size) {
    if (!valid(i)) return std::nullopt;
    return with_extra_camera(i, [&] { return gizmo_view(size).project(world); });
}

std::size_t Editor::box_select_in_extra_viewport(int i, math::Vec2 a, math::Vec2 b, math::Vec2 size, bool additive) {
    if (!valid(i)) return 0;
    return with_extra_camera(i, [&] { return box_select(a, b, size, additive); });
}

std::optional<std::array<float, 4>> Editor::extra_viewport_screen_rect(int i) const noexcept {
    if (!valid(i) || !extra_viewports_ || !extra_viewports_->views[i].open || !extra_viewports_->views[i].drawn)
        return std::nullopt;
    const auto& v = extra_viewports_->views[i];
    return std::array<float, 4>{v.screen_origin.x, v.screen_origin.y, v.screen_size.x, v.screen_size.y};
}

void Editor::set_extra_viewport_size(int i, std::uint32_t w, std::uint32_t h) {
    if (!valid(i)) return;
    ExtraViewports::View& v = extra_viewports().views[i];
    v.size_forced = w > 0 && h > 0;
    v.want_w = std::clamp<std::uint32_t>(v.size_forced ? w : kDefaultW, 1, kMaxSide);
    v.want_h = std::clamp<std::uint32_t>(v.size_forced ? h : kDefaultH, 1, kMaxSide);
}

rhi::TextureHandle Editor::extra_viewport_texture(int i) const noexcept {
    if (!valid(i) || !extra_viewports_) return {};
    const auto& v = extra_viewports_->views[i];
    return v.renders > 0 ? v.target : rhi::TextureHandle{};
}

std::uint64_t Editor::extra_viewport_renders(int i) const noexcept {
    return valid(i) && extra_viewports_ ? extra_viewports_->views[i].renders : 0;
}

// ---- persistence -------------------------------------------------------------------------------

namespace {

json::Value camera_json(const EditorCamera& c) {
    json::Value o = json::Value::object();
    o.set("view", viewport_view_name(c.view));
    json::Value t = json::Value::array();
    t.push(static_cast<double>(c.target.x));
    t.push(static_cast<double>(c.target.y));
    t.push(static_cast<double>(c.target.z));
    o.set("target", std::move(t));
    o.set("distance", static_cast<double>(c.distance));
    o.set("yaw", static_cast<double>(c.yaw));
    o.set("pitch", static_cast<double>(c.pitch));
    json::Value p2 = json::Value::array();
    p2.push(static_cast<double>(c.cam2d.position.x));
    p2.push(static_cast<double>(c.cam2d.position.y));
    o.set("position_2d", std::move(p2));
    o.set("zoom_2d", static_cast<double>(c.cam2d.zoom));
    return o;
}

float finite_or(const json::Value& v, float fallback, float lo, float hi) {
    const float f = v.as_float(fallback);
    return std::isfinite(f) ? std::clamp(f, lo, hi) : fallback;
}

EditorCamera camera_from_json(const json::Value& o) {
    EditorCamera c;
    const std::string view = o["view"].as_string_or("");
    for (int k = 0; k < static_cast<int>(ViewportView::Count); ++k)
        if (view == viewport_view_name(static_cast<ViewportView>(k))) c.view = static_cast<ViewportView>(k);
    const json::Value& t = o["target"];
    if (t.is_array() && t.size() == 3)
        c.target = {finite_or(t[0], 0, -1e7f, 1e7f), finite_or(t[1], 0.5f, -1e7f, 1e7f), finite_or(t[2], 0, -1e7f, 1e7f)};
    c.distance = finite_or(o["distance"], c.distance, 0.05f, 2000.0f);
    c.yaw = finite_or(o["yaw"], c.yaw, -1e4f, 1e4f);
    c.pitch = finite_or(o["pitch"], c.pitch, -1.55f, 1.55f);
    const json::Value& p2 = o["position_2d"];
    if (p2.is_array() && p2.size() == 2) c.cam2d.position = {finite_or(p2[0], 0, -1e7f, 1e7f), finite_or(p2[1], 0, -1e7f, 1e7f)};
    c.cam2d.zoom = finite_or(o["zoom_2d"], 1.0f, 0.05f, 40.0f);
    return c;
}

} // namespace

void Editor::load_extra_viewports() {
    ExtraViewports& x = extra_viewports();
    for (auto& v : x.views) {
        v.open = false;
        v.camera = EditorCamera{};
        v.ortho_saved_distance = 0.0f;
        v.renders = 0;
    }
    x.quad = false;
    x.dock_pending = false;
    if (!project_) return;
    auto text = fs::read_text(viewports_file(*project_), 64u << 10);
    if (!text) return;
    auto doc = json::parse(*text);
    if (!doc || !doc->is_object() || (*doc)["format"].as_string_or("") != "gamut.viewports") return;
    const json::Value& list = (*doc)["views"];
    if (!list.is_array()) return;
    for (std::size_t k = 0; k < list.size() && k < static_cast<std::size_t>(kExtraViewports); ++k) {
        const json::Value& o = list[k];
        if (!o.is_object()) continue;
        x.views[k].open = o["open"].as_bool(false);
        x.views[k].camera = camera_from_json(o);
    }
    x.quad = (*doc)["quad"].as_bool(false);
}

void Editor::save_extra_viewports() const {
    if (!project_ || !extra_viewports_) return;
    const fs::Path file = viewports_file(*project_);
    std::error_code ec;
    bool any = false;
    for (const auto& v : extra_viewports_->views) any = any || v.open;
    if (!any) { // nothing open: nothing to remember
        std::filesystem::remove(file, ec);
        return;
    }
    json::Value doc = json::Value::object();
    doc.set("format", "gamut.viewports");
    doc.set("version", 1);
    doc.set("quad", extra_viewports_->quad);
    json::Value list = json::Value::array();
    for (const auto& v : extra_viewports_->views) {
        json::Value o = camera_json(v.camera);
        o.set("open", v.open);
        list.push(std::move(o));
    }
    doc.set("views", std::move(list));
    std::filesystem::create_directories(file.parent_path(), ec);
    (void)fs::write_text_atomic(file, json::stringify(doc, true) + "\n");
}

// ---- rendering ---------------------------------------------------------------------------------

Status Editor::render_extra_viewports(rhi::CommandBuffer& cmd) {
    if (!extra_viewports_ || !cache_) return {};
    ExtraViewports& x = *extra_viewports_;
    for (int i = 0; i < kExtraViewports; ++i) {
        ExtraViewports::View& v = x.views[i];
        if (!v.open || v.failed) continue;
        GAMUT_PROFILE_SCOPE("editor.extra_viewport");
        if (!v.scene_view) {
            auto sv = runtime::SceneView::create(gpu_, rhi::Format::RGBA8_UNORM);
            if (!sv) {
                v.failed = true;
                notify(std::format("Viewport {} unavailable: {}", i + 2, sv.error().message), true);
                continue;
            }
            v.scene_view = std::move(sv).value();
            v.settings_revision = render_settings_revision_ + 1; // copy below
        }
        if (!v.target || v.tex_w != v.want_w || v.tex_h != v.want_h) {
            if (v.target) gpu_.device().destroy(v.target);
            v.target = {};
            rhi::TextureDesc d;
            d.name = "editor_extra_viewport";
            d.format = rhi::Format::RGBA8_UNORM;
            d.width = v.want_w;
            d.height = v.want_h;
            d.usage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
            auto t = gpu_.device().create_texture(d);
            if (!t) {
                v.failed = true;
                notify(std::format("Viewport {} unavailable: {}", i + 2, t.error().message), true);
                continue;
            }
            v.target = *t;
            v.tex_w = v.want_w;
            v.tex_h = v.want_h;
        }
        // The view follows the main viewport's quality and view mode (Lit, Wireframe, ...).
        if (v.settings_revision != render_settings_revision_) {
            v.scene_view->renderer().set_settings(view_->renderer().settings());
            v.scene_view->renderer().reset_adaptation();
            v.settings_revision = render_settings_revision_;
        }
        Scene& s = active_scene();
        s.update_transforms();
        Status st;
        with_extra_camera(i, [&] {
            runtime::SceneViewOptions opt;
            const render::Camera3D cam3 = camera_.camera3d();
            const render::Camera2D cam2 = camera_.camera2d(static_cast<float>(v.tex_h));
            opt.camera_3d = &cam3;
            opt.camera_2d = &cam2;
            opt.overlay_3d = [this](render::SceneRenderer& r) { draw_overlays_3d(r); };
            opt.overlay_2d = [this](render::SpriteBatch& b) { draw_overlays_2d(b); };
            opt.draw_ui = false; // the game's HUD belongs to the game camera's view
            HiddenDrawables hidden;
            hide_editor_hidden(hidden);
            auto stats = v.scene_view->render(cmd, s, *cache_, v.target, v.tex_w, v.tex_h, opt);
            if (!stats) st = std::move(stats).error();
        });
        if (!st) {
            v.failed = true;
            notify(std::format("Viewport {} stopped: {}", i + 2, st.error().message), true);
            continue;
        }
        ++v.renders;
    }
    return {};
}

// ---- panels ------------------------------------------------------------------------------------

void Editor::apply_quad_view_dock() {
    if (!extra_viewports_ || !extra_viewports_->dock_pending) return;
    extra_viewports_->dock_pending = false;
    ImGuiWindow* main = ImGui::FindWindowByName("Viewport");
    if (!main || main->DockId == 0) return; // floating main viewport: the extras float too
    ImGuiDockNode* node = ImGui::DockBuilderGetNode(main->DockId);
    if (!node) return;
    // The main viewport keeps the top-left quarter; the extras take the other three.
    ImGuiID left = 0, right = 0, top_left = 0, bottom_left = 0, top_right = 0, bottom_right = 0;
    right = ImGui::DockBuilderSplitNode(node->ID, ImGuiDir_Right, 0.5f, nullptr, &left);
    bottom_left = ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.5f, nullptr, &top_left);
    bottom_right = ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.5f, nullptr, &top_right);
    (void)top_left;
    ImGui::DockBuilderDockWindow(kWindowIds[0], top_right);
    ImGui::DockBuilderDockWindow(kWindowIds[1], bottom_left);
    ImGui::DockBuilderDockWindow(kWindowIds[2], bottom_right);
    ImGuiDockNode* root = node;
    while (root->ParentNode) root = root->ParentNode;
    ImGui::DockBuilderFinish(root->ID);
}

void Editor::draw_extra_viewports() {
    if (!extra_viewports_) return;
    ExtraViewports& x = *extra_viewports_;
    for (int i = 0; i < kExtraViewports; ++i) {
        ExtraViewports::View& v = x.views[i];
        if (!v.open) continue;
        bool open = true;
        ImGui::SetNextWindowSize(ImVec2(480, 300), ImGuiCond_FirstUseEver);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        const bool visible = ImGui::Begin(kWindowIds[i], &open, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        if (visible) {
            // Bar: projection, Match Main, Frame Selected.
            ImGui::SetCursorPos(ImVec2(ui::tokens::kSpace2, ui::tokens::kSpace1));
            ImGui::SetNextItemWidth(120);
            if (ImGui::BeginCombo("##view", viewport_view_name(v.camera.view))) {
                for (int k = 0; k < static_cast<int>(ViewportView::Count); ++k) {
                    const auto vv = static_cast<ViewportView>(k);
                    if (ImGui::Selectable(viewport_view_name(vv), vv == v.camera.view)) set_extra_viewport_view(i, vv);
                }
                ImGui::EndCombo();
            }
            kit::tooltip("Projection of this view: Perspective, or an orthographic side (Alt+G/J/K/L while hovered)");
            ImGui::SameLine();
            if (ImGui::SmallButton("Match Main")) match_extra_viewport_to_main(i);
            kit::tooltip("Look at the main viewport's focus point (perspective views also copy its angle and zoom)");
            ImGui::SameLine();
            if (ImGui::SmallButton("Frame")) frame_selected_in_extra_viewport(i);
            kit::tooltip("Frame the selection in this view (F while hovered)");
            if (v.failed) {
                ImGui::SameLine();
                ImGui::TextColored(ui::tokens::kDanger, "unavailable");
            }
            ImVec2 avail = ImGui::GetContentRegionAvail();
            avail.x = std::max(avail.x, 1.0f);
            avail.y = std::max(avail.y, 1.0f);
            if (!v.size_forced) {
                const float fb = ImGui::GetIO().DisplayFramebufferScale.x;
                v.want_w = std::clamp(static_cast<std::uint32_t>(avail.x * fb), 1u, kMaxSide);
                v.want_h = std::clamp(static_cast<std::uint32_t>(avail.y * fb), 1u, kMaxSide);
            }
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            if (v.target && v.renders > 0) {
                ImGui::Image(ImTextureRef(ui::UiContext::texture_id(v.target)), avail);
                ImGui::SetCursorScreenPos(origin);
            }
            // An item over the image owns left drags, so dragging a gizmo handle (or clicking) in a
            // floating view does not move the window (ADR-1514).
            ImGui::InvisibleButton("##extra_view", avail);
            // Models and prefabs dragged from the Assets panel land under the pointer (ADR-1517).
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GAMUT_ASSET"); p && p->DataSize == sizeof(Uuid)) {
                    Uuid id;
                    std::memcpy(&id, p->Data, sizeof(Uuid));
                    const ImVec2 m = ImGui::GetMousePos();
                    (void)drop_asset_in_viewport(id, i, math::Vec2{m.x - origin.x, m.y - origin.y}, {avail.x, avail.y});
                }
                ImGui::EndDragDropTarget();
            }
            const bool hovered = ImGui::IsItemHovered();
            ImGui::GetWindowDrawList()->AddText(ImVec2(origin.x + 6, origin.y + 4), IM_COL32(230, 230, 230, 200),
                                                viewport_view_name(v.camera.view));
            const ImGuiIO& io = ImGui::GetIO();
            const math::Vec2 size{avail.x, avail.y};
            v.screen_origin = {origin.x, origin.y};
            v.screen_size = size;
            v.drawn = true;
            // The transform gizmo takes clicks on its handles before picking and navigation.
            bool handle_click = false;
            // The tile and terrain brushes own plain left clicks here too while their target is
            // selected (ADR-1521), as in the main viewport.
            const bool two_d = runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD;
            const bool painting = ((tile_tool_ && two_d && !tile_target().is_null()) || (terrain_tool_ && !two_d && !terrain_target().is_null())) &&
                                  !io.KeyAlt;
            with_extra_camera(i, [&] {
                // A joint handle or spline point under the pointer wins over the transform gizmo, as in the main view.
                bool joint_hot = joint_drag_.has_value() || spline_drag_.has_value();
                if (!joint_hot && hovered && !painting && !gizmo_dragging() && play_state_ == PlayState::Editing) {
                    const math::Vec2 mp{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
                    joint_hot = joint_gizmo_hover(mp, size) != joint_gizmo::Part::None || spline_point_hover(mp, size) >= 0;
                }
                gizmo_viewport({origin.x, origin.y}, size, hovered, painting || joint_hot, i);
                // Spline points, the joint gizmo and plugin handles work here too (ADR-1520); the
                // view whose click starts a drag drives it.
                const bool usable = hovered && !painting && gizmo_click_view_ != i && !gizmo_dragging() && extra_gizmo_hot_[i] == gizmo::Handle::None &&
                                    !io.KeyAlt && !ImGui::IsMouseDown(ImGuiMouseButton_Right) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle);
                handle_click = spline_point_viewport({origin.x, origin.y}, size, usable, i);
                handle_click = joint_gizmo_viewport({origin.x, origin.y}, size, usable && !handle_click && !spline_drag_, i) || handle_click;
                handle_click = plugin_handle_viewport({origin.x, origin.y}, size, usable && !handle_click && !spline_drag_ && !joint_drag_, i) ||
                               handle_click;
                if (play_state_ == PlayState::Editing && !handle_click) {
                    tile_viewport_input({origin.x, origin.y}, size, hovered && !handle_click, i);
                    terrain_viewport_input({origin.x, origin.y}, size, hovered && !handle_click, i);
                }
            });
            // A brush click paints instead of selecting, box selecting or moving the camera.
            if (painting && hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) v.gizmo_click = true;
            if (gizmo_click_view_ == i || (handle_click && handle_drag_view_ == i)) v.gizmo_click = true;
            if (play_state_ == PlayState::Editing || play_state_ == PlayState::Paused) {
                if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) ImGui::SetWindowFocus();
                // A click without a drag selects what is under the pointer (Ctrl/Shift adds).
                if (hovered && !v.gizmo_click && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && !io.KeyAlt &&
                    ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 4.0f).x == 0.0f &&
                    ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 4.0f).y == 0.0f) {
                    const math::Vec2 px{io.MousePos.x - origin.x, io.MousePos.y - origin.y};
                    const Entity e = pick_in_extra_viewport(i, px, size);
                    const bool additive = io.KeyCtrl || io.KeyShift;
                    if (!e.is_null()) select(e, additive);
                    else if (!additive) clear_selection();
                }
                if (hovered && !io.WantTextInput && !io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false))
                    frame_selected_in_extra_viewport(i);
                // Box select (ADR-1516): a left drag that did not start on a gizmo handle (no Alt
                // orbit). Ctrl/Shift add to the selection.
                if (hovered && !v.gizmo_click && play_state_ == PlayState::Editing && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                    !io.KeyAlt)
                    v.box_selecting = true;
                if (v.box_selecting && (v.gizmo_click || play_state_ != PlayState::Editing)) v.box_selecting = false;
                const ImVec2 press = io.MouseClickedPos[ImGuiMouseButton_Left];
                const float bdx = io.MousePos.x - press.x, bdy = io.MousePos.y - press.y;
                const bool box_dragged = bdx * bdx + bdy * bdy > 16.0f;
                if (v.box_selecting && box_dragged && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    ImDrawList* bl = ImGui::GetWindowDrawList();
                    const ImVec2 p0(std::min(press.x, io.MousePos.x), std::min(press.y, io.MousePos.y));
                    const ImVec2 p1(std::max(press.x, io.MousePos.x), std::max(press.y, io.MousePos.y));
                    bl->AddRectFilled(p0, p1, IM_COL32(90, 160, 255, 40));
                    bl->AddRect(p0, p1, IM_COL32(90, 160, 255, 200));
                }
                if (v.box_selecting && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    if (box_dragged)
                        (void)box_select_in_extra_viewport(i, {press.x - origin.x, press.y - origin.y},
                                                           {io.MousePos.x - origin.x, io.MousePos.y - origin.y}, size,
                                                           io.KeyCtrl || io.KeyShift);
                    v.box_selecting = false;
                }
            }
            const EditorCamera before = v.camera;
            if (!v.gizmo_click) with_extra_camera(i, [&] { viewport_input(size, hovered); });
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) v.gizmo_click = false;
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Right) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle) &&
                (before.view != v.camera.view))
                save_extra_viewports();
        }
        else v.drawn = false;
        ImGui::End();
        if (!open) set_extra_viewport_open(i, false);
        // Camera moves are saved when the drag ends, not every frame.
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) || ImGui::IsMouseReleased(ImGuiMouseButton_Middle) ||
            ImGui::GetIO().MouseWheel != 0.0f)
            save_extra_viewports();
    }
}

void Editor::draw_extra_viewport_menu() {
    if (ImGui::MenuItem("Quad View", nullptr, quad_view())) set_quad_view(!quad_view());
    kit::tooltip("Split the viewport into four: this view plus Top, Front and Right (ADR-1065)");
    for (int i = 0; i < kExtraViewports; ++i) {
        const std::string label = std::format("Viewport {}", i + 2);
        if (ImGui::MenuItem(label.c_str(), nullptr, extra_viewport_open(i))) set_extra_viewport_open(i, !extra_viewport_open(i));
    }
}

} // namespace gamut::editor
