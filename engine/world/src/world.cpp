// SPDX-License-Identifier: Apache-2.0
#include "gamut/world/world.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace gamut::world {

using json::Value;

namespace {
Error bad(std::string m) { return make_error(ErrorCode::ParseError, "world: " + std::move(m)); }

Value aabb_to_json(const math::Aabb& b) {
    Value v = Value::object();
    v.set("min", scene::to_json(b.min));
    v.set("max", scene::to_json(b.max));
    return v;
}

bool read_uuid(const Value& v, Uuid& out) { return v.is_string() && Uuid::parse(v.as_string(), out); }

float distance_to(const math::Aabb& b, math::Vec3 p) noexcept {
    const math::Vec3 q = math::max(b.min, math::min(p, b.max));
    return math::length(p - q);
}
} // namespace

// --- Descriptor -------------------------------------------------------------------------------

const migration::Format& world_format() {
    static const migration::Format format("gamut.world", kWorldFormatVersion);
    return format;
}

Result<WorldDesc> parse_world(const Value& source) {
    if (source["format"].as_string_or("") != "gamut.world") return bad("not a gamut.world document");
    Value doc = source;
    if (auto report = world_format().upgrade(doc); !report) return std::move(report).error();
    WorldDesc w;
    w.name = doc["name"].as_string_or("World");
    w.load_radius = doc["load_radius"].as_float(w.load_radius);
    w.unload_margin = doc["unload_margin"].as_float(w.unload_margin);
    if (!(w.load_radius > 0.0f) || !std::isfinite(w.load_radius)) return bad("load_radius must be positive");
    if (!(w.unload_margin >= 0.0f) || !std::isfinite(w.unload_margin)) return bad("unload_margin must be zero or positive");
    w.hlod_radius = doc["hlod_radius"].as_float(0.0f);
    if (!(w.hlod_radius >= 0.0f) || !std::isfinite(w.hlod_radius)) return bad("hlod_radius must be zero or positive");
    const Value& cells = doc["cells"];
    if (!cells.is_array()) return bad("cells must be an array");
    std::unordered_set<Uuid, UuidHash> ids;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const Value& c = cells[i];
        CellDesc d;
        const std::string where = "cell " + std::to_string(i);
        if (!c.is_object() || !read_uuid(c["id"], d.id) || d.id.is_nil()) return bad(where + ": missing or invalid id");
        if (!ids.insert(d.id).second) return bad(where + ": duplicate id " + d.id.to_string());
        d.name = c["name"].as_string_or(d.id.to_string());
        d.scene = c["scene"].as_string_or("");
        if (d.scene.empty()) return bad(where + ": missing scene path");
        if (!fs::sanitize_relative(d.scene)) return bad(where + ": scene path must be relative to the project");
        const Value& b = c["bounds"];
        if (!b.is_object() || !scene::from_json(b["min"], d.bounds.min) || !scene::from_json(b["max"], d.bounds.max) ||
            !d.bounds.valid())
            return bad(where + ": invalid bounds");
        d.load_radius = c["load_radius"].as_float(0.0f);
        if (!(d.load_radius >= 0.0f) || !std::isfinite(d.load_radius)) return bad(where + ": load_radius must be zero or positive");
        d.hlod = c["hlod"].as_string_or("");
        if (!d.hlod.empty() && !fs::sanitize_relative(d.hlod)) return bad(where + ": hlod path must be relative to the project");
        d.hlod_radius = c["hlod_radius"].as_float(0.0f);
        if (!(d.hlod_radius >= 0.0f) || !std::isfinite(d.hlod_radius)) return bad(where + ": hlod_radius must be zero or positive");
        if (const Value& ls = c["layers"]; !ls.is_null()) {
            if (!ls.is_array()) return bad(where + ": layers must be an array of names");
            for (std::size_t j = 0; j < ls.size(); ++j) {
                if (!ls[j].is_string() || ls[j].as_string().empty()) return bad(where + ": layer names must be non-empty strings");
                if (std::find(d.layers.begin(), d.layers.end(), ls[j].as_string()) == d.layers.end())
                    d.layers.push_back(ls[j].as_string());
            }
        }
        w.cells.push_back(std::move(d));
    }
    if (const Value& layers = doc["layers"]; !layers.is_null()) {
        if (!layers.is_array()) return bad("layers must be an array");
        for (std::size_t i = 0; i < layers.size(); ++i) {
            const Value& l = layers[i];
            DataLayerDesc d;
            if (!l.is_object() || !l["name"].is_string() || l["name"].as_string().empty())
                return bad("layer " + std::to_string(i) + ": missing name");
            d.name = l["name"].as_string();
            d.enabled = l["enabled"].as_bool(true);
            for (const DataLayerDesc& e : w.layers)
                if (e.name == d.name) return bad("duplicate layer '" + d.name + "'");
            w.layers.push_back(std::move(d));
        }
    }
    for (const CellDesc& c : w.cells)
        for (const std::string& l : c.layers)
            if (std::none_of(w.layers.begin(), w.layers.end(), [&](const DataLayerDesc& d) { return d.name == l; }))
                return bad("cell " + c.name + ": undeclared layer '" + l + "'");
    return w;
}

