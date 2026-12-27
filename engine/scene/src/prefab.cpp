// SPDX-License-Identifier: Apache-2.0
#include "gamut/scene/prefab.hpp"

#include "gamut/core/fs.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <format>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace gamut::scene {

using json::Value;

namespace {

constexpr std::string_view kInstanceKey = "PrefabInstance";
constexpr std::string_view kPartKey = "PrefabPart";

Error bad(std::string what) { return make_error(ErrorCode::ParseError, std::move(what)); }

bool read_uuid(const Value& v, Uuid& out) { return v.is_string() && Uuid::parse(v.as_string(), out); }

// Replaces every string in `v` that is a key of `map` (uuid strings) with the mapped string.
void remap_strings(Value& v, const std::unordered_map<std::string, std::string>& map) {
    if (map.empty()) return;
    if (v.is_string()) {
        if (const auto it = map.find(v.as_string()); it != map.end()) v = Value(it->second);
    } else if (v.is_array()) {
        for (Value& x : v.as_array()) remap_strings(x, map);
    } else if (v.is_object()) {
        for (auto& [k, x] : v.as_object()) remap_strings(x, map);
    }
}

void erase_key(Value& obj, std::string_view key) {
    if (!obj.is_object()) return;
    auto& o = obj.as_object();
    std::erase_if(o, [&](const auto& kv) { return kv.first == key; });
}

Value instance_json(const PrefabInstance& p) {
    Value v = Value::object();
    v.set("prefab", p.prefab.to_string());
    Value ov = Value::array();
    for (const auto& o : p.overrides) {
        Value e = Value::object();
        e.set("part", o.part.to_string());
        e.set("component", o.component);
        if (!o.field.empty()) e.set("field", o.field);
        ov.push(std::move(e));
    }
    v.set("overrides", std::move(ov));
    if (!p.removed.empty()) {
        Value rm = Value::array();
        for (const Uuid& u : p.removed) rm.push(Value(u.to_string()));
        v.set("removed", std::move(rm));
    }
    return v;
}

Value part_json(const PrefabPart& p) {
    Value v = Value::object();
    v.set("source", p.source.to_string());
    if (!p.prefab.is_nil()) v.set("prefab", p.prefab.to_string()); // only for nested roots
    return v;
}

// The current serializer name of a component that may have been renamed (ADR-0100), so an
// override recorded under the former name keeps matching.
std::string current_component_name(std::string_view name) {
    if (name == "name") return std::string(name);
    if (const ComponentSerializer* s = SerializerRegistry::instance().by_name(name)) return s->name; // follows former names
    return std::string(name);
}

Status read_instance(const Value& v, PrefabInstance& p) {
    if (!v.is_object() || !read_uuid(v["prefab"], p.prefab)) return bad("PrefabInstance.prefab must be a uuid");
    p.overrides.clear();
    if (const Value* ov = v.find("overrides"); ov && !ov->is_null()) {
        if (!ov->is_array()) return bad("PrefabInstance.overrides must be an array");
        for (std::size_t i = 0; i < ov->size(); ++i) {
            PrefabOverride o;
            if (!read_uuid((*ov)[i]["part"], o.part) || !(*ov)[i]["component"].is_string())
                return bad("PrefabInstance.overrides entries need a part uuid and a component name");
            o.component = current_component_name((*ov)[i]["component"].as_string());
            if (const Value* f = (*ov)[i].find("field"); f && f->is_string()) o.field = f->as_string();
            p.overrides.push_back(std::move(o));
        }
    }
    p.removed.clear();
    if (const Value* rm = v.find("removed"); rm && !rm->is_null()) {
        if (!rm->is_array()) return bad("PrefabInstance.removed must be an array");
        for (std::size_t i = 0; i < rm->size(); ++i) {
            Uuid u;
            if (!read_uuid((*rm)[i], u)) return bad("PrefabInstance.removed entries must be uuids");
            if (std::find(p.removed.begin(), p.removed.end(), u) == p.removed.end()) p.removed.push_back(u);
        }
    }
    return {};
}

Status read_part(const Value& v, PrefabPart& p) {
    if (!v.is_object() || !read_uuid(v["source"], p.source)) return bad("PrefabPart.source must be a uuid");
    p.prefab = {};
    if (const Value* n = v.find("prefab"); n && !n->is_null() && !read_uuid(*n, p.prefab)) return bad("PrefabPart.prefab must be a uuid");
    return {};
}

// The prefab a snapshot's entity links to: the prefab of its PrefabInstance (a nested root or a
// variant root inside prefab content) or the nested-root mark of its PrefabPart. Nil otherwise.
Uuid linked_asset(const Value& comps) {
    Uuid u;
    if (const Value* i = comps.find(kInstanceKey); i && i->is_object()) (void)read_uuid((*i)["prefab"], u);
    else if (const Value* p = comps.find(kPartKey); p && p->is_object()) (void)read_uuid((*p)["prefab"], u);
    return u;
}

bool has_component(const Value& snapshot, std::string_view key) {
    const Value* c = snapshot.find("components");
    return c && c->find(key) != nullptr;
}

void set_component(Value& snapshot, std::string_view key, Value value) {
    Value comps = snapshot["components"].is_object() ? snapshot["components"] : Value::object();
    comps.set(key, std::move(value));
    snapshot.set("components", std::move(comps));
}

void erase_component(Value& snapshot, std::string_view key) {
    Value comps = snapshot["components"];
    erase_key(comps, key);
    snapshot.set("components", std::move(comps));
}

// Index over prefab content (snapshots, parents first): uuid -> position and parent position.
struct Content {
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    const Value& entities;
    std::unordered_map<Uuid, std::size_t, UuidHash> index;
    std::vector<std::size_t> parent;

