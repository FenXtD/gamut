// SPDX-License-Identifier: Apache-2.0
#include "gamut/runtime/scene_lightmap.hpp"

#include "gamut/render/atmosphere.hpp"
#include "gamut/render/environment_map.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/render/environment_map.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/runtime/scene_rendering.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <utility>

namespace gamut::runtime {

namespace {

math::Vec3 rgb(const math::Color& c) { return {c.r, c.g, c.b}; }

float finite_nonneg(float v, float fallback) { return std::isfinite(v) ? std::max(v, 0.0f) : fallback; }

} // namespace

math::Vec3 texture_mean_color(const assets::CookedTexture& texture) {
    // The smallest mip is the box-filtered image (filtered in linear space for sRGB sources), so its
    // mean is the texture's average colour. Empty or damaged textures count as white.
    if (texture.mips.empty()) return {1, 1, 1};
    const render::Image& img = texture.mips.back();
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    if (n == 0 || img.pixels.size() < n * 4) return {1, 1, 1};
    double sum[3] = {0, 0, 0};
    for (std::size_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c) {
            const float v = static_cast<float>(img.pixels[i * 4 + static_cast<std::size_t>(c)]) / 255.0f;
            sum[c] += texture.srgb ? math::srgb_to_linear(v) : v;
        }
    const auto inv = 1.0 / static_cast<double>(n);
    return {static_cast<float>(sum[0] * inv), static_cast<float>(sum[1] * inv), static_cast<float>(sum[2] * inv)};
}

std::shared_ptr<const render::Image> bake_albedo_image(const assets::CookedTexture& texture) {
    // The baker decodes sRGB texels itself, so linear (non-colour) textures keep the mean path.
    if (!texture.srgb) return nullptr;
    const render::Image* pick = nullptr;
    for (const render::Image& m : texture.mips) {
        const std::size_t n = static_cast<std::size_t>(m.width) * m.height;
        if (n == 0 || m.pixels.size() < n * 4) continue;
        pick = &m;
        if (std::max(m.width, m.height) <= kLightmapAlbedoTextureSize) break;
    }
    return pick ? std::make_shared<const render::Image>(*pick) : nullptr;
}

namespace {

} // namespace

render::MeshData primitive_mesh_data(std::string_view name) {
    render::MeshData data;
    if (name == "cube") data = render::make_cube();
    else if (name == "sphere") data = render::make_uv_sphere();
    else if (name == "plane") data = render::make_plane({1, 1});
    else if (name == "cylinder") data = render::make_cylinder();
    else return data;
    // Curved primitives get LODs like imported models (the cube and plane are already minimal).
    if (name == "sphere" || name == "cylinder") render::generate_lods(data);
    render::optimize_mesh(data);
    return data;
}

render::MeshData procedural_mesh_data(const scene::ProceduralMesh& mesh) {
    render::MeshData data;
    data.vertices.resize(mesh.positions.size());
    for (std::size_t i = 0; i < mesh.positions.size(); ++i) {
        render::Vertex3D& v = data.vertices[i];
        v.position = mesh.positions[i];
        if (i < mesh.normals.size()) v.normal = mesh.normals[i];
        if (i < mesh.uvs.size()) v.uv = mesh.uvs[i];
        if (i < mesh.colors.size()) v.color = mesh.colors[i];
    }
    data.indices = mesh.indices;
    for (const scene::ProceduralMesh::Lod& lod : mesh.lods) data.lods.push_back({lod.indices, lod.error});
    if (!mesh.uvs.empty()) render::compute_tangents(data);
    return data;
}

namespace {

// Geometry plus the material inputs the baker needs.
struct BakeSource {
    render::MeshData mesh;
    math::Vec3 albedo{0.8f, 0.8f, 0.8f};
    math::Vec3 emissive{0, 0, 0};
    math::Vec3 specular{0.04f, 0.04f, 0.04f}; // F0 (ADR-2422; read by the path tracer only)
    float roughness{0.5f};
    float transmission{0.0f}; // alpha-blended materials trace as glass (ADR-2442)
    // Per-texel albedo (ADR-2602): sampled with the mesh uvs times uv_scale plus uv_offset.
    std::shared_ptr<const render::Image> albedo_texture;
    math::Vec2 uv_scale{1, 1}, uv_offset{0, 0};
};

// Albedo images shared between renderers, by model (and texture index) or by texture asset.
using TextureCache = std::map<std::pair<Uuid, std::int64_t>, std::shared_ptr<const render::Image>>;

Result<BakeSource> gather(scene::Scene& scene, scene::Entity entity, assets::AssetDatabase* db,
                          std::map<Uuid, std::shared_ptr<assets::CookedModel>>* models, TextureCache* textures = nullptr) {
    ecs::World& w = scene.world();
    const auto* mr = w.get<scene::MeshRendererComponent>(entity);
    if (!mr) return make_error(ErrorCode::InvalidArgument, "no MeshRenderer");
    BakeSource out;
    math::Color base{1, 1, 1, 1};
    float metallic = mr->metallic;
    float roughness = mr->roughness;
    math::Vec3 emissive{0, 0, 0};
    bool blended = false;
    const auto* pm = w.get<scene::ProceduralMeshComponent>(entity);
    if (pm && pm->mesh) {
        if (pm->mesh->positions.empty() || pm->mesh->indices.empty()) return make_error(ErrorCode::InvalidArgument, "empty procedural mesh");
        out.mesh = procedural_mesh_data(*pm->mesh);
    } else if (!mr->mesh_asset.is_nil()) {
        if (!db) return make_error(ErrorCode::NotFound, "no asset database");
        std::shared_ptr<assets::CookedModel> model;
        if (models) {
            auto& slot = (*models)[mr->mesh_asset];
            if (!slot) {
                auto loaded = db->load_model(mr->mesh_asset);
                if (!loaded) return std::move(loaded).error();
                slot = std::make_shared<assets::CookedModel>(std::move(loaded).value());
            }
            model = slot;
        } else {
            auto loaded = db->load_model(mr->mesh_asset);
            if (!loaded) return std::move(loaded).error();
            model = std::make_shared<assets::CookedModel>(std::move(loaded).value());
        }
        if (mr->mesh_index >= model->meshes.size()) return make_error(ErrorCode::NotFound, "mesh index out of range");
        const assets::ModelMesh& mm = model->meshes[mr->mesh_index];
        if (mm.data.skinned() || w.get<animation::SkinnedMeshComponent>(entity))
            return make_error(ErrorCode::Unsupported, "skinned meshes are not lightmapped");
        if (!mm.data.morphs.empty()) return make_error(ErrorCode::Unsupported, "meshes with morph targets are not lightmapped");
        out.mesh = mm.data;
        if (mm.material < model->materials.size()) {
            const assets::ModelMaterial& mat = model->materials[mm.material];
            base = mat.base_color;
            // Bounce light takes its colour from the albedo texture's mean (ADR-0145), not only the
            // constant factor, so textured surfaces do not bounce as if they were white.
            if (mat.base_color_texture >= 0 && static_cast<std::size_t>(mat.base_color_texture) < model->textures.size()) {
                const assets::CookedTexture& tex = model->textures[static_cast<std::size_t>(mat.base_color_texture)];
                // Per texel when the caller collects textures (ADR-2602), else the mean.
                if (textures) {
                    auto& slot = (*textures)[{mr->mesh_asset, mat.base_color_texture}];
                    if (!slot) slot = bake_albedo_image(tex);
                    out.albedo_texture = slot;
                }
                if (!out.albedo_texture) {
                    const math::Vec3 t = texture_mean_color(tex);
                    base.r *= t.x;
                    base.g *= t.y;
                    base.b *= t.z;
                }
            }
            metallic = mat.metallic;
            roughness = mat.roughness;
            emissive = rgb(mat.emissive) * finite_nonneg(mat.emissive_strength, 1.0f);
            blended = mat.blend == assets::MaterialBlendMode::Alpha;
        }
    } else if (!mr->primitive.empty()) {
        out.mesh = primitive_mesh_data(mr->primitive);
        if (out.mesh.indices.empty()) return make_error(ErrorCode::NotFound, std::format("unknown primitive '{}'", mr->primitive));
    } else {
        return make_error(ErrorCode::InvalidArgument, "no geometry");
    }
    if (!mr->material_asset.is_nil() && db) {
        if (auto mat = db->load_material(mr->material_asset)) {
            base = mat->base_color;
            // A .vmat replaces the model's material, albedo texture included (ADR-2602): sampled
            // per texel with the material's uv tiling; triplanar materials, which do not use the
            // mesh uvs, and collection without a cache bounce the texture's mean colour.
            out.albedo_texture = nullptr;
            if (!mat->base_color_texture.is_nil()) {
                std::shared_ptr<const render::Image> image;
                bool loaded = false;
                math::Vec3 mean{1, 1, 1};
                if (textures && !mat->triplanar) {
                    const std::pair<Uuid, std::int64_t> key{mat->base_color_texture, -1};
                    if (const auto it = textures->find(key); it != textures->end()) {
                        image = it->second;
                        loaded = true;
                    }
                }
                if (!loaded) {
                    if (auto tex = db->load_texture(mat->base_color_texture)) {
                        if (textures && !mat->triplanar) {
                            image = bake_albedo_image(*tex);
                            (*textures)[{mat->base_color_texture, -1}] = image;
                        }
                        if (!image) mean = texture_mean_color(*tex);
                    }
                }
                if (image) {
                    out.albedo_texture = std::move(image);
                    out.uv_scale = mat->uv_scale;
                    out.uv_offset = mat->uv_offset;
                } else {
                    base.r *= mean.x;
                    base.g *= mean.y;
                    base.b *= mean.z;
                }
            }
            metallic = mat->metallic;
            roughness = mat->roughness;
            emissive = rgb(mat->emissive) * finite_nonneg(mat->emissive_strength, 1.0f);
            blended = mat->blend == assets::MaterialBlendMode::Alpha;
        }
    }
    // Metals have no diffuse albedo; their bounce light is mostly specular, which v1 ignores.
    const float metal = std::clamp(std::isfinite(metallic) ? metallic : 0.0f, 0.0f, 1.0f);
    const float diffuse = 1.0f - metal;
    math::Vec3 colour{base.r * mr->base_color.r, base.g * mr->base_color.g, base.b * mr->base_color.b};
    colour = {std::clamp(colour.x, 0.0f, 1.0f), std::clamp(colour.y, 0.0f, 1.0f), std::clamp(colour.z, 0.0f, 1.0f)};
    if (!(colour.x >= 0.0f && colour.y >= 0.0f && colour.z >= 0.0f)) colour = {0.8f, 0.8f, 0.8f}; // NaN
    out.albedo = colour * diffuse;
    // The metallic-roughness model's specular colour, as pbr.frag computes it: 4 % for
    // dielectrics, the base colour for metals.
    out.specular = math::Vec3{0.04f} * diffuse + colour * metal;
    out.roughness = std::isfinite(roughness) ? std::clamp(roughness, 0.0f, 1.0f) : 0.5f;
    out.emissive = emissive;
    // Alpha blending stands in for glass (ADR-2442): what the rasteriser lets through
    // (1 - alpha) is the share of hits the path tracer treats as a smooth dielectric.
    if (blended) {
        const float alpha = base.a * mr->base_color.a;
        out.transmission = std::isfinite(alpha) ? std::clamp(1.0f - alpha, 0.0f, 1.0f) : 0.0f;
    }
    return out;
}

} // namespace

Result<render::MeshData> static_mesh_data(scene::Scene& scene, scene::Entity entity, assets::AssetDatabase* db) {
    auto src = gather(scene, entity, db, nullptr);
    if (!src) return std::move(src).error();
    return std::move(src->mesh);
}

std::uint64_t scene_lightmap_fingerprint(const render::MeshData& mesh, const math::Mat4& world) noexcept {
    std::uint64_t h = render::lightmap_mesh_fingerprint(mesh);
    for (const math::Vec4& col : world.c)
        for (const float v : {col.x, col.y, col.z, col.w}) {
            const double q = std::isfinite(v) ? std::round(static_cast<double>(v) * 1e4) : 0.0;
            const auto bits = static_cast<std::int64_t>(std::clamp(q, -9.0e15, 9.0e15));
            h ^= static_cast<std::uint64_t>(bits) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        }
    return h;
}

namespace {

Result<PreparedLightmapBake> prepare_scene(scene::Scene& scene, assets::AssetDatabase* db, const render::LightmapSettings& settings,
                                           bool need_receivers) {
    ecs::World& w = scene.world();
    PreparedLightmapBake out;
    out.settings = settings;
    std::map<Uuid, std::shared_ptr<assets::CookedModel>> models;
    TextureCache textures;
    std::uint32_t receivers = 0;
    w.each<scene::MeshRendererComponent, scene::WorldTransform>(
        [&](scene::Entity e, const scene::MeshRendererComponent& mr, const scene::WorldTransform& wt) {
            if (!mr.visible) return;
            const Uuid id = scene.uuid(e);
            auto src = gather(scene, e, db, &models, &textures);
            if (!src) {
                if (mr.lightmapped || !need_receivers) {
                    const auto* n = w.get<scene::Name>(e);
                    out.warnings.push_back(std::format("{}: {}", n ? n->value : id.to_string(), src.error().message));
                }
                return;
            }
            PreparedLightmapBake::Item item;
            item.entity = id;
            item.mesh = std::move(src->mesh);
            item.model = wt.matrix;
            item.albedo = src->albedo;
            item.emissive = src->emissive;
            item.specular = src->specular;
            item.roughness = src->roughness;
            item.transmission = src->transmission;
            item.albedo_texture = src->albedo_texture;
            // The tiling goes into this copy's uvs, so every tracer samples the image directly.
            // Lightmap fingerprints ignore uvs, so the stored bake still matches the renderer.
            if (item.albedo_texture && (src->uv_scale.x != 1.0f || src->uv_scale.y != 1.0f || src->uv_offset.x != 0.0f ||
                                        src->uv_offset.y != 0.0f))
                for (render::Vertex3D& v : item.mesh.vertices)
                    v.uv = {v.uv.x * src->uv_scale.x + src->uv_offset.x, v.uv.y * src->uv_scale.y + src->uv_offset.y};
            item.receives = mr.lightmapped && !id.is_nil();
            if (item.receives) ++receivers;
            out.items.push_back(std::move(item));
        });
    if (need_receivers && receivers == 0)
        return make_error(ErrorCode::InvalidArgument, "no visible MeshRenderer is marked lightmapped (static lighting)");

    bool has_env = false;
    render::ExtractedSun sky_sun; // the HDR sky's sun, removed from the bake sky (ADR-0236)
    float sky_rotation = 0.0f;
    bool physical = false, tints_sun = false;
    render::AtmosphereSettings atmosphere;
    w.each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) {
        if (has_env) return;
        has_env = true;
        out.sky.sky = rgb(e.sky_zenith);
        out.sky.horizon = rgb(e.sky_horizon);
        out.sky.ground = rgb(e.ground);
        out.sky.intensity = finite_nonneg(e.ambient_intensity, 0.6f);
        if (!e.environment_map.is_nil() && db) {
            // ADR-0236: bake under the same HDR sky the renderer lights dynamic objects with, its
            // sun removed (the directional light is baked as the sun), at 256x128: bounce and sky
            // light are low frequency, and the tracer samples it per ray.
            auto tex = db->load_texture(e.environment_map);
            if (tex && tex->hdr) {
                render::ImageF img = tex->hdr_image();
                sky_sun = render::extract_sun(img);
                auto small = std::make_shared<const render::ImageF>(render::downsample_to_fit(img, 256, 128));
                const float rot = std::isfinite(e.environment_rotation) ? math::radians(e.environment_rotation) : 0.0f;
                sky_rotation = rot;
                const float c = std::cos(rot), sn = std::sin(rot);
                out.sky.intensity = std::isfinite(e.environment_intensity) ? std::max(e.environment_intensity, 0.0f) : 1.0f;
                out.sky.radiance = [small, c, sn](math::Vec3 d) {
                    const math::Vec3 r{c * d.x + sn * d.z, d.y, -sn * d.x + c * d.z};
                    const math::Vec2 uv = render::equirect_uv(r);
                    const auto x = std::min(small->width - 1, static_cast<std::uint32_t>(std::max(uv.x, 0.0f) * static_cast<float>(small->width)));
                    const auto y = std::min(small->height - 1, static_cast<std::uint32_t>(std::max(uv.y, 0.0f) * static_cast<float>(small->height)));
                    const math::Vec4 v = small->at(x, y);
                    return math::Vec3{v.x, v.y, v.z};
                };
            } else {
                out.warnings.push_back("the Environment's environment map could not be loaded as an HDR; the analytic sky colours are used");
            }
        } else if (e.physical_sky) {
            // ADR-2603: evaluated after the lights, because the sky follows the sun.
            physical = true;
            const float scale = std::isfinite(e.atmosphere_intensity) ? std::max(e.atmosphere_intensity, 0.0f) : 1.0f;
            atmosphere.sun_illuminance = scale; // times the sun's intensity below
            atmosphere.rayleigh_scale = e.atmosphere_density;
            atmosphere.mie_scale = e.atmosphere_haze;
            atmosphere.ground_albedo = {e.ground.r, e.ground.g, e.ground.b};
            atmosphere.width = 128;
            tints_sun = e.atmosphere_tints_sun;
            out.sky.intensity = std::isfinite(e.environment_intensity) ? std::max(e.environment_intensity, 0.0f) : 1.0f;
        }
    });
    if (!has_env) {
        // Same defaults the renderer uses without an Environment component.
        const render::Environment env;
        out.sky.sky = rgb(env.sky_zenith);
        out.sky.horizon = rgb(env.sky_horizon);
        out.sky.ground = rgb(env.ground);
        out.sky.intensity = env.ambient_intensity;
    }
    bool has_sun = false;
    float sun_intensity = 0.0f;
    w.each<scene::LightComponent, scene::WorldTransform>([&](const scene::LightComponent& l, const scene::WorldTransform& wt) {
        if (!l.enabled) return; // switched off: bakes no light
        render::LightmapLight light;
        light.radiance = rgb(l.color) * finite_nonneg(l.intensity, 0.0f);
        light.cast_shadows = l.shadows;
        // Baked lights: their direct light and shadows go into the bake (area lights have no real-time shadows).
        light.baked = l.baked && l.type != scene::LightComponent::Type::Directional;
        light.range = finite_nonneg(l.range, 10.0f);
        light.position = wt.matrix.transform_point({});
        light.direction = math::normalize(wt.matrix.transform_vector({0, 0, -1}));
        if (l.type == scene::LightComponent::Type::Directional) {
            if (has_sun) return; // the renderer uses the first directional light only
            has_sun = true;
            sun_intensity = finite_nonneg(l.intensity, 0.0f);
            light.type = render::LightmapLight::Type::Directional;
        } else if (l.type == scene::LightComponent::Type::Spot) {
            light.type = render::LightmapLight::Type::Spot;
            const float outer = std::isfinite(l.outer_angle_degrees) ? std::clamp(l.outer_angle_degrees, 0.1f, 89.5f) : 30.0f;
            const float inner = std::isfinite(l.inner_angle_degrees) ? std::clamp(l.inner_angle_degrees, 0.0f, outer) : outer;
            light.cos_outer = std::cos(math::radians(outer));
            light.cos_inner = std::cos(math::radians(inner));
            if (!l.cookie.is_nil()) {
                const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0});
                light.right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
                if (!db) {
                    out.warnings.push_back("a spot light's cookie is not baked: no asset database");
                } else if (auto img = load_cookie_image(*db, l.cookie)) {
                    light.cookie = std::make_shared<const render::Image>(std::move(*img));
                } else {
                    out.warnings.push_back(std::format("spot light cookie {} is not baked: {}", l.cookie.to_string(), img.error().message));
                }
            }
        } else if (l.type == scene::LightComponent::Type::Area) {
            light.type = render::LightmapLight::Type::Area;
            const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0}), y = wt.matrix.transform_vector({0, 1, 0});
            light.right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
            light.width = finite_nonneg(l.width, 1.0f) * math::length(x);
            light.height = finite_nonneg(l.height, 1.0f) * math::length(y);
        } else {
            light.type = render::LightmapLight::Type::Point;
        }
        out.lights.push_back(light);
    });
    if (physical) {
        // The renderer's physical sky (scene_rendering.cpp): the atmosphere lit by the first
        // directional light (3 units of sun without one), in world space, the sun itself baked as
        // that light, tinted by the air it crosses when the Environment asks for it.
        render::LightmapLight* sun = nullptr;
        for (auto& l : out.lights)
            if (l.type == render::LightmapLight::Type::Directional) {
                sun = &l;
                break;
            }
        atmosphere.sun_direction = sun ? -sun->direction : atmosphere.sun_direction;
        atmosphere.sun_illuminance *= sun ? sun_intensity : 3.0f;
        auto image = std::make_shared<const render::ImageF>(render::render_atmosphere(atmosphere));
        out.sky.radiance = [image](math::Vec3 d) {
            const math::Vec2 uv = render::equirect_uv(d);
            const auto x = std::min(image->width - 1, static_cast<std::uint32_t>(std::max(uv.x, 0.0f) * static_cast<float>(image->width)));
            const auto y = std::min(image->height - 1, static_cast<std::uint32_t>(std::max(uv.y, 0.0f) * static_cast<float>(image->height)));
            const math::Vec4 v = image->at(x, y);
            return math::Vec3{v.x, v.y, v.z};
        };
        if (sun && tints_sun) {
            const math::Vec3 t = render::atmosphere_sun_transmittance(atmosphere);
            sun->radiance = {sun->radiance.x * t.x, sun->radiance.y * t.y, sun->radiance.z * t.z};
        }
    }
    if (!has_sun && sky_sun.found) {
        // Matches the renderer: an HDR-only scene is lit by its sun as a directional light.
        const float c = std::cos(sky_rotation), sn = std::sin(sky_rotation);
        const math::Vec3 d = sky_sun.direction;
        render::LightmapLight light;
        light.type = render::LightmapLight::Type::Directional;
        light.direction = -math::normalize(math::Vec3{c * d.x - sn * d.z, d.y, sn * d.x + c * d.z});
        light.radiance = sky_sun.irradiance * out.sky.intensity;
        light.cast_shadows = true;
        out.lights.push_back(light);
    }
    return out;
}

} // namespace

