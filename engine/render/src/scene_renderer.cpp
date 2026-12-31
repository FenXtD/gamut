// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/scene_renderer.hpp"
#include "gamut/render/white_balance.hpp"

#include "gamut/render/image.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/lru.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/render/builtin_shaders.hpp"
#include "gamut/render/light_clusters.hpp"
#include "gamut/render/temporal.hpp"

#include <algorithm>
#include <bit>
#include <array>
#include <limits>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>
#include <type_traits>
#include <thread>

namespace gamut::render {
using namespace math;

namespace {
// std140-compatible uniform blocks; must match engine/render/shaders.
struct FrameUniforms {
    Mat4 view_proj;
};
struct MotionUniforms {
    Mat4 view_proj, prev_view_proj;
};
// Per-instance data of the motion vector pass (vertex buffer slot 1): current model matrix columns
// (locations 4..7), previous model matrix as three affine rows (8..10) and, for skinned draws, the
// current / previous palette bases (13).
struct MotionInstance {
    Mat4 model;
    Vec4 prev_rows[3];
    Vec4 params;
};
static_assert(sizeof(MotionInstance) == 128);
// Per-instance vertex data (vertex buffer slot 1, locations 4..10): model matrix columns, then
// the inverse-transpose 3x3 normal matrix as three padded columns.
struct InstanceData {
    Mat4 model;
    Vec4 normal[3];
};
static_assert(sizeof(InstanceData) == 112);
// Per-instance data of the vertex-function motion pass (ADR-0244, vertex buffer slot 1): this
// frame's instance exactly as the forward pass reads it (locations 4..10; normal[1].w holds the
// previous palette base of a skinned draw), then the previous model as three affine rows
// (locations 3, 14, 15).
struct VertexMotionInstance {
    InstanceData current;
    Vec4 prev_rows[3];
};
static_assert(sizeof(VertexMotionInstance) == 160);

// normal[0].w carries the first joint matrix of a skinned instance (exact as float up to 2^24);
// normal[1].w and normal[2].w the lightmap uv offset of a lightmapped one (ADR-0135).
InstanceData make_instance(const Mat4& model, std::uint32_t palette = 0, Vec2 lightmap_offset = {}) {
    InstanceData d;
    d.model = model;
    if (model.c[0].w == 0.0f && model.c[1].w == 0.0f && model.c[2].w == 0.0f && model.c[3].w == 1.0f) {
        // Affine (every TRS): the inverse's 3x3 block has rows (b x c, c x a, a x b) / det of the
        // basis columns a, b, c, the same cofactors and reciprocal as inverse(), without the
        // 4x4 expansion. Columns of transpose(inverse) are those rows.
        const Vec3 a = model.c[0].xyz(), b = model.c[1].xyz(), c = model.c[2].xyz();
        const Vec3 r0 = cross(b, c), r1 = cross(c, a), r2 = cross(a, b);
        float det = a.x * r0.x + a.y * r0.y + a.z * r0.z;
        if (std::fabs(det) < 1e-30f) {
            for (int i = 0; i < 3; ++i) d.normal[i] = Vec4(i == 0 ? 1.0f : 0.0f, i == 1 ? 1.0f : 0.0f, i == 2 ? 1.0f : 0.0f, 0.0f);
        } else {
            det = 1.0f / det;
            d.normal[0] = Vec4(r0.x * det, r0.y * det, r0.z * det, 0.0f);
            d.normal[1] = Vec4(r1.x * det, r1.y * det, r1.z * det, 0.0f);
            d.normal[2] = Vec4(r2.x * det, r2.y * det, r2.z * det, 0.0f);
        }
    } else {
        const Mat4 n = transpose(inverse(model));
        for (int i = 0; i < 3; ++i) d.normal[i] = Vec4(n[i].x, n[i].y, n[i].z, 0.0f);
    }
    d.normal[0].w = static_cast<float>(palette);
    d.normal[1].w = lightmap_offset.x;
    d.normal[2].w = lightmap_offset.y;
    return d;
}

// Retained instance group lookup by id (slot + generation, ADR-0162); nullptr when stale.
template <class Groups> auto* find_group(Groups& groups, std::uint32_t id) noexcept {
    const std::uint32_t slot = (id & 0xFFFFu);
    using G = std::remove_reference_t<decltype(groups[0])>;
    if (slot == 0 || slot > groups.size()) return static_cast<G*>(nullptr);
    auto& g = groups[slot - 1];
    return g.live && g.generation == (id >> 16) ? &g : static_cast<G*>(nullptr);
}

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

// Every Material field as 32-bit words (floats by bit pattern), in a fixed layout: equal
// signatures mean identical materials, and the hash covers all of it (ADR-0229).
// A new Material field changes its size: add it to pack_material and same_material, then here.
static_assert(sizeof(void*) != 8 || sizeof(Material) == 344, "pack_material and same_material must cover every Material field");
void pack_material(const Material& m, SceneRenderer::MaterialSignature& sig) noexcept {
    std::uint32_t* w = sig.words.data();
    std::size_t n = 0;
    const auto f = [&](float v) { std::memcpy(&w[n++], &v, sizeof v); };
    const auto t = [&](rhi::TextureHandle h) {
        w[n++] = h.index;
        w[n++] = h.generation;
    };
    f(m.base_color.r), f(m.base_color.g), f(m.base_color.b), f(m.base_color.a);
    f(m.emissive.r), f(m.emissive.g), f(m.emissive.b), f(m.emissive.a);
    f(m.emissive_strength), f(m.metallic), f(m.roughness), f(m.normal_scale), f(m.alpha_cutoff);
    f(m.uv_scale.x), f(m.uv_scale.y), f(m.uv_offset.x), f(m.uv_offset.y), f(m.coverage_response);
    f(m.occlusion_strength), f(m.triplanar_sharpness), f(m.clearcoat), f(m.clearcoat_roughness), f(m.responsive);
    f(m.sheen_color.x), f(m.sheen_color.y), f(m.sheen_color.z), f(m.sheen_roughness), f(m.anisotropy), f(m.anisotropy_rotation);
    f(m.subsurface_color.x), f(m.subsurface_color.y), f(m.subsurface_color.z), f(m.subsurface_thickness), f(m.subsurface_radius),
        f(m.subsurface_skin ? 1.0f : 0.0f), f(m.anti_tiling),
        f(m.max_vertex_offset), f(m.peripheral_inner_deg), f(m.peripheral_outer_deg), f(m.hair_tilt), f(m.hair_scatter),
        f(m.hair_shadow_density);
    t(m.base_color_texture), t(m.metallic_roughness_texture), t(m.normal_texture), t(m.emissive_texture);
    w[n++] = (m.double_sided ? 1u : 0u) | (m.unlit ? 2u : 0u) | (m.cast_shadows ? 4u : 0u) | (m.nearest_filter ? 8u : 0u) |
             (m.vertex_alpha_coverage_mask ? 16u : 0u) | (m.shadow_only ? 32u : 0u) | (m.triplanar ? 64u : 0u) | (m.triplanar_object ? 128u : 0u) |
             (std::uint32_t{static_cast<std::uint8_t>(m.blend)} << 8) | (static_cast<std::uint32_t>(m.shader_texture_count) << 16) |
             (m.reflection_only ? 1u << 24 : 0u) | (m.main_only ? 1u << 25 : 0u) | (m.hair ? 1u << 26 : 0u) |
             (m.surface_never_discards ? 1u << 27 : 0u) | (std::uint32_t{m.shader_texture_arrays & 15u} << 28);
    w[n++] = m.surface_shader.index;
    w[n++] = m.surface_shader.generation;
    const auto stage = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(m.vertex_stage));
    w[n++] = static_cast<std::uint32_t>(stage);
    w[n++] = static_cast<std::uint32_t>(stage >> 32);
    for (const Vec4& p : m.shader_params) f(p.x), f(p.y), f(p.z), f(p.w);
    for (const rhi::TextureHandle& h : m.shader_textures) t(h);
    while (n < sig.words.size()) w[n++] = 0;
}

std::uint64_t signature_hash(const SceneRenderer::MaterialSignature& sig) noexcept {
    // Four independent add-multiply lanes over 64-bit word pairs (short dependency chains), then a
    // final avalanche. Collisions only cost a signature compare in intern_material.
    static_assert(sizeof(sig.words) % 32 == 0);
    std::uint64_t l[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
    const unsigned char* p = reinterpret_cast<const unsigned char*>(sig.words.data());
    for (std::size_t i = 0; i < sizeof(sig.words); i += 32)
        for (std::size_t k = 0; k < 4; ++k) {
            std::uint64_t v;
            std::memcpy(&v, p + i + 8 * k, sizeof v);
            l[k] = (l[k] + v) * 0xFF51AFD7ED558CCDull;
            l[k] ^= l[k] >> 32;
        }
    std::uint64_t h = l[0] ^ (l[1] * 0x9E3779B97F4A7C15ull) ^ (l[2] * 0xC4CEB9FE1A85EC53ull) ^ (l[3] * 0xFF51AFD7ED558CCDull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return h;
}

std::uint64_t material_key(const Material& m) noexcept {
    SceneRenderer::MaterialSignature sig;
    pack_material(m, sig);
    return signature_hash(sig);
}

bool same_material(const Material& a, const Material& b) noexcept {
    auto eq = [](const Color& x, const Color& y) { return x.r == y.r && x.g == y.g && x.b == y.b && x.a == y.a; };
    return eq(a.base_color, b.base_color) && eq(a.emissive, b.emissive) && a.emissive_strength == b.emissive_strength &&
           a.metallic == b.metallic && a.roughness == b.roughness && a.normal_scale == b.normal_scale &&
           a.alpha_cutoff == b.alpha_cutoff && a.base_color_texture == b.base_color_texture &&
           a.metallic_roughness_texture == b.metallic_roughness_texture && a.normal_texture == b.normal_texture &&
           a.emissive_texture == b.emissive_texture && a.double_sided == b.double_sided && a.unlit == b.unlit &&
           a.cast_shadows == b.cast_shadows && a.uv_scale == b.uv_scale && a.uv_offset == b.uv_offset &&
           a.nearest_filter == b.nearest_filter && a.surface_shader == b.surface_shader && a.surface_never_discards == b.surface_never_discards &&
           a.vertex_stage == b.vertex_stage &&
           a.shader_texture_count == b.shader_texture_count && a.shader_textures == b.shader_textures &&
           a.shader_texture_arrays == b.shader_texture_arrays &&
           std::equal(a.shader_params.begin(), a.shader_params.end(), b.shader_params.begin(),
                      [](const Vec4& x, const Vec4& y) { return x.x == y.x && x.y == y.y && x.z == y.z && x.w == y.w; }) &&
           a.vertex_alpha_coverage_mask == b.vertex_alpha_coverage_mask && a.coverage_response == b.coverage_response &&
           a.occlusion_strength == b.occlusion_strength && a.blend == b.blend && a.shadow_only == b.shadow_only &&
           a.reflection_only == b.reflection_only && a.main_only == b.main_only &&
           a.triplanar == b.triplanar && a.triplanar_object == b.triplanar_object && a.triplanar_sharpness == b.triplanar_sharpness && a.clearcoat == b.clearcoat &&
           a.clearcoat_roughness == b.clearcoat_roughness && a.responsive == b.responsive && a.sheen_color == b.sheen_color &&
           a.sheen_roughness == b.sheen_roughness && a.anisotropy == b.anisotropy && a.anisotropy_rotation == b.anisotropy_rotation &&
           a.subsurface_color == b.subsurface_color && a.subsurface_thickness == b.subsurface_thickness &&
           a.subsurface_skin == b.subsurface_skin && a.subsurface_radius == b.subsurface_radius && a.anti_tiling == b.anti_tiling &&
           a.max_vertex_offset == b.max_vertex_offset && a.peripheral_inner_deg == b.peripheral_inner_deg &&
           a.peripheral_outer_deg == b.peripheral_outer_deg && a.hair == b.hair && a.hair_tilt == b.hair_tilt &&
           a.hair_scatter == b.hair_scatter && a.hair_shadow_density == b.hair_shadow_density;
}
// Peripheral visibility (ADR-0284): the share of a draw's pixels kept for a camera at `eye`
// looking along `forward` (unit), from the angle to `center`. 1 = solid (also when the feature is
// off), 0 = hidden. Smoothstep between the inner and outer angles.
float peripheral_keep(const Material& m, Vec3 eye, Vec3 forward, Vec3 center) noexcept {
    const float outer = m.peripheral_outer_deg;
    if (!(outer > 0.0f) || !std::isfinite(outer)) return 1.0f;
    const float inner = std::isfinite(m.peripheral_inner_deg) ? std::clamp(m.peripheral_inner_deg, 0.0f, outer) : 0.0f;
    const Vec3 to = center - eye;
    const float dist = length(to);
    if (!(dist > 1e-4f)) return 0.0f; // the eye is at its centre: as direct as a look can be
    const float c = std::clamp(dot(to / dist, forward), -1.0f, 1.0f);
    const float angle = math::degrees(std::acos(c));
    if (angle <= inner) return 0.0f;
    if (angle >= outer || outer - inner < 1e-4f) return 1.0f;
    const float t = (angle - inner) / (outer - inner);
    return t * t * (3.0f - 2.0f * t);
}

// Culling bounds of geometry drawn with `m` (ADR-0245): a vertex function may move vertices up to
// max_vertex_offset metres beyond the mesh, so the box grows by that much on every side.
Aabb vertex_offset_bounds(Aabb b, const Material& m) noexcept {
    if (!m.vertex_stage || !b.valid() || !(m.max_vertex_offset > 0.0f)) return b;
    const Vec3 g{std::min(m.max_vertex_offset, 100.0f)};
    b.min = b.min - g;
    b.max = b.max + g;
    return b;
}
struct LightingUniforms {
    Vec4 camera_pos;
    Vec4 camera_forward;
    Vec4 sun_dir;
    Vec4 sun_color;
    Vec4 sky_color;
    Vec4 horizon_color;
    Vec4 ground_color;
    Vec4 shadow_params;
    Vec4 cascade_params;
    Vec4 cascade_splits;
    Vec4 cascade_texel;
    Vec4 screen;
    Vec4 fog_color;
    Vec4 fog_params;
    Vec4 coverage_color;
    Vec4 coverage_params;
    Vec4 env_params;
    Vec4 env_sh[9];
    Mat4 cascade_vp[4];
    Vec4 cluster_grid;
    Vec4 cluster_depth;
    Vec4 local_shadow; // x atlas texel size, y tiles per row, z first shadow matrix index, w enabled
    Vec4 gi_min, gi_max, gi_counts; // irradiance volume (ADR-0056)
    Vec4 cloud_layer, cloud_shadow, cloud_wind; // cloud shadows (ADR-0112)
    Vec4 weather; // x surface wetness (ADR-0113), y rain occlusion on, z its depth bias (ADR-0114)
    Mat4 rain_vp; // world -> rain occlusion map (ADR-0114)
    Vec4 puddles; // x 1 / puddle size, y ripple strength, z 1 / ripple cell, w ripples per second (ADR-0117)
    Vec4 volumetric; // volumetric fog grid for blended draws: xyz froxels, w far, 0 off (ADR-0119)
    Mat4 ssr_prev_vp; // ADR-0199: world -> previous frame clip (unjittered)
    Vec4 ssr_params;  // x ray steps (0 off), y max distance, z thickness, w max roughness
    Vec4 ssr_frame;   // x frame index, y history intensity scale
    Vec4 sun_cookie;       // ADR-0201: x atlas slot + 1 (0 none), y 1 / tile size, zw offset (m)
    Vec4 sun_cookie_right; // xyz right axis across the light (up = cross(right, sun_dir))
    Vec4 ssgi_params;      // ADR-0564: x rays (0 off), y max distance, z intensity, w thickness
    Vec4 view_params;      // ADR-0567: x debug view (DebugView value; 0 lit)
    Mat4 hair_vp;          // ADR-0986: world -> hair deep opacity map
    Vec4 hair_opacity;     // x on, y depth range (m), z end of layer 0 (m), w end of layer 1 (m)
    Vec4 hair_layers;      // x last layer fill depth (m), y receiver bias (m), z fibre opacity, w 1 / map size
    Vec4 local_contact;    // ADR-1501: x, y kept light index + 1 shadowed by the occlusion target's b, a (0 none)
    // ADR-1928: x 1 when local lights have hair tiles in the deep opacity atlas, y the sun map's
    // share of the atlas width (0.5 with local tiles, else 1), z unused, w hair tile texel over
    // local shadow tile texel
    Vec4 hair_local;
};
struct MaterialUniforms {
    Vec4 base_color;
    Vec4 emissive;
    Vec4 params;
    Vec4 flags;
    Vec4 uv_transform; // xy scale, zw offset
    Vec4 custom[4];    // surface shader parameters
    Vec4 blend;        // x 0 opaque, 1 alpha, 2 additive (ADR-0119)
    Vec4 mapping;      // x triplanar: 1 world (ADR-0197), 2 object space (ADR-0246); y blend sharpness
    Vec4 layers;       // x clear coat, y clear coat roughness (ADR-0203), z skin subsurface profile, w its radius scale (ADR-0587)
    Vec4 sheen;        // rgb sheen colour, a sheen roughness (ADR-0231)
    Vec4 anisotropy;   // x strength, y rotation in radians (ADR-0232)
    Vec4 subsurface;   // rgb subsurface colour, a thickness (ADR-0233)
    Vec4 hair;         // x strand hair model on, y cuticle tilt, z multiple scattering, w shadow density (ADR-0369)
};
struct ProbeUniforms {
    Vec4 box_min, box_max, position;
    Vec4 sh[9];
};
static_assert(sizeof(ProbeUniforms) == 12 * 16);
struct ShadowUniforms {
    Mat4 light_view_proj;
};
struct SkyUniforms {
    Mat4 inv_view_proj;
    Vec4 zenith, horizon, ground, sun_dir, sun_color, env;
};
struct SsaoUniforms {
    Mat4 inv_proj;
    Vec4 params;
    Vec4 screen;
    Mat4 proj;
    Vec4 light;   // contact shadows: xyz towards the sun (view space), w ray length
    Vec4 contact; // x steps, y thickness, z enabled, w fade distance
    Vec4 local[2]; // ADR-1501: local-light contact shadows: xyz light position (view space), w ray length (0 off)
};
struct BlurUniforms {
    Vec4 proj;
    Vec4 screen;
};
struct ParticleFrameUniforms {
    Mat4 view_proj;
    Vec4 right, up;
    Vec4 eye; // ribbon.vert only (particle.vert declares the first three members)
};
struct ParticleUniforms {
    Vec4 proj;   // view depth = proj.x / (depth + proj.y)
    Vec4 screen; // xy: 1 / render size, z: 1 / softness, w additive
    Vec4 fog_color, fog_params; // distance fog, as LightingUniforms (ADR-0116)
    Vec4 view;   // xy: 1 / projection x and y scale
    Vec4 volumetric; // volumetric fog grid: xyz froxels, w far, 0 off (ADR-0119)
    // Lit particles (ADR-0214), as particle.frag.
    Vec4 lit;        // x lit, y sun shadows on
    Vec4 sun_dir, sun_color;
    Vec4 ambient_up, ambient_down; // irradiance from above and below, as pbr.frag's ambient
    Vec4 camera_pos, camera_forward;
    Vec4 shadow_params, cascade_params, cascade_splits;
    Mat4 cascade_vp[4];
};
// Ambient for lit particles: what pbr.frag's diffuse ambient gives a normal pointing straight up
// (`up`) or down. The environment map's SH9 when there is one, else the analytic sky gradient
// fully blurred (pbr.frag `environment(n, 1.0)`). Rotation about +Y leaves +-Y unchanged.
static Vec4 particle_ambient(const LightingUniforms& l, float y) {
    if (l.env_params.x > 0.5f) {
        const auto& c = l.env_sh;
        Vec4 r{};
        for (int k = 0; k < 3; ++k)
            r[k] = std::max(0.0f, c[0][k] * 0.282095f + c[1][k] * (0.488603f * y) - c[6][k] * 0.315392f -
                                      c[8][k] * 0.546274f * y * y);
        return r;
    }
    const float t = y * 0.5f + 0.5f;
    Vec4 r{};
    for (int k = 0; k < 3; ++k)
        r[k] = (l.ground_color[k] + (l.sky_color[k] - l.ground_color[k]) * t) * 0.5f + l.horizon_color[k] * 0.5f;
    return r;
}
struct PrecipitationUniforms {
    Mat4 view_proj;
    Vec4 eye;      // xyz camera, w wrapped time
    Vec4 velocity; // xyz m/s, w type (0 rain, 1 snow)
    Vec4 volume;   // x box size, y width, z streak seconds, w pixel size at 1 m
    Vec4 color;    // rgb lit colour, a opacity
    Vec4 right, up;
};
struct DecalFrameUniforms {
    Mat4 mvp;
};
struct DecalUniforms {
    Mat4 inv_view_proj;
    Mat4 world_to_decal;
    Vec4 color, uv, screen, axis;
};
struct WaterFrameUniforms {
    Mat4 view_proj;
    Vec4 center, extent;
    Vec4 wave_a[4], wave_b[4];
    Vec4 ocean; // ADR-0261: x 1 / tile size (0 = none), y displacement mip
};
// reactive_mesh.frag Params (ADR-0187).
struct ReactiveMeshUniforms {
    Vec4 base_color;
    Vec4 uv_transform;
    Vec4 params; // x responsive, y alpha cutoff, z vertex alpha is a coverage mask, w additive
    Vec4 screen; // xy 1 / render size
};
struct WaterUniforms {
    Mat4 inv_view_proj;
    Vec4 camera, sun_dir, sun_color, shallow, deep, params, env, sky, horizon, ground, screen, fog_color, fog_params;
    Vec4 wave_a[4], wave_b[4];
    Mat4 view_proj; // ADR-0196: projects reflected rays into the depth buffer
    Vec4 ssr;       // x steps (0 = off), y max distance, z thickness, w intensity
    Mat4 planar_vp; // ADR-0260: world -> planar reflection clip
    Vec4 planar;    // x this surface samples the planar reflection, y wave distortion
    Vec4 ocean;     // ADR-0261: x 1 / tile size (0 = none)
    // ADR-1349: sun shadows (x of shadow_on = sample them).
    Vec4 shadow_on, camera_forward, shadow_params, cascade_params, cascade_splits, cascade_texel;
    Mat4 cascade_vp[4];
};
static_assert(sizeof(WaterUniforms) == 7 * 64 + 30 * 16);
struct BloomDownUniforms {
    Vec4 params;
    Vec4 threshold;
};
struct ExposureUniforms {
    Vec4 params;
    Vec4 flags;
};
struct PostUniforms {
    Vec4 params, params2, params3, params4;
};
// tonemap.frag: the post block plus the white-balance matrix rows (ADR-0403; wb0.w = 1 applies it).
struct TonemapUniforms {
    Vec4 params, params2, params3, params4, wb0, wb1, wb2;
};
struct AlphaTestUniforms {
    Vec4 uv, params;
};
// ADR-0282: mirror.vert / mirror.frag.
struct MirrorFrameUniforms {
    Mat4 view_proj;
    Vec4 center, right, up; // xyz; right and up already scaled by the half extents
};
struct MirrorUniforms {
    Mat4 planar_vp;
    Vec4 tint;     // rgb silvering, a reflectance
    Vec4 fallback; // rgb colour without a planar view, a milky haze
    Vec4 screen;   // xy 1 / render size, z samples the planar reflection
};
// Culling bounds of a water surface: its rest rectangle grown by the waves' reach.
Aabb water_bounds(const WaterSurface& w) noexcept {
    float amp = 0;
    for (const WaterWave& wave : w.waves) amp += std::abs(wave.amplitude) * (1.0f + std::abs(wave.q));
    if (w.ocean) amp += w.ocean->max_height + w.ocean->max_horizontal;
    const float c = std::fabs(std::cos(w.yaw)), s = std::fabs(std::sin(w.yaw));
    const float ex = c * w.half_extent.x + s * w.half_extent.y, ez = s * w.half_extent.x + c * w.half_extent.y;
    return {{w.center.x - ex - amp, w.center.y - amp, w.center.z - ez - amp},
            {w.center.x + ex + amp, w.center.y + amp, w.center.z + ez + amp}};
}
// ADR-0282: part of the box lies on the reflecting side of the planar view's plane.
bool in_front_of(const Aabb& box, const PlanarReflectionView& v) noexcept {
    const Vec3 c = (box.min + box.max) * 0.5f, e = (box.max - box.min) * 0.5f;
    return dot(v.normal, c) + std::fabs(v.normal.x) * e.x + std::fabs(v.normal.y) * e.y + std::fabs(v.normal.z) * e.z > v.distance;
}
float distance_to(const Aabb& box, Vec3 c) noexcept {
    const Vec3 nearest{std::clamp(c.x, box.min.x, box.max.x), std::clamp(c.y, box.min.y, box.max.y), std::clamp(c.z, box.min.z, box.max.z)};
    return length(nearest - c);
}
// ADR-0067: casters drawn with the alpha-tested shadow pipeline.
bool shadow_alpha_tested(const Material& m) noexcept { return m.alpha_cutoff > 0.0f && static_cast<bool>(m.base_color_texture); }
// Shadow batches merge draws of one mesh across materials; vertex functions must match too.
bool same_vertex_stage(const Material& a, const Material& b) noexcept {
    if (a.vertex_stage != b.vertex_stage) return false;
    if (!a.vertex_stage) return true;
    if (a.shader_texture_count != b.shader_texture_count || a.shader_textures != b.shader_textures ||
        a.shader_texture_arrays != b.shader_texture_arrays)
        return false;
    return std::equal(a.shader_params.begin(), a.shader_params.end(), b.shader_params.begin(),
                      [](const Vec4& x, const Vec4& y) { return x.x == y.x && x.y == y.y && x.z == y.z && x.w == y.w; });
}
using SortState = std::array<std::uint64_t, 5>; // SceneRenderer::DrawSortScratch::State
// Order-preserving map of a float onto an unsigned key (negatives below positives).
std::uint32_t float_key(float f) noexcept {
    std::uint32_t u;
    std::memcpy(&u, &f, sizeof u);
    return (u & 0x80000000u) ? ~u : (u | 0x80000000u);
}
std::uint32_t int_key(std::int32_t i) noexcept { return static_cast<std::uint32_t>(i) ^ 0x80000000u; }
std::uint64_t hash_state(const SortState& st) noexcept {
    std::uint64_t h = 0x9E3779B97F4A7C15ull;
    for (std::uint64_t w : st) {
        h ^= w + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    }
    return h ^ (h >> 31);
}
// Stable LSD radix sort of (key, payload) pairs by key, 8 bits per pass; passes whose digit is
// the same for every entry are skipped (draw keys vary in a few bytes only). Equal keys keep
// their input order.
void radix_sort(std::vector<std::pair<std::uint64_t, std::uintptr_t>>& a, std::vector<std::pair<std::uint64_t, std::uintptr_t>>& tmp) {
    const std::size_t n = a.size();
    if (n < 2) return;
    std::array<std::array<std::uint32_t, 256>, 8> count{};
    for (const auto& e : a)
        for (int b = 0; b < 8; ++b) ++count[static_cast<std::size_t>(b)][(e.first >> (8 * b)) & 0xFFu];
    tmp.resize(n);
    for (int b = 0; b < 8; ++b) {
        auto& c = count[static_cast<std::size_t>(b)];
        if (c[(a[0].first >> (8 * b)) & 0xFFu] == n) continue; // one bucket: order unchanged
        std::uint32_t sum = 0;
        for (auto& x : c) {
            const std::uint32_t k = x;
            x = sum;
            sum += k;
        }
        for (const auto& e : a) tmp[c[(e.first >> (8 * b)) & 0xFFu]++] = e;
        a.swap(tmp);
    }
}
// Sorts draw pointers by (state tuple, 32-bit tail); equal keys keep their order in `v`.
// `key` fills a draw's state words (compared lexicographically) and returns its tail. Draws
// share a handful of distinct states, so each state is interned once and ranked; the sort then
// radix-sorts one 64-bit key (rank << 32 | tail) per draw instead of chasing two draws
// through a multi-field comparator (state buckets and sort keys, as in Unreal's mesh draw
// commands).
template <class D, class Scratch, class KeyFn>
void sort_draws(std::vector<const D*>& v, Scratch& s, KeyFn&& key) {
    static_assert(std::is_same_v<typename Scratch::State, SortState>);
    if (v.size() < 2) return;
    s.states.clear();
    s.entries.resize(v.size());
    std::size_t cap = 64;
    s.table.assign(cap, ~0u);
    std::uint32_t last = ~0u;
    SortState st{};
    for (std::size_t i = 0; i < v.size(); ++i) {
        const std::uint32_t tail = key(*v[i], st);
        std::uint32_t id = last;
        if (id == ~0u || s.states[id] != st) {
            std::size_t mask = cap - 1, h = static_cast<std::size_t>(hash_state(st)) & mask;
            while (s.table[h] != ~0u && s.states[s.table[h]] != st) h = (h + 1) & mask;
            if (s.table[h] == ~0u) {
                id = static_cast<std::uint32_t>(s.states.size());
                s.states.push_back(st);
                s.table[h] = id;
                if (s.states.size() * 2 > cap) { // grow and rehash
                    cap *= 2;
                    mask = cap - 1;
                    s.table.assign(cap, ~0u);
                    for (std::uint32_t k = 0; k < s.states.size(); ++k) {
                        std::size_t g = static_cast<std::size_t>(hash_state(s.states[k])) & mask;
                        while (s.table[g] != ~0u) g = (g + 1) & mask;
                        s.table[g] = k;
                    }
                }
            } else {
                id = s.table[h];
            }
            last = id;
        }
        s.entries[i] = {(std::uint64_t{id} << 32) | tail, reinterpret_cast<std::uintptr_t>(v[i])};
    }
    // Rank the distinct states in key order.
    s.order.resize(s.states.size());
    for (std::uint32_t k = 0; k < s.order.size(); ++k) s.order[k] = k;
    std::sort(s.order.begin(), s.order.end(), [&](std::uint32_t a, std::uint32_t b) { return s.states[a] < s.states[b]; });
    s.rank.resize(s.states.size());
    for (std::uint32_t r = 0; r < s.order.size(); ++r) s.rank[s.order[r]] = r;
    for (auto& e : s.entries) e.first = (std::uint64_t{s.rank[e.first >> 32]} << 32) | (e.first & 0xFFFFFFFFu);
    radix_sort(s.entries, s.swap);
    for (std::size_t i = 0; i < v.size(); ++i) v[i] = reinterpret_cast<const D*>(s.entries[i].second);
}
bool same_alpha_test(const Material& a, const Material& b) noexcept {
    const bool ta = shadow_alpha_tested(a), tb = shadow_alpha_tested(b);
    if (ta != tb) return false;
    if (!ta) return true;
    return a.base_color_texture == b.base_color_texture && a.alpha_cutoff == b.alpha_cutoff && a.base_color.a == b.base_color.a &&
           a.uv_scale.x == b.uv_scale.x && a.uv_scale.y == b.uv_scale.y && a.uv_offset.x == b.uv_offset.x &&
           a.uv_offset.y == b.uv_offset.y && a.nearest_filter == b.nearest_filter;
}
struct SsrHistoryUniforms {
    Vec4 depth; // ADR-0250: xy linear depth 1 / (x d + y) from window depth d
};
struct TaaUniforms {
    Mat4 reproject;
    Vec4 params, screen;
    Vec4 quant; // x: compact HDR frame + 1 (0 off), ADR-0129
    // ADR-0147: x: disocclusion strength (0: off or no depth history), y, z: linear depth
    // 1 / (y * d + z) from window depth d, w: separation tolerance per unit depth.
    Vec4 depth_clip;
    // ADR-0148: x: thin-feature lock strength (0 off), y: lifetime lost per frame (1 / jitter
    // period), z: FSR2's luma similarity ratio.
    Vec4 lock;
    // ADR-1291: x: RenderSettings::taa_ring_rejection_px (0 off); ADR-1298: y: taa_resample_weight (0 off)
    Vec4 ring;
};
struct TaaUpscaleUniforms {
    Mat4 reproject;
    Vec4 params, screen, jitter, output;
    Vec4 quant; // x: compact HDR frame + 1 (0 off), ADR-0129
    Vec4 depth_clip; // as TaaUniforms::depth_clip
    Vec4 lock;       // as TaaUniforms::lock
    Vec4 ring;       // as TaaUniforms::ring
};
static_assert(sizeof(LightingUniforms) == 48 * 16 + 64 * 7);

constexpr std::uint32_t kLuminanceSize = 64;
// Fraction at the far end of each cascade's slice where pbr.frag dithers into the next cascade.
constexpr float kCascadeTransition = 0.1f;
// Receiver normal offset in shadow texels (pbr.frag sample_cascade).
constexpr float kShadowNormalBiasTexels = 1.0f;

Vec4 rgb(Color c, float scale = 1.0f, float w = 0.0f) { return {c.r * scale, c.g * scale, c.b * scale, w}; }

float finite_or(float v, float fallback) { return std::isfinite(v) ? v : fallback; }

// Fall velocity (m/s) and box half size of the scene's rain or snow (ADR-0113).
Vec3 precipitation_velocity(const Precipitation& p) {
    const bool snow = p.type == PrecipitationType::Snow;
    const float speed = std::clamp(finite_or(p.fall_speed, 0.0f) > 0.0f ? p.fall_speed : (snow ? 1.2f : 9.0f), 0.05f, 100.0f);
    return Vec3{finite_or(p.wind.x, 0.0f), finite_or(p.wind.y, 0.0f) - speed, finite_or(p.wind.z, 0.0f)};
}
float precipitation_radius(const Precipitation& p) { return std::clamp(finite_or(p.radius, 15.0f), 2.0f, 100.0f); }
std::chrono::steady_clock::time_point render_epoch() {
    static const auto epoch = std::chrono::steady_clock::now();
    return epoch;
}

Vec4 inv_size(std::uint32_t w, std::uint32_t h, float z = 0.0f, float ww = 0.0f) {
    return {1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h), z, ww};
}
rhi::TextureDesc color_desc(rhi::Format f, std::uint32_t w, std::uint32_t h) {
    rhi::TextureDesc d;
    d.format = f;
    d.width = std::max(1u, w);
    d.height = std::max(1u, h);
    d.usage = rhi::TextureUsageColorTarget | rhi::TextureUsageSampled;
    return d;
}

// Coarsest level whose error, scaled to world units and projected at the distance from the eye
// to the nearest point of the draw's bounds, stays within the pixel budget.
// With `previous` >= 0 (the level drawn last frame), that level is kept while it lies between this
// pick and the pick for the budget shrunk by `lod_hysteresis` (ADR-0077).
std::uint8_t select_lod(const GpuMesh& mesh, const Mat4& model, const Aabb& world, Vec3 eye, float pixels_per_unit,
                        const RenderSettings& s, int previous = -1, std::uint8_t* stateless = nullptr, bool orthographic = false) {
    if (stateless) *stateless = 0;
    if (mesh.lod_count <= 1 || (!s.lods && s.force_lod < 0)) return 0;
    const auto last = static_cast<int>(mesh.lod_count) - 1;
    if (s.force_lod >= 0) {
        const auto forced = static_cast<std::uint8_t>(std::min(s.force_lod, last));
        if (stateless) *stateless = forced;
        return forced;
    }
    const Vec3 nearest{std::clamp(eye.x, world.min.x, world.max.x), std::clamp(eye.y, world.min.y, world.max.y),
                       std::clamp(eye.z, world.min.z, world.max.z)};
    // Orthographic views have no distance term: pixels_per_unit is already per world unit.
    const float distance = orthographic ? 1.0f : length(nearest - eye);
    if (!(distance > 1e-4f)) return 0;
    const float scale = std::max({length(model.c[0].xyz()), length(model.c[1].xyz()), length(model.c[2].xyz())});
    const float k = scale * pixels_per_unit / distance; // pixels per unit of mesh error
    const auto pick = [&](float budget) {
        int lod = 0;
        while (lod < last && mesh.lods[static_cast<std::size_t>(lod) + 1].error * k <= budget) ++lod;
        return lod;
    };
    const int coarsest = pick(s.lod_error_pixels);
    if (stateless) *stateless = static_cast<std::uint8_t>(coarsest);
    if (previous < 0 || s.lod_hysteresis <= 0.0f) return static_cast<std::uint8_t>(coarsest);
    const int finest = pick(s.lod_error_pixels * (1.0f - s.lod_hysteresis));
    return static_cast<std::uint8_t>(std::clamp(previous, finest, coarsest));
}

// Per-cascade shadow level (ADR-0132): the coarsest level whose error, scaled to world units,
// spans at most `budget_texels` texels of an orthographic cascade whose texels are `texel` world
// units wide (no distance term: the cascade's texel size is the same everywhere in it). Never
// finer than `finest` (the main-view level plus shadow_lod_bias).
std::uint8_t cascade_shadow_lod(const GpuMesh& mesh, const Mat4& model, float texel, float budget_texels,
                                std::uint8_t finest) {
    if (mesh.lod_count <= 1 || !(budget_texels > 0.0f) || !(texel > 0.0f)) return finest;
    const auto last = static_cast<int>(mesh.lod_count) - 1;
    const float scale = std::max({length(model.c[0].xyz()), length(model.c[1].xyz()), length(model.c[2].xyz())});
    const float budget = budget_texels * texel / std::max(scale, 1e-6f); // in mesh units
    int lod = finest;
    while (lod < last && mesh.lods[static_cast<std::size_t>(lod) + 1].error <= budget) ++lod;
    return static_cast<std::uint8_t>(lod);
}

void draw_mesh_lod(rhi::RenderPass& pass, const GpuMesh& mesh, std::uint32_t lod, std::uint32_t instances,
                   const std::vector<ClusterRun>* runs = nullptr) {
    if (runs) { // virtual geometry: the frame's cluster cut (ADR-0701)
        for (const ClusterRun& r : *runs) pass.draw_indexed(r.index_count, instances, r.first_index);
        return;
    }
    const GpuMeshLod& l = mesh.lods[std::min(lod, mesh.lod_count - 1)];
    pass.draw_indexed(l.index_count, instances, l.first_index);
}

} // namespace

struct SceneRenderer::FrameScratch {
    struct MotionBatch {
        const Draw* first;
        std::uint32_t instance_offset, instance_count;
    };
    std::vector<const Draw*> visible, transparent;
    std::array<std::vector<const Draw*>, 4> casters;
    std::vector<std::vector<const Draw*>> local_casters;
    std::vector<MotionInstance> motion_instances;
    std::vector<MotionBatch> motion_batches;
    std::vector<std::pair<const Draw*, MotionInstance>> moving;
    // Vertex-function motion (ADR-0244): per-frame draws with their instances, retained clusters.
    std::vector<std::pair<const Draw*, VertexMotionInstance>> vertex_moving;
    std::vector<VertexMotionInstance> vertex_motion_instances;
    std::vector<Batch> vertex_motion_batches; // buffer empty = vertex_motion_buffer_
    std::vector<InstanceData> instances;
    std::vector<Batch> main_batches, transparent_batches;
    std::vector<Batch> hair_blend_batches; // ADR-0988
    std::vector<const Draw*> reflected; // ADR-0260: opaque draws in the planar water reflection
    std::vector<Batch> reflected_batches;
    std::array<std::vector<Batch>, 4> shadow_batches;
    std::vector<const Draw*> rain_casters;
    std::vector<Batch> rain_batches;
    std::vector<const Draw*> hair_casters; // ADR-0986: strands in the hair deep opacity map
    std::vector<Batch> hair_batches;
    std::vector<std::vector<const Draw*>> local_hair_casters; // ADR-1928: strands per local shadow view
    std::vector<std::vector<Batch>> local_hair_batches;
    std::vector<DrawVisibility> visibility; // per draws_ entry, this frame
    std::vector<std::vector<Batch>> local_batches;
    std::vector<Vec4> occl_bounds;
    std::vector<rhi::IndexedIndirectCommand> occl_args;

    // Empties every list but keeps its storage; nested lists keep their own storage too.
    void begin(std::size_t local_views) {
        visible.clear();
        transparent.clear();
        for (auto& c : casters) c.clear();
        if (local_casters.size() < local_views) local_casters.resize(local_views);
        for (auto& c : local_casters) c.clear();
        motion_instances.clear();
        motion_batches.clear();
        moving.clear();
        vertex_moving.clear();
        vertex_motion_instances.clear();
        vertex_motion_batches.clear();
        instances.clear();
        main_batches.clear();
        transparent_batches.clear();
        reflected.clear();
        reflected_batches.clear();
        for (auto& b : shadow_batches) b.clear();
        rain_casters.clear();
        rain_batches.clear();
        hair_casters.clear();
        hair_batches.clear();
        if (local_hair_casters.size() < local_views) local_hair_casters.resize(local_views);
        for (auto& c : local_hair_casters) c.clear();
        if (local_hair_batches.size() < local_views) local_hair_batches.resize(local_views);
        for (auto& b : local_hair_batches) b.clear();
        if (local_batches.size() < local_views) local_batches.resize(local_views);
        for (auto& b : local_batches) b.clear();
        occl_bounds.clear();
        occl_args.clear();
    }
};

std::string_view tonemapper_name(Tonemapper t) noexcept {
    switch (t) {
    case Tonemapper::None: return "none";
    case Tonemapper::Aces: return "aces";
    case Tonemapper::Neutral: return "neutral";
    case Tonemapper::Reinhard: return "reinhard";
    case Tonemapper::Agx: return "agx";
    }
    return "aces";
}

std::optional<Tonemapper> parse_tonemapper(std::string_view n) noexcept {
    for (Tonemapper t : {Tonemapper::None, Tonemapper::Aces, Tonemapper::Neutral, Tonemapper::Reinhard, Tonemapper::Agx})
        if (tonemapper_name(t) == n) return t;
    return std::nullopt;
}

std::string_view material_blend_name(MaterialBlend b) noexcept {
    switch (b) {
    case MaterialBlend::Alpha: return "alpha";
    case MaterialBlend::Additive: return "additive";
    default: return "opaque";
    }
}

std::optional<MaterialBlend> parse_material_blend(std::string_view name) noexcept {
    if (name == "opaque") return MaterialBlend::Opaque;
    if (name == "alpha") return MaterialBlend::Alpha;
    if (name == "additive") return MaterialBlend::Additive;
    return std::nullopt;
}

std::string_view decal_blend_name(DecalBlend b) noexcept {
    switch (b) {
    case DecalBlend::Alpha: return "alpha";
    case DecalBlend::Additive: return "additive";
    default: return "multiply";
    }
}

std::optional<DecalBlend> parse_decal_blend(std::string_view name) noexcept {
    if (name == "multiply") return DecalBlend::Multiply;
    if (name == "alpha") return DecalBlend::Alpha;
    if (name == "additive") return DecalBlend::Additive;
    return std::nullopt;
}

std::string_view fog_mode_name(FogMode m) noexcept {
    switch (m) {
    case FogMode::None: return "none";
    case FogMode::Linear: return "linear";
    case FogMode::Exponential: return "exponential";
    case FogMode::ExponentialSquared: return "exponential_squared";
    }
    return "none";
}

std::optional<FogMode> parse_fog_mode(std::string_view n) noexcept {
    for (FogMode m : {FogMode::None, FogMode::Linear, FogMode::Exponential, FogMode::ExponentialSquared})
        if (fog_mode_name(m) == n) return m;
    return std::nullopt;
}

std::string_view debug_view_name(DebugView v) noexcept {
    switch (v) {
    case DebugView::None: return "lit";
    case DebugView::Overdraw: return "overdraw";
    case DebugView::BaseColor: return "base colour";
    case DebugView::Normals: return "normals";
    case DebugView::Roughness: return "roughness";
    case DebugView::Metallic: return "metallic";
    case DebugView::LightingOnly: return "lighting only";
    case DebugView::Wireframe: return "wireframe";
    case DebugView::Lod: return "LOD colouring";
    case DebugView::TexelDensity: return "texel density";
    }
    return "lit";
}

namespace {
constexpr std::array<std::pair<DebugView, std::string_view>, 10> kDebugViewIds{{
    {DebugView::None, "lit"},
    {DebugView::Overdraw, "overdraw"},
    {DebugView::BaseColor, "base_color"},
    {DebugView::Normals, "normals"},
    {DebugView::Roughness, "roughness"},
    {DebugView::Metallic, "metallic"},
    {DebugView::LightingOnly, "lighting_only"},
    {DebugView::Wireframe, "wireframe"},
    {DebugView::Lod, "lod"},
    {DebugView::TexelDensity, "texel_density"},
}};
} // namespace

std::string_view debug_view_id(DebugView v) noexcept {
    for (const auto& [view, id] : kDebugViewIds)
        if (view == v) return id;
    return "lit";
}

std::optional<DebugView> parse_debug_view(std::string_view id) noexcept {
    std::string low(id.size(), '\0');
    std::transform(id.begin(), id.end(), low.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    if (low == "none") return DebugView::None;
    for (const auto& [view, name] : kDebugViewIds)
        if (name == low) return view;
    return std::nullopt;
}

math::Vec3 lod_view_color(std::uint32_t lod) noexcept {
    static constexpr math::Vec3 kColors[] = {{0.80f, 0.80f, 0.80f}, {0.90f, 0.22f, 0.18f}, {0.22f, 0.78f, 0.28f}, {0.22f, 0.42f, 0.95f},
                                             {0.95f, 0.82f, 0.18f}, {0.85f, 0.28f, 0.85f}, {0.25f, 0.85f, 0.85f}};
    return kColors[std::min<std::uint32_t>(lod, 6)];
}

std::string_view quality_tier_name(QualityTier t) noexcept {
    switch (t) {
    case QualityTier::Low: return "low";
    case QualityTier::Medium: return "medium";
    case QualityTier::High: return "high";
    case QualityTier::Ultra: return "ultra";
    }
    return "high";
}

std::string_view quality_tier_label(QualityTier t) noexcept {
    switch (t) {
    case QualityTier::Low: return "Low";
    case QualityTier::Medium: return "Medium";
    case QualityTier::High: return "High";
    case QualityTier::Ultra: return "Ultra";
    }
    return "High";
}

std::optional<QualityTier> parse_quality_tier(std::string_view n) noexcept {
    for (QualityTier t : {QualityTier::Low, QualityTier::Medium, QualityTier::High, QualityTier::Ultra})
        if (quality_tier_name(t) == n) return t;
    return std::nullopt;
}

RenderSettings RenderSettings::preset(QualityTier tier) noexcept {
    RenderSettings s;
    s.tier = tier;
    switch (tier) {
    case QualityTier::Low:
        s.render_scale = 0.75f;
        s.shadow_cascades = 1;
        s.shadow_resolution = 1024;
        s.soft_shadows = false;
        s.ssao = false;
        s.contact_shadows = false;
        s.screen_space_reflections = false;
        s.bloom = false;
        s.bloom_levels = 4;
        s.fxaa = true;
        s.taa = false;
        s.taa_below_scale = 0.65f; // ADR-0188: TAAU beats MSAA + FXAA at 0.6 and below
        s.max_point_lights = 64;
        s.lod_error_pixels = 2.0f;
        s.shadow_lod_bias = 1;
        s.foliage_lod_bias = 1;
        s.hair_detail = 0.35f;
        s.hair_card_pixels = 60.0f;
        s.hair_opacity_resolution = 512;
        s.msaa_samples = 4;
        s.foliage_distance_scale = 0.7f;
        s.foliage_shadow_fraction = 0.5f;
        s.max_anisotropy = 2;
        s.local_shadows = false;
        s.irradiance_volumes = false;
        s.probe_sh_bands = 1;
        s.dynamic_gi = false;
        s.screen_space_gi = false;
        s.volumetric_fog = false;
        s.volumetric_clouds = false;
        s.max_decals = 128;
        s.max_water_surfaces = 4;
        s.planar_reflections = false;
        s.max_particles = 16384;
        s.max_precipitation = 2048;
        s.precipitation_occlusion = 256;
        break;
    case QualityTier::Medium:
        s.render_scale = 1.0f;
        s.shadow_cascades = 2;
        s.shadow_resolution = 1024;
        s.soft_shadows = true;
        s.ssao = false;
        s.contact_shadows = false; // like SSAO: the depth prepass it needs is the main cost
        s.ssr_steps = 16;
        s.bloom = true;
        s.bloom_levels = 4;
        s.fxaa = true;
        s.taa = false;
        s.taa_below_scale = 0.65f; // as Low (ADR-0188); docs/RENDERING_ARTIFACTS.md D6
        s.max_point_lights = 256;
        s.lod_error_pixels = 1.5f;
        s.hair_detail = 0.6f;
        s.foliage_distance_scale = 0.85f;
        s.foliage_shadow_fraction = 0.75f;
        s.max_anisotropy = 4;
        s.local_shadow_atlas = 1024;
        s.local_shadow_tile = 256;
        s.dynamic_gi = false;
        s.screen_space_gi = false;
        s.volumetric_fog_slices = 48;
        s.volumetric_fog_shadow_steps = 2;
        s.cloud_downsample = 4;
        s.cloud_steps = 32;
        s.cloud_light_steps = 4;
        s.max_decals = 256;
        s.max_water_surfaces = 8;
        s.planar_reflections = false;
        s.max_particles = 65536;
        s.max_precipitation = 8192;
        s.precipitation_occlusion = 512;
        break;
    case QualityTier::High: break; // struct defaults
    case QualityTier::Ultra:
        s.shadow_cascades = 4;
        s.shadow_resolution = 2048;
        s.ssao_half_resolution = false;
        s.ssao_samples = 16;
        s.contact_shadow_steps = 16;
        s.ssr_steps = 48;
        s.planar_reflection_scale = 1.0f;
        s.ssgi_rays = 4;
        s.bloom_levels = 6;
        s.max_point_lights = 1024;
        s.lod_error_pixels = 0.5f;
        s.max_anisotropy = 16;
        s.local_shadow_atlas = 4096;
        s.volumetric_fog_tile = 8;
        s.volumetric_fog_slices = 96;
        s.volumetric_fog_shadow_steps = 6;
        s.cloud_steps = 64;
        s.cloud_light_steps = 8;
        s.max_decals = SceneRenderer::kMaxDecals;
        s.max_particles = 1u << 20;
        s.max_precipitation = 32768;
        break;
    }
    return s;
}

RenderSettings RenderSettings::sanitized() const noexcept {
    RenderSettings s = *this;
    s.render_scale = std::isfinite(s.render_scale) ? std::clamp(s.render_scale, 0.25f, 2.0f) : 1.0f;
    s.shadow_cascades = std::clamp(s.shadow_cascades, 1u, 4u);
    s.shadow_resolution = std::clamp(s.shadow_resolution, 64u, 4096u);
    s.cascade_split_lambda = std::isfinite(s.cascade_split_lambda) ? std::clamp(s.cascade_split_lambda, 0.0f, 1.0f) : 0.8f;
    s.ssao_samples = std::clamp(s.ssao_samples, 4u, 32u);
    s.lod_fade_frames = std::min(s.lod_fade_frames, 64u);
    s.static_promote_frames = std::clamp(s.static_promote_frames, 1u, 1000u);
    s.contact_shadow_steps = std::clamp(s.contact_shadow_steps, 4u, 32u);
    s.ssr_steps = std::clamp(s.ssr_steps, 4u, 64u);
    s.ssr_max_distance = std::isfinite(s.ssr_max_distance) ? std::clamp(s.ssr_max_distance, 1.0f, 500.0f) : 60.0f;
    s.ssr_thickness = std::isfinite(s.ssr_thickness) ? std::clamp(s.ssr_thickness, 0.01f, 10.0f) : 0.3f;
    s.ssr_max_roughness = std::isfinite(s.ssr_max_roughness) ? std::clamp(s.ssr_max_roughness, 0.0f, 1.0f) : 0.5f;
    s.ssgi_rays = std::clamp(s.ssgi_rays, 1u, 8u);
    s.ssgi_distance = std::isfinite(s.ssgi_distance) ? std::clamp(s.ssgi_distance, 0.5f, 100.0f) : 6.0f;
    s.ssgi_intensity = std::isfinite(s.ssgi_intensity) ? std::clamp(s.ssgi_intensity, 0.0f, 4.0f) : 1.0f;
    s.ssgi_thickness = std::isfinite(s.ssgi_thickness) ? std::clamp(s.ssgi_thickness, 0.05f, 10.0f) : 0.5f;
    s.planar_reflection_scale =
        std::isfinite(s.planar_reflection_scale) ? std::clamp(s.planar_reflection_scale, 0.25f, 1.0f) : 0.5f;
    s.bloom_levels = std::clamp(s.bloom_levels, 1u, 8u);
    s.sharpen = std::isfinite(s.sharpen) ? std::clamp(s.sharpen, 0.0f, 1.0f) : 0.0f;
    s.upscale_mip_bias = std::isfinite(s.upscale_mip_bias) ? std::clamp(s.upscale_mip_bias, -2.0f, 0.0f) : 0.0f;
    s.taa_blend = std::isfinite(s.taa_blend) ? std::clamp(s.taa_blend, 0.04f, 1.0f) : 0.1f;
    s.reactive_max = std::isfinite(s.reactive_max) ? std::clamp(s.reactive_max, 0.0f, 1.0f) : 0.5f;
    s.taa_disocclusion = std::isfinite(s.taa_disocclusion) ? std::clamp(s.taa_disocclusion, 0.0f, 1.0f) : 1.0f;
    s.taa_thin_features = std::isfinite(s.taa_thin_features) ? std::clamp(s.taa_thin_features, 0.0f, 1.0f) : 1.0f;
    s.max_point_lights = std::min(s.max_point_lights, SceneRenderer::kMaxLights);
    s.lod_error_pixels = std::isfinite(s.lod_error_pixels) ? std::clamp(s.lod_error_pixels, 0.25f, 16.0f) : 1.0f;
    s.lod_hysteresis = std::isfinite(s.lod_hysteresis) ? std::clamp(s.lod_hysteresis, 0.0f, 0.9f) : 0.0f;
    s.force_lod = std::clamp(s.force_lod, -1, static_cast<int>(kMaxMeshLods) - 1);
    s.shadow_lod_bias = std::min(s.shadow_lod_bias, 3u);
    s.foliage_lod_bias = std::min(s.foliage_lod_bias, 3u);
    s.hair_opacity_resolution = std::clamp(s.hair_opacity_resolution, 128u, 4096u);
    s.taa_below_scale = std::isfinite(s.taa_below_scale) ? std::clamp(s.taa_below_scale, 0.0f, 2.0f) : 0.0f;
    s.msaa_samples = s.msaa_samples >= 8 ? 8u : s.msaa_samples >= 4 ? 4u : s.msaa_samples >= 2 ? 2u : 1u;
    s.foliage_distance_scale = std::isfinite(s.foliage_distance_scale) ? std::clamp(s.foliage_distance_scale, 0.25f, 1.0f) : 1.0f;
    s.foliage_shadow_fraction = std::isfinite(s.foliage_shadow_fraction) ? std::clamp(s.foliage_shadow_fraction, 0.0f, 1.0f) : 1.0f;
    s.shadow_lod_texels = std::isfinite(s.shadow_lod_texels) ? std::clamp(s.shadow_lod_texels, 0.0f, 8.0f) : 1.0f;
    if (static_cast<std::uint8_t>(s.debug_view) > static_cast<std::uint8_t>(DebugView::TexelDensity)) s.debug_view = DebugView::None;
    s.texel_density_target =
        std::isfinite(s.texel_density_target) ? std::clamp(s.texel_density_target, 1.0f, 16384.0f) : 512.0f;
    if (is_material_debug_view(s.debug_view)) {
        // Surface data views (ADR-0567) show raw values: nothing may add light or haze on top.
        s.bloom = false;
        s.volumetric_fog = false;
        s.volumetric_clouds = false;
        s.precipitation = false;
        s.screen_space_reflections = false;
        s.screen_space_gi = false;
        s.planar_reflections = false;
        s.ssao = false;
        s.contact_shadows = false;
    }
    {
        std::uint32_t level = 1;
        while (level < 16 && level * 2 <= s.max_anisotropy) level *= 2;
        s.max_anisotropy = level;
    }
    s.local_shadow_atlas = std::clamp(s.local_shadow_atlas, 256u, 8192u);
    s.local_shadow_tile = std::clamp(s.local_shadow_tile, std::max(64u, s.local_shadow_atlas / 8u), s.local_shadow_atlas);
    s.volumetric_fog_tile = std::clamp(s.volumetric_fog_tile, 4u, 64u);
    s.volumetric_fog_slices = std::clamp(s.volumetric_fog_slices, 16u, 128u);
    s.volumetric_fog_shadow_steps = std::min(s.volumetric_fog_shadow_steps, 16u);
    s.cloud_downsample = std::clamp(s.cloud_downsample, 1u, 8u);
    s.cloud_steps = std::clamp(s.cloud_steps, 8u, 128u);
    s.cloud_light_steps = std::clamp(s.cloud_light_steps, 1u, 16u);
    s.max_decals = std::min(s.max_decals, SceneRenderer::kMaxDecals);
    s.max_water_surfaces = std::min(s.max_water_surfaces, static_cast<std::uint32_t>(kMaxWaterSurfaces));
    s.max_particles = std::min(s.max_particles, 1u << 24);
    s.max_precipitation = std::min(s.max_precipitation, SceneRenderer::kMaxPrecipitation);
    if (s.precipitation_occlusion > 0) s.precipitation_occlusion = std::clamp(s.precipitation_occlusion, 64u, 4096u);
    return s;
}

Camera3D Camera3D::look_at(Vec3 eye, Vec3 target, Vec3 up) {
    Camera3D c;
    c.position = eye;
    c.view = Mat4::look_at(eye, target, up);
    return c;
}

Camera3D Camera3D::from_transform(Vec3 position, Quat rotation) {
    Camera3D c;
    c.position = position;
    c.view = inverse(Mat4::trs(position, rotation, {1, 1, 1}));
    return c;
}

Mat4 Camera3D::projection(float aspect) const noexcept {
    if (orthographic()) {
        const float h = ortho_height * 0.5f, w = h * aspect;
        return Mat4::orthographic(-w, w, -h, h, z_near, z_far);
    }
    if (is_off_axis()) return Mat4::perspective_off_axis(off_axis.x, off_axis.y, off_axis.z, off_axis.w, z_near, z_far);
    return Mat4::perspective(fov_y, aspect, z_near, z_far);
}

math::Vec2 Camera3D::half_extent(float z, float aspect) const noexcept {
    // Off-axis: the symmetric extent that contains the asymmetric frustum (ADR-2421).
    if (is_off_axis())
        return {std::max(std::fabs(off_axis.x), std::fabs(off_axis.y)) * z, std::max(std::fabs(off_axis.z), std::fabs(off_axis.w)) * z};
    const float hy = orthographic() ? ortho_height * 0.5f : std::tan(fov_y * 0.5f) * z;
    return {hy * aspect, hy};
}

Vec3 Camera3D::forward() const noexcept { return normalize(inverse(view).transform_vector({0, 0, -1})); }

Mat4 reverse_depth(const Mat4& m) noexcept {
    Mat4 r = m;
    for (int c = 0; c < 4; ++c) r[c].z = m[c].w - m[c].z;
    return r;
}

Mat4 oblique_near_plane(const Mat4& projection, Vec4 view_plane) noexcept {
    // Lengyel, "Oblique View Frustum Depth Projection and Clipping" (2005), [0, 1] depth: the far
    // corner q opposite the plane keeps depth 1, the plane itself becomes depth 0.
    const auto sgn = [](float v) { return v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f); };
    const Vec4 q = inverse(projection) * Vec4{sgn(view_plane.x), sgn(view_plane.y), 1.0f, 1.0f};
    const float d = dot(view_plane, q);
    if (!(std::fabs(d) > 1e-20f) || !std::isfinite(d)) return projection;
    const Vec4 c = view_plane * (1.0f / d);
    Mat4 m = projection;
    m.c[0].z = c.x;
    m.c[1].z = c.y;
    m.c[2].z = c.z;
    m.c[3].z = c.w;
    return m;
}

PlanarReflectionView planar_reflection_view(const Camera3D& camera, float aspect, float height) noexcept {
    return planar_reflection_view(camera, aspect, Vec3{0.0f, 1.0f, 0.0f}, height);
}

PlanarReflectionView planar_reflection_view(const Camera3D& camera, float aspect, Vec3 normal, float distance) noexcept {
    const float len = length(normal);
    const Vec3 n = len > 1e-20f ? normal * (1.0f / len) : Vec3{0.0f, 1.0f, 0.0f};
    const float d = len > 1e-20f ? distance / len : distance;
    // Householder reflection about dot(n, x) = d (ADR-0282): x' = x - 2 (dot(n, x) - d) n.
    Mat4 mirror;
    const float nn[3] = {n.x, n.y, n.z};
    for (int col = 0; col < 3; ++col) {
        Vec4& c = mirror.c[col];
        c.x = (col == 0 ? 1.0f : 0.0f) - 2.0f * n.x * nn[col];
        c.y = (col == 1 ? 1.0f : 0.0f) - 2.0f * n.y * nn[col];
        c.z = (col == 2 ? 1.0f : 0.0f) - 2.0f * n.z * nn[col];
    }
    mirror.c[3] = Vec4{2.0f * d * n.x, 2.0f * d * n.y, 2.0f * d * n.z, 1.0f};
    const Mat4 view = camera.view * mirror;
    const Vec4 view_plane = transpose(inverse(view)) * Vec4{n.x, n.y, n.z, -d};
    Mat4 flip; // clip y negated: undoes the mirror's change of winding
    flip.c[1].y = -1.0f;
    const Mat4 proj = camera.projection(aspect);
    PlanarReflectionView v;
    v.view_proj = flip * oblique_near_plane(proj, view_plane) * view;
    v.sky_view_proj = flip * proj * view;
    const float side = dot(n, camera.position) - d;
    v.position = camera.position - n * (2.0f * side);
    const Vec3 f = camera.forward();
    v.forward = f - n * (2.0f * dot(n, f));
    v.height = d;
    v.normal = n;
    v.distance = d;
    return v;
}

Result<std::unique_ptr<SceneRenderer>> SceneRenderer::create(GpuContext& ctx, const SceneRendererOptions& options) {
    std::unique_ptr<SceneRenderer> r(new SceneRenderer(ctx));
    auto& dev = ctx.device();
    r->depth_format_ = ctx.sampled_depth_format();
    // ADR-1652: reversed depth only where it gains precision (float depth) and clip depth is [0, 1]
    // (OpenGL ES maps clip depth -1..1 to 0..1, where 1 - d would not stay exact).
    r->reversed_z_requested_ = options.reversed_z;
    r->reversed_z_ = options.reversed_z && r->depth_format_ == rhi::Format::D32_FLOAT && dev.capabilities().backend != rhi::Backend::GLES;
    // Packed HDR (ADR-0050): half the colour bandwidth of RGBA16F where the GPU can render and blend into it.
    constexpr std::uint32_t kHdrUsage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
    r->compact_hdr_requested_ = options.compact_hdr;
    if (options.compact_hdr && dev.supports_format(rhi::Format::R11G11B10_FLOAT, kHdrUsage)) r->hdr_format_ = rhi::Format::R11G11B10_FLOAT;
    // ADR-0147/0148 depth history (R: linear depth, G: thin-feature lock lifetime): RG16F, else
    // RGBA16F; RGBA8 (always renderable) keeps the resolve's second target valid where neither renders
    // (ES 3.0 without float colour buffers) and turns both tests off.
    r->depth_history_format_ = dev.supports_format(rhi::Format::RG16_FLOAT, kHdrUsage)     ? rhi::Format::RG16_FLOAT
                               : dev.supports_format(rhi::Format::RGBA16_FLOAT, kHdrUsage) ? rhi::Format::RGBA16_FLOAT
                                                                                          : rhi::Format::RGBA8_UNORM;
    auto get = [&](std::string_view n) { return ctx.shader(n); };
    auto mesh_vs = get("mesh.vert");
    // Half-precision shading (ADR-0137) only where the device enabled shaderFloat16.
    r->half_precision_requested_ = options.half_precision;
    r->half_precision_ = options.half_precision && dev.capabilities().shader_float16 && find_builtin_shader("pbr.frag#fp16");
    auto pbr_fs = get(r->half_precision_ ? "pbr.frag#fp16" : "pbr.frag");
    auto shadow_vs = get("shadow.vert");
    auto shadow_fs = get("shadow.frag");
    auto shadow_alpha_vs = get("shadow_alpha.vert");
    auto shadow_alpha_fs = get("shadow_alpha.frag");
    auto full_vs = get("fullscreen.vert");
    auto sky_fs = get("sky.frag");
    auto line_vs = get("line.vert");
    auto line_fs = get("line.frag");
    auto depth_vs = get("depth.vert");
    auto skin_vs = get("mesh_skinned.vert");
    auto lightmap_vs = get("mesh_lightmap.vert");
    auto skin_depth_vs = get("depth_skinned.vert");
    auto skin_shadow_vs = get("shadow_skinned.vert");
    auto particle_vs = get("particle.vert");
    auto particle_fs = get(r->depth_reader("particle.frag"));
    auto ribbon_vs = get("ribbon.vert");
    auto decal_vs = get("decal.vert");
    auto decal_fs = get(r->depth_reader("decal.frag"));
    auto water_vs = get("water.vert");
    auto water_fs = get(r->depth_reader("water.frag"));
    for (auto* s : {&water_vs, &water_fs, &mesh_vs, &pbr_fs, &shadow_vs, &shadow_fs, &shadow_alpha_vs, &shadow_alpha_fs, &full_vs, &sky_fs, &line_vs, &line_fs, &depth_vs, &skin_vs, &lightmap_vs,
                    &skin_depth_vs, &skin_shadow_vs, &particle_vs, &particle_fs, &ribbon_vs, &decal_vs, &decal_fs})
        if (!*s) return std::move(*s).error();
    const rhi::VertexBufferLayout skin_layout{2, sizeof(SkinVertex), false};
    const std::vector<rhi::VertexAttribute> skin_attrs{{11, 2, rhi::VertexFormat::UShort4, 0},
                                                       {12, 2, rhi::VertexFormat::Float4, 8}};

    const rhi::VertexBufferLayout mesh_layout{0, sizeof(Vertex3D), false};
    const rhi::VertexBufferLayout instance_layout{1, sizeof(InstanceData), true};
    std::vector<rhi::VertexAttribute> model_attrs;
    for (std::uint32_t i = 0; i < 4; ++i) model_attrs.push_back({4 + i, 1, rhi::VertexFormat::Float4, i * 16});
    std::vector<rhi::VertexAttribute> normal_attrs;
    for (std::uint32_t i = 0; i < 3; ++i) normal_attrs.push_back({8 + i, 1, rhi::VertexFormat::Float4, 64 + i * 16});
    auto with = [](std::vector<rhi::VertexAttribute> a, const std::vector<rhi::VertexAttribute>& b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };
    rhi::PipelineDesc opaque;
    opaque.name = "pbr_opaque";
    opaque.vertex = mesh_vs.value();
    opaque.fragment = pbr_fs.value();
    opaque.vertex_buffers = {mesh_layout, instance_layout};
    opaque.attributes = with(with({{0, 0, rhi::VertexFormat::Float3, 0},
                                   {1, 0, rhi::VertexFormat::Float3, 12},
                                   {2, 0, rhi::VertexFormat::Float2, 24},
                                   {3, 0, rhi::VertexFormat::Float4, 32},
                                   {13, 0, rhi::VertexFormat::UByte4Norm, 48}},
                                  model_attrs),
                             normal_attrs);
    opaque.depth_test = opaque.depth_write = true;
    opaque.depth_compare = rhi::CompareOp::LessEqual; // also accepts depth pre-pass values
    opaque.color_targets = {{r->hdr_format_, rhi::BlendMode::Opaque}};
    opaque.depth_format = r->depth_format_;
    auto p = dev.create_pipeline(r->camera_depth(opaque));
    if (!p) return std::move(p).error();
    r->opaque_cull_ = p.value();
    r->opaque_desc_ = opaque;
    r->remember_forward(r->opaque_cull_, opaque);
    opaque.name = "pbr_double_sided";
    opaque.cull = rhi::CullMode::None;
    p = dev.create_pipeline(r->camera_depth(opaque));
    if (!p) return std::move(p).error();
    r->opaque_double_ = p.value();
    r->remember_forward(r->opaque_double_, opaque);
    // Skinned variants: same state, extra skin stream and joint palette.
    rhi::PipelineDesc skinned = opaque;
    skinned.name = "pbr_skinned";
    skinned.vertex = skin_vs.value();
    skinned.vertex_buffers = {mesh_layout, instance_layout, skin_layout};
    skinned.attributes = with(opaque.attributes, skin_attrs);
    skinned.cull = rhi::CullMode::Back;
    p = dev.create_pipeline(r->camera_depth(skinned));
    if (!p) return std::move(p).error();
    r->skin_cull_ = p.value();
    r->remember_forward(r->skin_cull_, skinned);
    r->skinned_desc_ = skinned;
    skinned.name = "pbr_skinned_double_sided";
    skinned.cull = rhi::CullMode::None;
    p = dev.create_pipeline(r->camera_depth(skinned));
    if (!p) return std::move(p).error();
    r->skin_double_ = p.value();
    r->remember_forward(r->skin_double_, skinned);
    // Lightmapped static meshes (ADR-0122): the lightmap uv stream in slot 3.
    rhi::PipelineDesc lightmapped = opaque;
    lightmapped.name = "pbr_lightmapped";
    lightmapped.vertex = lightmap_vs.value();
    lightmapped.vertex_buffers = {mesh_layout, instance_layout, rhi::VertexBufferLayout{3, sizeof(Vec2), false}};
    lightmapped.attributes = with(opaque.attributes, {{14, 3, rhi::VertexFormat::Float2, 0}});
    lightmapped.cull = rhi::CullMode::Back;
    p = dev.create_pipeline(r->camera_depth(lightmapped));
    if (!p) return std::move(p).error();
    r->lightmap_cull_ = p.value();
    r->remember_forward(r->lightmap_cull_, lightmapped);
    r->lightmap_desc_ = lightmapped;
    lightmapped.name = "pbr_lightmapped_double_sided";
    lightmapped.cull = rhi::CullMode::None;
    p = dev.create_pipeline(r->camera_depth(lightmapped));
    if (!p) return std::move(p).error();
    r->lightmap_double_ = p.value();
    r->remember_forward(r->lightmap_double_, lightmapped);

    rhi::PipelineDesc prepass;
    prepass.name = "depth_prepass";
    prepass.vertex = depth_vs.value();
    prepass.fragment = shadow_fs.value();
    prepass.vertex_buffers = {mesh_layout, instance_layout};
    prepass.attributes = with({{0, 0, rhi::VertexFormat::Float3, 0}}, model_attrs);
    prepass.depth_test = prepass.depth_write = true;
    prepass.depth_compare = rhi::CompareOp::Less;
    prepass.depth_format = r->depth_format_;
    p = dev.create_pipeline(r->camera_depth(prepass));
    if (!p) return std::move(p).error();
    r->prepass_cull_ = p.value();
    r->prepass_desc_ = prepass;
    prepass.name = "depth_prepass_double_sided";
    prepass.cull = rhi::CullMode::None;
    p = dev.create_pipeline(r->camera_depth(prepass));
    if (!p) return std::move(p).error();
    r->prepass_double_ = p.value();
    rhi::PipelineDesc skin_prepass = prepass;
    skin_prepass.name = "depth_prepass_skinned";
    skin_prepass.vertex = skin_depth_vs.value();
    skin_prepass.vertex_buffers = {mesh_layout, instance_layout, skin_layout};
    skin_prepass.attributes = with(with({{0, 0, rhi::VertexFormat::Float3, 0}}, model_attrs),
                                   {{8, 1, rhi::VertexFormat::Float4, 64}});
    skin_prepass.attributes = with(skin_prepass.attributes, skin_attrs);
    skin_prepass.cull = rhi::CullMode::Back;
    p = dev.create_pipeline(r->camera_depth(skin_prepass));
    if (!p) return std::move(p).error();
    r->skin_prepass_cull_ = p.value();
    skin_prepass.name = "depth_prepass_skinned_double_sided";
    skin_prepass.cull = rhi::CullMode::None;
    p = dev.create_pipeline(r->camera_depth(skin_prepass));
    if (!p) return std::move(p).error();
    r->skin_prepass_double_ = p.value();
    r->flat_desc_[0] = r->prepass_desc_;
    r->flat_desc_[1] = skin_prepass;
    // DebugView::Overdraw: the pre-pass geometry path, counting into an RGBA8 target additively
    // with depth testing off.
    auto overdraw_fs = get("overdraw.frag");
    if (!overdraw_fs) return std::move(overdraw_fs).error();
    for (int skin = 0; skin < 2; ++skin)
        for (int dbl = 0; dbl < 2; ++dbl) {
            rhi::PipelineDesc od = skin ? skin_prepass : prepass;
            od.name = std::format("overdraw{}{}", skin ? "_skinned" : "", dbl ? "_double_sided" : "");
            od.fragment = overdraw_fs.value();
            od.cull = dbl ? rhi::CullMode::None : rhi::CullMode::Back;
            od.depth_test = od.depth_write = false;
            od.depth_format = rhi::Format::Invalid;
            od.color_targets = {{rhi::Format::RGBA8_UNORM, rhi::BlendMode::Additive}};
            p = dev.create_pipeline(od);
            if (!p) return std::move(p).error();
            r->overdraw_[skin][dbl] = p.value();
        }

    rhi::PipelineDesc shadow;
    shadow.name = "shadow_depth";
    shadow.vertex = shadow_vs.value();
    shadow.fragment = shadow_fs.value();
    shadow.vertex_buffers = {mesh_layout, instance_layout};
    shadow.attributes = with({{0, 0, rhi::VertexFormat::Float3, 0}}, model_attrs);
    shadow.cull = rhi::CullMode::None;
    shadow.depth_test = shadow.depth_write = true;
    shadow.depth_compare = rhi::CompareOp::Less;
    shadow.depth_bias_constant = 1.25f;
    shadow.depth_bias_slope = 1.75f;
    shadow.depth_format = r->depth_format_;
    p = dev.create_pipeline(shadow);
    if (!p) return std::move(p).error();
    r->shadow_pipeline_ = p.value();
    r->shadow_desc_ = shadow;
    r->pbr_fragment_ = pbr_fs.value();
    r->shadow_fragment_ = shadow_fs.value();
    r->shadow_alpha_fragment_ = shadow_alpha_fs.value();
    shadow.name = "shadow_depth_skinned";
    shadow.vertex = skin_shadow_vs.value();
    shadow.vertex_buffers = {mesh_layout, instance_layout, skin_layout};
    shadow.attributes = with(with(with({{0, 0, rhi::VertexFormat::Float3, 0}}, model_attrs),
                                  {{8, 1, rhi::VertexFormat::Float4, 64}}),
                             skin_attrs);
    p = dev.create_pipeline(shadow);
    if (!p) return std::move(p).error();
    r->skin_shadow_ = p.value();
    // ADR-0067: alpha-tested casters cut their holes into the shadow map too.
    rhi::PipelineDesc shadow_alpha = shadow;
    shadow_alpha.name = "shadow_depth_alpha_test";
    shadow_alpha.vertex = shadow_alpha_vs.value();
    shadow_alpha.fragment = shadow_alpha_fs.value();
    shadow_alpha.vertex_buffers = {mesh_layout, instance_layout};
    shadow_alpha.attributes = with({{0, 0, rhi::VertexFormat::Float3, 0}, {2, 0, rhi::VertexFormat::Float2, 24}}, model_attrs);
    p = dev.create_pipeline(shadow_alpha);
    if (!p) return std::move(p).error();
    r->shadow_alpha_ = p.value();

    rhi::PipelineDesc sky;
    sky.name = "sky";
    sky.vertex = full_vs.value();
    sky.fragment = sky_fs.value();
    sky.cull = rhi::CullMode::None;
    sky.color_targets = {{r->hdr_format_, rhi::BlendMode::Opaque}};
    sky.depth_format = r->depth_format_;
    p = dev.create_pipeline(sky);
    if (!p) return std::move(p).error();
    r->sky_pipeline_ = p.value();
    r->remember_forward(r->sky_pipeline_, sky);

    rhi::PipelineDesc lines;
    lines.name = "debug_lines";
    lines.vertex = line_vs.value();
    lines.fragment = line_fs.value();
    lines.vertex_buffers = {{0, sizeof(LineVertex), false}};
    lines.attributes = {{0, 0, rhi::VertexFormat::Float3, 0}, {1, 0, rhi::VertexFormat::UByte4Norm, 12}};
    lines.primitive = rhi::Primitive::LineList;
    lines.cull = rhi::CullMode::None;
    lines.depth_test = true;
    lines.depth_compare = rhi::CompareOp::LessEqual;
    lines.color_targets = {{r->hdr_format_, rhi::BlendMode::Alpha}};
    lines.depth_format = r->depth_format_;
    p = dev.create_pipeline(r->camera_depth(lines));
    if (!p) return std::move(p).error();
    r->line_pipeline_ = p.value();
    r->remember_forward(r->line_pipeline_, lines);

    // Particles: instanced billboards, no depth attachment (the shader samples scene depth).
    for (const bool additive : {false, true}) {
        rhi::PipelineDesc pd;
        pd.name = additive ? "particles_additive" : "particles_alpha";
        pd.vertex = particle_vs.value();
        pd.fragment = particle_fs.value();
        pd.vertex_buffers = {{0, sizeof(ParticleInstance), true}};
        pd.attributes = {{0, 0, rhi::VertexFormat::Float4, 0}, {1, 0, rhi::VertexFormat::Float4, 16}, {2, 0, rhi::VertexFormat::Float4, 32}};
        pd.cull = rhi::CullMode::None;
        pd.color_targets = {{r->hdr_format_, additive ? rhi::BlendMode::Additive : rhi::BlendMode::Alpha}};
        p = dev.create_pipeline(pd);
        if (!p) return std::move(p).error();
        (additive ? r->particle_additive_ : r->particle_alpha_) = p.value();
        // Ribbons (trails): the same 48-byte layout read per vertex as a triangle list.
        pd.name = additive ? "ribbons_additive" : "ribbons_alpha";
        pd.vertex = ribbon_vs.value();
        pd.vertex_buffers = {{0, sizeof(ParticleInstance), false}};
        p = dev.create_pipeline(pd);
        if (!p) return std::move(p).error();
        (additive ? r->ribbon_additive_ : r->ribbon_alpha_) = p.value();
    }

    // Decals: unit boxes from gl_VertexIndex, no depth attachment (the shader samples scene depth);
    // front faces culled so each pixel is shaded once, also from inside the box.
    for (const DecalBlend blend : {DecalBlend::Multiply, DecalBlend::Alpha, DecalBlend::Additive}) {
        rhi::PipelineDesc pd;
        pd.name = std::string("decal_") + std::string(decal_blend_name(blend));
        pd.vertex = decal_vs.value();
        pd.fragment = decal_fs.value();
        pd.cull = rhi::CullMode::Front;
        pd.color_targets = {{r->hdr_format_, blend == DecalBlend::Multiply ? rhi::BlendMode::Multiply
                                             : blend == DecalBlend::Additive ? rhi::BlendMode::Additive
                                                                             : rhi::BlendMode::Alpha}};
        p = dev.create_pipeline(pd);
        if (!p) return std::move(p).error();
        r->decal_pipelines_[static_cast<std::size_t>(blend)] = p.value();
    }

    // Water (ADR-0095): grid from gl_VertexIndex, both faces (visible from below), alpha-blended
    // soft edges, manual depth test in the shader; then a depth-only draw of the same surface.
    {
        rhi::PipelineDesc pd;
        pd.name = "water";
        pd.vertex = water_vs.value();
        pd.fragment = water_fs.value();
        pd.cull = rhi::CullMode::None;
        pd.color_targets = {{r->hdr_format_, rhi::BlendMode::Alpha}};
        p = dev.create_pipeline(pd);
        if (!p) return std::move(p).error();
        r->water_pipeline_ = p.value();
        rhi::PipelineDesc dd;
        dd.name = "water_depth";
        dd.vertex = water_vs.value();
        dd.fragment = shadow_fs.value();
        dd.cull = rhi::CullMode::None;
        dd.depth_test = dd.depth_write = true;
        dd.depth_compare = rhi::CompareOp::Less;
        dd.depth_format = r->depth_format_;
        p = dev.create_pipeline(r->camera_depth(dd));
        if (!p) return std::move(p).error();
        r->water_depth_pipeline_ = p.value();
    }

    // Mirrors (ADR-0282): one quad from gl_VertexIndex, alpha-blended by the reflectance, manual
    // depth test against the opaque depth.
    {
        auto mvs = get("mirror.vert");
        auto mfs = get(r->depth_reader("mirror.frag"));
        if (!mvs) return std::move(mvs).error();
        if (!mfs) return std::move(mfs).error();
        rhi::PipelineDesc pd;
        pd.name = "mirror";
        pd.vertex = mvs.value();
        pd.fragment = mfs.value();
        pd.cull = rhi::CullMode::None;
        pd.color_targets = {{r->hdr_format_, rhi::BlendMode::Alpha}};
        p = dev.create_pipeline(pd);
        if (!p) return std::move(p).error();
        r->mirror_pipeline_ = p.value();
    }

    // 1x1 cleared depth texture bound when shadows are disabled (compare always passes).
    rhi::TextureDesc ns;
    ns.name = "no_shadow";
    ns.format = r->depth_format_;
    ns.usage = rhi::TextureUsageDepthTarget | rhi::TextureUsageSampled;
    auto t = dev.create_texture(ns);
    if (!t) return std::move(t).error();
    r->no_shadow_ = t.value();
    auto cmd = dev.begin_commands();
    rhi::RenderPassDesc rp;
    rp.depth.texture = r->no_shadow_;
    rp.depth.clear_depth = 1.0f;
    auto pass = cmd.begin_render_pass(rp);
    pass.end();
    cmd.submit();
    return r;
}

const rhi::PipelineDesc& SceneRenderer::variant_desc(std::uint32_t variant) const noexcept {
    return variant == kVertexSkinned ? skinned_desc_ : variant == kVertexLightmapped ? lightmap_desc_ : opaque_desc_;
}

rhi::PipelineHandle SceneRenderer::blend_pipeline(MaterialBlend blend, std::uint32_t variant, bool double_sided) {
    if (blend == MaterialBlend::Opaque || variant >= kVertexVariants) return {};
    const std::size_t i = (blend == MaterialBlend::Additive ? kVertexVariants * 2u : 0u) + variant * 2u + (double_sided ? 1u : 0u);
    if (!blend_pipelines_[i]) {
        rhi::PipelineDesc d = variant_desc(variant);
        constexpr const char* kVariantNames[kVertexVariants] = {"", "_skinned", "_lightmapped"};
        d.name = std::format("pbr_{}{}{}", material_blend_name(blend), kVariantNames[variant], double_sided ? "_double_sided" : "");
        d.cull = double_sided ? rhi::CullMode::None : rhi::CullMode::Back;
        d.depth_write = false;
        d.color_targets = {{hdr_format_, blend == MaterialBlend::Additive ? rhi::BlendMode::Additive : rhi::BlendMode::Alpha}};
        auto p = ctx_.device().create_pipeline(camera_depth(d));
        if (!p) {
            GAMUT_LOG_ERROR("render", "blend pipeline: {}", p.error().message);
            return {};
        }
        blend_pipelines_[i] = *p;
        remember_forward(*p, d);
    }
    return blend_pipelines_[i];
}

namespace {
// Surface pipeline sets kept per pass before the least recently used go, and how many remain
// after a trim (ADR-1268).
constexpr std::size_t kSurfaceSetCapacity = 64;
constexpr std::size_t kSurfaceSetKeep = 48;

std::uint64_t shader_bits(rhi::ShaderHandle h) noexcept { return (std::uint64_t{h.generation} << 32) | h.index; }
} // namespace

rhi::PipelineHandle SceneRenderer::surface_pipeline(rhi::ShaderHandle fragment, const SurfaceVertexStage* vertex, std::uint32_t variant,
                                                    bool double_sided, MaterialBlend blend) {
    if (variant >= kVertexVariants) return {};
    if (!fragment) fragment = pbr_fragment_; // vertex function with the built-in surface
    // Vertex variants: Static, Skinned, Lightmapped match kVertexStatic/Skinned/Lightmapped.
    const rhi::ShaderHandle vs = vertex ? vertex->shaders[variant] : rhi::ShaderHandle{};
    if (vertex && !vs) return {};
    std::uint64_t key = shader_bits(fragment);
    if (vertex) key ^= (shader_bits(vertex->shaders[0]) + 0x9e3779b97f4a7c15ull) * 0xff51afd7ed558ccdull;
    auto it = surface_pipelines_.find(key);
    if (it == surface_pipelines_.end()) {
        // Hot reload creates new shader handles; drop the least recently used sets instead of
        // growing forever, but never one this frame draws with (ADR-1268).
        const auto drop = lru_evictions(surface_pipelines_, surface_used_, pipeline_clock_, kSurfaceSetCapacity, kSurfaceSetKeep);
        for (const std::uint64_t k : drop) {
            for (auto pl : surface_pipelines_[k])
                if (pl) {
                    forget_forward(pl);
                    ctx_.device().destroy(pl);
                }
            surface_pipelines_.erase(k);
            surface_used_.erase(k);
        }
        if (!drop.empty()) warmed_pipelines_.clear();
        stats_.surface_pipeline_sets_evicted += static_cast<std::uint32_t>(drop.size());
        it = surface_pipelines_.emplace(key, std::array<rhi::PipelineHandle, 4 * kVertexVariants * 2>{}).first;
    }
    surface_used_[key] = pipeline_clock_;
    // Variants are created on first use: [blend][variant][double_sided].
    const std::size_t i = static_cast<std::size_t>(blend) * kVertexVariants * 2u + variant * 2u + (double_sided ? 1u : 0u);
    if (i >= it->second.size()) return {};
    if (!it->second[i]) {
        if (surface_failed_.contains(key)) return {};
        rhi::PipelineDesc d = variant_desc(variant);
        d.name = std::format("surface_{}_{}", fragment.index, i);
        d.fragment = fragment;
        if (vs) d.vertex = vs;
        d.cull = double_sided ? rhi::CullMode::None : rhi::CullMode::Back;
        if (blend != MaterialBlend::Opaque) {
            d.depth_write = false;
            d.color_targets = {{hdr_format_, blend == MaterialBlend::Additive ? rhi::BlendMode::Additive : rhi::BlendMode::Alpha}};
        }
        // ADR-1653: fragment-only surface shaders build on a worker; the built-in pipeline draws
        // meanwhile. Vertex functions stay synchronous: their depth pre-pass and shadow pipelines
        // displace the surface, which the undisplaced fallback would not match.
        if (async_pipelines_ && !vertex && ctx_.device().async_pipelines()) {
            for (const SurfaceBuild& b : surface_builds_)
                if (b.key == key && b.slot == i) return {};
            surface_builds_.push_back({key, i, ctx_.device().begin_pipeline(camera_depth(d)), d});
            stats_.pipelines_pending = static_cast<std::uint32_t>(surface_builds_.size());
            return {};
        }
        auto p = ctx_.device().create_pipeline(camera_depth(d));
        if (!p) {
            GAMUT_LOG_ERROR("render", "surface shader pipeline: {}", p.error().message);
            surface_failed_.insert(key);
            return {};
        }
        it->second[i] = *p;
        remember_forward(*p, d);
    }
    return it->second[i];
}

std::uint32_t SceneRenderer::install_surface_builds(bool wait) {
    // ADR-1653: install finished asynchronous surface pipelines into their sets. A set evicted or
    // dropped (hot reload) while its pipeline built gets nothing; the pipeline is released.
    std::uint32_t installed = 0;
    auto& dev = ctx_.device();
    for (std::size_t n = 0; n < surface_builds_.size();) {
        SurfaceBuild& b = surface_builds_[n];
        auto r = dev.poll_pipeline(b.ticket);
        while (wait && !r) {
            std::this_thread::yield();
            r = dev.poll_pipeline(b.ticket);
        }
        if (!r) {
            ++n;
            continue;
        }
        const auto it = surface_pipelines_.find(b.key);
        if (!*r) {
            GAMUT_LOG_ERROR("render", "surface shader pipeline: {}", r->error().message);
            surface_failed_.insert(b.key);
        } else if (it == surface_pipelines_.end() || b.slot >= it->second.size() || it->second[b.slot]) {
            dev.destroy(r->value());
        } else {
            it->second[b.slot] = r->value();
            remember_forward(r->value(), b.desc);
            ++installed;
        }
        surface_builds_[n] = std::move(surface_builds_.back());
        surface_builds_.pop_back();
    }
    return installed;
}

std::uint32_t SceneRenderer::warm_pipelines(std::uint32_t msaa, bool alpha_to_coverage) {
    // ADR-1241: the forward pass picks these same pipelines; creating them here, for draws that
    // may still be culled, moves the compile to the frame the object is submitted.
    std::uint32_t created = 0;
    const auto warm = [&](const GpuMesh* mesh, const Material& m, bool skinned) {
        const bool custom = m.surface_shader || m.vertex_stage;
        const bool blended = m.blend != MaterialBlend::Opaque;
        if (!custom && !blended && msaa <= 1) return; // built-in opaque pipelines exist from init
        const std::uint32_t variant = skinned ? kVertexSkinned : (env_.lightmap && mesh && mesh->lightmapped()) ? kVertexLightmapped : kVertexStatic;
        const bool a2c = msaa > 1 && alpha_to_coverage && m.alpha_cutoff > 0.0f && !blended;
        std::uint64_t key = shader_bits(m.surface_shader) * 0x9e3779b97f4a7c15ull;
        if (m.vertex_stage) key ^= (shader_bits(m.vertex_stage->shaders[0]) + 0x632be59bd9b4e019ull) * 0xff51afd7ed558ccdull;
        key ^= (std::uint64_t{variant} << 1) | (std::uint64_t{m.double_sided} << 3) | (std::uint64_t(m.blend) << 4) |
               (std::uint64_t{blended ? 1u : msaa} << 8) | (std::uint64_t{a2c} << 16);
        if (!warmed_pipelines_.insert(key).second) return;
        rhi::PipelineHandle p;
        if (custom) p = surface_pipeline(m.surface_shader, m.vertex_stage, variant, m.double_sided, m.blend);
        if (!p && blended) p = blend_pipeline(m.blend, variant, m.double_sided);
        if (!p && !blended)
            p = variant == kVertexSkinned       ? (m.double_sided ? skin_double_ : skin_cull_)
                : variant == kVertexLightmapped ? (m.double_sided ? lightmap_double_ : lightmap_cull_)
                                                : (m.double_sided ? opaque_double_ : opaque_cull_);
        if (p && !blended && msaa > 1) (void)multisampled(p, msaa, a2c);
        if (m.vertex_stage && !blended) { // the depth pre-pass and shadow maps run the vertex function too
            (void)surface_prepass_pipeline(*m.vertex_stage, skinned, m.double_sided);
            if (m.cast_shadows) (void)surface_shadow_pipeline(*m.vertex_stage, skinned, !skinned && shadow_alpha_tested(m));
        }
        ++created;
    };
    for (const Draw& d : draws_)
        if (d.material) warm(d.mesh, *d.material, d.skinned);
    for (const InstanceGroup& g : groups_)
        if (g.live) warm(g.mesh, g.material, false);
    // Hot reload makes new shader handles and the caches drop old sets; keep the set bounded too.
    if (warmed_pipelines_.size() > 4096) warmed_pipelines_.clear();
    return created;
}

bool SceneRenderer::strand_deform_supported() {
    if (strand_deform_) return true;
    if (strand_deform_failed_ || !ctx_.device().capabilities().compute) return false;
    auto pl = create_builtin_compute_pipeline(ctx_.device(), "strand_deform.comp");
    if (!pl) {
        GAMUT_LOG_WARN("render", "GPU strand deform unavailable, grooms deform on the CPU: {}", pl.error().message);
        strand_deform_failed_ = true;
        return false;
    }
    strand_deform_ = *pl;
    return true;
}

bool SceneRenderer::strand_authored_supported() {
    if (strand_authored_) return true;
    if (strand_authored_failed_ || !strand_deform_supported()) return false;
    auto pl = create_builtin_compute_pipeline(ctx_.device(), "strand_authored.comp");
    if (!pl) {
        GAMUT_LOG_WARN("render", "GPU authored strands unavailable, they deform on the CPU: {}", pl.error().message);
        strand_authored_failed_ = true;
        return false;
    }
    strand_authored_ = *pl;
    return true;
}

bool SceneRenderer::submit_strand_deform(const StrandDeform& job) {
    if (job.authored_points > 0) {
        // ADR-2307: authored strands, carried by their guides' knots.
        if (!job.records || !job.output || job.strands == 0 || job.points < 2 || job.points > kMaxStrandPoints ||
            job.authored_points < 2 || job.per_guide == 0 || job.output_offset % 4 != 0 || job.knots.empty() ||
            job.knots.size() % (std::size_t{job.per_guide} * 3) != 0)
            return false;
        if (!strand_authored_supported()) return false;
        StrandDeformJob j{job, static_cast<std::uint32_t>(strand_guides_.size())};
        j.job.knots = {};
        j.job.guides = {};
        strand_guides_.insert(strand_guides_.end(), job.knots.begin(), job.knots.end());
        strand_jobs_.push_back(j);
        return true;
    }
    if (!job.records || !job.output || job.strands == 0 || job.points < 2 || job.points > kMaxStrandPoints || job.per_guide == 0 ||
        job.segments == 0 || job.output_offset % 4 != 0 || job.guides.empty() || job.guides.size() % job.per_guide != 0)
        return false;
    if (!strand_deform_supported()) return false;
    StrandDeformJob j{job, static_cast<std::uint32_t>(strand_guides_.size())};
    j.job.guides = {};
    for (const Vec3& g : job.guides) strand_guides_.push_back({g.x, g.y, g.z, 0.0f});
    strand_jobs_.push_back(j);
    return true;
}

const SurfaceVertexStage* SceneRenderer::strand_vertex_stage() {
    if (strand_stage_) return &*strand_stage_;
    if (strand_stage_failed_) return nullptr;
    auto forward = ctx_.shader("strand.vert");
    auto shadow = ctx_.shader("strand.vert#shadow");
    auto motion = ctx_.shader("strand.vert#motion");
    if (!forward || !shadow || !motion) {
        GAMUT_LOG_WARN("render", "groom strands unavailable: {}",
                        !forward ? forward.error().message : !shadow ? shadow.error().message : motion.error().message);
        strand_stage_failed_ = true;
        return nullptr;
    }
    SurfaceVertexStage st;
    using V = SurfaceVertexVariant;
    for (V v : {V::Static, V::Skinned, V::Lightmapped}) st.shaders[static_cast<std::size_t>(v)] = *forward;
    for (V v : {V::Shadow, V::ShadowSkinned}) st.shaders[static_cast<std::size_t>(v)] = *shadow;
    for (V v : {V::Motion, V::MotionSkinned, V::MotionRetained}) st.shaders[static_cast<std::size_t>(v)] = *motion;
    st.fragment_may_discard = true; // coverage dither: strands stay out of the depth pre-pass
    strand_stage_ = st;
    return &*strand_stage_;
}

Vec3 wind_at(const Environment& env, Vec3 p, float t) noexcept {
    // Reads the packed uniforms so the clamps applied to bad values match the shader exactly.
    const VertexMaterialUniforms u = vertex_material_uniforms(env, t, t, {}, false);
    Vec3 w{u.wind.x, u.wind.y, u.wind.z};
    const float sp = std::sqrt(w.x * w.x + w.z * w.z);
    if (u.gust.x > 0 && sp > 0.01f) {
        const float dx = w.x / sp, dz = w.z / sp;
        const float size = std::max(u.gust.z, 1.0f);
        const float along = (p.x * dx + p.z * dz) / size - t * u.gust.y;
        const float across = (-p.x * dz + p.z * dx) / (size * 2.3f);
        const float band = 0.5f + 0.5f * std::sin(6.2831853f * along + 1.7f * std::sin(across * 6.2831853f + 0.9f));
        const float swell = band * band * (0.65f + 0.35f * std::sin(2.3f * along + 0.7f));
        w = w * (1.0f + u.gust.x * 2.0f * swell);
    }
    const int zones = static_cast<int>(u.counts.x);
    for (int k = 0; k < static_cast<int>(kMaxWindZones) && k < zones; ++k) {
        const Vec4 zp = u.zone_pos[static_cast<std::size_t>(k)];
        const Vec4 z = u.zone_wind[static_cast<std::size_t>(k)];
        const Vec3 d = p - Vec3{zp.x, zp.y, zp.z};
        const float r = std::max(zp.w, 0.01f);
        const float dist = length(d);
        if (dist >= r) continue;
        const float x = std::clamp(dist / r, 0.0f, 1.0f);
        const float fade = 1.0f - x * x * (3.0f - 2.0f * x);
        const float pulse = 1.0f + z.z * std::sin(6.2831853f * z.w * t + static_cast<float>(k) * 1.3f);
        const float turb = 1.0f + z.y * 0.35f * std::sin(t * 3.7f + p.x * 0.9f + p.z * 1.3f);
        const Vec3 out = dist > 1e-3f ? d * (1.0f / dist) : Vec3{0, 1, 0};
        w = w + out * (z.x * fade * pulse * turb);
    }
    return w;
}

float SceneRenderer::shader_clock() const noexcept {
    double t = time_ ? *time_ : std::chrono::duration<double>(std::chrono::steady_clock::now() - render_epoch()).count();
    t = std::fmod(std::max(t, 0.0), 3600.0); // keeps float precision for sin(time) and scrolling
    return static_cast<float>(t);
}

VertexMaterialUniforms vertex_material_uniforms(const Environment& env, float time, float prev_time, const std::array<Vec4, 4>& params,
                                                bool shadow) noexcept {
    VertexMaterialUniforms u{};
    u.time = Vec4(time, shadow ? 1.0f : 0.0f, prev_time, 0.0f);
    u.params = params;
    u.wind = Vec4(env.wind, 0.0f);
    const auto fin = [](float v, float lo, float hi, float fallback) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; };
    u.gust = Vec4(fin(env.wind_gust, 0.0f, 4.0f, 0.0f), fin(env.wind_gust_frequency, 0.0f, 10.0f, 0.15f),
                  fin(env.wind_gust_size, 1.0f, 1000.0f, 25.0f), fin(env.foliage_bend_strength, 0.0f, 4.0f, 1.0f));
    const std::uint32_t zones = std::min<std::uint32_t>(env.wind_zone_count, kMaxWindZones);
    const std::uint32_t benders = std::min<std::uint32_t>(env.foliage_bender_count, kMaxFoliageBenders);
    u.counts = Vec4(static_cast<float>(zones), static_cast<float>(benders), 0.0f, 0.0f);
    for (std::uint32_t i = 0; i < zones; ++i) {
        const WindZoneData& z = env.wind_zones[i];
        u.zone_pos[i] = Vec4(z.position, fin(z.radius, 0.01f, 10000.0f, 10.0f));
        u.zone_wind[i] = Vec4(fin(z.main, -100.0f, 100.0f, 0.0f), fin(z.turbulence, 0.0f, 10.0f, 0.0f), fin(z.pulse_magnitude, 0.0f, 1.0f, 0.0f),
                              fin(z.pulse_frequency, 0.0f, 20.0f, 0.0f));
    }
    for (std::uint32_t i = 0; i < benders; ++i)
        u.benders[i] = Vec4(env.foliage_benders[i].position, fin(env.foliage_benders[i].radius, 0.05f, 20.0f, 0.6f));
    return u;
}

void SceneRenderer::push_vertex_material(rhi::CommandBuffer& cmd, const Material& m, bool shadow) const {
    VertexMaterialUniforms u = vertex_material_uniforms(env_, shader_time_, motion_prev_time_, m.shader_params, shadow);
    if (hair_blend_active_ && !shadow && m.hair && strand_stage_ && m.vertex_stage == &*strand_stage_) {
        // ADR-0988: every view of the strands (forward core, motion, blended passes) draws the
        // same ribbons, one pixel wider than the hair, at least a pixel wide, with no coverage floor.
        u.params[0].x = std::max(u.params[0].x, 1.0f);
        u.params[0].w = 0.0f;
        u.params[1].x = 1.0f;
    }
    cmd.push_uniforms(rhi::ShaderStage::Vertex, 1, u);
}

rhi::PipelineHandle SceneRenderer::hair_opacity_pipeline() {
    if (hair_opacity_pipeline_ || hair_opacity_failed_) return hair_opacity_pipeline_;
    const SurfaceVertexStage* stage = strand_vertex_stage();
    auto fs = ctx_.shader("hair_opacity.frag");
    if (!stage || !fs) {
        hair_opacity_failed_ = true;
        return {};
    }
    rhi::PipelineDesc d = shadow_desc_;
    const rhi::PipelineDesc& forward = variant_desc(kVertexSkinned);
    d.name = "hair_opacity";
    d.vertex = stage->get(SurfaceVertexVariant::ShadowSkinned);
    d.fragment = *fs;
    d.vertex_buffers = forward.vertex_buffers;
    d.attributes = forward.attributes;
    d.depth_test = d.depth_write = false;
    d.depth_bias_constant = d.depth_bias_slope = 0.0f;
    d.depth_format = rhi::Format::Invalid;
    d.color_targets = {{rhi::Format::RGBA16_FLOAT, rhi::BlendMode::Additive}};
    auto p = ctx_.device().create_pipeline(d);
    if (!p) {
        GAMUT_LOG_WARN("render", "hair deep opacity map unavailable, strands cast into the cascades: {}", p.error().message);
        hair_opacity_failed_ = true;
        return {};
    }
    hair_opacity_pipeline_ = *p;
    return hair_opacity_pipeline_;
}

bool SceneRenderer::hair_blend_pipelines() {
    if (hair_accum_pipeline_) return true;
    if (hair_blend_failed_) return false;
    const SurfaceVertexStage* stage = strand_vertex_stage();
    auto fs = ctx_.shader(depth_reader("hair_blend.frag"));
    if (!stage || !fs || !stage->get(SurfaceVertexVariant::Skinned) || !pbr_fragment_) {
        hair_blend_failed_ = true;
        return false;
    }
    rhi::PipelineDesc d = variant_desc(kVertexSkinned);
    d.vertex = stage->get(SurfaceVertexVariant::Skinned);
    d.cull = rhi::CullMode::None;
    d.depth_bias_constant = d.depth_bias_slope = 0.0f;
    auto make = [&](const char* name, rhi::ShaderHandle fragment, rhi::Format format, rhi::BlendMode blend, bool depth,
                    rhi::PipelineHandle& out) {
        rhi::PipelineDesc p = d;
        p.name = name;
        p.fragment = fragment;
        p.color_targets = {{format, blend}};
        p.depth_test = p.depth_write = depth;
        p.depth_compare = rhi::CompareOp::LessEqual;
        p.depth_format = depth ? depth_format_ : rhi::Format::Invalid;
        auto r = ctx_.device().create_pipeline(camera_depth(p));
        if (!r) {
            GAMUT_LOG_WARN("render", "anti-aliased strands unavailable, strands keep dithered coverage: {}", r.error().message);
            return false;
        }
        out = *r;
        return true;
    };
    if (!make("hair_front", *fs, rhi::Format::R32_FLOAT, rhi::BlendMode::Opaque, true, hair_front_pipeline_) ||
        !make("hair_coverage", *fs, rhi::Format::R16_FLOAT, rhi::BlendMode::Multiply, false, hair_coverage_pipeline_) ||
        !make("hair_accumulate", pbr_fragment_, rhi::Format::RGBA16_FLOAT, rhi::BlendMode::Additive, false, hair_accum_pipeline_) ||
        !post_pipeline("hair_resolve.frag", hdr_format_, rhi::BlendMode::PremultipliedAlpha)) {
        for (auto* pl : {&hair_front_pipeline_, &hair_coverage_pipeline_, &hair_accum_pipeline_})
            if (*pl) {
                ctx_.device().destroy(*pl);
                *pl = {};
            }
        hair_blend_failed_ = true;
        return false;
    }
    return true;
}

rhi::PipelineHandle SceneRenderer::surface_shadow_pipeline(const SurfaceVertexStage& stage, bool skinned, bool cut) {
    const rhi::ShaderHandle vs = stage.get(skinned ? SurfaceVertexVariant::ShadowSkinned : SurfaceVertexVariant::Shadow);
    if (!vs) return {};
    const std::uint64_t key = shader_bits(stage.get(SurfaceVertexVariant::Shadow));
    auto it = surface_shadow_pipelines_.find(key);
    if (it == surface_shadow_pipelines_.end()) {
        const auto drop = lru_evictions(surface_shadow_pipelines_, surface_shadow_used_, pipeline_clock_, kSurfaceSetCapacity, kSurfaceSetKeep);
        for (const std::uint64_t k : drop) {
            for (auto pl : surface_shadow_pipelines_[k])
                if (pl) ctx_.device().destroy(pl);
            surface_shadow_pipelines_.erase(k);
            surface_shadow_used_.erase(k);
        }
        stats_.surface_pipeline_sets_evicted += static_cast<std::uint32_t>(drop.size());
        it = surface_shadow_pipelines_.emplace(key, std::array<rhi::PipelineHandle, 4>{}).first;
    }
    surface_shadow_used_[key] = pipeline_clock_;
    const std::size_t i = (skinned ? 2u : 0u) + (cut ? 1u : 0u);
    if (!it->second[i]) {
        if (surface_shadow_failed_.contains(key)) return {};
        rhi::PipelineDesc d = shadow_desc_;
        const rhi::PipelineDesc& forward = variant_desc(skinned ? kVertexSkinned : kVertexStatic);
        d.name = std::format("surface_shadow_{}_{}", vs.index, i);
        d.vertex = vs;
        d.fragment = cut ? shadow_alpha_fragment_ : shadow_fragment_;
        d.vertex_buffers = forward.vertex_buffers;
        d.attributes = forward.attributes;
        auto p = ctx_.device().create_pipeline(d);
        if (!p) {
            GAMUT_LOG_ERROR("render", "surface shader shadow pipeline: {}", p.error().message);
            surface_shadow_failed_.insert(key);
            return {};
        }
        it->second[i] = *p;
    }
    return it->second[i];
}

rhi::PipelineHandle SceneRenderer::surface_depth_pipeline(const SurfaceVertexStage& stage, std::size_t slot) {
    const bool motion = slot >= 4;
    const bool double_sided = (slot & 1u) != 0;
    const std::uint32_t kind = motion ? static_cast<std::uint32_t>((slot - 4) / 2) : static_cast<std::uint32_t>(slot / 2);
    using V = SurfaceVertexVariant;
    const V variant = !motion ? (kind ? V::ShadowSkinned : V::Shadow) : kind == 0 ? V::Motion : kind == 1 ? V::MotionSkinned : V::MotionRetained;
    const rhi::ShaderHandle vs = stage.get(variant);
    if (!vs) return {};
    const std::uint64_t key = shader_bits(stage.get(V::Shadow));
    auto& failed = surface_depth_failed_[motion ? 1 : 0];
    auto it = surface_depth_pipelines_.find(key);
    if (it == surface_depth_pipelines_.end()) {
        const auto drop = lru_evictions(surface_depth_pipelines_, surface_depth_used_, pipeline_clock_, kSurfaceSetCapacity, kSurfaceSetKeep);
        for (const std::uint64_t k : drop) {
            for (auto pl : surface_depth_pipelines_[k])
                if (pl) ctx_.device().destroy(pl);
            surface_depth_pipelines_.erase(k);
            surface_depth_used_.erase(k);
        }
        stats_.surface_pipeline_sets_evicted += static_cast<std::uint32_t>(drop.size());
        it = surface_depth_pipelines_.emplace(key, std::array<rhi::PipelineHandle, 10>{}).first;
    }
    surface_depth_used_[key] = pipeline_clock_;
    if (!it->second[slot]) {
        if (failed.contains(key)) return {};
        rhi::PipelineDesc d;
        if (!motion) {
            // The forward pass's vertex inputs, the pre-pass's depth state (ADR-0244).
            const rhi::PipelineDesc& forward = variant_desc(kind ? kVertexSkinned : kVertexStatic);
            d = prepass_desc_;
            d.vertex_buffers = forward.vertex_buffers;
            d.attributes = forward.attributes;
            d.name = std::format("surface_prepass_{}_{}", vs.index, slot);
        } else if (kind == 2) {
            // Retained group instances: the group buffer as the forward pass reads it.
            const rhi::PipelineDesc& forward = variant_desc(kVertexStatic);
            d = motion_desc_;
            d.vertex_buffers = forward.vertex_buffers;
            d.attributes = forward.attributes;
            d.name = std::format("surface_motion_retained_{}_{}", vs.index, slot);
        } else {
            d = motion_desc_;
            d.vertex_buffers = {{0, sizeof(Vertex3D), false}, {1, sizeof(VertexMotionInstance), true}};
            d.attributes = {{0, 0, rhi::VertexFormat::Float3, 0},
                            {1, 0, rhi::VertexFormat::Float3, 12},
                            {2, 0, rhi::VertexFormat::Float2, 24},
                            {13, 0, rhi::VertexFormat::UByte4Norm, 48}};
            for (std::uint32_t i = 0; i < 4; ++i) d.attributes.push_back({4 + i, 1, rhi::VertexFormat::Float4, i * 16});
            for (std::uint32_t i = 0; i < 3; ++i) d.attributes.push_back({8 + i, 1, rhi::VertexFormat::Float4, 64 + i * 16});
            d.attributes.push_back({3, 1, rhi::VertexFormat::Float4, 112});
            d.attributes.push_back({14, 1, rhi::VertexFormat::Float4, 128});
            d.attributes.push_back({15, 1, rhi::VertexFormat::Float4, 144});
            if (kind == 1) {
                d.vertex_buffers.push_back({2, sizeof(SkinVertex), false});
                d.attributes.push_back({11, 2, rhi::VertexFormat::UShort4, 0});
                d.attributes.push_back({12, 2, rhi::VertexFormat::Float4, 8});
            }
            d.name = std::format("surface_motion_{}_{}", vs.index, slot);
        }
        d.vertex = vs;
        d.cull = double_sided ? rhi::CullMode::None : rhi::CullMode::Back;
        auto p = ctx_.device().create_pipeline(camera_depth(d));
        if (!p) {
            GAMUT_LOG_ERROR("render", "surface shader {} pipeline: {}", motion ? "motion vector" : "depth pre-pass", p.error().message);
            failed.insert(key);
            return {};
        }
        it->second[slot] = *p;
    }
    return it->second[slot];
}

rhi::PipelineHandle SceneRenderer::surface_prepass_pipeline(const SurfaceVertexStage& stage, bool skinned, bool double_sided) {
    return surface_depth_pipeline(stage, (skinned ? 2u : 0u) + (double_sided ? 1u : 0u));
}

rhi::PipelineHandle SceneRenderer::surface_motion_pipeline(const SurfaceVertexStage& stage, std::uint32_t kind, bool double_sided) {
    if (!ensure_motion_pipelines()) return {};
    return surface_depth_pipeline(stage, 4u + kind * 2u + (double_sided ? 1u : 0u));
}

namespace {
std::uint64_t pipeline_key(rhi::PipelineHandle h) { return (std::uint64_t{h.generation} << 32) | h.index; }
constexpr std::uint64_t kAlphaToCoverageBit = std::uint64_t{1} << 63;
} // namespace

void SceneRenderer::remember_forward(rhi::PipelineHandle pipeline, const rhi::PipelineDesc& desc) {
    if (pipeline) forward_descs_[pipeline_key(pipeline)] = desc;
}

void SceneRenderer::forget_forward(rhi::PipelineHandle pipeline) {
    const std::uint64_t key = pipeline_key(pipeline);
    forward_descs_.erase(key);
    for (const std::uint64_t k : {key, key | kAlphaToCoverageBit}) {
        if (auto it = msaa_pipelines_.find(k); it != msaa_pipelines_.end()) {
            if (it->second) ctx_.device().destroy(it->second);
            msaa_pipelines_.erase(it);
        }
    }
}

rhi::PipelineDesc SceneRenderer::camera_depth(rhi::PipelineDesc d) const noexcept {
    if (!reversed_z_ || d.depth_format == rhi::Format::Invalid) return d;
    // ADR-1652: nearer is larger in a reversed depth buffer, so every ordered test flips and depth
    // biases (which push a surface away from the camera) change sign.
    using C = rhi::CompareOp;
    switch (d.depth_compare) {
    case C::Less: d.depth_compare = C::Greater; break;
    case C::LessEqual: d.depth_compare = C::GreaterEqual; break;
    case C::Greater: d.depth_compare = C::Less; break;
    case C::GreaterEqual: d.depth_compare = C::LessEqual; break;
    default: break;
    }
    d.depth_bias_constant = -d.depth_bias_constant;
    d.depth_bias_slope = -d.depth_bias_slope;
    return d;
}

std::string SceneRenderer::depth_reader(std::string_view name) const {
    std::string n(name);
    if (reversed_z_) n += "#revz";
    return n;
}

rhi::PipelineHandle SceneRenderer::multisampled(rhi::PipelineHandle base, std::uint32_t samples, bool alpha_to_coverage) {
    if (!base) return {};
    if (samples != msaa_pipeline_samples_) {
        for (auto& [k, pl] : msaa_pipelines_)
            if (pl) ctx_.device().destroy(pl);
        msaa_pipelines_.clear();
        msaa_pipeline_samples_ = samples;
    }
    const std::uint64_t key = pipeline_key(base) | (alpha_to_coverage ? kAlphaToCoverageBit : 0u);
    if (auto it = msaa_pipelines_.find(key); it != msaa_pipelines_.end()) return it->second;
    rhi::PipelineHandle made{};
    if (auto d = forward_descs_.find(pipeline_key(base)); d != forward_descs_.end()) {
        rhi::PipelineDesc desc = d->second;
        desc.name += alpha_to_coverage ? std::format("_msaa{}_a2c", samples) : std::format("_msaa{}", samples);
        desc.sample_count = samples;
        desc.alpha_to_coverage = alpha_to_coverage;
        auto p = ctx_.device().create_pipeline(camera_depth(desc));
        if (p) made = *p;
        else GAMUT_LOG_ERROR("render", "multisampled pipeline: {}", p.error().message);
    }
    msaa_pipelines_.emplace(key, made); // failures are cached too (logged once)
    return made;
}

std::uint32_t SceneRenderer::supported_msaa(std::uint32_t samples) {
    while (samples > 1) {
        std::int8_t& known = msaa_support_[std::min<std::uint32_t>(samples, 8u)];
        if (known == 0) {
            const auto& dev = ctx_.device();
            known = dev.supports_samples(hdr_format_, samples) && dev.supports_samples(depth_format_, samples) ? 1 : -1;
        }
        if (known > 0) return samples;
        samples /= 2;
    }
    return 1;
}

SceneRenderer::SceneRenderer(GpuContext& ctx) : ctx_(ctx), pool_(ctx.device()) {}

SceneRenderer::~SceneRenderer() {
    auto& d = ctx_.device();
    for (auto pl : blend_pipelines_)
        if (pl) d.destroy(pl);
    for (auto pl : {opaque_cull_, opaque_double_, shadow_pipeline_, shadow_alpha_, sky_pipeline_, line_pipeline_, prepass_cull_,
                    prepass_double_, skin_cull_, skin_double_, lightmap_cull_, lightmap_double_, skin_prepass_cull_, skin_prepass_double_, skin_shadow_,
                    particle_alpha_, particle_additive_, ribbon_alpha_, ribbon_additive_, motion_cull_, motion_double_, skin_motion_cull_, skin_motion_double_})
        if (pl) d.destroy(pl);
    for (auto pl : decal_pipelines_)
        if (pl) d.destroy(pl);
    for (std::size_t i = 4; i < motion_pipelines_.size(); ++i) // 0..3 are motion_cull_ ... above
        if (motion_pipelines_[i]) d.destroy(motion_pipelines_[i]);
    for (auto pl : {water_pipeline_, water_depth_pipeline_, mirror_pipeline_})
        if (pl) d.destroy(pl);
    for (const OceanTexture& t : ocean_textures_)
        for (auto tex : {t.displacement, t.normal})
            if (tex) d.destroy(tex);
    for (const auto& row : overdraw_)
        for (auto pl : row)
            if (pl) d.destroy(pl);
    for (const auto& [format, set] : flat_pipelines_)
        for (const auto& row : set)
            for (auto pl : row)
                if (pl) d.destroy(pl);
    if (overdraw_tex_) d.destroy(overdraw_tex_);
    if (hdr_readback_tex_) d.destroy(hdr_readback_tex_);
    if (capture_tex_) d.destroy(capture_tex_);
    if (motion_buffer_) d.destroy(motion_buffer_);
    if (vertex_motion_buffer_) d.destroy(vertex_motion_buffer_);
    if (palette_buffer_) d.destroy(palette_buffer_);
    if (light_buffer_) d.destroy(light_buffer_);
    if (cookie_buffer_) d.destroy(cookie_buffer_);
    if (cluster_buffer_) d.destroy(cluster_buffer_);
    for (auto& [k, pl] : post_) d.destroy(pl);
    (void)install_surface_builds(true); // ADR-1653: no build outlives the renderer
    for (auto& [k, set] : surface_pipelines_)
        for (auto pl : set)
            if (pl) d.destroy(pl);
    for (auto& [k, set] : surface_shadow_pipelines_)
        for (auto pl : set)
            if (pl) d.destroy(pl);
    for (auto& [k, set] : surface_depth_pipelines_)
        for (auto pl : set)
            if (pl) d.destroy(pl);
    for (auto& [k, pl] : msaa_pipelines_)
        if (pl) d.destroy(pl);
    if (no_shadow_) d.destroy(no_shadow_);
    for (auto t : exposure_)
        if (t) d.destroy(t);
    for (auto t : history_)
        if (t) d.destroy(t);
    for (auto t : depth_history_)
        if (t) d.destroy(t);
    for (auto t : reactive_)
        if (t) d.destroy(t);
    if (line_buffer_) d.destroy(line_buffer_);
    if (instance_buffer_) d.destroy(instance_buffer_);
    for (auto& g : groups_)
        if (g.live && g.buffer) d.destroy(g.buffer);
    groups_.clear();
    if (particle_buffer_) d.destroy(particle_buffer_);
    for (auto& [key, st] : gpu_particle_states_) destroy_gpu_particle_state(st);
    gpu_particle_states_.clear();
    if (particle_sim_) d.destroy(particle_sim_);
    if (strand_deform_) d.destroy(strand_deform_);
    if (strand_authored_) d.destroy(strand_authored_);
    if (hair_opacity_pipeline_) d.destroy(hair_opacity_pipeline_);
    for (auto pl : {hair_front_pipeline_, hair_coverage_pipeline_, hair_accum_pipeline_})
        if (pl) d.destroy(pl);
    if (strand_guide_buffer_) d.destroy(strand_guide_buffer_);
    for (auto pl : {fog_inject_, fog_integrate_})
        if (pl) d.destroy(pl);
    for (auto b : {fog_froxels_[0], fog_froxels_[1], fog_integrated_})
        if (b) d.destroy(b);
    for (auto pl : {hiz_depth_, hiz_reduce_, occlusion_cull_})
        if (pl) d.destroy(pl);
    for (auto b : {hiz_buffer_, occl_bounds_, occl_args_, occl_instances_})
        if (b) d.destroy(b);
    pool_.clear();
}

bool SceneRenderer::ensure_occlusion_pipelines() {
    if (occlusion_cull_) return true;
    if (occlusion_failed_) return false;
    auto& d = ctx_.device();
    auto depth = create_builtin_compute_pipeline(d, depth_reader("hiz_depth.comp"));
    auto reduce = depth ? create_builtin_compute_pipeline(d, "hiz_reduce.comp") : Result<rhi::ComputePipelineHandle>(depth.error());
    auto cull = reduce ? create_builtin_compute_pipeline(d, "occlusion_cull.comp") : Result<rhi::ComputePipelineHandle>(reduce.error());
    if (!cull) {
        GAMUT_LOG_WARN("render", "GPU occlusion culling disabled: {}", cull.error().message);
        if (depth) d.destroy(depth.value());
        if (reduce) d.destroy(reduce.value());
        occlusion_failed_ = true;
        return false;
    }
    hiz_depth_ = depth.value();
    hiz_reduce_ = reduce.value();
    occlusion_cull_ = cull.value();
    return true;
}

bool SceneRenderer::ensure_fog_pipelines() {
    if (fog_integrate_) return true;
    if (fog_failed_) return false;
    auto& d = ctx_.device();
    auto inject = create_builtin_compute_pipeline(d, "fog_inject.comp");
    auto integrate = inject ? create_builtin_compute_pipeline(d, "fog_integrate.comp") : Result<rhi::ComputePipelineHandle>(inject.error());
    if (!integrate) {
        GAMUT_LOG_WARN("render", "volumetric fog disabled: {}", integrate.error().message);
        if (inject) d.destroy(inject.value());
        fog_failed_ = true;
        return false;
    }
    fog_inject_ = inject.value();
    fog_integrate_ = integrate.value();
    return true;
}

bool SceneRenderer::ensure_gpu_particle_pipeline() {
    if (particle_sim_) return true;
    if (particle_sim_failed_) return false;
    auto pl = create_builtin_compute_pipeline(ctx_.device(), depth_reader("particle_sim.comp"));
    if (!pl) {
        GAMUT_LOG_WARN("render", "GPU particles disabled: {}", pl.error().message);
        particle_sim_failed_ = true;
        return false;
    }
    particle_sim_ = pl.value();
    if (auto sort = create_builtin_compute_pipeline(ctx_.device(), "particle_sort.comp")) particle_sort_ = sort.value();
    else GAMUT_LOG_WARN("render", "GPU particle sorting disabled: {}", sort.error().message);
    return true;
}

void SceneRenderer::destroy_gpu_particle_state(GpuParticleState& s) {
    auto& d = ctx_.device();
    for (rhi::BufferHandle* b : {&s.state, &s.instances, &s.spawns, &s.pairs, &s.sorted, &s.trail, &s.ribbon, &s.ribbon_index})
        if (*b) {
            d.destroy(*b);
            *b = {};
        }
    s.capacity = s.spawn_capacity = s.sort_size = s.trail_points = 0;
    s.sorted_last = false;
}

std::uint32_t SceneRenderer::gpu_trail_points(std::uint32_t capacity, std::uint32_t requested) noexcept {
    if (requested == 0 || capacity == 0) return 0;
    const std::uint32_t fit = kMaxGpuTrailSegments / capacity;
    const std::uint32_t points = std::min(std::clamp<std::uint32_t>(requested, 2, 64), fit);
    return points >= 2 ? points : 0;
}

std::uint32_t SceneRenderer::gpu_particle_trail_points(std::uint64_t key) const {
    const auto it = gpu_particle_states_.find(key);
    return it == gpu_particle_states_.end() ? 0 : it->second.trail_points;
}

Result<std::vector<ParticleInstance>> SceneRenderer::read_gpu_particle_trails(std::uint64_t key) {
    std::vector<ParticleInstance> out;
    const auto it = gpu_particle_states_.find(key);
    if (it == gpu_particle_states_.end() || !it->second.ribbon || it->second.trail_points == 0) return out;
    const GpuParticleState& st = it->second;
    auto bytes = ctx_.device().read_buffer(st.ribbon, 0, st.capacity * (st.trail_points + 1) * 2 * static_cast<std::uint32_t>(sizeof(ParticleInstance)));
    if (!bytes) return std::move(bytes).error();
    out.resize(bytes.value().size() / sizeof(ParticleInstance));
    std::memcpy(out.data(), bytes.value().data(), out.size() * sizeof(ParticleInstance));
    return out;
}

void SceneRenderer::submit_gpu_particles(const GpuParticleEmitter& emitter) {
    if (emitter.capacity == 0 || emitter.key == 0) return;
    GpuParticleEmitter e = emitter;
    e.capacity = std::min(e.capacity, kMaxGpuParticles);
    gpu_emitters_.push_back(e);
}

Result<std::vector<ParticleInstance>> SceneRenderer::read_gpu_particle_draw(std::uint64_t key) {
    std::vector<ParticleInstance> out;
    const auto it = gpu_particle_states_.find(key);
    if (it == gpu_particle_states_.end() || !it->second.instances) return out;
    const GpuParticleState& st = it->second;
    auto bytes = ctx_.device().read_buffer(st.sorted_last ? st.sorted : st.instances, 0,
                                           st.capacity * static_cast<std::uint32_t>(sizeof(ParticleInstance)));
    if (!bytes) return std::move(bytes).error();
    out.resize(bytes.value().size() / sizeof(ParticleInstance));
    std::memcpy(out.data(), bytes.value().data(), out.size() * sizeof(ParticleInstance));
    return out;
}

Result<std::vector<GpuParticleSpawn>> SceneRenderer::read_gpu_particles(std::uint64_t key) {
    std::vector<GpuParticleSpawn> out;
    const auto it = gpu_particle_states_.find(key);
    if (it == gpu_particle_states_.end() || !it->second.state) return out;
    auto bytes = ctx_.device().read_buffer(it->second.state, 0, it->second.capacity * static_cast<std::uint32_t>(sizeof(GpuParticleSpawn)));
    if (!bytes) return std::move(bytes).error();
    out.resize(bytes.value().size() / sizeof(GpuParticleSpawn));
    std::memcpy(out.data(), bytes.value().data(), out.size() * sizeof(GpuParticleSpawn));
    return out;
}

bool SceneRenderer::ensure_motion_pipelines() {
    if (motion_cull_) return true;
    if (motion_failed_) return false;
    auto& d = ctx_.device();
    auto vs = ctx_.shader("motion.vert");
    auto skin_vs = vs ? ctx_.shader("motion_skinned.vert") : Result<rhi::ShaderHandle>(vs.error());
    auto fs = skin_vs ? ctx_.shader("motion.frag") : Result<rhi::ShaderHandle>(skin_vs.error());
    std::array<rhi::PipelineHandle, 8> made{};
    std::optional<Error> failure;
    if (!fs) failure = fs.error();
    if (!failure) {
        rhi::PipelineDesc desc;
        desc.vertex = vs.value();
        desc.fragment = fs.value();
        desc.vertex_buffers = {{0, sizeof(Vertex3D), false}, {1, sizeof(MotionInstance), true}};
        desc.attributes = {{0, 0, rhi::VertexFormat::Float3, 0}};
        for (std::uint32_t i = 0; i < 4; ++i) desc.attributes.push_back({4 + i, 1, rhi::VertexFormat::Float4, i * 16});
        for (std::uint32_t i = 0; i < 3; ++i) desc.attributes.push_back({8 + i, 1, rhi::VertexFormat::Float4, 64 + i * 16});
        // Test against the finished scene depth without writing it: only visible surfaces get motion.
        desc.depth_test = true;
        desc.depth_write = false;
        desc.depth_compare = rhi::CompareOp::LessEqual;
        desc.depth_format = depth_format_;
        desc.color_targets = {{rhi::Format::RG16_FLOAT, rhi::BlendMode::Opaque}};
        motion_desc_ = desc;
        motion_desc_.cull = rhi::CullMode::Back;
        rhi::PipelineDesc skin = desc;
        skin.vertex = skin_vs.value();
        skin.vertex_buffers.push_back({2, sizeof(SkinVertex), false});
        skin.attributes.push_back({11, 2, rhi::VertexFormat::UShort4, 0});
        skin.attributes.push_back({12, 2, rhi::VertexFormat::Float4, 8});
        skin.attributes.push_back({13, 1, rhi::VertexFormat::Float4, 112});
        const rhi::PipelineDesc* descs[4] = {&desc, &desc, &skin, &skin};
        const char* names[8] = {"motion_vectors", "motion_vectors_double_sided", "motion_vectors_skinned",
                                "motion_vectors_skinned_double_sided", "motion_vectors_alpha_tested",
                                "motion_vectors_alpha_tested_double_sided", "motion_vectors_alpha_tested_skinned",
                                "motion_vectors_alpha_tested_skinned_double_sided"};
        for (int i = 0; i < 8 && !failure; ++i) {
            rhi::PipelineDesc pd = *descs[i & 3];
            pd.name = names[i];
            pd.cull = (i & 1) ? rhi::CullMode::None : rhi::CullMode::Back;
            // Alpha-tested (D2): only where the cut-out surface itself wrote the depth.
            if (i >= 4) pd.depth_compare = rhi::CompareOp::Equal;
            auto p = d.create_pipeline(camera_depth(pd));
            if (!p) failure = p.error();
            else made[i] = p.value();
        }
    }
    if (failure) {
        GAMUT_LOG_WARN("render", "object motion vectors disabled: {}", failure->message);
        for (auto p : made)
            if (p) d.destroy(p);
        motion_failed_ = true;
        return false;
    }
    motion_cull_ = made[0];
    motion_double_ = made[1];
    skin_motion_cull_ = made[2];
    skin_motion_double_ = made[3];
    motion_pipelines_ = made;
    return true;
}

Status SceneRenderer::ensure_buffer(rhi::BufferHandle& buffer, std::uint32_t& capacity, std::uint32_t bytes,
                                    std::uint32_t usage, const char* name) {
    if (buffer && bytes <= capacity) return {};
    auto& d = ctx_.device();
    if (buffer) d.destroy(buffer);
    buffer = {};
    capacity = std::max({bytes, capacity * 2, 4096u});
    auto b = d.create_buffer({name, capacity, usage});
    if (!b) {
        capacity = 0;
        return std::move(b).error();
    }
    buffer = b.value();
    return {};
}

Result<std::uint32_t> SceneRenderer::read_occlusion_survivors() {
    if (occl_batches_ == 0 || !occl_args_) return 0u;
    auto bytes = ctx_.device().read_buffer(occl_args_, 0, occl_batches_ * sizeof(rhi::IndexedIndirectCommand));
    if (!bytes) return std::move(bytes).error();
    std::uint32_t total = 0;
    for (std::uint32_t i = 0; i < occl_batches_; ++i) {
        rhi::IndexedIndirectCommand c;
        std::memcpy(&c, bytes.value().data() + i * sizeof(c), sizeof(c));
        total += c.instance_count;
    }
    return total;
}

Result<ImageF> SceneRenderer::read_hdr_color() {
    ImageF img;
    if (!hdr_readback_valid_ || !hdr_readback_tex_) return img;
    auto px = ctx_.device().read_texture(hdr_readback_tex_);
    if (!px) return std::move(px).error();
    const auto& bytes = px.value();
    const std::size_t n = std::size_t{hdr_readback_w_} * hdr_readback_h_ * 4;
    if (bytes.size() < n * 2) return make_error(ErrorCode::DeviceError, "HDR readback returned too few bytes");
    img.width = hdr_readback_w_;
    img.height = hdr_readback_h_;
    img.pixels.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::uint16_t h;
        std::memcpy(&h, bytes.data() + i * 2, 2);
        img.pixels[i] = half_to_float(h);
    }
    for (std::size_t i = 3; i < n; i += 4) img.pixels[i] = 1.0f;
    return img;
}

Result<OverdrawStats> SceneRenderer::read_overdraw() {
    OverdrawStats s;
    if (!overdraw_valid_ || !overdraw_tex_) return s;
    auto px = ctx_.device().read_texture(overdraw_tex_);
    if (!px) return std::move(px).error();
    s.width = overdraw_w_;
    s.height = overdraw_h_;
    const auto& bytes = px.value();
    for (std::size_t i = 0; i + 3 < bytes.size(); i += 4) {
        const std::uint32_t n = bytes[i];
        if (n == 0) continue;
        ++s.covered_pixels;
        s.layers += n;
        s.max_layers = std::max(s.max_layers, n);
        const std::uint32_t p = bytes[i + 1]; // particle layers (overdraw_particle.frag)
        if (p == 0) continue;
        ++s.particle_pixels;
        s.particle_layers += p;
        s.particle_max_layers = std::max(s.particle_max_layers, p);
    }
    return s;
}

Result<rhi::PipelineHandle> SceneRenderer::flat_pipeline(bool skinned, bool wire, rhi::Format format) {
    auto& slot = flat_pipelines_[static_cast<std::uint32_t>(format)][skinned ? 1 : 0][wire ? 1 : 0];
    if (slot) return slot;
    auto fs = ctx_.shader("debug_flat.frag");
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d = flat_desc_[skinned ? 1 : 0];
    d.name = std::format("debug_{}{}", wire ? "wire" : "fill", skinned ? "_skinned" : "");
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None; // back faces too: hidden edges are part of the wireframe
    d.wireframe = wire;
    d.depth_format = depth_format_;
    d.depth_compare = rhi::CompareOp::LessEqual;
    // Fills write depth pushed slightly back so their own edges win the depth test; the
    // Wireframe view's edges test nothing (every edge shows), the Lod view's test the fills.
    d.depth_test = true;
    d.depth_write = !wire;
    if (!wire) {
        d.depth_bias_constant = 1.0f;
        d.depth_bias_slope = 1.0f;
    }
    d.color_targets = {{format, wire ? rhi::BlendMode::Alpha : rhi::BlendMode::Opaque}};
    auto p = ctx_.device().create_pipeline(camera_depth(d));
    if (!p) return p;
    slot = p.value();
    return p;
}

Result<rhi::PipelineHandle> SceneRenderer::overdraw_particle_pipeline(int kind) {
    const std::string key = kind == 0 ? "overdraw_particles" : "overdraw_ribbons";
    if (auto it = post_.find(key); it != post_.end()) return it->second;
    auto vs = ctx_.shader(kind == 0 ? "particle.vert" : "ribbon.vert");
    if (!vs) return std::move(vs).error();
    auto fs = ctx_.shader("overdraw_particle.frag");
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d;
    d.name = key;
    d.vertex = vs.value();
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None;
    // Same layout as the particle and ribbon pipelines (create()).
    d.vertex_buffers = {{0, sizeof(ParticleInstance), kind == 0}};
    d.attributes = {{0, 0, rhi::VertexFormat::Float4, 0}, {1, 0, rhi::VertexFormat::Float4, 16}, {2, 0, rhi::VertexFormat::Float4, 32}};
    d.depth_test = d.depth_write = false;
    d.depth_format = rhi::Format::Invalid;
    d.color_targets = {{rhi::Format::RGBA8_UNORM, rhi::BlendMode::Additive}};
    auto p = ctx_.device().create_pipeline(d);
    if (!p) return p;
    post_.emplace(key, p.value());
    return p;
}

Result<rhi::PipelineHandle> SceneRenderer::precipitation_pipeline(bool splash, bool reactive) {
    const std::string key = std::string(splash ? "precipitation_splash" : "precipitation") + (reactive ? "#reactive" : "");
    if (auto it = post_.find(key); it != post_.end()) return it->second;
    auto vs = ctx_.shader(splash ? "splash.vert" : "precipitation.vert");
    if (!vs) return std::move(vs).error();
    auto fs = ctx_.shader(depth_reader(reactive ? "precipitation.frag#reactive" : "precipitation.frag"));
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d;
    d.name = key;
    d.vertex = vs.value();
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None;
    d.color_targets = {{hdr_format_, rhi::BlendMode::Alpha}};
    if (reactive) d.color_targets.push_back({rhi::Format::R8_UNORM, rhi::BlendMode::Alpha});
    auto p = ctx_.device().create_pipeline(d);
    if (!p) return p;
    post_.emplace(key, p.value());
    return p;
}

Result<rhi::PipelineHandle> SceneRenderer::reactive_pipeline(int kind, bool additive) {
    static constexpr const char* names[3][2] = {{"particles_alpha#reactive", "particles_additive#reactive"},
                                                {"ribbons_alpha#reactive", "ribbons_additive#reactive"},
                                                {"water#reactive", "water#reactive"}};
    const std::string key = names[kind][additive ? 1 : 0];
    if (auto it = post_.find(key); it != post_.end()) return it->second;
    auto vs = ctx_.shader(kind == 0 ? "particle.vert" : kind == 1 ? "ribbon.vert" : "water.vert");
    if (!vs) return std::move(vs).error();
    auto fs = ctx_.shader(depth_reader(kind == 2 ? "water.frag#reactive" : "particle.frag#reactive"));
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d;
    d.name = key;
    d.vertex = vs.value();
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None;
    if (kind < 2) {
        // Same layout as the plain particle and ribbon pipelines (create()).
        d.vertex_buffers = {{0, sizeof(ParticleInstance), kind == 0}};
        d.attributes = {{0, 0, rhi::VertexFormat::Float4, 0}, {1, 0, rhi::VertexFormat::Float4, 16}, {2, 0, rhi::VertexFormat::Float4, 32}};
    }
    // The mask blends like the colour: "over" accumulates coverage, additive adds brightness.
    const rhi::BlendMode blend = additive ? rhi::BlendMode::Additive : rhi::BlendMode::Alpha;
    d.color_targets = {{hdr_format_, blend}, {rhi::Format::R8_UNORM, blend}};
    auto p = ctx_.device().create_pipeline(d);
    if (!p) return p;
    post_.emplace(key, p.value());
    return p;
}

Result<rhi::PipelineHandle> SceneRenderer::reactive_mesh_pipeline(std::uint32_t variant, bool double_sided) {
    if (variant >= kVertexVariants) return Error{ErrorCode::InvalidArgument, "reactive mesh pipeline: bad vertex variant"};
    std::string key = std::format("reactive_mesh/{}/{}", variant, double_sided ? 1 : 0);
    if (auto it = post_.find(key); it != post_.end()) return it->second;
    auto fs = ctx_.shader(depth_reader("reactive_mesh.frag"));
    if (!fs) return std::move(fs).error();
    // The forward variant's vertex stage and layouts; one R8 target, no depth attachment (the
    // shader tests against the sampled opaque depth), single-sampled like the mask.
    rhi::PipelineDesc d = variant_desc(variant);
    d.name = key;
    d.fragment = fs.value();
    d.cull = double_sided ? rhi::CullMode::None : rhi::CullMode::Back;
    d.depth_test = false;
    d.depth_write = false;
    d.depth_format = rhi::Format::Invalid;
    d.sample_count = 1;
    d.alpha_to_coverage = false;
    d.color_targets = {{rhi::Format::R8_UNORM, rhi::BlendMode::Alpha}};
    auto p = ctx_.device().create_pipeline(d);
    if (!p) return p;
    post_.emplace(std::move(key), p.value());
    return p;
}

Result<rhi::PipelineHandle> SceneRenderer::post_pipeline(const char* fragment, rhi::Format format, rhi::BlendMode blend,
                                                         rhi::Format second) {
    std::string key = std::format("{}/{}/{}/{}", fragment, static_cast<int>(format), static_cast<int>(blend), static_cast<int>(second));
    if (auto it = post_.find(key); it != post_.end()) return it->second;
    auto vs = ctx_.shader("fullscreen.vert");
    if (!vs) return std::move(vs).error();
    auto fs = ctx_.shader(fragment);
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d;
    d.name = fragment;
    d.vertex = vs.value();
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None;
    d.color_targets = {{format, blend}};
    if (second != rhi::Format::Invalid) d.color_targets.push_back({second, rhi::BlendMode::Opaque});
    auto p = ctx_.device().create_pipeline(d);
    if (!p) return p;
    post_.emplace(std::move(key), p.value());
    return p;
}

void SceneRenderer::set_frame_capture(std::string pass, std::string resource) {
    capture_pass_ = std::move(pass);
    capture_resource_ = std::move(resource);
    if (capture_pass_.empty() && capture_tex_) {
        ctx_.device().destroy(capture_tex_);
        capture_tex_ = {};
        capture_w_ = capture_h_ = 0;
    }
}

Status SceneRenderer::prepare_frame_capture(RenderGraph& graph, std::uint32_t width, std::uint32_t height) {
    if (capture_pass_.empty() || width == 0 || height == 0) return {};
    auto& dev = ctx_.device();
    if (!capture_tex_ || capture_w_ != width || capture_h_ != height) {
        if (capture_tex_) dev.destroy(capture_tex_);
        capture_tex_ = {};
        rhi::TextureDesc d = color_desc(rhi::Format::RGBA8_UNORM, width, height);
        d.name = "frame_capture";
        auto made = dev.create_texture(d);
        if (!made) return std::move(made).error();
        capture_tex_ = made.value();
        capture_w_ = width;
        capture_h_ = height;
    }
    graph.set_debug_capture({capture_pass_, capture_resource_, capture_tex_});
    return {};
}

Status SceneRenderer::ensure_exposure_textures() {
    if (exposure_[0]) return {};
    for (int i = 0; i < 2; ++i) {
        rhi::TextureDesc d = color_desc(rhi::Format::R32_FLOAT, 1, 1);
        d.name = i == 0 ? "exposure_a" : "exposure_b";
        auto t = ctx_.device().create_texture(d);
        if (!t) return std::move(t).error();
        exposure_[i] = t.value();
    }
    adaptation_valid_ = false;
    return {};
}

Status SceneRenderer::ensure_history(std::uint32_t index, std::uint32_t width, std::uint32_t height) {
    if (history_[index] && history_w_[index] == width && history_h_[index] == height) return {};
    if (history_[index]) ctx_.device().destroy(history_[index]);
    history_[index] = {};
    rhi::TextureDesc d = color_desc(hdr_format_, width, height);
    d.name = index == 0 ? "taa_history_a" : "taa_history_b";
    auto t = ctx_.device().create_texture(d);
    if (!t) return std::move(t).error();
    history_[index] = t.value();
    history_w_[index] = width;
    history_h_[index] = height;
    if (depth_history_[index]) ctx_.device().destroy(depth_history_[index]);
    depth_history_[index] = {};
    rhi::TextureDesc dd = color_desc(depth_history_format_, width, height);
    dd.name = index == 0 ? "taa_depth_history_a" : "taa_depth_history_b";
    auto dt = ctx_.device().create_texture(dd);
    if (!dt) return std::move(dt).error();
    depth_history_[index] = dt.value();
    return {};
}

void SceneRenderer::begin(const Camera3D& camera, const DirectionalLight& sun, const Environment& env) {
    camera_ = camera;
    sun_ = sun;
    env_ = env;
    if (camera_.orthographic()) {
        // Distance fog is measured from the eye, which an orthographic view places far back.
        env_.fog_mode = FogMode::None;
        env_.volumetric_fog.enabled = false;
    }
    points_.clear();
    spots_.clear();
    areas_.clear();
    draws_.clear();
    material_count_ = 0;
    std::fill(material_table_.begin(), material_table_.end(), 0u);
    probes_.clear();
    probe_requests_ = probe_unbaked_ = probe_over_budget_ = 0;
    volume_ = nullptr;
    lines_.clear();
    palette_.clear();
    strand_jobs_.clear();
    strand_guides_.clear();
    particles_.clear();
    particle_batches_.clear();
    gpu_emitters_.clear();
    decals_.clear();
    waters_.clear();
    mirrors_.clear();
    fog_volumes_.clear();
    stats_ = {};
    ++pipeline_clock_; // a new frame: last frame's surface pipelines may now be trimmed (ADR-1268)
    // Cached instance groups nobody asked for in the last 120 frames are released.
    ++group_frame_;
    // Retained static records not submitted for 120 frames are forgotten (checked every 64 frames).
    if ((group_frame_ & 63u) == 0)
        for (std::uint32_t i = 0; i < static_records_.size(); ++i) {
            StaticRecord& r = static_records_[i];
            if (r.key == 0 || r.seen_frame + 120 >= group_frame_) continue;
            if (r.bucket != ~0u) { // normally already left at its first missed frame
                auto& members = static_buckets_[r.bucket].members;
                members.erase(std::remove(members.begin(), members.end(), i), members.end());
                static_buckets_[r.bucket].dirty = true;
            }
            static_index_.erase(r.key);
            release_static_material(r.material);
            r = StaticRecord{};
            static_free_.push_back(i);
        }
    for (auto it = group_cache_.begin(); it != group_cache_.end();) {
        const InstanceGroup* g = find_group(groups_, it->second);
        if (!g || g->last_used + 120 < group_frame_) {
            destroy_instance_group(it->second);
            it = group_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void SceneRenderer::add_point_light(const PointLight& light) { points_.push_back(light); }
void SceneRenderer::add_spot_light(const SpotLight& light) { spots_.push_back(light); }
void SceneRenderer::add_area_light(const AreaLight& light) { areas_.push_back(light); }

Status SceneRenderer::set_cookie(std::uint64_t key, const Image& image, std::uint64_t version) {
    if (key == 0) return make_error(ErrorCode::InvalidArgument, "cookie key 0 is reserved for 'no cookie'");
    if (image.width == 0 || image.height == 0 || image.pixels.size() < std::size_t{image.width} * image.height * 4)
        return make_error(ErrorCode::InvalidArgument, "cookie image is empty");
    std::uint32_t slot = 0;
    if (const auto it = cookie_slots_.find(key); it != cookie_slots_.end()) {
        slot = it->second.slot;
    } else if (!cookie_free_.empty()) {
        slot = cookie_free_.back();
        cookie_free_.pop_back();
    } else {
        constexpr std::size_t kTexels = std::size_t{kCookieSize} * kCookieSize;
        if (cookie_texels_.size() / kTexels >= kMaxCookies)
            return make_error(ErrorCode::LimitExceeded, std::format("at most {} light cookies can be registered", kMaxCookies));
        slot = static_cast<std::uint32_t>(cookie_texels_.size() / kTexels);
        cookie_texels_.resize(cookie_texels_.size() + kTexels);
    }
    // Resample to kCookieSize^2 in linear light: a box over each target texel's footprint when
    // shrinking (no aliasing from large gobo images), bilinear when enlarging.
    std::array<float, 256> to_linear{};
    for (std::size_t i = 0; i < to_linear.size(); ++i) to_linear[i] = math::srgb_to_linear(static_cast<float>(i) / 255.0f);
    const auto texel = [&](std::uint32_t x, std::uint32_t y, std::uint32_t c) {
        return to_linear[image.pixels[(std::size_t{y} * image.width + x) * 4 + c]];
    };
    const float sx = static_cast<float>(image.width) / kCookieSize, sy = static_cast<float>(image.height) / kCookieSize;
    std::uint32_t* out = cookie_texels_.data() + std::size_t{slot} * kCookieSize * kCookieSize;
    for (std::uint32_t y = 0; y < kCookieSize; ++y) {
        for (std::uint32_t x = 0; x < kCookieSize; ++x) {
            std::array<float, 3> c{};
            if (sx > 1.0f || sy > 1.0f) {
                const auto x0 = static_cast<std::uint32_t>(static_cast<float>(x) * sx);
                const auto y0 = static_cast<std::uint32_t>(static_cast<float>(y) * sy);
                const std::uint32_t x1 = std::clamp(static_cast<std::uint32_t>(std::ceil(static_cast<float>(x + 1) * sx)), x0 + 1, image.width);
                const std::uint32_t y1 = std::clamp(static_cast<std::uint32_t>(std::ceil(static_cast<float>(y + 1) * sy)), y0 + 1, image.height);
                for (std::uint32_t yy = y0; yy < y1; ++yy)
                    for (std::uint32_t xx = x0; xx < x1; ++xx)
                        for (std::uint32_t k = 0; k < 3; ++k) c[k] += texel(xx, yy, k);
                const auto n = static_cast<float>((x1 - x0) * (y1 - y0));
                for (float& v : c) v /= n;
            } else {
                const float fx = std::clamp((static_cast<float>(x) + 0.5f) * sx - 0.5f, 0.0f, static_cast<float>(image.width - 1));
                const float fy = std::clamp((static_cast<float>(y) + 0.5f) * sy - 0.5f, 0.0f, static_cast<float>(image.height - 1));
                const auto x0 = static_cast<std::uint32_t>(fx), y0 = static_cast<std::uint32_t>(fy);
                const std::uint32_t x1 = std::min(x0 + 1, image.width - 1), y1 = std::min(y0 + 1, image.height - 1);
                const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
                for (std::uint32_t k = 0; k < 3; ++k) {
                    const float top = texel(x0, y0, k) + (texel(x1, y0, k) - texel(x0, y0, k)) * tx;
                    const float bottom = texel(x0, y1, k) + (texel(x1, y1, k) - texel(x0, y1, k)) * tx;
                    c[k] = top + (bottom - top) * ty;
                }
            }
            std::uint32_t packed = 0xff000000u;
            for (std::uint32_t k = 0; k < 3; ++k) {
                const float e = math::linear_to_srgb(std::clamp(c[k], 0.0f, 1.0f));
                packed |= static_cast<std::uint32_t>(std::lround(e * 255.0f)) << (8u * k);
            }
            out[std::size_t{y} * kCookieSize + x] = packed;
        }
    }
    cookie_slots_[key] = {slot, version};
    cookies_dirty_ = true;
    return {};
}

void SceneRenderer::remove_cookie(std::uint64_t key) {
    const auto it = cookie_slots_.find(key);
    if (it == cookie_slots_.end()) return;
    cookie_free_.push_back(it->second.slot);
    cookie_slots_.erase(it);
}

namespace {
// Branchless orthonormal basis around unit `n` (Duff et al. 2017); pbr.frag has the same code.
void duff_basis(Vec3 n, Vec3& t, Vec3& b) noexcept {
    const float sign = n.z >= 0.0f ? 1.0f : -1.0f;
    const float a = -1.0f / (sign + n.z);
    const float c = n.x * n.y * a;
    t = {1.0f + sign * n.x * n.x * a, sign * c, -sign * n.x};
    b = {c, sign + n.y * n.y * a, -n.y};
}
} // namespace

float area_light_basis_angle(Vec3 direction, Vec3 right) noexcept {
    const Vec3 n = length(direction) > 1e-6f ? normalize(direction) : Vec3{0, -1, 0};
    Vec3 t, b;
    duff_basis(n, t, b);
    const float x = dot(right, t), y = dot(right, b);
    return (std::abs(x) + std::abs(y) > 1e-6f) ? std::atan2(y, x) : 0.0f;
}

Vec3 area_light_right(Vec3 direction, float angle) noexcept {
    const Vec3 n = length(direction) > 1e-6f ? normalize(direction) : Vec3{0, -1, 0};
    Vec3 t, b;
    duff_basis(n, t, b);
    return t * std::cos(angle) + b * std::sin(angle);
}

void SceneRenderer::set_irradiance_volume(const IrradianceVolume* volume, float intensity, float normal_offset, bool baked) {
    volume_ = volume;
    volume_baked_ = volume && baked;
    volume_intensity_ = std::isfinite(intensity) ? std::max(intensity, 0.0f) : 1.0f;
    volume_normal_offset_ = std::isfinite(normal_offset) ? std::clamp(normal_offset, 0.0f, 4.0f) : 0.0f;
}

void SceneRenderer::add_reflection_probe(const ReflectionProbe& probe) {
    ++probe_requests_;
    if (!probe.map || !probe.map->cube() || !probe.box.valid()) {
        ++probe_unbaked_;
        return;
    }
    if (probes_.size() >= kMaxReflectionProbes) {
        ++probe_over_budget_;
        return;
    }
    probes_.push_back(probe);
}

void SceneRenderer::add_decal(const Decal& decal) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            if (!std::isfinite(decal.transform[c][r])) return;
    if (decal.color.a <= 0.0f || !std::isfinite(decal.color.a)) return;
    decals_.push_back(decal);
}

void SceneRenderer::add_fog_volume(const FogVolume& volume) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            if (!std::isfinite(volume.transform[c][r])) return;
    if (!(volume.density > 0.0f) || !std::isfinite(volume.density)) return;
    fog_volumes_.push_back(volume);
}

void SceneRenderer::add_water(const WaterSurface& water) {
    auto finite3 = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!finite3(water.center) || !(water.half_extent.x > 0) || !(water.half_extent.y > 0) ||
        !std::isfinite(water.half_extent.x * water.half_extent.y))
        return;
    WaterSurface w = water;
    if (!std::isfinite(w.yaw)) w.yaw = 0.0f;
    for (WaterWave& wave : w.waves)
        if (!std::isfinite(wave.k) || !std::isfinite(wave.amplitude) || !std::isfinite(wave.q) || !std::isfinite(wave.phase) ||
            !std::isfinite(wave.direction.x) || !std::isfinite(wave.direction.y) || wave.k <= 0)
            wave = WaterWave{{1, 0}, 1, 0, 0, 0};
    w.resolution = std::clamp(w.resolution, 16u, 512u);
    w.clarity = std::isfinite(w.clarity) ? std::max(w.clarity, 0.05f) : 4.0f;
    w.foam = std::isfinite(w.foam) ? std::clamp(w.foam, 0.0f, 1.0f) : 0.0f;
    w.refraction = std::isfinite(w.refraction) ? std::clamp(w.refraction, 0.0f, 0.2f) : 0.0f;
    w.roughness = std::isfinite(w.roughness) ? std::clamp(w.roughness, 0.01f, 1.0f) : 0.06f;
    w.time = std::isfinite(w.time) ? w.time : 0.0f;
    if (w.ocean && (w.ocean->n < 2 || w.ocean->displacement.size() != static_cast<std::size_t>(w.ocean->n) * w.ocean->n ||
                    w.ocean->normal.size() != w.ocean->displacement.size() || !(w.ocean->tile_size > 0) ||
                    !std::isfinite(w.ocean->max_height + w.ocean->max_horizontal)))
        w.ocean.reset();
    waters_.push_back(w);
}

void SceneRenderer::add_mirror(const MirrorSurface& mirror) {
    if (mirrors_.size() >= kMaxMirrorSurfaces) return;
    MirrorSurface m = mirror;
    const auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!finite(m.center) || !finite(m.normal) || !finite(m.up) || !(length(m.normal) > 1e-6f)) return;
    m.normal = normalize(m.normal);
    m.up = m.up - m.normal * dot(m.up, m.normal); // in the plane
    if (!(length(m.up) > 1e-6f)) m.up = std::fabs(m.normal.y) < 0.9f ? Vec3{0, 1, 0} - m.normal * m.normal.y : Vec3{0, 0, 1} - m.normal * m.normal.z;
    m.up = normalize(m.up);
    m.half_extent = {std::isfinite(m.half_extent.x) ? std::max(m.half_extent.x, 0.001f) : 0.5f,
                     std::isfinite(m.half_extent.y) ? std::max(m.half_extent.y, 0.001f) : 0.5f};
    m.reflectance = std::isfinite(m.reflectance) ? std::clamp(m.reflectance, 0.0f, 1.0f) : 0.9f;
    m.fog = std::isfinite(m.fog) ? std::clamp(m.fog, 0.0f, 1.0f) : 0.0f;
    if (!(m.reflectance > 0.0f)) return;
    mirrors_.push_back(m);
}

namespace {
Aabb mirror_bounds(const MirrorSurface& m) {
    const Vec3 right = cross(m.up, m.normal);
    const Vec3 a = right * m.half_extent.x, b = m.up * m.half_extent.y;
    const Vec3 e{std::fabs(a.x) + std::fabs(b.x) + 0.01f, std::fabs(a.y) + std::fabs(b.y) + 0.01f, std::fabs(a.z) + std::fabs(b.z) + 0.01f};
    return {m.center - e, m.center + e};
}
} // namespace

const Material* SceneRenderer::intern_material(const Material& m, std::uint64_t key) {
    MaterialSignature sig;
    pack_material(m, sig);
    return intern_material(m, sig, key);
}

const Material* SceneRenderer::intern_material(const Material& m, const MaterialSignature& sig, std::uint64_t key) {
    if (material_table_.size() < 2u * (material_count_ + 1u)) { // keep the load factor <= 1/2
        material_table_.assign(std::max<std::size_t>(64, material_table_.size() * 2), 0u);
        const std::size_t mask = material_table_.size() - 1;
        for (std::uint32_t i = 0; i < material_count_; ++i) {
            std::size_t h = static_cast<std::size_t>(material_keys_[i] * 0x9E3779B97F4A7C15ull >> 32) & mask;
            while (material_table_[h] != 0u) h = (h + 1) & mask;
            material_table_[h] = i + 1;
        }
    }
    const std::size_t mask = material_table_.size() - 1;
    std::size_t h = static_cast<std::size_t>(key * 0x9E3779B97F4A7C15ull >> 32) & mask;
    for (; material_table_[h] != 0u; h = (h + 1) & mask) {
        const std::uint32_t i = material_table_[h] - 1;
        Material& existing = material_chunks_[i / kMaterialChunk][i % kMaterialChunk];
        if (material_keys_[i] == key && material_sigs_[i] == sig) return &existing;
    }
    const std::uint32_t i = material_count_++;
    if (i / kMaterialChunk >= material_chunks_.size()) material_chunks_.push_back(std::make_unique<Material[]>(kMaterialChunk));
    if (material_keys_.size() <= i) {
        material_keys_.resize(i + 1);
        material_sigs_.resize(i + 1);
    }
    material_keys_[i] = key;
    material_sigs_[i] = sig;
    Material& slot = material_chunks_[i / kMaterialChunk][i % kMaterialChunk];
    slot = m;
    material_table_[h] = i + 1;
    return &slot;
}

void SceneRenderer::submit(const GpuMesh& mesh, const Material& material, const Mat4& model, std::uint64_t motion_id,
                           Vec2 lightmap_uv_offset) {
    if (!mesh.valid()) return;
    MaterialSignature sig;
    pack_material(material, sig);
    submit_packed(mesh, material, sig, signature_hash(sig), model, motion_id, lightmap_uv_offset);
}

void SceneRenderer::submit_packed(const GpuMesh& mesh, const Material& material, const MaterialSignature& sig,
                                  std::uint64_t mkey, const Mat4& model, std::uint64_t motion_id, Vec2 lightmap_uv_offset) {
    ++stats_.submitted;
    Draw d{&mesh, intern_material(material, sig, mkey), model, 0.0f, mix(mkey, reinterpret_cast<std::uintptr_t>(&mesh))};
    d.motion_id = motion_id;
    d.lightmap_offset = lightmap_uv_offset;
    draws_.push_back(d);
}

void SceneRenderer::submit_static(std::uint64_t key, const GpuMesh& mesh, const Material& material, const Mat4& model,
                                  Vec2 lightmap_uv_offset) {
    if (!mesh.valid()) return;
    if (!settings_.retain_static_draws || key == 0 || material.blend != MaterialBlend::Opaque) {
        MaterialSignature sig;
        pack_material(material, sig);
        submit_packed(mesh, material, sig, signature_hash(sig), model, key, lightmap_uv_offset);
        return;
    }
    // Direct-mapped hint in front of the key map: entity keys are dense in their low bits, so a
    // steady-state lookup is one array read and one key compare (stale or reused slots fail the
    // compare and fall back to the map).
    const std::size_t hint_slot = static_hint_.empty() ? 0 : static_cast<std::size_t>(key) & (static_hint_.size() - 1);
    std::uint32_t index = static_hint_.empty() ? 0u : static_hint_[hint_slot];
    bool inserted = false;
    if (index != 0 && static_records_[index - 1].key == key) {
        --index;
    } else {
        auto [map_it, fresh] = static_index_.try_emplace(key, 0u);
        inserted = fresh;
        if (inserted) {
            if (!static_free_.empty()) {
                map_it->second = static_free_.back();
                static_free_.pop_back();
            } else {
                map_it->second = static_cast<std::uint32_t>(static_records_.size());
                static_records_.emplace_back();
            }
            static_records_[map_it->second] = StaticRecord{};
            static_records_[map_it->second].key = key;
        }
        index = map_it->second;
        if (static_hint_.size() < static_records_.size() * 2) {
            std::size_t n = 1024;
            while (n < static_records_.size() * 2) n *= 2;
            static_hint_.assign(n, 0u); // refilled lazily
        }
        static_hint_[static_cast<std::size_t>(key) & (static_hint_.size() - 1)] = index + 1;
    }
    StaticRecord& r = static_records_[index];
    if (r.seen_frame == group_frame_ && !inserted) {
        // The same key twice in one frame: not one object; draw this copy individually.
        MaterialSignature sig;
        pack_material(material, sig);
        submit_packed(mesh, material, sig, signature_hash(sig), model, 0, lightmap_uv_offset);
        return;
    }
    r.seen_frame = group_frame_;
    // A mesh replaced at the same address (hot reload, recycled procedural mesh) changes its
    // bounds or index count, which retained cluster bounds and draws depend on. The material is
    // compared against the stored copy: bytewise first (copies of one material usually match,
    // padding included), field by field when the bytes differ; no packing or hashing.
    const bool unchanged = !inserted && r.mesh == &mesh && r.mesh_bounds.min == mesh.bounds.min && r.mesh_bounds.max == mesh.bounds.max &&
                           r.mesh_indices == mesh.lods[0].index_count && std::memcmp(&r.model, &model, sizeof(Mat4)) == 0 && // NOLINT(bugprone-suspicious-memory-comparison): bitwise change test, a false mismatch only re-records
                           r.lightmap_offset.x == lightmap_uv_offset.x && r.lightmap_offset.y == lightmap_uv_offset.y &&
                           (std::memcmp(&static_materials_[r.material].material, &material, sizeof(Material)) == 0 || // NOLINT(bugprone-suspicious-memory-comparison): fast path, same_material decides on mismatch
                            same_material(static_materials_[r.material].material, material));
    if (!unchanged) {
        if (r.bucket != ~0u) static_buckets_[r.bucket].dirty = true; // rebuilt without it
        r.bucket = ~0u;
        r.mesh = &mesh;
        r.mesh_bounds = mesh.bounds;
        r.mesh_indices = mesh.lods[0].index_count;
        r.model = model;
        r.lightmap_offset = lightmap_uv_offset;
        const std::uint32_t slot = acquire_static_material(material);
        if (!inserted) release_static_material(r.material);
        r.material = slot;
        r.stable = 0;
        const StaticMaterial& sm = static_materials_[slot];
        submit_packed(mesh, material, sm.sig, sm.mkey, model, key, lightmap_uv_offset);
        return;
    }
    const StaticMaterial& sm = static_materials_[r.material];
    const MaterialSignature& sig = sm.sig;
    if (r.bucket != ~0u) {
        ++static_buckets_[r.bucket].seen;
        ++stats_.submitted;
        return;
    }
    if (++r.stable < settings_.static_promote_frames) {
        submit_packed(mesh, material, sig, sm.mkey, model, key, lightmap_uv_offset);
        return;
    }
    // Promote: join (or open) the bucket of its mesh, material and 256 m cell.
    const auto cell = [](float v) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(v * (1.0f / 256.0f))) & 0x1FFFFF); };
    const std::uint64_t cell_key = cell(model.c[3].x) | (cell(model.c[3].y) << 21) | (cell(model.c[3].z) << 42);
    const std::uint64_t bucket_key = mix(mix(sm.mkey, reinterpret_cast<std::uintptr_t>(&mesh)), cell_key);
    auto [bit, bnew] = static_bucket_index_.try_emplace(bucket_key, 0u);
    if (bnew) {
        if (!static_bucket_free_.empty()) {
            bit->second = static_bucket_free_.back();
            static_bucket_free_.pop_back();
        } else {
            bit->second = static_cast<std::uint32_t>(static_buckets_.size());
            static_buckets_.emplace_back();
        }
        static_buckets_[bit->second] = StaticBucket{};
        static_buckets_[bit->second].key = bucket_key;
        static_buckets_[bit->second].mesh = &mesh;
    }
    StaticBucket& b = static_buckets_[bit->second];
    if (!b.members.empty()) {
        const StaticRecord& first = static_records_[b.members.front()];
        if (b.mesh != &mesh || first.material != r.material) { // bucket key collision: stay individual
            submit_packed(mesh, material, sig, sm.mkey, model, key, lightmap_uv_offset);
            return;
        }
    }
    b.members.push_back(index);
    b.dirty = true;
    ++b.seen;
    r.bucket = bit->second;
    ++stats_.submitted;
}

// Rebuilds the retained groups whose membership changed and submits every retained group; once
// per frame, at the start of render().
std::uint32_t SceneRenderer::acquire_static_material(const Material& m) {
    MaterialSignature sig;
    pack_material(m, sig);
    const std::uint64_t mkey = signature_hash(sig);
    auto [it, fresh] = static_material_index_.try_emplace(mkey, 0u);
    if (!fresh && static_materials_[it->second].sig == sig) {
        ++static_materials_[it->second].refs;
        return it->second;
    }
    std::uint32_t slot;
    if (!static_material_free_.empty()) {
        slot = static_material_free_.back();
        static_material_free_.pop_back();
    } else {
        slot = static_cast<std::uint32_t>(static_materials_.size());
        static_materials_.emplace_back();
    }
    StaticMaterial& e = static_materials_[slot];
    e.material = m;
    e.sig = sig;
    e.mkey = mkey;
    e.refs = 1;
    if (fresh) it->second = slot; // a hash collision leaves the entry unindexed (still valid)
    return slot;
}

void SceneRenderer::release_static_material(std::uint32_t slot) {
    if (slot >= static_materials_.size() || static_materials_[slot].refs == 0) return;
    StaticMaterial& e = static_materials_[slot];
    if (--e.refs != 0) return;
    if (auto it = static_material_index_.find(e.mkey); it != static_material_index_.end() && it->second == slot)
        static_material_index_.erase(it);
    static_material_free_.push_back(slot);
}

void SceneRenderer::flush_static_groups() {
    if (static_flushed_frame_ == group_frame_) return;
    static_flushed_frame_ = group_frame_;
    for (std::uint32_t bi = 0; bi < static_buckets_.size(); ++bi) {
        StaticBucket& b = static_buckets_[bi];
        if (b.members.empty() && b.group == 0) continue;
        const auto live = [&](std::uint32_t m) {
            const StaticRecord& r = static_records_[m];
            return r.bucket == bi && r.seen_frame == group_frame_;
        };
        if (b.dirty || b.seen != b.members.size()) {
            std::size_t n = 0;
            for (const std::uint32_t m : b.members) {
                if (live(m)) b.members[n++] = m;
                else if (static_records_[m].bucket == bi) static_records_[m].bucket = ~0u; // not submitted: leaves
            }
            b.members.resize(n);
            if (b.group != 0) destroy_instance_group(b.group);
            b.group = 0;
            if (!b.members.empty()) {
                static_models_.clear();
                static_offsets_.clear();
                bool offsets = false;
                for (const std::uint32_t m : b.members) {
                    static_models_.push_back(static_records_[m].model);
                    static_offsets_.push_back(static_records_[m].lightmap_offset);
                    offsets = offsets || static_offsets_.back().x != 0.0f || static_offsets_.back().y != 0.0f;
                }
                InstanceGroupDesc desc;
                desc.mesh = b.mesh;
                desc.material = static_materials_[static_records_[b.members.front()].material].material;
                desc.models = static_models_;
                if (offsets) desc.lightmap_offsets = static_offsets_;
                if (auto id = create_instance_group(desc)) {
                    b.group = id.value();
                } else {
                    // Could not build (e.g. a non-finite transform): its members draw individually.
                    for (const std::uint32_t m : b.members) {
                        StaticRecord& r = static_records_[m];
                        r.bucket = ~0u;
                        r.stable = 0;
                        const StaticMaterial& sm = static_materials_[r.material];
                        submit_packed(*r.mesh, sm.material, sm.sig, sm.mkey, r.model, r.key, r.lightmap_offset);
                        --stats_.submitted; // counted when submitted to the bucket
                    }
                    b.members.clear();
                }
            }
            ++stats_.static_rebuilds;
            b.dirty = false;
            if (b.members.empty()) {
                static_bucket_index_.erase(b.key);
                static_bucket_free_.push_back(bi);
                b = StaticBucket{};
                continue;
            }
        }
        b.seen = 0;
        stats_.static_retained += static_cast<std::uint32_t>(b.members.size());
        ++stats_.static_groups;
        // Members were counted as submitted when they reached the bucket, not again here.
        stats_.submitted -= static_cast<std::uint32_t>(submit_instance_group(b.group));
    }
}

void SceneRenderer::submit_instances(const GpuMesh& mesh, const Material& material, std::span<const Mat4> models) {
    if (!mesh.valid() || models.empty()) return;
    stats_.submitted += static_cast<std::uint32_t>(models.size());
    const std::uint64_t mkey = material_key(material);
    const std::uint64_t key = mix(mkey, reinterpret_cast<std::uintptr_t>(&mesh));
    const Material* shared = intern_material(material, mkey);
    draws_.reserve(draws_.size() + models.size());
    for (const Mat4& model : models) draws_.push_back(Draw{&mesh, shared, model, 0.0f, key});
}

namespace {
// 10 bits per axis interleaved (z y x), for spatially coherent clusters.
std::uint32_t morton3(std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept {
    const auto spread = [](std::uint32_t v) {
        v &= 0x3FFu;
        v = (v | (v << 16)) & 0x030000FFu;
        v = (v | (v << 8)) & 0x0300F00Fu;
        v = (v | (v << 4)) & 0x030C30C3u;
        v = (v | (v << 2)) & 0x09249249u;
        return v;
    };
    return spread(x) | (spread(y) << 1) | (spread(z) << 2);
}
float max_axis_scale(const Mat4& m) noexcept {
    return std::max({length(m.c[0].xyz()), length(m.c[1].xyz()), length(m.c[2].xyz())});
}
} // namespace

Aabb SceneRenderer::Draw::culling_bounds() const noexcept {
    if (group >= 0) return world_bounds;
    return vertex_offset_bounds(skinned ? world_bounds : mesh->bounds.transformed(model), *material);
}

Result<std::uint32_t> SceneRenderer::create_instance_group(const InstanceGroupDesc& desc) {
    if (!desc.mesh || !desc.mesh->valid()) return Error{ErrorCode::InvalidArgument, "instance group: invalid mesh"};
    if (desc.models.empty()) return Error{ErrorCode::InvalidArgument, "instance group: no instances"};
    if (!desc.lightmap_offsets.empty() && desc.lightmap_offsets.size() != desc.models.size())
        return Error{ErrorCode::InvalidArgument, "instance group: lightmap_offsets must be empty or one per model"};
    if (desc.models.size() > (1u << 24)) return Error{ErrorCode::InvalidArgument, "instance group: more than 2^24 instances"};
    for (const Mat4& m : desc.models)
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                if (!std::isfinite(m.c[c][r])) return Error{ErrorCode::InvalidArgument, "instance group: non-finite transform"};
    const auto n = static_cast<std::uint32_t>(desc.models.size());
    const std::uint32_t cluster_size = std::clamp(desc.cluster_size, 1u, 4096u);
    std::vector<Aabb> boxes(n);
    Aabb all = vertex_offset_bounds(desc.mesh->bounds.transformed(desc.models[0]), desc.material);
    for (std::uint32_t i = 0; i < n; ++i) {
        boxes[i] = vertex_offset_bounds(desc.mesh->bounds.transformed(desc.models[i]), desc.material);
        all.min = min(all.min, boxes[i].min);
        all.max = max(all.max, boxes[i].max);
    }
    Vec3 olo = desc.models[0].transform_point({}), ohi = olo;
    for (const Mat4& m : desc.models) {
        olo = min(olo, m.transform_point({}));
        ohi = max(ohi, m.transform_point({}));
    }
    const Vec3 oext = ohi - olo;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> order(n); // (morton code, index)
    for (std::uint32_t i = 0; i < n; ++i) {
        // Ordered by instance origin, not drawn bounds: groups over the same copies with
        // different meshes (a mesh and its impostor) split into the same clusters.
        const Vec3 c = desc.models[i].transform_point({});
        const auto q = [](float v, float lo, float e) {
            return e > 0.0f ? static_cast<std::uint32_t>(std::clamp((v - lo) / e, 0.0f, 1.0f) * 1023.0f) : 0u;
        };
        order[i] = {morton3(q(c.x, olo.x, oext.x), q(c.y, olo.y, oext.y), q(c.z, olo.z, oext.z)), i};
    }
    std::sort(order.begin(), order.end()); // ties broken by index: deterministic
    InstanceGroup g;
    g.mesh = desc.mesh;
    g.material = desc.material;
    g.key = mix(material_key(desc.material), reinterpret_cast<std::uintptr_t>(desc.mesh));
    g.cluster_size = cluster_size;
    g.pending.resize(std::size_t{n} * sizeof(InstanceData));
    auto* data = reinterpret_cast<InstanceData*>(g.pending.data());
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t i = order[k].second;
        data[k] = make_instance(desc.models[i], 0, desc.lightmap_offsets.empty() ? Vec2{} : desc.lightmap_offsets[i]);
        const Vec3 origin = desc.models[i].transform_point({});
        if (k % cluster_size == 0) g.clusters.push_back({boxes[i], {origin, origin}, desc.models[i], k, 0});
        InstanceCluster& cl = g.clusters.back();
        cl.origins.min = min(cl.origins.min, origin);
        cl.origins.max = max(cl.origins.max, origin);
        cl.bounds.min = min(cl.bounds.min, boxes[i].min);
        cl.bounds.max = max(cl.bounds.max, boxes[i].max);
        if (max_axis_scale(desc.models[i]) > max_axis_scale(cl.representative)) cl.representative = desc.models[i];
        ++cl.count;
    }
    auto buffer = ctx_.device().create_buffer(
        {"instance_group", static_cast<std::uint32_t>(g.pending.size()), rhi::BufferUsageVertex});
    if (!buffer) return std::move(buffer).error();
    g.buffer = buffer.value();
    g.live = true;
    std::size_t slot = 0;
    while (slot < groups_.size() && groups_[slot].live) ++slot;
    if (slot >= 0xFFFFu) {
        ctx_.device().destroy(g.buffer);
        return Error{ErrorCode::LimitExceeded, "instance group: too many groups"};
    }
    if (slot == groups_.size()) groups_.emplace_back();
    g.generation = (groups_[slot].generation + 1u) & 0xFFFFu;
    if (g.generation == 0) g.generation = 1;
    groups_[slot] = std::move(g);
    return (groups_[slot].generation << 16) | static_cast<std::uint32_t>(slot + 1);
}

void SceneRenderer::destroy_instance_group(std::uint32_t id) {
    InstanceGroup* g = find_group(groups_, id);
    if (!g) return;
    if (g->buffer) ctx_.device().destroy(g->buffer);
    const std::uint32_t generation = g->generation;
    *g = InstanceGroup{};
    g->generation = generation; // the next group in this slot gets a new id
}

std::uint32_t SceneRenderer::instance_group_clusters(std::uint32_t id) const noexcept {
    const InstanceGroup* g = find_group(groups_, id);
    return g ? static_cast<std::uint32_t>(g->clusters.size()) : 0u;
}

std::uint32_t SceneRenderer::submit_instance_group(std::uint32_t id, const InstanceGroupDraw& opts) {
    InstanceGroup* g = find_group(groups_, id);
    if (!g) return 0;
    if (g->cached) g->last_used = group_frame_;
    const auto slot = static_cast<std::int32_t>((id & 0xFFFFu) - 1u);
    const float max_d = std::isnan(opts.max_distance) ? 0.0f : opts.max_distance;
    const float shadow_d = std::isnan(opts.shadow_distance) ? 0.0f : opts.shadow_distance;
    const bool limited = max_d < std::numeric_limits<float>::infinity() || shadow_d < std::numeric_limits<float>::infinity();
    const float max2 = max_d * max_d, shadow2 = shadow_d * shadow_d;
    // Distance fade band (ADR-0407): [fade_start, max_d] dissolves linearly.
    const float band = std::isfinite(opts.fade_distance) && max_d < std::numeric_limits<float>::infinity()
                           ? std::clamp(opts.fade_distance, 0.0f, std::max(max_d, 0.0f))
                           : 0.0f;
    const float fade_start = max_d - band, fade_start2 = fade_start * fade_start;
    // Near limit (ADR-0956): skipped inside min_d, the complement of a far fade over [min_d, min_end].
    const float min_d = std::isfinite(opts.min_distance) ? std::max(opts.min_distance, 0.0f) : 0.0f;
    const float min_band = std::isfinite(opts.min_fade_distance) ? std::max(opts.min_fade_distance, 0.0f) : 0.0f;
    const float min_end = min_d + min_band, min2 = min_d * min_d, min_end2 = min_end * min_end;
    const bool near_limited = min_end > 0.0f;
    const Vec3 eye = camera_.position;
    std::uint32_t submitted = 0;
    draws_.reserve(draws_.size() + g->clusters.size());
    const Material* casting = intern_material(g->material, material_key(g->material));
    const Material* non_casting = nullptr; // clusters beyond the shadow distance, interned on demand
    for (const InstanceCluster& cl : g->clusters) {
        bool shadows = g->material.cast_shadows;
        float keep = 1.0f;
        float complement = 0.0f; // > 0: keep the pixels a far fade keeping this share drops
        const Aabb& dist_box = opts.distance_from_origins ? cl.origins : cl.bounds;
        if (near_limited) {
            const Vec3 nearest{std::clamp(eye.x, dist_box.min.x, dist_box.max.x),
                               std::clamp(eye.y, dist_box.min.y, dist_box.max.y),
                               std::clamp(eye.z, dist_box.min.z, dist_box.max.z)};
            const Vec3 v = nearest - eye;
            const float d2 = dot(v, v);
            if (d2 < min2) continue;
            // The same 16 steps as the far fade it complements.
            if (min_band > 0.0f && d2 < min_end2)
                complement = std::ceil(std::clamp((min_end - std::sqrt(d2)) / min_band, 0.0f, 1.0f) * 16.0f) / 16.0f;
            if (complement >= 1.0f) continue;
        }
        if (limited) {
            const Vec3 nearest{std::clamp(eye.x, dist_box.min.x, dist_box.max.x),
                               std::clamp(eye.y, dist_box.min.y, dist_box.max.y),
                               std::clamp(eye.z, dist_box.min.z, dist_box.max.z)};
            const Vec3 v = nearest - eye;
            const float d2 = dot(v, v);
            if (!(max_d >= 0.0f) || d2 > max2) continue;
            if (!(shadow_d >= 0.0f) || d2 > shadow2) shadows = false;
            // 16 steps, so neighbouring clusters at one step still merge into one draw.
            if (band > 0.0f && d2 > fade_start2)
                keep = std::ceil(std::clamp((max_d - std::sqrt(d2)) / band, 0.0f, 1.0f) * 16.0f) / 16.0f;
        }
        if (!(keep > 0.0f)) continue; // fully dissolved at the far edge
        const Material* mat = casting;
        if (!shadows && casting->cast_shadows) {
            if (!non_casting) {
                Material m = g->material;
                m.cast_shadows = false;
                non_casting = intern_material(m, material_key(m));
            }
            mat = non_casting;
        }
        Draw d{g->mesh, mat, cl.representative, 0.0f, g->key};
        d.group = slot;
        d.cluster_first = cl.first;
        d.cluster_count = cl.count;
        d.world_bounds = cl.bounds;
        d.distance_keep = keep < 1.0f || !(complement > 0.0f) ? keep : -complement;
        draws_.push_back(d);
        submitted += cl.count;
        ++stats_.group_clusters;
    }
    stats_.submitted += submitted;
    return submitted;
}

std::uint32_t SceneRenderer::submit_instance_group(std::uint32_t id) { return submit_instance_group(id, InstanceGroupDraw{}); }

std::uint32_t SceneRenderer::cached_instance_group(std::uint64_t key, std::uint64_t revision, const GpuMesh& mesh,
                                                   const Material& material,
                                                   const std::function<void(std::vector<Mat4>&)>& build,
                                                   std::uint32_t cluster_size) {
    if (!mesh.valid()) return 0;
    const std::uint64_t material_hash = mix(material_key(material), reinterpret_cast<std::uintptr_t>(&mesh));
    if (const auto it = group_cache_.find(key); it != group_cache_.end()) {
        InstanceGroup* g = find_group(groups_, it->second);
        if (g && g->revision == revision && g->key == material_hash && g->cluster_size == std::clamp(cluster_size, 1u, 4096u)) {
            g->last_used = group_frame_;
            return it->second;
        }
        destroy_instance_group(it->second);
        group_cache_.erase(it);
    }
    group_build_.clear();
    if (build) build(group_build_);
    if (group_build_.empty()) return 0;
    InstanceGroupDesc desc;
    desc.mesh = &mesh;
    desc.material = material;
    desc.models = group_build_;
    desc.cluster_size = cluster_size;
    auto id = create_instance_group(desc);
    group_build_.clear();
    if (!id) return 0;
    InstanceGroup* g = find_group(groups_, id.value());
    g->cached = true;
    ++group_builds_;
    g->cache_key = key;
    g->revision = revision;
    g->last_used = group_frame_;
    group_cache_.emplace(key, id.value());
    return id.value();
}

void SceneRenderer::submit_skinned(const GpuMesh& mesh, const Material& material, const Mat4& model,
                                   std::span<const Mat4> joints, const Aabb& world_bounds, std::uint64_t motion_id) {
    if (!mesh.skinned() || joints.empty()) {
        submit(mesh, material, model, motion_id);
        return;
    }
    if (!mesh.valid()) return;
    ++stats_.submitted;
    ++stats_.skinned_draws;
    const std::uint64_t mkey = material_key(material);
    Draw d{&mesh, intern_material(material, mkey), model, 0.0f, mix(mix(mkey, reinterpret_cast<std::uintptr_t>(&mesh)), 0x5c1du)};
    d.palette = static_cast<std::uint32_t>(palette_.size());
    d.skinned = true;
    d.world_bounds = world_bounds;
    d.motion_id = motion_id;
    d.joint_count = static_cast<std::uint32_t>(joints.size());
    palette_.insert(palette_.end(), joints.begin(), joints.end());
    draws_.push_back(d);
}

void SceneRenderer::submit_skinned(const GpuMesh& mesh, const Material& material, const Mat4& model, rhi::BufferHandle palette,
                                   std::uint32_t first_joint, std::uint32_t joint_count, const Aabb& world_bounds,
                                   std::uint64_t motion_id) {
    if (!mesh.skinned() || !palette || joint_count == 0) {
        submit(mesh, material, model, motion_id);
        return;
    }
    if (!mesh.valid()) return;
    ++stats_.submitted;
    ++stats_.skinned_draws;
    const auto src = (std::uint64_t{palette.index} << 32) | palette.generation;
    const std::uint64_t mkey = material_key(material);
    Draw d{&mesh, intern_material(material, mkey), model, 0.0f, mix(mix(mix(mkey, reinterpret_cast<std::uintptr_t>(&mesh)), 0x5c1du), src)};
    d.palette = first_joint;
    d.skinned = true;
    d.palette_src = palette;
    d.world_bounds = world_bounds;
    d.motion_id = motion_id;
    d.joint_count = joint_count;
    draws_.push_back(d);
}

void SceneRenderer::submit_ribbons(std::span<const RibbonPoint> points, std::span<const std::uint32_t> strips,
                                   const ParticleMaterial& material, const math::Aabb& bounds) {
    if (points.empty() || strips.empty() || !bounds.valid()) return;
    const auto first = static_cast<std::uint32_t>(particles_.size());
    // Without a texture the soft disc is sampled along its middle row: a soft edge across the
    // trail and no fade along it (colour and width carry that).
    const bool textured = static_cast<bool>(material.texture);
    std::size_t at = 0;
    for (const std::uint32_t n : strips) {
        if (at + n > points.size()) break;
        const RibbonPoint* s = points.data() + at;
        at += n;
        if (n < 2) continue;
        const auto tangent = [&](std::uint32_t k) {
            const Vec3 d = s[std::min(k + 1, n - 1)].position - s[k > 0 ? k - 1 : 0].position;
            const float len = length(d);
            return len > 1e-8f ? d / len : Vec3{0, 1, 0};
        };
        const auto edge = [&](std::uint32_t k, float sign) {
            const RibbonPoint& p = s[k];
            const float v = textured ? p.v : 0.5f;
            return ParticleInstance{Vec4(p.position, sign * 0.5f * std::max(0.0f, p.width)),
                                    Vec4(p.color.r, p.color.g, p.color.b, p.color.a), Vec4(tangent(k), v)};
        };
        for (std::uint32_t k = 0; k + 1 < n; ++k) {
            const ParticleInstance a0 = edge(k, -1), a1 = edge(k, 1), b0 = edge(k + 1, -1), b1 = edge(k + 1, 1);
            particles_.insert(particles_.end(), {a0, a1, b1, a0, b1, b0});
        }
    }
    const auto count = static_cast<std::uint32_t>(particles_.size()) - first;
    if (count == 0) return;
    ParticleBatch batch{material, first, count, bounds, 0.0f};
    batch.ribbon = true;
    particle_batches_.push_back(batch);
}

void SceneRenderer::submit_particles(std::span<const ParticleInstance> particles, const ParticleMaterial& material,
                                     const Aabb& bounds) {
    if (particles.empty() || !bounds.valid()) return;
    particle_batches_.push_back({material, static_cast<std::uint32_t>(particles_.size()),
                                 static_cast<std::uint32_t>(particles.size()), bounds, 0.0f});
    particles_.insert(particles_.end(), particles.begin(), particles.end());
}

void SceneRenderer::line(Vec3 a, Vec3 b, Color color) {
    const std::uint32_t c = color.rgba8();
    // ADR-0900: long lines are split into pieces of at most kMaxLinePiece metres. A line that
    // crosses the camera plane is clipped by the rasterizer, and some (llvmpipe, observed with the
    // 400 m lava collider of the No-Code 3D template) turn it into a degenerate, screen-filling
    // primitive that costs seconds per frame. Short pieces keep the crossing piece tiny.
    constexpr float kMaxLinePiece = 4.0f;
    constexpr int kMaxPieces = 256;
    const Vec3 d = b - a;
    const float len = std::sqrt(dot(d, d));
    if (!(len > kMaxLinePiece)) {
        lines_.push_back({a, c});
        lines_.push_back({b, c});
        return;
    }
    const int pieces = math::ceil_to_int(len / kMaxLinePiece, 1, kMaxPieces);
    Vec3 prev = a;
    for (int i = 1; i <= pieces; ++i) {
        const Vec3 next = i == pieces ? b : a + d * (static_cast<float>(i) / static_cast<float>(pieces));
        lines_.push_back({prev, c});
        lines_.push_back({next, c});
        prev = next;
    }
}

void SceneRenderer::box(const Aabb& bx, Color color) {
    const Vec3 mn = bx.min, mx = bx.max;
    const Vec3 v[8] = {{mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z}, {mx.x, mx.y, mn.z}, {mn.x, mx.y, mn.z},
                       {mn.x, mn.y, mx.z}, {mx.x, mn.y, mx.z}, {mx.x, mx.y, mx.z}, {mn.x, mx.y, mx.z}};
    const int e[24] = {0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 0, 4, 1, 5, 2, 6, 3, 7};
    for (int i = 0; i < 24; i += 2) line(v[e[i]], v[e[i + 1]], color);
}

Vec3 SceneRenderer::grid_point(GridPlane plane, Vec3 center, const Mat4* frame, float u, float v) noexcept {
    Vec3 p{u, center.y, v};
    switch (plane) {
    case GridPlane::XY: p = Vec3{u, v, center.z}; break;
    case GridPlane::YZ: p = Vec3{center.x, v, u}; break;
    case GridPlane::XZ: break;
    }
    return frame ? frame->transform_point(p) : p;
}

void SceneRenderer::grid(float half, float spacing, Color color, Vec3 center, GridPlane plane, const Mat4* frame) {
    if (!(spacing > 0) || !(half > 0)) return;
    // Lines are emitted as short segments: long lines that cross the camera plane are clipped
    // into degenerate, screen-filling primitives by some rasterizers (observed on llvmpipe).
    // ADR-0900: minor lines are faint, every tenth line is a major line, the lines through the
    // world origin are tinted like the gizmo axes (X red, Y green, Z blue), and every segment
    // fades out over the outer 60 % of the radius so the grid never ends in a hard edge or covers
    // the horizon with a lattice. ADR-1208: the same lattice on the front or side plane, laid out
    // in plane coordinates (u, v) and mapped to world space.
    // ADR-1334: at most 4096 cells a side, so a huge radius or tiny spacing cannot stall a frame.
    const int cells = math::floor_to_int(2.0f * half / spacing + 1e-4f, 0, 4096);
    const Color red{0.85f, 0.25f, 0.25f, 0.9f * color.a}, green{0.35f, 0.75f, 0.3f, 0.9f * color.a},
        blue{0.25f, 0.45f, 0.9f, 0.9f * color.a};
    float cu = center.x, cv = center.z;
    Color u_axis = red, v_axis = blue; // the lines running along u and along v through the origin
    switch (plane) {
    case GridPlane::XZ: break;
    case GridPlane::XY: cv = center.y; v_axis = green; break;
    case GridPlane::YZ: cu = center.z; cv = center.y; u_axis = blue; v_axis = green; break;
    }
    // ADR-1639: the plane sits at the centre's off-plane component (it was always 0), and a frame
    // tilts the whole lattice.
    const auto world = [plane, center, frame](float u, float v) { return grid_point(plane, center, frame, u, v); };
    const float fade_start = 0.4f * half;
    const float fade_len = std::max(half - fade_start, 1e-4f);
    const auto faded = [&](Color c, float pu, float pv) {
        const float d = std::sqrt((pu - cu) * (pu - cu) + (pv - cv) * (pv - cv));
        float t = std::clamp((d - fade_start) / fade_len, 0.0f, 1.0f);
        t = t * t * (3.0f - 2.0f * t);
        c.a *= 1.0f - t;
        return c;
    };
    const auto line_color = [&](float w) {
        const long long idx = std::llround(w / spacing);
        if (std::fabs(w) < 0.5f * spacing) return Color{-1, 0, 0, 0}; // axis: caller picks
        Color c = color;
        c.a *= (idx % 10 == 0) ? 0.9f : 0.4f;
        return c;
    };
    for (int i = 0; i <= cells; ++i) {
        const float o = -half + static_cast<float>(i) * spacing;
        Color c_u = line_color(cu + o); // line of constant u, running along v
        if (c_u.r < 0) c_u = v_axis;
        Color c_v = line_color(cv + o); // line of constant v, running along u
        if (c_v.r < 0) c_v = u_axis;
        for (int j = 0; j < cells; ++j) {
            const float a0 = -half + static_cast<float>(j) * spacing, a1 = a0 + spacing, am = 0.5f * (a0 + a1);
            const Color p = faded(c_u, cu + o, cv + am);
            if (p.a > 0.004f) line(world(cu + o, cv + a0), world(cu + o, cv + a1), p);
            const Color q = faded(c_v, cu + am, cv + o);
            if (q.a > 0.004f) line(world(cu + a0, cv + o), world(cu + a1, cv + o), q);
        }
    }
}

void SceneRenderer::compute_cascades(float aspect, std::uint32_t resolution) {
    const Vec3 d = normalize(sun_.direction);
    const Vec3 up = std::fabs(d.y) > 0.99f ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
    const Mat4 light_view = Mat4::look_at({0, 0, 0}, d, up);
    const Mat4 inv_view = inverse(camera_.view);
    const float n = std::max(camera_.z_near, 0.01f);
    const float f = std::max(n + 0.1f, std::min(sun_.shadow_distance, camera_.z_far));
    const std::uint32_t count = settings_.shadow_cascades;
    const float lambda = settings_.cascade_split_lambda;
    // Frustum corner at view depth z (orthographic cameras have a constant cross-section).
    const auto corner_at = [&](float sx, float sy, float z) {
        const math::Vec2 e = camera_.half_extent(z, aspect);
        return inv_view.transform_point({sx * e.x, sy * e.y, -z});
    };
    cascade_count_ = count;
    cascade_splits_ = {};
    cascade_texel_ = {};
    float prev = n;
    float prev_near = n; // near depth of the previous cascade (its transition band feeds this one)
    cascade_light_view_ = light_view;
    cascade_sun_dir_ = d;
    for (std::uint32_t i = 0; i < 4; ++i) {
        cascade_vp_[i] = Mat4::identity();
        cascade_receivers_[i] = {};
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(count);
        const float split = lambda * n * std::pow(f / n, t) + (1.0f - lambda) * (n + (f - n) * t);
        cascade_splits_[i] = split;
        // Bounding sphere of the frustum slice: rotation invariant, so the projection only
        // changes when the camera moves (then snapped to whole texels).
        Vec3 center{};
        Vec3 corners[8];
        int k = 0;
        for (float z : {prev, split})
            for (float sy : {-1.0f, 1.0f})
                for (float sx : {-1.0f, 1.0f}) {
                    corners[k] = corner_at(sx, sy, z);
                    center = center + corners[k];
                    ++k;
                }
        center = center * (1.0f / 8.0f);
        float r = 0.0f;
        for (const Vec3& c : corners) r = std::max(r, length(c - center));
        r = std::ceil(std::max(r, 0.5f) * 16.0f) / 16.0f;
        Vec3 c = light_view.transform_point(center);
        const float texel = (2.0f * r) / static_cast<float>(resolution);
        c.x = std::floor(c.x / texel) * texel;
        c.y = std::floor(c.y / texel) * texel;
        // Depth range extends towards the light so off-screen casters still cast.
        const float back = std::max(r * 4.0f, 30.0f);
        const Mat4 proj = Mat4::orthographic(c.x - r, c.x + r, c.y - r, c.y + r, -c.z - back, -c.z + r);
        cascade_vp_[i] = proj * light_view;
        cascade_texel_[i] = texel;
        // Receivers: view depths [prev - band * (prev - prev_near), split] (pbr.frag's dithered
        // transition samples this cascade from the last `band` of the previous slice), in light
        // space, widened by the 3x3 PCF footprint, the normal offset and a texel of snapping.
        {
            const float from = i == 0 ? n : std::max(n, prev - kCascadeTransition * (prev - prev_near));
            math::Aabb rec;
            for (float z : {from, split})
                for (float sy : {-1.0f, 1.0f})
                    for (float sx : {-1.0f, 1.0f}) {
                        const Vec3 corner = corner_at(sx, sy, z);
                        rec.expand(light_view.transform_point(corner));
                    }
            const float margin = texel * (kShadowNormalBiasTexels + 3.0f);
            rec.min = rec.min - Vec3{margin, margin, margin};
            rec.max = rec.max + Vec3{margin, margin, margin};
            cascade_receivers_[i] = rec;
            Camera3D slice_cam = camera_;
            slice_cam.z_near = from;
            slice_cam.z_far = split;
            const Mat4 slice_proj = slice_cam.projection(aspect);
            math::Frustum slice = math::Frustum::from_matrix(slice_proj * camera_.view);
            for (auto& p : slice.planes) p.w += margin;
            cascade_slices_[i] = slice;
        }
        prev_near = prev;
        prev = split;
    }
}

Status SceneRenderer::render(rhi::CommandBuffer& cmd, rhi::TextureHandle target, std::uint32_t width, std::uint32_t height,
                             rhi::Format target_format) {
    GAMUT_PROFILE_SCOPE("SceneRenderer::render");
    std::optional<profiler::ScopedZone> stage; // sequential CPU stages, each closes the previous
    stage.emplace("render.cpu.setup");
    if (width == 0 || height == 0) return {};
    flush_static_groups();
    auto& dev = ctx_.device();
    // Orthographic views (ADR-0954) skip the effects that reconstruct positions with a
    // perspective divide or march rays from a camera eye: SSAO, contact shadows, screen-space
    // reflections and GI, volumetric fog and clouds. Everything else renders unchanged.
    RenderSettings ortho_settings;
    if (camera_.orthographic()) {
        ortho_settings = settings_;
        ortho_settings.ssao = false;
        ortho_settings.contact_shadows = false;
        ortho_settings.screen_space_reflections = false;
        ortho_settings.ssr_max_roughness = 0.0f;
        ortho_settings.screen_space_gi = false;
        ortho_settings.volumetric_fog = false;
        ortho_settings.volumetric_clouds = false;
        ortho_settings.precipitation = false;
    }
    const RenderSettings& S = camera_.orthographic() ? ortho_settings : settings_;
    auto material_linear = ctx_.material_sampler(S.max_anisotropy);
    if (!material_linear) return std::move(material_linear).error();
    stats_.anisotropy = ctx_.effective_anisotropy(S.max_anisotropy);

    // Internal 3D resolution (dynamic resolution / render scale).
    const auto scaled = [&](std::uint32_t v) {
        return std::max(1u, static_cast<std::uint32_t>(std::lround(static_cast<float>(v) * S.render_scale)));
    };
    const std::uint32_t rw = scaled(width), rh = scaled(height);
    stats_.render_width = rw;
    stats_.render_height = rh;

    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    const Mat4 proj_unjittered = camera_.projection(aspect);
    const Mat4 view_proj_unjittered = proj_unjittered * camera_.view;
    const Frustum frustum = Frustum::from_matrix(view_proj_unjittered);
    // Planar reflection (ADR-0260): the nearest water surface in view that allows one and that the
    // camera is above. Chosen before visibility, which also culls draws against the mirrored view.
    std::optional<PlanarReflectionView> planar;
    Frustum planar_frustum{};
    // Mirrors (ADR-0282): those in view whose reflecting side faces the camera, nearest first.
    std::vector<const MirrorSurface*> mirror_draws;
    for (const MirrorSurface& m : mirrors_)
        if (dot(m.normal, camera_.position - m.center) > 0.01f && frustum.intersects(mirror_bounds(m))) mirror_draws.push_back(&m);
    std::sort(mirror_draws.begin(), mirror_draws.end(), [&](const MirrorSurface* a, const MirrorSurface* b) {
        return distance_to(mirror_bounds(*a), camera_.position) < distance_to(mirror_bounds(*b), camera_.position);
    });
    if (mirror_draws.size() > kMaxDrawnMirrors) mirror_draws.resize(kMaxDrawnMirrors);
    const MirrorSurface* planar_mirror = nullptr;
    if (S.planar_reflections && !capture_mode_ && S.debug_view == DebugView::None && (!waters_.empty() || !mirror_draws.empty())) {
        float best = std::numeric_limits<float>::max();
        const WaterSurface* pick = nullptr;
        for (const MirrorSurface* m : mirror_draws) {
            if (!m->planar_reflection) continue;
            best = distance_to(mirror_bounds(*m), camera_.position);
            planar_mirror = m;
            break;
        }
        for (const WaterSurface& w : waters_) {
            if (!w.planar_reflection || camera_.position.y <= w.center.y + 0.01f) continue;
            const Aabb box = water_bounds(w);
            if (!frustum.intersects(box)) continue;
            const float dist = distance_to(box, camera_.position);
            if (dist < best) {
                best = dist;
                pick = &w;
            }
        }
        if (pick) {
            planar_mirror = nullptr;
            planar = planar_reflection_view(camera_, aspect, pick->center.y);
            planar_frustum = Frustum::from_matrix(planar->view_proj);
        } else if (planar_mirror) {
            planar = planar_reflection_view(camera_, aspect, planar_mirror->normal, dot(planar_mirror->normal, planar_mirror->center));
            planar_frustum = Frustum::from_matrix(planar->view_proj);
        }
    }
    // TAA: every 3D pass renders with a sub-pixel jittered projection.
    // ADR-0188: tiers without TAA switch to temporal upscaling at low render scales, where it
    // beats MSAA + FXAA; the 0.05 hysteresis keeps dynamic resolution from toggling it each frame.
    if (S.taa || S.taa_below_scale <= 0.0f || !S.temporal_upscale) scale_taa_ = false;
    else if (S.render_scale < S.taa_below_scale) scale_taa_ = true;
    else if (S.render_scale >= S.taa_below_scale + 0.05f) scale_taa_ = false;
    const bool taa = (S.taa || scale_taa_) && !capture_mode_;
    // ADR-0250: without TAA, screen-space reflections still get last frame's colour and linear
    // depth from a capture pass that writes the same history textures TAA would.
    const bool ssr_capture = !taa && !capture_mode_ && S.screen_space_reflections && S.ssr_max_roughness > 0.0f &&
                             dev.capabilities().backend != rhi::Backend::GLES && proj_unjittered[2].w < 0.0f &&
                             depth_history_format_ != rhi::Format::RGBA8_UNORM && S.debug_view == DebugView::None;
    // Camera cuts (docs/RENDERING_ARTIFACTS.md D1): a shot change, teleport or projection switch
    // has no usable history; blending into it ghosts the previous shot for the first frames and,
    // through the depth history, misreads the new shot's depth as disocclusion.
    stats_.camera_cut = source_cut_;
    if (source_cut_) reactive_valid_[0] = reactive_valid_[1] = false;
    source_cut_ = false;
    if (!capture_mode_) {
        if (cut_prev_valid_ && S.taa_cut_detection) {
            const Camera3D& p = cut_prev_camera_;
            bool cut = p.orthographic() != camera_.orthographic();
            if (S.taa_cut_distance > 0.0f && length(camera_.position - p.position) > S.taa_cut_distance) cut = true;
            if (S.taa_cut_angle > 0.0f &&
                dot(normalize(camera_.forward()), normalize(p.forward())) < std::cos(std::min(S.taa_cut_angle, 3.14159f)))
                cut = true;
            const float a = camera_.orthographic() ? camera_.ortho_height : camera_.fov_y;
            const float b = p.orthographic() ? p.ortho_height : p.fov_y;
            if (a > 0.0f && b > 0.0f && std::max(a, b) > 1.5f * std::min(a, b)) {
                // ADR-1654: a zoom snap in place (a scope) keeps the history with the weight ramp;
                // with a move or a turn as well it is a cut. 2 cm and 2 degrees allow for sway.
                const bool in_place = !cut && length(camera_.position - p.position) < 0.02f &&
                                      dot(normalize(camera_.forward()), normalize(p.forward())) > 0.99939f;
                if (S.taa_zoom_history && in_place) {
                    taa_zoom_recover_ = true;
                    stats_.taa_zoom_kept = true;
                } else {
                    cut = true;
                }
            }
            if (cut) {
                reset_history();
                reactive_valid_[0] = reactive_valid_[1] = false;
                stats_.camera_cut = true;
            }
        }
        cut_prev_camera_ = camera_;
        cut_prev_valid_ = true;
    }
    if (!taa) {
        if (!ssr_capture) history_valid_ = false;
        reactive_valid_[0] = reactive_valid_[1] = false;
    } else if (history_is_capture_) {
        history_valid_ = false; // a half-size reflection capture is no TAA history
    }
    // Temporal upscaling (ADR-0055): below output resolution the TAA resolve reconstructs and
    // accumulates at the output size, with a longer jitter cycle so every output pixel is visited.
    const bool upscale = taa && S.temporal_upscale && (rw < width || rh < height);
    // MSAA (ADR-0152) replaces TAA's anti-aliasing; never both.
    const std::uint32_t msaa = !taa && S.msaa_samples > 1 && S.debug_view == DebugView::None ? supported_msaa(S.msaa_samples) : 1u;
    stats_.msaa_samples = msaa;
    // ADR-1653: captures and offline frames draw every material for real, so they wait for builds.
    async_pipelines_ = S.async_pipelines && !capture_mode_;
    stats_.pipelines_async_ready = install_surface_builds(!async_pipelines_);
    stats_.pipelines_prewarmed = S.prewarm_pipelines && S.debug_view == DebugView::None ? warm_pipelines(msaa, S.alpha_to_coverage) : 0;
    stats_.pipelines_pending = static_cast<std::uint32_t>(surface_builds_.size());
    facts_.msaa_samples = msaa;
    facts_.alpha_to_coverage = msaa > 1 && S.alpha_to_coverage;
    const float upscale_ratio = std::max(static_cast<float>(width) / static_cast<float>(rw),
                                         static_cast<float>(height) / static_cast<float>(rh));
    // Compact HDR (ADR-0129): shaders writing the R11G11B10 scene colour round stochastically to
    // representable values; the frame number (+1, 0 = off) decorrelates the noise between frames.
    const float hdr_quant =
        hdr_format_ == rhi::Format::R11G11B10_FLOAT ? static_cast<float>(1u + frame_index_ % 64u) : 0.0f;
    const math::Vec2 jitter = taa ? taa_jitter(frame_index_, upscale ? temporal_jitter_period(upscale_ratio) : 8u) : math::Vec2{};
    const Mat4 proj = taa ? jitter_projection(proj_unjittered, jitter, rw, rh) : proj_unjittered;
    const Mat4 view_proj = proj * camera_.view;
    // ADR-1652: draws rasterised against the camera's depth buffer write clip z' = w - z (window depth
    // 1 - d) when it is reversed. Everything that reconstructs or projects positions keeps view_proj and
    // reads depth through the shaders' SCENE_DEPTH, so only these matrices change.
    // The flip is applied to the projection before the view: its z row then holds small coefficients, so
    // vertices far from the origin keep their precision (flipping the product would cancel large terms).
    const auto raster = [this](const Mat4& m) { return reversed_z_ ? reverse_depth(m) : m; };
    const Mat4 raster_vp = reversed_z_ ? reverse_depth(proj) * camera_.view : view_proj;
    // ADR-0141: upscaled frames pick material mips for the output resolution.
    const float texture_mip_bias =
        upscale ? std::clamp(-std::log2(upscale_ratio) + S.upscale_mip_bias, -4.0f, 0.0f) : 0.0f;
    stats_.texture_mip_bias = texture_mip_bias;
    stats_.taa = taa;
    stats_.taa_history = taa && history_valid_;
    stats_.taa_disocclusion = false;
    stats_.taa_thin_features = false;
    stats_.temporal_upscale = upscale;
    stats_.reactive_mask = false;
    stats_.jitter = jitter;
    facts_ = {};
    facts_.render_width = rw;
    facts_.render_height = rh;
    facts_.output_width = width;
    facts_.output_height = height;
    facts_.capture_mode = capture_mode_;
    facts_.compute = dev.capabilities().compute;
    facts_.compact_hdr_requested = compact_hdr_requested_;
    facts_.compact_hdr = hdr_format_ == rhi::Format::R11G11B10_FLOAT;
    facts_.half_precision_requested = half_precision_requested_;
    facts_.half_precision = half_precision_;
    facts_.reversed_z_requested = reversed_z_requested_;
    facts_.reversed_z = reversed_z_;
    facts_.taa = taa;
    facts_.taa_by_scale = taa && !S.taa;
    stats_.taa_by_scale = taa && !S.taa;
    facts_.taa_history = stats_.taa_history;
    facts_.temporal_upscale = upscale;
    const bool shadows = sun_.shadows && sun_.intensity > 0.0f;
    const std::uint32_t shadow_res = std::max(64u, std::min(sun_.shadow_resolution, S.shadow_resolution));
    facts_.sun_shadows_requested = shadows;
    facts_.cascade_resolution = shadows ? shadow_res : 0;
    if (shadows) compute_cascades(aspect, shadow_res);
    else {
        cascade_count_ = 0;
        cascade_splits_ = {};
        for (auto& m : cascade_vp_) m = Mat4::identity();
    }
    stats_.shadow_cascades = cascade_count_;
    std::array<Frustum, 4> cascade_frustum{};
    for (std::uint32_t c = 0; c < cascade_count_; ++c) cascade_frustum[c] = Frustum::from_matrix(cascade_vp_[c]);

    stage.emplace("render.cpu.shadow_setup");
    // Rain occlusion (ADR-0114): a depth map of the opaque scene seen along the fall direction,
    // centred on the camera and snapped to whole texels, so drops and wetness stop under roofs.
    const Precipitation& weather = env_.precipitation;
    const std::uint32_t rain_res = S.precipitation_occlusion;
    const bool rain_occlusion = weather.type != PrecipitationType::None && finite_or(weather.intensity, 0.0f) > 0.0f &&
                                S.precipitation && S.max_precipitation > 0 && rain_res > 0 && !capture_mode_;
    Mat4 rain_vp = Mat4::identity();
    Frustum rain_frustum{};
    float rain_bias = 0.0f;
    if (rain_occlusion) {
        const Vec3 d = normalize(precipitation_velocity(weather));
        const Vec3 up = std::fabs(d.z) < 0.9f ? Vec3{0, 0, 1} : Vec3{1, 0, 0};
        const Mat4 rain_view = Mat4::look_at({0, 0, 0}, d, up);
        const float half = std::ceil(precipitation_radius(weather) * 1.5f);
        const float texel = 2.0f * half / static_cast<float>(rain_res);
        Vec3 c = rain_view.transform_point(camera_.position);
        c.x = std::floor(c.x / texel) * texel;
        c.y = std::floor(c.y / texel) * texel;
        const float above = kRainOcclusionHeight, below = 2.0f * half + 10.0f;
        rain_vp = Mat4::orthographic(c.x - half, c.x + half, c.y - half, c.y + half, -c.z - above, -c.z + below) * rain_view;
        rain_frustum = Frustum::from_matrix(rain_vp);
        rain_bias = 0.1f / (above + below); // 10 cm in depth units
        stats_.precipitation_occlusion = rain_res;
    }

    // Local light shadows: rank shadow-casting lights by how much of the view they can cover and
    // hand out atlas tiles (spot 1, point 6) until the budget runs out.
    struct LocalShadowView {
        Mat4 view_proj; // rendering (tile viewport)
        Mat4 sample;    // world -> atlas uv and depth
        Frustum frustum;
        Vec3 eye;              // ADR-1928: the light's position
        float span{1.0f};      // 2 tan(fov / 2): the tile's width per metre of distance
        float p22{0}, p23{0};  // projection terms: distance = p23 / (depth + p22)
    };
    std::vector<LocalShadowView> local_views;
    std::vector<std::pair<int, float>> point_shadow(points_.size(), {-1, 0.0f}), spot_shadow(spots_.size(), {-1, 0.0f}), area_shadow(areas_.size(), {-1, 0.0f});
    const std::uint32_t local_tiles_per_row = S.local_shadows ? std::min(S.local_shadow_atlas / S.local_shadow_tile, 8u) : 0u;
    {
        const std::uint32_t max_tiles = local_tiles_per_row * local_tiles_per_row;
        enum class Kind : std::uint8_t { Point, Spot, Area };
        struct Candidate {
            float score;
            Kind kind;
            std::uint32_t index;
        };
        std::vector<Candidate> candidates;
        const auto consider = [&](Vec3 pos, float range, float intensity, Kind kind, std::uint32_t index) {
            if (!std::isfinite(range) || range <= 0.01f || !std::isfinite(intensity) || intensity <= 0.0f) return;
            if (!frustum.intersects(Aabb{pos - Vec3{range, range, range}, pos + Vec3{range, range, range}})) return;
            const float gap = std::max(length(pos - camera_.position) - range, 0.1f);
            candidates.push_back({range / gap, kind, index});
        };
        if (max_tiles > 0) {
            for (std::uint32_t i = 0; i < points_.size(); ++i)
                if (points_[i].cast_shadows) consider(points_[i].position, points_[i].range, points_[i].intensity, Kind::Point, i);
            for (std::uint32_t i = 0; i < spots_.size(); ++i)
                if (spots_[i].cast_shadows && std::isfinite(spots_[i].outer_angle) && spots_[i].outer_angle <= 1.4835f)
                    consider(spots_[i].position, spots_[i].range, spots_[i].intensity, Kind::Spot, i);
            for (std::uint32_t i = 0; i < areas_.size(); ++i)
                if (areas_[i].cast_shadows) consider(areas_[i].position, areas_[i].range, areas_[i].intensity, Kind::Area, i);
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
        facts_.local_shadow_candidates = static_cast<std::uint32_t>(candidates.size());
        const float tile_scale = 1.0f / static_cast<float>(std::max(local_tiles_per_row, 1u));
        const auto add_view = [&](Vec3 eye, Vec3 dir, Vec3 up, float fov, float range) {
            const auto tile = static_cast<std::uint32_t>(local_views.size());
            const Mat4 lproj = Mat4::perspective(fov, 1.0f, std::max(0.05f, range * 0.005f), range);
            const Mat4 vp = lproj * Mat4::look_at(eye, eye + dir, up);
            // NDC -> atlas uv of this tile (y down), depth unchanged.
            const float ox = static_cast<float>(tile % local_tiles_per_row) * tile_scale;
            const float oy = static_cast<float>(tile / local_tiles_per_row) * tile_scale;
            Mat4 bias = Mat4::identity();
            bias.c[0].x = 0.5f * tile_scale;
            bias.c[1].y = -0.5f * tile_scale;
            bias.c[3] = {ox + 0.5f * tile_scale, oy + 0.5f * tile_scale, 0.0f, 1.0f};
            local_views.push_back({vp, bias * vp, Frustum::from_matrix(vp), eye, 2.0f * std::tan(0.5f * fov), lproj.c[2].z, lproj.c[3].z});
        };
        for (const Candidate& c : candidates) {
            const std::uint32_t need = c.kind == Kind::Spot ? 1u : 6u;
            if (local_views.size() + need > max_tiles) continue;
            const auto first = static_cast<int>(local_views.size());
            const float px = static_cast<float>(S.local_shadow_tile);
            if (c.kind == Kind::Spot) {
                const SpotLight& l = spots_[c.index];
                const Vec3 dir = length(l.direction) > 1e-6f ? normalize(l.direction) : Vec3{0, -1, 0};
                const Vec3 up = std::abs(dir.y) > 0.99f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
                const float outer = std::clamp(l.outer_angle, 0.01f, 1.4835f);
                add_view(l.position, dir, up, 2.0f * outer, l.range);
                spot_shadow[c.index] = {first, 2.0f * std::tan(outer) / px};
            } else if (c.kind == Kind::Point) {
                const PointLight& l = points_[c.index];
                const Vec3 dirs[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                for (int f = 0; f < 6; ++f) add_view(l.position, dirs[f], f == 2 || f == 3 ? Vec3{0, 0, 1} : Vec3{0, 1, 0}, kPi * 0.5f, l.range);
                point_shadow[c.index] = {first, 2.0f / px};
            } else if (c.kind == Kind::Area) {
                // A cube at the rectangle's centre (ADR-1367), nudged a centimetre along the light
                // so a panel mesh at the light does not shadow its own emission.
                const AreaLight& l = areas_[c.index];
                const Vec3 dir = length(l.direction) > 1e-6f ? normalize(l.direction) : Vec3{0, -1, 0};
                const Vec3 eye = l.position + dir * 0.01f;
                const Vec3 dirs[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                for (int f = 0; f < 6; ++f) add_view(eye, dirs[f], f == 2 || f == 3 ? Vec3{0, 0, 1} : Vec3{0, 1, 0}, kPi * 0.5f, l.range);
                area_shadow[c.index] = {first, 2.0f / px};
            }
            ++stats_.local_shadow_lights;
        }
        stats_.local_shadow_tiles = static_cast<std::uint32_t>(local_views.size());
    }

    stage.emplace("render.cpu.visibility");
    // Visibility + sorting (front-to-back within pipeline and base texture runs).
    if (!scratch_) scratch_ = std::make_unique<FrameScratch>();
    FrameScratch& F = *scratch_;
    F.begin(local_views.size());
    auto& visible = F.visible;
    auto& transparent = F.transparent;
    auto& casters = F.casters;
    visible.reserve(draws_.size());
    // Pixels per unit of geometric error at distance 1 (perspective, render resolution).
    // Pixels per world unit at view depth 1 (perspective) or at any depth (orthographic).
    const float lod_pixels_per_unit = camera_.orthographic() ? static_cast<float>(rh) / camera_.ortho_height
                                                             : static_cast<float>(rh) / (2.0f * std::tan(std::max(camera_.fov_y, 1e-3f) * 0.5f));
    // LOD hysteresis history only carries over between consecutive frames of the same output size.
    // Frames with LODs off or forced record nothing, so they do not pin the next frame's levels.
    const bool lod_record = (S.lod_hysteresis > 0.0f || S.lod_fade_frames > 0) && S.lods && S.force_lod < 0;
    const bool lod_history = lod_record && lod_history_valid_ && lod_history_w_ == width && lod_history_h_ == height;
    lod_next_.clear(lod_record ? draws_.size() : 0);
    // Tracked draws carry a motion id; retained-group clusters (ADR-0251) are tracked by group id
    // (slot and generation, so a rebuilt group starts fresh) and their first instance.
    const auto lod_tracked = [](const Draw& d) { return d.motion_id != 0 || d.group >= 0; };
    const auto lod_key = [this](const Draw& d) {
        if (d.group >= 0) {
            const std::uint64_t id = (std::uint64_t{groups_[static_cast<std::size_t>(d.group)].generation} << 32) |
                                     static_cast<std::uint32_t>(d.group);
            return mix(mix(0x6a09e667f3bcc909ull ^ id, d.cluster_first), reinterpret_cast<std::uintptr_t>(d.mesh));
        }
        return mix(d.motion_id, reinterpret_cast<std::uintptr_t>(d.mesh));
    };
    // Outgoing-level copies of cross-fading draws (ADR-0184); reserved so pointers stay valid.
    lod_fade_out_.clear();
    lod_fade_out_.reserve(S.lod_fade_frames > 0 ? draws_.size() : 0);
    const auto foliage_biased = [&](const Draw& d, std::uint8_t lod) {
        if (S.foliage_lod_bias > 0 && d.material->alpha_cutoff > 0.0f && S.force_lod < 0 && S.lods && d.mesh->lod_count > 1)
            return static_cast<std::uint8_t>(std::min<std::uint32_t>(lod + S.foliage_lod_bias, d.mesh->lod_count - 1u));
        return lod;
    };
    // Two phases (ADR-0228): per-draw classification touches only its own Draw and result slot, so it
    // runs on the job system for large frames; list building, LOD history and statistics then run
    // serially in submission order, so every list, counter and history entry matches a serial pass.
    auto& vis = F.visibility;
    vis.resize(draws_.size());
    const Vec3 view_forward = camera_.forward();
    // Virtual-geometry draws get their own run slot, assigned serially so classify writes only its own.
    std::size_t vg_slots = 0;
    for (Draw& d : draws_) d.vg = d.mesh->virtual_geometry ? static_cast<std::int32_t>(vg_slots++) : -1;
    if (vg_runs_.size() < vg_slots) vg_runs_.resize(vg_slots);
    if (vg_full_runs_.size() < vg_slots) vg_full_runs_.resize(vg_slots);
    // The error budget of a virtual-geometry cut: LODs off draws the full mesh, a forced LOD > 0
    // the coarsest cut.
    const float vg_error_pixels = (!S.lods || S.force_lod == 0) ? 0.0f
                                  : S.force_lod > 0             ? std::numeric_limits<float>::max()
                                                                : S.lod_error_pixels;
    const auto classify = [&](std::size_t first, std::size_t last) {
        for (std::size_t i = first; i < last; ++i) {
            Draw& d = draws_[i];
            DrawVisibility& r = vis[i];
            r = {};
            const Aabb world = d.culling_bounds();
            const bool blended = d.material->blend != MaterialBlend::Opaque;
            LodHistory::Entry previous;
            if (lod_history && lod_tracked(d)) previous = lod_prev_.entry(lod_key(d));
            std::uint8_t stateless = 0;
            d.lod = select_lod(*d.mesh, d.model, world, camera_.position, lod_pixels_per_unit, S, previous.lod, &stateless,
                               camera_.orthographic());
            if (d.vg >= 0) {
                // Virtual geometry: the unculled cluster cut for this camera's error budget, used
                // by shadows and the planar reflection; the camera passes start from it and get a
                // view-culled cut below once the draw's visibility is known (ADR-0704).
                thread_local std::vector<std::uint32_t> selection;
                selection.clear();
                ClusterView cv;
                cv.model = d.model;
                cv.eye = camera_.position;
                cv.pixels_per_unit = lod_pixels_per_unit;
                cv.orthographic = camera_.orthographic();
                cv.error_pixels = vg_error_pixels;
                const VirtualGeometry& vg = *d.mesh->virtual_geometry;
                select_clusters(vg, cv, selection);
                auto& full = vg_full_runs_[static_cast<std::size_t>(d.vg)];
                full.clear();
                d.vg_full_triangles = static_cast<std::uint32_t>(cluster_runs(vg, selection, d.mesh->cluster_index_base, full));
                vg_runs_[static_cast<std::size_t>(d.vg)] = full;
                d.vg_triangles = d.vg_full_triangles;
            }
            r.held = previous.lod >= 0 && d.lod != stateless;
            // Cross-fade: a level change starts a fade from the previous level; a fade in progress
            // advances one step per frame and ends after lod_fade_frames.
            std::uint8_t fade_from = 0, fade_step = 0;
            d.lod_fade = 0.0f;
            if (S.lod_fade_frames > 0 && previous.lod >= 0 && !blended && !d.material->shadow_only) {
                if (d.lod != previous.lod) {
                    fade_from = static_cast<std::uint8_t>(previous.lod);
                    fade_step = 1;
                } else if (previous.step > 0 && previous.step < S.lod_fade_frames) {
                    fade_from = previous.from;
                    fade_step = static_cast<std::uint8_t>(previous.step + 1);
                }
                if (fade_step > 0 && fade_from == d.lod) fade_step = 0;
            }
            r.history_lod = d.lod;
            r.fade_from = fade_from;
            r.fade_step = fade_step;
            // The history keeps the unbiased pick, so the hysteresis bands stay those of the budget.
            d.lod = foliage_biased(d, d.lod);
            r.fade_lod = d.lod;
            if (fade_step > 0) {
                r.fade_lod = foliage_biased(d, fade_from);
                if (r.fade_lod != d.lod)
                    d.lod_fade = static_cast<float>(fade_step) / static_cast<float>(S.lod_fade_frames + 1u);
            }
            d.shadow_lod = d.lod;
            if (S.force_lod < 0 && S.lods && d.mesh->lod_count > 1)
                d.shadow_lod = static_cast<std::uint8_t>(std::min<std::uint32_t>(d.lod + S.shadow_lod_bias, d.mesh->lod_count - 1u));
            if (d.material->cast_shadows && !blended) {
                bool have_light_box = false;
                math::Aabb light_box;
                for (std::uint32_t c = 0; c < cascade_count_; ++c) {
                    if (!cascade_frustum[c].intersects(world)) continue;
                    if (S.shadow_receiver_culling) {
                        if (!have_light_box) {
                            light_box = world.transformed(cascade_light_view_);
                            have_light_box = true;
                        }
                        // Its shadow falls along -Z in light view space: it can only darken receivers
                        // it overlaps in x/y and that lie no further upstream (+Z) than its top.
                        const math::Aabb& rb = cascade_receivers_[c];
                        bool reaches = !(light_box.max.x < rb.min.x || light_box.min.x > rb.max.x ||
                                         light_box.max.y < rb.min.y || light_box.min.y > rb.max.y ||
                                         light_box.max.z < rb.min.z);
                        if (reaches) {
                            // Shadow volume: the box swept along the sun by its height above the
                            // lowest receiver. Outside a slice plane, and not swept back in, is culled.
                            const float sweep = light_box.max.z - rb.min.z;
                            const Vec3 bc = world.center(), be = world.extents();
                            for (const auto& p : cascade_slices_[c].planes) {
                                const float top = p.x * bc.x + p.y * bc.y + p.z * bc.z + p.w + be.x * std::fabs(p.x) +
                                                  be.y * std::fabs(p.y) + be.z * std::fabs(p.z);
                                const Vec3& sd = cascade_sun_dir_;
                                const float toward = p.x * sd.x + p.y * sd.y + p.z * sd.z;
                                if (std::max(top, top + sweep * toward) < 0.0f) {
                                    reaches = false;
                                    break;
                                }
                            }
                        }
                        if (!reaches) {
                            ++r.receiver_culled;
                            continue;
                        }
                    }
                    d.cascade_lod[c] = d.shadow_lod;
                    if (S.force_lod < 0 && S.lods)
                        d.cascade_lod[c] =
                            cascade_shadow_lod(*d.mesh, d.model, cascade_texel_[c], S.shadow_lod_texels, d.shadow_lod);
                    r.cascades = static_cast<std::uint8_t>(r.cascades | (1u << c));
                }
            }
            r.rain = rain_occlusion && !blended && rain_frustum.intersects(world);
            if (d.material->shadow_only) continue; // casts, never drawn
            r.in_view = !d.material->reflection_only && frustum.intersects(world);
            r.reflected = planar && !blended && !d.material->main_only && in_front_of(world, *planar) && planar_frustum.intersects(world);
            if (d.vg >= 0 && r.in_view && S.virtual_geometry_view_culling) {
                // Camera passes: drop clusters outside the view and, single-sided, facing away.
                thread_local std::vector<std::uint32_t> selection;
                selection.clear();
                ClusterView cv;
                cv.model = d.model;
                cv.eye = camera_.position;
                cv.pixels_per_unit = lod_pixels_per_unit;
                cv.orthographic = camera_.orthographic();
                cv.error_pixels = vg_error_pixels;
                cv.frustum = &frustum;
                cv.backface_culling = !d.material->double_sided;
                const VirtualGeometry& vg = *d.mesh->virtual_geometry;
                select_clusters(vg, cv, selection);
                auto& runs = vg_runs_[static_cast<std::size_t>(d.vg)];
                runs.clear();
                d.vg_triangles = static_cast<std::uint32_t>(cluster_runs(vg, selection, d.mesh->cluster_index_base, runs));
            }
            if (r.in_view || r.reflected) {
                // Peripheral visibility (ADR-0284): the share kept rides on the LOD cross-fade
                // dither, so batching, sorting and the depth pre-pass treat it like a fade.
                const float keep = peripheral_keep(*d.material, camera_.position, view_forward, world.center());
                if (keep <= 0.0f) {
                    if (r.in_view) r.peripheral = 1;
                    r.in_view = r.reflected = false;
                } else if (keep < 1.0f) {
                    d.lod_fade = keep;
                    r.peripheral = 2;
                }
                // Distance fade of instance-group clusters (ADR-0407) rides on the same dither;
                // the smaller share wins, and like the peripheral fade it draws no complement.
                if (r.peripheral != 1 && d.distance_keep < 0.0f) {
                    // Complement of a far fade (ADR-0956): keeps dither >= share. A peripheral
                    // fade on top keeps its own share instead.
                    if (r.peripheral == 0) {
                        d.lod_fade = std::min(d.distance_keep, -1e-3f);
                        r.peripheral = 3;
                    }
                } else if (r.peripheral != 1 && d.distance_keep < 1.0f) {
                    const float kept = r.peripheral == 2 ? std::min(d.lod_fade, d.distance_keep) : d.distance_keep;
                    d.lod_fade = std::max(kept, 1e-3f);
                    if (r.peripheral == 0) r.peripheral = 3;
                }
            }
            if (!r.in_view && !r.reflected) continue;
            const Vec3 c = world.center();
            d.distance = length(c - camera_.position);
            d.probe = -1;
            float best = std::numeric_limits<float>::max();
            for (std::size_t p = 0; p < probes_.size(); ++p) {
                const Aabb& b = probes_[p].box;
                if (c.x < b.min.x || c.y < b.min.y || c.z < b.min.z || c.x > b.max.x || c.y > b.max.y || c.z > b.max.z) continue;
                const Vec3 e = b.max - b.min;
                const float volume = e.x * e.y * e.z;
                if (volume < best) {
                    best = volume;
                    d.probe = static_cast<int>(p);
                }
            }
        }
    };
    constexpr std::size_t kParallelVisibilityGrain = 1024;
    if (jobs_ && jobs_->worker_count() > 0 && draws_.size() >= 2 * kParallelVisibilityGrain)
        jobs_->parallel_for(0, draws_.size(), kParallelVisibilityGrain, classify);
    else
        classify(0, draws_.size());
    for (std::size_t i = 0; i < draws_.size(); ++i) {
        Draw& d = draws_[i];
        const DrawVisibility& r = vis[i];
        if (r.held) ++stats_.lod_held;
        if (lod_record && lod_tracked(d)) lod_next_.insert(lod_key(d), r.history_lod, r.fade_from, r.fade_step);
        stats_.shadow_receiver_culled += r.receiver_culled;
        if (r.cascades != 0) {
            for (std::uint32_t c = 0; c < cascade_count_; ++c)
                if (r.cascades & (1u << c)) casters[c].push_back(&d);
            ++stats_.shadow_casters;
        }
        if (r.rain) F.rain_casters.push_back(&d);
        if (d.material->shadow_only) continue; // casts, never drawn
        if (r.reflected) F.reflected.push_back(&d);
        if (r.peripheral == 1) ++stats_.peripheral_hidden;
        if (!r.in_view) {
            ++stats_.culled;
            continue;
        }
        const bool blended = d.material->blend != MaterialBlend::Opaque;
        if (d.group >= 0) {
            ++stats_.group_clusters_visible;
            stats_.group_instances_drawn += d.cluster_count;
        }
        if (d.probe >= 0) ++stats_.probe_draws;
        if (d.lod > 0) ++stats_.lod_draws;
        const std::uint32_t tris = d.vg >= 0 ? d.vg_triangles : d.mesh->lods[d.lod].index_count / 3;
        if (d.vg >= 0) {
            ++stats_.virtual_geometry_draws;
            stats_.virtual_geometry_runs += static_cast<std::uint32_t>(vg_runs_[static_cast<std::size_t>(d.vg)].size());
        }
        stats_.triangles += tris;
        // Shading-cost counters (H2): kept apart from geometry so a fill/shading bottleneck is
        // visible as such.
        if (blended) stats_.transparent_triangles += tris;
        else if (d.material->alpha_cutoff > 0.0f) ++stats_.alpha_tested_draws;
        if (d.material->surface_shader) ++stats_.surface_shader_draws;
        (blended ? transparent : visible).push_back(&d);
        if (r.peripheral == 2) ++stats_.peripheral_faded;
        if (r.peripheral == 3) ++stats_.distance_faded;
        if (d.lod_fade > 0.0f && r.peripheral == 0) {
            // The outgoing level fills exactly the pixels the incoming one leaves out. It casts no
            // shadow (the shadow passes switch at once) and is not drawn in the depth pre-pass.
            Draw& out = lod_fade_out_.emplace_back(d);
            out.lod = r.fade_lod;
            out.lod_fade = -d.lod_fade;
            ++stats_.lod_fading;
            stats_.triangles += d.mesh->lods[out.lod].index_count / 3;
            visible.push_back(&out);
        }
    }
    std::swap(lod_prev_, lod_next_);
    lod_history_w_ = width;
    lod_history_h_ = height;
    lod_history_valid_ = true;
    std::stable_sort(transparent.begin(), transparent.end(), [](const Draw* a, const Draw* b) { return a->distance > b->distance; });
    auto& local_casters = F.local_casters; // at least local_views.size() lists, all empty
    if (!local_views.empty())
        for (const Draw& d : draws_) {
            if (!d.material->cast_shadows || d.material->blend != MaterialBlend::Opaque) continue;
            const Aabb world = d.culling_bounds();
            for (std::size_t v = 0; v < local_views.size(); ++v)
                if (local_views[v].frustum.intersects(world)) local_casters[v].push_back(&d);
        }
    // Retained-group clusters last: per-frame draws own instances [0, n) of the frame buffer in
    // order, which GPU occlusion culling relies on (ADR-0162). Then pipeline state, texture,
    // batch, LOD, fade, probe; clusters of one group in buffer order so neighbours merge into
    // one draw; front to back.
    const auto opaque_key = [](const Draw& d, SortState& k) {
        k[0] = (std::uint64_t{d.group >= 0} << 32) | d.material->surface_shader.index;
        k[1] = (std::uint64_t{d.material->double_sided} << 32) | d.material->base_color_texture.index;
        k[2] = d.batch_key;
        k[3] = (std::uint64_t{d.lod} << 32) | float_key(d.lod_fade);
        k[4] = (std::uint64_t{int_key(d.probe)} << 32) | int_key(d.group);
        // Group draws never share a state with per-frame ones (k[0]), and one group's clusters
        // are distinct, so the tail is the cluster's buffer position or the distance.
        return d.group >= 0 ? d.cluster_first : float_key(d.distance);
    };
    sort_draws(visible, sort_scratch_, opaque_key);
    if (planar) sort_draws(F.reflected, sort_scratch_, opaque_key);
    stats_.visible = static_cast<std::uint32_t>(visible.size());

    {
        // This frame's shader clock, before the motion stage: vertex-function draws move with it (ADR-0244).
        shader_time_ = shader_clock();
    }
    stage.emplace("render.cpu.motion");
    // Object motion vectors: visible opaque draws whose transform or joints changed since the last
    // frame. Previous joints are appended to this frame's palette so one storage buffer serves both.
    auto& motion_instances = F.motion_instances;
    auto& motion_batches = F.motion_batches;
    auto& vertex_motion_instances = F.vertex_motion_instances;
    auto& vertex_motion_batches = F.vertex_motion_batches;
    const bool track_motion = taa && S.motion_vectors;
    if (track_motion && history_valid_) {
        auto& moving = F.moving;
        auto& vertex_moving = F.vertex_moving;
        // Vertex functions animate with the shader clock (ADR-0244): while it runs, every draw
        // with one may move, tracked or not; a paused clock leaves only transform/pose changes.
        const bool clock_moved = shader_time_ != motion_prev_time_;
        for (const Draw* d : visible) {
            const bool vertex_fn = d->material->vertex_stage != nullptr;
            // Alpha-tested draws (docs/RENDERING_ARTIFACTS.md D2) use the depth-equal motion
            // pipelines: the motion pass has no alpha discard, but at a hole the scene depth is the
            // background's, which the cut-out surface never equals, so no motion leaks through.
            // Vertex-function draws (their own motion shaders) still skip.
            if (d->material->alpha_cutoff > 0.0f && (vertex_fn || !S.alpha_tested_motion)) continue;
            if (vertex_fn && d->group >= 0) {
                // Retained clusters never move: only the clock can move their vertices.
                if (clock_moved) vertex_motion_batches.push_back({d, d->cluster_first, d->cluster_count, d->lod,
                                                                  groups_[static_cast<std::size_t>(d->group)].buffer});
                continue;
            }
            const MotionState* prev = nullptr;
            if (d->motion_id != 0)
                if (const auto it = motion_prev_.find(d->motion_id); it != motion_prev_.end()) prev = &it->second;
            if (!prev && !vertex_fn) continue;
            bool moved = false, posed = false;
            std::uint32_t prev_base = d->palette;
            if (prev) {
                // Bitwise on purpose: any change, including -0/+0, counts as motion (Mat4 has no padding).
                moved = std::memcmp(&prev->model, &d->model, sizeof(Mat4)) != 0; // NOLINT(bugprone-suspicious-memory-comparison)
                const bool same_skeleton = d->skinned && prev->joint_count == d->joint_count && prev->palette_src == d->palette_src;
                const bool baked = d->skinned && d->palette_src.valid();
                // Baked palettes (ADR-0200): the previous pose is still in the same buffer at its old offset.
                posed = same_skeleton && (baked ? prev->joint_offset != d->palette
                                                : std::memcmp(motion_joints_.data() + prev->joint_offset, palette_.data() + d->palette,
                                                              d->joint_count * sizeof(Mat4)) != 0);
                if (!moved && !posed && !(vertex_fn && clock_moved)) continue;
                if (posed && baked) {
                    prev_base = prev->joint_offset;
                } else if (posed) {
                    prev_base = static_cast<std::uint32_t>(palette_.size());
                    palette_.insert(palette_.end(), motion_joints_.begin() + prev->joint_offset,
                                    motion_joints_.begin() + prev->joint_offset + prev->joint_count);
                }
            } else if (!clock_moved) {
                continue; // untracked vertex-function draw: only the clock moves it
            }
            const Mat4& prev_model = prev ? prev->model : d->model;
            if (vertex_fn) {
                VertexMotionInstance vi{};
                vi.current = make_instance(d->model, d->palette);
                vi.current.normal[1].w = static_cast<float>(prev_base);
                for (int r = 0; r < 3; ++r) vi.prev_rows[r] = {prev_model.c[0][r], prev_model.c[1][r], prev_model.c[2][r], prev_model.c[3][r]};
                vertex_moving.emplace_back(d, vi);
                continue;
            }
            MotionInstance mi{};
            mi.model = d->model;
            for (int r = 0; r < 3; ++r) mi.prev_rows[r] = {prev_model.c[0][r], prev_model.c[1][r], prev_model.c[2][r], prev_model.c[3][r]};
            mi.params = {static_cast<float>(d->palette), static_cast<float>(prev_base), 0.0f, 0.0f};
            moving.emplace_back(d, mi);
        }
        if (!moving.empty() && ensure_motion_pipelines()) {
            std::stable_sort(moving.begin(), moving.end(), [](const auto& a, const auto& b) {
                const bool at = a.first->material->alpha_cutoff > 0.0f, bt = b.first->material->alpha_cutoff > 0.0f;
                if (at != bt) return !at;
                if (a.first->skinned != b.first->skinned) return !a.first->skinned;
                if (a.first->material->double_sided != b.first->material->double_sided) return !a.first->material->double_sided;
                if (a.first->mesh != b.first->mesh) return a.first->mesh < b.first->mesh;
                return a.first->lod < b.first->lod;
            });
            for (const auto& [d, mi] : moving) {
                const auto offset = static_cast<std::uint32_t>(motion_instances.size());
                motion_instances.push_back(mi);
                if (!motion_batches.empty()) {
                    const Draw* f = motion_batches.back().first;
                    if (f->mesh == d->mesh && d->vg < 0 && f->lod == d->lod && f->skinned == d->skinned && f->palette_src == d->palette_src &&
                        f->material->double_sided == d->material->double_sided &&
                        (f->material->alpha_cutoff > 0.0f) == (d->material->alpha_cutoff > 0.0f)) {
                        ++motion_batches.back().instance_count;
                        continue;
                    }
                }
                motion_batches.push_back({d, offset, 1});
            }
        }
        if (!vertex_moving.empty()) {
            // One batch per run of instances drawn with the same stage, material uniforms and mesh.
            std::stable_sort(vertex_moving.begin(), vertex_moving.end(), [](const auto& a, const auto& b) {
                const Draw& x = *a.first;
                const Draw& y = *b.first;
                if (x.material->vertex_stage != y.material->vertex_stage) return x.material->vertex_stage < y.material->vertex_stage;
                if (x.skinned != y.skinned) return !x.skinned;
                if (x.material->double_sided != y.material->double_sided) return !x.material->double_sided;
                if (x.material != y.material) return x.material < y.material;
                if (x.mesh != y.mesh) return x.mesh < y.mesh;
                return x.lod < y.lod;
            });
            for (const auto& [d, vi] : vertex_moving) {
                const auto offset = static_cast<std::uint32_t>(vertex_motion_instances.size());
                vertex_motion_instances.push_back(vi);
                if (!vertex_motion_batches.empty()) {
                    Batch& p = vertex_motion_batches.back();
                    const Draw* f = p.first;
                    if (!p.buffer && f->mesh == d->mesh && d->vg < 0 && p.lod == d->lod && f->skinned == d->skinned && f->palette_src == d->palette_src &&
                        f->material->double_sided == d->material->double_sided && same_vertex_stage(*f->material, *d->material) &&
                        p.instance_offset + p.instance_count == offset) {
                        ++p.instance_count;
                        continue;
                    }
                }
                vertex_motion_batches.push_back({d, offset, 1, d->lod});
            }
        }
        std::uint32_t vertex_draws = 0;
        for (const Batch& b : vertex_motion_batches) vertex_draws += b.instance_count;
        stats_.motion_draws = static_cast<std::uint32_t>(motion_instances.size()) + vertex_draws;
        stats_.motion_batches = static_cast<std::uint32_t>(motion_batches.size() + vertex_motion_batches.size());
        stats_.vertex_motion_draws = vertex_draws;
    }
    // This frame's state becomes the next frame's "previous" once the frame is recorded.
    motion_next_.clear();
    motion_joints_next_.clear();
    if (track_motion)
        for (const Draw& d : draws_) {
            if (d.motion_id == 0) continue;
            MotionState st{d.model, 0, 0};
            if (d.skinned && d.palette_src.valid()) {
                st.joint_offset = d.palette;
                st.joint_count = d.joint_count;
                st.palette_src = d.palette_src;
            } else if (d.skinned) {
                st.joint_offset = static_cast<std::uint32_t>(motion_joints_next_.size());
                st.joint_count = d.joint_count;
                motion_joints_next_.insert(motion_joints_next_.end(), palette_.begin() + d.palette,
                                           palette_.begin() + d.palette + d.joint_count);
            }
            motion_next_.emplace(d.motion_id, st); // the first submission of an id wins
        }
    if (!motion_instances.empty()) {
        const auto needed = static_cast<std::uint32_t>(motion_instances.size());
        if (needed > motion_capacity_) {
            if (motion_buffer_) dev.destroy(motion_buffer_);
            motion_buffer_ = {};
            motion_capacity_ = std::max({needed, motion_capacity_ * 2, 64u});
            auto b = dev.create_buffer({"motion_instances", motion_capacity_ * static_cast<std::uint32_t>(sizeof(MotionInstance)),
                                        rhi::BufferUsageVertex});
            if (!b) {
                motion_capacity_ = 0;
                return std::move(b).error();
            }
            motion_buffer_ = b.value();
        }
        cmd.upload_buffer(motion_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(motion_instances.data()),
                           motion_instances.size() * sizeof(MotionInstance)},
                          true);
    }
    if (!vertex_motion_instances.empty()) {
        const auto needed = static_cast<std::uint32_t>(vertex_motion_instances.size());
        if (needed > vertex_motion_capacity_) {
            if (vertex_motion_buffer_) dev.destroy(vertex_motion_buffer_);
            vertex_motion_buffer_ = {};
            vertex_motion_capacity_ = std::max({needed, vertex_motion_capacity_ * 2, 64u});
            auto b = dev.create_buffer({"vertex_motion_instances",
                                        vertex_motion_capacity_ * static_cast<std::uint32_t>(sizeof(VertexMotionInstance)),
                                        rhi::BufferUsageVertex});
            if (!b) {
                vertex_motion_capacity_ = 0;
                return std::move(b).error();
            }
            vertex_motion_buffer_ = b.value();
        }
        cmd.upload_buffer(vertex_motion_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(vertex_motion_instances.data()),
                           vertex_motion_instances.size() * sizeof(VertexMotionInstance)},
                          true);
    }

    stage.emplace("render.cpu.batches");
    // Instancing: consecutive draws with the same mesh and identical material become one batch.
    // Every pass reads its own contiguous range of the per-frame instance buffer.
    auto& instances = F.instances;
    instances.reserve(visible.size() + stats_.shadow_casters);
    // Main and transparent passes draw `lod`; shadow passes (match_material false) draw `shadow_lod`.
    // Directional cascade c (cascade >= 0) draws `cascade_lod[c]`.
    auto build_batches = [&](const std::vector<const Draw*>& list, bool match_material, std::vector<Batch>& out,
                             int cascade = -1) {
        for (const Draw* d : list) {
            const auto offset = static_cast<std::uint32_t>(instances.size());
            const std::uint8_t lod = match_material ? d->lod
                                     : cascade >= 0 ? d->cascade_lod[static_cast<std::size_t>(cascade)]
                                                    : d->shadow_lod;
            if (d->group >= 0) {
                // Retained cluster: its instances are already in the group buffer (ADR-0162).
                const rhi::BufferHandle buf = groups_[static_cast<std::size_t>(d->group)].buffer;
                if (!out.empty()) {
                    Batch& p = out.back();
                    if (p.buffer == buf && d->vg < 0 && p.lod == lod && p.first->probe == d->probe && p.first->lod_fade == d->lod_fade &&
                        p.instance_offset + p.instance_count == d->cluster_first) {
                        p.instance_count += d->cluster_count;
                        continue;
                    }
                }
                out.push_back({d, d->cluster_first, d->cluster_count, lod, buf});
                continue;
            }
            instances.push_back(make_instance(d->model, d->palette, d->lightmap_offset));
            if (S.instancing && !out.empty()) {
                const Draw* f = out.back().first;
                if (f->mesh == d->mesh && d->vg < 0 && out.back().lod == lod && f->skinned == d->skinned && f->palette_src == d->palette_src &&
                    (!match_material || ((f->material == d->material || same_material(*f->material, *d->material)) &&
                                         f->probe == d->probe && f->lod_fade == d->lod_fade)) &&
                    (match_material || f->material == d->material ||
                     (same_alpha_test(*f->material, *d->material) && same_vertex_stage(*f->material, *d->material)))) {
                    ++out.back().instance_count;
                    continue;
                }
            }
            out.push_back({d, offset, 1, lod});
        }
    };
    const std::vector<Batch>& main_batches = F.main_batches;
    const std::vector<Batch>& transparent_batches = F.transparent_batches;
    build_batches(visible, true, F.main_batches);
    build_batches(transparent, true, F.transparent_batches);
    build_batches(F.reflected, true, F.reflected_batches);
    // Anti-aliased strands (ADR-0988): the main view's strand batches also go through the blended
    // composite; the forward pass keeps only their fully covered fragments.
    F.hair_blend_batches.clear();
    hair_blend_active_ = false;
    if (S.strand_blend && strand_stage_ && msaa == 1 && S.debug_view == DebugView::None &&
        dev.capabilities().backend != rhi::Backend::GLES) {
        for (const Batch& b : F.main_batches)
            if (b.first->material->hair && b.first->material->vertex_stage == &*strand_stage_ && b.first->skinned)
                F.hair_blend_batches.push_back(b);
        hair_blend_active_ = !F.hair_blend_batches.empty() && hair_blend_pipelines();
        if (!hair_blend_active_) F.hair_blend_batches.clear();
    }
    stats_.hair_blend_batches = static_cast<std::uint32_t>(F.hair_blend_batches.size());
    stats_.planar_reflection_draws = planar ? static_cast<std::uint32_t>(F.reflected.size()) : 0u;
    stats_.transparent_draws = static_cast<std::uint32_t>(transparent.size());
    // Groom deep opacity map (ADR-0986): strand draws leave the cascades for a sun-space map fitted
    // to the hair. Its depth runs from just upstream of the hair to kHairOpacityReach past it, so
    // receivers below the hair (shoulders, the floor at a steep sun) still get its shadow.
    bool hair_dom = false;
    Mat4 hair_vp = Mat4::identity();
    float hair_range = 1.0f, hair_texel = 0.001f;
    const std::uint32_t hair_res = S.hair_opacity_resolution;
    if (shadows && cascade_count_ > 0 && S.hair_opacity_map && strand_stage_ && dev.capabilities().backend != rhi::Backend::GLES &&
        hair_opacity_pipeline()) {
        const SurfaceVertexStage* strands = &*strand_stage_;
        math::Aabb box;
        for (std::uint32_t c = 0; c < cascade_count_; ++c)
            std::erase_if(casters[c], [&](const Draw* d) {
                if (!d->material->hair || d->material->vertex_stage != strands || !d->skinned) return false;
                if (std::find(F.hair_casters.begin(), F.hair_casters.end(), d) == F.hair_casters.end()) {
                    F.hair_casters.push_back(d);
                    const math::Aabb b = d->culling_bounds().transformed(cascade_light_view_);
                    box.expand(b.min);
                    box.expand(b.max);
                }
                return true;
            });
        if (!F.hair_casters.empty()) {
            constexpr float kHairOpacityReach = 3.0f;
            // Snapped size (1/32 m) and texel-snapped centre: the map only shifts by whole texels.
            const float half = std::ceil((0.5f * std::max(box.max.x - box.min.x, box.max.y - box.min.y) + 0.01f) * 32.0f) / 32.0f;
            hair_texel = 2.0f * half / static_cast<float>(hair_res);
            const float cx = std::floor(0.5f * (box.min.x + box.max.x) / hair_texel) * hair_texel;
            const float cy = std::floor(0.5f * (box.min.y + box.max.y) / hair_texel) * hair_texel;
            const float n = -box.max.z - 0.02f, f = -box.min.z + kHairOpacityReach;
            hair_range = f - n;
            hair_vp = Mat4::orthographic(cx - half, cx + half, cy - half, cy + half, n, f) * cascade_light_view_;
            hair_dom = true;
        }
    }
    stats_.hair_opacity_casters = static_cast<std::uint32_t>(F.hair_casters.size());
    if (hair_dom) build_batches(F.hair_casters, false, F.hair_batches);
    // ADR-1928: under spot, point and rectangle lights too, strands leave the depth tiles for
    // tiles of their own in the deep opacity atlas (right half, laid out as the local shadow
    // atlas), so hair behind hair transmits by its fibre count instead of going black.
    bool hair_local = false;
    if (!local_views.empty() && S.hair_opacity_map && strand_stage_ && dev.capabilities().backend != rhi::Backend::GLES &&
        hair_opacity_pipeline()) {
        const SurfaceVertexStage* strands = &*strand_stage_;
        for (std::size_t v = 0; v < local_views.size(); ++v) {
            std::erase_if(local_casters[v], [&](const Draw* d) {
                if (!d->material->hair || d->material->vertex_stage != strands || !d->skinned) return false;
                F.local_hair_casters[v].push_back(d);
                return true;
            });
            if (F.local_hair_casters[v].empty()) continue;
            build_batches(F.local_hair_casters[v], false, F.local_hair_batches[v]);
            stats_.hair_opacity_local_casters += static_cast<std::uint32_t>(F.local_hair_casters[v].size());
            hair_local = true;
        }
    }
    auto& shadow_batches = F.shadow_batches;
    for (std::uint32_t c = 0; c < cascade_count_; ++c) {
        sort_draws(casters[c], sort_scratch_, [c](const Draw& d, SortState& k) {
            k[0] = (std::uint64_t{d.skinned} << 1) | std::uint64_t{shadow_alpha_tested(*d.material)};
            k[1] = reinterpret_cast<std::uintptr_t>(d.mesh);
            k[2] = (std::uint64_t{d.cascade_lod[c]} << 32) | d.material->base_color_texture.index;
            k[3] = int_key(d.group);
            k[4] = 0;
            return d.cluster_first;
        });
        build_batches(casters[c], false, shadow_batches[c], static_cast<int>(c));
        stats_.shadow_batches += static_cast<std::uint32_t>(shadow_batches[c].size());
        for (const Batch& b : shadow_batches[c]) stats_.shadow_triangles += std::uint64_t{b.first->vg >= 0 ? b.first->vg_full_triangles : b.first->mesh->lods[b.lod].index_count / 3} * b.instance_count;
    }
    if (rain_occlusion) {
        sort_draws(F.rain_casters, sort_scratch_, [](const Draw& d, SortState& k) {
            k[0] = (std::uint64_t{d.skinned} << 1) | std::uint64_t{shadow_alpha_tested(*d.material)};
            k[1] = reinterpret_cast<std::uintptr_t>(d.mesh);
            k[2] = d.shadow_lod;
            k[3] = int_key(d.group);
            k[4] = 0;
            return d.cluster_first;
        });
        build_batches(F.rain_casters, false, F.rain_batches);
        stats_.precipitation_occluders = static_cast<std::uint32_t>(F.rain_casters.size());
    }
    auto& local_batches = F.local_batches; // at least local_views.size() lists, all empty
    for (std::size_t v = 0; v < local_views.size(); ++v) {
        sort_draws(local_casters[v], sort_scratch_, [](const Draw& d, SortState& k) {
            k[0] = (std::uint64_t{d.skinned} << 1) | std::uint64_t{shadow_alpha_tested(*d.material)};
            k[1] = reinterpret_cast<std::uintptr_t>(d.mesh);
            k[2] = (std::uint64_t{d.shadow_lod} << 32) | d.material->base_color_texture.index;
            k[3] = int_key(d.group);
            k[4] = 0;
            return d.cluster_first;
        });
        build_batches(local_casters[v], false, local_batches[v]);
        for (const Batch& b : local_batches[v]) stats_.shadow_triangles += std::uint64_t{b.first->vg >= 0 ? b.first->vg_full_triangles : b.first->mesh->lods[b.lod].index_count / 3} * b.instance_count;
        stats_.local_shadow_draws += static_cast<std::uint32_t>(local_casters[v].size());
    }
    stats_.main_batches = static_cast<std::uint32_t>(main_batches.size());
    stats_.reflection_probes = static_cast<std::uint32_t>(probes_.size());
    stats_.instances_uploaded = static_cast<std::uint32_t>(instances.size());
    stats_.joints_uploaded = static_cast<std::uint32_t>(palette_.size());
    if (!palette_.empty()) {
        const auto needed = static_cast<std::uint32_t>(palette_.size());
        if (needed > palette_capacity_) {
            if (palette_buffer_) dev.destroy(palette_buffer_);
            palette_capacity_ = std::max({needed, palette_capacity_ * 2, 256u});
            auto b = dev.create_buffer({"joint_palette", palette_capacity_ * static_cast<std::uint32_t>(sizeof(Mat4)),
                                        rhi::BufferUsageStorageRead});
            if (!b) return std::move(b).error();
            palette_buffer_ = b.value();
        }
        cmd.upload_buffer(palette_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(palette_.data()), palette_.size() * sizeof(Mat4)}, true);
    }
    // Groom strands from guides (ADR-0982): before any pass reads the palettes they write.
    if (!strand_jobs_.empty() && strand_deform_) {
        const auto needed = static_cast<std::uint32_t>(strand_guides_.size());
        if (needed > strand_guide_capacity_) {
            if (strand_guide_buffer_) dev.destroy(strand_guide_buffer_);
            strand_guide_buffer_ = {};
            strand_guide_capacity_ = std::max({needed, strand_guide_capacity_ * 2, 1024u});
            auto b = dev.create_buffer({"strand_guides", strand_guide_capacity_ * static_cast<std::uint32_t>(sizeof(Vec4)),
                                        rhi::BufferUsageComputeRead});
            if (!b) {
                strand_guide_capacity_ = 0;
                return std::move(b).error();
            }
            strand_guide_buffer_ = b.value();
        }
        cmd.upload_buffer(strand_guide_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(strand_guides_.data()), strand_guides_.size() * sizeof(Vec4)}, true);
        struct StrandDeformUniforms {
            std::array<std::uint32_t, 4> meta, base;
            Vec4 style0, style1, style2, style3;
        };
        static_assert(sizeof(StrandDeformUniforms) == 96);
        for (const StrandDeformJob& sj : strand_jobs_) {
            const StrandDeform& j = sj.job;
            const std::uint32_t chunks = strand_chunks(j.strands);
            StrandDeformUniforms u{};
            u.meta = {j.strands, j.points, j.per_guide, j.authored_points > 0 ? j.authored_points : j.segments};
            u.base = {j.output_offset, sj.guide_first, 0u, chunks * kStrandChunkStrands};
            u.style0 = j.style0;
            u.style1 = j.style1;
            u.style2 = j.style2;
            u.style3 = j.style3;
            const rhi::BufferHandle strand_rw[] = {j.output};
            rhi::ComputePass cp = cmd.begin_compute_pass(strand_rw);
            if (!cp.active()) continue;
            cp.bind_pipeline(j.authored_points > 0 ? strand_authored_ : strand_deform_);
            cp.bind_storage_buffer(0, strand_guide_buffer_);
            cp.bind_storage_buffer(1, j.records);
            cmd.push_uniforms(rhi::ShaderStage::Compute, 0, u);
            cp.dispatch(chunks);
            cp.end();
            ++stats_.strand_deform_dispatches;
            stats_.strand_deform_strands += j.strands;
        }
    }
    strand_jobs_.clear();
    strand_guides_.clear();
    for (InstanceGroup& g : groups_)
        if (g.live && !g.pending.empty()) {
            cmd.upload_buffer(g.buffer, 0, g.pending, false);
            g.pending.clear();
            g.pending.shrink_to_fit();
        }
    if (!instances.empty()) {
        const auto needed = static_cast<std::uint32_t>(instances.size());
        if (needed > instance_capacity_) {
            if (instance_buffer_) dev.destroy(instance_buffer_);
            // 1/8 headroom: per-cascade culling makes the count vary by a few instances between frames,
            // and growing to exactly the first frame's need would double the buffer for a few bytes.
            instance_capacity_ = std::max({needed + needed / 8, instance_capacity_ * 2, 256u});
            auto b = dev.create_buffer(
                {"scene_instances", instance_capacity_ * static_cast<std::uint32_t>(sizeof(InstanceData)),
                 rhi::BufferUsageVertex | rhi::BufferUsageComputeRead});
            if (!b) return std::move(b).error();
            instance_buffer_ = b.value();
        }
        cmd.upload_buffer(instance_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(instances.data()), instances.size() * sizeof(InstanceData)}, true);
    }
    constexpr auto kInstanceStride = static_cast<std::uint32_t>(sizeof(InstanceData));

    stage.emplace("render.cpu.occlusion_setup");
    // GPU occlusion culling setup: per-instance world bounds (tagged with batch index and the
    // batch's instance offset) and one indirect command per main batch with zero instances; the
    // cull shader appends survivors. Main batches own instances [0, visible.size()) in order.
    struct HiZLevel {
        std::int32_t offset, width, height, pad;
    };
    std::array<HiZLevel, 16> hiz_levels{};
    std::uint32_t hiz_level_count = 0, occl_instance_count = 0;
    const bool will_prepass = S.depth_prepass || (S.ssao && env_.ao_intensity > 0.0f && env_.ao_radius > 0.0f) ||
                              (S.contact_shadows && env_.contact_shadow_length > 0.0f && sun_.intensity > 0.0f);
    std::size_t occl_candidates = 0; // per-frame main batches; retained-group batches follow them
    while (occl_candidates < main_batches.size() && !main_batches[occl_candidates].buffer) ++occl_candidates;
    const bool occlusion = S.occlusion_culling && will_prepass && dev.capabilities().compute && occl_candidates > 0 &&
                           ensure_occlusion_pipelines();
    facts_.prepass = will_prepass;
    facts_.occlusion = occlusion;
    facts_.nothing_drawn = main_batches.empty();
    occl_batches_ = 0;
    if (occlusion) {
        std::int32_t w = static_cast<std::int32_t>((rw + 7) / 8), h = static_cast<std::int32_t>((rh + 7) / 8), offset = 0;
        for (;;) {
            hiz_levels[hiz_level_count++] = {offset, w, h, 0};
            offset += w * h;
            if ((w == 1 && h == 1) || hiz_level_count == hiz_levels.size()) break;
            w = (w + 1) / 2;
            h = (h + 1) / 2;
        }
        occl_instance_count = 0;
        for (std::size_t bi = 0; bi < occl_candidates; ++bi) occl_instance_count += main_batches[bi].instance_count;
        auto& bounds = F.occl_bounds;
        bounds.reserve(occl_instance_count * 2u);
        auto& args = F.occl_args;
        args.reserve(occl_candidates);
        for (std::size_t bi = 0; bi < occl_candidates; ++bi) {
            const Batch& b = main_batches[bi];
            const GpuMeshLod& l = b.first->mesh->lods[std::min<std::uint32_t>(b.lod, b.first->mesh->lod_count - 1)];
            args.push_back({l.index_count, 0, l.first_index, 0, 0});
            for (std::uint32_t k = 0; k < b.instance_count; ++k) {
                const Draw* d = visible[b.instance_offset + k];
                const Aabb world = d->culling_bounds();
                bounds.emplace_back(world.min, static_cast<float>(bi));
                bounds.emplace_back(world.max, static_cast<float>(b.instance_offset));
            }
        }
        const auto hiz_bytes = static_cast<std::uint32_t>(hiz_levels[hiz_level_count - 1].offset + 1) * 4u;
        GAMUT_TRY_STATUS(ensure_buffer(hiz_buffer_, hiz_capacity_, hiz_bytes, rhi::BufferUsageStorageWrite, "hiz_pyramid"));
        GAMUT_TRY_STATUS(ensure_buffer(occl_bounds_, occl_bounds_capacity_, static_cast<std::uint32_t>(bounds.size() * sizeof(Vec4)),
                                        rhi::BufferUsageComputeRead, "occlusion_bounds"));
        GAMUT_TRY_STATUS(ensure_buffer(occl_args_, occl_args_capacity_,
                                        static_cast<std::uint32_t>(args.size() * sizeof(rhi::IndexedIndirectCommand)),
                                        rhi::BufferUsageIndirect | rhi::BufferUsageStorageWrite, "occlusion_args"));
        GAMUT_TRY_STATUS(ensure_buffer(occl_instances_, occl_instances_capacity_, occl_instance_count * kInstanceStride,
                                        rhi::BufferUsageVertex | rhi::BufferUsageStorageWrite, "occlusion_instances"));
        cmd.upload_buffer(occl_bounds_, 0, {reinterpret_cast<const std::uint8_t*>(bounds.data()), bounds.size() * sizeof(Vec4)}, true);
        cmd.upload_buffer(occl_args_, 0,
                          {reinterpret_cast<const std::uint8_t*>(args.data()), args.size() * sizeof(rhi::IndexedIndirectCommand)},
                          true);
        occl_batches_ = static_cast<std::uint32_t>(occl_candidates);
        stats_.occlusion = true;
        stats_.occlusion_tested = occl_instance_count;
    }
    for (std::uint32_t c = 0; c < cascade_count_; ++c) stats_.shadow_draws += static_cast<std::uint32_t>(casters[c].size());

    stage.emplace("render.cpu.lights");
    // Local lights: frustum-cull bounding spheres, keep the nearest when over budget, then
    // assign them to view-space clusters and upload both storage buffers.
    std::vector<GpuLight> local_lights;
    local_lights.reserve(points_.size() + spots_.size() + areas_.size());
    // ADR-1501: contact shadow length each local light asks for (parallel to local_lights), and the
    // up to two kept lights that get one: kept index, world position and ray length.
    std::vector<float> contact_request;
    contact_request.reserve(local_lights.capacity());
    struct ContactLocal {
        std::uint32_t light{0};
        Vec3 position{};
        float length{0.0f};
    };
    std::array<ContactLocal, 2> contact_locals{};
    std::uint32_t contact_local_count = 0;
    std::uint32_t spot_count = 0, area_count = 0, cookie_count = 0, missing_cookies = 0;
    // Cookie records (ADR-0195), keyed by the light's index before culling: rows mapping a world
    // position to (u w, v w, w) of the cone's square, plus the atlas slot. They follow the shadow
    // matrices in the light buffer; spot.z += 4096 * (record index + 1) points at one.
    std::vector<std::pair<std::uint32_t, GpuLight>> cookie_of;
    const auto cookie_projection = [](const SpotLight& sl, Vec3 dir, float outer, std::uint32_t slot) {
        Vec3 right = sl.right - dir * dot(sl.right, dir);
        if (length(right) < 1e-4f) {
            Vec3 t, b;
            duff_basis(dir, t, b);
            right = t;
        }
        right = normalize(right);
        const Vec3 up = cross(right, dir);
        const float k = 0.5f / std::tan(std::min(outer, 1.55f));
        const Vec3 ru = right * k + dir * 0.5f, rv = up * -k + dir * 0.5f;
        GpuLight r{};
        r.position_range = Vec4(ru, -dot(ru, sl.position));
        r.color_intensity = Vec4(rv, -dot(rv, sl.position));
        r.direction_cos_outer = Vec4(dir, -dot(dir, sl.position));
        r.spot = {static_cast<float>(slot), 0.0f, 0.0f, 0.0f};
        return r;
    };
    // Point cookie records (ADR-0201): the light's orthonormal frame (right, up, forward) and the
    // atlas slot; spot.y = 1 tells the shader to wrap the image around the light (lat-long).
    const auto point_cookie_frame = [](const PointLight& pl, std::uint32_t slot) {
        Vec3 f = length(pl.forward) > 1e-6f ? normalize(pl.forward) : Vec3{0, 0, -1};
        Vec3 right = pl.right - f * dot(pl.right, f);
        if (length(right) < 1e-4f) {
            Vec3 t, b;
            duff_basis(f, t, b);
            right = t;
        }
        right = normalize(right);
        GpuLight r{};
        r.position_range = Vec4(right, 0.0f);
        r.color_intensity = Vec4(cross(right, f), 0.0f);
        r.direction_cos_outer = Vec4(f, 0.0f);
        r.spot = {static_cast<float>(slot), 1.0f, 0.0f, 0.0f};
        return r;
    };
    {
        const auto finite_or = [](float v, float d) { return std::isfinite(v) ? v : d; };
        // ADR-2419: spot.y holds the light type (0 point, 1 spot, 2 rectangle) plus 0.1 x its fog
        // factor (0..4), below the 0.5 the shaders' type tests split on; fog_inject.comp reads it back.
        const auto fog_share = [&](float v) { return 0.1f * std::clamp(finite_or(v, 1.0f), 0.0f, 4.0f); };
        for (std::size_t i = 0; i < points_.size(); ++i) {
            const PointLight& pl = points_[i];
            GpuLight g{};
            g.position_range = Vec4(pl.position, std::max(finite_or(pl.range, 0.01f), 0.01f));
            g.color_intensity = rgb(pl.color, 1.0f, std::max(finite_or(pl.intensity, 0.0f), 0.0f));
            g.spot.x = std::clamp(finite_or(pl.radius, 0.0f), 0.0f, g.position_range.w);
            g.spot.y = fog_share(pl.volumetric);
            if (point_shadow[i].first >= 0) {
                g.spot.z = static_cast<float>(point_shadow[i].first + 1);
                g.spot.w = point_shadow[i].second;
            }
            if (pl.cookie != 0) {
                if (const auto it = cookie_slots_.find(pl.cookie); it != cookie_slots_.end()) {
                    cookie_of.emplace_back(static_cast<std::uint32_t>(local_lights.size()),
                                           point_cookie_frame(pl, it->second.slot));
                } else {
                    ++missing_cookies;
                }
            }
            local_lights.push_back(g);
            contact_request.push_back(pl.contact_shadow_length);
        }
        for (std::size_t i = 0; i < spots_.size(); ++i) {
            const SpotLight& sl = spots_[i];
            GpuLight g{};
            const float outer = std::clamp(finite_or(sl.outer_angle, 0.5f), 0.001f, 3.1f);
            const float inner = std::clamp(finite_or(sl.inner_angle, 0.35f), 0.0f, outer);
            const Vec3 dir = length(sl.direction) > 1e-6f ? normalize(sl.direction) : Vec3{0, -1, 0};
            g.position_range = Vec4(sl.position, std::max(finite_or(sl.range, 0.01f), 0.01f));
            g.color_intensity = rgb(sl.color, 1.0f, std::max(finite_or(sl.intensity, 0.0f), 0.0f));
            g.direction_cos_outer = Vec4(dir, std::cos(outer));
            g.spot = {std::cos(inner), 1.0f + fog_share(sl.volumetric), 0.0f, 0.0f};
            if (spot_shadow[i].first >= 0) {
                g.spot.z = static_cast<float>(spot_shadow[i].first + 1);
                g.spot.w = spot_shadow[i].second;
            }
            if (sl.cookie != 0) {
                if (const auto it = cookie_slots_.find(sl.cookie); it != cookie_slots_.end()) {
                    cookie_of.emplace_back(static_cast<std::uint32_t>(local_lights.size()), cookie_projection(sl, dir, outer, it->second.slot));
                } else {
                    ++missing_cookies;
                }
            }
            local_lights.push_back(g);
            contact_request.push_back(sl.contact_shadow_length);
        }
        for (const AreaLight& al : areas_) {
            GpuLight g{};
            const Vec3 dir = length(al.direction) > 1e-6f ? normalize(al.direction) : Vec3{0, -1, 0};
            g.position_range = Vec4(al.position, std::max(finite_or(al.range, 0.01f), 0.01f));
            g.color_intensity = rgb(al.color, 1.0f, std::max(finite_or(al.intensity, 0.0f), 0.0f));
            g.direction_cos_outer = Vec4(dir, area_light_basis_angle(dir, al.right));
            const float hw = std::clamp(finite_or(al.width, 1.0f), 0.01f, 1000.0f) * 0.5f;
            const float hh = std::clamp(finite_or(al.height, 1.0f), 0.01f, 1000.0f) * 0.5f;
            g.spot = {hw, 2.0f + fog_share(al.volumetric), 0.0f, hh};
            // ADR-1367: z = first shadow cube tile + 1; the shader derives the texel angle from the atlas.
            if (const std::size_t ai = static_cast<std::size_t>(&al - areas_.data()); area_shadow[ai].first >= 0)
                g.spot.z = static_cast<float>(area_shadow[ai].first + 1);
            local_lights.push_back(g);
            contact_request.push_back(0.0f);
        }
        std::vector<std::pair<float, std::uint32_t>> order;
        order.reserve(local_lights.size());
        for (std::uint32_t i = 0; i < local_lights.size(); ++i) {
            const GpuLight& g = local_lights[i];
            const Vec4 b = light_bounding_sphere(g);
            const Aabb reach{{b.x - b.w, b.y - b.w, b.z - b.w}, {b.x + b.w, b.y + b.w, b.z + b.w}};
            // ADR-0282: lights that reach only what the planar reflection shows are kept too.
            if (g.color_intensity.w <= 0.0f ||
                !(frustum.intersects(reach) || (planar && in_front_of(reach, *planar) && planar_frustum.intersects(reach))))
                continue;
            order.emplace_back(length(Vec3{b.x, b.y, b.z} - camera_.position) - b.w, i);
        }
        // Nearest first: the budget and the per-cluster cap then drop the farthest lights.
        const std::size_t budget = std::min<std::size_t>(S.max_point_lights, order.size());
        facts_.local_lights_visible = static_cast<std::uint32_t>(order.size());
        facts_.local_lights_kept = static_cast<std::uint32_t>(budget);
        std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(budget), order.end());
        std::vector<GpuLight> kept(budget);
        std::vector<std::int32_t> kept_at(local_lights.size(), -1);
        for (std::size_t i = 0; i < budget; ++i) {
            kept[i] = local_lights[order[i].second];
            kept_at[order[i].second] = static_cast<std::int32_t>(i);
        }
        local_lights = std::move(kept);
        // ADR-1501: the nearest two kept point or spot lights that ask for contact shadows get the
        // two spare channels of the screen-occlusion target; the rest are counted as dropped.
        stats_.contact_shadow_lights = 0;
        stats_.contact_shadow_lights_dropped = 0;
        for (std::size_t i = 0; i < budget; ++i) {
            const float want = contact_request[order[i].second];
            if (!(std::isfinite(want) && want > 0.0f)) continue;
            const GpuLight& g = local_lights[i];
            if (!S.contact_shadows || contact_local_count == contact_locals.size()) {
                ++stats_.contact_shadow_lights_dropped;
                continue;
            }
            contact_locals[contact_local_count++] = {static_cast<std::uint32_t>(i),
                                                     Vec3{g.position_range.x, g.position_range.y, g.position_range.z},
                                                     std::min(want, 10.0f)};
        }
        stats_.contact_shadow_lights = contact_local_count;
        // Records referenced by kept lights, renumbered: record r lands at lights + tiles + r.
        std::uint32_t records = 0;
        for (auto& [light, record] : cookie_of) {
            const std::int32_t at = kept_at[light];
            if (at < 0) {
                light = std::numeric_limits<std::uint32_t>::max();
                continue;
            }
            light = static_cast<std::uint32_t>(at);
            ++records;
        }
        std::erase_if(cookie_of, [](const auto& c) { return c.first == std::numeric_limits<std::uint32_t>::max(); });
        cookie_count = records;
        for (const GpuLight& g : local_lights) {
            spot_count += (g.spot.y > 0.5f && g.spot.y < 1.5f) ? 1u : 0u;
            area_count += g.spot.y > 1.5f ? 1u : 0u;
        }
    }
    LightClusters clusters = build_light_clusters(local_lights, camera_.view, proj_unjittered, camera_.z_near, camera_.z_far);
    // ADR-0282: the main view's clusters do not fit the mirrored camera, so the planar reflection
    // gets one extra cluster after the index list: every kept light that reaches the reflected side
    // (nearest first, capped like any cluster). Its header sits at reflection_cluster_base.
    std::uint32_t reflection_cluster_base = 0, reflection_lights = 0;
    if (planar) {
        reflection_cluster_base = static_cast<std::uint32_t>(clusters.data.size());
        clusters.data.push_back(reflection_cluster_base + 2u);
        clusters.data.push_back(0u);
        for (std::uint32_t i = 0; i < local_lights.size() && reflection_lights < clusters.grid.max_lights_per_cluster; ++i) {
            const Vec4 b = light_bounding_sphere(local_lights[i]);
            const Aabb reach{{b.x - b.w, b.y - b.w, b.z - b.w}, {b.x + b.w, b.y + b.w, b.z + b.w}};
            if (!in_front_of(reach, *planar) || !planar_frustum.intersects(reach)) continue;
            clusters.data.push_back(i);
            ++reflection_lights;
        }
        clusters.data[reflection_cluster_base + 1u] = reflection_lights;
    }
    stats_.point_lights = static_cast<std::uint32_t>(local_lights.size());
    stats_.spot_lights = spot_count;
    stats_.area_lights = area_count;
    stats_.cookie_lights = cookie_count;
    stats_.missing_cookies = missing_cookies;
    stats_.light_indices = clusters.index_count;
    stats_.max_cluster_lights = clusters.max_per_cluster;
    {
        const auto upload = [&](rhi::BufferHandle& buf, std::uint32_t& capacity, const char* name, const void* data,
                                std::size_t bytes) -> Status {
            const auto needed = static_cast<std::uint32_t>(std::max<std::size_t>(bytes, 64));
            if (needed > capacity) {
                if (buf) dev.destroy(buf);
                capacity = std::max({needed, capacity * 2, 4096u});
                // Also read by the volumetric fog compute pass (ADR-0098).
                auto b = dev.create_buffer({name, capacity, rhi::BufferUsageStorageRead | rhi::BufferUsageComputeRead});
                if (!b) return std::move(b).error();
                buf = b.value();
            }
            static const std::array<std::uint8_t, 64> zeros{};
            if (bytes == 0) cmd.upload_buffer(buf, 0, {zeros.data(), zeros.size()}, true);
            else cmd.upload_buffer(buf, 0, {static_cast<const std::uint8_t*>(data), bytes}, true);
            return {};
        };
        // Shadow sampling matrices follow the lights (same 64-byte stride), one per atlas tile.
        std::vector<GpuLight> light_data = local_lights;
        for (const LocalShadowView& v : local_views) {
            light_data.push_back({v.sample.c[0], v.sample.c[1], v.sample.c[2], v.sample.c[3]});
        }
        // Cookie records follow the shadow matrices; the index must stay exact in a float.
        for (const auto& [light, record] : cookie_of) {
            const auto index = static_cast<std::uint32_t>(light_data.size());
            if (index >= 4095u) break;
            light_data[light].spot.z += 4096.0f * static_cast<float>(index + 1);
            light_data.push_back(record);
        }
        if (cookies_dirty_ || !cookie_buffer_) {
            GAMUT_TRY_STATUS(upload(cookie_buffer_, cookie_capacity_, "light_cookies", cookie_texels_.data(),
                                     cookie_texels_.size() * sizeof(std::uint32_t)));
            cookies_dirty_ = false;
        }
        static_assert(sizeof(GpuLight) == sizeof(Mat4));
        GAMUT_TRY_STATUS(upload(light_buffer_, light_capacity_, "local_lights", light_data.data(),
                                 light_data.size() * sizeof(GpuLight)));
        GAMUT_TRY_STATUS(upload(cluster_buffer_, cluster_capacity_, "light_clusters", clusters.data.data(),
                                 clusters.data.size() * sizeof(std::uint32_t)));
    }

    stage.emplace("render.cpu.uploads");
    // Debug line upload happens before any render pass.
    stats_.lines = static_cast<std::uint32_t>(lines_.size() / 2);
    if (!lines_.empty()) {
        const auto needed = static_cast<std::uint32_t>(lines_.size());
        if (needed > line_capacity_) {
            if (line_buffer_) dev.destroy(line_buffer_);
            line_capacity_ = std::max(needed, line_capacity_ * 2);
            auto b = dev.create_buffer({"debug_lines", line_capacity_ * static_cast<std::uint32_t>(sizeof(LineVertex)),
                                        rhi::BufferUsageVertex});
            if (!b) return std::move(b).error();
            line_buffer_ = b.value();
        }
        cmd.upload_buffer(line_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(lines_.data()), lines_.size() * sizeof(LineVertex)}, true);
    }

    stage.emplace("render.cpu.gpu_particles");
    // GPU particles (ADR-0097): bring every submitted emitter's GPU state up to its clock. New
    // or reset emitters start from zeroed (dead) slots; spawn records the GPU has not seen yet
    // (and whose particle is still alive) are written into their slots, pre-aged to the clock.
    struct ParticleSimUniforms {
        Mat4 view_proj, inv_view_proj, world, view;
        Vec4 gravity_drag, turb, size, color_start, color_end, flip, collide, eye_dt, screen;
        std::array<std::uint32_t, 4> meta;
        Vec4 trail;
        std::array<std::uint32_t, 4> trail_meta;
        std::array<Vec4, 8> color_keys;   // ADR-0209 over-life gradient
        std::array<float, 8> color_times; // two vec4s in std140
        std::array<float, 8> size_times, size_values;
        std::array<float, 8> speed_times, speed_values, spin_times, spin_values; // ADR-0211
        std::array<std::uint32_t, 4> curve_meta; // x colour keys, y size keys, z speed keys, w spin keys
        Vec4 tint_min{1, 1, 1, 1}, tint_max{1, 1, 1, 1}; // ADR-0346 (flag 32: tint varies)
        std::array<Vec4, 8> field_pos{}, field_axis{}, field_misc{};
        std::array<std::uint32_t, 4> field_meta{};
        std::array<Vec4, 8> field_right{}, field_half{}; // ADR-1287 box fields
    };
    static_assert(sizeof(ParticleSimUniforms) == 1504);
    struct GpuParticleJob {
        const GpuParticleState* state;
        std::uint32_t spawns;
        ParticleSimUniforms u;
    };
    std::vector<GpuParticleJob> gpu_jobs;
    struct ParticleSortUniforms {
        Vec4 eye;
        std::array<std::uint32_t, 4> meta, step;
    };
    static_assert(sizeof(ParticleSortUniforms) == 48);
    struct GpuSortJob {
        const GpuParticleState* state;
        ParticleSortUniforms u;
    };
    std::vector<GpuSortJob> sort_jobs;
    std::vector<ParticleBatch> gpu_batches;
    ++gpu_particle_frame_;
    if (!gpu_emitters_.empty() && dev.capabilities().compute && ensure_gpu_particle_pipeline()) {
        std::vector<GpuParticleSpawn> spawns;
        for (const GpuParticleEmitter& e : gpu_emitters_) {
            GpuParticleState& st = gpu_particle_states_[e.key];
            st.last_frame = gpu_particle_frame_;
            const auto bytes = e.capacity * static_cast<std::uint32_t>(sizeof(GpuParticleSpawn));
            if (st.capacity != e.capacity) {
                destroy_gpu_particle_state(st);
                auto sb = dev.create_buffer({"gpu_particle_state", bytes, rhi::BufferUsageStorageWrite});
                if (!sb) return std::move(sb).error();
                st.state = sb.value();
                auto ib = dev.create_buffer({"gpu_particle_instances", e.capacity * static_cast<std::uint32_t>(sizeof(ParticleInstance)),
                                             rhi::BufferUsageStorageWrite | rhi::BufferUsageComputeRead | rhi::BufferUsageVertex});
                if (!ib) return std::move(ib).error();
                st.instances = ib.value();
                st.capacity = e.capacity;
                st.instance = e.instance + 1; // force the reset below
            }
            // Trails (ADR-0110): point rings and ribbon vertices sized for this capacity; emitters
            // without trails bind one-element buffers (the shader declares them either way).
            const std::uint32_t trail_points = gpu_trail_points(e.capacity, e.params.trail_points);
            if (e.params.trail_points > 0) {
                ++stats_.gpu_particle_trail_emitters;
                if (trail_points < std::clamp<std::uint32_t>(e.params.trail_points, 2, 64)) ++stats_.gpu_particle_trails_reduced;
            }
            if (!st.trail || st.trail_points != trail_points) {
                for (rhi::BufferHandle* h : {&st.trail, &st.ribbon, &st.ribbon_index})
                    if (*h) {
                        dev.destroy(*h);
                        *h = {};
                    }
                st.trail_points = trail_points;
                const std::uint32_t slots = trail_points > 0 ? e.capacity : 1;
                auto tb = dev.create_buffer({"gpu_particle_trail", slots * std::max(trail_points, 1u) * 16u, rhi::BufferUsageStorageWrite});
                if (!tb) return std::move(tb).error();
                st.trail = tb.value();
                const std::uint32_t ribbon_bytes = slots * (trail_points + 1) * 2 * static_cast<std::uint32_t>(sizeof(ParticleInstance));
                auto rb = dev.create_buffer({"gpu_particle_ribbon", ribbon_bytes, rhi::BufferUsageStorageWrite | rhi::BufferUsageVertex});
                if (!rb) return std::move(rb).error();
                st.ribbon = rb.value();
                const std::vector<std::uint8_t> zeros(ribbon_bytes, 0);
                cmd.upload_buffer(st.ribbon, 0, zeros, false);
                if (trail_points > 0) {
                    // Two triangles per segment between the edge pairs of consecutive points.
                    std::vector<std::uint32_t> idx;
                    idx.reserve(static_cast<std::size_t>(e.capacity) * trail_points * 6);
                    for (std::uint32_t slot = 0; slot < e.capacity; ++slot)
                        for (std::uint32_t k = 0; k < trail_points; ++k) {
                            const std::uint32_t a0 = (slot * (trail_points + 1) + k) * 2, a1 = a0 + 1, b0 = a0 + 2, b1 = a0 + 3;
                            idx.insert(idx.end(), {a0, a1, b1, a0, b1, b0});
                        }
                    auto ix = dev.create_buffer({"gpu_particle_ribbon_index", static_cast<std::uint32_t>(idx.size() * 4), rhi::BufferUsageIndex});
                    if (!ix) return std::move(ix).error();
                    st.ribbon_index = ix.value();
                    cmd.upload_buffer(st.ribbon_index, 0, {reinterpret_cast<const std::uint8_t*>(idx.data()), idx.size() * 4}, false);
                }
            }
            const bool fresh = st.instance != e.instance || st.generation != e.generation || e.time < st.time;
            if (fresh && !capture_mode_) {
                const std::vector<std::uint8_t> zeros(bytes, 0);
                cmd.upload_buffer(st.state, 0, zeros, false);
                cmd.upload_buffer(st.instances, 0, {zeros.data(), e.capacity * sizeof(ParticleInstance)}, false);
                if (st.trail_points > 0) {
                    const std::vector<std::uint8_t> ribbon_zeros(static_cast<std::size_t>(e.capacity) * (st.trail_points + 1) * 2 * sizeof(ParticleInstance), 0);
                    cmd.upload_buffer(st.ribbon, 0, ribbon_zeros, false);
                }
                st.instance = e.instance;
                st.generation = e.generation;
                st.time = e.time;
                st.next_index = e.records.empty() ? e.spawned : e.records.front().index;
            }
            if (!capture_mode_ && e.alive == 0 && !fresh) {
                // Nothing alive (on the CPU's books): skip the dispatches but keep the clock.
                st.time = std::max(st.time, e.time);
                st.next_index = e.spawned;
            } else if (!capture_mode_ && (e.time > st.time || st.next_index < e.spawned)) {
                spawns.clear();
                for (const GpuParticleSpawnRecord& r : e.records) {
                    if (r.index < st.next_index) continue;
                    if (r.time + static_cast<double>(r.particle.velocity_life.w) <= e.time) continue; // already dead
                    if (r.particle.meta[0] >= e.capacity) continue;
                    GpuParticleSpawn p = r.particle;
                    p.position_age.w = static_cast<float>(std::max(0.0, e.time - r.time));
                    spawns.push_back(p);
                }
                st.next_index = e.spawned;
                const float dt = static_cast<float>(e.time - st.time);
                st.time = e.time;
                ++st.serial;
                {
                    const auto need = std::max(1u, static_cast<std::uint32_t>(spawns.size()));
                    if (need > st.spawn_capacity || !st.spawns) {
                        if (st.spawns) dev.destroy(st.spawns);
                        st.spawn_capacity = std::max(need, std::min(e.capacity, std::max(64u, st.spawn_capacity * 2)));
                        auto b = dev.create_buffer({"gpu_particle_spawns", st.spawn_capacity * static_cast<std::uint32_t>(sizeof(GpuParticleSpawn)),
                                                    rhi::BufferUsageComputeRead});
                        if (!b) return std::move(b).error();
                        st.spawns = b.value();
                    }
                    if (!spawns.empty())
                        cmd.upload_buffer(st.spawns, 0,
                                          {reinterpret_cast<const std::uint8_t*>(spawns.data()), spawns.size() * sizeof(GpuParticleSpawn)}, true);
                    stats_.gpu_particle_spawns += static_cast<std::uint32_t>(spawns.size());
                }
                const GpuParticleParams& g = e.params;
                GpuParticleJob job{&st, static_cast<std::uint32_t>(spawns.size()), {}};
                ParticleSimUniforms& u = job.u;
                u.view_proj = view_proj;
                u.inv_view_proj = inverse(view_proj);
                u.world = g.world;
                u.view = camera_.view;
                u.gravity_drag = g.gravity_drag;
                u.turb = g.turbulence;
                u.size = g.size;
                u.color_start = g.color_start;
                u.color_end = g.color_end;
                u.flip = g.flipbook;
                u.collide = g.collision;
                u.eye_dt = Vec4(camera_.position, dt);
                u.screen = {static_cast<float>(rw), static_cast<float>(rh), proj[3].z, proj[2].z};
                std::uint32_t flags = g.world_space ? 1u : 0u;
                if (g.collide && g.world_space) flags |= 2u;
                if (g.flipbook.x * g.flipbook.y > 1.0f) flags |= 4u;
                if (g.flipbook.x * g.flipbook.y > 1.0f && g.flipbook_blend) flags |= 64u;
                if (g.size.w > 0.0f) flags |= 8u;
                if (e.material.texture) flags |= 16u;
                u.tint_min = g.tint_min;
                u.tint_max = g.tint_max;
                if (!(g.tint_min.x == g.tint_max.x && g.tint_min.y == g.tint_max.y && g.tint_min.z == g.tint_max.z && g.tint_min.w == g.tint_max.w)) flags |= 32u;
                const std::uint32_t nf = std::min<std::uint32_t>(g.field_count, 8u);
                for (std::uint32_t f = 0; f < nf; ++f) {
                    u.field_pos[f] = g.field_pos[f];
                    u.field_axis[f] = g.field_axis[f];
                    u.field_misc[f] = g.field_misc[f];
                    u.field_right[f] = g.field_right[f];
                    u.field_half[f] = g.field_half[f];
                }
                u.field_meta = {nf, 0u, 0u, 0u};
                u.meta = {0u, 0u, st.serial, flags};
                const auto fin = [](float x) { return std::isfinite(x) ? x : 0.0f; };
                u.collide.w = std::clamp(fin(g.trail_alpha_end), 0.0f, 1.0f);
                u.trail = {std::max(1e-4f, fin(g.trail.x)), std::max(0.0f, fin(g.trail.y)), std::max(0.0f, fin(g.trail.z)), std::max(0.0f, fin(g.trail.w))};
                u.trail_meta = {st.trail_points, 0u, 0u, 0u};
                u.color_keys = g.color_key;
                u.color_times = g.color_time;
                u.size_times = g.size_time;
                u.size_values = g.size_value;
                u.speed_times = g.speed_time;
                u.speed_values = g.speed_value;
                u.spin_times = g.spin_time;
                u.spin_values = g.spin_value;
                u.curve_meta = {std::min<std::uint32_t>(g.color_keys, 8u), std::min<std::uint32_t>(g.size_keys, 8u),
                                std::min<std::uint32_t>(g.speed_keys, 8u), std::min<std::uint32_t>(g.spin_keys, 8u)};
                gpu_jobs.push_back(job);
            }
            ++stats_.gpu_particle_emitters;
            st.sorted_last = false;
            if (e.alive > 0 && st.state && st.generation == e.generation && st.instance == e.instance && e.bounds.valid() && frustum.intersects(e.bounds)) {
                if (st.trail_points > 0) {
                    // Trails first, so alpha heads blend over the ribbons they lead.
                    ParticleBatch t{e.material, 0, e.capacity * st.trail_points * 6, e.bounds, 0.0f};
                    t.ribbon = true;
                    t.buffer = st.ribbon;
                    t.index = st.ribbon_index;
                    gpu_batches.push_back(t);
                    stats_.gpu_particle_trail_vertices += e.capacity * (st.trail_points + 1) * 2;
                }
                if (st.trail_points > 0 && !e.params.trail_billboards) {
                    stats_.gpu_particles += e.alive;
                    continue; // trails only
                }
                ParticleBatch b{e.material, 0, e.capacity, e.bounds, 0.0f};
                b.buffer = st.instances;
                // Alpha blending depends on order: sort the drawn slots back to front on the GPU
                // (additive blending does not). Bitonic sort over a power-of-two pair array.
                if (e.material.blend == ParticleBlend::Alpha && particle_sort_ && !capture_mode_) {
                    const std::uint32_t n = std::max(256u, std::bit_ceil(e.capacity));
                    if (st.sort_size != n || !st.sorted) {
                        for (rhi::BufferHandle* h : {&st.pairs, &st.sorted})
                            if (*h) dev.destroy(*h);
                        auto pb = dev.create_buffer({"gpu_particle_sort_pairs", n * 8u, rhi::BufferUsageStorageWrite});
                        if (!pb) return std::move(pb).error();
                        st.pairs = pb.value();
                        auto sb = dev.create_buffer({"gpu_particle_sorted", e.capacity * static_cast<std::uint32_t>(sizeof(ParticleInstance)),
                                                     rhi::BufferUsageStorageWrite | rhi::BufferUsageVertex});
                        if (!sb) return std::move(sb).error();
                        st.sorted = sb.value();
                        st.sort_size = n;
                    }
                    GpuSortJob job{&st, {}};
                    job.u.eye = Vec4(camera_.position, 1.0f);
                    job.u.meta = {0u, e.capacity, n, 0u};
                    sort_jobs.push_back(job);
                    b.buffer = st.sorted;
                    st.sorted_last = true;
                    ++stats_.gpu_particle_sorted_emitters;
                }
                gpu_batches.push_back(b);
                stats_.gpu_particles += e.alive;
            }
        }
    }
    // Drop the GPU state of emitters that stopped being submitted.
    for (auto it = gpu_particle_states_.begin(); it != gpu_particle_states_.end();) {
        if (gpu_particle_frame_ - it->second.last_frame > 300) {
            destroy_gpu_particle_state(it->second);
            it = gpu_particle_states_.erase(it);
        } else {
            ++it;
        }
    }

    stage.emplace("render.cpu.particles");
    // Particles: cull batches, order them back to front, sort alpha batches' particles back to
    // front, then upload everything as one instance stream.
    std::vector<ParticleBatch> particle_draws;
    particle_upload_.clear();
    for (ParticleBatch b : particle_batches_) {
        if (!frustum.intersects(b.bounds)) continue;
        b.distance = length(b.bounds.center() - camera_.position);
        particle_draws.push_back(b);
    }
    for (ParticleBatch b : gpu_batches) {
        b.distance = length(b.bounds.center() - camera_.position);
        particle_draws.push_back(b);
    }
    std::stable_sort(particle_draws.begin(), particle_draws.end(),
                     [](const ParticleBatch& a, const ParticleBatch& b) { return a.distance > b.distance; });
    // CPU particle budget (ADR-0109): keep whole batches from the nearest; cut the nearest batch of
    // billboards when it alone is over. GPU batches are budgeted by their emitter's capacity.
    facts_.particle_batches_in_view = 0;
    facts_.particles_in_view = 0;
    {
        std::uint64_t used = 0;
        bool kept_any = false;
        std::vector<ParticleBatch> kept;
        kept.reserve(particle_draws.size());
        for (auto it = particle_draws.rbegin(); it != particle_draws.rend(); ++it) {
            ParticleBatch b = *it;
            if (!b.buffer) {
                ++facts_.particle_batches_in_view;
                facts_.particles_in_view += b.count;
                if (used + b.count > settings_.max_particles) {
                    if (kept_any || b.ribbon || settings_.max_particles == 0) continue;
                    b.count = settings_.max_particles; // nearest batch alone is over: draw part of it
                }
                used += b.count;
                kept_any = true;
            }
            kept.push_back(b);
        }
        particle_draws.assign(kept.rbegin(), kept.rend());
    }
    {
        const Vec3 fwd = camera_.forward();
        std::vector<std::pair<float, std::uint32_t>> order;
        for (ParticleBatch& b : particle_draws) {
            if (b.buffer) continue; // GPU particles: drawn straight from their instance buffer
            const auto first = static_cast<std::uint32_t>(particle_upload_.size());
            if (b.ribbon) {
                // Strip order is the triangle order; batches are still ordered back to front.
                particle_upload_.insert(particle_upload_.end(), particles_.begin() + b.offset, particles_.begin() + b.offset + b.count);
            } else if (b.material.blend == ParticleBlend::Alpha) {
                order.clear();
                for (std::uint32_t i = 0; i < b.count; ++i) {
                    const Vec4& p = particles_[b.offset + i].position_size;
                    order.emplace_back(dot(Vec3{p.x, p.y, p.z} - camera_.position, fwd), b.offset + i);
                }
                std::sort(order.begin(), order.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
                for (const auto& o : order) particle_upload_.push_back(particles_[o.second]);
            } else {
                particle_upload_.insert(particle_upload_.end(), particles_.begin() + b.offset, particles_.begin() + b.offset + b.count);
            }
            b.offset = first;
        }
    }
    stats_.particle_batches = static_cast<std::uint32_t>(particle_draws.size());
    stage.emplace("render.cpu.decals_water");
    // Decals: frustum cull the boxes, keep the nearest kMaxDecals, draw by sort order then distance.
    std::vector<const Decal*> decal_draws;
    {
        static const Aabb kUnit{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
        std::vector<std::pair<float, const Decal*>> candidates;
        for (const Decal& d : decals_) {
            const Aabb world = kUnit.transformed(d.transform);
            if (!world.valid() || !frustum.intersects(world)) continue;
            candidates.emplace_back(length(world.center() - camera_.position), &d);
        }
        facts_.decals_in_view = static_cast<std::uint32_t>(candidates.size());
        const std::size_t max_decals = settings_.max_decals;
        if (candidates.size() > max_decals) {
            std::nth_element(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(max_decals), candidates.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
            candidates.resize(max_decals);
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            if (a.second->sort_order != b.second->sort_order) return a.second->sort_order < b.second->sort_order;
            return a.first > b.first;
        });
        for (const auto& c : candidates) decal_draws.push_back(c.second);
    }
    stats_.decals = static_cast<std::uint32_t>(decal_draws.size());
    // Water: cull by the displaced bounds, keep the nearest kMaxWaterSurfaces, draw far to near.
    std::vector<const WaterSurface*> water_draws;
    {
        std::vector<std::pair<float, const WaterSurface*>> candidates;
        for (const WaterSurface& w : waters_) {
            const Aabb box = water_bounds(w);
            if (!frustum.intersects(box)) continue;
            candidates.emplace_back(distance_to(box, camera_.position), &w);
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        facts_.water_in_view = static_cast<std::uint32_t>(candidates.size());
        if (candidates.size() > settings_.max_water_surfaces) candidates.resize(settings_.max_water_surfaces);
        for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) water_draws.push_back(it->second);
    }
    stats_.water_surfaces = static_cast<std::uint32_t>(water_draws.size());
    // FFT ocean tiles (ADR-0261): each drawn spectrum surface gets a slot; a tile already uploaded
    // (same evaluation) is not uploaded again. Mips are box-filtered on the CPU (the tile wraps).
    std::vector<int> water_ocean_slot(water_draws.size(), -1);
    stats_.ocean_surfaces = 0;
    stats_.ocean_uploads = 0;
    for (std::size_t i = 0; i < water_draws.size(); ++i) {
        const ocean::Field* field = water_draws[i]->ocean.get();
        if (!field) continue;
        const auto slot = static_cast<std::size_t>(stats_.ocean_surfaces++);
        water_ocean_slot[i] = static_cast<int>(slot);
        if (ocean_textures_.size() <= slot) ocean_textures_.resize(slot + 1);
        OceanTexture& ot = ocean_textures_[slot];
        if (ot.n == field->n && ot.revision == field->revision && ot.displacement) continue;
        const std::uint32_t n = field->n;
        const auto mips = static_cast<std::uint32_t>(std::bit_width(n));
        if (ot.n != n || !ot.displacement) {
            for (auto tex : {ot.displacement, ot.normal})
                if (tex) dev.destroy(tex);
            ot = {};
            for (int k = 0; k < 2; ++k) {
                rhi::TextureDesc d;
                d.name = k == 0 ? "ocean_displacement" : "ocean_normal";
                d.format = rhi::Format::RGBA16_FLOAT;
                d.width = d.height = n;
                d.mip_levels = mips;
                d.usage = rhi::TextureUsageSampled;
                auto t = dev.create_texture(d);
                if (!t) return std::move(t).error();
                (k == 0 ? ot.displacement : ot.normal) = t.value();
            }
            ot.n = n;
        }
        for (int k = 0; k < 2; ++k) {
            std::vector<Vec4> level = k == 0 ? field->displacement : field->normal;
            std::uint32_t size = n;
            std::vector<std::uint16_t> half;
            for (std::uint32_t mip = 0; mip < mips; ++mip) {
                half.resize(static_cast<std::size_t>(size) * size * 4);
                for (std::size_t t = 0; t < level.size(); ++t) {
                    half[t * 4 + 0] = float_to_half(level[t].x);
                    half[t * 4 + 1] = float_to_half(level[t].y);
                    half[t * 4 + 2] = float_to_half(level[t].z);
                    half[t * 4 + 3] = float_to_half(level[t].w);
                }
                cmd.upload_texture(k == 0 ? ot.displacement : ot.normal,
                                   {reinterpret_cast<const std::uint8_t*>(half.data()), half.size() * sizeof(std::uint16_t)}, mip);
                if (size == 1) break;
                const std::uint32_t next = size / 2;
                std::vector<Vec4> down(static_cast<std::size_t>(next) * next);
                for (std::uint32_t y = 0; y < next; ++y)
                    for (std::uint32_t x = 0; x < next; ++x) {
                        const Vec4 a = level[(2 * y) * size + 2 * x], b = level[(2 * y) * size + 2 * x + 1];
                        const Vec4 c = level[(2 * y + 1) * size + 2 * x], e = level[(2 * y + 1) * size + 2 * x + 1];
                        down[static_cast<std::size_t>(y) * next + x] = {(a.x + b.x + c.x + e.x) * 0.25f, (a.y + b.y + c.y + e.y) * 0.25f,
                                                                        (a.z + b.z + c.z + e.z) * 0.25f, (a.w + b.w + c.w + e.w) * 0.25f};
                    }
                level = std::move(down);
                size = next;
            }
        }
        ot.revision = field->revision;
        ++stats_.ocean_uploads;
    }
    stats_.particles = 0;
    stats_.ribbon_vertices = 0;
    for (const ParticleBatch& b : particle_draws)
        if (!b.buffer) (b.ribbon ? stats_.ribbon_vertices : stats_.particles) += b.count;
    stats_.particles += stats_.gpu_particles;
    if (!particle_upload_.empty()) {
        const auto needed = static_cast<std::uint32_t>(particle_upload_.size());
        if (needed > particle_capacity_) {
            if (particle_buffer_) dev.destroy(particle_buffer_);
            particle_capacity_ = std::max(needed, particle_capacity_ * 2);
            auto b = dev.create_buffer({"particles", particle_capacity_ * static_cast<std::uint32_t>(sizeof(ParticleInstance)),
                                        rhi::BufferUsageVertex});
            if (!b) return std::move(b).error();
            particle_buffer_ = b.value();
        }
        cmd.upload_buffer(particle_buffer_, 0,
                          {reinterpret_cast<const std::uint8_t*>(particle_upload_.data()),
                           particle_upload_.size() * sizeof(ParticleInstance)},
                          true);
    }

    const bool ssao = S.ssao && env_.ao_intensity > 0.0f && env_.ao_radius > 0.0f;
    // Sun contact shadows (ADR-0183) share the SSAO pass and its target (green channel).
    const bool contact_shadows = S.contact_shadows && std::isfinite(env_.contact_shadow_length) &&
                                 env_.contact_shadow_length > 0.0f && sun_.intensity > 0.0f;
    const bool local_contacts = contact_local_count > 0; // ADR-1501
    const bool screen_occlusion = ssao || contact_shadows || local_contacts;
    const bool user_prepass = S.depth_prepass || screen_occlusion;
    const bool bloom = S.bloom && env_.bloom_intensity > 0.0f;
    const bool auto_exposure = S.auto_exposure && env_.auto_exposure;
    const bool linear_out = env_.linear_output || capture_mode_;
    const bool fxaa = S.fxaa && !linear_out && !taa; // captures keep float precision
    facts_.ao_requested = env_.ao_intensity > 0.0f && env_.ao_radius > 0.0f;
    facts_.ssao = ssao;
    facts_.contact_shadows_requested = env_.contact_shadow_length > 0.0f;
    facts_.contact_shadows = contact_shadows;
    facts_.bloom_requested = env_.bloom_intensity > 0.0f;
    facts_.bloom = bloom;
    facts_.auto_exposure_requested = env_.auto_exposure;
    facts_.auto_exposure = auto_exposure;
    facts_.linear_output = linear_out;
    if (hdr_readback_) hdr_readback_valid_ = false;
    facts_.fxaa = fxaa;
    if (auto_exposure) GAMUT_TRY_STATUS(ensure_exposure_textures());

    const std::uint32_t atlas_tiles = cascade_count_ > 1 ? 2u : 1u;
    const std::uint32_t atlas_size = shadow_res * atlas_tiles;

    LightingUniforms lighting{};
    lighting.camera_pos = Vec4(camera_.position, contact_shadows ? 2.0f : (ssao || local_contacts ? 1.0f : 0.0f));
    // ADR-1501: kept light index + 1 whose contact shadow is in the occlusion target's blue (x) and
    // alpha (y) channels; 0 = none.
    for (std::uint32_t c = 0; c < contact_local_count; ++c)
        lighting.local_contact[static_cast<int>(c)] = static_cast<float>(contact_locals[c].light + 1);
    lighting.camera_forward = Vec4(camera_.forward(), texture_mip_bias);
    lighting.sun_dir = Vec4(normalize(sun_.direction), shadows ? 1.0f : 0.0f);
    lighting.sun_color = rgb(sun_.color, sun_.intensity);
    stats_.sun_cookie = false;
    if (sun_.cookie != 0 && sun_.intensity > 0.0f) {
        if (const auto it = cookie_slots_.find(sun_.cookie); it != cookie_slots_.end()) {
            const Vec3 d = normalize(sun_.direction);
            Vec3 right = sun_.cookie_right - d * dot(sun_.cookie_right, d);
            if (!(length(right) >= 1e-4f)) {
                Vec3 t, b;
                duff_basis(d, t, b);
                right = t;
            }
            const float size = std::isfinite(sun_.cookie_size) ? std::clamp(sun_.cookie_size, 0.01f, 1.0e5f) : 10.0f;
            const auto fin = [](float v) { return std::isfinite(v) ? v : 0.0f; };
            lighting.sun_cookie = {static_cast<float>(it->second.slot + 1), 1.0f / size, fin(sun_.cookie_offset_x),
                                   fin(sun_.cookie_offset_y)};
            lighting.sun_cookie_right = Vec4(normalize(right), 0.0f);
            stats_.sun_cookie = true;
        } else {
            ++stats_.missing_cookies;
        }
    }
    lighting.sky_color = rgb(env_.sky_zenith, env_.ambient_intensity, env_.exposure);
    lighting.horizon_color = rgb(env_.sky_horizon, env_.ambient_intensity);
    lighting.ground_color = rgb(env_.ground, env_.ambient_intensity, static_cast<float>(local_lights.size()));
    // ADR-0199: opaque glossy surfaces trace reflections against last frame's TAA-resolved colour
    // and linear depth history (without TAA, the ADR-0250 capture pass writes it). Needs a
    // perspective camera (clip w is the stored linear depth) and a backend with the two spare
    // texture units (not GLES).
    const std::uint32_t hist = history_index_;
    {
        using O = RenderPathFacts::OpaqueSsr;
        O state = O::Active;
        if (!S.screen_space_reflections || S.ssr_max_roughness <= 0.0f) state = O::Disabled;
        else if (dev.capabilities().backend == rhi::Backend::GLES) state = O::Backend;
        else if (!(proj_unjittered[2].w < 0.0f) || depth_history_format_ == rhi::Format::RGBA8_UNORM) state = O::Projection;
        else if (!taa && !ssr_capture) state = O::NeedsTaa; // capture mode or a debug view (ADR-0250)
        else if (!history_valid_ || !history_[hist] || !depth_history_[hist]) state = O::NoHistory;
        facts_.opaque_ssr = state;
        stats_.opaque_ssr = state == O::Active;
        if (state == O::Active) {
            lighting.ssr_prev_vp = prev_view_proj_;
            // TAA averages the per-pixel ray jitter over frames, so half the steps suffice. Without TAA
            // (ADR-0250) the trace takes every step and keeps one noise pattern: a pattern that changed
            // each frame would shimmer, and nothing would average it.
            const std::uint32_t steps = taa ? std::max(S.ssr_steps / 2u, 8u) : S.ssr_steps;
            lighting.ssr_params = {static_cast<float>(steps), S.ssr_max_distance, S.ssr_thickness, S.ssr_max_roughness};
            lighting.ssr_frame = {taa ? static_cast<float>(frame_index_ % 64u) : 0.0f, 1.0f, 0.0f, 0.0f};
        }
        // ADR-0564: screen-space GI reads the same history, but only with TAA, which averages its
        // per-frame noise (the ADR-0250 capture keeps one pattern, which would stay as a dither).
        O gi = O::Active;
        if (!S.screen_space_gi || !(S.ssgi_intensity > 0.0f)) gi = O::Disabled;
        else if (dev.capabilities().backend == rhi::Backend::GLES) gi = O::Backend;
        else if (!(proj_unjittered[2].w < 0.0f) || depth_history_format_ == rhi::Format::RGBA8_UNORM) gi = O::Projection;
        else if (!taa) gi = O::NeedsTaa;
        else if (!history_valid_ || history_is_capture_ || !history_[hist] || !depth_history_[hist]) gi = O::NoHistory;
        facts_.ssgi = gi;
        stats_.ssgi = gi == O::Active;
        if (gi == O::Active) {
            lighting.ssr_prev_vp = prev_view_proj_;
            lighting.ssr_frame = {static_cast<float>(frame_index_ % 64u), 1.0f, 0.0f, 0.0f};
            lighting.ssgi_params = {static_cast<float>(S.ssgi_rays), S.ssgi_distance, S.ssgi_intensity, S.ssgi_thickness};
        }
    }
    lighting.ssr_frame.z = reversed_z_ ? 1.0f : 0.0f; // ADR-1652: strands compare against reversed depth
    if (!capture_mode_ && S.debug_view != DebugView::Overdraw) lighting.view_params.x = static_cast<float>(S.debug_view);
    // ADR-0988: strands keep only their fully covered fragments here; the rest are blended. Weight
    // falls by half for every 4 mm behind the nearest strand, so the outer layer of a groom sets
    // its colour and the hair behind it shows only where the front is sparse.
    lighting.view_params.y = hair_blend_active_ ? 1.0f : 0.0f;
    lighting.view_params.z = 1.0f / 0.004f;
    lighting.view_params.w = S.texel_density_target; // ADR-1061
    lighting.cluster_grid = {static_cast<float>(clusters.grid.tiles_x), static_cast<float>(clusters.grid.tiles_y),
                             static_cast<float>(clusters.grid.slices), static_cast<float>(clusters.grid.max_lights_per_cluster)};
    lighting.cluster_depth = {clusters.z_near, static_cast<float>(clusters.grid.slices) / std::log(clusters.z_far / clusters.z_near), 0, 0};
    lighting.shadow_params = {1.0f / static_cast<float>(atlas_size), 0.0004f, kShadowNormalBiasTexels,
                              static_cast<float>(cascade_count_)};
    // w: the lightmap alpha is a shadowmask for this sun (ADR-0131).
    const bool shadowmask = env_.lightmap && sun_.shadows && sun_.intensity > 0.0f &&
                            math::length(env_.lightmap_shadowmask_direction) > 0.5f &&
                            math::dot(normalize(env_.lightmap_shadowmask_direction), normalize(sun_.direction)) > 0.99985f;
    lighting.cascade_params = {S.soft_shadows ? (S.fast_soft_shadows ? 2.0f : 1.0f) : 0.0f,
                               1.0f / static_cast<float>(atlas_tiles), kCascadeTransition, shadowmask ? 1.0f : 0.0f};
    lighting.cascade_splits = {cascade_splits_[0], cascade_splits_[1], cascade_splits_[2], cascade_splits_[3]};
    lighting.cascade_texel = {cascade_texel_[0], cascade_texel_[1], cascade_texel_[2], cascade_texel_[3]};
    {
        lighting.screen = inv_size(rw, rh, shader_time_, hdr_quant); // shader_time_ set before the motion stage
        const float ai = env_.ambient_intensity;
        lighting.fog_color = {env_.fog_color.r * ai, env_.fog_color.g * ai, env_.fog_color.b * ai,
                              static_cast<float>(env_.fog_mode)};
        const float start = std::max(env_.fog_start, 0.0f);
        lighting.fog_params = {start, std::max(env_.fog_end, start + 0.001f), std::max(env_.fog_density, 0.0f),
                               std::clamp(env_.fog_max_opacity, 0.0f, 1.0f)};
        lighting.coverage_color = {env_.coverage_color.r, env_.coverage_color.g, env_.coverage_color.b,
                                   std::clamp(env_.coverage_amount, 0.0f, 1.0f)};
        lighting.coverage_params = {std::clamp(env_.coverage_roughness, 0.045f, 1.0f), std::clamp(env_.coverage_slope, -1.0f, 1.0f),
                                    std::max(env_.coverage_sharpness, 0.01f), 0.0f};
    }
    const EnvironmentMap* env_map = env_.environment_map;
    const float env_intensity = std::isfinite(env_.environment_intensity) ? std::max(env_.environment_intensity, 0.0f) : 1.0f;
    const float env_rotation = std::isfinite(env_.environment_rotation) ? env_.environment_rotation : 0.0f;
    if (env_map && env_map->cube()) {
        lighting.env_params = {1.0f, static_cast<float>(env_map->mip_count() - 1), env_intensity, env_rotation};
        for (std::size_t i = 0; i < 9; ++i) lighting.env_sh[i] = Vec4(env_map->sh().coefficients[i] * env_intensity, 0.0f);
    }
    // Sky-coloured fog (ADR-0239): fog_color tints the blurred environment along each view ray
    // (scaled by environment_intensity instead of ambient_intensity), so fogged geometry fades into
    // the sky behind it. pbr.frag reads it as mode + 4; particles, rain and water keep a plain
    // colour, the sky's average horizon radiance times the tint.
    Vec4 plain_fog = lighting.fog_color;
    if (env_.fog_from_environment && env_.fog_mode != FogMode::None && env_map && env_map->cube()) {
        const auto& sh = env_map->sh();
        Vec3 horizon{0, 0, 0};
        for (const Vec3 d : {Vec3{1, 0, 0}, Vec3{-1, 0, 0}, Vec3{0, 0, 1}, Vec3{0, 0, -1}}) horizon = horizon + sh.diffuse(d);
        horizon = horizon * (0.25f * env_intensity); // SH diffuse is already radiance (divided by pi)
        const Color& t = env_.fog_color;
        lighting.fog_color = {t.r * env_intensity, t.g * env_intensity, t.b * env_intensity, static_cast<float>(env_.fog_mode) + 4.0f};
        plain_fog = {t.r * horizon.x, t.g * horizon.y, t.b * horizon.z, static_cast<float>(env_.fog_mode)};
    }
    for (std::uint32_t c = 0; c < 4; ++c) lighting.cascade_vp[c] = cascade_vp_[c];
    // ADR-0986 layers: 1 cm, 1-4 cm and the rest behind the first hair (filling over 8 cm); a fibre
    // crossing passes exp(-0.7) of the light (the hair shading's dual scattering adds back the
    // forward-scattered share).
    lighting.hair_vp = hair_vp;
    lighting.hair_opacity = {hair_dom ? 1.0f : 0.0f, hair_range, 0.01f, 0.04f};
    lighting.hair_layers = {0.08f, std::max(0.002f, 2.0f * hair_texel), 0.7f, 1.0f / static_cast<float>(hair_res)};
    // ADR-1928: local hair tiles are the local shadow tiles' grid in a hair_res square.
    const std::uint32_t hair_tile = local_tiles_per_row ? std::max(hair_res / local_tiles_per_row, 1u) : hair_res;
    lighting.hair_local = {hair_local ? 1.0f : 0.0f, hair_local ? 0.5f : 1.0f, 0.0f,
                           static_cast<float>(S.local_shadow_tile) / static_cast<float>(hair_tile)};
    const bool volume_allowed = volume_baked_ ? S.baked_probes : S.irradiance_volumes;
    const IrradianceVolume* gi = volume_allowed && volume_ && volume_->texture() && volume_->valid_count() > 0 ? volume_ : nullptr;
    stats_.irradiance_probes = gi ? gi->valid_count() : 0;
    facts_.irradiance_available = volume_ && volume_->texture() && volume_->valid_count() > 0;
    facts_.irradiance = gi != nullptr;
    facts_.irradiance_probes = stats_.irradiance_probes;
    facts_.irradiance_baked = volume_baked_;
    if (gi) {
        const IrradianceGrid& g = gi->grid();
        lighting.gi_min = Vec4(g.bounds.min, S.probe_sh_bands <= 1 ? 2.0f : 1.0f); // 2: L1 only (ADR-0138)
        lighting.gi_max = Vec4(g.bounds.max, volume_intensity_);
        lighting.gi_counts = {static_cast<float>(g.counts[0]), static_cast<float>(g.counts[1]), static_cast<float>(g.counts[2]),
                              volume_normal_offset_};
    }
    const rhi::TextureHandle gi_tex = gi ? gi->texture() : ctx_.black();
    const bool local_shadows = !local_views.empty();
    if (local_shadows)
        lighting.local_shadow = {1.0f / static_cast<float>(S.local_shadow_atlas), static_cast<float>(local_tiles_per_row),
                                 static_cast<float>(stats_.point_lights), 1.0f};

    stage.emplace("render.cpu.fog_setup");
    // Volumetric fog (ADR-0098): froxel grid setup; the passes run after the blended geometry.
    struct FogUniforms {
        Mat4 inv_view_proj, prev_view_proj;
        Mat4 cascade_vp[4];
        Vec4 camera_pos, camera_forward, prev_camera_pos, prev_camera_forward, grid;
        Vec4 sun_dir, sun_color, ambient, albedo, height_fog;
        Vec4 shadow_params, cascade_params, cascade_splits, cluster_grid, cluster_depth, local_shadow;
        Vec4 noise, media; // ADR-0186: noise offset (xyz) and frequency (w); amount, shadow steps/distance/strength
        Vec4 volumes[kMaxFogVolumes * 5];
    };
    static_assert(sizeof(FogUniforms) == 1312);
    struct FogApplyUniforms {
        Vec4 proj, screen, grid;
    };
    const VolumetricFog& vf = env_.volumetric_fog;
    const bool fog = S.volumetric_fog && vf.enabled && !capture_mode_ && dev.capabilities().compute && std::isfinite(vf.density) &&
                     (vf.density > 0.0f || !fog_volumes_.empty()) && ensure_fog_pipelines();
    facts_.fog_requested = vf.enabled && std::isfinite(vf.density) && (vf.density > 0.0f || !fog_volumes_.empty());
    facts_.fog = fog;
    FogUniforms fog_u{};
    FogApplyUniforms fog_apply_u{};
    std::array<std::uint32_t, 3> fog_dims{};
    float fog_far = 0.0f;
    const std::uint32_t fog_cur = fog_index_, fog_prev = fog_index_ ^ 1u;
    if (fog) {
        const std::uint32_t tile = S.volumetric_fog_tile;
        fog_dims = {std::clamp((rw + tile - 1) / tile, 1u, 160u), std::clamp((rh + tile - 1) / tile, 1u, 90u), S.volumetric_fog_slices};
        fog_far = std::min(std::isfinite(vf.distance) ? std::clamp(vf.distance, 8.0f, 1000.0f) : 80.0f, std::max(camera_.z_far, 1.0f));
        const std::uint32_t bytes = fog_dims[0] * fog_dims[1] * fog_dims[2] * static_cast<std::uint32_t>(sizeof(Vec4));
        GAMUT_TRY_STATUS(ensure_buffer(fog_froxels_[0], fog_froxel_capacity_[0], bytes,
                                        rhi::BufferUsageStorageWrite | rhi::BufferUsageComputeRead, "fog_froxels_a"));
        GAMUT_TRY_STATUS(ensure_buffer(fog_froxels_[1], fog_froxel_capacity_[1], bytes,
                                        rhi::BufferUsageStorageWrite | rhi::BufferUsageComputeRead, "fog_froxels_b"));
        GAMUT_TRY_STATUS(ensure_buffer(fog_integrated_, fog_integrated_capacity_, bytes,
                                        rhi::BufferUsageStorageWrite | rhi::BufferUsageComputeRead | rhi::BufferUsageStorageRead,
                                        "fog_integrated"));
        if (fog_dims != fog_dims_ || fog_far != fog_far_) fog_history_valid_ = false;
        const float temporal = std::isfinite(vf.temporal) ? std::clamp(vf.temporal, 0.0f, 0.98f) : 0.9f;
        const bool history = fog_history_valid_ && temporal > 0.0f;
        // R1 low-discrepancy sequence over the slice depth; the centre without temporal blending.
        const float jitter_z =
            temporal > 0.0f ? static_cast<float>(std::fmod(0.5 + static_cast<double>(fog_frame_) * 0.6180339887498949, 1.0)) : 0.5f;
        fog_u.inv_view_proj = inverse(view_proj_unjittered);
        fog_u.prev_view_proj = fog_prev_view_proj_;
        for (std::uint32_t c = 0; c < 4; ++c) fog_u.cascade_vp[c] = cascade_vp_[c];
        fog_u.camera_pos = Vec4(camera_.position, fog_far);
        fog_u.camera_forward = Vec4(camera_.forward(), jitter_z);
        fog_u.prev_camera_pos = Vec4(fog_prev_position_, history ? 1.0f : 0.0f);
        fog_u.prev_camera_forward = Vec4(fog_prev_forward_, temporal);
        const auto finite_or = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
        fog_u.sun_dir = lighting.sun_dir;
        fog_u.sun_color = sun_.intensity > 0.0f ? rgb(sun_.color, sun_.intensity * std::max(finite_or(vf.sun_intensity, 1.0f), 0.0f))
                                                : Vec4{};
        // Mean sky radiance (the isotropic phase function integrates a uniform sky to its radiance).
        Vec3 ambient{};
        if (env_map && env_map->cube()) ambient = env_map->sh().coefficients[0] * (env_intensity * 0.2820948f);
        else {
            const Color& z = env_.sky_zenith;
            const Color& h = env_.sky_horizon;
            const Color& g = env_.ground;
            ambient = Vec3{z.r + 2.0f * h.r + g.r, z.g + 2.0f * h.g + g.g, z.b + 2.0f * h.b + g.b} * (0.25f * env_.ambient_intensity);
        }
        ambient = ambient * std::max(finite_or(vf.ambient_intensity, 1.0f), 0.0f);
        fog_u.ambient = Vec4(ambient, std::max(finite_or(vf.local_light_intensity, 1.0f), 0.0f));
        fog_u.albedo = {std::clamp(finite_or(vf.albedo.r, 1.0f), 0.0f, 1.0f), std::clamp(finite_or(vf.albedo.g, 1.0f), 0.0f, 1.0f),
                        std::clamp(finite_or(vf.albedo.b, 1.0f), 0.0f, 1.0f), std::clamp(finite_or(vf.anisotropy, 0.0f), -0.95f, 0.95f)};
        fog_u.height_fog = {std::max(vf.density, 0.0f), std::max(finite_or(vf.height_falloff, 0.0f), 0.0f), finite_or(vf.height, 0.0f),
                            static_cast<float>(local_lights.size())};
        fog_u.shadow_params = lighting.shadow_params;
        fog_u.cascade_params = lighting.cascade_params;
        fog_u.cascade_splits = lighting.cascade_splits;
        fog_u.cluster_grid = lighting.cluster_grid;
        fog_u.cluster_depth = lighting.cluster_depth;
        fog_u.local_shadow = lighting.local_shadow;
        // Heterogeneous media and self-shadowing (ADR-0186). The noise drifts with the wind over
        // the shader clock (wrapped at an hour, like surface shader time).
        {
            const float amount = std::clamp(finite_or(vf.noise, 0.0f), 0.0f, 1.0f);
            const float scale = std::clamp(finite_or(vf.noise_scale, 6.0f), 0.25f, 1000.0f);
            const Vec3 wind{finite_or(vf.wind.x, 0.0f), finite_or(vf.wind.y, 0.0f), finite_or(vf.wind.z, 0.0f)};
            const Vec3 drift = wind * shader_time_;
            fog_u.noise = {drift.x, drift.y, drift.z, 1.0f / scale};
            const float strength = std::clamp(finite_or(vf.self_shadow, 0.0f), 0.0f, 4.0f);
            const std::uint32_t steps = strength > 0.0f && sun_.intensity > 0.0f ? S.volumetric_fog_shadow_steps : 0u;
            fog_u.media = {amount, static_cast<float>(steps), std::clamp(finite_or(vf.self_shadow_distance, 16.0f), 1.0f, 200.0f),
                           strength};
            facts_.fog_noise = amount > 0.0f;
            facts_.fog_self_shadow = steps > 0;
        }
        // Fog volumes inside the view frustum, nearest first.
        std::vector<std::pair<float, const FogVolume*>> vols;
        {
            static const Aabb kUnit{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
            for (const FogVolume& v : fog_volumes_) {
                const Aabb world = kUnit.transformed(v.transform);
                if (!world.valid() || !frustum.intersects(world)) continue;
                vols.emplace_back(length(world.center() - camera_.position), &v);
            }
            std::stable_sort(vols.begin(), vols.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        }
        std::uint32_t nvol = 0;
        for (const auto& [dist, v] : vols) {
            if (nvol == kMaxFogVolumes) break;
            const Mat4 inv = inverse(v->transform);
            bool ok = true;
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 3; ++r) ok = ok && std::isfinite(inv[c][r]);
            if (!ok) continue;
            Vec4* out = &fog_u.volumes[nvol * 5];
            for (int r = 0; r < 3; ++r) out[r] = {inv[0][r], inv[1][r], inv[2][r], inv[3][r]};
            out[3] = {std::clamp(finite_or(v->albedo.r, 1.0f), 0.0f, 1.0f), std::clamp(finite_or(v->albedo.g, 1.0f), 0.0f, 1.0f),
                      std::clamp(finite_or(v->albedo.b, 1.0f), 0.0f, 1.0f), v->density};
            out[4] = {std::clamp(finite_or(v->edge_fade, 0.1f), 0.0f, 0.5f), 0.0f, 0.0f, 0.0f};
            ++nvol;
        }
        fog_u.grid = {static_cast<float>(fog_dims[0]), static_cast<float>(fog_dims[1]), static_cast<float>(fog_dims[2]),
                      static_cast<float>(nvol)};
        fog_apply_u.proj = {proj[3].z, proj[2].z, 0.0f, 0.0f};
        fog_apply_u.screen = inv_size(rw, rh);
        fog_apply_u.grid = {fog_u.grid.x, fog_u.grid.y, fog_u.grid.z, fog_far};
        stats_.volumetric_fog = true;
        stats_.fog_froxels_x = fog_dims[0];
        stats_.fog_froxels_y = fog_dims[1];
        stats_.fog_slices = fog_dims[2];
        stats_.fog_volumes = nvol;
        // Blended geometry, particles and precipitation are drawn after the fog composite and
        // fetch the grid at their own depth (ADR-0119).
        lighting.volumetric = fog_apply_u.grid;
    }
    // Fragment storage buffer for that lookup; a bound placeholder when fog is off (never read).
    const auto fog_grid_buffer = [this, fog] { return fog ? fog_integrated_ : light_buffer_; };

    // Volumetric clouds (ADR-0111): layer setup; the passes run after the blended geometry,
    // before the volumetric fog is composited over everything.
    struct CloudUniforms {
        Mat4 inv_view_proj;
        Vec4 camera, sun_dir, sun_color, ambient, layer, noise, wind, screen;
    };
    struct CloudApplyUniforms {
        Mat4 inv_view_proj;
        Vec4 camera, layer, screen;
    };
    // Average sky radiance (DC term of the environment, or the analytic gradient).
    const auto sky_ambient = [&]() {
        if (env_map && env_map->cube()) return env_map->sh().coefficients[0] * (env_intensity * 0.2820948f);
        const Color& z = env_.sky_zenith;
        const Color& h = env_.sky_horizon;
        const Color& g = env_.ground;
        return Vec3{z.r + 2.0f * h.r + g.r, z.g + 2.0f * h.g + g.g, z.b + 2.0f * h.b + g.b} * (0.25f * env_.ambient_intensity);
    };
    const VolumetricClouds& vc = env_.clouds;
    const bool clouds_valid = vc.enabled && std::isfinite(vc.coverage) && vc.coverage > 0.0f && std::isfinite(vc.density) &&
                              vc.density > 0.0f && std::isfinite(vc.bottom) && std::isfinite(vc.top) && vc.top > vc.bottom;
    facts_.clouds_requested = clouds_valid;
    CloudUniforms cloud_u{};
    CloudApplyUniforms cloud_apply_u{};
    std::uint32_t cloud_w = 0, cloud_h = 0;
    rhi::PipelineHandle cloud_march_pl{}, cloud_apply_pl{};
    if (clouds_valid && S.volumetric_clouds && !capture_mode_ && !clouds_failed_) {
        auto march = post_pipeline(depth_reader("clouds.frag").c_str(), rhi::Format::RGBA16_FLOAT);
        auto apply = march ? post_pipeline(depth_reader("clouds_apply.frag").c_str(), hdr_format_, rhi::BlendMode::PremultipliedAlpha)
                           : Result<rhi::PipelineHandle>(march.error());
        if (!apply) {
            GAMUT_LOG_WARN("render", "volumetric clouds disabled: {}", apply.error().message);
            clouds_failed_ = true;
        } else {
            cloud_march_pl = march.value();
            cloud_apply_pl = apply.value();
        }
    }
    const bool clouds = cloud_apply_pl.valid();
    facts_.clouds = clouds;
    if (clouds) {
        const auto finite_or = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
        cloud_w = std::max(1u, (rw + S.cloud_downsample - 1) / S.cloud_downsample);
        cloud_h = std::max(1u, (rh + S.cloud_downsample - 1) / S.cloud_downsample);
        const Mat4 inv_vp = inverse(view_proj);
        const float max_dist = std::clamp(finite_or(vc.distance, 30000.0f), 100.0f, 200000.0f);
        cloud_u.inv_view_proj = inv_vp;
        cloud_u.camera = Vec4(camera_.position, max_dist);
        cloud_u.sun_dir = Vec4(-normalize(sun_.direction), std::clamp(finite_or(vc.anisotropy, 0.6f), 0.0f, 0.95f));
        const float sun_mul = std::max(finite_or(vc.sun_intensity, 1.0f), 0.0f);
        cloud_u.sun_color = sun_.intensity > 0.0f ? rgb(sun_.color, sun_.intensity * sun_mul, static_cast<float>(S.cloud_light_steps))
                                                  : Vec4{0, 0, 0, static_cast<float>(S.cloud_light_steps)};
        const Vec3 ambient = sky_ambient() * std::max(finite_or(vc.ambient_intensity, 1.0f), 0.0f);
        cloud_u.ambient = Vec4(ambient, static_cast<float>(S.cloud_steps));
        cloud_u.layer = {vc.bottom, vc.top, std::clamp(vc.coverage, 0.0f, 1.0f), std::min(vc.density, 10.0f)};
        const float shape = std::clamp(finite_or(vc.shape_size, 4000.0f), 10.0f, 1e6f);
        const float detail = std::clamp(finite_or(vc.detail_size, 600.0f), 1.0f, 1e6f);
        cloud_u.noise = {1.0f / shape, 1.0f / detail, std::clamp(finite_or(vc.detail, 0.35f), 0.0f, 1.0f),
                         taa ? static_cast<float>(cloud_frame_ % 64u) : 0.0f};
        // Wind drift; wrapped every 200 km so the offset keeps float precision.
        const double t = time_ ? *time_ : std::chrono::duration<double>(std::chrono::steady_clock::now() - render_epoch()).count();
        const auto drift = [&](float w) {
            return static_cast<float>(std::fmod(static_cast<double>(std::isfinite(w) ? w : 0.0f) * std::max(t, 0.0), 200000.0));
        };
        cloud_u.wind = {-drift(vc.wind.x), -drift(vc.wind.y), -drift(vc.wind.z), 0.0f};
        cloud_u.screen = {1.0f / static_cast<float>(cloud_w), 1.0f / static_cast<float>(cloud_h),
                          0.25f / static_cast<float>(cloud_w), 0.25f / static_cast<float>(cloud_h)};
        const float shadow = std::clamp(finite_or(vc.shadow_strength, 1.0f), 0.0f, 1.0f);
        if (shadow > 0.0f) {
            lighting.cloud_layer = cloud_u.layer;
            lighting.cloud_shadow = {cloud_u.noise.x, shadow, 1.0f, 0.0f};
            lighting.cloud_wind = cloud_u.wind;
            stats_.cloud_shadows = true;
        }
        cloud_apply_u.inv_view_proj = inv_vp;
        cloud_apply_u.camera = Vec4(camera_.position, 0.0f);
        cloud_apply_u.layer = {vc.bottom, vc.top, 0.0f, 0.0f};
        cloud_apply_u.screen = inv_size(rw, rh);
        stats_.volumetric_clouds = true;
        stats_.cloud_width = cloud_w;
        stats_.cloud_height = cloud_h;
        stats_.cloud_steps = S.cloud_steps;
        facts_.cloud_width = cloud_w;
        facts_.cloud_height = cloud_h;
        facts_.cloud_steps = S.cloud_steps;
    }

    // Wet surfaces and precipitation (ADR-0113).
    if (std::isfinite(env_.wetness) && env_.wetness > 0.0f) {
        lighting.weather = {std::min(env_.wetness, 1.0f), 0.0f, 0.0f, 0.0f};
        stats_.surface_wetness = true;
    }
    if (rain_occlusion) {
        lighting.weather.y = 1.0f;
        lighting.weather.z = rain_bias;
        lighting.rain_vp = rain_vp;
    }
    const Precipitation& pr = env_.precipitation;
    const auto fin = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    const float precip_intensity = std::clamp(fin(pr.intensity, 0.0f), 0.0f, 1.0f);
    // Puddles and rain ripples (ADR-0117). Ripples follow drawn rain (not snow, not probe captures).
    {
        const float puddles = std::clamp(fin(env_.puddles, 0.0f), 0.0f, 1.0f);
        const float ripples = pr.type == PrecipitationType::Rain && S.precipitation && S.max_precipitation > 0 && !capture_mode_
                                  ? precip_intensity * std::clamp(fin(pr.ripples, 0.0f), 0.0f, 1.0f)
                                  : 0.0f;
        lighting.weather.w = puddles;
        lighting.puddles = {1.0f / std::clamp(fin(env_.puddle_size, 3.0f), 0.25f, 100.0f), ripples, 1.0f / 0.35f, 1.3f};
        stats_.surface_puddles = puddles > 0.0f;
        stats_.rain_ripples = ripples > 0.0f;
    }
    const bool snow = pr.type == PrecipitationType::Snow;
    facts_.precipitation_requested = pr.type != PrecipitationType::None && precip_intensity > 0.0f;
    struct PrecipitationFragmentUniforms {
        Vec4 proj;   // xy view depth = x / (depth + y), z rain occlusion on, w its depth bias
        Vec4 screen; // xy 1 / render size, z 1 / softness, w type
        Mat4 rain_vp;
        Vec4 fog_color, fog_params, view; // distance fog (ADR-0116)
        Vec4 volumetric;                  // volumetric fog grid (ADR-0119)
    };
    struct SplashUniforms {
        Mat4 view_proj;
        Vec4 eye, right, up;
        Vec4 params; // x radius, y crown size, z 1 / lifetime, w pixel size at 1 m
        Vec4 color;
        Mat4 rain_vp, rain_inv;
    };
    PrecipitationUniforms precip_u{};
    PrecipitationFragmentUniforms precip_fu{};
    SplashUniforms splash_u{};
    PrecipitationFragmentUniforms splash_fu{};
    std::uint32_t splash_count = 0;
    rhi::PipelineHandle splash_pl{};
    std::uint32_t precip_count = 0;
    rhi::PipelineHandle precip_pl{};
    if (facts_.precipitation_requested && S.precipitation && !capture_mode_ && !precipitation_failed_) {
        precip_count = S.max_precipitation == 0 ? 0u : std::max(1u, static_cast<std::uint32_t>(std::lround(precip_intensity * static_cast<float>(S.max_precipitation))));
        if (precip_count > 0) {
            auto pl = precipitation_pipeline();
            if (!pl) {
                GAMUT_LOG_WARN("render", "precipitation disabled: {}", pl.error().message);
                precipitation_failed_ = true;
                precip_count = 0;
            } else precip_pl = pl.value();
        }
    }
    if (precip_count > 0) {
        const double t = time_ ? *time_ : std::chrono::duration<double>(std::chrono::steady_clock::now() - render_epoch()).count();
        const float radius = precipitation_radius(pr);
        const float drop_width = std::clamp(fin(pr.size, 0.0f) > 0.0f ? pr.size : (snow ? 0.025f : 0.006f), 0.0005f, 1.0f);
        const float opacity = std::clamp(fin(pr.opacity, 0.0f) > 0.0f ? pr.opacity : (snow ? 0.9f : 0.35f), 0.0f, 1.0f);
        // Lit like a small diffuse scatterer: sky ambient plus a share of the sun (cloud shadows
        // and the shadow map are not applied).
        Vec3 light = sky_ambient();
        if (sun_.intensity > 0.0f) {
            const Vec4 sc = rgb(sun_.color, sun_.intensity, 0.0f);
            light = light + Vec3{sc.x, sc.y, sc.z} * (snow ? 0.3f : 0.15f);
        }
        light = light * std::max(fin(pr.brightness, 1.0f), 0.0f);
        precip_u.view_proj = view_proj;
        // Wrapped so drop positions keep float precision (one jump every ~68 minutes).
        precip_u.eye = Vec4(camera_.position, static_cast<float>(std::fmod(std::max(t, 0.0), 4096.0)));
        precip_u.velocity = Vec4(precipitation_velocity(pr), snow ? 1.0f : 0.0f);
        precip_u.volume = {2.0f * radius, drop_width, std::clamp(fin(pr.streak, 0.03f), 0.0f, 0.5f),
                           2.0f / (std::max(std::abs(proj[1].y), 1e-4f) * static_cast<float>(rh))};
        precip_u.color = {light.x * pr.color.r, light.y * pr.color.g, light.z * pr.color.b, opacity * std::clamp(fin(pr.color.a, 1.0f), 0.0f, 1.0f)};
        const Mat4 cam_world = inverse(camera_.view);
        precip_u.right = Vec4(normalize(cam_world.transform_vector({1, 0, 0})), 0);
        precip_u.up = Vec4(normalize(cam_world.transform_vector({0, 1, 0})), 0);
        precip_fu.proj = {proj[3].z, proj[2].z, rain_occlusion ? 1.0f : 0.0f, rain_bias};
        precip_fu.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), 1.0f / 0.1f, snow ? 1.0f : 0.0f};
        precip_fu.rain_vp = rain_vp;
        precip_fu.fog_color = plain_fog;
        precip_fu.fog_params = lighting.fog_params;
        precip_fu.view = {1.0f / proj[0].x, 1.0f / proj[1].y, 0, 0};
        precip_fu.volumetric = lighting.volumetric;
        stats_.precipitation_drops = precip_count;
        // Rain splashes (ADR-0118) need the occlusion map to find where drops land.
        const float splashes = std::clamp(fin(pr.splashes, 0.0f), 0.0f, 1.0f);
        if (!snow && rain_occlusion && splashes > 0.0f && !splash_failed_) {
            splash_count = static_cast<std::uint32_t>(std::lround(static_cast<float>(precip_count) * 0.25f * splashes));
            if (splash_count > 0) {
                auto pl = precipitation_pipeline(true);
                if (!pl) {
                    GAMUT_LOG_WARN("render", "rain splashes disabled: {}", pl.error().message);
                    splash_failed_ = true;
                    splash_count = 0;
                } else splash_pl = pl.value();
            }
        }
        if (splash_count > 0) {
            splash_u.view_proj = view_proj;
            splash_u.eye = precip_u.eye;
            splash_u.right = precip_u.right;
            splash_u.up = precip_u.up;
            splash_u.params = {radius, 0.12f, 1.0f / 0.3f, precip_u.volume.w};
            splash_u.color = precip_u.color;
            splash_u.color.w = std::min(1.0f, precip_u.color.w * 1.6f);
            splash_u.rain_vp = rain_vp;
            splash_u.rain_inv = inverse(rain_vp);
            splash_fu = precip_fu;
            splash_fu.proj.z = 0.0f; // splashes sit on the occluders: no occlusion test
            splash_fu.screen.w = 2.0f;
            stats_.precipitation_splashes = splash_count;
        }
    }
    facts_.precipitation_drops = precip_count;

    stage.emplace("render.cpu.graph_build");
    RenderGraph graph;
    rhi::TextureDesc target_desc;
    target_desc.name = "scene_target";
    target_desc.format = target_format;
    target_desc.width = width;
    target_desc.height = height;
    target_desc.usage = rhi::TextureUsageColorTarget;
    const RGTexture out = graph.import_texture("target", target, target_desc);
    graph.mark_output(out);

    // Textures a surface shader declares (ADR-0171): fragment slots 12.. and vertex slots 0...
    const auto bind_shader_textures = [this, linear = material_linear.value()](rhi::RenderPass& pass, const Material& m, bool fragment) {
        if (m.shader_texture_count == 0) return;
        const rhi::SamplerHandle smp = m.nearest_filter ? ctx_.nearest_repeat() : linear;
        for (std::uint32_t i = 0; i < m.shader_texture_count; ++i) {
            const rhi::TextureHandle t = m.shader_textures[i]                     ? m.shader_textures[i]
                                         : (m.shader_texture_arrays >> i) & 1u ? ctx_.white_array()
                                                                               : ctx_.white();
            if (fragment) pass.bind_texture(rhi::ShaderStage::Fragment, 12 + i, t, smp);
            if (m.vertex_stage) pass.bind_texture(rhi::ShaderStage::Vertex, i, t, smp);
        }
    };
    // ADR-0067: texture and cutoff of an alpha-tested caster (shadow_alpha.frag).
    const auto bind_alpha_test = [this, linear = material_linear.value()](rhi::RenderPass& pass, rhi::CommandBuffer& cb,
                                                                          const Material& m) {
        const AlphaTestUniforms au{Vec4(m.uv_scale.x, m.uv_scale.y, m.uv_offset.x, m.uv_offset.y),
                                   Vec4(m.alpha_cutoff, m.base_color.a, 0.0f, 0.0f)};
        cb.push_uniforms(rhi::ShaderStage::Fragment, 0, au);
        pass.bind_texture(rhi::ShaderStage::Fragment, 0, m.base_color_texture,
                          m.nearest_filter ? ctx_.nearest_repeat() : linear);
    };
    RGTexture local_shadow_map;
    if (local_shadows) {
        rhi::TextureDesc sd;
        sd.format = depth_format_;
        sd.width = sd.height = S.local_shadow_atlas;
        sd.usage = rhi::TextureUsageDepthTarget | rhi::TextureUsageSampled;
        local_shadow_map = graph.create_texture("local_shadow_atlas", sd);
        graph.add_pass(
            "local_shadows", [&](PassBuilder& b) { b.write_depth(local_shadow_map, rhi::LoadOp::Clear, 1.0f); },
            [&](PassContext& ctx) {
                const auto tile = static_cast<float>(S.local_shadow_tile);
                for (std::size_t v = 0; v < local_views.size(); ++v) {
                    const auto t = static_cast<std::uint32_t>(v);
                    ctx.pass->set_viewport({static_cast<float>(t % local_tiles_per_row) * tile,
                                            static_cast<float>(t / local_tiles_per_row) * tile, tile, tile, 0, 1});
                    ShadowUniforms su{local_views[v].view_proj};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, su);
                    rhi::PipelineHandle bound{};
                    for (const Batch& b : local_batches[v]) {
                        const bool cut = !b.first->skinned && shadow_alpha_tested(*b.first->material);
                        rhi::PipelineHandle want = b.first->skinned ? skin_shadow_ : cut ? shadow_alpha_ : shadow_pipeline_;
                        if (const SurfaceVertexStage* vx = b.first->material->vertex_stage)
                            if (const auto custom = surface_shadow_pipeline(*vx, b.first->skinned, cut)) want = custom;
                        if (!(bound == want)) {
                            ctx.pass->bind_pipeline(want);
                            if (b.first->skinned) ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                            bound = want;
                        }
                        if (b.first->material->vertex_stage) {
                            push_vertex_material(ctx.cmd, *b.first->material, true);
                            bind_shader_textures(*ctx.pass, *b.first->material, false);
                        }
                        if (cut) bind_alpha_test(*ctx.pass, ctx.cmd, *b.first->material);
                        if (b.first->skinned) {
                            ctx.pass->bind_vertex_buffer(2, b.first->mesh->skin);
                            ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                        }
                        ctx.pass->bind_vertex_buffer(0, b.first->mesh->vertices);
                        ctx.pass->bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                        ctx.pass->bind_index_buffer(b.first->mesh->indices, rhi::IndexType::U32);
                        draw_mesh_lod(*ctx.pass, *b.first->mesh, b.lod, b.instance_count, vg_full_runs_of(*b.first));
                    }
                }
            });
    }

    // Groom deep opacity map (ADR-0986): the first hair's depth, then every strand fragment's
    // coverage added to its layer. Strands are at least a texel wide here so the map has no holes;
    // coverage carries their true width.
    RGTexture hair_depth, hair_layers;
    if (hair_dom || hair_local) {
        // ADR-1928: with local hair tiles the atlas is twice as wide, the sun map on the left.
        const std::uint32_t hair_width = hair_local ? 2u * hair_res : hair_res;
        rhi::TextureDesc hd;
        hd.format = depth_format_;
        hd.width = hair_width;
        hd.height = hair_res;
        hd.usage = rhi::TextureUsageDepthTarget | rhi::TextureUsageSampled;
        hair_depth = graph.create_texture("hair_opacity_depth", hd);
        hair_layers = graph.create_texture("hair_opacity_layers", color_desc(rhi::Format::RGBA16_FLOAT, hair_width, hair_res));
        struct HairOpacityUniforms {
            Vec4 layers; // x depth range (m, orthographic), y end of layer 0 (m), z end of layer 1 (m)
            Vec4 persp;  // ADR-1928: x 1 for a perspective tile, y p22, z p23 (distance = p23 / (depth + p22))
        };
        // One region: the strands of `batches` seen through `vp` into `viewport`, each strand at
        // least `texel(draw)` metres wide so the map has no holes (coverage carries the true width).
        const auto draw_region = [this](PassContext& ctx, rhi::PipelineHandle pipeline, const Mat4& vp, const rhi::Viewport& viewport,
                                        const std::vector<Batch>& batches, const auto& texel) {
            ctx.pass->set_viewport(viewport);
            ShadowUniforms su{vp};
            ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, su);
            ctx.pass->bind_pipeline(pipeline);
            for (const Batch& b : batches) {
                const Draw* d = b.first;
                VertexMaterialUniforms vu = vertex_material_uniforms(env_, shader_time_, motion_prev_time_, d->material->shader_params, true);
                vu.params[0].z = texel(*d); // drawn width floor (m)
                vu.params[0].w = 0.0f;      // no coverage floor: coverage is the fibre count
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 1, vu);
                ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                ctx.pass->bind_vertex_buffer(2, d->mesh->skin);
                ctx.pass->bind_vertex_buffer(0, d->mesh->vertices);
                ctx.pass->bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                ctx.pass->bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                draw_mesh_lod(*ctx.pass, *d->mesh, b.lod, b.instance_count, vg_full_runs_of(*d));
            }
        };
        const auto draw_hair = [&, draw_region, hair_vp, hair_texel, hair_res, hair_tile, hair_dom, hair_range](
                                   PassContext& ctx, rhi::PipelineHandle pipeline, bool layers) {
            const auto res = static_cast<float>(hair_res);
            if (hair_dom) {
                if (layers) {
                    const HairOpacityUniforms hu{{hair_range, 0.01f, 0.04f, 0.0f}, {}};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, hu);
                }
                draw_region(ctx, pipeline, hair_vp, {0, 0, res, res, 0, 1}, scratch_->hair_batches,
                            [hair_texel](const Draw&) { return hair_texel; });
            }
            const auto tile = static_cast<float>(hair_tile);
            for (std::size_t v = 0; v < local_views.size() && v < scratch_->local_hair_batches.size(); ++v) {
                if (scratch_->local_hair_batches[v].empty()) continue;
                const LocalShadowView& lv = local_views[v];
                const auto t = static_cast<std::uint32_t>(v);
                if (layers) {
                    const HairOpacityUniforms hu{{1.0f, 0.01f, 0.04f, 0.0f}, {1.0f, lv.p22, lv.p23, 0.0f}};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, hu);
                }
                // A texel at the strands' nearest distance from the light.
                const float texel_per_m = lv.span / tile;
                draw_region(ctx, pipeline, lv.view_proj,
                            {res + static_cast<float>(t % local_tiles_per_row) * tile,
                             static_cast<float>(t / local_tiles_per_row) * tile, tile, tile, 0, 1},
                            scratch_->local_hair_batches[v], [&lv, texel_per_m](const Draw& d) {
                                const Aabb b = d.culling_bounds();
                                const Vec3 c = (b.min + b.max) * 0.5f;
                                const float r = length(b.max - b.min) * 0.5f;
                                return std::max(length(c - lv.eye) - r, 0.05f) * texel_per_m;
                            });
            }
        };
        graph.add_pass(
            "hair_opacity_depth", [&](PassBuilder& b) { b.write_depth(hair_depth, rhi::LoadOp::Clear, 1.0f); },
            [&, draw_hair](PassContext& ctx) { draw_hair(ctx, surface_shadow_pipeline(*strand_stage_, true, false), false); });
        graph.add_pass(
            "hair_opacity",
            [&](PassBuilder& b) {
                b.read(hair_depth);
                b.write_color(hair_layers, rhi::LoadOp::Clear, {0, 0, 0, 0});
            },
            [&, draw_hair](PassContext& ctx) {
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(hair_depth), ctx_.nearest_clamp());
                draw_hair(ctx, hair_opacity_pipeline_, true);
            });
    }

    RGTexture shadow_map;
    if (shadows) {
        rhi::TextureDesc sd;
        sd.format = depth_format_;
        sd.width = sd.height = atlas_size;
        sd.usage = rhi::TextureUsageDepthTarget | rhi::TextureUsageSampled;
        shadow_map = graph.create_texture("shadow_atlas", sd);
        graph.add_pass(
            "shadow", [&](PassBuilder& b) { b.write_depth(shadow_map, rhi::LoadOp::Clear, 1.0f); },
            [&](PassContext& ctx) {
                for (std::uint32_t c = 0; c < cascade_count_; ++c) {
                    const float x = static_cast<float>((c & 1u) * shadow_res), y = static_cast<float>((c >> 1u) * shadow_res);
                    ctx.pass->set_viewport({x, y, static_cast<float>(shadow_res), static_cast<float>(shadow_res), 0, 1});
                    ShadowUniforms su{cascade_vp_[c]};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, su);
                    rhi::PipelineHandle bound{};
                    for (const Batch& b : shadow_batches[c]) {
                        const bool cut = !b.first->skinned && shadow_alpha_tested(*b.first->material);
                        rhi::PipelineHandle want = b.first->skinned ? skin_shadow_ : cut ? shadow_alpha_ : shadow_pipeline_;
                        if (const SurfaceVertexStage* vx = b.first->material->vertex_stage)
                            if (const auto custom = surface_shadow_pipeline(*vx, b.first->skinned, cut)) want = custom;
                        if (!(bound == want)) {
                            ctx.pass->bind_pipeline(want);
                            if (b.first->skinned) ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                            bound = want;
                        }
                        if (b.first->material->vertex_stage) {
                            push_vertex_material(ctx.cmd, *b.first->material, true);
                            bind_shader_textures(*ctx.pass, *b.first->material, false);
                        }
                        if (cut) bind_alpha_test(*ctx.pass, ctx.cmd, *b.first->material);
                        if (b.first->skinned) {
                            ctx.pass->bind_vertex_buffer(2, b.first->mesh->skin);
                            ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                        }
                        ctx.pass->bind_vertex_buffer(0, b.first->mesh->vertices);
                        ctx.pass->bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                        ctx.pass->bind_index_buffer(b.first->mesh->indices, rhi::IndexType::U32);
                        draw_mesh_lod(*ctx.pass, *b.first->mesh, b.lod, b.instance_count, vg_full_runs_of(*b.first));
                    }
                }
            });
    }

    RGTexture rain_map;
    if (rain_occlusion) {
        rhi::TextureDesc sd;
        sd.format = depth_format_;
        sd.width = sd.height = rain_res;
        sd.usage = rhi::TextureUsageDepthTarget | rhi::TextureUsageSampled;
        rain_map = graph.create_texture("rain_occlusion", sd);
        graph.add_pass(
            "rain_occlusion", [&](PassBuilder& b) { b.write_depth(rain_map, rhi::LoadOp::Clear, 1.0f); },
            [&](PassContext& ctx) {
                ShadowUniforms su{rain_vp};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, su);
                rhi::PipelineHandle bound{};
                for (const Batch& b : F.rain_batches) {
                    const bool cut = !b.first->skinned && shadow_alpha_tested(*b.first->material);
                    rhi::PipelineHandle want = b.first->skinned ? skin_shadow_ : cut ? shadow_alpha_ : shadow_pipeline_;
                    if (const SurfaceVertexStage* vx = b.first->material->vertex_stage)
                        if (const auto custom = surface_shadow_pipeline(*vx, b.first->skinned, cut)) want = custom;
                    if (!(bound == want)) {
                        ctx.pass->bind_pipeline(want);
                        if (b.first->skinned) ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                        bound = want;
                    }
                    if (b.first->material->vertex_stage) {
                        push_vertex_material(ctx.cmd, *b.first->material, true);
                        bind_shader_textures(*ctx.pass, *b.first->material, false);
                    }
                    if (cut) bind_alpha_test(*ctx.pass, ctx.cmd, *b.first->material);
                    if (b.first->skinned) {
                        ctx.pass->bind_vertex_buffer(2, b.first->mesh->skin);
                        ctx.pass->bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*b.first));
                    }
                    ctx.pass->bind_vertex_buffer(0, b.first->mesh->vertices);
                    ctx.pass->bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                    ctx.pass->bind_index_buffer(b.first->mesh->indices, rhi::IndexType::U32);
                    draw_mesh_lod(*ctx.pass, *b.first->mesh, b.lod, b.instance_count, vg_full_runs_of(*b.first));
                }
            });
    }

    rhi::TextureDesc hdr_desc = color_desc(hdr_format_, rw, rh);
    const RGTexture hdr = graph.create_texture("hdr_color", hdr_desc);
    rhi::TextureDesc depth_desc = hdr_desc;
    depth_desc.format = depth_format_;
    const bool depth_sampled = screen_occlusion || taa || ssr_capture || occlusion || fog || clouds || precip_count > 0 || !particle_draws.empty() ||
                               !gpu_jobs.empty() || !decal_draws.empty() || !water_draws.empty() || !mirror_draws.empty();
    depth_desc.usage = rhi::TextureUsageDepthTarget | (depth_sampled ? rhi::TextureUsageSampled : 0u);
    // With MSAA the forward pass has its own multisampled depth, so the pre-pass provides the
    // single-sample scene depth - needed only when a later pass samples or depth-tests it.
    const bool prepass = user_prepass || (msaa > 1 && depth_sampled);
    if (prepass && !will_prepass) facts_.prepass = true;
    const RGTexture depth = graph.create_texture("scene_depth", depth_desc);
    // ADR-0152: the opaque forward pass renders into multisampled targets resolved into `hdr`;
    // its depth is discarded (the pre-pass `depth` serves every later pass).
    RGTexture hdr_ms{}, depth_ms{};
    if (msaa > 1) {
        rhi::TextureDesc ms = hdr_desc;
        ms.sample_count = msaa;
        ms.usage = rhi::TextureUsageColorTarget;
        hdr_ms = graph.create_texture("hdr_color_msaa", ms);
        ms.format = depth_format_;
        ms.usage = rhi::TextureUsageDepthTarget;
        depth_ms = graph.create_texture("scene_depth_msaa", ms);
    }

    if (prepass) {
        graph.add_pass(
            "depth_prepass", [&](PassBuilder& b) { b.write_depth(depth, rhi::LoadOp::Clear, far_depth()); },
            [&](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                FrameUniforms frame{raster_vp};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
                rhi::PipelineHandle bound{};
                for (const Batch& b : main_batches) {
                    const Draw* d = b.first;
                    // Alpha-tested and surface-shaded draws (which may discard): depth comes from the main pass.
                    // With MSAA the main pass depth is multisampled and not sampled later, so surface-shaded
                    // draws without an alpha test (terrain) are written here; alpha-tested ones are left out.
                    // Vertex functions (ADR-0244) are drawn with their own stage when their surface
                    // never discards (vertex-only shaders, the starter foliage).
                    // Cross-fading draws (ADR-0184) dither in the main pass, so they are left out too.
                    const SurfaceVertexStage* vx = d->material->vertex_stage;
                    // A surface shader that never discards (house plaster, floors) must be here: SSAO
                    // reads this depth, and a wall missing from it lets the AO see what stands behind.
                    const bool never_discards = vx ? !vx->fragment_may_discard : d->material->surface_never_discards;
                    const bool may_discard = d->material->surface_shader && msaa <= 1 && !never_discards;
                    if (d->material->alpha_cutoff > 0.0f || may_discard || d->lod_fade != 0.0f) continue;
                    // Strands (ADR-0988) stay out: their sub-pixel ribbons cover far less than the prepass
                    // footprint, so SSAO read the whole groom as one deep crevice and blacked it out, and
                    // the blended strand passes lost their fringe against the strands' own depth.
                    if (d->material->hair) continue;
                    rhi::PipelineHandle want = d->skinned ? (d->material->double_sided ? skin_prepass_double_ : skin_prepass_cull_)
                                                          : (d->material->double_sided ? prepass_double_ : prepass_cull_);
                    if (vx) {
                        want = surface_prepass_pipeline(*vx, d->skinned, d->material->double_sided);
                        if (!want) continue; // logged; the main pass writes its depth
                    }
                    if (!(bound == want)) {
                        pass.bind_pipeline(want);
                        if (d->skinned) pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                        bound = want;
                    }
                    if (vx) {
                        push_vertex_material(ctx.cmd, *d->material, false);
                        bind_shader_textures(pass, *d->material, false);
                        stats_.prepass_vertex_draws += b.instance_count;
                    }
                    if (d->skinned) {
                        pass.bind_vertex_buffer(2, d->mesh->skin);
                        pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                    }
                    pass.bind_vertex_buffer(0, d->mesh->vertices);
                    pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                    pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                    draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, vg_runs_of(*d));
                    stats_.prepass_draws += b.instance_count;
                    ++stats_.prepass_batches;
                }
            });
    }

    if (occlusion) {
        graph.add_pass(
            "occlusion_cull",
            [&](PassBuilder& b) {
                b.read(depth);
                b.no_raster();
                b.side_effect();
            },
            [&](PassContext& ctx) {
                const rhi::BufferHandle hiz_rw[] = {hiz_buffer_};
                {
                    rhi::ComputePass cp = ctx.cmd.begin_compute_pass(hiz_rw);
                    if (!cp.active()) return;
                    const HiZLevel& l0 = hiz_levels[0];
                    const std::array<std::int32_t, 4> params{static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), l0.width,
                                                             l0.height};
                    cp.bind_pipeline(hiz_depth_);
                    cp.bind_texture(0, ctx.texture(depth), ctx_.nearest_clamp());
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, params);
                    cp.dispatch(static_cast<std::uint32_t>(l0.width + 7) / 8, static_cast<std::uint32_t>(l0.height + 7) / 8);
                    cp.end();
                }
                // One compute pass per level so each reduction sees the previous level's writes.
                for (std::uint32_t i = 1; i < hiz_level_count; ++i) {
                    rhi::ComputePass cp = ctx.cmd.begin_compute_pass(hiz_rw);
                    if (!cp.active()) return;
                    const HiZLevel& s = hiz_levels[i - 1];
                    const HiZLevel& t = hiz_levels[i];
                    const std::array<std::int32_t, 8> params{s.offset, s.width, s.height, 0, t.offset, t.width, t.height, 0};
                    cp.bind_pipeline(hiz_reduce_);
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, params);
                    cp.dispatch(static_cast<std::uint32_t>(t.width + 7) / 8, static_cast<std::uint32_t>(t.height + 7) / 8);
                    cp.end();
                }
                struct CullUniforms {
                    Mat4 view_proj;
                    Vec4 viewport;
                    std::array<std::int32_t, 4> meta;
                    std::array<HiZLevel, 16> levels;
                } u{};
                static_assert(sizeof(CullUniforms) == 352);
                u.view_proj = view_proj;
                // Depth tolerance against quantisation of the pre-pass depth buffer.
                const float eps = depth_format_ == rhi::Format::D16_UNORM ? 2e-5f : 1e-6f;
                u.viewport = {static_cast<float>(rw), static_cast<float>(rh), eps, static_cast<float>(occl_instance_count)};
                u.meta = {static_cast<std::int32_t>(hiz_level_count), 0, 0, 0};
                u.levels = hiz_levels;
                const rhi::BufferHandle cull_rw[] = {occl_args_, occl_instances_};
                rhi::ComputePass cp = ctx.cmd.begin_compute_pass(cull_rw);
                if (!cp.active()) return;
                cp.bind_pipeline(occlusion_cull_);
                cp.bind_storage_buffer(0, instance_buffer_);
                cp.bind_storage_buffer(1, occl_bounds_);
                cp.bind_storage_buffer(2, hiz_buffer_);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, u);
                cp.dispatch((occl_instance_count + 63) / 64);
                cp.end();
            });
    }

    RGTexture ao;
    if (screen_occlusion) {
        const std::uint32_t aw = S.ssao_half_resolution ? std::max(1u, rw / 2) : rw;
        const std::uint32_t ah = S.ssao_half_resolution ? std::max(1u, rh / 2) : rh;
        // R: ambient occlusion, G: sun contact shadow (ADR-0183), B and A: the contact shadows of
        // up to two local lights (ADR-1501; the target is RGBA8 only when one is on).
        const rhi::Format ao_format = local_contacts ? rhi::Format::RGBA8_UNORM : rhi::Format::RG8_UNORM;
        const RGTexture ao_raw = graph.create_texture("ssao_raw", color_desc(ao_format, aw, ah));
        ao = graph.create_texture("ssao", color_desc(ao_format, aw, ah));
        auto ssao_pl = post_pipeline(depth_reader("ssao.frag").c_str(), ao_format);
        if (!ssao_pl) return std::move(ssao_pl).error();
        auto blur_pl = post_pipeline(depth_reader("ssao_blur.frag").c_str(), ao_format);
        if (!blur_pl) return std::move(blur_pl).error();
        SsaoUniforms su{};
        su.inv_proj = inverse(proj);
        su.params = {env_.ao_radius, ssao ? env_.ao_intensity : 0.0f, 0.002f, static_cast<float>(S.ssao_samples)};
        su.screen = inv_size(rw, rh, 0.5f * static_cast<float>(rh) / std::tan(camera_.fov_y * 0.5f),
                             std::max(env_.ao_fade_distance, 1.0f));
        su.proj = proj;
        if (contact_shadows) {
            const Vec3 to_sun = normalize(camera_.view.transform_vector(-normalize(sun_.direction)));
            su.light = Vec4(to_sun, std::min(env_.contact_shadow_length, 10.0f));
            su.contact = {static_cast<float>(S.contact_shadow_steps), std::clamp(env_.contact_shadow_thickness, 0.01f, 10.0f),
                          1.0f, std::max(env_.ao_fade_distance, 1.0f)};
        }
        if (local_contacts) {
            // Steps, thickness and fade are the Environment's, as for the sun (enabled stays the sun's).
            su.contact.x = static_cast<float>(S.contact_shadow_steps);
            su.contact.y = std::clamp(env_.contact_shadow_thickness, 0.01f, 10.0f);
            su.contact.w = std::max(env_.ao_fade_distance, 1.0f);
            for (std::uint32_t c = 0; c < contact_local_count; ++c)
                su.local[c] = Vec4(camera_.view.transform_point(contact_locals[c].position), contact_locals[c].length);
        }
        BlurUniforms bu{};
        bu.proj = {-proj[3].z, 1.0f, proj[2].z, 0.0f};
        bu.screen = inv_size(aw, ah);
        graph.add_pass(
            "ssao",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(ao_raw, rhi::LoadOp::DontCare);
            },
            [&, pl = ssao_pl.value(), su](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, su);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
        graph.add_pass(
            "ssao_blur",
            [&](PassBuilder& b) {
                b.read(ao_raw);
                b.read(depth);
                b.write_color(ao, rhi::LoadOp::DontCare);
            },
            [&, pl = blur_pl.value(), bu, ao_raw](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, bu);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(ao_raw), ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
    }

    // Opaque geometry, then (with decals) the decal pass, then blended geometry and debug lines.
    // Without decals one forward pass draws both phases.
    // ADR-0260: the planar reflection pass reuses the opaque phase with the mirrored view, its own
    // lighting (mirrored camera, no screen-space inputs, no clustered lights) and its own batches.
    struct PlanarPass {
        Mat4 view_proj, sky_inv_view_proj;
        LightingUniforms lighting;
        const std::vector<Batch>* batches;
    };
    RGTexture hair_front{}; // ADR-0988: view distance of the nearest blended strand fragment
    // hair_phase (ADR-0988): only the blended strand batches, adding their weighted colour; slots 10
    // and 11 (the lightmap, unused by strands) hold the opaque depth and the nearest strand distance.
    auto forward_body = [&](PassContext& ctx, bool opaque_phase, bool blended_phase, const PlanarPass* mirror = nullptr,
                            bool hair_phase = false) {
            rhi::RenderPass& pass = *ctx.pass;
            // The same matrix as the pre-pass and motion pass: alpha-tested motion compares depth Equal (D2).
            const Mat4 pass_vp = mirror ? raster(mirror->view_proj) : raster_vp;
            // Only the opaque forward pass is multisampled (and the blended phase when it shares it).
            const bool ms = opaque_phase && msaa > 1 && !mirror;
            const auto ms_pipe = [&](rhi::PipelineHandle p, bool a2c) { return ms ? multisampled(p, msaa, a2c) : p; };
            const auto a2c_of = [&](const Material& m) {
                return ms && S.alpha_to_coverage && m.alpha_cutoff > 0.0f && m.blend == MaterialBlend::Opaque;
            };
            if (opaque_phase && env_.draw_sky) {
                SkyUniforms sky{};
                sky.inv_view_proj = mirror ? mirror->sky_inv_view_proj : inverse(view_proj);
                sky.zenith = rgb(env_.sky_background ? env_.background_zenith : env_.sky_zenith);
                sky.horizon = rgb(env_.sky_background ? env_.background_horizon : env_.sky_horizon);
                sky.ground = rgb(env_.sky_background ? env_.background_ground : env_.ground);
                sky.sun_dir = Vec4(-normalize(sun_.direction), hdr_quant);
                sky.sun_color = rgb(sun_.color, sun_.intensity * 4.0f, 0.9995f);
                const bool has_env = env_map && env_map->cube();
                if (has_env) {
                    const float blur = std::isfinite(env_.sky_blur) ? std::clamp(env_.sky_blur, 0.0f, 1.0f) : 0.0f;
                    sky.env = {env_.environment_sun_disc ? 2.0f : 1.0f, blur * static_cast<float>(env_map->mip_count() - 1), env_intensity, env_rotation};
                }
                pass.bind_pipeline(ms_pipe(sky_pipeline_, false));
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, sky);
                pass.bind_texture(rhi::ShaderStage::Fragment, 0, has_env ? env_map->cube() : ctx_.black_cube(), ctx_.linear_clamp());
                pass.draw(3);
            }
            const rhi::TextureHandle shadow_tex = shadow_map.valid() ? ctx.texture(shadow_map) : no_shadow_;
            const rhi::TextureHandle local_shadow_tex = local_shadow_map.valid() ? ctx.texture(local_shadow_map) : no_shadow_;
            const rhi::TextureHandle rain_tex = rain_map.valid() ? ctx.texture(rain_map) : no_shadow_;
            const rhi::TextureHandle hair_layers_tex = hair_layers.valid() ? ctx.texture(hair_layers) : ctx_.black();
            const rhi::TextureHandle hair_depth_tex = hair_layers.valid() ? ctx.texture(hair_depth) : ctx_.white();
            const rhi::TextureHandle ao_tex = ao.valid() && !mirror ? ctx.texture(ao) : ctx_.white();
            const rhi::TextureHandle lightmap_tex = hair_phase ? ctx.texture(depth) : env_.lightmap ? env_.lightmap : ctx_.black();
            const bool gles = dev.capabilities().backend == rhi::Backend::GLES;
            const bool ssr_on = (facts_.opaque_ssr == RenderPathFacts::OpaqueSsr::Active ||
                                 facts_.ssgi == RenderPathFacts::OpaqueSsr::Active) &&
                                !mirror;
            const rhi::TextureHandle ssr_color_tex = ssr_on ? history_[hist] : ctx_.black();
            const rhi::TextureHandle ssr_depth_tex = ssr_on ? depth_history_[hist] : ctx_.black();
            const rhi::TextureHandle lightmap_dir_tex = hair_phase ? ctx.texture(hair_front)
                                                        : env_.lightmap && env_.lightmap_direction ? env_.lightmap_direction
                                                                                                   : ctx_.no_light_direction();
            const rhi::SamplerHandle lightmap_sampler = hair_phase ? ctx_.nearest_clamp() : ctx_.linear_clamp();
            // Lightmapped meshes need a lightmap to sample; without one they draw like any static mesh.
            const auto vertex_variant = [&](const Draw* d) {
                return d->skinned                                       ? kVertexSkinned
                       : (env_.lightmap && d->mesh->lightmapped()) ? kVertexLightmapped
                                                                       : kVertexStatic;
            };
            FrameUniforms frame{pass_vp};
            ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
            ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, mirror ? mirror->lighting : lighting);
            rhi::PipelineHandle bound{};
            // `indirect`: main batch index whose instance count comes from the occlusion pass.
            auto draw_batch = [&](const Batch& b, rhi::PipelineHandle want, int indirect = -1) {
                const Draw* d = b.first;
                if (!(bound == want)) {
                    pass.bind_pipeline(want);
                    if (d->skinned) pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                    bound = want;
                }
                if (d->skinned) {
                    pass.bind_vertex_buffer(2, d->mesh->skin);
                    pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                }
                const Material& m = *d->material;
                MaterialUniforms mat{};
                mat.base_color = m.base_color.vec();
                mat.emissive = rgb(m.emissive, m.emissive_strength);
                mat.params = {m.metallic, m.roughness, m.normal_scale, m.alpha_cutoff};
                mat.flags = {m.normal_texture ? 1.0f : 0.0f, m.unlit ? 1.0f : 0.0f, m.vertex_alpha_coverage_mask ? 1.0f : 0.0f,
                             std::clamp(m.coverage_response, 0.0f, 1.0f)};
                mat.uv_transform = {m.uv_scale.x, m.uv_scale.y, m.uv_offset.x, m.uv_offset.y};
                for (std::size_t i = 0; i < 4; ++i) mat.custom[i] = m.shader_params[i];
                // blend.z: alpha to coverage (ADR-0152) - the cut-out becomes a coverage ramp.
                mat.blend = {static_cast<float>(m.blend), std::clamp(m.occlusion_strength, 0.0f, 1.0f), a2c_of(m) ? 1.0f : 0.0f,
                             d->lod_fade};
                mat.mapping = {m.triplanar ? (m.triplanar_object ? 2.0f : 1.0f) : 0.0f, std::clamp(m.triplanar_sharpness, 1.0f, 64.0f),
                               std::clamp(finite_or(m.anti_tiling, 0.0f), 0.0f, 1.0f), 0.0f};
                mat.layers = {std::clamp(m.clearcoat, 0.0f, 1.0f), std::clamp(m.clearcoat_roughness, 0.0f, 1.0f), m.subsurface_skin ? 1.0f : 0.0f,
                              std::clamp(finite_or(m.subsurface_radius, 1.0f), 0.25f, 4.0f)};
                mat.sheen = {std::clamp(m.sheen_color.x, 0.0f, 1.0f), std::clamp(m.sheen_color.y, 0.0f, 1.0f),
                             std::clamp(m.sheen_color.z, 0.0f, 1.0f), std::clamp(m.sheen_roughness, 0.0f, 1.0f)};
                mat.anisotropy = {std::isfinite(m.anisotropy) ? std::clamp(m.anisotropy, 0.0f, 1.0f) : 0.0f,
                                  std::isfinite(m.anisotropy_rotation) ? m.anisotropy_rotation : 0.0f, 0.0f, 0.0f};
                mat.subsurface = {std::clamp(finite_or(m.subsurface_color.x, 0.0f), 0.0f, 1.0f),
                                  std::clamp(finite_or(m.subsurface_color.y, 0.0f), 0.0f, 1.0f),
                                  std::clamp(finite_or(m.subsurface_color.z, 0.0f), 0.0f, 1.0f),
                                  std::clamp(finite_or(m.subsurface_thickness, 0.5f), 0.0f, 1.0f)};
                if (m.hair)
                    mat.hair = {1.0f, std::clamp(finite_or(m.hair_tilt, 0.04f), -0.3f, 0.3f),
                                std::clamp(finite_or(m.hair_scatter, 1.0f), 0.0f, 4.0f),
                                std::clamp(finite_or(m.hair_shadow_density, 150.0f), 0.0f, 10000.0f)};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 1, mat);
                if (m.vertex_stage) push_vertex_material(ctx.cmd, m, false);
                auto pick = [](rhi::TextureHandle t, rhi::TextureHandle fallback) { return t ? t : fallback; };
                const rhi::SamplerHandle tex_sampler = m.nearest_filter ? ctx_.nearest_repeat() : material_linear.value();
                pass.bind_texture(rhi::ShaderStage::Fragment, 0, pick(m.base_color_texture, ctx_.white()), tex_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 1, pick(m.metallic_roughness_texture, ctx_.white()), tex_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 2, pick(m.normal_texture, ctx_.flat_normal()), tex_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 3, pick(m.emissive_texture, ctx_.white()), tex_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 4, shadow_tex, ctx_.shadow_compare());
                pass.bind_texture(rhi::ShaderStage::Fragment, 7, local_shadow_tex, ctx_.shadow_compare());
                pass.bind_texture(rhi::ShaderStage::Fragment, 8, gi_tex, ctx_.linear_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 9, rain_tex, ctx_.shadow_compare());
                pass.bind_texture(rhi::ShaderStage::Fragment, 10, lightmap_tex, lightmap_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 11, lightmap_dir_tex, lightmap_sampler);
                pass.bind_texture(rhi::ShaderStage::Fragment, 5, ao_tex, ctx_.linear_clamp());
                if (m.surface_shader) bind_shader_textures(pass, m, true);
                const std::uint32_t own_textures = m.surface_shader ? m.shader_texture_count : 0u;
                if (!gles && surface_textures_keep_ssr(own_textures)) {
                    const std::uint32_t ssr_slot = 12u + own_textures;
                    pass.bind_texture(rhi::ShaderStage::Fragment, ssr_slot, ssr_color_tex, ctx_.linear_clamp());
                    pass.bind_texture(rhi::ShaderStage::Fragment, ssr_slot + 1, ssr_depth_tex, ctx_.nearest_clamp());
                    if (ssr_slot == 12u) { // ADR-0986: pbr.frag has the hair opacity map without shader textures
                        pass.bind_texture(rhi::ShaderStage::Fragment, 14, hair_layers_tex, ctx_.linear_clamp());
                        pass.bind_texture(rhi::ShaderStage::Fragment, 15, hair_depth_tex, ctx_.nearest_clamp());
                    }
                }
                ProbeUniforms pu{};
                rhi::TextureHandle env_cube = env_map && env_map->cube() ? env_map->cube() : ctx_.black_cube();
                if (d->probe >= 0) {
                    const ReflectionProbe& p = probes_[static_cast<std::size_t>(d->probe)];
                    const float pi = std::isfinite(p.intensity) ? std::max(p.intensity, 0.0f) : 1.0f;
                    pu.box_min = Vec4(p.box.min, 1.0f);
                    pu.box_max = Vec4(p.box.max, static_cast<float>(p.map->mip_count() - 1));
                    pu.position = Vec4(p.position, pi);
                    for (std::size_t i = 0; i < 9; ++i) pu.sh[i] = Vec4(p.map->sh().coefficients[i] * pi, 0.0f);
                    env_cube = p.map->cube();
                }
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 2, pu);
                pass.bind_texture(rhi::ShaderStage::Fragment, 6, env_cube, ctx_.linear_clamp());
                pass.bind_storage_buffer(rhi::ShaderStage::Fragment, 0, light_buffer_);
                pass.bind_storage_buffer(rhi::ShaderStage::Fragment, 1, cluster_buffer_);
                pass.bind_storage_buffer(rhi::ShaderStage::Fragment, 2, fog_grid_buffer());
                pass.bind_storage_buffer(rhi::ShaderStage::Fragment, 3, cookie_buffer_);
                pass.bind_vertex_buffer(0, d->mesh->vertices);
                if (vertex_variant(d) == kVertexLightmapped) {
                    // SDL_GPU binds vertex slots 0..3 as one range: slot 2 (skinning, unused by the
                    // lightmap pipeline) must still hold a valid buffer, or Vulkan receives
                    // VK_NULL_HANDLE (VUID-vkCmdBindVertexBuffers-pBuffers-04001).
                    pass.bind_vertex_buffer(2, d->mesh->vertices);
                    pass.bind_vertex_buffer(3, d->mesh->lightmap_uv);
                }
                pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                if (indirect >= 0 && d->vg < 0) {
                    // Survivors are packed from the batch's own offset; first_instance stays 0
                    // (SDL_GPU does not require indirect first-instance support).
                    pass.bind_vertex_buffer(1, occl_instances_, b.instance_offset * kInstanceStride);
                    pass.draw_indexed_indirect(occl_args_, static_cast<std::uint32_t>(indirect) *
                                                               static_cast<std::uint32_t>(sizeof(rhi::IndexedIndirectCommand)));
                    ++stats_.occlusion_batches;
                } else {
                    pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                    draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, mirror ? vg_full_runs_of(*d) : vg_runs_of(*d));
                }
            };
            if (hair_phase) {
                LightingUniforms hair_lighting = lighting;
                hair_lighting.view_params.y = 2.0f;
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, hair_lighting);
                for (const Batch& b : F.hair_blend_batches) draw_batch(b, hair_accum_pipeline_);
                return;
            }
            const std::vector<Batch>& opaque_batches = mirror ? *mirror->batches : main_batches;
            for (std::size_t bi = 0; opaque_phase && bi < opaque_batches.size(); ++bi) {
                const Batch& b = opaque_batches[bi];
                const Draw* d = b.first;
                const std::uint32_t variant = vertex_variant(d);
                rhi::PipelineHandle want = variant == kVertexSkinned       ? (d->material->double_sided ? skin_double_ : skin_cull_)
                                           : variant == kVertexLightmapped ? (d->material->double_sided ? lightmap_double_ : lightmap_cull_)
                                                                           : (d->material->double_sided ? opaque_double_ : opaque_cull_);
                if (d->material->surface_shader || d->material->vertex_stage)
                    if (const auto custom = surface_pipeline(d->material->surface_shader, d->material->vertex_stage, variant,
                                                             d->material->double_sided, MaterialBlend::Opaque))
                        want = custom;
                want = ms_pipe(want, a2c_of(*d->material));
                if (want) draw_batch(b, want, occlusion && !mirror && bi < occl_batches_ ? static_cast<int>(bi) : -1);
            }
            if (!blended_phase || mirror) return;
            // Blended geometry after every opaque draw (and the decals), far to near.
            for (const Batch& b : transparent_batches) {
                const Draw* d = b.first;
                rhi::PipelineHandle want = blend_pipeline(d->material->blend, vertex_variant(d), d->material->double_sided);
                if (d->material->surface_shader || d->material->vertex_stage)
                    if (const auto custom = surface_pipeline(d->material->surface_shader, d->material->vertex_stage, vertex_variant(d),
                                                             d->material->double_sided, d->material->blend))
                        want = custom;
                want = ms_pipe(want, false);
                if (want) draw_batch(b, want);
            }
            if (!lines_.empty()) {
                pass.bind_pipeline(ms_pipe(line_pipeline_, false));
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, raster_vp);
                pass.bind_vertex_buffer(0, line_buffer_);
                pass.draw(static_cast<std::uint32_t>(lines_.size()));
            }
    };
    // Clouds and volumetric fog are composited between the opaque and blended passes (ADR-0119).
    const bool split_forward = !decal_draws.empty() || !water_draws.empty() || !mirror_draws.empty() || fog || clouds;
    // Planar reflection (ADR-0260): the opaque scene and sky from the mirrored camera, before the
    // main view, at planar_reflection_scale of the render size. Only when water is drawn.
    RGTexture planar_tex{};
    facts_.planar = false;
    if (planar && (planar_mirror || !water_draws.empty())) {
        const float scale = S.planar_reflection_scale;
        const auto pw = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(rw) * scale + 0.5f));
        const auto ph = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(rh) * scale + 0.5f));
        planar_tex = graph.create_texture("planar_reflection", color_desc(hdr_format_, pw, ph));
        rhi::TextureDesc pd = color_desc(depth_format_, pw, ph);
        pd.usage = rhi::TextureUsageDepthTarget;
        const RGTexture planar_depth = graph.create_texture("planar_reflection_depth", pd);
        facts_.planar = true;
        facts_.planar_width = pw;
        facts_.planar_height = ph;
        facts_.planar_draws = stats_.planar_reflection_draws;
        facts_.planar_plane = planar->height;
        facts_.planar_mirror = planar_mirror != nullptr;
        graph.add_pass(
            "planar_reflection",
            [&, planar_tex, planar_depth](PassBuilder& b) {
                if (shadow_map.valid()) b.read(shadow_map);
                if (local_shadow_map.valid()) b.read(local_shadow_map);
                if (rain_map.valid()) b.read(rain_map);
                if (hair_layers.valid()) {
                    b.read(hair_depth);
                    b.read(hair_layers);
                }
                b.write_color(planar_tex, rhi::LoadOp::Clear, env_.clear_color);
                b.write_depth(planar_depth, rhi::LoadOp::Clear, far_depth());
            },
            [&, pw, ph](PassContext& ctx) {
                PlanarPass mp{planar->view_proj, inverse(planar->sky_view_proj), lighting, &scratch_->reflected_batches};
                mp.lighting.camera_pos = Vec4(planar->position, 0.0f); // no screen-space occlusion
                mp.lighting.camera_forward = Vec4(planar->forward, lighting.camera_forward.w);
                mp.lighting.screen.x = 1.0f / static_cast<float>(pw);
                mp.lighting.screen.y = 1.0f / static_cast<float>(ph);
                // ADR-0282: one cluster holding the lights that reach the reflected side.
                mp.lighting.ground_color.w = reflection_lights > 0 ? 1.0f : 0.0f;
                mp.lighting.cluster_grid = {1.0f, 1.0f, 1.0f, static_cast<float>(reflection_lights)};
                mp.lighting.cluster_depth = {lighting.cluster_depth.x, 0.0f, static_cast<float>(reflection_cluster_base), 0.0f};
                mp.lighting.volumetric.w = 0.0f;
                mp.lighting.ssr_params.x = 0.0f;
                mp.lighting.ssgi_params.x = 0.0f;
                mp.lighting.view_params.y = 0.0f; // reflected strands keep the dithered coverage
                forward_body(ctx, true, false, &mp);
            });
    }
    graph.add_pass(
        "forward",
        [&](PassBuilder& b) {
            if (shadow_map.valid()) b.read(shadow_map);
            if (local_shadow_map.valid()) b.read(local_shadow_map);
            if (rain_map.valid()) b.read(rain_map);
            if (hair_layers.valid()) {
                b.read(hair_depth);
                b.read(hair_layers);
            }
            if (ao.valid()) b.read(ao);
            if (msaa > 1) {
                b.write_color_resolved(hdr_ms, hdr, rhi::LoadOp::Clear, env_.clear_color);
                b.write_depth(depth_ms, rhi::LoadOp::Clear, far_depth(), false);
            } else {
                b.write_color(hdr, rhi::LoadOp::Clear, env_.clear_color);
                b.write_depth(depth, prepass ? rhi::LoadOp::Load : rhi::LoadOp::Clear, far_depth());
            }
        },
        [&](PassContext& ctx) { forward_body(ctx, true, !split_forward); });
    if (split_forward && !decal_draws.empty()) {
        const Mat4 inv_view_proj = inverse(view_proj);
        graph.add_pass(
            "decals",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(hdr, rhi::LoadOp::Load);
            },
            [&, inv_view_proj, view_proj, rw, rh](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                rhi::PipelineHandle bound{};
                for (const Decal* d : decal_draws) {
                    const rhi::PipelineHandle want = decal_pipelines_[static_cast<std::size_t>(d->blend)];
                    if (!(bound == want)) {
                        pass.bind_pipeline(want);
                        bound = want;
                    }
                    const DecalFrameUniforms fu{view_proj * d->transform};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, fu);
                    DecalUniforms du{};
                    du.inv_view_proj = inv_view_proj;
                    du.world_to_decal = inverse(d->transform);
                    du.color = d->color.vec();
                    du.uv = d->uv;
                    const float angle = std::isfinite(d->angle_fade) ? std::clamp(d->angle_fade, 0.0f, 1.0f) : 0.0f;
                    du.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), static_cast<float>(d->blend), angle};
                    const float fade = std::isfinite(d->depth_fade) ? std::clamp(d->depth_fade, 0.0f, 1.0f) : 0.0f;
                    du.axis = Vec4(normalize(d->transform.transform_vector({0, 0, -1})), fade);
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, du);
                    pass.bind_texture(rhi::ShaderStage::Fragment, 0, d->texture ? d->texture : ctx_.white(),
                                      d->nearest_filter ? ctx_.nearest_clamp() : ctx_.linear_clamp());
                    pass.bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                    pass.draw(36);
                }
            });
    }
    // Mirrors (ADR-0282): after opaque geometry and decals, before fog and blended draws, tested
    // against the opaque depth in the shader. The mirror holding the planar view samples it;
    // the others show their fallback sheen.
    stats_.mirror_surfaces = static_cast<std::uint32_t>(mirror_draws.size());
    stats_.mirror_reflection = planar_mirror != nullptr && planar_tex.valid();
    facts_.mirrors_drawn = stats_.mirror_surfaces;
    if (!mirror_draws.empty()) {
        graph.add_pass(
            "mirrors",
            [&](PassBuilder& b) {
                b.read(depth);
                if (planar_tex.valid() && planar_mirror) b.read(planar_tex);
                b.write_color(hdr, rhi::LoadOp::Load);
            },
            [&, rw, rh, planar_tex](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                pass.bind_pipeline(mirror_pipeline_);
                const bool has_planar = planar_tex.valid() && planar_mirror;
                pass.bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 1, has_planar ? ctx.texture(planar_tex) : ctx_.black(), ctx_.linear_clamp());
                for (const MirrorSurface* m : mirror_draws) {
                    MirrorFrameUniforms fu{};
                    fu.view_proj = raster_vp;
                    fu.center = Vec4(m->center, 0.0f);
                    fu.right = Vec4(cross(m->up, m->normal) * m->half_extent.x, 0.0f);
                    fu.up = Vec4(m->up * m->half_extent.y, 0.0f);
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, fu);
                    MirrorUniforms mu{};
                    const bool sampled = has_planar && m == planar_mirror;
                    mu.planar_vp = sampled ? planar->view_proj : Mat4{};
                    mu.tint = Vec4(m->tint.r, m->tint.g, m->tint.b, m->reflectance);
                    mu.fallback = Vec4(m->fallback.r, m->fallback.g, m->fallback.b, m->fog);
                    mu.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), sampled ? 1.0f : 0.0f, 0.0f};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, mu);
                    pass.draw(6);
                }
            });
    }
    // Reactive mask (ADR-0143): effects with no motion vectors (particles, water, precipitation)
    // also write how much they cover each pixel, and the TAA resolve trusts the current frame there.
    // Blended meshes opt in per material (Material::responsive, ADR-0187). Custom vertex stages
    // are skipped: the mask pass draws with the built-in vertex functions and would misplace them.
    const auto responsive_draw = [](const Draw* d) {
        return d->material->blend != MaterialBlend::Opaque && d->material->responsive > 0.0f && std::isfinite(d->material->responsive) &&
               !d->material->vertex_stage;
    };
    const auto mesh_variant = [&](const Draw* d) {
        return d->skinned ? kVertexSkinned : (env_.lightmap && d->mesh->lightmapped()) ? kVertexLightmapped : kVertexStatic;
    };
    const bool responsive_meshes = std::any_of(transparent_batches.begin(), transparent_batches.end(),
                                               [&](const Batch& b) { return responsive_draw(b.first); });
    bool reactive = taa && S.reactive_mask && !reactive_failed_ && S.reactive_max > 0.0f &&
                    (!water_draws.empty() || !particle_draws.empty() || precip_count > 0 || responsive_meshes);
    rhi::PipelineHandle reactive_pl[3][2]{}; // [particles, ribbons, water][alpha, additive]
    rhi::PipelineHandle reactive_mesh_pl[kVertexVariants][2]{}; // [variant][double sided], ADR-0187
    if (reactive) {
        const auto use = [&](Result<rhi::PipelineHandle> pl, rhi::PipelineHandle& slot) {
            if (!reactive) return;
            if (!pl) {
                GAMUT_LOG_WARN("render", "TAA reactive mask disabled: {}", pl.error().message);
                reactive_failed_ = true;
                reactive = false;
            } else slot = pl.value();
        };
        for (const ParticleBatch& b : particle_draws) {
            const int kind = b.ribbon ? 1 : 0, add = b.material.blend == ParticleBlend::Additive ? 1 : 0;
            if (!reactive_pl[kind][add]) use(reactive_pipeline(kind, add != 0), reactive_pl[kind][add]);
        }
        if (!water_draws.empty()) use(reactive_pipeline(2, false), reactive_pl[2][0]);
        for (const Batch& b : transparent_batches) {
            if (!responsive_draw(b.first)) continue;
            const std::uint32_t v = mesh_variant(b.first);
            const int ds = b.first->material->double_sided ? 1 : 0;
            if (!reactive_mesh_pl[v][ds]) use(reactive_mesh_pipeline(v, ds != 0), reactive_mesh_pl[v][ds]);
        }
        rhi::PipelineHandle rp{}, rs{};
        if (precip_count > 0) use(precipitation_pipeline(false, true), rp);
        if (precip_count > 0 && splash_count > 0) use(precipitation_pipeline(true, true), rs);
        if (reactive && precip_count > 0) {
            precip_pl = rp;
            if (splash_count > 0) splash_pl = rs;
        }
    }
    RGTexture reactive_tex, reactive_prev;
    bool reactive_written = false;
    {
        const std::uint32_t cur = history_index_ ^ 1u, prev = history_index_;
        reactive_valid_[cur] = false;
        if (reactive && !(reactive_[cur] && reactive_w_[cur] == rw && reactive_h_[cur] == rh)) {
            if (reactive_[cur]) dev.destroy(reactive_[cur]);
            rhi::TextureDesc d = color_desc(rhi::Format::R8_UNORM, rw, rh);
            d.name = cur == 0 ? "reactive_mask_a" : "reactive_mask_b";
            auto t = dev.create_texture(d);
            reactive_[cur] = t ? t.value() : rhi::TextureHandle{};
            reactive_w_[cur] = t ? rw : 0;
            reactive_h_[cur] = t ? rh : 0;
            if (!t) {
                GAMUT_LOG_WARN("render", "TAA reactive mask disabled: {}", t.error().message);
                reactive_failed_ = true;
                reactive = false;
            }
        }
        if (reactive) {
            reactive_tex = graph.import_texture("reactive_mask", reactive_[cur], color_desc(rhi::Format::R8_UNORM, rw, rh));
            reactive_valid_[cur] = true;
        }
        // Last frame's mask, sampled at the reprojected uv by the resolve (any resolution).
        if (taa && history_valid_ && reactive_valid_[prev] && reactive_[prev])
            reactive_prev = graph.import_texture("reactive_mask_prev", reactive_[prev],
                                                 color_desc(rhi::Format::R8_UNORM, reactive_w_[prev], reactive_h_[prev]));
    }
    // Called after write_color(hdr) so the mask is colour target 1; the first writer clears it.
    const auto write_reactive = [&](PassBuilder& b) {
        if (!reactive) return;
        b.write_color(reactive_tex, reactive_written ? rhi::LoadOp::Load : rhi::LoadOp::Clear, {0, 0, 0, 0});
        reactive_written = true;
    };
    stats_.reactive_mask = reactive;
    facts_.reactive_mask = reactive;
    if (!water_draws.empty()) {
        // Refraction source: the opaque scene before any water is drawn.
        const RGTexture water_scene = graph.create_texture("water_scene", color_desc(hdr_format_, rw, rh));
        graph.add_pass(
            "water_scene_copy",
            [&](PassBuilder& b) {
                b.read(hdr);
                b.write_color(water_scene, rhi::LoadOp::Clear);
                b.no_raster();
            },
            [&, water_scene](PassContext& ctx) { ctx.cmd.blit(ctx.texture(hdr), ctx.texture(water_scene), rhi::Filter::Nearest); });
        const EnvironmentMap* wenv = env_.environment_map && env_.environment_map->cube() ? env_.environment_map : nullptr;
        WaterUniforms base{};
        base.inv_view_proj = inverse(view_proj);
        // water.frag wants the direction towards the sun; lighting.sun_dir is the way light travels.
        base.sun_dir = {-lighting.sun_dir.x, -lighting.sun_dir.y, -lighting.sun_dir.z, lighting.sun_dir.w};
        base.sun_color = lighting.sun_color;
        base.params = {0, 0, wenv ? 1.0f : 0.0f, wenv ? static_cast<float>(wenv->mip_count() - 1) : 0.0f};
        base.env = {std::isfinite(env_.environment_intensity) ? std::max(env_.environment_intensity, 0.0f) : 1.0f,
                    std::isfinite(env_.environment_rotation) ? env_.environment_rotation : 0.0f, 0, 0};
        base.sky = lighting.sky_color;
        base.horizon = lighting.horizon_color;
        base.ground = lighting.ground_color;
        base.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), 0, 0};
        base.fog_color = plain_fog;
        base.fog_params = lighting.fog_params;
        base.view_proj = view_proj;
        const bool ssr = S.screen_space_reflections;
        base.ssr = {ssr ? static_cast<float>(S.ssr_steps) : 0.0f, S.ssr_max_distance, S.ssr_thickness, 1.0f};
        facts_.ssr = ssr;
        if (planar_tex.valid()) base.planar_vp = planar->view_proj;
        // ADR-1349: the sun cascades shade the surface like opaque geometry.
        base.shadow_on = {shadow_map.valid() && lighting.sun_dir.w > 0.5f ? 1.0f : 0.0f, 0, 0, 0};
        base.camera_forward = lighting.camera_forward;
        base.shadow_params = lighting.shadow_params;
        base.cascade_params = lighting.cascade_params;
        base.cascade_splits = lighting.cascade_splits;
        base.cascade_texel = lighting.cascade_texel;
        for (int c = 0; c < 4; ++c) base.cascade_vp[c] = lighting.cascade_vp[c];
        facts_.water_shadows = base.shadow_on.x > 0.5f;
        auto frame_of = [&](const WaterSurface& w) {
            WaterFrameUniforms f{};
            f.view_proj = raster_vp;
            const float cells = static_cast<float>(w.resolution);
            f.center = Vec4(w.center, cells);
            f.extent = {w.half_extent.x, w.half_extent.y, 2.0f * std::max(w.half_extent.x, w.half_extent.y) / cells, w.yaw};
            for (std::size_t i = 0; i < 4; ++i) {
                const WaterWave& wave = w.waves[i];
                f.wave_a[i] = {wave.direction.x, wave.direction.y, wave.k, wave.phase};
                f.wave_b[i] = {wave.amplitude, wave.q, 0, 0};
            }
            if (w.ocean) {
                // Displacement mip whose texel matches about two grid cells, so the grid does not alias.
                const float texel = w.ocean->tile_size / static_cast<float>(w.ocean->n);
                const float lod = std::max(0.0f, std::log2(std::max(f.extent.z / texel, 1e-6f)));
                f.ocean = {1.0f / w.ocean->tile_size, lod, 0, 0};
            }
            return f;
        };
        auto ocean_textures = [this, slots = water_ocean_slot](std::size_t i) {
            const int s = slots[i];
            if (s < 0) return std::pair{ctx_.black(), ctx_.black()};
            return std::pair{ocean_textures_[static_cast<std::size_t>(s)].displacement, ocean_textures_[static_cast<std::size_t>(s)].normal};
        };
        graph.add_pass(
            "water",
            [&](PassBuilder& b) {
                b.read(water_scene);
                b.read(depth);
                if (planar_tex.valid()) b.read(planar_tex);
                if (shadow_map.valid()) b.read(shadow_map);
                b.write_color(hdr, rhi::LoadOp::Load);
                write_reactive(b);
            },
            [&, base, frame_of, ocean_textures, wenv, water_scene, planar_tex](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                pass.bind_pipeline(reactive ? reactive_pl[2][0] : water_pipeline_);
                pass.bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(water_scene), ctx_.linear_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 2, wenv ? wenv->cube() : ctx_.black_cube(), ctx_.linear_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 3, planar_tex.valid() ? ctx.texture(planar_tex) : ctx_.black(),
                                  ctx_.linear_clamp());
                pass.bind_texture(rhi::ShaderStage::Fragment, 5, shadow_map.valid() ? ctx.texture(shadow_map) : no_shadow_,
                                  ctx_.shadow_compare());
                for (std::size_t di = 0; di < water_draws.size(); ++di) {
                    const WaterSurface* w = water_draws[di];
                    const WaterFrameUniforms f = frame_of(*w);
                    const auto [ocean_disp, ocean_normal] = ocean_textures(di);
                    pass.bind_texture(rhi::ShaderStage::Vertex, 0, ocean_disp, ctx_.linear_repeat());
                    pass.bind_texture(rhi::ShaderStage::Fragment, 4, ocean_normal, ctx_.linear_repeat());
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, f);
                    WaterUniforms u = base;
                    u.camera = Vec4(camera_.position, w->time);
                    u.shallow = {w->shallow_color.r, w->shallow_color.g, w->shallow_color.b, w->clarity};
                    u.deep = {w->deep_color.r, w->deep_color.g, w->deep_color.b, w->foam};
                    u.params.x = w->refraction;
                    u.params.y = w->roughness;
                    u.env.z = w->center.y;
                    // ADR-0260: surfaces at the reflection's height sample it; others keep SSR.
                    const bool mirrored = planar_tex.valid() && !planar_mirror && w->planar_reflection && std::fabs(w->center.y - planar->height) < 1e-3f;
                    u.planar = {mirrored ? 1.0f : 0.0f, 0.5f * w->refraction + 0.01f, 0, 0};
                    u.ocean = f.ocean;
                    for (std::size_t i = 0; i < 4; ++i) {
                        u.wave_a[i] = f.wave_a[i];
                        u.wave_b[i] = f.wave_b[i];
                    }
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, u);
                    pass.draw(6u * w->resolution * w->resolution);
                }
            });
        graph.add_pass(
            "water_depth",
            [&](PassBuilder& b) { b.write_depth(depth, rhi::LoadOp::Load, far_depth()); },
            [&, frame_of, ocean_textures](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                pass.bind_pipeline(water_depth_pipeline_);
                for (std::size_t di = 0; di < water_draws.size(); ++di) {
                    const WaterSurface* w = water_draws[di];
                    pass.bind_texture(rhi::ShaderStage::Vertex, 0, ocean_textures(di).first, ctx_.linear_repeat());
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame_of(*w));
                    pass.draw(6u * w->resolution * w->resolution);
                }
            });
    }
    if (clouds) {
        const RGTexture cloud_tex = graph.create_texture("clouds", color_desc(rhi::Format::RGBA16_FLOAT, cloud_w, cloud_h));
        graph.add_pass(
            "clouds",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(cloud_tex, rhi::LoadOp::DontCare);
            },
            [&, pl = cloud_march_pl](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, cloud_u);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
        graph.add_pass(
            "clouds_apply",
            [&](PassBuilder& b) {
                b.read(cloud_tex);
                b.read(depth);
                b.write_color(hdr, rhi::LoadOp::Load);
            },
            [&, pl = cloud_apply_pl, cloud_tex](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, cloud_apply_u);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(cloud_tex), ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
    }

    if (fog) {
        const auto* pfog = &fog_u;
        graph.add_pass(
            "fog_inject",
            [&](PassBuilder& b) {
                if (shadow_map.valid()) b.read(shadow_map);
                if (local_shadow_map.valid()) b.read(local_shadow_map);
                b.no_raster();
                b.side_effect();
            },
            [&, pfog](PassContext& ctx) {
                const rhi::BufferHandle inject_rw[] = {fog_froxels_[fog_cur]};
                rhi::ComputePass cp = ctx.cmd.begin_compute_pass(inject_rw);
                if (!cp.active()) return;
                cp.bind_pipeline(fog_inject_);
                cp.bind_texture(0, shadow_map.valid() ? ctx.texture(shadow_map) : no_shadow_, ctx_.shadow_compare());
                cp.bind_texture(1, local_shadow_map.valid() ? ctx.texture(local_shadow_map) : no_shadow_, ctx_.shadow_compare());
                cp.bind_storage_buffer(0, light_buffer_);
                cp.bind_storage_buffer(1, cluster_buffer_);
                cp.bind_storage_buffer(2, fog_froxels_[fog_prev]);
                cp.bind_storage_buffer(3, cookie_buffer_);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, *pfog);
                cp.dispatch((fog_dims[0] + 3) / 4, (fog_dims[1] + 3) / 4, (fog_dims[2] + 3) / 4);
                cp.end();
                const rhi::BufferHandle integrate_rw[] = {fog_integrated_};
                rhi::ComputePass ip = ctx.cmd.begin_compute_pass(integrate_rw);
                if (!ip.active()) return;
                ip.bind_pipeline(fog_integrate_);
                ip.bind_storage_buffer(0, fog_froxels_[fog_cur]);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, *pfog);
                ip.dispatch((fog_dims[0] + 7) / 8, (fog_dims[1] + 7) / 8);
                ip.end();
            });
        auto apply_pl = post_pipeline(depth_reader("fog_apply.frag").c_str(), hdr_format_, rhi::BlendMode::PremultipliedAlpha);
        if (!apply_pl) return std::move(apply_pl).error();
        graph.add_pass(
            "fog_apply",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(hdr, rhi::LoadOp::Load);
            },
            [&, pl = apply_pl.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, fog_apply_u);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->bind_storage_buffer(rhi::ShaderStage::Fragment, 0, fog_integrated_);
                ctx.pass->draw(3);
            });
    }

    // Anti-aliased strands (ADR-0988): the strand fragments the forward pass left out (partly
    // covered pixels) are blended order-independently over the opaque scene, after fog like other
    // blended geometry: nearest strand distance, product of (1 - alpha), weighted colour sum, then
    // the composite.
    if (hair_blend_active_ && !F.hair_blend_batches.empty()) {
        rhi::TextureDesc fd = color_desc(depth_format_, rw, rh);
        fd.usage = rhi::TextureUsageDepthTarget;
        const RGTexture hair_front_depth = graph.create_texture("hair_front_depth", fd);
        hair_front = graph.create_texture("hair_front", color_desc(rhi::Format::R32_FLOAT, rw, rh));
        const RGTexture hair_trans = graph.create_texture("hair_transmittance", color_desc(rhi::Format::R16_FLOAT, rw, rh));
        const RGTexture hair_accum = graph.create_texture("hair_accumulate", color_desc(rhi::Format::RGBA16_FLOAT, rw, rh));
        const auto draw_strands = [&, raster_vp](PassContext& ctx, rhi::PipelineHandle pipeline, float mode) {
            rhi::RenderPass& pass = *ctx.pass;
            pass.bind_pipeline(pipeline);
            FrameUniforms frame{raster_vp};
            ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
            const Vec4 hu(lighting.camera_pos.x, lighting.camera_pos.y, lighting.camera_pos.z, mode);
            ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, hu);
            pass.bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
            for (const Batch& b : F.hair_blend_batches) {
                const Draw* d = b.first;
                push_vertex_material(ctx.cmd, *d->material, false);
                pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                pass.bind_vertex_buffer(2, d->mesh->skin);
                pass.bind_vertex_buffer(0, d->mesh->vertices);
                pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, vg_runs_of(*d));
            }
        };
        graph.add_pass(
            "hair_front",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(hair_front, rhi::LoadOp::Clear, {1e9f, 0, 0, 0});
                b.write_depth(hair_front_depth, rhi::LoadOp::Clear, far_depth(), false);
            },
            [&, draw_strands](PassContext& ctx) { draw_strands(ctx, hair_front_pipeline_, 0.0f); });
        graph.add_pass(
            "hair_coverage",
            [&](PassBuilder& b) {
                b.read(depth);
                b.write_color(hair_trans, rhi::LoadOp::Clear, {1, 1, 1, 1});
            },
            [&, draw_strands](PassContext& ctx) { draw_strands(ctx, hair_coverage_pipeline_, 1.0f); });
        graph.add_pass(
            "hair_accumulate",
            [&](PassBuilder& b) {
                if (shadow_map.valid()) b.read(shadow_map);
                if (local_shadow_map.valid()) b.read(local_shadow_map);
                if (rain_map.valid()) b.read(rain_map);
                if (hair_layers.valid()) {
                    b.read(hair_depth);
                    b.read(hair_layers);
                }
                if (ao.valid()) b.read(ao);
                b.read(depth);
                b.read(hair_front);
                b.write_color(hair_accum, rhi::LoadOp::Clear, {0, 0, 0, 0});
            },
            [&](PassContext& ctx) { forward_body(ctx, false, false, nullptr, true); });
        graph.add_pass(
            "hair_resolve",
            [&](PassBuilder& b) {
                b.read(hair_accum);
                b.read(hair_trans);
                b.write_color(hdr, rhi::LoadOp::Load);
            },
            [&, hair_accum, hair_trans](PassContext& ctx) {
                auto pl = post_pipeline("hair_resolve.frag", hdr_format_, rhi::BlendMode::PremultipliedAlpha);
                if (!pl) return;
                ctx.pass->bind_pipeline(pl.value());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(hair_accum), ctx_.nearest_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(hair_trans), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
    }

    // Blended geometry after the cloud and fog composites (ADR-0119): those are resolved by the
    // opaque depth, and each blended fragment fetches the fog in front of it instead.
    if (split_forward) {
        graph.add_pass(
            "forward_blended",
            [&](PassBuilder& b) {
                if (shadow_map.valid()) b.read(shadow_map);
                if (local_shadow_map.valid()) b.read(local_shadow_map);
                if (rain_map.valid()) b.read(rain_map);
                if (hair_layers.valid()) {
                    b.read(hair_depth);
                    b.read(hair_layers);
                }
                if (ao.valid()) b.read(ao);
                b.write_color(hdr, rhi::LoadOp::Load);
                b.write_depth(depth, rhi::LoadOp::Load, far_depth());
            },
            [&](PassContext& ctx) { forward_body(ctx, false, true); });
    }

    // Responsive blended meshes (ADR-0187) write the reactive mask over their coverage, after all
    // blended geometry; depth-tested in the shader against the opaque depth.
    if (reactive && responsive_meshes) {
        graph.add_pass(
            "reactive_meshes",
            [&](PassBuilder& b) {
                b.read(depth);
                write_reactive(b);
            },
            [&](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                FrameUniforms frame{raster_vp};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
                const rhi::TextureHandle depth_tex = ctx.texture(depth);
                rhi::PipelineHandle bound{};
                for (const Batch& b : transparent_batches) {
                    const Draw* d = b.first;
                    if (!responsive_draw(d)) continue;
                    const std::uint32_t v = mesh_variant(d);
                    const rhi::PipelineHandle want = reactive_mesh_pl[v][d->material->double_sided ? 1 : 0];
                    if (!want) continue;
                    if (!(bound == want)) {
                        pass.bind_pipeline(want);
                        if (d->skinned) pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                        bound = want;
                    }
                    const Material& m = *d->material;
                    ReactiveMeshUniforms u{};
                    u.base_color = m.base_color.vec();
                    u.uv_transform = {m.uv_scale.x, m.uv_scale.y, m.uv_offset.x, m.uv_offset.y};
                    u.params = {std::clamp(m.responsive, 0.0f, 1.0f), m.alpha_cutoff, m.vertex_alpha_coverage_mask ? 1.0f : 0.0f,
                                m.blend == MaterialBlend::Additive ? 1.0f : 0.0f};
                    u.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), 0.0f, 0.0f};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, u);
                    const rhi::SamplerHandle tex_sampler = m.nearest_filter ? ctx_.nearest_repeat() : material_linear.value();
                    pass.bind_texture(rhi::ShaderStage::Fragment, 0, m.base_color_texture ? m.base_color_texture : ctx_.white(), tex_sampler);
                    pass.bind_texture(rhi::ShaderStage::Fragment, 1, depth_tex, ctx_.nearest_clamp());
                    if (d->skinned) {
                        pass.bind_vertex_buffer(2, d->mesh->skin);
                        pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                    }
                    pass.bind_vertex_buffer(0, d->mesh->vertices);
                    if (v == kVertexLightmapped) {
                        pass.bind_vertex_buffer(2, d->mesh->vertices); // see the main pass: no null slot 2
                        pass.bind_vertex_buffer(3, d->mesh->lightmap_uv);
                    }
                    pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                    pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                    draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, vg_runs_of(*d));
                    ++stats_.reactive_mesh_draws;
                }
            });
    }

    if (!gpu_jobs.empty() || !sort_jobs.empty()) {
        // Passes per sort: keys, local sort, then for each stage k > 256 the global steps
        // j = k/2 .. 256 and one shared-memory merge, then the gather.
        for (const GpuSortJob& job : sort_jobs) {
            std::uint32_t passes = 3;
            for (std::uint32_t k = 512; k <= job.u.meta[2]; k <<= 1)
                passes += static_cast<std::uint32_t>(std::countr_zero(k)) - 8u + 1u;
            stats_.gpu_particle_sort_passes += passes;
        }
        graph.add_pass(
            "gpu_particles",
            [&](PassBuilder& b) {
                b.read(depth);
                b.no_raster();
                b.side_effect();
            },
            [&](PassContext& ctx) {
                for (const GpuParticleJob& job : gpu_jobs) {
                    const GpuParticleState& st = *job.state;
                    const rhi::BufferHandle rw_buffers[] = {st.state, st.instances, st.trail, st.ribbon};
                    // Spawn, then update in a second compute pass so it sees the spawned slots.
                    for (std::uint32_t mode = job.spawns > 0 ? 0u : 1u; mode < 2; ++mode) {
                        rhi::ComputePass cp = ctx.cmd.begin_compute_pass(rw_buffers);
                        if (!cp.active()) return;
                        ParticleSimUniforms u = job.u;
                        u.meta[0] = mode;
                        u.meta[1] = mode == 0 ? job.spawns : st.capacity;
                        cp.bind_pipeline(particle_sim_);
                        cp.bind_texture(0, ctx.texture(depth), ctx_.nearest_clamp());
                        cp.bind_storage_buffer(0, st.spawns);
                        ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, u);
                        cp.dispatch((u.meta[1] + 63) / 64);
                        cp.end();
                    }
                }
                // Depth sort after the simulation wrote this frame's instances.
                for (const GpuSortJob& job : sort_jobs) {
                    const GpuParticleState& st = *job.state;
                    const rhi::BufferHandle rw_buffers[] = {st.pairs, st.sorted};
                    const std::uint32_t n = job.u.meta[2];
                    const auto run = [&](std::uint32_t mode, std::uint32_t k, std::uint32_t j, std::uint32_t threads) {
                        rhi::ComputePass cp = ctx.cmd.begin_compute_pass(rw_buffers);
                        if (!cp.active()) return false;
                        ParticleSortUniforms u = job.u;
                        u.meta[0] = mode;
                        u.step = {k, j, 0u, 0u};
                        cp.bind_pipeline(particle_sort_);
                        cp.bind_storage_buffer(0, st.instances);
                        ctx.cmd.push_uniforms(rhi::ShaderStage::Compute, 0, u);
                        cp.dispatch((threads + 255) / 256);
                        cp.end();
                        return true;
                    };
                    if (!run(0, 0, 0, n) || !run(1, 0, 0, n)) return;
                    for (std::uint32_t k = 512; k <= n; k <<= 1) {
                        for (std::uint32_t j = k >> 1; j >= 256; j >>= 1)
                            if (!run(2, k, j, n)) return;
                        if (!run(3, k, 0, n)) return;
                    }
                    if (!run(4, 0, 0, job.u.meta[1])) return;
                }
            });
    }

    if (!particle_draws.empty()) {
        ParticleFrameUniforms pf{};
        pf.view_proj = view_proj;
        const Mat4 cam_world = inverse(camera_.view);
        pf.right = Vec4(normalize(cam_world.transform_vector({1, 0, 0})), 0);
        pf.up = Vec4(normalize(cam_world.transform_vector({0, 1, 0})), 0);
        pf.eye = Vec4(camera_.position, 1);
        graph.add_pass(
            "particles",
            [&](PassBuilder& b) {
                b.read(depth);
                if (shadow_map.valid()) b.read(shadow_map);
                b.write_color(hdr, rhi::LoadOp::Load);
                write_reactive(b);
            },
            [&, pf, proj, rw, rh](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                const rhi::TextureHandle sun_shadow = shadow_map.valid() ? ctx.texture(shadow_map) : no_shadow_;
                const Vec4 amb_up = particle_ambient(lighting, 1.0f), amb_down = particle_ambient(lighting, -1.0f);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, pf);
                if (particle_buffer_) pass.bind_vertex_buffer(0, particle_buffer_);
                rhi::PipelineHandle bound{};
                for (const ParticleBatch& b : particle_draws) {
                    const bool add = b.material.blend == ParticleBlend::Additive;
                    const rhi::PipelineHandle want =
                        reactive ? reactive_pl[b.ribbon ? 1 : 0][add ? 1 : 0]
                                 : b.ribbon ? (add ? ribbon_additive_ : ribbon_alpha_) : (add ? particle_additive_ : particle_alpha_);
                    if (!(bound == want)) {
                        pass.bind_pipeline(want);
                        bound = want;
                    }
                    ParticleUniforms pu{};
                    pu.proj = {proj[3].z, proj[2].z, 0, 0};
                    pu.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh), 1.0f / std::max(b.material.softness, 1e-3f),
                                 add ? 1.0f : 0.0f};
                    pu.fog_color = plain_fog;
                    pu.fog_params = lighting.fog_params;
                    pu.view = {1.0f / proj[0].x, 1.0f / proj[1].y, 0, 0};
                    pu.volumetric = lighting.volumetric;
                    if (b.material.lit) {
                        pu.lit = {1.0f, shadow_map.valid() && lighting.sun_dir.w > 0.5f ? 1.0f : 0.0f, 0, 0};
                        pu.sun_dir = lighting.sun_dir;
                        pu.sun_color = lighting.sun_color;
                        pu.ambient_up = amb_up;
                        pu.ambient_down = amb_down;
                        pu.camera_pos = lighting.camera_pos;
                        pu.camera_forward = lighting.camera_forward;
                        pu.shadow_params = lighting.shadow_params;
                        pu.cascade_params = lighting.cascade_params;
                        pu.cascade_splits = lighting.cascade_splits;
                        for (int c = 0; c < 4; ++c) pu.cascade_vp[c] = lighting.cascade_vp[c];
                    }
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, pu);
                    pass.bind_texture(rhi::ShaderStage::Fragment, 2, sun_shadow, ctx_.shadow_compare());
                    pass.bind_storage_buffer(rhi::ShaderStage::Fragment, 0, fog_grid_buffer());
                    pass.bind_texture(rhi::ShaderStage::Fragment, 0, b.material.texture ? b.material.texture : ctx_.soft_particle(),
                                      ctx_.linear_clamp());
                    pass.bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                    if (b.buffer) pass.bind_vertex_buffer(0, b.buffer);
                    else pass.bind_vertex_buffer(0, particle_buffer_, b.offset * static_cast<std::uint32_t>(sizeof(ParticleInstance)));
                    if (b.index) {
                        pass.bind_index_buffer(b.index, rhi::IndexType::U32);
                        pass.draw_indexed(b.count, 1);
                    } else if (b.ribbon) pass.draw(b.count, 1);
                    else pass.draw(6, b.count);
                }
            });
    }

    if (precip_count > 0) {
        graph.add_pass(
            "precipitation",
            [&](PassBuilder& b) {
                b.read(depth);
                if (rain_map.valid()) b.read(rain_map);
                if (hair_layers.valid()) {
                    b.read(hair_depth);
                    b.read(hair_layers);
                }
                b.write_color(hdr, rhi::LoadOp::Load);
                write_reactive(b);
            },
            [&, pl = precip_pl, precip_count, splash_count, splash_pl](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, precip_u);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, precip_fu);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, rain_map.valid() ? ctx.texture(rain_map) : no_shadow_, ctx_.shadow_compare());
                ctx.pass->bind_storage_buffer(rhi::ShaderStage::Fragment, 0, fog_grid_buffer());
                ctx.pass->draw(6, precip_count);
                if (splash_count > 0) {
                    ctx.pass->bind_pipeline(splash_pl);
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, splash_u);
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, splash_fu);
                    ctx.pass->bind_texture(rhi::ShaderStage::Vertex, 0, ctx.texture(rain_map), ctx_.nearest_clamp());
                    ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(depth), ctx_.nearest_clamp());
                    ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(rain_map), ctx_.shadow_compare());
                    ctx.pass->bind_storage_buffer(rhi::ShaderStage::Fragment, 0, fog_grid_buffer());
                    ctx.pass->draw(6, splash_count);
                }
            });
    }

    // TAA resolve into the persistent history; everything after reads the resolved image.
    RGTexture scene_color = hdr;
    std::uint32_t scene_w = rw, scene_h = rh; // size of scene_color
    if (taa) {
        const std::uint32_t cur = history_index_ ^ 1u, prev = history_index_;
        const std::uint32_t hw = upscale ? width : rw, hh = upscale ? height : rh;
        GAMUT_TRY_STATUS(ensure_history(cur, hw, hh));
        if (!history_[prev]) GAMUT_TRY_STATUS(ensure_history(prev, hw, hh)); // steady texture count from frame one
        const bool have_prev = history_valid_ && history_[prev];
        auto taa_pl = post_pipeline(depth_reader(upscale ? "taa_upscale.frag" : "taa.frag").c_str(), hdr_format_, rhi::BlendMode::Opaque, depth_history_format_);
        if (!taa_pl) return std::move(taa_pl).error();
        TaaUpscaleUniforms tu{};
        tu.reproject = prev_view_proj_ * inverse(view_proj_unjittered);
        const bool object_motion = have_prev && (!motion_batches.empty() || !vertex_motion_batches.empty());
        // Clip box width (in standard deviations): the upscaler's 3x3 render-texel neighbourhood spans
        // several output pixels, so a native-width box clips away detail the history reconstructed
        // from earlier jitter positions (ADR-0142: 2.0 measured best, also under camera motion).
        // ADR-1292: a rise in render resolution restarts the current-frame weight at 1/2 (1/(n+2)).
        if (have_prev && (rw > taa_prev_rw_ || rh > taa_prev_rh_) && taa_prev_rw_ > 0) taa_rescale_age_ = 0;
        if (have_prev && taa_zoom_recover_) taa_rescale_age_ = 0; // ADR-1654: the history was magnified
        taa_zoom_recover_ = false;
        taa_prev_rw_ = rw;
        taa_prev_rh_ = rh;
        float blend = S.taa_blend;
        if (S.taa_rescale_recovery && have_prev && taa_rescale_age_ != ~0u) {
            blend = std::max(blend, 1.0f / static_cast<float>(taa_rescale_age_ + 2u));
            stats_.taa_rescale_recovery = blend > S.taa_blend;
            if (blend <= S.taa_blend) taa_rescale_age_ = ~0u;
            else ++taa_rescale_age_;
        }
        tu.params = {blend, have_prev ? 1.0f : 0.0f, upscale ? 2.0f : 1.25f, object_motion ? 1.0f : 0.0f};
        tu.screen = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh),
                     1.0f / static_cast<float>(have_prev ? history_w_[prev] : hw),
                     1.0f / static_cast<float>(have_prev ? history_h_[prev] : hh)};
        // Render pixels are y-down; the projection jitter is y-up (NDC).
        tu.jitter = {jitter.x, -jitter.y, static_cast<float>(rw), static_cast<float>(rh)};
        tu.output = {1.0f / static_cast<float>(hw), 1.0f / static_cast<float>(hh), static_cast<float>(hw),
                     static_cast<float>(hh)};
        // y: reactive mask bound, z: current-frame weight at a fully reactive pixel (ADR-0143).
        // w: last frame's mask bound (reprojected).
        tu.quant = {hdr_quant, reactive ? 1.0f : 0.0f, S.reactive_max, reactive_prev.valid() ? 1.0f : 0.0f};
        {
            // ADR-0147: linear depth L = 1 / (a d + b) for the 0..1 perspective depth d, and FSR2's
            // separation tolerance Ksep * Kfov * half width (per unit depth), floored at 0.5 % for R16F
            // storage and depth-buffer precision.
            const float p22 = proj_unjittered[2].z, p23 = proj_unjittered[3].z;
            const float tx = 1.0f / proj_unjittered[0].x, ty = 1.0f / proj_unjittered[1].y;
            const float kfov = std::sqrt(1.0f + tx * tx + ty * ty);
            const float tolerance = std::max(1.37e-5f * kfov * 0.5f * static_cast<float>(hw), 0.005f);
            // The coefficients are set on every frame, also without a history: this frame's linear
            // depth is next frame's comparison.
            // Orthographic (docs/RENDERING_ARTIFACTS.md D4): d = p22 z + p23, so L = -z = (p23 - d) / p22,
            // flagged to the shader by a negative tolerance. Previously disocclusion was off there and
            // uncovered surfaces kept the occluder's history (revealed MAE 13x perspective's).
            const bool perspective = proj_unjittered[2].w < 0.0f;
            const bool ortho = !perspective && std::abs(proj_unjittered[2].w) < 1e-12f && std::abs(p22) > 1e-12f;
            const bool linear = depth_history_format_ != rhi::Format::RGBA8_UNORM &&
                                ((perspective && std::abs(p23) > 1e-12f) || ortho);
            const bool usable = linear && have_prev && depth_history_[prev];
            const float strength = usable ? S.taa_disocclusion : 0.0f;
            if (ortho && linear)
                tu.depth_clip = {strength, -1.0f / p22, p23 / p22, -0.01f}; // no fov term: footprint is depth-independent
            else
                tu.depth_clip = {strength, linear ? 1.0f / p23 : 0.0f, linear ? p22 / p23 : 1.0f, tolerance};
            stats_.taa_disocclusion = strength > 0.0f;
            // ADR-0148: a lock lasts 8 frames unless the ridge is seen again (FSR2: one jitter period;
            // the upscaler's longer periods, 32 frames at half resolution, held vanished wires too long).
            // Only where the depth disocclusion test above can run: it is what drops a lock on a surface
            // the feature uncovered. Orthographic views (Top, Front, Side) have no perspective linear
            // depth, so a small object that moved away kept its unclipped history for the whole lock.
            const bool lockable = usable;
            const float lock = lockable ? S.taa_thin_features : 0.0f;
            tu.lock = {lock, 1.0f / 8.0f, 1.05f, lock > 0.0f ? std::max(S.taa_lock_luma_ratio, 0.0f) : 0.0f};
            // ADR-1296: the upscaler weights this frame by mix(5 %, 100 %, w), w its nearest sample's kernel
            // weight, scaled so the mean over the jitter equals the old blend's mean of (0.3 + 0.7 w): the
            // response to change stays the same while samples close to the output pixel count more.
            float spatial = 0.0f;
            constexpr float kFloor = 0.05f;
            if (upscale && S.taa_upscale_spatial_weight) {
                const auto axis = [](float r) {
                    // mean of exp(-1.5 x^2) over x uniform in [-r/2, r/2] (r: output pixels per render pixel)
                    const float k = std::sqrt(1.5f);
                    return r <= 1e-3f ? 1.0f : std::sqrt(3.14159265f) / k * std::erf(k * 0.5f * r) / r;
                };
                const float mean_w = axis(static_cast<float>(width) / static_cast<float>(rw)) *
                                     axis(static_cast<float>(height) / static_cast<float>(rh));
                spatial = (0.3f + 0.7f * mean_w) / (kFloor + (1.0f - kFloor) * mean_w);
            }
            tu.ring = {std::max(S.taa_ring_rejection_px, 0.0f), spatial, spatial > 0.0f ? 1.0f : 0.0f, kFloor};
            // ADR-1298: the native resolve reads y as its peak resample weight (the upscaler's y and z
            // are the spatial weighting above).
            if (!upscale) tu.ring.y = std::clamp(S.taa_resample_weight, 0.0f, 1.0f);
            stats_.taa_thin_features = lock > 0.0f;
        }
        scene_w = hw;
        scene_h = hh;
        const RGTexture resolved = graph.import_texture("taa_resolved", history_[cur], color_desc(hdr_format_, hw, hh));
        const RGTexture depth_resolved =
            graph.import_texture("taa_depth_history", depth_history_[cur], color_desc(depth_history_format_, hw, hh));
        RGTexture motion;
        if (object_motion) {
            rhi::TextureDesc md = color_desc(rhi::Format::RG16_FLOAT, rw, rh);
            md.name = "motion_vectors";
            motion = graph.create_texture("motion_vectors", md);
            graph.add_pass(
                "motion_vectors",
                [&](PassBuilder& b) {
                    b.write_color(motion, rhi::LoadOp::Clear, {0, 0, 0, 0});
                    b.write_depth(depth, rhi::LoadOp::Load, far_depth());
                },
                [this, &motion_batches, &vertex_motion_batches, &bind_shader_textures, raster_vp](PassContext& ctx) {
                    rhi::RenderPass& pass = *ctx.pass;
                    const MotionUniforms mu{raster_vp, prev_view_proj_};
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, mu);
                    rhi::PipelineHandle bound{};
                    // Vertex functions (ADR-0244): the stage's motion variant runs the function at this
                    // and the previous frame's clock and model.
                    for (const Batch& b : vertex_motion_batches) {
                        const Draw* d = b.first;
                        const std::uint32_t kind = b.buffer ? 2u : d->skinned ? 1u : 0u;
                        const rhi::PipelineHandle want = surface_motion_pipeline(*d->material->vertex_stage, kind, d->material->double_sided);
                        if (!want) continue;
                        if (!(bound == want)) {
                            pass.bind_pipeline(want);
                            bound = want;
                        }
                        push_vertex_material(ctx.cmd, *d->material, false);
                        bind_shader_textures(pass, *d->material, false);
                        if (d->skinned) {
                            pass.bind_vertex_buffer(2, d->mesh->skin);
                            pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                        }
                        pass.bind_vertex_buffer(0, d->mesh->vertices);
                        if (b.buffer) pass.bind_vertex_buffer(1, b.buffer, b.instance_offset * kInstanceStride);
                        else pass.bind_vertex_buffer(1, vertex_motion_buffer_, b.instance_offset * static_cast<std::uint32_t>(sizeof(VertexMotionInstance)));
                        pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                        draw_mesh_lod(pass, *d->mesh, b.lod, b.instance_count, vg_runs_of(*d));
                    }
                    bound = {};
                    for (const auto& b : motion_batches) {
                        const Draw* d = b.first;
                        const std::size_t variant = (d->material->alpha_cutoff > 0.0f ? 4u : 0u) + (d->skinned ? 2u : 0u) +
                                                    (d->material->double_sided ? 1u : 0u);
                        const rhi::PipelineHandle want = motion_pipelines_[variant];
                        if (!(bound == want)) {
                            pass.bind_pipeline(want);
                            if (d->skinned) pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                            bound = want;
                        }
                        if (d->skinned) {
                            pass.bind_vertex_buffer(2, d->mesh->skin);
                            pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                        }
                        pass.bind_vertex_buffer(0, d->mesh->vertices);
                        pass.bind_vertex_buffer(1, motion_buffer_, b.instance_offset * static_cast<std::uint32_t>(sizeof(MotionInstance)));
                        pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                        draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, vg_runs_of(*d));
                    }
                });
        }
        RGTexture previous, depth_previous;
        if (have_prev)
            previous = graph.import_texture("taa_history", history_[prev],
                                            color_desc(hdr_format_, history_w_[prev], history_h_[prev]));
        if (tu.depth_clip.x > 0.0f || tu.lock.x > 0.0f)
            depth_previous = graph.import_texture("taa_depth_history_prev", depth_history_[prev],
                                                  color_desc(depth_history_format_, history_w_[prev], history_h_[prev]));
        graph.add_pass(
            "taa",
            [&](PassBuilder& b) {
                b.read(hdr);
                b.read(depth);
                if (previous.valid()) b.read(previous);
                if (motion.valid()) b.read(motion);
                if (reactive_tex.valid()) b.read(reactive_tex);
                if (reactive_prev.valid()) b.read(reactive_prev);
                if (depth_previous.valid()) b.read(depth_previous);
                b.write_color(resolved, rhi::LoadOp::DontCare);
                b.write_color(depth_resolved, rhi::LoadOp::DontCare);
            },
            [this, hdr, depth, previous, motion, reactive_tex, reactive_prev, depth_previous, tu, upscale,
             pl = taa_pl.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                if (upscale) ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, tu);
                else
                    ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0,
                                          TaaUniforms{tu.reproject, tu.params, tu.screen, tu.quant, tu.depth_clip, tu.lock, tu.ring});
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(hdr), ctx_.nearest_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1,
                                       previous.valid() ? ctx.texture(previous) : ctx.texture(hdr), ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 2, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 3, motion.valid() ? ctx.texture(motion) : ctx.texture(hdr),
                                       ctx_.nearest_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 4, reactive_tex.valid() ? ctx.texture(reactive_tex) : ctx_.black(),
                                       ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 5, reactive_prev.valid() ? ctx.texture(reactive_prev) : ctx_.black(),
                                       ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 6, depth_previous.valid() ? ctx.texture(depth_previous) : ctx_.black(),
                                       ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
        scene_color = resolved;
    } else if (ssr_capture) {
        // Half resolution: the trace samples by uv, the colour read is a 2x2 box (bilinear at the
        // texel corner), depth keeps the farthest of the 2x2, and a quarter of the memory suits the
        // tiers without TAA.
        const std::uint32_t cur = history_index_ ^ 1u, prev = history_index_;
        const std::uint32_t cw = std::max(rw / 2u, 1u), ch = std::max(rh / 2u, 1u);
        GAMUT_TRY_STATUS(ensure_history(cur, cw, ch));
        if (!history_[prev]) GAMUT_TRY_STATUS(ensure_history(prev, cw, ch)); // steady texture count from frame one
        auto cap_pl = post_pipeline(depth_reader("ssr_history.frag").c_str(), hdr_format_, rhi::BlendMode::Opaque, depth_history_format_);
        if (!cap_pl) return std::move(cap_pl).error();
        const float p22 = proj_unjittered[2].z, p23 = proj_unjittered[3].z;
        const SsrHistoryUniforms hu{{std::abs(p23) > 1e-12f ? 1.0f / p23 : 0.0f, std::abs(p23) > 1e-12f ? p22 / p23 : 1.0f, 0.0f, 0.0f}};
        const RGTexture color_out = graph.import_texture("ssr_color_history", history_[cur], color_desc(hdr_format_, cw, ch));
        const RGTexture depth_out =
            graph.import_texture("ssr_depth_history", depth_history_[cur], color_desc(depth_history_format_, cw, ch));
        graph.add_pass(
            "ssr_history",
            [&](PassBuilder& b) {
                b.read(hdr);
                b.read(depth);
                b.write_color(color_out, rhi::LoadOp::DontCare);
                b.write_color(depth_out, rhi::LoadOp::DontCare);
                b.side_effect(); // next frame reads the history; nothing in this graph does
            },
            [this, hdr, depth, hu, pl = cap_pl.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, hu);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(hdr), ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(depth), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
        stats_.ssr_history_capture = true;
        facts_.ssr_history_capture = true;
    }

    // Dual-filter bloom: progressively halved mip chain, then tent upsampling back up.
    RGTexture bloom_result;
    if (bloom) {
        std::uint32_t levels = 0;
        std::vector<RGTexture> chain;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;
        std::uint32_t bw = rw, bh = rh;
        while (levels < S.bloom_levels && bw >= 4 && bh >= 4) {
            bw /= 2;
            bh /= 2;
            chain.push_back(graph.create_texture(std::format("bloom_{}", levels), color_desc(hdr_format_, bw, bh)));
            sizes.emplace_back(bw, bh);
            ++levels;
        }
        if (levels > 0) {
            auto down_pl = post_pipeline("bloom_down.frag", hdr_format_);
            if (!down_pl) return std::move(down_pl).error();
            auto up_pl = post_pipeline("bloom_up.frag", hdr_format_, rhi::BlendMode::Additive);
            if (!up_pl) return std::move(up_pl).error();
            for (std::uint32_t i = 0; i < levels; ++i) {
                const RGTexture src = i == 0 ? scene_color : chain[i - 1];
                const auto [sw, sh] = i == 0 ? std::pair{scene_w, scene_h} : sizes[i - 1];
                BloomDownUniforms du{inv_size(sw, sh, i == 0 ? 1.0f : 0.0f),
                                     {env_.bloom_threshold, env_.bloom_knee, 256.0f, 0.0f}};
                const RGTexture dst = chain[i];
                graph.add_pass(
                    std::format("bloom_down_{}", i),
                    [src, dst](PassBuilder& b) {
                        b.read(src);
                        b.write_color(dst, rhi::LoadOp::DontCare);
                    },
                    [this, src, du, pl = down_pl.value()](PassContext& ctx) {
                        ctx.pass->bind_pipeline(pl);
                        ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, du);
                        ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(src), ctx_.linear_clamp());
                        ctx.pass->draw(3);
                    });
            }
            for (std::uint32_t i = levels - 1; i-- > 0;) {
                const RGTexture src = chain[i + 1], dst = chain[i];
                const auto [sw, sh] = sizes[i + 1];
                PostUniforms up{inv_size(sw, sh, 1.0f, 1.0f), {}, {}};
                graph.add_pass(
                    std::format("bloom_up_{}", i),
                    [src, dst](PassBuilder& b) {
                        b.read(src);
                        b.write_color(dst, rhi::LoadOp::Load);
                    },
                    [this, src, up, pl = up_pl.value()](PassContext& ctx) {
                        ctx.pass->bind_pipeline(pl);
                        ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, up.params);
                        ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(src), ctx_.linear_clamp());
                        ctx.pass->draw(3);
                    });
            }
            bloom_result = chain[0];
        }
    }

    // Auto exposure: log-luminance image, then adaptation into a persistent 1x1 texture.
    RGTexture exposure_now;
    if (auto_exposure) {
        auto lum_pl = post_pipeline("luminance.frag", rhi::Format::R16_FLOAT);
        if (!lum_pl) return std::move(lum_pl).error();
        auto exp_pl = post_pipeline("exposure.frag", rhi::Format::R32_FLOAT);
        if (!exp_pl) return std::move(exp_pl).error();
        const RGTexture lum =
            graph.create_texture("log_luminance", color_desc(rhi::Format::R16_FLOAT, kLuminanceSize, kLuminanceSize));
        const rhi::TextureDesc one = color_desc(rhi::Format::R32_FLOAT, 1, 1);
        const RGTexture previous = graph.import_texture("exposure_previous", exposure_[exposure_index_], one);
        exposure_now = graph.import_texture("exposure_current", exposure_[exposure_index_ ^ 1u], one);
        const float dt = std::clamp(std::isfinite(frame_time_) ? frame_time_ : 0.0f, 0.0f, 1.0f);
        ExposureUniforms eu{};
        eu.params = {1.0f - std::exp(-dt * std::max(env_.adaptation_speed_up, 0.0f)),
                     1.0f - std::exp(-dt * std::max(env_.adaptation_speed_down, 0.0f)), env_.auto_exposure_min_ev,
                     std::max(env_.auto_exposure_min_ev, env_.auto_exposure_max_ev)};
        eu.flags = {adaptation_valid_ ? 0.0f : 1.0f, 0, 0, 0};
        PostUniforms lu{inv_size(kLuminanceSize, kLuminanceSize), {}, {}};
        graph.add_pass(
            "luminance",
            [&](PassBuilder& b) {
                b.read(scene_color);
                b.write_color(lum, rhi::LoadOp::DontCare);
            },
            [this, scene_color, lu, pl = lum_pl.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, lu.params);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(scene_color), ctx_.linear_clamp());
                ctx.pass->draw(3);
            });
        graph.add_pass(
            "exposure",
            [&](PassBuilder& b) {
                b.read(lum);
                b.read(previous);
                b.write_color(exposure_now, rhi::LoadOp::DontCare);
            },
            [this, lum, previous, eu, pl = exp_pl.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, eu);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(lum), ctx_.linear_clamp());
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1, ctx.texture(previous), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
    }

    // Tonemap (+ grading) into the target, or into an LDR buffer that FXAA resolves. ADR-0066: with spatial
    // upscaling (or sharpening) both run at render resolution into sRGB-encoded 8-bit buffers and a final pass
    // resamples and sharpens into the target.
    const bool scaled_down = rw < width || rh < height;
    const bool spatial = S.spatial_upscale && scaled_down && !upscale && !linear_out;
    facts_.spatial_upscale = spatial;
    const bool sharpen_pass = !linear_out && (spatial || S.sharpen > 0.0f);
    if (S.debug_view == DebugView::Overdraw) {
        // Overdraw debug view: the visible opaque, alpha-tested and blended batches are drawn again
        // without depth testing into a persistent RGBA8 counter (one step per fragment), which a
        // fullscreen pass maps to a heat ramp in `out`. The lit passes have no consumer and are culled
        // by the graph, so their stats stay at zero this frame.
        if (!overdraw_tex_ || overdraw_w_ != rw || overdraw_h_ != rh) {
            if (overdraw_tex_) dev.destroy(overdraw_tex_);
            overdraw_tex_ = {};
            rhi::TextureDesc od = color_desc(rhi::Format::RGBA8_UNORM, rw, rh);
            od.name = "overdraw_count";
            auto made = dev.create_texture(od);
            if (!made) return std::move(made).error();
            overdraw_tex_ = made.value();
            overdraw_w_ = rw;
            overdraw_h_ = rh;
        }
        const RGTexture counts = graph.import_texture("overdraw_count", overdraw_tex_, color_desc(rhi::Format::RGBA8_UNORM, rw, rh));
        // Particle billboards and ribbons (ADR-0212): the batches the particle pass would draw
        // (after culling, budgets and GPU sorting), counted into red and green.
        rhi::PipelineHandle od_particles[2]{};
        ParticleFrameUniforms od_pf{};
        if (!particle_draws.empty()) {
            for (int kind = 0; kind < 2; ++kind) {
                auto p = overdraw_particle_pipeline(kind);
                if (!p) return std::move(p).error();
                od_particles[kind] = p.value();
            }
            od_pf.view_proj = view_proj;
            const Mat4 cam_world = inverse(camera_.view);
            od_pf.right = Vec4(normalize(cam_world.transform_vector({1, 0, 0})), 0);
            od_pf.up = Vec4(normalize(cam_world.transform_vector({0, 1, 0})), 0);
            od_pf.eye = Vec4(camera_.position, 1);
        }
        graph.add_pass(
            "overdraw_count", [&](PassBuilder& b) { b.write_color(counts, rhi::LoadOp::Clear, math::Color{0, 0, 0, 0}); },
            [&](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                FrameUniforms frame{view_proj};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
                rhi::PipelineHandle bound{};
                for (const std::vector<Batch>* list : {&main_batches, &transparent_batches})
                    for (const Batch& b : *list) {
                        const Draw* d = b.first;
                        const rhi::PipelineHandle want = overdraw_[d->skinned ? 1 : 0][d->material->double_sided ? 1 : 0];
                        if (!(bound == want)) {
                            pass.bind_pipeline(want);
                            if (d->skinned) pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                            bound = want;
                        }
                        if (d->skinned) {
                            pass.bind_vertex_buffer(2, d->mesh->skin);
                            pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                        }
                        pass.bind_vertex_buffer(0, d->mesh->vertices);
                        pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                        pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                        draw_mesh_lod(pass, *d->mesh, d->lod, b.instance_count, vg_runs_of(*d));
                    }
                if (particle_draws.empty()) return;
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, od_pf);
                bound = {};
                for (const ParticleBatch& b : particle_draws) {
                    const rhi::PipelineHandle want = od_particles[b.ribbon ? 1 : 0];
                    if (!(bound == want)) {
                        pass.bind_pipeline(want);
                        bound = want;
                    }
                    if (b.buffer) pass.bind_vertex_buffer(0, b.buffer);
                    else pass.bind_vertex_buffer(0, particle_buffer_, b.offset * static_cast<std::uint32_t>(sizeof(ParticleInstance)));
                    if (b.index) {
                        pass.bind_index_buffer(b.index, rhi::IndexType::U32);
                        pass.draw_indexed(b.count, 1);
                    } else if (b.ribbon) pass.draw(b.count, 1);
                    else pass.draw(6, b.count);
                }
            });
        auto heat = post_pipeline("overdraw_heat.frag", target_format);
        if (!heat) return std::move(heat).error();
        const Vec4 heat_params{rhi::is_srgb(target_format) ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        graph.add_pass(
            "overdraw_heat",
            [&](PassBuilder& b) {
                b.read(counts);
                b.write_color(out, rhi::LoadOp::DontCare);
            },
            [this, counts, heat_params, pl = heat.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, heat_params);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(counts), ctx_.nearest_clamp());
                ctx.pass->draw(3);
            });
        stage.reset();
        GAMUT_TRY_STATUS(graph.compile());
        GAMUT_TRY_STATUS(prepare_frame_capture(graph, width, height));
        GAMUT_TRY_STATUS(graph.execute(dev, cmd, pool_));
        graph_info_ = graph.info();
        overdraw_valid_ = true;
        // Temporal state was not advanced; start TAA and eye adaptation fresh when the view returns.
        history_valid_ = false;
        adaptation_valid_ = false;
        return {};
    }
    overdraw_valid_ = false;
    if (S.debug_view == DebugView::Wireframe || S.debug_view == DebugView::Lod) {
        // Wireframe / Lod views (ADR-0806): the visible mesh batches drawn again straight into the
        // target with a flat colour per batch; the lit passes have no consumer and are culled.
        const bool lod_view = S.debug_view == DebugView::Lod;
        rhi::PipelineHandle pl[2][2]{}; // [skinned][wire]
        for (int skin = 0; skin < 2; ++skin)
            for (int wire = lod_view ? 0 : 1; wire < 2; ++wire) {
                auto p = flat_pipeline(skin != 0, wire != 0, target_format);
                if (!p) return std::move(p).error();
                pl[skin][wire] = p.value();
            }
        rhi::TextureDesc dd = color_desc(depth_format_, width, height);
        dd.usage = rhi::TextureUsageDepthTarget;
        const RGTexture flat_depth = graph.create_texture("debug_view_depth", dd);
        struct FlatUniforms {
            Vec4 color, shade;
        };
        const float focal = 0.5f * static_cast<float>(height) / std::tan(0.5f * camera_.fov_y);
        const Vec4 shade{0.0f, focal, 0.5f * static_cast<float>(width), 0.5f * static_cast<float>(height)};
        const math::Color background = lod_view ? math::Color{0.26f, 0.28f, 0.31f, 1} : math::Color{0.035f, 0.04f, 0.05f, 1};
        graph.add_pass(
            lod_view ? "debug_lod" : "debug_wireframe",
            [&](PassBuilder& b) {
                b.write_color(out, rhi::LoadOp::Clear, background);
                b.write_depth(flat_depth, rhi::LoadOp::Clear, far_depth());
            },
            [&, lod_view, shade](PassContext& ctx) {
                rhi::RenderPass& pass = *ctx.pass;
                FrameUniforms frame{raster_vp};
                ctx.cmd.push_uniforms(rhi::ShaderStage::Vertex, 0, frame);
                for (int wire = lod_view ? 0 : 1; wire < 2; ++wire) {
                    rhi::PipelineHandle bound{};
                    for (const std::vector<Batch>* list : {&main_batches, &transparent_batches})
                        for (const Batch& b : *list) {
                            const Draw* d = b.first;
                            const rhi::PipelineHandle want = pl[d->skinned ? 1 : 0][wire];
                            if (!(bound == want)) {
                                pass.bind_pipeline(want);
                                bound = want;
                            }
                            FlatUniforms fu;
                            if (!lod_view) fu = {Vec4(0.55f, 0.78f, 1.0f, d->skinned ? 0.75f : 0.55f), shade};
                            else if (wire) fu = {Vec4(0.0f, 0.0f, 0.0f, 0.28f), shade};
                            else {
                                const math::Vec3 c = lod_view_color(b.lod);
                                fu = {Vec4(c.x, c.y, c.z, 1.0f), Vec4(1.0f, shade.y, shade.z, shade.w)};
                            }
                            ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, fu);
                            if (d->skinned) {
                                pass.bind_vertex_buffer(2, d->mesh->skin);
                                pass.bind_storage_buffer(rhi::ShaderStage::Vertex, 0, palette_of(*d));
                            }
                            pass.bind_vertex_buffer(0, d->mesh->vertices);
                            pass.bind_vertex_buffer(1, b.buffer ? b.buffer : instance_buffer_, b.instance_offset * kInstanceStride);
                            pass.bind_index_buffer(d->mesh->indices, rhi::IndexType::U32);
                            draw_mesh_lod(pass, *d->mesh, b.lod, b.instance_count, vg_runs_of(*d));
                        }
                }
            });
        stage.reset();
        GAMUT_TRY_STATUS(graph.compile());
        GAMUT_TRY_STATUS(prepare_frame_capture(graph, width, height));
        GAMUT_TRY_STATUS(graph.execute(dev, cmd, pool_));
        graph_info_ = graph.info();
        history_valid_ = false;
        adaptation_valid_ = false;
        return {};
    }

    const std::uint32_t pw = spatial ? rw : width, ph = spatial ? rh : height; // tonemap / FXAA size
    const bool ldr_buffer = fxaa || sharpen_pass;
    // The upscale pass reads an sRGB texture so its filtering and sharpening run in linear light (filtering
    // sRGB-encoded values darkens fine detail). FXAA still reads sRGB-encoded colour with luma in alpha.
    const rhi::Format ldr_format = sharpen_pass ? rhi::Format::RGBA8_SRGB : rhi::Format::RGBA8_UNORM;
    const rhi::Format tonemap_format = ldr_buffer ? ldr_format : target_format;
    auto tonemap = post_pipeline("tonemap.frag", tonemap_format);
    if (!tonemap) return std::move(tonemap).error();
    const RGTexture ldr = ldr_buffer ? graph.create_texture("ldr_color", color_desc(ldr_format, pw, ph)) : out;
    TonemapUniforms post{};
    const Tonemapper op = env_.tonemap ? env_.tonemapper : Tonemapper::None;
    post.params = {env_.exposure, env_.vignette, rhi::is_srgb(tonemap_format) ? 0.0f : 1.0f, static_cast<float>(op)};
    post.params2 = {bloom_result.valid() ? env_.bloom_intensity : 0.0f, exposure_now.valid() ? 1.0f : 0.0f,
                    std::exp2(env_.exposure_compensation), env_.saturation};
    // The luma-in-alpha path always writes sRGB-encoded colour, which is what FXAA and the sharpen pass read.
    post.params3 = {env_.contrast, (fxaa && !sharpen_pass) ? 1.0f : 0.0f, linear_out ? 1.0f : 0.0f, 0.0f};
    // ADR-0583: the dither/grain seed advances per frame only when something wants it to move (TAA
    // averages the dither away, film grain is meant to animate). Otherwise the pattern is fixed, so
    // identical frames encode to identical bytes (stills, golden images, exact-equality tests).
    const bool animate_noise = taa || env_.film_grain > 0.0f;
    post.params4 = {env_.lens_distortion, env_.chromatic_aberration, env_.film_grain,
                    animate_noise ? static_cast<float>(post_frame_ % 4096u) : 0.0f};
    if (!white_balance_is_identity(env_.white_balance, env_.white_balance_tint)) {
        const WhiteBalanceMatrix wb = white_balance_matrix(env_.white_balance, env_.white_balance_tint);
        post.wb0 = {wb[0], wb[1], wb[2], 1.0f};
        post.wb1 = {wb[3], wb[4], wb[5], 0.0f};
        post.wb2 = {wb[6], wb[7], wb[8], 0.0f};
    }
    if (is_material_debug_view(S.debug_view) && !capture_mode_) {
        // ADR-0567: surface data passes through unchanged apart from the sRGB encode.
        post.params = {1.0f, 0.0f, post.params.z, 0.0f};
        post.params2 = {0.0f, 0.0f, 1.0f, 1.0f};
        post.params3.x = 1.0f;
        post.params4 = {};
        post.wb0 = {};
    }
    if (capture_mode_) { // scene-referred radiance: the viewer's exposure applies later
        post.params4 = {};
        post.wb0 = {};
        post.params.x = 1.0f;
        post.params2.y = 0.0f;
        post.params2.z = 1.0f;
    }
    if (hdr_readback_) {
        const rhi::TextureDesc& sd = graph.desc(scene_color);
        if (!hdr_readback_tex_ || hdr_readback_w_ != sd.width || hdr_readback_h_ != sd.height) {
            if (hdr_readback_tex_) dev.destroy(hdr_readback_tex_);
            hdr_readback_tex_ = {};
            rhi::TextureDesc hd = color_desc(rhi::Format::RGBA16_FLOAT, sd.width, sd.height);
            hd.name = "hdr_readback";
            auto made = dev.create_texture(hd);
            if (!made) return std::move(made).error();
            hdr_readback_tex_ = made.value();
            hdr_readback_w_ = sd.width;
            hdr_readback_h_ = sd.height;
        }
        const RGTexture hdr_copy = graph.import_texture("hdr_readback", hdr_readback_tex_,
                                                    color_desc(rhi::Format::RGBA16_FLOAT, hdr_readback_w_, hdr_readback_h_));
        graph.add_pass(
            "hdr_readback",
            [&](PassBuilder& b) {
                b.read(scene_color);
                b.write_color(hdr_copy, rhi::LoadOp::Clear);
                b.no_raster();
                b.side_effect();
            },
            [&, hdr_copy](PassContext& ctx) { ctx.cmd.blit(ctx.texture(scene_color), ctx.texture(hdr_copy), rhi::Filter::Nearest); });
        hdr_readback_valid_ = true;
    }
    graph.add_pass(
        "tonemap",
        [&](PassBuilder& b) {
            b.read(scene_color);
            if (bloom_result.valid()) b.read(bloom_result);
            if (exposure_now.valid()) b.read(exposure_now);
            b.write_color(ldr, rhi::LoadOp::DontCare);
        },
        [&, tm = tonemap.value()](PassContext& ctx) {
            ctx.pass->bind_pipeline(tm);
            ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, post);
            ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(scene_color), ctx_.linear_clamp());
            ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 1,
                                   bloom_result.valid() ? ctx.texture(bloom_result) : ctx_.black(), ctx_.linear_clamp());
            ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 2,
                                   exposure_now.valid() ? ctx.texture(exposure_now) : ctx_.white(), ctx_.nearest_clamp());
            ctx.pass->draw(3);
        });
    // ADR-0066 order: tonemap (render res) -> upscale + sharpen (output res) -> FXAA (output res), so FXAA
    // smooths the final edges and never blurs texture detail before it is resampled.
    RGTexture aa_src = ldr;
    if (sharpen_pass) {
        const rhi::Format up_format = fxaa ? rhi::Format::RGBA8_UNORM : target_format;
        auto up = post_pipeline("upscale_sharpen.frag", up_format);
        if (!up) return std::move(up).error();
        const RGTexture up_out = fxaa ? graph.create_texture("upscaled_color", color_desc(up_format, width, height)) : out;
        // z: 0 linear out (sRGB target), 1 encode to sRGB, 2 encode with luma in alpha (FXAA input).
        struct {
            Vec4 params, size;
        } uu{inv_size(pw, ph, fxaa ? 2.0f : (rhi::is_srgb(target_format) ? 0.0f : 1.0f), S.sharpen),
             Vec4(static_cast<float>(pw), static_cast<float>(ph), spatial ? 0.0f : 1.0f, 0.0f)};
        graph.add_pass(
            "upscale_sharpen",
            [&](PassBuilder& b) {
                b.read(ldr);
                b.write_color(up_out, rhi::LoadOp::DontCare);
            },
            [this, ldr, uu, pl = up.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, uu);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(ldr), ctx_.linear_clamp());
                ctx.pass->draw(3);
            });
        aa_src = up_out;
    }
    if (fxaa) {
        auto fx = post_pipeline("fxaa.frag", target_format);
        if (!fx) return std::move(fx).error();
        PostUniforms fu{inv_size(width, height, rhi::is_srgb(target_format) ? 1.0f : 0.0f, 0.75f), {}, {}};
        graph.add_pass(
            "fxaa",
            [&](PassBuilder& b) {
                b.read(aa_src);
                b.write_color(out, rhi::LoadOp::DontCare);
            },
            [this, aa_src, fu, pl = fx.value()](PassContext& ctx) {
                ctx.pass->bind_pipeline(pl);
                ctx.cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, fu.params);
                ctx.pass->bind_texture(rhi::ShaderStage::Fragment, 0, ctx.texture(aa_src), ctx_.linear_clamp());
                ctx.pass->draw(3);
            });
    }
    stats_.spatial_upscale = spatial;
    stats_.sharpened = sharpen_pass;

    stage.reset();
    GAMUT_TRY_STATUS(graph.compile());
    GAMUT_TRY_STATUS(prepare_frame_capture(graph, width, height));
    GAMUT_TRY_STATUS(graph.execute(dev, cmd, pool_));
    graph_info_ = graph.info();
    if (taa || ssr_capture) {
        history_index_ ^= 1u;
        history_valid_ = true;
        history_is_capture_ = ssr_capture;
        prev_view_proj_ = view_proj_unjittered;
        if (taa) ++frame_index_; // the jitter sequence; the capture uses no jitter or noise rotation
    }
    ++post_frame_;
    if (clouds) ++cloud_frame_;
    if (fog) {
        fog_index_ ^= 1u;
        fog_history_valid_ = true;
        fog_prev_view_proj_ = view_proj_unjittered;
        fog_prev_position_ = camera_.position;
        fog_prev_forward_ = camera_.forward();
        fog_dims_ = fog_dims;
        fog_far_ = fog_far;
        ++fog_frame_;
    } else {
        fog_history_valid_ = false;
    }
    motion_prev_.swap(motion_next_);
    motion_joints_.swap(motion_joints_next_);
    if (taa) motion_prev_time_ = shader_time_;
    if (auto_exposure) {
        exposure_index_ ^= 1u;
        adaptation_valid_ = true;
    } else {
        adaptation_valid_ = false;
    }
    facts_.cascades = cascade_count_;
    facts_.fog_x = fog ? fog_dims[0] : 0;
    facts_.fog_y = fog ? fog_dims[1] : 0;
    facts_.fog_slices = fog ? fog_dims[2] : 0;
    facts_.occlusion_tested = stats_.occlusion_tested;
    facts_.local_shadow_lights = stats_.local_shadow_lights;
    facts_.local_shadow_tiles = stats_.local_shadow_tiles;
    facts_.visible_draws = stats_.visible;
    facts_.lod_draws = stats_.lod_draws;
    facts_.lod_held = stats_.lod_held;
    facts_.moving_draws = stats_.motion_draws;
    facts_.main_batches = stats_.main_batches;
    facts_.instanced_draws = stats_.visible;
    facts_.decals_submitted = static_cast<std::uint32_t>(decals_.size());
    facts_.decals_drawn = stats_.decals;
    facts_.decal_budget = settings_.max_decals;
    facts_.water_submitted = static_cast<std::uint32_t>(waters_.size());
    facts_.water_drawn = stats_.water_surfaces;
    facts_.water_budget = settings_.max_water_surfaces;
    facts_.particle_budget = settings_.max_particles;
    facts_.particle_batches_submitted = static_cast<std::uint32_t>(particle_batches_.size());
    facts_.particle_batches_drawn = stats_.particle_batches;
    facts_.particles_drawn = stats_.particles;
    facts_.ribbon_vertices = stats_.ribbon_vertices;
    facts_.gpu_emitters_submitted = static_cast<std::uint32_t>(gpu_emitters_.size());
    facts_.gpu_emitters_simulated = stats_.gpu_particle_emitters;
    facts_.gpu_particles = stats_.gpu_particles;
    facts_.gpu_emitters_sorted = stats_.gpu_particle_sorted_emitters;
    facts_.gpu_emitters_trailed = stats_.gpu_particle_trail_emitters;
    facts_.gpu_trails_reduced = stats_.gpu_particle_trails_reduced;
    facts_.probes_requested = probe_requests_;
    facts_.probes_unbaked = probe_unbaked_;
    facts_.probes_over_budget = probe_over_budget_;
    facts_.probes_used = static_cast<std::uint32_t>(probes_.size());
    facts_.probe_budget = static_cast<std::uint32_t>(kMaxReflectionProbes);
    facts_.probe_draws = stats_.probe_draws;
    path_ = describe_render_path(S, facts_);
    return {};
}

} // namespace gamut::render
