// SPDX-License-Identifier: Apache-2.0
#pragma once
// Shared by the MIMIC hair review tests: a body and its strand layers drawn through the look
// development renderer (ADR-2661) and written as a PPM.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/groom/lookdev.hpp"

#include <doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace gamut::groom::lookdev_view {

using math::Vec3;

// The same views through the look development renderer (ADR-2661): sorted strands, deep opacity
// shadows from a portrait rig and a sky dome, the Chiang fibre BSDF, hair shadows on the skin.
inline void lookdev(const anatomy::Body& body, const std::vector<float>& mask, std::span<const StrandBuffer> layers, Vec3 eye, Vec3 target,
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

} // namespace gamut::groom::lookdev_view