Result<PreparedLightmapBake> prepare_scene_lightmap(scene::Scene& scene, assets::AssetDatabase* db, const render::LightmapSettings& settings) {
    return prepare_scene(scene, db, settings, true);
}

Result<PreparedLightmapBake> prepare_scene_path_trace(scene::Scene& scene, assets::AssetDatabase* db) {
    return prepare_scene(scene, db, {}, false);
}

render::LightmapScene prepared_lightmap_scene(const PreparedLightmapBake& prepared) {
    render::LightmapScene ls;
    ls.instances.reserve(prepared.items.size());
    for (const auto& it : prepared.items) {
        render::LightmapInstance inst;
        inst.mesh = &it.mesh;
        inst.model = it.model;
        inst.albedo = it.albedo;
        inst.emissive = it.emissive;
        inst.specular = it.specular;
        inst.roughness = it.roughness;
        inst.transmission = it.transmission;
        inst.albedo_texture = it.albedo_texture.get();
        inst.receives = it.receives;
        ls.instances.push_back(inst);
    }
    ls.lights = prepared.lights;
    ls.sky = prepared.sky;
    return ls;
}

std::optional<render::PathTraceCamera> scene_path_trace_camera(scene::Scene& scene) {
    std::optional<render::PathTraceCamera> found, fallback;
    scene.world().each<scene::CameraComponent, scene::WorldTransform>(
        [&](const scene::CameraComponent& c, const scene::WorldTransform& wt) {
            if (c.projection != scene::CameraComponent::Projection::Perspective) return;
            render::PathTraceCamera pc;
            pc.position = wt.matrix.transform_point({});
            const math::Vec3 fwd = wt.matrix.transform_vector({0, 0, -1}), up = wt.matrix.transform_vector({0, 1, 0});
            if (!(math::length(fwd) > 1e-6f)) return;
            pc.target = pc.position + math::normalize(fwd);
            pc.up = math::length(up) > 1e-6f ? math::normalize(up) : math::Vec3{0, 1, 0};
            const float fov = std::isfinite(c.fov_y_degrees) ? std::clamp(c.fov_y_degrees, 1.0f, 170.0f) : 60.0f;
            pc.fov_y = math::radians(fov);
            if (c.primary && !found) found = pc;
            if (!fallback) fallback = pc;
        });
    return found ? found : fallback;
}

