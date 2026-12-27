// SPDX-License-Identifier: Apache-2.0
// Terrain data: the .vterrain format, sampling, generation and auto painting.
#include "gamut/terrain/terrain.hpp"

#include "gamut/core/fs.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>

namespace gamut::terrain {

namespace {

constexpr char kMagic[4] = {'V', 'T', 'R', 'N'};
constexpr std::size_t kHeaderBytes = 16;

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
std::uint16_t get_u16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
std::uint32_t get_u32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[3]} << 24);
}
std::uint64_t get_u64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

Error bad(std::string_view what) { return make_error(ErrorCode::ParseError, std::format("terrain: {}", what)); }

// Integer lattice hash -> [0, 1).
float lattice(std::uint64_t seed, std::int64_t x, std::int64_t z) {
    std::uint64_t h = seed ^ (static_cast<std::uint64_t>(x) * 0x9E3779B97F4A7C15ull) ^ (static_cast<std::uint64_t>(z) * 0xC2B2AE3D27D4EB4Full);
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31;
    return static_cast<float>(h >> 40) / static_cast<float>(1u << 24);
}

float value_noise(std::uint64_t seed, float x, float z) {
    const float fx = std::floor(x), fz = std::floor(z);
    const auto ix = static_cast<std::int64_t>(fx), iz = static_cast<std::int64_t>(fz);
    float tx = x - fx, tz = z - fz;
    tx = tx * tx * tx * (tx * (tx * 6 - 15) + 10); // quintic fade
    tz = tz * tz * tz * (tz * (tz * 6 - 15) + 10);
    const float a = lattice(seed, ix, iz), b = lattice(seed, ix + 1, iz);
    const float c = lattice(seed, ix, iz + 1), d = lattice(seed, ix + 1, iz + 1);
    return std::lerp(std::lerp(a, b, tx), std::lerp(c, d, tx), tz);
}

float smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) return x < e0 ? 0.0f : 1.0f;
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

} // namespace

bool valid_resolution(std::uint32_t r) noexcept {
    if (r < kMinResolution || r > kMaxResolution) return false;
    const std::uint32_t q = r - 1;
    return (q & (q - 1)) == 0;
}

bool valid_splat_scale(std::uint32_t resolution, std::uint32_t scale) noexcept {
    if (scale != 1 && scale != 2 && scale != kMaxSplatScale) return false;
    return valid_resolution(resolution) && std::uint64_t{resolution - 1} * scale + 1 <= kMaxResolution;
}

float Heightfield::height(std::int32_t x, std::int32_t z) const noexcept {
    if (resolution == 0) return 0.0f;
    const auto last = static_cast<std::int32_t>(resolution) - 1;
    x = std::clamp(x, 0, last);
    z = std::clamp(z, 0, last);
    return heights[index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))];
}

float Heightfield::sample(float u, float v) const noexcept {
    if (resolution == 0) return 0.0f;
    const auto last = static_cast<float>(resolution - 1);
    const float x = std::clamp(u, 0.0f, 1.0f) * last, z = std::clamp(v, 0.0f, 1.0f) * last;
    const auto x0 = static_cast<std::int32_t>(std::floor(x)), z0 = static_cast<std::int32_t>(std::floor(z));
    const float tx = x - static_cast<float>(x0), tz = z - static_cast<float>(z0);
    return std::lerp(std::lerp(height(x0, z0), height(x0 + 1, z0), tx), std::lerp(height(x0, z0 + 1), height(x0 + 1, z0 + 1), tx), tz);
}

bool Heightfield::has_splat_group(std::uint32_t group) const noexcept {
    if (group == 0) return !splat.empty() && splat.size() == splat_count();
    return group < kSplatGroups && !splat_extra[group - 1].empty() && splat_extra[group - 1].size() == splat_count();
}

std::uint32_t Heightfield::splat_groups() const noexcept {
    for (std::uint32_t g = kSplatGroups - 1; g >= 1; --g)
        if (has_splat_group(g)) return g + 1;
    return 1;
}

std::uint32_t Heightfield::splat_word(std::uint32_t group, std::size_t i) const noexcept {
    if (group == 0) return i < splat.size() ? splat[i] : 255u;
    return has_splat_group(group) && i < splat_count() ? splat_extra[group - 1][i] : 0u;
}

LayerWeights Heightfield::sample_weights(std::size_t i) const noexcept {
    std::array<std::uint32_t, kSplatGroups> words{};
    for (std::uint32_t g = 0; g < kSplatGroups; ++g) words[g] = splat_word(g, i);
    return unpack_layer_weights(words);
}

