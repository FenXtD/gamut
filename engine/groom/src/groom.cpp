// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom: guides, render strands, LOD and .vgroom (ADR-0367).
#include "gamut/groom/groom.hpp"
#include "gamut/groom/field.hpp"

#include "gamut/core/hash.hpp"
#include "gamut/core/jobs.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace gamut::groom {

using namespace math;

namespace {

constexpr float kPi = 3.14159265358979f;

struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull) {}
    std::uint64_t next() noexcept {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float uniform() noexcept { return static_cast<float>(next() >> 40) * (1.0f / 16777216.0f); }
};

float hash01(std::uint32_t a, std::uint32_t b) noexcept {
    std::uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return static_cast<float>(h >> 8) * (1.0f / 16777216.0f);
}

Vec3 lerp3(Vec3 a, Vec3 b, float t) noexcept { return a + (b - a) * t; }
float smooth01(float e0, float e1, float x) noexcept;

Vec3 safe_normalize(Vec3 v, Vec3 fallback) noexcept {
    const float l = length(v);
    return l > 1e-8f ? v * (1.0f / l) : fallback;
}

// Any unit vector perpendicular to `n`.
Vec3 perpendicular(Vec3 n) noexcept {
    const Vec3 a = std::abs(n.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    return safe_normalize(cross(n, a), {1, 0, 0});
}

// Orthonormal frame along a strand: t along it, a toward `ref` (made perpendicular), b = t x a.
struct Frame {
    Vec3 t, a, b;
};
Frame make_frame(Vec3 tangent, Vec3 ref) noexcept {
    Frame f;
    f.t = safe_normalize(tangent, {0, 1, 0});
    Vec3 a = ref - f.t * dot(ref, f.t);
    f.a = length(a) > 1e-6f ? normalize(a) : perpendicular(f.t);
    f.b = cross(f.t, f.a);
    return f;
}

struct Prepared {
    std::vector<Vec3> normals;
    std::vector<float> cdf; // cumulative masked area per triangle
    float area{0};          // masked area (m^2)
    Sphere head;
};

Prepared prepare(const Surface& s) {
    Prepared p;
    const std::size_t nv = s.positions.size();
    p.normals = s.normals;
    if (p.normals.size() != nv) {
        p.normals.assign(nv, Vec3{});
        for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3) {
            const Vec3 a = s.positions[s.indices[t]], b = s.positions[s.indices[t + 1]], c = s.positions[s.indices[t + 2]];
            const Vec3 n = cross(b - a, c - a);
            for (int k = 0; k < 3; ++k) p.normals[s.indices[t + static_cast<std::size_t>(k)]] = p.normals[s.indices[t + static_cast<std::size_t>(k)]] + n;
        }
        for (Vec3& n : p.normals) n = safe_normalize(n, {0, 1, 0});
    }
    const std::size_t tris = s.indices.size() / 3;
    p.cdf.resize(tris);
    double acc = 0;
    for (std::size_t t = 0; t < tris; ++t) {
        const std::uint32_t i0 = s.indices[t * 3], i1 = s.indices[t * 3 + 1], i2 = s.indices[t * 3 + 2];
        const float area = 0.5f * length(cross(s.positions[i1] - s.positions[i0], s.positions[i2] - s.positions[i0]));
        const float m = s.mask.size() == nv ? (s.mask[i0] + s.mask[i1] + s.mask[i2]) / 3.0f : 1.0f;
        acc += static_cast<double>(area * std::clamp(m, 0.0f, 1.0f));
        p.cdf[t] = static_cast<float>(acc);
    }
    p.area = static_cast<float>(acc);
    p.head = fit_sphere(s.positions);
    return p;
}

struct Sample {
    std::uint32_t triangle;
    Vec3 bary, position, normal;
};

// A point on the masked surface, area-uniform, thinned by the interpolated mask.
std::optional<Sample> sample_surface(const Surface& s, const Prepared& p, Rng& rng) {
    if (p.area <= 0 || p.cdf.empty()) return std::nullopt;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const float x = rng.uniform() * p.area;
        const auto it = std::upper_bound(p.cdf.begin(), p.cdf.end(), x);
        const auto t = static_cast<std::uint32_t>(std::min<std::ptrdiff_t>(it - p.cdf.begin(), static_cast<std::ptrdiff_t>(p.cdf.size()) - 1));
        float u = rng.uniform(), v = rng.uniform();
        if (u + v > 1.0f) u = 1.0f - u, v = 1.0f - v;
        const Vec3 bary{1.0f - u - v, u, v};
        const std::uint32_t i0 = s.indices[t * 3], i1 = s.indices[t * 3 + 1], i2 = s.indices[t * 3 + 2];
        if (s.mask.size() == s.positions.size()) {
            const float m = s.mask[i0] * bary.x + s.mask[i1] * bary.y + s.mask[i2] * bary.z;
            const float tri = std::max({s.mask[i0], s.mask[i1], s.mask[i2]});
            if (tri <= 0 || rng.uniform() * tri > m) continue;
        }
        Sample out;
        out.triangle = t;
        out.bary = bary;
        out.position = s.positions[i0] * bary.x + s.positions[i1] * bary.y + s.positions[i2] * bary.z;
        out.normal = safe_normalize(p.normals[i0] * bary.x + p.normals[i1] * bary.y + p.normals[i2] * bary.z, {0, 1, 0});
        return out;
    }
    return std::nullopt;
}

struct Grid {
    float cell;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
    static std::int32_t c(float v, float cell) { // saturating: v / cell can exceed int32 or be NaN (ADR-1407)
        const double q = std::floor(static_cast<double>(v) / static_cast<double>(cell));
        return std::isfinite(q) ? static_cast<std::int32_t>(std::clamp(q, -1073741824.0, 1073741824.0)) : 0;
    }
    static std::uint64_t key(std::int32_t x, std::int32_t y, std::int32_t z) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x) & 0x1FFFFF) << 42) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(y) & 0x1FFFFF) << 21) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z) & 0x1FFFFF));
    }
    void add(Vec3 p, std::uint32_t i) { cells[key(c(p.x, cell), c(p.y, cell), c(p.z, cell))].push_back(i); }
    template <typename F> void around(Vec3 p, int ring, F&& f) const {
        const std::int32_t x = c(p.x, cell), y = c(p.y, cell), z = c(p.z, cell);
        for (std::int32_t dx = -ring; dx <= ring; ++dx)
            for (std::int32_t dy = -ring; dy <= ring; ++dy)
                for (std::int32_t dz = -ring; dz <= ring; ++dz) {
                    const auto it = cells.find(key(x + dx, y + dy, z + dz));
                    if (it != cells.end())
                        for (const std::uint32_t i : it->second) f(i);
                }
    }
};

// Rest shape of a guide from the style: comb direction in the tangent plane, lift, droop and the
// head sphere.
std::vector<Vec3> grow_shape(Vec3 root, Vec3 normal, const Style& st, const Sphere& head, float length_scale,
                             const DistanceField* field = nullptr, const Vec3* flow = nullptr) {
    const std::uint32_t segs = std::max<std::uint32_t>(1, st.segments);
    Vec3 comb = flow && length(*flow) > 1e-6f ? *flow : st.comb;
    if (length(comb) < 1e-6f) comb = {root.x >= 0 ? 1.0f : -1.0f, 0.15f, 0.0f}; // lateral (brows)
    // ADR-1504: the face looks against comb's horizontal part; roots in front of the head's
    // centre turn toward back and over the head.
    const Vec3 back{comb.x, 0.0f, comb.z};
    if (!flow && st.sweep > 0 && head.radius > 0 && length(back) > 1e-6f) {
        const Vec3 b = normalize(back);
        const float front = -dot(safe_normalize(root - head.centre, normal), b);
        const float w = std::clamp(st.sweep, 0.0f, 1.0f) * smooth01(-0.25f, 0.35f, front);
        comb = lerp3(normalize(comb), normalize(b + Vec3{0, 0.35f, 0}), w);
    }
    Vec3 c = comb - normal * dot(comb, normal);
    c = safe_normalize(c, perpendicular(normal));
    Vec3 d = safe_normalize(lerp3(c, normal, std::clamp(st.lift, 0.0f, 1.0f)), normal);
    const float seg = st.length * length_scale / static_cast<float>(segs);
    std::vector<Vec3> pts;
    pts.reserve(segs + 1);
    pts.push_back(root);
    const float margin = head.radius * 0.02f + 0.002f;
    for (std::uint32_t k = 0; k < segs; ++k) {
        Vec3 p = pts.back() + d * seg;
        if (st.collide && field) {
            // ADR-1505: keep the point between `lo` above the surface and the top of the band the
            // hair beneath fills; the pull only acts while the surface is within reach below.
            const float t = static_cast<float>(k + 1) / static_cast<float>(segs);
            const float total = seg * static_cast<float>(segs);
            const float lo = 0.0015f + margin * t;
            const float hi = lo + 0.002f + std::clamp(st.lift, 0.0f, 1.0f) * 0.6f * total * t;
            const float reach = hi + 0.025f;
            Vec3 grad;
            const float dist = field->sample(p, &grad);
            const float gl = length(grad);
            if (gl > 1e-6f && std::isfinite(dist)) {
                const Vec3 n = grad * (1.0f / gl);
                if (dist < lo)
                    p = p + n * (lo - dist);
                else if (dist > hi && dist < reach)
                    p = p - n * (dist - hi);
            }
            p = pts.back() + safe_normalize(p - pts.back(), d) * seg;
        } else if (st.collide && head.radius > 0) {
            const Vec3 r = p - head.centre;
            const float dist = length(r);
            const float min_r = head.radius + margin * (static_cast<float>(k + 1) / static_cast<float>(segs));
            if (dist < min_r && dist > 1e-6f) p = head.centre + r * (min_r / dist);
            // ADR-2626: long hair lies on the head. Past about 9 cm a strand is heavier than its
            // root's stiffness holds up, so it falls along the skull instead of standing off it
            // like a wig: the same band as the field path (ADR-1505) pulls it down to the hair
            // beneath while the sphere is within reach. Short hair (the 7 cm preset) is unchanged.
            const float total = seg * static_cast<float>(segs);
            const float w = std::clamp(st.drape, 0.0f, 1.0f) * smooth01(0.09f, 0.14f, total);
            if (w > 0 && dist > 1e-6f) {
                const float t = static_cast<float>(k + 1) / static_cast<float>(segs);
                const float hi = min_r + 0.002f + std::clamp(st.lift, 0.0f, 1.0f) * 0.6f * total * t;
                const float now = length(p - head.centre);
                if (now > hi && now < hi + 0.025f) p = head.centre + (p - head.centre) * ((now - w * (now - hi)) / now);
            }
            p = pts.back() + safe_normalize(p - pts.back(), d) * seg;
        }
        d = safe_normalize(p - pts.back(), d);
        d = safe_normalize(d + Vec3{0, -1, 0} * (st.droop * 2.0f / static_cast<float>(segs)), d);
        pts.push_back(p);
    }
    return pts;
}

Vec3 reference_axis(std::span<const Vec3> g0, std::span<const Vec3> g1, Vec3 tangent) noexcept {
    const Vec3 r = g1[0] - g0[0];
    return length(r) > 1e-7f ? r : perpendicular(tangent);
}

Error err(std::string_view layer, std::string_view what) {
    return make_error(ErrorCode::InvalidArgument, std::format("groom layer '{}': {}", layer, what));
}

} // namespace

std::string_view region_name(Region r) noexcept {
    switch (r) {
    case Region::Scalp: return "scalp";
    case Region::Eyebrows: return "eyebrows";
    case Region::Eyelashes: return "eyelashes";
    case Region::Moustache: return "moustache";
    case Region::Beard: return "beard";
    case Region::Sideburns: return "sideburns";
    case Region::Body: return "body";
    case Region::Custom: return "custom";
    }
    return "custom";
}

std::optional<Region> parse_region(std::string_view name) noexcept {
    for (const Region r : {Region::Scalp, Region::Eyebrows, Region::Eyelashes, Region::Moustache, Region::Beard,
                           Region::Sideburns, Region::Body, Region::Custom})
        if (region_name(r) == name) return r;
    if (name == "hair" || name == "head") return Region::Scalp;
    if (name == "brows") return Region::Eyebrows;
    if (name == "lashes") return Region::Eyelashes;
    if (name == "mustache") return Region::Moustache;
    return std::nullopt;
}

