// SPDX-License-Identifier: Apache-2.0
// Reference path tracer (ADR-2420). The CPU tracer below and engine/render/shaders/path_trace.comp
// are the same algorithm; keep them in step (the GPU tests compare them sample for sample).
#include "gamut/render/path_tracer.hpp"

#include "bvh.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/render/builtin_shaders.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace gamut::render {

using math::Vec2;
using math::Vec3;
using math::Vec4;

std::uint32_t path_trace_hash(std::uint32_t v) noexcept {
    const std::uint32_t state = v * 747796405u + 2891336453u;
    const std::uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kStack = 64;

bool finite3(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

Vec3 texel_linear(const Image& img, Vec2 uv) {
    auto fract = [](float x) { return x - std::floor(x); };
    const auto x = std::min(static_cast<std::uint32_t>(fract(uv.x) * static_cast<float>(img.width)), img.width - 1);
    const auto y = std::min(static_cast<std::uint32_t>(fract(uv.y) * static_cast<float>(img.height)), img.height - 1);
    const std::uint32_t px = img.pixel(x, y);
    return {srgb_to_linear(static_cast<float>(px & 0xff) / 255.0f), srgb_to_linear(static_cast<float>((px >> 8) & 0xff) / 255.0f),
            srgb_to_linear(static_cast<float>((px >> 16) & 0xff) / 255.0f)};
}

// Mean linear colour of an sRGB image (the GPU tracer's stand-in for a texture).
Vec3 image_mean(const Image& img) {
    if (img.empty()) return {1, 1, 1};
    double r = 0, g = 0, b = 0;
    const std::uint32_t step = std::max(1u, (img.width * img.height) / 65536u);
    std::uint64_t n = 0;
    for (std::uint32_t i = 0; i < img.width * img.height; i += step, ++n) {
        const std::uint32_t px = img.pixel(i % img.width, i / img.width);
        r += srgb_to_linear(static_cast<float>(px & 0xff) / 255.0f);
        g += srgb_to_linear(static_cast<float>((px >> 8) & 0xff) / 255.0f);
        b += srgb_to_linear(static_cast<float>((px >> 16) & 0xff) / 255.0f);
    }
    const double inv = n ? 1.0 / static_cast<double>(n) : 1.0;
    return {static_cast<float>(r * inv), static_cast<float>(g * inv), static_cast<float>(b * inv)};
}

// An HDR sky (LightmapSky::radiance) as both tracers see it (ADR-2424): an equirect table of
// kSkyW x kSkyH texels, each the radiance at its centre times the intensity, read nearest with
// the equirect_uv mapping. Empty for the analytic sky.
constexpr std::uint32_t kSkyW = 256, kSkyH = 128;

std::vector<Vec3> sky_table(const LightmapSky& sky) {
    std::vector<Vec3> out;
    if (!sky.radiance) return out;
    out.resize(static_cast<std::size_t>(kSkyW) * kSkyH);
    for (std::uint32_t y = 0; y < kSkyH; ++y) {
        const float th = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSkyH) * kPi;
        for (std::uint32_t x = 0; x < kSkyW; ++x) {
            const float ph = ((static_cast<float>(x) + 0.5f) / static_cast<float>(kSkyW) - 0.5f) * 2.0f * kPi;
            const Vec3 d{std::sin(th) * std::sin(ph), std::cos(th), -std::sin(th) * std::cos(ph)};
            Vec3 v = sky.evaluate(d);
            if (!finite3(v)) v = {0, 0, 0};
            out[static_cast<std::size_t>(y) * kSkyW + x] = math::max(v, Vec3{0.0f});
        }
    }
    return out;
}

Vec3 sky_lookup(const std::vector<Vec3>& table, Vec3 d) {
    const float u = std::atan2(d.x, -d.z) / (2.0f * kPi) + 0.5f;
    const float v = std::acos(std::clamp(d.y, -1.0f, 1.0f)) / kPi;
    const auto x = std::min(static_cast<std::uint32_t>(std::max(u, 0.0f) * static_cast<float>(kSkyW)), kSkyW - 1);
    const auto y = std::min(static_cast<std::uint32_t>(std::max(v, 0.0f) * static_cast<float>(kSkyH)), kSkyH - 1);
    return table[static_cast<std::size_t>(y) * kSkyW + x];
}

float luminance(Vec3 c) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; }

// Importance sampling of the HDR sky table (ADR-2444): each texel is picked in proportion to its
// luminance times its solid angle, then a direction uniform in solid angle inside it, so the
// density of a direction is luminance(texel) / total. `row` holds each row's inclusive CDF
// over its texels, `marginal` the rows' inclusive CDF; both are normalised. inv_total is 0 when
// the sky is black (nothing to sample).
struct SkySampler {
    std::vector<float> row, marginal;
    float inv_total{0.0f};
};

float sky_cos_theta(std::uint32_t y) { return std::cos(static_cast<float>(y) / static_cast<float>(kSkyH) * kPi); }

SkySampler sky_sampler(const std::vector<Vec3>& table) {
    SkySampler out;
    if (table.empty()) return out;
    out.row.assign(table.size(), 0.0f);
    out.marginal.assign(kSkyH, 0.0f);
    double total = 0.0;
    std::vector<double> sums(kSkyH, 0.0);
    for (std::uint32_t y = 0; y < kSkyH; ++y) {
        const double omega = 2.0 * kPi / kSkyW * (static_cast<double>(sky_cos_theta(y)) - sky_cos_theta(y + 1));
        double acc = 0.0;
        for (std::uint32_t x = 0; x < kSkyW; ++x) {
            acc += std::max(static_cast<double>(luminance(table[static_cast<std::size_t>(y) * kSkyW + x])), 0.0) * omega;
            out.row[static_cast<std::size_t>(y) * kSkyW + x] = static_cast<float>(acc);
        }
        for (std::uint32_t x = 0; x < kSkyW; ++x) {
            float& c = out.row[static_cast<std::size_t>(y) * kSkyW + x];
            c = acc > 0.0 ? static_cast<float>(c / acc) : static_cast<float>(x + 1) / static_cast<float>(kSkyW);
        }
        sums[y] = acc;
        total += acc;
    }
    if (!(total > 1e-12) || !std::isfinite(total)) return SkySampler{};
    double acc = 0.0;
    for (std::uint32_t y = 0; y < kSkyH; ++y) {
        acc += sums[y];
        out.marginal[y] = static_cast<float>(acc / total);
    }
    out.marginal[kSkyH - 1] = 1.0f;
    out.inv_total = static_cast<float>(1.0 / total);
    return out;
}

