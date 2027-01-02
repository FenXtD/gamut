// SPDX-License-Identifier: Apache-2.0
// Spawning procedural graph points into a scene (ADR-2501).
#include "gamut/procgen/pcg.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::procgen {

using math::Quat;
using math::Vec3;
using scene::Entity;

namespace {

constexpr std::array<std::string_view, 4> kPrimitives{"cube", "sphere", "plane", "cylinder"};

bool is_primitive(std::string_view a) {
    for (std::string_view p : kPrimitives)
        if (a == p) return true;
    return false;
}

// What every point with one asset spawns, worked out once per asset.
struct AssetPlan {
    enum class Kind : std::uint8_t { Skip, Primitive, Mesh, Prefab } kind{Kind::Skip};
    std::string primitive;
    Uuid uuid;
    std::optional<scene::Prefab> prefab;
};

AssetPlan plan_for(std::string_view asset, const PcgSpawnOptions& o) {
    AssetPlan plan;
    if (asset.empty()) {
        if (is_primitive(o.default_primitive)) {
            plan.kind = AssetPlan::Kind::Primitive;
            plan.primitive = o.default_primitive;
        }
        return plan;
    }
    if (is_primitive(asset)) {
        plan.kind = AssetPlan::Kind::Primitive;
        plan.primitive = std::string(asset);
        return plan;
    }
    plan.uuid = o.resolve ? o.resolve(asset) : Uuid{};
    if (plan.uuid.is_nil()) {
        GAMUT_LOG_WARN("procgen", "procedural graph: asset '{}' was not found", asset);
        return plan;
    }
    if (asset.ends_with(".vprefab")) {
        if (!o.prefabs) {
            GAMUT_LOG_WARN("procgen", "procedural graph: no prefab loader for '{}'", asset);
            return plan;
        }
        auto loaded = scene::load_resolved_prefab(plan.uuid, o.prefabs);
        if (!loaded) {
            GAMUT_LOG_WARN("procgen", "procedural graph: prefab '{}': {}", asset, loaded.error().message);
            return plan;
        }
        plan.prefab = std::move(loaded).value();
        plan.kind = AssetPlan::Kind::Prefab;
        return plan;
    }
    plan.kind = AssetPlan::Kind::Mesh;
    return plan;
}

} // namespace

Quat procedural_point_rotation(Vec3 up, float yaw) noexcept {
    const Quat turn = Quat::axis_angle({0.0f, 1.0f, 0.0f}, std::isfinite(yaw) ? yaw : 0.0f);
    const float len = math::length(up);
    if (!(len > 1e-6f) || !std::isfinite(len)) return turn;
    const Vec3 u = up / len;
    const float d = u.y; // dot(+Y, u)
    Quat tilt;
    if (d < -0.9999f) tilt = Quat::axis_angle({1.0f, 0.0f, 0.0f}, math::kPi);
    else {
        const Vec3 c = math::cross({0.0f, 1.0f, 0.0f}, u);
        tilt = math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
    }
    return math::normalize(tilt * turn);
}

std::optional<float> ProceduralPointComponent::attribute(std::string_view name) const noexcept {
    if (!names) return std::nullopt;
    for (std::size_t a = 0; a < names->size() && a < attributes.size(); ++a)
        if ((*names)[a] == name) return attributes[a];
    return std::nullopt;
}

