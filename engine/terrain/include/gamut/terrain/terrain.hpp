// SPDX-License-Identifier: Apache-2.0
// Heightmap terrain (ADR-0063). A `.vterrain` asset stores a square grid of normalized heights
// and per-sample splat weights for up to 16 material layers; a Terrain component places it in the
// scene with a world size, layer textures and collision settings.
//
// The terrain is split into chunks of kChunkQuads x kChunkQuads quads. Each chunk is one mesh
// whose coarser levels of detail (every 2nd, 4th ... sample) are index lists over the same
// vertices, with skirts hanging below every edge so neighbouring chunks drawn at different
// levels never show cracks. The renderer picks a level per chunk from its projected geometric
// error, like any other mesh with LODs; chunks are culled individually (frustum and GPU
// occlusion). Collision is a Jolt height field built from the same samples.
//
// Local space: the terrain spans x in [-size.x/2, size.x/2], z in [-size.z/2, size.z/2]; a
// sample with normalized height h sits at y = h * size.y. Sample (0, 0) is the -x/-z corner,
// rows advance along +z. The entity's translation and rotation place the terrain; its scale is
// ignored (use `size`).
//
// .vterrain (binary, little endian):
//   "VTRN"  u32 version (1 .. 6)  u32 resolution  u32 flags (version 3+: 1 = foliage, 2 = holes,
//                                                          version 4+: 4 = species channels,
//                                                          version 5+: 8 = layers 4..15,
//                                                          version 6: 16 = splat detail)
//   u32 splat_scale                version 6 with flag 16: 2 or 4 (ADR-1289)
//   u16 heights[resolution^2]      normalized height * 65535, row-major
//   u32 splat[splat_res^2]         RGBA8 layer weights, layer 0 in the lowest byte; splat_res =
//                                  (resolution - 1) * splat_scale + 1 (resolution without flag 16)
//   u8  foliage[resolution^2]      version 2, or 3 with flag 1: foliage density 0..255 (ADR-0409)
//   u8  holes[resolution^2]        version 3 with flag 2: 1 = hole sample (ADR-0411)
//   u32 channel bits               version 4 with flag 4: bit k set = species channel k + 1 follows
//   u8  channel[resolution^2]      one per set bit, ascending: per-species density (ADR-0955)
//   u32 groups                     version 5 with flag 8: extra splat groups, 1 .. 3 (ADR-1286)
//   u32 splat_extra[groups][splat_res^2]   RGBA8 weights of layers 4g+4 .. 4g+7
//   u64 FNV-1a 64 of every preceding byte
#pragma once

#include "gamut/core/hash.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gamut::terrain {

inline constexpr std::string_view kTerrainExtension = ".vterrain";
// 2 adds the foliage density mask (ADR-0409), 3 the hole mask and section flags (ADR-0411);
// 4 the per-species foliage density channels (ADR-0955), 5 paint layers 4..15 (ADR-1286); every
// file is written with the lowest version that holds its data.
inline constexpr std::uint32_t kTerrainVersion = 6;
inline constexpr std::uint32_t kChunkQuads = 32;      // quads per chunk side
inline constexpr std::uint32_t kMinResolution = 33;   // samples per side: 2^n + 1, 33 .. 4097
inline constexpr std::uint32_t kMaxResolution = 4097;
// Paint layers per RGBA8 splat group, and the layers of the first group (`Heightfield::splat`,
// the vertex colours and the OpenGL ES terrain shader, which shows these four only).
inline constexpr std::uint32_t kLayerCount = 4;
// Paint layers in all (ADR-1286): four splat groups of four.
inline constexpr std::uint32_t kMaxLayers = 16;
inline constexpr std::uint32_t kSplatGroups = kMaxLayers / kLayerCount;
// Splat detail (ADR-1289): the paint grid may be 2 or 4 times finer than the height grid, up
// to kMaxResolution samples a side (the GPU weight array holds one texel per splat sample).
inline constexpr std::uint32_t kMaxSplatScale = 4;
using LayerWeights = std::array<float, kMaxLayers>;
// Per-species foliage density channels besides the shared mask (ADR-0955). Channel 0 is the
// shared `Heightfield::foliage` mask every Foliage layer follows by default; channels 1..8 are
// owned by the Foliage layers whose `density_channel` names them, so grass, ferns and trees can
// be painted independently.
inline constexpr std::uint32_t kFoliageChannels = 8;

[[nodiscard]] bool valid_resolution(std::uint32_t resolution) noexcept;
// True for splat scales 1, 2 and 4 whose paint grid stays within kMaxResolution samples.
[[nodiscard]] bool valid_splat_scale(std::uint32_t resolution, std::uint32_t scale) noexcept;

// ---- data ----------------------------------------------------------------------------------

