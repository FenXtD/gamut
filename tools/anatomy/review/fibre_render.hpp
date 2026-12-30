// SPDX-License-Identifier: Apache-2.0
// Fibre renderer for the MIMIC review tool (ADR-0784): draws mimic::HairFibres as real curves over
// an already rasterised opaque scene, the way offline hair renderers do, so the groom can be judged
// as hair rather than as cards.
//
//  - Shadows: one deep opacity map per light (Kim and Neumann 2001; Yuksel and Keyser 2008's
//    layered variant): an orthographic map along the light that stores the depth of the first
//    fibre per texel and the projected fibre area in eight depth bins behind it (0.5 mm to 64 mm,
//    doubling). A point's transmittance is exp(-k * fibre area in front of it). The opaque body's
//    own shadow comes from the caller (`opaque_vis`).
//  - Coverage: every fibre segment is a screen-space ribbon of its true projected width. Each
//    pixel it touches gets the exact share of the pixel the fibre crosses (a box filter across the
//    fibre), so fibres far thinner than a pixel add up correctly instead of aliasing.
//  - Compositing: fragments are binned in 16x16 tiles, sorted front to back per pixel and
//    composited with early termination, so the outer fibres dominate as in real hair.
//  - Shading: the Chiang 2016 fibre BSDF (gamut/groom/fibre_bsdf.hpp) with absorption inverted
//    from the fibre colour, at the fragment's offset across the fibre (h), for every light; plus
//    a multiple-scattering term in the spirit of dual scattering (Zinke et al. 2008): light that
//    reaches a fibre through n fibres is forward-scattered (attenuated by the fibres' average
//    forward transmittance rather than blocked) and spread, then returned with the fibre's
//    multiple-scattering albedo; and a dim environment.
#pragma once
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/fibre_bsdf.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace review_fibre {

using gamut::math::Vec3;
namespace fb = gamut::groom::fibre;

struct Light {
    Vec3 dir;   // toward the light
    Vec3 rad;   // radiance scale, as the surface shading uses it
    bool opaque_shadow{false}; // also ask the caller's opaque shadow
};

struct Camera {
    Vec3 eye, fwd, right, up;
    float focal{1}; // 1 / tan(fov / 2), vertical
    int W{0}, H{0};
};

struct Look {
    float beta_m{0.2f}, beta_n{0.35f}, alpha_deg{2.5f};
    float shadow_k{0.4f};   // optical depth per unit of projected fibre area (fibres pass some light on)
    float ms{1.0f};         // multiple scattering strength
    Vec3 ambient{0.05f, 0.055f, 0.065f};
    float root_dark{0.35f}; // roots darker (scalp occlusion and the root tone)
    float tip_light{0.0f};  // tips lighter (from the groom's tips control)
    bool wide{true};        // integrate h for sub-pixel fibres (noise-free; 8 BSDF taps)
    float ellipse{1.25f};   // fibre cross-section axis ratio (ADR-1136); each fibre's axis turns by its index
};

// Deep opacity map along one light.
struct DeepMap {
    Vec3 lx, ly, lz; // lz toward the light; depth d = -dot(p, lz) grows away from the light
    float x0{0}, y0{0}, scale{1};
    int N{0};
    std::vector<float> front;          // first fibre depth per texel
    std::vector<std::array<float, 8>> bins;
    static constexpr float kEdges[9] = {0.0f, 0.0005f, 0.001f, 0.002f, 0.004f, 0.008f, 0.016f, 0.032f, 0.064f};

    // Projected fibre area (in units of texel area) between the light and p.
    [[nodiscard]] float area_before(Vec3 p) const {
        const float fx = (gamut::math::dot(p, lx) - x0) * scale - 0.5f, fy = (gamut::math::dot(p, ly) - y0) * scale - 0.5f;
        const float d = -gamut::math::dot(p, lz);
        const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
        const float ax = fx - float(ix), ay = fy - float(iy);
        float r = 0;
        for (int k = 0; k < 4; ++k) {
            const int x = ix + (k & 1), y = iy + (k >> 1);
            const float w = ((k & 1) ? ax : 1 - ax) * ((k >> 1) ? ay : 1 - ay);
            if (x < 0 || y < 0 || x >= N || y >= N || w <= 0) continue;
            const std::size_t t = std::size_t(y) * std::size_t(N) + std::size_t(x);
            const float rel = d - front[t];
            if (rel <= 0) continue;
            float a = 0;
            for (int b = 0; b < 8; ++b) {
                const float e0 = kEdges[b], e1 = kEdges[b + 1];
                if (rel >= e1) a += bins[t][std::size_t(b)];
                else {
                    a += bins[t][std::size_t(b)] * (rel - e0) / (e1 - e0);
                    break;
                }
            }
            if (rel > kEdges[8]) a += 0; // beyond the last bin everything counted
            r += w * a;
        }
        return r;
    }
};

struct Segs {
    std::vector<Vec3> P;     // posed points
    std::vector<float> R;    // radius per point
    std::vector<std::uint32_t> fibre_of_point;
    std::vector<std::uint32_t> seg; // segment start point index (segment = seg, seg + 1)
    std::vector<Vec3> T;     // smooth tangent per point (central differences), so highlights do
                             // not step from segment to segment
};

inline Segs segments(const gamut::anatomy::mimic::HairFibres& f, std::vector<Vec3> posed) {
    Segs s;
    s.P = std::move(posed);
    s.R = f.radius;
    s.fibre_of_point.resize(s.P.size());
    for (std::size_t i = 0; i + 1 < f.first.size(); ++i)
        for (std::uint32_t k = f.first[i]; k < f.first[i + 1]; ++k) {
            s.fibre_of_point[k] = std::uint32_t(i);
            if (k + 1 < f.first[i + 1]) s.seg.push_back(k);
        }
    s.T.resize(s.P.size());
    for (std::size_t i = 0; i + 1 < f.first.size(); ++i) {
        const std::uint32_t a = f.first[i], b = f.first[i + 1];
        for (std::uint32_t k = a; k < b; ++k) {
            const Vec3 d = s.P[std::min(k + 1, b - 1)] - s.P[k > a ? k - 1 : a];
            const float l = std::sqrt(gamut::math::dot(d, d));
            s.T[k] = l > 1e-12f ? d / l : Vec3{0, -1, 0};
        }
    }
    return s;
}

inline void parallel(int n, const std::function<void(int)>& fn) {
    const int T = std::max(1, int(std::thread::hardware_concurrency()));
    std::atomic<int> next{0};
    std::vector<std::thread> th;
    for (int t = 0; t < T; ++t)
        th.emplace_back([&] {
            for (int i; (i = next.fetch_add(1)) < n;) fn(i);
        });
    for (auto& t : th) t.join();
}

inline DeepMap build_deep_map(const Segs& s, Vec3 to_light, int N = 1536) {
    using namespace gamut::math;
    DeepMap M;
    M.N = N;
    M.lz = normalize(to_light);
    M.lx = normalize(cross(std::abs(M.lz.y) < 0.95f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}, M.lz));
    M.ly = cross(M.lz, M.lx);
    float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
    for (const Vec3& p : s.P) {
        const float a = dot(p, M.lx), b = dot(p, M.ly);
        bx0 = std::min(bx0, a), bx1 = std::max(bx1, a), by0 = std::min(by0, b), by1 = std::max(by1, b);
    }
    M.x0 = bx0 - 0.005f, M.y0 = by0 - 0.005f;
    M.scale = float(N) / (std::max(bx1 - bx0, by1 - by0) + 0.01f);
    M.front.assign(std::size_t(N) * std::size_t(N), 1e9f);
    M.bins.assign(std::size_t(N) * std::size_t(N), {});
    const float texel = 1.0f / M.scale;
    // Walk each segment in texel steps; each step deposits its projected area (2 r x step).
    const auto walk = [&](bool depth_pass) {
        for (const std::uint32_t k : s.seg) {
            const Vec3 a = s.P[k], b = s.P[k + 1];
            const float ax = (dot(a, M.lx) - M.x0) * M.scale, ay = (dot(a, M.ly) - M.y0) * M.scale, ad = -dot(a, M.lz);
            const float bx = (dot(b, M.lx) - M.x0) * M.scale, by = (dot(b, M.ly) - M.y0) * M.scale, bd = -dot(b, M.lz);
            const float len = std::hypot(bx - ax, by - ay);
            const int steps = std::max(1, int(std::ceil(len)));
            const float ra = s.R[k], rb = s.R[k + 1];
            for (int i = 0; i < steps; ++i) {
                const float t = (float(i) + 0.5f) / float(steps);
                const int x = int(ax + (bx - ax) * t), y = int(ay + (by - ay) * t);
                if (x < 0 || y < 0 || x >= N || y >= N) continue;
                const std::size_t ti = std::size_t(y) * std::size_t(N) + std::size_t(x);
                const float d = ad + (bd - ad) * t;
                if (depth_pass) {
                    M.front[ti] = std::min(M.front[ti], d);
                    continue;
                }
                const float area = 2.0f * (ra + (rb - ra) * t) * (len / float(steps)) * texel / (texel * texel);
                const float rel = d - M.front[ti];
                int bin = 0;
                while (bin < 7 && rel >= DeepMap::kEdges[bin + 1]) ++bin;
                M.bins[ti][std::size_t(bin)] += area;
            }
        }
    };
    walk(true);
    walk(false);
    return M;
}