PcgSpawnStats spawn_procedural_points(scene::Scene& scene, Entity parent, const graph::ProceduralResult& result,
                                      const PcgSpawnOptions& options) {
    GAMUT_PROFILE_SCOPE("procgen.spawn_procedural_points");
    PcgSpawnStats stats;
    std::vector<std::optional<AssetPlan>> plans(std::max<std::size_t>(1, result.assets.size()));
    auto& w = scene.world();
    std::shared_ptr<const std::vector<std::string>> names;
    if (options.point_data) names = std::make_shared<const std::vector<std::string>>(result.attributes);
    // What each asset index shows, for matching earlier objects (ADR-2693).
    std::vector<std::uint64_t> sources(plans.size());
    for (std::size_t a = 0; a < sources.size(); ++a) {
        const std::string_view asset =
            a < result.assets.size() ? std::string_view(result.assets[a]) : std::string_view();
        std::uint64_t h = fnv1a64(asset);
        h = fnv1a64(asset.empty() ? std::string_view(options.default_primitive) : std::string_view(),
                    h ^ 0x9E3779B97F4A7C15ull);
        // Revision 0 leaves the key as before, so untouched assets keep their objects (ADR-2702).
        if (const std::uint64_t rev = !asset.empty() && options.asset_revision ? options.asset_revision(asset) : 0)
            h ^= (rev + 0x632BE59BD9B4E019ull) * 0xD6E8FEB86659FD93ull;
        sources[a] = h ^ (options.generation * 0xBF58476D1CE4E5B9ull);
    }
    const auto reuse_key = [](std::uint64_t source, std::uint32_t seed) {
        return source ^ (static_cast<std::uint64_t>(seed) * 0x94D049BB133111EBull);
    };
    std::unordered_map<std::uint64_t, std::vector<Entity>> earlier;
    if (options.reuse && options.point_data) {
        const std::vector<Entity> kids = scene.children(parent);
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) // popped from the back: first child first
            if (const auto* pd = w.get<ProceduralPointComponent>(*it); pd && w.get<scene::TransientComponent>(*it))
                earlier[reuse_key(pd->source, pd->seed)].push_back(*it);
    }
    for (std::size_t i = 0; i < result.points.size(); ++i) {
        const graph::ProceduralPoint& p = result.points[i];
        const std::size_t a = p.asset < plans.size() ? p.asset : 0;
        if (!earlier.empty()) {
            if (const auto it = earlier.find(reuse_key(sources[a], p.seed));
                it != earlier.end() && !it->second.empty()) {
                const Entity e = it->second.back();
                it->second.pop_back();
                auto* pd = w.get<ProceduralPointComponent>(e);
                if (auto* t = w.get<scene::Transform>(e)) {
                    t->position = p.position;
                    t->rotation = procedural_point_rotation(p.up, p.yaw) * pd->base_rotation;
                    t->scale = pd->base_scale * p.scale;
                }
                if (pd->index != i)
                    if (auto* nm = w.get<scene::Name>(e)) nm->value = std::format("{} {}", options.name, i);
                pd->index = static_cast<std::uint32_t>(i);
                pd->density = p.density;
                pd->names = names;
                pd->attributes = p.attributes;
                ++stats.spawned;
                ++stats.reused;
                continue;
            }
        }
        if (!plans[a]) plans[a] = plan_for(result.asset_of(p), options);
        const AssetPlan& plan = *plans[a];
        if (plan.kind == AssetPlan::Kind::Skip) {
            if (!result.asset_of(p).empty()) ++stats.unresolved;
            continue;
        }
        const std::string name = std::format("{} {}", options.name, i);
        Entity e{};
        if (plan.kind == AssetPlan::Kind::Prefab) {
            scene::InstantiateOptions io;
            io.parent = parent;
            io.position = p.position;
            io.name = name;
            auto inst = scene::instantiate(scene, *plan.prefab, plan.uuid, io);
            if (!inst) {
                ++stats.unresolved;
                continue;
            }
            e = *inst;
        } else {
            e = scene.create(name, parent);
            auto& mr = w.add<scene::MeshRendererComponent>(e);
            if (plan.kind == AssetPlan::Kind::Primitive) mr.primitive = plan.primitive;
            else mr.mesh_asset = plan.uuid;
        }
        if (!w.get<scene::TransientComponent>(e)) w.add<scene::TransientComponent>(e);
        math::Quat base_rotation{};
        Vec3 base_scale{1, 1, 1};
        if (auto* t = w.get<scene::Transform>(e)) {
            base_rotation = t->rotation;
            base_scale = t->scale;
            t->position = p.position;
            t->rotation = procedural_point_rotation(p.up, p.yaw) * t->rotation;
            t->scale = t->scale * p.scale;
        }
        if (options.point_data) {
            auto& pd = w.get<ProceduralPointComponent>(e) ? *w.get<ProceduralPointComponent>(e)
                                                          : w.add<ProceduralPointComponent>(e);
            pd.index = static_cast<std::uint32_t>(i);
            pd.seed = p.seed;
            pd.density = p.density;
            pd.names = names;
            pd.attributes = p.attributes;
            pd.source = sources[a];
            pd.base_rotation = base_rotation;
            pd.base_scale = base_scale;
        }
        ++stats.spawned;
    }
    for (auto& [key, left] : earlier)
        for (const Entity e : left) {
            scene.destroy(e);
            ++stats.removed;
        }
    return stats;
}

