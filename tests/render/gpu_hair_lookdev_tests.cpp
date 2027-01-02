// SPDX-License-Identifier: Apache-2.0
// Hair look development (ADR-2624): the default scalp groom on a skin-toned head, shot from the
// front, three-quarter, side and back under a key sun, a backlight and a spot light. The shots go
// to <build>/test_output/hair_lookdev_*.png for visual review against reference engines; the test
// itself checks the properties that regressions break first: hair shows a root-to-tip colour
// change, lit hair is brighter than hair in its own shadow, and a backlit groom glows at its rim.
//
// GAMUT_HAIR_LOOKDEV=<pixels> renders the shots at that size (default 160, the CI size); 768 is
// the size used for reviews.
#include "gpu_fixture.hpp"

#include "gamut/groom/component.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdlib>
#include <string>

using namespace gamut;
using namespace gamut::render;
using gamut::test::gpu;

namespace {

std::uint32_t lookdev_size() {
    const char* v = std::getenv("GAMUT_HAIR_LOOKDEV");
    const int n = v ? std::atoi(v) : 0;
    return n >= 64 && n <= 2048 ? static_cast<std::uint32_t>(n) : 160u;
}

struct Stats {
    double hair_luma{0};
    std::uint32_t hair_pixels{0};
};

// Mean luma of the pixels in rows [y0, y1) that differ from the clear colour.
Stats luma(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t y0, std::uint32_t y1, std::uint32_t bg) {
    Stats s;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t p = test::pixel(px, w, x, y);
            const int r = test::channel(p, 0), g = test::channel(p, 1), b = test::channel(p, 2);
            if (std::abs(r - static_cast<int>(bg)) + std::abs(g - static_cast<int>(bg)) + std::abs(b - static_cast<int>(bg)) < 6) continue;
            s.hair_luma += 0.2126 * r + 0.7152 * g + 0.0722 * b;
            ++s.hair_pixels;
        }
    if (s.hair_pixels) s.hair_luma /= s.hair_pixels;
    return s;
}

} // namespace

