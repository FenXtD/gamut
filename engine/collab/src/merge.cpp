// SPDX-License-Identifier: Apache-2.0
// Field-level three-way merge of entity snapshots and applying entity states to a scene
// (ADR-2607).
#include "gamut/collab/collab.hpp"
#include "gamut/scene/merge.hpp"

#include <algorithm>

namespace gamut::collab {

const char* to_string(Permission p) noexcept {
    switch (p) {
    case Permission::Viewer:
        return "viewer";
    case Permission::Editor:
        return "editor";
    case Permission::Owner:
        return "owner";
    }
    return "viewer";
}

const char* to_string(ConflictKind k) noexcept {
    switch (k) {
    case ConflictKind::FieldOverwritten:
        return "field overwritten";
    case ConflictKind::EditedDeleted:
        return "edited a deleted entity";
    case ConflictKind::DeletedEdited:
        return "deleted an edited entity";
    case ConflictKind::Invalid:
        return "invalid edit";
    }
    return "conflict";
}

std::uint32_t default_color(UserId user) noexcept {
    // Distinguishable on the dark Studio theme; the host (1) gets the first.
    static constexpr std::uint32_t kPalette[] = {0x4FC3F7, 0xFFB74D, 0x81C784, 0xF06292, 0xBA68C8, 0xFFF176,
                                                 0x4DB6AC, 0xE57373, 0x9575CD, 0xAED581, 0x64B5F6, 0xFF8A65};
    constexpr std::size_t n = sizeof(kPalette) / sizeof(kPalette[0]);
    return kPalette[(user == kNoUser ? 0 : user - 1) % n];
}

namespace {

// A snapshot as named fields. Components are separate fields so edits of different components
// of one entity merge.
struct Fields {
    std::vector<std::pair<std::string, json::Value>> items; // sorted by key

    [[nodiscard]] const json::Value* get(std::string_view key) const {
        const auto it = std::lower_bound(items.begin(), items.end(), key,
                                         [](const auto& a, std::string_view k) { return a.first < k; });
        return it != items.end() && it->first == key ? &it->second : nullptr;
    }
};

constexpr std::string_view kComponentPrefix = "components.";

Fields fields_of(const json::Value& snapshot) {
    Fields f;
    if (!snapshot.is_object()) return f;
    for (const auto& [key, value] : snapshot.as_object()) {
        if (key == "uuid") continue;
        if (key == "components") {
            if (!value.is_object()) continue;
            for (const auto& [name, data] : value.as_object())
                f.items.emplace_back(std::string(kComponentPrefix) + name, data);
            continue;
        }
        if (value.is_null()) continue; // a null parent or next is the same as none
        f.items.emplace_back(key, value);
    }
    std::sort(f.items.begin(), f.items.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return f;
}

// Differs in anything but sibling order, which other people's inserts change without editing.
bool edited_since(const Fields& now, const Fields& then) {
    auto skip_next = [](const Fields& f) {
        std::vector<const std::pair<std::string, json::Value>*> out;
        for (const auto& item : f.items)
            if (item.first != "next") out.push_back(&item);
        return out;
    };
    const auto a = skip_next(now);
    const auto b = skip_next(then);
    if (a.size() != b.size()) return true;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i]->first != b[i]->first || !(a[i]->second == b[i]->second)) return true;
    return false;
}

// "components.Transform.position" -> "components.Transform"; "name" -> "name".
std::string field_key(const std::string& path) {
    if (path.starts_with(kComponentPrefix)) {
        const std::size_t end = path.find_first_of(".[", kComponentPrefix.size());
        return end == std::string::npos ? path : path.substr(0, end);
    }
    const std::size_t end = path.find_first_of(".[");
    return end == std::string::npos ? path : path.substr(0, end);
}

std::string field_label(const std::string& key) {
    if (key.starts_with(kComponentPrefix)) return key.substr(kComponentPrefix.size());
    return key;
}

std::string entity_label(const std::optional<json::Value>& a, const std::optional<json::Value>& b, const Uuid& id) {
    for (const auto* s : {&a, &b}) {
        if (*s) {
            if (const json::Value* n = (**s).find("name"); n && n->is_string()) return "'" + n->as_string() + "'";
        }
    }
    return id.to_string();
}

} // namespace

