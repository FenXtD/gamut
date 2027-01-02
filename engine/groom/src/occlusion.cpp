// SPDX-License-Identifier: Apache-2.0
// Baked strand ambient occlusion (ADR-2624). See bake_strand_occlusion in groom.hpp.
#include "gamut/groom/groom.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <thread>

namespace gamut::groom {
namespace {

using math::Vec3;
using math::Vec4;

// Cosine-weighted directions over the +Z hemisphere (a Fibonacci spiral, so the set is even and
// deterministic), rotated onto each sample's outward direction.
constexpr int kDirections = 10;
std::array<Vec3, kDirections> hemisphere() {
    std::array<Vec3, kDirections> out{};
    const float golden = 2.39996323f;
    for (int i = 0; i < kDirections; ++i) {
        const float u = (static_cast<float>(i) + 0.5f) / kDirections;
        const float r = std::sqrt(u), phi = golden * static_cast<float>(i);
        out[static_cast<std::size_t>(i)] = {r * std::cos(phi), r * std::sin(phi), std::sqrt(std::max(0.0f, 1.0f - u))};
    }
    return out;
}

struct DensityGrid {
    Vec3 origin;
    float cell{0.005f}, inv_cell{200.0f};
    int nx{0}, ny{0}, nz{0};
    std::vector<float> sigma; // fibre extinction per metre: 0.7 x projected fibre area per volume

