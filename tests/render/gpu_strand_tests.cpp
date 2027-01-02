// SPDX-License-Identifier: Apache-2.0
// Groom strand rendering (ADR-0369): the strand chunk layout, and strands drawn through the
// built-in strand vertex stage with the hair shading model: they cover the pixels they should,
// thin strands keep a coverage share instead of vanishing or thickening, they shade by the hair
// model, and they cast sun shadows.
#include "gpu_fixture.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/render/strands.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/runtime/hot_reload.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/scene/scene.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <algorithm>
#include <string>
#include <thread>

using namespace gamut;
using namespace gamut::render;
using gamut::test::gpu;

TEST_CASE("strand chunks: mesh encodes strand, point and side; packing pads the last chunk") {
    const MeshData m = make_strand_chunk_mesh(5);
    CHECK(m.vertices.size() == kStrandChunkStrands * 5 * 2);
    CHECK(m.indices.size() == kStrandChunkStrands * 4 * 6);
    CHECK(m.skinned());
    CHECK(m.vertices[0].position == math::Vec3{0, 0, -1});
    CHECK(m.vertices[1].position == math::Vec3{0, 0, 1});
    CHECK(m.vertices.back().position == math::Vec3{kStrandChunkStrands - 1.0f, 4, 1});
    CHECK(m.vertices.back().uv == math::Vec2{5, 1});
    for (std::uint32_t i : m.indices) CHECK(i < m.vertices.size());
    CHECK(make_strand_chunk_mesh(1).vertices.size() == kStrandChunkStrands * kMinStrandPoints * 2);
    // ADR-2625: subdivided meshes add rows between the points; whole points keep exact values.
    const MeshData sub = make_strand_chunk_mesh(5, 4);
    CHECK(sub.vertices.size() == kStrandChunkStrands * (4 * 4 + 1) * 2);
    CHECK(sub.indices.size() == kStrandChunkStrands * 16 * 6);
    CHECK(sub.vertices[8].position.y == 1.0f);
    CHECK(sub.vertices[2].position.y == 0.25f);
    CHECK(sub.vertices[2 * 16].uv.y == 1.0f);
    CHECK(make_strand_chunk_mesh(5, 9).vertices.size() == sub.vertices.size()); // clamped to 4
    CHECK(make_strand_chunk_mesh(5, 1).vertices.size() == make_strand_chunk_mesh(5).vertices.size());
    CHECK(strand_subdivisions(3.0f) == 1);
    CHECK(strand_subdivisions(10.0f) == 2);
    CHECK(strand_subdivisions(400.0f) == kMaxStrandSubdivisions);
    CHECK(strand_subdivisions(std::nanf("")) == 1);

    // 70 strands of 3 points: two chunks, the second padded with zero-width strands.
    std::vector<math::Vec4> pts;
    std::vector<math::Vec3> cols;
    for (int s = 0; s < 70; ++s) {
        for (int p = 0; p < 3; ++p) pts.push_back({float(s), float(p), 0, 0.001f});
        cols.push_back({0.1f * float(s % 10), 0, 0});
    }
    std::vector<math::Mat4> out;
    CHECK(pack_strand_chunks(pts, cols, 3, out) == 2);
    CHECK(out.size() == 2 * strand_chunk_matrices(3));
    const auto at = [&](std::size_t i) { return out[i / 4].c[i % 4]; };
    CHECK(at(0).x == 0);
    CHECK(at(2).y == 2);
    CHECK(at(3).x == doctest::Approx(0.0f)); // colour of strand 0
    CHECK(at(3).w == 1);
    const std::size_t s69 = 69 * strand_stride(3);
    CHECK(at(s69).x == 69);
    CHECK(at(s69 + 3).x == doctest::Approx(0.9f));
    CHECK(at(70 * strand_stride(3)).w == 0); // padding
    // ADR-2624: without appearance data every strand is one colour and unoccluded.
    CHECK(at(4).x == at(3).x);
    CHECK(at(s69 + 4).x == doctest::Approx(0.9f));
    CHECK(static_cast<std::uint32_t>(at(4).w) == (0x3FFFFu << 6));
    const std::vector<math::Vec4> look(70, math::Vec4{0.5f, 0.25f, 0.125f, 4096.0f});
    CHECK(pack_strand_chunks(pts, cols, 3, out, look) == 2);
    CHECK(at(4).y == 0.25f);
    CHECK(at(s69 + 4).w == 4096.0f);
    CHECK(pack_strand_chunks(pts, cols, 1, out) == 0);
    CHECK(out.empty());
}

namespace {
constexpr std::uint32_t W = 160, H = 120;

// A sheet of vertical strands hanging in front of the camera, x in [-0.3, 0.3], y in [-0.3, 0.3].
void hanging_sheet(std::uint32_t strands, float width, std::vector<math::Mat4>& out, std::uint32_t& chunks, float wiggle = 0.01f) {
    constexpr std::uint32_t points = 9;
    std::vector<math::Vec4> pts;
    std::vector<math::Vec3> cols;
    for (std::uint32_t s = 0; s < strands; ++s) {
        const float x = -0.3f + 0.6f * (static_cast<float>(s) + 0.5f) / static_cast<float>(strands);
        for (std::uint32_t p = 0; p < points; ++p) {
            const float t = static_cast<float>(p) / (points - 1);
            pts.push_back({x + wiggle * std::sin(t * 6.0f + x * 40.0f), 0.3f - 0.6f * t, 0.02f * t, width * (1.0f - 0.5f * t)});
        }
        cols.push_back({0.35f, 0.2f, 0.1f});
    }
    chunks = pack_strand_chunks(pts, cols, points, out);
}

struct Shot {
    std::vector<std::uint8_t> px;
};

int lum(const std::vector<std::uint8_t>& px, std::size_t i) { return px[i] + px[i + 1] + px[i + 2]; }

float half_bits_to_float(std::uint16_t h) {
    const std::uint32_t e = (h >> 10) & 31u, m = h & 1023u;
    const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024u), static_cast<int>(e) - 25);
    return (h & 0x8000u) ? -v : v;
}
// Linear radiance (r + g + b) of pixel `p` in an RGBA16_FLOAT readback.
float radiance(const std::vector<std::uint8_t>& px, std::size_t p) {
    float sum = 0.0f;
    for (std::size_t k = 0; k < 3; ++k) {
        std::uint16_t h = 0;
        std::memcpy(&h, px.data() + (p * 4 + k) * 2, 2);
        sum += half_bits_to_float(h);
    }
    return sum;
}
} // namespace

