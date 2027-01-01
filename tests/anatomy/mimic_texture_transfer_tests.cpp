// SPDX-License-Identifier: Apache-2.0
// MIMIC texture transfer (ADR-2407): a textured mesh's colour onto a baked body's skin map.
#include "gamut/anatomy/mimic_fit.hpp"
#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;

namespace {

float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

// A front projection: u across, v down the body (both within 0..1 for an adult).
std::array<float, 2> planar_uv(math::Vec3 p) { return {0.5f + p.x / 1.4f, 1.0f - p.y / 2.1f}; }

// A smooth test image: red follows u, green follows v, blue a slow wave.
Texture gradient_image() {
    Texture t;
    t.width = t.height = 128;
    t.rgba.resize(128 * 128 * 4);
    for (std::uint32_t y = 0; y < 128; ++y)
        for (std::uint32_t x = 0; x < 128; ++x) {
            const std::size_t o = (y * 128 + x) * 4;
            t.rgba[o + 0] = std::uint8_t(40 + x * 1.5f);
            t.rgba[o + 1] = std::uint8_t(30 + y * 1.6f);
            t.rgba[o + 2] = std::uint8_t(120 + 60 * std::sin(float(x + y) * 0.05f));
            t.rgba[o + 3] = 255;
        }
    return t;
}

// The image at uv, bilinear and clamped (the projection stays inside), in sRGB 0..255.
std::array<float, 3> expected(const Texture& t, std::array<float, 2> uv) {
    const float x = std::clamp(uv[0] * float(t.width) - 0.5f, 0.0f, float(t.width) - 1.001f);
    const float y = std::clamp(uv[1] * float(t.height) - 0.5f, 0.0f, float(t.height) - 1.001f);
    const auto ix = std::uint32_t(x), iy = std::uint32_t(y);
    const float fx = x - float(ix), fy = y - float(iy);
    std::array<float, 3> out{};
    for (int c = 0; c < 3; ++c) {
        const auto at = [&](std::uint32_t xx, std::uint32_t yy) { return srgb_to_linear(t.rgba[(yy * t.width + xx) * 4 + std::size_t(c)] / 255.0f); };
        const float l = (at(ix, iy) * (1 - fx) + at(ix + 1, iy) * fx) * (1 - fy) + (at(ix, iy + 1) * (1 - fx) + at(ix + 1, iy + 1) * fx) * fy;
        out[std::size_t(c)] = 255.0f * (l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f);
    }
    return out;
}

const Texture& skin_map(const Body& b) { return b.textures[std::size_t(b.parts[0].base_color_texture)]; }

std::array<float, 3> texel_at(const Texture& t, std::array<float, 2> uv) {
    const auto x = std::min(t.width - 1, std::uint32_t(std::max(0.0f, uv[0]) * float(t.width)));
    const auto y = std::min(t.height - 1, std::uint32_t(std::max(0.0f, uv[1]) * float(t.height)));
    const std::size_t o = (std::size_t(y) * t.width + x) * 4;
    return {float(t.rgba[o]), float(t.rgba[o + 1]), float(t.rgba[o + 2])};
}

// The skin of `b` as a textured mesh with the planar UVs of `uv_of` (its own vertex order),
// moved by a similarity. `keep` picks triangles by their first corner.
template <class Keep>
mimic::TexturedMesh textured_scan(const Body& b, math::Quat r, float scale, math::Vec3 t, const Body& uv_of, Keep keep) {
    mimic::TexturedMesh m;
    std::vector<std::uint32_t> remap(b.positions.size(), ~0u);
    const BodyPart& p = b.parts[0];
    for (std::uint32_t i = p.first_index; i + 2 < p.first_index + p.index_count; i += 3) {
        if (!keep(b.positions[b.indices[i]])) continue;
        for (int c = 0; c < 3; ++c) {
            const std::uint32_t v = b.indices[i + std::uint32_t(c)];
            if (remap[v] == ~0u) {
                remap[v] = std::uint32_t(m.positions.size());
                m.positions.push_back(r.rotate(b.positions[v]) * scale + t);
                m.uvs.push_back(planar_uv(uv_of.positions[v]));
            }
            m.indices.push_back(remap[v]);
        }
    }
    m.image = gradient_image();
    return m;
}

Body baked(const mimic::Params& p, std::uint32_t size = 512) {
    Body b = mimic::generate(p);
    mimic::BakeOptions bo;
    bo.skin_size = size;
    bo.eye_size = bo.mouth_size = 64;
    REQUIRE(mimic::bake_materials(b, {}, bo));
    return b;
}

// Median and 90th percentile of the colour error (sRGB steps) at the body's skin vertices.
std::array<float, 2> vertex_error(const Body& b, const Body& truth, const Texture& image) {
    std::vector<float> err;
    std::vector<std::uint8_t> seen(b.positions.size(), 0);
    const BodyPart& p = b.parts[0];
    for (std::uint32_t i = p.first_index; i < p.first_index + p.index_count; ++i) {
        const std::uint32_t v = b.indices[i];
        if (seen[v]) continue;
        seen[v] = 1;
        const auto e = expected(image, planar_uv(truth.positions[v]));
        const auto g = texel_at(skin_map(b), b.uvs[v]);
        err.push_back(std::max({std::abs(e[0] - g[0]), std::abs(e[1] - g[1]), std::abs(e[2] - g[2])}));
    }
    std::sort(err.begin(), err.end());
    return {err[err.size() / 2], err[err.size() * 9 / 10]};
}

} // namespace

