// SPDX-License-Identifier: Apache-2.0
// MIMIC texture transfer (ADR-2407): a textured mesh's colour onto a baked body's skin map. Every
// skin texel is placed on the body through the template UVs, finds the nearest facing point of
// the mesh in a uniform grid, and samples the mesh's image there. The result is blended with
// MIMIC's own colour by distance, optionally keeping MIMIC's fine detail (a ratio to its low-pass
// colour), and texels the mesh does not reach are tinted by the mean scan / MIMIC ratio.
#include "gamut/anatomy/mimic_fit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gamut::anatomy::mimic {

namespace {

using math::Vec3;

float srgb_to_linear(float c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
std::uint8_t linear_to_srgb8(float c) noexcept {
    c = std::isfinite(c) ? std::clamp(c, 0.0f, 1.0f) : 0.0f;
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return std::uint8_t(std::lround(std::clamp(s, 0.0f, 1.0f) * 255.0f));
}

const std::array<float, 256>& srgb_table() {
    static const std::array<float, 256> t = [] {
        std::array<float, 256> a{};
        for (int i = 0; i < 256; ++i) a[std::size_t(i)] = srgb_to_linear(float(i) / 255.0f);
        return a;
    }();
    return t;
}

bool finite(Vec3 v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5), as
// barycentric weights of a, b and c.
std::array<float, 3> closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) noexcept {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return {1, 0, 0};
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return {0, 1, 0};
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        const float v = d1 / (d1 - d3);
        return {1 - v, v, 0};
    }
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return {0, 0, 1};
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        const float w = d2 / (d2 - d6);
        return {1 - w, 0, w};
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {0, 1 - w, w};
    }
    const float den = 1.0f / (va + vb + vc);
    const float v = vb * den, w = vc * den;
    return {1 - v - w, v, w};
}

// The mesh in the body's frame, bucketed in a uniform grid of `cell` metres.
struct MeshGrid {
    std::vector<Vec3> p;
    std::vector<std::array<std::uint32_t, 3>> tri;
    std::vector<Vec3> tn; // unit face normals
    float cell{0.01f};
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;

    static std::uint64_t key(int x, int y, int z) noexcept {
        const auto u = [](int v) { return std::uint64_t(std::uint32_t(v + (1 << 20)) & 0x1FFFFFu); };
        return u(x) | (u(y) << 21) | (u(z) << 42);
    }
    [[nodiscard]] int coord(float v) const noexcept { return int(std::floor(v / cell)); }

    void build(const TexturedMesh& m, const MeshPlacement& place, float cell_m) {
        cell = cell_m;
        p.resize(m.positions.size());
        for (std::size_t i = 0; i < p.size(); ++i) p[i] = place.apply(m.positions[i]);
        for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
            const std::uint32_t a = m.indices[t], b = m.indices[t + 1], c = m.indices[t + 2];
            if (a >= p.size() || b >= p.size() || c >= p.size()) continue;
            if (!finite(p[a]) || !finite(p[b]) || !finite(p[c])) continue;
            const Vec3 n = math::cross(p[b] - p[a], p[c] - p[a]);
            const float len = math::length(n);
            if (!(len > 1e-14f) || !std::isfinite(len)) continue;
            const Vec3 lo = math::min(p[a], math::min(p[b], p[c])), hi = math::max(p[a], math::max(p[b], p[c]));
            const int x0 = coord(lo.x), x1 = coord(hi.x), y0 = coord(lo.y), y1 = coord(hi.y), z0 = coord(lo.z), z1 = coord(hi.z);
            // A triangle across more than 4096 cells (a huge floor plane) is not skin: skip it.
            if (std::int64_t(x1 - x0 + 1) * (y1 - y0 + 1) * (z1 - z0 + 1) > 4096) continue;
            const auto id = std::uint32_t(tri.size());
            tri.push_back({a, b, c});
            tn.push_back(n / len);
            for (int x = x0; x <= x1; ++x)
                for (int y = y0; y <= y1; ++y)
                    for (int z = z0; z <= z1; ++z) cells[key(x, y, z)].push_back(id);
        }
    }

    // Nearest triangle point to q within max_d whose face normal agrees with n (|cos| >= facing).
    // Returns the triangle (or ~0u), its barycentric weights and the distance.
    std::uint32_t nearest(Vec3 q, Vec3 n, float max_d, float facing, std::array<float, 3>& bary, float& dist) const {
        std::uint32_t best = ~0u;
        float bd = max_d * max_d;
        const int cx = coord(q.x), cy = coord(q.y), cz = coord(q.z);
        for (int x = cx - 1; x <= cx + 1; ++x)
            for (int y = cy - 1; y <= cy + 1; ++y)
                for (int z = cz - 1; z <= cz + 1; ++z) {
                    const auto it = cells.find(key(x, y, z));
                    if (it == cells.end()) continue;
                    for (const std::uint32_t t : it->second) {
                        if (std::abs(math::dot(tn[t], n)) < facing) continue;
                        const auto& f = tri[t];
                        const std::array<float, 3> w = closest_on_triangle(q, p[f[0]], p[f[1]], p[f[2]]);
                        const Vec3 c = p[f[0]] * w[0] + p[f[1]] * w[1] + p[f[2]] * w[2];
                        const Vec3 d = c - q;
                        const float d2 = math::dot(d, d);
                        if (d2 < bd || (d2 == bd && t < best)) bd = d2, best = t, bary = w;
                    }
                }
        dist = std::sqrt(bd);
        return best;
    }
};

