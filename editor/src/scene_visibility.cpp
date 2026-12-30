// SPDX-License-Identifier: Apache-2.0
// Editor-only hide and lock: eye and lock toggles in the Hierarchy that affect only
// Studio, never the game. Hidden entities (and their children) are not drawn in the edit-mode
// viewport and cannot be picked; locked ones cannot be picked or box-selected in the viewport
// but stay selectable in the Hierarchy. Kept per scene in the project's .gamut folder (local to
// this computer, like camera bookmarks), so they never reach scenes, exports or version control.
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/water.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/tilemap/tilemap.hpp"

#include <format>
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace gamut::editor {
using namespace scene;
namespace {

fs::Path visibility_file(const project::Project& p) { return p.root() / ".gamut" / "scene_visibility.json"; }

json::Value read_root(const project::Project& p) {
    if (auto text = fs::read_text(visibility_file(p)))
        if (auto doc = json::parse(*text); doc && doc->is_object()) return std::move(doc).value();
    json::Value root = json::Value::object();
    root.set("format", "gamut.scene_visibility");
    root.set("version", 1);
    return root;
}

void read_set(const json::Value& v, std::unordered_set<Uuid, UuidHash>& out) {
    out.clear();
    if (!v.is_array()) return;
    for (std::size_t i = 0; i < v.size(); ++i) {
        Uuid u;
        if (Uuid::parse(v[i].as_string_or(""), u) && !u.is_nil()) out.insert(u);
    }
}

json::Value write_set(const std::unordered_set<Uuid, UuidHash>& set) {
    std::vector<std::string> ids;
    for (const Uuid& u : set) ids.push_back(u.to_string());
    std::sort(ids.begin(), ids.end()); // stable file contents
    json::Value a = json::Value::array();
    for (auto& s : ids) a.push(std::move(s));
    return a;
}

} // namespace

void Editor::sync_scene_visibility() {
    const std::string key = camera_bookmark_scene_key();
    const std::string where = project_ ? project_->root().string() : std::string{};
    if (where == visibility_project_ && key == visibility_key_) return;
    visibility_project_ = where;
    visibility_key_ = key;
    editor_hidden_.clear();
    editor_locked_.clear();
    isolation_hid_.clear();
    isolation_showed_.clear();
    if (!project_) return;
    const json::Value root = read_root(*project_);
    const json::Value& scene = root["scenes"][key];
    read_set(scene["hidden"], editor_hidden_);
    read_set(scene["locked"], editor_locked_);
    read_set(scene["isolation_hid"], isolation_hid_);
    read_set(scene["isolation_showed"], isolation_showed_);
}

void Editor::save_scene_visibility() {
    if (!project_) return;
    json::Value root = read_root(*project_);
    json::Value scenes = root["scenes"].is_object() ? root["scenes"] : json::Value::object();
    if (editor_hidden_.empty() && editor_locked_.empty() && isolation_showed_.empty()) {
        auto& o = scenes.as_object();
        std::erase_if(o, [&](const auto& kv) { return kv.first == visibility_key_; });
    } else {
        json::Value v = json::Value::object();
        v.set("hidden", write_set(editor_hidden_));
        v.set("locked", write_set(editor_locked_));
        if (!isolation_hid_.empty()) v.set("isolation_hid", write_set(isolation_hid_));
        if (!isolation_showed_.empty()) v.set("isolation_showed", write_set(isolation_showed_));
        scenes.set(visibility_key_, std::move(v));
    }
    root.set("scenes", std::move(scenes));
    std::error_code ec;
    std::filesystem::create_directories(visibility_file(*project_).parent_path(), ec);
    if (auto st = fs::write_text_atomic(visibility_file(*project_), json::stringify(root, true)); !st)
        notify("Could not save hidden/locked state: " + st.error().message, true);
}

void Editor::set_editor_hidden(scene::Entity e, bool hidden) {
    sync_scene_visibility();
    const Uuid id = active_scene().uuid(e);
    if (id.is_nil()) return;
    // Set by hand now, even to what it already was: End Isolation leaves it alone (ADR-1490).
    const bool forgot = (isolation_hid_.erase(id) + isolation_showed_.erase(id)) > 0;
    if ((hidden ? editor_hidden_.insert(id).second : editor_hidden_.erase(id) > 0) || forgot) save_scene_visibility();
}

void Editor::set_editor_locked(scene::Entity e, bool locked) {
    sync_scene_visibility();
    const Uuid id = active_scene().uuid(e);
    if (id.is_nil()) return;
    if (locked ? editor_locked_.insert(id).second : editor_locked_.erase(id) > 0) save_scene_visibility();
}

bool Editor::editor_hidden_self(scene::Entity e) {
    sync_scene_visibility();
    return editor_hidden_.contains(active_scene().uuid(e));
}
bool Editor::editor_locked_self(scene::Entity e) {
    sync_scene_visibility();
    return editor_locked_.contains(active_scene().uuid(e));
}

bool Editor::is_editor_hidden(scene::Entity e) {
    sync_scene_visibility();
    if (editor_hidden_.empty()) return false;
    Scene& s = active_scene();
    for (Entity p = e; !p.is_null(); p = s.parent(p))
        if (editor_hidden_.contains(s.uuid(p))) return true;
    return false;
}

bool Editor::is_editor_locked(scene::Entity e) {
    sync_scene_visibility();
    if (editor_locked_.empty()) return false;
    Scene& s = active_scene();
    for (Entity p = e; !p.is_null(); p = s.parent(p))
        if (editor_locked_.contains(s.uuid(p))) return true;
    return false;
}

bool Editor::is_editor_unpickable(scene::Entity e) {
    // Only while editing: Play shows and picks the game as it is.
    return play_state_ == PlayState::Editing && (is_editor_hidden(e) || is_editor_locked(e));
}

void Editor::show_all_editor_hidden() {
    sync_scene_visibility();
    if (editor_hidden_.empty() && isolation_showed_.empty()) return;
    editor_hidden_.clear();
    isolation_hid_.clear();
    isolation_showed_.clear();
    save_scene_visibility();
}

void Editor::toggle_hide_selected() {
    sync_scene_visibility();
    Scene& s = active_scene();
    bool all_hidden = true;
    for (const Uuid& id : selection_) all_hidden = all_hidden && editor_hidden_.contains(id);
    bool changed = false;
    for (const Uuid& id : selection_) {
        if (s.find(id).is_null()) continue;
        const bool c = all_hidden ? editor_hidden_.erase(id) > 0 : editor_hidden_.insert(id).second;
        if (c) {
            isolation_hid_.erase(id);
            isolation_showed_.erase(id);
        }
        changed |= c;
    }
    if (changed) {
        save_scene_visibility();
        notify(all_hidden ? "Shown in Studio" : "Hidden in Studio only (Alt+H shows all)");
    }
}

std::size_t Editor::toggle_lock_selected() {
    sync_scene_visibility();
    prune_selection();
    Scene& s = active_scene();
    bool all_locked = !selection_.empty();
    for (const Uuid& id : selection_) all_locked = all_locked && editor_locked_.contains(id);
    std::size_t changed = 0;
    for (const Uuid& id : selection_) {
        if (s.find(id).is_null()) continue;
        changed += all_locked ? editor_locked_.erase(id) : (editor_locked_.insert(id).second ? 1 : 0);
    }
    if (changed > 0) {
        save_scene_visibility();
        notify(all_locked ? std::format("Unlocked {}", changed)
                          : std::format("Locked {} in Studio: viewport clicks pass through (Ctrl+L unlocks)", changed));
    }
    return changed;
}

std::size_t Editor::hide_unselected() {
    sync_scene_visibility();
    prune_selection();
    if (selection_.empty()) return 0;
    Scene& s = active_scene();
    const std::unordered_set<Uuid, UuidHash> selected(selection_.begin(), selection_.end());
    std::size_t hid = 0;
    const auto hide = [this](const Uuid& id) -> std::size_t {
        if (!editor_hidden_.insert(id).second) return 0;
        // Shown by an earlier isolation and hidden again by this one: back to how it was.
        if (isolation_showed_.erase(id) == 0) isolation_hid_.insert(id);
        return 1;
    };
    // True when `e`'s subtree holds a selected entity; hides the topmost subtrees that do not.
    const auto visit = [&](const auto& self, Entity e) -> bool {
        if (selected.contains(s.uuid(e))) return true;
        const std::vector<Entity> kids = s.children(e);
        std::vector<char> keep(kids.size());
        bool any = false;
        for (std::size_t i = 0; i < kids.size(); ++i) any |= (keep[i] = self(self, kids[i]) ? 1 : 0) != 0;
        if (!any) return false;
        for (std::size_t i = 0; i < kids.size(); ++i)
            if (!keep[i]) hid += hide(s.uuid(kids[i]));
        return true;
    };
    for (const Entity r : s.roots())
        if (!visit(visit, r)) hid += hide(s.uuid(r));
    // The selection and its ancestors must be visible, or isolating would show nothing.
    bool shown = false;
    for (const Uuid& id : selection_)
        for (Entity e = s.find(id); !e.is_null(); e = s.parent(e))
            if (editor_hidden_.erase(s.uuid(e)) > 0) {
                shown = true;
                if (isolation_hid_.erase(s.uuid(e)) == 0) isolation_showed_.insert(s.uuid(e));
            }
    if (hid || shown) {
        save_scene_visibility();
        notify("Showing only the selection in Studio (" + shortcuts_.label(ShortcutAction::ShowAllHidden) + " shows all)");
    }
    return hid;
}

bool Editor::isolating() {
    sync_scene_visibility();
    return !isolation_hid_.empty() || !isolation_showed_.empty();
}

std::size_t Editor::end_isolation() {
    sync_scene_visibility();
    if (isolation_hid_.empty() && isolation_showed_.empty()) return 0;
    std::size_t shown = 0;
    for (const Uuid& id : isolation_hid_) shown += editor_hidden_.erase(id);
    for (const Uuid& id : isolation_showed_) editor_hidden_.insert(id);
    isolation_hid_.clear();
    isolation_showed_.clear();
    save_scene_visibility();
    notify(std::format("Isolation ended: {} shown again", shown));
    return shown;
}

void Editor::unlock_all_editor_locked() {
    sync_scene_visibility();
    if (editor_locked_.empty()) return;
    editor_locked_.clear();
    save_scene_visibility();
}

// Hides the drawables of hidden entities for one edit-mode frame and restores them afterwards, so
// the scene (and its undo history and dirty flag) never sees the change.
Editor::HiddenDrawables::~HiddenDrawables() {
    for (bool* flag : flags) *flag = true;
}

void Editor::hide_editor_hidden(HiddenDrawables& out) {
    if (play_state_ != PlayState::Editing) return;
    sync_scene_visibility();
    if (editor_hidden_.empty()) return;
    Scene& s = active_scene();
    auto& w = s.world();
    const auto hide = [&](bool& visible) {
        if (!visible) return;
        visible = false;
        out.flags.push_back(&visible);
    };
    const auto visit = [&](auto& self, Entity e) -> void {
        if (auto* c = w.get<MeshRendererComponent>(e)) hide(c->visible);
        if (auto* c = w.get<SpriteComponent>(e)) hide(c->visible);
        if (auto* c = w.get<gameplay::TextRenderComponent>(e)) hide(c->visible);
        if (auto* c = w.get<gameplay::DecalComponent>(e)) hide(c->visible);
        if (auto* c = w.get<gameplay::FogVolumeComponent>(e)) hide(c->visible);
        if (auto* c = w.get<gameplay::MirrorComponent>(e)) hide(c->visible);
        if (auto* c = w.get<gameplay::WaterComponent>(e)) hide(c->visible);
        // ADR-1554: lights, particles, terrain, tilemaps and groom strands hide too.
        if (auto* c = w.get<LightComponent>(e)) hide(c->enabled);
        if (auto* c = w.get<particles::ParticleEmitterComponent>(e)) hide(c->visible);
        if (auto* c = w.get<terrain::TerrainComponent>(e)) hide(c->visible);
        if (auto* c = w.get<tilemap::TilemapComponent>(e)) hide(c->visible);
        if (auto* c = w.get<groom::GroomComponent>(e)) hide(c->enabled);
        for (const Entity c : s.children(e)) self(self, c);
    };
    for (const Uuid& id : editor_hidden_)
        if (const Entity e = s.find(id); !e.is_null()) visit(visit, e);
}

} // namespace gamut::editor
