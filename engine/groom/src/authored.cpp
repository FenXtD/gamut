// SPDX-License-Identifier: Apache-2.0
// Authored render strands (ADR-2304): binding the groomer's own curves to the guides.
#include "gamut/groom/curves.hpp"
#include "gamut/groom/groom.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>

namespace gamut::groom {

using namespace math;

namespace {

Error fail(std::string_view layer, std::string_view what) {
    return make_error(ErrorCode::InvalidArgument, std::format("groom layer '{}': {}", layer, what));
}

std::uint64_t mix(std::uint64_t z) noexcept {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
float unit(std::uint64_t h) noexcept { return static_cast<float>(h >> 40) * (1.0f / 16777216.0f); }

// Uniform grid over guide roots: the three nearest to a point, exact (a ring past the first one
// that holds three is searched, then a brute-force pass if the grid holds fewer than three).
struct RootGrid {
    float cell{1.0f};
    std::span<const Guide> guides;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
    static std::int32_t c(float v, float cell) {
        const double q = std::floor(static_cast<double>(v) / static_cast<double>(cell));
        return std::isfinite(q) ? static_cast<std::int32_t>(std::clamp(q, -1048576.0, 1048575.0)) : 0;
    }
    static std::uint64_t key(std::int32_t x, std::int32_t y, std::int32_t z) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x) & 0x1FFFFF) << 42) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(y) & 0x1FFFFF) << 21) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z) & 0x1FFFFF));
    }
    RootGrid(std::span<const Guide> g, float spacing) : cell(std::max(spacing, 1e-4f)), guides(g) {
        for (std::size_t i = 0; i < g.size(); ++i)
            cells[key(c(g[i].root.x, cell), c(g[i].root.y, cell), c(g[i].root.z, cell))].push_back(static_cast<std::uint32_t>(i));
    }
    // Up to `want` nearest (squared distance, index), nearest first; `skip` is excluded.
    std::array<std::pair<float, std::uint32_t>, 3> nearest(Vec3 p, std::size_t want, std::uint32_t skip) const {
        std::array<std::pair<float, std::uint32_t>, 3> best{};
        best.fill({std::numeric_limits<float>::max(), 0});
        const auto consider = [&](std::uint32_t i) {
            if (i == skip) return;
            const Vec3 d = guides[i].root - p;
            const float d2 = dot(d, d);
            if (!(d2 < best[want - 1].first)) return;
            std::size_t k = want - 1; // insertion into the sorted head of `best`
            while (k > 0 && d2 < best[k - 1].first) {
                best[k] = best[k - 1];
                --k;
            }
            best[k] = {d2, i};
        };
        const std::int32_t x = c(p.x, cell), y = c(p.y, cell), z = c(p.z, cell);
        int found_at = -1;
        // A ring visits (2 ring + 1)^3 cells. Once that costs more than testing every guide, the
        // brute-force pass below is cheaper and still exact. Without this bound a point far from
        // every root (a damaged or hostile file) cost about 4.6 million cell lookups, per strand.
        const std::size_t brute_cost = guides.size() * 4 + 64;
        for (int ring = 0; ring <= 32; ++ring) {
            const std::size_t side = static_cast<std::size_t>(2 * ring + 1);
            if (side * side * side > brute_cost) break;
            for (std::int32_t dx = -ring; dx <= ring; ++dx)
                for (std::int32_t dy = -ring; dy <= ring; ++dy)
                    for (std::int32_t dz = -ring; dz <= ring; ++dz) {
                        if (std::max({std::abs(dx), std::abs(dy), std::abs(dz)}) != ring) continue; // shell only
                        const auto it = cells.find(key(x + dx, y + dy, z + dz));
                        if (it != cells.end())
                            for (const std::uint32_t i : it->second) consider(i);
                    }
            if (found_at < 0 && best[want - 1].first < std::numeric_limits<float>::max()) found_at = ring;
            // Every point within ring * cell of p lies in the searched cells.
            const float reach = static_cast<float>(ring) * cell;
            if (found_at >= 0 && best[want - 1].first <= reach * reach) return best;
        }
        // Sparse or far: exact. Start again, or a guide the rings already kept would be kept twice.
        best.fill({std::numeric_limits<float>::max(), 0});
        for (std::size_t i = 0; i < guides.size(); ++i) consider(static_cast<std::uint32_t>(i));
        return best;
    }
};

