#include "gamut/groom/raster.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gamut::groom {
namespace {

using math::Vec3;
using math::Vec4;

struct Projected {
    float x, y, z, w; // pixels (y down), depth 0..1, clip w
    bool valid;
};

constexpr float kNearW = 1e-4f;

Projected project(const RasterCamera& cam, Vec3 p) noexcept {
    const Vec4 c = cam.view_proj * Vec4{p.x, p.y, p.z, 1.0f};
    if (!(c.w > kNearW)) return {0, 0, 0, 0, false};
    const float iw = 1.0f / c.w;
    const float nx = c.x * iw, ny = c.y * iw, nz = c.z * iw;
    return {(nx * 0.5f + 0.5f) * static_cast<float>(cam.width), (0.5f - ny * 0.5f) * static_cast<float>(cam.height),
            nz, c.w, nz >= 0.0f && nz <= 1.0f};
}

Vec3 shade(Vec3 albedo, Vec3 tangent, Vec3 view, const RasterLight& light) noexcept {
    const Vec3 l = math::normalize(light.direction * -1.0f);
    const float tl = std::clamp(math::dot(tangent, l), -1.0f, 1.0f);
    const float diffuse = std::sqrt(std::max(0.0f, 1.0f - tl * tl));
    const Vec3 h = math::normalize(l + view);
    const float th = std::clamp(math::dot(tangent, h), -1.0f, 1.0f);
    const float spec = light.specular * std::pow(std::sqrt(std::max(0.0f, 1.0f - th * th)), light.shininess);
    const Vec3 lit = albedo * (light.ambient + (1.0f - light.ambient) * diffuse) + Vec3{spec, spec, spec};
    return {lit.x * light.color.x, lit.y * light.color.y, lit.z * light.color.z};
}

struct Writer {
    StrandRaster& out;
    std::span<const float> scene_depth;
    RasterStats& stats;

    void add(int x, int y, float a, float z, Vec3 c) noexcept {
        if (a <= 0.0f || x < 0 || y < 0 || x >= static_cast<int>(out.width) || y >= static_cast<int>(out.height)) return;
        const std::size_t i = static_cast<std::size_t>(y) * out.width + static_cast<std::size_t>(x);
        if (!scene_depth.empty() && z > scene_depth[i]) return;
        a = std::min(a, kMaxFragmentCoverage);
        out.density[i] += -std::log1p(-a);
        out.weight[i] += a;
        out.radiance[i] = out.radiance[i] + c * a;
        out.depth[i] = std::min(out.depth[i], z);
        ++stats.fragments;
    }
};

// Wu line from a to b. Coverage per major-axis column is the strand's pixel width times the
// length of line inside the column (sqrt(1 + slope^2) per unit, times the part of the column the
// segment spans), split between the two nearest minor-axis pixels.
void draw_segment(Writer& w, const Projected& a, const Projected& b, float wa, float wb, Vec3 color) noexcept {
    const float dx = b.x - a.x, dy = b.y - a.y;
    const bool steep = std::fabs(dy) > std::fabs(dx);
    // Major axis u, minor axis v.
    float u0 = steep ? a.y : a.x, v0 = steep ? a.x : a.y, z0 = a.z, w0 = wa;
    float u1 = steep ? b.y : b.x, v1 = steep ? b.x : b.y, z1 = b.z, w1 = wb;
    if (u1 < u0) {
        std::swap(u0, u1);
        std::swap(v0, v1);
        std::swap(z0, z1);
        std::swap(w0, w1);
    }
    const float du = u1 - u0;
    const float slope = du > 1e-6f ? (v1 - v0) / du : 0.0f;
    const float stretch = std::sqrt(1.0f + slope * slope);
    const int first = static_cast<int>(std::floor(u0));
    const int last = static_cast<int>(std::floor(u1));
    const int limit = static_cast<int>(steep ? w.out.height : w.out.width);
    for (int col = std::max(first, 0); col <= std::min(last, limit - 1); ++col) {
        const float lo = std::max(static_cast<float>(col), u0);
        const float hi = std::min(static_cast<float>(col + 1), u1);
        const float span = du > 1e-6f ? hi - lo : 1.0f; // a point-like segment covers one column
        if (span <= 0.0f) continue;
        const float um = (lo + hi) * 0.5f;
        const float t = du > 1e-6f ? (um - u0) / du : 0.5f;
        const float v = v0 + slope * (um - u0) - 0.5f; // pixel centres at .5
        const float width = w0 + (w1 - w0) * t;
        const float z = z0 + (z1 - z0) * t;
        // A point-like segment's length is its own (sub-pixel) extent along the minor axis.
        const float length = du > 1e-6f ? span * stretch : std::max(std::fabs(v1 - v0), 0.0f);
        const float a_col = width * length;
        const int row = static_cast<int>(std::floor(v));
        const float frac = v - static_cast<float>(row);
        const int px0 = steep ? row : col, py0 = steep ? col : row;
        const int px1 = steep ? row + 1 : col, py1 = steep ? col : row + 1;
        w.add(px0, py0, a_col * (1.0f - frac), z, color);
        w.add(px1, py1, a_col * frac, z, color);
    }
}

} // namespace