bool Heightfield::set_sample_weights(std::size_t i, const LayerWeights& w) {
    const std::size_t n = splat_count();
    if (i >= n || splat.size() != n) return false;
    const std::array<std::uint32_t, kSplatGroups> words = pack_layer_weights(w);
    bool changed = splat[i] != words[0];
    splat[i] = words[0];
    for (std::uint32_t g = 1; g < kSplatGroups; ++g) {
        if (!has_splat_group(g)) {
            if (words[g] == 0) continue;
            splat_extra[g - 1].assign(n, 0u);
        }
        std::uint32_t& cell = splat_extra[g - 1][i];
        changed |= cell != words[g];
        cell = words[g];
    }
    return changed;
}

namespace {
// Weight of one layer at sample i as a fraction of all layers (layer 0 when nothing is painted).
float corner_weight(const Heightfield& hf, std::size_t i, std::uint32_t layer) noexcept {
    std::uint32_t sum = 0, mine = 0;
    const std::uint32_t groups = hf.splat_groups();
    for (std::uint32_t g = 0; g < groups; ++g) {
        const std::uint32_t word = hf.splat_word(g, i);
        for (std::uint32_t c = 0; c < kLayerCount; ++c) {
            const std::uint32_t b = (word >> (8 * c)) & 0xFFu;
            sum += b;
            if (g * kLayerCount + c == layer) mine = b;
        }
    }
    if (sum == 0) return layer == 0 ? 1.0f : 0.0f;
    return static_cast<float>(mine) / static_cast<float>(sum);
}
} // namespace

float Heightfield::layer_weight(float u, float v, std::uint32_t layer) const noexcept {
    if (resolution == 0 || layer >= kMaxLayers || !std::isfinite(u) || !std::isfinite(v)) return layer == 0 ? 1.0f : 0.0f;
    const auto last = static_cast<float>(splat_resolution() - 1);
    const float x = std::clamp(u, 0.0f, 1.0f) * last, z = std::clamp(v, 0.0f, 1.0f) * last;
    const auto lim = static_cast<std::int32_t>(splat_resolution()) - 1;
    const auto x0 = std::min(static_cast<std::int32_t>(std::floor(x)), lim), z0 = std::min(static_cast<std::int32_t>(std::floor(z)), lim);
    const auto x1 = std::min(x0 + 1, lim), z1 = std::min(z0 + 1, lim);
    const float tx = x - static_cast<float>(x0), tz = z - static_cast<float>(z0);
    const auto w = [&](std::int32_t sx, std::int32_t sz) {
        return corner_weight(*this, splat_index(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sz)), layer);
    };
    return std::lerp(std::lerp(w(x0, z0), w(x1, z0), tx), std::lerp(w(x0, z1), w(x1, z1), tx), tz);
}

LayerWeights Heightfield::layer_weights(float u, float v) const noexcept {
    LayerWeights out{};
    if (resolution == 0 || !std::isfinite(u) || !std::isfinite(v)) {
        out[0] = 1.0f;
        return out;
    }
    const auto last = static_cast<float>(splat_resolution() - 1);
    const float x = std::clamp(u, 0.0f, 1.0f) * last, z = std::clamp(v, 0.0f, 1.0f) * last;
    const auto lim = static_cast<std::int32_t>(splat_resolution()) - 1;
    const auto x0 = std::min(static_cast<std::int32_t>(std::floor(x)), lim), z0 = std::min(static_cast<std::int32_t>(std::floor(z)), lim);
    const auto x1 = std::min(x0 + 1, lim), z1 = std::min(z0 + 1, lim);
    const float tx = x - static_cast<float>(x0), tz = z - static_cast<float>(z0);
    const auto at = [&](std::int32_t sx, std::int32_t sz) {
        return sample_weights(splat_index(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sz)));
    };
    const LayerWeights a = at(x0, z0), b = at(x1, z0), c = at(x0, z1), d = at(x1, z1);
    for (std::uint32_t l = 0; l < kMaxLayers; ++l) out[l] = std::lerp(std::lerp(a[l], b[l], tx), std::lerp(c[l], d[l], tx), tz);
    return out;
}