// ---- scene integration ----------------------------------------------------------------------

void register_procedural_graph_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using C = ProceduralGraphComponent;
        scene::Schema<C>("ProceduralGraph", "World")
            .field(&C::graph, "graph", {.tooltip = "Procedural graph (.vpcg) whose points are placed under this entity",
                                        .hint = "procedural_graph"})
            .field(&C::seed, "seed", {.tooltip = "Mixed into every seed of the graph: same seed, same points"})
            .field(&C::default_primitive, "default_primitive",
                   {.tooltip = "What points without an asset show: cube, sphere, plane, cylinder or empty (skipped)"})
            .field(&C::project, "project", {.tooltip = "Let Project nodes land on the scene's terrain"})
            .field(&C::enabled, "enabled")
            .commit();
        using P = ProceduralPointComponent;
        scene::Schema<P>("ProceduralPoint", "World")
            .field(&P::index, "index", {.tooltip = "Which point of its ProceduralGraph this object was spawned for"})
            .field(&P::seed, "seed", {.tooltip = "The point's seed, stable across rebuilds"})
            .field(&P::density, "density", {.min = 0, .max = 1, .tooltip = "The point's density"})
            .commit();
        using V = ProceduralVolumeComponent;
        scene::Schema<V>("ProceduralVolume", "World")
            .enumeration(&V::shape, "shape", {"box", "sphere"},
                         {.tooltip = "Box: the whole box; Sphere: the ball (or ellipsoid) that fits inside it"})
            .field(&V::size, "size",
                   {.min = 0,
                    .max = 100000,
                    .speed = 0.1f,
                    .tooltip = "Width, height and depth in metres, before the entity's scale"})
            .commit();
    });
}

ProceduralGraphTextLoader procedural_graph_directory_loader(std::filesystem::path assets_root) {
    return [root = std::move(assets_root)](std::string_view path) -> Result<std::string> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        return fs::read_text(root / *clean, 16u * 1024u * 1024u);
    };
}

ProceduralGraphSystem::ProceduralGraphSystem(ProceduralGraphSettings settings) : settings_(std::move(settings)) {
    register_procedural_graph_components();
}

void ProceduralGraphSystem::reload() {
    cache_.clear();
    reads_.clear();
    ++revision_;
}

void ProceduralGraphSystem::assets_changed(std::span<const std::string> paths) {
    if (paths.empty()) return;
    for (const std::string& p : paths)
        ++asset_revisions_[p];
    ++revision_; // graphs are unchanged; only the rebuild (and its reuse keys) is needed
}

Result<std::shared_ptr<const graph::ScriptGraph>> ProceduralGraphSystem::graph(const std::string& path) {
    if (const auto it = cache_.find(path); it != cache_.end()) return it->second;
    if (!settings_.loader) return make_error(ErrorCode::InvalidArgument, "no loader for procedural graphs");
    auto text = settings_.loader(path);
    if (!text) return std::move(text).error();
    auto parsed = graph::parse_graph(*text);
    if (!parsed) return std::move(parsed).error();
    parsed->domain = graph::GraphDomain::Procedural;
    auto shared = std::make_shared<const graph::ScriptGraph>(std::move(*parsed));
    cache_[path] = shared;
    reads_[path] = {graph::procedural_graph_spline_names(*shared), graph::procedural_graph_mesh_names(*shared),
                    graph::procedural_graph_volume_names(*shared)};
    return shared;
}