Style region_style(Region r) {
    Style s;
    switch (r) {
    case Region::Scalp: break;
    case Region::Eyebrows:
        s.density = 90, s.guide_spacing = 0.004f, s.length = 0.009f, s.length_variation = 0.35f;
        s.root_width = 0.00008f, s.tip_width = 0.00002f, s.segments = 4, s.comb = {}, s.lift = 0.12f, s.droop = 0.0f;
        s.collide = false, s.clump = 0.1f, s.frizz = 0.08f, s.max_strands = 1500;
        break;
    case Region::Eyelashes:
        s.density = 350, s.guide_spacing = 0.002f, s.length = 0.009f, s.length_variation = 0.3f;
        s.root_width = 0.00011f, s.tip_width = 0.00002f, s.segments = 5, s.comb = {0, 0, 1}, s.lift = 0.55f;
        s.droop = -0.7f, s.collide = false, s.clump = 0.3f, s.frizz = 0.02f, s.max_strands = 600;
        s.root_color = {0.02f, 0.016f, 0.014f}, s.tip_color = {0.03f, 0.024f, 0.02f};
        break;
    case Region::Moustache:
        s.density = 110, s.guide_spacing = 0.004f, s.length = 0.012f, s.segments = 5, s.comb = {0, -1, 0.25f};
        s.lift = 0.2f, s.droop = 0.2f, s.collide = false, s.clump = 0.2f, s.frizz = 0.06f, s.max_strands = 4000;
        break;
    case Region::Beard:
        s.density = 90, s.guide_spacing = 0.005f, s.length = 0.016f, s.segments = 6, s.comb = {0, -1, 0.1f};
        s.lift = 0.3f, s.droop = 0.2f, s.collide = false, s.clump = 0.25f, s.frizz = 0.08f, s.max_strands = 20000;
        break;
    case Region::Sideburns:
        s.density = 80, s.guide_spacing = 0.005f, s.length = 0.012f, s.segments = 5, s.comb = {0, -1, 0};
        s.lift = 0.15f, s.droop = 0.1f, s.collide = false, s.clump = 0.2f, s.max_strands = 3000;
        break;
    case Region::Body:
        s.density = 6, s.guide_spacing = 0.02f, s.length = 0.01f, s.segments = 4, s.comb = {0, -1, 0};
        s.root_width = 0.00004f, s.tip_width = 0.00001f, s.lift = 0.25f, s.droop = 0.1f, s.collide = false;
        s.clump = 0.0f, s.frizz = 0.1f, s.max_strands = 20000;
        s.root_color = {0.08f, 0.06f, 0.045f}, s.tip_color = {0.12f, 0.09f, 0.07f};
        break;
    case Region::Custom: break;
    }
    return s;
}

Sphere fit_head_sphere(const Surface& surface) {
    const std::span<const Vec3> pts = surface.positions;
    Sphere s = fit_sphere(pts);
    if (!(s.radius > 0) || !std::isfinite(s.radius)) return s;
    std::vector<Vec3> upper;
    upper.reserve(pts.size());
    for (int it = 0; it < 3; ++it) { // converges in two or three refits
        upper.clear();
        for (const Vec3 p : pts)
            if (p.y >= s.centre.y) upper.push_back(p);
        if (upper.size() < 16) break;
        const Sphere n = fit_sphere(upper);
        if (!(n.radius > 0) || !std::isfinite(n.radius)) break;
        s = n;
    }
    return s;
}

Sphere fit_sphere(std::span<const Vec3> pts) noexcept {
    Sphere out;
    if (pts.empty()) return out;
    Vec3 mean{};
    for (const Vec3 p : pts) mean = mean + p;
    mean = mean * (1.0f / static_cast<float>(pts.size()));
    // Solve |p - c|^2 = r^2 as a linear system in (c, r^2 - |c|^2), centred on the mean.
    double A[4][5]{};
    for (const Vec3 q : pts) {
        const Vec3 p = q - mean;
        const double row[4] = {2.0 * p.x, 2.0 * p.y, 2.0 * p.z, 1.0};
        const double rhs = static_cast<double>(dot(p, p));
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) A[i][j] += row[i] * row[j];
            A[i][4] += row[i] * rhs;
        }
    }
    bool ok = true;
    for (int c = 0; c < 4 && ok; ++c) {
        int piv = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::abs(A[r][c]) > std::abs(A[piv][c])) piv = r;
        if (std::abs(A[piv][c]) < 1e-12) {
            ok = false;
            break;
        }
        for (int k = 0; k < 5; ++k) std::swap(A[c][k], A[piv][k]);
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = A[r][c] / A[c][c];
            for (int k = c; k < 5; ++k) A[r][k] -= f * A[c][k];
        }
    }
    if (ok) {
        const Vec3 c{static_cast<float>(A[0][4] / A[0][0]), static_cast<float>(A[1][4] / A[1][1]),
                     static_cast<float>(A[2][4] / A[2][2])};
        const double r2 = A[3][4] / A[3][3] + static_cast<double>(dot(c, c));
        if (r2 > 0 && std::isfinite(r2)) {
            out.centre = c + mean;
            out.radius = static_cast<float>(std::sqrt(r2));
            return out;
        }
    }
    out.centre = mean;
    float sum = 0;
    for (const Vec3 p : pts) sum += length(p - mean);
    out.radius = sum / static_cast<float>(pts.size());
    return out;
}

Result<Layer> grow_layer(const Surface& surface, Region region, const Style& style, std::uint32_t seed, std::string name) {
    return grow_layer(surface, region, style, seed, std::move(name), nullptr);
}

Result<Layer> grow_layer(const Surface& surface, Region region, const Style& style, std::uint32_t seed,
                         std::string name, const DistanceField* field) {
    Layer layer;
    layer.name = name.empty() ? std::string(region_name(region)) : std::move(name);
    layer.region = region;
    layer.style = style;
    layer.seed = seed;
    if (surface.indices.size() < 3 || surface.positions.empty()) return err(layer.name, "the surface has no triangles");
    for (const std::uint32_t i : surface.indices)
        if (i >= surface.positions.size()) return err(layer.name, "a surface index is out of range");
    if (!(style.guide_spacing > 0) || !(style.length > 0) || style.segments == 0 || style.segments > kMaxGuideSegments)
        return err(layer.name, "guide_spacing and length must be positive and segments 1..128");
    const Prepared p = prepare(surface);
    if (p.area <= 0) return err(layer.name, "the mask leaves no surface to grow on");
    Rng rng(seed * 2654435761u + 17u);
    // Guides: dart throwing at `guide_spacing` (Poisson-disk-like coverage).
    Grid grid{style.guide_spacing, {}};
    const float r2 = style.guide_spacing * style.guide_spacing;
    const auto target = static_cast<std::size_t>(std::clamp(p.area / r2 * 1.6f, 1.0f, 20000.0f));
    const std::size_t attempts = std::min<std::size_t>(target * 30, 600000);
    for (std::size_t a = 0; a < attempts && layer.guides.size() < 20000; ++a) {
        const auto smp = sample_surface(surface, p, rng);
        if (!smp) continue;
        bool near = false;
        grid.around(smp->position, 1, [&](std::uint32_t i) {
            const Vec3 d = layer.guides[i].root - smp->position;
            near = near || dot(d, d) < r2;
        });
        if (near) continue;
        Guide g;
        g.root = smp->position;
        g.normal = smp->normal;
        g.triangle = smp->triangle;
        g.bary = smp->bary;
        // ADR-1910: a per-vertex flow replaces the comb at this root.
        Vec3 flow_at{};
        const bool has_flow = surface.flow.size() == surface.positions.size();
        if (has_flow) {
            const std::uint32_t* t = &surface.indices[std::size_t(smp->triangle) * 3];
            flow_at = surface.flow[t[0]] * smp->bary.x + surface.flow[t[1]] * smp->bary.y + surface.flow[t[2]] * smp->bary.z;
            if (!std::isfinite(flow_at.x) || !std::isfinite(flow_at.y) || !std::isfinite(flow_at.z)) flow_at = {};
        }
        g.points = grow_shape(g.root, g.normal, style, p.head, 1.0f, field && !field->empty() ? field : nullptr,
                              has_flow && length(flow_at) > 1e-6f ? &flow_at : nullptr);
        grid.add(g.root, static_cast<std::uint32_t>(layer.guides.size()));
        layer.guides.push_back(std::move(g));
    }
    if (layer.guides.empty()) return err(layer.name, "no guide could be placed");
    if (auto r = build_strands(layer, surface); !r) return r.error();
    return layer;
}

void assign_sub_clumps(Layer& layer, std::span<const Vec3> roots) {
    for (Strand& sd : layer.strands) sd.sub_seed = kNoSubSeed;
    const Style& st = layer.style;
    if (!(st.sub_clump > 0) || !(st.sub_clump_size > 0) || layer.strands.empty() || roots.size() != layer.strands.size()) return;
    // Sub-clumps (ADR-1125): seed strands a sub-clump size apart within each guide clump (strands
    // are in random order, so the seeds are a random dart throw); every strand gathers toward its
    // nearest seed of the same clump: toward the seed's blended guide curve plus the seed's root
    // offset (in this strand's frame), so the pull follows the fanning of the guides and still
    // depends on nothing but rest data, on the CPU and the GPU.
    const float size = st.sub_clump_size;
    Grid seeds{size, {}};
    const float r2 = 0.25f * size * size;
    for (std::uint32_t i = 0; i < layer.strands.size(); ++i) {
        bool near = false;
        seeds.around(roots[i], 1, [&](std::uint32_t k) {
            const Vec3 d = roots[k] - roots[i];
            near = near || (layer.strands[k].clump == layer.strands[i].clump && dot(d, d) < r2);
        });
        if (!near) seeds.add(roots[i], i);
    }
    for (std::uint32_t i = 0; i < layer.strands.size(); ++i) {
        float best = size * size;
        std::uint32_t pick = i;
        seeds.around(roots[i], 1, [&](std::uint32_t k) {
            const Vec3 d = roots[k] - roots[i];
            if (layer.strands[k].clump == layer.strands[i].clump && dot(d, d) < best) best = dot(d, d), pick = k;
        });
        layer.strands[i].sub_seed = pick == i ? kNoSubSeed : pick;
    }
}

