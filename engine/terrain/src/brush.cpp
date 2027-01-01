// SPDX-License-Identifier: Apache-2.0
// Terrain editing (ADR-0063): sculpt and paint brushes, stamps (ADR-0971), region snapshots and
// ray queries.
#include "gamut/terrain/terrain.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <memory>
#include <numbers>
#include <string_view>

namespace gamut::terrain {

namespace {

float cell_x(const Heightfield& hf, math::Vec3 size) noexcept { return size.x / static_cast<float>(hf.resolution - 1); }
float cell_z(const Heightfield& hf, math::Vec3 size) noexcept { return size.z / static_cast<float>(hf.resolution - 1); }

SampleRect clamp_rect(const Heightfield& hf, SampleRect r) noexcept {
    const auto last = static_cast<std::int32_t>(hf.resolution) - 1;
    r.x0 = std::max(r.x0, 0);
    r.z0 = std::max(r.z0, 0);
    r.x1 = std::min(r.x1, last);
    r.z1 = std::min(r.z1, last);
    return r;
}

// The splat samples of a (clamped) height-sample rectangle (ADR-1289).
SampleRect splat_rect(const Heightfield& hf, SampleRect r) noexcept {
    const auto k = static_cast<std::int32_t>(hf.splat_scale);
    return {r.x0 * k, r.z0 * k, r.x1 * k, r.z1 * k};
}

// One Paint dab over the splat grid, which may be finer than the heights (ADR-1289). Returns
// the height samples whose quads hold a changed splat sample, already touch()ed.
SampleRect paint_area(Heightfield& hf, const Brush& b, float sx, float sz, float cx, float cz, float strength, float amount) {
    if (b.layer >= kMaxLayers || !hf.has_splat_group(0)) return {};
    const auto k = static_cast<float>(hf.splat_scale);
    const auto lim = static_cast<std::int32_t>(hf.splat_resolution()) - 1;
    const float scx = cx / k, scz = cz / k; // metres per splat sample
    const float px = sx * k, pz = sz * k;   // centre in splat samples
    const std::int32_t x0 = std::max(static_cast<std::int32_t>(std::floor(px - b.radius / scx)), 0);
    const std::int32_t z0 = std::max(static_cast<std::int32_t>(std::floor(pz - b.radius / scz)), 0);
    const std::int32_t x1 = std::min(static_cast<std::int32_t>(std::ceil(px + b.radius / scx)), lim);
    const std::int32_t z1 = std::min(static_cast<std::int32_t>(std::ceil(pz + b.radius / scz)), lim);
    SampleRect changed; // in splat samples
    for (std::int32_t iz = z0; iz <= z1; ++iz)
        for (std::int32_t ix = x0; ix <= x1; ++ix) {
            const float dx = (static_cast<float>(ix) - px) * scx, dz = (static_cast<float>(iz) - pz) * scz;
            const float w = brush_weight(b, std::sqrt(dx * dx + dz * dz));
            if (w <= 0.0f) continue;
            const std::size_t i = hf.splat_index(static_cast<std::uint32_t>(ix), static_cast<std::uint32_t>(iz));
            const float t = std::clamp(strength * amount * w * 4.0f, 0.0f, 1.0f);
            const LayerWeights cur = hf.sample_weights(i);
            const auto blend = [&](float f) {
                LayerWeights next{};
                for (std::uint32_t l = 0; l < kMaxLayers; ++l) next[l] = cur[l] + ((l == b.layer ? 1.0f : 0.0f) - cur[l]) * f;
                return next;
            };
            const auto before = pack_layer_weights(cur);
            auto packed = pack_layer_weights(blend(t));
            // Quantization can stall a slow stroke: always move at least one step.
            if (packed == before && t > 0.0f && cur[b.layer] < 1.0f) packed = pack_layer_weights(blend(std::max(t, 2.0f / 255.0f)));
            if (hf.set_sample_weights(i, unpack_layer_weights(packed))) changed.merge({ix, iz, ix, iz});
        }
    if (changed.empty()) return {};
    const auto ki = static_cast<std::int32_t>(hf.splat_scale);
    const auto last = static_cast<std::int32_t>(hf.resolution) - 1;
    // A splat sample between height samples belongs to the quads on both sides.
    const SampleRect out{changed.x0 / ki, changed.z0 / ki, std::min((changed.x1 + ki - 1) / ki, last),
                         std::min((changed.z1 + ki - 1) / ki, last)};
    hf.touch(out.x0, out.z0, out.x1, out.z1);
    return out;
}


std::uint32_t mix(std::uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

// Value noise in -1..1 on integer lattice points, smoothly interpolated.
float lattice(std::int32_t x, std::int32_t z, std::uint32_t seed) noexcept {
    const std::uint32_t h = mix(static_cast<std::uint32_t>(x) * 0x8DA6B343u ^ static_cast<std::uint32_t>(z) * 0xD8163841u ^ seed * 0xCB1AB31Fu);
    return static_cast<float>(h >> 8) / static_cast<float>(1u << 23) - 1.0f;
}
float value_noise(float x, float z, std::uint32_t seed) noexcept {
    const float fx = std::floor(x), fz = std::floor(z);
    const auto ix = static_cast<std::int32_t>(fx), iz = static_cast<std::int32_t>(fz);
    float tx = x - fx, tz = z - fz;
    tx = tx * tx * (3 - 2 * tx);
    tz = tz * tz * (3 - 2 * tz);
    const float a = lattice(ix, iz, seed), b = lattice(ix + 1, iz, seed), c = lattice(ix, iz + 1, seed), d = lattice(ix + 1, iz + 1, seed);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * tz;
}

// Hydraulic droplets and one pass of slope collapse inside `area` (Erode). Heights are worked
// in metres so slopes are real; each change is scaled by the brush weight where it lands.
void erode_area(Heightfield& hf, math::Vec3 size, const Brush& b, SampleRect area, float sx, float sz, float cx, float cz,
                float strength, float amount) {
    const float hs = std::max(size.y, 1e-6f);
    const float cell = std::max(0.5f * (cx + cz), 1e-4f);
    const auto at = [&](std::int32_t x, std::int32_t z) -> float& {
        return hf.heights[hf.index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))];
    };
    const auto weight = [&](float x, float z) {
        const float dx = (x - sx) * cx, dz = (z - sz) * cz;
        return brush_weight(b, std::sqrt(dx * dx + dz * dz));
    };
    const auto inside = [&](float x, float z) {
        return x >= static_cast<float>(area.x0) && z >= static_cast<float>(area.z0) && x < static_cast<float>(area.x1) &&
               z < static_cast<float>(area.z1);
    };
    // Height (metres) and gradient (metres per cell) by bilinear interpolation.
    const auto sample = [&](float x, float z, float& gx, float& gz) {
        const auto ix = static_cast<std::int32_t>(std::floor(x)), iz = static_cast<std::int32_t>(std::floor(z));
        const float u = x - static_cast<float>(ix), v = z - static_cast<float>(iz);
        const float h00 = at(ix, iz) * hs, h10 = at(ix + 1, iz) * hs, h01 = at(ix, iz + 1) * hs, h11 = at(ix + 1, iz + 1) * hs;
        gx = (h10 - h00) * (1 - v) + (h11 - h01) * v;
        gz = (h01 - h00) * (1 - u) + (h11 - h10) * u;
        return h00 * (1 - u) * (1 - v) + h10 * u * (1 - v) + h01 * (1 - u) * v + h11 * u * v;
    };
    const auto deposit = [&](float x, float z, float metres) { // metres > 0 adds, < 0 removes
        const auto ix = static_cast<std::int32_t>(std::floor(x)), iz = static_cast<std::int32_t>(std::floor(z));
        const float u = x - static_cast<float>(ix), v = z - static_cast<float>(iz);
        const float k = metres / hs;
        at(ix, iz) = std::clamp(at(ix, iz) + k * (1 - u) * (1 - v), 0.0f, 1.0f);
        at(ix + 1, iz) = std::clamp(at(ix + 1, iz) + k * u * (1 - v), 0.0f, 1.0f);
        at(ix, iz + 1) = std::clamp(at(ix, iz + 1) + k * (1 - u) * v, 0.0f, 1.0f);
        at(ix + 1, iz + 1) = std::clamp(at(ix + 1, iz + 1) + k * u * v, 0.0f, 1.0f);
    };
    constexpr float kInertia = 0.05f, kCapacity = 4.0f, kMinCapacity = 0.01f, kErode = 0.3f, kDeposit = 0.3f, kEvaporate = 0.02f,
                    kGravity = 4.0f;
    const float effort = strength * std::min(amount * 8.0f, 1.0f);
    const auto droplets = static_cast<int>(std::clamp(static_cast<float>(area.count()) * 0.25f * effort, 4.0f, 4000.0f));
    std::uint32_t rng = mix(b.seed * 0x9E3779B9u ^ std::bit_cast<std::uint32_t>(sx) ^ mix(std::bit_cast<std::uint32_t>(sz)));
    const auto next = [&]() {
        rng = mix(rng + 0x6D2B79F5u);
        return static_cast<float>(rng >> 8) / static_cast<float>(1u << 24);
    };
    const float rx = b.radius / cx, rz = b.radius / cz;
    for (int d = 0; d < droplets; ++d) {
        const float ang = next() * 6.2831853f, rad = std::sqrt(next());
        float x = sx + std::cos(ang) * rad * rx, z = sz + std::sin(ang) * rad * rz;
        if (!inside(x, z)) continue;
        float dirx = 0, dirz = 0, speed = 1, water = 1, sediment = 0;
        for (int life = 0; life < 48; ++life) {
            float gx = 0, gz = 0;
            const float h = sample(x, z, gx, gz);
            dirx = dirx * kInertia - gx * (1 - kInertia);
            dirz = dirz * kInertia - gz * (1 - kInertia);
            const float len = std::sqrt(dirx * dirx + dirz * dirz);
            if (len < 1e-6f) break;
            dirx /= len;
            dirz /= len;
            const float nx = x + dirx, nz = z + dirz;
            if (!inside(nx, nz)) break;
            float ngx = 0, ngz = 0;
            const float dh = sample(nx, nz, ngx, ngz) - h;
            const float w = weight(x, z) * effort;
            const float capacity = std::max(-dh / cell * speed * water * kCapacity, kMinCapacity) * cell * 0.1f;
            if (sediment > capacity || dh > 0) {
                const float put = dh > 0 ? std::min(dh, sediment) : (sediment - capacity) * kDeposit;
                sediment -= put;
                deposit(x, z, put * w);
            } else {
                const float take = std::min((capacity - sediment) * kErode, -dh);
                sediment += take;
                deposit(x, z, -take * w);
            }
            speed = std::sqrt(std::max(0.0f, speed * speed - dh / cell * kGravity));
            water *= 1 - kEvaporate;
            x = nx;
            z = nz;
        }
    }
    // Slope collapse: material above the talus angle (about 40 degrees) slides to lower neighbours.
    const float talus = 0.84f * cell; // tan(40 deg) metres per cell
    const HeightfieldRegion before = copy_region(hf, area);
    const auto old = [&](std::int32_t x, std::int32_t z) {
        return before.heights[static_cast<std::size_t>(z - before.rect.z0) * static_cast<std::size_t>(before.rect.x1 - before.rect.x0 + 1) +
                              static_cast<std::size_t>(x - before.rect.x0)] * hs;
    };
    for (std::int32_t z = area.z0 + 1; z < area.z1; ++z)
        for (std::int32_t x = area.x0 + 1; x < area.x1; ++x) {
            const float w = weight(static_cast<float>(x), static_cast<float>(z)) * effort;
            if (w <= 0) continue;
            const float h = old(x, z);
            static constexpr std::int32_t kN[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (const auto& n : kN) {
                const float diff = h - old(x + n[0], z + n[1]);
                if (diff <= talus) continue;
                const float move = (diff - talus) * 0.125f * w / hs;
                at(x, z) = std::clamp(at(x, z) - move, 0.0f, 1.0f);
                at(x + n[0], z + n[1]) = std::clamp(at(x + n[0], z + n[1]) + move, 0.0f, 1.0f);
            }
        }
}


float smooth01(float e0, float e1, float x) noexcept {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
// Fractal value noise in -1..1.
float fbm(float x, float z, std::uint32_t seed, int octaves) noexcept {
    float n = 0, amp = 1, freq = 1, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        n += value_noise(x * freq, z * freq, seed + static_cast<std::uint32_t>(o) * 131u) * amp;
        norm += amp;
        amp *= 0.5f;
        freq *= 2.03f;
    }
    return n / norm;
}
// Ridged noise in 0..1: sharp crests where the noise crosses zero.
float ridged(float x, float z, std::uint32_t seed, int octaves) noexcept {
    float n = 0, amp = 1, freq = 1, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        const float r = 1.0f - std::abs(value_noise(x * freq, z * freq, seed + static_cast<std::uint32_t>(o) * 173u));
        n += r * r * amp;
        norm += amp;
        amp *= 0.5f;
        freq *= 2.1f;
    }
    return n / norm;
}

// One preset at stamp-local (x, z) in -1..1; values are later normalised to a peak of 1.
float preset_height(StampPreset preset, float x, float z, std::uint32_t seed) noexcept {
    const float r = std::sqrt(x * x + z * z);
    const float angle = std::atan2(z, x);
    const float edge = 1.0f - smooth01(0.8f, 1.0f, r); // every preset reaches 0 at the rim
    switch (preset) {
    case StampPreset::Mountain: {
        // A noisy cone with ridged spurs running down from the summit.
        const float rr = r * (1.0f + 0.18f * fbm(std::cos(angle) * 1.5f + 7.0f, std::sin(angle) * 1.5f, seed, 3));
        const float cone = std::pow(std::max(0.0f, 1.0f - rr / 0.95f), 1.4f);
        const float spurs = ridged(x * 2.6f, z * 2.6f, seed + 11u, 4);
        return cone * (0.62f + 0.38f * spurs) * edge;
    }
    case StampPreset::Hill: {
        const float bump = 0.5f + 0.5f * std::cos(std::numbers::pi_v<float> * std::min(r / 0.95f, 1.0f));
        return bump * (0.92f + 0.08f * fbm(x * 3.0f, z * 3.0f, seed, 3)) * edge;
    }
    case StampPreset::Crater: {
        // A raised rim around a bowl dug below the ground.
        const float wobble = 0.03f * fbm(std::cos(angle) * 2.0f, std::sin(angle) * 2.0f, seed, 3);
        const float d = r + wobble;
        const float rim = std::exp(-((d - 0.62f) * (d - 0.62f)) / (2.0f * 0.09f * 0.09f));
        const float bowl = d < 0.62f ? -0.75f * (1.0f - (d / 0.62f) * (d / 0.62f)) : 0.0f;
        const float ejecta = d > 0.62f ? 0.12f * std::max(0.0f, 1.0f - (d - 0.62f) / 0.35f) * (0.6f + 0.4f * ridged(x * 5.0f, z * 5.0f, seed + 3u, 2)) : 0.0f;
        return (rim + bowl + ejecta) * edge;
    }
    case StampPreset::Mesa: {
        // A flat top with steep, eroded sides.
        const float rr = r + 0.07f * fbm(std::cos(angle) * 2.5f, std::sin(angle) * 2.5f, seed, 4);
        const float top = 1.0f - smooth01(0.48f, 0.62f, rr);
        const float talus = 0.25f * (1.0f - smooth01(0.6f, 0.9f, rr));
        return std::max(top * (0.97f + 0.03f * fbm(x * 6.0f, z * 6.0f, seed + 5u, 2)), talus) * edge;
    }
    case StampPreset::Volcano: {
        const float rr = r * (1.0f + 0.1f * fbm(std::cos(angle) * 1.5f, std::sin(angle) * 1.5f, seed, 3));
        const float cone = std::pow(std::max(0.0f, 1.0f - rr / 0.95f), 1.15f);
        const float caldera = 1.0f - smooth01(0.08f, 0.2f, rr); // 1 inside the vent
        const float gullies = 0.1f * ridged(std::cos(angle) * 6.0f, std::sin(angle) * 6.0f + rr * 2.0f, seed + 7u, 2);
        return (cone * (0.92f + gullies) - caldera * 0.35f) * edge;
    }
    case StampPreset::Dune: {
        // A crescent ridge across x: a long windward slope (-z) and a steep lee face (+z).
        const float zz = z - 0.25f * (1.0f - x * x) + 0.05f * fbm(x * 2.0f, 3.0f, seed, 2);
        const float crest = 0.35f;
        const float profile = zz < crest ? std::pow(std::clamp((zz + 1.0f) / (crest + 1.0f), 0.0f, 1.0f), 1.6f)
                                         : std::pow(std::clamp(1.0f - (zz - crest) / 0.4f, 0.0f, 1.0f), 0.6f);
        const float across = 0.5f + 0.5f * std::cos(std::numbers::pi_v<float> * std::min(std::abs(x) / 0.95f, 1.0f));
        return profile * across * edge;
    }
    }
    return 0.0f;
}

} // namespace