Value world_to_json(const WorldDesc& w) {
    Value v = Value::object();
    v.set("format", "gamut.world");
    v.set("version", kWorldFormatVersion);
    v.set("name", w.name);
    v.set("load_radius", w.load_radius);
    v.set("unload_margin", w.unload_margin);
    if (w.hlod_radius > 0.0f) v.set("hlod_radius", w.hlod_radius);
    Value cells = Value::array();
    for (const CellDesc& c : w.cells) {
        Value cv = Value::object();
        cv.set("id", c.id.to_string());
        cv.set("name", c.name);
        cv.set("scene", c.scene);
        cv.set("bounds", aabb_to_json(c.bounds));
        if (c.load_radius > 0.0f) cv.set("load_radius", c.load_radius);
        if (!c.hlod.empty()) cv.set("hlod", c.hlod);
        if (c.hlod_radius > 0.0f) cv.set("hlod_radius", c.hlod_radius);
        if (!c.layers.empty()) {
            Value ls = Value::array();
            for (const std::string& l : c.layers) ls.push(l);
            cv.set("layers", std::move(ls));
        }
        cells.push(std::move(cv));
    }
    v.set("cells", std::move(cells));
    if (!w.layers.empty()) {
        Value ls = Value::array();
        for (const DataLayerDesc& l : w.layers) {
            Value lv = Value::object();
            lv.set("name", l.name);
            lv.set("enabled", l.enabled);
            ls.push(std::move(lv));
        }
        v.set("layers", std::move(ls));
    }
    return v;
}

math::Aabb world_extent(const WorldDesc& world) noexcept {
    math::Aabb box;
    for (const CellDesc& c : world.cells)
        if (c.bounds.valid()) box.expand(c.bounds.min), box.expand(c.bounds.max);
    return box;
}

Result<WorldDesc> load_world_file(const fs::Path& path) {
    auto text = fs::read_text(path);
    if (!text) return std::move(text).error();
    auto doc = json::parse(*text);
    if (!doc) return std::move(doc).error();
    return parse_world(*doc);
}

Status save_world_file(const WorldDesc& world, const fs::Path& path) {
    return fs::write_text_atomic(path, json::stringify(world_to_json(world), true));
}

// --- Components -------------------------------------------------------------------------------

float hlod_radius(const WorldDesc& world, const CellDesc& cell) noexcept {
    if (cell.hlod_radius > 0.0f) return cell.hlod_radius;
    if (world.hlod_radius > 0.0f) return world.hlod_radius;
    return 4.0f * (cell.load_radius > 0.0f ? cell.load_radius : world.load_radius);
}

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using S = StreamingSourceComponent;
        scene::Schema<S>("StreamingSource", "World")
            .field(&S::radius_scale, "radius_scale", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Multiplies every cell's load radius around this entity"})
            .field(&S::enabled, "enabled", {.tooltip = "Load world cells around this entity"})
            .commit();
        using W = WorldStreamingComponent;
        scene::Schema<W>("WorldStreaming", "World")
            .field(&W::world, "world", {.tooltip = "Project-relative .vworld file whose cells stream around the streaming sources", .hint = "file"})
            .commit();
    });
}

std::vector<StreamingSource> gather_sources(scene::Scene& scene, const math::Vec3* fallback, float dt,
                                            const math::Vec3* fallback_velocity) {
    std::vector<StreamingSource> out;
    const bool timed = std::isfinite(dt) && dt > 1e-5f;
    scene.world().each<StreamingSourceComponent, scene::WorldTransform>(
        [&](StreamingSourceComponent& s, const scene::WorldTransform& wt) {
            if (!s.enabled) {
                s.seen = false;
                return;
            }
            const math::Vec3 p = wt.matrix.transform_point({});
            math::Vec3 v{};
            if (timed && s.seen) v = (p - s.last) * (1.0f / dt);
            if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) v = {};
            if (timed) {
                s.last = p;
                s.seen = true;
            }
            out.push_back({p, std::max(s.radius_scale, 0.0f), v});
        });
    if (out.empty() && fallback) out.push_back({*fallback, 1.0f, fallback_velocity ? *fallback_velocity : math::Vec3{}});
    return out;
}

float residency_pressure(std::size_t resident_bytes, std::size_t budget_bytes, bool over_budget) noexcept {
    if (budget_bytes == 0) return 0.0f;
    if (over_budget) return 1.0f;
    const double fill = static_cast<double>(resident_bytes) / static_cast<double>(budget_bytes);
    return static_cast<float>(std::clamp((fill - 0.85) / 0.15, 0.0, 1.0));
}

void WorldStreamer::set_pressure(float pressure) noexcept {
    pressure_ = std::isfinite(pressure) ? std::clamp(pressure, 0.0f, 1.0f) : 0.0f;
}

std::string_view cell_state_name(CellState s) noexcept {
    switch (s) {
    case CellState::Unloaded: return "unloaded";
    case CellState::Loading: return "loading";
    case CellState::Waiting: return "waiting";
    case CellState::Active: return "active";
    case CellState::Failed: return "failed";
    }
    return "unknown";
}

// --- Cell documents ---------------------------------------------------------------------------

