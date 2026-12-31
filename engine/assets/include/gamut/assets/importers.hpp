// SPDX-License-Identifier: Apache-2.0
// Source-asset importers. Importers are pure functions from source files + settings to cooked
// data, so they can run on any worker thread and be unit tested without a GPU.
#pragma once
#include <span>
#include "gamut/assets/cooked.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gamut::assets {

struct TextureImportSettings {
    bool srgb{true};
    bool mipmaps{true};
    std::uint32_t max_size{4096}; // larger sources are downsampled by whole mip levels
    bool flip_y{false};
    // Sampling for sprites, particles and materials using the texture: "nearest" keeps pixel art
    // crisp (and stops sprite-sheet cells bleeding into each other). Not baked into the pixels.
    bool nearest{false};
    // GPU block compression variants baked next to the RGBA8 mips: "none", "auto" (BC7 + ASTC
    // 4x4), "small" (BC1 + ASTC 6x6) or a '+'-separated codec list (see texture_compression.hpp).
    std::string compression{"none"};
    bool compression_thorough{false}; // slower, higher-quality encoder searches
    // > 0 (and < 1): the texture is used with an alpha test at this cutoff, so mips rescale alpha to
    // keep the source's alpha-test coverage (render::preserve_alpha_coverage; Unity's "Mip Maps
    // Preserve Coverage"). Without it, cutout foliage and fences fade away with distance.
    float alpha_coverage_cutoff{0.0f};
    [[nodiscard]] json::Value to_json() const;
    static TextureImportSettings from_json(const json::Value& v);
};

// A corrective shape on a model (ADR-0220). With `morph` empty a shape is baked at import: the
// offsets that make linear blend skinning reproduce the `target` method ("dual_quaternion") with
// `joint` turned `degrees` about `axis` (its rest frame), named "Corrective.<joint>.<degrees>".
// With `morph` set, that existing target (sculpted in Blender, say) is driven instead. Either way
// its weight rises from 0 at `start_degrees` to 1 at `degrees`. A baked corrective is split into
// `steps` shapes at evenly spaced angles (in-betweens, "Corrective.<joint>.<angle>" each) that
// cross-fade, because an offset that is exact at one angle overshoots at half the weight.
struct CorrectiveSettings {
    std::string joint;
    math::Vec3 axis{1, 0, 0};
    float degrees{90.0f};
    float start_degrees{0.0f};
    std::string morph;
    std::string target{"dual_quaternion"};
    std::uint32_t skin{0};
    std::uint32_t steps{3}; // baked shapes (1..8)
    [[nodiscard]] json::Value to_json() const;
    static Result<CorrectiveSettings> from_json(const json::Value& v);
    bool operator==(const CorrectiveSettings&) const = default;
};

// Bone key layers (ADR-1070), as Unreal's additive layer tracks: keyed offsets added to one bone's
// animated local pose, baked into the clip on import. A key's translation is added (parent space,
// metres) and its rotation (pitch, yaw, roll in degrees, as Quat::euler) is applied after the
// clip's own rotation. Offsets are linear between keys and hold before the first and after the
// last; the bone's channels get keys at the union of the old and the layer's times (step channels
// stay step, cubic-spline ones become linear).
struct ClipLayerKey {
    float time{0.0f};
    math::Vec3 translation{};
    math::Vec3 rotation{}; // degrees
    bool operator==(const ClipLayerKey&) const = default;
};
struct ClipBoneLayer {
    std::string bone;
    std::vector<ClipLayerKey> keys; // sorted by time
    bool operator==(const ClipBoneLayer&) const = default;
};
// The layer's offset at `time` (no keys: none).
[[nodiscard]] ClipLayerKey sample_layer(const ClipBoneLayer& layer, float time) noexcept;
// Bakes `layers` into `clip`, whose channels index `nodes`. Fails naming a bone `nodes` lacks.
[[nodiscard]] Result<void> apply_bone_layers(animation::Clip& clip, std::span<const ModelNode> nodes,
                                             std::span<const ClipBoneLayer> layers);
// Inserts a key at `key.time` (replacing a key within 1 ms of it), keeping keys sorted.
void set_layer_key(ClipBoneLayer& layer, const ClipLayerKey& key);

