// SPDX-License-Identifier: Apache-2.0
// Gameplay panel (ADR-0573): the gameplay framework without typing definition strings. The
// scene's Game Rules (score goal, lives, time limit, title and messages); the selection's tags as
// chips; its attributes (AttributeSet, ADR-0258) as an editable table with ready-made sets and,
// during Play, live values, active effects and buttons to try damage, healing and effects; its
// inventory while playing; and every tag used in the scene.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/script/behaviours.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <format>
#include <map>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

constexpr std::array<AttributePreset, 4> kAttributePresets{{
    {"Health", "health = 100 [0..max_health]; max_health = 100"},
    {"Health and armour", "health = 100 [0..max_health]; max_health = 100; armor = 0 [0..100]"},
    {"RPG stats", "health = 100 [0..max_health]; max_health = 100; mana = 50 [0..max_mana]; max_mana = 50; stamina = 100 [0..100]; "
                  "strength = 10; speed = 1"},
    {"Score and coins", "score = 0 [0..]; coins = 0 [0..]"},
}};

std::string label_of(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

std::string number(float v) { return std::format("{:g}", v); }

} // namespace

std::span<const AttributePreset> attribute_presets() noexcept { return kAttributePresets; }

std::string format_attributes(std::span<const gameplay::Attribute> attributes) {
    std::string out;
    for (const gameplay::Attribute& a : attributes) {
        if (!out.empty()) out += "; ";
        out += gameplay::format_attribute(a);
    }
    return out;
}

Entity Editor::game_rules() {
    Entity found{};
    active_scene().world().each<script::GameRulesComponent>([&](Entity e, const script::GameRulesComponent&) {
        if (found.is_null()) found = e;
    });
    return found;
}

Entity Editor::ensure_game_rules() {
    if (const Entity e = game_rules(); !e.is_null()) return e;
    Scene& s = active_scene();
    const Entity e = s.create("Game Rules");
    s.world().add<script::GameRulesComponent>(e);
    if (play_state_ == PlayState::Editing) record_edit("Add Game Rules", {EntityState{s.uuid(e), std::nullopt}});
    return e;
}

bool Editor::set_tags(Entity e, const std::vector<std::string>& tags) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return false;
    std::vector<std::string> keep;
    for (const std::string& t : tags)
        if (gameplay::valid_tag(t) && std::find(keep.begin(), keep.end(), t) == keep.end()) keep.push_back(t);
    std::string joined;
    for (const std::string& t : keep) joined += (joined.empty() ? "" : " ") + t;
    const auto* cur = w.get<gameplay::TagsComponent>(e);
    if (cur && cur->tags == joined) return true;
    if (!cur && joined.empty()) return true;
    auto before = capture(s, {s.uuid(e)});
    if (auto* c = w.get<gameplay::TagsComponent>(e)) c->tags = joined;
    else w.add<gameplay::TagsComponent>(e).tags = joined;
    if (play_state_ == PlayState::Editing) record_edit("Edit Tags", std::move(before));
    return true;
}

Status Editor::set_attributes(Entity e, std::string definition) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return Error{ErrorCode::InvalidArgument, "no object"};
    if (auto parsed = gameplay::parse_attributes(definition); !parsed) return parsed.error();
    const auto* cur = w.get<gameplay::AttributeSetComponent>(e);
    if (cur && cur->definition == definition) return {};
    auto before = capture(s, {s.uuid(e)});
    if (auto* c = w.get<gameplay::AttributeSetComponent>(e)) c->definition = std::move(definition);
    else w.add<gameplay::AttributeSetComponent>(e).definition = std::move(definition);
    if (play_state_ == PlayState::Editing) record_edit("Edit Attributes", std::move(before));
    return {};
}