math::Vec4 Heightfield::weights(float u, float v) const noexcept {
    if (resolution == 0) return {1, 0, 0, 0};
    if (splat_groups() > 1) {
        const LayerWeights w = layer_weights(u, v);
        return {w[0], w[1], w[2], w[3]};
    }
    const auto last = static_cast<float>(splat_resolution() - 1);
    const float x = std::clamp(u, 0.0f, 1.0f) * last, z = std::clamp(v, 0.0f, 1.0f) * last;
    const auto lim = static_cast<std::int32_t>(splat_resolution()) - 1;
    const auto x0 = std::min(static_cast<std::int32_t>(std::floor(x)), lim), z0 = std::min(static_cast<std::int32_t>(std::floor(z)), lim);
    const auto x1 = std::min(x0 + 1, lim), z1 = std::min(z0 + 1, lim);
    const float tx = x - static_cast<float>(x0), tz = z - static_cast<float>(z0);
    auto w = [&](std::int32_t sx, std::int32_t sz) {
        return unpack_weights(splat_word(0, splat_index(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sz))));
    };
    const math::Vec4 a = w(x0, z0), b = w(x1, z0), c = w(x0, z1), d = w(x1, z1);
    math::Vec4 r{};
    for (int i = 0; i < 4; ++i) r[i] = std::lerp(std::lerp(a[i], b[i], tx), std::lerp(c[i], d[i], tx), tz);
    const float sum = r.x + r.y + r.z + r.w;
    return sum > 1e-6f ? r * (1.0f / sum) : math::Vec4{1, 0, 0, 0};
}

std::vector<std::uint8_t>* Heightfield::foliage_mask(std::uint32_t channel) noexcept {
    if (channel == 0) return &foliage;
    return channel <= kFoliageChannels ? &foliage_channels[channel - 1] : nullptr;
}

const std::vector<std::uint8_t>* Heightfield::foliage_mask(std::uint32_t channel) const noexcept {
    if (channel == 0) return &foliage;
    return channel <= kFoliageChannels ? &foliage_channels[channel - 1] : nullptr;
}

bool Heightfield::has_foliage_mask(std::uint32_t channel) const noexcept {
    const auto* m = foliage_mask(channel);
    return m && !m->empty() && m->size() == heights.size();
}

float Heightfield::foliage_density(float u, float v) const noexcept { return foliage_density(u, v, 0); }

float Heightfield::foliage_density(float u, float v, std::uint32_t channel) const noexcept {
    if (resolution == 0 || !has_foliage_mask(channel)) return 1.0f;
    const std::vector<std::uint8_t>& mask = *foliage_mask(channel);
    const auto last = static_cast<float>(resolution - 1);
    const float x = std::clamp(u, 0.0f, 1.0f) * last, z = std::clamp(v, 0.0f, 1.0f) * last;
    const auto lim = static_cast<std::int32_t>(resolution) - 1;
    const auto x0 = std::min(static_cast<std::int32_t>(std::floor(x)), lim), z0 = std::min(static_cast<std::int32_t>(std::floor(z)), lim);
    const auto x1 = std::min(x0 + 1, lim), z1 = std::min(z0 + 1, lim);
    const float tx = x - static_cast<float>(x0), tz = z - static_cast<float>(z0);
    auto d = [&](std::int32_t sx, std::int32_t sz) {
        return static_cast<float>(mask[index(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sz))]) / 255.0f;
    };
    return std::lerp(std::lerp(d(x0, z0), d(x1, z0), tx), std::lerp(d(x0, z1), d(x1, z1), tx), tz);
}

void Heightfield::ensure_foliage_mask() { ensure_foliage_mask(0); }

void Heightfield::ensure_foliage_mask(std::uint32_t channel) {
    auto* m = foliage_mask(channel);
    if (m && !has_foliage_mask(channel)) m->assign(heights.size(), 255u);
}

bool Heightfield::hole(std::int32_t x, std::int32_t z) const noexcept {
    if (!has_holes() || x < 0 || z < 0 || x >= static_cast<std::int32_t>(resolution) || z >= static_cast<std::int32_t>(resolution))
        return false;
    return holes[index(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))] != 0;
}

bool Heightfield::hole_at(float gx, float gz) const noexcept {
    if (!has_holes() || resolution < 2 || !std::isfinite(gx) || !std::isfinite(gz)) return false;
    const auto lim = static_cast<std::int32_t>(resolution) - 2;
    const auto x0 = std::clamp(static_cast<std::int32_t>(std::floor(gx)), 0, lim);
    const auto z0 = std::clamp(static_cast<std::int32_t>(std::floor(gz)), 0, lim);
    const float tx = gx - static_cast<float>(x0), tz = gz - static_cast<float>(z0);
    if (hole(x0, z0) || hole(x0 + 1, z0 + 1)) return true; // the shared diagonal
    return tx >= tz ? hole(x0 + 1, z0) : hole(x0, z0 + 1);
}