// Bilinear, wrapping, in linear RGB. Row 0 is v = 0.
Vec3 sample(const Texture& img, float u, float v) {
    const auto& lut = srgb_table();
    const float x = u * float(img.width) - 0.5f, y = v * float(img.height) - 0.5f;
    const float fx = std::floor(x), fy = std::floor(y);
    const float tx = x - fx, ty = y - fy;
    const auto wrap = [](long i, std::uint32_t n) { return std::size_t(((i % long(n)) + long(n)) % long(n)); };
    const auto at = [&](long ix, long iy) {
        const std::size_t o = (wrap(iy, img.height) * img.width + wrap(ix, img.width)) * 4;
        return Vec3{lut[img.rgba[o]], lut[img.rgba[o + 1]], lut[img.rgba[o + 2]]};
    };
    const long ix = long(fx), iy = long(fy);
    const Vec3 a = at(ix, iy) * (1 - tx) + at(ix + 1, iy) * tx;
    const Vec3 b = at(ix, iy + 1) * (1 - tx) + at(ix + 1, iy + 1) * tx;
    return a * (1 - ty) + b * ty;
}

// Weighted box blur (normalised convolution) of `value` by weight `w` over a W x H grid, radius r
// texels, twice in x and y (close to a Gaussian). Texels with no weight in reach stay 0.
std::vector<Vec3> weighted_blur(const std::vector<Vec3>& value, const std::vector<float>& w, int W, int H, int r) {
    std::vector<Vec3> num(value.size());
    std::vector<float> den(w);
    for (std::size_t i = 0; i < value.size(); ++i) num[i] = value[i] * w[i];
    std::vector<Vec3> tn(value.size());
    std::vector<float> td(value.size());
    const auto pass = [&](bool horizontal) {
        const int lines = horizontal ? H : W, len = horizontal ? W : H;
        for (int l = 0; l < lines; ++l) {
            Vec3 sn{};
            float sd = 0;
            const auto idx = [&](int i) { return horizontal ? std::size_t(l) * std::size_t(W) + std::size_t(i) : std::size_t(i) * std::size_t(W) + std::size_t(l); };
            for (int i = 0; i <= std::min(r, len - 1); ++i) sn = sn + num[idx(i)], sd += den[idx(i)];
            for (int i = 0; i < len; ++i) {
                tn[idx(i)] = sn, td[idx(i)] = sd;
                const int add = i + r + 1, sub = i - r;
                if (add < len) sn = sn + num[idx(add)], sd += den[idx(add)];
                if (sub >= 0) sn = sn - num[idx(sub)], sd -= den[idx(sub)];
            }
        }
        num.swap(tn);
        den.swap(td);
    };
    for (int k = 0; k < 2; ++k) pass(true), pass(false);
    std::vector<Vec3> out(value.size());
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = den[i] > 1e-6f ? num[i] / den[i] : Vec3{};
    return out;
}

} // namespace