bool Editor::set_starting_timers(Entity e, std::optional<std::vector<gameplay::Timer>> timers) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return false;
    if (timers) {
        std::erase_if(*timers, [](const gameplay::Timer& t) { return t.name.empty(); });
        for (gameplay::Timer& t : *timers) {
            t.remaining = std::max(0.0f, t.remaining);
            t.interval = t.repeat ? std::max(0.0f, t.interval > 0 ? t.interval : t.remaining) : 0.0f;
        }
        if (timers->empty()) timers.reset();
    }
    const auto same = [](const gameplay::Timer& a, const gameplay::Timer& b) {
        return a.name == b.name && a.remaining == b.remaining && a.interval == b.interval && a.repeat == b.repeat && a.paused == b.paused;
    };
    const auto* cur = w.get<gameplay::TimersComponent>(e);
    if (!cur && !timers) return true;
    if (cur && timers && std::equal(cur->timers.begin(), cur->timers.end(), timers->begin(), timers->end(), same)) return true;
    auto before = capture(s, {s.uuid(e)});
    if (!timers) w.remove<gameplay::TimersComponent>(e);
    else if (auto* c = w.get<gameplay::TimersComponent>(e)) c->timers = std::move(*timers);
    else w.add<gameplay::TimersComponent>(e).timers = std::move(*timers);
    if (play_state_ == PlayState::Editing) record_edit("Edit Timers", std::move(before));
    return true;
}

bool Editor::set_starting_inventory(Entity e, std::optional<gameplay::InventoryComponent> inventory) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return false;
    if (inventory) {
        inventory->capacity = std::clamp<std::uint32_t>(inventory->capacity, 1, 1000);
        inventory->max_stack = std::clamp<std::uint32_t>(inventory->max_stack, 1, 1000000);
        std::erase_if(inventory->slots, [](const gameplay::ItemStack& st) { return st.item.empty() || st.count == 0; });
        if (inventory->slots.size() > inventory->capacity) inventory->slots.resize(inventory->capacity);
    }
    const auto* cur = w.get<gameplay::InventoryComponent>(e);
    if (!cur && !inventory) return true;
    if (cur && inventory && cur->capacity == inventory->capacity && cur->max_stack == inventory->max_stack &&
        std::equal(cur->slots.begin(), cur->slots.end(), inventory->slots.begin(), inventory->slots.end(),
                   [](const gameplay::ItemStack& a, const gameplay::ItemStack& b) { return a.item == b.item && a.count == b.count; }))
        return true;
    auto before = capture(s, {s.uuid(e)});
    if (!inventory) w.remove<gameplay::InventoryComponent>(e);
    else if (auto* c = w.get<gameplay::InventoryComponent>(e)) *c = std::move(*inventory);
    else w.add<gameplay::InventoryComponent>(e) = std::move(*inventory);
    if (play_state_ == PlayState::Editing) record_edit("Edit Inventory", std::move(before));
    return true;
}

bool Editor::set_simulation_lod(Entity e, std::optional<float> bias, bool always_full) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return false;
    const auto* cur = w.get<gameplay::SimulationLodComponent>(e);
    if (!cur && !bias) return true;
    if (cur && bias && cur->bias == *bias && cur->always_full == always_full) return true;
    auto before = capture(s, {s.uuid(e)});
    if (!bias) w.remove<gameplay::SimulationLodComponent>(e);
    else {
        auto* c = w.get<gameplay::SimulationLodComponent>(e);
        if (!c) c = &w.add<gameplay::SimulationLodComponent>(e);
        c->bias = *bias;
        c->always_full = always_full;
    }
    if (play_state_ == PlayState::Editing) record_edit("Edit Simulation LOD", std::move(before));
    return true;
}

