// SPDX-License-Identifier: Apache-2.0
// Foliage scatter over terrains (ADR-0063): deterministic jittered-grid placement driven by the
// splat map, slope and height, kept per terrain chunk and rebuilt only where the terrain changed.
#include "gamut/terrain/terrain.hpp"

#include "gamut/core/profiler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <unordered_map>

namespace gamut::terrain {

using scene::Entity;
using scene::Scene;

namespace {

std::uint64_t mix(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Four uniform numbers in [0, 1) for grid cell (i, j).
struct CellRandom {
    std::uint64_t state;
    float next() noexcept {
        state = mix(state);
        return static_cast<float>(state >> 40) / static_cast<float>(1u << 24);
    }
};

CellRandom cell_random(std::uint32_t seed, std::int64_t i, std::int64_t j) noexcept {
    return {mix(mix(static_cast<std::uint64_t>(seed) ^ 0xF011A6Eull) ^ mix(static_cast<std::uint64_t>(i) * 0x100000001B3ull) ^
                static_cast<std::uint64_t>(j))};
}

std::uint64_t settings_hash(const FoliageComponent& f) noexcept {
    std::uint64_t h = 1469598103934665603ull;
    // Field by field: padding bytes are not guaranteed zero.
    auto add = [&](const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t k = 0; k < n; ++k) h = (h ^ b[k]) * 1099511628211ull;
    };
    add(&f.layer, sizeof f.layer), add(&f.min_weight, sizeof f.min_weight), add(&f.density, sizeof f.density);
    add(&f.min_scale, sizeof f.min_scale), add(&f.max_scale, sizeof f.max_scale);
    add(&f.align_to_normal, sizeof f.align_to_normal), add(&f.random_yaw, sizeof f.random_yaw);
    add(&f.max_slope, sizeof f.max_slope), add(&f.min_height, sizeof f.min_height), add(&f.max_height, sizeof f.max_height);
    add(&f.use_density, sizeof f.use_density), add(&f.density_channel, sizeof f.density_channel);
    add(&f.offset, sizeof f.offset), add(&f.seed, sizeof f.seed), add(&f.max_instances, sizeof f.max_instances);
    add(&f.min_distance, sizeof f.min_distance), add(&f.clumping, sizeof f.clumping), add(&f.clump_size, sizeof f.clump_size);
    add(&f.slope_falloff, sizeof f.slope_falloff), add(&f.height_falloff, sizeof f.height_falloff);
    add(&f.priority, sizeof f.priority), add(&f.footprint, sizeof f.footprint);
    return h;
}

float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

float saturate(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }

// Blue-noise priority of a grid cell, independent of the stream that places and filters it, so
// adding min_distance never moves a surviving instance (ADR-0967).
std::uint64_t cell_priority(std::uint32_t seed, std::int64_t i, std::int64_t j) noexcept {
    return mix(mix(static_cast<std::uint64_t>(seed) ^ 0xB1E5EEDull) ^ mix(static_cast<std::uint64_t>(i) * 0x9E3779B1ull) ^
               mix(static_cast<std::uint64_t>(j) + 0x632BE59BD9B4E019ull));
}

// Smooth value noise in [0, 1] from lattice hashes, two octaves (ADR-0967 clumping).
float lattice(std::uint32_t seed, std::int64_t i, std::int64_t j) noexcept {
    return static_cast<float>(cell_priority(seed ^ 0xC1u, i, j) >> 40) / static_cast<float>(1u << 24);
}
float value_noise(std::uint32_t seed, float x, float z) noexcept {
    const float fx = std::floor(x), fz = std::floor(z);
    const auto i = static_cast<std::int64_t>(fx), j = static_cast<std::int64_t>(fz);
    float tx = x - fx, tz = z - fz;
    tx = tx * tx * (3.0f - 2.0f * tx), tz = tz * tz * (3.0f - 2.0f * tz);
    const float a = lattice(seed, i, j), b = lattice(seed, i + 1, j), c = lattice(seed, i, j + 1), d = lattice(seed, i + 1, j + 1);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * tz;
}
float clump_noise(std::uint32_t seed, float x, float z, float size) noexcept {
    const float k = 1.0f / size;
    return value_noise(seed, x * k, z * k) * 0.7f + value_noise(seed + 101u, x * k * 2.3f + 17.1f, z * k * 2.3f - 5.3f) * 0.3f;
}

} // namespace

math::Vec3 local_normal(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept {
    if (hf.resolution < 2) return {0, 1, 0};
    const float dx = size.x / static_cast<float>(hf.resolution - 1), dz = size.z / static_cast<float>(hf.resolution - 1);
    const float hx = size.x * 0.5f, hz = size.z * 0.5f;
    auto at = [&](float lx, float lz) { return local_height(hf, size, lx, lz).value_or(0.0f); };
    // Central differences, one-sided at the borders (divided by the actual distance).
    const float xa = std::clamp(x - dx, -hx, hx), xb = std::clamp(x + dx, -hx, hx);
    const float za = std::clamp(z - dz, -hz, hz), zb = std::clamp(z + dz, -hz, hz);
    const float cx = std::clamp(x, -hx, hx), cz = std::clamp(z, -hz, hz);
    const float gx = xb > xa ? (at(xb, cz) - at(xa, cz)) / (xb - xa) : 0.0f;
    const float gz = zb > za ? (at(cx, zb) - at(cx, za)) / (zb - za) : 0.0f;
    return math::normalize(math::Vec3{-gx, 1.0f, -gz});
}

float foliage_spacing(math::Vec3 size, const FoliageComponent& f) noexcept {
    const float density = std::clamp(finite_or(f.density, 0.0f), 0.0f, 1e4f);
    if (density <= 0.0f || size.x <= 0.0f || size.z <= 0.0f) return 0.0f;
    float spacing = 1.0f / std::sqrt(density);
    const double cap = std::clamp<double>(f.max_instances, 1.0, kMaxFoliageInstances);
    const double cells = static_cast<double>(size.x) * size.z / (static_cast<double>(spacing) * spacing);
    if (cells > cap) spacing = static_cast<float>(std::sqrt(static_cast<double>(size.x) * size.z / cap));
    return spacing;
}

std::vector<math::Mat4> scatter_chunk(const Heightfield& hf, math::Vec3 size, const FoliageComponent& f, float spacing,
                                      std::uint32_t cx, std::uint32_t cz) {
    std::vector<math::Mat4> out;
    const std::uint32_t cps = hf.chunks_per_side();
    if (!(spacing > 0.0f) || cx >= cps || cz >= cps || hf.resolution < 2) return out;
    // Chunk rectangle in local space; points are assigned to the chunk containing them
    // (half-open, the last chunk includes the far edge).
    const auto last = static_cast<float>(hf.resolution - 1);
    auto edge_x = [&](std::uint32_t c) { return (static_cast<float>(c * kChunkQuads) / last - 0.5f) * size.x; };
    auto edge_z = [&](std::uint32_t c) { return (static_cast<float>(c * kChunkQuads) / last - 0.5f) * size.z; };
    const float x0 = edge_x(cx), x1 = edge_x(cx + 1), z0 = edge_z(cz), z1 = edge_z(cz + 1);
    const bool last_x = cx + 1 == cps, last_z = cz + 1 == cps;
    const float ox = -size.x * 0.5f, oz = -size.z * 0.5f;
    const auto i0 = static_cast<std::int64_t>(std::floor((x0 - ox) / spacing)) - 1;
    const auto i1 = static_cast<std::int64_t>(std::ceil((x1 - ox) / spacing)) + 1;
    const auto j0 = static_cast<std::int64_t>(std::floor((z0 - oz) / spacing)) - 1;
    const auto j1 = static_cast<std::int64_t>(std::ceil((z1 - oz) / spacing)) + 1;
    const float min_weight = std::max(finite_or(f.min_weight, 0.0f), 0.0f); // above 1: nothing
    const float cos_slope = std::cos(math::radians(std::clamp(finite_or(f.max_slope, 90.0f), 0.0f, 90.0f)));
    const float min_scale = std::max(finite_or(f.min_scale, 1.0f), 0.0f);
    const float max_scale = std::max(finite_or(f.max_scale, min_scale), min_scale);
    const float align = std::clamp(finite_or(f.align_to_normal, 0.0f), 0.0f, 1.0f);
    const float offset = finite_or(f.offset, 0.0f);
    const std::int32_t layer = std::clamp(f.layer, -1, static_cast<std::int32_t>(kMaxLayers) - 1);
    const float min_dist = saturate(finite_or(f.min_distance, 0.0f)) * spacing;
    const float clumping = saturate(finite_or(f.clumping, 0.0f));
    const float clump_size = std::max(finite_or(f.clump_size, 8.0f), 0.01f);
    const float max_slope_deg = std::clamp(finite_or(f.max_slope, 90.0f), 0.0f, 90.0f);
    const float slope_falloff = std::clamp(finite_or(f.slope_falloff, 0.0f), 0.0f, 90.0f);
    const float height_falloff = std::clamp(finite_or(f.height_falloff, 0.0f), 0.0f, 1.0f);
    const float hx = size.x * 0.5f, hz = size.z * 0.5f;
    // Candidate of cell (i, j) as the placement stream draws it (the first two numbers).
    auto candidate = [&](std::int64_t i, std::int64_t j) {
        CellRandom c = cell_random(f.seed, i, j);
        const float px = ox + (static_cast<float>(i) + c.next()) * spacing;
        const float pz = oz + (static_cast<float>(j) + c.next()) * spacing;
        return std::array<float, 2>{px, pz};
    };
    // True when a neighbouring candidate inside the terrain is closer than min_dist and has the
    // higher priority. With min_dist <= spacing only the eight neighbouring cells can be closer.
    auto shadowed = [&](std::int64_t i, std::int64_t j, float x, float z) {
        const std::uint64_t mine = cell_priority(f.seed, i, j);
        for (std::int64_t dj = -1; dj <= 1; ++dj)
            for (std::int64_t di = -1; di <= 1; ++di) {
                if ((di == 0 && dj == 0) || i + di < 0 || j + dj < 0) continue;
                const auto q = candidate(i + di, j + dj);
                if (q[0] > hx || q[1] > hz) continue;
                const float ddx = q[0] - x, ddz = q[1] - z;
                if (ddx * ddx + ddz * ddz >= min_dist * min_dist) continue;
                const std::uint64_t theirs = cell_priority(f.seed, i + di, j + dj);
                if (theirs > mine || (theirs == mine && (dj < 0 || (dj == 0 && di < 0)))) return true;
            }
        return false;
    };
    for (std::int64_t j = std::max<std::int64_t>(j0, 0); j <= j1; ++j) {
        for (std::int64_t i = std::max<std::int64_t>(i0, 0); i <= i1; ++i) {
            CellRandom r = cell_random(f.seed, i, j);
            const float x = ox + (static_cast<float>(i) + r.next()) * spacing;
            const float z = oz + (static_cast<float>(j) + r.next()) * spacing;
            if (x < x0 || z < z0 || (last_x ? x > x1 : x >= x1) || (last_z ? z > z1 : z >= z1)) continue;
            const float keep = r.next(), scale_t = r.next(), yaw_t = r.next();
            const float u = x / size.x + 0.5f, v = z / size.z + 0.5f;
            // Splat weight and painted density (ADR-0409) thin the same candidates, so painting
            // density back in restores exactly the plants that were there.
            float density = f.use_density ? hf.foliage_density(u, v, f.density_channel) : 1.0f;
            // Patches (ADR-0967): the noise thins the same candidates, it never moves them.
            if (clumping > 0.0f)
                density *= 1.0f - clumping + clumping * saturate((clump_noise(f.seed, x, z, clump_size) - 0.5f) * 3.0f + 0.5f);
            float threshold = density;
            if (layer >= 0) {
                const float w = hf.layer_weight(u, v, static_cast<std::uint32_t>(layer));
                threshold = w * density;
                if (w < min_weight || keep >= threshold) continue;
            } else if (keep >= density) {
                continue;
            }
            // Height on the drawn triangles (not the bilinear sample) so instances sit on the mesh.
            const auto y = local_height(hf, size, x, z);
            if (!y || local_hole(hf, size, x, z)) continue; // nothing grows over a hole (ADR-0411)
            const float hn = size.y > 0.0f ? *y / size.y : 0.0f;
            if (hn < f.min_height || hn > f.max_height) continue;
            const math::Vec3 n = local_normal(hf, size, x, z);
            if (n.y < cos_slope - 1e-6f) continue;
            // Soft edges (ADR-0967): density fades toward the slope and height limits.
            float edge = 1.0f;
            if (slope_falloff > 0.0f) {
                const float slope = math::degrees(std::acos(std::clamp(n.y, -1.0f, 1.0f)));
                edge *= saturate((max_slope_deg - slope) / slope_falloff);
            }
            if (height_falloff > 0.0f) edge *= saturate(std::min(hn - f.min_height, f.max_height - hn) / height_falloff);
            if (edge < 1.0f && keep >= threshold * edge) continue;
            if (min_dist > 0.0f && shadowed(i, j, x, z)) continue;
            // Up axis between world up and the normal, then a random turn about it.
            const math::Vec3 up = math::normalize(math::Vec3{n.x * align, 1.0f - align + n.y * align, n.z * align});
            math::Quat q;
            const math::Vec3 axis = math::cross({0, 1, 0}, up);
            const float s = math::length(axis);
            if (s > 1e-6f) q = math::Quat::axis_angle(axis * (1.0f / s), std::atan2(s, up.y));
            if (f.random_yaw) q = q * math::Quat::axis_angle({0, 1, 0}, yaw_t * 2.0f * std::numbers::pi_v<float>);
            const float scale = min_scale + (max_scale - min_scale) * scale_t;
            const math::Vec3 p = math::Vec3{x, *y, z} + up * offset;
            out.push_back(math::Mat4::trs(p, q, {scale, scale, scale}));
        }
    }
    return out;
}

std::uint32_t free_foliage_channel(Scene& scene, Entity terrain) {
    auto& world = scene.world();
    std::uint32_t used = 0;
    world.each<FoliageComponent>([&](Entity e, FoliageComponent& f) {
        if ((e == terrain || scene.parent(e) == terrain) && f.density_channel >= 1 && f.density_channel <= kFoliageChannels)
            used |= 1u << (f.density_channel - 1);
    });
    for (std::uint32_t c = 1; c <= kFoliageChannels; ++c)
        if (!(used & (1u << (c - 1)))) return c;
    return 0;
}

std::size_t exclude_footprints(std::vector<math::Mat4>& instances, const std::vector<FoliageFootprint>& footprints) {
    if (instances.empty() || footprints.empty()) return 0;
    // Uniform grid over the footprints, cell = the largest radius, so each instance tests the
    // 3x3 cells around it instead of every footprint.
    float rmax = 0;
    for (const FoliageFootprint& fp : footprints) rmax = std::max(rmax, fp.radius);
    if (!(rmax > 0.0f)) return 0;
    const float cell = rmax, inv = 1.0f / cell;
    auto key = [](std::int64_t i, std::int64_t j) { return (static_cast<std::uint64_t>(i) << 32) ^ static_cast<std::uint32_t>(j); };
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
    grid.reserve(footprints.size());
    for (std::uint32_t k = 0; k < footprints.size(); ++k) {
        const FoliageFootprint& fp = footprints[k];
        if (!(fp.radius > 0.0f) || !std::isfinite(fp.x) || !std::isfinite(fp.z)) continue;
        grid[key(static_cast<std::int64_t>(std::floor(fp.x * inv)), static_cast<std::int64_t>(std::floor(fp.z * inv)))].push_back(k);
    }
    const std::size_t before = instances.size();
    std::erase_if(instances, [&](const math::Mat4& m) {
        const math::Vec3 p = m.transform_point({});
        const auto i = static_cast<std::int64_t>(std::floor(p.x * inv)), j = static_cast<std::int64_t>(std::floor(p.z * inv));
        for (std::int64_t dj = -1; dj <= 1; ++dj)
            for (std::int64_t di = -1; di <= 1; ++di) {
                const auto it = grid.find(key(i + di, j + dj));
                if (it == grid.end()) continue;
                for (const std::uint32_t k : it->second) {
                    const FoliageFootprint& fp = footprints[k];
                    const float dx = p.x - fp.x, dz = p.z - fp.z;
                    if (dx * dx + dz * dz < fp.radius * fp.radius) return true;
                }
            }
        return false;
    });
    return before - instances.size();
}

void TerrainSystem::update_foliage(Scene& scene) {
    GAMUT_PROFILE_SCOPE("terrain.foliage");
    stats_.foliage = 0;
    stats_.foliage_instances = 0;
    auto& world = scene.world();
    std::vector<Entity> list;
    world.each<FoliageComponent>([&](Entity e, FoliageComponent&) { list.push_back(e); });
    // Higher priorities first so their footprints are final before lower layers read them
    // (ADR-0968); otherwise the scene's order is kept.
    std::stable_sort(list.begin(), list.end(), [&](Entity a, Entity b) {
        return world.get<FoliageComponent>(a)->priority > world.get<FoliageComponent>(b)->priority;
    });
    struct Blocker {
        Entity terrain;
        std::int32_t priority;
        float footprint;
        float max_scale;
        std::uint64_t settings;
        const FoliageRuntime* rt;
    };
    std::vector<Blocker> blockers;
    for (const Entity e : list) {
        ++stats_.foliage;
        if (!world.get<FoliageRuntime>(e)) world.add<FoliageRuntime>(e);
        const FoliageComponent f = *world.get<FoliageComponent>(e);
        Entity t = world.has<TerrainComponent>(e) ? e : scene.parent(e);
        const TerrainRuntime* trt = t.is_null() ? nullptr : world.get<TerrainRuntime>(t);
        auto* rt = world.get<FoliageRuntime>(e);
        if (!trt || !trt->data || trt->chunks_per_side == 0) {
            *rt = {};
            continue;
        }
        const Heightfield& hf = *trt->data;
        const std::uint32_t cps = trt->chunks_per_side;
        const std::size_t count = static_cast<std::size_t>(cps) * cps;
        const std::uint64_t settings = settings_hash(f);
        const float spacing = foliage_spacing(trt->built_size, f);
        // The footprints this layer must avoid, and how many chunks around a chunk they reach.
        std::vector<const Blocker*> mine;
        std::uint64_t signature = 0;
        float reach = 0;
        for (const Blocker& b : blockers)
            if (b.terrain == t && b.priority > f.priority) {
                mine.push_back(&b);
                signature = mix(signature ^ b.settings ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b.priority)) << 32));
                reach = std::max(reach, b.footprint * b.max_scale);
            }
        if (rt->terrain != t || rt->built_data != &hf || !(rt->built_size == trt->built_size) || rt->settings != settings ||
            rt->chunks.size() != count || rt->spacing != spacing || rt->blockers != signature) {
            rt->terrain = t;
            rt->built_data = &hf;
            rt->built_size = trt->built_size;
            rt->settings = settings;
            rt->spacing = spacing;
            rt->blockers = signature;
            rt->chunks.assign(count, {});
            rt->chunk_bounds.assign(count, {});
            rt->chunk_built.assign(count, ~0ull);
        }
        rt->chunk_changed.assign(count, 0);
        const float chunk_w = std::min(trt->built_size.x, trt->built_size.z) * static_cast<float>(kChunkQuads) /
                              static_cast<float>(std::max<std::uint32_t>(hf.resolution - 1, 1));
        const auto ring = static_cast<std::int64_t>(
            std::clamp(std::ceil(reach / std::max(chunk_w, 1e-3f)), 1.0f, static_cast<float>(std::max<std::uint32_t>(cps, 1))));
        std::uint32_t total = 0;
        const std::uint32_t cap = std::min(f.max_instances, kMaxFoliageInstances);
        for (std::size_t c = 0; c < count; ++c) {
            const auto cx = static_cast<std::int64_t>(c % cps), cz = static_cast<std::int64_t>(c / cps);
            auto around = [&](auto&& fn) {
                for (std::int64_t z = std::max<std::int64_t>(cz - ring, 0); z <= std::min<std::int64_t>(cz + ring, cps - 1); ++z)
                    for (std::int64_t x = std::max<std::int64_t>(cx - ring, 0); x <= std::min<std::int64_t>(cx + ring, cps - 1); ++x)
                        fn(static_cast<std::size_t>(z) * cps + static_cast<std::size_t>(x));
            };
            bool blocker_moved = false;
            if (!mine.empty())
                around([&](std::size_t n) {
                    for (const Blocker* b : mine)
                        if (n < b->rt->chunk_changed.size() && b->rt->chunk_changed[n]) blocker_moved = true;
                });
            if (rt->chunk_built[c] != hf.chunk_revisions[c] || blocker_moved) {
                rt->chunks[c] = scatter_chunk(hf, trt->built_size, f, spacing, static_cast<std::uint32_t>(cx), static_cast<std::uint32_t>(cz));
                if (!mine.empty()) {
                    std::vector<FoliageFootprint> discs;
                    around([&](std::size_t n) {
                        for (const Blocker* b : mine)
                            if (n < b->rt->chunks.size())
                                for (const math::Mat4& m : b->rt->chunks[n]) {
                                    const math::Vec3 p = m.transform_point({});
                                    discs.push_back({p.x, p.z, b->footprint * math::length(m.transform_vector({1, 0, 0}))});
                                }
                    });
                    (void)exclude_footprints(rt->chunks[c], discs);
                }
                math::Aabb b;
                for (const math::Mat4& m : rt->chunks[c]) b.expand(m.transform_point({}));
                rt->chunk_bounds[c] = b;
                rt->chunk_built[c] = hf.chunk_revisions[c];
                rt->chunk_changed[c] = 1;
                ++stats_.foliage_rebuilds;
            }
            // Density can exceed the cap locally (splat weights): trim what goes over.
            if (total + rt->chunks[c].size() > cap) {
                rt->chunks[c].resize(cap - std::min(cap, total));
                rt->chunk_changed[c] = 1;
            }
            total += static_cast<std::uint32_t>(rt->chunks[c].size());
        }
        rt->instances = total;
        stats_.foliage_instances += total;
        const float footprint = std::isfinite(f.footprint) ? std::max(f.footprint, 0.0f) : 0.0f;
        const float max_scale = std::max(finite_or(f.max_scale, 1.0f), std::max(finite_or(f.min_scale, 1.0f), 0.0f));
        if (footprint > 0.0f) blockers.push_back({t, f.priority, footprint, max_scale, settings, rt});
    }
}

} // namespace gamut::terrain
