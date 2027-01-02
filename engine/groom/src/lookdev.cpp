// SPDX-License-Identifier: Apache-2.0
// Offline hair look development render (ADR-2661). See lookdev.hpp for the method.
#include "gamut/groom/lookdev.hpp"

#include "gamut/groom/fibre_bsdf.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <thread>

namespace gamut::groom {
namespace {

using math::Vec3;
using math::Vec4;

constexpr float kInf = std::numeric_limits<float>::infinity();

template <class F> void parallel(unsigned threads, std::size_t n, std::size_t grain, F&& f) {
    if (n == 0) return;
    const unsigned t = std::max(1u, threads);
    if (t == 1 || n <= grain) {
        for (std::size_t b = 0; b < n; b += grain) f(b, std::min(n, b + grain));
        return;
    }
    std::atomic<std::size_t> next{0};
    const auto run = [&] {
        for (;;) {
            const std::size_t b = next.fetch_add(grain);
            if (b >= n) return;
            f(b, std::min(n, b + grain));
        }
    };
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < t; ++i) pool.emplace_back(run);
    run();
    for (std::thread& th : pool) th.join();
}

Vec3 lerp(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }
float saturate(float v) { return std::clamp(v, 0.0f, 1.0f); }

// ---------------------------------------------------------------------------------------------
// Resampled strands: Catmull-Rom points with widths, colours and per-point attributes.

struct Curves {
    std::vector<Vec4> p;               // xyz, width (m)
    std::vector<float> u;              // 0 root .. 1 tip along the source strand
    std::vector<std::uint32_t> first;  // per curve, first point; first.back() = p.size()
    std::vector<std::uint32_t> strand; // per curve, the source strand
    std::vector<std::uint32_t> layer;  // per curve, the source buffer
};

Vec3 catmull(Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, float t) {
    const float t2 = t * t, t3 = t2 * t;
    return (p1 * 2.0f + (p2 - p0) * t + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) * 0.5f;
}

struct Proj {
    float x, y, w;
    bool ok;
};
Proj project(const math::Mat4& vp, Vec3 p, float fw, float fh) {
    const Vec4 c = vp * Vec4{p.x, p.y, p.z, 1.0f};
    if (!(c.w > 1e-4f)) return {0, 0, 0, false};
    const float iw = 1.0f / c.w;
    return {(c.x * iw * 0.5f + 0.5f) * fw, (0.5f - c.y * iw * 0.5f) * fh, c.w, true};
}

void resample(Curves& c, std::uint32_t layer, const StrandBuffer& sb, const math::Mat4& vp, float fw, float fh, float max_pixels) {
    const std::uint32_t pps = sb.points_per_strand;
    if (pps < 2 || sb.points.size() < std::size_t(sb.strands) * pps) return;
    for (std::uint32_t s = 0; s < sb.strands; ++s) {
        const Vec4* q = sb.points.data() + std::size_t(s) * pps;
        // Drawn points: up to the first zero width (review renders hide the rest that way).
        std::uint32_t n = 0;
        while (n < pps && q[n].w > 0.0f) ++n;
        if (n < 2) continue;
        c.first.push_back(std::uint32_t(c.p.size()));
        c.strand.push_back(s);
        c.layer.push_back(layer);
        const float inv = 1.0f / float(pps - 1);
        for (std::uint32_t j = 0; j + 1 < n; ++j) {
            const Vec3 p0 = q[j ? j - 1 : 0].xyz(), p1 = q[j].xyz(), p2 = q[j + 1].xyz(), p3 = q[std::min(j + 2, n - 1)].xyz();
            const Proj a = project(vp, p1, fw, fh), b = project(vp, p2, fw, fh);
            float px = 1.0f;
            if (a.ok && b.ok) px = std::hypot(b.x - a.x, b.y - a.y);
            const int pieces = std::clamp(int(std::ceil(px / std::max(max_pixels, 0.5f))), 1, 8);
            for (int k = 0; k < pieces; ++k) {
                const float t = float(k) / float(pieces);
                const Vec3 p = k == 0 ? p1 : catmull(p0, p1, p2, p3, t);
                c.p.push_back(Vec4{p.x, p.y, p.z, q[j].w + (q[j + 1].w - q[j].w) * t});
                c.u.push_back((float(j) + t) * inv);
            }
        }
        c.p.push_back(q[n - 1]);
        c.u.push_back(float(n - 1) * inv);
    }
}

// ---------------------------------------------------------------------------------------------
// Light-space maps: opaque depth and a deep opacity map of the hair.

constexpr std::array<float, 10> kLayerEnd{0.0015f, 0.004f, 0.008f, 0.014f, 0.022f, 0.035f, 0.055f, 0.08f, 0.12f, 0.2f};
constexpr int kLayers = int(kLayerEnd.size());

struct ShadowMap {
    Vec3 dir{}, ax{}, ay{};
    float x0{0}, y0{0}, z0{0}, texel{1}; // world metres per texel
    int res{0};
    std::vector<float> mesh;  // depth along dir (m) of the nearest opaque surface
    std::vector<float> front; // of the nearest hair
    std::vector<float> cum;   // res * res * kLayers cumulative fibre crossings