std::uint64_t surface_revision(scene::Scene& scene) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto mix = [&h](std::uint64_t v) noexcept { h = (h ^ v) * 0x100000001b3ull; };
    std::uint64_t terrains = 0;
    auto& world = scene.world();
    world.each<TerrainComponent>([&](scene::Entity e, TerrainComponent& c) {
        ++terrains;
        mix(e.bits());
        mix(c.data.hi);
        mix(c.data.lo);
        mix(std::bit_cast<std::uint32_t>(c.size.x));
        mix(std::bit_cast<std::uint32_t>(c.size.y));
        mix(std::bit_cast<std::uint32_t>(c.size.z));
        if (const auto* wt = world.get<scene::WorldTransform>(e))
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row) mix(std::bit_cast<std::uint32_t>(wt->matrix[col][row]));
        const auto* rt = world.get<TerrainRuntime>(e);
        if (rt && rt->data) {
            mix(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(rt->data.get())));
            mix(rt->data->revision);
        } else {
            mix(0x7e11ull);
        }
    });
    if (terrains == 0) return 0;
    return h == 0 ? 1 : h;
}

math::Mat4 rigid_matrix(const math::Mat4& world) noexcept {
    math::Mat4 m = world;
    for (int c = 0; c < 3; ++c) {
        const math::Vec3 axis = m.c[c].xyz();
        const float len = math::length(axis);
        math::Vec3 unit{c == 0 ? 1.0f : 0.0f, c == 1 ? 1.0f : 0.0f, c == 2 ? 1.0f : 0.0f};
        if (len > 1e-8f) unit = axis * (1.0f / len);
        m.c[c] = math::Vec4(unit, 0.0f);
    }
    return m;
}

