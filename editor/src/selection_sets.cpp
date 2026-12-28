// SPDX-License-Identifier: Apache-2.0
// Selection sets (ADR-1243): Alt+Shift+1..9 stores the current selection, Alt+1..9 selects it again
// (Maya's quick select sets, Unreal's Ctrl+Alt+N actor groups). Entities are kept by UUID per scene
// in the project's .gamut folder, local to this computer like camera bookmarks.
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <imgui.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>

namespace gamut::editor {
namespace {

fs::Path sets_file(const project::Project& p) { return p.root() / ".gamut" / "selection_sets.json"; }

json::Value read_root(const project::Project& p) {
    if (auto text = fs::read_text(sets_file(p)))
        if (auto doc = json::parse(*text); doc && doc->is_object()) return std::move(doc).value();
    json::Value root = json::Value::object();
    root.set("format", "gamut.selection_sets");
    root.set("version", 1);
    return root;
}

bool write_root(const project::Project& p, const json::Value& root) {
    std::error_code ec;
    std::filesystem::create_directories(sets_file(p).parent_path(), ec);
    return fs::write_text_atomic(sets_file(p), json::stringify(root, true) + "\n").ok();
}

// "2" or "2 (Lights)" for notifications and menus.
std::string set_label(int slot, const std::string& name) {
    return name.empty() ? std::to_string(slot) : std::format("{} ({})", slot, name);
}

} // namespace

bool Editor::store_selection_set(int slot) {
    if (slot < 1 || slot > 9 || !project_) return false;
    json::Value root = read_root(*project_);
    json::Value scenes = root["scenes"].is_object() ? root["scenes"] : json::Value::object();
    const std::string key = camera_bookmark_scene_key();
    json::Value slots = scenes[key].is_object() ? scenes[key] : json::Value::object();
    const std::string label = set_label(slot, selection_set_name(slot));
    if (selection_.empty()) {
        auto& o = slots.as_object();
        std::erase_if(o, [&](const auto& kv) { return kv.first == std::to_string(slot); });
        if (slots["names"].is_object()) { // the name goes with the set (ADR-1494)
            json::Value names = slots["names"];
            std::erase_if(names.as_object(), [&](const auto& kv) { return kv.first == std::to_string(slot); });
            slots.set("names", std::move(names));
        }
    } else {
        json::Value ids = json::Value::array();
        for (const Uuid& u : selection_) ids.push(u.to_string()); // keeps the primary first
        slots.set(std::to_string(slot), std::move(ids));
    }
    scenes.set(key, std::move(slots));
    root.set("scenes", std::move(scenes));
    if (!write_root(*project_, root)) {
        notify("Could not save selection set", true);
        return false;
    }
    const std::string n = std::to_string(slot);
    notify(selection_.empty() ? "Selection set " + label + " cleared"
                              : "Selection set " + label + " stored: " + std::to_string(selection_.size()) +
                                    " objects (Alt+" + n + " selects them)");
    return true;
}

std::size_t Editor::recall_selection_set(int slot, bool additive) {
    if (slot < 1 || slot > 9 || !project_) return 0;
    const json::Value root = read_root(*project_);
    const json::Value& ids = root["scenes"][camera_bookmark_scene_key()][std::to_string(slot)];
    if (!ids.is_array() || ids.size() == 0) {
        notify("No selection set " + std::to_string(slot) + " (Alt+Shift+" + std::to_string(slot) + " stores one)");
        return 0;
    }
    scene::Scene& s = active_scene();
    if (!additive) selection_.clear();
    std::size_t found = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        Uuid u;
        if (!Uuid::parse(ids[i].as_string_or(""), u) || u.is_nil() || s.find(u).is_null()) continue;
        if (std::find(selection_.begin(), selection_.end(), u) == selection_.end()) selection_.push_back(u);
        ++found;
    }
    if (found < ids.size())
        notify("Selection set " + set_label(slot, selection_set_name(slot)) + ": " + std::to_string(ids.size() - found) +
               " objects no longer exist");
    return found;
}

std::vector<int> Editor::selection_set_slots() const {
    std::vector<int> out;
    if (!project_) return out;
    const json::Value root = read_root(*project_);
    const json::Value& slots = root["scenes"][camera_bookmark_scene_key()];
    for (int i = 1; i <= 9; ++i)
        if (slots[std::to_string(i)].is_array() && slots[std::to_string(i)].size() > 0) out.push_back(i);
    return out;
}

bool Editor::name_selection_set(int slot, std::string_view name) {
    if (slot < 1 || slot > 9 || !project_) return false;
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.remove_prefix(1);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.remove_suffix(1);
    std::size_t cut = std::min<std::size_t>(name.size(), 64);
    while (cut > 0 && cut < name.size() && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) --cut; // no cut letter
    const std::string n(name.substr(0, cut));
    json::Value root = read_root(*project_);
    json::Value scenes = root["scenes"].is_object() ? root["scenes"] : json::Value::object();
    const std::string key = camera_bookmark_scene_key();
    json::Value slots = scenes[key].is_object() ? scenes[key] : json::Value::object();
    json::Value names = slots["names"].is_object() ? slots["names"] : json::Value::object();
    if (n.empty()) std::erase_if(names.as_object(), [&](const auto& kv) { return kv.first == std::to_string(slot); });
    else names.set(std::to_string(slot), n);
    slots.set("names", std::move(names));
    scenes.set(key, std::move(slots));
    root.set("scenes", std::move(scenes));
    if (!write_root(*project_, root)) {
        notify("Could not save selection set name", true);
        return false;
    }
    return true;
}

std::string Editor::selection_set_name(int slot) const {
    if (slot < 1 || slot > 9 || !project_) return {};
    const json::Value root = read_root(*project_);
    return std::string(root["scenes"][camera_bookmark_scene_key()]["names"][std::to_string(slot)].as_string_or(""));
}

void Editor::selection_set_shortcuts() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || !io.KeyAlt || io.KeyCtrl) return;
    for (int i = 1; i <= 9; ++i) {
        if (!ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_0 + i), false)) continue;
        if (io.KeyShift) (void)store_selection_set(i);
        else (void)recall_selection_set(i);
    }
}

} // namespace gamut::editor
