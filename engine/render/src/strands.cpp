// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/strands.hpp"

#include <algorithm>
#include <cmath>

namespace gamut::render {

MeshData make_strand_chunk_mesh(std::uint32_t points, std::uint32_t subdivisions) {
    points = std::clamp(points, kMinStrandPoints, kMaxStrandPoints);
    const std::uint32_t sub = std::clamp(subdivisions, 1u, kMaxStrandSubdivisions);
    const std::uint32_t rows = (points - 1) * sub + 1; // vertex pairs along one strand
    MeshData mesh;
    mesh.vertices.reserve(std::size_t{kStrandChunkStrands} * rows * 2);
    mesh.indices.reserve(std::size_t{kStrandChunkStrands} * (rows - 1) * 6);
    const float inv = 1.0f / static_cast<float>(points - 1), inv_sub = 1.0f / static_cast<float>(sub);
    for (std::uint32_t s = 0; s < kStrandChunkStrands; ++s) {
        const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
        for (std::uint32_t r = 0; r < rows; ++r) {
            // Whole points stay exact integers, so sub 1 is the original mesh bit for bit.
            const float p = static_cast<float>(r / sub) + static_cast<float>(r % sub) * inv_sub;
            for (const float side : {-1.0f, 1.0f}) {
                Vertex3D v;
                v.position = {static_cast<float>(s), p, side};
                v.normal = {0, 0, 1};
                v.uv = {static_cast<float>(points), p * inv};
                mesh.vertices.push_back(v);
            }
        }
        for (std::uint32_t r = 0; r + 1 < rows; ++r) {
            const std::uint32_t a = first + r * 2, b = a + 1, c = a + 2, d = a + 3;
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    }
    mesh.skin.resize(mesh.vertices.size());
    return mesh;
}

std::uint32_t strand_subdivisions(float segment_pixels, float target_pixels) noexcept {
    if (!(segment_pixels > target_pixels) || !(target_pixels > 0.0f)) return 1;
    const float n = std::ceil(segment_pixels / target_pixels);
    return n >= static_cast<float>(kMaxStrandSubdivisions) ? kMaxStrandSubdivisions : static_cast<std::uint32_t>(n);
}

std::uint32_t pack_strand_chunks(std::span<const math::Vec4> positions, std::span<const math::Vec3> colors,
                                 std::uint32_t points, std::vector<math::Mat4>& out,
                                 std::span<const math::Vec4> appearance) {
    out.clear();
    if (points < kMinStrandPoints || points > kMaxStrandPoints) return 0;
    const std::size_t strands = std::min(positions.size() / points, colors.size());
    if (strands == 0) return 0;
    const auto chunks = static_cast<std::uint32_t>((strands + kStrandChunkStrands - 1) / kStrandChunkStrands);
    const std::uint32_t stride = strand_stride(points);
    out.assign(std::size_t{chunks} * strand_chunk_matrices(points), math::Mat4{});
    for (math::Mat4& m : out)
        for (math::Vec4& c : m.c) c = {0, 0, 0, 0};
    const auto at = [&](std::size_t i) -> math::Vec4& { return out[i / 4].c[i % 4]; };
    for (std::size_t s = 0; s < strands; ++s) {
        const std::size_t d = s * stride;
        for (std::uint32_t p = 0; p < points; ++p) at(d + p) = positions[s * points + p];
        at(d + points) = math::Vec4{colors[s].x, colors[s].y, colors[s].z, 1.0f};
        at(d + points + 1) = s < appearance.size() ? appearance[s] : default_strand_appearance(colors[s]);
    }
    return chunks;
}

math::Vec4 default_strand_appearance(math::Vec3 root) noexcept {
    return {root.x, root.y, root.z, static_cast<float>(0x3FFFFu << 6)};
}

} // namespace gamut::render
