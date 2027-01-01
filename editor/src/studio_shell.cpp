// SPDX-License-Identifier: Apache-2.0
// Studio 2 shell (ADR-0450, ADR-0451, ADR-2619): workspace tabs in the menu bar, quality and the
// experience level at the right end of the toolbar, the Inspector header card, and the undo helpers the new panels share.
#include "gamut/editor/editor.hpp"
#include "studio_internal.hpp"
#include "widgets.hpp"

#include "gamut/render/scene_renderer.hpp"
#include "gamut/scene/prefab.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <cctype>
#include <algorithm>
#include <array>
#include <format>
#include <string>

namespace gamut::editor {

using namespace scene;

const char* experience_name(Experience e) noexcept {
    switch (e) {
    case Experience::Guided:
        return "Guided";
    case Experience::Creator:
        return "Creator";
    case Experience::Expert:
        return "Expert";
    case Experience::Count:
        break;
    }
    return "";
}

std::span<const WorkspaceTab> workspace_tabs() noexcept {
    static constexpr std::array<WorkspaceTab, 9> kTabs = {{
        {"Build", Layout::Default, "Place objects, set them up and play: the usual starting point"},
        {"World", Layout::LevelDesign, "A large viewport for levels: terrain, placement, streaming worlds"},
        {"Logic", Layout::Scripting, "Visual scripts, behaviour trees and Luau, with the debugger"},
        {"Art", Layout::Art, "Materials, sky, lighting, post-processing and bakes"},
        {"Animate", Layout::Animation, "Animation clips, state machines and the Sequencer timeline"},
        {"Characters", Layout::Characters, "Create humans with sliders, then rig, animate and ragdoll them"},
        {"Audio", Layout::Audio, "Mixer buses, sound sources, reverb zones and acoustics"},
        {"UI", Layout::Interface, "HUDs and menus in the UI Editor"},
        {"Debug", Layout::Debugging, "Profiler, systems, network, AI and script debugging"},
    }};
    return kTabs;
}

void Editor::set_experience(Experience e) {
    if (e == Experience::Count || e == experience_) return;
    experience_ = e;
    save_preferences();
    switch (e) {
    case Experience::Guided:
        notify("Guided: fewer settings at once, with tips. Change it any time under the toolbar.");
        if (!guide_dismissed_) show_getting_started_ = true;
        break;
    case Experience::Creator:
        notify("Creator: the everyday set of tools and settings.");
        break;
    case Experience::Expert:
        notify("Expert: every setting, IDs, categories and denser panels.");
        break;
    case Experience::Count:
        break;
    }
}

void Editor::draw_workspace_bar() {
    // Inside the main menu bar, after the menus (Blender's top bar; ADR-2619): one tab per
    // workspace, the active one on a raised pill with an amber underline, then the command search
    // at the right edge. This replaced a third full-width row under the toolbar.
    namespace tk = ui::tokens;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float bar_y = ImGui::GetWindowPos().y;
    const float bar_h = ImGui::GetWindowHeight();
    const float win_right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    const bool custom = !active_custom_layout_.empty();

    // A hairline between the menus and the workspaces, so the row reads as two groups.
    float x = ImGui::GetCursorScreenPos().x + tk::kSpace3;
    dl->AddLine(ImVec2(x, bar_y + bar_h * 0.25f), ImVec2(x, bar_y + bar_h * 0.75f), ImGui::GetColorU32(tk::kBorder));
    x += tk::kSpace4;

    // Search box width first, so the tabs know where to stop.
    const char* hint = "Search commands";
    const char* keys = "Ctrl+Shift+P";
    const float search_w = std::clamp(ImGui::GetWindowWidth() * 0.16f, 150.0f, 280.0f);
    const float pill_h = bar_h - tk::kSpace2 * 2.0f;
    for (const WorkspaceTab& t : workspace_tabs()) {
        const bool on = !custom && layout_ == t.layout;
        const ImVec2 ts = ImGui::CalcTextSize(t.name);
        const ImVec2 sz(ts.x + tk::kSpace4 * 2.0f, pill_h);
        if (x + sz.x > win_right - search_w - tk::kSpace4) break; // narrow window: Window > Layout still has them all
        const ImVec2 p(x, bar_y + tk::kSpace2);
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(t.name);
        if (ImGui::InvisibleButton("##ws", sz)) apply_layout(t.layout);
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        kit::mark_anchor((std::string("workspace.") + t.name).c_str());
        if (hov || on)
            dl->AddRectFilled(p, ImVec2(p.x + sz.x, p.y + sz.y), ImGui::GetColorU32(on ? tk::kSurfaceRaised : tk::kSurfacePanel), tk::kRadius);
        if (on)
            dl->AddRectFilled(ImVec2(p.x + tk::kSpace4, p.y + sz.y - 2.0f), ImVec2(p.x + sz.x - tk::kSpace4, p.y + sz.y),
                              ImGui::GetColorU32(tk::kAccent), 1.0f);
        dl->AddText(ImVec2(p.x + tk::kSpace4, p.y + (sz.y - ts.y) * 0.5f), ImGui::GetColorU32(on || hov ? tk::kText : tk::kTextMuted), t.name);
        if (hov) ImGui::SetTooltip("%s workspace\n%s", t.name, t.hint);
        x += sz.x + tk::kSpace1;
    }
    if (custom) {
        ImGui::SetCursorScreenPos(ImVec2(x + tk::kSpace3, bar_y + (bar_h - ImGui::GetFrameHeight()) * 0.5f));
        kit::pill(active_custom_layout_, ui::Tone::Info);
        kit::tooltip("Your saved layout (Window > Layout)");
    }

    // Right edge: the command search, so every action is one search away.
    const ImVec2 p(win_right - search_w, bar_y + tk::kSpace2);
    ImGui::SetCursorScreenPos(p);
    if (ImGui::InvisibleButton("##cmdsearch", ImVec2(search_w, pill_h))) open_command_palette();
    const bool hov = ImGui::IsItemHovered();
    dl->AddRectFilled(p, ImVec2(p.x + search_w, p.y + pill_h), ImGui::GetColorU32(hov ? tk::kSurfaceHover : tk::kSurfaceRaised), tk::kRadius);
    const float ih = ImGui::GetTextLineHeight();
    const float ty = p.y + (pill_h - ih) * 0.5f;
    kit::draw_icon(dl, kit::Icon::Search, ImVec2(p.x + tk::kSpace3, ty + 1), ih - 2, ImGui::GetColorU32(tk::kTextMuted));
    dl->AddText(ImVec2(p.x + tk::kSpace3 + ih + tk::kSpace2, ty), ImGui::GetColorU32(tk::kTextMuted), hint);
    const float kw = ImGui::CalcTextSize(keys).x;
    if (ImGui::CalcTextSize(hint).x + kw + ih + tk::kSpace6 * 2 < search_w)
        dl->AddText(ImVec2(p.x + search_w - kw - tk::kSpace3, ty), ImGui::GetColorU32(tk::kTextDisabled), keys);
    kit::mark_anchor("toolbar.search");
    kit::tooltip("Find and run any editor command by name");
}

void Editor::draw_session_controls(float right) {
    // Right end of the toolbar: graphics quality and the experience level (ADR-2619).
    namespace tk = ui::tokens;
    static constexpr const char* kExperience[] = {"Guided", "Creator", "Expert"};
    const float exp_w = std::max(186.0f, ImGui::CalcTextSize("GuidedCreatorExpert").x + tk::kSpace4 * 5);
    const std::string preview = quality_label();
    const float label_w = ImGui::CalcTextSize("Quality").x + tk::kSpace2;
    const float q_w = kit::ghost_combo_width(preview.c_str());
    const float x0 = right - exp_w - q_w - label_w - tk::kSpace5;
    ImGui::SameLine();
    if (ImGui::GetCursorPosX() + tk::kSpace4 >= x0) return; // too narrow: Preferences and Project Settings have both
    ImGui::SetCursorPosX(x0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(tk::kTextHint, "Quality");
    ImGui::SameLine(0, tk::kSpace2);
    static constexpr render::QualityTier kTiers[] = {render::QualityTier::Low, render::QualityTier::Medium, render::QualityTier::High,
                                                      render::QualityTier::Ultra};
    if (kit::ghost_combo("##quality", preview.c_str())) {
        if (ImGui::Selectable("Auto", quality_auto_) && !quality_auto_)
            if (auto st = set_quality_auto(); !st.ok()) notify(st.error().message, true);
        kit::tooltip("Pick the quality from the computer's graphics card and memory, here and in exported games");
        for (render::QualityTier t : kTiers) {
            const std::string name(render::quality_tier_label(t));
            if (ImGui::Selectable(name.c_str(), !quality_auto_ && t == quality_) && (quality_auto_ || t != quality_))
                if (auto st = set_quality(t); !st.ok()) notify(st.error().message, true);
        }
        ImGui::EndCombo();
    }
    kit::tooltip("Graphics quality of the viewport and of exported games (Project Settings > Rendering)");
    ImGui::SameLine(0, tk::kSpace5);
    int exp = static_cast<int>(experience_);
    if (kit::segmented("##experience", &exp, kExperience, 3, exp_w)) set_experience(static_cast<Experience>(exp));
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Guided: fewer settings, with tips.  Creator: the everyday set.  Expert: everything, denser.");
}

bool Editor::draw_inspector_header(Entity e) {
    namespace tk = ui::tokens;
    Scene& s = active_scene();
    ecs::World& w = s.world();
    bool changed = false;
    ImVec4 tint;
    const kit::Icon ic = studio_entity_icon(s, e, tint);
    const float big = std::round(ImGui::GetFrameHeight() * 1.6f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float avail = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + big, p.y + big), ImGui::GetColorU32(ui::with_alpha(tint, 0.14f)), tk::kRadiusLarge);
    kit::draw_icon(dl, ic, ImVec2(p.x + big * 0.2f, p.y + big * 0.2f), big * 0.6f, ImGui::GetColorU32(tint));
    ImGui::SetCursorScreenPos(ImVec2(p.x + big + tk::kSpace3, p.y));
    ImGui::BeginGroup();
    if (Name* n = w.get<Name>(e)) {
        ImGui::SetNextItemWidth(std::max(60.0f, avail - big - tk::kSpace3));
        ImGui::PushFont(kit::bold_font(), 0.0f);
        changed |= ImGui::InputText("##entity_name", &n->value);
        kit::mark_anchor("inspector.name"); // demo pointer target (ADR-0490)
        ImGui::PopFont();
        kit::tooltip("Name of this object (scripts can find it by name)");
    }
    // Facts about the object as chips: prefab, children, component count, ID (Expert).
    // Count what the Inspector can show: every saved component (hand-drawn cards included), not
    // only the reflected ones, which made a Transform + Mesh Renderer + Goal object read "1 components".
    std::size_t comps = 0;
    for (const ecs::ComponentId id : w.components_of(e))
        if (scene::SerializerRegistry::instance().by_id(id)) ++comps;
    if (!scene::instance_root(s, e).is_null()) {
        kit::pill("Prefab", ui::Tone::Info);
        ImGui::SameLine();
    }
    if (const std::size_t kids = s.children(e).size(); kids > 0) {
        kit::pill(kids == 1 ? std::string("1 child") : std::format("{} children", kids), ui::Tone::Muted);
        ImGui::SameLine();
    }
    kit::pill(comps == 1 ? std::string("1 component") : std::format("{} components", comps), ui::Tone::Muted);
    if (experience_ == Experience::Expert) {
        ImGui::SameLine();
        const std::string id = s.uuid(e).to_string();
        ImGui::TextDisabled("%s", id.c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Unique ID - click to copy");
        if (ImGui::IsItemClicked()) ImGui::SetClipboardText(id.c_str());
    }
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(ImVec2(p.x, std::max(ImGui::GetCursorScreenPos().y, p.y + big + tk::kSpace2)));
    ImGui::Dummy(ImVec2(0, tk::kSpace1));
    (void)kit::search_input("##inspector_filter", "Filter settings (e.g. mass, color, shadow)", inspector_filter_);
    if (experience_ == Experience::Guided && inspector_filter_.empty())
        ImGui::TextDisabled("Tip: right-click a setting to reset or revert it; hover a name to learn what it does.");
    return changed;
}

void Editor::panel_edit_begin(PanelEdit& edit, Entity e) {
    Scene& s = active_scene();
    const Uuid id = s.uuid(e);
    if (edit.dirty && edit.entity != id) {
        record_edit("Edit", std::move(edit.before));
        edit.dirty = false;
    }
    if (!edit.dirty) {
        edit.before = capture(s, {id});
        edit.entity = id;
    }
}

void Editor::panel_edit_end(PanelEdit& edit, bool changed, const char* label) {
    if (changed) edit.dirty = true;
    if (edit.dirty && !ImGui::IsAnyItemActive()) {
        record_edit(label, std::move(edit.before));
        edit.before.clear();
        edit.dirty = false;
    }
}

bool Editor::edit_schema_fields(Entity e, const ComponentSchema& schema, bool (*keep)(std::string_view)) {
    void* comp = active_scene().world().get_raw(e, schema.id);
    if (!comp) return false;
    bool changed = false;
    ImGui::PushID(schema.name.c_str());
    for (const FieldInfo& f : schema.fields) {
        if (keep && !keep(f.name)) continue;
        changed |= edit_reflected_field(f, comp, db_.get(), &active_scene());
    }
    ImGui::PopID();
    return changed;
}

} // namespace gamut::editor