    explicit Content(const Value& e) : entities(e) {
        parent.assign(e.size(), npos);
        for (std::size_t i = 0; i < e.size(); ++i) {
            Uuid id, pid;
            if (read_uuid(e[i]["uuid"], id)) index.emplace(id, i);
            if (read_uuid(e[i]["parent"], pid))
                if (const auto it = index.find(pid); it != index.end()) parent[i] = it->second;
        }
    }
    [[nodiscard]] std::size_t find(const Uuid& u) const {
        const auto it = index.find(u);
        return it == index.end() ? npos : it->second;
    }
    [[nodiscard]] const Value& comps(std::size_t i) const { return entities[i]["components"]; }
    [[nodiscard]] bool is_instance(std::size_t i) const {
        const Value* v = comps(i).find(kInstanceKey);
        return v && v->is_object();
    }
    // Nearest ancestor-or-self that is a nested instance root (or the variant root), else npos.
    [[nodiscard]] std::size_t nested_root(std::size_t i) const {
        for (; i != npos; i = parent[i])
            if (is_instance(i)) return i;
        return npos;
    }
};

// Depth-first, parents first, sibling order (the order of Scene::save_subtree).
// Iterative, so a very deep hierarchy cannot overflow the call stack (ADR-1328).
void collect(const Scene& scene, Entity e, std::vector<Entity>& out) {
    std::vector<Entity> stack{e};
    while (!stack.empty()) {
        const Entity x = stack.back();
        stack.pop_back();
        out.push_back(x);
        const auto kids = scene.children(x);
        stack.insert(stack.end(), kids.rbegin(), kids.rend());
    }
}

// Builds prefab snapshots for `root`'s subtree, giving `root` the local uuid `root_local` and
// parts of `root`'s own instance their recorded local uuid. Instances of other prefabs in the
// subtree are kept as nested instances. `previous` (the resolved prefab of `root`'s own instance,
// when applying) supplies the nested-instance marks of the instance's own parts.
Prefab build(const Scene& scene, Entity root, const Uuid& root_local, const Prefab* previous) {
    Prefab prefab;
    const auto& w = scene.world();
    if (const Name* n = w.get<Name>(root)) prefab.name = n->value;
    std::vector<Entity> order;
    collect(scene, root, order);
    std::unordered_map<std::string, std::string> map;
    std::vector<Uuid> locals;
    for (const Entity x : order) {
        Uuid local = scene.uuid(x);
        if (x == root) {
            local = root_local;
        } else if (const PrefabPart* part = w.get<PrefabPart>(x); part && instance_root(scene, x) == root) {
            local = part->source;
        }
        map.emplace(scene.uuid(x).to_string(), local.to_string());
        locals.push_back(local);
    }
    const Value empty = Value::array();
    const Content prev(previous ? previous->entities : empty);
    Value snapshots = scene.save_subtree(root);
    for (std::size_t i = 0; i < snapshots.size() && i < order.size(); ++i) {
        const Entity x = order[i];
        Value s = snapshots[i];
        Value comps = s["components"];
        erase_key(comps, kInstanceKey);
        erase_key(comps, kPartKey);
        if (i == 0) {
            erase_key(s, "parent");
            erase_key(s, "next");
            if (const Value* t = comps.find("Transform")) {
                Value tv = *t;
                tv.set("position", Value(json::Array{0.0, 0.0, 0.0}));
                comps.set("Transform", std::move(tv));
            }
        }
        remap_strings(comps, map);
        // Links to other prefabs (added after the remap: their uuids are local to those prefabs).
        const Entity owner = x == root ? kNullEntity : instance_root(scene, x);
        if (x == root || (owner == root && w.has<PrefabPart>(x))) {
            const std::size_t at = x == root ? (prev.entities.size() > 0 ? 0 : Content::npos) : prev.find(locals[i]);
            if (at != Content::npos) {
                if (const Value* v = prev.comps(at).find(kInstanceKey)) comps.set(kInstanceKey, *v);
                else if (const Value* v2 = prev.comps(at).find(kPartKey); v2 && x != root) comps.set(kPartKey, *v2);
            }
        } else if (const PrefabInstance* inst = w.get<PrefabInstance>(x)) {
            comps.set(kInstanceKey, instance_json(*inst));
        } else if (const PrefabPart* part = w.get<PrefabPart>(x); part && !owner.is_null() && owner != x && scene.is_descendant(owner, root)) {
            comps.set(kPartKey, part_json(*part));
        }
        s.set("components", std::move(comps));
        for (const char* key : {"uuid", "parent", "next"}) {
            if (const Value* v = s.find(key); v && v->is_string()) {
                if (const auto it = map.find(v->as_string()); it != map.end()) s.set(key, it->second);
            }
        }
        prefab.entities.push(std::move(s));
    }
    return prefab;
}

// Parts of the instance rooted at `root` by local uuid (nested instance roots are not entered).
// Same pre-order as a recursive walk, with an explicit stack (ADR-1328).
void collect_parts(const Scene& scene, Entity e, std::unordered_map<Uuid, Entity, UuidHash>& parts,
                   std::vector<Entity>& all_parts) {
    std::vector<Entity> stack;
    const auto push_children = [&](Entity x) {
        const auto kids = scene.children(x);
        stack.insert(stack.end(), kids.rbegin(), kids.rend());
    };
    push_children(e);
    while (!stack.empty()) {
        const Entity c = stack.back();
        stack.pop_back();
        if (scene.world().has<PrefabInstance>(c)) continue;
        if (const PrefabPart* p = scene.world().get<PrefabPart>(c)) {
            parts.emplace(p->source, c);
            all_parts.push_back(c);
        }
        push_children(c);
    }
}


// ---- field paths (ADR-0482): "field" or "field[index]" ------------------------------------------

struct FieldPath {
    std::string_view name;
    std::optional<std::size_t> index;
};
FieldPath parse_field(std::string_view f) {
    if (f.size() < 4 || f.back() != ']') return {f, std::nullopt};
    const std::size_t open = f.rfind('[');
    if (open == std::string_view::npos || open == 0) return {f, std::nullopt};
    std::size_t i = 0;
    const std::string_view digits = f.substr(open + 1, f.size() - open - 2);
    const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), i);
    if (r.ec != std::errc{} || r.ptr != digits.data() + digits.size()) return {f, std::nullopt};
    return {f.substr(0, open), i};
}
// True when an override of `outer` decides `inner` too: the whole component, the same field, or
// the whole array an element belongs to.
bool covers(std::string_view outer, std::string_view inner) {
    if (outer.empty() || outer == inner) return true;
    const FieldPath o = parse_field(outer), i = parse_field(inner);
    return !o.index && i.index && o.name == i.name;
}
// Arrays whose elements are lists or objects (points, keys, slots) are overridden element by
// element; arrays of numbers (vectors, colours) are one value.
bool element_wise(const Value& a) {
    if (!a.is_array() || a.size() == 0) return false;
    for (const Value& x : a.as_array())
        if (x.is_number() || x.is_bool() || x.is_null()) return false;
    return true;
}
const Value* field_at(const Value& comp, std::string_view f) {
    if (!comp.is_object()) return nullptr;
    const FieldPath p = parse_field(f);
    const Value* v = comp.find(p.name);
    if (!v || !p.index) return v;
    if (!v->is_array() || *p.index >= v->size()) return nullptr;
    return &v->as_array()[*p.index];
}
// Writes `value` at `f`; false when an element's array is missing or too short.
bool set_field_at(Value& comp, std::string_view f, Value value) {
    if (!comp.is_object()) return false;
    const FieldPath p = parse_field(f);
    if (!p.index) {
        comp.set(std::string(p.name), std::move(value));
        return true;
    }
    const Value* have = comp.find(p.name);
    if (!have || !have->is_array() || *p.index >= have->size()) return false;
    Value arr = *have;
    arr.as_array()[*p.index] = std::move(value);
    comp.set(std::string(p.name), std::move(arr));
    return true;
}
// The fields of one component that differ between two snapshots; nullopt when the component's
// shape changed (fields added or removed), which only a whole-component override can keep.
std::optional<std::vector<std::string>> changed_fields(const Value& was, const Value& is) {
    if (!was.is_object() || !is.is_object() || was.size() != is.size()) return std::nullopt;
    for (const auto& kv : is.as_object())
        if (!was.find(kv.first)) return std::nullopt;
    std::vector<std::string> out;
    for (const auto& [f, v] : is.as_object()) {
        const Value& w = *was.find(f);
        if (w == v) continue;
        if (element_wise(v) && w.is_array() && w.size() == v.size()) {
            for (std::size_t i = 0; i < v.size(); ++i)
                if (!(w.as_array()[i] == v.as_array()[i])) out.push_back(std::format("{}[{}]", f, i));
        } else {
            out.push_back(f);
        }
    }
    return out;
}
} // namespace

// ---- serialization -----------------------------------------------------------------------------

namespace detail {
void register_prefab_serializers(SerializerRegistry& registry) {
    registry.add<PrefabInstance>(
        std::string(kInstanceKey), [](const PrefabInstance& p) { return instance_json(p); },
        [](PrefabInstance& p, const Value& v) -> Status { return read_instance(v, p); });
    registry.add<PrefabPart>(
        std::string(kPartKey), [](const PrefabPart& p) { return part_json(p); },
        [](PrefabPart& p, const Value& v) -> Status { return read_part(v, p); });
}
} // namespace detail

Uuid Prefab::root() const {
    Uuid u;
    if (entities.size() > 0) read_uuid(entities[0]["uuid"], u);
    return u;
}

Uuid Prefab::base() const {
    Uuid u;
    if (entities.size() > 0)
        if (const Value* i = entities[0]["components"].find(kInstanceKey); i && i->is_object()) (void)read_uuid((*i)["prefab"], u);
    return u;
}

std::vector<Uuid> Prefab::dependencies() const {
    std::vector<Uuid> out;
    for (std::size_t i = 0; i < entities.size(); ++i) {
        Uuid u;
        if (const Value* v = entities[i]["components"].find(kInstanceKey); v && v->is_object() && read_uuid((*v)["prefab"], u) &&
                                                                        std::find(out.begin(), out.end(), u) == out.end())
            out.push_back(u);
    }
    return out;
}

