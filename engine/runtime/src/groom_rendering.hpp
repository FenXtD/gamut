// SPDX-License-Identifier: Apache-2.0
// Groom components drawn as strands (ADR-0370), grown on a procedural head or on the entity's own
// skinned mesh with skin-bound roots (ADR-0974). Private to the runtime module.
#pragma once
#include "gamut/core/hash.hpp"
#include "gamut/ecs/world.hpp"
#include "gamut/groom/binding.hpp"
#include "gamut/groom/cards.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/simulation.hpp"
#include "gamut/render/gpu_context.hpp"
#include "gamut/render/mesh.hpp"

#include <atomic>
#include <chrono>
#include <span>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace gamut::render {
class SceneRenderer;
struct Camera3D;
struct DirectionalLight;
struct Environment;
}
namespace gamut::scene {
class Scene;
}
namespace gamut::jobs {
class JobSystem;
}

namespace gamut::runtime {

struct ExtractStats;
class GpuAssetCache;
struct GpuModel;
struct GroomLodReport;

// Defined in scene_rendering.cpp: per-joint bind-space-to-world skin matrices of a skinned mesh
// entity (the GPU palette before its inverse-model factor).
bool groom_skin_matrices(scene::Scene& scene, ecs::Entity entity, const Uuid& model_uuid, const GpuModel& model,
                         std::uint32_t skin_index, const Uuid& skeleton, std::vector<math::Mat4>& out);

// Defined in scene_rendering.cpp: `base` morph weights with the skin's corrective shapes added
// (ADR-0220), as the mesh renderer draws them; false when the skin has none.
bool groom_corrective_weights(scene::Scene& scene, const Uuid& model_uuid, const GpuModel& model, std::uint32_t skin_index,
                              std::uint32_t mesh_index, const Uuid& skeleton, std::span<const float> base, std::vector<float>& out);

// A body collider fitted to one skin joint's vertices in the bind pose (ADR-0981).
struct GroomBodyCapsule {
    std::uint32_t joint{0}; // skin joint index
    math::Vec3 a, b;        // bind space
    float radius{0};
};

class GroomCache {
public:
    // Steps, deforms and submits every enabled Groom component of `scene` (after renderer.begin()).
    void extract(scene::Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer, const render::Camera3D& camera,
                 std::uint32_t render_height, jobs::JobSystem* jobs, ExtractStats& stats,
                 const render::DirectionalLight* sun = nullptr, const render::Environment* env = nullptr);
    // Releases the GPU chunk meshes and every groom (their next use rebuilds them).
    void clear(render::GpuContext& ctx);
    [[nodiscard]] std::size_t instance_count() const noexcept { return instances_.size(); }
    // ADR-1930: the .vgroom files at `paths` (relative to assets/) changed on disk; every groom
    // drawing one of them rebinds it on its next extract. Returns how many grooms were marked.
    std::size_t reload_assets(const std::vector<std::string>& paths);
    // ADR-1627: what the LOD chose for `entity` when it was last drawn.
    [[nodiscard]] bool lod_report(const Uuid& entity, GroomLodReport& out) const;
    // ADR-1934: the groom `entity` grew for `component` (rest guides and strands, in the space
    // of its surface: the procedural head's or the mesh's), or null when it has not been built
    // for a component with the same build fields (same_build), or failed.
    [[nodiscard]] const groom::Groom* grown(const Uuid& entity, const groom::GroomComponent& component) const;

private:
    // GPU strand deform (ADR-0982): cooked strand records and the palette the compute pass
    // writes, two regions (this frame and the previous one, for motion vectors).
    struct GpuStrands {
        rhi::Device* device{nullptr};
        rhi::BufferHandle records, output;
        std::uint32_t region{0}; // palette matrices per region
        std::uint32_t current{0}; // region written last
        groom::Lod lod{-1.0f, 0}; // LOD of the last deform (strands < 0: none yet)
        // Per chunk of the full strand set: the guides its strands read and how far its points
        // can stray from them (root-frame offset, curl, frizz, width), for draw bounds.
        std::vector<std::vector<std::uint32_t>> chunk_guides;
        std::vector<float> chunk_pad;
        GpuStrands() = default;
        GpuStrands(const GpuStrands&) = delete;
        GpuStrands& operator=(const GpuStrands&) = delete;
        ~GpuStrands();
    };
    // ADR-2308: a layer's hair cards on the GPU: the card mesh, rewritten each frame from the
    // guides, and the colour texture made from the card atlas.
    struct GpuCards {
        render::GpuContext* ctx{nullptr};
        render::GpuMesh mesh;
        rhi::TextureHandle texture;
        render::MeshData data;
        std::vector<math::Vec3> positions, normals;
        GpuCards() = default;
        GpuCards(const GpuCards&) = delete;
        GpuCards& operator=(const GpuCards&) = delete;
        ~GpuCards();
    };
    struct LayerState {
        std::unique_ptr<GpuStrands> gpu;
        bool gpu_failed{false}; // buffers could not be made: deform on the CPU
        groom::GuideSim sim;
        std::vector<math::Vec3> cache_pose; // ADR-2312: this frame's guide cache pose
        groom::SimSettings settings;
        groom::StrandBuffer strands;
        std::vector<math::Mat4> palette;
        std::vector<math::Aabb> guide_bounds; // GPU path: this frame's per-guide boxes
        std::vector<math::Vec4> knots;        // GPU path, authored strands (ADR-2307): this frame's guide knots
        // View culling (ADR-0996): how far strand points (and their width) reach from the guide
        // points, < 0 until computed; whether the guides moved since the strands were last built,
        // and whether the last view skipped the layer (its previous palette region is stale).
        float reach{-1.0f};
        bool fresh{true};
        bool skipped{false};
        // Strand reuse (ADR-1500): the guide points and LOD the strands (CPU) or palette regions
        // (GPU) were last built from. Bitwise equal guides at the same LOD give the same strands,
        // so they are not rebuilt. GPU: `still` once both palette regions hold `built` (no motion).
        std::vector<math::Vec3> built;
        groom::Lod built_lod{-1.0f, 0};
        bool still{false};
        std::uint32_t chunk_count{0};
        std::vector<math::Aabb> chunk_bounds; // CPU path: per packed chunk, padded
        groom::Binding binding;               // surface Mesh: roots bound to the head surface
        std::vector<groom::Attachment> roots; // surface Mesh: this frame's per-guide attachments
        std::unique_ptr<groom::ComponentRig> rig; // ADR-1918: the component's hair rig on this layer
        // ADR-1924: the clump tier (one card-wide strand per clump, same guides), built the first
        // time the layer is drawn small; `clump_draw` holds its strand and GPU caches.
        groom::Layer clump_layer;
        std::unique_ptr<LayerState> clump_draw;
        bool clump_tried{false};
        groom::GroomTier tier{groom::GroomTier::Strands};
        // ADR-2308: the card tier, built the first time the layer is drawn as cards.
        std::unique_ptr<groom::HairCards> cards;
        std::unique_ptr<GpuCards> gpu_cards;
        bool cards_tried{false};
        bool on_cards{false};
    };
    // Surface Mesh (ADR-0974): the part of the mesh the groom grew on, in mesh space.
    struct MeshSurface {
        Uuid model;
        std::uint32_t mesh_index{0};
        groom::SurfaceSelection selection;
        std::vector<render::SkinVertex> skin; // per selection vertex (empty: rigid mesh)
        std::vector<std::uint32_t> needed;    // selection vertices any binding reads
        std::vector<math::Vec3> deformed;     // per selection vertex, world space (needed ones only)
        std::vector<math::Mat4> joints;       // this frame's skin matrices
        groom::Sphere rest_head;              // fitted to the selection, mesh space
        groom::DistanceField field;           // of the selection, mesh space (ADR-0992); hair collides with it
        // The field being built on a background job (ADR-0994); shared so the job outlives a
        // groom that is removed meanwhile. Until it is ready the hair collides with rest_head.
        struct FieldBuild {
            groom::Surface surface;
            groom::DistanceField field;
            std::atomic<bool> ready{false};
        };
        std::shared_ptr<FieldBuild> field_build;
        groom::Attachment field_at;           // this frame: mesh space -> world, from the head joint
        std::vector<GroomBodyCapsule> body;   // neck, chest, shoulders: long hair rests on them
        std::int32_t head_joint{-1};          // skin joint index of bind_joint, -1 = entity transform
        groom::SurfaceMorphs morphs;          // the mesh's morph targets on the needed vertices (ADR-0991)
        std::vector<float> default_weights;   // the mesh's default morph weights
        std::vector<float> weights;           // scratch: this frame's weights with correctives added
        std::vector<math::Vec3> morphed;      // per selection vertex, mesh space, after morphs (needed ones only)
        bool skinned{false};
        // ADR-1918, rig skeleton: the skin joints named rig_bones..., their bind pose (mesh space)
        // as hair joints, and this frame's poses relative to the head joint.
        std::vector<std::uint32_t> bones;
        std::vector<groom::HairJoint> bone_joints;
        std::vector<math::Mat4> bone_bind;
        std::vector<groom::JointPose> bone_pose;
    };
    struct Instance {
        groom::GroomComponent key;
        groom::Groom groom;
        std::vector<LayerState> layers;
        std::unique_ptr<MeshSurface> mesh;
        std::chrono::steady_clock::time_point last_step{};
        bool stepped{false};
        float anim_time{0.0f}; // ADR-1918: simulated seconds, the auto rig's sway clock
        groom::SimLod sim_lod{groom::SimLod::Full}; // ADR-0995, from the projected head height
        bool failed{false}; // the mesh surface could not be built for `key` (warned once)
        bool reload{false}; // ADR-1930: its .vgroom changed on disk; rebind on the next extract
        Uuid tried_model;   // surface Mesh: the model and mesh the surface was last built from
        std::uint32_t tried_index{0};
        std::uint64_t seen{0};
        // ADR-1627: the last drawn view's LOD inputs and choices (per layer; strands < 0 = culled).
        float last_pixels{0.0f};
        std::vector<groom::Lod> last_lod;
        std::vector<groom::GroomTier> last_tier;
    };
    const render::GpuMesh* chunk_mesh(render::GpuContext& ctx, std::uint32_t points, std::uint32_t subdivisions = 1);
    // Creates `ls.gpu` for `layer` (records uploaded); false when buffers cannot be made.
    static bool build_gpu(render::GpuContext& ctx, LayerState& ls, const groom::Layer& layer);
    // ADR-2308: poses and submits `layer`'s cards from `guides`; false when the layer has none
    // (built on first use) or they cannot be uploaded.
    static bool draw_cards(render::GpuContext& ctx, render::SceneRenderer& renderer, LayerState& ls, const groom::Layer& layer,
                           std::span<const math::Vec3> guides, math::Quat head, const groom::GroomComponent& c, std::uint64_t motion);

    std::unordered_map<Uuid, Instance, UuidHash> instances_;
    std::unordered_map<std::uint32_t, render::GpuMesh> chunk_meshes_;
    std::uint64_t calls_{0};
};

} // namespace gamut::runtime