Result<void> build_strands(Layer& layer, const Surface& surface) {
    layer.strands.clear();
    if (layer.guides.empty()) return err(layer.name, "the layer has no guides");
    const Prepared p = prepare(surface);
    const Style& st = layer.style;
    Grid grid{std::max(st.guide_spacing, 1e-4f) * 1.5f, {}};
    for (std::size_t i = 0; i < layer.guides.size(); ++i) grid.add(layer.guides[i].root, static_cast<std::uint32_t>(i));
    const auto wanted = static_cast<std::size_t>(std::min<double>(
        static_cast<double>(st.max_strands), std::max(0.0, static_cast<double>(st.density) * p.area * 1e4)));
    Rng rng(layer.seed * 0x85EBCA77u + 0x27D4EB2Fu);
    layer.strands.reserve(wanted);
    std::vector<Vec3> roots; // for the sub-clumps (ADR-1125)
    const bool grouped = std::any_of(layer.guides.begin(), layer.guides.end(), [](const Guide& g) { return g.group != 0; });
    std::size_t fails = 0;
    while (layer.strands.size() < wanted && fails < wanted * 4 + 64) {
        const auto smp = sample_surface(surface, p, rng);
        if (!smp) {
            ++fails;
            continue;
        }
        // Three nearest guides (rings grow until three are found). ADR-2663: of the nearest guide's
        // interpolation group only, so strands do not blend across a parting or an undercut.
        constexpr std::size_t kCand = 8;
        std::array<std::pair<float, std::uint32_t>, kCand> cand{};
        cand.fill({std::numeric_limits<float>::max(), 0});
        for (int ring = 1; ring <= 64; ring *= 2) {
            grid.around(smp->position, ring, [&](std::uint32_t i) {
                const Vec3 d = layer.guides[i].root - smp->position;
                const float d2 = dot(d, d);
                if (d2 < cand[kCand - 1].first) {
                    cand[kCand - 1] = {d2, i};
                    std::sort(cand.begin(), cand.end());
                }
            });
            if (cand[grouped ? kCand - 1 : 2].first < std::numeric_limits<float>::max()) break;
        }
        std::array<std::pair<float, std::uint32_t>, 3> best{};
        best.fill({std::numeric_limits<float>::max(), 0});
        best[0] = cand[0];
        for (std::size_t c = 1, n = 1; c < kCand && n < 3; ++c)
            if (cand[c].first < std::numeric_limits<float>::max() && layer.guides[cand[c].second].group == layer.guides[cand[0].second].group)
                best[n++] = cand[c];
        if (best[0].first == std::numeric_limits<float>::max()) { // isolated far from every guide
            ++fails;
            continue;
        }
        Strand s;
        float wsum = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            const bool valid = best[k].first < std::numeric_limits<float>::max();
            s.guides[k] = valid ? best[k].second : best[0].second;
            s.weights[k] = valid ? 1.0f / (best[k].first + 1e-10f) : 0.0f;
            wsum += s.weights[k];
        }
        for (float& w : s.weights) w /= wsum;
        s.clump = best[0].second;
        const auto& g0 = layer.guides[s.guides[0]].points;
        const auto& g1 = layer.guides[s.guides[1]].points;
        Vec3 b0{}, b1{};
        for (std::size_t k = 0; k < 3; ++k) {
            const auto& g = layer.guides[s.guides[k]].points;
            b0 = b0 + g[0] * s.weights[k];
            b1 = b1 + g[1] * s.weights[k];
        }
        const Frame f = make_frame(b1 - b0, reference_axis(g0, g1, b1 - b0));
        const Vec3 off = smp->position - b0;
        s.offset = {dot(off, f.a), dot(off, f.t), dot(off, f.b)};
        roots.push_back(smp->position);
        s.length = 1.0f - std::clamp(st.length_variation, 0.0f, 0.95f) * rng.uniform();
        s.width = 0.8f + 0.4f * rng.uniform();
        if (st.edge_length > 0 && !surface.mask.empty()) { // ADR-2667: hairline baby hairs
            const std::size_t t0 = std::size_t(smp->triangle) * 3;
            const auto mv = [&](std::size_t k) {
                const std::uint32_t v = surface.indices[t0 + k];
                return v < surface.mask.size() ? surface.mask[v] : 1.0f;
            };
            const float m = mv(0) * smp->bary.x + mv(1) * smp->bary.y + mv(2) * smp->bary.z;
            if (m < 0.75f) {
                float glen = 0;
                for (std::size_t k = 1; k < g0.size(); ++k) glen += length(g0[k] - g0[k - 1]);
                const float t = std::clamp(m / 0.75f, 0.0f, 1.0f), keep = t * t;
                const float edge = std::min(1.0f, st.edge_length * (0.6f + 0.8f * rng.uniform()) / std::max(glen, 1e-4f));
                s.length = std::min(s.length, edge + (1.0f - edge) * keep);
                s.width *= 0.55f + 0.45f * t;
            }
        }
        s.phase = rng.uniform() * 2.0f * kPi;
        if (st.curl_coherence > 0) { // ADR-2663: the clump's phase, jittered
            std::uint32_t h = s.clump * 0x9E3779B1u + layer.seed * 0x85EBCA77u;
            h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12;
            const float shared = float(h >> 8) / 16777216.0f * 2.0f * kPi;
            const float c = std::clamp(st.curl_coherence, 0.0f, 1.0f);
            s.phase = shared + (s.phase - kPi) * (1.0f - c);
        }
        s.seed = static_cast<std::uint32_t>(rng.next());
        const float v = st.color_variation;
        s.color = {1.0f + v * (rng.uniform() * 2 - 1), 1.0f + v * (rng.uniform() * 2 - 1), 1.0f + v * (rng.uniform() * 2 - 1)};
        const float lum = 1.0f + v * (rng.uniform() * 2 - 1);
        s.color = s.color * lum;
        layer.strands.push_back(s);
    }
    // Shuffle so that every prefix is an even thinning (LOD).
    for (std::size_t i = layer.strands.size(); i > 1; --i) {
        const auto o = static_cast<std::size_t>(rng.next() % i);
        std::swap(layer.strands[i - 1], layer.strands[o]);
        std::swap(roots[i - 1], roots[o]);
    }
    assign_sub_clumps(layer, roots);
    if (bakes_occlusion(layer.region)) bake_strand_occlusion(layer); // ADR-2624
    return {};
}

std::vector<Vec3> guide_points(const Layer& layer) {
    std::vector<Vec3> out;
    out.reserve(layer.guides.size() * (layer.style.segments + 1));
    for (const Guide& g : layer.guides) out.insert(out.end(), g.points.begin(), g.points.end());
    return out;
}

namespace {
// LOD fade (ADR-0998): the strands kept by a partial LOD are a prefix of the shuffled strand
// list; rather than the last ones popping at full width as the prefix shrinks, widths fall
// linearly to 0 over a band before the fractional end of the prefix. The band is 10 % of the
// kept strands, narrowing to none as the LOD approaches every strand, so full detail is unchanged.
struct LodFade {
    float end{0}, band{0}, width_scale{1};
};
LodFade lod_fade(std::size_t strands, float keep, float max_scale) noexcept {
    LodFade f;
    const auto n = static_cast<float>(strands);
    f.end = n * keep;
    f.band = keep < 1.0f ? 0.1f * f.end * std::min(1.0f, (1.0f - keep) / 0.1f) : 0.0f;
    // Coverage compensation (wider strands when fewer are kept) for the strands actually drawn:
    // the band counts half.
    const float kept = n > 0 ? (f.end - 0.5f * f.band) / n : keep;
    const float k = std::max(kept, 1e-3f);
    f.width_scale = 1.0f / std::sqrt(k);
    // ADR-1926: up to the cap, keep the drawn area (width x count) of the full groom.
    if (std::isfinite(max_scale) && max_scale > f.width_scale) f.width_scale = std::min(1.0f / k, max_scale);
    return f;
}
float fade_at(const LodFade& f, std::size_t strand) noexcept {
    return f.band > 0 ? std::clamp((f.end - static_cast<float>(strand)) / f.band, 0.0f, 1.0f) : 1.0f;
}
// The largest width scale `lod.max_width` allows for the layer's widest point (0: no cap set).
float lod_width_cap(const Style& st, const Lod& lod) noexcept {
    const float w = std::max(st.root_width, st.tip_width);
    return lod.max_width > 0.0f && std::isfinite(lod.max_width) && w > 0.0f ? lod.max_width / w : 0.0f;
}
// ADR-2304: rotation frames along a guide, for authored strands. A frame is the rotation taking
// the axes (x, y, z) to a guide's (tangent, reference, binormal) at a knot; the root
// frame's reference is the direction to the frame_ref guide's root, and each next knot's frame is
// the previous one parallel-transported (the shortest rotation between consecutive tangents), so
// a guide's frames twist only as much as the guide itself turns.
Quat quat_from_basis(Vec3 x, Vec3 y, Vec3 z) noexcept {
    // Columns x, y, z of a rotation matrix (right-handed: x cross y = z).
    const float m00 = x.x, m10 = x.y, m20 = x.z, m01 = y.x, m11 = y.y, m21 = y.z, m02 = z.x, m12 = z.y, m22 = z.z;
    const float tr = m00 + m11 + m22;
    Quat q;
    if (tr > 0.0f) {
        const float r = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(m21 - m12) / r, (m02 - m20) / r, (m10 - m01) / r, 0.25f * r};
    } else if (m00 > m11 && m00 > m22) {
        const float r = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = {0.25f * r, (m01 + m10) / r, (m02 + m20) / r, (m21 - m12) / r};
    } else if (m11 > m22) {
        const float r = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = {(m01 + m10) / r, 0.25f * r, (m12 + m21) / r, (m02 - m20) / r};
    } else {
        const float r = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = {(m02 + m20) / r, (m12 + m21) / r, 0.25f * r, (m10 - m01) / r};
    }
    return normalize(q);
}
// The shortest rotation taking unit vector u to unit vector v.
Quat rotation_between(Vec3 u, Vec3 v) noexcept {
    const float d = dot(u, v);
    if (d < -0.99999f) {
        const Vec3 axis = perpendicular(u);
        return {axis.x, axis.y, axis.z, 0.0f};
    }
    const Vec3 c = cross(u, v);
    return normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}
// Frames of one guide's knots into `out` (per_guide entries).
void guide_frames(const Vec3* p, std::size_t per_guide, Vec3 ref, Quat* out) noexcept {
    const auto tangent = [&](std::size_t m) {
        const std::size_t hi = std::min(m + 1, per_guide - 1), lo = m > 0 ? m - 1 : 0;
        return p[hi] - p[lo];
    };
    Vec3 t_prev = safe_normalize(tangent(0), {0, 1, 0});
    const Frame f = make_frame(t_prev, ref);
    out[0] = quat_from_basis(f.t, f.a, f.b); // t x a = b: right-handed
    for (std::size_t m = 1; m < per_guide; ++m) {
        const Vec3 t = safe_normalize(tangent(m), t_prev);
        out[m] = normalize(rotation_between(t_prev, t) * out[m - 1]);
        t_prev = t;
    }
}
Quat nlerp(Quat a, Quat b, float t) noexcept {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(Quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
}

// ADR-2304: per guide knot, the rotation from the rest frame to the current one, the rest point
// and the rest arc length from the root (shared by the CPU deform and the GPU knots, ADR-2307).
void authored_tables(const Layer& layer, std::span<const Vec3> guides, std::vector<Quat>& rot, std::vector<Vec3>& rest,
                     std::vector<float>& arc) {
    const AuthoredStrands& au = layer.authored;
    const std::size_t per_guide = layer.style.segments + 1;
    const std::size_t gn = layer.guides.size();
    rot.resize(gn * per_guide);
    rest.resize(gn * per_guide);
    arc.resize(gn * per_guide);
    std::vector<Quat> fr(per_guide), fc(per_guide);
    for (std::size_t g = 0; g < gn; ++g) {
        const Vec3* rp = layer.guides[g].points.data();
        const Vec3* cp = guides.data() + g * per_guide;
        const std::uint32_t r = au.frame_ref[g];
        const Vec3 rr = layer.guides[r].points[0] - rp[0];
        const Vec3 rc = guides[std::size_t{r} * per_guide] - cp[0];
        const bool own = r == g || length(rr) <= 1e-7f || length(rc) <= 1e-7f;
        guide_frames(rp, per_guide, own ? perpendicular(safe_normalize(rp[std::min<std::size_t>(1, per_guide - 1)] - rp[0], {0, 1, 0})) : rr, fr.data());
        guide_frames(cp, per_guide, own ? perpendicular(safe_normalize(cp[std::min<std::size_t>(1, per_guide - 1)] - cp[0], {0, 1, 0})) : rc, fc.data());
        float a = 0.0f;
        for (std::size_t m = 0; m < per_guide; ++m) {
            if (m > 0) a += length(rp[m] - rp[m - 1]);
            rot[g * per_guide + m] = normalize(fc[m] * fr[m].conjugate());
            rest[g * per_guide + m] = rp[m];
            arc[g * per_guide + m] = a;
        }
    }
}

// Whether the layer's authored strands are complete enough to deform.
bool authored_usable(const Layer& layer) noexcept {
    const AuthoredStrands& au = layer.authored;
    return au.points_per_strand >= 2 && au.points.size() == layer.strands.size() * au.points_per_strand &&
           au.frame_ref.size() == layer.guides.size();
}

// ADR-2304: authored strands. Each strand point at rest arc length s from the root is carried by
// each of its guides as a rigid offset from that guide's rest point at the same arc length:
//   p = sum_k w_k * (g_k(s) + R_k(s) * (p_rest - g_rest_k(s))),   R_k = frame_cur * frame_rest^-1
// so at rest every strand is exactly its authored curve, and a rigid motion of the guides moves
// every strand rigidly. Past a guide's tip the tip frame carries the rest of the strand.
void deform_authored(const Layer& layer, std::span<const Vec3> guides, const Lod& lod, StrandBuffer& out, jobs::JobSystem* jobs) {
    const Style& st = layer.style;
    const AuthoredStrands& au = layer.authored;
    const std::size_t per_guide = st.segments + 1;
    const std::uint32_t full_pts = au.points_per_strand;
    if (!authored_usable(layer)) return;
    const float keep = lod.strands > 0.0f ? std::min(lod.strands, 1.0f) : 0.0f;
    const auto n = static_cast<std::size_t>(std::ceil(static_cast<float>(layer.strands.size()) * keep));
    if (n == 0) return;
    const std::uint32_t full = full_pts - 1;
    const std::uint32_t segs = lod.max_segments ? std::min(lod.max_segments, full) : full;
    const std::uint32_t pts = std::max<std::uint32_t>(segs, 1) + 1;
    const LodFade fade = lod_fade(layer.strands.size(), keep, lod_width_cap(st, lod));
    // Per guide knot: the rest-to-current rotation, the rest point and the rest arc length.
    std::vector<Quat> rot;
    std::vector<Vec3> rest;
    std::vector<float> arc;
    authored_tables(layer, guides, rot, rest, arc);
    out.points_per_strand = pts;
    out.strands = static_cast<std::uint32_t>(n);
    out.points.resize(n * pts);
    out.colors.resize(n);
    out.appearance.resize(n);
    std::vector<float> taper(pts);
    for (std::uint32_t j = 0; j < pts; ++j) {
        const float u = static_cast<float>(j) / static_cast<float>(pts - 1);
        taper[j] = st.root_width + (st.tip_width - st.root_width) * u;
    }
    const auto run = [&](std::size_t first, std::size_t last) {
        std::vector<float> sarc(full_pts);
        for (std::size_t si = first; si < last; ++si) {
            const Strand& s = layer.strands[si];
            const Vec3* sp = au.points.data() + si * full_pts;
            sarc[0] = 0.0f;
            for (std::uint32_t q = 1; q < full_pts; ++q) sarc[q] = sarc[q - 1] + length(sp[q] - sp[q - 1]);
            std::size_t cursor[3]{0, 0, 0};
            const float wid = s.width * fade.width_scale * fade_at(fade, si);
            for (std::uint32_t j = 0; j < pts; ++j) {
                // The rest point at this output parameter (the authored curve is uniform by arc length).
                const float x = static_cast<float>(j) * static_cast<float>(full) / static_cast<float>(pts - 1);
                const std::uint32_t xi = std::min(static_cast<std::uint32_t>(x), full - 1);
                const float xt = x - static_cast<float>(xi);
                const Vec3 pr = lerp3(sp[xi], sp[xi + 1], xt);
                const float a = sarc[xi] + (sarc[xi + 1] - sarc[xi]) * xt;
                Vec3 p{};
                for (std::size_t k = 0; k < 3; ++k) {
                    const float w = s.weights[k];
                    if (w == 0.0f) continue;
                    const std::size_t base = std::size_t{s.guides[k]} * per_guide;
                    const float* ga = arc.data() + base;
                    std::size_t& m = cursor[k];
                    while (m + 2 < per_guide && ga[m + 1] < a) ++m;
                    std::size_t m1 = std::min(m + 1, per_guide - 1);
                    const float span = ga[m1] - ga[m];
                    const float t = span > 1e-9f ? std::clamp((a - ga[m]) / span, 0.0f, 1.0f) : 0.0f;
                    const Vec3 gr = lerp3(rest[base + m], rest[base + m1], t);
                    const Vec3 gc = lerp3(guides[base + m], guides[base + m1], t);
                    // Past the tip: the tip point and frame carry the strand on as a rigid extension.
                    const Vec3 gr_at = a > ga[m1] ? rest[base + m1] : gr;
                    const Vec3 gc_at = a > ga[m1] ? guides[base + m1] : gc;
                    const Quat q = nlerp(rot[base + m], rot[base + m1], a > ga[m1] ? 1.0f : t);
                    p = p + (gc_at + q.rotate(pr - gr_at)) * w;
                }
                out.points[si * pts + j] = {p.x, p.y, p.z, taper[j] * wid};
            }
            out.colors[si] = {st.root_color.x * s.color.x, st.root_color.y * s.color.y, st.root_color.z * s.color.z};
            out.appearance[si] = strand_appearance(layer, s);
        }
    };
    constexpr std::size_t kGrain = 256;
    if (jobs && n >= 2 * kGrain)
        jobs->parallel_for(0, n, kGrain, run);
    else
        run(0, n);
}
} // namespace