Result<Value> read_cell(const fs::Path& path) {
    auto text = fs::read_text(path);
    if (!text) return std::move(text).error();
    auto doc = json::parse(*text);
    if (!doc) return std::move(doc).error();
    if ((*doc)["format"].as_string_or("") != "gamut.scene") return bad(path.string() + " is not a gamut.scene document");
    if (!(*doc)["entities"].is_array()) return bad(path.string() + ": entities must be an array");
    return doc;
}

namespace {
void collect_uuids(const Value& v, std::vector<Uuid>& out) {
    if (v.is_string()) {
        const std::string& s = v.as_string();
        Uuid id;
        if (s.size() == 36 && Uuid::parse(s, id) && !id.is_nil()) out.push_back(id);
    } else if (v.is_array()) {
        for (const Value& e : v.as_array()) collect_uuids(e, out);
    } else if (v.is_object()) {
        for (const auto& [k, e] : v.as_object()) collect_uuids(e, out);
    }
}
} // namespace

std::vector<Uuid> referenced_uuids(const Value& doc) {
    std::unordered_set<Uuid, UuidHash> own;
    const Value& entities = doc["entities"];
    for (std::size_t i = 0; i < entities.size(); ++i) {
        Uuid id;
        if (read_uuid(entities[i]["uuid"], id)) own.insert(id);
    }
    std::vector<Uuid> all;
    for (std::size_t i = 0; i < entities.size(); ++i) collect_uuids(entities[i]["components"], all);
    std::vector<Uuid> out;
    std::unordered_set<Uuid, UuidHash> seen;
    for (const Uuid& id : all)
        if (!own.contains(id) && seen.insert(id).second) out.push_back(id);
    return out;
}

// --- Streamer ---------------------------------------------------------------------------------

struct WorldStreamer::Job {
    fs::Path path;
    std::atomic<bool> done{false};
    std::atomic<bool> cancelled{false};
    std::optional<Result<Value>> result; // written by the worker before `done`
};

WorldStreamer::WorldStreamer(WorldDesc world, fs::Path root, jobs::JobSystem* jobs, Dependencies deps, StreamerSettings settings)
    : world_(std::move(world)), root_(std::move(root)), jobs_(jobs), deps_(std::move(deps)), settings_(settings) {
    for (const CellDesc& d : world_.cells) {
        Cell& c = cells_[d.id];
        if (!c.desc) order_.push_back(&c); // the world's cell order (ADR-0477)
        c.desc = &d;
    }
    for (const DataLayerDesc& l : world_.layers) layers_[l.name] = l.enabled;
}

bool WorldStreamer::set_layer(std::string_view layer, bool enabled) {
    const auto it = layers_.find(layer);
    if (it == layers_.end()) return false;
    it->second = enabled;
    return true;
}

std::optional<bool> WorldStreamer::layer_enabled(std::string_view layer) const {
    const auto it = layers_.find(layer);
    if (it == layers_.end()) return std::nullopt;
    return it->second;
}

bool WorldStreamer::layers_allow(const CellDesc& cell) const {
    for (const std::string& l : cell.layers) {
        const auto it = layers_.find(l);
        if (it == layers_.end() || !it->second) return false;
    }
    return true;
}

bool WorldStreamer::pin(const Uuid& cell, bool pinned) {
    const auto it = cells_.find(cell);
    if (it == cells_.end()) return false;
    it->second.pinned = pinned;
    return true;
}

bool WorldStreamer::pinned(const Uuid& cell) const {
    const auto it = cells_.find(cell);
    return it != cells_.end() && it->second.pinned;
}

WorldStreamer::~WorldStreamer() { wait_idle(); }

void WorldStreamer::wait_idle() {
    if (jobs_) jobs_->wait(counter_);
}

void WorldStreamer::start_load(Cell& cell) {
    cell.state = CellState::Loading;
    cell.waited = 0;
    if (cell.saved) { // state captured at the last unload replaces the file
        cell.doc = *cell.saved;
        cell.deps = referenced_uuids(cell.doc);
        if (deps_.request)
            for (const Uuid& d : cell.deps) deps_.request(d);
        cell.state = CellState::Waiting;
        return;
    }
    auto path = fs::resolve_under(root_, cell.desc->scene);
    if (!path) {
        cell.state = CellState::Failed;
        cell.error = std::move(path).error();
        return;
    }
    auto job = std::make_shared<Job>();
    job->path = *path;
    cell.job = job;
    if (!jobs_) {
        job->result.emplace(read_cell(job->path));
        job->done.store(true, std::memory_order_release);
        return;
    }
    jobs_->submit(
        [job] {
            GAMUT_PROFILE_SCOPE("WorldStreamer::read_cell");
            if (!job->cancelled.load(std::memory_order_acquire)) job->result.emplace(read_cell(job->path));
            job->done.store(true, std::memory_order_release);
        },
        &counter_, jobs::Priority::Background);
}

void WorldStreamer::collect(Cell& cell) {
    if (cell.state != CellState::Loading || !cell.job || !cell.job->done.load(std::memory_order_acquire)) return;
    auto job = std::move(cell.job);
    if (!job->result) { // cancelled before it ran
        cell.state = CellState::Unloaded;
        return;
    }
    if (!*job->result) {
        cell.state = CellState::Failed;
        cell.error = std::move(*job->result).error();
        GAMUT_LOG_ERROR("world", "cell {} ({}): {}", cell.desc->name, cell.desc->scene, cell.error.message);
        return;
    }
    cell.doc = std::move(*job->result).value();
    cell.deps = referenced_uuids(cell.doc);
    if (deps_.request)
        for (const Uuid& d : cell.deps) deps_.request(d);
    cell.state = CellState::Waiting;
}