TEST_CASE("gpu strands: hair draws, keeps coverage when thin, shades and casts shadows (ADR-0369)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const SurfaceVertexStage* stage = r.strand_vertex_stage();
    REQUIRE(stage != nullptr);
    CHECK(r.strand_vertex_stage() == stage);
    auto chunk = ctx.create_mesh(make_strand_chunk_mesh(9), "strand_chunk").value();
    auto ground = ctx.create_mesh(make_plane({1.6f, 1.6f}, 8), "ground").value();

    struct Opt {
        std::uint32_t strands{400};
        float width{0.004f};
        bool hair{true}, draw{true}, ground{false}, sun_behind{false}, shadows{false}, opacity_map{true}, blend{true};
        std::uint32_t* opacity_casters{nullptr};
        std::uint32_t* blend_batches{nullptr};
    };
    auto shot = [&](const Opt& o, const char* save) {
        RenderSettings s = RenderSettings::preset(QualityTier::High);
        s.taa = s.fxaa = s.bloom = s.ssao = s.auto_exposure = false;
        s.render_scale = 1.0f;
        s.occlusion_culling = false; // each shot is a different scene: no last-frame depth to cull by
        s.hair_opacity_map = o.opacity_map;
        s.strand_blend = o.blend;
        r.set_settings(s);
        Camera3D cam = Camera3D::look_at({0, 0, 1.2f}, {0, 0, 0}, {0, 1, 0});
        cam.fov_y = math::radians(45.0f);
        DirectionalLight sun;
        sun.direction = o.sun_behind ? math::Vec3{0.1f, -0.2f, 1.0f} : math::Vec3{-0.3f, -0.8f, -0.6f};
        sun.intensity = 3.0f;
        sun.shadows = o.shadows;
        Environment env{};
        r.begin(cam, sun, env);
        std::vector<math::Mat4> pal;
        std::uint32_t chunks = 0;
        hanging_sheet(o.strands, o.width, pal, chunks);
        Material m;
        m.base_color = {1, 1, 1, 1};
        m.roughness = 0.3f;
        m.hair = o.hair;
        m.vertex_stage = stage;
        const float pixel = 2.0f * std::tan(cam.fov_y * 0.5f) / static_cast<float>(H);
        m.shader_params[0] = {1.0f, pixel, 0.002f, 0.0f};
        const math::Aabb bounds{{-0.35f, -0.35f, -0.05f}, {0.35f, 0.35f, 0.1f}};
        const std::uint32_t per = strand_chunk_matrices(9);
        if (o.draw)
            for (std::uint32_t c = 0; c < chunks; ++c)
                r.submit_skinned(chunk, m, math::Mat4::identity(), std::span(pal).subspan(c * per, per), bounds, 1000 + c);
        if (o.ground) {
            Material g;
            g.base_color = {0.7f, 0.7f, 0.7f, 1};
            r.submit(ground, g, math::Mat4::translation({0, -0.32f, 0}));
        }
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        MESSAGE(save << ": submitted " << r.stats().submitted << " visible " << r.stats().visible << " culled "
                     << r.stats().culled << " shadow draws " << r.stats().shadow_draws);
        if (o.opacity_casters) *o.opacity_casters = r.stats().hair_opacity_casters;
        if (o.blend_batches) *o.blend_batches = r.stats().hair_blend_batches;
        auto px = dev.read_texture(target).value();
        test::save_output(save, W, H, px);
        dev.destroy(target);
        return px;
    };

    const auto empty = shot({.draw = false}, "strands_empty");
    const auto thick = shot({}, "strands_thick");
    // Strands cover the sheet's area and nothing far outside it.
    auto changed = [&](const std::vector<std::uint8_t>& a, int x0, int x1, int y0, int y1) {
        int n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
                if (std::abs(lum(a, i) - lum(empty, i)) > 6) ++n;
            }
        return n;
    };
    // The sheet spans about +-0.3 m at 1.2 m: +-0.3 / (1.2 tan 22.5) of the half height.
    const int half = static_cast<int>(0.3f / (1.2f * std::tan(math::radians(22.5f))) * (H / 2.0f));
    const int cx = W / 2, cy = H / 2;
    const int inner = changed(thick, cx - half + 4, cx + half - 4, cy - half + 4, cy + half - 4);
    const int area = (2 * half - 8) * (2 * half - 8);
    MESSAGE("thick strands cover " << inner << " of " << area << " px");
    CHECK(inner > area * 6 / 10);
    CHECK(changed(thick, 0, 8, 0, H) == 0);
    CHECK(changed(thick, W - 8, W, 0, H) == 0);

    // Thin strands (60 um, under a hundredth of a pixel here) keep about their true share of the
    // pixels they cross: blended (ADR-0988) as a faint, even veil, dithered as a few full pixels.
    // Both darken the background by about the same total, well under the thick sheet's.
    auto total_change = [&](const std::vector<std::uint8_t>& a) {
        long sum = 0;
        for (int y = cy - half; y < cy + half; ++y)
            for (int x = cx - half; x < cx + half; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
                sum += std::abs(lum(a, i) - lum(empty, i));
            }
        return sum;
    };
    std::uint32_t blend_batches = 0, dither_batches = 1;
    const auto thin = shot({.strands = 200, .width = 0.00006f, .blend_batches = &blend_batches}, "strands_thin");
    const auto thin_dither = shot({.strands = 200, .width = 0.00006f, .blend = false, .blend_batches = &dither_batches}, "strands_thin_dither");
    // GLES has no strand blend pass (scene_renderer gates it off): strands stay dithered there.
    const bool gles = dev.capabilities().backend == rhi::Backend::GLES;
    CHECK((gles ? blend_batches == 0 : blend_batches > 0));
    CHECK(dither_batches == 0);
    const int thin_px = changed(thin_dither, cx - half, cx + half, cy - half, cy + half);
    const long thin_sum = total_change(thin), dither_sum = total_change(thin_dither), thick_sum = total_change(thick);
    MESSAGE("thin strands: dithered " << thin_px << " px; change blended " << thin_sum << ", dithered " << dither_sum << ", thick "
                                      << thick_sum);
    CHECK(thin_px > 20);
    // The blended veil is the stable reference (9223 on lavapipe, 8972 on a Tesla T4); the dither
    // overshoots it by a GPU-dependent factor (2.2x lavapipe, 3.1x T4, KNOWN_LIMITATIONS.md).
    CHECK(thin_sum > dither_sum / 4);
    CHECK(thin_sum < dither_sum * 3);
    CHECK(thin_sum < thick_sum / 4);

    // Sub-pixel strands (2 mm, a quarter pixel) blended are smooth along their length and the same
    // in every frame without TAA, where the dither is noise that changes each frame.
    auto along = [&](const std::vector<std::uint8_t>& a) {
        long sum = 0;
        for (int y = cy - half + 4; y < cy + half - 4; ++y)
            for (int x = cx - half + 4; x < cx + half - 4; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
                sum += std::abs(lum(a, i) - lum(a, i + 4 * W));
            }
        return sum;
    };
    auto frame_diff = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        long sum = 0;
        for (std::size_t i = 0; i < a.size(); i += 4) sum += std::abs(lum(a, i) - lum(b, i));
        return sum;
    };
    const auto fine0 = shot({.width = 0.002f}, "strands_fine_blend");
    const auto fine1 = shot({.width = 0.002f}, "strands_fine_blend_next");
    const auto noisy0 = shot({.width = 0.002f, .blend = false}, "strands_fine_dither");
    const auto noisy1 = shot({.width = 0.002f, .blend = false}, "strands_fine_dither_next");
    MESSAGE("fine strands along-strand variation blended " << along(fine0) << ", dithered " << along(noisy0) << "; frame change blended "
                                                           << frame_diff(fine0, fine1) << ", dithered " << frame_diff(noisy0, noisy1)
                                                           << "; total change blended " << total_change(fine0) << ", dithered "
                                                           << total_change(noisy0));
    if (!gles) CHECK(along(fine0) * 2 < along(noisy0));
    CHECK(frame_diff(fine0, fine1) * 4 < frame_diff(noisy0, noisy1) + 4);
    // Blending mixes hair and background in linear HDR before tonemapping, the dither mixes whole
    // tonemapped pixels, so against the bright sky the blended veil reads lighter on screen.
    CHECK(total_change(fine0) * 3 > total_change(noisy0));
    CHECK(total_change(fine0) < total_change(noisy0) * 2);

    // The hair model differs from the default surface on the same strands.
    const auto plain = shot({.hair = false}, "strands_plain");
    CHECK((plain != thick));
    // Backlit hair transmits (TT): strands are lit although the sun comes from behind them.
    const auto back = shot({.sun_behind = true}, "strands_backlit");
    CHECK(changed(back, cx - half + 4, cx + half - 4, cy - half + 4, cy + half - 4) > area / 3);

    // Strands cast a sun shadow on the ground below them; the sun travels towards -x, so the
    // shadow reaches out left of the sheet, where no strand covers the ground.
    const auto lit = shot({.draw = false, .ground = true, .shadows = true}, "strands_ground");
    const auto shaded = shot({.ground = true, .shadows = true}, "strands_ground_shadow");
    long sum_lit = 0, sum_shaded = 0;
    for (int y = cy + half - 12; y < cy + half + 4; ++y)
        for (int x = cx - half - 12; x < cx - half - 1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
            sum_lit += lum(lit, i), sum_shaded += lum(shaded, i);
        }
    MESSAGE("ground brightness " << sum_lit << " -> " << sum_shaded);
    CHECK(sum_shaded < sum_lit * 19 / 20); // the bright sky fill keeps sun shadows soft here

    // ADR-0986: the strands cast through the deep opacity map, whose shadow grows with the
    // number of fibres in front: a sparse sheet lets part of the sun through, a dense one less.
    // Without the map they cast into the cascades as before.
    auto ground_sum = [&](const std::vector<std::uint8_t>& a) {
        long sum = 0;
        for (int y = cy + half - 12; y < cy + half + 4; ++y)
            for (int x = cx - half - 12; x < cx - half - 1; ++x) sum += lum(a, (static_cast<std::size_t>(y) * W + x) * 4);
        return sum;
    };
    std::uint32_t casters = 0;
    const long dense = ground_sum(shot({.ground = true, .shadows = true, .opacity_casters = &casters}, "strands_dom_dense"));
    CHECK((gles ? casters == 0 : casters > 0)); // no deep opacity map on GLES: the cascades take the strands
    const long sparse = ground_sum(shot({.strands = 24, .ground = true, .shadows = true}, "strands_dom_sparse"));
    std::uint32_t off_casters = 1;
    const long cascades =
        ground_sum(shot({.ground = true, .shadows = true, .opacity_map = false, .opacity_casters = &off_casters}, "strands_dom_off"));
    MESSAGE("deep opacity map: lit " << sum_lit << ", sparse " << sparse << ", dense " << dense << ", cascades " << cascades
                                     << ", casters " << casters);
    CHECK(off_casters == 0);
    CHECK(dense < sparse);
    CHECK(sparse < sum_lit);
    CHECK(cascades < sum_lit * 19 / 20);
}

