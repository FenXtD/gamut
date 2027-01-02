// SPDX-License-Identifier: Apache-2.0
// MIMIC strand-hair review on the CPU (ADR-2660): the reference-sheet ponytail grown by
// groom::mimic_look_groom on the replica face design, drawn with the software strand raster
// (ADR-2315) over a depth-tested, Lambert-shaded skin, from the front, the side and the back.
// GAMUT_GROOM_REVIEW=<pixels> writes test_output/groom_review_{front,side,back}.ppm in seconds,
// so a groom change is judged without the GPU path; without it the test only checks the ponytail's
// shape (locks leave the tie and hang behind the head, loose locks frame the face).
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/raster.hpp"
#include "gamut/groom/lookdev.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>

using namespace gamut;
using namespace gamut::groom;
namespace mimic = gamut::anatomy::mimic;
using math::Vec3;
using math::Vec4;

namespace {

mimic::Look reference_ponytail(mimic::Design& design) {
    std::ifstream f(std::filesystem::path(GAMUT_SOURCE_DIR) / "tools/anatomy/fit/replica_face.gbody");
    std::string text((std::istreambuf_iterator<char>(f)), {});
    design = mimic::parse_text(text).design;
    mimic::Look look = mimic::parse_look(text).look;
    look.accessories = {};
    look.texture_size = 0;
    look.hair_style = mimic::HairStyle::Ponytail;
    look.hair = {};
    look.hair.tie_height = 0.8f, look.hair.tie_part = 1.0f, look.hair.loose = 1.0f, look.hair.volume = 0.5f;
    if (const char* g = std::getenv("GAMUT_GROOM_REVIEW_GROOM")) { // name:value,... hair controls
        std::string s = g;
        for (std::size_t p = 0; p < s.size();) {
            const std::size_t e = std::min(s.find(',', p), s.size()), c = s.find(':', p);
            if (c < e) {
                const int i = mimic::hair_control_index(s.substr(p, c - p));
                if (i >= 0) look.hair.*(mimic::hair_controls()[std::size_t(i)].field) = std::strtof(s.c_str() + c + 1, nullptr);
            }
            p = e + 1;
        }
    }
    return look;
}

void write_ppm(const std::string& path, std::uint32_t w, std::uint32_t h, const std::vector<Vec3>& img) {
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << w << " " << h << "\n255\n";
    for (const Vec3& c : img)
        for (const float v : {c.x, c.y, c.z}) {
            const float s = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(std::max(v, 0.0f), 1 / 2.4f) - 0.055f;
            f.put(static_cast<char>(std::clamp(int(s * 255 + 0.5f), 0, 255)));
        }
}

// Skin depth and Lambert colour under `light`, then the strands over it.
void review(const anatomy::Body& body, const std::vector<float>& mask, bool debug_mask, const StrandBuffer& sb, Vec3 eye, Vec3 target, std::uint32_t n, const std::string& path) {
    const math::Mat4 view = math::Mat4::look_at(eye, target, {0, 1, 0});
    const math::Mat4 proj = math::Mat4::perspective(0.5236f, 1.0f, 0.05f, 10.0f);
    const RasterCamera cam = make_raster_camera(view, proj, eye, n, n);
    const Vec3 ldir = math::normalize(Vec3{-0.45f, -0.6f, -0.65f}); // the key travels down, back, right
    std::vector<float> depth(std::size_t(n) * n, 1.0f);
    const Vec3 bg{0.028f, 0.028f, 0.034f};
    std::vector<Vec3> img(std::size_t(n) * n, bg);
    for (const anatomy::BodyPart& part : body.parts) {
        const bool skin = part.name == "skin";
        const Vec3 alb = skin ? Vec3{0.62f, 0.45f, 0.37f} : Vec3{0.3f, 0.3f, 0.3f};
        if (!skin && part.name.find("eye") == std::string::npos) continue;
        for (std::uint32_t i = 0; i + 2 < part.index_count; i += 3) {
            Vec3 p[3];
            float sx[3], sy[3], sz[3];
            bool ok = true;
            for (int k = 0; k < 3; ++k) {
                p[k] = body.positions[body.indices[part.first_index + i + k]];
                const Vec4 c = cam.view_proj * Vec4{p[k].x, p[k].y, p[k].z, 1};
                if (c.w < 1e-3f) ok = false;
                sx[k] = (c.x / c.w * 0.5f + 0.5f) * n, sy[k] = (0.5f - c.y / c.w * 0.5f) * n, sz[k] = c.z / c.w;
            }
            if (!ok) continue;
            Vec3 nrm = math::normalize(math::cross(p[1] - p[0], p[2] - p[0]));
            // Per-pixel scalp mask (the bake samples it smoothly; a per-triangle tint steps).
            float mv[3] = {0, 0, 0};
            const bool tinted = skin && !mask.empty();
            if (tinted)
                for (int k = 0; k < 3; ++k) mv[k] = mask[body.indices[part.first_index + i + k]];
            if (math::dot(nrm, eye - p[0]) < 0) nrm = nrm * -1.0f;
            const float lam = std::max(0.0f, math::dot(nrm, ldir * -1.0f));
            const Vec3 lit = alb * (0.18f + 0.9f * lam);
            const auto shade = [&](float m) {
                if (!tinted) return lit;
                if (debug_mask) return lit * (Vec3{1, 1, 1} * (1 - m) + Vec3{0.3f, 1.4f, 0.3f} * m);
                // the bake's scalp tone under hair (ADR-0622): dark hair colour where the mask is solid
                const float solid = std::clamp((m - 0.6f) / 0.35f, 0.0f, 1.0f);
                return lit * (Vec3{1, 1, 1} * (1 - solid) + Vec3{0.03f, 0.03f, 0.03f} * solid);
            };
            const int x0 = std::max(0, int(std::floor(std::min({sx[0], sx[1], sx[2]})))), x1 = std::min(int(n) - 1, int(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
            const int y0 = std::max(0, int(std::floor(std::min({sy[0], sy[1], sy[2]})))), y1 = std::min(int(n) - 1, int(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
            const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            if (std::abs(area) < 1e-9f) continue;
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float px = x + 0.5f, py = y + 0.5f;
                    const float w0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
                    const float w1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
                    const float w2 = 1 - w0 - w1;
                    if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                    const float z = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
                    const std::size_t o = std::size_t(y) * n + x;
                    if (z < 0 || z >= depth[o]) continue;
                    depth[o] = z, img[o] = shade(w0 * mv[0] + w1 * mv[1] + w2 * mv[2]);
                }
        }
    }
    StrandRaster r;
    r.clear(n, n);
    RasterLight light;
    light.direction = ldir;
    light.ambient = 0.2f, light.specular = 0.35f, light.shininess = 60.0f;
    (void)raster_strands(sb, cam, light, r, depth);
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x) {
            const float a = r.opacity(x, y);
            if (a <= 0) continue;
            Vec3& c = img[std::size_t(y) * n + x];
            c = c * (1 - a) + r.color(x, y) * a;
        }
    write_ppm(path, n, n, img);
}

// The same views through the look development renderer (ADR-2661): sorted strands, deep opacity
// shadows from a portrait rig and a sky dome, the Chiang fibre BSDF, hair shadows on the skin.
void lookdev(const anatomy::Body& body, const std::vector<float>& mask, std::span<const StrandBuffer> layers, Vec3 eye, Vec3 target,
             std::uint32_t n, const std::string& path) {
    const StrandBuffer& sb = layers[0];
    const math::Mat4 view = math::Mat4::look_at(eye, target, {0, 1, 0});
    const math::Mat4 proj = math::Mat4::perspective(0.5236f, 1.0f, 0.05f, 10.0f);
    // One mesh per drawn part: the skin, and the eye parts by name (the clear cornea, tear line
    // and occlusion shells are left out; brows and lashes are drawn as strands).
    std::vector<std::vector<std::uint32_t>> tris;
    std::vector<Vec3> albedo;
    for (const anatomy::BodyPart& part : body.parts) {
        const std::string& nm = part.name;
        Vec3 a{-1, -1, -1};
        if (nm == "skin") a = {0, 0, 0};
        else if (nm.find("sclera") != std::string::npos) a = {0.55f, 0.5f, 0.46f};
        else if (nm.find("iris") != std::string::npos) a = {0.06f, 0.03f, 0.015f};
        else if (nm.find("pupil") != std::string::npos) a = {0.004f, 0.004f, 0.004f};
        else if (nm.find("teeth") != std::string::npos) a = {0.5f, 0.45f, 0.38f};
        if (a.x < 0) continue;
        tris.emplace_back(body.indices.begin() + part.first_index, body.indices.begin() + part.first_index + part.index_count);
        albedo.push_back(a);
    }
    // Skin albedo with the bake's scalp tone under hair (ADR-0622), linear.
    const Vec3 skin_albedo{0.5f, 0.32f, 0.25f};
    const Vec3 hair_root = sb.colors.empty() ? Vec3{0.02f, 0.015f, 0.012f} : sb.colors[0];
    std::vector<Vec3> colors(body.positions.size(), skin_albedo);
    for (std::size_t v = 0; v < colors.size() && v < mask.size(); ++v) {
        const float solid = std::clamp((mask[v] - 0.45f) / 0.45f, 0.0f, 1.0f);
        colors[v] = skin_albedo * (1 - solid * 0.85f) + hair_root * (solid * 0.85f);
    }
    // Eyes: iris and pupil painted by the angle from each eyeball's forward axis.
    std::vector<Vec3> eye_colors(body.positions.size(), Vec3{0.55f, 0.5f, 0.46f});
    for (std::size_t i = 0; i < tris.size(); ++i) {
        if (!(albedo[i].x > 0.5f)) continue;
        for (int side = -1; side <= 1; side += 2) {
            Vec3 c{}, mx{-1e9f, -1e9f, -1e9f};
            float cnt = 0;
            for (const std::uint32_t v : tris[i]) if ((body.positions[v].x > 0) == (side > 0)) c += body.positions[v], cnt += 1, mx.z = std::max(mx.z, body.positions[v].z);
            if (cnt == 0) continue;
            c = c * (1 / cnt);
            const float r = mx.z - c.z;
            for (const std::uint32_t v : tris[i]) {
                if ((body.positions[v].x > 0) != (side > 0)) continue;
                const Vec3 d = math::normalize(body.positions[v] - (c - Vec3{0, 0, r * 0.1f}));
                const float cz = d.z;
                Vec3 col{0.55f, 0.5f, 0.46f};
                if (cz > 0.965f) col = {0.004f, 0.004f, 0.004f};
                else if (cz > 0.86f) col = Vec3{0.09f, 0.045f, 0.02f} * (0.6f + 0.4f * (0.965f - cz) / 0.105f);
                else if (cz > 0.83f) col = {0.05f, 0.03f, 0.02f}; // limbal ring
                eye_colors[v] = col;
            }
        }
    }
    std::vector<LookdevMesh> meshes(tris.size());
    for (std::size_t i = 0; i < tris.size(); ++i) {
        meshes[i].positions = body.positions, meshes[i].indices = tris[i];
        if (albedo[i].x == 0 && albedo[i].y == 0) meshes[i].colors = colors;
        else meshes[i].albedo = albedo[i], meshes[i].wrap = 0.1f, meshes[i].specular = 0.2f, meshes[i].roughness = 0.12f;
        if (albedo[i].x > 0.5f) meshes[i].colors = eye_colors;
    }
    LookdevSettings st;
    st.width = st.height = n;
    const auto lights = portrait_lights({0, 0, 1});
    LookdevImage img;
    const LookdevStats s = render_lookdev(layers, meshes, proj * view, eye, lights, st, img);
    MESSAGE(path << ": " << s.segments << " segments, " << s.fragments << " fragments, " << s.shadow_maps << " shadow maps, " << s.seconds << " s");
    CHECK(write_ppm(img, path));
}

} // namespace

TEST_CASE("groom mimic review (ADR-2660): the reference-sheet ponytail grows behind the head with loose face-framing locks") {
    mimic::Design design;
    const mimic::Look look = reference_ponytail(design);
    auto grown = mimic_look_groom(design, look, "ponytail");
    REQUIRE(grown.ok());
    const Layer& layer = grown.value().groom.layers[0];
    auto scalp_sel = mimic_groom(grown.value().body, mimic::look_hair_options(grown.value().body, look), {.strands_per_cm2 = 1});
    REQUIRE(scalp_sel.ok());
    const SurfaceSelection& grown_scalp = scalp_sel.value().scalp;
    const anatomy::Body& body = grown.value().body;
    StrandBuffer sb;
    deform_strands(layer, guide_points(layer), {}, sb);
    REQUIRE(sb.strands > 5000);
    // The head: skin above the chin line.
    const float eye_y = body.height_m * 0.935f;
    std::uint32_t behind = 0, front_low = 0;
    for (std::uint32_t s = 0; s < sb.strands; ++s) {
        const Vec4 tip = sb.points[std::size_t(s + 1) * sb.points_per_strand - 1];
        if (tip.z < -0.05f && tip.y < eye_y) ++behind;
        if (tip.z > 0.03f && tip.y < eye_y - 0.03f) ++front_low;
    }
    MESSAGE("strands " << sb.strands << ", locks " << grown.value().locks << ", tips behind and below the eyes " << behind
                       << ", face-framing tips " << front_low);
    CHECK(behind > sb.strands / 3);
    CHECK(front_low > 50);

    if (std::getenv("GAMUT_GROOM_REVIEW_DEBUG")) {
        const std::vector<float> mask = mimic::scalp_mask(body);
        const auto region = [&](Vec3 p) { return std::abs(p.x) > 0.045f && (std::getenv("GAMUT_GROOM_REVIEW_DEBUG")[0] == 'L' ? p.x > 0 : p.x < 0) && p.y > eye_y - 0.01f && p.y < eye_y + 0.05f && p.z > -0.07f && p.z < 0.05f; };
        int mv = 0, lr = 0, sr = 0;
        for (std::size_t v = 0; v < mask.size(); ++v) if (mask[v] > 0.5f && region(body.positions[v])) ++mv;
        for (const Guide& g : layer.guides) if (region(g.root)) ++lr;
        for (std::uint32_t s2 = 0; s2 < sb.strands; ++s2) if (region(Vec3{sb.points[std::size_t(s2) * sb.points_per_strand].x, sb.points[std::size_t(s2) * sb.points_per_strand].y, sb.points[std::size_t(s2) * sb.points_per_strand].z})) ++sr;
        float wmin = 1, wmax = 0;
        // Height of strand points over the skin (nearest head vertex, along its normal).
        FieldSettings fset;
        fset.resolution = 160;
        const DistanceField field = build_distance_field(grown_scalp.surface, fset);
        std::vector<std::size_t> head;
        for (std::size_t v = 0; v < body.positions.size(); ++v) if (body.positions[v].y > eye_y - 0.08f) head.push_back(v);
        for (std::uint32_t k : {0u, 1u, 2u, 4u, 8u}) {
            int below = 0, n2 = 0; double sum = 0;
            for (std::uint32_t s2 = 0; s2 < sb.strands; s2 += 97) {
                const Vec4 q = sb.points[std::size_t(s2) * sb.points_per_strand + k];
                const Vec3 p{q.x, q.y, q.z};
                if (!region(Vec3{sb.points[std::size_t(s2) * sb.points_per_strand].x, sb.points[std::size_t(s2) * sb.points_per_strand].y, sb.points[std::size_t(s2) * sb.points_per_strand].z})) continue;
                const float h = field.sample(p);
                sum += h, ++n2; if (h < 0) ++below;
            }
            MESSAGE("point " << k << ": mean height " << (n2 ? sum / n2 * 1000 : 0) << " mm, below skin " << below << "/" << n2);
        }
        for (std::uint32_t k : {1u, 2u, 3u, 5u}) {
            int below = 0, n2 = 0; double sum = 0;
            for (const Guide& g : layer.guides) {
                if (!region(g.root) || k >= g.points.size()) continue;
                const Vec3 p = g.points[k];
                const float h = field.sample(p);
                sum += h, ++n2; if (h < 0) ++below;
            }
            MESSAGE("guide point " << k << ": mean height " << (n2 ? sum / n2 * 1000 : 0) << " mm, below skin " << below << "/" << n2 << ", seg " << math::length(layer.guides[0].points[1] - layer.guides[0].points[0]) * 1000 << " mm");
        }
        MESSAGE("side patch: scalp vertices " << mv << ", lock roots " << lr << ", strand roots " << sr << ", guides " << layer.guides.size());
        (void)wmin, (void)wmax;
    }
    if (const char* k = std::getenv("GAMUT_GROOM_REVIEW_ROOTS")) { // draw only the first K points of each strand
        const std::uint32_t keep = std::uint32_t(std::atoi(k));
        for (std::uint32_t s = 0; s < sb.strands; ++s)
            for (std::uint32_t p = keep; p < sb.points_per_strand; ++p) sb.points[std::size_t(s) * sb.points_per_strand + p].w = 0;
    }
    if (const char* v = std::getenv("GAMUT_GROOM_REVIEW")) {
        const std::uint32_t n = std::clamp<std::uint32_t>(std::uint32_t(std::atoi(v)), 128, 2048);
        std::filesystem::create_directories("test_output");
        const bool debug_mask = std::getenv("GAMUT_GROOM_REVIEW_MASK") != nullptr;
        const std::vector<float> mask = mimic::scalp_mask(body);
        const Vec3 t{0, eye_y - 0.03f, 0.0f};
        review(body, mask, debug_mask, sb, t + Vec3{0, 0.02f, 0.8f}, t, n, "test_output/groom_review_front.ppm");
        review(body, mask, debug_mask, sb, t + Vec3{-0.85f, 0.02f, -0.03f}, t + Vec3{0, 0, -0.03f}, n, "test_output/groom_review_side.ppm");
        review(body, mask, debug_mask, sb, t + Vec3{-0.5f, 0.1f, -0.75f}, t + Vec3{0, -0.03f, -0.03f}, n, "test_output/groom_review_back.ppm");
    }
    if (const char* v = std::getenv("GAMUT_GROOM_LOOKDEV")) {
        const std::uint32_t n = std::clamp<std::uint32_t>(std::uint32_t(std::atoi(v)), 128, 4096);
        std::filesystem::create_directories("test_output");
        const std::vector<float> mask = mimic::scalp_mask(body);
        const Vec3 t{0, eye_y - 0.03f, 0.0f};
        std::vector<StrandBuffer> layers{sb};
        if (auto face = mimic_face_groom(body); face.ok())
            for (const Layer& l : face.value().groom.layers) deform_strands(l, guide_points(l), {}, layers.emplace_back());
        lookdev(body, mask, layers, t + Vec3{0, 0.02f, 0.8f}, t, n, "test_output/groom_lookdev_front.ppm");
        lookdev(body, mask, layers, t + Vec3{-0.85f, 0.02f, -0.03f}, t + Vec3{0, 0, -0.03f}, n, "test_output/groom_lookdev_side.ppm");
        lookdev(body, mask, layers, t + Vec3{-0.5f, 0.1f, -0.75f}, t + Vec3{0, -0.03f, -0.03f}, n, "test_output/groom_lookdev_back.ppm");
    }
}