struct Frag {
    std::uint32_t pixel; // within the tile
    float z;
    float cov;
    float u;   // along the segment
    float h;   // across the fibre, -1..1
    std::uint32_t seg;
};

// Composites the fibres over `col` (linear radiance) wherever they are in front of `depth`
// (view distance along fwd). Returns the fibre coverage per pixel (for masks).
inline std::vector<float> render(const gamut::anatomy::mimic::HairFibres& fib, const Segs& s, const Camera& cam,
                                 const std::vector<Light>& lights, const std::vector<const DeepMap*>& maps,
                                 const std::function<float(Vec3)>& opaque_vis, const Look& look, std::vector<Vec3>& col,
                                 const std::vector<float>& depth) {
    using namespace gamut::math;
    const int W = cam.W, H = cam.H;
    std::vector<float> alpha_out(std::size_t(W) * std::size_t(H), 0.0f);
    // Project points.
    const std::size_t np = s.P.size();
    std::vector<float> sx(np), sy(np), sz(np), sw(np);
    const float half_h = 0.5f * float(H);
    for (std::size_t i = 0; i < np; ++i) {
        const Vec3 d = s.P[i] - cam.eye;
        const float z = dot(d, cam.fwd);
        sz[i] = z;
        if (z < 0.02f) {
            sx[i] = sy[i] = -1e9f;
            continue;
        }
        const float k = cam.focal * half_h / z;
        sx[i] = 0.5f * float(W) + dot(d, cam.right) * k;
        sy[i] = half_h - dot(d, cam.up) * k;
        sw[i] = 2.0f * s.R[i] * k; // projected width in pixels
    }
    // Per-fibre shading constants: absorption from the fibre colour.
    const std::size_t nf = fib.fibres();
    std::vector<fb::Lobes> lobes(nf), tip_lobes(std::min(nf, fib.tip_color.size()));
    for (std::size_t f = 0; f < nf; ++f) {
        fb::Params p;
        p.beta_m = look.beta_m, p.beta_n = look.beta_n, p.alpha = look.alpha_deg * 3.14159265f / 180.0f;
        p.sigma_a = fb::absorption_from_color({fib.color[f][0], fib.color[f][1], fib.color[f][2]}, p.beta_n);
        // Oval fibres with their major axis at a hashed azimuth per fibre: glints sparkle fibre to fibre.
        p.ellipse = look.ellipse;
        p.ellipse_angle = float((std::uint32_t(f) * 2654435761u) >> 8) * (3.14159265f / 16777216.0f);
        lobes[f] = fb::prepare(p);
        if (f < fib.tip_color.size()) {
            p.sigma_a = fb::absorption_from_color({fib.tip_color[f][0], fib.tip_color[f][1], fib.tip_color[f][2]}, p.beta_n);
            tip_lobes[f] = fb::prepare(p);
        }
    }
    // Bin segments into tiles.
    constexpr int TS = 16;
    const int TX = (W + TS - 1) / TS, TY = (H + TS - 1) / TS;
    std::vector<std::vector<std::uint32_t>> tiles(std::size_t(TX) * std::size_t(TY));
    for (std::uint32_t si = 0; si < s.seg.size(); ++si) {
        const std::uint32_t a = s.seg[si], b = a + 1;
        if (sx[a] < -1e8f || sx[b] < -1e8f) continue;
        const float pad = 0.5f * std::max(sw[a], sw[b]) + 1.0f;
        const int x0 = std::max(0, int(std::floor(std::min(sx[a], sx[b]) - pad)) / TS), x1 = std::min(TX - 1, int(std::ceil(std::max(sx[a], sx[b]) + pad)) / TS);
        const int y0 = std::max(0, int(std::floor(std::min(sy[a], sy[b]) - pad)) / TS), y1 = std::min(TY - 1, int(std::ceil(std::max(sy[a], sy[b]) + pad)) / TS);
        if (x1 < x0 || y1 < y0) continue;
        for (int ty = y0; ty <= y1; ++ty)
            for (int tx = x0; tx <= x1; ++tx) tiles[std::size_t(ty) * std::size_t(TX) + std::size_t(tx)].push_back(si);
    }
    const auto hash = [](std::uint32_t x) {
        x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
        return float(x >> 8) / float(1u << 24);
    };
    parallel(TX * TY, [&](int ti) {
        const auto& list = tiles[std::size_t(ti)];
        if (list.empty()) return;
        const int tx = ti % TX, ty = ti / TX;
        const int px0 = tx * TS, py0 = ty * TS, px1 = std::min(W, px0 + TS), py1 = std::min(H, py0 + TS);
        std::vector<Frag> frags;
        frags.reserve(list.size() * 8);
        for (const std::uint32_t si : list) {
            const std::uint32_t a = s.seg[si], b = a + 1;
            const float ax = sx[a], ay = sy[a], bx = sx[b], by = sy[b];
            const float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
            const float pad = 0.5f * std::max(sw[a], sw[b]) + 1.0f;
            const int x0 = std::max(px0, int(std::floor(std::min(ax, bx) - pad))), x1 = std::min(px1 - 1, int(std::ceil(std::max(ax, bx) + pad)));
            const int y0 = std::max(py0, int(std::floor(std::min(ay, by) - pad))), y1 = std::min(py1 - 1, int(std::ceil(std::max(ay, by) + pad)));
            const float il = l2 > 1e-12f ? 1.0f / std::sqrt(l2) : 0.0f;
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float cx = float(x) + 0.5f - ax, cy = float(y) + 0.5f - ay;
                    float u = l2 > 1e-12f ? (cx * dx + cy * dy) / l2 : 0.0f;
                    // Each pixel belongs to one segment of a polyline: the one its foot falls on.
                    if (u < 0.0f || u >= 1.0f) {
                        if (!(l2 <= 1e-12f && u == 0.0f)) continue;
                    }
                    const float d = (cx * dy - cy * dx) * il; // signed distance across (pixels)
                    const float w = sw[a] + (sw[b] - sw[a]) * u;
                    // Box filter across the fibre: the share of the pixel's width the fibre covers.
                    // The pixel footprint across a diagonal segment is its projected width.
                    const float foot = 0.5f * (std::abs(dx) + std::abs(dy)) * il; // 0.5 .. 0.707
                    const float lo = std::max(d - 0.5f * w, -foot), hi = std::min(d + 0.5f * w, foot);
                    if (hi <= lo) continue;
                    const float cov = std::min(1.0f, (hi - lo) / (2.0f * foot));
                    const float z = sz[a] + (sz[b] - sz[a]) * u;
                    const std::size_t pi = std::size_t(y) * std::size_t(W) + std::size_t(x);
                    if (z >= depth[pi]) continue;
                    // Offset across the fibre: exact where the fibre spans pixels; for sub-pixel
                    // fibres any h in the pixel is equally likely, so it is drawn at random.
                    float h;
                    if (w > 1.5f) h = std::clamp(2.0f * d / w, -0.999f, 0.999f);
                    else h = look.wide ? 2.0f : 2.0f * hash(si * 9781u + std::uint32_t(pi) * 6271u) - 1.0f; // 2: integrate h
                    frags.push_back({std::uint32_t((y - py0) * TS + (x - px0)), z, cov, u, h, si});
                }
        }
        if (frags.empty()) return;
        std::sort(frags.begin(), frags.end(), [](const Frag& p, const Frag& q) { return p.pixel != q.pixel ? p.pixel < q.pixel : p.z < q.z; });
        for (std::size_t i = 0; i < frags.size();) {
            std::size_t j = i;
            while (j < frags.size() && frags[j].pixel == frags[i].pixel) ++j;
            const int x = px0 + int(frags[i].pixel % TS), y = py0 + int(frags[i].pixel / TS);
            const std::size_t pi = std::size_t(y) * std::size_t(W) + std::size_t(x);
            Vec3 acc{};
            float tr = 1.0f;
            for (std::size_t k = i; k < j && tr > 0.002f; ++k) {
                const Frag& fr = frags[k];
                const std::uint32_t a = s.seg[fr.seg], b = a + 1;
                const std::uint32_t fi = s.fibre_of_point[a];
                const Vec3 P = s.P[a] + (s.P[b] - s.P[a]) * fr.u;
                const Vec3 T = normalize(s.T[a] * (1.0f - fr.u) + s.T[b] * fr.u);
                const Vec3 V = normalize(cam.eye - P);
                const std::uint32_t f0 = fib.first[fi], f1 = fib.first[fi + 1];
                const float along = (float(a - f0) + fr.u) / float(std::max<std::uint32_t>(f1 - f0 - 1, 1));
                const auto shade = [&](const fb::Lobes& L, const Vec3 base) {
                fb::Rgb c{};
                for (std::size_t li = 0; li < lights.size(); ++li) {
                    const Light& lt = lights[li];
                    float n = maps[li] ? maps[li]->area_before(P) : 0.0f;
                    const float ov = lt.opaque_shadow && opaque_vis ? opaque_vis(P) : 1.0f;
                    // Single scattering: blocked by the fibres in front of the light.
                    const float t_single = std::exp(-look.shadow_k * n);
                    const fb::Rgb f = fr.h > 1.5f ? fb::eval_wide(L, T, V, lt.dir, true) : fb::eval(L, T, V, lt.dir, fr.h);
                    // Multiple scattering (dual scattering in spirit): light forward-scattered
                    // through n fibres, each passing on about the colour's share, spread
                    // diffusely and returned with the colour.
                    const fb::Rgb ms_t{std::pow(base.x, 0.5f * n) , std::pow(base.y, 0.5f * n), std::pow(base.z, 0.5f * n)};
                    const float tl = dot(T, lt.dir);
                    const float diffuse = std::sqrt(std::max(0.0f, 1 - tl * tl)) / 3.14159265f;
                    const fb::Rgb ms = ms_t * fb::Rgb{base.x, base.y, base.z} * (look.ms * diffuse * (1.0f - t_single * 0.5f));
                    const fb::Rgb tot = f * t_single + ms;
                    c = c + fb::Rgb{tot.r * lt.rad.x, tot.g * lt.rad.y, tot.b * lt.rad.z} * ov;
                }
                // Environment: the colour's diffuse share plus a dim sky seen in the R lobe.
                const fb::Rgb sky = fb::eval(L, T, V, normalize(Vec3{0, 1, 0.3f}), fr.h > 1.5f ? 0.0f : fr.h);
                const float occl = 0.35f + 0.65f * tr; // fibres behind other fibres see less sky
                c = c + fb::Rgb{look.ambient.x * (base.x + sky.r), look.ambient.y * (base.y + sky.g), look.ambient.z * (base.z + sky.b)} * occl;
                return c;
                };
                // Ombre (ADR-1800): the root colour blends to the fibre's tip colour along it.
                const Vec3 base{fib.color[fi][0], fib.color[fi][1], fib.color[fi][2]};
                const float ow = fi < fib.tip_color.size() ? gamut::anatomy::mimic::hair_ombre_weight(fib.ombre_shift, fib.ombre_contrast, along) : 0.0f;
                fb::Rgb c = ow < 0.999f ? shade(lobes[fi], base) : fb::Rgb{};
                if (ow > 0.001f) {
                    const Vec3 tb{fib.tip_color[fi][0], fib.tip_color[fi][1], fib.tip_color[fi][2]};
                    c = c * (1.0f - ow) + shade(tip_lobes[fi], tb) * ow;
                }
                // Roots sit in the scalp's shade and carry the darker root tone.
                const float rootk = 1.0f - look.root_dark * (1.0f - std::clamp(along / 0.12f, 0.0f, 1.0f));
                const float tipk = 1.0f + look.tip_light * std::clamp((along - 0.5f) / 0.5f, 0.0f, 1.0f);
                const float a2 = fr.cov;
                acc = acc + Vec3{c.r, c.g, c.b} * (tr * a2 * rootk * tipk);
                tr *= 1.0f - a2;
            }
            col[pi] = acc + col[pi] * tr;
            alpha_out[pi] = 1.0f - tr;
            i = j;
        }
    });
    return alpha_out;
}

} // namespace review_fibre