RasterCamera make_raster_camera(const math::Mat4& view, const math::Mat4& proj, math::Vec3 eye, std::uint32_t width,
                                std::uint32_t height) {
    RasterCamera c;
    c.view_proj = proj * view;
    c.eye = eye;
    c.width = width;
    c.height = height;
    c.focal_pixels = proj.c[1].y * static_cast<float>(height) * 0.5f;
    return c;
}

void StrandRaster::clear(std::uint32_t w, std::uint32_t h) {
    width = w;
    height = h;
    const std::size_t n = static_cast<std::size_t>(w) * h;
    density.assign(n, 0.0f);
    weight.assign(n, 0.0f);
    radiance.assign(n, Vec3{});
    depth.assign(n, 1.0f);
}

float StrandRaster::opacity(std::uint32_t x, std::uint32_t y) const noexcept {
    if (x >= width || y >= height) return 0.0f;
    return 1.0f - std::exp(-density[static_cast<std::size_t>(y) * width + x]);
}

math::Vec3 StrandRaster::color(std::uint32_t x, std::uint32_t y) const noexcept {
    if (x >= width || y >= height) return {};
    const std::size_t i = static_cast<std::size_t>(y) * width + x;
    return weight[i] > 0.0f ? radiance[i] * (1.0f / weight[i]) : Vec3{};
}

float StrandRaster::coverage_sum() const noexcept {
    float s = 0.0f;
    for (float d : density) s += 1.0f - std::exp(-d);
    return s;
}

float strand_pixels(float width, float distance, float focal_pixels) noexcept {
    return distance > 0.0f ? width * focal_pixels / distance : std::numeric_limits<float>::infinity();
}

RasterStats raster_strands(const StrandBuffer& strands, const RasterCamera& camera, const RasterLight& light,
                           StrandRaster& out, std::span<const float> scene_depth) {
    RasterStats stats;
    const std::size_t pixels = static_cast<std::size_t>(camera.width) * camera.height;
    if (out.width != camera.width || out.height != camera.height || out.density.size() != pixels) out.clear(camera.width, camera.height);
    if (!scene_depth.empty() && scene_depth.size() != pixels) scene_depth = {};
    const std::uint32_t pps = strands.points_per_strand;
    if (pps < 2 || strands.points.size() < static_cast<std::size_t>(pps) * strands.strands) return stats;
    Writer writer{out, scene_depth, stats};
    const float fw = static_cast<float>(camera.width), fh = static_cast<float>(camera.height);
    for (std::uint32_t s = 0; s < strands.strands; ++s) {
        const Vec3 albedo = s < strands.colors.size() ? strands.colors[s] : Vec3{0.1f, 0.07f, 0.05f};
        const Vec4* p = strands.points.data() + static_cast<std::size_t>(s) * pps;
        Projected prev = project(camera, p[0].xyz());
        for (std::uint32_t j = 1; j < pps; ++j) {
            const Projected cur = project(camera, p[j].xyz());
            const Projected a = prev;
            prev = cur;
            if (!a.valid || !cur.valid) {
                ++stats.culled;
                continue;
            }
            if (std::max(a.x, cur.x) < 0.0f || std::min(a.x, cur.x) >= fw || std::max(a.y, cur.y) < 0.0f ||
                std::min(a.y, cur.y) >= fh) {
                ++stats.culled;
                continue;
            }
            const Vec3 p0 = p[j - 1].xyz(), p1 = p[j].xyz();
            const Vec3 d = p1 - p0;
            const float len = math::length(d);
            const Vec3 tangent = len > 0.0f ? d * (1.0f / len) : Vec3{0.0f, 1.0f, 0.0f};
            const Vec3 view = math::normalize(camera.eye - (p0 + p1) * 0.5f);
            const Vec3 c = shade(albedo, tangent, view, light);
            const float wa = std::max(p[j - 1].w, 0.0f) * camera.focal_pixels / a.w;
            const float wb = std::max(p[j].w, 0.0f) * camera.focal_pixels / cur.w;
            draw_segment(writer, a, cur, wa, wb, c);
            ++stats.segments;
        }
    }
    return stats;
}

} // namespace gamut::groom
