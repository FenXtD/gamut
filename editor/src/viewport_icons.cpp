// SPDX-License-Identifier: Apache-2.0
// Viewport icons (ADR-1146, ADR-1209): lights, cameras, sound sources, particle emitters,
// reflection probes, and triggers, decals, fog volumes and splines without a mesh have nothing
// to see or click in the 3D edit viewport, so each gets a screen-space icon (as in Unreal, Unity
// and O3DE) that shrinks with distance and selects its entity on click. Icons behind a mesh or
// terrain are drawn faded and left to the mesh in front for clicks (ADR-1502).
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/audio/audio.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <cmath>
#include <unordered_set>

namespace gamut::editor {

using namespace scene;
namespace tk = ui::tokens;

namespace {

constexpr float kIconMax = 26.0f; // pixels up close
constexpr float kIconMin = 14.0f; // pixels far away
constexpr float kFullSizeDistance = 8.0f; // metres at which an icon starts to shrink
constexpr float kMaxDistance = 400.0f;    // farther icons are not drawn

kit::Icon glyph(Editor::ViewportIconKind k) {
    switch (k) {
    case Editor::ViewportIconKind::Light: return kit::Icon::Light;
    case Editor::ViewportIconKind::Camera: return kit::Icon::Camera;
    case Editor::ViewportIconKind::Audio: return kit::Icon::Audio;
    case Editor::ViewportIconKind::Particles: return kit::Icon::Particles;
    case Editor::ViewportIconKind::ReflectionProbe: return kit::Icon::Globe;
    case Editor::ViewportIconKind::Trigger: return kit::Icon::Focus;
    case Editor::ViewportIconKind::Decal: return kit::Icon::Texture;
    case Editor::ViewportIconKind::FogVolume: return kit::Icon::Fog;
    case Editor::ViewportIconKind::Spline: return kit::Icon::Graph;
    case Editor::ViewportIconKind::Script: return kit::Icon::Script;
    case Editor::ViewportIconKind::Plugin: return kit::Icon::Gear;
    }
    return kit::Icon::Entity;
}

// Script-chosen glyphs (ADR-1628), in the order of Editor::viewport_icon_glyphs().
struct NamedGlyph {
    std::string_view name;
    kit::Icon icon;
};
constexpr NamedGlyph kNamedGlyphs[] = {
    {"script", kit::Icon::Script},     {"entity", kit::Icon::Entity},   {"cube", kit::Icon::Cube},
    {"camera", kit::Icon::Camera},     {"light", kit::Icon::Light},     {"audio", kit::Icon::Audio},
    {"particles", kit::Icon::Particles}, {"globe", kit::Icon::Globe},   {"focus", kit::Icon::Focus},
    {"graph", kit::Icon::Graph},       {"physics", kit::Icon::Physics}, {"ui", kit::Icon::Ui},
    {"info", kit::Icon::Info},         {"warning", kit::Icon::Warning}, {"eye", kit::Icon::Eye},
    {"lock", kit::Icon::Lock},         {"network", kit::Icon::Network}, {"rocket", kit::Icon::Rocket},
    {"animation", kit::Icon::Animation}, {"tree", kit::Icon::Tree},     {"terrain", kit::Icon::Terrain},
    {"cloud", kit::Icon::Cloud},       {"rain", kit::Icon::Rain},       {"snow", kit::Icon::Snow},
    {"moon", kit::Icon::Moon},         {"fog", kit::Icon::Fog},         {"gear", kit::Icon::Gear},
};

kit::Icon glyph(const Editor::ViewportIcon& ic) {
    if (!ic.glyph.empty())
        for (const NamedGlyph& g : kNamedGlyphs)
            if (g.name == ic.glyph) return g.icon;
    return glyph(ic.kind);
}

ImVec4 tint(Editor::ViewportIconKind k) {
    switch (k) {
    case Editor::ViewportIconKind::Light: return tk::kWarning; // as in the Hierarchy
    case Editor::ViewportIconKind::Camera: return tk::kInfo;
    case Editor::ViewportIconKind::Trigger: return tk::kSuccess;
    default: return tk::kText;
    }
}

} // namespace

std::span<const std::string_view> Editor::viewport_icon_glyphs() noexcept {
    static const auto names = [] {
        std::array<std::string_view, std::size(kNamedGlyphs)> out{};
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = kNamedGlyphs[i].name;
        return out;
    }();
    return names;
}

std::string Editor::script_icon_directive(std::string_view source) {
    int line = 0;
    std::size_t pos = 0;
    while (pos < source.size() && line++ < 30) {
        std::size_t end = source.find('\n', pos);
        if (end == std::string_view::npos) end = source.size();
        std::string_view l = source.substr(pos, end - pos);
        pos = end + 1;
        while (!l.empty() && (l.front() == ' ' || l.front() == '\t')) l.remove_prefix(1);
        if (!l.starts_with("--!icon")) continue;
        l.remove_prefix(7);
        if (l.empty() || (l.front() != ' ' && l.front() != '\t' && l.front() != ':' && l.front() != '=')) continue;
        std::string name;
        for (const char c : l) {
            if (c == ' ' || c == '\t' || c == ':' || c == '=' || c == '"' || c == '\'') {
                if (!name.empty()) break;
                continue;
            }
            if (c == '\r') break;
            name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        for (const NamedGlyph& g : kNamedGlyphs)
            if (g.name == name) return name;
        return {};
    }
    return {};
}

const std::string& Editor::script_icon(const std::string& script) {
    static const std::string none;
    if (script.empty() || !project_) return none;
    std::error_code ec;
    const std::filesystem::path file = project_->assets_dir() / script;
    const auto stamp = std::filesystem::last_write_time(file, ec);
    ScriptIconCache& c = script_icons_[script];
    if (ec) {
        c = {};
        return c.glyph;
    }
    if (c.stamp != stamp) {
        c.stamp = stamp;
        c.glyph.clear();
        if (auto text = fs::read_text(file)) c.glyph = script_icon_directive(*text);
    }
    return c.glyph;
}

std::vector<Editor::ViewportIcon> Editor::viewport_icons(math::Vec2 size) {
    std::vector<ViewportIcon> out;
    if (!show_icons_ || play_state_ != PlayState::Editing || size.x <= 0 || size.y <= 0) return out;
    Scene& s = active_scene();
    if (runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) return out;
    const render::Camera3D cam = camera_.camera3d();
    const gizmo::View view(cam.projection(size.x / size.y) * cam.view, size);
    auto& w = s.world();
    w.each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
        ViewportIconKind kind{};
        if (w.has<LightComponent>(e)) kind = ViewportIconKind::Light;
        else if (w.has<CameraComponent>(e)) kind = ViewportIconKind::Camera;
        else if (w.has<audio::AudioSourceComponent>(e)) kind = ViewportIconKind::Audio;
        else if (w.has<particles::ParticleEmitterComponent>(e)) kind = ViewportIconKind::Particles;
        else if (w.has<gameplay::ReflectionProbeComponent>(e)) kind = ViewportIconKind::ReflectionProbe;
        else if (w.has<MeshRendererComponent>(e) || w.has<SpriteComponent>(e)) return; // clickable already
        else if (w.has<script::TriggerComponent>(e)) kind = ViewportIconKind::Trigger;
        else if (w.has<gameplay::DecalComponent>(e)) kind = ViewportIconKind::Decal;
        else if (w.has<gameplay::FogVolumeComponent>(e)) kind = ViewportIconKind::FogVolume;
        else if (w.has<gameplay::SplineComponent>(e)) kind = ViewportIconKind::Spline;
        else if (w.has<script::ScriptComponent>(e)) kind = ViewportIconKind::Script;
        else if (const auto* u = w.get<UnknownComponents>(e); u && !u->components.empty()) kind = ViewportIconKind::Plugin;
        else return;
        if (is_editor_hidden(e)) return;
        const math::Vec3 p = wt.matrix.transform_point({});
        const float dist = cam.ortho_height > 0.0f ? kFullSizeDistance : math::length(p - cam.position);
        if (dist > kMaxDistance || dist < cam.z_near) return;
        const auto px = view.project(p);
        if (!px || px->x < -kIconMax || px->y < -kIconMax || px->x > size.x + kIconMax || px->y > size.y + kIconMax) return;
        const Uuid id = s.uuid(e);
        if (id.is_nil()) return;
        const float scale = std::clamp(kFullSizeDistance / std::max(dist, 1e-3f), 0.0f, 1.0f);
        std::string chosen;
        if (kind == ViewportIconKind::Script) chosen = script_icon(w.get<script::ScriptComponent>(e)->script);
        out.push_back({id, kind, *px, kIconMin + (kIconMax - kIconMin) * scale, dist, p, false, std::move(chosen)});
    });
    std::ranges::sort(out, [](const ViewportIcon& a, const ViewportIcon& b) { return a.distance > b.distance; });
    // ADR-1502: re-test a bounded number of icons per call, round robin, and reuse the last
    // answer for the rest; icons seen for the first time are always tested.
    std::size_t budget = kIconOcclusionRaysPerCall;
    const std::size_t n = out.size();
    std::vector<bool> fresh(n, false);
    for (std::size_t i = 0; i < n; ++i)
        if (!icon_occlusion_.contains(out[i].entity)) {
            icon_occlusion_[out[i].entity] = viewport_icon_occluded(out[i], size);
            fresh[i] = true;
            if (budget > 0) --budget;
        }
    for (std::size_t k = 0; k < n && budget > 0; ++k) {
        const std::size_t i = (icon_occlusion_cursor_ + k) % n;
        if (fresh[i]) continue;
        icon_occlusion_[out[i].entity] = viewport_icon_occluded(out[i], size);
        --budget;
    }
    if (n > 0) icon_occlusion_cursor_ = (icon_occlusion_cursor_ + kIconOcclusionRaysPerCall) % n;
    if (icon_occlusion_.size() > 4 * n + 256) { // forget deleted entities now and then
        std::unordered_set<Uuid, UuidHash> live;
        for (const ViewportIcon& ic : out) live.insert(ic.entity);
        std::erase_if(icon_occlusion_, [&](const auto& kv) { return !live.contains(kv.first); });
    }
    for (ViewportIcon& ic : out) ic.occluded = icon_occlusion_[ic.entity];
    return out;
}