void deform_strands(const Layer& layer, std::span<const Vec3> guides, const Lod& lod, StrandBuffer& out, jobs::JobSystem* jobs) {
    const Style& st = layer.style;
    const std::size_t per_guide = st.segments + 1;
    out.strands = 0;
    out.points.clear();
    out.colors.clear();
    out.appearance.clear();
    if (layer.strands.empty() || guides.size() < layer.guides.size() * per_guide) return;
    if (!layer.authored.empty()) return deform_authored(layer, guides, lod, out, jobs);
    const float keep = lod.strands > 0.0f ? std::min(lod.strands, 1.0f) : 0.0f; // NaN keeps none (ADR-1412)
    const auto n = static_cast<std::size_t>(std::ceil(static_cast<float>(layer.strands.size()) * keep));
    if (n == 0) return;
    const std::uint32_t full = strand_segments(st);
    const std::uint32_t segs = lod.max_segments ? std::min(lod.max_segments, full) : full;
    const std::uint32_t pts = std::max<std::uint32_t>(segs, 1) + 1;
    const LodFade fade = lod_fade(layer.strands.size(), keep, lod_width_cap(st, lod));
    const float width_scale = fade.width_scale;
    out.points_per_strand = pts;
    out.strands = static_cast<std::uint32_t>(n);
    out.points.resize(n * pts);
    out.colors.resize(n);
    out.appearance.resize(n);
    const float L = st.length;
    // Per-point tables shared by every strand.
    std::vector<float> clump_w(pts), sub_w(pts), ramp(pts), taper(pts);
    for (std::uint32_t j = 0; j < pts; ++j) {
        const float u = static_cast<float>(j) / static_cast<float>(pts - 1);
        clump_w[j] = std::clamp(st.clump, 0.0f, 1.0f) * std::pow(u, std::max(st.clump_shape, 0.1f));
        sub_w[j] = std::clamp(st.sub_clump, 0.0f, 1.0f) * std::pow(u, std::max(st.sub_clump_shape, 0.1f));
        ramp[j] = std::clamp(u / 0.15f, 0.0f, 1.0f);
        taper[j] = st.root_width + (st.tip_width - st.root_width) * u;
    }
    const bool curl = st.curl_radius > 0 && st.curl_frequency > 0;
    const float curl_b = 1.0f - std::clamp(std::isfinite(st.curl_flatness) ? st.curl_flatness : 0.0f, 0.0f, 1.0f);
    const float frizz = std::max(st.frizz, 0.0f) * L;
    const float inv_last = 1.0f / static_cast<float>(pts - 1);
    const auto spans = static_cast<float>(per_guide - 1);
    const std::uint32_t last_seg = per_guide > 1 ? static_cast<std::uint32_t>(per_guide - 2) : 0u;
    const std::uint32_t step = per_guide > 1 ? 1u : 0u;
    // Strands are independent: blocks of kLanes strands are processed together, structure of
    // arrays, so that the per-point frame (two square roots and a division per point, most of
    // the cost) vectorises across strands. A block only depends on its own strands, so serial and
    // parallel results stay bit-identical. Ranges handed to the jobs are multiples of kLanes.
    constexpr std::size_t kLanes = 8;
    const std::size_t rows = std::size_t{pts} + 1;
    const auto run = [&](std::size_t first, std::size_t last) {
    std::vector<float> bx(rows * kLanes), by(rows * kLanes), bz(rows * kLanes); // blended curve
    std::vector<float> cx(rows * kLanes), cy(rows * kLanes), cz(rows * kLanes); // clump curve
    std::vector<Vec3> kb(per_guide);                                             // blended guide knots
    const bool subs = st.sub_clump > 0;
    std::vector<float> qx(subs ? rows * kLanes : 0), qy(qx.size()), qz(qx.size()); // sub-clump seed curve
    std::vector<Vec3> kq(subs ? per_guide : 0);
    for (std::size_t b0 = first; b0 < last; b0 += kLanes) {
        const std::size_t lanes = std::min(kLanes, last - b0);
        float rx[kLanes]{}, ry[kLanes]{}, rz[kLanes]{};           // reference axis
        float ox[kLanes]{}, oy[kLanes]{}, oz[kLanes]{};           // offset in the frame
        float cth[kLanes]{}, sth[kLanes]{}, cd[kLanes]{}, sd[kLanes]{}, wid[kLanes]{};
        float sa[kLanes]{}, st_[kLanes]{}, sb[kLanes]{}; // the sub-clump seed's root offset
        std::uint32_t seed[kLanes]{};
        // Gather: blended guide curve at the strand's points (plus the root's first guide segment,
        // which fixes the root frame exactly as when the strand was cooked) and the clump curve.
        for (std::size_t l = 0; l < lanes; ++l) {
            const Strand& s = layer.strands[b0 + l];
            const Vec3* g0 = guides.data() + std::size_t{s.guides[0]} * per_guide;
            const Vec3* g1 = guides.data() + std::size_t{s.guides[1]} * per_guide;
            const Vec3* g2 = guides.data() + std::size_t{s.guides[2]} * per_guide;
            const Vec3* gc = guides.data() + std::size_t{s.clump} * per_guide;
            const float w0 = s.weights[0], w1 = s.weights[1], w2 = s.weights[2];
            const Vec3 r0 = g1[0] - g0[0];
            const Vec3 ref = length(r0) > 1e-7f ? r0 : perpendicular(g0[step] - g0[0]);
            rx[l] = ref.x, ry[l] = ref.y, rz[l] = ref.z;
            ox[l] = s.offset.x, oy[l] = s.offset.y, oz[l] = s.offset.z;
            wid[l] = s.width * width_scale * fade_at(fade, b0 + l);
            seed[l] = s.seed;
            // The three guides share each sample's segment and parameter, so blend their knots once
            // (only those the strand reaches) and interpolate the blend: one lerp per point instead
            // of three. Unused blend slots point at the first guide with weight 0: no branches.
            const float reach = std::clamp(std::max(s.length, 1.0f / static_cast<float>(st.segments)), 0.0f, 1.0f) * spans;
            const std::size_t knots = std::min<std::size_t>(static_cast<std::size_t>(reach) + 2, per_guide);
            for (std::size_t m = 0; m < knots; ++m) kb[m] = g0[m] * w0 + g1[m] * w1 + g2[m] * w2;
            for (std::uint32_t j = 0; j <= pts; ++j) {
                const float sg = j < pts ? static_cast<float>(j) * inv_last * s.length : 1.0f / static_cast<float>(st.segments);
                const float f = std::clamp(sg, 0.0f, 1.0f) * spans;
                const std::uint32_t i = std::min(static_cast<std::uint32_t>(f), last_seg);
                const float t = f - static_cast<float>(i);
                const Vec3 b = lerp3(kb[i], kb[i + step], t);
                const Vec3 c = lerp3(gc[i], gc[i + step], t);
                const std::size_t k = j * kLanes + l;
                bx[k] = b.x, by[k] = b.y, bz[k] = b.z;
                cx[k] = c.x, cy[k] = c.y, cz[k] = c.z;
            }
            if (subs) {
                // The seed's blended curve at this strand's parameters (ADR-1125); none: itself.
                const bool has = s.sub_seed < layer.strands.size();
                const Strand& q = has ? layer.strands[s.sub_seed] : s;
                sa[l] = q.offset.x, st_[l] = q.offset.y, sb[l] = q.offset.z;
                const Vec3* q0 = guides.data() + std::size_t{q.guides[0]} * per_guide;
                const Vec3* q1 = guides.data() + std::size_t{q.guides[1]} * per_guide;
                const Vec3* q2 = guides.data() + std::size_t{q.guides[2]} * per_guide;
                for (std::size_t m = 0; m < knots; ++m) kq[m] = q0[m] * q.weights[0] + q1[m] * q.weights[1] + q2[m] * q.weights[2];
                for (std::uint32_t j = 0; j < pts; ++j) {
                    const std::size_t k = j * kLanes + l;
                    if (!has) {
                        qx[k] = bx[k], qy[k] = by[k], qz[k] = bz[k];
                        continue;
                    }
                    const float f = std::clamp(static_cast<float>(j) * inv_last * s.length, 0.0f, 1.0f) * spans;
                    const std::uint32_t i = std::min(static_cast<std::uint32_t>(f), last_seg);
                    const Vec3 b = lerp3(kq[i], kq[i + step], f - static_cast<float>(i));
                    qx[k] = b.x, qy[k] = b.y, qz[k] = b.z;
                }
            }
            if (curl) {
                // The curl phase advances by a constant angle per point: rotate (cos, sin).
                const float dth = 2.0f * kPi * st.curl_frequency * s.length * inv_last * L;
                cth[l] = std::cos(s.phase), sth[l] = std::sin(s.phase);
                cd[l] = std::cos(dth), sd[l] = std::sin(dth);
            }
        }
        for (std::uint32_t j = 0; j < pts; ++j) {
            const float u = static_cast<float>(j) * inv_last;
            const std::size_t jn = j == 0 ? pts : (j + 1 < pts ? j + 1 : j);
            const std::size_t jp = j == 0 ? 0 : j - 1;
            const std::size_t at = j * kLanes, an = jn * kLanes, ap = jp * kLanes;
            const float cw = clump_w[j], sw = sub_w[j], curl_r = curl ? st.curl_radius * ramp[j] : 0.0f;
            const float amp = j > 0 ? frizz * u * u : 0.0f;
            const float tw = taper[j];
            float px[kLanes], py[kLanes], pz[kLanes], fax[kLanes], fay[kLanes], faz[kLanes], fbx[kLanes], fby[kLanes],
                fbz[kLanes], ftx[kLanes], fty[kLanes], ftz[kLanes];
            std::int32_t bad[kLanes];
            for (std::size_t l = 0; l < kLanes; ++l) {
                // Frame: t along the blended curve, a toward the reference axis, b = t x a.
                float tx = bx[an + l] - bx[ap + l], ty = by[an + l] - by[ap + l], tz = bz[an + l] - bz[ap + l];
                const float tl = std::sqrt(tx * tx + ty * ty + tz * tz);
                // No selects here (they stop the loop vectorising): degenerate lanes, a zero
                // tangent or one along the reference axis, are flagged and rebuilt below.
                const float ti = 1.0f / std::max(tl, 1e-8f);
                tx *= ti, ty *= ti, tz *= ti;
                const float d = rx[l] * tx + ry[l] * ty + rz[l] * tz;
                float ax = rx[l] - tx * d, ay = ry[l] - ty * d, az = rz[l] - tz * d;
                const float al = std::sqrt(ax * ax + ay * ay + az * az);
                bad[l] = static_cast<std::int32_t>(tl <= 1e-8f) | static_cast<std::int32_t>(al <= 1e-6f);
                const float ai = 1.0f / std::max(al, 1e-6f);
                ax *= ai, ay *= ai, az *= ai;
                ftx[l] = tx, fty[l] = ty, ftz[l] = tz;
                fax[l] = ax, fay[l] = ay, faz[l] = az;
                fbx[l] = ty * az - tz * ay, fby[l] = tz * ax - tx * az, fbz[l] = tx * ay - ty * ax;
            }
            for (std::size_t l = 0; l < lanes; ++l)
                if (bad[l] != 0) { // rare: the scalar frame, with its fallbacks
                    const Frame f = make_frame({bx[an + l] - bx[ap + l], by[an + l] - by[ap + l], bz[an + l] - bz[ap + l]},
                                               {rx[l], ry[l], rz[l]});
                    ftx[l] = f.t.x, fty[l] = f.t.y, ftz[l] = f.t.z;
                    fax[l] = f.a.x, fay[l] = f.a.y, faz[l] = f.a.z;
                    fbx[l] = f.b.x, fby[l] = f.b.y, fbz[l] = f.b.z;
                }
            for (std::size_t l = 0; l < kLanes; ++l) {
                float x = bx[at + l] + fax[l] * ox[l] + ftx[l] * oy[l] + fbx[l] * oz[l];
                float y = by[at + l] + fay[l] * ox[l] + fty[l] * oy[l] + fby[l] * oz[l];
                float z = bz[at + l] + faz[l] * ox[l] + ftz[l] * oy[l] + fbz[l] * oz[l];
                if (subs) {
                    const float da = sa[l] - ox[l], dt = st_[l] - oy[l], db = sb[l] - oz[l];
                    x += (qx[at + l] - bx[at + l] + fax[l] * da + ftx[l] * dt + fbx[l] * db) * sw;
                    y += (qy[at + l] - by[at + l] + fay[l] * da + fty[l] * dt + fby[l] * db) * sw;
                    z += (qz[at + l] - bz[at + l] + faz[l] * da + ftz[l] * dt + fbz[l] * db) * sw;
                }
                x += (cx[at + l] - x) * cw, y += (cy[at + l] - y) * cw, z += (cz[at + l] - z) * cw;
                const float ca = cth[l] * curl_r, cb = sth[l] * curl_r * curl_b;
                x += fax[l] * ca + fbx[l] * cb, y += fay[l] * ca + fby[l] * cb, z += faz[l] * ca + fbz[l] * cb;
                const float c2 = cth[l] * cd[l] - sth[l] * sd[l];
                sth[l] = sth[l] * cd[l] + cth[l] * sd[l];
                cth[l] = c2;
                px[l] = x, py[l] = y, pz[l] = z;
            }
            if (amp > 0)
                for (std::size_t l = 0; l < kLanes; ++l) {
                    // ADR-2627: most strands are smooth and a few fly away.
                    const float fa = amp * (hash01(seed[l], 0xF122u) < kFrizzFlyawayShare ? kFrizzFlyaway : kFrizzSmooth);
                    const float ha = (hash01(seed[l], j * 3) * 2 - 1) * fa, ht = (hash01(seed[l], j * 3 + 1) * 2 - 1) * fa,
                                hb = (hash01(seed[l], j * 3 + 2) * 2 - 1) * fa;
                    px[l] += fax[l] * ha + ftx[l] * ht + fbx[l] * hb;
                    py[l] += fay[l] * ha + fty[l] * ht + fby[l] * hb;
                    pz[l] += faz[l] * ha + ftz[l] * ht + fbz[l] * hb;
                }
            for (std::size_t l = 0; l < lanes; ++l) out.points[(b0 + l) * pts + j] = {px[l], py[l], pz[l], tw * wid[l]};
        }
        for (std::size_t l = 0; l < lanes; ++l) {
            const Strand& s = layer.strands[b0 + l];
            out.colors[b0 + l] = {st.root_color.x * s.color.x, st.root_color.y * s.color.y, st.root_color.z * s.color.z};
            out.appearance[b0 + l] = strand_appearance(layer, s);
        }
    }
    };
    constexpr std::size_t kGrain = 256;
    if (jobs && n >= 2 * kGrain)
        jobs->parallel_for(0, n, kGrain, run);
    else
        run(0, n);
}