void SampleRect::merge(const SampleRect& o) noexcept {
    if (o.empty()) return;
    if (empty()) {
        *this = o;
        return;
    }
    x0 = std::min(x0, o.x0);
    z0 = std::min(z0, o.z0);
    x1 = std::max(x1, o.x1);
    z1 = std::max(z1, o.z1);
}

std::string_view brush_mode_name(BrushMode mode) noexcept {
    switch (mode) {
    case BrushMode::Raise: return "Raise";
    case BrushMode::Lower: return "Lower";
    case BrushMode::Smooth: return "Smooth";
    case BrushMode::Flatten: return "Flatten";
    case BrushMode::Paint: return "Paint";
    case BrushMode::Plant: return "Plant";
    case BrushMode::Clear: return "Clear";
    case BrushMode::Hole: return "Hole";
    case BrushMode::Fill: return "Fill";
    case BrushMode::Noise: return "Noise";
    case BrushMode::Erode: return "Erode";
    case BrushMode::Terrace: return "Terrace";
    case BrushMode::Stamp: return "Stamp";
    }
    return "Raise";
}

float brush_weight(const Brush& brush, float distance) noexcept {
    const float r = std::max(brush.radius, 1e-4f);
    if (!(distance < r)) return 0.0f;
    const float falloff = std::clamp(brush.falloff, 0.0f, 1.0f);
    const float inner = 1.0f - falloff;
    const float d = std::max(distance, 0.0f) / r;
    if (d <= inner || falloff <= 0.0f) return 1.0f;
    const float t = std::clamp((d - inner) / falloff, 0.0f, 1.0f);
    return 1.0f - t * t * (3.0f - 2.0f * t);
}