void Heightfield::ensure_hole_mask() {
    if (!has_holes()) holes.assign(heights.size(), 0u);
}

void Heightfield::touch(std::int32_t x0, std::int32_t z0, std::int32_t x1, std::int32_t z1) noexcept {
    ++revision;
    const std::uint32_t cps = chunks_per_side();
    if (cps == 0) return;
    if (chunk_revisions.size() != static_cast<std::size_t>(cps) * cps) chunk_revisions.assign(static_cast<std::size_t>(cps) * cps, 0);
    if (x1 < x0) std::swap(x0, x1);
    if (z1 < z0) std::swap(z0, z1);
    // Normals read one sample further; border samples belong to both neighbouring chunks.
    const auto q = static_cast<std::int32_t>(kChunkQuads), last = static_cast<std::int32_t>(cps) - 1;
    const auto chunk_lo = [&](std::int32_t s) { return std::clamp((s - 2) / q, 0, last); };
    const auto chunk_hi = [&](std::int32_t s) { return std::clamp((s + 1) / q, 0, last); };
    const std::int32_t cx0 = chunk_lo(std::max(x0, 0)), cx1 = chunk_hi(x1), cz0 = chunk_lo(std::max(z0, 0)), cz1 = chunk_hi(z1);
    if (x1 < 0 || z1 < 0) return;
    for (std::int32_t cz = cz0; cz <= cz1; ++cz)
        for (std::int32_t cx = cx0; cx <= cx1; ++cx)
            chunk_revisions[static_cast<std::size_t>(cz) * cps + static_cast<std::size_t>(cx)] = revision;
}

void Heightfield::touch_all() noexcept {
    if (resolution == 0) return;
    touch(0, 0, static_cast<std::int32_t>(resolution) - 1, static_cast<std::int32_t>(resolution) - 1);
}

std::uint32_t pack_weights(math::Vec4 w) noexcept {
    for (int i = 0; i < 4; ++i) w[i] = std::isfinite(w[i]) ? std::max(0.0f, w[i]) : 0.0f;
    const float sum = w.x + w.y + w.z + w.w;
    if (sum <= 1e-6f) return 255u;
    std::uint32_t out = 0;
    int bytes[4];
    int total = 0;
    for (int i = 0; i < 4; ++i) {
        bytes[i] = static_cast<int>(std::lround(w[i] / sum * 255.0f));
        total += bytes[i];
    }
    // Keep the sum at exactly 255 so weights round-trip: fix the largest channel.
    int largest = 0;
    for (int i = 1; i < 4; ++i)
        if (bytes[i] > bytes[largest]) largest = i;
    bytes[largest] = std::clamp(bytes[largest] + (255 - total), 0, 255);
    for (int i = 0; i < 4; ++i) out |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
    return out;
}

math::Vec4 unpack_weights(std::uint32_t p) noexcept {
    math::Vec4 w{static_cast<float>(p & 0xFF), static_cast<float>((p >> 8) & 0xFF), static_cast<float>((p >> 16) & 0xFF),
                 static_cast<float>(p >> 24)};
    const float sum = w.x + w.y + w.z + w.w;
    return sum > 0 ? w * (1.0f / sum) : math::Vec4{1, 0, 0, 0};
}

std::array<std::uint32_t, kSplatGroups> pack_layer_weights(const LayerWeights& in) noexcept {
    LayerWeights w{};
    float sum = 0.0f;
    for (std::uint32_t i = 0; i < kMaxLayers; ++i) {
        w[i] = std::isfinite(in[i]) ? std::max(0.0f, in[i]) : 0.0f;
        sum += w[i];
    }
    std::array<std::uint32_t, kSplatGroups> out{};
    if (!(sum > 1e-6f) || !std::isfinite(sum)) {
        out[0] = 255u;
        return out;
    }
    std::array<int, kMaxLayers> bytes{};
    int total = 0;
    std::uint32_t largest = 0;
    for (std::uint32_t i = 0; i < kMaxLayers; ++i) {
        bytes[i] = static_cast<int>(std::lround(w[i] / sum * 255.0f));
        total += bytes[i];
        if (bytes[i] > bytes[largest]) largest = i;
    }
    // Keep the sum at exactly 255 (the same rule as pack_weights): fix the largest layer.
    bytes[largest] = std::clamp(bytes[largest] + (255 - total), 0, 255);
    for (std::uint32_t i = 0; i < kMaxLayers; ++i)
        out[i / kLayerCount] |= static_cast<std::uint32_t>(bytes[i]) << (8 * (i % kLayerCount));
    return out;
}