// One animation clip to import (ADR-0574), as Unity's clip list: `source` names a clip in the file;
// the result is called `name` (empty: the source name) and covers `start`..`end` seconds of it
// (end < 0: to the source's end), with keys and markers shifted to start at 0. `skip` drops the
// source clip. A source clip named by any non-skip entry is replaced by those entries' clips (list
// the whole range too to keep it); clips the list does not name are imported unchanged.
struct ClipImportSettings {
    std::string source;
    std::string name;
    float start{0.0f};
    float end{-1.0f};
    bool skip{false};
    // Loop flag of the resulting clip (ADR-0588): unset leaves it to the player.
    std::optional<bool> loop;
    // With loop set to true: play forward then backward (ADR-1052); `.meta` "loop": "ping_pong".
    bool ping_pong{false};
    // Bone key layers baked into the resulting clip (ADR-1070); `.meta` "layers".
    std::vector<ClipBoneLayer> layers;
    [[nodiscard]] json::Value to_json() const;
    static Result<ClipImportSettings> from_json(const json::Value& v);
    bool operator==(const ClipImportSettings&) const = default;
};

struct ModelImportSettings {
    float scale{1.0f};
    bool generate_tangents{true};    // when the source has none
    bool import_textures{true};
    std::uint32_t max_texture_size{4096};
    std::string texture_compression{"none"}; // as TextureImportSettings::compression
    // With texture_compression on: RGBA8 copies of mip levels larger than this many pixels are
    // not kept (0 keeps them all). Devices without the compressed formats decode those levels
    // on the CPU at load (assets::rgba8_level), so nothing stops rendering; the cooked file and
    // the cache shrink by about two thirds.
    std::uint32_t rgba8_max_size{0};
    // Vertex cache / overdraw / fetch order optimisation and automatic LODs (render::generate_lods).
    bool optimize_meshes{true};
    std::uint32_t lods{3};      // coarser levels per mesh (0..7); needs optimize_meshes
    float lod_error{0.05f};     // largest simplification error, relative to the mesh size
    // Virtualised geometry (ADR-0702): static meshes with at least virtual_geometry_min_triangles
    // triangles also get a cluster hierarchy, and the renderer draws a per-view cluster cut for
    // them instead of the LODs (which stay in the cooked file). Needs optimize_meshes.
    bool virtual_geometry{false};
    std::uint32_t virtual_geometry_min_triangles{8192};
    bool import_lights{true};   // glTF KHR_lights_punctual / FBX lights -> ModelLight
    bool import_cameras{true};  // glTF / FBX cameras -> ModelCamera
    // Multiplies light intensities on import. glTF lights are photometric (lux, candela); the
    // default 1/683 turns them back into the watt-based values Blender shows (its exporter
    // multiplies by 683 lm/W), which match Gamut light units. Use 1 for files written unitless.
    float light_intensity_scale{1.0f / 683.0f};
    // glTF clips: drop keys that linear interpolation reproduces (animation::reduce_keyframes).
    // keyframe_rotation_error is in degrees; keyframe_error is relative to each channel's largest
    // value. FBX clips are reduced by ufbx when they are baked.
    bool keyframe_reduction{true};
    float keyframe_rotation_error{0.05f};
    float keyframe_error{0.001f};
    // Skeleton migration files (`gamut.skeleton_migration` JSON, ADR-0206), relative to the
    // model's directory and inside the import sandbox, applied in order after import. Each one
    // checks the skeleton layout it was written for, so a changed source fails loudly instead of
    // being silently re-rigged. File imports only; memory imports warn and skip them.
    std::vector<std::string> skeleton_migrations;
    // Corrective shapes driven by joint angles (ADR-0220, assets/correctives.hpp), applied after
    // the migrations so they may name added joints.
    std::vector<CorrectiveSettings> correctives;
    // Clip list (ADR-0574): rename, split into ranges and skip clips, applied last.
    std::vector<ClipImportSettings> clips;
    // glTF alphaMode BLEND and FBX transparency (ADR-2413): "blend" draws them in the sorted
    // transparent pass; "alpha_test" keeps the old cutout (cutoff 0.5) for foliage authored as BLEND.
    std::string blend_as{"blend"};
    [[nodiscard]] json::Value to_json() const;
    static ModelImportSettings from_json(const json::Value& v);
};