float StampShape::sample(float u, float v) const noexcept {
    if (empty() || !(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f)) return 0.0f;
    const float fx = u * static_cast<float>(size - 1), fz = v * static_cast<float>(size - 1);
    const auto x0 = std::min(static_cast<std::uint32_t>(fx), size - 2), z0 = std::min(static_cast<std::uint32_t>(fz), size - 2);
    const float tx = fx - static_cast<float>(x0), tz = fz - static_cast<float>(z0);
    const auto at = [&](std::uint32_t x, std::uint32_t z) { return values[std::size_t{z} * size + x]; };
    const float a = at(x0, z0) + (at(x0 + 1, z0) - at(x0, z0)) * tx;
    const float b = at(x0, z0 + 1) + (at(x0 + 1, z0 + 1) - at(x0, z0 + 1)) * tx;
    return a + (b - a) * tz;
}

std::string_view stamp_preset_name(StampPreset preset) noexcept {
    switch (preset) {
    case StampPreset::Mountain: return "Mountain";
    case StampPreset::Hill: return "Hill";
    case StampPreset::Crater: return "Crater";
    case StampPreset::Mesa: return "Mesa";
    case StampPreset::Volcano: return "Volcano";
    case StampPreset::Dune: return "Dune";
    }
    return "Stamp";
}

StampShape make_stamp(StampPreset preset, std::uint32_t seed, std::uint32_t size) {
    StampShape out;
    out.size = std::clamp<std::uint32_t>(size, 16, 1024);
    out.values.resize(std::size_t{out.size} * out.size);
    const float inv = 2.0f / static_cast<float>(out.size - 1);
    float peak = 0.0f;
    for (std::uint32_t z = 0; z < out.size; ++z)
        for (std::uint32_t x = 0; x < out.size; ++x) {
            const float h = preset_height(preset, static_cast<float>(x) * inv - 1.0f, static_cast<float>(z) * inv - 1.0f, seed);
            out.values[std::size_t{z} * out.size + x] = h;
            peak = std::max(peak, h);
        }
    if (peak > 1e-6f)
        for (float& v : out.values) v /= peak;
    return out;
}