LayerWeights unpack_layer_weights(const std::array<std::uint32_t, kSplatGroups>& words) noexcept {
    LayerWeights w{};
    float sum = 0.0f;
    for (std::uint32_t i = 0; i < kMaxLayers; ++i) {
        w[i] = static_cast<float>((words[i / kLayerCount] >> (8 * (i % kLayerCount))) & 0xFFu);
        sum += w[i];
    }
    if (sum <= 0.0f) {
        w = {};
        w[0] = 1.0f;
        return w;
    }
    for (float& x : w) x /= sum;
    return w;
}

Status set_splat_scale(Heightfield& hf, std::uint32_t scale) {
    if (!valid_splat_scale(hf.resolution, scale))
        return make_error(ErrorCode::InvalidArgument,
                          std::format("terrain: splat scale {} is not 1, 2 or 4 within {} samples for resolution {}", scale, kMaxResolution,
                                      hf.resolution));
    if (scale == hf.splat_scale && hf.has_splat_group(0)) return {};
    Heightfield next;
    next.resolution = hf.resolution;
    next.splat_scale = scale;
    const std::uint32_t side = next.splat_resolution();
    next.splat.assign(next.splat_count(), 255u);
    const bool had = hf.has_splat_group(0);
    const auto last = static_cast<float>(side - 1);
    for (std::uint32_t z = 0; z < side; ++z)
        for (std::uint32_t x = 0; x < side; ++x) {
            if (!had) break;
            // Bilinear over the old grid; shared samples land exactly on old samples.
            const LayerWeights w = hf.layer_weights(static_cast<float>(x) / last, static_cast<float>(z) / last);
            next.set_sample_weights(next.splat_index(x, z), w);
        }
    hf.splat = std::move(next.splat);
    hf.splat_extra = std::move(next.splat_extra);
    hf.splat_scale = scale;
    hf.touch_all();
    return {};
}

Result<Heightfield> make_flat(std::uint32_t resolution, float height) {
    if (!valid_resolution(resolution))
        return make_error(ErrorCode::InvalidArgument,
                          std::format("terrain: resolution {} must be 2^n + 1 between {} and {}", resolution, kMinResolution, kMaxResolution));
    Heightfield hf;
    hf.resolution = resolution;
    const std::size_t n = static_cast<std::size_t>(resolution) * resolution;
    hf.heights.assign(n, std::clamp(std::isfinite(height) ? height : 0.0f, 0.0f, 1.0f));
    hf.splat.assign(n, 255u);
    hf.touch_all();
    return hf;
}

std::vector<std::uint8_t> serialize(const Heightfield& hf) {
    std::vector<std::uint8_t> out;
    const std::size_t n = hf.heights.size();
    const bool mask = hf.has_foliage_mask();
    const bool holes = hf.has_holes() && std::any_of(hf.holes.begin(), hf.holes.end(), [](std::uint8_t h) { return h != 0; });
    std::uint32_t channels = 0; // bit k: species channel k + 1 is stored (ADR-0955)
    for (std::uint32_t c = 1; c <= kFoliageChannels; ++c)
        if (hf.has_foliage_mask(c)) channels |= 1u << (c - 1);
    const auto channel_count = static_cast<std::size_t>(std::popcount(channels));
    const std::uint32_t extra = hf.splat_groups() - 1; // splat groups past the first (ADR-1286)
    const bool detail = hf.splat_scale != 1;            // finer paint grid (ADR-1289)
    const std::size_t ns = hf.splat_count();
    out.reserve(kHeaderBytes + (detail ? 4 : 0) + n * (2 + (mask ? 1 : 0) + (holes ? 1 : 0) + channel_count) + ns * 4 * (1 + std::size_t{extra}) +
                (channels ? 4 : 0) + (extra ? 4 : 0) + 8);
    out.insert(out.end(), kMagic, kMagic + 4);
    // The lowest version that holds the data, so older readers still open what they can.
    put_u32(out, detail ? 6u : extra ? 5u : channels ? 4u : holes ? 3u : mask ? 2u : 1u);
    put_u32(out, hf.resolution);
    put_u32(out, detail || extra || channels || holes
                     ? (mask ? 1u : 0u) | (holes ? 2u : 0u) | (channels ? 4u : 0u) | (extra ? 8u : 0u) | (detail ? 16u : 0u)
                     : 0u);
    if (detail) put_u32(out, hf.splat_scale);
    for (const float h : hf.heights) {
        const float c = std::isfinite(h) ? std::clamp(h, 0.0f, 1.0f) : 0.0f;
        put_u16(out, static_cast<std::uint16_t>(std::lround(c * 65535.0f)));
    }
    for (const std::uint32_t s : hf.splat) put_u32(out, s);
    if (mask) out.insert(out.end(), hf.foliage.begin(), hf.foliage.end());
    if (holes)
        for (const std::uint8_t h : hf.holes) out.push_back(h != 0 ? 1u : 0u);
    if (channels) {
        put_u32(out, channels);
        for (std::uint32_t c = 1; c <= kFoliageChannels; ++c)
            if (channels & (1u << (c - 1))) out.insert(out.end(), hf.foliage_channels[c - 1].begin(), hf.foliage_channels[c - 1].end());
    }
    if (extra) {
        put_u32(out, extra);
        for (std::uint32_t g = 1; g <= extra; ++g)
            for (std::size_t i = 0; i < ns; ++i) put_u32(out, hf.splat_word(g, i));
    }
    put_u64(out, fnv1a64(std::span<const std::uint8_t>(out)));
    return out;
}