void deform_strands(const Layer& layer, std::span<const Vec3> guides, const Lod& lod, StrandBuffer& out) {
    deform_strands(layer, guides, lod, out, nullptr);
}

void pack_gpu_strands(const Layer& layer, std::vector<Vec4>& out) {
    out.resize(layer.strands.size() * kGpuStrandRecordVec4s);
    const Style& st = layer.style;
    const auto bits = [](std::uint32_t v) { return std::bit_cast<float>(v); };
    for (std::size_t i = 0; i < layer.strands.size(); ++i) {
        const Strand& s = layer.strands[i];
        Vec4* r = out.data() + i * kGpuStrandRecordVec4s;
        r[0] = {bits(s.guides[0]), bits(s.guides[1]), bits(s.guides[2]), bits(s.clump)};
        r[1] = {s.weights[0], s.weights[1], s.length, s.phase};
        r[2] = {s.offset.x, s.offset.y, s.offset.z, s.width};
        r[3] = {st.root_color.x * s.color.x, st.root_color.y * s.color.y, st.root_color.z * s.color.z, bits(s.seed)};
        r[4] = {bits(s.sub_seed < layer.strands.size() ? s.sub_seed : static_cast<std::uint32_t>(i)), 0.0f, 0.0f, 0.0f};
        r[5] = strand_appearance(layer, s); // ADR-2624
    }
}

GpuDeformParams gpu_deform_params(const Layer& layer, const Lod& lod) {
    const Style& st = layer.style;
    GpuDeformParams p;
    const float keep = lod.strands > 0.0f ? std::min(lod.strands, 1.0f) : 0.0f; // NaN keeps none (ADR-1412)
    const auto n = static_cast<std::uint32_t>(std::ceil(static_cast<float>(layer.strands.size()) * keep));
    if (layer.strands.empty() || n == 0) return p;
    if (!layer.authored.empty()) {
        // ADR-2307: authored strands (strand_authored.comp).
        if (!authored_usable(layer)) return p;
        const std::uint32_t full = layer.authored.points_per_strand - 1;
        const std::uint32_t segs = lod.max_segments ? std::min(lod.max_segments, full) : full;
        const LodFade fade = lod_fade(layer.strands.size(), keep, lod_width_cap(st, lod));
        p.strands = n;
        p.points = std::max<std::uint32_t>(segs, 1) + 1;
        p.per_guide = st.segments + 1;
        p.segments = st.segments;
        p.authored_points = layer.authored.points_per_strand;
        p.style1 = {0.0f, st.root_width * fade.width_scale, st.tip_width * fade.width_scale, 0.0f};
        p.style2 = {fade.end, fade.band, 0.0f, 0.0f};
        return p;
    }
    const std::uint32_t full = strand_segments(st);
    const std::uint32_t segs = lod.max_segments ? std::min(lod.max_segments, full) : full;
    const LodFade fade = lod_fade(layer.strands.size(), keep, lod_width_cap(st, lod));
    const float width_scale = fade.width_scale;
    p.strands = n;
    p.points = std::max<std::uint32_t>(segs, 1) + 1;
    p.per_guide = st.segments + 1;
    p.segments = st.segments;
    const bool curl = st.curl_radius > 0 && st.curl_frequency > 0;
    p.style0 = {st.clump, st.clump_shape, st.curl_radius, 2.0f * kPi * st.curl_frequency * st.length};
    p.style1 = {std::max(st.frizz, 0.0f) * st.length, st.root_width * width_scale, st.tip_width * width_scale, curl ? 1.0f : 0.0f};
    p.style3 = {std::clamp(st.sub_clump, 0.0f, 1.0f), std::max(st.sub_clump_shape, 0.1f), 0.0f, 0.0f};
    p.style2 = {fade.end, fade.band, std::clamp(std::isfinite(st.curl_flatness) ? st.curl_flatness : 0.0f, 0.0f, 1.0f), 0.0f};
    return p;
}

void pack_gpu_authored(const Layer& layer, std::vector<Vec4>& out) {
    out.clear();
    if (!authored_usable(layer)) return;
    const AuthoredStrands& au = layer.authored;
    const Style& st = layer.style;
    const std::size_t n = layer.strands.size();
    const std::uint32_t pts = au.points_per_strand;
    out.reserve(n * (kGpuAuthoredHeaderVec4s + pts));
    const auto bits = [](std::uint32_t v) { return std::bit_cast<float>(v); };
    const auto rest_first = static_cast<std::uint32_t>(n * kGpuAuthoredHeaderVec4s);
    for (std::size_t si = 0; si < n; ++si) {
        const Strand& s = layer.strands[si];
        out.push_back({bits(s.guides[0]), bits(s.guides[1]), bits(s.guides[2]), bits(rest_first + static_cast<std::uint32_t>(si) * pts)});
        out.push_back({s.weights[0], s.weights[1], s.weights[2], s.width});
        out.push_back({st.root_color.x * s.color.x, st.root_color.y * s.color.y, st.root_color.z * s.color.z, 0.0f});
        out.push_back(strand_appearance(layer, s)); // ADR-2624
    }
    for (std::size_t si = 0; si < n; ++si) {
        const Vec3* sp = au.points.data() + si * pts;
        float a = 0.0f;
        for (std::uint32_t q = 0; q < pts; ++q) {
            if (q > 0) a += length(sp[q] - sp[q - 1]);
            out.push_back({sp[q].x, sp[q].y, sp[q].z, a});
        }
    }
}