    void to_map(Vec3 p, float& x, float& y, float& z) const {
        x = (math::dot(p, ax) - x0) / texel;
        y = (math::dot(p, ay) - y0) / texel;
        z = math::dot(p, dir) - z0;
    }

    float fibres_at(int i, float z) const {
        const float f = front[std::size_t(i)];
        if (!(f < kInf)) return 0.0f;
        const float d = z - f;
        if (d <= 0.0f) return 0.0f;
        const float* c = cum.data() + std::size_t(i) * kLayers;
        float start = 0.0f, below = 0.0f;
        for (int k = 0; k < kLayers; ++k) {
            const float end = kLayerEnd[std::size_t(k)];
            if (d < end) return below + (c[k] - below) * (d - start) / (end - start);
            below = c[k];
            start = end;
        }
        return c[kLayers - 1];
    }

    // Fibre crossings between p and the light, bilinear over the four texels.
    float fibres(Vec3 p, float bias) const {
        if (front.empty()) return 0.0f;
        float x, y, z;
        to_map(p, x, y, z);
        x -= 0.5f, y -= 0.5f;
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const float fx = x - float(ix), fy = y - float(iy);
        float sum = 0.0f;
        for (int k = 0; k < 4; ++k) {
            const int tx = ix + (k & 1), ty = iy + (k >> 1);
            if (tx < 0 || ty < 0 || tx >= res || ty >= res) continue;
            const float wgt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
            sum += wgt * fibres_at(ty * res + tx, z - bias);
        }
        return sum;
    }

    // Opaque visibility 0..1, 3x3 percentage-closer filtered.
    float visible(Vec3 p, float bias) const {
        if (mesh.empty()) return 1.0f;
        float x, y, z;
        to_map(p, x, y, z);
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        float lit = 0.0f;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const int tx = std::clamp(ix + dx, 0, res - 1), ty = std::clamp(iy + dy, 0, res - 1);
                lit += z - bias <= mesh[std::size_t(ty) * res + tx] ? 1.0f : 0.0f;
            }
        return lit / 9.0f;
    }
};

void raster_depth_triangle(ShadowMap& m, const float (&x)[3], const float (&y)[3], const float (&z)[3]) {
    const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (std::abs(area) < 1e-12f) return;
    const int x0 = std::max(0, int(std::floor(std::min({x[0], x[1], x[2]})))), x1 = std::min(m.res - 1, int(std::ceil(std::max({x[0], x[1], x[2]}))));
    const int y0 = std::max(0, int(std::floor(std::min({y[0], y[1], y[2]})))), y1 = std::min(m.res - 1, int(std::ceil(std::max({y[0], y[1], y[2]}))));
    for (int py = y0; py <= y1; ++py)
        for (int px = x0; px <= x1; ++px) {
            const float cx = float(px) + 0.5f, cy = float(py) + 0.5f;
            const float w0 = ((x[1] - cx) * (y[2] - cy) - (x[2] - cx) * (y[1] - cy)) / area;
            const float w1 = ((x[2] - cx) * (y[0] - cy) - (x[0] - cx) * (y[2] - cy)) / area;
            const float w2 = 1 - w0 - w1;
            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
            float& d = m.mesh[std::size_t(py) * m.res + px];
            d = std::min(d, w0 * z[0] + w1 * z[1] + w2 * z[2]);
        }
}