Result<StampShape> stamp_from_heightmap(const HeightImage& img) {
    if (!img.valid()) return make_error(ErrorCode::InvalidArgument, "stamp image must be at least 2 x 2 samples");
    const std::vector<float> norm = normalized_heightmap(img); // float images: their own min..max
    StampShape out;
    out.size = std::clamp<std::uint32_t>(std::max(img.width, img.height), 2, 512);
    out.values.resize(std::size_t{out.size} * out.size);
    const auto src = [&](std::uint32_t x, std::uint32_t z) { return norm[std::size_t{z} * img.width + x]; };
    for (std::uint32_t z = 0; z < out.size; ++z)
        for (std::uint32_t x = 0; x < out.size; ++x) {
            const float fx = static_cast<float>(x) * static_cast<float>(img.width - 1) / static_cast<float>(out.size - 1);
            const float fz = static_cast<float>(z) * static_cast<float>(img.height - 1) / static_cast<float>(out.size - 1);
            const auto x0 = std::min(static_cast<std::uint32_t>(fx), img.width - 2), z0 = std::min(static_cast<std::uint32_t>(fz), img.height - 2);
            const float tx = fx - static_cast<float>(x0), tz = fz - static_cast<float>(z0);
            const float a = src(x0, z0) + (src(x0 + 1, z0) - src(x0, z0)) * tx;
            const float b = src(x0, z0 + 1) + (src(x0 + 1, z0 + 1) - src(x0, z0 + 1)) * tx;
            out.values[std::size_t{z} * out.size + x] = a + (b - a) * tz;
        }
    return out;
}

