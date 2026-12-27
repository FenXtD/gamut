// SPDX-License-Identifier: Apache-2.0
// Post-process volumes (ADR-0418): blend environment overrides by camera position.
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/post_volume_outline.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace gamut::gameplay {

float post_volume_factor(const PostProcessVolumeComponent& v, const math::Mat4& world, math::Vec3 eye) {
    if (!v.enabled) return 0.0f;
    const float weight = std::clamp(v.weight, 0.0f, 1.0f);
    if (v.global || weight <= 0.0f) return weight;
    // Closest point of the (oriented, scaled) shape in local space, measured back in world units.
    const math::Vec3 local = math::inverse(world).transform_point(eye);
    math::Vec3 closest = local;
    if (v.shape == PostVolumeShape::Sphere) {
        const float r = std::max(v.radius, 0.0f);
        const float len = math::length(local);
        if (len > r) closest = len > 1e-6f ? local * (r / len) : math::Vec3{};
    } else {
        const math::Vec3 half = v.size * 0.5f;
        closest = {std::clamp(local.x, -half.x, half.x), std::clamp(local.y, -half.y, half.y), std::clamp(local.z, -half.z, half.z)};
    }
    const float d = math::length(world.transform_point(closest) - eye);
    if (d <= 1e-5f) return weight;
    if (v.blend_distance <= 0.0f || d >= v.blend_distance) return 0.0f;
    return weight * (1.0f - d / v.blend_distance);
}

std::size_t post_volume_outline(const PostProcessVolumeComponent& v, const math::Mat4& world,
                                std::vector<std::pair<math::Vec3, math::Vec3>>& out, int segments) {
    if (v.global) return 0;
    const std::size_t before = out.size();
    if (v.shape == PostVolumeShape::Sphere) {
        const float r = std::max(v.radius, 0.0f);
        const int n = std::clamp(segments, 8, 1024);
        for (int axis = 0; axis < 3; ++axis) {
            const auto at = [&](int i) {
                const float a = 6.28318530718f * static_cast<float>(i) / static_cast<float>(n);
                const float c = r * std::cos(a), s = r * std::sin(a);
                const math::Vec3 p = axis == 0 ? math::Vec3{0, c, s} : axis == 1 ? math::Vec3{c, 0, s} : math::Vec3{c, s, 0};
                return world.transform_point(p);
            };
            math::Vec3 prev = at(0);
            for (int i = 1; i <= n; ++i) {
                const math::Vec3 next = at(i);
                out.emplace_back(prev, next);
                prev = next;
            }
        }
    } else {
        const math::Vec3 h = v.size * 0.5f;
        math::Vec3 c[8];
        for (int i = 0; i < 8; ++i) c[i] = world.transform_point({(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
        static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& e : kEdges) out.emplace_back(c[e[0]], c[e[1]]);
    }
    return out.size() - before;
}

std::size_t post_volume_blend_outline(const PostProcessVolumeComponent& v, const math::Mat4& world,
                                      std::vector<std::pair<math::Vec3, math::Vec3>>& out, int segments) {
    if (v.global || !(v.blend_distance > 0.0f) || !std::isfinite(v.blend_distance)) return 0;
    // Local units per metre along each axis of the entity, so the growth is in world metres.
    const auto grow = [&](math::Vec3 axis) {
        const float len = math::length(world.transform_vector(axis));
        return len > 1e-6f ? v.blend_distance / len : 0.0f;
    };
    const math::Vec3 g{grow({1, 0, 0}), grow({0, 1, 0}), grow({0, 0, 1})};
    const std::size_t before = out.size();
    if (v.shape == PostVolumeShape::Sphere) {
        const float r = std::max(v.radius, 0.0f);
        const math::Vec3 radii{r + g.x, r + g.y, r + g.z};
        const int n = std::clamp(segments, 8, 1024);
        for (int axis = 0; axis < 3; ++axis) {
            const auto at = [&](int i) {
                const float a = 6.28318530718f * static_cast<float>(i) / static_cast<float>(n);
                const float c = std::cos(a), s = std::sin(a);
                const math::Vec3 p = axis == 0   ? math::Vec3{0, c * radii.y, s * radii.z}
                                     : axis == 1 ? math::Vec3{c * radii.x, 0, s * radii.z}
                                                 : math::Vec3{c * radii.x, s * radii.y, 0};
                return world.transform_point(p);
            };
            math::Vec3 prev = at(0);
            for (int i = 1; i <= n; ++i) {
                const math::Vec3 next = at(i);
                out.emplace_back(prev, next);
                prev = next;
            }
        }
    } else {
        PostProcessVolumeComponent grown = v;
        grown.size = {v.size.x + 2.0f * g.x, v.size.y + 2.0f * g.y, v.size.z + 2.0f * g.z};
        (void)post_volume_outline(grown, world, out, segments);
    }
    return out.size() - before;
}

namespace {
float mix(float a, float b, float t) { return a + (b - a) * t; }
math::Color mix(math::Color a, math::Color b, float t) {
    return {mix(a.r, b.r, t), mix(a.g, b.g, t), mix(a.b, b.b, t), mix(a.a, b.a, t)};
}
} // namespace

EnvironmentComponent blend_post_volumes(scene::Scene& scene, const EnvironmentComponent& base, math::Vec3 eye) {
    struct Applied {
        const PostProcessVolumeComponent* v;
        float f;
        std::int32_t priority;
        std::size_t order;
    };
    std::vector<Applied> applied;
    scene.world().each<PostProcessVolumeComponent>([&](scene::Entity e, const PostProcessVolumeComponent& v) {
        const float f = post_volume_factor(v, scene.world_matrix(e), eye);
        if (f > 0.0f) applied.push_back({&v, f, v.priority, applied.size()});
    });
    if (applied.empty()) return base;
    std::stable_sort(applied.begin(), applied.end(), [](const Applied& a, const Applied& b) { return a.priority < b.priority; });
    EnvironmentComponent env = base;
    for (const Applied& a : applied) {
        const PostProcessVolumeComponent& v = *a.v;
        const float f = a.f;
        if (v.override_exposure) env.exposure_compensation = mix(env.exposure_compensation, v.exposure_compensation, f);
        if (v.override_color) {
            env.saturation = mix(env.saturation, v.saturation, f);
            env.contrast = mix(env.contrast, v.contrast, f);
            env.white_balance = mix(env.white_balance, v.white_balance, f);
            env.white_balance_tint = mix(env.white_balance_tint, v.white_balance_tint, f);
        }
        if (v.override_vignette) env.vignette = mix(env.vignette, v.vignette, f);
        if (v.override_bloom) {
            env.bloom_intensity = mix(env.bloom_intensity, v.bloom_intensity, f);
            env.bloom_threshold = mix(env.bloom_threshold, v.bloom_threshold, f);
        }
        if (v.override_lens) {
            env.lens_distortion = mix(env.lens_distortion, v.lens_distortion, f);
            env.chromatic_aberration = mix(env.chromatic_aberration, v.chromatic_aberration, f);
            env.film_grain = mix(env.film_grain, v.film_grain, f);
        }
        if (v.override_fog) {
            env.fog_color = mix(env.fog_color, v.fog_color, f);
            env.fog_start = mix(env.fog_start, v.fog_start, f);
            env.fog_end = mix(env.fog_end, v.fog_end, f);
            env.fog_density = mix(env.fog_density, v.fog_density, f);
        }
        if (v.override_ao) env.ao_intensity = mix(env.ao_intensity, v.ao_intensity, f);
        if (v.override_sky) {
            env.sky_zenith = mix(env.sky_zenith, v.sky_zenith, f);
            env.sky_horizon = mix(env.sky_horizon, v.sky_horizon, f);
            env.ground = mix(env.ground, v.ground, f);
            env.ambient_intensity = mix(env.ambient_intensity, v.ambient_intensity, f);
            env.environment_intensity = mix(env.environment_intensity, v.environment_intensity, f);
        }
        if (v.override_shadows) {
            env.shadow_distance = mix(env.shadow_distance, v.shadow_distance, f);
            env.contact_shadow_length = mix(env.contact_shadow_length, v.contact_shadow_length, f);
            env.contact_shadow_thickness = mix(env.contact_shadow_thickness, v.contact_shadow_thickness, f);
        }
        if (v.override_volumetric_fog) {
            // Fog the Environment lacks fades in from zero density; fog the volume turns off fades out.
            if (!env.volumetric_fog) {
                env.volumetric_fog = true;
                env.volumetric_density = 0.0f;
                env.volumetric_height = v.volumetric_height;
                env.volumetric_falloff = v.volumetric_falloff;
                env.volumetric_albedo = v.volumetric_albedo;
                env.volumetric_anisotropy = v.volumetric_anisotropy;
                env.volumetric_noise = v.volumetric_noise;
            }
            env.volumetric_density = mix(env.volumetric_density, v.volumetric_fog ? v.volumetric_density : 0.0f, f);
            if (v.volumetric_fog) {
                env.volumetric_height = mix(env.volumetric_height, v.volumetric_height, f);
                env.volumetric_falloff = mix(env.volumetric_falloff, v.volumetric_falloff, f);
                env.volumetric_albedo = mix(env.volumetric_albedo, v.volumetric_albedo, f);
                env.volumetric_anisotropy = mix(env.volumetric_anisotropy, v.volumetric_anisotropy, f);
                env.volumetric_noise = mix(env.volumetric_noise, v.volumetric_noise, f);
            }
        }
        if (v.override_clouds) {
            if (!env.clouds) {
                env.clouds = true;
                env.cloud_coverage = 0.0f;
                env.cloud_density = v.cloud_density;
                env.cloud_shadows = v.cloud_shadows;
            }
            env.cloud_coverage = mix(env.cloud_coverage, v.clouds ? v.cloud_coverage : 0.0f, f);
            if (v.clouds) {
                env.cloud_density = mix(env.cloud_density, v.cloud_density, f);
                env.cloud_shadows = mix(env.cloud_shadows, v.cloud_shadows, f);
            }
        }
        if (v.override_weather) {
            using P = EnvironmentComponent::Precipitation;
            if (env.precipitation == P::None && v.precipitation != P::None) {
                env.precipitation = v.precipitation;
                env.precipitation_intensity = 0.0f;
            } else if (v.precipitation != P::None && f >= 0.5f) {
                env.precipitation = v.precipitation; // rain to snow switches halfway through the fade
            }
            env.precipitation_intensity =
                mix(env.precipitation_intensity, v.precipitation == P::None ? 0.0f : v.precipitation_intensity, f);
            env.wetness = mix(env.wetness, v.wetness, f);
            env.puddles = mix(env.puddles, v.puddles, f);
        }
    }
    return env;
}

} // namespace gamut::gameplay
