// SPDX-License-Identifier: Apache-2.0
// Particle effect preview in edit mode (ADR-0484). The selected effect (or every effect)
// simulates in the viewport without pressing Play, with play/pause, restart, playback speed and
// a replay loop for one-shot effects, like Unity's Particle Effect scene overlay and Godot's
// emitting preview. The simulation state lives in the particles module's runtime component,
// which is never serialized, so previews never reach saved scenes, autosaves or Play.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/particles/effects.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <format>

namespace gamut::editor {

using namespace scene;

namespace {

constexpr float kMaxPreviewStep = 0.1f;   // a stalled frame never jumps the effect ahead
constexpr float kReplayPause = 0.75f;     // seconds a finished one-shot effect stays empty before replaying
constexpr float kMaxSeek = 60.0f;       // longest scrub range in seconds
constexpr float kSeekStep = 1.0f / 30.0f; // simulation step while seeking
constexpr std::array<float, 6> kSpeeds{0.1f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f};

std::vector<Entity> subtree(const Scene& s, Entity root) {
    std::vector<Entity> out{root};
    for (std::size_t i = 0; i < out.size(); ++i)
        for (const Entity c : s.children(out[i])) out.push_back(c);
    return out;
}

bool effect_part(Scene& s, Entity e) {
    auto& w = s.world();
    return w.has<particles::ParticleEmitterComponent>(e) || w.has<particles::ParticleForceFieldComponent>(e) ||
           w.has<LightComponent>(e);
}

} // namespace

void Editor::set_effect_preview(EffectPreview mode) {
    if (mode == effect_preview_mode_) return;
    effect_preview_mode_ = mode;
    stop_effect_preview(); // the next update starts the new set from its first frame
}

void Editor::set_effect_preview_speed(float speed) noexcept { effect_preview_speed_ = std::clamp(speed, 0.01f, 10.0f); }

Entity Editor::effect_preview_root() {
    if (!scene_) return kNullEntity;
    Scene& s = edit_scene();
    const Entity sel = selected();
    if (sel.is_null() || !s.world().alive(sel)) return kNullEntity;
    const auto has_emitter = [&](Entity r) {
        for (const Entity e : subtree(s, r))
            if (s.world().has<particles::ParticleEmitterComponent>(e)) return true;
        return false;
    };
    if (!has_emitter(sel)) return kNullEntity;
    Entity root = sel;
    for (Entity p = s.parent(root); !p.is_null(); p = s.parent(root)) {
        const auto sub = subtree(s, p);
        if (!std::all_of(sub.begin() + 1, sub.end(), [&](Entity e) { return effect_part(s, e); })) break;
        root = p;
    }
    return root;
}

std::uint32_t Editor::effect_preview_particles() const noexcept {
    // Counted from the emitters' live state rather than the last update's stats, so a seek or
    // restart that cleared the simulation reads 0 immediately.
    if (!effect_preview_system_ || !scene_) return 0;
    Scene& s = const_cast<Editor*>(this)->edit_scene();
    std::uint32_t n = 0;
    for (const Entity e : effect_preview_emitters_) n += particles::status(s, e).alive;
    return n;
}

void Editor::stop_effect_preview() {
    if (effect_preview_system_ && scene_) particles::clear_simulation(*scene_);
    effect_preview_system_.reset();
    effect_preview_emitters_.clear();
    effect_preview_uuid_ = {};
    effect_preview_time_ = 0;
    effect_preview_idle_ = 0;
}

void Editor::restart_effect_preview() {
    if (!effect_preview_system_ || !scene_) return;
    for (const Entity e : effect_preview_emitters_) (void)particles::reset(*scene_, e);
    effect_preview_time_ = 0;
    effect_preview_idle_ = 0;
}

void Editor::seek_effect_preview(float seconds) {
    if (!effect_preview_system_ || !scene_) return;
    Scene& s = edit_scene();
    const float target = std::clamp(seconds, 0.0f, kMaxSeek);
    if (target < effect_preview_time_) {
        // A fresh EmitterState is seeded from the emitter's seed/UUID, so replaying from zero is
        // deterministic; particles::reset keeps the advanced random stream and would not be.
        particles::clear_simulation(s);
        effect_preview_time_ = 0;
    }
    while (effect_preview_time_ + 1e-4f < target) {
        const float step = std::min(kSeekStep, target - effect_preview_time_);
        effect_preview_system_->update(s, step);
        effect_preview_time_ += step;
    }
    effect_preview_idle_ = 0;
    effect_preview_paused_ = true;
}

float Editor::effect_preview_span() {
    if (!scene_) return 1.0f;
    Scene& s = edit_scene();
    float span = 0;
    for (const Entity e : effect_preview_emitters_) {
        const auto* c = s.world().get<particles::ParticleEmitterComponent>(e);
        if (!c) continue;
        const float cycle = c->duration > 0 ? c->duration : 2.0f;
        span = std::max(span, c->start_delay + cycle + std::max(c->lifetime_min, c->lifetime_max));
    }
    return std::clamp(span, 1.0f, kMaxSeek);
}

std::uint32_t Editor::emit_effect_preview() {
    if (!effect_preview_system_ || !scene_) return 0;
    std::uint32_t queued = 0;
    for (const Entity e : effect_preview_emitters_) {
        const auto* c = scene_->world().get<particles::ParticleEmitterComponent>(e);
        if (!c) continue;
        // A burst-sized puff: the emitter's own burst, else half a second of its rate.
        const auto n = std::clamp<std::uint32_t>(c->burst > 0 ? c->burst : static_cast<std::uint32_t>(c->rate * 0.5f), 4u, c->max_particles);
        if (particles::emit(*scene_, e, n)) queued += n;
    }
    effect_preview_idle_ = 0;
    return queued;
}

bool Editor::effect_preview_has_idle_emitters() {
    if (!scene_) return false;
    return std::any_of(effect_preview_emitters_.begin(), effect_preview_emitters_.end(), [&](Entity e) {
        const auto* c = scene_->world().get<particles::ParticleEmitterComponent>(e);
        return c && !c->emitting;
    });
}

void Editor::update_effect_preview(float dt) {
    if (!scene_ || play_scene_ || play_state_ != PlayState::Editing || effect_preview_mode_ == EffectPreview::Off) {
        if (effect_preview_system_) stop_effect_preview();
        return;
    }
    Scene& s = edit_scene();
    std::vector<Entity> emitters;
    Uuid key;
    if (effect_preview_mode_ == EffectPreview::All) {
        s.world().each<particles::ParticleEmitterComponent>([&](Entity e, particles::ParticleEmitterComponent&) { emitters.push_back(e); });
    } else {
        const Entity root = effect_preview_root();
        if (!root.is_null()) {
            key = s.uuid(root);
            for (const Entity e : subtree(s, root))
                if (s.world().has<particles::ParticleEmitterComponent>(e)) emitters.push_back(e);
        }
    }
    if (emitters.empty()) {
        if (effect_preview_system_) stop_effect_preview();
        return;
    }
    if (!effect_preview_system_) {
        effect_preview_system_ = std::make_unique<particles::ParticleSystem>(particles::ParticleSettings{
            .jobs = &workers(), .update_graphs = db_ ? particles::particle_graph_directory_loader(db_->assets_dir()) : particles::ParticleGraphLoader{}});
        effect_preview_system_->set_viewers({}); // no viewers: full rate, no LOD culling of the previewed effect
    }
    if (key != effect_preview_uuid_) { // another effect was selected: it starts from its first frame
        particles::clear_simulation(s);
        effect_preview_uuid_ = key;
        effect_preview_time_ = 0;
        effect_preview_idle_ = 0;
    }
    effect_preview_emitters_ = std::move(emitters);
    if (effect_preview_mode_ == EffectPreview::All) {
        effect_preview_system_->set_filter({});
    } else {
        effect_preview_system_->set_filter([list = effect_preview_emitters_](Entity e) {
            return std::find(list.begin(), list.end(), e) != list.end();
        });
    }
    if (effect_preview_paused_) return;
    const float step = std::min(std::max(dt, 0.0f), kMaxPreviewStep) * effect_preview_speed_;
    effect_preview_system_->update(s, step);
    effect_preview_time_ += step;
    // One-shot effects (explosions, impacts) replay after a short pause, so their look can be
    // judged without pressing Restart; looping emitters never finish.
    const bool finished = std::all_of(effect_preview_emitters_.begin(), effect_preview_emitters_.end(), [&](Entity e) {
        const particles::EmitterStatus st = particles::status(s, e);
        return st.valid && st.finished;
    });
    effect_preview_idle_ = finished ? effect_preview_idle_ + step : 0;
    if (effect_preview_idle_ >= kReplayPause) restart_effect_preview();
}

void Editor::draw_effect_preview_overlay(math::Vec2 origin, math::Vec2 size) {
    namespace tk = ui::tokens;
    if (play_state_ != PlayState::Editing || play_scene_ || !scene_) return;
    const Entity root = effect_preview_root();
    const bool all = effect_preview_mode_ == EffectPreview::All;
    if (root.is_null() && !(all && effect_preview_system_)) return;
    const auto* name = root.is_null() ? nullptr : edit_scene().world().get<Name>(root);
    std::string title = all ? std::string("All effects") : (name ? name->value : std::string());
    if (title.empty()) title = "Effect";
    const float pad = tk::kSpace3;
    const float w = std::min(size.x - pad * 2.0f, 24.0f * ImGui::GetFontSize());
    const float h = ImGui::GetFrameHeightWithSpacing() * 3.0f + ImGui::GetTextLineHeightWithSpacing() + pad * 2.0f;
    if (w < 8.0f * ImGui::GetFontSize() || size.y < h + pad * 2.0f) return; // viewport too small for the overlay
    ImGui::SetCursorScreenPos(ImVec2(origin.x + size.x - w - pad, origin.y + size.y - h - pad));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ui::with_alpha(tk::kSurfaceBase, 0.9f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, tk::kRadius);
    if (ImGui::BeginChild("##effect_preview", ImVec2(w, h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        kit::icon(kit::Icon::Particles, tk::kAccent);
        ImGui::SameLine();
        ImGui::TextUnformatted(title.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s", effect_preview_mode_ == EffectPreview::Off ? "preview off"
                                                                              : std::format("{:.1f} s  ·  {} particles", effect_preview_time_,
                                                                                            effect_preview_particles())
                                                                                    .c_str());
        if (effect_preview_mode_ == EffectPreview::Off) {
            if (kit::icon_text_button("Preview effect", kit::Icon::Play, true)) set_effect_preview(EffectPreview::Selected);
        } else {
            if (kit::icon_button("##fx_pause", effect_preview_paused_ ? kit::Icon::Play : kit::Icon::Pause,
                                 effect_preview_paused_ ? "Resume the preview" : "Pause the preview"))
                effect_preview_paused_ = !effect_preview_paused_;
            ImGui::SameLine();
            if (kit::icon_text_button("Restart", kit::Icon::Step)) restart_effect_preview();
            ImGui::SameLine();
            // Emitters with Emitting off are started by gameplay (hit bursts, muzzle flashes):
            // Emit fires one burst into the preview without changing the component.
            if (effect_preview_has_idle_emitters()) {
                if (kit::icon_text_button("Emit", kit::Icon::Particles)) (void)emit_effect_preview();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Emitting is off on some emitters (a script or event starts them).\nEmit fires one burst into the preview.");
                ImGui::SameLine();
            }
            if (kit::icon_button("##fx_stop", kit::Icon::Stop, "Stop previewing effects (View > Effect Preview turns it back on)"))
                set_effect_preview(EffectPreview::Off);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(5.0f * ImGui::GetFontSize());
            const std::string speed = std::format("{:g}x", effect_preview_speed_);
            if (ImGui::BeginCombo("##fx_speed", speed.c_str())) {
                for (const float sp : kSpeeds)
                    if (ImGui::Selectable(std::format("{:g}x", sp).c_str(), std::abs(sp - effect_preview_speed_) < 1e-4f)) set_effect_preview_speed(sp);
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Playback speed of the preview");
            // Scrub bar: drag to any moment of the effect (pauses the preview).
            const float span = std::max(effect_preview_span(), effect_preview_time_);
            float t = effect_preview_time_;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderFloat("##fx_time", &t, 0.0f, span, "%.2f s")) seek_effect_preview(t);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drag to scrub the effect; scrubbing pauses the preview");
            bool show_all = all;
            if (ImGui::Checkbox("Preview every effect in the scene", &show_all))
                set_effect_preview(show_all ? EffectPreview::All : EffectPreview::Selected);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

} // namespace gamut::editor
