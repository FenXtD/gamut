// SPDX-License-Identifier: Apache-2.0
// The viewport hair brush (ADR-2313): sculpts the guides of the groom file a Groom draws with the
// groom editing brushes (ADR-1108), one undo step per stroke.
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/edit.hpp"
#include "gamut/render/scene_renderer.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <numbers>
#include <vector>

namespace gamut::editor {

using namespace scene;
using math::Vec3;

namespace {

float max_scale(const math::Mat4& m) {
    const float x = length(m.transform_vector({1, 0, 0})), y = length(m.transform_vector({0, 1, 0})), z = length(m.transform_vector({0, 0, 1}));
    const float s = std::max({x, y, z});
    return std::isfinite(s) && s > 1e-6f ? s : 1.0f;
}

} // namespace

Entity Editor::hair_brush_target() {
    if (play_state_ != PlayState::Editing) return kNullEntity;
    const Entity sel = selected();
    if (sel.is_null()) return kNullEntity;
    const Entity e = hair_target(sel);
    if (e.is_null()) return kNullEntity;
    const auto* g = active_scene().world().get<groom::GroomComponent>(e);
    return g && !g->asset.empty() ? e : kNullEntity;
}

std::optional<Vec3> Editor::hair_brush_hit(Entity e, Vec3 ray_origin, Vec3 ray_direction) {
    Scene& s = active_scene();
    const auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    const auto* wt = g ? s.world().get<WorldTransform>(e) : nullptr;
    if (!wt || g->asset.empty() || !db_) return std::nullopt;
    // The file's guide points, re-read when the file changes on disk (brush strokes, undo, hot
    // edits outside Studio).
    const assets::AssetRecord* rec = db_->find_path(g->asset);
    if (!rec) return std::nullopt;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(db_->source_path(*rec), ec);
    if (hair_brush_file_.asset != g->asset || hair_brush_file_.stamp != stamp) {
        hair_brush_file_ = {g->asset, stamp, {}};
        if (auto file = read_hair_file(e))
            for (const groom::Layer& l : file->layers)
                for (const groom::Guide& gd : l.guides) hair_brush_file_.points.insert(hair_brush_file_.points.end(), gd.points.begin(), gd.points.end());
    }
    const math::Mat4 to_local = math::inverse(wt->matrix);
    const Vec3 o = to_local.transform_point(ray_origin);
    Vec3 d = to_local.transform_vector(ray_direction);
    const float dl = length(d);
    if (!(dl > 0)) return std::nullopt;
    d = d * (1.0f / dl);
    const float r = std::max(hair_brush_.radius, 1e-4f) * 0.5f; // the pointer has to be over the hair, not near it
    float best = std::numeric_limits<float>::max();
    for (const Vec3 p : hair_brush_file_.points) {
        const Vec3 v = p - o;
        const float t = dot(v, d);
        if (t <= 0 || t >= best) continue;
        const Vec3 off = v - d * t;
        if (dot(off, off) <= r * r) best = t;
    }
    if (best == std::numeric_limits<float>::max()) return std::nullopt;
    return wt->matrix.transform_point(o + d * best);
}

Status Editor::brush_hair(Entity e, std::span<const Vec3> world_path, bool invert, groom::EditStats* stats) {
    if (world_path.empty()) return make_error(ErrorCode::InvalidArgument, "the stroke has no points");
    if (hair_brush_.op == groom::BrushOp::Density)
        return make_error(ErrorCode::Unsupported, "density paints the grown surface; groom files carry their guides only");
    Scene& s = active_scene();
    const auto* g = s.world().alive(e) ? s.world().get<groom::GroomComponent>(e) : nullptr;
    const auto* wt = g ? s.world().get<WorldTransform>(e) : nullptr;
    if (!g) return make_error(ErrorCode::NotFound, "this object has no hair");
    if (!wt) return make_error(ErrorCode::NotFound, "the hair has no transform");
    const math::Mat4 to_local = math::inverse(wt->matrix);
    std::vector<Vec3> path;
    path.reserve(world_path.size());
    for (const Vec3 p : world_path) path.push_back(to_local.transform_point(p));
    const float scale = max_scale(wt->matrix);
    groom::Brush brush;
    brush.op = hair_brush_.op;
    brush.radius = std::clamp(hair_brush_.radius / scale, 1e-4f, 1.0f);
    brush.strength = std::clamp(hair_brush_.strength, 0.0f, 1.0f);
    if (invert && brush.op == groom::BrushOp::Length) brush.strength = -brush.strength;
    brush.value = std::max(hair_brush_.value, 1e-4f);
    brush.mirror_x = hair_brush_.mirror_x;
    brush.affect_tips = hair_brush_.affect_tips;
    brush.centre = path.front();
    groom::EditCollider collider;
    if (g->surface == groom::GroomSurface::Head) collider.sphere = {{0, 0, 0}, std::clamp(std::isfinite(g->head_radius) ? g->head_radius : 0.11f, 0.02f, 1.0f)};
    groom::EditStats total;
    const std::string label = std::format("Brush hair ({})", groom::brush_name(brush.op));
    Status st = edit_hair_file(e, label, [&](groom::Groom& file) -> Status {
        for (groom::Layer& l : file.layers) {
            const std::vector<Vec3> before = groom::guide_points(l);
            const groom::EditStats one = groom::apply_stroke(l, brush, path, 0.25f, collider);
            if (one.guides == 0) continue;
            total.guides += one.guides;
            total.max_move = std::max(total.max_move, one.max_move);
            // Authored strands are stored at rest: carry them along with their guides.
            if (!l.authored.empty()) {
                const std::vector<Vec3> after = groom::guide_points(l);
                for (std::size_t i = 0; i < l.guides.size(); ++i)
                    l.guides[i].points.assign(before.begin() + static_cast<std::ptrdiff_t>(i * (l.style.segments + 1)),
                                              before.begin() + static_cast<std::ptrdiff_t>((i + 1) * (l.style.segments + 1))),
                        l.guides[i].root = l.guides[i].points[0];
                GAMUT_TRY_STATUS(groom::transfer_authored_strands(l, before, after));
            }
        }
        if (total.guides == 0) return make_error(ErrorCode::InvalidArgument, "the brush touched no guides");
        return {};
    });
    if (st && stats) *stats = total;
    hair_brush_file_.asset.clear(); // re-read the guides for the next hit test
    return st;
}

void Editor::hair_viewport_input(math::Vec2 origin, math::Vec2 size, bool hovered, int view) {
    if (hovered || brush_hover_view_ == view) hair_hover_.reset();
    const Entity e = hair_brush_tool_ ? hair_brush_target() : kNullEntity;
    if (e.is_null() || runtime::scene_view_mode(active_scene()) == runtime::ViewMode::TwoD || size.x <= 0 || size.y <= 0) {
        hair_stroke_.clear();
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const bool owns_stroke = !hair_stroke_.empty() && hair_stroke_view_ == view;
    std::optional<Vec3> hit;
    if (hovered || owns_stroke) {
        const gizmo::View::Ray ray = gizmo_view(size).ray({io.MousePos.x - origin.x, io.MousePos.y - origin.y});
        hit = hair_brush_hit(e, ray.origin, ray.direction);
        if (hovered) hair_hover_eye_ = ray.origin;
        // Once a stroke runs it keeps going over gaps between guides, on the plane through the
        // last point facing the camera.
        if (!hit && owns_stroke) {
            const Vec3 n = ray.direction;
            const float den = dot(n, n);
            if (den > 0) {
                const float t = dot(hair_stroke_.back() - ray.origin, n) / den;
                if (t > 0) hit = ray.origin + n * t;
            }
        }
    }
    if (hovered) {
        hair_hover_ = hit;
        brush_hover_view_ = view;
    }
    if (hovered && hit && hair_stroke_.empty() && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        hair_stroke_ = {*hit};
        hair_stroke_view_ = view;
        hair_stroke_invert_ = io.KeyShift;
    } else if (owns_stroke && hit && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (length(*hit - hair_stroke_.back()) > hair_brush_.radius * 0.1f && hair_stroke_.size() < 4096) hair_stroke_.push_back(*hit);
    }
    if (owns_stroke && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        std::vector<Vec3> path = std::move(hair_stroke_);
        hair_stroke_.clear();
        if (auto st = brush_hair(e, path, hair_stroke_invert_); !st) notify(st.error().message, true);
    }
    if (hovered && !io.WantTextInput && !io.KeyCtrl && hair_stroke_.empty()) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) hair_brush_.radius = std::max(hair_brush_.radius / 1.15f, 0.002f);
        if (ImGui::IsKeyPressed(ImGuiKey_RightBracket)) hair_brush_.radius = std::min(hair_brush_.radius * 1.15f, 0.5f);
    }
}

