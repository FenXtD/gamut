// SPDX-License-Identifier: Apache-2.0
// Embodiment panel (ADR-1444): the Embodied characters of the scene (ADR-1310 to ADR-1324) and,
// during Play, the live balance of the selected one: which strategy holds it up (ankle, hip,
// step) or that it is falling or down, how far its extrapolated centre of mass is from the edge
// of its feet, the strength left in each joint after injury and fatigue, and buttons to push it,
// injure a joint, heal it and put it back to balancing. Settings are edited with undo.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/embody/embody.hpp"
#include "gamut/physics/physics.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

std::string label_of(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

embody::Controller* running_controller(Scene& s, Entity e) {
    embody::Embodiment* em = embody::embodiment_of(s);
    embody::Controller* c = em && s.world().alive(e) ? em->find(e) : nullptr;
    return c && c->ready() ? c : nullptr;
}

Error not_running(const Scene& s, Entity e) {
    return Error{ErrorCode::InvalidArgument,
                 std::format("\"{}\" is not a running embodied body: it needs Embodied and a Ragdoll, during Play", label_of(s, e))};
}

// Plain-language strategy names for the panel.
const char* strategy_text(const std::string& s) {
    if (s == "ankle") return "Standing (ankle balance)";
    if (s == "hip") return "Balancing at the hips";
    if (s == "step") return "Stepping to catch itself";
    if (s == "fall") return "Falling (protecting itself)";
    if (s == "down") return "Down";
    if (s == "getting_up") return "Getting up";
    return "Not active";
}

} // namespace

std::vector<Entity> Editor::embodied_entities() {
    std::vector<Entity> out;
    active_scene().world().each<embody::EmbodiedComponent>([&](Entity e, const embody::EmbodiedComponent&) { out.push_back(e); });
    return out;
}

Editor::EmbodyStatus Editor::embody_status(Entity e) {
    Scene& s = active_scene();
    EmbodyStatus st;
    st.embodied = s.world().alive(e) && s.world().get<embody::EmbodiedComponent>(e) != nullptr;
    const embody::Controller* c = running_controller(s, e);
    if (!c) {
        st.strategy = embody::strategy_name(embody::Strategy::Inactive);
        return st;
    }
    st.running = true;
    const auto& t = c->telemetry();
    const auto& p = c->truth();
    st.strategy = embody::strategy_name(t.strategy);
    st.steps = t.steps;
    st.total_steps = t.total_steps;
    st.falls = t.falls;
    st.get_ups = t.get_ups;
    st.contacts = p.contacts;
    st.margin = p.margin;
    st.tilt = p.tilt;
    st.bones.reserve(c->bone_count());
    for (std::size_t i = 0; i < c->bone_count(); ++i)
        // Strength as the controller will apply it next step (its cached value lags one step).
        st.bones.push_back({c->bone(i), label_of(s, c->bone(i)), c->injury(i), c->capacity(i),
                            std::clamp(c->capacity(i) * (1.0f - c->injury(i)), 0.0f, 1.0f)});
    return st;
}

Status Editor::embody_push(Entity e, math::Vec3 direction, float strength) {
    Scene& s = active_scene();
    embody::Controller* c = running_controller(s, e);
    if (!c) return not_running(s, e);
    physics::PhysicsWorld* w = physics::world_of(s);
    if (!w) return not_running(s, e);
    if (!std::isfinite(strength) || strength <= 0 || !std::isfinite(direction.x) || !std::isfinite(direction.z))
        return Error{ErrorCode::InvalidArgument, "the push needs a direction and a strength above 0 N s"};
    // Body frame to world: x to the body's left, z to its front; the vertical part is dropped.
    const math::Vec3 front = c->front(), left = math::cross(c->up(), front);
    math::Vec3 d = left * direction.x + front * direction.z;
    if (math::length(d) < 1e-4f) return Error{ErrorCode::InvalidArgument, "the push needs a horizontal direction"};
    d = math::normalize(d);
    // The highest trunk bone (the chest on a humanoid, the shoulders on a quadruped).
    const auto& limb_of = c->morphology().limb_of;
    std::size_t target = 0;
    float best = -1e9f;
    for (std::size_t i = 0; i < c->bone_count(); ++i) {
        if (i < limb_of.size() && limb_of[i] >= 0) continue;
        const float h = math::dot(s.world_matrix(c->bone(i)).transform_point({}), c->up());
        if (h > best) {
            best = h;
            target = i;
        }
    }
    c->hit(*w, target, d * std::min(strength, 2000.0f));
    return {};
}