// The first index whose inclusive CDF exceeds u (the last one when rounding leaves none).
std::uint32_t cdf_search(const float* cdf, std::uint32_t n, float u) {
    std::uint32_t lo = 0, hi = n - 1;
    while (lo < hi) {
        const std::uint32_t mid = (lo + hi) / 2;
        if (cdf[mid] > u) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

Vec3 sky_sample(const SkySampler& sky, float u0, float u1, float u2, float u3) {
    const std::uint32_t y = cdf_search(sky.marginal.data(), kSkyH, u0);
    const std::uint32_t x = cdf_search(sky.row.data() + static_cast<std::size_t>(y) * kSkyW, kSkyW, u1);
    const float c0 = sky_cos_theta(y), c1 = sky_cos_theta(y + 1);
    const float ct = c0 - u2 * (c0 - c1), st = std::sqrt(std::max(0.0f, 1.0f - ct * ct));
    const float ph = ((static_cast<float>(x) + u3) / static_cast<float>(kSkyW) - 0.5f) * 2.0f * kPi;
    return {st * std::sin(ph), ct, -st * std::cos(ph)};
}

// The power heuristic's weight for the strategy with density a against one with density b.
float power_weight(float a, float b) {
    const float a2 = a * a, b2 = b * b;
    return a2 + b2 > 0.0f ? a2 / (a2 + b2) : 0.0f;
}

// The variance of a pixel's mean luminance from the samples' mean squared luminance (ADR-2433).
float mean_variance(float mean_l2, float mean_l, std::uint32_t n) {
    if (n < 2) return 0.0f;
    const float v = std::max(mean_l2 - mean_l * mean_l, 0.0f) * static_cast<float>(n) / static_cast<float>(n - 1);
    return std::isfinite(v) ? v / static_cast<float>(n) : 0.0f;
}

ImageF variance_image(std::uint32_t w, std::uint32_t h, std::uint32_t samples) {
    ImageF v;
    v.width = w;
    v.height = h;
    v.pixels.assign(static_cast<std::size_t>(w) * h * 4, 0.0f);
    for (std::size_t i = 3; i < v.pixels.size(); i += 4) v.pixels[i] = static_cast<float>(samples);
    return v;
}

Vec3 clamp_albedo(Vec3 a) { return math::min(math::max(a, Vec3{0.0f}), Vec3{0.98f}); }

struct Rng {
    std::uint32_t state;
    float next() {
        state = path_trace_hash(state);
        return static_cast<float>(state >> 8u) * (1.0f / 16777216.0f);
    }
};

std::uint32_t seed32(std::uint64_t seed) { return static_cast<std::uint32_t>(seed ^ (seed >> 32u)); }

// A light in the form both tracers use (the GPU buffer holds the same fields).
struct TraceLight {
    int type{0}; // 0 directional, 1 point, 2 spot, 3 area
    Vec3 pos, dir, radiance, right;
    float range{10}, cos_inner{0.94f}, cos_outer{0.88f}, width{1}, height{1};
    bool shadows{true};
};

std::vector<TraceLight> trace_lights(const LightmapScene& scene) {
    std::vector<TraceLight> out;
    for (const LightmapLight& l : scene.lights) {
        TraceLight t;
        t.pos = l.position;
        t.radiance = l.radiance;
        t.range = std::max(l.range, 0.0f);
        t.cos_inner = l.cos_inner;
        t.cos_outer = l.cos_outer;
        t.shadows = l.cast_shadows;
        const bool has_dir = math::length(l.direction) > 1e-6f;
        switch (l.type) {
        case LightmapLight::Type::Directional:
            if (!has_dir) continue;
            t.type = 0;
            t.dir = math::normalize(l.direction);
            break;
        case LightmapLight::Type::Point:
            t.type = 1;
            t.dir = {0, -1, 0};
            break;
        case LightmapLight::Type::Spot:
            if (!has_dir) continue;
            t.type = 2;
            t.dir = math::normalize(l.direction);
            break;
        case LightmapLight::Type::Area: {
            t.type = 3;
            const Vec3 nl = has_dir ? math::normalize(l.direction) : Vec3{0, -1, 0};
            Vec3 ex = l.right - nl * math::dot(l.right, nl);
            ex = math::length(ex) > 1e-6f ? math::normalize(ex)
                                          : math::normalize(math::cross(nl, std::abs(nl.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
            t.dir = nl;
            t.right = ex;
            t.width = std::max(l.width, 0.01f);
            t.height = std::max(l.height, 0.01f);
            break;
        }
        }
        if (!finite3(t.pos) || !finite3(t.dir) || !finite3(t.radiance)) continue;
        out.push_back(t);
    }
    return out;
}

struct Material {
    Vec3 albedo, emissive, specular;
    float roughness{1.0f};
    float transmission{0.0f};
    float ior{1.5f};
};

float clamp_transmission(float t) { return std::isfinite(t) ? std::clamp(t, 0.0f, 1.0f) : 0.0f; }
float clamp_ior(float ior) { return std::isfinite(ior) ? std::clamp(ior, 1.0f, 4.0f) : 1.5f; }

// Smooth dielectric interface (ADR-2441): `d` arrives at a surface with normal `n` facing it;
// `eta` = n_outside / n_inside along the ray. Returns the unpolarised Fresnel reflectance and,
// unless it is total internal reflection, the refracted direction.
float dielectric(Vec3 d, Vec3 n, float eta, Vec3& refracted) {
    const float cosi = std::clamp(-math::dot(d, n), 0.0f, 1.0f);
    const float sin2t = eta * eta * (1.0f - cosi * cosi);
    if (sin2t >= 1.0f) return 1.0f;
    const float cost = std::sqrt(1.0f - sin2t);
    refracted = math::normalize(d * eta + n * (eta * cosi - cost));
    const float rs = (eta * cosi - cost) / (eta * cosi + cost);
    const float rp = (cosi - eta * cost) / (cosi + eta * cost);
    return 0.5f * (rs * rs + rp * rp);
}

Vec3 clamp_specular(Vec3 f0) {
    if (!finite3(f0)) return {0, 0, 0};
    return math::min(math::max(f0, Vec3{0.0f}), Vec3{1.0f});
}
float clamp_roughness(float r) { return std::isfinite(r) ? std::clamp(r, 0.02f, 1.0f) : 1.0f; }
float max3(Vec3 v) { return std::max({v.x, v.y, v.z}); }

// The surface at a hit (ADR-2422): Lambert diffuse scaled by 1 - max(F0), plus a GGX lobe with
// Schlick Fresnel and the height-correlated Smith term when F0 is not zero. Without specular the
// surface is the plain Lambert of ADR-2420 and draws the same random numbers.
struct Shade {
    Vec3 n, v, albedo, f0;
    float alpha{1}, kd{1}, p_spec{0};
    bool spec{false};

    Shade(Vec3 normal, Vec3 view, Vec3 albedo_in, Vec3 f0_in, float roughness)
        : n(normal), v(view), albedo(albedo_in), f0(f0_in) {
        spec = max3(f0) > 0.0f;
        if (!spec) return;
        const float r = clamp_roughness(roughness);
        alpha = r * r;
        kd = 1.0f - max3(f0);
        const float sw = max3(f0), dw = kd * max3(albedo);
        p_spec = std::clamp(sw / std::max(sw + dw, 1e-6f), 0.1f, 0.9f);
    }
    float ggx_d(float ndh) const {
        const float a2 = alpha * alpha;
        const float dd = ndh * ndh * (a2 - 1.0f) + 1.0f;
        return a2 / (kPi * dd * dd);
    }
    Vec3 eval(Vec3 l) const {
        const float ndl = math::dot(n, l);
        if (ndl <= 0.0f) return {0, 0, 0};
        Vec3 f = albedo * (kd / kPi);
        if (!spec) return f;
        const Vec3 h = math::normalize(v + l);
        const float ndh = std::max(math::dot(n, h), 0.0f), vdh = std::max(math::dot(v, h), 0.0f);
        const float ndv = std::max(math::dot(n, v), 1e-4f);
        const float a2 = alpha * alpha;
        const float vis = 0.5f / std::max(ndl * std::sqrt(ndv * ndv * (1.0f - a2) + a2) + ndv * std::sqrt(ndl * ndl * (1.0f - a2) + a2), 1e-8f);
        const float m = 1.0f - vdh, m5 = m * m * m * m * m;
        const Vec3 fr = f0 + (Vec3{1.0f} - f0) * m5;
        return f + fr * (ggx_d(ndh) * vis);
    }
    float pdf(Vec3 l) const {
        const float ndl = math::dot(n, l);
        if (ndl <= 0.0f) return 0.0f;
        const float pd = ndl / kPi;
        if (!spec) return pd;
        const Vec3 h = math::normalize(v + l);
        const float ndh = std::max(math::dot(n, h), 0.0f), vdh = std::max(math::dot(v, h), 1e-6f);
        return (1.0f - p_spec) * pd + p_spec * ggx_d(ndh) * ndh / (4.0f * vdh);
    }
};

// The CPU side of the tracer, written to match path_trace.comp line for line.
class CpuTracer {
public:
    CpuTracer(const LightmapScene& scene, const PathTraceGeometry& geo, const PathTraceSettings& settings)
        : scene_(scene), geo_(geo), settings_(settings), lights_(trace_lights(scene)), sky_(sky_table(scene.sky)) {
        if (settings.sky_sampling) sampler_ = sky_sampler(sky_);
        materials_.reserve(scene.instances.size());
        for (const LightmapInstance& inst : scene.instances)
            materials_.push_back({inst.albedo, inst.emissive, clamp_specular(inst.specular), clamp_roughness(inst.roughness),
                                  clamp_transmission(inst.transmission), clamp_ior(inst.ior)});
        const PathTraceCamera& c = settings.camera;
        fwd_ = math::normalize(c.target - c.position);
        if (!finite3(fwd_) || math::length(fwd_) < 0.5f) fwd_ = {0, 0, -1};
        Vec3 right = math::cross(fwd_, c.up);
        if (math::length(right) < 1e-6f) right = math::cross(fwd_, std::abs(fwd_.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
        right = math::normalize(right);
        const Vec3 up = math::cross(right, fwd_);
        const float th = std::tan(std::clamp(c.fov_y, 0.01f, 3.1f) * 0.5f);
        const float aspect = static_cast<float>(settings.width) / static_cast<float>(std::max(settings.height, 1u));
        right_ = right * (th * aspect);
        up_ = up * th;
    }

    Vec3 pixel(std::uint32_t x, std::uint32_t y, std::uint32_t sample) const {
        const std::uint32_t index = y * settings_.width + x;
        Rng rng{path_trace_hash(index ^ path_trace_hash(sample + seed32(settings_.seed)))};
        const float jx = rng.next(), jy = rng.next();
        const float sx = (static_cast<float>(x) + jx) / static_cast<float>(settings_.width) * 2.0f - 1.0f;
        const float sy = 1.0f - (static_cast<float>(y) + jy) / static_cast<float>(settings_.height) * 2.0f;
        const Vec3 d = math::normalize(fwd_ + right_ * sx + up_ * sy);
        Vec3 c = trace(settings_.camera.position, d, rng);
        if (!finite3(c)) c = {0, 0, 0};
        return c;
    }

    // First-hit features at a sub-pixel position (ADR-2433): surface albedo (diffuse colour plus
    // specular F0, clamped to 1), shading normal and hit distance; a miss has albedo 1, normal 0
    // and distance 0.
    void features(std::uint32_t x, std::uint32_t y, float jx, float jy, Vec3& albedo, Vec3& normal, float& depth) const {
        const float sx = (static_cast<float>(x) + jx) / static_cast<float>(settings_.width) * 2.0f - 1.0f;
        const float sy = 1.0f - (static_cast<float>(y) + jy) / static_cast<float>(settings_.height) * 2.0f;
        const Vec3 d = math::normalize(fwd_ + right_ * sx + up_ * sy);
        float t = 0, bu = 0, bv = 0;
        std::uint32_t ti = 0;
        if (!closest(settings_.camera.position, d, t, ti, bu, bv)) {
            albedo = {1, 1, 1};
            normal = {0, 0, 0};
            depth = 0.0f;
            return;
        }
        const PathTraceGeometry::Triangle& tr = geo_.triangles[ti];
        Vec3 g = math::normalize(math::cross(tr.e1, tr.e2));
        if (math::dot(d, g) > 0.0f) g = -g;
        const float w = 1.0f - bu - bv;
        Vec3 n = tr.n0 * w + tr.n1 * bu + tr.n2 * bv;
        const float nl = math::length(n);
        n = nl > 1e-6f ? n / nl : g;
        if (math::dot(n, g) < 0.0f) n = -n;
        const Material& m = materials_[tr.instance];
        Vec3 a = m.albedo;
        const LightmapInstance& inst = scene_.instances[tr.instance];
        if (inst.albedo_texture && !inst.albedo_texture->empty())
            a = a * texel_linear(*inst.albedo_texture, tr.uv0 * w + tr.uv1 * bu + tr.uv2 * bv);
        const float kd = 1.0f - max3(m.specular);
        albedo = math::min(clamp_albedo(a) * kd + m.specular, Vec3{1.0f});
        normal = n;
        depth = t;
    }

private:
    static float safe_inv(float x) { return std::fabs(x) > 1e-12f ? 1.0f / x : (x >= 0 ? 1e12f : -1e12f); }

    static bool slab(Vec3 o, Vec3 inv, Vec3 bmin, Vec3 bmax, float tmax, float& tnear) {
        float a = 0.0f, b = tmax;
        for (int i = 0; i < 3; ++i) {
            float t0 = (bmin[i] - o[i]) * inv[i], t1 = (bmax[i] - o[i]) * inv[i];
            if (t0 > t1) std::swap(t0, t1);
            a = std::max(a, t0);
            b = std::min(b, t1);
        }
        tnear = a;
        return a <= b;
    }

    bool intersect(Vec3 o, Vec3 d, std::uint32_t ti, float tmax, float& t, float& bu, float& bv) const {
        const PathTraceGeometry::Triangle& tr = geo_.triangles[ti];
        const Vec3 p = math::cross(d, tr.e2);
        const float det = math::dot(tr.e1, p);
        if (std::fabs(det) < 1e-12f) return false;
        const float inv = 1.0f / det;
        const Vec3 s = o - tr.v0;
        const float uu = math::dot(s, p) * inv;
        if (uu < 0.0f || uu > 1.0f) return false;
        const Vec3 q = math::cross(s, tr.e1);
        const float vv = math::dot(d, q) * inv;
        if (vv < 0.0f || uu + vv > 1.0f) return false;
        const float tt = math::dot(tr.e2, q) * inv;
        if (tt <= 0.0f || tt >= tmax) return false;
        t = tt;
        bu = uu;
        bv = vv;
        return true;
    }

    bool closest(Vec3 o, Vec3 d, float& th, std::uint32_t& hit, float& hu, float& hv) const {
        th = 1e30f;
        hit = 0;
        hu = hv = 0;
        if (geo_.nodes.empty()) return false;
        const Vec3 inv{safe_inv(d.x), safe_inv(d.y), safe_inv(d.z)};
        std::uint32_t sn[kStack];
        float st[kStack];
        int sp = 0;
        float t0 = 0;
        if (!slab(o, inv, geo_.nodes[0].bmin, geo_.nodes[0].bmax, th, t0)) return false;
        sn[0] = 0;
        st[0] = t0;
        sp = 1;
        bool found = false;
        while (sp > 0) {
            --sp;
            const std::uint32_t ni = sn[sp];
            if (st[sp] > th) continue;
            const PathTraceGeometry::Node& n = geo_.nodes[ni];
            if (n.count > 0) {
                for (std::uint32_t i = n.first; i < n.first + n.count; ++i) {
                    float t = 0, bu = 0, bv = 0;
                    if (intersect(o, d, i, th, t, bu, bv)) {
                        th = t;
                        hu = bu;
                        hv = bv;
                        hit = i;
                        found = true;
                    }
                }
                continue;
            }
            const std::uint32_t l = ni + 1, r = n.first;
            float tl = 0, tr = 0;
            const bool hl = slab(o, inv, geo_.nodes[l].bmin, geo_.nodes[l].bmax, th, tl);
            const bool hr = slab(o, inv, geo_.nodes[r].bmin, geo_.nodes[r].bmax, th, tr);
            if (sp > 61) {
                if (hl) {
                    sn[sp] = l;
                    st[sp++] = tl;
                }
                continue;
            }
            if (hl && hr) {
                if (tl < tr) {
                    sn[sp] = r;
                    st[sp++] = tr;
                    sn[sp] = l;
                    st[sp++] = tl;
                } else {
                    sn[sp] = l;
                    st[sp++] = tl;
                    sn[sp] = r;
                    st[sp++] = tr;
                }
            } else if (hl) {
                sn[sp] = l;
                st[sp++] = tl;
            } else if (hr) {
                sn[sp] = r;
                st[sp++] = tr;
            }
        }
        return found;
    }

    bool occluded(Vec3 o, Vec3 d, float tmax) const {
        if (geo_.nodes.empty()) return false;
        const Vec3 inv{safe_inv(d.x), safe_inv(d.y), safe_inv(d.z)};
        std::uint32_t sn[kStack];
        int sp = 0;
        sn[sp++] = 0;
        while (sp > 0) {
            const std::uint32_t ni = sn[--sp];
            const PathTraceGeometry::Node& n = geo_.nodes[ni];
            float tn = 0;
            if (!slab(o, inv, n.bmin, n.bmax, tmax, tn)) continue;
            if (n.count > 0) {
                for (std::uint32_t i = n.first; i < n.first + n.count; ++i) {
                    float t = 0, bu = 0, bv = 0;
                    if (intersect(o, d, i, tmax, t, bu, bv)) return true;
                }
                continue;
            }
            if (sp > 61) continue;
            sn[sp++] = ni + 1;
            sn[sp++] = n.first;
        }
        return false;
    }

    static void basis(Vec3 n, Vec3& t, Vec3& b) {
        const float s = n.z >= 0.0f ? 1.0f : -1.0f;
        const float a = -1.0f / (s + n.z);
        const float bb = n.x * n.y * a;
        t = {1.0f + s * n.x * n.x * a, s * bb, -s * n.x};
        b = {bb, s + n.y * n.y * a, -n.y};
    }

    static Vec3 ggx_sample(const Shade& s, float u1, float u2) {
        const float a2 = s.alpha * s.alpha;
        const float ct = std::sqrt((1.0f - u1) / (1.0f + (a2 - 1.0f) * u1));
        const float st = std::sqrt(std::max(0.0f, 1.0f - ct * ct));
        const float phi = 6.28318530717959f * u2;
        Vec3 t, b;
        basis(s.n, t, b);
        const Vec3 h = math::normalize(t * (st * std::cos(phi)) + b * (st * std::sin(phi)) + s.n * ct);
        return math::normalize(h * (2.0f * math::dot(s.v, h)) - s.v);
    }

    static Vec3 cosine_sample(Vec3 n, float u1, float u2) {
        const float r = std::sqrt(u1);
        const float phi = 6.28318530717959f * u2;
        Vec3 t, b;
        basis(n, t, b);
        const float z = std::sqrt(std::max(0.0f, 1.0f - u1));
        return math::normalize(t * (r * std::cos(phi)) + b * (r * std::sin(phi)) + n * z);
    }

    Vec3 direct(Vec3 p, const Shade& sh, Vec3 g, Rng& rng) const {
        const Vec3 n = sh.n;
        Vec3 e{0, 0, 0};
        const float eps = geo_.epsilon;
        const Vec3 origin = p + g * eps;
        for (const TraceLight& l : lights_) {
            Vec3 ldir;
            float dist = 0, atten = 0;
            if (l.type == 0) {
                ldir = -l.dir;
                dist = 1e30f;
                atten = 1.0f;
            } else if (l.type == 3) {
                const float a = rng.next(), b = rng.next();
                const Vec3 nl = l.dir, ex = l.right, ey = math::cross(nl, ex);
                const float w = l.width, h = l.height;
                const Vec3 dp = p - l.pos;
                if (math::dot(dp, nl) <= 0.0f) continue;
                const float qx = std::clamp(math::dot(dp, ex), -w * 0.5f, w * 0.5f);
                const float qy = std::clamp(math::dot(dp, ey), -h * 0.5f, h * 0.5f);
                const float nearest = math::length(l.pos + ex * qx + ey * qy - p);
                if (nearest >= l.range) continue;
                const float rr = nearest / std::max(l.range, 1e-4f);
                const float falloff = std::clamp(1.0f - rr * rr * rr * rr, 0.0f, 1.0f);
                const Vec3 sp = l.pos + ex * ((a - 0.5f) * w) + ey * ((b - 0.5f) * h);
                const Vec3 to = sp - p;
                dist = math::length(to);
                if (!(dist > 1e-5f)) continue;
                ldir = to / dist;
                const float emit = math::dot(-ldir, nl);
                if (emit <= 0.0f) continue;
                atten = falloff * falloff * emit / std::max(dist * dist, w * h / 64.0f);
            } else {
                const Vec3 to = l.pos - p;
                dist = math::length(to);
                if (!(dist > 1e-5f) || dist >= l.range) continue;
                ldir = to / dist;
                const float r = dist / std::max(l.range, 1e-4f);
                const float falloff = std::clamp(1.0f - r * r * r * r, 0.0f, 1.0f);
                atten = falloff * falloff / (dist * dist + 1.0f);
                if (l.type == 2) {
                    const float cd = math::dot(-ldir, l.dir);
                    const float t = std::clamp((cd - l.cos_outer) / std::max(l.cos_inner - l.cos_outer, 1e-4f), 0.0f, 1.0f);
                    atten *= t * t;
                }
            }
            const float ndl = math::dot(n, ldir);
            if (ndl <= 0.0f || atten <= 0.0f) continue;
            if (l.shadows) {
                const float tmax = l.type == 0 ? 1e30f : std::max(dist - 2.0f * eps, 0.0f);
                if (occluded(origin, ldir, tmax)) continue;
            }
            e += l.radiance * sh.eval(ldir) * (ndl * atten);
        }
        if (sampler_.inv_total > 0.0f) {
            // One sky direction drawn from the table (ADR-2444), weighted against the BSDF's
            // chance of finding it with the power heuristic; four numbers are always drawn.
            const float u0 = rng.next(), u1 = rng.next(), u2 = rng.next(), u3 = rng.next();
            const Vec3 l = sky_sample(sampler_, u0, u1, u2, u3);
            const float ndl = math::dot(sh.n, l);
            if (ndl > 0.0f && math::dot(g, l) > 0.0f) {
                const Vec3 le = sky_lookup(sky_, l);
                const float pe = luminance(le) * sampler_.inv_total;
                if (pe > 0.0f && !occluded(origin, l, 1e30f))
                    e += le * sh.eval(l) * (ndl * power_weight(pe, sh.pdf(l)) / pe);
            }
        }
        return e;
    }

    Vec3 trace(Vec3 o, Vec3 d, Rng& rng) const {
        Vec3 throughput{1, 1, 1}, radiance{0, 0, 0};
        float last_pdf = 0.0f; // the BSDF density of the last bounce; 0 for camera and glass rays
        for (std::uint32_t bounce = 0;; ++bounce) {
            float t = 0, bu = 0, bv = 0;
            std::uint32_t ti = 0;
            if (!closest(o, d, t, ti, bu, bv)) {
                const Vec3 le = sky_.empty() ? scene_.sky.evaluate(d) : sky_lookup(sky_, d);
                float wgt = 1.0f;
                if (sampler_.inv_total > 0.0f && last_pdf > 0.0f) wgt = power_weight(last_pdf, luminance(le) * sampler_.inv_total);
                radiance += throughput * le * wgt;
                break;
            }
            const PathTraceGeometry::Triangle& tr = geo_.triangles[ti];
            const Vec3 p = o + d * t;
            Vec3 g = math::normalize(math::cross(tr.e1, tr.e2));
            const bool entering = math::dot(d, g) < 0.0f; // the triangle's front faces outwards
            if (math::dot(d, g) > 0.0f) g = -g;
            const float w = 1.0f - bu - bv;
            Vec3 n = tr.n0 * w + tr.n1 * bu + tr.n2 * bv;
            const float nl = math::length(n);
            n = nl > 1e-6f ? n / nl : g;
            if (math::dot(n, g) < 0.0f) n = -n;
            const Material& m = materials_[tr.instance];
            Vec3 albedo = m.albedo;
            const LightmapInstance& inst = scene_.instances[tr.instance];
            if (inst.albedo_texture && !inst.albedo_texture->empty())
                albedo = albedo * texel_linear(*inst.albedo_texture, tr.uv0 * w + tr.uv1 * bu + tr.uv2 * bv);
            if (m.transmission > 0.0f && rng.next() < m.transmission) {
                // Glass: no light sampling (a delta BSDF); reflect with the Fresnel chance, else
                // refract, tinted by the albedo on the way in.
                radiance += throughput * m.emissive;
                if (bounce >= settings_.bounces) break;
                const float eta = entering ? 1.0f / m.ior : m.ior;
                Vec3 refr{0, 0, 0};
                const float f = dielectric(d, n, eta, refr);
                if (rng.next() < f) {
                    d = math::normalize(d - n * (2.0f * math::dot(d, n)));
                    if (math::dot(d, g) <= 0.0f) d = math::normalize(d - g * (2.0f * math::dot(d, g)));
                    o = p + g * geo_.epsilon;
                } else {
                    if (entering) throughput = throughput * math::min(math::max(albedo, Vec3{0.0f}), Vec3{1.0f});
                    if (max3(throughput) < 1e-3f) break;
                    d = math::dot(refr, g) < 0.0f ? refr : math::normalize(refr - g * (2.0f * math::dot(refr, g)));
                    o = p - g * geo_.epsilon;
                }
                last_pdf = 0.0f;
                continue;
            }
            albedo = clamp_albedo(albedo);
            const Shade sh(n, -d, albedo, m.specular, m.roughness);
            radiance += throughput * m.emissive;
            radiance += throughput * direct(p, sh, g, rng);
            if (bounce >= settings_.bounces) break;
            if (!sh.spec) {
                throughput = throughput * albedo;
                if (max3(throughput) < 1e-3f) break;
                const float u1 = rng.next(), u2 = rng.next();
                d = cosine_sample(n, u1, u2);
                if (math::dot(d, g) <= 0.0f) d = math::normalize(d - g * (2.0f * math::dot(d, g)));
                last_pdf = sh.pdf(d);
            } else {
                if (max3(throughput) < 1e-3f) break;
                const float c = rng.next(), u1 = rng.next(), u2 = rng.next();
                const Vec3 l = c < sh.p_spec ? ggx_sample(sh, u1, u2) : cosine_sample(n, u1, u2);
                const float pdf = sh.pdf(l);
                if (math::dot(l, g) <= 0.0f || !(pdf > 1e-8f)) break;
                throughput = throughput * sh.eval(l) * (math::dot(n, l) / pdf);
                d = l;
                last_pdf = pdf;
            }
            o = p + g * geo_.epsilon;
        }
        return radiance;
    }

    const LightmapScene& scene_;
    const PathTraceGeometry& geo_;
    const PathTraceSettings& settings_;
    std::vector<TraceLight> lights_;
    std::vector<Material> materials_;
    std::vector<Vec3> sky_;
    SkySampler sampler_; // empty unless the HDR sky is importance-sampled (ADR-2444)
    Vec3 fwd_, right_, up_;
};

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

PathTraceGeometry build_path_trace_geometry(const LightmapScene& scene) {
    PathTraceGeometry out;
    std::vector<bvh::Tri> tris;
    std::vector<std::vector<Vec3>> normals(scene.instances.size());
    for (std::uint32_t ii = 0; ii < scene.instances.size(); ++ii) {
        const LightmapInstance& inst = scene.instances[ii];
        if (!inst.mesh) continue;
        const MeshData& m = *inst.mesh;
        const math::Mat4 nm = math::transpose(math::inverse(inst.model));
        std::vector<Vec3> world(m.vertices.size());
        normals[ii].resize(m.vertices.size());
        for (std::size_t v = 0; v < m.vertices.size(); ++v) {
            world[v] = inst.model.transform_point(m.vertices[v].position);
            normals[ii][v] = math::normalize(nm.transform_vector(m.vertices[v].normal));
            if (finite3(world[v])) out.bounds.expand(world[v]);
        }
        for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3) {
            const std::uint32_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2];
            if (a >= world.size() || b >= world.size() || c >= world.size()) continue;
            bvh::Tri t;
            t.v0 = world[a];
            t.e1 = world[b] - world[a];
            t.e2 = world[c] - world[a];
            const Vec3 cr = math::cross(t.e1, t.e2);
            const float len = math::length(cr);
            if (!(len > 1e-12f) || !finite3(cr) || !finite3(t.v0)) continue;
            t.n = cr / len;
            t.instance = ii;
            t.i0 = a;
            t.i1 = b;
            t.i2 = c;
            tris.push_back(t);
        }
    }
    bvh::Bvh tree;
    tree.build(std::move(tris));
    out.nodes.reserve(tree.nodes().size());
    for (const bvh::BvhNode& n : tree.nodes()) out.nodes.push_back({n.bmin, n.first, n.bmax, n.count});
    out.triangles.reserve(tree.tris().size());
    for (const bvh::Tri& t : tree.tris()) {
        PathTraceGeometry::Triangle o;
        o.v0 = t.v0;
        o.e1 = t.e1;
        o.e2 = t.e2;
        o.instance = t.instance;
        const auto& ns = normals[t.instance];
        auto nrm = [&](std::uint32_t i) {
            const Vec3 v = ns[i];
            return finite3(v) && math::length(v) > 0.5f ? v : t.n;
        };
        o.n0 = nrm(t.i0);
        o.n1 = nrm(t.i1);
        o.n2 = nrm(t.i2);
        const MeshData& m = *scene.instances[t.instance].mesh;
        o.uv0 = m.vertices[t.i0].uv;
        o.uv1 = m.vertices[t.i1].uv;
        o.uv2 = m.vertices[t.i2].uv;
        out.triangles.push_back(o);
    }
    const float diag = out.bounds.valid() ? math::length(out.bounds.max - out.bounds.min) : 1.0f;
    out.epsilon = std::max(1e-4f, diag * 2e-5f);
    return out;
}

Result<PathTraceAovs> path_trace_aovs(const LightmapScene& scene, const PathTraceSettings& settings, jobs::JobSystem* jobs) {
    if (settings.width == 0 || settings.height == 0 || settings.width > 16384 || settings.height > 16384)
        return make_error(ErrorCode::InvalidArgument, "path trace: image size must be 1..16384 on each side");
    const PathTraceGeometry geo = build_path_trace_geometry(scene);
    const CpuTracer tracer(scene, geo, settings);
    PathTraceAovs out;
    for (ImageF* im : {&out.albedo, &out.normal}) {
        im->width = settings.width;
        im->height = settings.height;
        im->pixels.assign(static_cast<std::size_t>(settings.width) * settings.height * 4, 0.0f);
    }
    // A 2 x 2 grid per pixel, so an edge pixel holds the mix of both sides that the jittered
    // colour samples see.
    static constexpr float kGrid[4][2] = {{0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}};
    auto rows = [&](std::size_t begin, std::size_t end) {
        for (std::size_t y = begin; y < end; ++y)
            for (std::uint32_t x = 0; x < settings.width; ++x) {
                Vec3 a{0, 0, 0}, n{0, 0, 0};
                float z = 0.0f;
                int hits = 0;
                for (const auto& j : kGrid) {
                    Vec3 sa, sn;
                    float sz = 0.0f;
                    tracer.features(x, static_cast<std::uint32_t>(y), j[0], j[1], sa, sn, sz);
                    a += sa;
                    n += sn;
                    if (sz > 0.0f) {
                        z += sz;
                        ++hits;
                    }
                }
                const std::size_t i = (y * settings.width + x) * 4;
                a = a * 0.25f;
                const float nl = math::length(n);
                if (nl > 1e-6f) n = n / nl;
                out.albedo.pixels[i] = a.x;
                out.albedo.pixels[i + 1] = a.y;
                out.albedo.pixels[i + 2] = a.z;
                out.albedo.pixels[i + 3] = 1.0f;
                out.normal.pixels[i] = n.x;
                out.normal.pixels[i + 1] = n.y;
                out.normal.pixels[i + 2] = n.z;
                out.normal.pixels[i + 3] = hits ? z / static_cast<float>(hits) : 0.0f;
            }
    };
    if (jobs) jobs->parallel_for(0, settings.height, 1, rows);
    else rows(0, settings.height);
    return out;
}

Result<ImageF> path_trace_denoise(const ImageF& color, const PathTraceAovs& aovs, const ImageF* variance,
                                  const PathTraceDenoiseSettings& settings, jobs::JobSystem* jobs) {
    const std::uint32_t w = color.width, h = color.height;
    const std::size_t n = static_cast<std::size_t>(w) * h;
    if (w == 0 || h == 0 || color.pixels.size() != n * 4)
        return make_error(ErrorCode::InvalidArgument, "path trace denoise: empty or malformed colour image");
    for (const ImageF* im : {&aovs.albedo, &aovs.normal})
        if (im->width != w || im->height != h || im->pixels.size() != n * 4)
            return make_error(ErrorCode::InvalidArgument, "path trace denoise: the feature images must match the colour image's size");
    if (variance && (variance->width != w || variance->height != h || variance->pixels.size() != n * 4))
        return make_error(ErrorCode::InvalidArgument, "path trace denoise: the variance image must match the colour image's size");
    if (settings.iterations > 8 || !(settings.sigma_luminance > 0.0f) || !(settings.sigma_normal > 0.0f) || !(settings.sigma_depth > 0.0f))
        return make_error(ErrorCode::InvalidArgument, "path trace denoise: 0..8 iterations and positive sigmas");
    // Demodulate: filter the light arriving (colour / albedo) so texture detail stays sharp,
    // then multiply the albedo back. Non-finite input reads as black.
    std::vector<Vec3> cur(n), next(n), alb(n), nrm(n);
    std::vector<float> depth(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float* c = &color.pixels[i * 4];
        const float* a = &aovs.albedo.pixels[i * 4];
        const float* nn = &aovs.normal.pixels[i * 4];
        Vec3 v{c[0], c[1], c[2]};
        if (!finite3(v)) v = {0, 0, 0};
        alb[i] = {std::max(a[0], 0.0f), std::max(a[1], 0.0f), std::max(a[2], 0.0f)};
        if (!finite3(alb[i])) alb[i] = {1, 1, 1};
        auto demod = [](float x, float al) { return al > 0.01f ? x / al : x; };
        cur[i] = {demod(math::max(v, Vec3{0.0f}).x, alb[i].x), demod(math::max(v, Vec3{0.0f}).y, alb[i].y),
                  demod(math::max(v, Vec3{0.0f}).z, alb[i].z)};
        nrm[i] = {nn[0], nn[1], nn[2]};
        if (!finite3(nrm[i])) nrm[i] = {0, 0, 0};
        depth[i] = std::isfinite(nn[3]) ? std::max(nn[3], 0.0f) : 0.0f;
    }
    // Luminance noise, demodulated like the colour. From the tracer's per-pixel sample variance
    // when there are enough samples to trust it, else from the spread of the pixel means in a
    // 7 x 7 window of similar surfaces (SVGF's fallback for young pixels).
    auto lum = [](Vec3 v) { return luminance(v); };
    auto same_surface = [&](std::size_t p, std::size_t q) {
        if ((depth[p] > 0.0f) != (depth[q] > 0.0f)) return 0.0f;
        if (depth[p] <= 0.0f) return 1.0f;
        const float dz = std::fabs(depth[p] - depth[q]) / std::max(depth[p], 1e-4f);
        return std::pow(std::max(0.0f, math::dot(nrm[p], nrm[q])), settings.sigma_normal) * std::exp(-dz / settings.sigma_depth);
    };
    const std::uint32_t var_samples = variance ? static_cast<std::uint32_t>(std::max(variance->pixels[3], 0.0f)) : 0u;
    std::vector<float> var(n), var_next(n);
    auto spatial = [&](std::size_t begin, std::size_t end) {
        for (std::size_t y = begin; y < end; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t p = y * w + x;
                if (variance && var_samples >= 4) {
                    const float al = std::max(lum(alb[p]), 0.01f);
                    const float v = variance->pixels[p * 4];
                    var[p] = std::isfinite(v) ? std::max(v, 0.0f) / (al * al) : 0.0f;
                    continue;
                }
                float m1 = 0, m2 = 0, ws = 0;
                for (int dy = -3; dy <= 3; ++dy)
                    for (int dx = -3; dx <= 3; ++dx) {
                        const long long qx = static_cast<long long>(x) + dx, qy = static_cast<long long>(y) + dy;
                        if (qx < 0 || qy < 0 || qx >= static_cast<long long>(w) || qy >= static_cast<long long>(h)) continue;
                        const std::size_t q = static_cast<std::size_t>(qy) * w + static_cast<std::size_t>(qx);
                        const float wt = same_surface(p, q);
                        if (wt <= 0.0f) continue;
                        const float l = lum(cur[q]);
                        m1 += wt * l;
                        m2 += wt * l * l;
                        ws += wt;
                    }
                var[p] = ws > 0.0f ? std::max(m2 / ws - (m1 / ws) * (m1 / ws), 0.0f) : 0.0f;
            }
    };
    if (jobs) jobs->parallel_for(0, h, 1, spatial);
    else spatial(0, h);
    // Edge-avoiding a-trous wavelet filter guided by variance (Dammertz et al. 2010; Schied et
    // al. 2017, SVGF): a 5 x 5 B3-spline kernel whose taps spread by 2^i, weighted down across
    // normal and depth edges and by luminance differences measured against the local noise
    // (sigma_luminance standard deviations of the 3 x 3-blurred variance). The variance is
    // filtered with the squared weights, so later passes trust the colour more.
    static constexpr float kKernel[5] = {1.0f / 16.0f, 1.0f / 4.0f, 3.0f / 8.0f, 1.0f / 4.0f, 1.0f / 16.0f};
    for (std::uint32_t it = 0; it < settings.iterations; ++it) {
        const int step = 1 << it;
        auto rows = [&](std::size_t begin, std::size_t end) {
            for (std::size_t y = begin; y < end; ++y)
                for (std::uint32_t x = 0; x < w; ++x) {
                    const std::size_t p = y * w + x;
                    float vb = 0.0f, vbw = 0.0f;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const long long qx = static_cast<long long>(x) + dx, qy = static_cast<long long>(y) + dy;
                            if (qx < 0 || qy < 0 || qx >= static_cast<long long>(w) || qy >= static_cast<long long>(h)) continue;
                            const float k = (dx == 0 ? 0.5f : 0.25f) * (dy == 0 ? 0.5f : 0.25f);
                            vb += k * var[static_cast<std::size_t>(qy) * w + static_cast<std::size_t>(qx)];
                            vbw += k;
                        }
                    const float lp = lum(cur[p]);
                    const float denom = settings.sigma_luminance * std::sqrt(std::max(vb / vbw, 0.0f)) + 1e-4f;
                    Vec3 sum{0, 0, 0};
                    float wsum = 0.0f, vsum = 0.0f;
                    for (int ky = -2; ky <= 2; ++ky) {
                        const long long qy = static_cast<long long>(y) + static_cast<long long>(ky) * step;
                        if (qy < 0 || qy >= static_cast<long long>(h)) continue;
                        for (int kx = -2; kx <= 2; ++kx) {
                            const long long qx = static_cast<long long>(x) + static_cast<long long>(kx) * step;
                            if (qx < 0 || qx >= static_cast<long long>(w)) continue;
                            const std::size_t q = static_cast<std::size_t>(qy) * w + static_cast<std::size_t>(qx);
                            float wt = kKernel[kx + 2] * kKernel[ky + 2];
                            if ((depth[p] > 0.0f) != (depth[q] > 0.0f)) continue; // sky never mixes with surfaces
                            if (depth[p] > 0.0f) {
                                wt *= std::pow(std::max(0.0f, math::dot(nrm[p], nrm[q])), settings.sigma_normal);
                                const float dz = std::fabs(depth[p] - depth[q]) / std::max(depth[p], 1e-4f);
                                wt *= std::exp(-dz / (settings.sigma_depth * static_cast<float>(step)));
                            }
                            wt *= std::exp(-std::fabs(lum(cur[q]) - lp) / denom);
                            sum += cur[q] * wt;
                            wsum += wt;
                            vsum += wt * wt * var[q];
                        }
                    }
                    next[p] = wsum > 0.0f ? sum / wsum : cur[p];
                    var_next[p] = wsum > 0.0f ? vsum / (wsum * wsum) : var[p];
                }
        };
        if (jobs) jobs->parallel_for(0, h, 1, rows);
        else rows(0, h);
        cur.swap(next);
        var.swap(var_next);
    }
    ImageF out;
    out.width = w;
    out.height = h;
    out.pixels.resize(n * 4);
    for (std::size_t i = 0; i < n; ++i) {
        auto remod = [](float x, float al) { return al > 0.01f ? x * al : x; };
        out.pixels[i * 4] = remod(cur[i].x, alb[i].x);
        out.pixels[i * 4 + 1] = remod(cur[i].y, alb[i].y);
        out.pixels[i * 4 + 2] = remod(cur[i].z, alb[i].z);
        out.pixels[i * 4 + 3] = 1.0f;
    }
    return out;
}

Result<ImageF> path_trace_cpu(const LightmapScene& scene, const PathTraceSettings& settings, jobs::JobSystem* jobs,
                              PathTraceStats* stats, ImageF* variance) {
    if (settings.width == 0 || settings.height == 0 || settings.width > 16384 || settings.height > 16384)
        return make_error(ErrorCode::InvalidArgument, "path trace: image size must be 1..16384 on each side");
    const auto t0 = std::chrono::steady_clock::now();
    const PathTraceGeometry geo = build_path_trace_geometry(scene);
    const CpuTracer tracer(scene, geo, settings);
    ImageF img;
    img.width = settings.width;
    img.height = settings.height;
    img.pixels.assign(static_cast<std::size_t>(settings.width) * settings.height * 4, 0.0f);
    const std::uint32_t spp = std::max(settings.samples, 1u);
    if (variance) *variance = variance_image(settings.width, settings.height, spp);
    auto rows = [&](std::size_t begin, std::size_t end) {
        for (std::size_t y = begin; y < end; ++y)
            for (std::uint32_t x = 0; x < settings.width; ++x) {
                Vec3 sum{0, 0, 0};
                float sum_l2 = 0.0f;
                for (std::uint32_t s = 0; s < spp; ++s) {
                    const Vec3 c = tracer.pixel(x, static_cast<std::uint32_t>(y), s);
                    sum += c;
                    sum_l2 += luminance(c) * luminance(c);
                }
                const Vec3 c = sum / static_cast<float>(spp);
                if (variance)
                    variance->pixels[(y * settings.width + x) * 4] = mean_variance(sum_l2 / static_cast<float>(spp), luminance(c), spp);
                float* px = &img.pixels[(y * settings.width + x) * 4];
                px[0] = c.x;
                px[1] = c.y;
                px[2] = c.z;
                px[3] = 1.0f;
            }
    };
    if (jobs) jobs->parallel_for(0, settings.height, 1, rows);
    else rows(0, settings.height);
    if (stats) {
        stats->samples = spp;
        stats->triangles = geo.triangles.size();
        stats->nodes = static_cast<std::uint32_t>(geo.nodes.size());
        stats->trace_ms = ms_since(t0);
    }
    return img;
}

Image path_trace_display(const ImageF& image, float exposure_ev, bool aces) {
    Image out;
    out.width = image.width;
    out.height = image.height;
    out.pixels.assign(static_cast<std::size_t>(image.width) * image.height * 4, 255);
    const float scale = std::isfinite(exposure_ev) ? std::exp2(std::clamp(exposure_ev, -20.0f, 20.0f)) : 1.0f;
    auto encode = [&](float v) {
        v = std::isfinite(v) ? std::max(v * scale, 0.0f) : 0.0f;
        if (aces) v = (v * (2.51f * v + 0.03f)) / (v * (2.43f * v + 0.59f) + 0.14f);
        v = std::clamp(v, 0.0f, 1.0f);
        const float srgb = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        return static_cast<std::uint8_t>(std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f));
    };
    const std::size_t n = std::min(out.pixels.size(), image.pixels.size());
    for (std::size_t i = 0; i < n; i += 4)
        for (std::size_t c = 0; c < 3; ++c) out.pixels[i + c] = encode(image.pixels[i + c]);
    return out;
}

// --- GPU -------------------------------------------------------------------------------------

namespace {

struct GpuNode {
    float lo[4];
    float hi[4];
};
struct GpuTri {
    float v[7][4]; // v0, e1, e2, n0, n1, n2, (uv0, uv1); uv2 in n0.w, n1.w
};
struct GpuMaterial {
    float albedo[4];
    float emissive[4];
    float specular[4];  // w = roughness
    std::uint32_t tex[4]; // first texel, width, height, 1 when textured (ADR-2424)
};
struct GpuLight {
    float v[5][4];
};
struct Params {
    std::uint32_t dims[4];
    std::uint32_t counts[4];
    std::uint32_t seed[4];
    float eye[4], right[4], up[4], fwd[4], sky[4], horizon[4], ground[4];
};
static_assert(sizeof(GpuNode) == 32 && sizeof(GpuTri) == 112 && sizeof(GpuMaterial) == 64 && sizeof(GpuLight) == 80);
static_assert(sizeof(Params) == 160);

void put(float* dst, Vec3 v, float w) {
    dst[0] = v.x;
    dst[1] = v.y;
    dst[2] = v.z;
    dst[3] = w;
}

template <typename T> std::span<const std::uint8_t> bytes_of(const std::vector<T>& v) {
    return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof(T)};
}

} // namespace

Result<std::unique_ptr<GpuPathTracer>> GpuPathTracer::create(rhi::Device& device) {
    if (!device.capabilities().compute) return make_error(ErrorCode::Unsupported, "path trace: the device has no compute shaders");
    auto pipeline = create_builtin_compute_pipeline(device, "path_trace.comp");
    if (!pipeline) return make_error(pipeline.error().code, "path trace: " + pipeline.error().message);
    std::unique_ptr<GpuPathTracer> t(new GpuPathTracer(device));
    t->pipeline_ = pipeline.value();
    return t;
}

GpuPathTracer::~GpuPathTracer() {
    release_scene();
    if (pipeline_) device_.destroy(pipeline_);
}

void GpuPathTracer::release_scene() {
    for (rhi::BufferHandle* b : {&nodes_, &triangles_, &materials_, &lights_, &sky_buffer_, &textures_, &accum_})
        if (*b) {
            device_.destroy(*b);
            *b = {};
        }
}

Status GpuPathTracer::upload(const LightmapScene& scene, const PathTraceSettings& settings) {
    if (settings.width == 0 || settings.height == 0 || settings.width > 16384 || settings.height > 16384)
        return make_error(ErrorCode::InvalidArgument, "path trace: image size must be 1..16384 on each side");
    const std::uint64_t pixels = static_cast<std::uint64_t>(settings.width) * settings.height;
    if (pixels * 16 > 0x7fffffffull) return make_error(ErrorCode::LimitExceeded, "path trace: image too large for one buffer");
    const auto t0 = std::chrono::steady_clock::now();
    const PathTraceGeometry geo = build_path_trace_geometry(scene);
    if (geo.triangles.size() * sizeof(GpuTri) > 0x7fffffffull)
        return make_error(ErrorCode::LimitExceeded, "path trace: scene has too many triangles for one buffer");
    std::vector<GpuNode> nodes(std::max<std::size_t>(geo.nodes.size(), 1));
    for (std::size_t i = 0; i < geo.nodes.size(); ++i) {
        put(nodes[i].lo, geo.nodes[i].bmin, std::bit_cast<float>(geo.nodes[i].first));
        put(nodes[i].hi, geo.nodes[i].bmax, std::bit_cast<float>(geo.nodes[i].count));
    }
    std::vector<GpuTri> tris(std::max<std::size_t>(geo.triangles.size(), 1));
    for (std::size_t i = 0; i < geo.triangles.size(); ++i) {
        const auto& t = geo.triangles[i];
        put(tris[i].v[0], t.v0, std::bit_cast<float>(t.instance));
        put(tris[i].v[1], t.e1, 0);
        put(tris[i].v[2], t.e2, 0);
        put(tris[i].v[3], t.n0, t.uv2.x);
        put(tris[i].v[4], t.n1, t.uv2.y);
        put(tris[i].v[5], t.n2, 0);
        tris[i].v[6][0] = t.uv0.x;
        tris[i].v[6][1] = t.uv0.y;
        tris[i].v[6][2] = t.uv1.x;
        tris[i].v[6][3] = t.uv1.y;
    }
    // Albedo textures go into one buffer of packed sRGB texels, each image once, up to
    // kTexelBudget texels; textures past the budget fall back to their mean colour.
    constexpr std::uint64_t kTexelBudget = 64ull << 20;
    std::vector<std::uint32_t> texels;
    std::vector<std::pair<const Image*, std::uint32_t>> placed;
    std::uint32_t fallback_textures = 0;
    std::vector<GpuMaterial> mats(std::max<std::size_t>(scene.instances.size(), 1));
    for (std::size_t i = 0; i < scene.instances.size(); ++i) {
        const LightmapInstance& inst = scene.instances[i];
        Vec3 albedo = inst.albedo;
        const Image* tex = inst.albedo_texture;
        if (tex && !tex->empty() && tex->width > 0 && tex->height > 0 &&
            tex->pixels.size() >= static_cast<std::size_t>(tex->width) * tex->height * 4) {
            auto it = std::find_if(placed.begin(), placed.end(), [&](const auto& pr) { return pr.first == tex; });
            const std::uint64_t count = static_cast<std::uint64_t>(tex->width) * tex->height;
            if (it == placed.end() && texels.size() + count <= kTexelBudget) {
                placed.emplace_back(tex, static_cast<std::uint32_t>(texels.size()));
                const std::size_t at = texels.size();
                texels.resize(at + count);
                std::memcpy(texels.data() + at, tex->pixels.data(), count * 4);
                it = placed.end() - 1;
            }
            if (it != placed.end()) {
                mats[i].tex[0] = it->second;
                mats[i].tex[1] = tex->width;
                mats[i].tex[2] = tex->height;
                mats[i].tex[3] = 1;
            } else {
                albedo = albedo * image_mean(*tex);
                ++fallback_textures;
            }
        }
        // Textured materials keep the factor unclamped; the shader clamps after multiplying.
        // The shader clamps the diffuse albedo itself; glass tints with the unclamped colour.
        put(mats[i].albedo, math::max(finite3(albedo) ? albedo : Vec3{0.8f}, Vec3{0.0f}), clamp_transmission(inst.transmission));
        put(mats[i].emissive, inst.emissive, clamp_ior(inst.ior));
        put(mats[i].specular, clamp_specular(inst.specular), clamp_roughness(inst.roughness));
    }
    if (texels.empty()) texels.push_back(0);
    const std::vector<Vec3> sky_texels = sky_table(scene.sky);
    // Texels hold radiance and (w) their row's CDF; kSkyH more entries follow with the rows' CDF
    // in x and, in the first, 1 / total in y (ADR-2444).
    const SkySampler sampler = settings.sky_sampling ? sky_sampler(sky_texels) : SkySampler{};
    std::vector<float> sky(std::max<std::size_t>(sky_texels.empty() ? 1 : sky_texels.size() + kSkyH, 1) * 4, 0.0f);
    for (std::size_t i = 0; i < sky_texels.size(); ++i) put(&sky[i * 4], sky_texels[i], sampler.row.empty() ? 0.0f : sampler.row[i]);
    if (sampler.inv_total > 0.0f) {
        for (std::uint32_t y = 0; y < kSkyH; ++y) sky[(sky_texels.size() + y) * 4] = sampler.marginal[y];
        sky[sky_texels.size() * 4 + 1] = sampler.inv_total;
    }
    const std::vector<TraceLight> tl = trace_lights(scene);
    std::vector<GpuLight> lights(std::max<std::size_t>(tl.size(), 1));
    for (std::size_t i = 0; i < tl.size(); ++i) {
        const TraceLight& l = tl[i];
        put(lights[i].v[0], l.pos, static_cast<float>(l.type));
        put(lights[i].v[1], l.dir, l.range);
        put(lights[i].v[2], l.radiance, l.cos_inner);
        put(lights[i].v[3], l.right, l.cos_outer);
        put(lights[i].v[4], {l.width, l.height, l.shadows ? 1.0f : 0.0f}, 0);
    }
    release_scene();
    auto make = [&](const char* name, std::size_t size, std::uint32_t usage) -> Result<rhi::BufferHandle> {
        return device_.create_buffer({name, static_cast<std::uint32_t>(size), usage});
    };
    auto nb = make("path_trace_nodes", nodes.size() * sizeof(GpuNode), rhi::BufferUsageComputeRead);
    auto tb = make("path_trace_tris", tris.size() * sizeof(GpuTri), rhi::BufferUsageComputeRead);
    auto mb = make("path_trace_materials", mats.size() * sizeof(GpuMaterial), rhi::BufferUsageComputeRead);
    auto lb = make("path_trace_lights", lights.size() * sizeof(GpuLight), rhi::BufferUsageComputeRead);
    auto sb = make("path_trace_sky", sky.size() * sizeof(float), rhi::BufferUsageComputeRead);
    auto xb = make("path_trace_textures", texels.size() * sizeof(std::uint32_t), rhi::BufferUsageComputeRead);
    auto ab = make("path_trace_accum", pixels * 16, rhi::BufferUsageStorageWrite);
    if (!nb || !tb || !mb || !lb || !sb || !xb || !ab) {
        std::string why;
        for (auto* r : {&nb, &tb, &mb, &lb, &sb, &xb, &ab}) {
            if (r->ok()) device_.destroy(r->value());
            else if (why.empty()) why = r->error().message;
        }
        return make_error(ErrorCode::DeviceError, "path trace: buffer creation failed: " + why);
    }
    nodes_ = nb.value();
    triangles_ = tb.value();
    materials_ = mb.value();
    lights_ = lb.value();
    sky_buffer_ = sb.value();
    textures_ = xb.value();
    accum_ = ab.value();
    sky_table_ = !sky_texels.empty();
    sky_sampled_ = sampler.inv_total > 0.0f;
    node_count_ = static_cast<std::uint32_t>(geo.nodes.size());
    triangle_count_ = static_cast<std::uint32_t>(geo.triangles.size());
    light_count_ = static_cast<std::uint32_t>(tl.size());
    settings_ = settings;
    sky_ = scene.sky;
    epsilon_ = geo.epsilon;
    {
        auto cmd = device_.begin_commands();
        cmd.upload_buffer(nodes_, 0, bytes_of(nodes));
        cmd.upload_buffer(triangles_, 0, bytes_of(tris));
        cmd.upload_buffer(materials_, 0, bytes_of(mats));
        cmd.upload_buffer(lights_, 0, bytes_of(lights));
        cmd.upload_buffer(sky_buffer_, 0, bytes_of(sky));
        cmd.upload_buffer(textures_, 0, bytes_of(texels));
        cmd.submit_and_wait();
    }
    stats_ = {};
    stats_.triangles = triangle_count_;
    stats_.nodes = node_count_;
    stats_.textures = static_cast<std::uint32_t>(placed.size());
    stats_.mean_colour_textures = fallback_textures;
    stats_.trace_ms = ms_since(t0);
    reset();
    return {};
}

Status GpuPathTracer::set_view(const PathTraceSettings& settings) {
    if (!accum_) return make_error(ErrorCode::InvalidArgument, "path trace: no scene uploaded");
    if (settings.width != settings_.width || settings.height != settings_.height)
        return make_error(ErrorCode::InvalidArgument, "path trace: set_view cannot change the image size; upload again");
    settings_ = settings;
    reset();
    return {};
}

void GpuPathTracer::reset() {
    samples_ = 0;
    stats_.samples = 0;
    if (!accum_) return;
    const std::vector<std::uint8_t> zero(static_cast<std::size_t>(settings_.width) * settings_.height * 16, 0);
    auto cmd = device_.begin_commands();
    cmd.upload_buffer(accum_, 0, zero);
    cmd.submit_and_wait();
}

Status GpuPathTracer::accumulate(std::uint32_t samples) {
    if (!accum_) return make_error(ErrorCode::InvalidArgument, "path trace: no scene uploaded");
    if (samples == 0) return make_error(ErrorCode::InvalidArgument, "path trace: zero samples");
    if (device_.lost()) return make_error(ErrorCode::DeviceError, "path trace: " + device_.lost_reason());
    const auto t0 = std::chrono::steady_clock::now();
    const PathTraceCamera& c = settings_.camera;
    Vec3 fwd = math::normalize(c.target - c.position);
    if (!finite3(fwd) || math::length(fwd) < 0.5f) fwd = {0, 0, -1};
    Vec3 right = math::cross(fwd, c.up);
    if (math::length(right) < 1e-6f) right = math::cross(fwd, std::abs(fwd.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
    right = math::normalize(right);
    const Vec3 up = math::cross(right, fwd);
    const float th = std::tan(std::clamp(c.fov_y, 0.01f, 3.1f) * 0.5f);
    const float aspect = static_cast<float>(settings_.width) / static_cast<float>(settings_.height);
    Params p{};
    p.dims[0] = settings_.width;
    p.dims[1] = settings_.height;
    p.counts[0] = node_count_;
    p.counts[1] = triangle_count_;
    p.counts[2] = light_count_;
    p.counts[3] = settings_.bounces;
    p.seed[0] = static_cast<std::uint32_t>(settings_.seed ^ (settings_.seed >> 32u));
    p.seed[1] = sky_table_ ? (sky_sampled_ ? 2u : 1u) : 0u; // 2: importance-sampled (ADR-2444)
    p.seed[2] = kSkyW;
    p.seed[3] = kSkyH;
    put(p.eye, c.position, epsilon_);
    put(p.right, right * (th * aspect), 0);
    put(p.up, up * th, 0);
    put(p.fwd, fwd, 0);
    put(p.sky, sky_.sky, sky_.intensity);
    put(p.horizon, sky_.horizon, 0);
    put(p.ground, sky_.ground, 0);
    const std::uint32_t gx = (settings_.width + 7) / 8, gy = (settings_.height + 7) / 8;
    // A few samples per dispatch, one dispatch per command buffer: each dispatch reads and writes
    // the accumulation of its own pixels, and separate submissions keep every dispatch short
    // enough for drivers with a watchdog.
    std::uint32_t left = samples;
    while (left > 0) {
        const std::uint32_t n = std::min(left, 4u);
        p.dims[2] = samples_;
        p.dims[3] = n;
        auto cmd = device_.begin_commands();
        const rhi::BufferHandle rw[] = {accum_};
        rhi::ComputePass cp = cmd.begin_compute_pass(rw);
        if (!cp.active()) return make_error(ErrorCode::DeviceError, "path trace: could not begin a compute pass");
        cp.bind_pipeline(pipeline_);
        cp.bind_storage_buffer(0, nodes_);
        cp.bind_storage_buffer(1, triangles_);
        cp.bind_storage_buffer(2, materials_);
        cp.bind_storage_buffer(3, lights_);
        cp.bind_storage_buffer(4, sky_buffer_);
        cp.bind_storage_buffer(5, textures_);
        cmd.push_uniforms(rhi::ShaderStage::Compute, 0, p);
        cp.dispatch(gx, gy);
        cp.end();
        cmd.submit_and_wait();
        if (device_.lost()) return make_error(ErrorCode::DeviceError, "path trace: " + device_.lost_reason());
        samples_ += n;
        left -= n;
    }
    stats_.samples = samples_;
    stats_.trace_ms += ms_since(t0);
    return {};
}

Result<ImageF> GpuPathTracer::image(ImageF* variance) {
    if (!accum_) return make_error(ErrorCode::InvalidArgument, "path trace: no scene uploaded");
    auto raw = device_.read_buffer(accum_);
    if (!raw) return make_error(raw.error().code, "path trace: " + raw.error().message);
    const std::size_t count = static_cast<std::size_t>(settings_.width) * settings_.height;
    if (raw.value().size() < count * 16) return make_error(ErrorCode::DeviceError, "path trace: short readback");
    ImageF img;
    img.width = settings_.width;
    img.height = settings_.height;
    img.pixels.resize(count * 4);
    std::memcpy(img.pixels.data(), raw.value().data(), count * 16);
    const float n = static_cast<float>(samples_);
    const float inv = samples_ > 0 ? 1.0f / n : 0.0f;
    if (variance) *variance = variance_image(settings_.width, settings_.height, samples_);
    for (std::size_t i = 0; i < count; ++i) {
        float* px = &img.pixels[i * 4];
        px[0] *= inv;
        px[1] *= inv;
        px[2] *= inv;
        if (variance) {
            const float l = luminance({px[0], px[1], px[2]});
            variance->pixels[i * 4] = mean_variance(px[3] * inv, l, samples_);
        }
        px[3] = 1.0f;
    }
    return img;
}

} // namespace gamut::render