ShadowMap build_shadow(Vec3 dir, int res, Vec3 lo, Vec3 hi, const Curves& cv, std::span<const LookdevMesh> meshes) {
    ShadowMap m;
    m.dir = math::normalize(dir);
    const Vec3 up = std::abs(m.dir.y) < 0.95f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    m.ax = math::normalize(math::cross(up, m.dir));
    m.ay = math::cross(m.dir, m.ax);
    float bx0 = kInf, bx1 = -kInf, by0 = kInf, by1 = -kInf, bz0 = kInf;
    for (int k = 0; k < 8; ++k) {
        const Vec3 c{(k & 1) ? hi.x : lo.x, (k & 2) ? hi.y : lo.y, (k & 4) ? hi.z : lo.z};
        const float x = math::dot(c, m.ax), y = math::dot(c, m.ay), z = math::dot(c, m.dir);
        bx0 = std::min(bx0, x), bx1 = std::max(bx1, x), by0 = std::min(by0, y), by1 = std::max(by1, y), bz0 = std::min(bz0, z);
    }
    m.res = res;
    m.texel = std::max(bx1 - bx0, by1 - by0) * 1.02f / float(res);
    m.x0 = (bx0 + bx1) * 0.5f - m.texel * float(res) * 0.5f;
    m.y0 = (by0 + by1) * 0.5f - m.texel * float(res) * 0.5f;
    m.z0 = bz0 - 0.01f;
    const std::size_t n = std::size_t(res) * res;
    m.mesh.assign(n, kInf);
    for (const LookdevMesh& mesh : meshes)
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            float x[3], y[3], z[3];
            for (int k = 0; k < 3; ++k) m.to_map(mesh.positions[mesh.indices[i + std::size_t(k)]], x[k], y[k], z[k]);
            raster_depth_triangle(m, x, y, z);
        }
    // Hair: point samples at most half a texel apart, nearest texel.
    m.front.assign(n, kInf);
    const float step = m.texel * 0.5f;
    const float texel_area = m.texel * m.texel;
    const auto walk = [&](auto&& visit) {
        for (std::size_t c = 0; c + 1 < cv.first.size(); ++c)
            for (std::uint32_t i = cv.first[c]; i + 1 < cv.first[c + 1]; ++i) {
                const Vec3 a = cv.p[i].xyz(), b = cv.p[i + 1].xyz();
                const float len = math::length(b - a);
                const int k = std::max(1, int(std::ceil(len / step)));
                const float wdt = (cv.p[i].w + cv.p[i + 1].w) * 0.5f;
                const float amount = wdt * (len / float(k)) / texel_area; // fibre crossings per sample
                for (int j = 0; j < k; ++j) {
                    float x, y, z;
                    m.to_map(lerp(a, b, (float(j) + 0.5f) / float(k)), x, y, z);
                    const int tx = int(x), ty = int(y);
                    if (tx < 0 || ty < 0 || tx >= res || ty >= res) continue;
                    visit(std::size_t(ty) * res + tx, z, amount);
                }
            }
    };
    walk([&](std::size_t i, float z, float) { m.front[i] = std::min(m.front[i], z); });
    m.cum.assign(n * kLayers, 0.0f);
    walk([&](std::size_t i, float z, float amount) {
        const float d = z - m.front[i];
        int k = 0;
        while (k < kLayers - 1 && d >= kLayerEnd[std::size_t(k)]) ++k;
        m.cum[i * kLayers + std::size_t(k)] += amount;
    });
    for (std::size_t i = 0; i < n; ++i)
        for (int k = 1; k < kLayers; ++k) m.cum[i * kLayers + std::size_t(k)] += m.cum[i * kLayers + std::size_t(k) - 1];
    return m;
}

// ---------------------------------------------------------------------------------------------

struct Light {
    Vec3 wi;    // toward the light
    Vec3 color; // irradiance
    const ShadowMap* map;
    bool dome;
};

struct Fragment {
    std::uint32_t pixel; // within the tile
    float z;             // view depth (clip w)
    float a;             // coverage
    Vec3 c;              // shaded radiance
};

Vec3 filmic(Vec3 x) {
    // Narkowicz 2015 ACES fit, per channel, then sRGB.
    const auto f = [](float v) {
        v = std::max(v, 0.0f);
        const float t = (v * (2.51f * v + 0.03f)) / (v * (2.43f * v + 0.59f) + 0.14f);
        return saturate(t);
    };
    return {f(x.x), f(x.y), f(x.z)};
}
float srgb(float v) {
    v = saturate(v);
    return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
}

} // namespace

std::vector<LookdevLight> portrait_lights(Vec3 forward) {
    const Vec3 f = math::normalize(Vec3{forward.x, 0.0f, forward.z});
    const Vec3 r = math::normalize(math::cross(f, Vec3{0, 1, 0})); // the subject's left, camera right
    std::vector<LookdevLight> l;
    // Key: from the upper camera-left front, warm.
    l.push_back({math::normalize(f * -0.75f + r * 0.55f + Vec3{0, -0.55f, 0}), {3.0f, 2.85f, 2.65f}, true});
    // Fill: low and from the other side, cool and soft.
    l.push_back({math::normalize(f * -0.7f - r * 0.7f + Vec3{0, -0.15f, 0}), {0.55f, 0.62f, 0.75f}, true});
    // Rim: from behind and above, strong; this is what makes hair read as hair.
    l.push_back({math::normalize(f * 0.8f - r * 0.25f + Vec3{0, -0.55f, 0}), {3.2f, 3.2f, 3.4f}, true});
    return l;
}