SampleRect apply_brush(Heightfield& hf, math::Vec3 size, const Brush& brush, float x, float z, float amount) {
    if (hf.empty() || !std::isfinite(x) || !std::isfinite(z) || !(amount > 0.0f) || !std::isfinite(amount)) return {};
    const float strength = std::clamp(brush.strength, 0.0f, 1.0f);
    if (strength <= 0.0f) return {};
    const float cx = cell_x(hf, size), cz = cell_z(hf, size);
    const float radius = std::clamp(brush.radius, 1e-3f, std::max(size.x, size.z) * 2.0f);
    // Sample coordinates of the centre (sample 0 at -size/2).
    const float sx = (x + size.x * 0.5f) / cx, sz = (z + size.z * 0.5f) / cz;
    const SampleRect area = clamp_rect(hf, {static_cast<std::int32_t>(std::floor(sx - radius / cx)),
                                            static_cast<std::int32_t>(std::floor(sz - radius / cz)),
                                            static_cast<std::int32_t>(std::ceil(sx + radius / cx)),
                                            static_cast<std::int32_t>(std::ceil(sz + radius / cz))});
    if (area.empty()) return {};
    Brush b = brush;
    b.radius = radius;
    // Smoothing reads the unmodified neighbourhood.
    HeightfieldRegion source;
    if (brush.mode == BrushMode::Smooth)
        source = copy_region(hf, {area.x0 - 1, area.z0 - 1, area.x1 + 1, area.z1 + 1});
    const auto original = [&](std::int32_t ix, std::int32_t iz) {
        ix = std::clamp(ix, source.rect.x0, source.rect.x1);
        iz = std::clamp(iz, source.rect.z0, source.rect.z1);
        return source.heights[static_cast<std::size_t>(iz - source.rect.z0) * static_cast<std::size_t>(source.rect.x1 - source.rect.x0 + 1) +
                              static_cast<std::size_t>(ix - source.rect.x0)];
    };
    const float height_scale = size.y > 1e-6f ? 1.0f / size.y : 0.0f;
    const bool foliage_mode = brush.mode == BrushMode::Plant || brush.mode == BrushMode::Clear;
    // Plant and Clear write one density channel: the shared mask or a species' own (ADR-0955).
    std::vector<std::uint8_t>* density_mask = nullptr;
    if (foliage_mode) {
        if (brush.channel > kFoliageChannels) return {};
        if (brush.mode == BrushMode::Plant && !hf.has_foliage_mask(brush.channel)) return {}; // already full everywhere
        hf.ensure_foliage_mask(brush.channel);
        density_mask = hf.foliage_mask(brush.channel);
    }
    if (brush.mode == BrushMode::Fill && !hf.has_holes()) return {}; // nothing to fill
    if (brush.mode == BrushMode::Stamp && (!brush.stamp || brush.stamp->empty() || !std::isfinite(brush.stamp_height))) return {};
    const float rot = std::isfinite(brush.rotation) ? brush.rotation * std::numbers::pi_v<float> / 180.0f : 0.0f;
    const float rc = std::cos(rot), rs = std::sin(rot);
    if (brush.mode == BrushMode::Hole) hf.ensure_hole_mask();
    if (brush.mode == BrushMode::Erode) {
        const HeightfieldRegion before = copy_region(hf, area);
        erode_area(hf, size, b, area, sx, sz, cx, cz, strength, amount);
        SampleRect changed;
        std::size_t k = 0;
        for (std::int32_t iz = area.z0; iz <= area.z1; ++iz)
            for (std::int32_t ix = area.x0; ix <= area.x1; ++ix, ++k)
                if (hf.heights[hf.index(static_cast<std::uint32_t>(ix), static_cast<std::uint32_t>(iz))] != before.heights[k])
                    changed.merge({ix, iz, ix, iz});
        if (!changed.empty()) hf.touch(changed.x0, changed.z0, changed.x1, changed.z1);
        return changed;
    }
    if (brush.mode == BrushMode::Paint) return paint_area(hf, b, sx, sz, cx, cz, strength, amount);
    const float noise_scale = std::isfinite(brush.scale) ? std::max(brush.scale, 0.05f) : 8.0f;
    const float step = std::isfinite(brush.step) && brush.step > 1e-3f ? brush.step * height_scale : 0.0f;
    SampleRect changed;
    for (std::int32_t iz = area.z0; iz <= area.z1; ++iz)
        for (std::int32_t ix = area.x0; ix <= area.x1; ++ix) {
            const float dx = (static_cast<float>(ix) - sx) * cx, dz = (static_cast<float>(iz) - sz) * cz;
            const float w = brush_weight(b, std::sqrt(dx * dx + dz * dz));
            if (w <= 0.0f) continue;
            const std::size_t i = hf.index(static_cast<std::uint32_t>(ix), static_cast<std::uint32_t>(iz));
            bool did = false;
            switch (brush.mode) {
            case BrushMode::Raise:
            case BrushMode::Lower: {
                const float sign = brush.mode == BrushMode::Raise ? 1.0f : -1.0f;
                const float h = std::clamp(hf.heights[i] + sign * strength * amount * w * radius * 0.5f * height_scale, 0.0f, 1.0f);
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Smooth: {
                float sum = 0.0f;
                for (std::int32_t oz = -1; oz <= 1; ++oz)
                    for (std::int32_t ox = -1; ox <= 1; ++ox) sum += original(ix + ox, iz + oz);
                const float k = std::clamp(strength * amount * w * 8.0f, 0.0f, 1.0f);
                const float h = hf.heights[i] + (sum / 9.0f - hf.heights[i]) * k;
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Flatten: {
                const float k = std::clamp(strength * amount * w * 4.0f, 0.0f, 1.0f);
                const float h = hf.heights[i] + (std::clamp(brush.target, 0.0f, 1.0f) - hf.heights[i]) * k;
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Paint: break; // paint_area()
            case BrushMode::Plant:
            case BrushMode::Clear: {
                // Like Paint: a full-strength dab moves most of the way; at least one step.
                const float k = std::clamp(strength * amount * w * 4.0f, 0.0f, 1.0f);
                std::uint8_t& cell = (*density_mask)[i];
                const float cur = static_cast<float>(cell);
                const float goal = brush.mode == BrushMode::Plant ? 255.0f : 0.0f;
                float next = cur + (goal - cur) * k;
                if (k > 0.0f && std::lround(next) == std::lround(cur) && cur != goal) next = cur + (goal > cur ? 1.0f : -1.0f);
                const auto v = static_cast<std::uint8_t>(std::clamp(std::lround(next), 0l, 255l));
                did = v != cell;
                cell = v;
                break;
            }
            case BrushMode::Noise: {
                // Four octaves of value noise at terrain-local position: repeated dabs build the
                // same pattern instead of fuzz.
                const float px = static_cast<float>(ix) * cx / noise_scale, pz = static_cast<float>(iz) * cz / noise_scale;
                float n = 0, amp = 1, freq = 1, norm = 0;
                for (int o = 0; o < 4; ++o) {
                    n += value_noise(px * freq, pz * freq, brush.seed + static_cast<std::uint32_t>(o) * 101u) * amp;
                    norm += amp;
                    amp *= 0.5f;
                    freq *= 2.0f;
                }
                n /= norm;
                const float h = std::clamp(hf.heights[i] + n * strength * amount * w * noise_scale * 0.5f * height_scale, 0.0f, 1.0f);
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Terrace: {
                if (step <= 0) break;
                // Flat treads with a short riser in the top fifth of each step.
                const float t = hf.heights[i] / step;
                const float base = std::floor(t), f = t - base;
                const float goal = std::clamp((base + std::clamp((f - 0.8f) / 0.2f, 0.0f, 1.0f)) * step, 0.0f, 1.0f);
                const float k = std::clamp(strength * amount * w * 4.0f, 0.0f, 1.0f);
                const float h = hf.heights[i] + (goal - hf.heights[i]) * k;
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Stamp: {
                // Turn the sample into the stamp's frame, then add its height. Not scaled by
                // `amount`: one dab places the whole shape, whatever the frame time.
                const float lx = (dx * rc + dz * rs) / radius, lz = (-dx * rs + dz * rc) / radius;
                const float v = brush.stamp->sample(lx * 0.5f + 0.5f, lz * 0.5f + 0.5f);
                if (v == 0.0f) break;
                const float h = std::clamp(hf.heights[i] + v * brush.stamp_height * strength * w * height_scale, 0.0f, 1.0f);
                did = h != hf.heights[i];
                hf.heights[i] = h;
                break;
            }
            case BrushMode::Erode: break; // handled above
            case BrushMode::Hole:
            case BrushMode::Fill: {
                // Binary: the inner half of the brush's weight cuts or closes.
                if (w < 0.5f) break;
                const std::uint8_t v = brush.mode == BrushMode::Hole ? 1u : 0u;
                did = hf.holes[i] != v;
                hf.holes[i] = v;
                break;
            }
            }
            if (did) changed.merge({ix, iz, ix, iz});
        }
    if (!changed.empty()) hf.touch(changed.x0, changed.z0, changed.x1, changed.z1);
    return changed;
}

HeightfieldRegion copy_region(const Heightfield& hf, SampleRect rect) {
    HeightfieldRegion out;
    if (hf.empty()) return out;
    out.rect = clamp_rect(hf, rect);
    if (out.rect.empty()) return out;
    out.heights.reserve(out.rect.count());
    out.splat_scale = hf.splat_scale;
    const bool mask = hf.has_foliage_mask(), holes = hf.has_holes();
    if (mask) out.foliage.reserve(out.rect.count());
    if (holes) out.holes.reserve(out.rect.count());
    for (std::int32_t z = out.rect.z0; z <= out.rect.z1; ++z)
        for (std::int32_t x = out.rect.x0; x <= out.rect.x1; ++x) {
            const std::size_t i = hf.index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z));
            out.heights.push_back(hf.heights[i]);
            if (mask) out.foliage.push_back(hf.foliage[i]);
            if (holes) out.holes.push_back(hf.holes[i]);
        }
    // Splat groups over the splat samples of the rect (ADR-1289).
    const SampleRect sr = splat_rect(hf, out.rect);
    for (std::uint32_t g = 0; g < kSplatGroups; ++g) {
        if (g > 0 && !hf.has_splat_group(g)) continue;
        std::vector<std::uint32_t>& dst = g == 0 ? out.splat : out.splat_extra[g - 1];
        dst.reserve(sr.count());
        for (std::int32_t z = sr.z0; z <= sr.z1; ++z)
            for (std::int32_t x = sr.x0; x <= sr.x1; ++x)
                dst.push_back(hf.splat_word(g, hf.splat_index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))));
    }
    for (std::uint32_t c = 1; c <= kFoliageChannels; ++c) {
        if (!hf.has_foliage_mask(c)) continue;
        const std::vector<std::uint8_t>& src = hf.foliage_channels[c - 1];
        std::vector<std::uint8_t>& dst = out.foliage_channels[c - 1];
        dst.reserve(out.rect.count());
        for (std::int32_t z = out.rect.z0; z <= out.rect.z1; ++z)
            for (std::int32_t x = out.rect.x0; x <= out.rect.x1; ++x)
                dst.push_back(src[hf.index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))]);
    }
    return out;
}