float mean_spacing(std::span<const Guide> guides) {
    if (guides.size() < 2) return 0.01f;
    Vec3 lo = guides[0].root, hi = lo;
    for (const Guide& g : guides) lo = min(lo, g.root), hi = max(hi, g.root);
    const Vec3 e = hi - lo;
    // Roots lie on a surface: spacing ~ sqrt(area / count), area ~ the two largest extents.
    const float a = std::max({e.x * e.y, e.y * e.z, e.x * e.z, 1e-8f});
    return std::sqrt(a / static_cast<float>(guides.size()));
}

} // namespace

Result<void> rebind_authored_strands(Layer& layer) {
    AuthoredStrands& au = layer.authored;
    if (au.empty()) return {};
    const std::uint32_t pps = au.points_per_strand;
    if (pps < 2 || pps > kMaxRenderSegments + 1) return fail(layer.name, "authored points_per_strand must be 2..256");
    if (au.points.size() % pps != 0) return fail(layer.name, "authored points are not a whole number of strands");
    if (layer.guides.empty()) return fail(layer.name, "authored strands need guides");
    const std::size_t n = au.points.size() / pps;
    if (!au.widths.empty() && au.widths.size() != n) return fail(layer.name, "authored widths must be one per strand");
    if (!au.colors.empty() && au.colors.size() != n) return fail(layer.name, "authored colours must be one per strand");
    for (const Guide& g : layer.guides)
        if (g.points.size() != layer.style.segments + 1) return fail(layer.name, "a guide does not have segments + 1 points");
    const RootGrid grid(layer.guides, mean_spacing(layer.guides) * 1.5f);
    // Frame references: each guide's nearest neighbour.
    au.frame_ref.resize(layer.guides.size());
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        if (layer.guides.size() < 2) {
            au.frame_ref[g] = static_cast<std::uint32_t>(g);
            continue;
        }
        const auto best = grid.nearest(layer.guides[g].root, 1, static_cast<std::uint32_t>(g));
        au.frame_ref[g] = best[0].first < std::numeric_limits<float>::max() ? best[0].second : static_cast<std::uint32_t>(g);
    }
    const std::size_t want = std::min<std::size_t>(3, layer.guides.size());
    layer.strands.assign(n, Strand{});
    const float v = layer.style.color_variation;
    for (std::size_t i = 0; i < n; ++i) {
        Strand& s = layer.strands[i];
        const Vec3 root = au.points[i * pps];
        const auto best = grid.nearest(root, want, std::numeric_limits<std::uint32_t>::max());
        float wsum = 0.0f;
        for (std::size_t k = 0; k < 3; ++k) {
            const bool valid = k < want && best[k].first < std::numeric_limits<float>::max();
            s.guides[k] = valid ? best[k].second : best[0].second;
            s.weights[k] = valid ? 1.0f / (best[k].first + 1e-10f) : 0.0f;
            wsum += s.weights[k];
        }
        for (float& w : s.weights) w /= wsum;
        s.clump = s.guides[0];
        s.length = 1.0f;
        const std::uint64_t h = mix((std::uint64_t{layer.seed} << 32) ^ (i * 0x9E3779B97F4A7C15ull));
        s.seed = static_cast<std::uint32_t>(h);
        s.width = au.widths.empty() ? 1.0f : au.widths[i];
        if (!au.colors.empty()) {
            s.color = au.colors[i];
        } else {
            const float lum = 1.0f + v * (unit(mix(h + 1)) * 2 - 1);
            s.color = Vec3{1.0f + v * (unit(mix(h + 2)) * 2 - 1), 1.0f + v * (unit(mix(h + 3)) * 2 - 1),
                           1.0f + v * (unit(mix(h + 4)) * 2 - 1)} *
                      lum;
        }
    }
    layer.authored_strands = static_cast<std::uint32_t>(n);
    if (bakes_occlusion(layer.region)) bake_strand_occlusion(layer); // ADR-2624
    return {};
}