void authored_gpu_reach(const Layer& layer, std::vector<float>& out) {
    out.clear();
    if (!authored_usable(layer)) return;
    const AuthoredStrands& au = layer.authored;
    const std::size_t per_guide = layer.style.segments + 1;
    const std::vector<Vec3> rest_guides = guide_points(layer);
    std::vector<Quat> rot;
    std::vector<Vec3> rest;
    std::vector<float> arc;
    authored_tables(layer, rest_guides, rot, rest, arc);
    const std::uint32_t pts = au.points_per_strand;
    out.assign(layer.strands.size(), 0.0f);
    for (std::size_t si = 0; si < layer.strands.size(); ++si) {
        const Strand& s = layer.strands[si];
        const Vec3* sp = au.points.data() + si * pts;
        float a = 0.0f, far = 0.0f;
        for (std::uint32_t q = 0; q < pts; ++q) {
            if (q > 0) a += length(sp[q] - sp[q - 1]);
            for (std::size_t k = 0; k < 3; ++k) {
                if (s.weights[k] == 0.0f) continue;
                const std::size_t base = std::size_t{s.guides[k]} * per_guide;
                const float* ga = arc.data() + base;
                std::size_t m = 0;
                while (m + 2 < per_guide && ga[m + 1] < a) ++m;
                const std::size_t m1 = std::min(m + 1, per_guide - 1);
                const float span = ga[m1] - ga[m];
                const float t = span > 1e-9f ? std::clamp((a - ga[m]) / span, 0.0f, 1.0f) : 0.0f;
                const Vec3 gr = a > ga[m1] ? rest[base + m1] : lerp3(rest[base + m], rest[base + m1], t);
                far = std::max(far, length(sp[q] - gr));
            }
        }
        out[si] = far;
    }
}

void authored_gpu_knots(const Layer& layer, std::span<const Vec3> guides, std::vector<Vec4>& out) {
    out.clear();
    const std::size_t per_guide = layer.style.segments + 1;
    if (!authored_usable(layer) || guides.size() < layer.guides.size() * per_guide) return;
    std::vector<Quat> rot;
    std::vector<Vec3> rest;
    std::vector<float> arc;
    authored_tables(layer, guides, rot, rest, arc);
    out.resize(rot.size() * kGpuAuthoredKnotVec4s);
    for (std::size_t k = 0; k < rot.size(); ++k) {
        out[k * 3 + 0] = {guides[k].x, guides[k].y, guides[k].z, arc[k]};
        out[k * 3 + 1] = {rot[k].x, rot[k].y, rot[k].z, rot[k].w};
        out[k * 3 + 2] = {rest[k].x, rest[k].y, rest[k].z, 0.0f};
    }
}

namespace {
float smooth01(float e0, float e1, float x) noexcept {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
// 1 inside [lo, hi], fading to 0 over `soft` outside it.
float band(float x, float lo, float hi, float soft) noexcept {
    return smooth01(lo - soft, lo, x) * (1.0f - smooth01(hi, hi + soft, x));
}
} // namespace

std::vector<float> region_mask(const Surface& surface, Region region, const Sphere& head, Vec3 forward) {
    std::vector<float> mask(surface.positions.size(), 0.0f);
    const Vec3 up{0, 1, 0};
    Vec3 fwd = forward - up * dot(forward, up);
    fwd = length(fwd) > 1e-6f ? normalize(fwd) : Vec3{0, 0, 1};
    const Vec3 side = normalize(cross(up, fwd));
    for (std::size_t i = 0; i < mask.size(); ++i) {
        const Vec3 d0 = surface.positions[i] - head.centre;
        const float len = length(d0);
        if (len < 1e-6f) continue;
        const Vec3 d = d0 * (1.0f / len);
        const float y = dot(d, up), z = dot(d, fwd), x = std::abs(dot(d, side));
        float m = 0;
        switch (region) {
        case Region::Scalp: {
            // Hairline: high over the forehead, dropping past the temples to the nape. The front
            // rises a further 0.15 so the forehead stays bare above the brows (ADR-2311: it used
            // to reach 1 cm from the brow roots).
            const float h = -0.35f + 0.7f * smooth01(-0.2f, 0.85f, z) + 0.15f * smooth01(0.75f, 0.95f, z);
            m = smooth01(h - 0.04f, h + 0.06f, y) * (1.0f - smooth01(0.55f, 0.8f, z) * smooth01(0.0f, -0.1f, y - 0.3f));
            break;
        }
        case Region::Eyebrows: m = smooth01(0.72f, 0.8f, z) * band(y, 0.2f, 0.27f, 0.02f) * band(x, 0.1f, 0.42f, 0.04f); break;
        case Region::Eyelashes: m = smooth01(0.75f, 0.82f, z) * band(y, 0.1f, 0.13f, 0.01f) * band(x, 0.14f, 0.38f, 0.03f); break;
        case Region::Moustache: m = smooth01(0.78f, 0.86f, z) * band(y, -0.36f, -0.27f, 0.03f) * band(x, 0.0f, 0.26f, 0.05f); break;
        case Region::Beard: {
            const float mouth = band(y, -0.5f, -0.36f, 0.03f) * band(x, 0.0f, 0.2f, 0.04f) * smooth01(0.75f, 0.85f, z);
            m = smooth01(0.0f, 0.25f, z) * band(y, -0.95f, -0.3f, 0.06f) * (1.0f - mouth);
            break;
        }
        case Region::Sideburns: m = smooth01(0.7f, 0.8f, x) * band(y, -0.3f, 0.12f, 0.05f) * band(z, -0.1f, 0.4f, 0.08f); break;
        case Region::Body:
        case Region::Custom: m = 1.0f; break;
        }
        mask[i] = std::clamp(m, 0.0f, 1.0f);
    }
    return mask;
}

std::vector<float> eye_region_mask(const Surface& surface, Region region, const Eyes& eyes, Vec3 forward) {
    if (region != Region::Eyebrows && region != Region::Eyelashes) return {};
    const float d = length(eyes.a - eyes.b);
    if (!(d > 1e-4f) || !std::isfinite(d)) return {};
    std::vector<float> mask(surface.positions.size(), 0.0f);
    const Vec3 up{0, 1, 0};
    Vec3 fwd = forward - up * dot(forward, up);
    fwd = length(fwd) > 1e-6f ? normalize(fwd) : Vec3{0, 0, 1};
    const Vec3 mid = (eyes.a + eyes.b) * 0.5f;
    const bool has_normals = surface.normals.size() == surface.positions.size();
    for (std::size_t i = 0; i < mask.size(); ++i) {
        const Vec3 q = surface.positions[i];
        // The nearer eye, and the eye frame: u outward from the nose, v up, w forward, all in
        // units of the distance between the eyes.
        const Vec3 e = length(q - eyes.a) < length(q - eyes.b) ? eyes.a : eyes.b;
        Vec3 out = e - mid;
        out = out - up * dot(out, up) - fwd * dot(out, fwd);
        out = length(out) > 1e-6f ? normalize(out) : Vec3{1, 0, 0};
        const Vec3 r = (q - e) * (1.0f / d);
        const float u = dot(r, out), v = dot(r, up), w = dot(r, fwd);
        const float facing = has_normals ? smooth01(0.0f, 0.35f, dot(surface.normals[i], fwd)) : 1.0f;
        float m = 0;
        if (region == Region::Eyebrows) {
            const float drop = 0.15f * std::max(u - 0.15f, 0.0f); // the tail runs down past the corner
            m = band(v + drop, 0.16f, 0.36f, 0.04f) * band(u, -0.24f, 0.42f, 0.06f) * smooth01(-0.05f, 0.08f, w);
        } else {
            m = band(v, 0.02f, 0.09f, 0.015f) * band(u, -0.16f, 0.2f, 0.03f) * smooth01(0.15f, 0.19f, w);
        }
        mask[i] = std::clamp(m * facing, 0.0f, 1.0f);
    }
    return mask;
}

Surface make_head_surface(float radius, std::uint32_t rings) {
    Surface s;
    rings = std::max<std::uint32_t>(rings, 4);
    const std::uint32_t segs = rings * 2;
    const float r = std::max(radius, 1e-3f);
    const Vec3 axes{r * 0.9f, r, r * 1.08f}; // narrower side to side, longer front to back
    for (std::uint32_t i = 0; i <= rings; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (std::uint32_t j = 0; j <= segs; ++j) {
            const float ph = 2.0f * kPi * static_cast<float>(j) / static_cast<float>(segs);
            const Vec3 u{std::sin(th) * std::sin(ph), std::cos(th), std::sin(th) * std::cos(ph)};
            s.positions.push_back({u.x * axes.x, u.y * axes.y, u.z * axes.z});
            const Vec3 n{u.x / axes.x, u.y / axes.y, u.z / axes.z};
            s.normals.push_back(normalize(n));
        }
    }
    const std::uint32_t row = segs + 1;
    for (std::uint32_t i = 0; i < rings; ++i)
        for (std::uint32_t j = 0; j < segs; ++j) {
            const std::uint32_t a = i * row + j, b = a + row;
            if (i != 0) s.indices.insert(s.indices.end(), {a, b, a + 1});
            if (i + 1 != rings) s.indices.insert(s.indices.end(), {a + 1, b, b + 1});
        }
    return s;
}

GroomStats stats(const Groom& groom) {
    GroomStats s;
    s.layers = static_cast<std::uint32_t>(groom.layers.size());
    for (const Layer& l : groom.layers) {
        s.guides += static_cast<std::uint32_t>(l.guides.size());
        s.strands += static_cast<std::uint32_t>(l.strands.size());
        s.points += static_cast<std::uint32_t>(l.strands.size()) * (strand_segments(l.style) + 1);
    }
    return s;
}

Result<void> validate(const Groom& groom) {
    auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    for (const Layer& l : groom.layers) {
        const Style& s = l.style;
        if (l.name.empty()) return err("?", "a layer needs a name");
        if (s.segments == 0 || s.segments > kMaxGuideSegments) return err(l.name, "segments must be 1..128");
        if (s.render_segments > kMaxRenderSegments) return err(l.name, "render_segments must be 0..255");
        if (!(s.length > 0) || !std::isfinite(s.length)) return err(l.name, "length must be positive");
        if (!(s.guide_spacing > 0)) return err(l.name, "guide_spacing must be positive");
        if (!(s.density >= 0) || !std::isfinite(s.density)) return err(l.name, "density must be zero or positive");
        if (!(s.root_width > 0) || !(s.tip_width > 0)) return err(l.name, "widths must be positive");
        if (!(s.length_variation >= 0 && s.length_variation < 1)) return err(l.name, "length_variation must be 0..1");
        if (!(s.edge_length >= 0) || !std::isfinite(s.edge_length)) return err(l.name, "edge_length must be zero or positive");
        if (!(s.clump >= 0 && s.clump <= 1)) return err(l.name, "clump must be 0..1");
        if (!(s.sub_clump >= 0 && s.sub_clump <= 1)) return err(l.name, "sub_clump must be 0..1");
        if (!(s.sub_clump_size >= 0) || !std::isfinite(s.sub_clump_size) || !std::isfinite(s.sub_clump_shape))
            return err(l.name, "sub_clump_size must be zero or positive");
        if (!(s.curl_flatness >= 0 && s.curl_flatness <= 1)) return err(l.name, "curl_flatness must be 0..1");
        if (!(s.curl_coherence >= 0 && s.curl_coherence <= 1)) return err(l.name, "curl_coherence must be 0..1");
        for (std::size_t i = 0; i < l.guides.size(); ++i) {
            const Guide& g = l.guides[i];
            if (g.points.size() != s.segments + 1)
                return err(l.name, std::format("guide {} has {} points, expected {}", i, g.points.size(), s.segments + 1));
            for (const Vec3 p : g.points)
                if (!finite(p)) return err(l.name, std::format("guide {} has a non-finite point", i));
            if (!finite(g.root) || !finite(g.normal)) return err(l.name, std::format("guide {} has a non-finite root", i));
            if (g.tie >= g.points.size()) return err(l.name, std::format("guide {} ties point {} of {}", i, g.tie, g.points.size()));
            if (g.leader != kNoLeader && (g.leader >= l.guides.size() || g.leader == i || l.guides[g.leader].leader != kNoLeader))
                return err(l.name, std::format("guide {} follows guide {}, which is not a leader", i, g.leader));
        }
        for (const Strand& st : l.strands)
            for (const std::uint32_t gi : st.guides)
                if (gi >= l.guides.size() || st.clump >= l.guides.size()) return err(l.name, "a strand names a missing guide");
        for (const Strand& st : l.strands)
            if (st.sub_seed != kNoSubSeed && st.sub_seed >= l.strands.size()) return err(l.name, "a strand sub-clumps toward a missing strand");
        // ADR-2304: authored strands.
        if (const AuthoredStrands& au = l.authored; !au.empty()) {
            if (au.points_per_strand < 2 || au.points_per_strand > kMaxRenderSegments + 1)
                return err(l.name, "authored points_per_strand must be 2..256");
            if (au.points.size() != l.strands.size() * au.points_per_strand)
                return err(l.name, std::format("authored strands hold {} points for {} strands of {}", au.points.size(), l.strands.size(),
                                               au.points_per_strand));
            if (au.points.size() > kMaxAuthoredPoints) return err(l.name, "too many authored points");
            if (au.frame_ref.size() != l.guides.size()) return err(l.name, "authored strands need a frame reference per guide");
            for (const std::uint32_t r : au.frame_ref)
                if (r >= l.guides.size()) return err(l.name, "an authored frame reference names a missing guide");
            if (!au.widths.empty() && au.widths.size() != l.strands.size()) return err(l.name, "authored widths must be one per strand");
            if (!au.colors.empty() && au.colors.size() != l.strands.size()) return err(l.name, "authored colours must be one per strand");
            for (const Vec3 p : au.points)
                if (!finite(p)) return err(l.name, "an authored strand has a non-finite point");
            for (const float w : au.widths)
                if (!(w > 0) || !std::isfinite(w)) return err(l.name, "authored widths must be positive");
            for (const Vec3 c : au.colors)
                if (!finite(c)) return err(l.name, "an authored strand has a non-finite colour");
        }
        if (!l.cache.empty()) { // ADR-2312
            const GuideCache& gc = l.cache;
            if (!(gc.fps > 0) || !std::isfinite(gc.fps) || gc.fps > 1000.0f) return err(l.name, "cache fps must be 0..1000");
            if (gc.offsets.size() > kMaxCacheOffsets) return err(l.name, "the guide cache is too large");
            if (gc.offsets.size() != std::size_t{gc.frames} * l.guides.size() * (s.segments + 1))
                return err(l.name, std::format("the guide cache holds {} offsets for {} frames of {} guides", gc.offsets.size(), gc.frames,
                                               l.guides.size()));
            for (const Vec3 p : gc.offsets)
                if (!finite(p)) return err(l.name, "the guide cache has a non-finite offset");
        }
        // ADR-1931: the authored rig.
        const LayerRig& rig = l.rig;
        if (rig.joints.size() > kMaxRigJoints) return err(l.name, std::format("the rig has {} joints, at most {}", rig.joints.size(), kMaxRigJoints));
        for (std::size_t j = 0; j < rig.joints.size(); ++j) {
            const HairJoint& hj = rig.joints[j];
            if (hj.parent != kNoJoint && hj.parent >= j) return err(l.name, std::format("rig joint {} comes before its parent", j));
            const Quat q = hj.rotation;
            if (!finite(hj.position) || !std::isfinite(q.x + q.y + q.z + q.w) || std::abs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.0f) > 1e-3f)
                return err(l.name, std::format("rig joint {} has a non-finite position or a rotation that is not unit length", j));
        }
        if (!rig.joints.empty() && (rig.chains_per_guide < 1 || rig.chains_per_guide > 2)) return err(l.name, "rig chains_per_guide must be 1 or 2");
        if (!rig.joints.empty() && !(rig.falloff > 0 && std::isfinite(rig.falloff))) return err(l.name, "rig falloff must be positive");
        if (!rig.clips.empty() && rig.joints.empty()) return err(l.name, "rig clips need rig joints");
        for (const RigClip& clip : rig.clips) {
            if (!(clip.duration > 0) || !std::isfinite(clip.duration)) return err(l.name, std::format("clip '{}' needs a positive duration", clip.name));
            float last = -1.0f;
            for (const RigKey& k : clip.keys) {
                if (!(k.time > last) || !(k.time <= clip.duration * (1.0f + 1e-5f)))
                    return err(l.name, std::format("clip '{}': keys must rise from 0 to its duration", clip.name));
                last = k.time;
                if (k.local.size() != rig.joints.size())
                    return err(l.name, std::format("clip '{}': a key has {} rotations for {} joints", clip.name, k.local.size(), rig.joints.size()));
                for (const Quat q : k.local)
                    if (!std::isfinite(q.x + q.y + q.z + q.w) || !(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w > 1e-6f))
                        return err(l.name, std::format("clip '{}' has a non-finite rotation", clip.name));
            }
        }
    }
    return {};
}