TEST_CASE("gpu strands: hair under a shadowed spot light transmits through hair in front (ADR-1004)") {
    // A dense sheet of hair with a second dense sheet 5 mm in front of it towards a shadowed spot
    // light. The camera looks from behind, at the back sheet. Strands write a solid shadow, so a
    // plain lookup would put the back sheet in the front sheet's full shadow; the layered hair
    // lookup lets hair that close through, while an opaque card 10 cm in front still blocks.
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const SurfaceVertexStage* stage = r.strand_vertex_stage();
    REQUIRE(stage != nullptr);
    auto chunk = ctx.create_mesh(make_strand_chunk_mesh(9), "strand_chunk").value();
    auto card = ctx.create_mesh(make_cube({0.45f, 0.45f, 0.005f}), "card").value();
    std::vector<math::Mat4> pal;
    std::uint32_t chunks = 0;
    hanging_sheet(400, 0.004f, pal, chunks);
    enum class Front { None, Hair, Card };
    std::uint32_t local_tiles = 0;
    auto shot = [&](Front front, bool light, const char* save) {
        RenderSettings s = RenderSettings::preset(QualityTier::High);
        s.taa = s.fxaa = s.bloom = s.ssao = s.auto_exposure = false;
        s.render_scale = 1.0f;
        s.occlusion_culling = false;
        s.local_shadows = true;
        r.set_settings(s);
        Camera3D cam = Camera3D::look_at({0, 0, -1.2f}, {0, 0, 0}, {0, 1, 0});
        cam.fov_y = math::radians(45.0f);
        DirectionalLight sun;
        sun.intensity = 0.0f;
        sun.shadows = false;
        Environment env{};
        env.sky_zenith = env.sky_horizon = env.ground = {0.02f, 0.02f, 0.02f, 1};
        env.ambient_intensity = 0.05f;
        r.begin(cam, sun, env);
        if (light) {
            SpotLight l;
            l.position = {0, 0.15f, 1.2f};
            l.direction = math::normalize(math::Vec3{0, -0.15f, -1.2f});
            l.intensity = 40.0f;
            l.range = 4.0f;
            l.inner_angle = 0.4f;
            l.outer_angle = 0.5f;
            l.cast_shadows = true;
            r.add_spot_light(l);
        }
        Material m;
        m.base_color = {1, 1, 1, 1};
        m.roughness = 0.3f;
        m.hair = true;
        m.vertex_stage = stage;
        const float pixel = 2.0f * std::tan(cam.fov_y * 0.5f) / static_cast<float>(H);
        m.shader_params[0] = {1.0f, pixel, 0.002f, 0.0f};
        const math::Aabb bounds{{-0.35f, -0.35f, -0.05f}, {0.35f, 0.35f, 0.1f}};
        const std::uint32_t per = strand_chunk_matrices(9);
        // The back sheet (seen by the camera) and, 5 mm towards the light, the front one.
        for (std::uint32_t c = 0; c < chunks; ++c)
            r.submit_skinned(chunk, m, math::Mat4::identity(), std::span(pal).subspan(c * per, per), bounds, 1000 + c);
        if (front == Front::Hair)
            for (std::uint32_t c = 0; c < chunks; ++c)
                r.submit_skinned(chunk, m, math::Mat4::translation({0, 0, 0.005f}), std::span(pal).subspan(c * per, per), bounds,
                                 2000 + c);
        if (front == Front::Card) {
            Material g;
            g.base_color = {0.5f, 0.5f, 0.5f, 1};
            r.submit(card, g, math::Mat4::translation({0, 0, 0.12f}));
        }
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        if (light) local_tiles = r.stats().local_shadow_tiles;
        auto px = dev.read_texture(target).value();
        test::save_output(save, W, H, px);
        dev.destroy(target);
        return px;
    };
    // Brightness the spot adds over the sheet's centre (the sheet spans +-0.3 m at 1.2 m).
    const int half = static_cast<int>(0.2f / (1.2f * std::tan(math::radians(22.5f))) * (H / 2.0f));
    const int cx = W / 2, cy = H / 2;
    auto lit_by_spot = [&](const std::vector<std::uint8_t>& on, const std::vector<std::uint8_t>& off) {
        long sum = 0;
        for (int y = cy - half; y < cy + half; ++y)
            for (int x = cx - half; x < cx + half; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
                sum += std::max(0, lum(on, i) - lum(off, i));
            }
        return sum;
    };
    const long alone = lit_by_spot(shot(Front::None, true, "strands_spot_alone"), shot(Front::None, false, "strands_spot_alone_dark"));
    CHECK(local_tiles == 1);
    const long behind_hair =
        lit_by_spot(shot(Front::Hair, true, "strands_spot_behind_hair"), shot(Front::Hair, false, "strands_spot_behind_hair_dark"));
    const long behind_card =
        lit_by_spot(shot(Front::Card, true, "strands_spot_behind_card"), shot(Front::Card, false, "strands_spot_behind_card_dark"));
    MESSAGE("spot light on the back sheet: alone " << alone << ", behind 5 mm of hair " << behind_hair << ", behind a card "
                                                   << behind_card);
    CHECK(alone > 0);
    CHECK(behind_hair > alone / 2);
    CHECK(behind_card < alone / 4);
    ctx.destroy(chunk);
    ctx.destroy(card);
}

TEST_CASE("gpu strands: spot, point and rect lights cast graded deep opacity hair shadows (ADR-1928)") {
    // A spot light high in front of a hanging sheet throws its shadow onto a floor behind it. The
    // camera looks down at that floor from behind. Strands no longer write a solid local shadow:
    // the floor under a sparse sheet keeps most of its light, under a dense sheet it keeps a
    // fraction (fibres attenuate), and under an opaque card it is dark.
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    const bool gles = dev.capabilities().backend == rhi::Backend::GLES; // no deep opacity map there
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const SurfaceVertexStage* stage = r.strand_vertex_stage();
    REQUIRE(stage != nullptr);
    auto chunk = ctx.create_mesh(make_strand_chunk_mesh(9), "strand_chunk").value();
    auto card = ctx.create_mesh(make_cube({0.3f, 0.3f, 0.005f}), "card").value();
    auto floor = ctx.create_mesh(make_cube({1.5f, 0.01f, 1.5f}), "floor").value();
    std::vector<math::Mat4> sparse_pal, dense_pal;
    std::uint32_t sparse_chunks = 0, dense_chunks = 0;
    hanging_sheet(100, 0.001f, sparse_pal, sparse_chunks);
    hanging_sheet(400, 0.004f, dense_pal, dense_chunks);
    enum class Caster { None, Sparse, Dense, Card };
    const Camera3D cam = [] {
        Camera3D c = Camera3D::look_at({0, 0.8f, -2.4f}, {0, -0.5f, -0.8f}, {0, 1, 0});
        c.fov_y = math::radians(45.0f);
        return c;
    }();
    std::uint32_t hair_casters = 0;
    auto shot = [&](Caster caster, int type, bool light, const char* save) {
        RenderSettings s = RenderSettings::preset(QualityTier::High);
        s.taa = s.fxaa = s.bloom = s.ssao = s.auto_exposure = false;
        s.render_scale = 1.0f;
        s.occlusion_culling = false;
        s.local_shadows = true;
        r.set_settings(s);
        DirectionalLight sun;
        sun.intensity = 0.0f;
        sun.shadows = false;
        Environment env{};
        env.sky_zenith = env.sky_horizon = env.ground = {0.02f, 0.02f, 0.02f, 1};
        env.ambient_intensity = 0.05f;
        r.begin(cam, sun, env);
        const math::Vec3 lamp{0, 1.5f, 1.0f};
        if (light && type == 2) {
            AreaLight l;
            l.position = lamp;
            l.direction = math::normalize(math::Vec3{0, -0.5f, -0.8f} - lamp);
            l.width = l.height = 0.1f;
            l.intensity = 8.0f;
            l.range = 6.0f;
            l.cast_shadows = true;
            r.add_area_light(l);
        } else if (light && type == 1) {
            PointLight l;
            l.position = lamp;
            l.intensity = 8.0f;
            l.range = 6.0f;
            l.cast_shadows = true;
            r.add_point_light(l);
        } else if (light) {
            SpotLight l;
            l.position = lamp;
            l.direction = math::normalize(math::Vec3{0, -0.5f, -0.8f} - lamp);
            l.intensity = 8.0f;
            l.range = 6.0f;
            l.inner_angle = 0.6f;
            l.outer_angle = 0.75f;
            l.cast_shadows = true;
            r.add_spot_light(l);
        }
        Material g;
        g.base_color = {0.8f, 0.8f, 0.8f, 1};
        g.roughness = 0.9f;
        r.submit(floor, g, math::Mat4::translation({0, -0.51f, -0.8f}));
        Material m;
        m.base_color = {1, 1, 1, 1};
        m.roughness = 0.3f;
        m.hair = true;
        m.vertex_stage = stage;
        const float pixel = 2.0f * std::tan(cam.fov_y * 0.5f) / static_cast<float>(H);
        m.shader_params[0] = {1.0f, pixel, 0.002f, 0.0f};
        const math::Aabb bounds{{-0.35f, -0.35f, -0.05f}, {0.35f, 0.35f, 0.1f}};
        const std::uint32_t per = strand_chunk_matrices(9);
        if (caster == Caster::Sparse || caster == Caster::Dense) {
            const auto& pal = caster == Caster::Sparse ? sparse_pal : dense_pal;
            const std::uint32_t chunks = caster == Caster::Sparse ? sparse_chunks : dense_chunks;
            for (std::uint32_t c = 0; c < chunks; ++c)
                r.submit_skinned(chunk, m, math::Mat4::identity(), std::span(pal).subspan(c * per, per), bounds, 1000 + c);
        }
        if (caster == Caster::Card) r.submit(card, g, math::Mat4::identity());
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        if (light) hair_casters = r.stats().hair_opacity_local_casters;
        auto px = dev.read_texture(target).value();
        test::save_output(save, W, H, px);
        dev.destroy(target);
        return px;
    };
    // The floor patch the card shadows (card-lit below a quarter of open-lit, floor rows only).
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(W) * H, 0);
    auto lit = [&](const std::vector<std::uint8_t>& on, const std::vector<std::uint8_t>& off) {
        long sum = 0;
        for (std::size_t p = 0; p < mask.size(); ++p)
            if (mask[p]) sum += std::max(0, lum(on, p * 4) - lum(off, p * 4));
        return sum;
    };
    for (const int type : {0, 1, 2}) {
        const char* kind = type == 0 ? "spot" : type == 1 ? "point" : "rect";
        auto measure = [&](Caster c, const char* name) {
            const std::string on = std::string("strands_local_dom_") + kind + "_" + name;
            return lit(shot(c, type, true, on.c_str()), shot(c, type, false, (on + "_dark").c_str()));
        };
        const std::string base = std::string("strands_local_dom_") + kind;
        const auto open_on = shot(Caster::None, type, true, (base + "_open").c_str());
        const auto open_off = shot(Caster::None, type, false, (base + "_open_dark").c_str());
        const auto card_on = shot(Caster::Card, type, true, (base + "_card").c_str());
        const auto card_off = shot(Caster::Card, type, false, (base + "_card_dark").c_str());
        std::size_t patch = 0;
        for (std::size_t p = 0; p < mask.size(); ++p) {
            const int o = lum(open_on, p * 4) - lum(open_off, p * 4), c = lum(card_on, p * 4) - lum(card_off, p * 4);
            mask[p] = o > 30 && c * 4 < o && lum(card_off, p * 4) == lum(open_off, p * 4);
            patch += mask[p];
        }
        MESSAGE(std::string(kind) << " shadow patch: " << patch << " pixels");
        REQUIRE(patch > 100);
        const long open = lit(open_on, open_off);
        const long sparse = measure(Caster::Sparse, "sparse");
        const std::uint32_t sparse_casters = hair_casters;
        const long dense = measure(Caster::Dense, "dense");
        const long opaque = lit(card_on, card_off);
        MESSAGE(std::string(kind) << " light on the floor: open " << open << ", under sparse hair " << sparse << ", under dense hair " << dense
                     << ", under a card " << opaque << " (hair casters " << sparse_casters << ")");
        CHECK(open > 0);
        CHECK(opaque < open / 4);
        if (gles) {
            // No deep opacity map on OpenGL ES: strands write the solid local shadow, which kept
            // 82% (sparse) and 6% (dense) on llvmpipe; only the ordering is a contract there.
            CHECK(sparse_casters == 0);
            CHECK(sparse < open);
            CHECK(dense < sparse * 3 / 4);
            continue;
        }
        CHECK(sparse_casters > 0);
        // Solid strand depth shadows kept 82% (sparse) and 10% (dense) here.
        CHECK(sparse > open * 9 / 10);
        CHECK(dense > open / 4);
        CHECK(dense < sparse * 3 / 4);
        CHECK(dense > opaque);
    }
    ctx.destroy(chunk);
    ctx.destroy(card);
    ctx.destroy(floor);
}

