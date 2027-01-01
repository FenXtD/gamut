// SPDX-License-Identifier: Apache-2.0
// Baked lighting for scenes (ADR-0125): bakes a scene's static mesh renderers into a
// `.vlightmap` file (render::bake_lightmaps) and loads one for drawing.
//
// A scene opts in with an Environment component whose `lightmap` names a project-relative
// `.vlightmap` file, and with MeshRenderers marked `lightmapped` (static lighting). Every
// visible, unskinned mesh renderer blocks and bounces light during the bake; only lightmapped
// ones receive texels. A stored entry is used only while the entity's mesh still has the
// fingerprint it was baked with (geometry and world transform), so edited or moved objects
// fall back to probe/sky ambient instead of drawing a wrong bake.
#pragma once
#include "gamut/assets/database.hpp"
#include "gamut/render/lightmap.hpp"
#include "gamut/render/path_tracer.hpp"
#include "gamut/scene/scene.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::runtime {

inline constexpr std::string_view kLightmapExtension = ".vlightmap";

// CPU geometry of a built-in primitive (cube|sphere|plane|cylinder; empty when unknown) and of a
// procedural mesh, built exactly as GpuAssetCache uploads them.
[[nodiscard]] render::MeshData primitive_mesh_data(std::string_view name);
[[nodiscard]] render::MeshData procedural_mesh_data(const scene::ProceduralMesh& mesh);

// The CPU geometry a MeshRenderer draws, built exactly as GpuAssetCache builds its GPU copy
// (primitives, procedural meshes, cooked model meshes), so fingerprints match. Fails for
// renderers without geometry, missing assets and morphed or skinned meshes.
// Mean linear colour of a cooked texture (from its smallest mip; sRGB decoded). The baker multiplies
// a model material's base colour factor by its albedo texture's mean (ADR-0145). White when empty.
[[nodiscard]] math::Vec3 texture_mean_color(const assets::CookedTexture& texture);
// Per-texel albedo for bakes (ADR-2602): the first mip no larger than kLightmapAlbedoTextureSize on
// its longer side (else the smallest decoded one), copied; null for linear or empty textures,
// which bake with their mean colour instead.
inline constexpr std::uint32_t kLightmapAlbedoTextureSize = 512;
[[nodiscard]] std::shared_ptr<const render::Image> bake_albedo_image(const assets::CookedTexture& texture);

[[nodiscard]] Result<render::MeshData> static_mesh_data(scene::Scene& scene, scene::Entity entity, assets::AssetDatabase* db);

struct SceneLightmapBake {
    render::LightmapFile file;
    render::LightmapBakeStats stats;
    std::uint32_t receivers{0}; // lightmapped mesh renderers baked
    std::uint32_t blockers{0};  // other mesh renderers that only block and bounce light
    std::uint32_t lights{0};
    std::vector<std::string> warnings; // skipped renderers and why
};

// Everything a bake reads, copied out of a scene so the bake itself can run on another thread
// while the scene keeps changing (Studio).
struct PreparedLightmapBake {
    struct Item {
        Uuid entity;
        render::MeshData mesh;
        math::Mat4 model;
        math::Vec3 albedo{0.8f, 0.8f, 0.8f};
        math::Vec3 emissive{0, 0, 0};
        math::Vec3 specular{0.04f, 0.04f, 0.04f}; // F0 for the path tracer (ADR-2422)
        float roughness{0.5f};
        float transmission{0.0f}; // 1 - alpha of alpha-blended materials, traced as glass (ADR-2442)
        // Albedo texture sampled per texel by the lightmapper and path tracers (ADR-2602), the
        // material's uv tiling already applied to `mesh`'s uvs; null = `albedo` is the whole colour.
        std::shared_ptr<const render::Image> albedo_texture;
        bool receives{false};
    };
    std::vector<Item> items;
    std::vector<render::LightmapLight> lights;
    render::LightmapSky sky;
    render::LightmapSettings settings;
    std::vector<std::string> warnings;
};

// Gathers the scene (requires up-to-date WorldTransforms: call scene.update_transforms()). The
// sky is the Environment's HDR environment map (ADR-0236), its physical sky lit by the first
// directional light (ADR-2603), else its analytic sky times its ambient intensity; lights are the LightComponents (radiance = colour x
// intensity). Fails when no visible mesh renderer is lightmapped.
[[nodiscard]] Result<PreparedLightmapBake> prepare_scene_lightmap(scene::Scene& scene, assets::AssetDatabase* db,
                                                                  const render::LightmapSettings& settings = {});
// The same gather for the reference path tracer (ADR-2423): every visible renderer, lightmapped
// or not, with a warning for each one that cannot be traced; never fails for a lack of receivers.
[[nodiscard]] Result<PreparedLightmapBake> prepare_scene_path_trace(scene::Scene& scene, assets::AssetDatabase* db);
// A LightmapScene over a prepared gather (points into `prepared`, which must outlive it).
[[nodiscard]] render::LightmapScene prepared_lightmap_scene(const PreparedLightmapBake& prepared);
// The scene's primary perspective camera (else its first perspective one) as a path-trace camera.
[[nodiscard]] std::optional<render::PathTraceCamera> scene_path_trace_camera(scene::Scene& scene);
// Bakes a prepared scene (CPU, on `jobs` when given). Safe on any thread.
[[nodiscard]] Result<SceneLightmapBake> bake_prepared_lightmap(const PreparedLightmapBake& prepared, jobs::JobSystem* jobs = nullptr);
// prepare_scene_lightmap + bake_prepared_lightmap.
[[nodiscard]] Result<SceneLightmapBake> bake_scene_lightmap(scene::Scene& scene, assets::AssetDatabase* db,
                                                            const render::LightmapSettings& settings = {},
                                                            jobs::JobSystem* jobs = nullptr);

// What a stored bake entry is checked against: the mesh's geometry and the entity's world
// transform (quantised to 0.1 mm), so moved or edited objects stop using a bake made for them.
[[nodiscard]] std::uint64_t scene_lightmap_fingerprint(const render::MeshData& mesh, const math::Mat4& world) noexcept;

// Default bake location for a project-relative scene path: "scenes/main.vscene" ->
// "scenes/main.vlightmap".
[[nodiscard]] std::string default_lightmap_path(std::string_view scene_path);

} // namespace gamut::runtime
