// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/impostor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace gamut::render {

using math::Vec2;
using math::Vec3;

Vec2 hemi_octahedral_encode(Vec3 d) noexcept {
    d.y = std::max(d.y, 0.0f);
    const float s = std::abs(d.x) + std::abs(d.y) + std::abs(d.z);
    if (!(s > 1e-20f)) return {0, 0};
    const float px = d.x / s, pz = d.z / s;
    return {px + pz, px - pz};
}

Vec3 hemi_octahedral_decode(Vec2 g) noexcept {
    const float px = (g.x + g.y) * 0.5f, pz = (g.x - g.y) * 0.5f;
    return math::normalize(Vec3{px, std::max(1.0f - std::abs(px) - std::abs(pz), 0.0f), pz});
}

ImpostorBasis impostor_basis(Vec3 d) noexcept {
    ImpostorBasis b;
    b.right = std::abs(d.y) < 0.999f ? math::normalize(math::cross(Vec3{0, 1, 0}, d)) : Vec3{1, 0, 0};
    b.up = math::cross(d, b.right);
    return b;
}

float ImpostorAtlas::coverage() const noexcept {
    if (albedo.pixels.empty()) return 0.0f;
    std::size_t covered = 0;
    for (std::size_t i = 3; i < albedo.pixels.size(); i += 4) covered += albedo.pixels[i] >= 128 ? 1 : 0;
    return static_cast<float>(covered) / static_cast<float>(albedo.pixels.size() / 4);
}

namespace {

float srgb_to_linear(float c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float linear_to_srgb(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}
std::uint8_t to_byte(float v) noexcept { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }

struct Lut {
    std::array<float, 256> linear{};
    Lut() {
        for (int i = 0; i < 256; ++i) linear[static_cast<std::size_t>(i)] = srgb_to_linear(static_cast<float>(i) / 255.0f);
    }
};
const Lut& lut() {
    static const Lut l;
    return l;
}

// Bilinear, repeating sample of an sRGB RGBA8 image: linear rgb, linear alpha.
math::Vec4 sample(const Image& img, Vec2 uv) noexcept {
    const float fx = (uv.x - std::floor(uv.x)) * static_cast<float>(img.width) - 0.5f;
    const float fy = (uv.y - std::floor(uv.y)) * static_cast<float>(img.height) - 0.5f;
    const float x0f = std::floor(fx), y0f = std::floor(fy);
    const float tx = fx - x0f, ty = fy - y0f;
    const auto wrap = [](long v, std::uint32_t n) {
        const long m = static_cast<long>(n);
        return static_cast<std::uint32_t>(((v % m) + m) % m);
    };
    const long x0 = static_cast<long>(x0f), y0 = static_cast<long>(y0f);
    math::Vec4 out{0, 0, 0, 0};
    const Lut& l = lut();
    for (int k = 0; k < 4; ++k) {
        const std::uint32_t x = wrap(x0 + (k & 1), img.width), y = wrap(y0 + (k >> 1), img.height);
        const float w = ((k & 1) ? tx : 1.0f - tx) * ((k >> 1) ? ty : 1.0f - ty);
        const std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4];
        out.x += l.linear[p[0]] * w;
        out.y += l.linear[p[1]] * w;
        out.z += l.linear[p[2]] * w;
        out.w += static_cast<float>(p[3]) / 255.0f * w;
    }
    return out;
}

struct Sample {
    float depth{-2.0f}; // towards the viewer in radii; -2 = empty
    Vec3 color, normal;
};

} // namespace

