// SPDX-License-Identifier: Apache-2.0
// Runtime glue between scenes, cooked assets and the renderer:
// - GpuAssetCache uploads cooked textures/models (and built-in primitives) once per device.
// - instantiate_model() (from gamut/assets/instantiate.hpp) turns a cooked model into entities.
// - extract_scene() feeds a scene's cameras, lights, meshes and sprites to the renderers.
#pragma once
#include <array>
#include <cstdlib>
#include "gamut/animation/animation.hpp"
#include "gamut/animation/crowd.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/assets/async_loader.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/instantiate.hpp"
#include "gamut/render/atmosphere.hpp"
#include "gamut/render/impostor.hpp"
#include "gamut/render/irradiance_bake.hpp"
#include "gamut/render/irradiance_volume.hpp"
#include "gamut/render/lightmap.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/render/sprite_batch.hpp"
#include "gamut/runtime/eye_shading.hpp"
#include "gamut/runtime/wrinkle_shading.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/scene/scene.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::terrain {
struct Heightfield;
}

namespace gamut::runtime {

// V.A.U.L.T. asynchronous loading (GpuAssetCache::set_async_loading).
struct AsyncLoadingSettings {
    // Decoded bytes uploaded per pump() (per rendered frame). At least one asset is uploaded per
    // pump even when it alone exceeds the budget.
    std::size_t upload_budget_bytes{8u << 20};
    std::uint32_t max_in_flight{4}; // decodes running on workers at once
};

struct AsyncLoadingStats {
    std::uint32_t pending{0};         // requested, not uploaded yet (queued + decoding + decoded)
    std::uint32_t uploaded_last_pump{0};
    std::size_t uploaded_bytes_last_pump{0};
    std::uint64_t uploaded{0}, failed{0}; // totals
    std::uint32_t shaders_compiling{0};   // surface shaders on worker jobs (ADR-0469)
    std::uint64_t shaders_compiled{0};    // surface shaders created from worker compiles
};

// V.A.U.L.T. residency (GpuAssetCache::set_residency, ADR-0088).
struct ResidencySettings {
    std::size_t budget_bytes{0};       // resident texture + model bytes allowed; 0 = unlimited
    std::uint32_t min_idle_frames{60}; // pumps an asset must go unused before it may be evicted
    // Mip streaming (texture assets used by .vmat materials and decals): each texture keeps only
    // the mip levels its largest on-screen footprint needs, measured against screen_height.
    bool mip_streaming{false};
    std::uint32_t screen_height{1080};
    std::uint32_t min_streamed_size{64}; // never drop below this edge length (smaller textures never stream)
    std::uint32_t mip_drop_frames{30};   // pumps a texture must want less detail before it drops levels
    std::uint32_t restreams_per_pump{4}; // level changes started per pump
};

struct ResidencyStats {
    std::size_t resident_bytes{0};
    std::uint32_t resident_assets{0};
    std::uint64_t evicted{0};       // total assets evicted for the budget
    std::size_t evicted_bytes{0};   // total bytes evicted for the budget
    bool over_budget{false};        // every asset over the budget was in recent use
    std::uint64_t frame{0};         // pump() count, the residency clock
    std::uint32_t streamed_textures{0}; // resident textures below their full resolution
    std::uint64_t restreams{0};         // total mip-level changes applied
    std::uint64_t budget_drops{0};      // total level drops forced by the budget (in-use textures)
};

// One texture or model counted by residency (GpuAssetCache::resident_assets, ADR-0565).
struct ResidentAsset {
    Uuid uuid;
    std::size_t bytes{0};
    bool model{false};               // a model's vertex/index buffers; otherwise a texture
    std::uint64_t idle_frames{0};    // pumps since it was last drawn
};

// Approximate on-screen size in pixels of a world-space bounding box seen by `camera` on a
// screen `screen_height` pixels tall (the diameter of its bounding sphere, nearest point).
[[nodiscard]] float projected_pixels(const render::Camera3D& camera, const math::Aabb& world_bounds,
                                     std::uint32_t screen_height) noexcept;

struct GpuModel {
    std::vector<render::GpuMesh> meshes;
    std::vector<render::Material> mesh_materials; // one per mesh, textures resolved
    std::vector<rhi::TextureHandle> textures;
    assets::CookedModel cpu; // node graph + materials (vertex data cleared after upload)
    // GPU skinning metadata, per mesh: bind-space bounds of the vertices influenced by each joint
    // index (empty for unskinned meshes) and the highest joint index used (-1 = unskinned).
    std::vector<std::vector<math::Aabb>> joint_bounds;
    std::vector<std::int32_t> max_joint;
    std::vector<animation::AnimationSet::Node> skeleton; // node names/parents for joint binding
    // glTF node.weights by node name (nodes overriding their mesh's default morph weights).
    std::vector<std::pair<std::string, std::vector<float>>> node_morph_weights;
    // Per mesh: the eyeballs found on it (ADR-0412); those meshes draw with the built-in eye
    // shader, whose parameters are scaled per draw (eye_shader_params).
    std::vector<std::optional<EyeSetup>> eyes;
    // Per mesh: expression wrinkle maps (ADR-1381); those meshes draw with the built-in wrinkle
    // shader, whose region weights come from the draw's morph weights (wrinkle_shader_params).
    std::vector<std::optional<WrinkleSetup>> wrinkles;
};

// Uploads a cooked texture: the first block-compressed variant the device can sample (in the
// cooker's preference order) when `allow_compressed`, otherwise the RGBA8 mips. `chosen`
// receives the uploaded codec, or nullopt for RGBA8.
// A texture asset as a light cookie image (ADR-0195): the smallest mip with at least
// SceneRenderer::kCookieSize pixels on its long side, sRGB-encoded RGBA8 (linear textures are encoded).
[[nodiscard]] Result<render::Image> load_cookie_image(assets::AssetDatabase& db, const Uuid& texture);
[[nodiscard]] Result<rhi::TextureHandle> upload_cooked_texture(render::GpuContext& ctx, const assets::CookedTexture& texture,
                                                               bool allow_compressed = true,
                                                               std::optional<assets::TextureCodec>* chosen = nullptr,
                                                               std::uint32_t base_level = 0);

class GroomCache;

// What strand hair level of detail chose for one Groom component the last time it was drawn
// (ADR-1627), for tools such as the Studio Hair panel.
struct GroomLodReport {
    float head_pixels{0.0f};          // projected head height in pixels, scaled by the hair detail setting
    std::uint8_t sim_tier{0};         // groom::SimLod: 0 full, 1 half substeps, 2 rest pose
    std::uint32_t layers{0};          // hair layers (one per region)
    std::uint32_t layers_drawn{0};    // layers inside the view
    float strands{1.0f};              // mean fraction of render strands kept by the drawn layers
    std::uint32_t segments{0};        // largest segment count the drawn layers render with
    std::uint32_t full_segments{0};   // the same at full detail
    std::uint32_t clump_layers{0};    // drawn layers on the clump tier (ADR-1924): one card-wide strand per clump
    std::uint32_t card_layers{0};     // drawn layers as hair cards (ADR-2308)
    std::uint64_t frame{0};           // extract call that produced it (grows every rendered view)
};

} // namespace gamut::runtime
namespace gamut::text {
class FontStack;
}
namespace gamut::runtime {

class GpuAssetCache {
public:
    GpuAssetCache(render::GpuContext& ctx, assets::AssetDatabase* db) : ctx_(&ctx), db_(db) {}
    ~GpuAssetCache();
    GpuAssetCache(const GpuAssetCache&) = delete;
    GpuAssetCache& operator=(const GpuAssetCache&) = delete;

