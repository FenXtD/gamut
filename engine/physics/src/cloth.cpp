// SPDX-License-Identifier: Apache-2.0
// Backend-independent cloth geometry (ADR-0205): the particle grid and the render mesh written
// from simulated particles. The Jolt soft body lives in jolt_world.cpp.
#include "internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace gamut::physics {

namespace detail {

bool cloth_grid(const ClothComponent& c, ClothGrid& out) {
    out = {};
    if (!(c.size.x > 1e-4f) || !(c.size.y > 1e-4f) || !std::isfinite(c.size.x) || !std::isfinite(c.size.y)) return false;
    const std::uint32_t sx = std::clamp<std::uint32_t>(c.segments_x, 1u, 128u);
    const std::uint32_t sy = std::clamp<std::uint32_t>(c.segments_y, 1u, 128u);
    out.columns = sx + 1;
    out.rows = sy + 1;
    const std::size_t n = static_cast<std::size_t>(out.columns) * out.rows;
    out.rest.resize(n);
    out.uvs.resize(n);
    out.pinned.assign(n, 0);
    const float hw = c.size.x * 0.5f, hh = c.size.y * 0.5f;
    for (std::uint32_t j = 0; j < out.rows; ++j) {
        const float v = static_cast<float>(j) / static_cast<float>(sy);
        for (std::uint32_t i = 0; i < out.columns; ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(sx);
            const std::size_t k = static_cast<std::size_t>(j) * out.columns + i;
            out.rest[k] = {-hw + u * c.size.x, hh - v * c.size.y, 0.0f};
            out.uvs[k] = {u, v};
            bool pin = false;
            const bool top = j == 0, bottom = j == sy, left = i == 0, right = i == sx;
            switch (c.pin) {
            case ClothComponent::Pin::None: break;
            case ClothComponent::Pin::TopEdge: pin = top; break;
            case ClothComponent::Pin::TopCorners: pin = top && (left || right); break;
            case ClothComponent::Pin::LeftEdge: pin = left; break;
            case ClothComponent::Pin::Corners: pin = (top || bottom) && (left || right); break;
            }
            out.pinned[k] = pin ? 1 : 0;
            out.pinned_count += pin ? 1u : 0u;
        }
    }
    out.indices.reserve(static_cast<std::size_t>(sx) * sy * 6);
    for (std::uint32_t j = 0; j < sy; ++j)
        for (std::uint32_t i = 0; i < sx; ++i) {
            const std::uint32_t a = j * out.columns + i, b = a + 1, d = a + out.columns, e = d + 1;
            if (((i + j) & 1u) == 0) {
                out.indices.insert(out.indices.end(), {a, d, e, a, e, b});
            } else {
                out.indices.insert(out.indices.end(), {a, d, b, b, d, e});
            }
        }
    return true;
}

std::shared_ptr<const scene::ProceduralMesh> cloth_mesh(const ClothGrid& grid, const std::vector<math::Vec3>& positions,
                                                        bool double_sided, std::vector<math::Vec3>& normals) {
    const std::size_t n = grid.rest.size();
    if (n == 0 || positions.size() != n) return nullptr;
    normals.assign(n, math::Vec3{});
    for (std::size_t t = 0; t + 2 < grid.indices.size(); t += 3) {
        const std::uint32_t a = grid.indices[t], b = grid.indices[t + 1], c = grid.indices[t + 2];
        const math::Vec3 fn = math::cross(positions[b] - positions[a], positions[c] - positions[a]); // area weighted
        normals[a] += fn;
        normals[b] += fn;
        normals[c] += fn;
    }
    for (math::Vec3& v : normals) {
        const float l = math::length(v);
        v = l > 1e-12f ? v / l : math::Vec3{0, 0, 1};
    }
    scene::ProceduralMesh m;
    const std::size_t total = double_sided ? n * 2 : n;
    m.positions.reserve(total);
    m.normals.reserve(total);
    m.uvs.reserve(total);
    m.positions.insert(m.positions.end(), positions.begin(), positions.end());
    m.normals.insert(m.normals.end(), normals.begin(), normals.end());
    m.uvs.insert(m.uvs.end(), grid.uvs.begin(), grid.uvs.end());
    m.indices.reserve(double_sided ? grid.indices.size() * 2 : grid.indices.size());
    m.indices.insert(m.indices.end(), grid.indices.begin(), grid.indices.end());
    if (double_sided) {
        m.positions.insert(m.positions.end(), positions.begin(), positions.end());
        for (const math::Vec3& v : normals) m.normals.push_back(-v);
        m.uvs.insert(m.uvs.end(), grid.uvs.begin(), grid.uvs.end());
        const auto off = static_cast<std::uint32_t>(n);
        for (std::size_t t = 0; t + 2 < grid.indices.size(); t += 3) {
            m.indices.push_back(grid.indices[t] + off);
            m.indices.push_back(grid.indices[t + 2] + off);
            m.indices.push_back(grid.indices[t + 1] + off);
        }
    }
    auto published = scene::publish_mesh(std::move(m));
    return published ? *published : nullptr;
}

float cloth_spacing(const ClothComponent& c, math::Vec3 scale) {
    const float sx = std::abs(c.size.x * scale.x) / static_cast<float>(std::clamp(c.segments_x, 1u, 128u));
    const float sy = std::abs(c.size.y * scale.y) / static_cast<float>(std::clamp(c.segments_y, 1u, 128u));
    return std::min(sx, sy);
}

namespace {
std::uint32_t cell_hash(std::int64_t x, std::int64_t y, std::int64_t z, std::uint32_t buckets) {
    // Unsigned: wrapping is defined, and the bucket for in-range cells is unchanged (ADR-1407).
    const auto u = [](std::int64_t v) { return static_cast<std::uint64_t>(v); };
    const std::uint64_t h = (u(x) * 92837111u) ^ (u(y) * 689287499u) ^ (u(z) * 283923481u);
    return static_cast<std::uint32_t>(h % buckets);
}
} // namespace

std::uint32_t cloth_self_collide(ClothParticles& p, ClothSelfScratch& s) {
    const std::size_t n = std::min({p.rest.size(), p.pos.size(), p.vel.size(), p.pinned.size(), p.owner.size(),
                                    p.radius.size()});
    float cell_size = 0;
    for (std::size_t i = 0; i < n; ++i)
        if (std::isfinite(p.radius[i])) cell_size = std::max(cell_size, 2.0f * p.radius[i]);
    if (n < 2 || !(cell_size > 0)) return 0;
    // Dense spatial hash (Teschner et al. 2003): cells as wide as the largest contact distance,
    // twice as many buckets as particles, counting sort into one array.
    const auto buckets = static_cast<std::uint32_t>(2 * n);
    const float inv = 1.0f / cell_size;
    s.cells.resize(n);
    s.cell_start.assign(buckets + 1, 0);
    s.entries.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        auto& c = s.cells[i];
        // NaN or huge positions saturate instead of an undefined cast; the distance test rejects them (ADR-1407).
        for (int a = 0; a < 3; ++a) {
            const double v = std::floor(static_cast<double>(p.pos[i][a]) * inv);
            c[a] = std::isfinite(v) ? static_cast<std::int64_t>(std::clamp(v, -4.0e18, 4.0e18)) : 0;
        }
        ++s.cell_start[cell_hash(c[0], c[1], c[2], buckets)];
    }
    for (std::uint32_t b = 1; b <= buckets; ++b) s.cell_start[b] += s.cell_start[b - 1];
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = s.cells[i];
        s.entries[--s.cell_start[cell_hash(c[0], c[1], c[2], buckets)]] = static_cast<std::uint32_t>(i);
    }
    std::uint32_t resolved = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float ri = std::isfinite(p.radius[i]) ? std::max(p.radius[i], 0.0f) : 0.0f;
        if (ri <= 0) continue;
        // Every particle within reach lies in this cell or the one on the near side along each
        // axis: 8 cells, each hashed bucket visited once.
        const auto& c = s.cells[i];
        std::array<std::int64_t, 3> side{};
        for (int a = 0; a < 3; ++a)
            side[a] = p.pos[i][a] * inv - static_cast<float>(c[a]) < 0.5f ? c[a] - 1 : c[a] + 1;
        std::array<std::uint32_t, 8> nb{};
        std::size_t nbn = 0;
        for (int corner = 0; corner < 8; ++corner) {
            const std::uint32_t b = cell_hash(corner & 1 ? side[0] : c[0], corner & 2 ? side[1] : c[1],
                                              corner & 4 ? side[2] : c[2], buckets);
            const auto end = nb.begin() + static_cast<std::ptrdiff_t>(nbn);
            if (std::find(nb.begin(), end, b) == end) nb[nbn++] = b;
        }
        const float wi = p.pinned[i] ? 0.0f : 1.0f;
        for (std::size_t q = 0; q < nbn; ++q) {
            for (std::uint32_t k = s.cell_start[nb[q]]; k < s.cell_start[nb[q] + 1]; ++k) {
                const std::uint32_t j = s.entries[k];
                if (j <= i) continue;
                const float rj = std::isfinite(p.radius[j]) ? std::max(p.radius[j], 0.0f) : 0.0f;
                const float distance = ri + rj;
                const math::Vec3 d = p.pos[j] - p.pos[i];
                const float len2 = math::dot(d, d);
                if (!(len2 < distance * distance) || len2 < 1e-14f) continue; // NaN-safe: a NaN particle must not spread (ADR-1407)
                if (p.owner[i] == p.owner[j]) {
                    // Rest neighbours closer than 1.5 contact distances (edge and diagonal
                    // neighbours at the default distance, 1 and 1.41 spacings) are the
                    // constraints' business. The cut-off is off the grid on purpose: at 2.0 the
                    // pairs two spacings apart sat exactly on it, and rounding (FMA contraction
                    // on arm64, ADR-1313) decided pair by pair whether they collided.
                    const math::Vec3 r = p.rest[j] - p.rest[i];
                    if (math::dot(r, r) < 2.25f * distance * distance) continue;
                }
                const float wj = p.pinned[j] ? 0.0f : 1.0f;
                const float w = wi + wj;
                if (w <= 0) continue;
                const float len = std::sqrt(len2);
                const math::Vec3 nrm = d * (1.0f / len);
                const math::Vec3 push = nrm * ((distance - len) / w);
                p.pos[i] -= push * wi;
                p.pos[j] += push * wj;
                // Inelastic: the pair stops approaching (no bounce, tangential speed kept).
                const float vn = math::dot(p.vel[j] - p.vel[i], nrm);
                if (vn < 0) {
                    const math::Vec3 dv = nrm * (vn / w);
                    p.vel[i] += dv * wi;
                    p.vel[j] -= dv * wj;
                }
                ++resolved;
            }
        }
    }
    return resolved;
}

bool cloth_same_shape(const ClothComponent& a, const ClothComponent& b) {
    return a.size == b.size && a.segments_x == b.segments_x && a.segments_y == b.segments_y && a.pin == b.pin &&
           a.mass == b.mass && a.stretch_compliance == b.stretch_compliance && a.shear_compliance == b.shear_compliance &&
           a.bend_compliance == b.bend_compliance && a.thickness == b.thickness && a.layer == b.layer && a.mask == b.mask;
}

} // namespace detail

std::shared_ptr<const scene::ProceduralMesh> cloth_rest_mesh(const ClothComponent& cloth) {
    detail::ClothGrid grid;
    if (!detail::cloth_grid(cloth, grid)) return nullptr;
    std::vector<math::Vec3> normals;
    return detail::cloth_mesh(grid, grid.rest, cloth.double_sided, normals);
}

} // namespace gamut::physics