void WorldStreamer::activate(scene::Scene& scene, Cell& cell) {
    GAMUT_PROFILE_SCOPE("WorldStreamer::activate");
    std::vector<scene::Entity> created;
    if (!settings_.skip_components.empty() || settings_.skip_existing) filter_cell(scene, cell);
    if (auto st = scene.load_additive(cell.doc, &created); !st.ok()) {
        cell.state = CellState::Failed;
        cell.error = st.error();
        cell.doc = Value();
        GAMUT_LOG_ERROR("world", "cell {}: {}", cell.desc->name, cell.error.message);
        return;
    }
    cell.roots.clear();
    for (const scene::Entity e : created) {
        scene.world().add<CellMember>(e, CellMember{cell.desc->id});
        // Roots of the cell: entities whose parent is not part of it (a scene root or a
        // persistent entity the cell attached to).
        const scene::Entity p = scene.parent(e);
        const auto* pm = p.is_null() ? nullptr : scene.world().get<CellMember>(p);
        if (!pm || pm->cell != cell.desc->id) cell.roots.push_back(scene.uuid(e));
    }
    cell.entities = static_cast<std::uint32_t>(created.size());
    cell.doc = Value();
    cell.deps.clear();
    cell.state = CellState::Active;
    ++totals_.loads;
    push_event(cell.desc->id, true);
}

// Removes from the parsed cell the entities skip_components / skip_existing leave out, with
// every entity below them (ADR-0714).
void WorldStreamer::filter_cell(const scene::Scene& scene, Cell& cell) {
    if (!cell.doc.is_object() || !cell.doc["entities"].is_array()) return;
    const Value& entities = cell.doc["entities"];
    const std::size_t n = entities.size();
    std::vector<Uuid> ids(n);
    std::unordered_map<Uuid, std::size_t, UuidHash> index;
    std::vector<char> out(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const Value& ev = entities[i];
        if (!read_uuid(ev["uuid"], ids[i])) continue; // load_additive reports it
        index.emplace(ids[i], i);
        if (settings_.skip_existing && !scene.find(ids[i]).is_null()) out[i] = 1;
        const Value& comps = ev["components"];
        if (comps.is_object())
            for (const std::string& c : settings_.skip_components)
                if (comps.find(c)) out[i] = 1;
    }
    // Descendants follow their skipped ancestor; parents may come after children in a file.
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (out[i]) continue;
            Uuid p;
            const Value* pv = entities[i].find("parent");
            if (!pv || !read_uuid(*pv, p)) continue;
            if (const auto it = index.find(p); it != index.end() && out[it->second]) out[i] = changed = true;
        }
    }
    std::size_t skipped = 0;
    for (const char o : out) skipped += o ? 1u : 0u;
    if (skipped == 0) return;
    Value kept = Value::array();
    for (std::size_t i = 0; i < n; ++i)
        if (!out[i]) kept.push(entities[i]);
    cell.doc.set("entities", std::move(kept));
    totals_.skipped_entities += skipped;
}

void WorldStreamer::push_event(const Uuid& cell, bool loaded) {
    if (events_.size() >= kMaxCellEvents) events_.erase(events_.begin(), events_.begin() + (events_.size() - kMaxCellEvents + 1));
    events_.push_back(CellEvent{next_event_++, cell, loaded});
}

const CellDesc* WorldStreamer::find_cell(std::string_view key) const {
    if (key.empty()) return nullptr;
    for (const CellDesc& d : world_.cells)
        if (d.name == key || d.id.to_string() == key) return &d;
    return nullptr;
}

const CellDesc* WorldStreamer::cell_at(const math::Vec3& p) const {
    for (const CellDesc& d : world_.cells)
        if (p.x >= d.bounds.min.x && p.x <= d.bounds.max.x && p.z >= d.bounds.min.z && p.z <= d.bounds.max.z) return &d;
    return nullptr;
}

std::uint32_t WorldStreamer::cell_entities(const Uuid& cell) const {
    const auto it = cells_.find(cell);
    return it != cells_.end() && it->second.state == CellState::Active ? it->second.entities : 0;
}

namespace {
struct StreamerBinding {
    WorldStreamer* streamer{nullptr};
};
} // namespace

void bind(scene::Scene& scene, WorldStreamer* streamer) {
    if (auto* b = scene.world().resource<StreamerBinding>()) b->streamer = streamer;
    else if (streamer) scene.world().set_resource<StreamerBinding>().streamer = streamer;
}

WorldStreamer* streamer_of(scene::Scene& scene) {
    const auto* b = scene.world().resource<StreamerBinding>();
    return b ? b->streamer : nullptr;
}