    // With asynchronous loading on, an asset not resident yet returns ErrorCode::Pending (and is
    // requested); callers skip or draw without it and ask again next frame. Failures are cached
    // with their message until evict()/clear(). Without it, the first call loads synchronously.
    [[nodiscard]] Result<rhi::TextureHandle> texture(const Uuid& uuid);
    // V.A.U.L.T.: texture and model loads read and decode on Background jobs of `jobs`, and
    // pump() uploads finished ones under a byte budget. nullptr returns to synchronous loading
    // (waiting for decodes in flight). The job system must outlive the cache or be detached
    // first. Environment maps (HDR bakes) stay synchronous. The database must not be
    // refresh()ed while loads are in flight: call wait_loads() first.
    void set_async_loading(jobs::JobSystem* jobs, const AsyncLoadingSettings& settings = {});
    [[nodiscard]] bool async_loading() const noexcept { return loader_ != nullptr; }
    // Uploads decoded assets within the budget; returns the uploads made. extract_scene() and
    // extract_sprites() call it, so the budget applies per rendered view.
    std::uint32_t pump();
    // Blocks until every requested asset is resident or failed (loading screens, tests, captures).
    void finish_loads();
    // Blocks until no decode is running (before AssetDatabase::refresh()).
    void wait_loads();
    [[nodiscard]] AsyncLoadingStats async_stats() const;
    // Residency: every resident texture/model is accounted (uploaded bytes) and stamped when used
    // (texture()/model() hits, and cached materials touching their textures). Over the budget,
    // pump() evicts assets unused for `min_idle_frames` pumps, least recently used first; assets
    // in recent use are never evicted (over_budget reports it). Evicted assets reload on their
    // next use. GPU memory is released by the RHI once in-flight frames are done with it.
    void set_residency(const ResidencySettings& settings) noexcept { residency_settings_ = settings; }
    [[nodiscard]] const ResidencySettings& residency_settings() const noexcept { return residency_settings_; }
    [[nodiscard]] ResidencyStats residency() const;
    // Every resident texture and model with its GPU bytes, largest first (memory profiler, ADR-0565).
    [[nodiscard]] std::vector<ResidentAsset> resident_assets() const;
    // Starts loading without using the result (scene preloading); no-op when synchronous.
    void prefetch(const Uuid& uuid, assets::LoadType type, assets::LoadPriority priority = assets::LoadPriority::Low);
    // True when the asset is resident, failed, or loads synchronously on first use (nothing to
    // wait for); false while an async load is queued or decoding.
    [[nodiscard]] bool settled(const Uuid& uuid, assets::LoadType type) const;
    // Mip streaming input: a texture (or every texture of a material, scaled by its UV tiling)
    // covers about `pixels` on screen this frame. The largest footprint per frame wins.
    void note_footprint(const Uuid& texture, float pixels);
    void note_material_footprint(const Uuid& material, float pixels);
    // The textures embedded in a resident model (glTF) used by one of its meshes.
    void note_model_footprint(const Uuid& model, std::uint32_t mesh, float pixels);
    // A mesh of a model that is reloading after an eviction: the bounds and texture use kept
    // from its last residency give the footprint, so the reload uploads only the levels needed.
    void note_reloading_model(const Uuid& model, std::uint32_t mesh, const math::Mat4& world, const render::Camera3D& camera);
    // Resident top mip level of a texture asset (0 = full resolution); nullopt when not resident.
    [[nodiscard]] std::optional<std::uint32_t> texture_level(const Uuid& uuid) const;
    // Same for texture `index` embedded in a resident model.
    [[nodiscard]] std::optional<std::uint32_t> model_texture_level(const Uuid& model, std::uint32_t index) const;
    // Streaming key of an embedded model texture (stable for a model uuid and texture index).
    [[nodiscard]] static Uuid embedded_texture_key(const Uuid& model, std::uint32_t index) noexcept;
    // True when the texture's import settings ask for nearest ("filter": "nearest") sampling.
    [[nodiscard]] bool texture_nearest(const Uuid& uuid);
    // HDR texture asset baked into an image-based-lighting environment map (created on first
    // use and cached; failures are cached and logged once until the asset is evicted).
    [[nodiscard]] Result<const render::EnvironmentMap*> environment(const Uuid& uuid);
    // The sun removed from that HDR before baking (ADR-0236); `found` is false before the map is
    // built, for sun-free skies and for unknown assets.
    [[nodiscard]] render::ExtractedSun environment_sun(const Uuid& uuid) const;
    void set_environment_bake(const render::EnvironmentBakeSettings& s) noexcept { env_bake_ = s; }
    // Physical sky baked into an environment map; re-baked only when the settings change (the
    // sun by more than about half a degree), so animated time of day stays cheap.
    [[nodiscard]] Result<const render::EnvironmentMap*> atmosphere(const render::AtmosphereSettings& s);
    [[nodiscard]] std::uint32_t atmosphere_bakes() const noexcept { return atmosphere_bakes_; }
    // Block-compressed uploads (on by default; off forces RGBA8 for every texture loaded later).
    void set_compressed_textures(bool enabled) noexcept { allow_compressed_ = enabled; }
    // Which compressed texture variants to decode for this device (assets::VariantFilter).
    [[nodiscard]] assets::VariantFilter variant_filter() const;
    [[nodiscard]] std::uint32_t compressed_texture_count() const noexcept { return compressed_uploads_; }
    // Off = upload RGBA8 (decoding BC/ASTC-only levels on the CPU once at load). The player turns
    // it off on software rasterisers (ADR-0435); applies to textures uploaded afterwards.
    void set_allow_compressed(bool allow) noexcept { allow_compressed_ = allow; }
    [[nodiscard]] bool allow_compressed() const noexcept { return allow_compressed_; }
    // Largest texture edge uploaded (0 = no limit): larger textures start at the first mip level
    // that fits. The player sets 1024 on software rasterisers, where RGBA8 decodes of 2048 px
    // block-compressed maps would take four times their GPU memory (ADR-0463).
    void set_max_texture_size(std::uint32_t px) noexcept { max_texture_size_ = px; }
    [[nodiscard]] std::uint32_t max_texture_size() const noexcept { return max_texture_size_; }
    // The first level of a `levels`-level, w x h texture within max_texture_size().
    [[nodiscard]] std::uint32_t size_cap_level(std::uint32_t w, std::uint32_t h, std::size_t levels) const noexcept;