    [[nodiscard]] float at(int x, int y, int z) const noexcept {
        if (x < 0 || y < 0 || z < 0 || x >= nx || y >= ny || z >= nz) return 0.0f;
        return sigma[(static_cast<std::size_t>(z) * ny + y) * nx + x];
    }
    // Nearest cell of the (pre-blurred) grid.
    [[nodiscard]] float nearest(Vec3 p) const noexcept {
        const Vec3 g = (p - origin) * inv_cell;
        return at(static_cast<int>(std::floor(g.x)), static_cast<int>(std::floor(g.y)), static_cast<int>(std::floor(g.z)));
    }
    // Separable [1 2 1]/4 blur on every axis: the trilinear footprint, once, so marches read one cell.
    void blur() {
        std::vector<float> tmp(sigma.size());
        const auto pass = [&](int dx, int dy, int dz) {
            for (int z = 0; z < nz; ++z)
                for (int y = 0; y < ny; ++y)
                    for (int x = 0; x < nx; ++x)
                        tmp[(static_cast<std::size_t>(z) * ny + y) * nx + x] =
                            0.25f * at(x - dx, y - dy, z - dz) + 0.5f * at(x, y, z) + 0.25f * at(x + dx, y + dy, z + dz);
            sigma.swap(tmp);
        };
        pass(1, 0, 0), pass(0, 1, 0), pass(0, 0, 1);
    }
};

} // namespace

bool bakes_occlusion(Region region) noexcept {
    return region == Region::Scalp || region == Region::Beard || region == Region::Custom;
}

void bake_strand_occlusion(Layer& layer, const OcclusionBake& bake) {
    for (Strand& s : layer.strands) s.occlusion = {1.0f, 1.0f, 1.0f};
    if (layer.strands.size() < 32 || layer.guides.empty() || bake.reach <= 0.0f) return;
    StrandBuffer rest;
    deform_strands(layer, guide_points(layer), Lod{}, rest);
    const std::uint32_t pts = rest.points_per_strand;
    if (pts < 2 || rest.strands == 0) return;
    // Bounds and the occluding head: a sphere through the roots, slightly inside the scalp.
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    std::vector<Vec3> roots;
    roots.reserve(rest.strands);
    for (std::uint32_t s = 0; s < rest.strands; ++s) {
        roots.push_back(rest.points[std::size_t{s} * pts].xyz());
        for (std::uint32_t j = 0; j < pts; ++j) {
            const Vec3 p = rest.points[std::size_t{s} * pts + j].xyz();
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    }
    Sphere head = fit_sphere(roots);
    const bool has_head = bake.head && head.radius > 0.03f && head.radius < 0.35f;
    if (!has_head) head = {(lo + hi) * 0.5f, 0.0f};
    const float occluder = head.radius * 0.97f;
    // Density grid: cells of about a fibre clump, at most 112 a side.
    const float pad = bake.reach * 0.5f;
    lo = lo - Vec3{pad, pad, pad}, hi = hi + Vec3{pad, pad, pad};
    const Vec3 ext = hi - lo;
    DensityGrid grid;
    grid.cell = std::max(bake.cell, std::max({ext.x, ext.y, ext.z}) / 112.0f);
    grid.inv_cell = 1.0f / grid.cell;
    grid.origin = lo;
    grid.nx = std::max(1, static_cast<int>(std::ceil(ext.x * grid.inv_cell)));
    grid.ny = std::max(1, static_cast<int>(std::ceil(ext.y * grid.inv_cell)));
    grid.nz = std::max(1, static_cast<int>(std::ceil(ext.z * grid.inv_cell)));
    grid.sigma.assign(static_cast<std::size_t>(grid.nx) * grid.ny * grid.nz, 0.0f);
    const float inv_volume = bake.fibre_opacity / (grid.cell * grid.cell * grid.cell);
    for (std::uint32_t s = 0; s < rest.strands; ++s)
        for (std::uint32_t j = 0; j + 1 < pts; ++j) {
            const Vec4 a = rest.points[std::size_t{s} * pts + j], b = rest.points[std::size_t{s} * pts + j + 1];
            const Vec3 m = (a.xyz() + b.xyz()) * 0.5f;
            const float area = length(b.xyz() - a.xyz()) * 0.5f * (a.w + b.w);
            const int x = static_cast<int>((m.x - lo.x) * grid.inv_cell), y = static_cast<int>((m.y - lo.y) * grid.inv_cell),
                      z = static_cast<int>((m.z - lo.z) * grid.inv_cell);
            if (x < 0 || y < 0 || z < 0 || x >= grid.nx || y >= grid.ny || z >= grid.nz) continue;
            grid.sigma[(static_cast<std::size_t>(z) * grid.ny + y) * grid.nx + x] += area * inv_volume;
        }
    // March each sample's hemisphere: transmittance through the hair, zero where the ray meets the head.
    static const std::array<Vec3, kDirections> dirs = hemisphere();
    grid.blur();
    const float step = grid.cell * 1.5f;
    const int steps = std::max(2, static_cast<int>(std::ceil(bake.reach / step)));
    const auto occlusion_at = [&](Vec3 p) {
        Vec3 n = p - head.centre;
        const float nl = length(n);
        n = nl > 1e-6f ? n * (1.0f / nl) : Vec3{0, 1, 0};
        const Vec3 t = normalize(std::abs(n.y) < 0.9f ? cross(n, Vec3{0, 1, 0}) : cross(n, Vec3{1, 0, 0}));
        const Vec3 bt = cross(n, t);
        float sum = 0.0f;
        for (const Vec3& d0 : dirs) {
            const Vec3 d = t * d0.x + bt * d0.y + n * d0.z;
            if (has_head) { // ray against the head sphere
                const Vec3 oc = p - head.centre;
                const float b = dot(oc, d), c = dot(oc, oc) - occluder * occluder;
                if (c > 0.0f && b < 0.0f && b * b - c > 0.0f) continue; // blocked
                if (c <= 0.0f) continue;                                  // inside the head
            }
            float tau = 0.0f;
            const float cutoff = 4.6f / step; // exp(-4.6) = 1 %: the rest of the ray cannot matter
            for (int k = 1; k <= steps && tau < cutoff; ++k) tau += grid.nearest(p + d * (step * static_cast<float>(k)));
            sum += std::exp(-tau * step);
        }
        return sum / kDirections;
    };
    const std::uint32_t mid = (pts - 1) / 2;
    const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(rest.strands, layer.strands.size()));
    // Strands are independent: split them over the cores (bit-identical to a serial bake).
    const auto run = [&](std::uint32_t first, std::uint32_t last) {
    for (std::uint32_t s = first; s < last; ++s) {
        const std::size_t b = std::size_t{s} * pts;
        // The root sample sits a little up the strand: at the skin half of every hemisphere is the head.
        const Vec3 root = rest.points[b + std::min<std::uint32_t>(1, pts - 1)].xyz() * 0.5f + rest.points[b].xyz() * 0.5f;
        layer.strands[s].occlusion = {std::clamp(occlusion_at(root), 0.0f, 1.0f),
                                      std::clamp(occlusion_at(rest.points[b + mid].xyz()), 0.0f, 1.0f),
                                      std::clamp(occlusion_at(rest.points[b + pts - 1].xyz()), 0.0f, 1.0f)};
    }
    };
    const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
    if (threads < 2 || count < 4096) return run(0, count);
    std::vector<std::thread> pool;
    const std::uint32_t per = (count + threads - 1) / threads;
    for (unsigned t = 1; t < threads; ++t) {
        const std::uint32_t a = std::min(count, t * per), e = std::min(count, a + per);
        if (a < e) pool.emplace_back(run, a, e);
    }
    run(0, std::min(count, per));
    for (std::thread& t : pool) t.join();
}

std::uint32_t pack_strand_occlusion(const Strand& s) noexcept {
    const auto q = [](float v) { return static_cast<std::uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 63.0f)); };
    return q(s.occlusion[0]) << 12 | q(s.occlusion[1]) << 6 | q(s.occlusion[2]);
}

Vec4 strand_appearance(const Layer& layer, const Strand& s) noexcept {
    const Style& st = layer.style;
    // ADR-2624: 24 exact bits in a float: occlusion at root, middle and tip (6 bits each) and a
    // per-strand random (6 bits) that varies the highlight's roughness and shift.
    const std::uint32_t random = (s.seed >> 7) & 63u;
    const auto bits = static_cast<float>(pack_strand_occlusion(s) << 6 | random);
    return {st.tip_color.x * s.color.x, st.tip_color.y * s.color.y, st.tip_color.z * s.color.z, bits};
}

} // namespace gamut::groom
