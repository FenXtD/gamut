// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameplay/sim_lod.hpp"

#include "gamut/core/profiler.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <vector>

namespace gamut::gameplay {

namespace {

math::Vec3 world_position(const scene::WorldTransform& w) noexcept {
    const math::Vec4& t = w.matrix[3];
    return {t.x, t.y, t.z};
}

// Spreads due frames of neighbouring entity indices across the interval (Knuth multiplicative hash).
std::uint32_t stagger_of(scene::Entity e) noexcept { return (e.index * 2654435761u) >> 8; }

struct Source {
    math::Vec3 position;
    float scale{1.0f};
};

} // namespace

void register_simulation_lod_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using C = SimulationLodComponent;
        scene::Schema<C>("SimulationLod", "Gameplay")
            .field(&C::bias, "bias",
                   {.min = -10000, .max = 10000, .speed = 0.5f, .label = "Distance Bias",
                    .tooltip = "Metres added to the distance to the nearest source; negative keeps the entity detailed further away"})
            .field(&C::always_full, "always_full",
                   {.label = "Always Full Rate", .tooltip = "Update every frame regardless of distance (player, bosses)"})
            .commit();
        using S = SimulationLodSource;
        scene::Schema<S>("SimulationLodSource", "Gameplay")
            .field(&S::radius_scale, "radius_scale",
                   {.min = 0.01f, .max = 100, .speed = 0.01f, .label = "Radius Scale",
                    .tooltip = "Multiplies every simulation LOD distance around this source"})
            .field(&S::enabled, "enabled")
            .commit();
        using G = SimulationLodSettingsComponent;
        scene::Schema<G>("SimulationLodSettings", "Gameplay")
            .field(&G::enabled, "enabled", {.tooltip = "Off: every entity with Simulation LOD updates every frame"})
            .field(&G::near_distance, "near_distance",
                   {.min = 0.01f, .max = 100000, .speed = 0.5f, .label = "Full Rate Within",
                    .tooltip = "Metres from the nearest source within which entities stay in tier 0"})
            .field(&G::mid_distance, "mid_distance",
                   {.min = 0.01f, .max = 100000, .speed = 0.5f, .label = "Tier 1 Within", .tooltip = "Upper distance of tier 1"})
            .field(&G::far_distance, "far_distance",
                   {.min = 0.01f, .max = 100000, .speed = 0.5f, .label = "Tier 2 Within",
                    .tooltip = "Upper distance of tier 2; farther entities are in tier 3"})
            .field(&G::near_interval, "near_interval", {.min = 1, .max = 240, .label = "Tier 0 Interval", .tooltip = "Frames between updates"})
            .field(&G::mid_interval, "mid_interval", {.min = 1, .max = 240, .label = "Tier 1 Interval", .tooltip = "Frames between updates"})
            .field(&G::far_interval, "far_interval", {.min = 1, .max = 240, .label = "Tier 2 Interval", .tooltip = "Frames between updates"})
            .field(&G::distant_interval, "distant_interval",
                   {.min = 1, .max = 240, .label = "Tier 3 Interval", .tooltip = "Frames between updates"})
            .field(&G::hysteresis, "hysteresis",
                   {.min = 0, .max = 0.9f, .speed = 0.01f,
                    .tooltip = "Fraction of a boundary an entity must cross beyond it before it changes tier"})
            .field(&G::camera_fallback, "camera_fallback",
                   {.label = "Camera Fallback", .tooltip = "Use the primary camera when no SimulationLodSource is enabled"})
            .commit();
    });
}

SimulationLodSettings& simulation_lod_settings(scene::Scene& scene) {
    auto& w = scene.world();
    if (auto* s = w.resource<SimulationLodSettings>()) return *s;
    return w.set_resource<SimulationLodSettings>();
}

SimulationLodSettings simulation_lod_settings_from(const SimulationLodSettingsComponent& c) noexcept {
    SimulationLodSettings s;
    s.enabled = c.enabled;
    const auto finite_or = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    float prev = 0.01f;
    const std::array<float, kSimulationLodTiers - 1> raw{c.near_distance, c.mid_distance, c.far_distance};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        prev = std::max(finite_or(raw[i], s.distances[i]), prev);
        s.distances[i] = prev;
    }
    const std::array<std::uint32_t, kSimulationLodTiers> iv{c.near_interval, c.mid_interval, c.far_interval, c.distant_interval};
    for (std::size_t i = 0; i < kSimulationLodTiers; ++i) s.intervals[i] = std::clamp<std::uint32_t>(iv[i], 1, 240);
    s.hysteresis = std::clamp(finite_or(c.hysteresis, 0.1f), 0.0f, 0.9f);
    s.camera_fallback = c.camera_fallback;
    return s;
}