Result<Heightfield> deserialize(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kHeaderBytes + 8) return bad("file too small");
    if (std::memcmp(bytes.data(), kMagic, 4) != 0) return bad("not a .vterrain file");
    const std::uint32_t version = get_u32(bytes.data() + 4);
    if (version < 1 || version > kTerrainVersion) return bad(std::format("unsupported version {} (expected {})", version, kTerrainVersion));
    const std::uint32_t res = get_u32(bytes.data() + 8);
    if (!valid_resolution(res)) return bad(std::format("invalid resolution {}", res));
    const std::size_t n = static_cast<std::size_t>(res) * res;
    const std::uint32_t flags = version >= 3 ? get_u32(bytes.data() + 12) : version == 2 ? 1u : 0u;
    if (flags & ~(version >= 6 ? 31u : version >= 5 ? 15u : version >= 4 ? 7u : 3u)) return bad(std::format("unknown section flags {:#x}", flags));
    const bool has_mask = (flags & 1u) != 0, has_holes = (flags & 2u) != 0, has_channels = (flags & 4u) != 0;
    const bool has_extra = (flags & 8u) != 0, has_detail = (flags & 16u) != 0;
    std::uint32_t scale = 1;
    if (has_detail) {
        if (bytes.size() < kHeaderBytes + 4 + 8) return bad("file too small for its splat detail");
        scale = get_u32(bytes.data() + kHeaderBytes);
        if (scale == 1 || !valid_splat_scale(res, scale)) return bad(std::format("invalid splat scale {} for resolution {}", scale, res));
    }
    const std::size_t side = (std::size_t{res} - 1) * scale + 1, ns = side * side;
    const std::size_t top = kHeaderBytes + (has_detail ? 4 : 0);
    const std::size_t base = top + n * (2 + (has_mask ? 1 : 0) + (has_holes ? 1 : 0)) + ns * 4;
    std::uint32_t channels = 0;
    if (has_channels) {
        if (bytes.size() < base + 4 + 8) return bad("file too small for its species channels");
        channels = get_u32(bytes.data() + base);
        if (channels == 0 || channels >> kFoliageChannels) return bad(std::format("invalid species channel bits {:#x}", channels));
    }
    const std::size_t extra_at = base + (has_channels ? 4 + n * static_cast<std::size_t>(std::popcount(channels)) : 0);
    std::uint32_t extra = 0;
    if (has_extra) {
        if (bytes.size() < extra_at + 4 + 8) return bad("file too small for its paint layers");
        extra = get_u32(bytes.data() + extra_at);
        if (extra == 0 || extra >= kSplatGroups) return bad(std::format("invalid splat group count {}", extra));
    }
    const std::size_t expected = extra_at + (has_extra ? 4 + ns * 4 * std::size_t{extra} : 0) + 8;
    if (bytes.size() != expected) return bad(std::format("size {} does not match resolution {} ({} bytes expected)", bytes.size(), res, expected));
    const std::uint64_t stored = get_u64(bytes.data() + expected - 8);
    if (stored != fnv1a64(bytes.subspan(0, expected - 8))) return bad("checksum mismatch (file is corrupt)");
    Heightfield hf;
    hf.resolution = res;
    hf.splat_scale = scale;
    hf.heights.resize(n);
    hf.splat.resize(ns);
    const std::uint8_t* p = bytes.data() + top;
    for (std::size_t i = 0; i < n; ++i, p += 2) hf.heights[i] = static_cast<float>(get_u16(p)) / 65535.0f;
    for (std::size_t i = 0; i < ns; ++i, p += 4) hf.splat[i] = get_u32(p);
    if (has_mask) {
        hf.foliage.assign(p, p + n);
        p += n;
    }
    if (has_holes) {
        hf.holes.resize(n);
        for (std::size_t i = 0; i < n; ++i) hf.holes[i] = p[i] != 0 ? 1u : 0u;
        p += n;
    }
    if (has_channels) {
        p += 4;
        for (std::uint32_t c = 1; c <= kFoliageChannels; ++c)
            if (channels & (1u << (c - 1))) {
                hf.foliage_channels[c - 1].assign(p, p + n);
                p += n;
            }
    }
    if (has_extra) {
        p += 4;
        for (std::uint32_t g = 1; g <= extra; ++g) {
            std::vector<std::uint32_t>& dst = hf.splat_extra[g - 1];
            dst.resize(ns);
            for (std::size_t i = 0; i < ns; ++i, p += 4) dst[i] = get_u32(p);
            // A group the file holds only to reach a later one stays unallocated.
            if (std::all_of(dst.begin(), dst.end(), [](std::uint32_t v) { return v == 0; })) dst.clear();
        }
    }
    hf.touch_all();
    return hf;
}