namespace {

json::Value vec(Vec3 v) { return json::Array{v.x, v.y, v.z}; }
json::Value quat(Quat q) { return json::Array{q.x, q.y, q.z, q.w}; }
Quat quat_of(const json::Value& v) {
    if (!v.is_array() || v.size() != 4) return Quat{NAN, NAN, NAN, NAN};
    return normalize(Quat{v[0].as_float(NAN), v[1].as_float(NAN), v[2].as_float(NAN), v[3].as_float(NAN)});
}
Vec3 vec_of(const json::Value& v, Vec3 fallback) {
    if (!v.is_array() || v.size() != 3) return fallback;
    return {v[0].as_float(fallback.x), v[1].as_float(fallback.y), v[2].as_float(fallback.z)};
}

// ADR-2304: authored strand points as base64 little-endian uint16 triples, quantised to the
// points' bounds (a 0.5 m groom: 7.6 um steps); widths and colours as base64 float32.
void put_u16(std::vector<std::uint8_t>& b, std::uint16_t v) { b.push_back(static_cast<std::uint8_t>(v)), b.push_back(static_cast<std::uint8_t>(v >> 8)); }
void put_f32(std::vector<std::uint8_t>& b, float f) {
    const auto u = std::bit_cast<std::uint32_t>(f);
    for (int k = 0; k < 4; ++k) b.push_back(static_cast<std::uint8_t>(u >> (8 * k)));
}
float get_f32(const std::uint8_t* p) {
    return std::bit_cast<float>(static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                                (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24));
}
// ADR-2312: guide cache offsets as base64 uint16 triples quantised to their bounds, like the
// authored points.
json::Value cache_json(const GuideCache& gc) {
    json::Value o = json::Value::object();
    Vec3 lo = gc.offsets.empty() ? Vec3{} : gc.offsets[0], hi = lo;
    for (const Vec3 p : gc.offsets) lo = min(lo, p), hi = max(hi, p);
    o.set("fps", gc.fps);
    o.set("frames", gc.frames);
    o.set("min", vec(lo));
    o.set("max", vec(hi));
    const Vec3 e = hi - lo;
    const auto q = [](float v, float l, float ext) {
        return static_cast<std::uint16_t>(ext > 0 ? std::lround(std::clamp((v - l) / ext, 0.0f, 1.0f) * 65535.0f) : 0);
    };
    std::vector<std::uint8_t> bytes;
    bytes.reserve(gc.offsets.size() * 6);
    for (const Vec3 p : gc.offsets) put_u16(bytes, q(p.x, lo.x, e.x)), put_u16(bytes, q(p.y, lo.y, e.y)), put_u16(bytes, q(p.z, lo.z, e.z));
    o.set("offsets", base64_encode(bytes));
    return o;
}
Result<void> cache_of(const json::Value& o, Layer& l) {
    GuideCache& gc = l.cache;
    const auto bad = [&](std::string_view what) { return make_error(ErrorCode::ParseError, std::format("groom layer '{}': cache {}", l.name, what)); };
    gc.fps = o["fps"].as_float(NAN);
    gc.frames = static_cast<std::uint32_t>(std::clamp<std::int64_t>(o["frames"].as_int(0), 0, 1 << 20));
    const Vec3 lo = vec_of(o["min"], {NAN, NAN, NAN}), hi = vec_of(o["max"], {NAN, NAN, NAN});
    std::vector<std::uint8_t> bytes;
    if (!base64_decode(o["offsets"].as_string_or(""), bytes) || bytes.size() % 6 != 0) return bad("offsets are not base64 uint16 triples");
    if (bytes.size() / 6 > kMaxCacheOffsets) return bad("offsets exceed the per-layer limit");
    const Vec3 e = (hi - lo) * (1.0f / 65535.0f);
    gc.offsets.resize(bytes.size() / 6);
    const auto u16 = [&](std::size_t at) { return static_cast<float>(bytes[at] | (bytes[at + 1] << 8)); };
    for (std::size_t i = 0; i < gc.offsets.size(); ++i)
        gc.offsets[i] = {lo.x + u16(i * 6) * e.x, lo.y + u16(i * 6 + 2) * e.y, lo.z + u16(i * 6 + 4) * e.z};
    return {};
}
json::Value authored_json(const AuthoredStrands& au) {
    json::Value o = json::Value::object();
    Vec3 lo = au.points.empty() ? Vec3{} : au.points[0], hi = lo;
    for (const Vec3 p : au.points) lo = min(lo, p), hi = max(hi, p);
    o.set("points_per_strand", au.points_per_strand);
    o.set("min", vec(lo));
    o.set("max", vec(hi));
    const Vec3 e = hi - lo;
    const auto q = [](float v, float l, float ext) {
        return static_cast<std::uint16_t>(ext > 0 ? std::lround(std::clamp((v - l) / ext, 0.0f, 1.0f) * 65535.0f) : 0);
    };
    std::vector<std::uint8_t> bytes;
    bytes.reserve(au.points.size() * 6);
    for (const Vec3 p : au.points) put_u16(bytes, q(p.x, lo.x, e.x)), put_u16(bytes, q(p.y, lo.y, e.y)), put_u16(bytes, q(p.z, lo.z, e.z));
    o.set("points", base64_encode(bytes));
    if (!au.widths.empty()) {
        bytes.clear();
        for (const float w : au.widths) put_f32(bytes, w);
        o.set("widths", base64_encode(bytes));
    }
    if (!au.colors.empty()) {
        bytes.clear();
        for (const Vec3 c : au.colors) put_f32(bytes, c.x), put_f32(bytes, c.y), put_f32(bytes, c.z);
        o.set("colors", base64_encode(bytes));
    }
    return o;
}
Result<void> authored_of(const json::Value& o, Layer& l) {
    AuthoredStrands& au = l.authored;
    const auto bad = [&](std::string_view what) { return make_error(ErrorCode::ParseError, std::format("groom layer '{}': authored {}", l.name, what)); };
    au.points_per_strand = static_cast<std::uint32_t>(std::clamp<std::int64_t>(o["points_per_strand"].as_int(0), 0, 1 << 16));
    const Vec3 lo = vec_of(o["min"], {NAN, NAN, NAN}), hi = vec_of(o["max"], {NAN, NAN, NAN});
    std::vector<std::uint8_t> bytes;
    if (!base64_decode(o["points"].as_string_or(""), bytes) || bytes.size() % 6 != 0) return bad("points are not base64 uint16 triples");
    if (bytes.size() / 6 > kMaxAuthoredPoints) return bad("points exceed the per-layer limit");
    const Vec3 e = (hi - lo) * (1.0f / 65535.0f);
    au.points.resize(bytes.size() / 6);
    const auto u16 = [&](std::size_t at) { return static_cast<float>(bytes[at] | (bytes[at + 1] << 8)); };
    for (std::size_t i = 0; i < au.points.size(); ++i)
        au.points[i] = {lo.x + u16(i * 6) * e.x, lo.y + u16(i * 6 + 2) * e.y, lo.z + u16(i * 6 + 4) * e.z};
    if (o["widths"].is_string()) {
        if (!base64_decode(o["widths"].as_string_or(""), bytes) || bytes.size() % 4 != 0) return bad("widths are not base64 float32");
        for (std::size_t i = 0; i + 3 < bytes.size(); i += 4) au.widths.push_back(get_f32(&bytes[i]));
    }
    if (o["colors"].is_string()) {
        if (!base64_decode(o["colors"].as_string_or(""), bytes) || bytes.size() % 12 != 0) return bad("colours are not base64 float32 triples");
        for (std::size_t i = 0; i + 11 < bytes.size(); i += 12) au.colors.push_back({get_f32(&bytes[i]), get_f32(&bytes[i + 4]), get_f32(&bytes[i + 8])});
    }
    if (au.points_per_strand < 2) return bad("points_per_strand must be at least 2");
    return rebind_authored_strands(l);
}

} // namespace