bool Editor::viewport_icon_occluded(const ViewportIcon& icon, math::Vec2 size) {
    Scene& s = active_scene();
    const Entity self = s.find(icon.entity);
    if (self.is_null()) return false;
    // The ray through the icon's pixel works for perspective and orthographic views alike.
    const gizmo::View::Ray ray = gizmo_view(size).ray(icon.pixel);
    const float along = math::dot(icon.position - ray.origin, ray.direction);
    if (!(along > 0.0f)) return false;
    std::unordered_set<std::uint64_t> family; // the entity and its parents
    for (Entity p = self; !p.is_null(); p = s.parent(p)) family.insert(p.bits());
    // Skipping `self` also skips its children (raycast_surfaces walks each hit's parents).
    const auto hit = raycast_surfaces(ray.origin, ray.direction, along, [&](Entity e) { return family.contains(e.bits()); });
    if (!hit) return false;
    // A surface the entity sits on or in (a lamp on a table) must not hide it: allow 2 % or 5 cm.
    const float t = math::length(hit->point - ray.origin);
    return t < along - std::max(0.05f, along * 0.02f);
}

Entity Editor::pick_viewport_icon(math::Vec2 pixel, math::Vec2 size) {
    const auto icons = viewport_icons(size);
    // Nearest first: the last icons are drawn on top. Occlusion is tested exactly here (the cached
    // answer may be a few frames old): an icon behind a mesh leaves the click to that mesh.
    for (auto it = icons.rbegin(); it != icons.rend(); ++it) {
        const float h = it->size * 0.5f;
        if (std::abs(pixel.x - it->pixel.x) > h || std::abs(pixel.y - it->pixel.y) > h) continue;
        const Entity e = active_scene().find(it->entity);
        if (e.is_null() || is_editor_unpickable(e)) continue;
        const bool hidden = viewport_icon_occluded(*it, size);
        icon_occlusion_[it->entity] = hidden;
        if (!hidden) return e;
    }
    return kNullEntity;
}