Result<ImpostorAtlas> bake_impostor(const MeshData& mesh, const ImpostorLook& look, const ImpostorBakeSettings& settings) {
    if (settings.frames < 2 || settings.frames > 16) return make_error(ErrorCode::InvalidArgument, "impostor frames must be 2..16");
    if (settings.frame_size < 8 || settings.frame_size > 512)
        return make_error(ErrorCode::InvalidArgument, "impostor frame size must be 8..512 pixels");
    if (settings.supersample < 1 || settings.supersample > 4)
        return make_error(ErrorCode::InvalidArgument, "impostor supersampling must be 1..4");
    if (mesh.indices.size() < 3 || mesh.vertices.empty()) return make_error(ErrorCode::InvalidArgument, "impostor mesh is empty");
    const Image* tex = look.base_color_texture;
    if (tex && (tex->width == 0 || tex->height == 0 || tex->pixels.size() < std::size_t{tex->width} * tex->height * 4)) tex = nullptr;

    // Bounding sphere: box centre, farthest referenced vertex.
    math::Aabb box;
    for (const std::uint32_t i : mesh.indices) {
        if (i >= mesh.vertices.size()) return make_error(ErrorCode::InvalidArgument, "impostor mesh index out of range");
        box.expand(mesh.vertices[i].position);
    }
    const Vec3 c = box.center();
    float r2 = 0.0f;
    for (const std::uint32_t i : mesh.indices) {
        const Vec3 v = mesh.vertices[i].position - c;
        r2 = std::max(r2, math::dot(v, v));
    }
    const float radius = std::sqrt(r2);
    if (!(radius > 1e-6f) || !std::isfinite(radius)) return make_error(ErrorCode::InvalidArgument, "impostor mesh has no extent");

    std::uint32_t fs = 8;
    while (fs < settings.frame_size) fs *= 2;
    const std::uint32_t n = settings.frames, ss = settings.supersample, hi = fs * ss;
    const std::uint32_t atlas = n * fs;

    ImpostorAtlas out;
    out.frames = n;
    out.frame_size = fs;
    out.center = c;
    out.radius = radius;
    out.triangles = static_cast<std::uint32_t>(mesh.indices.size() / 3);
    out.albedo.width = out.albedo.height = out.normal.width = out.normal.height = atlas;
    out.albedo.pixels.assign(std::size_t{atlas} * atlas * 4, 0);
    out.normal.pixels.assign(std::size_t{atlas} * atlas * 4, 0);

    // Per-vertex shading inputs, shared by every frame.
    const Lut& l = lut();
    std::vector<math::Vec4> vcolor(mesh.vertices.size());
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const std::uint32_t p = mesh.vertices[i].color;
        vcolor[i] = {l.linear[p & 0xFFu] * look.base_color.r, l.linear[(p >> 8) & 0xFFu] * look.base_color.g,
                     l.linear[(p >> 16) & 0xFFu] * look.base_color.b, static_cast<float>(p >> 24) / 255.0f * look.base_color.a};
    }

    std::vector<Sample> buf(std::size_t{hi} * hi);
    std::vector<Vec3> fpos(mesh.vertices.size());
    std::vector<float> lin(std::size_t{fs} * fs * 8); // per frame texel: rgb, a, normal xyz, depth
    const float half = static_cast<float>(hi) * 0.5f;
    for (std::uint32_t j = 0; j < n; ++j) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const Vec2 g{static_cast<float>(i) / static_cast<float>(n - 1) * 2.0f - 1.0f,
                         static_cast<float>(j) / static_cast<float>(n - 1) * 2.0f - 1.0f};
            const Vec3 d = hemi_octahedral_decode(g);
            const ImpostorBasis b = impostor_basis(d);
            std::fill(buf.begin(), buf.end(), Sample{});
            for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
                const Vec3 p = mesh.vertices[v].position - c;
                // Pixel x, pixel y (down), depth in radii towards the viewer.
                fpos[v] = {(math::dot(p, b.right) / radius) * half + half, half - (math::dot(p, b.up) / radius) * half,
                           math::dot(p, d) / radius};
            }
            for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
                const std::uint32_t i0 = mesh.indices[t], i1 = mesh.indices[t + 1], i2 = mesh.indices[t + 2];
                const Vec3 a = fpos[i0], bb = fpos[i1], cc = fpos[i2];
                const float area = (bb.x - a.x) * (cc.y - a.y) - (bb.y - a.y) * (cc.x - a.x);
                if (!(std::abs(area) > 1e-12f)) continue;
                const float inv = 1.0f / area;
                const int x0 = math::floor_to_int(std::min({a.x, bb.x, cc.x}), 0, static_cast<int>(hi));
                const int x1 = math::ceil_to_int(std::max({a.x, bb.x, cc.x}), -1, static_cast<int>(hi) - 1);
                const int y0 = math::floor_to_int(std::min({a.y, bb.y, cc.y}), 0, static_cast<int>(hi));
                const int y1 = math::ceil_to_int(std::max({a.y, bb.y, cc.y}), -1, static_cast<int>(hi) - 1);
                const Vertex3D& v0 = mesh.vertices[i0];
                const Vertex3D& v1 = mesh.vertices[i1];
                const Vertex3D& v2 = mesh.vertices[i2];
                for (int y = y0; y <= y1; ++y) {
                    const float py = static_cast<float>(y) + 0.5f;
                    for (int x = x0; x <= x1; ++x) {
                        const float px = static_cast<float>(x) + 0.5f;
                        const float w0 = ((bb.x - px) * (cc.y - py) - (bb.y - py) * (cc.x - px)) * inv;
                        const float w1 = ((cc.x - px) * (a.y - py) - (cc.y - py) * (a.x - px)) * inv;
                        const float w2 = 1.0f - w0 - w1;
                        if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
                        const float z = w0 * a.z + w1 * bb.z + w2 * cc.z;
                        Sample& s = buf[static_cast<std::size_t>(y) * hi + static_cast<std::size_t>(x)];
                        if (z <= s.depth) continue;
                        math::Vec4 col = vcolor[i0] * w0 + vcolor[i1] * w1 + vcolor[i2] * w2;
                        if (tex) {
                            const Vec2 uv = (v0.uv * w0 + v1.uv * w1 + v2.uv * w2);
                            const math::Vec4 tc = sample(*tex, {uv.x * look.uv_scale.x + look.uv_offset.x, uv.y * look.uv_scale.y + look.uv_offset.y});
                            col = {col.x * tc.x, col.y * tc.y, col.z * tc.z, col.w * tc.w};
                        }
                        if (look.alpha_cutoff > 0.0f && col.w < look.alpha_cutoff) continue;
                        Vec3 nrm = math::normalize(v0.normal * w0 + v1.normal * w1 + v2.normal * w2);
                        if (math::dot(nrm, d) < 0.0f) nrm = nrm * -1.0f; // foliage is two-sided
                        s.depth = z;
                        s.color = {col.x, col.y, col.z};
                        s.normal = {math::dot(nrm, b.right), math::dot(nrm, b.up), math::dot(nrm, d)};
                    }
                }
            }
            // Box-filter the supersamples into the frame.
            std::fill(lin.begin(), lin.end(), 0.0f);
            for (std::uint32_t y = 0; y < fs; ++y)
                for (std::uint32_t x = 0; x < fs; ++x) {
                    float* o = &lin[(std::size_t{y} * fs + x) * 8];
                    std::uint32_t covered = 0;
                    Vec3 col, nrm;
                    float depth = 0.0f;
                    for (std::uint32_t sy = 0; sy < ss; ++sy)
                        for (std::uint32_t sx = 0; sx < ss; ++sx) {
                            const Sample& s = buf[std::size_t{y * ss + sy} * hi + (x * ss + sx)];
                            if (s.depth < -1.5f) continue;
                            ++covered;
                            col = col + s.color;
                            nrm = nrm + s.normal;
                            depth += s.depth;
                        }
                    if (covered == 0) continue;
                    const float k = 1.0f / static_cast<float>(covered);
                    o[0] = col.x * k, o[1] = col.y * k, o[2] = col.z * k;
                    o[3] = static_cast<float>(covered) / static_cast<float>(ss * ss);
                    const Vec3 un = math::length(nrm) > 1e-6f ? math::normalize(nrm) : Vec3{0, 0, 1};
                    o[4] = un.x, o[5] = un.y, o[6] = un.z;
                    o[7] = depth * k;
                }
            // Dilate colour and normal into empty texels (within the frame), so bilinear and mip
            // filtering at the silhouette blend towards the plant's own colour, not black.
            std::vector<std::uint8_t> filled(std::size_t{fs} * fs);
            for (std::size_t p = 0; p < filled.size(); ++p) filled[p] = lin[p * 8 + 3] > 0.0f ? 1 : 0;
            std::vector<std::uint8_t> next;
            for (std::uint32_t pass = 0; pass < fs / 2; ++pass) {
                next = filled;
                bool grew = false;
                for (std::uint32_t y = 0; y < fs; ++y)
                    for (std::uint32_t x = 0; x < fs; ++x) {
                        const std::size_t p = std::size_t{y} * fs + x;
                        if (filled[p]) continue;
                        float acc[6] = {0, 0, 0, 0, 0, 0};
                        int count = 0;
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx) {
                                const int nx = static_cast<int>(x) + dx, ny = static_cast<int>(y) + dy;
                                if (nx < 0 || ny < 0 || nx >= static_cast<int>(fs) || ny >= static_cast<int>(fs)) continue;
                                const std::size_t q = static_cast<std::size_t>(ny) * fs + static_cast<std::size_t>(nx);
                                if (!filled[q]) continue;
                                for (int k = 0; k < 3; ++k) acc[k] += lin[q * 8 + static_cast<std::size_t>(k)];
                                for (int k = 0; k < 3; ++k) acc[3 + k] += lin[q * 8 + 4 + static_cast<std::size_t>(k)];
                                ++count;
                            }
                        if (count == 0) continue;
                        for (int k = 0; k < 3; ++k) lin[p * 8 + static_cast<std::size_t>(k)] = acc[k] / static_cast<float>(count);
                        for (int k = 0; k < 3; ++k) lin[p * 8 + 4 + static_cast<std::size_t>(k)] = acc[3 + k] / static_cast<float>(count);
                        next[p] = 1;
                        grew = true;
                    }
                filled.swap(next);
                if (!grew) break;
            }
            for (std::uint32_t y = 0; y < fs; ++y)
                for (std::uint32_t x = 0; x < fs; ++x) {
                    const float* o = &lin[(std::size_t{y} * fs + x) * 8];
                    const std::size_t dst = ((std::size_t{j} * fs + y) * atlas + std::size_t{i} * fs + x) * 4;
                    out.albedo.pixels[dst + 0] = to_byte(linear_to_srgb(o[0]));
                    out.albedo.pixels[dst + 1] = to_byte(linear_to_srgb(o[1]));
                    out.albedo.pixels[dst + 2] = to_byte(linear_to_srgb(o[2]));
                    out.albedo.pixels[dst + 3] = to_byte(o[3]);
                    const bool any = filled[std::size_t{y} * fs + x] != 0;
                    out.normal.pixels[dst + 0] = to_byte(any ? o[4] * 0.5f + 0.5f : 0.5f);
                    out.normal.pixels[dst + 1] = to_byte(any ? o[5] * 0.5f + 0.5f : 0.5f);
                    out.normal.pixels[dst + 2] = to_byte(any ? o[6] * 0.5f + 0.5f : 1.0f);
                    out.normal.pixels[dst + 3] = to_byte(o[3] > 0.0f ? o[7] * 0.5f + 0.5f : 0.5f);
                }
        }
    }
    return out;
}