// Applies `clips` to the model's animations. Fails (naming the entry) when an entry names a clip
// the file does not have, has an empty or inverted range, or two results share a name.
[[nodiscard]] Result<void> apply_import_clips(CookedModel& model, std::span<const ClipImportSettings> clips);
// The part of `clip` between `start` and `end` seconds, keys shifted to start at 0. Keys inside
// the range are kept and the ends are sampled; cubic-spline channels become linear between their
// keys; markers in range are kept.
[[nodiscard]] animation::Clip cut_clip(const animation::Clip& clip, float start, float end, std::string name);

struct ImportResult {
    std::vector<fs::Path> dependencies; // extra source files read (beyond the primary file)
    std::vector<std::string> warnings;
};

inline constexpr std::uint32_t kTextureImporterVersion = 6; // v6: KTX2 mips and direct Basis transcodes (ADR-0805); v5: IES profiles; v2: HDR (.hdr) sources keep linear float data; v3: BC/ASTC variants; v4: alpha_coverage_cutoff
inline constexpr std::uint32_t kModelImporterVersion = 21; // v21: BLEND / FBX transparency import as blended (ADR-2413); v20: separate FBX/OBJ roughness and metalness maps packed (ADR-1548); v19: FBX/OBJ bump maps become normal maps (ADR-1547); v18: gamut_wrinkles material extras (ADR-1381); v17: GAMUT_pose_correctives networks (ADR-1378); v16: MSFT_lod levels that share LOD 0's vertices (ADR-1369); v15: KHR_texture_basisu direct Basis transcodes (ADR-0805); v14: clip loop flag (ADR-0588); v13: clip list (rename, split, skip; ADR-0574); v12: glTF meshopt compression and KHR_texture_transform (ADR-0465); v11: corrective shapes; v10: skeleton migrations; v9: glTF keyframe reduction; v8: node lights and cameras; v2: skins and animations; v3: COLOR_0 vertex colours; v4: BC/ASTC textures; v5: mesh optimisation + LODs; v6: coverage-preserving base colour mips for MASK materials; v7: card LODs for leaf canopies

[[nodiscard]] Result<CookedTexture> import_texture(const fs::Path& path, const TextureImportSettings& settings);
// HDR (.hdr) sources: half-float pixels (limited to max_size x max_size/2), SH9 irradiance and a
// Reinhard-tonemapped sRGB preview in `mips`.
[[nodiscard]] CookedTexture cook_hdr_texture(const render::ImageF& image, std::string name, std::uint32_t max_size);
// Bump maps (ADR-1547). Model formats name a height map and a tangent-space normal map the same
// way (OBJ `bump`/`map_Bump`, which Blender's exporter also writes for normal maps; FBX BumpMap):
// a map whose pixels are mostly grey is a height map, one whose pixels are mostly bluish with
// colour is already a normal map.
[[nodiscard]] bool looks_like_normal_map(const render::Image& image) noexcept;
// Fewer than one pixel in ten has colour: a height map, even in a normal-map slot.
[[nodiscard]] bool looks_like_height_map(const render::Image& image) noexcept;
// A tangent-space normal map (glTF convention, green up, RGB = n * 0.5 + 0.5, alpha 255) from a
// height map's luminance: a Sobel gradient that wraps at the edges, as textures tile. Height 1 is
// `strength` / 64 of the larger image side deep, so a map looks alike at any resolution.
[[nodiscard]] render::Image height_to_normal_map(const render::Image& height, float strength = 1.0f);
// One glTF-style metallic-roughness texture (G roughness, B metalness, R and A 255) from separate
// grey maps (ADR-1548), each read by its luminance and scaled to the larger of the two (nearest
// texel). A missing map gives 255 in its channel, so the material factor alone applies;
// `glossiness` inverts the roughness map (gloss = 1 - roughness).
[[nodiscard]] render::Image pack_metallic_roughness(const render::Image* roughness, const render::Image* metalness,
                                                    bool glossiness = false);
[[nodiscard]] CookedTexture cook_texture(const render::Image& image, std::string name, bool srgb, bool mipmaps,
                                         std::uint32_t max_size, float alpha_coverage_cutoff = 0.0f);