struct Heightfield {
    std::uint32_t resolution{0};
    std::vector<float> heights;          // normalized 0..1, resolution^2, row-major (z rows)
    // Paint grid samples per height quad (ADR-1289): 1, 2 or 4. Splat sample (sx, sz) sits at
    // height-grid coordinates (sx / scale, sz / scale), so every height sample has one.
    std::uint32_t splat_scale{1};
    // RGBA8 weights per splat sample, splat_resolution()^2 (layer 0 = lowest byte)
    std::vector<std::uint32_t> splat;
    // Layers 4..15 (ADR-1286): splat_extra[g] holds layers 4g+4 .. 4g+7 like `splat`; empty =
    // zero weight everywhere. The bytes of all groups at a sample sum to 255 (all zero reads as
    // layer 0). A group is allocated by the first weight written to one of its layers.
    std::array<std::vector<std::uint32_t>, kSplatGroups - 1> splat_extra;
    // Foliage density per sample, 0..255 (ADR-0409), painted with the Plant and Clear brushes.
    // Empty means full density everywhere; the first foliage stroke fills it with 255.
    std::vector<std::uint8_t> foliage;
    // Species density channels 1..kFoliageChannels (index 0 here is channel 1), same layout and
    // meaning as `foliage`: empty = full density, filled with 255 by the first stroke (ADR-0955).
    std::array<std::vector<std::uint8_t>, kFoliageChannels> foliage_channels;
    // Holes (ADR-0411) for caves, tunnels and wells: nonzero marks a hole sample. Every surface
    // triangle touching a hole sample is gone from the mesh, collision, ray casts, height queries,
    // foliage and the navmesh (the rule Jolt's height field uses). Empty means no holes.
    std::vector<std::uint8_t> holes;
    // Bumped on every edit, overall and for each chunk whose geometry the edit touched (runtime
    // only). Every TerrainSystem compares them with what it built, so several scenes (edit and
    // play copies) can share one heightfield and all follow its edits.
    std::uint64_t revision{0};
    std::vector<std::uint64_t> chunk_revisions; // chunks_per_side^2, row-major
    [[nodiscard]] bool empty() const noexcept { return resolution == 0; }
    [[nodiscard]] std::size_t index(std::uint32_t x, std::uint32_t z) const noexcept {
        return static_cast<std::size_t>(z) * resolution + x;
    }
    [[nodiscard]] std::uint32_t splat_resolution() const noexcept {
        return resolution == 0 ? 0 : (resolution - 1) * splat_scale + 1;
    }
    [[nodiscard]] std::size_t splat_count() const noexcept {
        return static_cast<std::size_t>(splat_resolution()) * splat_resolution();
    }
    [[nodiscard]] std::size_t splat_index(std::uint32_t sx, std::uint32_t sz) const noexcept {
        return static_cast<std::size_t>(sz) * splat_resolution() + sx;
    }
    // The splat sample at height sample (x, z).
    [[nodiscard]] std::size_t splat_index_at(std::uint32_t x, std::uint32_t z) const noexcept {
        return splat_index(x * splat_scale, z * splat_scale);
    }
    [[nodiscard]] float height(std::int32_t x, std::int32_t z) const noexcept; // clamped to the grid
    // Bilinear height at normalized coordinates (u along x, v along z, 0..1, clamped).
    [[nodiscard]] float sample(float u, float v) const noexcept;
    // Bilinear weights of layers 0..3 at normalized coordinates, as fractions of all layers
    // (they sum to 1 when no layer above 3 is painted there).
    [[nodiscard]] math::Vec4 weights(float u, float v) const noexcept;
    // Splat groups in use: 1 + the highest allocated extra group (ADR-1286).
    [[nodiscard]] std::uint32_t splat_groups() const noexcept;
    [[nodiscard]] bool has_splat_group(std::uint32_t group) const noexcept;
    // The RGBA8 word of `group` at splat sample index i (0 for an unallocated group).
    [[nodiscard]] std::uint32_t splat_word(std::uint32_t group, std::size_t i) const noexcept;
    // All layer weights of splat sample i, summing to 1.
    [[nodiscard]] LayerWeights sample_weights(std::size_t i) const noexcept;
    // Packs normalized weights into splat sample i (negative and non-finite count as 0, all zero =
    // layer 0), allocating extra groups only when a layer in them gets weight. True if changed.
    bool set_sample_weights(std::size_t i, const LayerWeights& w);
    // Bilinear weight of one layer (0..15) at normalized coordinates, a fraction of all layers.
    [[nodiscard]] float layer_weight(float u, float v, std::uint32_t layer) const noexcept;
    [[nodiscard]] LayerWeights layer_weights(float u, float v) const noexcept;
    // Bilinear foliage density (0..1) at normalized coordinates; 1 without a mask.
    [[nodiscard]] float foliage_density(float u, float v) const noexcept;
    [[nodiscard]] bool has_foliage_mask() const noexcept { return !foliage.empty() && foliage.size() == heights.size(); }
    // Makes the foliage mask explicit (255 everywhere) so a brush can lower it.
    void ensure_foliage_mask();
    // The same for a density channel: 0 = the shared mask, 1..kFoliageChannels = a species
    // channel. Channels above kFoliageChannels read as full density and are never written.
    [[nodiscard]] float foliage_density(float u, float v, std::uint32_t channel) const noexcept;
    [[nodiscard]] bool has_foliage_mask(std::uint32_t channel) const noexcept;
    void ensure_foliage_mask(std::uint32_t channel);
    // The mask of a channel (nullptr above kFoliageChannels); may be empty.
    [[nodiscard]] std::vector<std::uint8_t>* foliage_mask(std::uint32_t channel) noexcept;
    [[nodiscard]] const std::vector<std::uint8_t>* foliage_mask(std::uint32_t channel) const noexcept;
    [[nodiscard]] bool has_holes() const noexcept { return !holes.empty() && holes.size() == heights.size(); }
    // Hole flag of a sample (false outside the grid or without a mask).
    [[nodiscard]] bool hole(std::int32_t x, std::int32_t z) const noexcept;
    // True when the surface triangle at grid coordinates (gx, gz) (sample units, the same x = z
    // diagonal split as the mesh) touches a hole sample.
    [[nodiscard]] bool hole_at(float gx, float gz) const noexcept;
    void ensure_hole_mask();
    [[nodiscard]] std::uint32_t chunks_per_side() const noexcept { return resolution > 1 ? (resolution - 1) / kChunkQuads : 0; }
    // Records an edit of the inclusive sample rectangle: bumps the revision and that of every
    // chunk whose vertices (or normals, one sample further) the rectangle reaches.
    void touch(std::int32_t x0, std::int32_t z0, std::int32_t x1, std::int32_t z1) noexcept;
    void touch_all() noexcept;
};