Value WorldStreamer::snapshot(const scene::Scene& scene, const Cell& cell) const {
    Value doc = Value::object();
    doc.set("format", "gamut.scene");
    doc.set("version", scene::kSceneFormatVersion);
    doc.set("name", cell.desc->name);
    Value entities = Value::array();
    for (const Uuid& id : cell.roots) {
        const scene::Entity e = scene.find(id);
        if (e.is_null()) continue; // destroyed by gameplay: stays destroyed
        const Value sub = scene.save_subtree(e);
        for (std::size_t i = 0; i < sub.size(); ++i) {
            Value ev = sub[i];
            // The snapshot's root keeps its parent only when that parent is persistent.
            if (i == 0 && scene.parent(e).is_null()) ev.set("parent", Value());
            if (i == 0) ev.set("next", Value());
            entities.push(std::move(ev));
        }
    }
    doc.set("entities", std::move(entities));
    return doc;
}

void WorldStreamer::deactivate(scene::Scene& scene, Cell& cell) {
    GAMUT_PROFILE_SCOPE("WorldStreamer::deactivate");
    // Children that are not the cell's (script spawns, network-built entities) survive the unload.
    std::vector<scene::Entity> foreign;
    for (const Uuid& id : cell.roots) {
        const scene::Entity root = scene.find(id);
        if (root.is_null()) continue;
        std::vector<scene::Entity> stack{root};
        while (!stack.empty()) {
            const scene::Entity e = stack.back();
            stack.pop_back();
            for (const scene::Entity c : scene.children(e)) {
                const auto* m = scene.world().get<CellMember>(c);
                if (m && m->cell == cell.desc->id) stack.push_back(c);
                else foreign.push_back(c);
            }
        }
    }
    for (const scene::Entity e : foreign) scene.set_parent(e, scene::kNullEntity, true);
    totals_.detached_entities += foreign.size();
    cell.saved = snapshot(scene, cell);
    for (const Uuid& id : cell.roots)
        if (const scene::Entity e = scene.find(id); !e.is_null()) scene.destroy(e);
    cell.roots.clear();
    cell.entities = 0;
    cell.state = CellState::Unloaded;
    ++totals_.unloads;
    push_event(cell.desc->id, false);
}

void WorldStreamer::update(scene::Scene& scene, std::span<const StreamingSource> sources) {
    GAMUT_PROFILE_SCOPE("WorldStreamer::update");
    ++totals_.updates;
    struct Want {
        Cell* cell;
        float distance;
    };
    std::vector<Want> to_load;
    // Memory pressure (ADR-0302) shrinks every radius and turns prefetch off.
    const float squeeze = 1.0f - pressure_ * (1.0f - std::clamp(settings_.pressure_min_scale, 0.0f, 1.0f));
    const float ahead = pressure_ > 0.0f || !std::isfinite(settings_.prefetch_seconds) ? 0.0f : std::max(settings_.prefetch_seconds, 0.0f);
    std::uint32_t prefetching = 0;
    for (Cell* each : order_) { // world order: unloads and their events are deterministic
        Cell& cell = *each;
        collect(cell);
        const float radius = cell.desc->load_radius > 0.0f ? cell.desc->load_radius : world_.load_radius;
        float nearest = std::numeric_limits<float>::infinity(); // in units of each source's radius
        float predicted = std::numeric_limits<float>::infinity();
        bool keep = false;
        for (const StreamingSource& s : sources) {
            const float r = radius * s.radius_scale * squeeze;
            const float d = distance_to(cell.desc->bounds, s.position);
            if (d <= r || d <= 0.0f) nearest = std::min(nearest, r > 0.0f ? d / r : 0.0f);
            if (d <= r + world_.unload_margin * s.radius_scale || d <= 0.0f) keep = true;
            if (ahead > 0.0f && r > 0.0f) {
                math::Vec3 step = s.velocity * ahead;
                const float len = math::length(step), cap = 2.0f * radius * s.radius_scale;
                if (std::isfinite(len) && len > 1e-3f) {
                    if (len > cap) step = step * (cap / len);
                    const float dp = distance_to(cell.desc->bounds, s.position + step);
                    if (dp <= r) {
                        predicted = std::min(predicted, 1.0f + dp / r); // after every current want
                        keep = true;
                    }
                }
            }
        }
        if (!std::isfinite(nearest) && std::isfinite(predicted)) {
            nearest = predicted;
            ++prefetching;
        }
        if (cell.pinned) { // ADR-0713: ahead of every distance want, kept without sources
            nearest = -1.0f;
            keep = true;
        }
        if (!layers_allow(*cell.desc)) { // a disabled data layer unloads its cells
            nearest = std::numeric_limits<float>::infinity();
            keep = false;
        }
        const bool want = std::isfinite(nearest);
        switch (cell.state) {
        case CellState::Unloaded:
            if (want) to_load.push_back({&cell, nearest});
            break;
        case CellState::Loading:
            if (!keep) { // cancel: a running read finishes and is discarded
                if (cell.job) cell.job->cancelled.store(true, std::memory_order_release);
                cell.job.reset();
                cell.state = CellState::Unloaded;
                ++totals_.cancelled;
            }
            break;
        case CellState::Waiting:
            if (!keep) {
                cell.doc = Value();
                cell.deps.clear();
                cell.state = CellState::Unloaded;
                ++totals_.cancelled;
            }
            break;
        case CellState::Active:
            if (!keep) {
                deactivate(scene, cell);
                if (pressure_ > 0.0f) ++totals_.pressure_unloads;
            }
            break;
        case CellState::Failed: break; // stays failed (logged once)
        }
    }
    totals_.prefetching = prefetching;
    totals_.pressure = pressure_;
    // Start loads nearest first, within the concurrency limit.
    std::uint32_t loading = 0;
    for (const auto& [id, cell] : cells_)
        if (cell.state == CellState::Loading) ++loading;
    std::sort(to_load.begin(), to_load.end(), [](const Want& a, const Want& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.cell->desc->name < b.cell->desc->name; // deterministic order
    });
    for (const Want& w : to_load) {
        if (loading >= std::max(settings_.max_loading, 1u)) break;
        start_load(*w.cell);
        if (w.cell->state == CellState::Loading) ++loading;
        collect(*w.cell); // synchronous reads are done already
    }
    // Activate cells whose dependencies are resident, nearest first (the to_load order is stale
    // for cells that waited, so sort the waiting ones by distance again).
    std::vector<Want> ready;
    for (Cell* each : order_) {
        Cell& cell = *each;
        if (cell.state != CellState::Waiting) continue;
        bool all = true;
        if (deps_.ready)
            for (const Uuid& d : cell.deps)
                if (!deps_.ready(d)) {
                    all = false;
                    break;
                }
        if (!all && ++cell.waited <= settings_.max_wait_updates) continue;
        if (!all) {
            ++totals_.dependency_timeouts;
            GAMUT_LOG_WARN("world", "cell {}: assets still loading after {} updates; activating anyway", cell.desc->name,
                            settings_.max_wait_updates);
        }
        float nearest = cell.pinned ? -1.0f : std::numeric_limits<float>::infinity();
        for (const StreamingSource& s : sources) nearest = std::min(nearest, distance_to(cell.desc->bounds, s.position));
        ready.push_back({&cell, nearest});
    }
    std::sort(ready.begin(), ready.end(), [](const Want& a, const Want& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.cell->desc->name < b.cell->desc->name;
    });
    std::uint32_t activated = 0;
    for (const Want& w : ready) {
        if (activated >= std::max(settings_.activations_per_update, 1u)) break;
        activate(scene, *w.cell);
        ++activated;
    }
    update_hlod(scene, sources);
}