graph::SplineLookup scene_spline_lookup(scene::Scene& scene) {
    scene::Scene* s = &scene;
    return [s](std::string_view name, graph::ProceduralSpline& out) {
        const Entity e = s->find_by_name(name);
        const auto* spline = e != scene::kNullEntity ? s->world().get<gameplay::SplineComponent>(e) : nullptr;
        if (!spline) return false;
        gameplay::SplinePath path = gameplay::build_spline_path(*spline, s->world_matrix(e));
        if (path.empty()) return false;
        // A closed path repeats its first point at the end; the graph joins them itself.
        if (path.closed && path.points.size() > 2 && math::length(path.points.front() - path.points.back()) <= 1e-4f)
            path.points.pop_back();
        out.points = std::move(path.points);
        out.closed = path.closed;
        return true;
    };
}

namespace {
// Whether an entity's name passes a revision's name filter (none = every entity).
bool named_in(const scene::Scene& scene, Entity e, const std::span<const std::string>* names) {
    if (!names) return true;
    const auto* n = scene.world().get<scene::Name>(e);
    return n && std::find(names->begin(), names->end(), n->value) != names->end();
}

std::uint64_t spline_revision(scene::Scene& scene, const std::span<const std::string>* names) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto mix_bytes = [&h](const void* data, std::size_t size) {
        h = fnv1a64(std::string_view(static_cast<const char*>(data), size), h);
    };
    scene.world().each<gameplay::SplineComponent>([&](Entity e, gameplay::SplineComponent& sp) {
        if (!named_in(scene, e, names)) return;
        if (const auto* n = scene.world().get<scene::Name>(e)) h = fnv1a64(n->value, h);
        mix_bytes(sp.points.data(), sp.points.size() * sizeof(Vec3));
        const std::uint8_t flags[2]{static_cast<std::uint8_t>(sp.closed), static_cast<std::uint8_t>(sp.type)};
        mix_bytes(flags, sizeof flags);
        const math::Mat4 m = scene.world_matrix(e);
        mix_bytes(&m, sizeof m);
    });
    return h;
}
} // namespace

std::uint64_t scene_spline_revision(scene::Scene& scene) { return spline_revision(scene, nullptr); }
std::uint64_t scene_spline_revision(scene::Scene& scene, std::span<const std::string> names) {
    return spline_revision(scene, &names);
}

graph::MeshLookup scene_mesh_lookup(scene::Scene& scene, MeshDataSource source) {
    scene::Scene* s = &scene;
    return [s, source = std::move(source)](std::string_view name, graph::ProceduralMesh& out) {
        if (!source) return false;
        const Entity e = s->find_by_name(name);
        if (e == scene::kNullEntity || s->world().get<scene::TransientComponent>(e) ||
            !s->world().get<scene::MeshRendererComponent>(e))
            return false;
        graph::ProceduralMesh local;
        if (!source(*s, e, local) || local.indices.size() < 3) return false;
        const math::Mat4 m = s->world_matrix(e);
        for (Vec3& p : local.positions) p = m.transform_point(p);
        out = std::move(local);
        return true;
    };
}

namespace {
std::uint64_t mesh_revision(scene::Scene& scene, const std::span<const std::string>* names) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto mix_bytes = [&h](const void* data, std::size_t size) {
        h = fnv1a64(std::string_view(static_cast<const char*>(data), size), h);
    };
    scene.world().each<scene::MeshRendererComponent>([&](Entity e, scene::MeshRendererComponent& mr) {
        // Spawned points are transient MeshRenderers too; hashing them would rebuild forever.
        if (scene.world().get<scene::TransientComponent>(e)) return;
        if (!named_in(scene, e, names)) return;
        if (const auto* n = scene.world().get<scene::Name>(e)) h = fnv1a64(n->value, h);
        h = fnv1a64(mr.primitive, h);
        const std::string asset = mr.mesh_asset.to_string();
        h = fnv1a64(asset, h);
        mix_bytes(&mr.mesh_index, sizeof mr.mesh_index);
        const math::Mat4 m = scene.world_matrix(e);
        mix_bytes(&m, sizeof m);
    });
    return h;
}
} // namespace