Result<void> bind_authored_strands(Layer& layer, const StrandCurveInput& curves) {
    if (curves.first.size() < 2) return fail(layer.name, "no authored curves");
    const std::size_t count = curves.first.size() - 1;
    if (!curves.widths.empty() && curves.widths.size() != count) return fail(layer.name, "authored widths must be one per curve");
    if (!curves.colors.empty() && curves.colors.size() != count) return fail(layer.name, "authored colours must be one per curve");
    const std::uint32_t segs = std::clamp<std::uint32_t>(strand_segments(layer.style), 1, kMaxRenderSegments);
    const std::uint32_t pps = segs + 1;
    if (static_cast<double>(count) * pps > static_cast<double>(kMaxAuthoredPoints))
        return fail(layer.name, std::format("{} curves of {} points exceed the {} authored points a layer holds", count, pps, kMaxAuthoredPoints));
    AuthoredStrands au;
    au.points_per_strand = pps;
    std::vector<std::uint32_t> kept;
    for (std::size_t k = 0; k < count; ++k) {
        const std::uint32_t a = curves.first[k], b = curves.first[k + 1];
        if (b < a || b > curves.points.size()) return fail(layer.name, std::format("curve {} runs past the points", k));
        if (b - a < 2) continue;
        const auto c = curves.points.subspan(a, b - a);
        float len = 0.0f;
        bool finite = true;
        for (std::size_t i = 0; i < c.size(); ++i) {
            finite = finite && std::isfinite(c[i].x) && std::isfinite(c[i].y) && std::isfinite(c[i].z);
            if (i > 0) len += length(c[i] - c[i - 1]);
        }
        if (!finite || !(len > 1e-6f)) continue;
        const std::vector<Vec3> r = resample_curve(c, pps);
        au.points.insert(au.points.end(), r.begin(), r.end());
        kept.push_back(static_cast<std::uint32_t>(k));
    }
    if (kept.empty()) return fail(layer.name, "no authored curve has two points and a length");
    // Shuffle so every prefix is an even thinning (LOD), seeded by the layer.
    std::uint64_t state = mix(std::uint64_t{layer.seed} * 0x85EBCA77u + 0x27D4EB2Fu);
    for (std::size_t i = kept.size(); i > 1; --i) {
        state = mix(state + 0x9E3779B97F4A7C15ull);
        const auto o = static_cast<std::size_t>(state % i);
        if (o == i - 1) continue;
        std::swap(kept[i - 1], kept[o]);
        std::swap_ranges(au.points.begin() + static_cast<std::ptrdiff_t>((i - 1) * pps),
                         au.points.begin() + static_cast<std::ptrdiff_t>(i * pps),
                         au.points.begin() + static_cast<std::ptrdiff_t>(o * pps));
    }
    if (!curves.widths.empty())
        for (const std::uint32_t k : kept) au.widths.push_back(std::isfinite(curves.widths[k]) && curves.widths[k] > 0 ? curves.widths[k] : 1.0f);
    if (!curves.colors.empty())
        for (const std::uint32_t k : kept) {
            const Vec3 c = curves.colors[k];
            au.colors.push_back(std::isfinite(c.x + c.y + c.z) ? max(c, Vec3{}) : Vec3{1, 1, 1});
        }
    Layer next = layer;
    next.authored = std::move(au);
    next.style.render_segments = segs == next.style.segments ? 0 : segs;
    if (auto r = rebind_authored_strands(next); !r) return r.error();
    layer = std::move(next);
    return {};
}

Result<void> transfer_authored_strands(Layer& layer, std::span<const Vec3> from, std::span<const Vec3> to) {
    if (layer.authored.empty()) return {};
    const std::size_t per = layer.style.segments + 1;
    if (from.size() != layer.guides.size() * per || to.size() != from.size())
        return fail(layer.name, "transfer needs both guide sets in guide_points() layout");
    Layer work = layer;
    for (std::size_t g = 0; g < work.guides.size(); ++g) {
        work.guides[g].points.assign(from.begin() + static_cast<std::ptrdiff_t>(g * per), from.begin() + static_cast<std::ptrdiff_t>((g + 1) * per));
        work.guides[g].root = work.guides[g].points[0];
    }
    if (auto r = rebind_authored_strands(work); !r) return r.error();
    StrandBuffer moved;
    deform_strands(work, to, Lod{}, moved);
    const std::uint32_t pps = layer.authored.points_per_strand;
    if (moved.strands != work.strands.size() || moved.points_per_strand != pps) return fail(layer.name, "transfer could not deform the strands");
    for (std::size_t i = 0; i < moved.points.size(); ++i) {
        const Vec4 p = moved.points[i];
        work.authored.points[i] = {p.x, p.y, p.z};
    }
    for (std::size_t g = 0; g < work.guides.size(); ++g) {
        Guide& gd = work.guides[g];
        gd.points.assign(to.begin() + static_cast<std::ptrdiff_t>(g * per), to.begin() + static_cast<std::ptrdiff_t>((g + 1) * per));
        gd.root = gd.points[0];
    }
    if (auto r = rebind_authored_strands(work); !r) return r.error();
    layer = std::move(work);
    return {};
}

} // namespace gamut::groom