Result<SceneLightmapBake> bake_prepared_lightmap(const PreparedLightmapBake& prepared, jobs::JobSystem* jobs) {
    SceneLightmapBake out;
    out.warnings = prepared.warnings;
    render::LightmapScene ls;
    ls.instances.reserve(prepared.items.size());
    for (const auto& it : prepared.items) {
        render::LightmapInstance inst;
        inst.mesh = &it.mesh;
        inst.model = it.model;
        inst.albedo = it.albedo;
        inst.emissive = it.emissive;
        inst.albedo_texture = it.albedo_texture.get();
        inst.receives = it.receives;
        ls.instances.push_back(inst);
        if (it.receives) ++out.receivers;
        else ++out.blockers;
    }
    if (out.receivers == 0) return make_error(ErrorCode::InvalidArgument, "no visible MeshRenderer is marked lightmapped (static lighting)");
    ls.lights = prepared.lights;
    ls.sky = prepared.sky;
    out.lights = static_cast<std::uint32_t>(ls.lights.size());
    auto bake = render::bake_lightmaps(ls, prepared.settings, jobs);
    if (!bake) return std::move(bake).error();
    out.stats = bake->stats;
    out.file.atlas = std::move(bake->atlas);
    out.file.direction = std::move(bake->direction);
    out.file.shadowmask_direction = bake->shadowmask_direction;
    out.file.probes = std::move(bake->probes);
    for (std::size_t i = 0; i < prepared.items.size(); ++i) {
        if (!prepared.items[i].receives || bake->instances[i].empty()) continue;
        render::LightmapFileEntry entry;
        entry.entity = prepared.items[i].entity;
        entry.mesh_fingerprint = scene_lightmap_fingerprint(prepared.items[i].mesh, prepared.items[i].model);
        entry.unwrap = std::move(bake->instances[i]);
        out.file.entries.push_back(std::move(entry));
    }
    return out;
}

Result<SceneLightmapBake> bake_scene_lightmap(scene::Scene& scene, assets::AssetDatabase* db, const render::LightmapSettings& settings,
                                              jobs::JobSystem* jobs) {
    auto prepared = prepare_scene_lightmap(scene, db, settings);
    if (!prepared) return std::move(prepared).error();
    return bake_prepared_lightmap(*prepared, jobs);
}

std::string default_lightmap_path(std::string_view scene_path) {
    std::string s(scene_path);
    const auto slash = s.find_last_of("/\\");
    const auto dot = s.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) s.resize(dot);
    return s + std::string(kLightmapExtension);
}

} // namespace gamut::runtime