bool Prefab::has_links() const {
    for (std::size_t i = 0; i < entities.size(); ++i)
        if (has_component(entities[i], kInstanceKey) || has_component(entities[i], kPartKey)) return true;
    return false;
}

namespace {
// Version 2 only allows PrefabInstance/PrefabPart inside the content; version 1 data is valid
// version 2 data, so the step changes nothing and is not reported as a migration.
constexpr const char* kVersion2Step = "version 2: nested prefab instances and variants (version 1 data is unchanged)";
} // namespace

const migration::Format& prefab_format() {
    static const migration::Format format("gamut.prefab", kPrefabFormatVersion,
                                          {migration::Step{1, kVersion2Step, [](Value&) -> Status { return {}; }}});
    return format;
}

Result<Prefab> parse_prefab(const Value& source) {
    if (!source.is_object() || source["format"].as_string_or("") != "gamut.prefab") return bad("not a Gamut prefab (format must be \"gamut.prefab\")");
    Value doc = source;
    auto report = prefab_format().upgrade(doc);
    if (!report) return std::move(report).error();
    const Value& entities = doc["entities"];
    if (!entities.is_array() || entities.size() == 0) return bad("prefab has no entities");
    std::unordered_set<Uuid, UuidHash> seen;
    for (std::size_t i = 0; i < entities.size(); ++i) {
        const Value& e = entities[i];
        Uuid id;
        if (!e.is_object() || !read_uuid(e["uuid"], id) || id.is_nil()) return bad(std::format("prefab entity {} has no valid uuid", i));
        if (!seen.insert(id).second) return bad(std::format("prefab entity {} repeats uuid {}", i, id.to_string()));
        const Value* pv = e.find("parent");
        const bool has_parent = pv && !pv->is_null();
        if (i == 0 && has_parent) return bad("the first prefab entity (the root) must not have a parent");
        if (i > 0) {
            Uuid pid;
            if (!has_parent || !read_uuid(*pv, pid) || !seen.contains(pid))
                return bad(std::format("prefab entity '{}' must have a parent defined before it (a prefab has one root)",
                                       e["name"].as_string_or(id.to_string())));
        }
        if (const Value* c = e.find("components"); c && !c->is_null() && !c->is_object())
            return bad(std::format("prefab entity '{}': components must be an object", e["name"].as_string_or(id.to_string())));
    }
    Prefab p;
    p.name = doc["name"].as_string_or(entities[0]["name"].as_string_or("Prefab"));
    p.entities = entities;
    p.migrations = report->applied;
    std::erase_if(p.migrations, [](const std::string& n) { return n.ends_with(kVersion2Step); });
    for (std::size_t i = 0; i < p.entities.size(); ++i) {
        const Value& e = p.entities[i];
        Value c = e["components"];
        if (!c.is_object()) continue;
        const std::size_t before = p.migrations.size();
        if (auto st = migrate_components(c, p.migrations); !st)
            return bad(std::format("prefab entity '{}': {}", e["name"].as_string_or(""), st.error().message));
        if (p.migrations.size() != before) p.entities.as_array()[i].set("components", std::move(c));
    }
    return p;
}

Result<Prefab> load_prefab_file(const std::filesystem::path& path) {
    auto text = fs::read_with_recovery(path, json::document_validator("gamut.prefab"), fs::kDefaultHistory, 64u << 20);
    if (!text) return std::move(text).error();
    auto doc = json::parse(text->bytes);
    if (!doc) return make_error(ErrorCode::ParseError, std::format("{}: {}", path.string(), doc.error().message));
    auto p = parse_prefab(*doc);
    if (!p) return make_error(ErrorCode::ParseError, std::format("{}: {}", path.string(), p.error().message));
    return p;
}

Value prefab_to_json(const Prefab& prefab) {
    Value doc = Value::object();
    doc.set("format", "gamut.prefab");
    doc.set("version", prefab.has_links() ? kPrefabFormatVersion : 1); // unchanged files stay version 1
    doc.set("name", prefab.name);
    doc.set("entities", prefab.entities);
    return doc;
}

Status save_prefab_file(const Prefab& prefab, const std::filesystem::path& path) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    if (!prefab.migrations.empty()) GAMUT_TRY_STATUS(fs::keep_premigration_copy(path));
    return fs::write_safely(path, json::stringify(prefab_to_json(prefab)) + "\n",
                            {.validate = json::document_validator("gamut.prefab")});
}

// ---- instances ---------------------------------------------------------------------------------