// HLOD proxies (ADR-2452) follow the cells' final states of this update: a cell that activated
// loses its proxy in the same update, one that unloaded gets it back if a source is in range.
void WorldStreamer::update_hlod(scene::Scene& scene, std::span<const StreamingSource> sources) {
    for (Cell* each : order_) {
        Cell& cell = *each;
        if (cell.desc->hlod.empty()) continue;
        bool want = settings_.hlod && !cell.hlod_failed && cell.state != CellState::Active && layers_allow(*cell.desc);
        if (want) {
            const float r = hlod_radius(world_, *cell.desc);
            want = false;
            for (const StreamingSource& s : sources)
                if (distance_to(cell.desc->bounds, s.position) <= r * s.radius_scale) want = true;
        }
        if (!want) {
            if (cell.hlod_visible) hide_hlod(scene, cell);
            // Out of range (not merely covered by the active cell): forget the parsed proxy.
            if (cell.state != CellState::Active) {
                cell.hlod_doc.reset();
                cell.hlod_deps.clear();
            }
            continue;
        }
        if (!cell.hlod_visible) show_hlod(scene, cell);
    }
}

void WorldStreamer::show_hlod(scene::Scene& scene, Cell& cell) {
    GAMUT_PROFILE_SCOPE("WorldStreamer::show_hlod");
    if (!cell.hlod_doc) { // proxies are small: read on the main thread when first wanted
        auto path = fs::resolve_under(root_, cell.desc->hlod);
        auto doc = path ? read_cell(*path) : Result<Value>(std::move(path).error());
        if (!doc) {
            cell.hlod_failed = true;
            GAMUT_LOG_ERROR("world", "cell {}: HLOD proxy {}: {}", cell.desc->name, cell.desc->hlod, doc.error().message);
            return;
        }
        cell.hlod_doc = std::move(doc).value();
        cell.hlod_deps = referenced_uuids(*cell.hlod_doc);
        cell.hlod_waited = 0;
        if (deps_.request)
            for (const Uuid& d : cell.hlod_deps) deps_.request(d);
    }
    if (deps_.ready && cell.hlod_waited <= settings_.max_wait_updates) {
        for (const Uuid& d : cell.hlod_deps)
            if (!deps_.ready(d)) {
                ++cell.hlod_waited;
                return; // shown once its meshes are resident, like a cell
            }
    }
    std::vector<scene::Entity> created;
    if (auto st = scene.load_additive(*cell.hlod_doc, &created); !st.ok()) {
        cell.hlod_failed = true;
        GAMUT_LOG_ERROR("world", "cell {}: HLOD proxy {}: {}", cell.desc->name, cell.desc->hlod, st.error().message);
        return;
    }
    cell.hlod_roots.clear();
    for (const scene::Entity e : created) {
        scene.world().add<HlodProxy>(e, HlodProxy{cell.desc->id});
        const scene::Entity p = scene.parent(e);
        if (p.is_null() || !scene.world().get<HlodProxy>(p)) cell.hlod_roots.push_back(scene.uuid(e));
    }
    cell.hlod_entities = static_cast<std::uint32_t>(created.size());
    cell.hlod_visible = true;
    ++totals_.hlod_shows;
}