// Basis Universal LDR KTX2 sources (ADR-0805): cooks like cook_texture + compress_cooked_texture,
// but takes the mip levels the file stores (box-filtering only the ones it lacks) and transcodes
// BC1/BC3/BC7/ASTC variants straight from the Basis blocks instead of re-encoding decoded RGBA.
// nullopt when `bytes` is not such a file or alpha_coverage_cutoff needs the generic path.
[[nodiscard]] std::optional<Result<CookedTexture>> cook_ktx2_texture(std::span<const std::uint8_t> bytes, std::string name,
                                                                     bool srgb, bool mipmaps, std::uint32_t max_size,
                                                                     float alpha_coverage_cutoff, std::string_view compression,
                                                                     CompressionEffort effort = CompressionEffort::Fast);
// Adds block-compressed variants of `texture.mips` for every codec in `setting`. HDR textures
// keep only their RGBA8 preview uncompressed (their float data is what lighting uses).
[[nodiscard]] Result<void> compress_cooked_texture(CookedTexture& texture, std::string_view setting,
                                                   CompressionEffort effort = CompressionEffort::Fast);
// Clears the RGBA8 pixels of levels larger than `max_size` when a compressed variant holds them
// (0, HDR textures and textures without a full variant are left alone).
void strip_rgba8_levels(CookedTexture& texture, std::uint32_t max_size);

// KHR_texture_transform applied to one glTF texture coordinate (top-left origin):
// uv' = offset + R(rotation) * (scale * uv), with the rotation counter-clockwise in UV space as in
// the extension's worked example. The importer bakes this into TEXCOORD_0 (ADR-0465).
[[nodiscard]] math::Vec2 gltf_texture_transform_uv(math::Vec2 uv, math::Vec2 offset, float rotation, math::Vec2 scale);

// Imports .gltf (with external or data-URI buffers/images) and .glb. External files must
// resolve inside `sandbox_root`; remote URIs and absolute paths are rejected.
[[nodiscard]] Result<CookedModel> import_gltf(const fs::Path& path, const ModelImportSettings& settings,
                                              const fs::Path& sandbox_root, ImportResult* result = nullptr);
// Imports a self-contained glTF from memory: a .glb, or .gltf JSON whose buffers and images are
// embedded (data URIs or the GLB binary chunk). External file references fail. `name` labels
// errors and warnings. Used for engine-embedded content such as the starter characters.
[[nodiscard]] Result<CookedModel> import_gltf_memory(std::span<const std::uint8_t> bytes, std::string_view name,
                                                     const ModelImportSettings& settings,
                                                     ImportResult* result = nullptr);

// Imports Autodesk FBX (binary and ASCII, 6.x-7.x) and Wavefront OBJ (+ .mtl) through ufbx
// (ADR-0173), converted to Gamut space (Y up, -Z forward, metres) with pivots and geometric
// transforms folded in: meshes per material, PBR/legacy materials, embedded or sandboxed external
// textures, nodes, skins, blend shapes, baked animation stacks, lights and cameras. Same sandbox
// rules as import_gltf.
[[nodiscard]] Result<CookedModel> import_fbx(const fs::Path& path, const ModelImportSettings& settings,
                                             const fs::Path& sandbox_root, ImportResult* result = nullptr);
// FBX/OBJ from memory: embedded textures only, external references fail. `name` must end in
// .fbx or .obj (the format is detected from the content, the name labels messages).
[[nodiscard]] Result<CookedModel> import_fbx_memory(std::span<const std::uint8_t> bytes, std::string_view name,
                                                    const ModelImportSettings& settings,
                                                    ImportResult* result = nullptr);

// Writes a cooked model as glTF 2.0 JSON with an embedded base64 buffer: geometry, skin
// streams, material factors (no textures), nodes, skins and animations. Round-trips through
// import_gltf (with scale 1).
[[nodiscard]] Result<std::string> export_gltf_json(const CookedModel& model);
[[nodiscard]] Status export_gltf(const CookedModel& model, const fs::Path& path);

// Importer warnings for what reducing a mesh's authored weights to four normalized influences
// changed: unweighted vertices, dropped influences (with the largest dropped weight) and duplicate
// joint entries. Empty when nothing changed.
[[nodiscard]] std::vector<std::string> skin_weight_warnings(std::string_view mesh, const render::SkinWeightStats& stats);

} // namespace gamut::assets