MeshPlacement placement_of(const ConformResult& r) noexcept {
    return MeshPlacement{r.scale, r.rotation, r.offset, r.height_scale};
}

TextureTransferResult transfer_texture(Body& body, const TexturedMesh& mesh, const TextureTransferOptions& options) {
    TextureTransferResult res;
    const auto t0 = std::chrono::steady_clock::now();
    if (body.parts.empty() || body.parts[0].base_color_texture < 0 ||
        std::size_t(body.parts[0].base_color_texture) >= body.textures.size()) {
        res.error = "the body has no baked skin map (call bake_materials first)";
        return res;
    }
    Texture& map = body.textures[std::size_t(body.parts[0].base_color_texture)];
    const int W = int(map.width), H = int(map.height);
    if (W <= 0 || H <= 0 || map.rgba.size() != std::size_t(W) * std::size_t(H) * 4) {
        res.error = "the skin map is empty";
        return res;
    }
    if (mesh.indices.size() < 3 || mesh.positions.empty()) {
        res.error = "the mesh has no triangles";
        return res;
    }
    if (mesh.uvs.size() != mesh.positions.size()) {
        res.error = "the mesh needs one UV per position";
        return res;
    }
    if (mesh.image.width == 0 || mesh.image.height == 0 ||
        mesh.image.rgba.size() != std::size_t(mesh.image.width) * mesh.image.height * 4) {
        res.error = "the mesh has no image";
        return res;
    }
    if (body.uvs.size() != body.positions.size() || body.normals.size() != body.positions.size()) {
        res.error = "the body has no UVs";
        return res;
    }
    const auto clampf = [](float v, float lo, float hi, float def) { return std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
    const float max_d = clampf(options.max_distance_mm, 3.0f, 100.0f, 12.0f) * 0.001f;
    const float facing = clampf(options.min_facing, 0.0f, 1.0f, 0.3f);
    const float keep = clampf(options.keep_detail, 0.0f, 1.0f, 0.0f);
    const float detail_m = clampf(options.detail_mm, 2.0f, 40.0f, 8.0f) * 0.001f;

    // The body surface the texels sit on, posed like the mesh when asked.
    std::vector<Vec3> P = body.positions, N = body.normals;
    if (!options.pose_turns.empty()) {
        if (options.pose_turns.size() != body.joints.size()) {
            res.error = "pose_turns must have one turn per joint";
            return res;
        }
        skin(body, pose_from_turns(body.joints, options.pose_turns), P, N);
    }

    MeshGrid grid;
    grid.build(mesh, options.placement, max_d);
    if (grid.tri.empty()) {
        res.error = "the mesh has no usable triangles";
        return res;
    }

    const BodyPart& skin_part = body.parts[0];
    const std::size_t first = skin_part.first_index;
    const std::size_t last = std::min(body.indices.size(), first + skin_part.index_count);
    const std::size_t texels = std::size_t(W) * std::size_t(H);
    // Per texel: inside a skin triangle, the scan colour, its weight and distance.
    std::vector<std::uint8_t> inside(texels, 0);
    std::vector<Vec3> scan(texels);
    std::vector<float> weight(texels, 0.0f), dist(texels, 0.0f);

    const unsigned hw = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (unsigned k = 0; k < hw; ++k) {
        // Each worker owns a band of rows, so no texel is written by two workers.
        const int r0 = int(std::int64_t(H) * k / hw), r1 = int(std::int64_t(H) * (k + 1) / hw);
        pool.emplace_back([&, r0, r1] {
            for (std::size_t t = first; t + 2 < last; t += 3) {
                const std::uint32_t ia = body.indices[t], ib = body.indices[t + 1], ic = body.indices[t + 2];
                if (ia >= P.size() || ib >= P.size() || ic >= P.size()) continue;
                const auto& ua = body.uvs[ia];
                const auto& ub = body.uvs[ib];
                const auto& uc = body.uvs[ic];
                const float ax = ua[0] * float(W), ay = ua[1] * float(H), bx = ub[0] * float(W), by = ub[1] * float(H);
                const float cx = uc[0] * float(W), cy = uc[1] * float(H);
                const float den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
                if (!(std::abs(den) > 1e-12f)) continue;
                const int x0 = std::max(0, int(std::floor(std::min({ax, bx, cx})))), x1 = std::min(W - 1, int(std::ceil(std::max({ax, bx, cx}))));
                const int y0 = std::max(r0, int(std::floor(std::min({ay, by, cy})))), y1 = std::min(r1 - 1, int(std::ceil(std::max({ay, by, cy}))));
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                        const float wa = ((by - cy) * (px - cx) + (cx - bx) * (py - cy)) / den;
                        const float wb = ((cy - ay) * (px - cx) + (ax - cx) * (py - cy)) / den;
                        const float wc = 1.0f - wa - wb;
                        constexpr float e = -1e-4f;
                        if (wa < e || wb < e || wc < e) continue;
                        const std::size_t i = std::size_t(y) * std::size_t(W) + std::size_t(x);
                        if (inside[i]) continue;
                        inside[i] = 1;
                        const Vec3 q = P[ia] * wa + P[ib] * wb + P[ic] * wc;
                        Vec3 n = N[ia] * wa + N[ib] * wb + N[ic] * wc;
                        const float nl = math::length(n);
                        if (!(nl > 1e-8f) || !finite(q)) continue;
                        n = n / nl;
                        std::array<float, 3> bc{};
                        float d = 0;
                        const std::uint32_t hit = grid.nearest(q, n, max_d, facing, bc, d);
                        if (hit == ~0u) continue;
                        const auto& f = grid.tri[hit];
                        const auto& sa = mesh.uvs[f[0]];
                        const auto& sb = mesh.uvs[f[1]];
                        const auto& sc = mesh.uvs[f[2]];
                        const float su = sa[0] * bc[0] + sb[0] * bc[1] + sc[0] * bc[2];
                        const float sv = sa[1] * bc[0] + sb[1] * bc[1] + sc[1] * bc[2];
                        if (!std::isfinite(su) || !std::isfinite(sv)) continue;
                        scan[i] = sample(mesh.image, su, sv);
                        // Full weight to half the reach, then a linear fade to none at max_d.
                        weight[i] = std::clamp((max_d - d) / (0.5f * max_d), 0.0f, 1.0f);
                        dist[i] = d;
                    }
            }
        });
    }
    for (std::thread& th : pool) th.join();

    // MIMIC's colour, linear.
    const auto& lut = srgb_table();
    std::vector<Vec3> mimic(texels);
    for (std::size_t i = 0; i < texels; ++i) mimic[i] = Vec3{lut[map.rgba[i * 4]], lut[map.rgba[i * 4 + 1]], lut[map.rgba[i * 4 + 2]]};

    std::size_t in_count = 0, covered = 0;
    double dsum = 0, wsum = 0;
    std::array<double, 3> ssum{}, msum{};
    for (std::size_t i = 0; i < texels; ++i) {
        if (!inside[i]) continue;
        ++in_count;
        if (weight[i] > 0.5f) ++covered;
        if (weight[i] > 0) {
            dsum += double(dist[i]) * weight[i], wsum += weight[i];
            for (int c = 0; c < 3; ++c) ssum[std::size_t(c)] += double(scan[i][c]) * weight[i], msum[std::size_t(c)] += double(mimic[i][c]) * weight[i];
        }
    }
    if (in_count == 0) {
        res.error = "the skin map has no texels inside skin triangles";
        return res;
    }
    res.coverage = float(double(covered) / double(in_count));
    res.mean_distance_mm = wsum > 0 ? float(dsum / wsum * 1000.0) : 0.0f;
    Vec3 tint{1, 1, 1};
    if (options.tint_uncovered && wsum > 0)
        for (int c = 0; c < 3; ++c) tint[c] = std::clamp(float(ssum[std::size_t(c)] / std::max(msum[std::size_t(c)], 1e-9)), 0.2f, 5.0f);
    res.tint = {tint.x, tint.y, tint.z};

    // Keep MIMIC's detail: the scan's low-pass colour times MIMIC's ratio to its own low pass.
    std::vector<Vec3> scan_lo, mimic_lo;
    if (keep > 0) {
        double a3 = 0, a2 = 0;
        for (std::size_t t = first; t + 2 < last; t += 3) {
            const std::uint32_t ia = body.indices[t], ib = body.indices[t + 1], ic = body.indices[t + 2];
            if (ia >= P.size() || ib >= P.size() || ic >= P.size()) continue;
            a3 += 0.5 * double(math::length(math::cross(body.positions[ib] - body.positions[ia], body.positions[ic] - body.positions[ia])));
            const auto& ua = body.uvs[ia];
            const auto& ub = body.uvs[ib];
            const auto& uc = body.uvs[ic];
            a2 += 0.5 * std::abs(double(ub[0] - ua[0]) * (uc[1] - ua[1]) - double(uc[0] - ua[0]) * (ub[1] - ua[1])) * W * H;
        }
        const float metres_per_texel = a2 > 0 ? float(std::sqrt(a3 / a2)) : 0.001f;
        const int r = std::clamp(int(std::lround(detail_m / std::max(metres_per_texel, 1e-6f) * 0.5f)), 1, 64);
        std::vector<float> in_w(texels);
        for (std::size_t i = 0; i < texels; ++i) in_w[i] = inside[i] ? 1.0f : 0.0f;
        scan_lo = weighted_blur(scan, weight, W, H, r);
        mimic_lo = weighted_blur(mimic, in_w, W, H, r);
    }

    std::vector<Vec3> out(texels);
    for (std::size_t i = 0; i < texels; ++i) {
        if (!inside[i]) continue;
        const Vec3 base{mimic[i].x * tint.x, mimic[i].y * tint.y, mimic[i].z * tint.z};
        Vec3 s = scan[i];
        if (keep > 0 && weight[i] > 0) {
            const Vec3 lo = mimic_lo[i];
            Vec3 detailed{};
            for (int c = 0; c < 3; ++c) detailed[c] = scan_lo[i][c] * (mimic[i][c] / std::max(lo[c], 1e-4f));
            s = s * (1 - keep) + detailed * keep;
        }
        out[i] = base * (1 - weight[i]) + s * weight[i];
        map.rgba[i * 4 + 0] = linear_to_srgb8(out[i].x);
        map.rgba[i * 4 + 1] = linear_to_srgb8(out[i].y);
        map.rgba[i * 4 + 2] = linear_to_srgb8(out[i].z);
    }
    // Refill the padding around UV islands from the new colours (as the bake grows them), so
    // bilinear and mip sampling at seams still finds skin colour: 4 rings of neighbours.
    std::vector<std::uint8_t> have = inside;
    for (int ring = 0; ring < 4; ++ring) {
        std::vector<std::uint8_t> next = have;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const std::size_t i = std::size_t(y) * std::size_t(W) + std::size_t(x);
                if (have[i]) continue;
                int n = 0;
                std::array<int, 3> sum{};
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                        const std::size_t j = std::size_t(ny) * std::size_t(W) + std::size_t(nx);
                        if (!have[j]) continue;
                        for (int c = 0; c < 3; ++c) sum[std::size_t(c)] += map.rgba[j * 4 + std::size_t(c)];
                        ++n;
                    }
                if (n == 0) continue;
                for (int c = 0; c < 3; ++c) map.rgba[i * 4 + std::size_t(c)] = std::uint8_t((sum[std::size_t(c)] + n / 2) / n);
                next[i] = 1;
            }
        have.swap(next);
    }
    res.ok = true;
    res.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

} // namespace gamut::anatomy::mimic