void WorldStreamer::hide_hlod(scene::Scene& scene, Cell& cell) {
    for (const Uuid& id : cell.hlod_roots)
        if (const scene::Entity e = scene.find(id); !e.is_null()) scene.destroy(e);
    cell.hlod_roots.clear();
    cell.hlod_entities = 0;
    cell.hlod_visible = false;
    ++totals_.hlod_hides;
}

bool WorldStreamer::hlod_shown(const Uuid& cell) const {
    const auto it = cells_.find(cell);
    return it != cells_.end() && it->second.hlod_visible;
}

void WorldStreamer::unload_all(scene::Scene& scene) {
    for (Cell* each : order_) {
        Cell& cell = *each;
        switch (cell.state) {
        case CellState::Active: deactivate(scene, cell); break;
        case CellState::Loading:
            if (cell.job) cell.job->cancelled.store(true, std::memory_order_release);
            cell.job.reset();
            cell.state = CellState::Unloaded;
            break;
        case CellState::Waiting:
            cell.doc = Value();
            cell.state = CellState::Unloaded;
            break;
        default: break;
        }
        if (cell.hlod_visible) hide_hlod(scene, cell);
    }
}

CellState WorldStreamer::state(const Uuid& cell) const {
    const auto it = cells_.find(cell);
    return it == cells_.end() ? CellState::Unloaded : it->second.state;
}

const Error* WorldStreamer::error(const Uuid& cell) const {
    const auto it = cells_.find(cell);
    return it != cells_.end() && it->second.state == CellState::Failed ? &it->second.error : nullptr;
}

StreamerStats WorldStreamer::stats() const {
    StreamerStats s = totals_;
    for (const auto& [id, c] : cells_) {
        switch (c.state) {
        case CellState::Active:
            ++s.active;
            s.active_entities += c.entities;
            break;
        case CellState::Loading: ++s.loading; break;
        case CellState::Waiting: ++s.waiting; break;
        case CellState::Failed: ++s.failed; break;
        default: break;
        }
        if (c.hlod_visible) {
            ++s.hlod_proxies;
            s.hlod_entities += c.hlod_entities;
        }
        if (c.hlod_failed) ++s.hlod_failed;
    }
    return s;
}

Value WorldStreamer::save_state(const scene::Scene& scene) const {
    // Deterministic order: the world's cell order.
    Value cells = Value::object();
    for (const CellDesc& d : world_.cells) {
        const Cell& c = cells_.at(d.id);
        if (c.state == CellState::Active) cells.set(d.id.to_string(), snapshot(scene, c));
        else if (c.saved) cells.set(d.id.to_string(), *c.saved);
    }
    Value v = Value::object();
    v.set("format", "gamut.world_state");
    v.set("version", 1);
    v.set("cells", std::move(cells));
    if (!layers_.empty()) { // ADR-0713: layer states the game changed are part of a save
        Value ls = Value::object();
        for (const auto& [name, on] : layers_) ls.set(name, on);
        v.set("layers", std::move(ls));
    }
    Value pins = Value::array();
    for (const CellDesc& d : world_.cells)
        if (cells_.at(d.id).pinned) pins.push(d.id.to_string());
    if (pins.size() > 0) v.set("pinned", std::move(pins));
    return v;
}

Status WorldStreamer::load_state(const Value& state) {
    if (state["format"].as_string_or("") != "gamut.world_state") return bad("not a gamut.world_state document");
    const Value& cells = state["cells"];
    if (!cells.is_object()) return bad("world state: cells must be an object");
    for (const auto& [key, doc] : cells.as_object()) {
        Uuid id;
        if (!Uuid::parse(key, id)) return bad("world state: invalid cell id " + key);
        const auto it = cells_.find(id);
        if (it == cells_.end()) {
            GAMUT_LOG_WARN("world", "saved state for unknown cell {} ignored", key);
            continue;
        }
        if (it->second.state == CellState::Active || it->second.state == CellState::Waiting)
            return make_error(ErrorCode::AlreadyExists, "world state: cell " + it->second.desc->name + " is already loaded");
        if (doc["format"].as_string_or("") != "gamut.scene" || !doc["entities"].is_array())
            return bad("world state: cell " + key + " is not a gamut.scene document");
        it->second.saved = doc;
    }
    if (const Value& ls = state["layers"]; ls.is_object())
        for (const auto& [name, on] : ls.as_object())
            if (!set_layer(name, on.as_bool(true))) GAMUT_LOG_WARN("world", "saved state for unknown layer {} ignored", name);
    if (const Value& pins = state["pinned"]; pins.is_array()) {
        for (Cell* c : order_) c->pinned = false;
        for (std::size_t i = 0; i < pins.size(); ++i) {
            Uuid id;
            if (!read_uuid(pins[i], id) || !pin(id)) GAMUT_LOG_WARN("world", "saved pin for unknown cell ignored");
        }
    }
    return {};
}

// --- Partition --------------------------------------------------------------------------------