TEST_CASE("gpu strands: hair shadows from a spot light match the fibre count in linear light (ADR-1932)") {
    // The ADR-1928 scene measured in linear radiance (probe capture mode into a float target,
    // no tone curve or sRGB) on the inside of the card's floor shadow. Straight sheets of 4 mm
    // tapering to 2 mm strands across 0.6 m cross n = strands * 3 mm / 0.6 m fibres on average,
    // so the floor should keep about exp(-0.7 n) of the light. Sparse sheets have gaps wider than
    // a hair texel: their shadows were 17% too light when the first hair was read from the
    // nearest texel only.
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    const bool gles = dev.capabilities().backend == rhi::Backend::GLES; // no deep opacity map there
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const SurfaceVertexStage* stage = r.strand_vertex_stage();
    REQUIRE(stage != nullptr);
    auto chunk = ctx.create_mesh(make_strand_chunk_mesh(9), "strand_chunk").value();
    auto card = ctx.create_mesh(make_cube({0.3f, 0.3f, 0.005f}), "card").value();
    auto floor = ctx.create_mesh(make_cube({1.5f, 0.01f, 1.5f}), "floor").value();
    const Camera3D cam = [] {
        Camera3D c = Camera3D::look_at({0, 0.8f, -2.4f}, {0, -0.5f, -0.8f}, {0, 1, 0});
        c.fov_y = math::radians(45.0f);
        return c;
    }();
    r.set_capture_mode(true);
    auto shot = [&](std::uint32_t strands, bool with_card, bool light) {
        RenderSettings s = RenderSettings::preset(QualityTier::High);
        s.taa = s.fxaa = s.bloom = s.ssao = s.auto_exposure = false;
        s.render_scale = 1.0f;
        s.occlusion_culling = false;
        s.local_shadows = true;
        r.set_settings(s);
        DirectionalLight sun;
        sun.intensity = 0.0f;
        sun.shadows = false;
        Environment env{};
        env.sky_zenith = env.sky_horizon = env.ground = {0.02f, 0.02f, 0.02f, 1};
        env.ambient_intensity = 0.05f;
        r.begin(cam, sun, env);
        if (light) {
            SpotLight l;
            l.position = {0, 1.5f, 1.0f};
            l.direction = math::normalize(math::Vec3{0, -0.5f, -0.8f} - l.position);
            l.intensity = 8.0f;
            l.range = 6.0f;
            l.inner_angle = 0.6f;
            l.outer_angle = 0.75f;
            l.cast_shadows = true;
            r.add_spot_light(l);
        }
        Material g;
        g.base_color = {0.8f, 0.8f, 0.8f, 1};
        g.roughness = 0.9f;
        r.submit(floor, g, math::Mat4::translation({0, -0.51f, -0.8f}));
        std::vector<math::Mat4> pal;
        std::uint32_t chunks = 0;
        if (strands > 0) hanging_sheet(strands, 0.004f, pal, chunks, 0.0f);
        Material m;
        m.base_color = {1, 1, 1, 1};
        m.roughness = 0.3f;
        m.hair = true;
        m.vertex_stage = stage;
        m.shader_params[0] = {1.0f, 2.0f * std::tan(cam.fov_y * 0.5f) / static_cast<float>(H), 0.002f, 0.0f};
        const math::Aabb bounds{{-0.35f, -0.35f, -0.05f}, {0.35f, 0.35f, 0.1f}};
        const std::uint32_t per = strand_chunk_matrices(9);
        for (std::uint32_t c = 0; c < chunks; ++c)
            r.submit_skinned(chunk, m, math::Mat4::identity(), std::span(pal).subspan(c * per, per), bounds, 1000 + c);
        if (with_card) r.submit(card, g, math::Mat4::identity());
        auto target = test::make_target(W, H, rhi::Format::RGBA16_FLOAT);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA16_FLOAT).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target).value();
        dev.destroy(target);
        return px;
    };
    const auto open_on = shot(0, false, true), open_off = shot(0, false, false);
    const auto card_on = shot(0, true, true), card_off = shot(0, true, false);
    // The card's floor shadow, 3 pixels in from its edge (that also drops the pixels where the
    // card hides the floor from the camera, which the strands do not).
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(W) * H, 0);
    for (std::size_t p = 0; p < mask.size(); ++p) {
        const float o = radiance(open_on, p) - radiance(open_off, p), c = radiance(card_on, p) - radiance(card_off, p);
        mask[p] = o > 0.02f && c * 4 < o;
    }
    for (int it = 0; it < 3; ++it) {
        std::vector<std::uint8_t> next(mask.size(), 0);
        for (std::uint32_t y = 1; y + 1 < H; ++y)
            for (std::uint32_t x = 1; x + 1 < W; ++x) {
                const std::size_t q = static_cast<std::size_t>(y) * W + x;
                next[q] = mask[q] && mask[q - 1] && mask[q + 1] && mask[q - W] && mask[q + W];
            }
        mask = std::move(next);
    }
    std::size_t patch = 0;
    for (const std::uint8_t v : mask) patch += v;
    MESSAGE("inner shadow patch: " << patch << " pixels");
    REQUIRE(patch > 200);
    auto lit = [&](const std::vector<std::uint8_t>& on, const std::vector<std::uint8_t>& off) {
        double sum = 0.0;
        for (std::size_t p = 0; p < mask.size(); ++p)
            if (mask[p]) sum += std::max(0.0f, radiance(on, p) - radiance(off, p));
        return sum;
    };
    const double open = lit(open_on, open_off);
    REQUIRE(open > 0.0);
    for (const std::uint32_t strands : {10u, 20u, 400u}) {
        const double kept = lit(shot(strands, false, true), shot(strands, false, false)) / open;
        const double expected = static_cast<double>(strands) * 0.003 / 0.6;
        const double fibres = -std::log(std::max(kept, 1e-6)) / 0.7;
        MESSAGE(strands << " strands: the floor keeps " << kept * 100.0 << "% (fibres " << fibres << ", geometry " << expected << ")");
        if (gles) {
            // Solid strand shadows on OpenGL ES (no deep opacity map): hair darkens the floor,
            // more with more strands, but the fibre count is not a contract there.
            CHECK(kept < 1.0);
            continue;
        }
        // The patch's inside sits under the wider upper half of the sheet: about 10% over.
        CHECK(fibres > expected * 0.97);
        CHECK(fibres < expected * 1.3);
    }
    ctx.destroy(chunk);
    ctx.destroy(card);
    ctx.destroy(floor);
}

TEST_CASE("gpu strands: TAA and motion vectors draw moving strands (ADR-0369)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const SurfaceVertexStage* stage = r.strand_vertex_stage();
    REQUIRE(stage != nullptr);
    auto chunk = ctx.create_mesh(make_strand_chunk_mesh(9), "strand_chunk").value();
    RenderSettings s = RenderSettings::preset(QualityTier::High);
    s.taa = true;
    s.render_scale = 1.0f;
    r.set_settings(s);
    std::vector<std::uint8_t> last;
    for (int frame = 0; frame < 4; ++frame) {
        Camera3D cam = Camera3D::look_at({0, 0, 1.2f}, {0, 0, 0}, {0, 1, 0});
        DirectionalLight sun;
        sun.direction = {-0.3f, -0.8f, -0.6f};
        r.begin(cam, sun, {});
        std::vector<math::Mat4> pal;
        std::uint32_t chunks = 0;
        hanging_sheet(200, 0.0005f, pal, chunks);
        for (math::Mat4& m : pal)
            for (math::Vec4& c : m.c)
                if (c.w > 0 && c.w < 0.9f) c.x += 0.01f * static_cast<float>(frame); // move points, not colours
        Material m;
        m.hair = true;
        m.vertex_stage = stage;
        m.shader_params[0] = {1.0f, 2.0f * std::tan(cam.fov_y * 0.5f) / H, 0.002f, 0.0f};
        const std::uint32_t per = strand_chunk_matrices(9);
        for (std::uint32_t c = 0; c < chunks; ++c)
            r.submit_skinned(chunk, m, math::Mat4::identity(), std::span(pal).subspan(c * per, per),
                             math::Aabb{{-0.4f, -0.4f, -0.1f}, {0.4f, 0.4f, 0.1f}}, 2000 + c);
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        last = dev.read_texture(target).value();
        dev.destroy(target);
    }
    test::save_output("strands_taa", W, H, last);
    int bright = 0;
    for (std::size_t i = 0; i < last.size(); i += 4) bright += lum(last, i) > 30;
    CHECK(bright > 100);
}