    // Reflection probe captures (managed by extract_scene, keyed by entity).
    struct ProbeCapture {
        std::unique_ptr<render::EnvironmentMap> map;
        math::Vec3 position{};
        std::uint32_t revision{0}, resolution{0};
        bool seen{false};
    };
    [[nodiscard]] std::unordered_map<std::uint64_t, ProbeCapture>& probe_captures() noexcept { return probes_; }
    [[nodiscard]] std::uint32_t probe_capture_count() const noexcept { return probe_capture_count_; }
    void note_probe_capture() noexcept { ++probe_capture_count_; }
    [[nodiscard]] bool capturing_probes() const noexcept { return capturing_probes_; }
    void set_capturing_probes(bool on) noexcept { capturing_probes_ = on; }
    // ADR-2496: private previews (the Hair panel's) render with probes off but still draw strand
    // grooms, which probe captures otherwise leave out.
    [[nodiscard]] bool grooms_in_capture() const noexcept { return grooms_in_capture_; }
    void set_grooms_in_capture(bool on) noexcept { grooms_in_capture_ = on; }
    [[nodiscard]] Result<render::SceneRenderer*> probe_renderer();
    // Captures allowed per extract_scene call (spreads probe captures over frames; 0 = none).
    void set_probe_captures_per_frame(std::uint32_t n) noexcept { probe_budget_ = n; }
    [[nodiscard]] std::uint32_t probe_captures_per_frame() const noexcept { return probe_budget_; }
    // Irradiance volumes (managed by extract_scene, keyed by entity). A rebake fills `pending`
    // progressively while `active` (the last finished bake) keeps lighting the scene.
    struct IrradianceBake {
        std::unique_ptr<render::IrradianceVolume> active, pending;
        render::IrradianceBaker baker;
        render::IrradianceRefresher refresher; // dynamic volumes, after the bake finished
        render::IrradianceGrid grid;
        std::uint32_t revision{0}, resolution{0}, bounces{0};
        float normal_offset{0.0f};
        bool seen{false};
    };
    [[nodiscard]] std::unordered_map<std::uint64_t, IrradianceBake>& irradiance_bakes() noexcept { return irradiance_; }
    // Probes baked per extract_scene call, across all volumes (0 = no baking).
    void set_irradiance_probes_per_frame(std::uint32_t n) noexcept { irradiance_budget_ = n; }
    [[nodiscard]] std::uint32_t irradiance_probes_per_frame() const noexcept { return irradiance_budget_; }
    [[nodiscard]] std::uint32_t irradiance_bakes_completed() const noexcept { return irradiance_completed_; }
    void note_irradiance_bake() noexcept { ++irradiance_completed_; }
    [[nodiscard]] const render::EnvironmentBakeSettings& environment_bake() const noexcept { return env_bake_; }
    [[nodiscard]] Result<const GpuModel*> model(const Uuid& uuid);
    // Registers an already-cooked model under a UUID (tools, tests, procedural content).
    [[nodiscard]] Result<const GpuModel*> add_model(const Uuid& uuid, assets::CookedModel model);
    // Material asset (.vmat) resolved to a render material with its textures uploaded. Results
    // (including failures) are cached until evict()/clear(), so a broken file is read once, not
    // every frame. Missing or non-texture references leave the slot empty (white/flat default).
    [[nodiscard]] Result<render::Material> material(const Uuid& uuid);
    // Drops cached materials only (after a .vmat changed on disk).
    void evict_materials() noexcept { materials_.clear(); }
    // Surface shader asset (.vshader) compiled into a fragment shader. Failures are cached (and
    // logged once) like materials; materials using a broken shader fall back to built-in PBR.
    // With asynchronous loading on (ADR-0469) the compile runs on a Background job and this
    // returns ErrorCode::Pending until pump() creates the shaders; materials meanwhile draw with
    // built-in PBR and are rebuilt when it arrives. finish_loads() waits for compiles too.
    [[nodiscard]] Result<rhi::ShaderHandle> surface_shader(const Uuid& uuid);
    // The vertex shaders of a surface shader asset with a vertex function (ADR-0170), compiled
    // with it by surface_shader(); nullptr when it has none or failed (the material then uses the
    // built-in vertex stage).
    [[nodiscard]] const render::SurfaceVertexStage* surface_vertex_stage(const Uuid& uuid);
    // True when the compiled surface shader's code has no `discard` (false while compiling or failed).
    [[nodiscard]] bool surface_shader_never_discards(const Uuid& uuid);
    // The named parameters and textures a compiled surface shader declares (ADR-0171); nullptr
    // when it failed to compile.
    [[nodiscard]] const render::SurfaceDeclarations* surface_declarations(const Uuid& uuid);
    // Drops compiled surface shaders and the materials using them (after a .vshader changed).
    void evict_shaders();
    // The built-in terrain surface shader (terrain::terrain_surface_code()), compiled on first use.
    [[nodiscard]] Result<rhi::ShaderHandle> terrain_shader();
    // Whether terrain_shader() is the 16-layer texture-array variant (not on OpenGL ES, ADR-1286).
    [[nodiscard]] bool terrain_texture_arrays() const noexcept { return terrain_arrays_; }
    // The texture-array terrain shader's four textures for one terrain (ADR-1286), cached by
    // `key` (the entity): the splat weight array of `data` (re-uploaded per dirty chunk), the
    // layer texture and normal map arrays drawn from `albedo` / `normals` (invalid = none;
    // arrays stop at the last valid layer) at `layer_size` pixels, and the layer `table`
    // (terrain::terrain_layer_table). Missing pieces fall back to the context's defaults.
    struct TerrainTextures {
        rhi::TextureHandle weights, albedo, normals, table;
    };
    [[nodiscard]] TerrainTextures terrain_textures(std::uint64_t key, const std::shared_ptr<terrain::Heightfield>& data,
                                                   const std::array<rhi::TextureHandle, 16>& albedo,
                                                   const std::array<rhi::TextureHandle, 16>& normals, std::uint32_t layer_size,
                                                   const std::array<math::Vec4, 32>& table);
    // Called once per extract_scene: terrain texture sets unused for many calls are released.
    void retire_terrain_textures();
    [[nodiscard]] std::size_t terrain_texture_sets() const noexcept { return terrain_gpu_.size(); }
    [[nodiscard]] rhi::TextureHandle flat_normal() const noexcept;
    // The built-in eye surface shader (eye_surface_code(), ADR-0412), compiled on first use.
    [[nodiscard]] Result<rhi::ShaderHandle> eye_shader();
    [[nodiscard]] Result<rhi::ShaderHandle> wrinkle_shader(); // ADR-1381; an error on OpenGL ES
    // Octahedral impostor of a renderer's mesh (ADR-0956): the mesh (model asset mesh,
    // procedural mesh or built-in primitive) and its material's base colour, base colour texture and alpha cutoff baked
    // on the CPU into an atlas on first use, with the quad and impostor material that draw it.
    // Cached per mesh, material, tint and bake size until clear(); failures (no geometry, an
    // unreadable model, a shader that does not compile) are cached as nullptr.
    struct ImpostorBakeJob; // a bake running on a Background job (asynchronous loading only)
    struct Impostor {
        render::GpuMesh quad;
        render::Material material;
        rhi::TextureHandle albedo, normal;
        render::ImpostorAtlas atlas_info; // bake metadata; pixel data is released after upload
        bool failed{false};
        std::shared_ptr<ImpostorBakeJob> pending; // set while the bake runs
        bool cast_shadows{true};
        float roughness{1.0f};
    };
    // Octahedral impostor of a renderer's mesh (ADR-0956), baked once and cached. With
    // asynchronous loading on, the bake runs on a Background job and this returns nullptr until
    // it has finished (callers keep drawing the mesh); otherwise it bakes synchronously.
    [[nodiscard]] const Impostor* impostor(const scene::MeshRendererComponent& renderer, const scene::ProceduralMesh* procedural,
                                           const render::ImpostorBakeSettings& bake = {});
    [[nodiscard]] std::uint32_t impostor_bakes() const noexcept { return impostor_bakes_; }
    // Built-in shaders whose first use took a worker's compile rather than compiling (ADR-1537).
    [[nodiscard]] std::uint32_t builtin_shaders_prewarmed() const noexcept { return builtin_prewarmed_; }
    [[nodiscard]] std::uint32_t impostor_bakes_pending() const noexcept;
    // Runs impostor bakes on `jobs` (Background priority) without turning on asynchronous asset
    // loading (ADR-0963): Studio keeps synchronous model and texture loads but no longer stalls a
    // frame on a bake. Ignored while set_async_loading has a job system (that one is used). Bakes
    // in flight on the previous system are waited for. nullptr = bake synchronously.
    void set_background_bakes(jobs::JobSystem* jobs);
    // Synchronous loads only (no set_async_loading): texture() and model() answer
    // ErrorCode::Pending, without loading, for an asset the gate returns true for, and the
    // renderer draws without it until a later frame asks again. Studio gates assets whose stale
    // import waits on its background queue, so a frame never cooks one itself (ADR-2611).
    using LoadGate = std::function<bool(const Uuid&)>;
    void set_load_gate(LoadGate gate) { load_gate_ = std::move(gate); }
    [[nodiscard]] std::uint32_t gated_loads() const noexcept { return gated_loads_; }
    // model() past the gate, for a caller that needs the data now (placing a model in a scene).
    [[nodiscard]] Result<const GpuModel*> model_now(const Uuid& uuid);
    // Built-in primitive mesh: "cube", "sphere", "plane", "cylinder". nullptr when unknown.
    [[nodiscard]] const render::GpuMesh* primitive(std::string_view name);
    // GPU copy of a procedural mesh (scene::ProceduralMeshComponent), uploaded on first use and
    // cached by the mesh's id. nullptr for an empty mesh or a failed upload (logged once).
    [[nodiscard]] const render::GpuMesh* procedural(const scene::ProceduralMesh& mesh);
    // Advances the procedural-mesh clock and destroys GPU copies not drawn during the last
    // `keep_frames` frames (meshes replaced or removed by their entities). extract_scene() calls it.
    void collect_procedural(std::uint32_t keep_frames = 8);
    [[nodiscard]] std::size_t procedural_count() const noexcept { return procedural_.size(); }
    // Per-drawer morphed copy of model mesh `mesh` (morph targets applied on the CPU with
    // `weights`), keyed by `key` (the drawing entity). Re-uploaded only when the weights change;
    // shares the base mesh's index, LOD and skin buffers. nullptr when the mesh has no targets,
    // every weight is 0, or the upload failed (draw the base mesh). Copies unused for a few
    // frames are destroyed by collect_procedural(). `pose_offsets` (ADR-1378) are the mesh's pose
    // network offsets for this frame (assets::pose_network_offsets), added after the targets;
    // `pose_signature` identifies them (0 = no correction), so an unchanged pose is not re-uploaded.
    [[nodiscard]] const render::GpuMesh* morphed(std::uint64_t key, const Uuid& model_id, const GpuModel& model,
                                                 std::uint32_t mesh, std::span<const float> weights,
                                                 std::span<const math::Vec3> pose_offsets = {}, std::uint64_t pose_signature = 0);
    [[nodiscard]] std::size_t morphed_count() const noexcept { return morphed_.size(); }
    // Crowd animation (ADR-0200): one clip of a model's skin baked into a GPU palette buffer
    // (frame 0 = bind pose, frames 1.. = the clip). Baked on first use per (model, skin, clip) and
    // released when the model is evicted or reloaded. nullptr when the model has no such skin or
    // the bake failed (logged once). An empty or unknown clip name gives the bind pose only.
    struct CrowdClip {
        const GpuModel* model{nullptr};
        animation::CrowdBake bake;         // at most one clip
        rhi::BufferHandle buffer;          // bake.matrices, storage-read
        std::vector<std::uint32_t> meshes; // model meshes skinned by the skin
        bool failed{false};
    };
    [[nodiscard]] const CrowdClip* crowd_clip(const Uuid& model_id, const GpuModel& model, std::uint32_t skin,
                                              std::string_view clip);
    [[nodiscard]] std::size_t crowd_clip_count() const noexcept;
    [[nodiscard]] std::size_t crowd_bytes() const noexcept;
    [[nodiscard]] std::uint64_t morph_uploads() const noexcept { return morph_uploads_; }
    // Baked lighting (ADR-0125). The lightmap file at a project-relative path, read, validated and
    // uploaded on first use (invalid texture when missing or damaged; the failure is logged once).
    [[nodiscard]] rhi::TextureHandle lightmap(std::string_view path);
    // The lightmapped GPU copy of a MeshRenderer's geometry for the lightmap at `path`; nullptr
    // when the file has no entry for the entity or its geometry changed since the bake (stale
    // entries draw unlightmapped; logged once per entity). Built on first use.
    // The directional atlas of the lightmap at `path` (ADR-0130), loaded with lightmap(); invalid
    // when the bake has none.
    [[nodiscard]] rhi::TextureHandle lightmap_direction(std::string_view path);
    // Direction of the sun the lightmap's shadowmask was baked for (ADR-0131); zero when none.
    [[nodiscard]] math::Vec3 lightmap_shadowmask_direction(std::string_view path);
    // The baked light probes of the lightmap at `path` (ADR-0133) as an irradiance volume that
    // lights dynamic and non-lightmapped objects; nullptr when the file has none.
    [[nodiscard]] const render::IrradianceVolume* lightmap_probes(std::string_view path);
    // The lightmapped copy of a static renderer, and the atlas uv offset its instance applies:
    // congruent copies baked at different atlas places share one GPU mesh (ADR-0135), so they
    // still batch. mesh is null when the lightmap has no current bake for the entity.
    struct LightmappedMesh {
        const render::GpuMesh* mesh{nullptr};
        math::Vec2 uv_offset{};
    };
    [[nodiscard]] LightmappedMesh lightmapped_mesh(std::string_view path, scene::Scene& scene, scene::Entity entity);
    // GPU meshes created for lightmapped renderers so far (shared copies count once).
    [[nodiscard]] std::size_t lightmapped_mesh_count() const noexcept;
    // Light cookie image (ADR-0195) of a texture asset (load_cookie_image), read on first use;
    // `version` changes when the asset is re-imported (evict), so renderers re-register it.
    // nullptr when missing (logged once).
    struct CookieImage {
        render::Image image;
        std::uint64_t key{0}, version{0};
    };
    [[nodiscard]] const CookieImage* cookie(const Uuid& texture);
    // Drops loaded lightmaps (after a re-bake) so the next request reads the file again.
    void evict_lightmaps();
    [[nodiscard]] std::size_t lightmap_count() const noexcept { return lightmaps_.size(); }
    // Drops one asset (e.g. after re-import) so the next request reloads it.
    void evict(const Uuid& uuid);
    void clear();
    // After a GPU device loss (ADR-0157): drops every GPU object (clear(), on the old context,
    // which must still be alive) and continues on `ctx`. CPU-side settings (residency, async
    // loading, environment bake, footprints) are kept; assets reload on their next use. Models
    // registered with add_model() are dropped and must be added again.
    void rebind(render::GpuContext& ctx);
    [[nodiscard]] render::GpuContext& context() noexcept { return *ctx_; }
    [[nodiscard]] assets::AssetDatabase* database() noexcept { return db_; }
    // Per-entity groom state (simulation, strands, chunk meshes; ADR-0370), created on first use.
    [[nodiscard]] GroomCache& grooms();
    // ADR-1930: the .vgroom files at `paths` changed; Groom components drawing them rebind.
    std::size_t reload_grooms(const std::vector<std::string>& paths);
    // The strand LOD of the Groom on `entity` (its scene uuid) the last time it was drawn
    // (ADR-1627); nullopt when it has not been drawn by this cache.
    [[nodiscard]] std::optional<GroomLodReport> groom_lod(const Uuid& entity) const;
    // World-space text (ADR-0424): `text` rendered at kWorldTextLinePixels per line into a white
    // texture whose alpha is the glyph coverage, cached by content. Wraps at `wrap_lines` line
    // heights when > 0; align is 0 left, 1 centre, 2 right. `font` is a .ttf/.otf path under the
    // database's assets folder (ADR-0426; empty, missing or broken = the built-in fonts, which also
    // back up glyphs the font lacks). Text wider than kWorldTextMaxPixels is drawn at fewer pixels
    // per line instead of being cut off (see pixels_per_line). Errors for text with nothing to
    // draw. Entries unused for kWorldTextKeepFrames extract_scene calls are freed.
    struct WorldText {
        rhi::TextureHandle texture;
        std::uint32_t width{0}, height{0}; // pixels, padding included
        std::uint32_t lines{0};
        std::uint32_t last_used{0};
        float pixels_per_line{64.0f}; // kWorldTextLinePixels, or less for very wide text
    };
    static constexpr float kWorldTextLinePixels = 64.0f;
    static constexpr std::uint32_t kWorldTextMaxPixels = 4096;
    static constexpr std::uint32_t kWorldTextPadding = 2;
    static constexpr std::uint32_t kWorldTextKeepFrames = 120;
    [[nodiscard]] Result<const WorldText*> world_text(std::string_view text, bool bold, std::uint8_t align, float wrap_lines,
                                                       std::string_view font = {});
    void trim_world_text(); // advances the frame counter and frees stale entries (extract_scene calls it)
    [[nodiscard]] std::size_t world_text_count() const noexcept { return world_texts_.size(); }
    // The job system given to set_async_loading (also runs groom simulation); may be null.
    [[nodiscard]] jobs::JobSystem* job_system() const noexcept { return jobs_; }
    // Where impostor bakes run: the async loading job system, else set_background_bakes'.
    [[nodiscard]] jobs::JobSystem* bake_jobs() const noexcept { return jobs_ ? jobs_ : bake_jobs_; }

private:
    std::shared_ptr<GroomCache> grooms_; // shared_ptr: GroomCache is private to the runtime
    std::unordered_map<std::string, WorldText> world_texts_;
    std::shared_ptr<text::FontStack> world_font_medium_, world_font_bold_; // built on first use
    std::unordered_map<std::string, std::shared_ptr<text::FontStack>> world_font_custom_; // "<path>\0<b|m>"; empty stack = failed
    std::uint32_t world_text_frame_{0};
    jobs::JobSystem* jobs_{nullptr};
    render::GpuContext* ctx_;
    assets::AssetDatabase* db_;
    std::unordered_map<Uuid, rhi::TextureHandle, UuidHash> textures_;
    std::unordered_map<Uuid, bool, UuidHash> nearest_;
    std::unordered_map<Uuid, std::unique_ptr<render::EnvironmentMap>, UuidHash> environments_;
    std::unordered_map<Uuid, Error, UuidHash> environment_errors_;
    std::unordered_map<Uuid, render::ExtractedSun, UuidHash> environment_suns_;
    render::EnvironmentBakeSettings env_bake_;
    std::unique_ptr<render::EnvironmentMap> atmosphere_;
    render::AtmosphereSettings atmosphere_key_;
    std::uint32_t atmosphere_bakes_{0};
    // GAMUT_NO_COMPRESSED_TEXTURES=1 uploads the RGBA8 mips instead of BC/ASTC variants: software
    // rasterisers (lavapipe) decode block formats per sample, which makes test captures very slow.
    bool allow_compressed_{std::getenv("GAMUT_NO_COMPRESSED_TEXTURES") == nullptr};
    std::uint32_t max_texture_size_{0};
    std::uint32_t compressed_uploads_{0};
    std::unordered_map<std::uint64_t, ProbeCapture> probes_;
    std::unique_ptr<render::SceneRenderer> probe_renderer_;
    std::uint32_t probe_capture_count_{0}, probe_budget_{1};
    bool capturing_probes_{false};
    bool grooms_in_capture_{false};
    std::unordered_map<std::uint64_t, IrradianceBake> irradiance_;
    std::uint32_t irradiance_budget_{8}, irradiance_completed_{0};
    std::unordered_map<Uuid, std::unique_ptr<GpuModel>, UuidHash> models_;
    struct CrowdKey {
        Uuid model;
        std::uint32_t skin{0};
        std::string clip;
        bool operator==(const CrowdKey&) const = default;
    };
    struct CrowdKeyHash {
        std::size_t operator()(const CrowdKey& k) const noexcept {
            return UuidHash{}(k.model) ^ (std::hash<std::string>{}(k.clip) * 31u) ^ (k.skin * 0x9E3779B9u);
        }
    };
    std::unordered_map<CrowdKey, std::unique_ptr<CrowdClip>, CrowdKeyHash> crowd_;
    void drop_crowd(const Uuid* model); // nullptr = every bake
    struct StringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    // Looked up by string_view without building a key string (per renderer, per frame).
    std::unordered_map<std::string, render::GpuMesh, StringHash, std::equal_to<>> primitives_;
    std::unordered_map<Uuid, Result<render::Material>, UuidHash> materials_;
    std::unordered_map<Uuid, Result<rhi::ShaderHandle>, UuidHash> shaders_;
    std::unordered_map<Uuid, std::unique_ptr<render::SurfaceVertexStage>, UuidHash> vertex_stages_;
    std::unordered_map<Uuid, render::SurfaceDeclarations, UuidHash> shader_declarations_;
    std::unordered_map<Uuid, bool, UuidHash> shader_never_discards_;
    struct PendingShader; // a surface-shader compile on a worker job
    std::unordered_map<Uuid, std::shared_ptr<PendingShader>, UuidHash> pending_shaders_;
    std::unique_ptr<jobs::Counter> shader_jobs_{std::make_unique<jobs::Counter>()};
    // Built-in terrain, eye, wrinkle and foliage impostor (ADR-1541) shaders compiled on a worker as soon as asynchronous
    // loading starts (ADR-1537), so their first use creates the GPU object instead of compiling.
    struct PendingBuiltin;
    enum BuiltinShader : std::size_t { kBuiltinTerrain, kBuiltinEye, kBuiltinWrinkles, kBuiltinImpostor, kBuiltinCount };
    std::array<std::shared_ptr<PendingBuiltin>, kBuiltinCount> builtin_compiles_{};
    void warm_builtin_shaders();
    [[nodiscard]] Result<rhi::ShaderHandle> builtin_fragment(BuiltinShader which, std::string_view code, const char* name);
    // The prewarmed program when there is one, else compiled now; with its vertex shaders.
    [[nodiscard]] Result<SurfaceShaderObjects> builtin_program(BuiltinShader which, std::string_view code, const char* name);
    void wait_shader_compiles();
    bool install_compiled_shaders(); // pump(): true when a shader arrived
    void install_shader(const Uuid& uuid, const std::string& path, const std::string& code, Result<SurfaceShaderProgram> program);
    std::optional<Result<rhi::ShaderHandle>> terrain_shader_;
    bool terrain_arrays_{false};
    struct TerrainGpu {
        std::weak_ptr<terrain::Heightfield> data;
        const terrain::Heightfield* data_ptr{nullptr};
        std::uint32_t resolution{0}, groups{0};
        std::vector<std::uint64_t> revisions; // chunk revisions the weights were uploaded at
        rhi::TextureHandle weights, albedo, normals, table;
        std::array<rhi::TextureHandle, 16> albedo_src{}, normal_src{};
        std::uint32_t albedo_layers{0}, normal_layers{0}, layer_size{0};
        std::array<math::Vec4, 32> table_data{};
        std::uint64_t used{0};
    };
    std::unordered_map<std::uint64_t, TerrainGpu> terrain_gpu_;
    std::uint64_t terrain_epoch_{0};
    void destroy_terrain_gpu(TerrainGpu& g);
    std::optional<Result<SurfaceShaderObjects>> impostor_shader_; // ADR-0956, compiled on first use
    std::unordered_map<std::uint64_t, Impostor> impostors_;
    std::uint32_t impostor_bakes_{0};
    std::uint32_t builtin_prewarmed_{0};
    const Impostor* finish_impostor(Impostor& out, Result<render::ImpostorAtlas> atlas);
    std::optional<Result<rhi::ShaderHandle>> eye_shader_;
    std::optional<Result<rhi::ShaderHandle>> wrinkle_shader_;
    struct ProceduralEntry {
        render::GpuMesh mesh;
        std::uint64_t last_used{0};
        bool failed{false};
    };
    std::unordered_map<std::uint64_t, ProceduralEntry> procedural_;
    struct LightmapEntry {
        rhi::TextureHandle texture;
        rhi::TextureHandle direction; // directional atlas (ADR-0130); invalid for non-directional bakes
        math::Vec3 shadowmask_direction{0, 0, 0}; // sun the atlas alpha is a shadowmask for (ADR-0131)
        std::unique_ptr<render::IrradianceVolume> probes; // baked light probes (ADR-0133); null when none
        std::vector<render::LightmapFileEntry> entries; // the file's UV sets (atlas pixels released after upload)
        struct Shared {
            render::GpuMesh gpu;
            std::uint64_t geometry{0}; // hash of the source mesh (every vertex attribute and index)
            std::size_t entry{0};      // the file entry whose uvs the mesh carries
        };
        std::vector<std::unique_ptr<Shared>> shared; // stable addresses: draws batch on the mesh pointer
        std::unordered_map<Uuid, std::optional<LightmappedMesh>, UuidHash> meshes; // nullopt = no entry or stale
    };
    std::unordered_map<std::string, LightmapEntry> lightmaps_;
    std::unordered_map<Uuid, std::optional<CookieImage>, UuidHash> cookies_; // nullopt = failed
    std::uint64_t cookie_versions_{0};
    struct MorphEntry {
        Uuid model;
        std::uint32_t mesh{0};
        std::vector<float> weights;
        std::uint64_t pose{0}; // pose network signature of the upload (ADR-1378)
        render::GpuMesh gpu;
        std::uint64_t last_used{0};
    };
    std::unordered_map<std::uint64_t, MorphEntry> morphed_;
    std::vector<render::Vertex3D> morph_scratch_;
    std::uint64_t morph_uploads_{0};
    void drop_morphed(const Uuid* model); // all copies, or those of one model
    std::uint64_t procedural_clock_{0};
    struct Resident {
        std::size_t bytes{0};
        std::uint64_t last_used{0};
    };
    std::unordered_map<Uuid, Resident, UuidHash> resident_;
    std::unordered_map<Uuid, std::vector<Uuid>, UuidHash> material_textures_; // texture refs per material
    ResidencySettings residency_settings_;
    ResidencyStats residency_stats_;
    void touch(const Uuid& uuid) noexcept;
    void make_resident(const Uuid& uuid, std::size_t bytes);
    void enforce_residency();
    struct Streamed {
        std::uint32_t width{0}, height{0}, levels{0}; // full resolution; 0 until resident
        std::uint32_t level{0};                         // resident top level
        std::vector<std::size_t> tail_bytes;            // bytes uploaded when starting at level i
        float seen_pixels{0.0f};
        std::uint64_t seen_frame{~0ull}; // frame the footprint was noted in
        std::uint64_t lower_since{0};    // frame the texture started wanting fewer levels (0 = no)
        std::int32_t pending{-1};        // level requested from the loader (async)
    };
    std::unordered_map<Uuid, Streamed, UuidHash> stream_;
    [[nodiscard]] std::uint32_t wanted_level(const Streamed& s) const noexcept;
    [[nodiscard]] std::uint32_t max_level(const Streamed& s) const noexcept;
    void stream_mips();
    void restream(const Uuid& uuid, std::uint32_t level);
    // Embedded model textures stream under embedded_texture_key(); the registry maps keys back
    // to (model, index). Entries are never removed (keys are deterministic), so late loader
    // results for an evicted model are recognised and dropped. Shared with loader workers.
    struct EmbeddedRef {
        Uuid model;
        std::uint32_t index{0};
    };
    struct EmbeddedRegistry {
        mutable std::mutex mutex;
        std::unordered_map<Uuid, EmbeddedRef, UuidHash> refs;
        [[nodiscard]] std::optional<EmbeddedRef> find(const Uuid& key) const;
    };
    std::shared_ptr<EmbeddedRegistry> embedded_{std::make_shared<EmbeddedRegistry>()};
    // The live handle a streamed texture key refers to (texture asset or model texture slot);
    // `owner` receives the asset whose residency accounts it.
    [[nodiscard]] rhi::TextureHandle* streamed_handle(const Uuid& key, Uuid* owner = nullptr);
    void forget_model_streams(const GpuModel& model, const Uuid& uuid);
    struct ModelHint { // per mesh, kept after eviction
        std::vector<math::Aabb> bounds;
        std::vector<std::vector<std::uint32_t>> textures;
    };
    std::unordered_map<Uuid, ModelHint, UuidHash> model_hints_;
    [[nodiscard]] static std::vector<std::uint32_t> mesh_textures(const assets::CookedModel& model, std::uint32_t mesh);
    void replace_texture(const Uuid& uuid, const assets::CookedTexture& cooked, std::uint32_t level);
    std::unique_ptr<assets::AsyncLoader> loader_;
    AsyncLoadingSettings async_settings_;
    jobs::JobSystem* bake_jobs_{nullptr}; // set_background_bakes (ADR-0963)
    LoadGate load_gate_;                  // ADR-2611
    std::uint32_t gated_loads_{0};        // loads the gate answered Pending
    void wait_impostor_bakes();
    AsyncLoadingStats async_stats_;
    [[nodiscard]] Result<rhi::TextureHandle> upload_texture(const Uuid& uuid, const assets::CookedTexture& cooked);
};

// instantiate_model() moved to gamut/assets/instantiate.hpp; runtime:: keeps the name.
using assets::instantiate_model;

struct ExtractStats {
    std::uint32_t meshes{0}, sprites{0}, lights{0}, missing_assets{0};
    std::uint32_t light_cookies{0}; // spot lights drawn with a cookie texture (ADR-0195)
    std::uint32_t reflection_probes{0}; // captured probes handed to the renderer
    std::uint32_t irradiance_volumes{0}; // volumes with baked probes in the scene
    bool lightmap_probes{false};         // the lightmap's baked probes lit dynamic objects this frame (ADR-0133)
    std::uint32_t irradiance_probes_baked{0}; // probes baked during this call
    std::uint32_t irradiance_probes_refreshed{0}; // dynamic-volume probes re-captured during this call
    std::uint32_t skinned{0}; // meshes drawn with GPU skinning
    std::uint32_t morphed{0}; // meshes drawn with morph targets applied
    std::uint32_t correctives{0}; // meshes with at least one corrective shape weighted in (ADR-0220)
    std::uint32_t pose_networks{0}; // pose-corrective network evaluations (one per skeleton and network, ADR-1378)
    std::uint32_t crowd_agents{0}; // CrowdAgent entities drawn from baked clips (ADR-0200)
    std::uint32_t lightmapped{0}; // meshes drawn with baked lighting (ADR-0125)
    std::uint32_t terrain_chunks{0}; // terrain chunk meshes submitted (before culling)
    std::uint32_t foliage_instances{0}; // foliage instances submitted (within draw distance, before culling)
    std::uint32_t foliage_impostors{0}; // of those, submitted as impostor cards (ADR-0956; both in the cross-fade band)
    std::uint32_t particle_emitters{0}, particles{0}; // submitted (before camera culling)
    std::uint32_t particle_trails{0};                 // ribbon strips submitted
    std::uint32_t particle_meshes{0};                 // mesh particles submitted (ADR-0215), also in `particles`
    std::uint32_t particle_lights{0};                 // point lights carried by particles (ADR-0347, at most kMaxParticleLights)
    std::uint32_t decals{0}; // visible decal components submitted (before camera culling)
    std::uint32_t water_surfaces{0}; // visible water volumes submitted (before camera culling)
    std::uint32_t world_texts{0};    // TextRender cards submitted (ADR-0424)
    std::uint32_t line_renderers{0}; // LineRenderer ribbons submitted (ADR-0421)
    std::uint32_t trail_renderers{0}; // TrailRenderer ribbons submitted (ADR-0970)
    std::uint32_t fog_volumes{0};    // visible fog volumes submitted (ADR-0098; before camera culling)
    std::uint32_t mirrors{0};        // visible mirrors submitted (ADR-0282; before camera culling)
    std::uint32_t loading_assets{0}; // references skipped because their asset is still loading (async)
    // Groom components drawn as strands (ADR-0370): grooms, render strands after LOD, strand
    // chunk draws submitted (before culling) and guides simulated this call.
    std::uint32_t grooms{0}, groom_strands{0}, groom_chunks{0}, groom_guides{0};
    // Groom layers drawn from strands built in an earlier call because their guides did not
    // move (ADR-1500), and layers whose strands were built (CPU) or deformed (GPU) this call.
    std::uint32_t groom_reused{0}, groom_rebuilt{0};
    // ADR-2308: groom layers drawn as hair cards (low settings, small heads, no strand shaders).
    std::uint32_t groom_card_layers{0};
    // ADR-2625: strand draws whose segments were subdivided on the Catmull-Rom curve (close-ups).
    std::uint32_t groom_subdivided_layers{0};
    bool camera_found{false};
};

struct SceneViewSettings {
    render::Environment environment;
    // Used when the scene has no primary camera.
    render::Camera3D fallback_camera = render::Camera3D::look_at({6, 5, 8}, {0, 0.5f, 0});
};

// Copies an Environment component into renderer environment/sun settings (clamped).
void apply_environment(const gameplay::EnvironmentComponent& component, render::Environment& env,
                       render::DirectionalLight& sun);

// Adds the scene's WindZone and FoliageBender components to env (ADR-0976): directional zones add
// to env.wind and set the gusts; the kMaxWindZones spherical zones and kMaxFoliageBenders benders
// nearest `camera_position` become active. Requires up-to-date WorldTransforms.
void apply_wind_sources(scene::Scene& scene, math::Vec3 camera_position, render::Environment& env);

// The scene's first primary CameraComponent as a renderer camera, and its entity; nullopt when
// there is none. Requires up-to-date WorldTransforms. XR places the headset's tracking space at
// this camera (ADR-2421).
struct PrimaryCamera {
    ecs::Entity entity;
    render::Camera3D camera;
};
[[nodiscard]] std::optional<PrimaryCamera> primary_camera(scene::Scene& scene);

// Requires up-to-date WorldTransforms (call scene.update_transforms() first). Calls
// renderer.begin() and submits everything; the caller then calls renderer.render().
ExtractStats extract_scene(scene::Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer,
                           const SceneViewSettings& settings = {}, const render::Camera3D* camera_override = nullptr);

// Enables 2D lighting on `batch` when the scene has an enabled Light2D (ambient = sum of Global
// lights) and adds its Point/Spot lights; returns the number of local lights. Called by extract_sprites.
std::uint32_t extract_lights_2d(scene::Scene& scene, render::SpriteBatch& batch);
// Draws SpriteComponents, tilemaps and 2D particles (world units, XY plane) into a SpriteBatch in
// layer order, lit by the scene's 2D lights (see extract_lights_2d).
std::uint32_t extract_sprites(scene::Scene& scene, GpuAssetCache& assets, render::SpriteBatch& batch);

} // namespace gamut::runtime