Result<Heightfield> load_file(const std::filesystem::path& path) {
    // Heights and masks (up to 13 bytes a sample) plus 16 bytes per splat sample, whose grid is
    // at most kMaxResolution a side too.
    auto bytes = fs::read_binary(path, 29ull * kMaxResolution * kMaxResolution + 64);
    if (!bytes) return std::move(bytes).error();
    return deserialize(*bytes);
}

Status save_file(const std::filesystem::path& path, const Heightfield& hf) {
    if (!valid_resolution(hf.resolution) || hf.heights.size() != static_cast<std::size_t>(hf.resolution) * hf.resolution ||
        !valid_splat_scale(hf.resolution, hf.splat_scale) || hf.splat.size() != hf.splat_count() ||
        std::any_of(hf.splat_extra.begin(), hf.splat_extra.end(), [&](const auto& g) { return !g.empty() && g.size() != hf.splat_count(); }))
        return make_error(ErrorCode::InvalidArgument, "terrain: heightfield is not valid");
    const std::vector<std::uint8_t> bytes = serialize(hf);
    return fs::write_atomic(path, bytes);
}

void generate(Heightfield& hf, const GenerateSettings& s) {
    if (hf.resolution == 0) return;
    const std::uint32_t octaves = std::clamp(s.octaves, 1u, 12u);
    float norm = 0, amp = 1;
    for (std::uint32_t o = 0; o < octaves; ++o, amp *= s.persistence) norm += amp;
    const float inv = norm > 0 ? 1.0f / norm : 1.0f;
    const auto last = static_cast<float>(hf.resolution - 1);
    const float ridge = std::clamp(s.ridge, 0.0f, 1.0f);
    for (std::uint32_t z = 0; z < hf.resolution; ++z)
        for (std::uint32_t x = 0; x < hf.resolution; ++x) {
            const float u = static_cast<float>(x) / last, v = static_cast<float>(z) / last;
            float sum = 0, a = 1, f = std::max(0.01f, s.frequency);
            for (std::uint32_t o = 0; o < octaves; ++o) {
                float n = value_noise(s.seed + o * 1013ull, u * f, v * f);
                const float r = 1.0f - std::abs(n * 2.0f - 1.0f);
                n = std::lerp(n, r * r, ridge);
                sum += n * a;
                a *= s.persistence;
                f *= 2.0f;
            }
            hf.heights[hf.index(x, z)] = std::clamp(s.base + sum * inv * s.amplitude, 0.0f, 1.0f);
        }
    hf.touch_all();
}