namespace {
bool holds_persistent(const Value& subtree) {
    static const char* kPersistent[] = {"Camera", "Environment", "AudioListener", "Script", "StreamingSource",
                                        "WorldStreaming", "UiCanvas", "Terrain", "Tilemap", "NetworkIdentity",
                                        "SequencePlayer", "CharacterController", "CharacterController2D",
                                        "IrradianceVolume", "NavMeshSurface"};
    for (std::size_t i = 0; i < subtree.size(); ++i) {
        const Value& comps = subtree[i]["components"];
        if (!comps.is_object()) continue;
        for (const char* name : kPersistent)
            if (comps.find(name)) return true;
        if (const Value* light = comps.find("Light"); light && (*light)["type"].as_string_or("") == "directional") return true;
    }
    return false;
}
} // namespace

Result<Partition> partition_scene(const scene::Scene& scene, const PartitionSettings& settings, const std::string& world_path) {
    if (!(settings.cell_size > 0.0f) || !std::isfinite(settings.cell_size)) return bad("cell_size must be positive");
    if (!fs::sanitize_relative(settings.directory)) return bad("cell directory must be relative to the project");
    Partition out;
    out.world.name = settings.name;
    out.world.load_radius = settings.load_radius > 0.0f ? settings.load_radius : settings.cell_size * 1.5f;
    out.world.unload_margin = settings.cell_size * 0.25f;
    struct Bucket {
        Value entities = Value::array();
        float min_y{std::numeric_limits<float>::max()}, max_y{-std::numeric_limits<float>::max()};
    };
    std::map<std::pair<long, long>, Bucket> buckets; // ordered: stable cell order
    Value persistent = scene.save();
    Value kept = Value::array();
    std::unordered_set<Uuid, UuidHash> moved;
    for (const scene::Entity root : scene.roots()) {
        const Value sub = scene.save_subtree(root);
        if (holds_persistent(sub)) continue;
        const math::Mat4 m = scene.world_matrix(root);
        // Content wider than a cell (ground planes, large colliders) would pop in and out as a
        // unit and could drop characters through the floor: it stays persistent.
        const float sx = math::length(math::Vec3{m.c[0].x, m.c[0].y, m.c[0].z});
        const float sz = math::length(math::Vec3{m.c[2].x, m.c[2].y, m.c[2].z});
        if (std::max(sx, sz) > settings.cell_size) continue;
        const math::Vec3 p = m.transform_point({});
        // A position that is not finite, or so far out that its cell index would not fit, has no
        // cell: converting it to an integer was undefined, and the content landed in a cell no
        // player could reach. It stays persistent (ADR-1404).
        const double cx = std::floor(static_cast<double>(p.x) / settings.cell_size);
        const double cz = std::floor(static_cast<double>(p.z) / settings.cell_size);
        constexpr double kMaxCell = 1 << 30;
        if (!(std::fabs(cx) <= kMaxCell && std::fabs(cz) <= kMaxCell) || !std::isfinite(p.y)) continue;
        const std::pair<long, long> key{static_cast<long>(cx), static_cast<long>(cz)};
        Bucket& b = buckets[key];
        for (std::size_t i = 0; i < sub.size(); ++i) {
            Value ev = sub[i];
            if (i == 0) ev.set("next", Value());
            Uuid id;
            if (read_uuid(ev["uuid"], id)) moved.insert(id);
            b.entities.push(std::move(ev));
        }
        b.min_y = std::min(b.min_y, p.y);
        b.max_y = std::max(b.max_y, p.y);
    }
    const Value& all = persistent["entities"];
    for (std::size_t i = 0; i < all.size(); ++i) {
        Uuid id;
        if (read_uuid(all[i]["uuid"], id) && moved.contains(id)) continue;
        kept.push(all[i]);
    }
    // The persistent scene names the world it streams.
    Value marker = Value::object();
    marker.set("uuid", Uuid::generate().to_string());
    marker.set("name", "World Streaming");
    Value comps = Value::object();
    Value ws = Value::object();
    ws.set("world", world_path);
    comps.set("WorldStreaming", std::move(ws));
    marker.set("components", std::move(comps));
    kept.push(std::move(marker));
    persistent.set("entities", std::move(kept));
    out.persistent = std::move(persistent);
    out.moved_entities = moved.size();

    const std::string dir = *fs::sanitize_relative(settings.directory);
    for (auto& [key, b] : buckets) {
        CellDesc d;
        d.id = Uuid::generate();
        d.name = "cell_" + std::to_string(key.first) + "_" + std::to_string(key.second);
        d.scene = (dir.empty() ? std::string() : dir + "/") + d.name + ".vscene";
        const float half = settings.cell_size * 0.5f;
        d.bounds.min = {static_cast<float>(key.first) * settings.cell_size, b.min_y - half, static_cast<float>(key.second) * settings.cell_size};
        d.bounds.max = {d.bounds.min.x + settings.cell_size, b.max_y + half, d.bounds.min.z + settings.cell_size};
        Value doc = Value::object();
        doc.set("format", "gamut.scene");
        doc.set("version", scene::kSceneFormatVersion);
        doc.set("name", d.name);
        doc.set("entities", std::move(b.entities));
        out.cells.emplace_back(d.scene, std::move(doc));
        out.world.cells.push_back(std::move(d));
    }
    return out;
}

} // namespace gamut::world