// Packs four weights (0..1, normalized) into a splat sample and back.
[[nodiscard]] std::uint32_t pack_weights(math::Vec4 w) noexcept;
[[nodiscard]] math::Vec4 unpack_weights(std::uint32_t packed) noexcept;
// Sixteen weights into one RGBA8 word per group, the bytes summing to exactly 255 (ADR-1286);
// with weight in layers 0..3 only the first word equals pack_weights().
[[nodiscard]] std::array<std::uint32_t, kSplatGroups> pack_layer_weights(const LayerWeights& w) noexcept;
[[nodiscard]] LayerWeights unpack_layer_weights(const std::array<std::uint32_t, kSplatGroups>& words) noexcept;

// Changes the paint grid to `scale` samples per height quad (ADR-1289), resampling every layer
// bilinearly (a coarser grid keeps the samples it shares with the finer one). Fails for scales
// valid_splat_scale() rejects; touches everything when the scale changes.
Status set_splat_scale(Heightfield& hf, std::uint32_t scale);

// A flat heightfield at `height` painted entirely with layer 0. Fails for invalid resolutions.
[[nodiscard]] Result<Heightfield> make_flat(std::uint32_t resolution, float height = 0.0f);

[[nodiscard]] std::vector<std::uint8_t> serialize(const Heightfield& hf);
// Validates the header, size and checksum; untrusted input is safe to pass.
[[nodiscard]] Result<Heightfield> deserialize(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<Heightfield> load_file(const std::filesystem::path& path);
[[nodiscard]] Status save_file(const std::filesystem::path& path, const Heightfield& hf); // atomic

// Heightmap interchange with World Machine, Gaea, Houdini, Unity, Unreal and GIS tools:
// - 8- or 16-bit greyscale PNG (colour PNGs use luminance) and raw little-endian 16-bit
//   (.r16/.raw): integer samples, 0 maps to height 0 and 65535 to height 1.
// - Floating point (ADR-1278): OpenEXR (.exr; scanline or tiled, NONE/RLE/ZIPS/ZIP/PIZ/PXR24,
//   half/float/uint, the Y, R or Z channel), TIFF and GeoTIFF (.tif/.tiff; 8/16/32-bit
//   integer or 16/32/64-bit float, strips or tiles, none/LZW/Deflate/PackBits, both
//   predictors, GDAL no-data), PFM (.pfm) and raw little-endian 32-bit float (.r32). Values keep
//   the file's units; import maps a source range (by default the image's own lowest..highest
//   finite value) onto the height range.
// Image row 0 is heightfield row 0 (z = 0, the -z edge); `flip_rows` reverses that for tools
// that store the +z edge first. Raw files are N x N unless a width is given.
enum class HeightmapFormat : std::uint8_t { Auto, Png, Raw16, Raw32, Exr, Tiff, Pfm };
inline constexpr std::uint32_t kMaxHeightmapSize = 8192; // per side, before resampling
struct HeightImage {
    std::uint32_t width{0}, height{0};
    std::vector<std::uint16_t> samples; // integer images, row major, width * height
    // Floating-point images (ADR-1278), row major, width * height, in the file's units; NaN is
    // "no data" (imported as the low end of the range). Used instead of `samples` when set.
    std::vector<float> values;
    [[nodiscard]] bool is_float() const noexcept { return !values.empty(); }
    // Width * height samples in one of the two arrays.
    [[nodiscard]] bool valid() const noexcept;
};
struct HeightmapImport {
    std::uint32_t resolution{0}; // 0 = the image size when valid, else the nearest valid one
    bool flip_rows{false};
    float min_height{0.0f}, max_height{1.0f}; // normalized range the image maps onto
    // Floating-point images: the file values mapped onto min_height..max_height; equal (the
    // default) = the image's own lowest and highest finite value (ADR-1278).
    float source_low{0.0f}, source_high{0.0f};
};
// Lowest and highest finite value of a float image (integer images: 0 and 65535; {0, 0} when
// there are none).
[[nodiscard]] std::pair<float, float> heightmap_value_range(const HeightImage& img) noexcept;
// Every pixel as 0..1 through `settings`' source range (flip_rows and the height range are not
// applied); no data maps to 0. Empty when `img` is not valid.
[[nodiscard]] std::vector<float> normalized_heightmap(const HeightImage& img, const HeightmapImport& settings = {});
// Format from the extension: .png, .r16/.raw, .r32, .exr, .tif/.tiff, .pfm; anything else -> Auto.
[[nodiscard]] HeightmapFormat heightmap_format_for(const std::filesystem::path& path) noexcept;
// The valid resolution (2^n + 1, 33..4097) closest to `size`; ties pick the larger.
[[nodiscard]] std::uint32_t nearest_resolution(std::uint32_t size) noexcept;
// Auto sniffs PNG, EXR, TIFF and PFM signatures and falls back to raw 16-bit. `raw_width` gives
// the row length of a non-square raw file (0 = square). Untrusted input is safe: sizes are
// checked before decoding.
[[nodiscard]] Result<HeightImage> decode_heightmap(std::span<const std::uint8_t> bytes,
                                                   HeightmapFormat format = HeightmapFormat::Auto, std::uint32_t raw_width = 0);
// Bilinearly resamples `img` over all of `hf`'s heights (splat, foliage and holes are kept).
void apply_heightmap(Heightfield& hf, const HeightImage& img, const HeightmapImport& settings = {});
[[nodiscard]] Result<Heightfield> heightfield_from_heightmap(const HeightImage& img, const HeightmapImport& settings = {});
[[nodiscard]] Result<Heightfield> import_heightmap_file(const std::filesystem::path& path,
                                                        const HeightmapImport& settings = {}, std::uint32_t raw_width = 0);
// Png = 16-bit greyscale, Raw16 = little-endian samples, Auto is treated as Png. The float
// formats (Raw32, Exr, Tiff, Pfm) write heights * `float_scale` (pass the terrain's height in
// metres to export metres). Empty on failure.
[[nodiscard]] std::vector<std::uint8_t> encode_heightmap(const Heightfield& hf, HeightmapFormat format, float float_scale = 1.0f);
// Format from the extension (.png, .r16, .raw, .r32, .exr, .tif, .tiff, .pfm); atomic write.
[[nodiscard]] Status export_heightmap_file(const std::filesystem::path& path, const Heightfield& hf, float float_scale = 1.0f);

// Tiled heightmaps (World Machine, Gaea and Unreal tile sets, ADR-1278): joins a grid of tiles
// (row major, `columns` across, the first tile at the -x/-z corner) into one image. Tiles in a
// row share a height, tiles in a column a width. `shared_edges` = tiles repeat their neighbour's
// last row/column (World Machine "share edges", Unreal); the duplicate is dropped. Integer and
// float tiles can mix (integer tiles become 0..65535 values). Fails past kMaxHeightmapSize.
[[nodiscard]] Result<HeightImage> join_heightmap_tiles(std::span<const HeightImage> tiles, std::uint32_t columns, bool shared_edges);
// The tile files of a set from one of them: names ending in _x<N>_y<N> (World Machine, Unreal),
// _<col>_<row> or _y<N>_x<N> in the same folder with the same stem and extension. Returns the
// paths row major (y then x) and the column count; fails if the grid has gaps.
struct HeightmapTileSet {
    std::vector<std::filesystem::path> files;
    std::uint32_t columns{0}, rows{0};
};
[[nodiscard]] Result<HeightmapTileSet> find_heightmap_tiles(const std::filesystem::path& any_tile);
// Reads and joins a tile set found from any of its files.
[[nodiscard]] Result<HeightImage> load_heightmap_tiles(const std::filesystem::path& any_tile, bool shared_edges, std::uint32_t raw_width = 0);

// Deterministic fractal (fBm value noise) hills, written over the whole field.
struct GenerateSettings {
    std::uint64_t seed{1};
    std::uint32_t octaves{5};
    float frequency{3.0f};     // features across the terrain at the first octave
    float persistence{0.5f};   // amplitude ratio between octaves
    float base{0.15f};         // normalized height added everywhere
    float amplitude{0.6f};     // normalized height range of the noise
    float ridge{0.0f};         // 0 = rolling hills .. 1 = sharp ridges
};
void generate(Heightfield& hf, const GenerateSettings& settings);

// Paints the splat map from height and slope: layer 0 on flat ground, layer 1 on steep slopes,
// layer 2 below `low` (normalized height), layer 3 above `high`.
struct AutoPaintSettings {
    float slope_start{25.0f}, slope_end{40.0f}; // degrees: layer 1 fades in between these
    float low{0.12f};
    float high{0.7f};
    float blend{0.05f};                         // normalized height band of the low/high fades
};
void auto_paint(Heightfield& hf, math::Vec3 size, const AutoPaintSettings& settings = {});

// ---- component -----------------------------------------------------------------------------

// One paint layer's material beyond the first four (ADR-1286); the same settings as the
// layerN_* fields of TerrainComponent.
struct TerrainLayer {
    Uuid texture;
    math::Color tint{1, 1, 1, 1};
    float tiling{64};
    Uuid normal;
    bool projection{false};
    bool hex{false};
};

struct TerrainComponent {
    Uuid data;                         // .vterrain asset
    bool visible{true};                // false: not drawn; collision and height queries still work (ADR-1554)
    math::Vec3 size{256, 40, 256};     // x/z extent and the height of a normalized 1.0 (m)
    // Material layers blended by the splat map. A layer without a texture uses its tint only;
    // tiling is the number of texture repeats across the whole terrain.
    Uuid layer0_texture, layer1_texture, layer2_texture, layer3_texture;
    math::Color layer0_tint{0.30f, 0.45f, 0.18f, 1}; // grass
    math::Color layer1_tint{0.42f, 0.40f, 0.38f, 1}; // rock
    math::Color layer2_tint{0.76f, 0.70f, 0.50f, 1}; // sand
    math::Color layer3_tint{0.95f, 0.95f, 0.97f, 1}; // snow
    float layer0_tiling{64}, layer1_tiling{48}, layer2_tiling{64}, layer3_tiling{48};
    // Layer materials (ADR-1276). A layer normal map (tangent space, +x along the terrain's +x,
    // +y along +z) shades the layer's surface detail; it repeats with the layer texture and needs
    // that texture (an untextured layer has no uvs to map it with). Not on OpenGL ES (one surface
    // shader texture there), where layers keep the height-map bump only.
    Uuid layer0_normal, layer1_normal, layer2_normal, layer3_normal;
    // Cliff projection: the layer is projected along the world axes (triplanar) instead of the
    // terrain's top-down uvs, so it does not stretch down steep slopes; flat ground looks the
    // same, except that the texture repeats layerN_tiling times across the terrain's x size on
    // both axes. Costs up to three fetches per texture where slopes blend.
    bool layer0_projection{false}, layer1_projection{false}, layer2_projection{false}, layer3_projection{false};
    // Hex tiling: three randomly turned and shifted copies of the texture, blended on a triangle
    // grid, so the repeat grid of a tiled texture disappears. Three fetches per texture (top
    // projection only on cliff-projected layers); suits ground without a direction (grass, dirt,
    // sand, gravel), not textures whose features must keep their orientation (ripples, planks).
    bool layer0_hex{false}, layer1_hex{false}, layer2_hex{false}, layer3_hex{false};
    // Layers 4..15 (ADR-1286), serialized as layer4_texture .. layer15_hex. They show on the
    // Vulkan, Metal and D3D12 renderers; OpenGL ES draws layers 0..3 only.
    std::array<TerrainLayer, kMaxLayers - kLayerCount> extra_layers{default_extra_layers()};
    // Side of the texture arrays the layer textures are drawn into (ADR-1286), 256..2048: larger
    // keeps more detail of large layer textures; each layer costs size^2 * 5.3 bytes (albedo
    // and normal arrays with mips).
    std::uint32_t layer_texture_size{1024};
    float projection_sharpness{4.0f}; // 1 soft .. 64 hard blend between projections
    float normal_strength{1.0f};       // scales layer normal maps and the height-map bump (0 = flat)
    float roughness{0.9f};
    bool cast_shadows{true};
    bool collision{true};
    float friction{0.8f};
    std::uint32_t collision_layer{0};
    std::uint32_t collision_mask{0xFFFFu};

    [[nodiscard]] const Uuid& layer_texture(std::uint32_t i) const noexcept;
    [[nodiscard]] const math::Color& layer_tint(std::uint32_t i) const noexcept;
    [[nodiscard]] float layer_tiling(std::uint32_t i) const noexcept;
    [[nodiscard]] const Uuid& layer_normal(std::uint32_t i) const noexcept;
    [[nodiscard]] bool layer_projection(std::uint32_t i) const noexcept;
    [[nodiscard]] bool layer_hex(std::uint32_t i) const noexcept;
    // Tints that tell the extra layers apart before they get textures.
    [[nodiscard]] static std::array<TerrainLayer, kMaxLayers - kLayerCount> default_extra_layers() noexcept;
};

// What the terrain surface shader needs from a TerrainComponent and the textures that resolved
// (ADR-1276): per-layer shader parameters and the bits packed into material.params.x.
struct TerrainShading {
    std::array<math::Vec4, kLayerCount> params{}; // tint rgb, frequency (see terrain_surface_code)
    std::uint32_t bits{0};                        // 1 << i normal map, 16 << i projection, 256 << i hex
};
// `textured[i]` / `normal_mapped[i]`: layer i's texture / normal map resolved and is bound.
[[nodiscard]] TerrainShading terrain_shading(const TerrainComponent& t, const std::array<bool, kLayerCount>& textured,
                                             const std::array<bool, kLayerCount>& normal_mapped) noexcept;

// The layer table of the texture-array terrain shader (ADR-1286), a 16 x 2 RGBA image: texel
// (i, 0) = layer i tint rgb and frequency (as in TerrainShading::params), texel (i, 1) = 1/0 flags
// for normal map, cliff projection and hex tiling. Index row * 16 + layer.
[[nodiscard]] std::array<math::Vec4, 2 * kMaxLayers> terrain_layer_table(const TerrainComponent& t,
                                                                        const std::array<bool, kMaxLayers>& textured,
                                                                        const std::array<bool, kMaxLayers>& normal_mapped) noexcept;

// Registers "Terrain" and "Foliage". Idempotent.
void register_components();

// ---- geometry ------------------------------------------------------------------------------

// Builds chunk (cx, cz) of the heightfield as a published procedural mesh with LODs and skirts
// (positions in terrain local space, uvs normalized over the whole terrain, splat weights in
// the vertex colours, see terrain_surface_code()).
[[nodiscard]] Result<std::shared_ptr<const scene::ProceduralMesh>> build_chunk(const Heightfield& hf, math::Vec3 size,
                                                                               std::uint32_t cx, std::uint32_t cz);
// Smooth normal at a sample from central differences (local space).
[[nodiscard]] math::Vec3 sample_normal(const Heightfield& hf, math::Vec3 size, std::int32_t x, std::int32_t z) noexcept;
// Local-space height at local (x, z), or nullopt outside the terrain. Holes are ignored here:
// it is the surface the samples describe (see local_hole).
[[nodiscard]] std::optional<float> local_height(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept;
// True when local (x, z) lies over a hole (ADR-0411).
[[nodiscard]] bool local_hole(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept;

// Surface shader (pbr.frag `surface()` function) of the built-in terrain. With
// `texture_arrays` (the default, ADR-1286) it blends up to 16 paint layers, four per pixel: slot
// 0 the splat weight array (RGBA8, one layer per splat group, a texel per sample), slots 1 and 2
// the layer texture and normal map arrays, slot 3 the 16 x 2 layer table (terrain_layer_table).
// Without (OpenGL ES) it blends layers 0..3 from the vertex colours, the material texture slots
// base colour, metal-rough, normal and emissive carry their textures, shader parameter i is
// TerrainShading::params[i] and material.params.x its bits (hex tiling only; no normal maps).
[[nodiscard]] std::string_view terrain_surface_code() noexcept;
[[nodiscard]] std::string_view terrain_surface_code(bool texture_arrays) noexcept;

// ---- runtime -------------------------------------------------------------------------------

using TerrainProvider = std::function<std::shared_ptr<Heightfield>(const Uuid& data)>;

// Written by TerrainSystem on every Terrain entity (not saved).
struct TerrainRuntime {
    std::shared_ptr<Heightfield> data;
    // Private copy made by the first run-time edit (scripts, ADR-0406). While set it is used
    // instead of the shared asset data, so a game digging the ground never changes the asset,
    // the edit scene or another scene showing the same terrain. reset_edits() drops it.
    std::shared_ptr<Heightfield> local;
    Uuid resolved;
    math::Vec3 built_size{0, 0, 0};
    const Heightfield* built_data{nullptr};
    std::uint64_t collision_revision{~0ull};
    std::shared_ptr<std::vector<float>> collision_heights; // shared with the collider; edited in place
    std::uint32_t chunks_per_side{0};
    std::vector<std::shared_ptr<const scene::ProceduralMesh>> chunks; // row-major (z rows)
    std::vector<std::uint64_t> chunk_built;                           // chunk revision each was built at
};

struct TerrainStats {
    std::uint32_t terrains{0}, missing_data{0}, chunk_rebuilds{0}, collision_rebuilds{0}, chunks{0};
    std::uint32_t collision_updates{0}; // edits passed to the collider as a dirty rectangle (no rebuild)
    std::uint32_t foliage{0}, foliage_instances{0}, foliage_rebuilds{0}; // foliage entities, live instances, chunk scatters
};

// Resolves terrain data, keeps chunk meshes in step with edits (only dirty chunks are rebuilt)
// and maintains the static height-field collider (physics::StaticHeightfieldComponent).
class TerrainSystem {
public:
    explicit TerrainSystem(TerrainProvider provider = {});
    void add_data(const Uuid& id, std::shared_ptr<Heightfield> data); // takes precedence
    void clear_cache();  // after .vterrain files changed on disk
    [[nodiscard]] std::shared_ptr<Heightfield> data(const Uuid& id);
    void update(scene::Scene& scene);
    [[nodiscard]] const TerrainStats& stats() const noexcept { return stats_; }

private:
    void update_foliage(scene::Scene& scene);
    TerrainProvider provider_;
    std::unordered_map<Uuid, std::shared_ptr<Heightfield>, UuidHash> added_, cache_;
    TerrainStats stats_;
};

// Runs update() in PreUpdate (before physics) and PostUpdate (after scripts and tools edited).
void add_terrain_systems(gameplay::Simulation& sim, TerrainSystem& system);

// World-space height of the terrain on `entity` below/above world (x, z), using the entity's
// world transform; nullopt when the entity has no resolved terrain, the point is outside or
// over a hole.
[[nodiscard]] std::optional<float> height_at(scene::Scene& scene, scene::Entity entity, float x, float z);
// The first terrain (in entity order) covering world (x, z): its world-space height.
[[nodiscard]] std::optional<float> height_at(scene::Scene& scene, float x, float z);

// Everything gameplay usually wants about the ground under world (x, z): the first terrain (in
// entity order) covering it, its world height, smooth world normal and blended layer weights
// (e.g. for footstep sounds or spawning rules).
struct TerrainSample {
    scene::Entity entity;
    float height{0};
    math::Vec3 normal{0, 1, 0};
    math::Vec4 weights{1, 0, 0, 0}; // layers 0..3 as fractions of all layers
    LayerWeights layer_weights{1.0f}; // all 16 layers (ADR-1286)
};
[[nodiscard]] std::optional<TerrainSample> sample_at(scene::Scene& scene, scene::Entity entity, float x, float z);
[[nodiscard]] std::optional<TerrainSample> sample_at(scene::Scene& scene, float x, float z);
// Changes whenever a sample of sample_at could: a terrain is added, removed, resized, moved,
// pointed at other data or edited (Heightfield::revision). 0 when the scene has no terrain. For
// content placed on terrains that must follow it (ADR-2504).
[[nodiscard]] std::uint64_t surface_revision(scene::Scene& scene);
// Translation and rotation of a world matrix with the scale removed (how terrains are placed).
[[nodiscard]] math::Mat4 rigid_matrix(const math::Mat4& world) noexcept;

// ---- foliage -------------------------------------------------------------------------------
// Scatters instances of the entity's MeshRenderer (mesh, material, tint, shadows) over the
// Terrain on the same entity or its parent. Placement is deterministic: a jittered grid with
// `density` points per square metre, each kept with a probability equal to the splat weight of
// `layer` (so painting a layer paints its foliage) and only where the slope and normalized
// height are in range. Instances live in terrain local space per terrain chunk and are rebuilt
// only for chunks whose terrain revision changed. The Foliage entity's own transform is ignored
// and the MeshRenderer is drawn once per instance within `draw_distance` of the camera.
inline constexpr std::uint32_t kMaxFoliageInstances = 1u << 20;
struct FoliageComponent {
    std::int32_t layer{0};          // splat layer 0..15 that drives density; -1 = everywhere
    float min_weight{0.3f};         // no instances where the layer weight is below this
    float density{0.5f};            // candidate points per square metre
    float min_scale{0.6f}, max_scale{1.0f};
    float align_to_normal{0.0f};    // 0 = upright .. 1 = follow the surface normal
    bool random_yaw{true};
    float max_slope{35.0f};         // degrees
    float min_height{0.0f}, max_height{1.0f}; // normalized terrain height range
    float offset{0.0f};             // metres along the instance's up (negative sinks it)
    float draw_distance{150.0f};    // metres from the camera
    // Metres before draw_distance over which clusters dissolve (screen-door dither, smoothed by
    // TAA) instead of popping out (ADR-0407). 0 = hard cut.
    float fade_distance{20.0f};
    // Octahedral impostors (ADR-0956): beyond this many metres each instance draws as one
    // camera-facing quad showing views of the mesh baked on first use, cross-fading with the mesh
    // over the last tenth of the distance. 0 = off (the mesh draws up to draw_distance).
    float impostor_distance{0.0f};
    // Follow the terrain's painted foliage density (Plant and Clear brushes, ADR-0409).
    bool use_density{true};
    // Which density mask to follow (ADR-0955): 0 = the shared mask all layers paint together,
    // 1..kFoliageChannels = this species' own mask, painted with a brush whose `channel` matches.
    std::uint32_t density_channel{0};
    std::uint32_t seed{1};
    std::uint32_t max_instances{100000}; // the grid is coarsened to stay below this
    // Natural placement (ADR-0967). Every default keeps the plain jittered grid, so older scenes
    // scatter exactly the same instances.
    // Minimum distance between instances as a fraction of the grid spacing, 0..1 (blue noise):
    // of two candidates closer than this the one with the lower per-cell priority is dropped.
    // Decided from the neighbouring cells' seeds alone, so chunks agree across their edges and
    // painting density back restores the same plants. Larger values thin the layer.
    float min_distance{0.0f};
    // 0..1: how strongly a low-frequency noise gathers instances into patches with gaps between.
    float clumping{0.0f};
    float clump_size{8.0f};         // metres across one patch
    // Soft edges instead of hard cuts: degrees below max_slope, and normalized height inside
    // min_height/max_height, over which density fades to zero. 0 = hard edge.
    float slope_falloff{0.0f};
    float height_falloff{0.0f};
    // Spacing between species (ADR-0968). Each instance of a layer with a footprint keeps every
    // layer of the same terrain with a lower priority out of a circle of `footprint` metres
    // (times the instance scale) around it: trees keep grass and shrubs from their trunks.
    // Layers with equal priority ignore each other. 0 = no footprint.
    std::int32_t priority{0};
    float footprint{0.0f};
};
// A circle in terrain local XZ that lower-priority foliage avoids (ADR-0968).
struct FoliageFootprint {
    float x{0}, z{0}, radius{0};
};
// Removes the instances whose origin lies inside any footprint; returns how many were removed.
// Order of the survivors is kept (exposed for tests and tools).
std::size_t exclude_footprints(std::vector<math::Mat4>& instances, const std::vector<FoliageFootprint>& footprints);
// Written by TerrainSystem on Foliage entities (not saved).
struct FoliageRuntime {
    scene::Entity terrain;
    const Heightfield* built_data{nullptr};
    math::Vec3 built_size{0, 0, 0};
    std::uint64_t settings{0};                 // hash of the component the chunks were built with
    float spacing{0};                          // grid spacing in metres
    std::vector<std::vector<math::Mat4>> chunks; // terrain local instance matrices per chunk
    std::vector<math::Aabb> chunk_bounds;      // local bounds of the instance origins
    std::vector<std::uint64_t> chunk_built;    // terrain chunk revision each was built at
    std::uint32_t instances{0};
    std::uint64_t blockers{0};                 // signature of the higher-priority footprints (ADR-0968)
    std::vector<std::uint8_t> chunk_changed;   // set the frame a chunk's instances changed
};
// The lowest species channel (1..kFoliageChannels) no Foliage layer of `terrain` uses yet, or 0
// when all are taken (ADR-0955). Layers on the terrain entity itself and its children count.
[[nodiscard]] std::uint32_t free_foliage_channel(scene::Scene& scene, scene::Entity terrain);
// Builds the instances of chunk (cx, cz) for a foliage layer (exposed for tests and tools).
[[nodiscard]] std::vector<math::Mat4> scatter_chunk(const Heightfield& hf, math::Vec3 size, const FoliageComponent& f,
                                                    float spacing, std::uint32_t cx, std::uint32_t cz);
// Grid spacing for a foliage layer on a terrain of `size` (density, capped by max_instances).
[[nodiscard]] float foliage_spacing(math::Vec3 size, const FoliageComponent& f) noexcept;
// Smooth local-space normal of the bilinear surface at local (x, z) (clamped to the terrain).
[[nodiscard]] math::Vec3 local_normal(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept;

// ---- editing -------------------------------------------------------------------------------

// Inclusive sample rectangle.
struct SampleRect {
    std::int32_t x0{0}, z0{0}, x1{-1}, z1{-1};
    [[nodiscard]] bool empty() const noexcept { return x1 < x0 || z1 < z0; }
    [[nodiscard]] std::size_t count() const noexcept {
        return empty() ? 0 : static_cast<std::size_t>(x1 - x0 + 1) * static_cast<std::size_t>(z1 - z0 + 1);
    }
    void merge(const SampleRect& o) noexcept;
    friend bool operator==(const SampleRect&, const SampleRect&) = default;
};

// Plant and Clear raise and lower the foliage density mask (ADR-0409); Hole cuts and Fill closes
// holes where the brush weight is at least one half (ADR-0411). Noise adds fractal bumps
// `scale` metres across, Erode runs water droplets and slope collapse (ridges, gullies and
// fans of sediment), Terrace pulls heights onto flat steps `step` metres apart (ADR-0599).
enum class BrushMode : std::uint8_t { Raise, Lower, Smooth, Flatten, Paint, Plant, Clear, Hole, Fill, Noise, Erode, Terrace, Stamp };
[[nodiscard]] std::string_view brush_mode_name(BrushMode mode) noexcept;

// A stamp brush's height shape (ADR-0971): a square grid of 0..1 values (1 = full stamp height)
// laid over the brush's square, centred on the dab and turned by Brush::rotation.
struct StampShape {
    std::uint32_t size{0};     // samples per side
    std::vector<float> values; // row major, size * size
    [[nodiscard]] bool empty() const noexcept { return size < 2 || values.size() != std::size_t{size} * size; }
    // Bilinear sample at u, v in 0..1 (0 outside).
    [[nodiscard]] float sample(float u, float v) const noexcept;
};
// Built-in landforms, each fading to 0 at its edge so it blends into the ground around it.
enum class StampPreset : std::uint8_t { Mountain, Hill, Crater, Mesa, Volcano, Dune };
inline constexpr std::uint32_t kStampPresetCount = 6;
[[nodiscard]] std::string_view stamp_preset_name(StampPreset preset) noexcept;
// Deterministic: the same preset and seed give the same shape. `size` is clamped to 16..1024.
[[nodiscard]] StampShape make_stamp(StampPreset preset, std::uint32_t seed = 1, std::uint32_t size = 128);
// A heightmap image (any decode_heightmap format) as a stamp, resampled to at most 512 samples per
// side; integer images map black to 0 and white to 1, float images their own finite min..max
// (non-finite samples become 0).
[[nodiscard]] Result<StampShape> stamp_from_heightmap(const HeightImage& img);

struct Brush {
    BrushMode mode{BrushMode::Raise};
    float radius{6.0f};     // metres (terrain local space)
    float strength{0.5f};   // 0..1
    float falloff{0.5f};    // fraction of the radius that fades out (0 = hard edge)
    std::uint32_t layer{0}; // Paint: 0..kMaxLayers-1 (ADR-1286)
    std::uint32_t channel{0}; // Plant and Clear: foliage density channel (0 = shared, ADR-0955)
    float target{0.5f};     // Flatten: normalized height
    float scale{8.0f};      // Noise: feature size (metres)
    float step{2.0f};       // Terrace: step height (metres)
    std::uint32_t seed{1};  // Noise pattern and Erode droplets
    // Stamp (ADR-0971): the shape over a square of side 2 * radius, adding up to stamp_height
    // metres (negative digs) times strength, faded by falloff. One dab places the whole shape.
    std::shared_ptr<const StampShape> stamp;
    float stamp_height{20.0f}; // metres
    float rotation{0.0f};      // degrees about +y
};

// Brush influence (0..1) at `distance` metres from its centre.
[[nodiscard]] float brush_weight(const Brush& brush, float distance) noexcept;

// One dab centred at terrain-local (x, z). `amount` scales the effect (seconds of brushing when
// dragging: Raise/Lower move the centre by strength * amount * radius / 2 metres). Heights stay
// in 0..1. Returns the changed samples, already touch()ed; empty when nothing changed.
SampleRect apply_brush(Heightfield& hf, math::Vec3 size, const Brush& brush, float x, float z, float amount);

// The samples of a rectangle (clamped to the field), for undo and redo.
struct HeightfieldRegion {
    SampleRect rect;
    std::vector<float> heights;
    // Splat samples of the rect: (w - 1) * splat_scale + 1 by (h - 1) * splat_scale + 1 from
    // splat sample (x0 * scale, z0 * scale) (ADR-1289); pasting needs the same scale.
    std::uint32_t splat_scale{1};
    std::vector<std::uint32_t> splat;
    std::vector<std::uint8_t> foliage; // empty when the field has no foliage mask
    std::vector<std::uint8_t> holes;   // empty when the field has no hole mask
    // Species channels (ADR-0955), each empty when the field has no mask for it.
    std::array<std::vector<std::uint8_t>, kFoliageChannels> foliage_channels;
    // Paint layers 4..15 (ADR-1286), each group empty when the field has none; pasting a
    // missing group writes zero weight.
    std::array<std::vector<std::uint32_t>, kSplatGroups - 1> splat_extra;
};
[[nodiscard]] HeightfieldRegion copy_region(const Heightfield& hf, SampleRect rect);
// Writes a region back and touch()es it. Regions that do not fit the field are ignored.
void paste_region(Heightfield& hf, const HeightfieldRegion& region);

// Ray against a heightfield in terrain local space: the first surface point within
// `max_distance` along the (normalized) direction. Rays fall through holes.
[[nodiscard]] std::optional<math::Vec3> raycast_local(const Heightfield& hf, math::Vec3 size, math::Vec3 origin,
                                                     math::Vec3 direction, float max_distance) noexcept;

struct TerrainHit {
    scene::Entity entity;
    math::Vec3 point;    // world space
    math::Vec3 local;    // terrain local space
    math::Vec3 normal;   // world space
    float distance{0};
};
// World-space ray against one resolved terrain (needs WorldTransform and TerrainRuntime), or
// against every terrain (closest hit).
[[nodiscard]] std::optional<TerrainHit> raycast(scene::Scene& scene, scene::Entity entity, math::Vec3 origin,
                                                math::Vec3 direction, float max_distance);
[[nodiscard]] std::optional<TerrainHit> raycast(scene::Scene& scene, math::Vec3 origin, math::Vec3 direction,
                                                float max_distance);

// ---- run-time edits (ADR-0406) -------------------------------------------------------------
// Gameplay deformation: craters, digging, paths painted while playing. Edits go to the entity's
// private copy (TerrainRuntime::local, made on the first edit) and the next TerrainSystem update
// rebuilds only the touched chunks, their foliage and the collider rectangle.

// The heightfield run-time edits of `entity` write to, copying the shared data on first use.
// nullptr when the entity has no resolved terrain (no TerrainSystem update ran yet, or no data).
[[nodiscard]] Heightfield* editable_data(scene::Scene& scene, scene::Entity entity);
// One brush dab centred at world (x, z) on `entity`'s terrain (world -> terrain local through the
// entity's rigid transform). Same brush maths as the Studio's terrain tools (apply_brush), except
// that a Flatten target is a world height in metres here (`world_target`), converted to the
// normalized target. Returns the changed sample rectangle (empty if nothing changed).
SampleRect deform(scene::Scene& scene, scene::Entity entity, const Brush& brush, float x, float z, float amount,
                  std::optional<float> world_target = std::nullopt);
// Drops the run-time edits of `entity` and goes back to the shared data. True if there were any.
bool reset_edits(scene::Scene& scene, scene::Entity entity);
// True while `entity` draws from a private, run-time edited copy.
[[nodiscard]] bool has_edits(scene::Scene& scene, scene::Entity entity);

} // namespace gamut::terrain