MergeOutcome merge_edit(const std::optional<json::Value>& current, const EntityEdit& edit,
                        std::vector<Conflict>& conflicts) {
    const std::string who = entity_label(edit.after, current ? current : edit.before, edit.uuid);
    if (!edit.after) { // deletion
        if (!current) return {std::nullopt, false};
        if (edit.before && edited_since(fields_of(*current), fields_of(*edit.before)))
            conflicts.push_back(
                {ConflictKind::DeletedEdited, edit.uuid, {}, "Deleted " + who + ", which someone else had changed"});
        return {std::nullopt, true};
    }
    if (!current) {
        if (edit.before) {
            conflicts.push_back({ConflictKind::EditedDeleted,
                                 edit.uuid,
                                 {},
                                 "Edit of " + who + " was dropped: someone else deleted it"});
            return {std::nullopt, false};
        }
        // Creation: the snapshot must name this entity.
        json::Value created = *edit.after;
        created.set("uuid", edit.uuid.to_string());
        return {std::move(created), true};
    }
    // Both exist: the scene merge (the same one `gamut merge` uses for git) takes the author's
    // changes over the current state, field by field and vectors axis by axis.
    json::Value base = edit.before ? *edit.before : json::Value::object();
    if (!edit.before) base.set("uuid", edit.uuid.to_string());
    scene::MergeOptions mo;
    mo.prefer = scene::MergePrefer::Theirs;
    auto merged = scene::merge_documents(base, *current, *edit.after, mo);
    if (!merged) {
        conflicts.push_back({ConflictKind::Invalid,
                             edit.uuid,
                             {},
                             "Edit of " + who + " could not be merged: " + merged.error().message});
        return {current, false};
    }
    for (const scene::MergeConflict& c : merged->conflicts) {
        const std::string key = field_key(c.path);
        if (key == "next") continue; // sibling order follows the later edit silently
        conflicts.push_back({ConflictKind::FieldOverwritten, edit.uuid, key,
                             field_label(key) + " of " + who + " was changed by two people; the later edit was kept"});
    }
    json::Value result = std::move(merged->merged);
    result.set("uuid", edit.uuid.to_string());
    const bool changed = !(fields_of(result).items == fields_of(*current).items);
    return {std::move(result), changed};
}

namespace {
Uuid uuid_of(const json::Value& v) {
    Uuid u;
    if (!Uuid::parse(v.as_string_or(""), u)) return Uuid{};
    return u;
}
} // namespace

Status apply_states(scene::Scene& scene, const std::vector<EntityState>& states) {
    for (auto it = states.rbegin(); it != states.rend(); ++it) {
        if (it->snapshot) continue;
        if (const auto e = scene.find(it->uuid); !e.is_null()) scene.destroy(e);
    }
    for (const auto& s : states) {
        if (!s.snapshot) continue;
        auto r = scene.restore_entity(*s.snapshot);
        if (!r) return std::move(r).error();
    }
    for (const auto& s : states) {
        if (!s.snapshot) continue;
        if (const json::Value* nv = s.snapshot->find("next"); nv && nv->is_string()) {
            const auto e = scene.find(s.uuid);
            const auto n = scene.find(uuid_of(*nv));
            if (!e.is_null() && !n.is_null() && scene.next_sibling(e) != n && scene.parent(n) == scene.parent(e))
                scene.move_before(e, n);
        }
    }
    scene.update_transforms();
    return {};
}

std::vector<EntityState> capture(const scene::Scene& scene, const std::vector<Uuid>& entities) {
    std::vector<EntityState> out;
    out.reserve(entities.size());
    for (const Uuid& id : entities) {
        EntityState st{id, std::nullopt};
        if (const auto e = scene.find(id); !e.is_null()) {
            json::Value snap = scene.save_entity(e);
            if (const auto n = scene.next_sibling(e); !n.is_null()) snap.set("next", scene.uuid(n).to_string());
            st.snapshot = std::move(snap);
        }
        out.push_back(std::move(st));
    }
    return out;
}

} // namespace gamut::collab
