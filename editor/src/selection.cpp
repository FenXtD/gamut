// SPDX-License-Identifier: Apache-2.0
// Multi-selection: viewport box select, hierarchy range select and multi-entity inspector edits
// (a change made on the primary selection is applied to every selected entity, field by field).
#include "gamut/core/text_search.hpp"
#include "gamut/core/unicode_case.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/gameplay/framework.hpp"

#include "gamut/scene/prefab.hpp"
#include "gamut/terrain/terrain.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <optional>
#include <unordered_set>

namespace gamut::editor {

using namespace scene;

namespace {

void dfs(const Scene& s, Entity e, std::vector<Entity>& out) {
    out.push_back(e);
    for (const Entity c : s.children(e)) dfs(s, c, out);
}

bool erase_key(json::Value& obj, std::string_view key) {
    auto& o = obj.as_object();
    const auto it = std::find_if(o.begin(), o.end(), [&](const auto& kv) { return kv.first == key; });
    if (it == o.end()) return false;
    o.erase(it);
    return true;
}

} // namespace

json::Value merge_edit(const json::Value& before, const json::Value& after, const json::Value& target) {
    if (before == after) return target;
    if (before.is_object() && after.is_object() && target.is_object()) {
        json::Value out = target;
        for (const auto& [key, a] : after.as_object()) {
            const json::Value* b = before.find(key);
            if (!b) {
                out.set(key, a); // added on the primary (e.g. a component)
                continue;
            }
            if (*b == a) continue;
            if (const json::Value* t = target.find(key)) out.set(key, merge_edit(*b, a, *t));
            // A field the target does not have (other component kind/version) is left alone.
        }
        for (const auto& [key, b] : before.as_object()) {
            (void)b;
            if (!after.find(key)) erase_key(out, key); // removed on the primary
        }
        return out;
    }
    if (before.is_array() && after.is_array() && target.is_array() && before.size() == after.size() &&
        target.size() == after.size()) {
        // Vectors and colours: only changed elements (e.g. position.y) are applied.
        json::Value out = json::Value::array();
        for (std::size_t i = 0; i < after.size(); ++i) out.push(merge_edit(before[i], after[i], target[i]));
        return out;
    }
    return after;
}

std::vector<Entity> Editor::hierarchy_order() {
    Scene& s = active_scene();
    std::vector<Entity> out;
    for (const Entity r : s.roots()) dfs(s, r, out);
    return out;
}

void Editor::select_range(Entity to) {
    Scene& s = active_scene();
    if (to.is_null()) return;
    const Entity anchor = selection_.empty() ? kNullEntity : s.find(selection_.back());
    if (anchor.is_null()) {
        select(to);
        return;
    }
    const auto order = hierarchy_order();
    const auto ia = std::find(order.begin(), order.end(), anchor);
    const auto ib = std::find(order.begin(), order.end(), to);
    if (ia == order.end() || ib == order.end()) {
        select(to);
        return;
    }
    const auto [lo, hi] = std::minmax(ia, ib);
    for (auto it = lo; it <= hi; ++it) {
        const Uuid id = s.uuid(*it);
        if (std::find(selection_.begin(), selection_.end(), id) == selection_.end()) selection_.push_back(id);
    }
    // The clicked entity becomes the primary (inspected) selection.
    const Uuid tid = s.uuid(to);
    selection_.erase(std::find(selection_.begin(), selection_.end(), tid));
    selection_.push_back(tid);
}

std::size_t Editor::box_select(math::Vec2 a, math::Vec2 b, math::Vec2 size, bool additive) {
    Scene& s = active_scene();
    if (!additive) selection_.clear();
    if (size.x <= 0 || size.y <= 0) return 0;
    const math::Vec2 lo{std::min(a.x, b.x), std::min(a.y, b.y)}, hi{std::max(a.x, b.x), std::max(a.y, b.y)};
    const auto inside = [&](math::Vec2 p) { return p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y; };
    std::vector<Entity> hits;
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;
    if (two_d) {
        const render::Camera2D cam = camera_.camera2d(size.y);
        s.world().each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
            if (!s.world().has<SpriteComponent>(e) && !s.world().has<tilemap::TilemapComponent>(e)) return;
            if (is_editor_unpickable(e)) return;
            const math::Vec3 p = wt.matrix.transform_point({0, 0, 0});
            if (inside(cam.world_to_screen({p.x, p.y}, size.x, size.y))) hits.push_back(e);
        });
    } else {
        const render::Camera3D cam = camera_.camera3d();
        const math::Mat4 vp = cam.projection(size.x / size.y) * cam.view;
        s.world().each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
            if (is_editor_unpickable(e)) return;
            bool has_mesh = false;
            const math::Aabb box = entity_bounds(e, &has_mesh);
            if (!has_mesh && !s.world().has<CameraComponent>(e) && !s.world().has<LightComponent>(e)) return;
            const math::Vec3 c = wt.matrix.transform_point((box.min + box.max) * 0.5f);
            const math::Vec4 clip = vp * math::Vec4{c.x, c.y, c.z, 1.0f};
            if (clip.w <= 1e-4f) return; // behind the camera
            const math::Vec2 px{(clip.x / clip.w * 0.5f + 0.5f) * size.x, (0.5f - clip.y / clip.w * 0.5f) * size.y};
            if (inside(px)) hits.push_back(e);
        });
    }
    // Parts of a prefab instance select the instance (like clicking them in the hierarchy would
    // select the part; a box is about objects).
    std::unordered_set<Uuid, UuidHash> seen(selection_.begin(), selection_.end());
    std::size_t added = 0;
    for (Entity e : hits) {
        if (const Entity root = instance_root(s, e); !root.is_null()) e = root;
        const Uuid id = s.uuid(e);
        if (!seen.insert(id).second) continue;
        selection_.push_back(id);
        ++added;
    }
    return added;
}