bool Editor::set_scene_simulation_lod(std::optional<gameplay::SimulationLodSettingsComponent> settings) {
    Scene& s = active_scene();
    auto& w = s.world();
    const Entity cur = gameplay::simulation_lod_settings_entity(s);
    if (!settings) {
        if (cur.is_null()) return true;
        auto before = capture(s, {s.uuid(cur)});
        w.remove<gameplay::SimulationLodSettingsComponent>(cur);
        if (play_state_ == PlayState::Editing) record_edit("Remove Simulation LOD Settings", std::move(before));
        return true;
    }
    // Store what the runtime will use, so the panel shows the effective values.
    const gameplay::SimulationLodSettingsComponent next =
        gameplay::simulation_lod_settings_component(gameplay::simulation_lod_settings_from(*settings));
    if (cur.is_null()) {
        const Entity e = s.create("Simulation LOD");
        w.add<gameplay::SimulationLodSettingsComponent>(e) = next;
        if (play_state_ == PlayState::Editing) record_edit("Add Simulation LOD Settings", {EntityState{s.uuid(e), std::nullopt}});
        return true;
    }
    auto* c = w.get<gameplay::SimulationLodSettingsComponent>(cur);
    const auto same = [](const gameplay::SimulationLodSettingsComponent& a, const gameplay::SimulationLodSettingsComponent& b) {
        return a.enabled == b.enabled && a.near_distance == b.near_distance && a.mid_distance == b.mid_distance &&
               a.far_distance == b.far_distance && a.near_interval == b.near_interval && a.mid_interval == b.mid_interval &&
               a.far_interval == b.far_interval && a.distant_interval == b.distant_interval && a.hysteresis == b.hysteresis &&
               a.camera_fallback == b.camera_fallback;
    };
    if (same(*c, next)) return true;
    auto before = capture(s, {s.uuid(cur)});
    *c = next;
    if (play_state_ == PlayState::Editing) record_edit("Edit Simulation LOD Settings", std::move(before));
    return true;
}

std::vector<std::pair<std::string, std::uint32_t>> Editor::scene_tags() {
    std::map<std::string, std::uint32_t> counts;
    active_scene().world().each<gameplay::TagsComponent>([&](Entity, const gameplay::TagsComponent& t) {
        for (const std::string& tag : gameplay::split_tags(t.tags)) ++counts[tag];
    });
    return {counts.begin(), counts.end()};
}