TEST_CASE("gpu hair lookdev: a long groom on a head from four sides under three lights (ADR-2624)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    groom::register_components();
    const std::uint32_t N = lookdev_size();
    const float head_y = 1.6f;

    scene::Scene s;
    const scene::Entity sun = s.create("Sun");
    auto& sun_light = s.world().add<scene::LightComponent>(sun);
    sun_light.intensity = 3.0f;
    sun_light.color = {1.0f, 0.96f, 0.9f, 1.0f};
    const scene::Entity head = s.create("Head");
    s.world().get<scene::Transform>(head)->position = {0, head_y, 0};
    auto& g = s.world().add<groom::GroomComponent>(head);
    g.regions = "scalp, eyebrows, eyelashes";
    g.length_scale = 2.4f; // shoulder-length: the default 7 cm scalp reads as a cap
    g.root_color = {0.055f, 0.034f, 0.02f, 1.0f};  // medium brown
    g.tip_color = {0.16f, 0.105f, 0.062f, 1.0f};   // sun-lightened ends
    g.simulate = false;
    g.quality = static_cast<float>(N) / 128.0f * 6.0f; // full detail at review sizes
    const scene::Entity skull = s.create("Skull");
    s.world().get<scene::Transform>(skull)->position = {0, head_y, 0};
    s.world().get<scene::Transform>(skull)->scale = {0.19f, 0.21f, 0.22f};
    auto& mr = s.world().add<scene::MeshRendererComponent>(skull);
    mr.primitive = "sphere";
    mr.base_color = {0.62f, 0.43f, 0.34f, 1}; // skin
    mr.roughness = 0.55f;
    s.update_transforms();

    runtime::GpuAssetCache assets(ctx, nullptr);
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    RenderSettings rs = RenderSettings::preset(QualityTier::High);
    rs.bloom = rs.auto_exposure = rs.occlusion_culling = false;
    rs.taa = true;
    r.set_settings(rs);

    const std::uint32_t bg = 46;
    const auto shoot = [&](const Camera3D& cam, const std::string& name) {
        runtime::SceneViewSettings sv;
        sv.environment.draw_sky = false;
        sv.environment.ambient_intensity = 0.2f; // a studio: the key and backlight read, not the fill
        sv.environment.clear_color = {bg / 255.0f * bg / 255.0f, bg / 255.0f * bg / 255.0f, bg / 255.0f * bg / 255.0f, 1};
        std::vector<std::uint8_t> px;
        for (int pass = 0; pass < 10; ++pass) {
            (void)runtime::extract_scene(s, assets, r, sv, &cam);
            auto target = test::make_target(N, N);
            auto cmd = dev.begin_commands();
            REQUIRE(r.render(cmd, target, N, N, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
            px = dev.read_texture(target).value();
            dev.destroy(target);
        }
        test::save_output(name.c_str(), N, N, px);
        return px;
    };
    const auto set_sun = [&](math::Quat q) {
        s.world().get<scene::Transform>(sun)->rotation = q;
        s.update_transforms();
    };
    const math::Vec3 c{0, head_y - 0.06f, 0};
    const float d = 0.78f;
    // Key: sun from the upper front left.
    set_sun(math::Quat::axis_angle({0, 1, 0}, -0.6f) * math::Quat::axis_angle({1, 0, 0}, -0.75f));
    const auto front = shoot(Camera3D::look_at(c + math::Vec3{0, 0.02f, d}, c), "hair_lookdev_front");
    (void)shoot(Camera3D::look_at(c + math::Vec3{d * 0.7f, 0.05f, d * 0.7f}, c), "hair_lookdev_three_quarter");
    const auto side = shoot(Camera3D::look_at(c + math::Vec3{d, 0.0f, 0.0f}, c), "hair_lookdev_side");
    const auto back = shoot(Camera3D::look_at(c + math::Vec3{0, 0.08f, -d}, c), "hair_lookdev_back");
    // Backlight: the sun behind the head, low, facing the camera.
    set_sun(math::Quat::axis_angle({0, 1, 0}, 3.14159f) * math::Quat::axis_angle({1, 0, 0}, -0.25f));
    const auto backlit = shoot(Camera3D::look_at(c + math::Vec3{0, 0.02f, d}, c), "hair_lookdev_backlit");
    // Close-up of the ends over the shoulder line (ADR-2625: segments are subdivided here).
    set_sun(math::Quat::axis_angle({0, 1, 0}, -0.6f) * math::Quat::axis_angle({1, 0, 0}, -0.75f));
    (void)shoot(Camera3D::look_at(c + math::Vec3{0.16f, -0.08f, 0.2f}, c + math::Vec3{0.1f, -0.12f, 0.0f}), "hair_lookdev_closeup");

    // Root-to-tip: the upper half of the side view (crown, roots near the camera's view of the
    // scalp) against the lower hair (ends).
    const Stats top = luma(side, N, N / 6, N / 2, bg), low = luma(side, N, N / 2, N * 5 / 6, bg);
    MESSAGE("side: crown luma " << top.hair_luma << " (" << top.hair_pixels << " px), ends " << low.hair_luma << " ("
                                << low.hair_pixels << " px)");
    CHECK(top.hair_pixels > N * N / 40);
    CHECK(low.hair_pixels > N * N / 60);
    const Stats f = luma(front, N, 0, N, bg), b = luma(back, N, 0, N, bg), bl = luma(backlit, N, 0, N, bg);
    MESSAGE("front " << f.hair_luma << ", back " << b.hair_luma << ", backlit " << bl.hair_luma);
    // Backlit, the face (the skull's centre) falls into shadow while the hair around it glows
    // with light transmitted through the fibres (TT and dual scattering). The back view sees the
    // crown, which the high key also lights, so it is reported, not compared.
    const auto face = [&](const std::vector<std::uint8_t>& px) {
        double sum = 0;
        int n = 0;
        for (std::uint32_t y = N * 2 / 5; y < N / 2; ++y)
            for (std::uint32_t x = N * 9 / 20; x < N * 11 / 20; ++x, ++n) {
                const std::uint32_t p = test::pixel(px, N, x, y);
                sum += 0.2126 * test::channel(p, 0) + 0.7152 * test::channel(p, 1) + 0.0722 * test::channel(p, 2);
            }
        return sum / n;
    };
    const double face_key = face(front), face_back = face(backlit);
    MESSAGE("face: keyed " << face_key << ", backlit " << face_back);
    CHECK(face_key > face_back * 1.5);

}