void Editor::draw_viewport_icons(math::Vec2 origin, math::Vec2 size) {
    const auto icons = viewport_icons(size);
    if (icons.empty()) return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(origin.x, origin.y), ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (const ViewportIcon& ic : icons) {
        const bool selected = std::ranges::find(selection_, ic.entity) != selection_.end();
        const ImVec2 c(origin.x + ic.pixel.x, origin.y + ic.pixel.y);
        const float r = ic.size * 0.5f;
        // ADR-1502: behind a wall the icon is a faint ghost, so it no longer reads as clickable.
        const float a = ic.occluded ? 0.3f : 1.0f;
        dl->AddCircleFilled(c, r, ImGui::GetColorU32(ui::with_alpha(tk::kSurfaceBase, 0.72f * a)));
        dl->AddCircle(c, r, ImGui::GetColorU32(ui::with_alpha(selected ? tk::kAccent : tk::kBorderField, (selected ? 1.0f : 0.9f) * a)), 0,
                      selected ? 2.0f : 1.0f);
        const float g = ic.size * 0.62f;
        kit::draw_icon(dl, glyph(ic), ImVec2(c.x - g * 0.5f, c.y - g * 0.5f), g,
                       ImGui::GetColorU32(ui::with_alpha(selected ? tk::kAccent : tint(ic.kind), a)));
    }
    dl->PopClipRect();
}

} // namespace gamut::editor
