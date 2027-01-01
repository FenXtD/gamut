// SPDX-License-Identifier: Apache-2.0
// Spawning procedural graph points into a scene (ADR-2501).
#include "gamut/procgen/pcg.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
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

PcgSpawnStats spawn_procedural_points(scene::Scene& scene, Entity parent, const graph::ProceduralResult& result,
                                      const PcgSpawnOptions& options) {
    GAMUT_PROFILE_SCOPE("procgen.spawn_procedural_points");
    PcgSpawnStats stats;
    std::vector<std::optional<AssetPlan>> plans(std::max<std::size_t>(1, result.assets.size()));
    auto& w = scene.world();
    for (std::size_t i = 0; i < result.points.size(); ++i) {
        const graph::ProceduralPoint& p = result.points[i];
        const std::size_t a = p.asset < plans.size() ? p.asset : 0;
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
        if (auto* t = w.get<scene::Transform>(e)) {
            t->position = p.position;
            t->rotation = procedural_point_rotation(p.up, p.yaw) * t->rotation;
            t->scale = t->scale * p.scale;
        }
        ++stats.spawned;
    }
    return stats;
}

} // namespace gamut::procgen