void Editor::apply_multi_edit(Entity primary, const json::Value& before) {
    Scene& s = active_scene();
    if (selection_.size() < 2) return;
    const json::Value after = s.save_entity(primary);
    const json::Value& bc = before["components"];
    const json::Value& ac = after["components"];
    if (bc == ac) return;
    const Uuid pid = s.uuid(primary);
    for (const Uuid& id : selection_) {
        if (id == pid) continue;
        const Entity e = s.find(id);
        if (e.is_null()) continue;
        json::Value snap = s.save_entity(e);
        json::Value merged = merge_edit(bc, ac, snap["components"]);
        if (merged == snap["components"]) continue;
        snap.set("components", std::move(merged));
        (void)s.restore_entity(snap);
    }
}

// ---- batch rename (ADR-1242) ----------------------------------------------------------------------

namespace {
// The rename's Find step as a one-line Find in Files query (ADR-1479): plain text or ECMAScript
// with lookbehind (gamut::regex, ADR-1474, ADR-1477), and with Match Case off the same Unicode
// case folding, so "é" finds "É" and "straße" finds "STRASSE".
text_search::Options rename_query(const Editor::BatchRename& r) {
    text_search::Options o;
    o.query = r.find;
    o.match_case = r.match_case;
    o.regex = r.regex;
    o.empty_matches = true;
    return o;
}

void change_case(std::string& s, Editor::RenameCase c) {
    using RC = Editor::RenameCase;
    if (c == RC::Lower) s = unicode::lower(s);
    else if (c == RC::Upper) s = unicode::upper(s);
    else if (c == RC::Title) s = unicode::title(s, " _-.");
}
} // namespace

Status Editor::batch_rename_check(const BatchRename& r) {
    if (!r.regex || r.find.empty()) return {};
    return text_search::validate(rename_query(r)); // "invalid regular expression: ..."
}

std::string Editor::batch_rename_name(const BatchRename& r, std::string_view old_name, int index) {
    std::string base(old_name);
    if (!r.find.empty()) {
        // Every match is replaced, empty ones too ("^" prefixes). An invalid expression, or one
        // that gives up on the name, changes nothing (the dialog shows batch_rename_check's message).
        std::size_t count = 0;
        if (auto out = text_search::replace_in_text(base, rename_query(r), r.replace, &count)) base = std::move(*out);
    }
    change_case(base, r.letter_case);
    const long long n = static_cast<long long>(r.start) + static_cast<long long>(r.step) * index;
    std::string out;
    const std::string_view p = r.pattern.empty() ? std::string_view("{name}") : std::string_view(r.pattern);
    for (std::size_t i = 0; i < p.size();) {
        if (p.substr(i, 6) == "{name}") {
            out += base;
            i += 6;
        } else if (p.substr(i, 3) == "{n}") {
            out += std::to_string(n);
            i += 3;
        } else if (p[i] == '#') {
            std::size_t run = 0;
            while (i + run < p.size() && p[i + run] == '#') ++run;
            std::string digits = std::to_string(n < 0 ? -n : n);
            if (digits.size() < run) digits.insert(0, run - digits.size(), '0');
            if (n < 0) out += '-';
            out += digits;
            i += run;
        } else {
            out += p[i++];
        }
    }
    return out;
}

namespace {
// Selected entities in hierarchy order, so numbering follows what the Hierarchy panel shows.
std::vector<Entity> selected_in_order(Scene& s, const std::vector<Uuid>& selection, const std::vector<Entity>& order) {
    std::unordered_set<std::uint64_t> want;
    for (const Uuid& u : selection)
        if (const Entity e = s.find(u); !e.is_null()) want.insert(e.bits());
    std::vector<Entity> out;
    for (const Entity e : order)
        if (want.contains(e.bits())) out.push_back(e);
    return out;
}
} // namespace