void Editor::draw_hair_brush_overlay(render::SceneRenderer& r) {
    if (!hair_brush_tool_ || hair_brush_target().is_null()) return;
    const math::Color ring{0.95f, 0.75f, 0.35f, 0.9f}, trail{1.0f, 0.55f, 0.2f, 0.9f};
    for (std::size_t i = 1; i < hair_stroke_.size(); ++i) r.line(hair_stroke_[i - 1], hair_stroke_[i], trail);
    if (!hair_hover_) return;
    // A ring facing the camera around the point under the pointer.
    const Vec3 c = *hair_hover_;
    Vec3 n = c - hair_hover_eye_;
    if (const float l = length(n); l > 1e-6f) n = n * (1.0f / l);
    else n = {0, 0, 1};
    const Vec3 u = normalize(std::abs(n.y) < 0.9f ? cross(n, Vec3{0, 1, 0}) : cross(n, Vec3{1, 0, 0}));
    const Vec3 v = cross(n, u);
    constexpr int kSegments = 40;
    for (int i = 0; i < kSegments; ++i) {
        const float a0 = static_cast<float>(i) / kSegments * 2.0f * std::numbers::pi_v<float>;
        const float a1 = static_cast<float>(i + 1) / kSegments * 2.0f * std::numbers::pi_v<float>;
        r.line(c + (u * std::cos(a0) + v * std::sin(a0)) * hair_brush_.radius, c + (u * std::cos(a1) + v * std::sin(a1)) * hair_brush_.radius, ring);
    }
}

} // namespace gamut::editor