MeshData impostor_quad(Vec3 c, float r) {
    MeshData m;
    const Vec2 corners[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (const Vec2 uv : corners) {
        Vertex3D v;
        // The vertex function places the corners from the uvs; positions only give the mesh its
        // bounds, the sphere's cube (opposite corners at either depth).
        v.position = {c.x + (uv.x * 2.0f - 1.0f) * r, c.y + (1.0f - uv.y * 2.0f) * r, c.z + (uv.x == uv.y ? -r : r)};
        v.normal = {0, 0, 1};
        v.uv = uv;
        m.vertices.push_back(v);
    }
    m.indices = {0, 3, 2, 0, 2, 1};
    return m;
}

std::string_view impostor_surface_code() noexcept {
    static constexpr std::string_view kCode = R"GLSL(
// Octahedral impostor (ADR-0956): see engine/render/include/gamut/render/impostor.hpp.
uniform vec4 impostor_sphere;   // object-space bounding sphere: centre xyz, radius w
uniform float impostor_frames;  // N: N x N baked views
uniform sampler2D impostor_albedo;
uniform sampler2D impostor_normal;

vec2 imp_encode(vec3 d) {
    d.y = max(d.y, 0.0);
    float s = abs(d.x) + abs(d.y) + abs(d.z);
    vec2 p = d.xz / max(s, 1e-20);
    return vec2(p.x + p.y, p.x - p.y);
}
vec3 imp_decode(vec2 g) {
    float px = (g.x + g.y) * 0.5, pz = (g.x - g.y) * 0.5;
    return normalize(vec3(px, max(1.0 - abs(px) - abs(pz), 0.0), pz));
}
void imp_basis(vec3 d, out vec3 r, out vec3 u) {
    r = abs(d.y) < 0.999 ? normalize(cross(vec3(0.0, 1.0, 0.0), d)) : vec3(1.0, 0.0, 0.0);
    u = cross(d, r);
}
// Atlas uv of billboard point p (object space, radii from the centre, on the plane facing `view`)
// seen through frame `cell`: the view ray through p meets that frame's plane.
vec2 imp_frame_uv(vec2 cell, vec3 p, vec3 view, float n, out float inside) {
    vec3 d = imp_decode(cell / (n - 1.0) * 2.0 - 1.0);
    vec3 r, u;
    imp_basis(d, r, u);
    float facing = dot(view, d);
    vec3 q = p - view * (dot(p, d) / (abs(facing) > 1e-3 ? facing : 1e-3));
    vec2 f = vec2(dot(q, r), dot(q, u));
    inside = step(max(abs(f.x), abs(f.y)), 1.0);
    f = clamp(f, vec2(-0.995), vec2(0.995)); // stay off the neighbouring frame
    return (cell + vec2(f.x * 0.5 + 0.5, 0.5 - f.y * 0.5)) / n;
}

#ifdef GAMUT_VERTEX_STAGE
void vertex(VertexInput i, inout Vertex v) {
    mat4 model = mat4(in_model0, in_model1, in_model2, in_model3);
    mat3 basis = mat3(model);
    float scale = length(basis[0]);
    vec3 centre = (model * vec4(impostor_sphere.xyz, 1.0)).xyz;
    // Camera (or light) position from the pass's view-projection: the eye is where clip w = 0
    // in every direction; orthographic passes look along clip +z.
    vec4 e = inverse(frame.view_proj) * vec4(0.0, 0.0, 1.0, 0.0);
    vec3 towards = abs(e.w) > 1e-12 ? e.xyz / e.w - centre : -e.xyz;
    towards = length(towards) > 1e-6 ? normalize(towards) : vec3(0.0, 0.0, 1.0);
    // The view in object space (rotation and uniform scale: the transpose undoes the rotation).
    vec3 view = normalize(transpose(basis) * towards);
    vec3 r, u;
    imp_basis(view, r, u);
    vec2 ab = i.uv * vec2(2.0, -2.0) + vec2(-1.0, 1.0); // quad corner, radii, y up
    vec3 p = r * ab.x + u * ab.y;
    v.world_position = centre + basis * (p * impostor_sphere.w);
    v.normal = towards;
    v.color = vec4(view * 0.5 + 0.5, 1.0);
    if (i.shadow) {
        // Shadow casters sample the nearest frame through the material's base colour texture.
        float n = impostor_frames;
        vec2 cell = clamp(floor((imp_encode(view) * 0.5 + 0.5) * (n - 1.0) + 0.5), vec2(0.0), vec2(n - 1.0));
        float inside;
        v.uv = imp_frame_uv(cell, p, view, n, inside);
    } else {
        v.uv = ab;
    }
}
#endif

void surface(SurfaceInput i, inout Surface s) {
    float n = impostor_frames;
    vec3 view = normalize(i.vertex_color.xyz * 2.0 - 1.0);
    vec3 r, u;
    imp_basis(view, r, u);
    vec2 ab = i.mesh_uv;
    vec3 p = r * ab.x + u * ab.y;
    // The three baked views around the viewing direction, weighted barycentrically on the grid.
    vec2 grid = clamp((imp_encode(view) * 0.5 + 0.5) * (n - 1.0), vec2(0.0), vec2(n - 1.0));
    vec2 base = min(floor(grid), vec2(n - 2.0));
    vec2 f = grid - base;
    vec2 c0, c1, c2;
    vec3 w;
    if (f.x + f.y < 1.0) {
        c0 = base; c1 = base + vec2(1.0, 0.0); c2 = base + vec2(0.0, 1.0);
        w = vec3(1.0 - f.x - f.y, f.x, f.y);
    } else {
        c0 = base + vec2(1.0); c1 = base + vec2(1.0, 0.0); c2 = base + vec2(0.0, 1.0);
        w = vec3(f.x + f.y - 1.0, 1.0 - f.y, 1.0 - f.x);
    }
    float in0, in1, in2;
    vec2 uv0 = imp_frame_uv(c0, p, view, n, in0);
    vec2 uv1 = imp_frame_uv(c1, p, view, n, in1);
    vec2 uv2 = imp_frame_uv(c2, p, view, n, in2);
    vec4 a0 = texture(impostor_albedo, uv0), a1 = texture(impostor_albedo, uv1), a2 = texture(impostor_albedo, uv2);
    a0.a *= in0; a1.a *= in1; a2.a *= in2;
    vec4 albedo = a0 * w.x + a1 * w.y + a2 * w.z;
    vec3 nv = (texture(impostor_normal, uv0).xyz * w.x + texture(impostor_normal, uv1).xyz * w.y +
               texture(impostor_normal, uv2).xyz * w.z) * 2.0 - 1.0;
    // Back to world space through the viewing basis at this pixel (yaw-only instances keep it exact).
    vec3 wr, wu;
    imp_basis(i.view_dir, wr, wu);
    vec3 normal = wr * nv.x + wu * nv.y + i.view_dir * nv.z;
    // Colours are dilated past the silhouette, so straight (not premultiplied) blending is right.
    s.base_color = albedo.rgb;
    s.alpha = albedo.a;
    s.normal = length(normal) > 1e-4 ? normalize(normal) : i.view_dir;
    s.metallic = 0.0;
}
)GLSL";
    return kCode;
}

} // namespace gamut::render