std::uint64_t scene_mesh_revision(scene::Scene& scene) { return mesh_revision(scene, nullptr); }
std::uint64_t scene_mesh_revision(scene::Scene& scene, std::span<const std::string> names) {
    return mesh_revision(scene, &names);
}

graph::VolumeLookup scene_volume_lookup(scene::Scene& scene) {
    scene::Scene* s = &scene;
    return [s](std::string_view name, graph::ProceduralVolume& out) {
        const Entity e = s->find_by_name(name);
        if (e == scene::kNullEntity || s->world().get<scene::TransientComponent>(e)) return false;
        const auto* v = s->world().get<ProceduralVolumeComponent>(e);
        if (!v) return false;
        out.to_world = s->world_matrix(e) * math::Mat4::scale(v->size);
        out.sphere = v->shape == ProceduralVolumeShape::Sphere;
        return true;
    };
}

namespace {
std::uint64_t volume_revision(scene::Scene& scene, const std::span<const std::string>* names) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto mix_bytes = [&h](const void* data, std::size_t size) {
        h = fnv1a64(std::string_view(static_cast<const char*>(data), size), h);
    };
    scene.world().each<ProceduralVolumeComponent>([&](Entity e, ProceduralVolumeComponent& v) {
        if (scene.world().get<scene::TransientComponent>(e)) return;
        if (!named_in(scene, e, names)) return;
        if (const auto* n = scene.world().get<scene::Name>(e)) h = fnv1a64(n->value, h);
        mix_bytes(&v.shape, sizeof v.shape);
        mix_bytes(&v.size, sizeof v.size);
        const math::Mat4 m = scene.world_matrix(e);
        mix_bytes(&m, sizeof m);
    });
    return h;
}
} // namespace

std::uint64_t scene_volume_revision(scene::Scene& scene) { return volume_revision(scene, nullptr); }