SimulationLodSettingsComponent simulation_lod_settings_component(const SimulationLodSettings& s) noexcept {
    SimulationLodSettingsComponent c;
    c.enabled = s.enabled;
    c.near_distance = s.distances[0];
    c.mid_distance = s.distances[1];
    c.far_distance = s.distances[2];
    c.near_interval = s.intervals[0];
    c.mid_interval = s.intervals[1];
    c.far_interval = s.intervals[2];
    c.distant_interval = s.intervals[3];
    c.hysteresis = s.hysteresis;
    c.camera_fallback = s.camera_fallback;
    return c;
}

scene::Entity simulation_lod_settings_entity(scene::Scene& scene) {
    scene::Entity found{};
    scene.world().each<SimulationLodSettingsComponent>([&](scene::Entity e, const SimulationLodSettingsComponent&) {
        if (found.is_null()) found = e;
    });
    return found;
}

const SimulationLodStats* simulation_lod_stats(const scene::Scene& scene) noexcept {
    return const_cast<scene::Scene&>(scene).world().resource<SimulationLodStats>();
}

std::uint8_t simulation_lod_tier(const SimulationLodSettings& s, float distance, std::uint8_t current,
                                 bool placed) noexcept {
    if (!std::isfinite(distance)) return static_cast<std::uint8_t>(kSimulationLodTiers - 1);
    std::uint8_t raw = 0;
    while (raw < kSimulationLodTiers - 1 && distance > s.distances[raw]) ++raw;
    if (!placed) return raw;
    const float h = std::clamp(s.hysteresis, 0.0f, 0.9f);
    std::uint8_t t = std::min<std::uint8_t>(current, kSimulationLodTiers - 1);
    while (t < kSimulationLodTiers - 1 && distance > s.distances[t] * (1.0f + h)) ++t;
    while (t > 0 && distance < s.distances[t - 1u] * (1.0f - h)) --t;
    return t;
}

void update_simulation_lod(scene::Scene& scene, const FrameTime& t) {
    GAMUT_PROFILE_SCOPE("simlod.assign");
    auto& w = scene.world();
    // The authored settings apply even before any entity opts in, so scripts and tools that read
    // simulation_lod_settings() see the scene's values from the first frame.
    if (w.count<SimulationLodSettingsComponent>() > 0) {
        const scene::Entity se = simulation_lod_settings_entity(scene);
        if (const auto* authored = w.get<SimulationLodSettingsComponent>(se))
            simulation_lod_settings(scene) = simulation_lod_settings_from(*authored);
    }
    if (w.count<SimulationLodComponent>() == 0) return;
    if (game_paused(scene)) return;
    const SimulationLodSettings& settings = simulation_lod_settings(scene);
    SimulationLodStats* stats = w.resource<SimulationLodStats>();
    if (!stats) stats = &w.set_resource<SimulationLodStats>();
    *stats = {};
    stats->frame = t.frame;

    std::vector<Source> sources;
    w.each<SimulationLodSource, scene::WorldTransform>([&](const SimulationLodSource& s, const scene::WorldTransform& wt) {
        if (s.enabled) sources.push_back({world_position(wt), std::max(s.radius_scale, 0.01f)});
    });
    if (sources.empty() && settings.camera_fallback)
        w.each<scene::CameraComponent, scene::WorldTransform>([&](const scene::CameraComponent& c, const scene::WorldTransform& wt) {
            if (c.primary) sources.push_back({world_position(wt), 1.0f});
        });
    stats->sources = static_cast<std::uint32_t>(sources.size());

    const float dt = std::isfinite(t.dt) && t.dt > 0 ? t.dt : 0.0f;
    const bool lod = settings.enabled && !sources.empty();
    w.each<SimulationLodComponent>([&](scene::Entity e, SimulationLodComponent& c) {
        ++stats->entities;
        c.pending_dt += dt;
        const scene::WorldTransform* wt = w.get<scene::WorldTransform>(e);
        std::uint8_t tier = 0;
        if (lod && !c.always_full && wt) {
            const math::Vec3 p = world_position(*wt);
            // Distance in units of each source's scale, so a scaled-up source widens every tier.
            float best = std::numeric_limits<float>::infinity();
            for (const Source& s : sources) best = std::min(best, math::length(p - s.position) / s.scale);
            c.distance = std::max(best + c.bias, 0.0f);
            tier = simulation_lod_tier(settings, c.distance, c.tier, c.placed);
        } else {
            c.distance = 0;
        }
        if (c.placed && tier != c.tier) ++stats->tier_changes;
        if (!c.placed) c.stagger = stagger_of(e);
        c.placed = true;
        c.tier = tier;
        ++stats->tiers[tier];
        const std::uint32_t interval = std::max<std::uint32_t>(settings.intervals[tier], 1);
        c.due = interval == 1 || (t.frame + c.stagger) % interval == 0;
        if (c.due) {
            c.due_dt = c.pending_dt;
            c.pending_dt = 0;
            ++stats->due;
        } else {
            c.due_dt = 0;
        }
    });
}

LodTick simulation_lod_tick(scene::Scene& scene, scene::Entity e, float frame_dt) noexcept {
    return simulation_lod_tick(scene.world().get<SimulationLodComponent>(e), frame_dt);
}

} // namespace gamut::gameplay
