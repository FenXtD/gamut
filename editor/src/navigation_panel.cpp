// SPDX-License-Identifier: Apache-2.0
// Navigation panel (ADR-0570): where AI characters can walk, in one place. The navmesh's state
// (built from static colliders by navigation::NavigationSystem, ADR-0417), the NavMeshSurface
// agent size with presets, a rebuild button, a path tester drawn in the viewport, every NavAgent
// (with live state during Play), NavLinks and NavArea volumes placed from the path tester's ends
// (ADR-1624) and plain-language problems.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

constexpr std::array<NavAgentPreset, 4> kPresets{{
    {"Human", 0.4f, 1.8f, 0.4f, 45.0f},
    {"Small creature", 0.25f, 0.8f, 0.25f, 50.0f},
    {"Large creature", 1.0f, 3.0f, 0.6f, 35.0f},
    {"Vehicle", 1.5f, 2.0f, 0.3f, 25.0f},
}};

std::string label_of(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

math::Vec3 world_pos(const Scene& s, Entity e) {
    if (const auto* wt = s.world().get<WorldTransform>(e)) return wt->matrix.transform_point({0, 0, 0});
    if (const auto* t = s.world().get<Transform>(e)) return t->position;
    return {};
}

constexpr std::array<NavLinkPreset, 5> kLinkPresets{{
    {"Walk", "", 0.0f, true, 0},
    {"Jump", "jump", 1.0f, true, 0},
    {"Drop", "drop", 0.0f, false, 0},
    {"Ladder", "ladder", 0.0f, true, 1},
    {"Door", "door", 0.0f, true, 1},
}};

constexpr std::array<NavAreaPreset, 4> kAreaPresets{{
    {"Mud", 3.0f, true},
    {"Water", 5.0f, true},
    {"Road verge", 1.5f, true},
    {"Blocked", 1.0f, false},
}};

template <typename T>
const T& preset_named(std::span<const T> presets, std::string_view name) {
    for (const T& p : presets)
        if (name == p.name) return p;
    return presets.front();
}

bool finite3(math::Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

} // namespace

std::span<const NavAgentPreset> nav_agent_presets() noexcept { return kPresets; }
std::span<const NavLinkPreset> nav_link_presets() noexcept { return kLinkPresets; }
std::span<const NavAreaPreset> nav_area_presets() noexcept { return kAreaPresets; }

Entity Editor::add_nav_link(math::Vec3 from, math::Vec3 to, std::string_view preset) {
    if (!finite3(from) || !finite3(to)) return {};
    const NavLinkPreset& p = preset_named<NavLinkPreset>(kLinkPresets, preset);
    if (navigation::NavigationSystem* nav = navigation_tools(); nav && nav->valid()) {
        if (auto a = nav->nearest(from, {0.5f, 2.0f, 0.5f})) from = *a;
        if (auto b = nav->nearest(to, {0.5f, 2.0f, 0.5f})) to = *b;
    }
    Scene& s = active_scene();
    const Entity e = s.create(std::string("Nav Link (") + p.name + ")");
    s.world().get<Transform>(e)->position = from;
    auto& l = s.world().add<navigation::NavLinkComponent>(e);
    l.start = {0, 0, 0};
    l.end = to - from;
    l.tag = p.tag;
    l.arc_height = p.arc_height;
    l.bidirectional = p.bidirectional;
    l.capacity = p.capacity;
    s.update_transforms();
    if (play_state_ == PlayState::Editing) {
        auto after = capture(s, {s.uuid(e)});
        undo_.push({std::string("Add Nav Link: ") + p.name, absent(after), std::move(after)});
        update_title();
    }
    return e;
}

Entity Editor::add_nav_area(math::Vec3 centre, math::Vec3 size, std::string_view preset) {
    if (!finite3(centre) || !finite3(size)) return {};
    const NavAreaPreset& p = preset_named<NavAreaPreset>(kAreaPresets, preset);
    Scene& s = active_scene();
    const Entity e = s.create(std::string("Nav Area (") + p.name + ")");
    s.world().get<Transform>(e)->position = centre;
    auto& a = s.world().add<navigation::NavAreaComponent>(e);
    a.size = {std::clamp(std::abs(size.x), 0.1f, 10000.0f), std::clamp(std::abs(size.y), 0.1f, 10000.0f),
              std::clamp(std::abs(size.z), 0.1f, 10000.0f)};
    a.cost = p.cost;
    a.walkable = p.walkable;
    s.update_transforms();
    if (play_state_ == PlayState::Editing) {
        auto after = capture(s, {s.uuid(e)});
        undo_.push({std::string("Add Nav Area: ") + p.name, absent(after), std::move(after)});
        update_title();
    }
    return e;
}

std::vector<Editor::NavLinkReport> Editor::nav_links() {
    std::vector<NavLinkReport> out;
    Scene& s = active_scene();
    navigation::NavigationSystem* nav = navigation_tools();
    const bool have_mesh = nav && nav->valid() && !nav->stats().building;
    s.world().each<navigation::NavLinkComponent>([&](Entity e, const navigation::NavLinkComponent& l) {
        NavLinkReport r;
        r.entity = e;
        r.name = label_of(s, e);
        r.tag = l.tag;
        const auto* wt = s.world().get<WorldTransform>(e);
        r.start = wt ? wt->matrix.transform_point(l.start) : l.start;
        r.end = wt ? wt->matrix.transform_point(l.end) : l.end;
        r.length = math::length(r.end - r.start);
        r.bidirectional = l.bidirectional;
        r.enabled = l.enabled;
        if (have_mesh) {
            // Detour connects an end within the link's radius across and about a step up or down.
            const float rad = std::max(l.radius, 0.05f);
            const auto reaches = [&](math::Vec3 p) {
                const auto q = nav->nearest(p, {rad, 1.0f, rad});
                if (!q) return false;
                const float dx = q->x - p.x, dz = q->z - p.z;
                return std::sqrt(dx * dx + dz * dz) <= rad + 1e-3f && std::abs(q->y - p.y) <= 1.0f;
            };
            r.start_on_navmesh = reaches(r.start);
            r.end_on_navmesh = reaches(r.end);
        }
        out.push_back(std::move(r));
    });
    return out;
}

navigation::NavigationSystem* Editor::navigation_tools() {
    if (play_state_ != PlayState::Editing && play_navigation_) {
        if (!play_navigation_->valid() && !play_navigation_->building()) (void)play_navigation_->ensure_built(active_scene());
        return play_navigation_.get();
    }
    if (!edit_navigation_) edit_navigation_ = std::make_unique<navigation::NavigationSystem>();
    if (auto st = edit_navigation_->ensure_built(edit_scene()); !st) {
        notify(st.error().message, true);
        return nullptr;
    }
    return edit_navigation_.get();
}

Entity Editor::nav_surface() {
    Entity found{};
    active_scene().world().each<navigation::NavMeshSurfaceComponent>([&](Entity e, const navigation::NavMeshSurfaceComponent&) {
        if (found.is_null()) found = e;
    });
    return found;
}

Entity Editor::ensure_nav_surface() {
    if (const Entity e = nav_surface(); !e.is_null()) return e;
    Scene& s = active_scene();
    const Entity e = s.create("Navigation");
    s.world().add<navigation::NavMeshSurfaceComponent>(e);
    s.update_transforms();
    if (play_state_ == PlayState::Editing) {
        auto after = capture(s, {s.uuid(e)});
        undo_.push({"Make Ground Walkable", absent(after), std::move(after)});
        update_title();
    }
    return e;
}

bool Editor::set_nav_surface(const navigation::NavMeshSurfaceComponent& surface, std::string label) {
    Scene& s = active_scene();
    const Entity e = nav_surface();
    if (e.is_null()) return false;
    auto* c = s.world().get<navigation::NavMeshSurfaceComponent>(e);
    navigation::NavMeshSurfaceComponent v = surface;
    // Keep values the navmesh builder can use (a zero cell would never finish).
    v.agent_radius = std::clamp(std::isfinite(v.agent_radius) ? v.agent_radius : 0.4f, 0.0f, 10.0f);
    v.agent_height = std::clamp(std::isfinite(v.agent_height) ? v.agent_height : 1.8f, 0.1f, 20.0f);
    v.max_climb = std::clamp(std::isfinite(v.max_climb) ? v.max_climb : 0.4f, 0.0f, 10.0f);
    v.max_slope = std::clamp(std::isfinite(v.max_slope) ? v.max_slope : 45.0f, 0.0f, 89.0f);
    v.cell_size = std::clamp(std::isfinite(v.cell_size) ? v.cell_size : 0.15f, 0.02f, 2.0f);
    v.cell_height = std::clamp(std::isfinite(v.cell_height) ? v.cell_height : 0.1f, 0.01f, 2.0f);
    if (*c == v) return true;
    auto before = capture(s, {s.uuid(e)});
    *c = v;
    if (play_state_ == PlayState::Editing) record_edit(std::move(label), std::move(before));
    return true;
}

Status Editor::rebuild_navmesh() {
    if (play_state_ != PlayState::Editing && play_navigation_) return play_navigation_->build(active_scene());
    if (!edit_navigation_) edit_navigation_ = std::make_unique<navigation::NavigationSystem>();
    return edit_navigation_->build(edit_scene());
}

const Editor::NavPathTest& Editor::test_nav_path(math::Vec3 from, math::Vec3 to) {
    nav_path_ = {};
    nav_path_.from = from;
    nav_path_.to = to;
    navigation::NavigationSystem* nav = navigation_tools();
    if (!nav || !nav->valid()) return nav_path_;
    bool partial = false;
    nav_path_.found = nav->find_path(from, to, nav_path_.points, &partial);
    nav_path_.partial = partial;
    for (std::size_t i = 1; i < nav_path_.points.size(); ++i)
        nav_path_.length += math::length(nav_path_.points[i] - nav_path_.points[i - 1]);
    return nav_path_;
}

std::vector<std::string> Editor::nav_problems() {
    std::vector<std::string> out;
    Scene& s = active_scene();
    auto& w = s.world();
    std::size_t agents = 0;
    const Entity surf = nav_surface();
    const auto* sc = surf.is_null() ? nullptr : w.get<navigation::NavMeshSurfaceComponent>(surf);
    w.each<navigation::NavAgentComponent>([&](Entity e, const navigation::NavAgentComponent& a) {
        ++agents;
        if (sc && a.radius > sc->agent_radius + 0.05f)
            out.push_back(std::format("\"{}\" is wider ({:.2f} m) than the navmesh clearance ({:.2f} m): it can scrape walls. Raise "
                                      "Agent radius or pick a bigger preset.",
                                      label_of(s, e), a.radius, sc->agent_radius));
        if (sc && a.height > sc->agent_height + 0.05f)
            out.push_back(std::format("\"{}\" is taller ({:.1f} m) than the navmesh headroom ({:.1f} m): it may walk under low ceilings.",
                                      label_of(s, e), a.height, sc->agent_height));
    });
    navigation::NavigationSystem* nav = navigation_tools();
    if (!nav) {
        out.emplace_back("The navmesh failed to build; the Console has the reason.");
        return out;
    }
    const auto& st = nav->stats();
    if (st.building) return out;
    if (st.source_triangles == 0)
        out.emplace_back("Nothing to walk on: the navmesh is built from static colliders. Give the ground a Collider (without a "
                         "moving Rigidbody), or add Terrain.");
    else if (st.polygons == 0)
        out.emplace_back("The ground is too steep, too narrow or too low for the agent size, so no walkable area was found. Try a "
                         "smaller preset or a higher Max slope.");
    for (const NavLinkReport& l : nav_links()) {
        if (!l.enabled) continue;
        if (!l.start_on_navmesh || !l.end_on_navmesh)
            out.push_back(std::format("\"{}\": its {} is not on the navmesh, so agents never use it. Move the end onto walkable "
                                      "ground or raise the link's radius.",
                                      l.name, !l.start_on_navmesh && !l.end_on_navmesh ? "start and end are" : !l.start_on_navmesh ? "start" : "end"));
    }
    if (agents > 0 && surf.is_null())
        out.emplace_back("Agents use default walking settings: press Make Ground Walkable to tune the agent size.");
    return out;
}

void Editor::draw_navigation_panel() {
    if (!show_navigation_) return;
    ImGui::SetNextWindowSize(ImVec2(400, 620), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Navigation), &show_navigation_)) {
        ImGui::End();
        return;
    }
    Scene& s = active_scene();
    auto& w = s.world();
    const bool playing = play_state_ != PlayState::Editing;
    navigation::NavigationSystem* nav = navigation_tools();
    ImGui::PushTextWrapPos(0);

    // --- Navmesh state ---------------------------------------------------------------------
    kit::section_label("Navmesh");
    if (nav) {
        const auto& st = nav->stats();
        if (st.building)
            ImGui::TextColored(tk::kInfo, "Building in the background...");
        else if (st.valid && st.polygons > 0)
            ImGui::TextColored(tk::kSuccess, "Ready: %u walkable polygons", st.polygons);
        else
            ImGui::TextColored(tk::kWarning, "No walkable area yet");
        kit::begin_props();
        const auto row = [](const char* k, const std::string& v) {
            ImGui::AlignTextToFramePadding();
            (void)kit::prop(k);
            ImGui::TextUnformatted(v.c_str());
        };
        row("Built from", std::format("{} collider triangles", st.source_triangles));
        row("Tiles", std::format("{} ({} rebuilt last time)", st.tiles, st.tiles_rebuilt));
        row("Links", std::format("{}", st.links));
        row("Last build", std::format("{:.1f} ms", st.build_ms));
        if (playing) row("Agents", std::format("{} ({} moving)", st.agents, st.moving));
        kit::end_props();
    }
    ImGui::Checkbox("Show in viewport", &show_navmesh_);
    kit::tooltip("Draws the walkable polygons (and agent paths while playing) over the scene");
    ImGui::SameLine();
    if (kit::icon_text_button("Rebuild", kit::Icon::Rocket, false)) {
        if (auto st = rebuild_navmesh(); !st) notify(st.error().message, true);
    }
    kit::tooltip("Builds the navmesh again now (it also rebuilds by itself when static colliders change)");

    // --- Agent size --------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Walkable ground");
    const Entity surf = nav_surface();
    auto* sc = surf.is_null() ? nullptr : w.get<navigation::NavMeshSurfaceComponent>(surf);
    if (!sc) {
        ImGui::TextColored(tk::kTextMuted, "Default settings (a human-sized agent). Add a surface to tune who walks here.");
        if (kit::icon_text_button("Make Ground Walkable", kit::Icon::Plus, true, true, ImVec2(-1, 0))) (void)ensure_nav_surface();
        kit::tooltip("Adds a \"Navigation\" object with a NavMeshSurface in one undo step");
    } else {
        ImGui::TextUnformatted("Agent size");
        for (std::size_t i = 0; i < kPresets.size(); ++i) {
            const auto& p = kPresets[i];
            const bool on = sc->agent_radius == p.radius && sc->agent_height == p.height && sc->max_climb == p.climb && sc->max_slope == p.slope;
            if (i % 2) ImGui::SameLine();
            if (on) ImGui::PushStyleColor(ImGuiCol_Button, tk::kAccentSoft);
            const bool clicked = ImGui::Button(p.name, ImVec2(ImGui::GetContentRegionAvail().x * (i % 2 ? 1.0f : 0.5f) - (i % 2 ? 0.0f : 4.0f), 0));
            if (on) ImGui::PopStyleColor();
            kit::tooltip(std::format("{:.2f} m wide, {:.1f} m tall, climbs {:.2f} m, slopes up to {:.0f} deg", p.radius, p.height, p.climb, p.slope).c_str());
            if (clicked) {
                navigation::NavMeshSurfaceComponent v = *sc;
                v.agent_radius = p.radius;
                v.agent_height = p.height;
                v.max_climb = p.climb;
                v.max_slope = p.slope;
                (void)set_nav_surface(v, std::format("Navmesh Agent: {}", p.name));
                sc = w.get<navigation::NavMeshSurfaceComponent>(surf);
            }
        }
        kit::begin_props();
        const auto drag = [&](const char* label, float* value, float speed, float lo, float hi, const char* fmt, const char* tip) {
            float v = *value;
            const bool changed = ImGui::DragFloat(kit::prop(label), &v, speed, lo, hi, fmt);
            if (ImGui::IsItemActivated()) nav_drag_before_ = capture(s, {s.uuid(surf)});
            if (changed) *value = std::clamp(v, lo, hi);
            if (ImGui::IsItemDeactivatedAfterEdit() && !playing) record_edit(std::format("Navmesh: {}", label), std::move(nav_drag_before_));
            kit::tooltip(tip);
        };
        drag("Agent radius", &sc->agent_radius, 0.01f, 0.0f, 10.0f, "%.2f m", "Clearance kept from walls and obstacles");
        drag("Agent height", &sc->agent_height, 0.02f, 0.1f, 20.0f, "%.2f m", "Lowest ceiling an agent fits under");
        drag("Max climb", &sc->max_climb, 0.01f, 0.0f, 10.0f, "%.2f m", "Highest step or ledge walked up or down");
        drag("Max slope", &sc->max_slope, 0.5f, 0.0f, 89.0f, "%.0f deg", "Steepest walkable ground");
        drag("Detail", &sc->cell_size, 0.005f, 0.02f, 2.0f, "%.3f m", "Voxel size: smaller follows the ground more closely but builds slower");
        kit::end_props();
        if (bool autob = sc->auto_rebuild; ImGui::Checkbox("Rebuild automatically", &autob)) {
            auto before = capture(s, {s.uuid(surf)});
            sc->auto_rebuild = autob;
            if (!playing) record_edit("Navmesh: Rebuild automatically", std::move(before));
        }
        if (ImGui::SmallButton("Select surface")) select(surf);
    }

    // --- Path tester ---------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Test a path");
    const Entity sel = selected();
    ImGui::DragFloat3("From", &nav_from_.x, 0.1f);
    if (!sel.is_null() && w.alive(sel)) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Selected##from")) nav_from_ = world_pos(s, sel);
        kit::tooltip("Start at the selected object");
    }
    ImGui::DragFloat3("To", &nav_to_.x, 0.1f);
    if (!sel.is_null() && w.alive(sel)) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Selected##to")) nav_to_ = world_pos(s, sel);
        kit::tooltip("End at the selected object");
    }
    if (kit::icon_text_button("Find Path", kit::Icon::Play, true, true)) (void)test_nav_path(nav_from_, nav_to_);
    ImGui::SameLine();
    if (ImGui::Button("Random") && nav && nav->valid()) {
        static std::uint32_t seed = 1;
        if (auto a = nav->random_point(seed++)) nav_from_ = *a;
        if (auto b = nav->random_point(seed++)) nav_to_ = *b;
        (void)test_nav_path(nav_from_, nav_to_);
    }
    kit::tooltip("Picks two random walkable points and finds a path between them");
    if (!nav_path_.points.empty() || nav_path_.from != nav_path_.to) {
        ImGui::SameLine();
        if (ImGui::Button("Clear")) clear_nav_path_test();
    }
    if (nav_path_.found)
        ImGui::TextColored(nav_path_.partial ? tk::kWarning : tk::kSuccess, "%s: %.1f m, %zu corners (drawn in the viewport)",
                           nav_path_.partial ? "Partial path (the end is unreachable)" : "Path found", nav_path_.length,
                           nav_path_.points.size());
    else if (nav_path_.from != nav_path_.to)
        ImGui::TextColored(tk::kWarning, "No path: one end is off the navmesh.");

    // --- Links and areas (ADR-1624) -----------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Links and areas");
    ImGui::TextColored(tk::kTextMuted, "Links let agents jump gaps, drop off ledges or climb ladders between the path tester's From and "
                                       "To. Areas make ground cost more to cross, or cut it out.");
    {
        nav_link_preset_ = std::clamp(nav_link_preset_, 0, static_cast<int>(kLinkPresets.size()) - 1);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
        if (ImGui::BeginCombo("##link_kind", kLinkPresets[static_cast<std::size_t>(nav_link_preset_)].name)) {
            for (int i = 0; i < static_cast<int>(kLinkPresets.size()); ++i)
                if (ImGui::Selectable(kLinkPresets[static_cast<std::size_t>(i)].name, i == nav_link_preset_)) nav_link_preset_ = i;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        const bool can_link = math::length(nav_to_ - nav_from_) > 0.05f;
        ImGui::BeginDisabled(!can_link);
        if (kit::icon_text_button("Add Link From -> To", kit::Icon::Plus, true)) {
            const Entity e = add_nav_link(nav_from_, nav_to_, kLinkPresets[static_cast<std::size_t>(nav_link_preset_)].name);
            if (!e.is_null()) select(e);
        }
        ImGui::EndDisabled();
        kit::tooltip(can_link ? "Adds a Nav Link object from the path tester's From to its To (ends snap onto the navmesh), one undo step"
                              : "Set the path tester's From and To first (Selected or Random)");

        nav_area_preset_ = std::clamp(nav_area_preset_, 0, static_cast<int>(kAreaPresets.size()) - 1);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
        if (ImGui::BeginCombo("##area_kind", kAreaPresets[static_cast<std::size_t>(nav_area_preset_)].name)) {
            for (int i = 0; i < static_cast<int>(kAreaPresets.size()); ++i)
                if (ImGui::Selectable(kAreaPresets[static_cast<std::size_t>(i)].name, i == nav_area_preset_)) nav_area_preset_ = i;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (kit::icon_text_button("Add Area at From", kit::Icon::Plus, false)) {
            const Entity e = add_nav_area(nav_from_, {4, 2, 4}, kAreaPresets[static_cast<std::size_t>(nav_area_preset_)].name);
            if (!e.is_null()) select(e);
        }
        kit::tooltip("Adds a 4 x 2 x 4 m Nav Area box centred on the path tester's From, one undo step");

        const auto links = nav_links();
        std::vector<Entity> areas;
        w.each<navigation::NavAreaComponent>([&](Entity e, const navigation::NavAreaComponent&) { areas.push_back(e); });
        if (!links.empty() && ImGui::BeginTable("nav_links", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Link");
            ImGui::TableSetupColumn("Length");
            ImGui::TableSetupColumn("Ends");
            ImGui::TableHeadersRow();
            for (const auto& l : links) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(l.entity.index));
                if (ImGui::Selectable(l.name.c_str(), sel == l.entity)) select(l.entity);
                ImGui::PopID();
                ImGui::TableNextColumn();
                ImGui::Text("%.1f m%s", l.length, l.bidirectional ? "" : ", one way");
                ImGui::TableNextColumn();
                if (!l.enabled) ImGui::TextColored(tk::kTextMuted, "off");
                else if (l.start_on_navmesh && l.end_on_navmesh) ImGui::TextColored(tk::kSuccess, "on navmesh");
                else ImGui::TextColored(tk::kWarning, "%s off", !l.start_on_navmesh && !l.end_on_navmesh ? "both" : !l.start_on_navmesh ? "start" : "end");
            }
            ImGui::EndTable();
        }
        if (!areas.empty() && ImGui::BeginTable("nav_areas", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Area");
            ImGui::TableSetupColumn("Effect");
            ImGui::TableHeadersRow();
            for (const Entity e : areas) {
                const auto* a = w.get<navigation::NavAreaComponent>(e);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(e.index));
                if (ImGui::Selectable(label_of(s, e).c_str(), sel == e)) select(e);
                ImGui::PopID();
                ImGui::TableNextColumn();
                if (!a->enabled) ImGui::TextColored(tk::kTextMuted, "off");
                else if (!a->walkable) ImGui::TextUnformatted("blocked");
                else ImGui::Text("costs %.1fx", a->cost);
            }
            ImGui::EndTable();
        }
    }

    // --- Agents --------------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Agents");
    std::vector<Entity> agents;
    w.each<navigation::NavAgentComponent>([&](Entity e, const navigation::NavAgentComponent&) { agents.push_back(e); });
    if (agents.empty()) ImGui::TextColored(tk::kTextMuted, "No agents. Add a NavAgent to a character to let it walk the navmesh.");
    if (!sel.is_null() && w.alive(sel) && !w.get<navigation::NavAgentComponent>(sel)) {
        if (ImGui::Button(std::format("Make \"{}\" an Agent", label_of(s, sel)).c_str())) {
            auto before = capture(s, {s.uuid(sel)});
            w.add<navigation::NavAgentComponent>(sel);
            if (!playing) record_edit("Add NavAgent", std::move(before));
        }
    }
    if (!agents.empty() && ImGui::BeginTable("nav_agents", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Agent");
        ImGui::TableSetupColumn("Size");
        ImGui::TableSetupColumn(playing ? "Now" : "Speed");
        ImGui::TableHeadersRow();
        for (const Entity e : agents) {
            const auto* a = w.get<navigation::NavAgentComponent>(e);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(e.index));
            if (ImGui::Selectable(label_of(s, e).c_str(), sel == e)) select(e);
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::Text("%.2f x %.1f m", a->radius, a->height);
            ImGui::TableNextColumn();
            if (playing && nav) {
                const auto as = nav->agent_state(e);
                if (!as.active)
                    ImGui::TextColored(tk::kWarning, "off navmesh");
                else if (as.on_link)
                    ImGui::TextUnformatted("crossing a link");
                else if (as.has_destination && !as.reached)
                    ImGui::Text("%s %.1f m", as.partial ? "partial," : "walking,", as.remaining_distance);
                else
                    ImGui::TextUnformatted(as.reached ? "arrived" : "idle");
            } else {
                ImGui::Text("%.1f m/s", a->speed);
            }
        }
        ImGui::EndTable();
    }

    // --- Problems ------------------------------------------------------------------------------
    const auto problems = nav_problems();
    if (!problems.empty()) {
        ImGui::Spacing();
        kit::section_label("Problems");
        for (const auto& p : problems) ImGui::TextColored(tk::kWarning, "%s", p.c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