json::Value to_json(const Groom& groom) {
    json::Value doc = json::Value::object();
    doc.set("format", "gamut.groom");
    doc.set("version", 1);
    doc.set("name", groom.name);
    json::Value layers = json::Value::array();
    for (const Layer& l : groom.layers) {
        json::Value o = json::Value::object();
        o.set("name", l.name);
        o.set("region", std::string(region_name(l.region)));
        o.set("seed", l.seed);
        if (!l.strands.empty() || l.authored_strands) // ADR-1929
            o.set("strands", static_cast<std::int64_t>(l.strands.empty() ? l.authored_strands : l.strands.size()));
        const Style& s = l.style;
        json::Value st = json::Value::object();
        st.set("density", s.density);
        st.set("guide_spacing", s.guide_spacing);
        st.set("max_strands", s.max_strands);
        st.set("length", s.length);
        st.set("length_variation", s.length_variation);
        if (s.edge_length > 0) st.set("edge_length", s.edge_length);
        st.set("root_width", s.root_width);
        st.set("tip_width", s.tip_width);
        st.set("segments", s.segments);
        if (s.render_segments) st.set("render_segments", s.render_segments);
        st.set("comb", vec(s.comb));
        st.set("lift", s.lift);
        if (s.sweep != 0) st.set("sweep", s.sweep);
        if (s.drape != 0) st.set("drape", s.drape);
        st.set("droop", s.droop);
        st.set("collide", s.collide);
        st.set("clump", s.clump);
        st.set("clump_shape", s.clump_shape);
        if (s.sub_clump != 0) {
            st.set("sub_clump", s.sub_clump);
            st.set("sub_clump_shape", s.sub_clump_shape);
            st.set("sub_clump_size", s.sub_clump_size);
        }
        st.set("curl_radius", s.curl_radius);
        st.set("curl_frequency", s.curl_frequency);
        if (s.curl_flatness != 0) st.set("curl_flatness", s.curl_flatness);
        if (s.curl_coherence != 0) st.set("curl_coherence", s.curl_coherence); // ADR-2663
        st.set("frizz", s.frizz);
        st.set("root_color", vec(s.root_color));
        st.set("tip_color", vec(s.tip_color));
        st.set("color_variation", s.color_variation);
        o.set("style", std::move(st));
        json::Value guides = json::Value::array();
        for (const Guide& g : l.guides) {
            json::Value go = json::Value::object();
            go.set("triangle", g.triangle);
            go.set("bary", vec(g.bary));
            go.set("normal", vec(g.normal));
            json::Value pts = json::Value::array();
            for (const Vec3 p : g.points) pts.push(p.x), pts.push(p.y), pts.push(p.z);
            go.set("points", std::move(pts));
            if (g.tie > 0) go.set("tie", g.tie);
            if (g.leader != kNoLeader) go.set("leader", g.leader);
            if (g.group != 0) go.set("group", g.group); // ADR-2663
            guides.push(std::move(go));
        }
        o.set("guides", std::move(guides));
        if (!l.authored.empty()) o.set("authored", authored_json(l.authored)); // ADR-2304
        if (!l.cache.empty()) o.set("cache", cache_json(l.cache));                // ADR-2312
        if (!l.rig.joints.empty()) { // ADR-1931
            json::Value ro = json::Value::object();
            json::Value joints = json::Value::array();
            for (const HairJoint& j : l.rig.joints) {
                json::Value jo = json::Value::object();
                jo.set("position", vec(j.position));
                jo.set("rotation", quat(j.rotation));
                if (j.parent != kNoJoint) jo.set("parent", j.parent);
                joints.push(std::move(jo));
            }
            ro.set("joints", std::move(joints));
            ro.set("chains_per_guide", l.rig.chains_per_guide);
            ro.set("falloff", l.rig.falloff);
            json::Value clips = json::Value::array();
            for (const RigClip& c : l.rig.clips) {
                json::Value co = json::Value::object();
                co.set("name", c.name);
                co.set("duration", c.duration);
                co.set("loop", c.loop);
                json::Value keys = json::Value::array();
                for (const RigKey& k : c.keys) {
                    json::Value ko = json::Value::object();
                    ko.set("time", k.time);
                    json::Value rs = json::Value::array();
                    for (const Quat q : k.local) rs.push(q.x), rs.push(q.y), rs.push(q.z), rs.push(q.w);
                    ko.set("rotations", std::move(rs));
                    keys.push(std::move(ko));
                }
                co.set("keys", std::move(keys));
                clips.push(std::move(co));
            }
            ro.set("clips", std::move(clips));
            o.set("rig", std::move(ro));
        }
        layers.push(std::move(o));
    }
    doc.set("layers", std::move(layers));
    return doc;
}

Result<Groom> from_json(const json::Value& doc) {
    if (!doc.is_object() || doc["format"].as_string_or("") != "gamut.groom")
        return make_error(ErrorCode::ParseError, "groom: expected \"format\": \"gamut.groom\"");
    if (doc["version"].as_int(0) != 1) return make_error(ErrorCode::VersionMismatch, "groom: unsupported version");
    Groom g;
    g.name = doc["name"].as_string_or("");
    if (!doc["layers"].is_array()) return make_error(ErrorCode::ParseError, "groom: \"layers\" must be an array");
    for (const json::Value& lo : doc["layers"].as_array()) {
        Layer l;
        l.name = lo["name"].as_string_or("");
        const auto region = parse_region(lo["region"].as_string_or("custom"));
        if (!region) return make_error(ErrorCode::ParseError, std::format("groom layer '{}': unknown region", l.name));
        l.region = *region;
        l.seed = static_cast<std::uint32_t>(lo["seed"].as_int(1));
        l.authored_strands = static_cast<std::uint32_t>(std::clamp<std::int64_t>(lo["strands"].as_int(0), 0, 4000000));
        const json::Value& st = lo["style"];
        Style s = region_style(l.region);
        s.density = st["density"].as_float(s.density);
        s.guide_spacing = st["guide_spacing"].as_float(s.guide_spacing);
        s.max_strands = static_cast<std::uint32_t>(std::clamp<std::int64_t>(st["max_strands"].as_int(s.max_strands), 0, 4000000));
        s.length = st["length"].as_float(s.length);
        s.length_variation = st["length_variation"].as_float(s.length_variation);
        s.edge_length = st["edge_length"].as_float(s.edge_length);
        s.root_width = st["root_width"].as_float(s.root_width);
        s.tip_width = st["tip_width"].as_float(s.tip_width);
        s.segments = static_cast<std::uint32_t>(std::clamp<std::int64_t>(st["segments"].as_int(s.segments), 0, 1000));
        s.render_segments = static_cast<std::uint32_t>(std::clamp<std::int64_t>(st["render_segments"].as_int(0), 0, 1000));
        s.comb = vec_of(st["comb"], s.comb);
        s.lift = st["lift"].as_float(s.lift);
        s.sweep = st["sweep"].as_float(0.0f); // absent in files before ADR-1504
        s.drape = st["drape"].as_float(0.0f); // ADR-2626
        s.droop = st["droop"].as_float(s.droop);
        s.collide = st["collide"].as_bool(s.collide);
        s.clump = st["clump"].as_float(s.clump);
        s.clump_shape = st["clump_shape"].as_float(s.clump_shape);
        s.sub_clump = st["sub_clump"].as_float(s.sub_clump);
        s.sub_clump_shape = st["sub_clump_shape"].as_float(s.sub_clump_shape);
        s.sub_clump_size = st["sub_clump_size"].as_float(s.sub_clump_size);
        s.curl_radius = st["curl_radius"].as_float(s.curl_radius);
        s.curl_frequency = st["curl_frequency"].as_float(s.curl_frequency);
        s.curl_flatness = st["curl_flatness"].as_float(0.0f);
        s.curl_coherence = st["curl_coherence"].as_float(0.0f);
        s.frizz = st["frizz"].as_float(s.frizz);
        s.root_color = vec_of(st["root_color"], s.root_color);
        s.tip_color = vec_of(st["tip_color"], s.tip_color);
        s.color_variation = st["color_variation"].as_float(s.color_variation);
        l.style = s;
        if (lo["guides"].is_array())
            for (const json::Value& go : lo["guides"].as_array()) {
                Guide gd;
                gd.triangle = static_cast<std::uint32_t>(go["triangle"].as_int(0));
                gd.bary = vec_of(go["bary"], {1, 0, 0});
                gd.normal = vec_of(go["normal"], {0, 1, 0});
                const json::Value& pts = go["points"];
                if (pts.is_array())
                    for (std::size_t i = 0; i + 2 < pts.size(); i += 3)
                        gd.points.push_back({pts[i].as_float(NAN), pts[i + 1].as_float(NAN), pts[i + 2].as_float(NAN)});
                if (!gd.points.empty()) gd.root = gd.points[0];
                gd.tie = static_cast<std::uint32_t>(std::clamp<std::int64_t>(go["tie"].as_int(0), 0, 1 << 20));
                if (go["leader"].is_number())
                    gd.leader = static_cast<std::uint32_t>(std::clamp<std::int64_t>(go["leader"].as_int(-1), -1, 1 << 24));
                gd.group = static_cast<std::uint32_t>(std::clamp<std::int64_t>(go["group"].as_int(0), 0, 1 << 24));
                l.guides.push_back(std::move(gd));
            }
        if (const json::Value& ro = lo["rig"]; ro.is_object()) { // ADR-1931
            if (ro["joints"].is_array())
                for (const json::Value& jo : ro["joints"].as_array()) {
                    HairJoint j;
                    j.position = vec_of(jo["position"], {NAN, NAN, NAN});
                    j.rotation = quat_of(jo["rotation"]);
                    if (jo["parent"].is_number())
                        j.parent = static_cast<std::uint32_t>(std::clamp<std::int64_t>(jo["parent"].as_int(-1), -1, 1 << 24));
                    l.rig.joints.push_back(j);
                }
            l.rig.chains_per_guide = static_cast<std::uint32_t>(std::clamp<std::int64_t>(ro["chains_per_guide"].as_int(2), 0, 8));
            l.rig.falloff = ro["falloff"].as_float(1.0f);
            if (ro["clips"].is_array())
                for (const json::Value& co : ro["clips"].as_array()) {
                    RigClip c;
                    c.name = co["name"].as_string_or("");
                    c.duration = co["duration"].as_float(NAN);
                    c.loop = co["loop"].as_bool(true);
                    if (co["keys"].is_array())
                        for (const json::Value& ko : co["keys"].as_array()) {
                            RigKey k;
                            k.time = ko["time"].as_float(NAN);
                            const json::Value& rs = ko["rotations"];
                            if (rs.is_array())
                                for (std::size_t i = 0; i + 3 < rs.size(); i += 4)
                                    k.local.push_back(normalize(Quat{rs[i].as_float(NAN), rs[i + 1].as_float(NAN), rs[i + 2].as_float(NAN),
                                                                     rs[i + 3].as_float(NAN)}));
                            c.keys.push_back(std::move(k));
                        }
                    l.rig.clips.push_back(std::move(c));
                }
        }
        if (const json::Value& ao = lo["authored"]; ao.is_object()) // ADR-2304
            if (auto r = authored_of(ao, l); !r) return r.error();
        if (const json::Value& co = lo["cache"]; co.is_object()) // ADR-2312
            if (auto r = cache_of(co, l); !r) return r.error();
        g.layers.push_back(std::move(l));
    }
    if (auto v = validate(g); !v) return v.error();
    return g;
}

bool sample_guide_cache(const Layer& layer, float time, std::vector<Vec3>& pose) {
    const GuideCache& gc = layer.cache;
    const std::size_t per = layer.guides.size() * (layer.style.segments + 1);
    if (gc.empty() || per == 0 || gc.offsets.size() != std::size_t{gc.frames} * per || !(gc.fps > 0)) return false;
    float t = std::isfinite(time) ? time : 0.0f;
    const float d = gc.duration();
    if (d > 0) t = std::fmod(std::fmod(t, d) + d, d); // loops; negative times wrap too
    const float f = d > 0 ? t * gc.fps : 0.0f;
    const auto f0 = std::min<std::size_t>(static_cast<std::size_t>(f), gc.frames - 1);
    const std::size_t f1 = std::min<std::size_t>(f0 + 1, gc.frames - 1);
    const float w = std::clamp(f - static_cast<float>(f0), 0.0f, 1.0f);
    pose.resize(per);
    const Vec3* a = gc.offsets.data() + f0 * per;
    const Vec3* b = gc.offsets.data() + f1 * per;
    std::size_t k = 0;
    for (const Guide& g : layer.guides)
        for (const Vec3 p : g.points) {
            pose[k] = p + a[k] + (b[k] - a[k]) * w;
            ++k;
        }
    return true;
}

} // namespace gamut::groom