TEST_CASE("MIMIC texture transfer: a textured scan's colour lands on the skin map (ADR-2407)") {
    const mimic::Params p = mimic::random(3).resolve();
    Body b = baked(p);
    const math::Quat r = math::Quat::axis_angle({0, 1, 0}, 0.7f) * math::Quat::axis_angle({1, 0, 0}, -1.5707963f);
    const math::Vec3 t{12, -3, 40};
    const mimic::TexturedMesh scan = textured_scan(b, r, 100.0f, t, b, [](math::Vec3) { return true; });
    mimic::TextureTransferOptions o;
    const math::Quat inv = r.conjugate();
    o.placement = {0.01f, inv, inv.rotate(t) * -0.01f, 1.0f};
    const mimic::TextureTransferResult res = mimic::transfer_texture(b, scan, o);
    INFO(res.error);
    REQUIRE(res.ok);
    MESSAGE("coverage " << res.coverage << ", mean distance " << res.mean_distance_mm << " mm in " << res.milliseconds << " ms");
    CHECK(res.coverage > 0.97f);
    CHECK(res.mean_distance_mm < 0.5f);
    const auto e = vertex_error(b, b, scan.image);
    MESSAGE("vertex colour error: median " << e[0] << ", 90th percentile " << e[1] << " sRGB steps");
    CHECK(e[0] < 3.0f);
    CHECK(e[1] < 10.0f);
}

TEST_CASE("MIMIC texture transfer: keep_detail keeps MIMIC's detail under the scan's colour (ADR-2407)") {
    const mimic::Params p = mimic::random(5).resolve();
    const Body original = baked(p, 256);
    mimic::TexturedMesh scan = textured_scan(original, {}, 1.0f, {}, original, [](math::Vec3) { return true; });
    for (std::size_t i = 0; i < scan.image.rgba.size(); i += 4) scan.image.rgba[i] = 150, scan.image.rgba[i + 1] = 110, scan.image.rgba[i + 2] = 90;
    // MIMIC's detail is what changes from one skin vertex to the next; its broad tone (lips, cheeks,
    // regional colour) is the scan's to replace. So the measure is the spread of the change of
    // log(result / MIMIC) along skin edges: 0 = MIMIC's fine detail kept exactly under the scan.
    const auto ratio_spread = [&](const Body& b, float& mean_r) {
        const BodyPart& part = b.parts[0];
        std::vector<float> lr(b.positions.size(), 0.0f);
        std::vector<std::uint8_t> ok(b.positions.size(), 0);
        double sum = 0;
        int n = 0;
        for (std::uint32_t k = part.first_index; k < part.first_index + part.index_count; ++k) {
            const std::uint32_t v = b.indices[k];
            if (ok[v]) continue;
            const auto a = texel_at(skin_map(original), original.uvs[v]);
            const auto g = texel_at(skin_map(b), b.uvs[v]);
            if (a[0] < 20 || g[0] < 1) continue;
            lr[v] = std::log(g[0] / a[0]), ok[v] = 1;
            sum += g[0], ++n;
        }
        mean_r = float(sum / std::max(n, 1));
        double s = 0;
        int edges = 0;
        for (std::uint32_t k = part.first_index; k + 2 < part.first_index + part.index_count; k += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t u = b.indices[k + std::uint32_t(e)], w = b.indices[k + std::uint32_t((e + 1) % 3)];
                if (!ok[u] || !ok[w]) continue;
                s += double(lr[u] - lr[w]) * double(lr[u] - lr[w]), ++edges;
            }
        return float(std::sqrt(s / double(std::max(edges, 1))));
    };
    Body flat = original, detailed = original;
    mimic::TextureTransferOptions o;
    REQUIRE(mimic::transfer_texture(flat, scan, o).ok);
    o.keep_detail = 1.0f;
    REQUIRE(mimic::transfer_texture(detailed, scan, o).ok);
    float mean_flat = 0, mean_detailed = 0;
    const float spread_flat = ratio_spread(flat, mean_flat), spread_detailed = ratio_spread(detailed, mean_detailed);
    MESSAGE("edge log-ratio change: flat " << spread_flat << ", detail kept " << spread_detailed << "; mean red " << mean_flat << " / "
                                      << mean_detailed);
    CHECK(spread_detailed < 0.5f * spread_flat);
    CHECK(mean_flat == doctest::Approx(150.0f).epsilon(0.03));
    CHECK(mean_detailed == doctest::Approx(150.0f).epsilon(0.12)); // the scan's tone at the detail scale
}