std::size_t procedural_volume_outline(const ProceduralVolumeComponent& volume, const math::Mat4& world,
                                      std::vector<std::pair<math::Vec3, math::Vec3>>& out, int segments) {
    const math::Vec3 h = volume.size * 0.5f;
    if (!std::isfinite(h.x) || !std::isfinite(h.y) || !std::isfinite(h.z) || h.x <= 0 || h.y <= 0 || h.z <= 0) return 0;
    const std::size_t before = out.size();
    if (volume.shape == ProceduralVolumeShape::Box) {
        math::Vec3 c[8];
        for (int i = 0; i < 8; ++i)
            c[i] = world.transform_point({(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
        static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                              {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& e : kEdges)
            out.emplace_back(c[e[0]], c[e[1]]);
        return out.size() - before;
    }
    const int n = std::clamp(segments, 3, 1024);
    const auto point = [&](int axis, int i) {
        const float a = 6.2831853f * static_cast<float>(i % n) / static_cast<float>(n);
        const float u = std::cos(a), v = std::sin(a);
        const math::Vec3 local = axis == 0   ? math::Vec3{0, u * h.y, v * h.z}
                                 : axis == 1 ? math::Vec3{u * h.x, 0, v * h.z}
                                             : math::Vec3{u * h.x, v * h.y, 0};
        return world.transform_point(local);
    };
    for (int axis = 0; axis < 3; ++axis)
        for (int i = 0; i < n; ++i)
            out.emplace_back(point(axis, i), point(axis, i + 1));
    return out.size() - before;
}
std::uint64_t scene_volume_revision(scene::Scene& scene, std::span<const std::string> names) {
    return volume_revision(scene, &names);
}

const ProceduralGraphSystem::Reads* ProceduralGraphSystem::reads(const std::string& path) const {
    const auto it = reads_.find(path);
    return it == reads_.end() ? nullptr : &it->second;
}

namespace {
std::uint64_t settings_hash(const ProceduralGraphComponent& c, std::uint64_t revision, std::uint64_t surface,
                            std::uint64_t splines) {
    std::uint64_t h = fnv1a64(c.graph);
    h = fnv1a64(c.default_primitive, h ^ (static_cast<std::uint64_t>(c.seed) * 0x9e3779b97f4a7c15ull));
    h ^= (c.project ? 0x51ull : 0x17ull) + (c.enabled ? 0x2300ull : 0x4100ull);
    h = fnv1a64(std::to_string(revision), h);
    if (c.project && c.enabled) h = fnv1a64(std::to_string(surface), h);
    if (splines != 0) h = fnv1a64(std::to_string(splines), h);
    return h == 0 ? 1 : h;
}
} // namespace

std::uint32_t ProceduralGraphSystem::update(scene::Scene& scene) {
    auto& w = scene.world();
    stats_ = {};
    stats_.graphs = static_cast<std::uint32_t>(w.count<ProceduralGraphComponent>());
    if (stats_.graphs == 0) return 0;
    const std::uint64_t surface = settings_.surface_revision ? settings_.surface_revision(scene) : 0;
    // Graphs follow edits to the splines and meshes they name, and no others (ADR-2505,
    // ADR-2519, ADR-2680). Each set of names is hashed once per update.
    std::map<std::vector<std::string>, std::uint64_t> spline_revs, mesh_revs, volume_revs;
    const auto splines_for = [&](const ProceduralGraphComponent& c) -> std::uint64_t {
        if (!c.enabled) return 0;
        const Reads* r = reads(c.graph);
        if (!r) return 0;
        std::uint64_t h = 0;
        if (!r->splines.empty()) {
            auto [it, fresh] = spline_revs.try_emplace(r->splines, 0);
            if (fresh) it->second = scene_spline_revision(scene, r->splines);
            h = it->second;
        }
        if (!r->meshes.empty()) {
            auto [it, fresh] = mesh_revs.try_emplace(r->meshes, 0);
            if (fresh) it->second = scene_mesh_revision(scene, r->meshes);
            h = (h ^ it->second) * 0x100000001b3ull + 1;
        }
        if (!r->volumes.empty()) { // ADR-2681
            auto [it, fresh] = volume_revs.try_emplace(r->volumes, 0);
            if (fresh) it->second = scene_volume_revision(scene, r->volumes);
            h = (h ^ it->second) * 0x100000001b3ull + 3;
        }
        return h;
    };
    ++updates_;
    if (last_surface_ && *last_surface_ != surface) surface_changed_ = updates_;
    last_surface_ = surface;
    // A surface still being edited: projecting components keep their points until it settles.
    const bool settling = settings_.surface_settle_updates > 0 && surface_changed_ != 0 &&
                          updates_ - surface_changed_ < settings_.surface_settle_updates;
    std::vector<std::pair<std::uint64_t, Entity>> stale; // (first stale update, entity)
    std::unordered_map<std::uint64_t, std::uint64_t> since;
    w.each<ProceduralGraphComponent>([&](Entity e, ProceduralGraphComponent& c) {
        if (c.built == settings_hash(c, revision_, surface, splines_for(c))) return;
        const auto it = stale_since_.find(e.bits());
        const std::uint64_t first = it == stale_since_.end() ? updates_ : it->second;
        since.emplace(e.bits(), first);
        if (settling && c.project && c.enabled)
            ++stats_.pending;
        else
            stale.emplace_back(first, e);
    });
    stale_since_ = std::move(since);
    if (stale.empty()) return 0;
    // Longest-waiting first, so a component that goes stale every update cannot starve the rest.
    std::stable_sort(stale.begin(), stale.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    GAMUT_PROFILE_SCOPE("procgen.graphs");
    const auto now = [this] {
        if (settings_.clock) return settings_.clock();
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const double started = settings_.rebuild_budget_seconds > 0 ? now() : 0.0;
    for (std::size_t i = 0; i < stale.size(); ++i) {
        const Entity owner = stale[i].second;
        if (i > 0 && settings_.rebuild_budget_seconds > 0 && now() - started >= settings_.rebuild_budget_seconds) {
            stats_.pending += static_cast<std::uint32_t>(stale.size() - i);
            break;
        }
        stale_since_.erase(owner.bits());
        // Earlier objects stay until the new points are known, so the ones whose point survived
        // can be moved instead of spawned again (ADR-2693); any other outcome clears them.
        const auto clear = [&](bool keep_points) {
            for (const Entity child : scene.children(owner))
                if (w.get<scene::TransientComponent>(child) && !(keep_points && w.get<ProceduralPointComponent>(child)))
                    scene.destroy(child);
        };
        auto* found = w.get<ProceduralGraphComponent>(owner);
        if (!found) {
            clear(false);
            continue;
        }
        const ProceduralGraphComponent c = *found; // copy: spawning may move component storage
        found->built = settings_hash(c, revision_, surface, 0);
        ++stats_.built;
        if (!c.enabled || c.graph.empty()) {
            clear(false);
            continue;
        }
        auto g = graph(c.graph);
        if (const Reads* r = g ? reads(c.graph) : nullptr; r && r->any())
            if (auto* again = w.get<ProceduralGraphComponent>(owner)) again->built = settings_hash(c, revision_, surface, splines_for(c));
        if (!g) {
            clear(false);
            ++stats_.failed;
            GAMUT_LOG_WARN("procgen", "procedural graph '{}': {}", c.graph, g.error().message);
            continue;
        }
        graph::ProceduralContext ctx;
        ctx.seed = c.seed;
        if (c.project && settings_.surface) ctx.surface = settings_.surface(scene);
        ctx.splines = scene_spline_lookup(scene);
        if (settings_.mesh_data) ctx.meshes = scene_mesh_lookup(scene, settings_.mesh_data);
        ctx.volumes = scene_volume_lookup(scene);
        graph::ProceduralResult result = graph::evaluate_procedural_graph(**g, ctx);
        if (!result.ok()) {
            clear(false);
            ++stats_.failed;
            GAMUT_LOG_WARN("procgen", "procedural graph '{}': {}", c.graph, result.error_text());
            continue;
        }
        clear(true);
        // World -> owner space (translation and rotation; see the header about scale).
        const math::Mat4 to_local = math::inverse(scene.world_matrix(owner));
        for (graph::ProceduralPoint& p : result.points) {
            p.position = to_local.transform_point(p.position);
            const Vec3 up = to_local.transform_vector(p.up);
            if (math::length(up) > 1e-6f) p.up = math::normalize(up);
        }
        PcgSpawnOptions options;
        options.resolve = settings_.resolve;
        options.prefabs = settings_.prefabs;
        options.default_primitive = c.default_primitive;
        options.reuse = true; // graph edits and reloads too: surviving points keep their objects (ADR-2693)
        if (!asset_revisions_.empty())
            options.asset_revision = [this](std::string_view asset) -> std::uint64_t {
                const auto it = asset_revisions_.find(std::string(asset));
                return it == asset_revisions_.end() ? 0 : it->second;
            };
        const PcgSpawnStats spawned = spawn_procedural_points(scene, owner, result, options);
        stats_.points += spawned.spawned;
        stats_.reused += spawned.reused;
        stats_.unresolved += spawned.unresolved;
    }
    return stats_.built;
}

void add_procedural_graph_systems(gameplay::Simulation& sim, ProceduralGraphSystem& system) {
    ProceduralGraphSystem* sys = &system;
    sim.add_system("procgen.graphs", gameplay::Phase::PreUpdate,
                   [sys](scene::Scene& scene, const gameplay::FrameTime&) { (void)sys->update(scene); });
}

} // namespace gamut::procgen