Uuid derive_part_uuid(const Uuid& root, const Uuid& part) noexcept {
    std::array<std::uint8_t, 32> bytes{};
    std::memcpy(bytes.data(), &root.hi, 8);
    std::memcpy(bytes.data() + 8, &root.lo, 8);
    std::memcpy(bytes.data() + 16, &part.hi, 8);
    std::memcpy(bytes.data() + 24, &part.lo, 8);
    Uuid u;
    u.hi = fnv1a64(bytes, 0x6a09e667f3bcc909ull);
    u.lo = fnv1a64(bytes, 0xbb67ae8584caa73bull);
    // RFC 9562 version 8 (custom) and variant bits, so derived ids look like ordinary UUIDs.
    u.hi = (u.hi & ~0xF000ull) | 0x8000ull;
    u.lo = (u.lo & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;
    return u;
}

Prefab make_prefab(const Scene& scene, Entity root) { return build(scene, root, scene.uuid(root), nullptr); }

void link_as_instance(Scene& scene, Entity root, const Uuid& prefab_asset) {
    auto& w = scene.world();
    std::vector<Entity> order;
    collect(scene, root, order);
    // Decide everything first: instance_root() depends on the components being changed.
    std::vector<std::optional<PrefabPart>> mark(order.size());
    for (std::size_t i = 1; i < order.size(); ++i) {
        const Entity x = order[i];
        const Uuid own = scene.uuid(x);
        if (const PrefabInstance* inst = w.get<PrefabInstance>(x)) {
            mark[i] = PrefabPart{own, inst->prefab}; // a nested instance becomes a nested part
        } else if (const PrefabPart* part = w.get<PrefabPart>(x)) {
            const Entity owner = instance_root(scene, x);
            if (owner == root) continue; // already a part of this instance
            mark[i] = PrefabPart{own, (!owner.is_null() && scene.is_descendant(owner, root)) ? part->prefab : Uuid{}};
        } else {
            mark[i] = PrefabPart{own, {}};
        }
    }
    for (std::size_t i = 1; i < order.size(); ++i) {
        if (!mark[i]) continue;
        w.remove<PrefabInstance>(order[i]);
        w.remove<PrefabPart>(order[i]);
        w.add<PrefabPart>(order[i], *mark[i]);
    }
    w.remove<PrefabPart>(root);
    w.add<PrefabInstance>(root, PrefabInstance{prefab_asset, {}, {}});
}

Result<Entity> instantiate(Scene& scene, const Prefab& prefab, const Uuid& prefab_asset, const InstantiateOptions& options) {
    const Uuid local_root = prefab.root();
    if (local_root.is_nil()) return bad("prefab has no root");
    const Uuid root_uuid = options.uuid.is_nil() ? Uuid::generate() : options.uuid;
    std::unordered_map<std::string, std::string> map;
    for (std::size_t i = 0; i < prefab.entities.size(); ++i) {
        Uuid local;
        if (!read_uuid(prefab.entities[i]["uuid"], local)) return bad("prefab entity without uuid");
        const Uuid id = i == 0 ? root_uuid : derive_part_uuid(root_uuid, local);
        if (!scene.find(id).is_null()) return make_error(ErrorCode::InvalidArgument, std::format("an entity with uuid {} already exists", id.to_string()));
        map.emplace(local.to_string(), id.to_string());
    }
    if (!options.parent.is_null() && !scene.world().alive(options.parent)) return make_error(ErrorCode::InvalidArgument, "instantiate: parent is not alive");
    Entity result = kNullEntity;
    for (std::size_t i = 0; i < prefab.entities.size(); ++i) {
        Value s = prefab.entities[i];
        const std::string local = s["uuid"].as_string();
        Value comps = s["components"].is_object() ? s["components"] : Value::object();
        const Uuid nested = linked_asset(comps);
        erase_key(comps, kInstanceKey);
        erase_key(comps, kPartKey);
        remap_strings(comps, map);
        for (const char* key : {"uuid", "parent", "next"}) {
            if (const Value* v = s.find(key); v && v->is_string()) {
                if (const auto it = map.find(v->as_string()); it != map.end()) s.set(key, it->second);
            }
        }
        if (i == 0) {
            erase_key(s, "next");
            if (options.parent.is_null()) erase_key(s, "parent");
            else s.set("parent", scene.uuid(options.parent).to_string());
            if (!options.name.empty()) s.set("name", options.name);
            if (options.position) {
                Value t = comps["Transform"].is_object() ? comps["Transform"] : Value::object();
                t.set("position", to_json(*options.position));
                comps.set("Transform", std::move(t));
            }
            comps.set(kInstanceKey, instance_json(PrefabInstance{prefab_asset, {}, {}}));
        } else {
            Uuid src;
            (void)Uuid::parse(local, src);
            comps.set(kPartKey, part_json(PrefabPart{src, nested}));
        }
        s.set("components", std::move(comps));
        auto e = scene.restore_entity(s);
        if (!e) {
            if (!result.is_null()) scene.destroy(result);
            return std::move(e).error();
        }
        if (i == 0) result = *e;
    }
    return result;
}

Entity instance_root(const Scene& scene, Entity e) {
    const auto& w = scene.world();
    if (!w.alive(e)) return kNullEntity;
    if (w.has<PrefabInstance>(e)) return e;
    if (!w.has<PrefabPart>(e)) return kNullEntity;
    for (Entity p = scene.parent(e); !p.is_null(); p = scene.parent(p)) {
        if (w.has<PrefabInstance>(p)) return p;
    }
    return kNullEntity;
}

Uuid part_source(const Scene& scene, Entity e, const Prefab& prefab) {
    const auto& w = scene.world();
    if (instance_root(scene, e).is_null()) return {};
    if (w.has<PrefabInstance>(e)) return prefab.root();
    return w.get<PrefabPart>(e)->source;
}

bool mark_override(Scene& scene, Entity e, std::string_view component, const Prefab& prefab, std::string_view field) {
    if (component == kInstanceKey || component == kPartKey) return false;
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return false;
    if (e == root && (component == "Transform" || component == "name")) return false; // always the instance's
    if (component == "name") field = {};
    const Uuid src = part_source(scene, e, prefab);
    auto& list = scene.world().get<PrefabInstance>(root)->overrides;
    const auto same = [&](const PrefabOverride& x) { return x.part == src && x.component == component; };
    for (const auto& x : list)
        if (same(x) && covers(x.field, field)) return false; // already covered
    // The whole component, or a whole array, now decides its fields or elements.
    std::erase_if(list, [&](const PrefabOverride& x) { return same(x) && covers(field, x.field); });
    list.push_back({src, std::string(component), std::string(field)});
    return true;
}

std::vector<std::pair<std::string, std::string>> override_changes(const Value& before, const Value& after) {
    std::vector<std::pair<std::string, std::string>> changed;
    if (!(after["name"] == before["name"])) changed.emplace_back("name", std::string{});
    const Value& oc = before["components"];
    const Value& nc = after["components"];
    const auto fields_changed = [&](const std::string& k, const Value& was, const Value& is) {
        const auto fields = changed_fields(was, is);
        if (!fields) {
            changed.emplace_back(k, std::string{});
            return;
        }
        for (const std::string& f : *fields) changed.emplace_back(k, f);
    };
    if (nc.is_object())
        for (const auto& [k, v] : nc.as_object()) {
            const Value* o = oc.is_object() ? oc.find(k) : nullptr;
            if (!o) changed.emplace_back(k, std::string{});
            else if (!(*o == v)) fields_changed(k, *o, v);
        }
    if (oc.is_object())
        for (const auto& kv : oc.as_object())
            if (!nc.is_object() || !nc.find(kv.first)) changed.emplace_back(kv.first, std::string{});
    return changed;
}

bool is_field_overridden(const Scene& scene, Entity e, std::string_view component, std::string_view field, const Prefab& prefab) {
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return false;
    const Uuid src = part_source(scene, e, prefab);
    for (const auto& x : scene.world().get<PrefabInstance>(root)->overrides)
        if (x.part == src && x.component == component && (covers(x.field, field) || (!field.empty() && covers(field, x.field))))
            return true; // the field itself, the whole component, or (for an array) one of its elements
    return false;
}

std::vector<std::string> overridden_fields(const Scene& scene, Entity e, std::string_view component, const Prefab& prefab) {
    std::vector<std::string> out;
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return out;
    const Uuid src = part_source(scene, e, prefab);
    for (const auto& x : scene.world().get<PrefabInstance>(root)->overrides) {
        if (x.part != src || x.component != component) continue;
        if (x.field.empty()) return {};
        out.push_back(x.field);
    }
    return out;
}

bool is_overridden(const Scene& scene, Entity e, std::string_view component, const Prefab& prefab) {
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return false;
    const Uuid src = part_source(scene, e, prefab);
    for (const auto& x : scene.world().get<PrefabInstance>(root)->overrides)
        if (x.part == src && x.component == component) return true;
    return false;
}

Status update_instance(Scene& scene, Entity root, const Prefab& prefab, bool keep_overrides) {
    auto& w = scene.world();
    const PrefabInstance* current = w.get<PrefabInstance>(root);
    if (!current) return make_error(ErrorCode::InvalidArgument, "update_instance: entity is not a prefab instance root");
    PrefabInstance inst = *current;
    if (!keep_overrides) {
        inst.overrides.clear();
        inst.removed.clear(); // revert brings deleted parts back
    }
    const Uuid local_root = prefab.root();
    if (local_root.is_nil()) return bad("prefab has no root");

    // Deleted parts (ADR-0478) and their prefab descendants are not created again. Content is
    // parents first, so one pass finds every descendant.
    std::unordered_set<Uuid, UuidHash> skipped;
    {
        std::unordered_set<Uuid, UuidHash> removed(inst.removed.begin(), inst.removed.end());
        removed.erase(local_root); // the root cannot be deleted from its own instance
        for (std::size_t i = 1; i < prefab.entities.size(); ++i) {
            Uuid local, parent;
            if (!read_uuid(prefab.entities[i]["uuid"], local)) continue;
            if (removed.contains(local) || (read_uuid(prefab.entities[i]["parent"], parent) && skipped.contains(parent)))
                skipped.insert(local);
        }
    }
    // Sibling links that point at a skipped entity skip to the next kept one.
    std::unordered_map<Uuid, Uuid, UuidHash> next_of;
    for (std::size_t i = 0; i < prefab.entities.size(); ++i) {
        Uuid local, next;
        if (read_uuid(prefab.entities[i]["uuid"], local) && read_uuid(prefab.entities[i]["next"], next)) next_of.emplace(local, next);
    }

    std::unordered_map<Uuid, Entity, UuidHash> parts;
    std::vector<Entity> all_parts;
    collect_parts(scene, root, parts, all_parts);

    // Instance uuids for every prefab entity.
    const Uuid root_uuid = scene.uuid(root);
    std::unordered_map<std::string, std::string> map;
    std::unordered_set<Uuid, UuidHash> locals;
    for (std::size_t i = 0; i < prefab.entities.size(); ++i) {
        Uuid local;
        if (!read_uuid(prefab.entities[i]["uuid"], local)) return bad("prefab entity without uuid");
        locals.insert(local);
        Uuid id;
        if (i == 0) id = root_uuid;
        else if (const auto it = parts.find(local); it != parts.end()) id = scene.uuid(it->second);
        else {
            id = derive_part_uuid(root_uuid, local);
            if (!scene.find(id).is_null()) id = Uuid::generate();
        }
        map.emplace(local.to_string(), id.to_string());
    }
    // Overrides of parts the prefab no longer has are dropped (a deleted inner entity), and so are
    // deletions of parts it no longer has.
    std::erase_if(inst.overrides, [&](const PrefabOverride& o) { return !locals.contains(o.part); });
    std::erase_if(inst.removed, [&](const Uuid& u) { return !locals.contains(u) || u == local_root; });

    // Values the instance keeps.
    struct Kept {
        PrefabOverride key;
        bool present{false};
        Value value;
    };
    std::vector<Kept> kept;
    for (const auto& o : inst.overrides) {
        const Entity e = o.part == local_root ? root : (parts.contains(o.part) ? parts.at(o.part) : kNullEntity);
        if (e.is_null()) continue;
        const Value snap = scene.save_entity(e);
        Kept k{o, false, {}};
        if (o.component == "name") {
            k.present = true;
            k.value = snap["name"];
        } else if (const Value* c = snap["components"].find(o.component)) {
            if (o.field.empty()) {
                k.present = true;
                k.value = *c;
            } else if (const Value* f = field_at(*c, o.field)) {
                k.present = true;
                k.value = *f;
            }
        }
        kept.push_back(std::move(k));
    }
    const Value root_snap = scene.save_entity(root);
    const Value root_transform = root_snap["components"]["Transform"];
    const Entity root_next = scene.next_sibling(root);
    const Entity root_parent = scene.parent(root);

    for (std::size_t i = 0; i < prefab.entities.size(); ++i) {
        Value s = prefab.entities[i];
        Uuid local;
        (void)read_uuid(s["uuid"], local);
        if (skipped.contains(local)) continue;
        if (Uuid next; read_uuid(s["next"], next) && skipped.contains(next)) {
            for (int guard = 0; skipped.contains(next) && guard < 1 << 20; ++guard) {
                const auto it = next_of.find(next);
                next = it == next_of.end() ? Uuid{} : it->second;
            }
            if (next.is_nil()) erase_key(s, "next");
            else s.set("next", next.to_string());
        }
        Value comps = s["components"].is_object() ? s["components"] : Value::object();
        const Uuid nested = linked_asset(comps);
        erase_key(comps, kInstanceKey);
        erase_key(comps, kPartKey);
        remap_strings(comps, map);
        for (const char* key : {"uuid", "parent", "next"}) {
            if (const Value* v = s.find(key); v && v->is_string()) {
                if (const auto it = map.find(v->as_string()); it != map.end()) s.set(key, it->second);
            }
        }
        if (i == 0) {
            if (root_parent.is_null()) erase_key(s, "parent");
            else s.set("parent", scene.uuid(root_parent).to_string());
            if (root_next.is_null()) erase_key(s, "next");
            else s.set("next", scene.uuid(root_next).to_string());
            s.set("name", root_snap["name"]);
            if (!root_transform.is_null()) comps.set("Transform", root_transform);
            comps.set(kInstanceKey, instance_json(inst));
        } else {
            comps.set(kPartKey, part_json(PrefabPart{local, nested}));
        }
        for (const Kept& k : kept) {
            if (k.key.part != local || !k.key.field.empty()) continue;
            if (k.key.component == "name") s.set("name", k.value);
            else if (k.present) comps.set(k.key.component, k.value);
            else erase_key(comps, k.key.component);
        }
        // Field overrides go on top of the prefab's current component (one the prefab no longer
        // has stays removed; a field the instance no longer has takes the prefab's value).
        for (const Kept& k : kept) {
            if (k.key.part != local || k.key.field.empty() || !k.present) continue;
            // An element (ADR-0482) the prefab's array no longer has is dropped with it.
            if (const Value* comp = comps.find(k.key.component); comp && comp->is_object()) {
                Value merged = *comp;
                if (set_field_at(merged, k.key.field, k.value)) comps.set(k.key.component, std::move(merged));
            }
        }
        s.set("components", std::move(comps));
        auto r = scene.restore_entity(s);
        if (!r) return std::move(r).error();
    }
    // Parts the prefab no longer has, and parts deleted from this instance.
    for (const Entity e : all_parts) {
        if (!w.alive(e)) continue;
        if (const PrefabPart* p = w.get<PrefabPart>(e); p && (!locals.contains(p->source) || skipped.contains(p->source)))
            scene.destroy(e);
    }
    return {};
}

bool mark_removed(Scene& scene, Entity e) {
    auto& w = scene.world();
    const Entity root = instance_root(scene, e);
    if (root.is_null() || root == e) return false;
    const PrefabPart* part = w.get<PrefabPart>(e);
    if (!part) return false;
    auto& list = w.get<PrefabInstance>(root)->removed;
    if (std::find(list.begin(), list.end(), part->source) != list.end()) return false;
    list.push_back(part->source);
    return true;
}

bool restore_removed(Scene& scene, Entity root, const Uuid& part) {
    PrefabInstance* inst = scene.world().alive(root) ? scene.world().get<PrefabInstance>(root) : nullptr;
    return inst && std::erase(inst->removed, part) > 0;
}

std::vector<RemovedPart> removed_parts(const Scene& scene, Entity root, const Prefab& prefab) {
    std::vector<RemovedPart> out;
    const PrefabInstance* inst = scene.world().alive(root) ? scene.world().get<PrefabInstance>(root) : nullptr;
    if (!inst || inst->removed.empty()) return out;
    const std::unordered_set<Uuid, UuidHash> removed(inst->removed.begin(), inst->removed.end());
    std::unordered_set<Uuid, UuidHash> covered; // deleted parts and their descendants
    for (std::size_t i = 1; i < prefab.entities.size(); ++i) {
        Uuid local, parent;
        if (!read_uuid(prefab.entities[i]["uuid"], local)) continue;
        const bool under = read_uuid(prefab.entities[i]["parent"], parent) && covered.contains(parent);
        if (under) covered.insert(local);
        else if (removed.contains(local)) {
            covered.insert(local);
            out.push_back({local, prefab.entities[i]["name"].as_string_or("Entity")});
        }
    }
    return out;
}

std::vector<Entity> find_instances(const Scene& scene, const Uuid& prefab_asset) {
    std::vector<Entity> order;
    for (const Entity r : scene.roots()) collect(scene, r, order);
    std::vector<Entity> out;
    for (const Entity e : order) {
        if (const PrefabInstance* p = scene.world().get<PrefabInstance>(e); p && (prefab_asset.is_nil() || p->prefab == prefab_asset))
            out.push_back(e);
    }
    return out;
}

Result<std::size_t> update_instances(Scene& scene, const Uuid& prefab_asset, const Prefab& prefab) {
    std::size_t n = 0;
    for (const Entity e : find_instances(scene, prefab_asset)) {
        if (!scene.world().alive(e)) continue; // removed as a part of an outer instance
        GAMUT_TRY_STATUS(update_instance(scene, e, prefab));
        ++n;
    }
    return n;
}

namespace {

// The prefab root keeps its previous placement, not the instance's.
void keep_previous_root_transform(Prefab& p, const Prefab& previous) {
    p.name = previous.name;
    if (previous.entities.size() > 0 && p.entities.size() > 0) {
        if (const Value* t = previous.entities[0]["components"].find("Transform")) {
            Value s = p.entities[0];
            set_component(s, "Transform", *t);
            p.entities.as_array()[0] = std::move(s);
        }
    }
}

// Resolves prefabs recursively with cycle detection; resolved prefabs are memoised per call.
struct Resolver {
    const PrefabLoader& load;
    PrefabResolveReport* report{nullptr};
    std::vector<std::pair<Uuid, std::string>> stack; // assets being resolved, outermost first
    std::unordered_map<Uuid, Prefab, UuidHash> done;
    std::unordered_set<Uuid, UuidHash> missing;

    Error cycle(const Uuid& asset, const std::string& name) const {
        std::string chain;
        bool on = false;
        for (const auto& [id, n] : stack) {
            if (id == asset) on = true;
            if (on) chain += n + " -> ";
        }
        chain += name;
        return make_error(ErrorCode::InvalidArgument, std::format("prefab reference cycle: {} (a prefab cannot contain itself)", chain));
    }

    // Resolved prefab of `asset`; nullptr (and a report entry) when it cannot be loaded.
    Result<const Prefab*> get(const Uuid& asset, const std::string& from) {
        for (const auto& [id, n] : stack)
            if (id == asset) {
                auto raw = load ? load(asset) : Result<Prefab>(make_error(ErrorCode::NotFound, ""));
                return cycle(asset, raw ? raw->name : asset.to_string());
            }
        if (const auto it = done.find(asset); it != done.end()) return &it->second;
        if (missing.contains(asset)) return static_cast<const Prefab*>(nullptr);
        auto raw = load ? load(asset) : Result<Prefab>(make_error(ErrorCode::NotFound, "no prefab loader"));
        if (!raw) {
            missing.insert(asset);
            if (report) {
                report->missing.push_back(asset);
                report->problems.push_back(std::format("{}: references prefab {} that cannot be loaded ({})", from,
                                                       asset.to_string(), raw.error().message));
            }
            return static_cast<const Prefab*>(nullptr);
        }
        auto r = resolve(*raw, asset);
        if (!r) return std::move(r).error();
        return &done.emplace(asset, std::move(*r)).first->second;
    }

    // Brings every nested instance of the scene copy `tmp` (content of `p`) up to date.
    Status refresh(Scene& tmp, const Prefab& p, std::vector<Uuid>* roots_out = nullptr) {
        std::vector<Uuid> roots;
        for (std::size_t i = 0; i < p.entities.size(); ++i) {
            Uuid u;
            if (has_component(p.entities[i], kInstanceKey) && read_uuid(p.entities[i]["uuid"], u)) roots.push_back(u);
        }
        for (const Uuid& u : roots) {
            const Entity e = tmp.find(u);
            if (e.is_null()) continue; // removed with a part of another nested instance
            const PrefabInstance* inst = tmp.world().get<PrefabInstance>(e);
            if (!inst || inst->prefab.is_nil()) continue;
            auto inner = get(inst->prefab, p.name);
            if (!inner) return std::move(inner).error();
            if (!*inner) continue; // missing: keep the cached content
            GAMUT_TRY_STATUS(update_instance(tmp, e, **inner, /*keep_overrides=*/true));
        }
        if (roots_out) *roots_out = std::move(roots);
        return {};
    }

    Result<Prefab> resolve(const Prefab& p, const Uuid& self) {
        if (!p.has_links()) return p;
        if (!self.is_nil()) stack.emplace_back(self, p.name);
        Scene tmp;
        Status st = tmp.restore_subtree(p.entities);
        if (st) st = refresh(tmp, p);
        if (!self.is_nil()) stack.pop_back();
        if (!st) return std::move(st).error();
        Prefab out = p;
        const Entity root = tmp.find(p.root());
        if (root.is_null()) return bad("prefab has no root");
        out.entities = tmp.save_subtree(root);
        return out;
    }
};

// The whole-component override of `component` on `part`.
std::vector<PrefabOverride>::iterator find_override(std::vector<PrefabOverride>& list, const Uuid& part, std::string_view component) {
    return std::find_if(list.begin(), list.end(),
                        [&](const PrefabOverride& o) { return o.part == part && o.component == component && o.field.empty(); });
}

// Drops every override of `component` on `part`, whole and per field; true when one was dropped.
bool erase_overrides(std::vector<PrefabOverride>& list, const Uuid& part, std::string_view component) {
    return std::erase_if(list, [&](const PrefabOverride& o) { return o.part == part && o.component == component; }) > 0;
}

// Edits the PrefabInstance of content entity `at`.
template <typename F>
Status edit_instance(Prefab& p, std::size_t at, F&& f) {
    Value s = p.entities[at];
    PrefabInstance inst;
    GAMUT_TRY_STATUS(read_instance(s["components"][kInstanceKey], inst));
    f(inst);
    set_component(s, kInstanceKey, instance_json(inst));
    p.entities.as_array()[at] = std::move(s);
    return {};
}

bool contains_any_string(const Value& v, const std::unordered_set<std::string>& set) {
    if (v.is_string()) return set.contains(v.as_string());
    if (v.is_array()) {
        for (const Value& x : v.as_array())
            if (contains_any_string(x, set)) return true;
    } else if (v.is_object()) {
        for (const auto& [k, x] : v.as_object())
            if (contains_any_string(x, set)) return true;
    }
    return false;
}

} // namespace

Result<Prefab> resolve_prefab(const Prefab& prefab, const PrefabLoader& load, const Uuid& self, PrefabResolveReport* report) {
    Resolver r{load, report};
    return r.resolve(prefab, self);
}

Result<Prefab> load_resolved_prefab(const Uuid& asset, const PrefabLoader& load, PrefabResolveReport* report) {
    if (!load) return make_error(ErrorCode::InvalidArgument, "no prefab loader");
    auto raw = load(asset);
    if (!raw) return std::move(raw).error();
    return resolve_prefab(*raw, load, asset, report);
}

Result<bool> prefab_depends_on(const Uuid& prefab_asset, const Uuid& dependency, const PrefabLoader& load) {
    std::unordered_set<Uuid, UuidHash> seen{prefab_asset};
    std::vector<Uuid> todo{prefab_asset};
    while (!todo.empty()) {
        const Uuid a = todo.back();
        todo.pop_back();
        auto p = load(a);
        if (!p) {
            if (a == prefab_asset) return std::move(p).error();
            continue;
        }
        for (const Uuid& d : p->dependencies()) {
            if (d == dependency) return true;
            if (seen.insert(d).second) todo.push_back(d);
        }
    }
    return false;
}

Result<Prefab> make_variant(const Prefab& base, const Uuid& base_asset, std::string name) {
    if (base_asset.is_nil()) return make_error(ErrorCode::InvalidArgument, "make_variant: the base prefab needs an asset UUID");
    Scene tmp;
    auto root = instantiate(tmp, base, base_asset, {.uuid = Uuid::generate()});
    if (!root) return std::move(root).error();
    Prefab v;
    v.name = name.empty() ? base.name + " Variant" : std::move(name);
    v.entities = tmp.save_subtree(*root);
    return v;
}

Status detect_nested_overrides(Prefab& prefab, const PrefabLoader& load, const Uuid& self) {
    if (!prefab.has_links()) return {};
    Resolver res{load, nullptr};
    if (!self.is_nil()) res.stack.emplace_back(self, prefab.name);
    Scene actual, expected;
    GAMUT_TRY_STATUS(actual.restore_subtree(prefab.entities));
    GAMUT_TRY_STATUS(expected.restore_subtree(prefab.entities));
    std::vector<Uuid> roots;
    GAMUT_TRY_STATUS(res.refresh(expected, prefab, &roots)); // also rejects cycles
    for (const Uuid& u : roots) {
        const Entity a = actual.find(u);
        PrefabInstance* inst = a.is_null() ? nullptr : actual.world().get<PrefabInstance>(a);
        if (!inst) continue;
        auto inner = res.get(inst->prefab, prefab.name);
        if (!inner) return std::move(inner).error();
        if (!*inner) continue; // missing prefab: nothing to compare with
        std::unordered_map<Uuid, Entity, UuidHash> parts;
        std::vector<Entity> members{a};
        collect_parts(actual, a, parts, members);
        std::vector<PrefabOverride> overrides = inst->overrides;
        const auto add = [&](const Uuid& part, std::string_view comp) {
            if (find_override(overrides, part, comp) != overrides.end()) return;
            erase_overrides(overrides, part, comp); // the whole component now differs
            overrides.push_back({part, std::string(comp)});
        };
        // Both sides have the component: only the fields that differ are overridden (ADR-0292).
        const auto add_fields = [&](const Uuid& part, std::string_view comp, const Value& va, const Value& vb) {
            const auto fields = changed_fields(vb, va); // from what resolving gives to the content
            if (!fields) return add(part, comp); // a field came or went: not a field-level edit
            for (const std::string& f : *fields) {
                if (std::any_of(overrides.begin(), overrides.end(), [&](const PrefabOverride& o) {
                        return o.part == part && o.component == comp && covers(o.field, f);
                    }))
                    continue;
                std::erase_if(overrides, [&](const PrefabOverride& o) { return o.part == part && o.component == comp && covers(f, o.field); });
                overrides.push_back({part, std::string(comp), f});
            }
        };
        for (const Entity x : members) {
            const Entity y = expected.find(actual.uuid(x));
            if (y.is_null()) continue;
            const Uuid src = x == a ? (*inner)->root() : actual.world().get<PrefabPart>(x)->source;
            const Value sa = actual.save_entity(x);
            const Value sb = expected.save_entity(y);
            if (x != a && !(sa["name"] == sb["name"])) add(src, "name");
            std::vector<std::string> keys;
            for (const Value* c : {&sa["components"], &sb["components"]})
                if (c->is_object())
                    for (const auto& [k, v] : c->as_object())
                        if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
            for (const std::string& k : keys) {
                if (k == kInstanceKey || k == kPartKey || (x == a && k == "Transform")) continue;
                const Value* va = sa["components"].find(k);
                const Value* vb = sb["components"].find(k);
                if ((va == nullptr) != (vb == nullptr)) add(src, k);
                else if (va && !(*va == *vb)) add_fields(src, k, *va, *vb);
            }
        }
        inst->overrides = std::move(overrides);
        // Parts resolving would create that the content no longer has were deleted on purpose
        // (ADR-0478): record the topmost ones so the next resolve keeps them deleted.
        if (const Entity b = expected.find(u); !b.is_null()) {
            std::unordered_map<Uuid, Entity, UuidHash> want;
            std::vector<Entity> want_all;
            collect_parts(expected, b, want, want_all);
            for (const Entity y : want_all) {
                if (!actual.find(expected.uuid(y)).is_null()) continue;
                const Entity py = expected.parent(y);
                if (py != b && !py.is_null() && expected.world().has<PrefabPart>(py) && actual.find(expected.uuid(py)).is_null())
                    continue; // deleted with its parent
                const Uuid src = expected.world().get<PrefabPart>(y)->source;
                if (std::find(inst->removed.begin(), inst->removed.end(), src) == inst->removed.end()) inst->removed.push_back(src);
            }
        }
    }
    const Entity root = actual.find(prefab.root());
    if (root.is_null()) return bad("prefab has no root");
    prefab.entities = actual.save_subtree(root);
    return {};
}

Prefab apply_instance(Scene& scene, Entity root, const Prefab& previous) {
    Prefab p = build(scene, root, previous.root(), &previous);
    keep_previous_root_transform(p, previous);
    const Uuid asset = scene.world().get<PrefabInstance>(root) ? scene.world().get<PrefabInstance>(root)->prefab : Uuid{};
    link_as_instance(scene, root, asset);
    return p;
}

Result<Prefab> apply_instance(Scene& scene, Entity root, const Prefab& previous, const Uuid& asset, const PrefabLoader& load) {
    if (!scene.world().has<PrefabInstance>(root)) return make_error(ErrorCode::InvalidArgument, "apply_instance: entity is not a prefab instance root");
    Prefab p = build(scene, root, previous.root(), &previous);
    keep_previous_root_transform(p, previous);
    GAMUT_TRY_STATUS(detect_nested_overrides(p, load, asset));
    link_as_instance(scene, root, asset);
    return p;
}

void unpack_instance(Scene& scene, Entity root, const Prefab& prefab, const PrefabLoader* load) {
    auto& w = scene.world();
    const PrefabInstance* current = w.get<PrefabInstance>(root);
    if (!current) return;
    const PrefabInstance old = *current;
    const Content c(prefab.entities);
    std::unordered_map<Uuid, Entity, UuidHash> parts;
    std::vector<Entity> all;
    collect_parts(scene, root, parts, all);
    parts.emplace(prefab.root(), root);

    // New marks, decided before anything changes.
    struct Mark {
        Entity e;
        std::optional<PrefabInstance> inst;
        std::optional<PrefabPart> part;
    };
    std::vector<Mark> marks;
    std::unordered_map<Entity, Uuid, ecs::EntityHash> new_roots; // entity -> prefab it is now an instance of
    all.insert(all.begin(), root);
    for (const Entity x : all) {
        Mark m{x, {}, {}};
        const Uuid src = x == root ? prefab.root() : w.get<PrefabPart>(x)->source;
        if (const std::size_t at = c.find(src); at != Content::npos) {
            if (c.is_instance(at)) {
                PrefabInstance pi;
                if (read_instance(c.comps(at)[kInstanceKey], pi)) {
                    new_roots.emplace(x, pi.prefab);
                    m.inst = std::move(pi);
                }
            } else if (const Value* pv = c.comps(at).find(kPartKey); pv && x != root) {
                PrefabPart pp;
                if (read_part(*pv, pp)) m.part = pp;
            }
        }
        marks.push_back(std::move(m));
    }
    // Scene overrides on parts of nested instances move to those instances.
    std::unordered_map<Uuid, Uuid, UuidHash> inner_roots; // prefab -> its root uuid
    const auto inner_root = [&](const Uuid& asset) -> Uuid {
        if (const auto it = inner_roots.find(asset); it != inner_roots.end()) return it->second;
        Uuid r;
        if (load && *load)
            if (auto p = load_resolved_prefab(asset, *load)) r = p->root();
        inner_roots.emplace(asset, r);
        return r;
    };
    std::vector<std::pair<Entity, PrefabOverride>> moved;
    for (const PrefabOverride& o : old.overrides) {
        const auto it = parts.find(o.part);
        if (it == parts.end()) continue;
        Entity owner = it->second;
        while (!owner.is_null() && !new_roots.contains(owner) && owner != root) owner = scene.parent(owner);
        if (owner.is_null() || !new_roots.contains(owner)) continue;
        Uuid key;
        if (owner == it->second) key = inner_root(new_roots.at(owner));
        else
            for (const Mark& m : marks)
                if (m.e == it->second && m.part) key = m.part->source;
        if (!key.is_nil()) moved.emplace_back(owner, PrefabOverride{key, o.component, o.field});
    }
    // Deleted parts of nested instances become deletions of those instances (their own keys);
    // deletions at the unpacked level are now simply absent entities.
    std::vector<std::pair<Entity, Uuid>> moved_removed;
    for (const Uuid& r : old.removed) {
        const std::size_t at = c.find(r);
        if (at == Content::npos) continue;
        const std::size_t n = c.nested_root(at);
        if (n == Content::npos || n == at) continue;
        Uuid nested_local;
        if (!read_uuid(c.entities[n]["uuid"], nested_local)) continue;
        const auto it = parts.find(nested_local);
        if (it == parts.end() || !new_roots.contains(it->second)) continue;
        PrefabPart pp;
        if (const Value* pv = c.comps(at).find(kPartKey); pv && read_part(*pv, pp)) moved_removed.emplace_back(it->second, pp.source);
    }
    for (Mark& m : marks) {
        w.remove<PrefabInstance>(m.e);
        w.remove<PrefabPart>(m.e);
        if (m.inst) w.add<PrefabInstance>(m.e, std::move(*m.inst));
        else if (m.part) w.add<PrefabPart>(m.e, *m.part);
    }
    for (auto& [owner, o] : moved) {
        auto* inst = w.get<PrefabInstance>(owner);
        if (inst && std::find(inst->overrides.begin(), inst->overrides.end(), o) == inst->overrides.end())
            inst->overrides.push_back(std::move(o));
    }
    for (const auto& [owner, part] : moved_removed) {
        auto* inst = w.get<PrefabInstance>(owner);
        if (inst && std::find(inst->removed.begin(), inst->removed.end(), part) == inst->removed.end()) inst->removed.push_back(part);
    }
}

Result<std::vector<PrefabLevel>> prefab_levels(const Scene& scene, Entity e, const PrefabLoader& load) {
    std::vector<PrefabLevel> levels;
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return levels;
    Resolver res{load, nullptr};
    Uuid asset = scene.world().get<PrefabInstance>(root)->prefab;
    auto first = res.get(asset, "scene");
    if (!first) return std::move(first).error();
    if (!*first) return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
    Uuid local = e == root ? (*first)->root() : scene.world().get<PrefabPart>(e)->source;
    for (int depth = 0; depth < 64; ++depth) {
        auto got = res.get(asset, levels.empty() ? std::string("scene") : levels.back().name);
        if (!got) return std::move(got).error();
        if (!*got) break; // missing inner prefab: stop at the last level that loads
        const Prefab& p = **got;
        PrefabLevel level{asset, p.name, local, {}};
        const Content c(p.entities);
        const std::size_t at = c.find(local);
        if (at == Content::npos) {
            levels.push_back(std::move(level));
            break;
        }
        const std::size_t n = c.nested_root(at);
        if (n == Content::npos) {
            levels.push_back(std::move(level));
            break;
        }
        PrefabInstance pi;
        if (!read_instance(c.comps(n)[kInstanceKey], pi)) {
            levels.push_back(std::move(level));
            break;
        }
        Uuid next_local;
        if (n == at) {
            auto inner = res.get(pi.prefab, p.name);
            if (!inner) return std::move(inner).error();
            if (*inner) next_local = (*inner)->root();
        } else {
            PrefabPart pp;
            if (const Value* pv = c.comps(at).find(kPartKey); pv && read_part(*pv, pp)) next_local = pp.source;
        }
        if (next_local.is_nil()) {
            levels.push_back(std::move(level));
            break;
        }
        for (const auto& o : pi.overrides)
            if (o.part == next_local && std::find(level.overrides.begin(), level.overrides.end(), o.component) == level.overrides.end())
                level.overrides.push_back(o.component);
        levels.push_back(std::move(level));
        asset = pi.prefab;
        local = next_local;
    }
    return levels;
}

bool remove_override(Scene& scene, Entity e, std::string_view component, const Prefab& prefab, std::string_view field) {
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return false;
    const Uuid src = part_source(scene, e, prefab);
    auto& list = scene.world().get<PrefabInstance>(root)->overrides;
    if (field.empty()) return erase_overrides(list, src, component);
    // A whole array's revert takes its element overrides with it (ADR-0482).
    return std::erase_if(list, [&](const PrefabOverride& o) { return o.part == src && o.component == component && covers(field, o.field); }) > 0;
}

Result<std::vector<PrefabEdit>> apply_override(Scene& scene, Entity e, std::string_view component, std::size_t level,
                                               const PrefabLoader& load, std::string_view field) {
    const Entity root = instance_root(scene, e);
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "apply_override: entity is not part of a prefab instance");
    if (e == root && (component == "Transform" || component == "name"))
        return make_error(ErrorCode::InvalidArgument, "the instance root's placement and name belong to the instance");
    if (component == kInstanceKey || component == kPartKey) return make_error(ErrorCode::InvalidArgument, "not an overridable component");
    auto levels = prefab_levels(scene, e, load);
    if (!levels) return std::move(levels).error();
    if (level >= levels->size()) return make_error(ErrorCode::InvalidArgument, std::format("apply_override: no prefab level {}", level));

    // The value, with references to entities of the instance turned into level-0 local uuids.
    const Value snap = scene.save_entity(e);
    const bool is_name = component == "name";
    const Value* found = is_name ? &snap["name"] : snap["components"].find(component);
    // A field apply (ADR-0299) writes one top-level field of the component and leaves the others
    // (and their overrides) as they are.
    const bool one_field = !field.empty() && !is_name;
    if (one_field && !(found && field_at(*found, field)))
        return make_error(ErrorCode::InvalidArgument, std::format("apply_override: {} has no field '{}'", component, field));
    const Value whole = found ? *found : Value();
    Value value = one_field ? *field_at(*found, field) : whole;
    const std::string field_name(parse_field(field).name);
    std::unordered_map<std::string, std::string> map;
    std::unordered_set<std::string> instance_ids;
    {
        std::vector<Entity> members;
        collect(scene, root, members);
        Resolver res{load, nullptr};
        auto top = res.get((*levels)[0].asset, "scene");
        const Uuid top_root = top && *top ? (*top)->root() : Uuid{};
        for (const Entity x : members) {
            if (instance_root(scene, x) != root) continue;
            const Uuid local = x == root ? top_root : scene.world().get<PrefabPart>(x)->source;
            map.emplace(scene.uuid(x).to_string(), local.to_string());
            instance_ids.insert(scene.uuid(x).to_string());
        }
    }
    if (found && !is_name) {
        if (level > 0 && contains_any_string(value, instance_ids))
            return make_error(ErrorCode::InvalidArgument,
                              std::format("{} references other entities; apply it to the outermost prefab ('{}') instead", component,
                                          (*levels)[0].name));
        remap_strings(value, map);
    }

    std::vector<PrefabEdit> edits;
    Resolver res{load, nullptr};
    for (std::size_t j = 0; j <= level; ++j) {
        const PrefabLevel& lv = (*levels)[j];
        auto got = res.get(lv.asset, "scene");
        if (!got) return std::move(got).error();
        if (!*got) return make_error(ErrorCode::NotFound, "prefab " + lv.asset.to_string() + " cannot be loaded");
        Prefab p = **got;
        const Content c(p.entities);
        const std::size_t at = c.find(lv.local);
        if (at == Content::npos) return make_error(ErrorCode::NotFound, std::format("entity not found in prefab '{}'", lv.name));
        {
            Value s = p.entities[at];
            if (is_name) s.set("name", found ? *found : Value("Entity"));
            else if (one_field) {
                const Value* have = s["components"].find(component);
                Value comp = have && have->is_object() ? *have : whole; // a level without it gets all of it
                if (!(have && have->is_object())) remap_strings(comp, map);
                if (!set_field_at(comp, field, value)) {
                    // This level's array lacks the element: it takes the instance's whole array.
                    Value arr = *found->find(field_name);
                    remap_strings(arr, map);
                    comp.set(field_name, std::move(arr));
                }
                set_component(s, component, std::move(comp));
            } else if (found) set_component(s, component, value);
            else erase_component(s, component);
            p.entities.as_array()[at] = std::move(s);
        }
        if (j + 1 < levels->size()) {
            const std::size_t n = c.nested_root(at);
            const Uuid next = (*levels)[j + 1].local;
            if (n != Content::npos) {
                GAMUT_TRY_STATUS(edit_instance(p, n, [&](PrefabInstance& inst) {
                    if (one_field) {
                        const auto same = [&](const PrefabOverride& o) {
                            return o.part == next && o.component == component && o.field == field;
                        };
                        const auto covered = [&](const PrefabOverride& o) {
                            return o.part == next && o.component == component && covers(o.field, field);
                        };
                        if (j < level) std::erase_if(inst.overrides, same);
                        else if (std::none_of(inst.overrides.begin(), inst.overrides.end(), covered))
                            inst.overrides.push_back({next, std::string(component), std::string(field)});
                        return;
                    }
                    if (j < level) {
                        erase_overrides(inst.overrides, next, component); // the inner value shows through
                    } else if (find_override(inst.overrides, next, component) == inst.overrides.end()) {
                        erase_overrides(inst.overrides, next, component);
                        inst.overrides.push_back({next, std::string(component)}); // this level now decides
                    }
                }));
            }
        }
        edits.push_back({lv.asset, std::move(p)});
    }
    auto& list = scene.world().get<PrefabInstance>(root)->overrides;
    if (one_field)
        std::erase_if(list, [&](const PrefabOverride& o) {
            return o.part == (*levels)[0].local && o.component == component && covers(field, o.field);
        });
    else erase_overrides(list, (*levels)[0].local, component);
    return edits;
}

} // namespace gamut::scene