TEST_CASE("MIMIC texture transfer: texels the scan misses keep MIMIC's colour, tinted (ADR-2407)") {
    const mimic::Params p = mimic::random(9).resolve();
    const Body original = baked(p, 256);
    // Only the head and neck were scanned.
    mimic::TexturedMesh scan = textured_scan(original, {}, 1.0f, {}, original, [](math::Vec3 q) { return q.y > 1.45f; });
    for (std::size_t i = 0; i < scan.image.rgba.size(); i += 4) scan.image.rgba[i] = 200, scan.image.rgba[i + 1] = 120, scan.image.rgba[i + 2] = 100;
    Body tinted = original, plain = original;
    mimic::TextureTransferOptions o;
    const mimic::TextureTransferResult r = mimic::transfer_texture(tinted, scan, o);
    REQUIRE(r.ok);
    MESSAGE("coverage " << r.coverage << ", tint " << r.tint[0] << " " << r.tint[1] << " " << r.tint[2]);
    CHECK(r.coverage > 0.05f);
    CHECK(r.coverage < 0.6f);
    CHECK(r.tint[0] > r.tint[2]); // the scan is redder than MIMIC's default skin
    o.tint_uncovered = false;
    REQUIRE(mimic::transfer_texture(plain, scan, o).ok);
    // A foot vertex: untouched without the tint, scaled by the tint (in linear light) with it.
    std::size_t foot = 0;
    for (std::size_t v = 0; v < original.positions.size(); ++v)
        if (original.positions[v].y < original.positions[foot].y) foot = v;
    const auto a = texel_at(skin_map(original), original.uvs[foot]);
    const auto g = texel_at(skin_map(plain), plain.uvs[foot]);
    const auto h = texel_at(skin_map(tinted), tinted.uvs[foot]);
    for (int c = 0; c < 3; ++c) {
        CHECK(g[std::size_t(c)] == doctest::Approx(a[std::size_t(c)]).epsilon(0.02));
        const float want = srgb_to_linear(a[std::size_t(c)] / 255.0f) * r.tint[std::size_t(c)];
        CHECK(srgb_to_linear(h[std::size_t(c)] / 255.0f) == doctest::Approx(std::min(want, 1.0f)).epsilon(0.06));
    }
}

TEST_CASE("MIMIC texture transfer: bad inputs fail with a message (ADR-2407)") {
    const mimic::Params p = mimic::random(2).resolve();
    Body unbaked = mimic::generate(p);
    Body b = baked(p, 256);
    mimic::TexturedMesh scan = textured_scan(b, {}, 1.0f, {}, b, [](math::Vec3) { return true; });
    CHECK_FALSE(mimic::transfer_texture(unbaked, scan).ok);
    mimic::TexturedMesh no_uv = scan;
    no_uv.uvs.pop_back();
    CHECK_FALSE(mimic::transfer_texture(b, no_uv).ok);
    mimic::TexturedMesh no_image = scan;
    no_image.image = {};
    const auto r = mimic::transfer_texture(b, no_image);
    CHECK_FALSE(r.ok);
    CHECK_FALSE(r.error.empty());
    mimic::TextureTransferOptions o;
    o.pose_turns.resize(3);
    CHECK_FALSE(mimic::transfer_texture(b, scan, o).ok);
    // A mesh far away covers nothing but still succeeds, leaving MIMIC's colour.
    o.pose_turns.clear();
    o.placement.offset = {10, 0, 0};
    const auto far = mimic::transfer_texture(b, scan, o);
    REQUIRE(far.ok);
    CHECK(far.coverage == 0.0f);
}

TEST_CASE("MIMIC texture transfer: after conform, placement_of puts the scan on the finished body (ADR-2407)") {
    mimic::Params truth = mimic::random(11).resolve();
    truth.asymmetry = 0;
    truth.height_cm = 181.0f;
    const Body tb = mimic::generate(truth);
    const math::Quat r = math::Quat::axis_angle({0, 1, 0}, -0.9f);
    const mimic::TexturedMesh scan = textured_scan(tb, r, 100.0f, {5, 0, -20}, tb, [](math::Vec3) { return true; });
    mimic::ConformMesh cm{scan.positions, scan.indices};
    mimic::ConformOptions co;
    co.units_per_metre = 100.0f;
    const mimic::ConformResult fit = mimic::conform(cm, {}, co);
    INFO(fit.error);
    REQUIRE(fit.ok);
    MESSAGE("conform " << fit.rms_mm << " mm, height " << fit.params.height_cm << " cm, height_scale " << fit.height_scale);
    Body b = baked(fit.params);
    mimic::TextureTransferOptions o;
    o.placement = mimic::placement_of(fit);
    const mimic::TextureTransferResult res = mimic::transfer_texture(b, scan, o);
    REQUIRE(res.ok);
    MESSAGE("coverage " << res.coverage << ", mean distance " << res.mean_distance_mm << " mm");
    CHECK(res.coverage > 0.9f);
    CHECK(res.mean_distance_mm < 5.0f);
    // The scan came from a MIMIC body, so vertex v of the fit matches vertex v of the truth.
    const auto e = vertex_error(b, tb, scan.image);
    MESSAGE("vertex colour error: median " << e[0] << ", 90th percentile " << e[1] << " sRGB steps");
    CHECK(e[0] < 6.0f);
}