// ADR-0370: a Groom component drawn through runtime extraction. Scalp, brows, lashes and a beard
// grown on the procedural head appear where they should, the LOD trims strands with distance
// and a disabled component draws nothing.
TEST_CASE("gpu strands: Groom components draw through scene extraction with distance LOD (ADR-0370)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    groom::register_components();
    scene::Scene s;
    const scene::Entity sun = s.create("Sun");
    s.world().add<scene::LightComponent>(sun).intensity = 3.0f;
    s.world().get<scene::Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, -0.9f);
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, 1.6f, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.regions = "scalp, eyebrows, eyelashes, beard";
    g.density_scale = 1.0f;
    g.root_color = g.tip_color = {0.9f, 0.55f, 0.2f, 1.0f}; // ginger: easy to find against grey
    g.simulate = false;
    g.quality = 720.0f / 128.0f; // strand LOD as in a 720-pixel-tall view (the shots are 128 px)
    // The head the groom sits on: a grey sphere just inside the groom's procedural surface.
    const scene::Entity skull = s.create("Skull");
    s.world().get<scene::Transform>(skull)->position = {0, 1.6f, 0};
    s.world().get<scene::Transform>(skull)->scale = {0.19f, 0.21f, 0.22f};
    auto& mr = s.world().add<scene::MeshRendererComponent>(skull);
    mr.primitive = "sphere";
    mr.base_color = {0.3f, 0.3f, 0.3f, 1};
    s.update_transforms();

    runtime::GpuAssetCache assets(ctx, nullptr);
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.bloom = rs.fxaa = rs.auto_exposure = rs.ssao = rs.occlusion_culling = false;
    rs.taa = true;
    r.set_settings(rs);
    constexpr std::uint32_t GW = 128, GH = 128;
    const auto shoot = [&](const Camera3D& cam, const char* name, runtime::ExtractStats& st) {
        runtime::SceneViewSettings sv;
        sv.environment.draw_sky = false;
        sv.environment.clear_color = {0.25f, 0.25f, 0.25f, 1};
        std::vector<std::uint8_t> px;
        for (int pass = 0; pass < 8; ++pass) { // later frames know the render height; TAA resolves the dither
            st = runtime::extract_scene(s, assets, r, sv, &cam);
            auto target = test::make_target(GW, GH);
            auto cmd = dev.begin_commands();
            REQUIRE(r.render(cmd, target, GW, GH, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
            px = dev.read_texture(target).value();
            dev.destroy(target);
        }
        test::save_output(name, GW, GH, px);
        return px;
    };
    const auto hair_pixels = [&](const std::vector<std::uint8_t>& px, std::uint32_t y0, std::uint32_t y1) {
        std::uint32_t n = 0;
        for (std::uint32_t y = y0; y < y1; ++y)
            for (std::uint32_t x = 0; x < GW; ++x) {
                const std::uint32_t p = test::pixel(px, GW, x, y);
                n += test::channel(p, 0) > test::channel(p, 2) + 15;
            }
        return n;
    };
    // Front view, head filling the frame.
    runtime::ExtractStats near_stats;
    const auto front = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_front", near_stats);
    CHECK(near_stats.grooms == 1);
    CHECK(near_stats.groom_chunks > 10);
    CHECK(near_stats.groom_strands > 1000);
    const std::uint32_t top = hair_pixels(front, GH / 8, GH / 2), chin = hair_pixels(front, GH * 5 / 8, GH * 3 / 4);
    MESSAGE("front: hair px top " << top << ", chin " << chin << ", strands " << near_stats.groom_strands);
    CHECK(top > GW * 6); // scalp and fringe
    CHECK(chin > GW);    // beard
    CHECK(hair_pixels(front, GH * 7 / 8, GH) == 0); // nothing grows below the head
    // ADR-0986: the scalp shadows itself and the head through the deep opacity map; with the
    // map off the strands cast into the cascades instead, which shades the groom differently.
    const std::uint32_t dom_casters = r.stats().hair_opacity_casters;
    MESSAGE("deep opacity map casters " << dom_casters);
    const bool gles = dev.capabilities().backend == rhi::Backend::GLES; // no deep opacity map or strand blend there
    CHECK((gles ? dom_casters == 0 : dom_casters > 0));
    rs.hair_opacity_map = false;
    r.set_settings(rs);
    runtime::ExtractStats cascade_stats;
    const auto cascades = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_front_cascades", cascade_stats);
    CHECK(r.stats().hair_opacity_casters == 0);
    CHECK((cascades != front));
    rs.hair_opacity_map = true;
    // ADR-0988: the groom's partly covered strand fragments are blended; with blending off they
    // keep the dithered coverage that TAA resolves.
    CHECK((gles ? r.stats().hair_blend_batches == 0 : r.stats().hair_blend_batches > 0));
    rs.strand_blend = false;
    r.set_settings(rs);
    runtime::ExtractStats dither_stats;
    const auto dithered = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_front_dither", dither_stats);
    CHECK(r.stats().hair_blend_batches == 0);
    CHECK((dithered != front));
    rs.strand_blend = true;
    r.set_settings(rs);
    // Without the beard region the chin is (nearly) bare.
    s.world().get<groom::GroomComponent>(head)->regions = "scalp, eyebrows, eyelashes";
    runtime::ExtractStats shaved_stats;
    const auto shaved = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_shaved", shaved_stats);
    const std::uint32_t shaved_chin = hair_pixels(shaved, GH * 5 / 8, GH * 3 / 4);
    MESSAGE("shaved chin " << shaved_chin);
    CHECK(shaved_chin * 3 < chin);
    CHECK(shaved_stats.groom_strands < near_stats.groom_strands);
    // Far away: fewer strands for the same groom.
    runtime::ExtractStats far_stats;
    (void)shoot(Camera3D::look_at({0, 1.62f, 8.0f}, {0, 1.58f, 0}), "groom_far", far_stats);
    MESSAGE("far strands " << far_stats.groom_strands);
    CHECK(far_stats.groom_strands < near_stats.groom_strands / 4);
    CHECK(far_stats.groom_strands > 0);
    // ADR-1924: that far the scalp draws its clump tier, one card-wide strand per clump.
    {
        const auto far_lod = assets.groom_lod(s.uuid(head));
        REQUIRE(far_lod);
        MESSAGE("far: head " << far_lod->head_pixels << " px, " << far_lod->clump_layers << " of " << far_lod->layers_drawn
                             << " layers as clump strands");
        CHECK(far_lod->clump_layers >= 1);
        const std::uint32_t far_clumps = far_lod->clump_layers;
        // Further still: the clumps keep the hair visible (the strands alone thin out to 2%).
        runtime::ExtractStats farther;
        const auto shot = shoot(Camera3D::look_at({0, 1.62f, 14.0f}, {0, 1.58f, 0}), "groom_far_clumps", farther);
        CHECK(farther.groom_strands > 0);
        CHECK(hair_pixels(shot, 0, GH) > 0);
        const auto near_lod = (shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_near_again", farther),
                               assets.groom_lod(s.uuid(head)));
        REQUIRE(near_lod);
        MESSAGE("near again: head " << near_lod->head_pixels << " px, " << near_lod->clump_layers << " layers as clump strands");
        // Back to strands closer in (this small test image keeps the head under 70 px, so the
        // densest layer may still be thinned enough to stay clumps).
        CHECK(near_lod->clump_layers < far_clumps);
    }
    // View culling (ADR-0996). Looking away from the head, with the sun going down and away
    // from the view (-z), the hair can neither show nor shadow anything in view: not rebuilt.
    {
        const Camera3D away = Camera3D::look_at({0, 1.6f, 3.0f}, {0, 1.6f, 10.0f});
        runtime::ExtractStats culled;
        (void)shoot(away, "groom_culled", culled);
        CHECK(culled.grooms == 1);
        CHECK(culled.groom_strands == 0);
        // A high sun travelling toward the view drops the head's shadow behind the camera: culled.
        auto* sun_t = s.world().get<scene::Transform>(sun);
        sun_t->rotation = math::Quat::axis_angle({0, 1, 0}, 3.14159265f) * math::Quat::axis_angle({1, 0, 0}, -0.9f);
        s.update_transforms();
        runtime::ExtractStats steep;
        (void)shoot(away, "groom_steep", steep);
        CHECK(steep.groom_strands == 0);
        // A low sun travelling toward the view: the hair behind the camera may shadow it, kept.
        sun_t->rotation = math::Quat::axis_angle({0, 1, 0}, 3.14159265f) * math::Quat::axis_angle({1, 0, 0}, -0.15f);
        s.update_transforms();
        runtime::ExtractStats shadowing;
        (void)shoot(away, "groom_shadowing", shadowing);
        CHECK(shadowing.groom_strands > 0);
        // Without sun shadows it is culled again.
        s.world().get<scene::LightComponent>(sun)->shadows = false;
        runtime::ExtractStats unshadowed;
        (void)shoot(away, "groom_unshadowed", unshadowed);
        CHECK(unshadowed.groom_strands == 0);
        // ADR-1283: a shadowing point light whose range reaches both the hair behind the camera
        // and the view keeps the hair for the light's shadow map; out of reach, or unshadowed,
        // it is culled again.
        const scene::Entity lamp = s.create("Lamp");
        auto& lamp_light = s.world().add<scene::LightComponent>(lamp);
        lamp_light.type = scene::LightComponent::Type::Point;
        lamp_light.intensity = 20.0f;
        lamp_light.range = 4.0f;
        lamp_light.shadows = true;
        s.world().get<scene::Transform>(lamp)->position = {0, 1.8f, 1.5f};
        s.update_transforms();
        runtime::ExtractStats lamp_kept;
        (void)shoot(away, "groom_lamp_shadow", lamp_kept);
        CHECK(lamp_kept.groom_strands > 0);
        s.world().get<scene::LightComponent>(lamp)->shadows = false;
        runtime::ExtractStats lamp_unshadowed;
        (void)shoot(away, "groom_lamp_unshadowed", lamp_unshadowed);
        CHECK(lamp_unshadowed.groom_strands == 0);
        s.world().get<scene::LightComponent>(lamp)->shadows = true;
        s.world().get<scene::Transform>(lamp)->position = {0, 1.8f, 9.0f}; // in view, hair out of its range
        s.update_transforms();
        runtime::ExtractStats lamp_far;
        (void)shoot(away, "groom_lamp_far", lamp_far);
        CHECK(lamp_far.groom_strands == 0);
        // A spot light at the same place: aimed at the view it leaves the hair behind it out;
        // aimed back at the hair it keeps it.
        s.world().get<scene::Transform>(lamp)->position = {0, 1.8f, 1.5f};
        auto* spot = s.world().get<scene::LightComponent>(lamp);
        spot->type = scene::LightComponent::Type::Spot;
        spot->outer_angle_degrees = 30.0f;
        s.world().get<scene::Transform>(lamp)->rotation = math::Quat::axis_angle({0, 1, 0}, 3.14159265f); // shines along +z
        s.update_transforms();
        runtime::ExtractStats spot_away;
        (void)shoot(away, "groom_spot_away", spot_away);
        CHECK(spot_away.groom_strands == 0);
        s.world().get<scene::Transform>(lamp)->rotation = math::Quat{}; // shines along -z, at the head
        s.update_transforms();
        runtime::ExtractStats spot_at;
        (void)shoot(away, "groom_spot_at", spot_at);
        CHECK(spot_at.groom_strands > 0);
        s.destroy(lamp);
        s.world().get<scene::LightComponent>(sun)->shadows = true;
        sun_t->rotation = math::Quat::axis_angle({1, 0, 0}, -0.9f);
        s.update_transforms();
        // Back in view the hair draws again.
        runtime::ExtractStats back;
        const auto again = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_back", back);
        CHECK(back.groom_strands == shaved_stats.groom_strands);
        CHECK(hair_pixels(again, GH / 8, GH / 2) > GW * 6);
    }
    // Low tier (ADR-0371): fewer strands at the same distance, and without TAA the strands
    // draw solid instead of dithered, so the hair stays visible as clean pixels. This 128 px
    // frame is below the Low preset's card threshold (ADR-2308), so the head draws as cards;
    // their coverage-preserving mips (ADR-2496) keep the hair from thinning to slivers.
    {
        RenderSettings low = RenderSettings::preset(QualityTier::Low);
        CHECK(low.hair_detail < 1.0f);
        CHECK_FALSE(low.taa);
        low.bloom = low.fxaa = low.auto_exposure = false;
        low.render_scale = 1.0f;
        low.occlusion_culling = false;
        r.set_settings(low);
        runtime::ExtractStats low_stats;
        const auto lowpx = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_low", low_stats);
        MESSAGE("low tier strands " << low_stats.groom_strands << ", top px " << hair_pixels(lowpx, GH / 8, GH / 2));
        CHECK(low_stats.groom_strands < shaved_stats.groom_strands);
        CHECK(low_stats.groom_card_layers > 0);
        CHECK(hair_pixels(lowpx, GH / 8, GH / 2) > GW * 6);
        r.set_settings(rs);
    }
    // Disabled: nothing.
    s.world().get<groom::GroomComponent>(head)->enabled = false;
    runtime::ExtractStats off;
    const auto none = shoot(Camera3D::look_at({0, 1.6f, 0.36f}, {0, 1.58f, 0}), "groom_off", off);
    CHECK(off.grooms == 0);
    CHECK(hair_pixels(none, 0, GH) == 0);
}

TEST_CASE("gpu strands: a groom whose guides do not move reuses its strands (ADR-1500)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    groom::register_components();
    scene::Scene s;
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, 1.6f, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.regions = "scalp";
    g.simulate = false;
    s.update_transforms();
    runtime::GpuAssetCache assets(ctx, nullptr);
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.bloom = rs.fxaa = rs.auto_exposure = rs.ssao = rs.occlusion_culling = false;
    r.set_settings(rs);
    runtime::SceneViewSettings sv;
    sv.environment.draw_sky = false;
    const Camera3D cam = Camera3D::look_at({0, 1.6f, 0.5f}, {0, 1.58f, 0});
    constexpr std::uint32_t kSize = 64; // not W/H: the file-scope W and H would be shadowed (MSVC C4459)
    const auto frame = [&] {
        const runtime::ExtractStats st = runtime::extract_scene(s, assets, r, sv, &cam);
        auto target = test::make_target(kSize, kSize);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, kSize, kSize, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
        return st;
    };
    std::vector<runtime::ExtractStats> st;
    for (int i = 0; i < 6; ++i) {
        st.push_back(frame());
        std::this_thread::sleep_for(std::chrono::milliseconds(2)); // each call steps the groom
    }
    for (std::size_t i = 0; i < st.size(); ++i)
        MESSAGE("frame " << i << ": rebuilt " << st[i].groom_rebuilt << ", reused " << st[i].groom_reused
                         << ", strands " << st[i].groom_strands << ", chunks " << st[i].groom_chunks);
    CHECK(st[0].groom_rebuilt > 0);
    CHECK(st[0].groom_reused == 0);
    CHECK(st[0].groom_strands > 0);
    // The guides follow a still head (the first frame does not know the render height yet, so
    // its LOD differs): once both palette regions hold the still guides the layer is reused and
    // draws the same strands and chunks.
    for (std::size_t i = 3; i < st.size(); ++i) {
        CHECK(st[i].groom_rebuilt == 0);
        CHECK(st[i].groom_reused == st[0].groom_rebuilt);
        CHECK(st[i].groom_strands == st[2].groom_strands);
        CHECK(st[i].groom_chunks == st[2].groom_chunks);
    }
    // Moving the head moves the guides: built again.
    s.world().get<scene::Transform>(head)->position = {0.01f, 1.6f, 0};
    s.update_transforms();
    const runtime::ExtractStats moved = frame();
    CHECK(moved.groom_rebuilt > 0);
    CHECK(moved.groom_strands == st[2].groom_strands);
}

TEST_CASE("gpu strands: a Groom component draws an authored .vgroom asset (ADR-1929)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    groom::register_components();
    const fs::Path project = std::filesystem::temp_directory_path() / ("gamut_vgroom_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(project / "assets" / "hair");
    groom::GroomComponent grow;
    grow.regions = "scalp";
    groom::Groom authored = groom::build_component_groom(grow);
    REQUIRE(authored.layers.size() == 1);
    authored.name = "bob";
    REQUIRE(fs::write_text_atomic(project / "assets" / "hair" / "bob.vgroom", json::stringify(groom::to_json(authored))).ok());
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    const assets::AssetRecord* rec = (*db)->find_path("hair/bob.vgroom");
    REQUIRE(rec != nullptr);
    CHECK(rec->kind == assets::AssetKind::Groom);
    scene::Scene s;
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, 1.6f, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.regions = "eyebrows"; // unused once an asset is set
    g.asset = "hair/bob.vgroom";
    g.simulate = false;
    s.update_transforms();
    runtime::GpuAssetCache assets(ctx, db->get());
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.bloom = rs.fxaa = rs.auto_exposure = rs.ssao = rs.occlusion_culling = false;
    r.set_settings(rs);
    runtime::SceneViewSettings sv;
    sv.environment.draw_sky = false;
    const Camera3D cam = Camera3D::look_at({0, 1.6f, 0.5f}, {0, 1.58f, 0});
    auto& dev = ctx.device();
    constexpr std::uint32_t kSize = 64;
    const auto frame = [&](const char* save) {
        const runtime::ExtractStats st = runtime::extract_scene(s, assets, r, sv, &cam);
        auto target = test::make_target(kSize, kSize);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, kSize, kSize, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        test::save_output(save, kSize, kSize, dev.read_texture(target).value());
        dev.destroy(target);
        return st;
    };
    (void)frame("groom_asset_first");
    const runtime::ExtractStats from_asset = frame("groom_asset");
    // The same head grown from regions draws the same layer.
    g.asset.clear();
    g.regions = "scalp";
    (void)frame("groom_regions_first");
    const runtime::ExtractStats grown = frame("groom_regions");
    MESSAGE("strands drawn: from the asset " << from_asset.groom_strands << ", grown " << grown.groom_strands);
    CHECK(from_asset.groom_strands > 0);
    CHECK(static_cast<double>(from_asset.groom_strands) > 0.8 * static_cast<double>(grown.groom_strands));
    CHECK(static_cast<double>(from_asset.groom_strands) < 1.25 * static_cast<double>(grown.groom_strands));
    // A missing asset draws nothing (and warns once).
    g.asset = "hair/missing.vgroom";
    (void)frame("groom_asset_missing_first");
    CHECK(frame("groom_asset_missing").groom_strands == 0);
    std::error_code ec;
    std::filesystem::remove_all(project, ec);
}

TEST_CASE("gpu strands: a changed .vgroom reloads into the Groom components drawing it (ADR-1930)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    groom::register_components();
    const fs::Path project = std::filesystem::temp_directory_path() / ("gamut_vgroom_hot_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(project / "assets" / "hair");
    const auto write = [&](const char* regions, const char* name) {
        groom::GroomComponent grow;
        grow.regions = regions;
        groom::Groom authored = groom::build_component_groom(grow);
        REQUIRE(authored.layers.size() == 1);
        REQUIRE(fs::write_text_atomic(project / "assets" / "hair" / name, json::stringify(groom::to_json(authored))).ok());
        return authored.layers[0].guides.size();
    };
    const std::size_t scalp_guides = write("scalp", "style.vgroom");
    (void)write("scalp", "other.vgroom");
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    runtime::AssetHotReloader reloader(**db);
    scene::Scene s;
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, 1.6f, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.asset = "hair/style.vgroom";
    g.simulate = false;
    const scene::Entity second = s.create("Second");
    s.world().get<scene::Transform>(second)->position = {0.4f, 1.6f, 0};
    auto& g2 = s.world().add<groom::GroomComponent>(second);
    g2.asset = "hair/other.vgroom";
    g2.simulate = false;
    s.update_transforms();
    runtime::GpuAssetCache assets(ctx, db->get());
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.bloom = rs.fxaa = rs.auto_exposure = rs.ssao = rs.occlusion_culling = false;
    r.set_settings(rs);
    runtime::SceneViewSettings sv;
    sv.environment.draw_sky = false;
    const Camera3D cam = Camera3D::look_at({0.2f, 1.6f, 1.2f}, {0.2f, 1.58f, 0});
    auto& dev = ctx.device();
    constexpr std::uint32_t kSize = 64;
    const auto frame = [&]() {
        const runtime::ExtractStats st = runtime::extract_scene(s, assets, r, sv, &cam);
        auto target = test::make_target(kSize, kSize);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, kSize, kSize, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
        return st;
    };
    (void)frame();
    const runtime::ExtractStats before = frame();
    CHECK(before.groom_guides == 2 * scalp_guides);
    // The artist saves brows over one file: only the component drawing it rebinds.
    const std::size_t brow_guides = write("eyebrows", "style.vgroom");
    REQUIRE(brow_guides != scalp_guides);
    CHECK(frame().groom_guides == 2 * scalp_guides); // nothing reloads until the change is applied
    const runtime::HotReloadReport changes = reloader.check();
    REQUIRE(changes.grooms.size() == 1);
    CHECK(changes.grooms[0] == "hair/style.vgroom");
    CHECK(changes.restart_needed.empty());
    runtime::AssetHotReloader::apply(changes, &assets, nullptr);
    const runtime::ExtractStats after = frame();
    MESSAGE("guides simulated: before " << before.groom_guides << ", after the reload " << after.groom_guides << " (scalp "
                                        << scalp_guides << ", brows " << brow_guides << ")");
    CHECK(after.groom_guides == scalp_guides + brow_guides);
    CHECK(after.groom_rebuilt >= 1);
    // A broken save draws nothing for that groom; fixing the file brings it back.
    REQUIRE(fs::write_text_atomic(project / "assets" / "hair" / "style.vgroom", "{\"format\": \"gamut.groom\", \"layers\": [").ok());
    runtime::AssetHotReloader::apply(reloader.check(), &assets, nullptr);
    CHECK(frame().groom_guides == scalp_guides);
    (void)write("scalp", "style.vgroom");
    runtime::AssetHotReloader::apply(reloader.check(), &assets, nullptr);
    CHECK(frame().groom_guides == 2 * scalp_guides);
    std::error_code ec;
    std::filesystem::remove_all(project, ec);
}

TEST_CASE("gpu strands: the compute deform matches deform_strands (ADR-0982)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    if (!dev.capabilities().compute) {
        CHECK_FALSE(r.strand_deform_supported());
        return;
    }
    REQUIRE(r.strand_deform_supported());
    // A curly, frizzy, clumped scalp on a sphere, its guides displaced as if simulated.
    groom::Surface head;
    constexpr float kPi = 3.14159265f;
    for (int i = 0; i <= 24; ++i)
        for (int j = 0; j <= 32; ++j) {
            const float th = kPi * float(i) / 24.0f, ph = 2 * kPi * float(j) / 32.0f;
            const math::Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            head.positions.push_back(n * 0.1f);
            head.normals.push_back(n);
            head.mask.push_back(n.y > 0.2f ? 1.0f : 0.0f);
        }
    for (std::uint32_t i = 0; i < 24; ++i)
        for (std::uint32_t j = 0; j < 32; ++j) {
            const std::uint32_t a = i * 33 + j, b = a + 33;
            head.indices.insert(head.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    groom::Style st = groom::region_style(groom::Region::Scalp);
    st.length = 0.2f;
    st.density = 12.0f;
    st.curl_radius = 0.004f;
    st.curl_frequency = 25.0f;
    st.frizz = 0.05f;
    auto layer = groom::grow_layer(head, groom::Region::Scalp, st, 3);
    REQUIRE(layer.ok());
    std::vector<math::Vec3> guides = groom::guide_points(*layer);
    for (std::size_t i = 0; i < guides.size(); ++i)
        guides[i] = guides[i] + math::Vec3{0.3f, 1.6f, -0.1f} + math::Vec3{0.02f * std::sin(0.3f * float(i)), 0.0f, 0.01f * std::cos(0.2f * float(i))};

    std::vector<math::Vec4> records;
    groom::pack_gpu_strands(*layer, records);
    REQUIRE(records.size() == layer->strands.size() * groom::kGpuStrandRecordVec4s);
    const auto rec_bytes = static_cast<std::uint32_t>(records.size() * sizeof(math::Vec4));
    auto rb = dev.create_buffer({"test_strand_records", rec_bytes, rhi::BufferUsageComputeRead});
    REQUIRE(rb.ok());
    {
        auto up = dev.begin_commands();
        up.upload_buffer(*rb, 0, {reinterpret_cast<const std::uint8_t*>(records.data()), rec_bytes});
        up.submit_and_wait();
    }
    const std::uint32_t full_points = st.segments + 1;
    const std::uint32_t region = strand_chunks(static_cast<std::uint32_t>(layer->strands.size())) * strand_chunk_matrices(full_points);
    // Two regions; the job writes the second (offset), the first must stay untouched.
    auto ob = dev.create_buffer({"test_strand_palette", region * 2 * 64u, rhi::BufferUsageStorageWrite | rhi::BufferUsageStorageRead});
    REQUIRE(ob.ok());
    {
        const std::vector<std::uint8_t> marker(region * 2 * 64u, 0x3c);
        auto up = dev.begin_commands();
        up.upload_buffer(*ob, 0, marker);
        up.submit_and_wait();
    }

    for (const groom::Lod lod : {groom::Lod{1.0f, 0}, groom::Lod{0.3f, 6}}) {
        groom::StrandBuffer cpu;
        groom::deform_strands(*layer, guides, lod, cpu);
        std::vector<math::Mat4> ref;
        const std::uint32_t chunks = pack_strand_chunks(cpu.points, cpu.colors, cpu.points_per_strand, ref, cpu.appearance);
        const groom::GpuDeformParams dp = groom::gpu_deform_params(*layer, lod);
        CHECK(dp.strands == cpu.strands);
        CHECK(dp.points == cpu.points_per_strand);
        CHECK(strand_chunks(dp.strands) == chunks);

        r.begin(Camera3D::look_at({0, 1.6f, 1.0f}, {0, 1.6f, 0}, {0, 1, 0}), DirectionalLight{}, Environment{});
        StrandDeform job;
        job.records = *rb;
        job.output = *ob;
        job.output_offset = region * 4;
        job.guides = guides;
        job.strands = dp.strands;
        job.points = dp.points;
        job.per_guide = dp.per_guide;
        job.segments = dp.segments;
        job.style0 = dp.style0;
        job.style1 = dp.style1;
        job.style2 = dp.style2;
        StrandDeform bad = job;
        bad.output_offset = 2; // not on a palette matrix
        CHECK_FALSE(r.submit_strand_deform(bad));
        REQUIRE(r.submit_strand_deform(job));
        auto target = test::make_target(32, 32);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, 32, 32, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
        CHECK(r.stats().strand_deform_dispatches == 1);
        CHECK(r.stats().strand_deform_strands == dp.strands);

        auto bytes = dev.read_buffer(*ob);
        REQUIRE(bytes.ok());
        const auto* all = reinterpret_cast<const math::Vec4*>(bytes->data());
        CHECK(std::memcmp(bytes->data(), std::vector<std::uint8_t>(64, 0x3c).data(), 64) == 0); // region 0 untouched
        const math::Vec4* got = all + std::size_t{region} * 4;
        float worst = 0, worst_w = 0, worst_c = 0;
        const std::size_t vec4s = ref.size() * 4;
        for (std::size_t i = 0; i < vec4s; ++i) {
            const math::Vec4 e = ref[i / 4].c[i % 4], g = got[i];
            const bool colour = i % strand_stride(dp.points) >= dp.points; // colour and appearance (ADR-2624)
            if (colour) {
                worst_c = std::max({worst_c, std::abs(e.x - g.x), std::abs(e.y - g.y), std::abs(e.z - g.z), std::abs(e.w - g.w)});
            } else {
                worst = std::max({worst, std::abs(e.x - g.x), std::abs(e.y - g.y), std::abs(e.z - g.z)});
                worst_w = std::max(worst_w, std::abs(e.w - g.w));
            }
        }
        MESSAGE("lod " << lod.strands << "/" << lod.max_segments << ": " << dp.strands << " strands x " << dp.points
                       << " points, max position error " << worst << " m, width " << worst_w << ", colour " << worst_c);
        CHECK(worst < 2e-5f);
        CHECK(worst_w < 1e-7f);
        CHECK(worst_c < 1e-6f);
    }
    dev.destroy(*rb);
    dev.destroy(*ob);
}

TEST_CASE("gpu strands: authored strands deform on the GPU as on the CPU (ADR-2307)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    if (!dev.capabilities().compute) return;
    REQUIRE(r.strand_deform_supported());
    // The component's scalp, its guides kept as authored strands, then bent as if simulated.
    groom::Groom gr = groom::build_component_groom(groom::GroomComponent{});
    REQUIRE(!gr.layers.empty());
    groom::Layer& layer = gr.layers[0];
    {
        std::vector<math::Vec3> pts;
        std::vector<std::uint32_t> first{0};
        for (const groom::Guide& gd : layer.guides) {
            pts.insert(pts.end(), gd.points.begin(), gd.points.end());
            first.push_back(static_cast<std::uint32_t>(pts.size()));
        }
        REQUIRE(groom::bind_authored_strands(layer, {pts, first, {}, {}}).ok());
    }
    std::vector<math::Vec3> guides = groom::guide_points(layer);
    const std::size_t per = layer.style.segments + 1;
    for (std::size_t gi = 0; gi < layer.guides.size(); ++gi)
        for (std::size_t m = 1; m < per; ++m) {
            const math::Vec3 root = guides[gi * per];
            const math::Quat q = math::Quat::axis_angle({1, 0, 0.3f}, 0.4f * float(m) / float(per - 1));
            guides[gi * per + m] = root + q.rotate(guides[gi * per + m] - root) + math::Vec3{0.3f, 1.6f, 0};
        }
    for (std::size_t gi = 0; gi < layer.guides.size(); ++gi) guides[gi * per] = guides[gi * per] + math::Vec3{0.3f, 1.6f, 0};
    std::vector<math::Vec4> records, knots;
    groom::pack_gpu_authored(layer, records);
    groom::authored_gpu_knots(layer, guides, knots);
    REQUIRE(!records.empty());
    const auto rec_bytes = static_cast<std::uint32_t>(records.size() * sizeof(math::Vec4));
    auto rb = dev.create_buffer({"test_authored_records", rec_bytes, rhi::BufferUsageComputeRead});
    REQUIRE(rb.ok());
    {
        auto up = dev.begin_commands();
        up.upload_buffer(*rb, 0, {reinterpret_cast<const std::uint8_t*>(records.data()), rec_bytes});
        up.submit_and_wait();
    }
    const std::uint32_t full_points = layer.authored.points_per_strand;
    const std::uint32_t region = strand_chunks(static_cast<std::uint32_t>(layer.strands.size())) * strand_chunk_matrices(full_points);
    auto ob = dev.create_buffer({"test_authored_palette", region * 64u, rhi::BufferUsageStorageWrite | rhi::BufferUsageStorageRead});
    REQUIRE(ob.ok());
    for (const groom::Lod lod : {groom::Lod{1.0f, 0}, groom::Lod{0.4f, 5}}) {
        groom::StrandBuffer cpu;
        groom::deform_strands(layer, guides, lod, cpu);
        std::vector<math::Mat4> ref;
        pack_strand_chunks(cpu.points, cpu.colors, cpu.points_per_strand, ref, cpu.appearance);
        const groom::GpuDeformParams dp = groom::gpu_deform_params(layer, lod);
        REQUIRE(dp.authored_points == full_points);
        r.begin(Camera3D::look_at({0, 1.6f, 1.0f}, {0, 1.6f, 0}, {0, 1, 0}), DirectionalLight{}, Environment{});
        StrandDeform job;
        job.records = *rb;
        job.output = *ob;
        job.knots = knots;
        job.authored_points = dp.authored_points;
        job.strands = dp.strands;
        job.points = dp.points;
        job.per_guide = dp.per_guide;
        job.segments = dp.segments;
        job.style1 = dp.style1;
        job.style2 = dp.style2;
        StrandDeform bad = job;
        bad.knots = std::span<const math::Vec4>(knots).first(knots.size() - 1); // not whole knots
        CHECK_FALSE(r.submit_strand_deform(bad));
        REQUIRE(r.submit_strand_deform(job));
        auto target = test::make_target(32, 32);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, 32, 32, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
        CHECK(r.stats().strand_deform_dispatches == 1);
        auto bytes = dev.read_buffer(*ob);
        REQUIRE(bytes.ok());
        const auto* got = reinterpret_cast<const math::Vec4*>(bytes->data());
        float worst = 0, worst_w = 0, worst_c = 0;
        for (std::size_t i = 0; i < ref.size() * 4; ++i) {
            const math::Vec4 e = ref[i / 4].c[i % 4], g = got[i];
            if (i % strand_stride(dp.points) >= dp.points) { // colour and appearance (ADR-2624)
                worst_c = std::max({worst_c, std::abs(e.x - g.x), std::abs(e.y - g.y), std::abs(e.z - g.z), std::abs(e.w - g.w)});
            } else {
                worst = std::max({worst, std::abs(e.x - g.x), std::abs(e.y - g.y), std::abs(e.z - g.z)});
                worst_w = std::max(worst_w, std::abs(e.w - g.w));
            }
        }
        MESSAGE("authored lod " << lod.strands << ": " << dp.strands << " strands x " << dp.points << " points, max position error "
                                << worst << " m, width " << worst_w << ", colour " << worst_c);
        CHECK(worst < 2e-5f);
        CHECK(worst_w < 1e-7f);
        CHECK(worst_c < 1e-6f);
    }
    dev.destroy(*rb);
    dev.destroy(*ob);
}

// GPU cost of a full groom at 1080p (scalp, brows, lashes and beard filling the frame), per
// render-graph pass from timestamp queries (ADR-0500). Needs a device with timestamps (the SDL
// preview build); elsewhere it only reports that it was skipped. The numbers go to the log for
// the hardware validation record; the checks only keep the hair passes from being missing.
TEST_CASE("gpu strands: groom frame cost per pass at 1080p (ADR-0988)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    if (!dev.gpu_timing_supported()) {
        MESSAGE("GPU timing unsupported here; groom frame cost not measured");
        if (std::getenv("GAMUT_REQUIRE_GPU_TIMING")) FAIL("GAMUT_REQUIRE_GPU_TIMING set but timing is unsupported");
        return;
    }
    struct Off {
        rhi::Device& d;
        ~Off() {
            d.set_gpu_timing(false);
            (void)d.take_gpu_timings();
        }
    } off{dev};
    groom::register_components();
    scene::Scene s;
    const scene::Entity sun = s.create("Sun");
    s.world().add<scene::LightComponent>(sun).intensity = 3.0f;
    s.world().get<scene::Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, -0.9f);
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, 1.6f, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.regions = "scalp, eyebrows, eyelashes, beard";
    g.density_scale = 1.0f;
    g.simulate = false;
    const scene::Entity skull = s.create("Skull");
    s.world().get<scene::Transform>(skull)->position = {0, 1.6f, 0};
    s.world().get<scene::Transform>(skull)->scale = {0.19f, 0.21f, 0.22f};
    s.world().add<scene::MeshRendererComponent>(skull).primitive = "sphere";
    s.update_transforms();

    runtime::GpuAssetCache assets(ctx, nullptr);
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    constexpr std::uint32_t kW = 1920, kH = 1080;
    auto target = test::make_target(kW, kH);
    Camera3D cam = Camera3D::look_at({0, 1.6f, 0.42f}, {0, 1.58f, 0});
    runtime::SceneViewSettings sv;
    struct Cost {
        double total{0};
        std::map<std::string, double> passes;
        std::uint32_t strands{0};
    };
    const auto measure = [&](const RenderSettings& rs) {
        r.set_settings(rs);
        Cost c;
        constexpr int kWarm = 4, kTimed = 6;
        for (int f = 0; f < kWarm + kTimed; ++f) {
            const runtime::ExtractStats st = runtime::extract_scene(s, assets, r, sv, &cam);
            c.strands = st.groom_strands;
            // set_gpu_timing returns whether timing is now on, so it is false for warm-up frames.
            REQUIRE(dev.set_gpu_timing(f >= kWarm) == (f >= kWarm));
            auto cmd = dev.begin_commands();
            REQUIRE(r.render(cmd, target, kW, kH, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
            const auto timings = dev.take_gpu_timings();
            if (f < kWarm) continue;
            for (const auto& t : timings) {
                c.passes[t.label] += t.ms / kTimed;
                c.total += t.ms / kTimed;
            }
        }
        return c;
    };
    const auto hair_ms = [](const Cost& c) {
        double ms = 0;
        for (const auto& [name, t] : c.passes)
            if (name.find("hair") != std::string::npos || name.find("strand") != std::string::npos) ms += t;
        return ms;
    };
    const auto report = [&](const char* what, const Cost& c) {
        std::string summary;
        for (const auto& [name, t] : c.passes)
            if (t >= 0.05) summary += name + "=" + std::to_string(t).substr(0, 5) + " ";
        MESSAGE(what << ": " << c.strands << " strands, frame " << c.total << " ms, hair passes " << hair_ms(c) << " ms; " << summary);
    };
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.render_scale = 1.0f;
    const Cost full = measure(rs);
    report("High, blended strands and deep opacity map", full);
    RenderSettings dither = rs;
    dither.strand_blend = false;
    const Cost d = measure(dither);
    report("High, dithered strands", d);
    RenderSettings cascades = rs;
    cascades.hair_opacity_map = false;
    const Cost cs = measure(cascades);
    report("High, strands in the shadow cascades", cs);
    MESSAGE("blending costs " << full.total - d.total << " ms, the deep opacity map " << full.total - cs.total << " ms");
    // Per-tier cost (ADR-2496): each preset at full resolution, the head filling the frame and
    // at 6 m (about 50 px tall, where Low draws cards and the others clump strands).
    const char* const tier_names[] = {"Low", "Medium", "High", "Ultra"};
    for (const bool far : {false, true}) {
        cam = far ? Camera3D::look_at({0, 1.6f, 6.0f}, {0, 1.58f, 0}) : Camera3D::look_at({0, 1.6f, 0.42f}, {0, 1.58f, 0});
        for (int t = 0; t < 4; ++t) {
            RenderSettings tier = RenderSettings::preset(static_cast<QualityTier>(t));
            tier.render_scale = 1.0f;
            const Cost c = measure(tier);
            const std::string what = std::string("tier ") + tier_names[t] + (far ? " at 6 m" : " close up");
            report(what.c_str(), c);
            CHECK(c.total > 0.0);
        }
    }
    cam = Camera3D::look_at({0, 1.6f, 0.42f}, {0, 1.58f, 0});
    CHECK(full.strands > 1000);
    CHECK(full.passes.count("hair_resolve") == 1);
    CHECK(full.passes.count("hair_resolve") + d.passes.count("hair_resolve") == 1);
    CHECK(full.total > 0.0);
    assets.clear();
    dev.destroy(target);
}