std::vector<std::pair<std::string, std::string>> Editor::preview_rename_selected(const BatchRename& r, std::size_t limit) {
    Scene& s = active_scene();
    std::vector<std::pair<std::string, std::string>> out;
    int index = 0;
    for (const Entity e : selected_in_order(s, selection_, hierarchy_order())) {
        if (out.size() >= limit) break;
        const Name* n = s.world().get<Name>(e);
        if (!n) continue;
        out.emplace_back(n->value, batch_rename_name(r, n->value, index++));
    }
    return out;
}

std::size_t Editor::rename_selected(const BatchRename& r) {
    prune_selection();
    if (play_state_ != PlayState::Editing) return 0;
    Scene& s = active_scene();
    const std::vector<Entity> targets = selected_in_order(s, selection_, hierarchy_order());
    std::vector<std::pair<Entity, std::string>> changes;
    int index = 0;
    for (const Entity e : targets) {
        const Name* n = s.world().get<Name>(e);
        if (!n) continue;
        std::string name = batch_rename_name(r, n->value, index++);
        if (name != n->value) changes.emplace_back(e, std::move(name));
    }
    if (changes.empty()) return 0;
    std::vector<Uuid> ids;
    for (const auto& [e, name] : changes) {
        ids.push_back(s.uuid(e));
        if (const Entity root = instance_root(s, e); !root.is_null() && root != e) ids.push_back(s.uuid(root));
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    auto before = capture(s, ids);
    for (auto& [e, name] : changes) {
        s.world().get<Name>(e)->value = std::move(name);
        mark_prefab_overrides(e, before);
    }
    record_edit(changes.size() == 1 ? "Rename" : std::format("Rename {} entities", changes.size()), std::move(before));
    return changes.size();
}

// ---- select all / invert / similar (ADR-1246) ----------------------------------------------------

namespace {
// Pickable entities in Hierarchy order; prefab parts are left to their instance root.
std::vector<Entity> pickable_entities(Scene& s, const std::function<bool(Entity)>& unpickable) {
    std::vector<Entity> out;
    const auto walk = [&](const auto& self, Entity e) -> void {
        if (unpickable(e)) return; // hidden or locked hides its children too
        out.push_back(e);
        if (s.world().has<PrefabInstance>(e)) return;
        for (const Entity c : s.children(e)) self(self, c);
    };
    for (const Entity r : s.roots()) walk(walk, r);
    return out;
}
} // namespace

std::size_t Editor::select_all() {
    Scene& s = active_scene();
    selection_.clear();
    for (const Entity e : pickable_entities(s, [this](Entity e) { return is_editor_unpickable(e); }))
        selection_.push_back(s.uuid(e));
    return selection_.size();
}

bool Editor::frame_all() {
    Scene& s = active_scene();
    // Every visible, pickable object: frame_selected() does the bounds and the camera.
    std::vector<Uuid> keep = std::move(selection_);
    selection_.clear();
    for (const Entity e : pickable_entities(s, [this](Entity e) { return is_editor_unpickable(e) || is_editor_hidden(e); }))
        selection_.push_back(s.uuid(e));
    const bool any = !selection_.empty();
    if (any) frame_selected();
    selection_ = std::move(keep);
    return any;
}

std::size_t Editor::invert_selection() {
    prune_selection();
    Scene& s = active_scene();
    const std::unordered_set<Uuid, UuidHash> was(selection_.begin(), selection_.end());
    selection_.clear();
    for (const Entity e : pickable_entities(s, [this](Entity e) { return is_editor_unpickable(e); }))
        if (!was.contains(s.uuid(e))) selection_.push_back(s.uuid(e));
    return selection_.size();
}

std::size_t Editor::select_similar(SimilarBy by) {
    prune_selection();
    if (selection_.empty()) return 0;
    Scene& s = active_scene();
    const Entity ref = s.find(selection_.front());
    auto& w = s.world();
    std::function<bool(Entity)> same;
    if (by == SimilarBy::Material) { // ADR-1483, ADR-1489
        // What an object is drawn with: a mesh's material, a sprite's texture and normal map, or a
        // terrain's layer textures. The kind is part of the key, so a sprite never matches a mesh.
        auto look = [&w](Entity e) -> std::optional<std::vector<Uuid>> {
            if (const auto* m = w.get<MeshRendererComponent>(e)) return std::vector<Uuid>{Uuid(), m->material_asset};
            if (const auto* sp = w.get<SpriteComponent>(e)) return std::vector<Uuid>{Uuid(), Uuid(), sp->texture_asset, sp->normal_map_asset};
            if (const auto* t = w.get<terrain::TerrainComponent>(e)) {
                std::vector<Uuid> v{Uuid(), Uuid(), Uuid(), t->layer0_texture, t->layer1_texture, t->layer2_texture, t->layer3_texture};
                for (const terrain::TerrainLayer& l : t->extra_layers) v.push_back(l.texture);
                return v;
            }
            return std::nullopt;
        };
        auto want = look(ref);
        if (!want) {
            notify("Select Similar By Material needs a mesh, sprite or terrain; the selected object has none");
            return selection_.size();
        }
        same = [look, want = std::move(*want)](Entity e) { const auto v = look(e); return v && *v == want; };
    } else if (by == SimilarBy::Tags) {
        const auto* tc = w.get<gameplay::TagsComponent>(ref);
        std::vector<std::string> want = tc ? gameplay::split_tags(tc->tags) : std::vector<std::string>{};
        if (want.empty()) {
            notify("Select Similar By Tags needs tags; the selected object has none");
            return selection_.size();
        }
        same = [&w, want = std::move(want)](Entity e) {
            const auto* t = w.get<gameplay::TagsComponent>(e);
            if (!t) return false;
            const std::vector<std::string> have = gameplay::split_tags(t->tags);
            return std::ranges::all_of(want, [&](const std::string& x) { return std::ranges::find(have, x) != have.end(); });
        };
    } else if (by == SimilarBy::Components) {
        auto types = [&w](Entity e) {
            std::vector<ecs::ComponentId> ids = w.components_of(e);
            std::sort(ids.begin(), ids.end());
            return ids;
        };
        same = [types, want = types(ref)](Entity e) { return types(e) == want; };
    // Otherwise the first kind the primary has decides what "similar" means.
    } else if (const auto* pi = w.get<PrefabInstance>(ref)) {
        const Uuid prefab = pi->prefab;
        same = [&w, prefab](Entity e) { const auto* p = w.get<PrefabInstance>(e); return p && p->prefab == prefab; };
    } else if (const auto* mr = w.get<MeshRendererComponent>(ref)) {
        const Uuid mesh = mr->mesh_asset;
        const std::uint32_t index = mr->mesh_index;
        const std::string prim = mr->primitive;
        same = [&w, mesh, index, prim](Entity e) {
            const auto* m = w.get<MeshRendererComponent>(e);
            if (!m || m->mesh_asset != mesh) return false;
            return mesh.is_nil() ? m->primitive == prim : m->mesh_index == index;
        };
    } else if (const auto* sp = w.get<SpriteComponent>(ref)) {
        const Uuid tex = sp->texture_asset;
        same = [&w, tex](Entity e) { const auto* p = w.get<SpriteComponent>(e); return p && p->texture_asset == tex; };
    } else if (const auto* l = w.get<LightComponent>(ref)) {
        const auto type = l->type;
        same = [&w, type](Entity e) { const auto* p = w.get<LightComponent>(e); return p && p->type == type; };
    } else {
        notify("Select Similar matches prefabs, meshes, sprites and lights; the selected object has none");
        return selection_.size();
    }
    std::unordered_set<Uuid, UuidHash> have(selection_.begin(), selection_.end());
    for (const Entity e : pickable_entities(s, [this](Entity e) { return is_editor_unpickable(e); }))
        if (same(e) && have.insert(s.uuid(e)).second) selection_.push_back(s.uuid(e));
    return selection_.size();
}

std::size_t Editor::select_parent() {
    prune_selection();
    if (selection_.empty()) return 0;
    Scene& s = active_scene();
    std::vector<Uuid> next;
    std::unordered_set<Uuid, UuidHash> have;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        const Entity p = e.is_null() ? kNullEntity : s.parent(e);
        const Uuid pick = p.is_null() ? u : s.uuid(p);
        if (have.insert(pick).second) next.push_back(pick);
    }
    selection_ = std::move(next);
    return selection_.size();
}

std::size_t Editor::select_children(bool whole_hierarchy) {
    prune_selection();
    if (selection_.empty()) return 0;
    Scene& s = active_scene();
    std::vector<Uuid> next;
    std::unordered_set<Uuid, UuidHash> have;
    const auto add = [&](Entity e) {
        if (have.insert(s.uuid(e)).second) next.push_back(s.uuid(e));
    };
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        const auto& kids = s.children(e);
        if (kids.empty()) {
            add(e);
            continue;
        }
        if (!whole_hierarchy) {
            for (const Entity c : kids) add(c);
            continue;
        }
        std::vector<Entity> all;
        dfs(s, e, all);
        for (std::size_t i = 1; i < all.size(); ++i) add(all[i]); // [0] is e itself
    }
    selection_ = std::move(next);
    return selection_.size();
}

} // namespace gamut::editor