LookdevStats render_lookdev(const StrandBuffer& sb, std::span<const LookdevMesh> meshes, const math::Mat4& vp, Vec3 eye,
                            std::span<const LookdevLight> lights, const LookdevSettings& st, LookdevImage& out) {
    return render_lookdev(std::span<const StrandBuffer>{&sb, 1}, meshes, vp, eye, lights, st, out);
}

LookdevStats render_lookdev(std::span<const StrandBuffer> layers, std::span<const LookdevMesh> meshes, const math::Mat4& vp, Vec3 eye,
                            std::span<const LookdevLight> lights_in, const LookdevSettings& st, LookdevImage& out) {
    const auto t_start = std::chrono::steady_clock::now();
    LookdevStats stats;
    const unsigned threads = st.threads ? st.threads : std::clamp(std::thread::hardware_concurrency(), 1u, 32u);
    const std::uint32_t W = std::max(1u, st.width), H = std::max(1u, st.height), S = std::clamp(st.supersample, 1u, 4u);
    const float fw = float(W), fh = float(H);

    Curves cv;
    for (std::size_t l = 0; l < layers.size(); ++l) resample(cv, std::uint32_t(l), layers[l], vp, fw, fh, st.subdivide_pixels);
    cv.first.push_back(std::uint32_t(cv.p.size()));
    const std::size_t np = cv.p.size();

    // Scene bounds for the light maps.
    Vec3 lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
    for (const Vec4& p : cv.p) lo = math::min(lo, p.xyz()), hi = math::max(hi, p.xyz());
    for (const LookdevMesh& m : meshes)
        for (const std::uint32_t i : m.indices) lo = math::min(lo, m.positions[i]), hi = math::max(hi, m.positions[i]);
    if (!(lo.x <= hi.x)) lo = hi = Vec3{};

    // Lights: the given ones, then a dome of soft sky lights over the upper hemisphere.
    std::vector<LookdevLight> all(lights_in.begin(), lights_in.end());
    const std::size_t keys = all.size();
    if (st.dome_lights > 0) {
        const float golden = 2.39996323f;
        const float share = 1.0f / float(st.dome_lights);
        for (std::uint32_t i = 0; i < st.dome_lights; ++i) {
            // Cosine-ish spread from the zenith to 10 degrees above the horizon.
            const float v = (float(i) + 0.5f) * share;
            const float elev = std::asin(0.17f + 0.83f * (1.0f - v));
            const float az = float(i) * golden;
            const Vec3 to{std::cos(elev) * std::cos(az), std::sin(elev), std::cos(elev) * std::sin(az)};
            all.push_back({to * -1.0f, st.sky * (share * 3.14159265f * (0.6f + 0.4f * to.y)), true});
        }
    }
    std::vector<ShadowMap> maps(all.size());
    parallel(threads, all.size(), 1, [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i)
            if (all[i].shadows) maps[i] = build_shadow(all[i].direction, int(i < keys ? st.shadow_resolution : st.dome_resolution), lo, hi, cv, meshes);
    });
    std::vector<Light> lights;
    for (std::size_t i = 0; i < all.size(); ++i) {
        lights.push_back({math::normalize(all[i].direction) * -1.0f, all[i].color, all[i].shadows ? &maps[i] : nullptr, i >= keys});
        stats.shadow_maps += all[i].shadows ? 1u : 0u;
    }
    const auto transmit = [&](const Light& l, Vec3 p, float hair_bias, float mesh_bias, float& fibres) {
        fibres = 0.0f;
        if (!l.map) return 1.0f;
        fibres = l.map->fibres(p, hair_bias);
        return l.map->visible(p, mesh_bias + l.map->texel * 1.5f);
    };

    // ---- shade every hair point ----------------------------------------------------------
    std::vector<Vec3> radiance(np);
    parallel(threads, cv.first.size() - 1, 64, [&](std::size_t b, std::size_t e) {
        for (std::size_t c = b; c < e; ++c) {
            const std::uint32_t s = cv.strand[c];
            const StrandBuffer& sb = layers[cv.layer[c]];
            const Vec3 root = s < sb.colors.size() ? sb.colors[s] : Vec3{0.05f, 0.035f, 0.025f};
            Vec3 tip = root;
            float occ[3] = {1, 1, 1};
            float rnd = 0.5f;
            if (s < sb.appearance.size()) {
                const Vec4 a = sb.appearance[s];
                tip = a.xyz();
                const auto bits = std::uint32_t(a.w);
                rnd = float(bits & 63u) / 63.0f;
                const std::uint32_t o = bits >> 6;
                occ[0] = float((o >> 12) & 63u) / 63.0f, occ[1] = float((o >> 6) & 63u) / 63.0f, occ[2] = float(o & 63u) / 63.0f;
                if (o == 0) occ[0] = occ[1] = occ[2] = 1.0f; // not baked
            }
            fibre::Params fp;
            fp.beta_m = st.beta_m * (0.85f + 0.3f * rnd);
            fp.beta_n = st.beta_n;
            fp.alpha = st.cuticle_tilt * (0.7f + 0.6f * rnd);
            fibre::Lobes L = fibre::prepare(fp);
            const auto absorb = [&](Vec3 col) { return fibre::absorption_from_color({col.x, col.y, col.z}, fp.beta_n); };
            const fibre::Rgb sa_root = absorb(root), sa_tip = absorb(tip);
            const std::uint32_t p0 = cv.first[c], p1 = cv.first[c + 1];
            for (std::uint32_t i = p0; i < p1; ++i) {
                const Vec3 p = cv.p[i].xyz();
                const Vec3 t = math::normalize((i + 1 < p1 ? cv.p[i + 1].xyz() : p) - (i > p0 ? cv.p[i - 1].xyz() : p));
                const Vec3 wo = math::normalize(eye - p);
                const float u = cv.u[i];
                const Vec3 albedo = lerp(root, tip, u);
                L.p.sigma_a = sa_root * (1 - u) + sa_tip * u;
                const float ao = u < 0.5f ? occ[0] + (occ[1] - occ[0]) * u * 2 : occ[1] + (occ[2] - occ[1]) * (u * 2 - 1);
                // Average forward attenuation through one fibre (Zinke 2008's a_f, from the TT
                // lobe's absorption at normal incidence) for the multiple-scattering term.
                const Vec3 af{std::exp(-2.0f * L.p.sigma_a.r), std::exp(-2.0f * L.p.sigma_a.g), std::exp(-2.0f * L.p.sigma_a.b)};
                Vec3 col{};
                for (const Light& l : lights) {
                    float n = 0.0f;
                    const float vis = transmit(l, p, 0.0012f, 0.002f, n);
                    if (vis <= 0.0f) continue;
                    const float direct = std::exp(-st.fibre_opacity * n);
                    const float sin_ti = std::sqrt(std::max(0.0f, 1.0f - math::dot(t, l.wi) * math::dot(t, l.wi)));
                    // Forward-scattered light: attenuated by af per crossing and spread, tinted.
                    const Vec3 fwd{std::pow(af.x, n * 0.5f), std::pow(af.y, n * 0.5f), std::pow(af.z, n * 0.5f)};
                    const Vec3 ms = fwd * (0.3f * st.multiple_scatter * sin_ti);
                    Vec3 single{};
                    if (!l.dome) {
                        const fibre::Rgb f = fibre::eval_wide(L, t, wo, l.wi, true);
                        single = Vec3{f.r, f.g, f.b} * direct;
                    } else {
                        // Sky: the fibre's diffuse share; highlights from the dome are faint.
                        single = albedo * (0.32f * sin_ti * direct);
                    }
                    const Vec3 msc = Vec3{albedo.x * ms.x, albedo.y * ms.y, albedo.z * ms.z};
                    col += (single + msc) * l.color * vis;
                }
                col += albedo * st.ground * (0.25f + 0.75f * ao);
                radiance[i] = col * st.exposure;
            }
        }
    });

    // ---- meshes: supersampled depth and lit colour ----------------------------------------
    const std::uint32_t SW = W * S, SH = H * S;
    std::vector<float> sdepth(std::size_t(SW) * SH, kInf);
    std::vector<Vec3> scolor(std::size_t(SW) * SH);
    for (std::uint32_t y = 0; y < SH; ++y) {
        const float v = float(y) / float(SH - 1 ? SH - 1 : 1);
        const Vec3 bg = lerp(st.background_top, st.background_bottom, v);
        for (std::uint32_t x = 0; x < SW; ++x) scolor[std::size_t(y) * SW + x] = bg;
    }
    {
        struct Sample {
            float z;
            std::uint32_t mesh, tri;
            float b0, b1;
        };
        std::vector<Sample> hit(std::size_t(SW) * SH, Sample{kInf, 0, 0, 0, 0});
        std::vector<std::vector<Vec3>> normals(meshes.size());
        for (std::size_t mi = 0; mi < meshes.size(); ++mi) {
            const LookdevMesh& m = meshes[mi];
            normals[mi].assign(m.positions.size(), Vec3{});
            for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3) {
                const Vec3 a = m.positions[m.indices[i]], b = m.positions[m.indices[i + 1]], c = m.positions[m.indices[i + 2]];
                const Vec3 n = math::cross(b - a, c - a); // area weighted
                for (int k = 0; k < 3; ++k) normals[mi][m.indices[i + std::size_t(k)]] += n;
            }
            for (Vec3& n : normals[mi]) n = math::length(n) > 0 ? math::normalize(n) : Vec3{0, 1, 0};
            for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3) {
                float sx[3], sy[3], iw[3];
                bool ok = true;
                for (int k = 0; k < 3; ++k) {
                    const Proj p = project(vp, m.positions[m.indices[i + std::size_t(k)]], float(SW), float(SH));
                    if (!p.ok) ok = false;
                    sx[k] = p.x, sy[k] = p.y, iw[k] = p.ok ? 1.0f / p.w : 0.0f;
                }
                if (!ok) continue;
                const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
                if (std::abs(area) < 1e-9f) continue;
                const int x0 = std::max(0, int(std::floor(std::min({sx[0], sx[1], sx[2]})))), x1 = std::min(int(SW) - 1, int(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
                const int y0 = std::max(0, int(std::floor(std::min({sy[0], sy[1], sy[2]})))), y1 = std::min(int(SH) - 1, int(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
                for (int py = y0; py <= y1; ++py)
                    for (int px = x0; px <= x1; ++px) {
                        const float cx = float(px) + 0.5f, cy = float(py) + 0.5f;
                        const float w0 = ((sx[1] - cx) * (sy[2] - cy) - (sx[2] - cx) * (sy[1] - cy)) / area;
                        const float w1 = ((sx[2] - cx) * (sy[0] - cy) - (sx[0] - cx) * (sy[2] - cy)) / area;
                        const float w2 = 1 - w0 - w1;
                        if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                        // Perspective-correct barycentrics and view depth.
                        const float q0 = w0 * iw[0], q1 = w1 * iw[1], q2 = w2 * iw[2];
                        const float sum = q0 + q1 + q2;
                        const float z = 1.0f / sum;
                        Sample& s = hit[std::size_t(py) * SW + px];
                        if (z >= s.z) continue;
                        s = {z, std::uint32_t(mi), std::uint32_t(i), q0 / sum, q1 / sum};
                    }
            }
        }
        parallel(threads, SH, 8, [&](std::size_t b, std::size_t e) {
            for (std::size_t y = b; y < e; ++y)
                for (std::uint32_t x = 0; x < SW; ++x) {
                    const std::size_t o = y * SW + x;
                    const Sample& s = hit[o];
                    if (!(s.z < kInf)) continue;
                    const LookdevMesh& m = meshes[s.mesh];
                    const std::uint32_t i0 = m.indices[s.tri], i1 = m.indices[s.tri + 1], i2 = m.indices[s.tri + 2];
                    const float b2 = 1 - s.b0 - s.b1;
                    const Vec3 p = m.positions[i0] * s.b0 + m.positions[i1] * s.b1 + m.positions[i2] * b2;
                    Vec3 n = math::normalize(normals[s.mesh][i0] * s.b0 + normals[s.mesh][i1] * s.b1 + normals[s.mesh][i2] * b2);
                    const Vec3 wo = math::normalize(eye - p);
                    if (math::dot(n, wo) < 0) n = n * -1.0f;
                    Vec3 albedo = m.albedo;
                    if (!m.colors.empty()) albedo = m.colors[i0] * s.b0 + m.colors[i1] * s.b1 + m.colors[i2] * b2;
                    Vec3 col{};
                    for (const Light& l : lights) {
                        float fibres = 0.0f;
                        const Vec3 ps = p + n * 0.0015f;
                        const float vis = transmit(l, ps, 0.0f, 0.001f, fibres);
                        const float hair_t = std::exp(-st.fibre_opacity * fibres);
                        const float nl = math::dot(n, l.wi);
                        const float wrapped = saturate((nl + m.wrap) / (1 + m.wrap));
                        const float lambert = std::max(nl, 0.0f);
                        // Light past the terminator comes out reddened (skin's subsurface).
                        const Vec3 diff = albedo * lambert + Vec3{albedo.x * m.subsurface.x, albedo.y * m.subsurface.y, albedo.z * m.subsurface.z} * (wrapped - lambert);
                        Vec3 spec{};
                        if (!l.dome && lambert > 0.0f) {
                            const Vec3 h = math::normalize(l.wi + wo);
                            const float a2 = std::max(m.roughness * m.roughness, 1e-3f);
                            const float nh = std::max(math::dot(n, h), 0.0f);
                            const float d = a2 / (3.14159265f * std::pow(nh * nh * (a2 - 1) + 1, 2.0f));
                            const float fres = m.specular + (1 - m.specular) * std::pow(1 - std::max(math::dot(h, wo), 0.0f), 5.0f);
                            const float s2 = d * fres * lambert * 0.25f / std::max(math::dot(n, wo), 0.2f);
                            spec = Vec3{s2, s2, s2};
                        }
                        // Hair casts a soft shadow onto the skin; its own forward scatter lets
                        // a little coloured light through.
                        col += (diff * (1.0f / 3.14159265f) + spec) * l.color * (vis * hair_t);
                    }
                    col += albedo * st.ground * saturate(0.5f - 0.5f * n.y + 0.3f);
                    scolor[o] = col * st.exposure;
                    sdepth[o] = s.z;
                }
        });
    }

    // ---- hair: tiles of fragment lists, sorted and composited ------------------------------
    struct ScreenPoint {
        float x, y, z, w; // pixels, view depth, width (pixels)
        bool ok;
    };
    std::vector<ScreenPoint> sp(np);
    parallel(threads, np, 4096, [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) {
            const Proj p = project(vp, cv.p[i].xyz(), fw, fh);
            // Pixel width: world width over the metres a pixel spans at that depth.
            const Vec4 c = vp * Vec4{cv.p[i].x, cv.p[i].y, cv.p[i].z, 1.0f};
            float wpx = 0.0f;
            if (p.ok && c.w > 1e-4f) {
                const Vec3 view_up = {vp.c[0].y, vp.c[1].y, vp.c[2].y};
                // Use the projection's vertical scale: |row 1| of view_proj gives pixels per metre at w = 1.
                const float scale = math::length(view_up) * fh * 0.5f;
                wpx = cv.p[i].w * scale / c.w;
            }
            sp[i] = {p.x, p.y, p.w, wpx, p.ok};
        }
    });
    constexpr std::uint32_t kTile = 32;
    const std::uint32_t tx_n = (W + kTile - 1) / kTile, ty_n = (H + kTile - 1) / kTile;
    std::vector<std::vector<std::uint32_t>> bins(std::size_t(tx_n) * ty_n);
    for (std::size_t c = 0; c + 1 < cv.first.size(); ++c)
        for (std::uint32_t i = cv.first[c]; i + 1 < cv.first[c + 1]; ++i) {
            const ScreenPoint& a = sp[i];
            const ScreenPoint& b = sp[i + 1];
            if (!a.ok || !b.ok) continue;
            const float pad = std::max(a.w, b.w) * 0.5f + 1.0f;
            const float x0 = std::min(a.x, b.x) - pad, x1 = std::max(a.x, b.x) + pad;
            const float y0 = std::min(a.y, b.y) - pad, y1 = std::max(a.y, b.y) + pad;
            if (x1 < 0 || y1 < 0 || x0 >= fw || y0 >= fh) continue;
            const int bx0 = std::max(0, int(x0) / int(kTile)), bx1 = std::min(int(tx_n) - 1, int(x1) / int(kTile));
            const int by0 = std::max(0, int(y0) / int(kTile)), by1 = std::min(int(ty_n) - 1, int(y1) / int(kTile));
            for (int by = by0; by <= by1; ++by)
                for (int bx = bx0; bx <= bx1; ++bx) bins[std::size_t(by) * tx_n + std::size_t(bx)].push_back(i);
            ++stats.segments;
        }

    out.width = W, out.height = H;
    out.rgb.assign(std::size_t(W) * H, Vec3{});
    out.hair_alpha.assign(std::size_t(W) * H, 0.0f);
    std::atomic<std::uint64_t> frag_count{0};
    parallel(threads, bins.size(), 1, [&](std::size_t b, std::size_t e) {
        std::vector<Fragment> frags;
        std::vector<std::uint32_t> start(kTile * kTile + 1);
        std::vector<Fragment> sorted;
        for (std::size_t tile = b; tile < e; ++tile) {
            const int ox = int(tile % tx_n) * int(kTile), oy = int(tile / tx_n) * int(kTile);
            frags.clear();
            for (const std::uint32_t i : bins[tile]) {
                const ScreenPoint& a = sp[i];
                const ScreenPoint& q = sp[i + 1];
                const float dx = q.x - a.x, dy = q.y - a.y;
                const float len2 = dx * dx + dy * dy;
                if (len2 < 1e-8f) continue;
                const float inv_len = 1.0f / std::sqrt(len2);
                const float pad = std::max(a.w, q.w) * 0.5f + 1.0f;
                const int x0 = std::max(ox, int(std::floor(std::min(a.x, q.x) - pad))), x1 = std::min(ox + int(kTile) - 1, int(std::ceil(std::max(a.x, q.x) + pad)));
                const int y0 = std::max(oy, int(std::floor(std::min(a.y, q.y) - pad))), y1 = std::min(oy + int(kTile) - 1, int(std::ceil(std::max(a.y, q.y) + pad)));
                for (int py = y0; py <= std::min(y1, int(H) - 1); ++py)
                    for (int px = x0; px <= std::min(x1, int(W) - 1); ++px) {
                        const float cx = float(px) + 0.5f - a.x, cy = float(py) + 0.5f - a.y;
                        const float t = (cx * dx + cy * dy) / len2;
                        if (t < 0.0f || t >= 1.0f) continue;
                        const float dist = std::abs(cx * dy - cy * dx) * inv_len;
                        const float half = 0.5f * (a.w + (q.w - a.w) * t);
                        // Box filter across the strand: the overlap of the pixel's unit span
                        // with the fibre's width.
                        const float cov = std::min(dist + 0.5f, half) - std::max(dist - 0.5f, -half);
                        if (cov <= 1e-4f) continue;
                        const float z = a.z + (q.z - a.z) * t;
                        frags.push_back({std::uint32_t((py - oy) * int(kTile) + (px - ox)), z, std::min(cov, 0.995f),
                                         lerp(radiance[i], radiance[i + 1], t)});
                    }
            }
            frag_count += frags.size();
            // Counting sort by pixel, then depth sort within each pixel.
            std::fill(start.begin(), start.end(), 0u);
            for (const Fragment& f : frags) ++start[f.pixel + 1];
            for (std::size_t k = 1; k < start.size(); ++k) start[k] += start[k - 1];
            sorted.resize(frags.size());
            {
                std::vector<std::uint32_t> fill(start.begin(), start.end() - 1);
                for (const Fragment& f : frags) sorted[fill[f.pixel]++] = f;
            }
            for (std::uint32_t ly = 0; ly < kTile; ++ly)
                for (std::uint32_t lx = 0; lx < kTile; ++lx) {
                    const std::uint32_t X = std::uint32_t(ox) + lx, Y = std::uint32_t(oy) + ly;
                    if (X >= W || Y >= H) continue;
                    const std::uint32_t k = ly * kTile + lx;
                    Fragment* f0 = sorted.data() + start[k];
                    Fragment* f1 = sorted.data() + start[k + 1];
                    std::sort(f0, f1, [](const Fragment& l, const Fragment& r) { return l.z < r.z; });
                    Vec3 acc{};
                    float alpha_acc = 0.0f;
                    for (std::uint32_t sy = 0; sy < S; ++sy)
                        for (std::uint32_t sx = 0; sx < S; ++sx) {
                            const std::size_t so = std::size_t(Y * S + sy) * SW + X * S + sx;
                            const float zlim = sdepth[so];
                            Vec3 c{};
                            float trans = 1.0f;
                            for (Fragment* f = f0; f != f1 && trans > 1e-3f; ++f) {
                                if (f->z >= zlim) break;
                                c += f->c * (trans * f->a);
                                trans *= 1.0f - f->a;
                            }
                            acc += c + scolor[so] * trans;
                            alpha_acc += 1.0f - trans;
                        }
                    const float inv = 1.0f / float(S * S);
                    Vec3 lin = acc * inv;
                    if (st.tonemap) lin = filmic(lin);
                    out.rgb[std::size_t(Y) * W + X] = {srgb(lin.x), srgb(lin.y), srgb(lin.z)};
                    out.hair_alpha[std::size_t(Y) * W + X] = alpha_acc * inv;
                }
        }
    });
    stats.fragments = frag_count.load();
    stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    return stats;
}

bool write_ppm(const LookdevImage& image, const std::string& path) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f << "P6\n" << image.width << " " << image.height << "\n255\n";
    for (const Vec3& c : image.rgb)
        for (const float v : {c.x, c.y, c.z}) f.put(static_cast<char>(std::clamp(int(v * 255.0f + 0.5f), 0, 255)));
    return bool(f);
}

} // namespace gamut::groom