void paste_region(Heightfield& hf, const HeightfieldRegion& region) {
    const SampleRect r = region.rect;
    if (hf.empty() || r.empty() || r.x0 < 0 || r.z0 < 0 || r.x1 >= static_cast<std::int32_t>(hf.resolution) ||
        r.z1 >= static_cast<std::int32_t>(hf.resolution) || region.heights.size() != r.count())
        return;
    if (region.splat_scale != hf.splat_scale) {
        // Only a whole-field region (undo of a splat detail change, ADR-1289) brings its scale.
        const auto last = static_cast<std::int32_t>(hf.resolution) - 1;
        if (r.x0 != 0 || r.z0 != 0 || r.x1 != last || r.z1 != last || !valid_splat_scale(hf.resolution, region.splat_scale)) return;
        const std::size_t n = static_cast<std::size_t>(region.splat_scale) * (hf.resolution - 1) + 1;
        if (region.splat.size() != n * n) return;
        hf.splat_scale = region.splat_scale;
        hf.splat.assign(n * n, 255u);
        for (auto& g : hf.splat_extra) g.clear();
    }
    if (!hf.has_splat_group(0)) return;
    const SampleRect sr = splat_rect(hf, r);
    if (region.splat.size() != sr.count()) return;
    // A region without a mask was copied before the first foliage stroke: full density.
    const bool mask = region.foliage.size() == r.count();
    if (mask || hf.has_foliage_mask()) hf.ensure_foliage_mask();
    // Likewise a region without holes was copied before the first cut: solid.
    const bool holes = region.holes.size() == r.count();
    if (holes) hf.ensure_hole_mask();
    std::size_t k = 0;
    for (std::int32_t z = r.z0; z <= r.z1; ++z)
        for (std::int32_t x = r.x0; x <= r.x1; ++x, ++k) {
            const std::size_t i = hf.index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z));
            hf.heights[i] = std::clamp(region.heights[k], 0.0f, 1.0f);
            if (hf.has_foliage_mask()) hf.foliage[i] = mask ? region.foliage[k] : 255u;
            if (hf.has_holes()) hf.holes[i] = holes ? region.holes[k] : 0u;
        }
    for (std::uint32_t g = 0; g < kSplatGroups; ++g) {
        const std::vector<std::uint32_t>& src = g == 0 ? region.splat : region.splat_extra[g - 1];
        const bool has = src.size() == sr.count();
        if (g > 0 && !has && !hf.has_splat_group(g)) continue;
        std::vector<std::uint32_t>& dst = g == 0 ? hf.splat : hf.splat_extra[g - 1];
        if (dst.size() != hf.splat_count()) dst.assign(hf.splat_count(), 0u);
        std::size_t j = 0;
        for (std::int32_t z = sr.z0; z <= sr.z1; ++z)
            for (std::int32_t x = sr.x0; x <= sr.x1; ++x, ++j)
                dst[hf.splat_index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))] = has ? src[j] : 0u;
    }
    // Species channels follow the shared mask's rule: a channel the region lacks was copied before
    // its first stroke, so it reads back as full density (ADR-0955).
    for (std::uint32_t c = 1; c <= kFoliageChannels; ++c) {
        const std::vector<std::uint8_t>& src = region.foliage_channels[c - 1];
        const bool has = src.size() == r.count();
        if (!has && !hf.has_foliage_mask(c)) continue;
        hf.ensure_foliage_mask(c);
        std::vector<std::uint8_t>& dst = hf.foliage_channels[c - 1];
        std::size_t j = 0;
        for (std::int32_t z = r.z0; z <= r.z1; ++z)
            for (std::int32_t x = r.x0; x <= r.x1; ++x, ++j)
                dst[hf.index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))] = has ? src[j] : 255u;
    }
    hf.touch(r.x0, r.z0, r.x1, r.z1);
}