Status Editor::embody_injure(Entity e, std::size_t bone, float amount) {
    Scene& s = active_scene();
    embody::Controller* c = running_controller(s, e);
    if (!c) return not_running(s, e);
    if (bone >= c->bone_count()) return Error{ErrorCode::InvalidArgument, std::format("no bone {} (the body has {})", bone, c->bone_count())};
    if (!std::isfinite(amount)) return Error{ErrorCode::InvalidArgument, "the injury must be a number"};
    c->injure(bone, amount);
    return {};
}

Status Editor::embody_heal(Entity e) {
    Scene& s = active_scene();
    embody::Controller* c = running_controller(s, e);
    if (!c) return not_running(s, e);
    c->heal();
    return {};
}

Status Editor::embody_reset(Entity e) {
    Scene& s = active_scene();
    embody::Controller* c = running_controller(s, e);
    if (!c) return not_running(s, e);
    c->reset_balance();
    c->reset_telemetry();
    return {};
}

void Editor::draw_embodiment_panel() {
    if (!show_embodiment_) return;
    ImGui::SetNextWindowSize(ImVec2(360, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Embodiment), &show_embodiment_)) {
        ImGui::End();
        return;
    }
    ImGui::PushTextWrapPos(0);
    Scene& s = active_scene();
    auto& w = s.world();
    const bool playing = play_state_ != PlayState::Editing;
    const Entity sel = selected();

    // --- Bodies ----------------------------------------------------------------------------
    kit::section_label("Bodies");
    const std::vector<Entity> bodies = embodied_entities();
    if (bodies.empty())
        ImGui::TextColored(tk::kTextMuted, "No embodied characters. Add Embodied to a character with a Ragdoll: in Play it stands, "
                                           "balances against pushes, steps and falls on its own.");
    if (!sel.is_null() && w.alive(sel) && !w.get<embody::EmbodiedComponent>(sel) && w.get<physics::RagdollComponent>(sel)) {
        if (ImGui::Button(std::format("Embody \"{}\"", label_of(s, sel)).c_str())) {
            auto before = capture(s, {s.uuid(sel)});
            w.add<embody::EmbodiedComponent>(sel);
            if (!playing) record_edit("Add Embodied", std::move(before));
        }
        kit::tooltip("Adds Embodied to the selected ragdoll so it balances by itself in Play");
    }
    Entity focus{};
    for (const Entity e : bodies) {
        if (e == sel) focus = e;
        ImGui::PushID(static_cast<int>(e.index));
        const EmbodyStatus st = embody_status(e);
        if (ImGui::Selectable(std::format("{}  {}", label_of(s, e), playing ? strategy_text(st.strategy) : "").c_str(), e == sel)) select(e);
        ImGui::PopID();
    }
    if (focus.is_null() && bodies.size() == 1) focus = bodies.front();
    if (focus.is_null()) {
        if (!bodies.empty()) ImGui::TextColored(tk::kTextMuted, "Select a body to see its balance and settings.");
        ImGui::PopTextWrapPos();
        ImGui::End();
        return;
    }

    // --- Settings (undoable while editing) ---------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Settings");
    if (auto* c = w.get<embody::EmbodiedComponent>(focus)) {
        const auto edit = [&](const char* label, auto&& apply) {
            auto before = capture(s, {s.uuid(focus)});
            apply();
            if (!playing) record_edit(std::format("Embodied: {}", label), std::move(before));
        };
        int species = static_cast<int>(c->species);
        if (ImGui::Combo("Species", &species, "Human\0Quadruped\0"))
            edit("Species", [&] { c->species = static_cast<embody::EmbodiedComponent::Species>(std::clamp(species, 0, 1)); });
        kit::tooltip("Sets the instincts: reflex speed, balance strategies and fall reactions");
        if (bool v = c->can_step; ImGui::Checkbox("Can step", &v)) edit("Can step", [&] { c->can_step = v; });
        kit::tooltip("Takes a step when a push is too strong to absorb at the ankles and hips");
        if (bool v = c->protect_head; ImGui::Checkbox("Protect head", &v)) edit("Protect head", [&] { c->protect_head = v; });
        kit::tooltip("Reaches towards the ground with the arms when falling");
        kit::begin_props();
        const auto drag = [&](const char* label, float* value, float speed, float lo, float hi, const char* fmt, const char* tip) {
            float v = *value;
            const bool changed = ImGui::DragFloat(kit::prop(label), &v, speed, lo, hi, fmt);
            if (ImGui::IsItemActivated()) embody_drag_before_ = capture(s, {s.uuid(focus)});
            if (changed) *value = std::clamp(v, lo, hi);
            if (ImGui::IsItemDeactivatedAfterEdit() && !playing) record_edit(std::format("Embodied: {}", label), std::move(embody_drag_before_));
            kit::tooltip(tip);
        };
        drag("Reflex latency", &c->reflex_latency, 0.005f, 0.0f, 0.5f, "%.3f s", "Delay before the body reacts; 0 = the species default");
        drag("Fatigue", &c->fatigue_scale, 0.05f, 0.0f, 10.0f, "x%.2f", "How fast muscles tire; 0 = never");
        drag("Healing", &c->heal_rate, 0.005f, 0.0f, 1.0f, "%.3f /s", "Injury recovered per second");
        drag("Get up after", &c->get_up_after, 0.05f, 0.0f, 60.0f, c->get_up_after > 0 ? "%.1f s" : "never",
             "Seconds lying down before it stands back up by itself (ADR-1448); 0 = stays down");
        kit::end_props();
        if (bool v = c->enabled; ImGui::Checkbox("Enabled", &v)) edit("Enabled", [&] { c->enabled = v; });
    }
    if (ImGui::SmallButton("Select body")) select(focus);

    // --- Live balance ---------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Balance");
    const EmbodyStatus st = embody_status(focus);
    if (!st.running) {
        ImGui::TextColored(tk::kTextMuted, playing ? "Waiting for the ragdoll: the body needs a powered Ragdoll to balance."
                                                   : "Press Play to watch it balance and try pushes.");
    } else {
        const bool upright = st.strategy == "getting_up" || st.strategy == "ankle" || st.strategy == "hip" || st.strategy == "step";
        ImGui::TextColored(upright ? tk::kSuccess : tk::kWarning, "%s", strategy_text(st.strategy));
        kit::begin_props();
        const auto row = [](const char* k, const std::string& v) {
            ImGui::AlignTextToFramePadding();
            (void)kit::prop(k);
            ImGui::TextUnformatted(v.c_str());
        };
        row("Stability", std::format("{:+.2f} m {}", st.margin, st.margin >= 0 ? "inside its feet" : "outside its feet"));
        row("Lean", std::format("{:.0f} deg", st.tilt * 57.29578f));
        row("Feet on ground", std::format("{}", st.contacts));
        row("Steps", std::format("{} now, {} in total", st.steps, st.total_steps));
        row("Falls", std::format("{} ({} got up)", st.falls, st.get_ups));
        kit::end_props();

        ImGui::Spacing();
        kit::section_label("Try it");
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##push", &embody_push_strength_, 5.0f, 300.0f, "Push %.0f N s");
        kit::tooltip("Impulse on the upper trunk. A 70 kg humanoid absorbs about 90-120 N s from the front");
        const struct {
            const char* label;
            math::Vec3 dir;
        } pushes[] = {{"From behind", {0, 0, 1}}, {"From the front", {0, 0, -1}}, {"From the right", {1, 0, 0}}, {"From the left", {-1, 0, 0}}};
        for (std::size_t i = 0; i < std::size(pushes); ++i) {
            if (i % 2) ImGui::SameLine();
            if (ImGui::Button(pushes[i].label, ImVec2(ImGui::GetContentRegionAvail().x * (i % 2 ? 1.0f : 0.5f) - (i % 2 ? 0.0f : 4.0f), 0)))
                if (auto r = embody_push(focus, pushes[i].dir, embody_push_strength_); !r) notify(r.error().message, true);
        }
        if (ImGui::Button("Heal")) (void)embody_heal(focus);
        kit::tooltip("Removes every injury");
        ImGui::SameLine();
        if (ImGui::Button("Reset balance")) (void)embody_reset(focus);
        kit::tooltip("Back to balancing (after a get-up) and clears the step and fall counts");

        // --- Joints ---------------------------------------------------------------------------
        ImGui::Spacing();
        kit::section_label("Joints");
        if (ImGui::BeginTable("embody_joints", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Bone");
            ImGui::TableSetupColumn("Strength");
            ImGui::TableSetupColumn("##injure", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();
            for (std::size_t i = 0; i < st.bones.size(); ++i) {
                const EmbodyBone& b = st.bones[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(b.name.c_str(), sel == b.bone)) select(b.bone);
                ImGui::TableNextColumn();
                ImGui::ProgressBar(std::clamp(b.strength, 0.0f, 1.0f), ImVec2(-1, 0),
                                   std::format("{:.0f}%{}", 100.0f * b.strength, b.injury > 0.01f ? " (injured)" : b.capacity < 0.95f ? " (tired)" : "").c_str());
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Injure")) (void)embody_injure(focus, i, 0.25f);
                kit::tooltip("Takes a quarter of this joint's strength");
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