// Timers, starting inventory and Simulation LOD of the selected object while editing (ADR-1598).
// Text and drag fields edit the component in place and record one undo step when the edit ends;
// adding, removing and checkboxes go through the set_* functions.
void Editor::draw_gameplay_start_state(Entity sel) {
    Scene& s = active_scene();
    auto& w = s.world();
    const auto edit = [&](const char* label) {
        if (ImGui::IsItemActivated()) gameplay_drag_before_ = capture(s, {s.uuid(sel)});
        if (ImGui::IsItemDeactivatedAfterEdit()) record_edit(label, std::move(gameplay_drag_before_));
    };

    kit::section_label("Timers");
    std::optional<std::vector<gameplay::Timer>> timers_set; // a discrete change to commit
    if (auto* tc = w.get<gameplay::TimersComponent>(sel); tc && !tc->timers.empty()) {
        if (ImGui::BeginTable("##timers", 5, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Seconds");
            ImGui::TableSetupColumn("Repeat", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Paused", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();
            for (std::size_t i = 0; i < tc->timers.size(); ++i) {
                gameplay::Timer& t = tc->timers[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::InputText("##n", &t.name);
                edit("Edit Timers");
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::DragFloat("##s", &t.remaining, 0.05f, 0.0f, 86400.0f, "%.2f s") && t.repeat) t.interval = t.remaining;
                edit("Edit Timers");
                ImGui::TableNextColumn();
                bool repeat = t.repeat, paused = t.paused;
                if (ImGui::Checkbox("##r", &repeat)) {
                    timers_set = tc->timers;
                    (*timers_set)[i].repeat = repeat;
                }
                kit::tooltip("Restart with the same period each time it fires");
                ImGui::TableNextColumn();
                if (ImGui::Checkbox("##p", &paused)) {
                    timers_set = tc->timers;
                    (*timers_set)[i].paused = paused;
                }
                kit::tooltip("Starts paused (a script resumes it with pause_timer(name, false))");
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("x")) {
                    timers_set = tc->timers;
                    timers_set->erase(timers_set->begin() + static_cast<std::ptrdiff_t>(i));
                }
                kit::tooltip("Remove this timer");
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    } else ImGui::TextColored(tk::kTextMuted, "No timers. A timer fires on_event(name) when it runs out.");
    if (ImGui::SmallButton("Add timer")) {
        std::vector<gameplay::Timer> timers;
        if (const auto* tc = w.get<gameplay::TimersComponent>(sel)) timers = tc->timers;
        std::string name = "timer";
        for (int n = 2; std::any_of(timers.begin(), timers.end(), [&](const gameplay::Timer& t) { return t.name == name; }); ++n)
            name = std::format("timer{}", n);
        timers.push_back(gameplay::Timer{name, 1.0f, 0.0f, false, false});
        timers_set = std::move(timers);
    }
    if (timers_set) (void)set_starting_timers(sel, timers_set->empty() ? std::nullopt : std::move(timers_set));

    kit::section_label("Starting inventory");
    if (auto* inv = w.get<gameplay::InventoryComponent>(sel); !inv) {
        ImGui::TextColored(tk::kTextMuted, "No inventory. Scripts add one with add_item; give it one here to start with items.");
        if (ImGui::SmallButton("Add inventory")) (void)set_starting_inventory(sel, gameplay::InventoryComponent{});
    } else {
        int capacity = static_cast<int>(inv->capacity), max_stack = static_cast<int>(inv->max_stack);
        kit::begin_props();
        if (ImGui::DragInt(kit::prop("Slots"), &capacity, 0.2f, 1, 1000)) inv->capacity = static_cast<std::uint32_t>(std::max(1, capacity));
        edit("Edit Inventory");
        if (ImGui::DragInt(kit::prop("Stack size"), &max_stack, 0.5f, 1, 1000000)) inv->max_stack = static_cast<std::uint32_t>(std::max(1, max_stack));
        edit("Edit Inventory");
        kit::tooltip("Default largest stack of one item in a slot");
        kit::end_props();
        std::optional<gameplay::InventoryComponent> inv_set;
        for (std::size_t i = 0; i < inv->slots.size(); ++i) {
            ImGui::PushID(static_cast<int>(i) + 1000);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
            ImGui::InputText("##item", &inv->slots[i].item);
            edit("Edit Inventory");
            ImGui::SameLine();
            int count = static_cast<int>(inv->slots[i].count);
            ImGui::SetNextItemWidth(70);
            if (ImGui::DragInt("##count", &count, 0.2f, 1, static_cast<int>(inv->max_stack))) inv->slots[i].count = static_cast<std::uint32_t>(std::max(1, count));
            edit("Edit Inventory");
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) {
                inv_set = *inv;
                inv_set->slots.erase(inv_set->slots.begin() + static_cast<std::ptrdiff_t>(i));
            }
            kit::tooltip("Remove this stack");
            ImGui::PopID();
        }
        if (inv->slots.size() < inv->capacity) {
            if (ImGui::SmallButton("Add item")) {
                inv_set = *inv;
                inv_set->slots.push_back(gameplay::ItemStack{"item", 1});
            }
            ImGui::SameLine();
        }
        if (ImGui::SmallButton("Remove inventory")) (void)set_starting_inventory(sel, std::nullopt);
        else if (inv_set) (void)set_starting_inventory(sel, std::move(inv_set));
    }

    kit::section_label("Simulation LOD");
    if (auto* lod = w.get<gameplay::SimulationLodComponent>(sel); !lod) {
        ImGui::TextColored(tk::kTextMuted, "Updates at full rate. Far objects with Simulation LOD update less often.");
        if (ImGui::SmallButton("Add Simulation LOD")) (void)set_simulation_lod(sel, 0.0f, false);
    } else {
        kit::begin_props();
        ImGui::DragFloat(kit::prop("Distance bias"), &lod->bias, 0.5f, -1000.0f, 1000.0f, "%.1f m");
        edit("Edit Simulation LOD");
        kit::tooltip("Metres added to its distance from the player (negative: stays detailed further away)");
        kit::end_props();
        bool always = lod->always_full;
        const float bias = lod->bias;
        const bool always_changed = ImGui::Checkbox("Always full rate", &always);
        kit::tooltip("For the player, bosses and quest givers");
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove Simulation LOD")) (void)set_simulation_lod(sel, std::nullopt);
        else if (always_changed) (void)set_simulation_lod(sel, bias, always);
    }
}

void Editor::draw_gameplay_panel() {
    if (!show_gameplay_) return;
    ImGui::SetNextWindowSize(ImVec2(420, 660), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Gameplay), &show_gameplay_)) {
        ImGui::End();
        return;
    }
    Scene& s = active_scene();
    auto& w = s.world();
    const bool playing = play_state_ != PlayState::Editing;
    ImGui::PushTextWrapPos(0);

    // --- Game rules -----------------------------------------------------------------------------
    if (ImGui::CollapsingHeader("Game rules", ImGuiTreeNodeFlags_DefaultOpen)) {
        const Entity re = game_rules();
        auto* g = re.is_null() ? nullptr : w.get<script::GameRulesComponent>(re);
        if (!g) {
            ImGui::TextColored(tk::kTextMuted, "No rules yet: the game never ends. Add rules for a score to win, lives, a time limit "
                                               "and a HUD.");
            if (kit::icon_text_button("Add Game Rules", kit::Icon::Plus, true, true, ImVec2(-1, 0))) (void)ensure_game_rules();
        } else {
            const auto edit = [&](bool activated, bool changed_done, const char* label) {
                if (activated) gameplay_drag_before_ = capture(s, {s.uuid(re)});
                if (changed_done && !playing) record_edit(std::format("Game Rules: {}", label), std::move(gameplay_drag_before_));
            };
            kit::begin_props();
            ImGui::DragFloat(kit::prop("Score to win"), &g->score_to_win, 1.0f, 0.0f, 1e9f, g->score_to_win > 0 ? "%.0f" : "none");
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Score to win");
            kit::tooltip("The player wins on reaching this score (0: no score goal)");
            int lives = static_cast<int>(g->lives);
            if (ImGui::DragInt(kit::prop("Lives"), &lives, 0.1f, 0, 99, lives > 0 ? "%d" : "unlimited")) g->lives = static_cast<std::uint32_t>(std::max(0, lives));
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Lives");
            ImGui::DragFloat(kit::prop("Time limit"), &g->time_limit, 1.0f, 0.0f, 86400.0f, g->time_limit > 0 ? "%.0f s" : "none");
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Time limit");
            ImGui::InputText(kit::prop("Title screen"), &g->title);
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Title");
            kit::tooltip("Shown big before the game starts, until the player presses Jump, Fire or Interact (empty: none)");
            ImGui::InputText(kit::prop("Win message"), &g->win_message);
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Win message");
            ImGui::InputText(kit::prop("Lose message"), &g->lose_message);
            edit(ImGui::IsItemActivated(), ImGui::IsItemDeactivatedAfterEdit(), "Lose message");
            kit::end_props();
            const auto flag = [&](const char* label, bool* v, const char* tip) {
                bool val = *v;
                if (ImGui::Checkbox(label, &val)) {
                    auto before = capture(s, {s.uuid(re)});
                    *v = val;
                    if (!playing) record_edit(std::format("Game Rules: {}", label), std::move(before));
                }
                kit::tooltip(tip);
            };
            flag("Show HUD", &g->show_hud, "Score, lives and time on screen");
            ImGui::SameLine();
            flag("Restart on game over", &g->restart_on_game_over, "Reload the level a moment after losing");
            flag("Keep best score", &g->keep_best_score, "Saved on the player's computer and shown next to the score");
            ImGui::SameLine();
            flag("Allow pause", &g->allow_pause, "Escape or Start pauses and resumes");
            if (playing) {
                const char* st = g->state == script::GameState::Won ? "won" : g->state == script::GameState::Lost ? "lost" : "playing";
                ImGui::TextColored(tk::kInfo, "Now: %s, score %.0f, lives %u, %.0f s", st, g->score, g->lives_left, g->elapsed);
            }
            if (ImGui::SmallButton("Select Game Rules")) select(re);
        }
    }

    // --- Scene-wide Simulation LOD (ADR-1623) ------------------------------------------------------
    if (ImGui::CollapsingHeader("Simulation LOD (scene)")) {
        const Entity le = gameplay::simulation_lod_settings_entity(s);
        auto* c = le.is_null() ? nullptr : w.get<gameplay::SimulationLodSettingsComponent>(le);
        if (!c) {
            ImGui::TextColored(tk::kTextMuted, "Default tiers: full rate within 30 m, every 2nd frame to 80 m, every 4th to 200 m and "
                                               "every 8th beyond. Add settings to change them for this scene.");
            if (kit::icon_text_button("Add Simulation LOD Settings", kit::Icon::Plus, true, true, ImVec2(-1, 0)))
                (void)set_scene_simulation_lod(gameplay::SimulationLodSettingsComponent{});
        } else {
            // Fields edit the component in place; the edit is normalised and recorded as one undo
            // step when it ends, as in Game Rules.
            const auto edit = [&]() {
                if (ImGui::IsItemActivated()) gameplay_drag_before_ = capture(s, {s.uuid(le)});
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    *c = gameplay::simulation_lod_settings_component(gameplay::simulation_lod_settings_from(*c));
                    if (!playing) record_edit("Edit Simulation LOD Settings", std::move(gameplay_drag_before_));
                }
            };
            kit::begin_props();
            ImGui::DragFloat(kit::prop("Full rate within"), &c->near_distance, 0.5f, 0.01f, 100000.0f, "%.1f m");
            edit();
            kit::tooltip("Objects closer than this to the player (or a SimulationLodSource) update every frame");
            ImGui::DragFloat(kit::prop("Tier 1 within"), &c->mid_distance, 0.5f, 0.01f, 100000.0f, "%.1f m");
            edit();
            ImGui::DragFloat(kit::prop("Tier 2 within"), &c->far_distance, 0.5f, 0.01f, 100000.0f, "%.1f m");
            edit();
            kit::tooltip("Beyond this distance objects are in tier 3");
            std::array<int, gameplay::kSimulationLodTiers> iv{static_cast<int>(c->near_interval), static_cast<int>(c->mid_interval),
                                                              static_cast<int>(c->far_interval), static_cast<int>(c->distant_interval)};
            if (ImGui::DragInt4(kit::prop("Intervals (frames)"), iv.data(), 0.1f, 1, 240)) {
                c->near_interval = static_cast<std::uint32_t>(std::clamp(iv[0], 1, 240));
                c->mid_interval = static_cast<std::uint32_t>(std::clamp(iv[1], 1, 240));
                c->far_interval = static_cast<std::uint32_t>(std::clamp(iv[2], 1, 240));
                c->distant_interval = static_cast<std::uint32_t>(std::clamp(iv[3], 1, 240));
            }
            edit();
            kit::tooltip("Frames between updates in tiers 0, 1, 2 and 3");
            ImGui::DragFloat(kit::prop("Hysteresis"), &c->hysteresis, 0.005f, 0.0f, 0.9f, "%.2f");
            edit();
            kit::tooltip("Fraction of a boundary an object must cross beyond it before it changes tier, so it does not flicker");
            kit::end_props();
            const auto flag = [&](const char* label, bool* v, const char* tip) {
                bool val = *v;
                if (ImGui::Checkbox(label, &val)) {
                    auto before = capture(s, {s.uuid(le)});
                    *v = val;
                    if (!playing) record_edit("Edit Simulation LOD Settings", std::move(before));
                }
                kit::tooltip(tip);
            };
            flag("Enabled##simlod", &c->enabled, "Off: every object with Simulation LOD updates every frame");
            ImGui::SameLine();
            flag("Camera fallback", &c->camera_fallback, "Measure from the primary camera when no SimulationLodSource is enabled");
            if (playing) {
                if (const auto* st = gameplay::simulation_lod_stats(s))
                    ImGui::TextColored(tk::kInfo, "Now: %u objects (%u / %u / %u / %u per tier), %u due this frame, %u sources", st->entities,
                                       st->tiers[0], st->tiers[1], st->tiers[2], st->tiers[3], st->due, st->sources);
            }
            if (ImGui::SmallButton("Select##simlod")) select(le);
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove Simulation LOD Settings")) (void)set_scene_simulation_lod(std::nullopt);
        }
    }

    // --- Selected object --------------------------------------------------------------------------
    const Entity sel = selected();
    if (ImGui::CollapsingHeader("Selected object", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (sel.is_null() || !w.alive(sel)) {
            ImGui::TextColored(tk::kTextMuted, "Select an object to give it tags (Enemy, Pickup, Status.Burning) and attributes such as "
                                               "health.");
        } else {
            ImGui::TextColored(tk::kInfo, "\"%s\"", label_of(s, sel).c_str());
            // Tags as chips with a remove button, plus an add field.
            kit::section_label("Tags");
            std::vector<std::string> tags;
            if (const auto* t = w.get<gameplay::TagsComponent>(sel)) tags = gameplay::split_tags(t->tags);
            int remove = -1;
            for (std::size_t i = 0; i < tags.size(); ++i) {
                if (i > 0) ImGui::SameLine();
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton(std::format("{}  x", tags[i]).c_str())) remove = static_cast<int>(i);
                kit::tooltip("Remove this tag");
                ImGui::PopID();
            }
            if (remove >= 0) {
                tags.erase(tags.begin() + remove);
                (void)set_tags(sel, tags);
            }
            ImGui::SetNextItemWidth(-80);
            const bool enter = ImGui::InputTextWithHint("##newtag", "Add a tag, e.g. Enemy", &gameplay_new_tag_, ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if ((ImGui::Button("Add tag") || enter) && !gameplay_new_tag_.empty()) {
                for (const std::string& t : gameplay::split_tags(gameplay_new_tag_)) {
                    if (!gameplay::valid_tag(t)) {
                        gameplay_error_ = std::format("\"{}\" is not a tag: use letters, digits, '_', '-' and '.'", t);
                        continue;
                    }
                    gameplay_error_.clear();
                    tags.push_back(t);
                }
                (void)set_tags(sel, tags);
                gameplay_new_tag_.clear();
            }
            if (!gameplay_error_.empty()) ImGui::TextColored(tk::kWarning, "%s", gameplay_error_.c_str());

            // Attributes as a table.
            kit::section_label("Attributes");
            const auto* set = w.get<gameplay::AttributeSetComponent>(sel);
            std::vector<gameplay::Attribute> attrs;
            std::string parse_error;
            if (set) {
                if (auto parsed = gameplay::parse_attributes(set->definition)) attrs = std::move(*parsed);
                else parse_error = parsed.error().message;
            }
            if (!parse_error.empty()) ImGui::TextColored(tk::kWarning, "The definition does not parse: %s", parse_error.c_str());
            if (!set) ImGui::TextColored(tk::kTextMuted, "No attributes. Start from a set:");
            for (std::size_t i = 0; i < kAttributePresets.size(); ++i) {
                if (i > 0) ImGui::SameLine();
                if (ImGui::SmallButton(kAttributePresets[i].name)) {
                    // Merge: keep existing attributes, add the preset's missing ones.
                    std::vector<gameplay::Attribute> merged = attrs;
                    if (auto p = gameplay::parse_attributes(kAttributePresets[i].definition))
                        for (auto& a : *p)
                            if (std::none_of(merged.begin(), merged.end(), [&](const auto& m) { return m.name == a.name; })) merged.push_back(a);
                    if (auto st = set_attributes(sel, gameplay::rewrite_attribute_definition(set ? std::string_view(set->definition) : std::string_view{}, merged)); !st) notify(st.error().message, true);
                }
                kit::tooltip(kAttributePresets[i].definition);
            }
            const auto* live = playing ? w.get<gameplay::AttributesComponent>(sel) : nullptr;
            if (!attrs.empty() && ImGui::BeginTable("gp_attrs", live ? 5 : 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Start");
                ImGui::TableSetupColumn("Min");
                ImGui::TableSetupColumn("Max");
                if (live) ImGui::TableSetupColumn("Now");
                ImGui::TableHeadersRow();
                bool changed = false;
                int drop = -1;
                for (std::size_t i = 0; i < attrs.size(); ++i) {
                    auto& a = attrs[i];
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(a.name.c_str());
                    if (ImGui::BeginPopupContextItem("attr_ctx")) {
                        if (ImGui::MenuItem("Remove")) drop = static_cast<int>(i);
                        ImGui::EndPopup();
                    }
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1);
                    float base = a.base;
                    if (ImGui::InputFloat("##base", &base, 0, 0, "%g", ImGuiInputTextFlags_EnterReturnsTrue) && std::isfinite(base)) {
                        a.base = base;
                        changed = true;
                    }
                    const auto bound = [&](const char* id, float& v, const std::string& named, bool lower) {
                        ImGui::TableNextColumn();
                        if (!named.empty()) {
                            ImGui::TextUnformatted(named.c_str());
                            kit::tooltip("Bound by another attribute's current value");
                            return;
                        }
                        std::string text = std::isfinite(v) ? number(v) : "";
                        ImGui::SetNextItemWidth(-1);
                        if (ImGui::InputTextWithHint(id, "none", &text, ImGuiInputTextFlags_EnterReturnsTrue)) {
                            if (text.empty()) {
                                v = lower ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::infinity();
                                changed = true;
                            } else {
                                char* end = nullptr;
                                const float parsed = std::strtof(text.c_str(), &end);
                                if (end && *end == '\0' && std::isfinite(parsed)) {
                                    v = parsed;
                                    changed = true;
                                }
                            }
                        }
                    };
                    bound("##lo", a.min, a.min_attribute, true);
                    bound("##hi", a.max, a.max_attribute, false);
                    if (live) {
                        ImGui::TableNextColumn();
                        const auto v = gameplay::attribute(s, sel, a.name);
                        ImGui::Text("%g", v ? *v : 0.0f);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
                if (drop >= 0) {
                    attrs.erase(attrs.begin() + drop);
                    changed = true;
                }
                if (changed)
                    if (auto st = set_attributes(sel, gameplay::rewrite_attribute_definition(set ? std::string_view(set->definition) : std::string_view{}, attrs)); !st) notify(st.error().message, true);
            }
            if (!attrs.empty()) ImGui::TextColored(tk::kTextMuted, "Right-click a name to remove it. Scripts read them with attribute(\"name\").");
            if (live && !attrs.empty()) {
                // Try effects on the running object.
                const std::string first = attrs.front().name;
                const auto instant = [&](const char* label, float delta) {
                    if (ImGui::SmallButton(label)) (void)gameplay::modify_attribute(s, sel, first, delta);
                };
                ImGui::TextUnformatted(std::format("Try on {}:", first).c_str());
                ImGui::SameLine();
                instant("-10", -10.0f);
                ImGui::SameLine();
                instant("+10", 10.0f);
                ImGui::SameLine();
                if (ImGui::SmallButton("Poison 5 s")) {
                    gameplay::EffectSpec fx;
                    fx.name = "Poison";
                    fx.attribute = first;
                    fx.magnitude = -2.0f;
                    fx.duration = 5.0f;
                    fx.period = 1.0f;
                    fx.grant_tag = "Status.Poisoned";
                    (void)gameplay::apply_effect(s, sel, fx);
                }
                kit::tooltip("-2 every second for 5 seconds, tagged Status.Poisoned while it lasts");
                if (live->effects.empty()) ImGui::TextColored(tk::kTextMuted, "No active effects.");
                for (const auto& fx : live->effects)
                    ImGui::BulletText("%s%s: %s %s, %s", fx.spec.name.c_str(), fx.stacks > 1 ? std::format(" x{}", fx.stacks).c_str() : "",
                                      fx.spec.attribute.empty() ? "tag" : fx.spec.attribute.c_str(), number(fx.spec.magnitude).c_str(),
                                      fx.remaining < 0 ? "until removed" : std::format("{:.1f} s left", fx.remaining).c_str());
            }
            if (playing) {
                if (const auto* inv = w.get<gameplay::InventoryComponent>(sel)) {
                    kit::section_label(std::format("Inventory ({} of {} slots)", inv->slots.size(), inv->capacity));
                    for (const auto& st : inv->slots) ImGui::BulletText("%s x%u", st.item.c_str(), st.count);
                }
            } else {
                draw_gameplay_start_state(sel);
            }
        }
    }

    // --- Tags in the scene ------------------------------------------------------------------------
    if (ImGui::CollapsingHeader("Tags in this scene")) {
        const auto all = scene_tags();
        if (all.empty()) ImGui::TextColored(tk::kTextMuted, "No tags yet.");
        for (const auto& [tag, n] : all) {
            ImGui::PushID(tag.c_str());
            if (ImGui::Selectable(std::format("{}  ({})", tag, n).c_str())) {
                clear_selection();
                for (const Entity e : gameplay::find_tagged(s, tag)) select(e, true);
            }
            kit::tooltip("Select every object with this tag");
            ImGui::PopID();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