std::optional<math::Vec3> raycast_local(const Heightfield& hf, math::Vec3 size, math::Vec3 origin, math::Vec3 direction,
                                        float max_distance) noexcept {
    if (hf.empty() || !(max_distance > 0.0f)) return std::nullopt;
    const float len = math::length(direction);
    if (!(len > 1e-8f)) return std::nullopt;
    const math::Vec3 d = direction * (1.0f / len);
    // Clip to the terrain's bounding box.
    const math::Vec3 lo{-size.x * 0.5f, -1e-3f, -size.z * 0.5f}, hi{size.x * 0.5f, size.y + 1e-3f, size.z * 0.5f};
    float t0 = 0.0f, t1 = max_distance;
    const float o[3] = {origin.x, origin.y, origin.z}, dv[3] = {d.x, d.y, d.z};
    const float mn[3] = {lo.x, lo.y, lo.z}, mx[3] = {hi.x, hi.y, hi.z};
    for (int a = 0; a < 3; ++a) {
        if (std::abs(dv[a]) < 1e-9f) {
            if (o[a] < mn[a] || o[a] > mx[a]) return std::nullopt;
            continue;
        }
        float ta = (mn[a] - o[a]) / dv[a], tb = (mx[a] - o[a]) / dv[a];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
        if (t0 > t1) return std::nullopt;
    }
    const auto above = [&](float t) -> std::optional<float> {
        const math::Vec3 p = origin + d * t;
        const auto h = local_height(hf, size, std::clamp(p.x, lo.x, hi.x), std::clamp(p.z, lo.z, hi.z));
        if (!h) return std::nullopt;
        return p.y - *h;
    };
    const auto in_hole = [&](float t) {
        const math::Vec3 p = origin + d * t;
        return local_hole(hf, size, std::clamp(p.x, lo.x, hi.x), std::clamp(p.z, lo.z, hi.z));
    };
    const bool holes = hf.has_holes();
    // March at half a cell, then bisect the bracketing step.
    const float step = std::max(0.5f * std::min(cell_x(hf, size), cell_z(hf, size)), 1e-4f);
    auto prev = above(t0);
    if (!prev) return std::nullopt;
    if (*prev <= 0.0f && !(holes && in_hole(t0))) return origin + d * t0; // starts below the surface (or on it)
    // Below the surface after falling through a hole: only a crossing from above counts again.
    bool was_above = *prev > 0.0f;
    float tp = t0;
    for (int guard = 0; guard < 1 << 20; ++guard) {
        const float t = std::min(tp + step, t1);
        const auto cur = above(t);
        if (!cur) return std::nullopt;
        if (*cur <= 0.0f && !was_above) {
            if (t >= t1) break;
            tp = t;
            continue;
        }
        was_above = *cur > 0.0f;
        if (*cur <= 0.0f) {
            float a = tp, b = t;
            for (int i = 0; i < 24; ++i) {
                const float m = 0.5f * (a + b);
                const auto v = above(m);
                if (v && *v > 0.0f) a = m;
                else b = m;
            }
            if (holes && in_hole(b)) { // fell through a hole: keep going below the surface
                was_above = false;
                if (t >= t1) break;
                tp = t;
                continue;
            }
            return origin + d * b;
        }
        if (t >= t1) break;
        tp = t;
    }
    return std::nullopt;
}

std::optional<TerrainHit> raycast(scene::Scene& scene, scene::Entity entity, math::Vec3 origin, math::Vec3 direction,
                                  float max_distance) {
    auto& world = scene.world();
    const auto* rt = world.get<TerrainRuntime>(entity);
    const auto* wt = world.get<scene::WorldTransform>(entity);
    if (!rt || !rt->data || !wt) return std::nullopt;
    const float len = math::length(direction);
    if (!(len > 1e-8f)) return std::nullopt;
    const math::Mat4 m = rigid_matrix(wt->matrix);
    const math::Mat4 inv = math::inverse(m);
    const math::Vec3 lo = inv.transform_point(origin);
    const math::Vec3 ld = (inv * math::Vec4(direction * (1.0f / len), 0.0f)).xyz();
    const auto p = raycast_local(*rt->data, rt->built_size, lo, ld, max_distance);
    if (!p) return std::nullopt;
    TerrainHit hit;
    hit.entity = entity;
    hit.local = *p;
    hit.point = m.transform_point(*p);
    hit.distance = math::length(hit.point - origin);
    // Normal from the nearest sample's central differences.
    const Heightfield& hf = *rt->data;
    const auto last = static_cast<float>(hf.resolution - 1);
    const auto sx = static_cast<std::int32_t>(std::lround((p->x / rt->built_size.x + 0.5f) * last));
    const auto sz = static_cast<std::int32_t>(std::lround((p->z / rt->built_size.z + 0.5f) * last));
    hit.normal = math::normalize((m * math::Vec4(sample_normal(hf, rt->built_size, sx, sz), 0.0f)).xyz());
    return hit;
}

std::optional<TerrainHit> raycast(scene::Scene& scene, math::Vec3 origin, math::Vec3 direction, float max_distance) {
    std::vector<scene::Entity> terrains;
    scene.world().each<TerrainComponent>([&](scene::Entity e, TerrainComponent&) { terrains.push_back(e); });
    std::optional<TerrainHit> best;
    for (const scene::Entity e : terrains)
        if (auto h = raycast(scene, e, origin, direction, max_distance); h && (!best || h->distance < best->distance)) best = h;
    return best;
}

std::optional<TerrainSample> sample_at(scene::Scene& scene, scene::Entity entity, float x, float z) {
    const auto h = height_at(scene, entity, x, z);
    if (!h) return std::nullopt;
    auto& world = scene.world();
    const auto* rt = world.get<TerrainRuntime>(entity);
    const auto* wt = world.get<scene::WorldTransform>(entity);
    const Heightfield& hf = *rt->data;
    const math::Vec3 size = rt->built_size;
    const math::Mat4 m = rigid_matrix(wt->matrix);
    const math::Vec3 local = math::inverse(m).transform_point({x, *h, z});
    TerrainSample out;
    out.entity = entity;
    out.height = *h;
    const float u = local.x / size.x + 0.5f, v = local.z / size.z + 0.5f;
    out.layer_weights = hf.layer_weights(u, v);
    out.weights = {out.layer_weights[0], out.layer_weights[1], out.layer_weights[2], out.layer_weights[3]};
    const math::Vec3 n = local_normal(hf, size, local.x, local.z);
    out.normal = math::normalize((m * math::Vec4(n, 0.0f)).xyz());
    return out;
}

std::optional<TerrainSample> sample_at(scene::Scene& scene, float x, float z) {
    std::vector<scene::Entity> terrains;
    scene.world().each<TerrainComponent>([&](scene::Entity e, TerrainComponent&) { terrains.push_back(e); });
    for (const scene::Entity e : terrains)
        if (auto s = sample_at(scene, e, x, z)) return s;
    return std::nullopt;
}

} // namespace gamut::terrain
