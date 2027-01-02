// SPDX-License-Identifier: Apache-2.0
// GPU layout of groom strands (ADR-0369, Gamut MIMIC Groom). Strands are drawn as skinned
// instances of a shared "strand chunk" mesh with SceneRenderer::strand_vertex_stage(): each
// vertex of the chunk names a strand, a point along it and a ribbon side, and the draw's joint
// palette holds the strand points instead of matrices (see engine/render/shaders/strand.vert).
//
// Palette layout of one chunk, in vec4s (four per palette matrix): for each of its `strands`
// strands, `points` points (xyz position, w full width in metres) followed by its root colour
// (linear rgb, w unused) and its appearance (ADR-2624: tip colour, linear rgb; w the exact
// integer groom::strand_appearance packs: root, middle and tip occlusion at 6 bits each, then a
// 6-bit random). Chunks are consecutive, so a groom of N chunks occupies
// N * strand_chunk_matrices(points) matrices and chunk i starts at i * strand_chunk_matrices().
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/render/mesh.hpp"
#include "gamut/rhi/rhi.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace gamut::render {

// Strands per chunk. A multiple of four, so every chunk starts on a palette matrix.
inline constexpr std::uint32_t kStrandChunkStrands = 64;
// Points per strand the chunk mesh supports (render segments + 1; ADR-1120 raised 64 to 256 for
// tight curls: a chunk of 256-point strands is 64 x 257 vec4s, 263 KB of palette).
inline constexpr std::uint32_t kMinStrandPoints = 2, kMaxStrandPoints = 256;

[[nodiscard]] constexpr std::uint32_t strand_stride(std::uint32_t points) noexcept { return points + 2; }
// Palette matrices one chunk of kStrandChunkStrands strands occupies.
[[nodiscard]] constexpr std::uint32_t strand_chunk_matrices(std::uint32_t points) noexcept {
    return kStrandChunkStrands * strand_stride(points) / 4;
}

// The chunk mesh for strands of `points` points (clamped to [kMinStrandPoints, kMaxStrandPoints]):
// two vertices per point and two triangles per segment, with a skin stream (all joint 0) so it
// draws through the skinned path. Positions encode (strand, point, side); uv x the point count,
// uv y 0 at the root .. 1 at the tip. Double-sided materials are not needed: ribbons face the viewer.
//
// ADR-2625: with `subdivisions` > 1 (at most kMaxStrandSubdivisions) every segment is drawn as that
// many pieces: position y is then the fractional point (segment + k / subdivisions), and
// strand.vert places those vertices on the Catmull-Rom curve through the points, so close-ups show
// round curls instead of polylines without cooking or simulating more points.
inline constexpr std::uint32_t kMaxStrandSubdivisions = 4;
[[nodiscard]] MeshData make_strand_chunk_mesh(std::uint32_t points, std::uint32_t subdivisions = 1);
// Subdivisions that keep drawn pieces of a strand near `target_pixels` long, for segments
// `segment_pixels` long on screen (1 when they are already short; at most kMaxStrandSubdivisions).
[[nodiscard]] std::uint32_t strand_subdivisions(float segment_pixels, float target_pixels = 6.0f) noexcept;

// Writes strands into the palette layout. `positions` holds `points` xyz + width entries per
// strand, `colors` one linear root colour per strand and `appearance` (optional, ADR-2624) the
// per-strand tip colour and packed occlusion; without it strands are one colour and unoccluded.
// The last chunk is padded with zero-width strands. Returns the number of chunks written into
// `out` (resized to chunks * matrices).
std::uint32_t pack_strand_chunks(std::span<const math::Vec4> positions, std::span<const math::Vec3> colors,
                                 std::uint32_t points, std::vector<math::Mat4>& out,
                                 std::span<const math::Vec4> appearance = {});
// The appearance record of a strand with no tip colour or occlusion data: tip = root, fully open,
// random 0 (w = 0x3FFFF << 6).
[[nodiscard]] math::Vec4 default_strand_appearance(math::Vec3 root) noexcept;

// Strands interpolated from guides on the GPU (ADR-0982, shaders/strand_deform.comp), written
// into the palette layout above so strand.vert draws them unchanged. `records` (ComputeRead) holds
// groom::pack_gpu_strands() output, `output` (StorageWrite | StorageRead) receives
// strand_chunks(strands) chunks starting at vec4 `output_offset` (a multiple of four, so chunks
// start on palette matrices). `guides` is copied when submitted. Counts and style constants are
// groom::gpu_deform_params().
struct StrandDeform {
    rhi::BufferHandle records;
    rhi::BufferHandle output;
    std::uint32_t output_offset{0};
    std::span<const math::Vec3> guides;
    std::uint32_t strands{0}, points{0}, per_guide{0}, segments{0};
    math::Vec4 style0, style1;
    math::Vec4 style2; // LOD fade end and band in strands (groom::GpuDeformParams, ADR-0998), curl flatness (ADR-1124)
    math::Vec4 style3; // sub-clump amount and shape (ADR-1125)
    // ADR-2307: authored strands (strand_authored.comp). With authored_points > 0 the job reads
    // `knots` (groom::authored_gpu_knots, three vec4s per guide knot) instead of `guides`, and
    // `records` holds groom::pack_gpu_authored; authored_points is the stored points per strand.
    std::span<const math::Vec4> knots;
    std::uint32_t authored_points{0};
};
// Chunks of kStrandChunkStrands that hold `strands` strands.
[[nodiscard]] constexpr std::uint32_t strand_chunks(std::uint32_t strands) noexcept {
    return (strands + kStrandChunkStrands - 1) / kStrandChunkStrands;
}

} // namespace gamut::render