void auto_paint(Heightfield& hf, math::Vec3 size, const AutoPaintSettings& s) {
    if (hf.resolution == 0) return;
    for (auto& g : hf.splat_extra) g.clear(); // every sample gets layers 0..3 only
    const std::uint32_t k = hf.splat_scale, side = hf.splat_resolution();
    hf.splat.assign(hf.splat_count(), 255u);
    // Height and slope per height sample, interpolated to the finer splat samples (ADR-1289).
    std::vector<float> height(hf.heights.size()), up(hf.heights.size());
    for (std::uint32_t z = 0; z < hf.resolution; ++z)
        for (std::uint32_t x = 0; x < hf.resolution; ++x) {
            height[hf.index(x, z)] = hf.heights[hf.index(x, z)];
            up[hf.index(x, z)] = sample_normal(hf, size, static_cast<std::int32_t>(x), static_cast<std::int32_t>(z)).y;
        }
    const auto lerp_grid = [&](const std::vector<float>& g, std::uint32_t sx, std::uint32_t sz) {
        const std::uint32_t x0 = std::min(sx / k, hf.resolution - 1), z0 = std::min(sz / k, hf.resolution - 1);
        const std::uint32_t x1 = std::min(x0 + 1, hf.resolution - 1), z1 = std::min(z0 + 1, hf.resolution - 1);
        const float tx = static_cast<float>(sx - x0 * k) / static_cast<float>(k), tz = static_cast<float>(sz - z0 * k) / static_cast<float>(k);
        return std::lerp(std::lerp(g[hf.index(x0, z0)], g[hf.index(x1, z0)], tx), std::lerp(g[hf.index(x0, z1)], g[hf.index(x1, z1)], tx), tz);
    };
    const float cos_start = std::cos(math::radians(s.slope_start)), cos_end = std::cos(math::radians(s.slope_end));
    for (std::uint32_t z = 0; z < side; ++z)
        for (std::uint32_t x = 0; x < side; ++x) {
            const float h = lerp_grid(height, x, z);
            const float ny = lerp_grid(up, x, z);
            const float rock = 1.0f - smoothstep(cos_end, cos_start, ny);
            const float sand = 1.0f - smoothstep(s.low - s.blend, s.low + s.blend, h);
            const float snow = smoothstep(s.high - s.blend, s.high + s.blend, h);
            math::Vec4 w{1, 0, 0, 0};
            w = w * (1 - sand) + math::Vec4{0, 0, 1, 0} * sand;
            w = w * (1 - snow) + math::Vec4{0, 0, 0, 1} * snow;
            w = w * (1 - rock) + math::Vec4{0, 1, 0, 0} * rock;
            hf.splat[hf.splat_index(x, z)] = pack_weights(w);
        }
    hf.touch_all();
}

math::Vec3 sample_normal(const Heightfield& hf, math::Vec3 size, std::int32_t x, std::int32_t z) noexcept {
    if (hf.resolution < 2) return {0, 1, 0};
    const auto last = static_cast<float>(hf.resolution - 1);
    const float dx = size.x / last, dz = size.z / last;
    const float hl = hf.height(x - 1, z) * size.y, hr = hf.height(x + 1, z) * size.y;
    const float hd = hf.height(x, z - 1) * size.y, hu = hf.height(x, z + 1) * size.y;
    const auto lim = static_cast<std::int32_t>(hf.resolution) - 1;
    const float sx = (x > 0 && x < lim) ? 2.0f * dx : dx, sz = (z > 0 && z < lim) ? 2.0f * dz : dz;
    const math::Vec3 n{-(hr - hl) / sx, 1.0f, -(hu - hd) / sz};
    return math::normalize(n);
}

std::optional<float> local_height(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept {
    if (hf.resolution < 2 || size.x <= 0 || size.z <= 0) return std::nullopt;
    const float u = x / size.x + 0.5f, v = z / size.z + 0.5f;
    if (!(u >= 0 && u <= 1 && v >= 0 && v <= 1)) return std::nullopt;
    // Match the rendered triangles (split along the x = z diagonal of every quad), not bilinear.
    const auto last = static_cast<float>(hf.resolution - 1);
    const float gx = u * last, gz = v * last;
    const auto lim = static_cast<std::int32_t>(hf.resolution) - 2;
    const auto x0 = std::min(static_cast<std::int32_t>(gx), lim), z0 = std::min(static_cast<std::int32_t>(gz), lim);
    const float tx = gx - static_cast<float>(x0), tz = gz - static_cast<float>(z0);
    const float h00 = hf.height(x0, z0), h10 = hf.height(x0 + 1, z0), h01 = hf.height(x0, z0 + 1), h11 = hf.height(x0 + 1, z0 + 1);
    const float h = tx >= tz ? h00 + (h10 - h00) * tx + (h11 - h10) * tz : h00 + (h01 - h00) * tz + (h11 - h01) * tx;
    return h * size.y;
}

bool local_hole(const Heightfield& hf, math::Vec3 size, float x, float z) noexcept {
    if (!hf.has_holes() || size.x <= 0 || size.z <= 0) return false;
    const auto last = static_cast<float>(hf.resolution - 1);
    return hf.hole_at((x / size.x + 0.5f) * last, (z / size.z + 0.5f) * last);
}

} // namespace gamut::terrain
